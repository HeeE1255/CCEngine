#include "Scripting/ScriptCompiler.h"
#include "Core/ConsoleLog.h"
#include "Editor/AssetFileWatcher.h"
#include "Scripting/ScriptMetadata.h"

#include <array>
#include <algorithm>
#include <fstream>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <future>
#include <functional>
#include <mutex>
#include <string>

namespace CCEngine
{
    namespace
    {
        struct CompileResult
        {
            int ExitCode = -1;
            std::string Output;
        };

        std::future<CompileResult> s_CompileTask;
        bool s_Compiling = false;
        bool s_CompilePending = false;

        struct SourceSnapshot
        {
            uint64_t Fingerprint = 1469598103934665603ull;
            bool HasSources = false;
            bool Valid = true;
            std::filesystem::file_time_type LatestWriteTime{};
        };

        bool s_SourceSnapshotInitialized = false;
        SourceSnapshot s_CompileSnapshot;
        uint64_t s_LastAttemptFingerprint = 0;
        bool s_HasCompileResult = false;
        bool s_LastCompileSucceeded = false;
        uint64_t s_SourceFingerprint = 0;
        bool s_AutoCompileArmed = false;
        std::chrono::steady_clock::time_point s_LastPollTime{};
        std::chrono::steady_clock::time_point s_LastSourceChangeTime{};
        AssetFileWatcher s_SourceWatcher;
        bool s_SourceWatcherStartAttempted = false;
        bool s_SourceWatcherRunning = false;

        constexpr std::chrono::milliseconds SourcePollInterval(5000);
        constexpr std::chrono::milliseconds SourceCompileDebounce(700);

        void HashCombine(uint64_t& seed, uint64_t value)
        {
            seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
        }

        void AddSourceFileToSnapshot(SourceSnapshot& snapshot, const std::filesystem::path& file)
        {
            std::error_code ec;
            auto writeTime = std::filesystem::last_write_time(file, ec);
            if (ec)
            {
                snapshot.Valid = false;
                return;
            }

            snapshot.HasSources = true;
            if (writeTime > snapshot.LatestWriteTime)
                snapshot.LatestWriteTime = writeTime;

            HashCombine(snapshot.Fingerprint, static_cast<uint64_t>(std::hash<std::string>{}(file.generic_string())));
            HashCombine(snapshot.Fingerprint, static_cast<uint64_t>(writeTime.time_since_epoch().count()));
            std::ifstream source(file, std::ios::binary);
            if (!source)
            {
                snapshot.Valid = false;
                return;
            }
            char bytes[4096];
            while (source.read(bytes, sizeof(bytes)) || source.gcount() > 0)
                for (std::streamsize i = 0; i < source.gcount(); ++i)
                    HashCombine(snapshot.Fingerprint, static_cast<unsigned char>(bytes[i]));
            if (source.bad())
                snapshot.Valid = false;
        }

        SourceSnapshot BuildSourceSnapshot()
        {
            SourceSnapshot snapshot;
            const auto scriptsRoot = std::filesystem::current_path() / "assets" / "Scripts";
            HashCombine(snapshot.Fingerprint, std::hash<std::string>{}(scriptsRoot.generic_string()));
            std::vector<std::filesystem::path> files;
            const std::array<std::filesystem::path, 2> sourceRoots =
            {
                scriptsRoot / "Game",
                scriptsRoot / "ScriptCore"
            };

            for (const auto& root : sourceRoots)
            {
                std::error_code ec;
                if (!std::filesystem::exists(root, ec))
                {
                    if (ec) snapshot.Valid = false;
                    continue;
                }

                for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end && !ec; it.increment(ec))
                {
                    if (it->is_regular_file(ec) && it->path().extension() == ".cs")
                        files.push_back(it->path());
                }
                if (ec) snapshot.Valid = false;
            }

            std::sort(files.begin(), files.end());
            for (const auto& file : files)
                AddSourceFileToSnapshot(snapshot, file);
            if (snapshot.HasSources)
                AddSourceFileToSnapshot(snapshot, scriptsRoot / "BuildScripts.ps1");

            return snapshot;
        }

        std::filesystem::path GetScriptsRoot()
        {
            return std::filesystem::current_path() / "assets" / "Scripts";
        }

        bool IsScriptSourcePath(const std::filesystem::path& path)
        {
            if (path.extension() != ".cs")
                return false;

            std::error_code ec;
            std::filesystem::path absolutePath = std::filesystem::absolute(path, ec).lexically_normal();
            if (ec)
                return false;

            std::filesystem::path scriptsRoot = std::filesystem::absolute(GetScriptsRoot(), ec).lexically_normal();
            if (ec)
                return false;

            std::filesystem::path relative = absolutePath.lexically_relative(scriptsRoot);
            if (relative.empty())
                return false;

            auto folderIt = relative.begin();
            if (folderIt == relative.end())
                return false;

            std::string firstFolder = folderIt->string();
            return firstFolder == "Game" || firstFolder == "ScriptCore";
        }

        void EnsureSourceWatcher()
        {
            if (s_SourceWatcherStartAttempted)
                return;

            s_SourceWatcherStartAttempted = true;

            std::error_code ec;
            std::filesystem::path scriptsRoot = GetScriptsRoot();
            if (!std::filesystem::exists(scriptsRoot, ec) || !std::filesystem::is_directory(scriptsRoot, ec))
                return;

            // 스크립트 변경 감지는 메인 프레임에서 폴더 전체를 계속 훑지 않기 위한 장치다.
            // watcher는 변경 신호만 모으고, 실제 manifest 비교는 메인 스레드에서 짧게 처리한다.
            s_SourceWatcherRunning = s_SourceWatcher.Start(scriptsRoot);
        }

        bool ConsumeSourceWatcherChanges()
        {
            if (!s_SourceWatcherRunning)
                return false;

            std::vector<std::filesystem::path> changedPaths;
            if (!s_SourceWatcher.ConsumeDebouncedChanges(changedPaths))
                return false;

            for (const auto& path : changedPaths)
            {
                if (IsScriptSourcePath(path))
                    return true;
            }

            return false;
        }

        bool IsManifestOlderThanSources(const SourceSnapshot& snapshot)
        {
            if (!snapshot.HasSources)
                return false;

            const auto manifest = std::filesystem::current_path() / "assets" / "Scripts" / "Build" / "GameScripts.manifest.json";
            std::error_code ec;
            if (!std::filesystem::exists(manifest, ec))
                return true;

            auto manifestWriteTime = std::filesystem::last_write_time(manifest, ec);
            return !ec && manifestWriteTime < snapshot.LatestWriteTime;
        }

        void ArmAutoCompile(const SourceSnapshot& snapshot)
        {
            s_SourceFingerprint = snapshot.Fingerprint;
            s_AutoCompileArmed = true;
            s_LastSourceChangeTime = std::chrono::steady_clock::now();
        }

        CompileResult CompileScripts(const std::filesystem::path& projectRoot = {})
        {
            const std::filesystem::path root = projectRoot.empty()
                ? std::filesystem::current_path()
                : projectRoot;
            const auto buildScript = root / "assets" / "Scripts" / "BuildScripts.ps1";
            if (!std::filesystem::exists(buildScript))
                return { -1, "BuildScripts.ps1 was not found: " + buildScript.string() };

            std::string command =
                "powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" +
                buildScript.string() + "\" 2>&1";

            CompileResult result;
            std::array<char, 512> buffer{};
            FILE* pipe = _popen(command.c_str(), "r");
            if (!pipe)
            {
                result.Output = "Failed to start the C# compiler process.";
                return result;
            }

            while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe))
                result.Output += buffer.data();
            result.ExitCode = _pclose(pipe);
            return result;
        }

        void StartCompile()
        {
            s_CompileSnapshot = BuildSourceSnapshot();
            const auto projectRoot = std::filesystem::current_path();
            s_AutoCompileArmed = false;
            s_Compiling = true;
            ConsoleLog::Info("Compiling C# scripts...");
            // 컴파일은 파일 접근과 외부 프로세스 대기가 대부분이므로 렌더 스레드 밖에서 실행한다.
            s_CompileTask = std::async(std::launch::async, [projectRoot] { return CompileScripts(projectRoot); });
        }

        void RequestCompileInternal()
        {
            if (s_Compiling)
            {
                // 저장이 연속으로 들어오면 현재 작업 뒤에 한 번만 더 빌드해 불필요한 프로세스 생성을 막는다.
                s_CompilePending = true;
                return;
            }
            StartCompile();
        }

        void PollSourceChanges()
        {
            EnsureSourceWatcher();

            auto now = std::chrono::steady_clock::now();
            if (s_AutoCompileArmed && now - s_LastSourceChangeTime >= SourceCompileDebounce)
            {
                s_AutoCompileArmed = false;
                ConsoleLog::Info("C# script changes detected. Recompiling...");
                RequestCompileInternal();
                return;
            }

            bool shouldBuildSnapshot = !s_SourceSnapshotInitialized;
            if (!shouldBuildSnapshot)
            {
                if (s_SourceWatcherRunning)
                {
                    shouldBuildSnapshot = ConsumeSourceWatcherChanges();
                }
                else
                {
                    if (s_LastPollTime.time_since_epoch().count() != 0 && now - s_LastPollTime < SourcePollInterval)
                        return;

                    s_LastPollTime = now;
                    shouldBuildSnapshot = true;
                }
            }

            if (!shouldBuildSnapshot)
                return;

            if (s_Compiling)
            {
                s_CompilePending = true;
                return;
            }

            SourceSnapshot snapshot = BuildSourceSnapshot();
            if (!snapshot.HasSources)
                return;

            if (!s_SourceSnapshotInitialized)
            {
                s_SourceSnapshotInitialized = true;
                s_SourceFingerprint = snapshot.Fingerprint;
                // 에디터를 켰을 때 manifest가 소스보다 오래됐으면 한 번 자동으로 맞춰준다.
                if (IsManifestOlderThanSources(snapshot))
                    ArmAutoCompile(snapshot);
                return;
            }

            if (snapshot.Fingerprint != s_SourceFingerprint)
            {
                // 저장 중인 파일을 바로 빌드하면 중간 상태를 잡을 수 있어 잠깐 기다린 뒤 컴파일한다.
                ArmAutoCompile(snapshot);
                return;
            }
        }
    }

    void ScriptCompiler::RequestCompile()
    {
        RequestCompileInternal();
    }

    bool ScriptCompiler::Update()
    {
        PollSourceChanges();

        if (!s_Compiling || !s_CompileTask.valid())
            return false;

        if (s_CompileTask.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;

        CompileResult result = s_CompileTask.get();
        s_Compiling = false;
        const SourceSnapshot snapshot = BuildSourceSnapshot();
        s_HasCompileResult = true;
        s_LastAttemptFingerprint = s_CompileSnapshot.Fingerprint;
        // 완료 시점의 소스를 성공 기준으로 삼으면 빌드 도중 저장된 코드를 이미 빌드한 것으로 오인한다.
        s_LastCompileSucceeded = result.ExitCode == 0 && s_CompileSnapshot.Valid && snapshot.Valid
            && snapshot.Fingerprint == s_CompileSnapshot.Fingerprint;
        bool metadataChanged = false;

        if (s_LastCompileSucceeded)
        {
            ScriptMetadata::Refresh();
            metadataChanged = true;
            ConsoleLog::Info(result.Output.empty() ? "C# scripts compiled successfully." : result.Output);
        }
        else if (result.ExitCode != 0)
            ConsoleLog::Error(result.Output.empty() ? "C# script compilation failed." : result.Output);

        if (snapshot.Fingerprint != s_CompileSnapshot.Fingerprint)
            s_CompilePending = true;
        if (snapshot.HasSources)
        {
            s_SourceSnapshotInitialized = true;
            s_SourceFingerprint = snapshot.Fingerprint;
        }

        if (s_CompilePending)
        {
            s_CompilePending = false;
            StartCompile();
        }

        return metadataChanged;
    }

    bool ScriptCompiler::IsCompiling()
    {
        return s_Compiling;
    }

    bool ScriptCompiler::CanEnterPlayMode(std::string& reason)
    {
        reason.clear();
        if (s_Compiling || s_CompilePending)
        {
            reason = "Wait for C# compilation to finish, then press Play again.";
            return false;
        }
        const auto snapshot = BuildSourceSnapshot();
        if (!snapshot.Valid)
        {
            reason = "Cannot verify C# sources or BuildScripts.ps1. Check file access before Play.";
            return false;
        }
        if (!snapshot.HasSources)
            return true;
        if (s_AutoCompileArmed || !s_HasCompileResult || snapshot.Fingerprint != s_LastAttemptFingerprint)
        {
            StartCompile();
            reason = "Compiling current C# sources. Press Play again after compilation succeeds.";
            return false;
        }
        if (!s_LastCompileSucceeded)
        {
            reason = "C# compilation failed. Fix the Console errors and recompile before Play.";
            return false;
        }
        const auto buildRoot = GetScriptsRoot() / "Build";
        for (const auto* name : { "CCEngine.ScriptCore.dll", "GameScripts.dll", "GameScripts.manifest.json" })
        {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(buildRoot / name, ec))
            {
                StartCompile();
                reason = "C# build output is missing. Recompiling before Play.";
                return false;
            }
        }
        return true;
    }

    ScriptBuildResult ScriptCompiler::CompileForBuild(const std::filesystem::path& projectRoot)
    {
        const CompileResult result = CompileScripts(projectRoot);
        return { result.ExitCode == 0, result.ExitCode, result.Output };
    }
}
