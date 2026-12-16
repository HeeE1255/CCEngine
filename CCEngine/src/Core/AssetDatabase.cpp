#include "Core/AssetDatabase.h"

#include "Core/ConsoleLog.h"
#include "Core/AtomicFile.h"
#include "Renderer/RuntimeShaderLibrary.h"
#include "Renderer/ShaderCompiler.h"
#include "json.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <set>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef CC_PLATFORM_WINDOWS
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#endif

namespace CCEngine
{
/*
#ifdef CC_ASSET_MOVE_TEST_HOOK
    void AssetMoveTestCheckpoint(size_t completed);
#endif
*/
    namespace
    {
        std::unordered_map<std::string, AssetMetadata> s_GuidToMetadata;
        std::unordered_map<std::string, std::string> s_PathToGuid;
        std::unordered_map<std::string, std::filesystem::path> s_RecentAssetPathRedirects;
        std::unordered_map<std::string, std::filesystem::path> s_AddressToPath;
        std::filesystem::path s_LastScanRoot = "assets";
        bool s_HasScanned = false;
        bool s_IsDirty = true;
        struct ReferenceProvider { std::string Owner; std::function<ExternalAssetReferences()> Collect; };
        std::map<uint64_t, ReferenceProvider> s_ReferenceProviders;
        std::mutex s_ReferenceMutex;
        std::thread::id s_ReferenceThread;
        uint64_t s_ReferenceRevision = 0;
        uint64_t s_NextReferenceToken = 1;
        bool s_ReferenceAuditActive = false;

        struct OrphanMetaFile
        {
            AssetMetadata Metadata;
            std::filesystem::path MetaPath;
        };

        std::vector<OrphanMetaFile> s_LastOrphanMetas;
        std::unordered_set<std::string> s_LoggedOrphanMetaKeys;

        std::filesystem::path NormalizePath(const std::filesystem::path& path)
        {
            std::error_code ec;
            auto normalized = std::filesystem::weakly_canonical(path, ec);
            if (!ec)
                return normalized;

            auto absolute = std::filesystem::absolute(path, ec);
            if (!ec)
                return absolute;

            return path;
        }

        std::string NormalizeKey(const std::filesystem::path& path)
        {
            return NormalizePath(path).generic_string();
        }

        std::string GenerateGuid()
        {
            static std::random_device rd;
            static std::mt19937_64 rng(rd());
            static std::uniform_int_distribution<uint64_t> dist;

            std::stringstream ss;
            ss << std::hex << std::setfill('0')
                << std::setw(16) << dist(rng)
                << std::setw(16) << dist(rng);
            return ss.str();
        }

        std::string CalculateFileHash(const std::filesystem::path& path)
        {
            std::ifstream file(path, std::ios::binary);
            if (!file.is_open())
                return "";

            // 빠른 식별용 해시다. 암호화 목적이 아니라, 이동된 파일과 고아 meta를 다시 짝짓는 데 쓴다.
            uint64_t hash = 14695981039346656037ull;
            char buffer[4096];
            while (file)
            {
                file.read(buffer, sizeof(buffer));
                std::streamsize count = file.gcount();
                for (std::streamsize i = 0; i < count; ++i)
                {
                    hash ^= static_cast<unsigned char>(buffer[i]);
                    hash *= 1099511628211ull;
                }
            }

            std::stringstream ss;
            ss << std::hex << std::setfill('0') << std::setw(16) << hash;
            return ss.str();
        }

        std::filesystem::path MakePortablePath(const std::filesystem::path& path)
        {
            std::error_code ec;
            auto relative = std::filesystem::relative(path, std::filesystem::current_path(), ec);
            if (!ec && !relative.empty())
                return relative;

            return path;
        }

        std::string GetImporterForKind(AssetKind kind)
        {
            switch (kind)
            {
                case AssetKind::Scene: return "SceneImporter";
                case AssetKind::Prefab: return "PrefabImporter";
                case AssetKind::Material: return "MaterialImporter";
                case AssetKind::Shader: return "ShaderImporter";
                case AssetKind::VisualShader: return "VisualShaderImporter";
                case AssetKind::AnimatorController: return "AnimatorControllerImporter";
                case AssetKind::Avatar: return "AvatarImporter";
                case AssetKind::Model: return "ModelImporter";
                case AssetKind::Texture: return "TextureImporter";
                case AssetKind::Audio: return "AudioImporter";
                case AssetKind::Script: return "ScriptImporter";
                default: return "UnknownImporter";
            }
        }

        uint32_t GetImporterVersionForKind(AssetKind kind)
        {
            switch (kind)
            {
                case AssetKind::Scene:
                case AssetKind::Prefab:
                case AssetKind::Material:
                case AssetKind::Shader:
                case AssetKind::VisualShader:
                case AssetKind::AnimatorController:
                case AssetKind::Avatar:
                case AssetKind::Model:
                case AssetKind::Texture:
                case AssetKind::Audio:
                case AssetKind::Script:
                    return 1;
                default:
                    return 0;
            }
        }

        std::filesystem::path GetAssetPathFromMetaPath(const std::filesystem::path& metaPath)
        {
            std::string text = metaPath.string();
            const std::string suffix = ".meta";
            if (text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix)
                text.resize(text.size() - suffix.size());

            return text;
        }

        bool ReadMetaFile(const std::filesystem::path& metaPath, AssetMetadata& metadata)
        {
            std::ifstream in(metaPath);
            if (!in.is_open())
                return false;

            nlohmann::json data;
            try
            {
                in >> data;
            }
            catch (...)
            {
                return false;
            }

            metadata.Guid = data.value("guid", "");
            metadata.Type = AssetDatabase::AssetKindFromString(data.value("type", "Unknown"));
            metadata.SourcePath = data.value("sourcePath", GetAssetPathFromMetaPath(metaPath).generic_string());
            metadata.Importer = data.value("importer", GetImporterForKind(metadata.Type));
            metadata.FileHash = data.value("fileHash", "");
            metadata.Version = data.value("version", 1u);
            return !metadata.Guid.empty();
        }

        bool WriteMetaFile(const AssetMetadata& metadata)
        {
            if (metadata.SourcePath.empty())
                return false;

            nlohmann::json data;
            data["guid"] = metadata.Guid;
            data["type"] = AssetDatabase::AssetKindToString(metadata.Type);
            data["sourcePath"] = MakePortablePath(metadata.SourcePath).generic_string();
            data["importer"] = metadata.Importer;
            data["fileHash"] = metadata.FileHash;
            data["version"] = metadata.Version;

            std::error_code ec;
            auto metaPath = AssetDatabase::GetMetaPath(metadata.SourcePath);
            auto parentPath = metaPath.parent_path();
            if (!parentPath.empty() && !std::filesystem::exists(parentPath, ec))
                return false;

            std::string error;
            if (!WriteTextFileAtomic(metaPath, data.dump(4), error))
            {
                ConsoleLog::Error("Metadata save failed; previous metadata preserved: " + metaPath.string() + ": " + error);
                return false;
            }
            return true;
        }

        bool IsMetaFreshForAsset(const std::filesystem::path& assetPath, const std::filesystem::path& metaPath)
        {
            std::error_code ec;
            const auto assetWriteTime = std::filesystem::last_write_time(assetPath, ec);
            if (ec)
                return false;

            const auto metaWriteTime = std::filesystem::last_write_time(metaPath, ec);
            if (ec)
                return false;

            return metaWriteTime >= assetWriteTime;
        }

        bool IsSameMetadata(const AssetMetadata& left, const AssetMetadata& right)
        {
            return left.Guid == right.Guid
                && left.Type == right.Type
                && NormalizeKey(left.SourcePath) == NormalizeKey(right.SourcePath)
                && left.Importer == right.Importer
                && left.FileHash == right.FileHash
                && left.Version == right.Version;
        }

        bool NeedsImport(const std::filesystem::path& assetPath, const AssetMetadata& metadata)
        {
            AssetKind kind = AssetDatabase::GetAssetKind(assetPath);
            if (kind == AssetKind::Unknown)
                return false;

            if (metadata.Guid.empty())
                return true;

            if (metadata.Type != kind)
                return true;

            if (NormalizeKey(metadata.SourcePath) != NormalizeKey(assetPath))
                return true;

            if (metadata.Importer != GetImporterForKind(kind))
                return true;

            if (metadata.Version != GetImporterVersionForKind(kind))
                return true;

            return !IsMetaFreshForAsset(assetPath, AssetDatabase::GetMetaPath(assetPath));
        }

        void RegisterMetadata(const AssetMetadata& metadata)
        {
            if (metadata.Guid.empty() || metadata.SourcePath.empty())
                return;

            s_GuidToMetadata[metadata.Guid] = metadata;
            s_PathToGuid[NormalizeKey(metadata.SourcePath)] = metadata.Guid;
        }

        bool IsGuidUsedByAnotherAsset(const std::string& guid, const std::filesystem::path& assetPath)
        {
            auto it = s_GuidToMetadata.find(guid);
            if (it == s_GuidToMetadata.end())
                return false;

            return NormalizeKey(it->second.SourcePath) != NormalizeKey(assetPath);
        }

        bool TryAdoptOrphanMeta(const std::filesystem::path& assetPath, std::vector<OrphanMetaFile>& orphanMetas)
        {
            AssetKind kind = AssetDatabase::GetAssetKind(assetPath);
            std::string fileHash = CalculateFileHash(assetPath);
            if (fileHash.empty())
                return false;

            for (auto it = orphanMetas.begin(); it != orphanMetas.end(); ++it)
            {
                if (it->Metadata.Type != kind || it->Metadata.FileHash.empty() || it->Metadata.FileHash != fileHash)
                    continue;

                std::error_code ec;
                std::filesystem::path oldMetaPath = it->MetaPath;
                std::filesystem::path newMetaPath = AssetDatabase::GetMetaPath(assetPath);

                // 파일만 이동되고 meta가 예전 위치에 남았을 때, 해시가 같으면 같은 에셋으로 본다.
                // 이때 meta를 새 위치로 옮겨 GUID를 끊지 않는다.
                if (std::filesystem::exists(oldMetaPath, ec) && !ec)
                    std::filesystem::rename(oldMetaPath, newMetaPath, ec);
                if (ec)
                    return false;

                orphanMetas.erase(it);
                return true;
            }

            return false;
        }

        void AppendOrphanMetaIssues(AssetReferenceValidationReport& report)
        {
            for (const OrphanMetaFile& orphan : s_LastOrphanMetas)
            {
                ++report.ReferencesChecked;
                ++report.MissingReferences;
                report.Issues.push_back({
                    orphan.MetaPath,
                    "/AssetMeta",
                    "MissingAssetFile",
                    orphan.Metadata.Guid,
                    orphan.Metadata.SourcePath.generic_string(),
                    "",
                    "Meta file exists, but the asset file it describes is missing.",
                    false
                });
            }
        }

        void UnregisterMetadataForPath(const std::filesystem::path& assetPath)
        {
            auto key = NormalizeKey(assetPath);
            auto guidIt = s_PathToGuid.find(key);
            if (guidIt != s_PathToGuid.end())
            {
                s_GuidToMetadata.erase(guidIt->second);
                s_PathToGuid.erase(guidIt);
            }
        }

        void UnregisterMetadataUnderDirectory(const std::filesystem::path& directory)
        {
            std::string directoryKey = NormalizeKey(directory);
            if (!directoryKey.empty() && directoryKey.back() != '/')
                directoryKey += '/';

            for (auto it = s_PathToGuid.begin(); it != s_PathToGuid.end();)
            {
                if (it->first.rfind(directoryKey, 0) == 0)
                {
                    s_GuidToMetadata.erase(it->second);
                    it = s_PathToGuid.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        bool MovePathToRecycleBin(const std::filesystem::path& path)
        {
#ifdef CC_PLATFORM_WINDOWS
            std::wstring from = std::filesystem::absolute(path).wstring();
            from.push_back(L'\0');
            from.push_back(L'\0');

            SHFILEOPSTRUCTW operation = {};
            operation.wFunc = FO_DELETE;
            operation.pFrom = from.c_str();
            operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;

            return SHFileOperationW(&operation) == 0 && !operation.fAnyOperationsAborted;
#else
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            return !ec;
#endif
        }

        std::filesystem::path RecoveryRoot()
        {
            return std::filesystem::current_path() / ".ccengine" / "AssetRecovery";
        }

        // 이 집합은 저장하지 않는다. 정상 Undo 백업은 현재 세션에서 숨기고, 재시작하면 복구 목록에 나타나야 한다.
        std::set<std::filesystem::path> s_ActiveDeleteRecovery;

        bool IsLocalRecoveryPath(const std::filesystem::path& path)
        {
            const auto project = std::filesystem::current_path().lexically_normal();
            const auto absolute = std::filesystem::absolute(path).lexically_normal();
            const auto relative = absolute.lexically_relative(project);
            if (relative.empty() || relative == "." || relative.is_absolute()) return false;
            auto current = project;
            for (const auto& part : relative)
            {
                if (part == "..") return false;
                current /= part;
#ifdef CC_PLATFORM_WINDOWS
                const auto attributes = GetFileAttributesW(current.c_str());
                if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#else
                if (std::filesystem::is_symlink(current)) return false;
#endif
            }
            return true;
        }

        std::string RecoveryFingerprint(const std::filesystem::path& path, bool legacy = false)
        {
            uint64_t hash = 14695981039346656037ull;
            uintmax_t bytes = 0;
            const auto feed = [&](const char* data, size_t size)
            {
                for (size_t i = 0; i < size; ++i)
                {
                    hash ^= static_cast<unsigned char>(data[i]);
                    hash *= 1099511628211ull;
                }
            };
            std::vector<std::filesystem::path> paths{path};
            if (std::filesystem::is_directory(path))
                for (const auto& entry : std::filesystem::recursive_directory_iterator(path))
                {
                    if (!IsLocalRecoveryPath(entry.path())) throw std::runtime_error("Recovery tree contains a path redirect");
                    if (paths.size() >= 20000) throw std::runtime_error("Recovery tree entry limit exceeded");
                    paths.push_back(entry.path());
                }
            std::sort(paths.begin(), paths.end());
            // 폴더는 파일 내용뿐 아니라 상대 경로와 빈 폴더도 검증한다. 순회 순서 차이는 정렬로 제거한다.
            for (const auto& item : paths)
            {
                if (!IsLocalRecoveryPath(item)) throw std::runtime_error("Unsafe recovery content path");
                const bool directory = std::filesystem::is_directory(item);
                const auto name = item == path ? std::string(".") : item.lexically_relative(path).generic_string();
                const auto header = std::string(directory ? "D" : "F") + std::to_string(name.size()) + ":" + name + ":";
                if (!legacy) feed(header.data(), header.size());
                if (directory) continue;
                if (!std::filesystem::is_regular_file(item)) throw std::runtime_error("Unsupported recovery file type");
                const auto size = std::filesystem::file_size(item);
                const auto modified = std::filesystem::last_write_time(item);
                bytes += size;
                if (bytes > 8ull * 1024 * 1024 * 1024) throw std::runtime_error("Recovery content exceeds 8 GiB budget");
                const auto length = std::to_string(size) + ":";
                if (!legacy) feed(length.data(), length.size());
                std::ifstream input(item, std::ios::binary);
                if (!input) throw std::runtime_error("Cannot read recovery file");
                char buffer[65536];
                uintmax_t read = 0;
                while (input.read(buffer, sizeof(buffer)) || input.gcount())
                {
                    read += static_cast<uintmax_t>(input.gcount());
                    if (read > size) throw std::runtime_error("Recovery file grew during scan");
                    feed(buffer, static_cast<size_t>(input.gcount()));
                }
                if (!input.eof() || read != size || size != std::filesystem::file_size(item) ||
                    modified != std::filesystem::last_write_time(item)) throw std::runtime_error("Recovery file changed during scan");
            }
            return std::to_string(hash);
        }

        struct RecoveryCopy
        {
            std::filesystem::path Source, Destination;
            bool Directory;
            std::string Fingerprint;
        };

        std::vector<RecoveryCopy> PlanPartialDirectoryRecovery(const std::filesystem::path& original,
            const std::filesystem::path& backup)
        {
            if (!IsLocalRecoveryPath(original) || !IsLocalRecoveryPath(backup) ||
                !std::filesystem::is_directory(original) || !std::filesystem::is_directory(backup))
                throw std::runtime_error("Invalid partial directory recovery paths");
            size_t entries = 0;
            // 원본에 새 파일이 생겼거나 기존 내용이 바뀌었다면 자동 병합하지 않는다. 삭제된 부분만 복원할 수 있어야 한다.
            for (const auto& entry : std::filesystem::recursive_directory_iterator(original))
            {
                if (++entries > 20000 || !IsLocalRecoveryPath(entry.path()))
                    throw std::runtime_error("Partial recovery tree is unsafe or exceeds entry budget");
                const auto saved = backup / entry.path().lexically_relative(original);
                if (!IsLocalRecoveryPath(saved) || !std::filesystem::exists(saved) ||
                    entry.is_directory() != std::filesystem::is_directory(saved))
                    throw std::runtime_error("Partial recovery contains added or replaced entries");
                if (!entry.is_directory() && RecoveryFingerprint(entry.path()) != RecoveryFingerprint(saved))
                    throw std::runtime_error("Partial recovery contains edited files; originals preserved");
            }
            std::vector<RecoveryCopy> missing;
            entries = 0;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(backup))
            {
                if (++entries > 20000 || !IsLocalRecoveryPath(entry.path()))
                    throw std::runtime_error("Partial recovery backup is unsafe or exceeds entry budget");
                const auto destination = original / entry.path().lexically_relative(backup);
                if (!IsLocalRecoveryPath(destination)) throw std::runtime_error("Unsafe restore destination");
                if (!std::filesystem::exists(destination))
                    missing.push_back({entry.path(), destination, entry.is_directory(),
                        entry.is_directory() ? "" : RecoveryFingerprint(entry.path())});
            }
            std::sort(missing.begin(), missing.end(), [](const auto& a, const auto& b) { return a.Destination < b.Destination; });
            return missing;
        }

        void RestorePartialDirectory(const std::filesystem::path& original, const std::filesystem::path& backup,
            const std::string& expected)
        {
            if (RecoveryFingerprint(backup) != expected) throw std::runtime_error("Partial recovery backup changed");
            const auto missing = PlanPartialDirectoryRecovery(original, backup);
            for (const auto& file : missing)
            {
                if (!IsLocalRecoveryPath(file.Source) || !IsLocalRecoveryPath(file.Destination) ||
                    std::filesystem::exists(file.Destination)) throw std::runtime_error("Restore destination changed during recovery");
                if (file.Directory)
                {
                    if (!std::filesystem::create_directory(file.Destination)) throw std::runtime_error("Cannot restore missing directory");
                    continue;
                }
                // 직접 복사하다 종료되면 반쪽 파일이 원본 자리를 차지한다. 검증된 임시 파일만 rename으로 게시한다.
                const auto temporary = RecoveryRoot() / (std::to_string(std::random_device{}()) + "_" +
                    std::to_string(std::random_device{}()) + ".restore");
                if (!IsLocalRecoveryPath(temporary)) throw std::runtime_error("Unsafe temporary restore path");
                std::filesystem::copy_file(file.Source, temporary, std::filesystem::copy_options::none);
                if (RecoveryFingerprint(temporary) != file.Fingerprint)
                    throw std::runtime_error("Restore copy differs from validated backup; temporary retained");
                if (!IsLocalRecoveryPath(file.Destination) || std::filesystem::exists(file.Destination))
                    throw std::runtime_error("Restore destination appeared; temporary retained");
                std::filesystem::rename(temporary, file.Destination);
            }
            if (RecoveryFingerprint(original) != expected || RecoveryFingerprint(backup) != expected)
                throw std::runtime_error("Directory changed during recovery; journal and backup retained");
        }

#ifdef CC_PLATFORM_WINDOWS
        class LockedFileMove
        {
        public:
            ~LockedFileMove()
            {
                for (HANDLE handle : m_Files) CloseHandle(handle);
                for (const auto& entry : m_Parents) CloseHandle(entry.second);
            }
            LockedFileMove() = default;
            LockedFileMove(const LockedFileMove&) = delete;
            LockedFileMove& operator=(const LockedFileMove&) = delete;

            void Prepare(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& files)
            {
                if (!m_Files.empty() || files.empty() || files.size() > 3000)
                    throw std::runtime_error("Invalid locked file move batch");
                uint64_t total = 0;
                for (const auto& file : files)
                {
                    if (!IsLocalRecoveryPath(file.first) || !IsLocalRecoveryPath(file.second))
                        throw std::runtime_error("Unsafe locked move path");
                    HoldParent(std::filesystem::absolute(file.first).parent_path());
                    HoldParent(std::filesystem::absolute(file.second).parent_path());
                    // DELETE 권한을 미리 확보해야 잠금을 풀지 않고 같은 파일 핸들로 rename할 수 있다.
                    HANDLE handle = CreateFileW(file.first.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot lock move source: " + file.first.string());
                    try { m_Files.push_back(handle); }
                    catch (...) { CloseHandle(handle); throw; }
                    BY_HANDLE_FILE_INFORMATION info{};
                    if (!GetFileInformationByHandle(handle, &info) ||
                        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
                        throw std::runtime_error("Locked move requires regular files");
                    const uint64_t size = (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
                    if (size > 8ull * 1024 * 1024 * 1024 - total)
                        throw std::runtime_error("Locked move exceeds 8 GiB budget");
                    total += size;
                    uint64_t hash = 14695981039346656037ull;
                    const auto feed = [&](const char* data, size_t count)
                    {
                        for (size_t i = 0; i < count; ++i) { hash ^= static_cast<unsigned char>(data[i]); hash *= 1099511628211ull; }
                    };
                    // v2 복구 기록의 일반 파일 표현과 동일하다: 종류, 상대 이름 '.', 크기, 내용.
                    const auto prefix = std::string("F1:.:") + std::to_string(size) + ":";
                    feed(prefix.data(), prefix.size());
                    char buffer[65536];
                    uint64_t read = 0;
                    for (;;)
                    {
                        DWORD count = 0;
                        if (!ReadFile(handle, buffer, sizeof(buffer), &count, nullptr)) throw std::runtime_error("Locked move read failed");
                        if (!count) break;
                        read += count;
                        if (read > size) throw std::runtime_error("Locked move source grew");
                        feed(buffer, count);
                    }
                    BY_HANDLE_FILE_INFORMATION after{};
                    if (read != size || !GetFileInformationByHandle(handle, &after) ||
                        after.nFileSizeHigh != info.nFileSizeHigh || after.nFileSizeLow != info.nFileSizeLow ||
                        CompareFileTime(&after.ftLastWriteTime, &info.ftLastWriteTime) != 0)
                        throw std::runtime_error("Locked move source changed");
                    Fingerprints.push_back(std::to_string(hash));
                }
            }

            bool Rename(size_t index, const std::filesystem::path& destination) noexcept
            {
                try
                {
                    const auto absolute = std::filesystem::absolute(destination).lexically_normal();
                    const auto parent = m_Parents.find(absolute.parent_path());
                    if (index >= m_Files.size() || parent == m_Parents.end()) return false;
                    // 부모 핸들은 경로 교체 방지용으로 유지한다. Win32 rename에는 완전한 경로를 전달한다.
                    const auto name = absolute.native();
                    const size_t bytes = offsetof(FILE_RENAME_INFO, FileName) + (name.size() + 1) * sizeof(wchar_t);
                    std::vector<uint64_t> storage((bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
                    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
                    rename->ReplaceIfExists = FALSE;
                    rename->RootDirectory = nullptr;
                    rename->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
                    memcpy(rename->FileName, name.data(), rename->FileNameLength);
                    // 목적지에 파일이 새로 생겨도 덮어쓰지 않는다. 실패 시 원본 핸들은 그대로 유지된다.
                    return SetFileInformationByHandle(m_Files[index], FileRenameInfo, rename, static_cast<DWORD>(bytes)) != FALSE;
                }
                catch (...)
                {
                    // 경로/버퍼 준비 실패도 호출자의 역순 복구 경로로 보내야 앞선 이동이 방치되지 않는다.
                    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                    return false;
                }
            }
            std::vector<std::string> Fingerprints;

        private:
            void HoldParent(const std::filesystem::path& path)
            {
                const auto absolute = path.lexically_normal();
                if (m_Parents.count(absolute)) return;
                const auto parent = absolute.parent_path();
                if (parent != absolute && !parent.empty()) HoldParent(parent);
                HANDLE handle = CreateFileW(absolute.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot lock move parent directory");
                BY_HANDLE_FILE_INFORMATION info{};
                if (!GetFileInformationByHandle(handle, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                    (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                {
                    CloseHandle(handle);
                    throw std::runtime_error("Invalid move parent directory");
                }
                try { m_Parents.emplace(absolute, handle); }
                catch (...) { CloseHandle(handle); throw; }
            }
            std::vector<HANDLE> m_Files;
            std::map<std::filesystem::path, HANDLE> m_Parents;
        };
#endif

        std::filesystem::path WriteMoveJournal(
            const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& files,
            const std::string& kind = "Move", const std::filesystem::path& existing = {},
            const std::vector<std::string>* lockedFingerprints = nullptr)
        {
            if (lockedFingerprints && (kind != "Move" || lockedFingerprints->size() != files.size()))
                throw std::runtime_error("Invalid locked move fingerprints");
            if (!IsLocalRecoveryPath(RecoveryRoot())) throw std::runtime_error("Unsafe recovery directory");
            std::filesystem::create_directories(RecoveryRoot());
            nlohmann::json data = {{"Version", 2}, {"Kind", kind}, {"Project", std::filesystem::current_path().generic_string()},
                {"Files", nlohmann::json::array()}};
            for (const auto& file : files)
            {
                if (!IsLocalRecoveryPath(file.first) || !IsLocalRecoveryPath(file.second))
                    throw std::runtime_error("Asset move is outside the project or crosses a reparse point");
                const bool directory = std::filesystem::is_directory(file.first);
                data["Files"].push_back({{"From", std::filesystem::absolute(file.first).generic_string()},
                    {"To", std::filesystem::absolute(file.second).generic_string()}, {"Directory", directory},
                    {"Fingerprint", lockedFingerprints ? lockedFingerprints->at(data["Files"].size()) : RecoveryFingerprint(file.first)}});
                if (kind == "DeleteBackup" && std::filesystem::exists(file.second) &&
                    data["Files"].back().at("Fingerprint") != RecoveryFingerprint(file.second))
                    throw std::runtime_error("Deletion backup changed during journal preparation");
            }
            const auto name = std::string(kind == "DeleteBackup" ? "1_delete_" : "0_move_") +
                std::to_string(std::random_device{}()) + "_" + std::to_string(std::random_device{}());
            const auto journal = existing.empty() ? RecoveryRoot() / (name + ".json") : existing;
            if (!IsLocalRecoveryPath(journal) || journal.parent_path() != RecoveryRoot() || journal.extension() != ".json")
                throw std::runtime_error("Invalid recovery update path");
            const auto temporary = RecoveryRoot() / (name + ".tmp");
            const auto bytes = data.dump(2);
            if (bytes.size() > 1024 * 1024 || files.empty() || files.size() > 3000)
                throw std::runtime_error("Recovery journal budget exceeded");
#ifdef CC_PLATFORM_WINDOWS
            // 기록을 디스크에 밀어낸 뒤에만 첫 rename을 시작한다. 종료 시 마지막 로그가 없어도 복구 위치를 알 수 있다.
            HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create move recovery journal");
            DWORD written = 0;
            const bool saved = WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                written == bytes.size() && FlushFileBuffers(handle);
            CloseHandle(handle);
            if (!saved) throw std::runtime_error("Cannot flush move recovery journal");
            if (!MoveFileExW(temporary.c_str(), journal.c_str(), MOVEFILE_WRITE_THROUGH |
                (existing.empty() ? 0 : MOVEFILE_REPLACE_EXISTING))) throw std::runtime_error("Cannot publish recovery journal");
#else
            std::ofstream output(temporary, std::ios::binary);
            output << bytes;
            output.flush();
            if (!output) throw std::runtime_error("Cannot save move recovery journal");
            output.close();
            std::filesystem::rename(temporary, journal);
#endif
            return journal;
        }

        bool TryReadJsonFile(const std::filesystem::path& path, nlohmann::json& data)
        {
            std::ifstream in(path);
            if (!in.is_open())
                return false;

            try
            {
                in >> data;
            }
            catch (...)
            {
                return false;
            }

            return true;
        }

        bool TryWriteJsonFile(const std::filesystem::path& path, const nlohmann::json& data)
        {
            std::ofstream out(path);
            if (!out.is_open())
                return false;

            out << data.dump(4);
            return true;
        }

        std::string GetJsonString(const nlohmann::json& object, const char* key)
        {
            if (!object.is_object() || !object.contains(key) || !object[key].is_string())
                return "";

            return object[key].get<std::string>();
        }

        bool IsSamePathText(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            if (a.empty() || b.empty())
                return false;

            std::error_code ec;
            auto aCanonical = std::filesystem::weakly_canonical(a, ec);
            if (ec)
            {
                ec.clear();
                aCanonical = std::filesystem::absolute(a, ec);
            }

            ec.clear();
            auto bCanonical = std::filesystem::weakly_canonical(b, ec);
            if (ec)
            {
                ec.clear();
                bCanonical = std::filesystem::absolute(b, ec);
            }

            return aCanonical.generic_string() == bCanonical.generic_string();
        }

        std::string ToStoredAssetPath(const std::filesystem::path& path)
        {
            return MakePortablePath(path).generic_string();
        }

        void RecordAssetPathRedirect(const std::filesystem::path& from, const std::filesystem::path& to)
        {
            if (from.empty() || to.empty())
                return;

            // Rename/Move 직후에는 저장 파일이 아직 예전 경로만 들고 있을 수 있다.
            // 짧은 이동 기록을 남겨두면 GUID가 없는 구버전 참조도 Missing이 아니라 새 경로로 복구할 수 있다.
            s_RecentAssetPathRedirects[NormalizeKey(from)] = to;
            if (s_RecentAssetPathRedirects.size() > 256)
                s_RecentAssetPathRedirects.clear();
        }

        std::filesystem::path ResolveRecentAssetRedirect(const std::filesystem::path& storedPath)
        {
            auto it = s_RecentAssetPathRedirects.find(NormalizeKey(storedPath));
            if (it == s_RecentAssetPathRedirects.end())
                return {};

            std::error_code ec;
            if (!std::filesystem::exists(it->second, ec) || ec)
                return {};

            return it->second;
        }

        void AddReferenceIssue(
            AssetReferenceValidationReport& report,
            const std::filesystem::path& sourceFile,
            const std::string& jsonLocation,
            const std::string& referenceKind,
            const std::string& guid,
            const std::string& storedPath,
            const std::string& resolvedPath,
            const std::string& message,
            bool repaired)
        {
            AssetReferenceIssue issue;
            issue.SourceFile = sourceFile;
            issue.JsonLocation = jsonLocation;
            issue.ReferenceKind = referenceKind;
            issue.Guid = guid;
            issue.StoredPath = storedPath;
            issue.ResolvedPath = resolvedPath;
            issue.Message = message;
            issue.Repaired = repaired;
            report.Issues.push_back(issue);

            if (repaired)
                ++report.RepairedReferences;
            else
                ++report.MissingReferences;
        }

        void ValidateGuidPathPair(
            nlohmann::json& object,
            const char* guidKey,
            const char* pathKey,
            AssetKind expectedKind,
            const std::filesystem::path& sourceFile,
            const std::string& jsonLocation,
            const std::string& referenceKind,
            bool repairFiles,
            AssetReferenceValidationReport& report)
        {
            if (!object.is_object())
                return;

            const bool hasGuid = object.contains(guidKey) && object[guidKey].is_string() && !object[guidKey].get<std::string>().empty();
            const bool hasPath = object.contains(pathKey) && object[pathKey].is_string() && !object[pathKey].get<std::string>().empty();
            if (!hasGuid && !hasPath)
                return;

            ++report.ReferencesChecked;

            std::string guid = GetJsonString(object, guidKey);
            std::string storedPathText = GetJsonString(object, pathKey);
            std::filesystem::path resolvedPath;

            if (!guid.empty())
                resolvedPath = AssetDatabase::GetPathFromGuid(guid);

            if (!resolvedPath.empty() && AssetDatabase::GetAssetKind(resolvedPath) == expectedKind)
            {
                std::string resolvedText = ToStoredAssetPath(resolvedPath);
                if (!storedPathText.empty() && !IsSamePathText(storedPathText, resolvedPath))
                {
                    // GUID가 살아 있으면 그 GUID가 원본이다. 저장된 경로는 표시용 fallback이므로 현재 위치로 조용히 맞춘다.
                    if (repairFiles)
                        object[pathKey] = resolvedText;

                    AddReferenceIssue(
                        report,
                        sourceFile,
                        jsonLocation,
                        referenceKind,
                        guid,
                        storedPathText,
                        resolvedText,
                        "Path repaired from GUID.",
                        true);
                }
                else if (storedPathText.empty() && repairFiles)
                {
                    object[pathKey] = resolvedText;
                    AddReferenceIssue(
                        report,
                        sourceFile,
                        jsonLocation,
                        referenceKind,
                        guid,
                        storedPathText,
                        resolvedText,
                        "Missing fallback path filled from GUID.",
                        true);
                }

                return;
            }

            if (!storedPathText.empty())
            {
                std::filesystem::path storedPath = storedPathText;
                std::error_code ec;
                if (std::filesystem::exists(storedPath, ec) && !ec && AssetDatabase::GetAssetKind(storedPath) == expectedKind)
                {
                    std::string recoveredGuid = AssetDatabase::GetGuidFromPath(storedPath);
                    if (!recoveredGuid.empty() && recoveredGuid != guid)
                    {
                        // 구버전 파일처럼 GUID가 없거나 틀린 경우에는 살아 있는 경로에서 meta를 다시 읽어 GUID를 채운다.
                        if (repairFiles)
                            object[guidKey] = recoveredGuid;

                        AddReferenceIssue(
                            report,
                            sourceFile,
                            jsonLocation,
                            referenceKind,
                            guid,
                            storedPathText,
                            ToStoredAssetPath(storedPath),
                            "GUID repaired from fallback path.",
                            true);
                        return;
                    }

                    // GUID 캐시에 아직 안 올라온 첫 스캔 상태라도, 저장 경로가 살아 있고
                    // meta의 GUID가 같으면 정상 참조다. 여기서 끝내지 않으면 정상 파일을 Missing으로 오판한다.
                    if (guid.empty() || recoveredGuid.empty() || recoveredGuid == guid)
                        return;
                }

                std::filesystem::path redirectedPath = ResolveRecentAssetRedirect(storedPath);
                if (!redirectedPath.empty() && AssetDatabase::GetAssetKind(redirectedPath) == expectedKind)
                {
                    std::string redirectedText = ToStoredAssetPath(redirectedPath);
                    std::string redirectedGuid = AssetDatabase::GetGuidFromPath(redirectedPath);
                    if (repairFiles)
                    {
                        object[pathKey] = redirectedText;
                        if (!redirectedGuid.empty())
                            object[guidKey] = redirectedGuid;
                    }

                    AddReferenceIssue(
                        report,
                        sourceFile,
                        jsonLocation,
                        referenceKind,
                        guid,
                        storedPathText,
                        redirectedText,
                        "Path repaired from recent asset rename or move.",
                        true);
                    return;
                }
            }

            AddReferenceIssue(
                report,
                sourceFile,
                jsonLocation,
                referenceKind,
                guid,
                storedPathText,
                "",
                "Missing asset reference.",
                false);
        }

        void ValidateSceneOrPrefabObject(
            nlohmann::json& object,
            const std::filesystem::path& sourceFile,
            const std::string& jsonLocation,
            bool repairFiles,
            AssetReferenceValidationReport& report)
        {
            if (!object.is_object())
                return;

            if (object.contains("MeshComponent") && object["MeshComponent"].is_object())
            {
                ValidateGuidPathPair(
                    object["MeshComponent"],
                    "AlbedoGuid",
                    "AlbedoPath",
                    AssetKind::Texture,
                    sourceFile,
                    jsonLocation + "/MeshComponent",
                    "Texture",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    object["MeshComponent"],
                    "MaterialGuid",
                    "MaterialPath",
                    AssetKind::Material,
                    sourceFile,
                    jsonLocation + "/MeshComponent",
                    "Material",
                    repairFiles,
                    report);

                if (object["MeshComponent"].contains("MaterialSlots") && object["MeshComponent"]["MaterialSlots"].is_array())
                {
                    auto& slots = object["MeshComponent"]["MaterialSlots"];
                    for (size_t i = 0; i < slots.size(); ++i)
                    {
                        if (!slots[i].is_object())
                            continue;

                        // MaterialSlots는 새 저장 방식이다. 슬롯마다 GUID/Path를 검사해야
                        // FBX 하위 메시나 프리팹의 Element 참조도 자동 복구 대상에 들어간다.
                        ValidateGuidPathPair(
                            slots[i],
                            "MaterialGuid",
                            "MaterialPath",
                            AssetKind::Material,
                            sourceFile,
                            jsonLocation + "/MeshComponent/MaterialSlots[" + std::to_string(i) + "]",
                            "Material Slot",
                            repairFiles,
                            report);
                    }
                }
            }

            if (object.contains("ModelComponent") && object["ModelComponent"].is_object())
            {
                ValidateGuidPathPair(
                    object["ModelComponent"],
                    "Guid",
                    "Path",
                    AssetKind::Model,
                    sourceFile,
                    jsonLocation + "/ModelComponent",
                    "Model",
                    repairFiles,
                    report);
            }

            if (object.contains("AnimatorComponent") && object["AnimatorComponent"].is_object())
            {
                ValidateGuidPathPair(
                    object["AnimatorComponent"],
                    "ControllerGuid",
                    "ControllerPath",
                    AssetKind::AnimatorController,
                    sourceFile,
                    jsonLocation + "/AnimatorComponent",
                    "Animator Controller",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    object["AnimatorComponent"],
                    "SourceGuid",
                    "SourcePath",
                    AssetKind::Model,
                    sourceFile,
                    jsonLocation + "/AnimatorComponent",
                    "Animator Source",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    object["AnimatorComponent"],
                    "AvatarGuid",
                    "AvatarPath",
                    AssetKind::Avatar,
                    sourceFile,
                    jsonLocation + "/AnimatorComponent",
                    "Animator Avatar",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    object["AnimatorComponent"],
                    "SourceAvatarGuid",
                    "SourceAvatarPath",
                    AssetKind::Avatar,
                    sourceFile,
                    jsonLocation + "/AnimatorComponent",
                    "Animator Source Avatar",
                    repairFiles,
                    report);
            }

            if (object.contains("AudioComponent") && object["AudioComponent"].is_object())
            {
                ValidateGuidPathPair(
                    object["AudioComponent"],
                    "AudioGuid",
                    "AudioPath",
                    AssetKind::Audio,
                    sourceFile,
                    jsonLocation + "/AudioComponent",
                    "Audio Clip",
                    repairFiles,
                    report);
            }

            if (object.contains("Material") && object["Material"].is_object())
            {
                ValidateGuidPathPair(
                    object["Material"],
                    "ShaderGuid",
                    "ShaderPath",
                    AssetKind::Shader,
                    sourceFile,
                    jsonLocation + "/Material",
                    "Material Shader",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    object["Material"],
                    "AlbedoTextureGuid",
                    "AlbedoTexturePath",
                    AssetKind::Texture,
                    sourceFile,
                    jsonLocation + "/Material",
                    "Material Texture",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    object["Material"],
                    "NormalTextureGuid",
                    "NormalTexturePath",
                    AssetKind::Texture,
                    sourceFile,
                    jsonLocation + "/Material",
                    "Material Normal",
                    repairFiles,
                    report);
            }

            for (auto& [key, value] : object.items())
            {
                // 재임포트 비교 기준은 현재 참조 복구로 변경하면 안 된다.
                if (key == "ImportRecord") continue;
                std::string childLocation = jsonLocation + "/" + key;
                if (value.is_object())
                    ValidateSceneOrPrefabObject(value, sourceFile, childLocation, repairFiles, report);
                else if (value.is_array())
                {
                    for (size_t i = 0; i < value.size(); ++i)
                    {
                        if (value[i].is_object())
                            ValidateSceneOrPrefabObject(value[i], sourceFile, childLocation + "[" + std::to_string(i) + "]", repairFiles, report);
                    }
                }
            }
        }

        bool ValidateReferenceFile(const std::filesystem::path& filePath, bool repairFiles, AssetReferenceValidationReport& report)
        {
            nlohmann::json data;
            if (!TryReadJsonFile(filePath, data))
                return false;

            ++report.FilesScanned;
            size_t previousIssues = report.Issues.size();

            std::string extension = filePath.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(),
                [](unsigned char c) { return (char)std::tolower(c); });
            if (extension == ".ccproject")
            {
                ValidateGuidPathPair(
                    data,
                    "StartSceneGuid",
                    "StartScenePath",
                    AssetKind::Scene,
                    filePath,
                    "/ProjectSettings",
                    "StartScene",
                    repairFiles,
                    report);
            }
            else if (extension == ".ccanimcontroller")
            {
                ValidateGuidPathPair(
                    data,
                    "SourceGuid",
                    "SourcePath",
                    AssetKind::Model,
                    filePath,
                    "/AnimatorController",
                    "Animator Source",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    data,
                    "AvatarGuid",
                    "AvatarPath",
                    AssetKind::Avatar,
                    filePath,
                    "/AnimatorController",
                    "Animator Avatar",
                    repairFiles,
                    report);

                ValidateGuidPathPair(
                    data,
                    "SourceAvatarGuid",
                    "SourceAvatarPath",
                    AssetKind::Avatar,
                    filePath,
                    "/AnimatorController",
                    "Animator Source Avatar",
                    repairFiles,
                    report);

                ValidateSceneOrPrefabObject(data, filePath, "", repairFiles, report);
            }
            else if (extension == ".ccavatar")
            {
                ValidateGuidPathPair(
                    data,
                    "SourceModelGuid",
                    "SourceModelPath",
                    AssetKind::Model,
                    filePath,
                    "/Avatar",
                    "Avatar Source Model",
                    repairFiles,
                    report);
            }
            else
            {
                ValidateSceneOrPrefabObject(data, filePath, "", repairFiles, report);
            }

            bool hasNewRepair = false;
            for (size_t i = previousIssues; i < report.Issues.size(); ++i)
            {
                if (report.Issues[i].Repaired)
                {
                    hasNewRepair = true;
                    break;
                }
            }

            if (repairFiles && hasNewRepair)
                return TryWriteJsonFile(filePath, data);

            return true;
        }

        void LogValidationReport(const AssetReferenceValidationReport& report, bool logCleanReport)
        {
            if (logCleanReport || report.RepairedReferences > 0 || report.MissingReferences > 0)
            {
                ConsoleLog::Info(
                    "Asset reference validation: " +
                    std::to_string(report.FilesScanned) + " files, " +
                    std::to_string(report.ReferencesChecked) + " references, " +
                    std::to_string(report.RepairedReferences) + " repaired, " +
                    std::to_string(report.MissingReferences) + " missing.");
            }

            for (const AssetReferenceIssue& issue : report.Issues)
            {
                std::string prefix = issue.Repaired ? "Repaired asset reference: " : "Missing asset reference: ";
                std::string detail = prefix + issue.ReferenceKind + " in " + issue.SourceFile.string();
                if (!issue.JsonLocation.empty())
                    detail += " at " + issue.JsonLocation;
                if (!issue.Guid.empty())
                    detail += " guid=" + issue.Guid;
                if (!issue.StoredPath.empty())
                    detail += " path=" + issue.StoredPath;
                if (!issue.ResolvedPath.empty())
                    detail += " -> " + issue.ResolvedPath;

                if (issue.Repaired)
                    ConsoleLog::Info(detail);
                else
                    ConsoleLog::Error(detail);
            }
        }
    }

    void AssetDatabase::Scan(const std::filesystem::path& rootDirectory)
    {
        static bool recoveryWarningShown = false;
        if (!GetPendingAssetRecoveryJournals().empty())
        {
            // 중간 이동의 meta를 고아 파일로 오인해 복구하기 전에 GUID를 새로 발급하지 않는다.
            if (!recoveryWarningShown)
                ConsoleLog::Warning("Asset recovery journals found. Scan deferred; use Asset Browser > Recover Asset Operations.");
            recoveryWarningShown = true;
            return;
        }
        recoveryWarningShown = false;
        s_GuidToMetadata.clear();
        s_PathToGuid.clear();
        s_LastScanRoot = rootDirectory;
        s_HasScanned = false;

        std::error_code ec;
        if (!std::filesystem::exists(rootDirectory, ec) || ec)
            return;

        s_LastOrphanMetas.clear();

        std::vector<OrphanMetaFile> orphanMetas;

        // 먼저 고아 meta를 모은다. asset은 없고 meta만 남은 경우, 뒤에서 같은 해시의 새 파일과 다시 연결한다.
        std::filesystem::recursive_directory_iterator metaIt(
            rootDirectory,
            std::filesystem::directory_options::skip_permission_denied,
            ec);
        std::filesystem::recursive_directory_iterator end;

        while (!ec && metaIt != end)
        {
            const auto entryPath = metaIt->path();
            if (metaIt->is_regular_file(ec) && !ec && entryPath.extension() == ".meta")
            {
                AssetMetadata metadata;
                if (ReadMetaFile(entryPath, metadata))
                {
                    std::filesystem::path source = metadata.SourcePath;
                    if (!std::filesystem::exists(source, ec) || ec)
                    {
                        ec.clear();
                        orphanMetas.push_back({ metadata, entryPath });
                    }
                }
            }
            ec.clear();
            metaIt.increment(ec);
        }

        ec.clear();

        // 에디터가 프로젝트 에셋을 볼 때마다 sidecar meta를 맞춘다.
        // 그래서 저장 파일은 경로 대신 GUID를 우선 믿을 수 있다.
        std::filesystem::recursive_directory_iterator it(
            rootDirectory,
            std::filesystem::directory_options::skip_permission_denied,
            ec);

        while (!ec && it != end)
        {
            const auto entryPath = it->path();

            if (!it->is_regular_file(ec) || ec)
            {
                ec.clear();
                it.increment(ec);
                continue;
            }

            if (entryPath.extension() == ".meta")
            {
                it.increment(ec);
                continue;
            }

            if (GetAssetKind(entryPath) == AssetKind::Unknown)
            {
                it.increment(ec);
                continue;
            }

            if (!std::filesystem::exists(GetMetaPath(entryPath), ec) || ec)
            {
                ec.clear();
                TryAdoptOrphanMeta(entryPath, orphanMetas);
            }

            EnsureMetaFile(entryPath);
            it.increment(ec);
        }

        uint32_t removedOrphanMetas = 0;
        for (const OrphanMetaFile& orphan : orphanMetas)
        {
            std::error_code orphanEc;
            if (!std::filesystem::exists(orphan.MetaPath, orphanEc) || orphanEc)
                continue;

            // Missing 로그와 검증 리포트에 남긴 뒤 meta를 지운다.
            // 순서를 반대로 하면 사용자는 무슨 파일이 사라졌는지 확인할 수 없고,
            // 리포트도 빈 상태가 되므로 반드시 기록을 먼저 만든다.
            s_LastOrphanMetas.push_back(orphan);
            std::string orphanKey = NormalizeKey(orphan.MetaPath);
            if (s_LoggedOrphanMetaKeys.insert(orphanKey).second)
            {
                ConsoleLog::Error(
                    "Missing asset file for meta: " +
                    orphan.MetaPath.string() +
                    " source=" +
                    orphan.Metadata.SourcePath.string());
            }

            std::error_code removeEc;
            std::filesystem::remove(orphan.MetaPath, removeEc);
            if (removeEc)
            {
                ConsoleLog::Warning("Failed to remove missing asset meta: " + orphan.MetaPath.string());
                continue;
            }

            ++removedOrphanMetas;
            s_LoggedOrphanMetaKeys.erase(orphanKey);
        }

        if (removedOrphanMetas > 0)
            ConsoleLog::Info("Removed " + std::to_string(removedOrphanMetas) + " missing asset meta file(s).");

        // 전체 스캔을 마친 뒤에는 캐시가 현재 디스크 상태를 대표한다.
        // 이후 UI는 이 캐시를 읽고, 파일 작업이 생길 때만 다시 더럽다고 표시한다.
        s_HasScanned = true;
        s_IsDirty = false;
    }

    void AssetDatabase::ScanIfNeeded(const std::filesystem::path& rootDirectory)
    {
        std::string requestedRoot = NormalizeKey(rootDirectory);
        std::string currentRoot = NormalizeKey(s_LastScanRoot);

        if (!s_HasScanned || s_IsDirty || requestedRoot != currentRoot)
        {
            Scan(rootDirectory);
        }
    }

    bool AssetDatabase::LoadRuntimeManifest(const std::filesystem::path& manifestPath, std::string& error)
    {
        std::ifstream input(manifestPath);
        if (!input.is_open())
        {
            error = "Runtime asset manifest not found: " + manifestPath.string();
            return false;
        }

        nlohmann::json manifest;
        try
        {
            input >> manifest;
        }
        catch (const std::exception& exception)
        {
            error = "Runtime asset manifest parse failed: " + std::string(exception.what());
            return false;
        }

        const uint32_t manifestVersion = manifest.value("Version", 0u);
        if ((manifestVersion != 1u && manifestVersion != 2u) ||
            !manifest.contains("Assets") || !manifest["Assets"].is_array())
        {
            error = "Unsupported or malformed runtime asset manifest.";
            return false;
        }

        std::error_code ec;
        const auto contentRoot = std::filesystem::absolute(manifestPath.parent_path(), ec).lexically_normal();
        if (ec)
        {
            error = "Failed to resolve runtime content root: " + ec.message();
            return false;
        }

        std::unordered_map<std::string, AssetMetadata> guidToMetadata;
        std::unordered_map<std::string, std::string> pathToGuid;
        std::unordered_map<std::string, std::filesystem::path> addressToPath;
        for (const auto& entry : manifest["Assets"])
        {
            if (!entry.is_object())
                continue;

            const std::string guid = entry.value("Guid", "");
            const std::filesystem::path storedPath = entry.value("Path", "");
            const AssetKind kind = AssetKindFromString(entry.value("Type", "Unknown"));
            if (storedPath.empty() || storedPath.is_absolute())
            {
                error = "Runtime asset manifest contains an invalid asset path.";
                return false;
            }

            const auto sourcePath = (contentRoot / storedPath).lexically_normal();
            // 배포 Manifest 검증은 파일 존재 여부와 분리한다. std::filesystem::relative는
            // 경로를 실제로 조회해 샌드박스/다른 드라이브에서 정상 경로도 실패할 수 있다.
            const auto relative = sourcePath.lexically_relative(contentRoot);
            bool escapesContentRoot = relative.empty() || relative.is_absolute();
            if (!escapesContentRoot)
            {
                for (const auto& part : relative)
                {
                    if (part == "..")
                    {
                        escapesContentRoot = true;
                        break;
                    }
                }
            }
            if (escapesContentRoot)
            {
                error = "Runtime asset path escapes ContentRoot: " + storedPath.generic_string();
                return false;
            }
            if ((!std::filesystem::is_regular_file(sourcePath, ec) || ec) && kind != AssetKind::Shader)
            {
                error = "Runtime asset is missing: " + sourcePath.string();
                return false;
            }

            if (entry.contains("Addresses") && entry["Addresses"].is_array())
            {
                for (const auto& addressValue : entry["Addresses"])
                {
                    if (!addressValue.is_string())
                        continue;
                    const std::string address = NormalizeKey(addressValue.get<std::string>());
                    if (address.empty())
                        continue;
                    auto [addressIterator, addressInserted] = addressToPath.emplace(address, sourcePath);
                    if (!addressInserted && NormalizeKey(addressIterator->second) != NormalizeKey(sourcePath))
                    {
                        error = "Runtime asset manifest contains duplicate address: " + address;
                        return false;
                    }
                }
            }

            if (guid.empty())
                continue;

            AssetMetadata metadata;
            metadata.Guid = guid;
            metadata.Type = kind;
            metadata.SourcePath = sourcePath;
            auto [iterator, inserted] = guidToMetadata.emplace(guid, metadata);
            if (!inserted && NormalizeKey(iterator->second.SourcePath) != NormalizeKey(sourcePath))
            {
                error = "Runtime asset manifest contains duplicate GUID: " + guid;
                return false;
            }
            pathToGuid[NormalizeKey(sourcePath)] = guid;
        }

        s_GuidToMetadata = std::move(guidToMetadata);
        s_PathToGuid = std::move(pathToGuid);
        s_AddressToPath = std::move(addressToPath);
        s_LastScanRoot = contentRoot / "assets";
        s_HasScanned = true;
        s_IsDirty = false;
        error.clear();
        return true;
    }

    void AssetDatabase::Shutdown()
    {
        // 에셋 DB는 실행 중에는 계속 유지되는 캐시다.
        // 종료 직전에는 직접 비워야 메모리 검사에서 정상 캐시가 누수로 남지 않는다.
        std::unordered_map<std::string, AssetMetadata>().swap(s_GuidToMetadata);
        std::unordered_map<std::string, std::string>().swap(s_PathToGuid);
        std::unordered_map<std::string, std::filesystem::path>().swap(s_RecentAssetPathRedirects);
        std::unordered_map<std::string, std::filesystem::path>().swap(s_AddressToPath);
        std::vector<OrphanMetaFile>().swap(s_LastOrphanMetas);
        std::unordered_set<std::string>().swap(s_LoggedOrphanMetaKeys);
        s_LastScanRoot = "assets";
        s_HasScanned = false;
        s_IsDirty = true;
    }

    void AssetDatabase::MarkDirty(const std::filesystem::path& rootDirectory)
    {
        if (!rootDirectory.empty())
            s_LastScanRoot = rootDirectory;

        // 파일 감시자가 없는 현재 구조에서는 에셋 생성/삭제/이동 코드가 직접 호출한다.
        // 더럽다고만 표시하면 다음 조회 시점에 한 번만 전체 스캔한다.
        s_IsDirty = true;
    }

    std::string AssetDatabase::GetGuidFromPath(const std::filesystem::path& assetPath)
    {
        if (GetAssetKind(assetPath) == AssetKind::Unknown)
            return "";

        EnsureMetaFile(assetPath);

        auto it = s_PathToGuid.find(NormalizeKey(assetPath));
        if (it != s_PathToGuid.end())
            return it->second;

        AssetMetadata metadata;
        if (ReadMetaFile(GetMetaPath(assetPath), metadata))
        {
            metadata.SourcePath = assetPath;
            RegisterMetadata(metadata);
            return metadata.Guid;
        }

        return "";
    }

    std::filesystem::path AssetDatabase::GetPathFromGuid(const std::string& guid)
    {
        if (guid.empty())
            return {};

        auto it = s_GuidToMetadata.find(guid);
        if (it == s_GuidToMetadata.end())
        {
            // 씬 로드가 에셋 브라우저보다 먼저 일어날 수 있어 마지막 에셋 루트를 한 번 훑는다.
            // 프로젝트마다 에셋 루트가 다를 수 있으므로 하드코딩한 경로보다 마지막 스캔 위치를 우선한다.
            ScanIfNeeded(s_LastScanRoot.empty() ? std::filesystem::path("assets") : s_LastScanRoot);
            it = s_GuidToMetadata.find(guid);
        }

        if (it == s_GuidToMetadata.end())
            return {};

        return it->second.SourcePath;
    }

    std::vector<std::filesystem::path> AssetDatabase::GetAssetPaths(AssetKind kind)
    {
        // 호출자가 순회하는 중 meta 등록이 일어나도 무효화되지 않도록 경로 복사본을 돌려준다.
        const auto root = s_LastScanRoot.empty() ? std::filesystem::path("assets") : s_LastScanRoot;
        ScanIfNeeded(root);
        std::vector<std::filesystem::path> paths;
        for (const auto& [guid, metadata] : s_GuidToMetadata)
            if (metadata.Type == kind) paths.push_back(metadata.SourcePath);
        std::sort(paths.begin(), paths.end());
        return paths;
    }

    std::filesystem::path AssetDatabase::GetPathFromAddress(const std::string& address)
    {
        if (address.empty())
            return {};

        // 주소는 배포 위치와 무관한 논리 키다. 대소문자와 역슬래시 차이 때문에
        // 같은 에셋이 서로 다른 키가 되지 않도록 경로 캐시와 같은 규칙으로 정규화한다.
        const auto found = s_AddressToPath.find(NormalizeKey(address));
        return found == s_AddressToPath.end() ? std::filesystem::path{} : found->second;
    }

    AssetKind AssetDatabase::GetAssetKind(const std::filesystem::path& assetPath)
    {
        std::string extension = assetPath.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return (char)std::tolower(c); });

        if (extension == ".ccscene") return AssetKind::Scene;
        if (extension == ".ccprefab") return AssetKind::Prefab;
        if (extension == ".ccmat") return AssetKind::Material;
        if (extension == ".hlsl" || extension == ".ccshader") return AssetKind::Shader;
        if (extension == ".ccvshader") return AssetKind::VisualShader;
        if (extension == ".ccanimcontroller") return AssetKind::AnimatorController;
        if (extension == ".ccavatar") return AssetKind::Avatar;
        if (extension == ".fbx" || extension == ".obj" || extension == ".gltf" || extension == ".glb") return AssetKind::Model;
        if (extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".tga") return AssetKind::Texture;
        if (extension == ".wav" || extension == ".ogg" || extension == ".mp3" || extension == ".flac") return AssetKind::Audio;
        if (extension == ".cs") return AssetKind::Script;
        return AssetKind::Unknown;
    }

    std::filesystem::path AssetDatabase::GetMetaPath(const std::filesystem::path& assetPath)
    {
        return assetPath.string() + ".meta";
    }

    bool AssetDatabase::EnsureMetaFile(const std::filesystem::path& assetPath)
    {
        AssetKind kind = GetAssetKind(assetPath);
        std::error_code ec;
        if (kind == AssetKind::Unknown || !std::filesystem::exists(assetPath, ec) || ec)
            return false;

        AssetMetadata metadata;
        const auto metaPath = GetMetaPath(assetPath);
        bool hasReadableMeta = false;
        const bool metaExists = std::filesystem::exists(metaPath, ec);
        if (ec)
        {
            ConsoleLog::Error("Metadata access failed; GUID unchanged: " + metaPath.string());
            return false;
        }
        if (metaExists)
        {
            if (!ReadMetaFile(metaPath, metadata))
            {
                // 손상된 meta를 새 GUID로 덮으면 기존 씬의 참조가 끊어진다. 복구 전까지 원본을 보존한다.
                ConsoleLog::Error("Metadata is unreadable; automatic GUID replacement refused: " + metaPath.string());
                return false;
            }
            else
                hasReadableMeta = true;
        }
        else
        {
            metadata.Guid = GenerateGuid();
        }

        // 복사된 에셋은 meta까지 같이 복사되어 GUID가 겹칠 수 있다.
        // 같은 GUID가 이미 다른 파일에 등록되어 있으면 새 에셋으로 보고 GUID를 다시 만든다.
        if (IsGuidUsedByAnotherAsset(metadata.Guid, assetPath))
            metadata.Guid = GenerateGuid();

        // 파일을 옮겨도 meta의 GUID는 유지하고, 현재 위치만 갱신한다.
        AssetMetadata updatedMetadata = metadata;
        updatedMetadata.Type = kind;
        updatedMetadata.SourcePath = assetPath;
        updatedMetadata.Importer = GetImporterForKind(kind);
        updatedMetadata.Version = GetImporterVersionForKind(kind);

        // meta가 원본보다 최신이면 이전 해시를 그대로 믿는다.
        // 큰 텍스처나 FBX를 매 스캔마다 다시 읽으면 에디터 입력이 순간적으로 멈춘다.
        if (hasReadableMeta && !metadata.FileHash.empty() && IsMetaFreshForAsset(assetPath, metaPath))
            updatedMetadata.FileHash = metadata.FileHash;
        else
            updatedMetadata.FileHash = CalculateFileHash(assetPath);

        if (!hasReadableMeta || !IsSameMetadata(metadata, updatedMetadata))
        {
            if (!WriteMetaFile(updatedMetadata))
                return false;
        }

        RegisterMetadata(updatedMetadata);
        return true;
    }

    AssetImportResult AssetDatabase::ReimportAsset(const std::filesystem::path& assetPath, bool force)
    {
        AssetImportResult result;
        result.SourcePath = assetPath;
        result.Type = GetAssetKind(assetPath);

        if (result.Type == AssetKind::Unknown)
        {
            result.Message = "Unsupported asset type: " + assetPath.string();
            ConsoleLog::Warning(result.Message);
            return result;
        }

        std::error_code ec;
        if (!std::filesystem::exists(assetPath, ec) || ec)
        {
            result.SourceMissing = true;
            result.Message = "Reimport failed. Source file is missing: " + assetPath.string();
            ConsoleLog::Error(result.Message);
            return result;
        }

        AssetMetadata previousMetadata;
        const std::filesystem::path metaPath = GetMetaPath(assetPath);
        ec.clear();
        const bool metaExists = std::filesystem::exists(metaPath, ec);
        if (ec || (metaExists && !ReadMetaFile(metaPath, previousMetadata)))
        {
            result.Message = "Reimport refused: metadata is inaccessible or corrupt; existing GUID/file preserved: " + metaPath.string();
            ConsoleLog::Error(result.Message);
            return result;
        }
        const bool hadReadableMeta = metaExists;
        if (!force && hadReadableMeta && !NeedsImport(assetPath, previousMetadata))
        {
            result.Success = true;
            result.Type = previousMetadata.Type;
            result.Guid = previousMetadata.Guid;
            result.Importer = previousMetadata.Importer;
            result.Message = "Asset import skipped. Up to date: " + assetPath.string();
            RegisterMetadata(previousMetadata);
            return result;
        }

        AssetMetadata metadata = previousMetadata;
        if (!hadReadableMeta || metadata.Guid.empty())
            metadata.Guid = GenerateGuid();

        if (IsGuidUsedByAnotherAsset(metadata.Guid, assetPath))
            metadata.Guid = GenerateGuid();

        metadata.Type = result.Type;
        metadata.SourcePath = assetPath;
        metadata.Importer = GetImporterForKind(result.Type);
        metadata.Version = GetImporterVersionForKind(result.Type);
        metadata.FileHash = CalculateFileHash(assetPath);

        // Reimport는 GUID를 유지하면서 importer가 만든 산출물 상태만 새로 맞추는 작업이다.
        // 그래서 meta를 새로 만들더라도 기존 GUID가 유효하면 그대로 보존한다.
        if (!WriteMetaFile(metadata))
        {
            result.Message = "Reimport failed. Could not write meta file: " + metaPath.string();
            ConsoleLog::Error(result.Message);
            return result;
        }

        RegisterMetadata(metadata);

        if (result.Type == AssetKind::Shader && ShaderCompiler::IsHlslSource(assetPath))
        {
            RuntimeShaderLibrary::Invalidate(assetPath);
            ShaderCompileResult compileResult = ShaderCompiler::CompileHlslFile(assetPath, force);
            if (!compileResult.Success)
            {
                result.Message = compileResult.Summary;
                ConsoleLog::Error(result.Message);
                return result;
            }

            // Shader import는 meta 갱신과 컴파일 검증을 함께 끝내야 성공으로 본다.
            // 그래야 문법 오류가 있는 셰이더가 "정상 임포트"처럼 보이지 않는다.
            ConsoleLog::Info(compileResult.Summary);
            const ShaderHDRCompatibilityReport hdr = ShaderCompiler::AnalyzeHDRCompatibility(assetPath);
            if (hdr.Status == ShaderHDRCompatibility::NeedsMigration)
                ConsoleLog::Warning(assetPath.filename().string() + ": " + hdr.Summary + ". " + hdr.Guidance);
        }

        result.Success = true;
        result.WasChanged = !hadReadableMeta || !IsSameMetadata(previousMetadata, metadata);
        result.Guid = metadata.Guid;
        result.Importer = metadata.Importer;
        result.Message = std::string(hadReadableMeta ? "Reimported " : "Imported ") +
            AssetKindToString(result.Type) + ": " + assetPath.string();
        ConsoleLog::Info(result.Message);
        MarkDirty(s_LastScanRoot);
        return result;
    }

    AssetRefreshReport AssetDatabase::RefreshAssets(const std::filesystem::path& rootDirectory, bool forceReimport)
    {
        AssetRefreshReport report;

        std::error_code ec;
        if (!std::filesystem::exists(rootDirectory, ec) || ec)
        {
            AssetImportResult result;
            result.Message = "Asset refresh failed. Root folder is missing: " + rootDirectory.string();
            ConsoleLog::Error(result.Message);
            report.Results.push_back(result);
            ++report.Failed;
            return report;
        }

        for (std::filesystem::recursive_directory_iterator it(
            rootDirectory,
            std::filesystem::directory_options::skip_permission_denied,
            ec), end; it != end && !ec; it.increment(ec))
        {
            if (!it->is_regular_file(ec) || ec)
            {
                ec.clear();
                continue;
            }

            const std::filesystem::path path = it->path();
            if (path.extension() == ".meta" || GetAssetKind(path) == AssetKind::Unknown)
                continue;

            ++report.FilesScanned;
            AssetMetadata metadata;
            bool hasMeta = ReadMetaFile(GetMetaPath(path), metadata);
            bool shouldImport = forceReimport || !hasMeta || NeedsImport(path, metadata);
            if (!shouldImport)
            {
                EnsureMetaFile(path);
                ++report.Unchanged;
                continue;
            }

            AssetImportResult result = ReimportAsset(path, forceReimport);
            if (result.Success)
            {
                if (hasMeta)
                    ++report.Reimported;
                else
                    ++report.Imported;
            }
            else
            {
                ++report.Failed;
            }
            report.Results.push_back(result);
        }

        // refresh 마지막에는 DB를 한 번 정렬해 GUID->현재 경로 캐시를 확정한다.
        Scan(rootDirectory);

        ConsoleLog::Info(
            "Asset refresh finished. scanned=" + std::to_string(report.FilesScanned) +
            ", imported=" + std::to_string(report.Imported) +
            ", reimported=" + std::to_string(report.Reimported) +
            ", unchanged=" + std::to_string(report.Unchanged) +
            ", failed=" + std::to_string(report.Failed));

        return report;
    }

    uint64_t AssetDatabase::RegisterReferenceProvider(const std::string& owner, std::function<ExternalAssetReferences()> collect)
    {
        std::lock_guard<std::mutex> lock(s_ReferenceMutex);
        if (s_ReferenceThread == std::thread::id{}) s_ReferenceThread = std::this_thread::get_id();
        if (s_ReferenceAuditActive || s_ReferenceThread != std::this_thread::get_id() || owner.empty() || owner.size() > 256 || !collect || s_ReferenceProviders.size() >= 256)
            return 0;
        for (const auto& item : s_ReferenceProviders) if (item.second.Owner == owner) return 0;
        const auto token = s_NextReferenceToken++;
        s_ReferenceProviders.emplace(token, ReferenceProvider{owner, std::move(collect)});
        ++s_ReferenceRevision;
        return token;
    }

    bool AssetDatabase::UnregisterReferenceProvider(uint64_t token)
    {
        ReferenceProvider retired;
        {
            std::lock_guard<std::mutex> lock(s_ReferenceMutex);
            const auto found = s_ReferenceProviders.find(token);
            if (s_ReferenceAuditActive || s_ReferenceThread != std::this_thread::get_id() || found == s_ReferenceProviders.end()) return false;
            retired = std::move(found->second);
            s_ReferenceProviders.erase(found);
            ++s_ReferenceRevision;
        }
        return true;
    }

    ExternalAssetReferenceAudit AssetDatabase::CollectExternalReferences()
    {
        ExternalAssetReferenceAudit result;
        std::map<uint64_t, ReferenceProvider> providers;
        {
            std::lock_guard<std::mutex> lock(s_ReferenceMutex);
            result.Revision = s_ReferenceRevision;
            if (s_ReferenceAuditActive || s_ReferenceThread != std::this_thread::get_id() || s_ReferenceProviders.empty())
            {
                result.ProtectionReasons.push_back("reference providers missing or called outside editor thread");
                return result;
            }
            providers = s_ReferenceProviders;
            s_ReferenceAuditActive = true;
        }
        struct AuditScope
        {
            ~AuditScope() { std::lock_guard<std::mutex> lock(s_ReferenceMutex); s_ReferenceAuditActive = false; }
        } scope;
        size_t bytes = 0;
        for (const auto& item : providers)
        {
            result.ProviderTokens.push_back(item.first);
            try
            {
                // 수집 중 공급자 해제/언로드를 허용하지 않는다. 콜백은 잠금 밖에서 실행하되 등록 API는 실패한다.
                const auto references = item.second.Collect();
                if (!references.Complete)
                    result.ProtectionReasons.push_back(item.second.Owner + ": " +
                        (references.Reason.empty() ? "reference coverage unavailable" : references.Reason.substr(0, 2048)));
                if (result.Paths.size() + result.Guids.size() + references.Paths.size() + references.Guids.size() > 20000)
                    throw std::runtime_error("external reference entry budget exceeded");
                for (const auto& path : references.Paths) bytes += path.native().size() * sizeof(std::filesystem::path::value_type);
                for (const auto& guid : references.Guids) bytes += guid.size();
                if (bytes > 8u * 1024u * 1024u) throw std::runtime_error("external reference byte budget exceeded");
                result.Paths.insert(result.Paths.end(), references.Paths.begin(), references.Paths.end());
                result.Guids.insert(result.Guids.end(), references.Guids.begin(), references.Guids.end());
            }
            catch (const std::exception& error) { result.ProtectionReasons.push_back(item.second.Owner + ": " + error.what()); }
            catch (...) { result.ProtectionReasons.push_back(item.second.Owner + ": reference provider failed"); }
        }
        {
            std::lock_guard<std::mutex> lock(s_ReferenceMutex);
            if (result.Revision != s_ReferenceRevision)
                result.ProtectionReasons.push_back("reference provider registration changed during audit");
        }
        result.Complete = result.ProtectionReasons.empty();
        return result;
    }

    std::filesystem::path AssetDatabase::GetGeneratedRecordPath(const std::filesystem::path& path)
    {
        auto record = path;
        record += ".ccgenerated";
        return record;
    }

    std::filesystem::path AssetDatabase::BeginAssetMoveRecovery(
        const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& moves)
    {
        try
        {
            std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files;
            std::set<std::filesystem::path> paths;
            for (const auto& move : moves)
            {
                std::vector<std::pair<std::filesystem::path, std::filesystem::path>> bundle{move};
                if (!std::filesystem::is_directory(move.first))
                    for (const auto& pair : {std::make_pair(GetMetaPath(move.first), GetMetaPath(move.second)),
                        std::make_pair(GetGeneratedRecordPath(move.first), GetGeneratedRecordPath(move.second))})
                    {
                        if (std::filesystem::exists(pair.second)) throw std::runtime_error("Recovery destination sidecar exists");
                        if (std::filesystem::exists(pair.first)) bundle.push_back(pair);
                    }
                for (const auto& pair : bundle)
                {
                    if (std::filesystem::exists(pair.second) || !std::filesystem::exists(pair.first) ||
                        !paths.insert(std::filesystem::absolute(pair.first).lexically_normal()).second ||
                        !paths.insert(std::filesystem::absolute(pair.second).lexically_normal()).second)
                        throw std::runtime_error("Recovery command has missing, conflicting or repeated paths");
                    files.push_back(pair);
                }
            }
            std::filesystem::path previous;
            for (const auto& path : paths)
            {
                if (!previous.empty())
                {
                    const auto relative = path.lexically_relative(previous);
                    if (!relative.empty() && !relative.is_absolute() && *relative.begin() != "..")
                        throw std::runtime_error("Nested move selections must be handled as one parent bundle");
                }
                previous = path;
            }
            return WriteMoveJournal(files);
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Command recovery preparation failed: " + std::string(error.what()));
            return {};
        }
    }

    std::filesystem::path AssetDatabase::RegisterDeleteBackupRecovery(const std::filesystem::path& source,
        const std::filesystem::path& backup, const std::filesystem::path& journal)
    {
        try
        {
            std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files{{source, backup}};
            if (!std::filesystem::is_directory(source))
                for (const auto& pair : {std::make_pair(GetMetaPath(source), GetMetaPath(backup)),
                    std::make_pair(GetGeneratedRecordPath(source), GetGeneratedRecordPath(backup))})
                    if (std::filesystem::exists(pair.first)) files.push_back(pair);
            for (const auto& file : files)
            {
                if (!IsLocalRecoveryPath(file.first) || !IsLocalRecoveryPath(file.second))
                    throw std::runtime_error("Unsafe deletion backup path");
                if (std::filesystem::exists(file.second) && RecoveryFingerprint(file.first) != RecoveryFingerprint(file.second))
                    throw std::runtime_error("Deletion backup differs from source");
                if (journal.empty() && !std::filesystem::exists(file.second))
                    throw std::runtime_error("Deletion backup is incomplete");
            }
            const auto recorded = WriteMoveJournal(files, "DeleteBackup", journal);
            s_ActiveDeleteRecovery.insert(recorded);
            return recorded;
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Deletion recovery registration failed: " + std::string(error.what()));
            return {};
        }
    }

    bool AssetDatabase::CompleteAssetRecoveryJournal(const std::filesystem::path& journal)
    {
        if (journal.empty()) return true;
        try
        {
            if (!IsLocalRecoveryPath(journal) || journal.parent_path() != RecoveryRoot() || journal.extension() != ".json")
                throw std::runtime_error("Invalid completed recovery path");
            // .done 게시가 commit 경계다. 그 뒤 청소 중 종료되어도 다시 미완료 이동으로 복원하지 않는다.
            auto completed = journal;
            completed.replace_extension(".done");
#ifdef CC_PLATFORM_WINDOWS
            if (!MoveFileExW(journal.c_str(), completed.c_str(), MOVEFILE_WRITE_THROUGH))
                throw std::runtime_error("Cannot commit recovery journal");
#else
            std::filesystem::rename(journal, completed);
#endif
            s_ActiveDeleteRecovery.erase(journal);
            std::error_code ec;
            std::filesystem::remove(completed, ec);
            if (ec) ConsoleLog::Warning("Completed recovery record retained: " + completed.string());
            return true;
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Recovery completion failed: " + std::string(error.what()));
            return false;
        }
    }

    AssetFileMoveResult AssetDatabase::MoveAssetFileBatch(
        const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& files,
        const std::function<bool(const std::vector<std::string>&)>& finalValidation)
    {
        AssetFileMoveResult result;
#ifdef CC_PLATFORM_WINDOWS
        static thread_local bool batchActive = false;
        if (batchActive)
        {
            result.Message = "Reentrant batch moves are not allowed";
            return result;
        }
        struct BatchScope
        {
            bool& Active;
            explicit BatchScope(bool& active) : Active(active) { Active = true; }
            ~BatchScope() { Active = false; }
        } scope(batchActive);
        LockedFileMove locked;
        try
        {
            if (files.empty() || files.size() > 3000 || !finalValidation)
                throw std::runtime_error("Missing move files or final validation");
            std::set<std::wstring> paths;
            for (const auto& file : files)
            {
                for (const auto& path : {file.first, file.second})
                {
                    if (!IsLocalRecoveryPath(path)) throw std::runtime_error("Unsafe batch move path");
                    auto key = std::filesystem::absolute(path).lexically_normal().native();
                    std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) { return std::towlower(c); });
                    if (!paths.insert(std::move(key)).second) throw std::runtime_error("Duplicate or overlapping move paths");
                }
                if (!std::filesystem::is_regular_file(file.first) || std::filesystem::exists(file.second) ||
                    !std::filesystem::is_directory(std::filesystem::absolute(file.second).parent_path()))
                    throw std::runtime_error("Missing source/parent or occupied move destination");
            }
            locked.Prepare(files);
            // 기준 검사를 먼저 하고 잠금을 잡으면 그 사이 파일이 바뀔 수 있다. 최종 승인은 잠긴 내용으로 받는다.
            if (!finalValidation(locked.Fingerprints))
                throw std::runtime_error("Final validation rejected the locked file batch");
            result.RecoveryJournal = WriteMoveJournal(files, "Move", {}, &locked.Fingerprints);
        }
        catch (const std::exception& error)
        {
            result.Message = error.what();
            return result;
        }
        catch (...)
        {
            result.Message = "Final validation failed with an unknown exception";
            return result;
        }

        size_t moved = 0;
        DWORD moveError = ERROR_SUCCESS;
        for (; moved < files.size(); ++moved)
        {
            if (!locked.Rename(moved, files[moved].second)) { moveError = GetLastError(); break; }
/*
#ifdef CC_ASSET_MOVE_TEST_HOOK
            // 이 분기는 local QA 전용 실행 파일에서만 컴파일한다. 엔진 프로젝트에서는 매크로를 정의하지 않는다.
            AssetMoveTestCheckpoint(moved + 1);
#endif
*/
        }
        if (moved == files.size())
        {
            // 파일 이동 성공과 복구 기록 commit 성공은 다르다. 후자 실패를 일반 성공으로 감추지 않는다.
            if (CompleteAssetRecoveryJournal(result.RecoveryJournal))
            {
                result.Status = AssetFileMoveStatus::Completed;
                result.RecoveryJournal.clear();
                result.Message = "File batch moved and committed";
            }
            else
            {
                result.Status = AssetFileMoveStatus::RecoveryRequired;
                result.Message = "Files moved, but journal commit failed; recovery is required";
            }
            return result;
        }
        const auto failedIndex = moved;
        bool restored = true;
        while (moved > 0)
        {
            --moved;
            if (!locked.Rename(moved, files[moved].first)) restored = false;
        }
        if (restored && CompleteAssetRecoveryJournal(result.RecoveryJournal))
        {
            result.Status = AssetFileMoveStatus::RolledBack;
            result.RecoveryJournal.clear();
            result.Message = "Move failed at file " + std::to_string(failedIndex) + " (Win32 " +
                std::to_string(moveError) + "); all earlier moves rolled back";
        }
        else
        {
            result.Status = AssetFileMoveStatus::RecoveryRequired;
            result.Message = "Move/rollback did not commit; recovery journal retained";
        }
#else
        result.Message = "Locked batch moves are not supported on this platform";
#endif
        return result;
    }

    bool AssetDatabase::PrepareAssetQuarantineStorage()
    {
        try
        {
            const auto root = std::filesystem::current_path() / ".ccengine" / "AssetQuarantine";
            if (!IsLocalRecoveryPath(root)) return false;
            std::filesystem::create_directories(root);
            return IsLocalRecoveryPath(root);
        }
        catch (...) { return false; }
    }

    AssetFileMoveResult AssetDatabase::QuarantineAssetFiles(const std::vector<std::filesystem::path>& files,
        const std::function<bool(const std::vector<std::string>&)>& finalValidation)
    {
        AssetFileMoveResult rejected;
        try
        {
            if (files.empty() || files.size() > 1536 || !finalValidation || !GetPendingAssetRecoveryJournals().empty())
                throw std::runtime_error("Invalid quarantine request or unresolved asset recovery");
            const auto root = std::filesystem::current_path() / ".ccengine" / "AssetQuarantine";
            if (!IsLocalRecoveryPath(root)) throw std::runtime_error("Unsafe quarantine root");
            std::filesystem::create_directories(root);
            const auto folder = root / (std::to_string(std::random_device{}()) + "_" + std::to_string(std::random_device{}()));
            if (!std::filesystem::create_directory(folder)) throw std::runtime_error("Quarantine folder already exists");
            std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moves;
            for (size_t i = 0; i < files.size(); ++i)
            {
                if (!IsLocalRecoveryPath(files[i]) || !std::filesystem::is_regular_file(files[i]))
                    throw std::runtime_error("Quarantine requires project-local regular files");
                const auto relative = std::filesystem::absolute(files[i]).lexically_normal().lexically_relative(root.parent_path());
                if (!relative.empty() && *relative.begin() != "..")
                    throw std::runtime_error("Internal recovery files cannot be quarantined");
                const auto destination = folder / std::to_string(i) / files[i].filename();
                std::filesystem::create_directory(destination.parent_path());
                moves.emplace_back(files[i], destination);
            }
            const auto record = folder / "record.json";
            const auto prepared = folder / "record.pending";
            // 격리 성공 뒤에도 원래 경로를 잊으면 안 된다. 첫 이동 전에 복원용 기록을 별도로 영속화한다.
            // 이동 중 중단은 기존 저널, 정상 격리 이후의 사용자 복원은 이 기록이 맡는다.
            auto result = MoveAssetFileBatch(moves, [&](const auto& fingerprints)
            {
                if (!finalValidation(fingerprints)) return false;
                const auto journal = WriteMoveJournal(moves, "Move", {}, &fingerprints);
#ifdef CC_PLATFORM_WINDOWS
                if (!MoveFileExW(journal.c_str(), prepared.c_str(), MOVEFILE_WRITE_THROUGH))
                    throw std::runtime_error("Cannot publish quarantine restore record; recovery journal retained");
#else
                std::filesystem::rename(journal, prepared);
#endif
                return true;
            });
            // 이동 commit 전 기록은 복원 메뉴에 게시하지 않는다. 실패 흔적은 지우지 않고 별도 상태로 보존한다.
            if (std::filesystem::exists(prepared) && result.Status != AssetFileMoveStatus::RecoveryRequired)
            {
                const auto destination = result.Status == AssetFileMoveStatus::Completed ? record : folder / "record.failed";
#ifdef CC_PLATFORM_WINDOWS
                if (!MoveFileExW(prepared.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
#else
                std::error_code publishError;
                std::filesystem::rename(prepared, destination, publishError);
                if (publishError)
#endif
                {
                    result.Status = AssetFileMoveStatus::RecoveryRequired;
                    result.RecoveryJournal = prepared;
                    result.Message = "Quarantine record publication failed; pending record retained: " + prepared.string();
                }
            }
            return result;
        }
        catch (const std::exception& error) { rejected.Message = error.what(); }
        return rejected;
    }

    std::vector<std::filesystem::path> AssetDatabase::GetAssetQuarantineRecords()
    {
        const auto root = std::filesystem::current_path() / ".ccengine" / "AssetQuarantine";
        std::vector<std::filesystem::path> records;
        try
        {
            if (!IsLocalRecoveryPath(root)) throw std::runtime_error("Unsafe quarantine root");
            if (!std::filesystem::exists(root)) return records;
            size_t count = 0;
            for (const auto& entry : std::filesystem::directory_iterator(root))
            {
                if (++count > 1000 || !IsLocalRecoveryPath(entry.path())) throw std::runtime_error("Invalid quarantine inventory");
                const auto record = entry.path() / "record.json";
                if (entry.is_directory() && std::filesystem::exists(record)) records.push_back(record);
                const auto pending = entry.path() / "record.pending";
                if (entry.is_directory() && std::filesystem::exists(pending)) records.push_back(pending);
            }
            std::sort(records.begin(), records.end());
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error(error.what());
            records.push_back(root); // 읽기 실패를 빈 보관함으로 오인하지 않는다.
        }
        return records;
    }

    bool AssetDatabase::RestoreAssetQuarantine(const std::filesystem::path& record)
    {
        try
        {
            const auto root = std::filesystem::current_path() / ".ccengine" / "AssetQuarantine";
            if (!GetPendingAssetRecoveryJournals().empty() || !IsLocalRecoveryPath(record) ||
                (record.filename() != "record.json" && record.filename() != "record.pending") || record.parent_path().parent_path() != root ||
                std::filesystem::file_size(record) > 1024 * 1024)
                throw std::runtime_error("Resolve pending recovery first or select a valid quarantine record");
            nlohmann::json data;
            if (!TryReadJsonFile(record, data) || data.at("Version") != 2 || data.at("Kind") != "Move" ||
                data.at("Project") != std::filesystem::current_path().generic_string() ||
                !data.at("Files").is_array() || data.at("Files").empty() || data.at("Files").size() > 1536)
                throw std::runtime_error("Invalid quarantine restore record");
            for (const auto& file : data.at("Files"))
            {
                const std::filesystem::path to(file.at("To").get<std::string>());
                const std::filesystem::path from(file.at("From").get<std::string>());
                const auto relative = to.lexically_normal().lexically_relative(record.parent_path());
                const auto internal = from.lexically_normal().lexically_relative(root.parent_path());
                if (relative.empty() || relative.is_absolute() || *relative.begin() == ".." ||
                    to.lexically_normal().parent_path().parent_path() != record.parent_path() ||
                    !from.is_absolute() || (!internal.empty() && *internal.begin() != "..") || file.at("Directory") != false)
                    throw std::runtime_error("Quarantine destination escapes its record folder");
            }
            // 구버전의 실패 기록을 성공한 격리로 취급하지 않는다. 최소 하나의 보관 파일이 실제로 있어야 한다.
            const bool hasStoredFile = std::any_of(data.at("Files").begin(), data.at("Files").end(), [](const auto& file)
            {
                return std::filesystem::exists(std::filesystem::path(file.at("To").template get<std::string>()));
            });
            if (!hasStoredFile) throw std::runtime_error("No quarantined files exist; record is stale or restoration already completed");
            if (!IsLocalRecoveryPath(RecoveryRoot())) throw std::runtime_error("Unsafe recovery root");
            std::filesystem::create_directories(RecoveryRoot());
            const auto journal = RecoveryRoot() / ("0_quarantine_" + record.parent_path().filename().string() + ".json");
            const auto temporary = std::filesystem::path(journal.string() + ".tmp");
            // 복사본을 게시하기 전 flush하여 종료 후에도 기존 복구 메뉴로 이어갈 수 있게 한다.
#ifdef CC_PLATFORM_WINDOWS
            const auto bytes = data.dump(2);
            HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot prepare quarantine recovery");
            DWORD written = 0;
            const bool saved = WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                written == bytes.size() && FlushFileBuffers(handle);
            CloseHandle(handle);
            if (!saved || !MoveFileExW(temporary.c_str(), journal.c_str(), MOVEFILE_WRITE_THROUGH))
                throw std::runtime_error("Cannot publish quarantine recovery");
#else
            return false;
#endif
            if (!RecoverAssetBundleMove(journal)) return false;
            auto restored = record;
            restored.replace_extension("restored");
            std::filesystem::rename(record, restored);
            MarkDirty();
            return true;
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Quarantine restore blocked: " + std::string(error.what()));
            return false;
        }
    }

    bool AssetDatabase::MoveAssetBundleFiles(const std::filesystem::path& from, const std::filesystem::path& to)
    {
        std::error_code ec;
        if (from.empty() || to.empty() || !std::filesystem::exists(from, ec) || ec)
            return false;
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files{{from, to}};
        if (!std::filesystem::is_directory(from, ec))
        {
            if (ec) return false;
            for (const auto& pair : {std::make_pair(GetMetaPath(from), GetMetaPath(to)),
                std::make_pair(GetGeneratedRecordPath(from), GetGeneratedRecordPath(to))})
            {
                // 원본에 부속 파일이 없어도 목적지에 남은 기록을 다른 에셋에 붙여서는 안 된다.
                if (std::filesystem::exists(pair.second, ec) || ec) return false;
                if (std::filesystem::exists(pair.first, ec)) files.push_back(pair);
                if (ec) return false;
            }
        }
        if (ec) return false;
        for (const auto& file : files)
            if (std::filesystem::exists(file.second, ec) || ec) return false;
        if (!to.parent_path().empty()) std::filesystem::create_directories(to.parent_path(), ec);
        if (ec) return false;

#ifdef CC_PLATFORM_WINDOWS
        if (std::filesystem::is_regular_file(from, ec) && !ec)
        {
            // 일반 사용자 이동은 참조 제거 판단이 필요 없다. 정리 기능은 별도의 엄격한 검증 콜백을 제공해야 한다.
            const auto result = MoveAssetFileBatch(files, [](const auto&) { return true; });
            if (result.Status == AssetFileMoveStatus::Completed) return true;
            ConsoleLog::Error(result.Message + (result.RecoveryJournal.empty() ? "" : ": " + result.RecoveryJournal.string()));
            return false;
        }
        if (ec) return false;
#endif
        std::filesystem::path journal;
        try
        {
            journal = WriteMoveJournal(files);
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Asset move cancelled before mutation: " + std::string(error.what()));
            return false;
        }
        size_t moved = 0;
        for (; moved < files.size(); ++moved)
        {
            std::filesystem::rename(files[moved].first, files[moved].second, ec);
            if (ec) break;
        }
        if (moved == files.size())
        {
            CompleteAssetRecoveryJournal(journal);
            return true;
        }
        ConsoleLog::Error("Asset bundle move failed: " + ec.message());
        // 여러 rename은 원자적이지 않다. 실패하면 역순으로 되돌리고 복구 실패 경로도 남긴다.
        bool restored = true;
        while (moved > 0)
        {
            --moved;
            std::error_code rollback;
            std::filesystem::rename(files[moved].second, files[moved].first, rollback);
            if (rollback)
            {
                restored = false;
                ConsoleLog::Error("Asset bundle rollback failed; recovery file: " + files[moved].second.string());
            }
        }
        if (restored) CompleteAssetRecoveryJournal(journal);
        else ConsoleLog::Error("Asset recovery journal retained: " + journal.string());
        return false;
    }

    std::vector<std::filesystem::path> AssetDatabase::GetPendingAssetRecoveryJournals()
    {
        std::vector<std::filesystem::path> result;
        try
        {
            if (!IsLocalRecoveryPath(RecoveryRoot())) throw std::runtime_error("Unsafe recovery directory");
            if (!std::filesystem::exists(RecoveryRoot())) return result;
            for (const auto& entry : std::filesystem::directory_iterator(RecoveryRoot()))
            {
                if (result.size() >= 1000) throw std::runtime_error("Recovery journal limit exceeded");
                if (entry.is_regular_file() && entry.path().extension() == ".json" &&
                    !s_ActiveDeleteRecovery.count(entry.path())) result.push_back(entry.path());
            }
            std::sort(result.begin(), result.end());
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Recovery listing failed; manual inspection required: " + std::string(error.what()));
            // 목록을 읽지 못한 것을 '복구할 작업 없음'으로 해석하면 백업이 정리될 수 있다.
            result.push_back(RecoveryRoot());
        }
        return result;
    }

    namespace
    {
        void ValidateNewMaterialPairs(const std::vector<AssetDatabase::TextRecoveryEntry>& entries)
        {
            size_t materials = 0, bytes = 0;
            for (const auto& entry : entries)
            {
                const bool material = AssetDatabase::GetAssetKind(entry.Path) == AssetKind::Material;
                if (material && ++materials > 128) throw std::runtime_error("Material recovery count exceeded");
                const auto size = entry.Before.size() + entry.After.size();
                if (size > 16u * 1024u * 1024u - bytes) throw std::runtime_error("Material recovery budget exceeded");
                bytes += size;
                if (entry.Existed) continue;
                const auto partner = material ? AssetDatabase::GetMetaPath(entry.Path) : GetAssetPathFromMetaPath(entry.Path);
                if (!std::any_of(entries.begin(), entries.end(), [&](const auto& candidate) {
                    return !candidate.Existed && std::filesystem::absolute(candidate.Path).lexically_normal()
                        == std::filesystem::absolute(partner).lexically_normal(); }))
                    throw std::runtime_error("New material and metadata must be journaled together");
            }
        }
    }

    bool AssetDatabase::PlanNewMaterialRecovery(const std::filesystem::path& path, const std::string& contents,
        std::vector<TextRecoveryEntry>& entries)
    {
        try
        {
            const auto meta = GetMetaPath(path);
            if (!IsLocalRecoveryPath(path) || !IsLocalRecoveryPath(meta) || GetAssetKind(path) != AssetKind::Material
                || std::filesystem::exists(path) || std::filesystem::exists(meta) || contents.empty())
                throw std::runtime_error("New material or metadata path is occupied or unsafe");
            // 게시 전에 GUID와 해시까지 확정한다. 복구 시 이번 작업이 만든 meta인지 바이트로 구분한다.
            uint64_t hash = 14695981039346656037ull;
            for (unsigned char byte : contents) { hash ^= byte; hash *= 1099511628211ull; }
            std::stringstream digest;
            digest << std::hex << std::setfill('0') << std::setw(16) << hash;
            nlohmann::json data = {{"guid", GenerateGuid()}, {"type", AssetKindToString(AssetKind::Material)},
                {"sourcePath", MakePortablePath(path).generic_string()}, {"importer", GetImporterForKind(AssetKind::Material)},
                {"fileHash", digest.str()}, {"version", 1u}};
            entries.push_back({path, {}, contents, false});
            entries.push_back({meta, {}, data.dump(4), false});
            return true;
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("New material recovery preparation failed: " + std::string(error.what()));
            return false;
        }
    }

    std::filesystem::path AssetDatabase::BeginTextEditRecovery(const std::vector<TextRecoveryEntry>& entries, bool modelReimport)
    {
        try
        {
            if (entries.empty() || entries.size() > (modelReimport ? 256u : 2u) || !GetPendingAssetRecoveryJournals().empty()
                || !IsLocalRecoveryPath(RecoveryRoot())) throw std::runtime_error("Text recovery preparation blocked");
            std::filesystem::create_directories(RecoveryRoot());
            ValidateNewMaterialPairs(entries);
            nlohmann::json data = {{"Version", 2}, {"Kind", modelReimport ? "ModelReimport" : "TextEdit"},
                {"Project", std::filesystem::current_path().generic_string()}, {"Files", nlohmann::json::array()}};
            std::set<std::wstring> paths;
            size_t contentBytes = 0;
            for (const auto& entry : entries)
            {
                if (!IsLocalRecoveryPath(entry.Path) || entry.Before.size() > 4u * 1024u * 1024u
                    || entry.After.size() > 4u * 1024u * 1024u)
                    throw std::runtime_error("Unsupported material recovery entry");
                const bool material = GetAssetKind(entry.Path) == AssetKind::Material;
                const bool newMeta = modelReimport && !entry.Existed && entry.Path.extension() == ".meta"
                    && std::any_of(entries.begin(), entries.end(), [&](const auto& candidate) {
                        return !candidate.Existed && GetAssetKind(candidate.Path) == AssetKind::Material
                            && std::filesystem::absolute(GetMetaPath(candidate.Path)).lexically_normal()
                                == std::filesystem::absolute(entry.Path).lexically_normal(); });
                if ((!material && !newMeta) || (!entry.Existed && (!modelReimport || !entry.Before.empty() || entry.After.empty())))
                    throw std::runtime_error("Unsupported new material recovery entry");
                const size_t entryBytes = entry.Before.size() + entry.After.size();
                if (entryBytes > 16u * 1024u * 1024u - contentBytes)
                    throw std::runtime_error("Material recovery content budget exceeded");
                contentBytes += entryBytes;
                auto path = std::filesystem::weakly_canonical(entry.Path);
                auto key = path.wstring();
                std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) { return std::towlower(c); });
                if (!paths.insert(key).second || (entry.Existed && std::filesystem::file_size(path) != entry.Before.size()))
                    throw std::runtime_error("Duplicate or changed material");
                if (entry.Existed)
                {
                    std::ifstream input(path, std::ios::binary);
                    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
                    if (!input.is_open() || input.bad() || bytes != entry.Before)
                        throw std::runtime_error("Material changed before journal preparation");
                }
                else if (std::filesystem::exists(path)) throw std::runtime_error("New recovery target already exists");
                data["Files"].push_back({{"Path", path.generic_string()}, {"Before", entry.Before}, {"After", entry.After}, {"Existed", entry.Existed}});
            }
            const auto journal = RecoveryRoot() / ("2_text_" + GenerateGuid() + ".json");
            const std::string bytes = data.dump();
            if (bytes.size() > 32u * 1024u * 1024u || std::filesystem::exists(journal))
                throw std::runtime_error("Text recovery journal size or name conflict");
            std::string error;
            if (!WriteTextFileAtomic(journal, bytes, error)) throw std::runtime_error(error);
            return journal;
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Material recovery preparation failed: " + std::string(error.what()));
            return {};
        }
    }

    bool AssetDatabase::RecoverAssetBundleMove(const std::filesystem::path& journal)
    {
        try
        {
            if (!IsLocalRecoveryPath(journal) || std::filesystem::canonical(journal.parent_path()) !=
                std::filesystem::canonical(RecoveryRoot()) || journal.extension() != ".json" ||
                std::filesystem::file_size(journal) > 32u * 1024u * 1024u)
                throw std::runtime_error("Invalid recovery journal path or size");
            std::ifstream input(journal);
            nlohmann::json data;
            input >> data;
            input.close();
            const bool legacy = data.at("Version") == 1;
            if ((!legacy && data.at("Version") != 2) || data.at("Project") != std::filesystem::current_path().generic_string() ||
                !data.at("Files").is_array() || data.at("Files").empty() || data.at("Files").size() > 3000)
                throw std::runtime_error("Unsupported recovery journal");
            const auto kind = data.value("Kind", std::string("Move"));
            if (kind == "TextEdit" || kind == "ModelReimport")
            {
                if (legacy || data["Files"].size() > (kind == "ModelReimport" ? 256u : 2u))
                    throw std::runtime_error("Invalid text recovery record");
                std::vector<TextRecoveryEntry> entries;
                std::set<std::wstring> paths;
                auto readCurrent = [&](const TextRecoveryEntry& entry)
                {
                    if (!IsLocalRecoveryPath(entry.Path)) throw std::runtime_error("Unsafe recovery path");
                    if (!entry.Existed && !std::filesystem::exists(entry.Path)) return std::string{};
                    if (!IsLocalRecoveryPath(entry.Path) || std::filesystem::file_size(entry.Path) > 4u * 1024u * 1024u)
                        throw std::runtime_error("Unsafe or oversized material recovery target");
                    std::ifstream file(entry.Path, std::ios::binary);
                    std::string current((std::istreambuf_iterator<char>(file)), {});
                    if (!file.is_open() || file.bad() || (current != entry.After && (!entry.Existed || current != entry.Before)))
                        throw std::runtime_error("Material recovery conflict; external changes preserved");
                    return current;
                };
                // 모든 파일이 기록된 변경 전/후 상태 중 하나일 때만 복원한다.
                // 복원 도중 종료돼도 이미 Before인 파일을 허용해 같은 기록으로 재시도할 수 있다.
                for (const auto& file : data["Files"])
                {
                    TextRecoveryEntry entry{file.at("Path").get<std::string>(), file.at("Before").get<std::string>(), file.at("After").get<std::string>(), file.value("Existed", true)};
                    const bool newMeta = kind == "ModelReimport" && !entry.Existed && entry.Path.extension() == ".meta"
                        && GetAssetKind(GetAssetPathFromMetaPath(entry.Path)) == AssetKind::Material;
                    if (!IsLocalRecoveryPath(entry.Path) || (GetAssetKind(entry.Path) != AssetKind::Material && !newMeta)
                        || (!entry.Existed && (kind != "ModelReimport" || !entry.Before.empty() || entry.After.empty()))
                        || entry.Before.size() > 4u * 1024u * 1024u || entry.After.size() > 4u * 1024u * 1024u)
                        throw std::runtime_error("Invalid text recovery entry");
                    auto key = std::filesystem::weakly_canonical(entry.Path).wstring();
                    std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) { return std::towlower(c); });
                    if (!paths.insert(key).second) throw std::runtime_error("Duplicate text recovery target");
                    readCurrent(entry);
                    entries.push_back(std::move(entry));
                }
                ValidateNewMaterialPairs(entries);
                for (const auto& entry : entries)
                    if (entry.Path.extension() == ".meta" && !std::any_of(entries.begin(), entries.end(), [&](const auto& candidate) {
                        return !candidate.Existed && GetAssetKind(candidate.Path) == AssetKind::Material
                            && GetMetaPath(candidate.Path) == entry.Path; }))
                        throw std::runtime_error("New metadata has no matching material record");
                for (auto it = entries.rbegin(); it != entries.rend(); ++it)
                {
                    if (!it->Existed)
                    {
                        if (!readCurrent(*it).empty())
                        {
                            // 내용 확인과 삭제 사이에 다른 프로세스가 파일을 교체하지 못하도록 같은 핸들을 사용한다.
                            HANDLE handle = CreateFileW(it->Path.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                            if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("New recovery file cannot be locked");
                            struct Close { HANDLE Value; ~Close() { CloseHandle(Value); } } close{handle};
                            LARGE_INTEGER size{};
                            std::string bytes(it->After.size(), '\0');
                            DWORD count = 0;
                            if (!GetFileSizeEx(handle, &size) || size.QuadPart != static_cast<LONGLONG>(bytes.size())
                                || !ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr)
                                || count != bytes.size() || bytes != it->After)
                                throw std::runtime_error("New file recovery conflict; external contents preserved");
                            FILE_DISPOSITION_INFO disposition{TRUE};
                            if (!SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)))
                                throw std::runtime_error("New file rollback deletion failed");
                        }
                        continue;
                    }
                    if (readCurrent(*it) != it->Before)
                    {
                        std::string error;
                        if (!WriteTextFileAtomic(it->Path, it->Before, error)) throw std::runtime_error(error);
                    }
                    if (!EnsureMetaFile(it->Path)) throw std::runtime_error("Material restored but metadata refresh failed");
                }
                MarkDirty();
                return CompleteAssetRecoveryJournal(journal);
            }
            if (std::filesystem::file_size(journal) > 1024 * 1024)
                throw std::runtime_error("Move recovery journal too large");
            const bool backup = kind == "DeleteBackup";
            if (!backup && kind != "Move") throw std::runtime_error("Unknown recovery kind");
            struct RestoreFile { std::filesystem::path From, To; std::string Fingerprint; bool Moved; bool Merge = false; };
            std::vector<RestoreFile> files;
            std::set<std::filesystem::path> paths;
            // 복구 전 전체 묶음을 확인한다. 원본과 목적지가 둘 다 있거나 내용이 바뀌면 아무것도 덮어쓰지 않는다.
            for (const auto& entry : data.at("Files"))
            {
                RestoreFile file{entry.at("From").get<std::string>(), entry.at("To").get<std::string>(),
                    entry.at("Fingerprint").get<std::string>(), false};
                if (!IsLocalRecoveryPath(file.From) || !IsLocalRecoveryPath(file.To) ||
                    !paths.insert(file.From.lexically_normal()).second || !paths.insert(file.To.lexically_normal()).second ||
                    file.Fingerprint.empty())
                    throw std::runtime_error("Unsafe or incomplete recovery record");
                const bool sourceExists = std::filesystem::exists(file.From);
                file.Moved = std::filesystem::exists(file.To);
                if (!sourceExists && !file.Moved) throw std::runtime_error("Recovery conflict: both paths are missing");
                if (sourceExists && file.Moved)
                {
                    if (!backup || RecoveryFingerprint(file.To, legacy) != file.Fingerprint)
                        throw std::runtime_error("Recovery conflict: both paths exist");
                    if (!legacy && entry.at("Directory").get<bool>() && std::filesystem::is_directory(file.From))
                    {
                        PlanPartialDirectoryRecovery(file.From, file.To);
                        file.Merge = true;
                    }
                    // 삭제 전 종료되었거나 일부가 이미 복원되었다. 일치하는 원본은 유지하고 백업도 덮어쓰지 않는다.
                    file.Moved = false;
                }
                const auto& current = file.Moved ? file.To : file.From;
                if (std::filesystem::is_directory(current) != entry.at("Directory").get<bool>() ||
                    (!file.Merge && RecoveryFingerprint(current, legacy) != file.Fingerprint))
                    throw std::runtime_error("Recovery content changed; preserve current files");
                files.push_back(std::move(file));
            }
            for (auto it = files.rbegin(); it != files.rend(); ++it)
            {
                if (it->Merge)
                {
                    RestorePartialDirectory(it->From, it->To, it->Fingerprint);
                    continue;
                }
                if (!it->Moved) continue;
                if (std::filesystem::exists(it->From) || RecoveryFingerprint(it->To, legacy) != it->Fingerprint)
                    throw std::runtime_error("Recovery files changed after validation");
                std::filesystem::create_directories(it->From.parent_path());
                std::filesystem::rename(it->To, it->From);
            }
            if (!CompleteAssetRecoveryJournal(journal)) return false;
            MarkDirty(s_LastScanRoot);
            ConsoleLog::Info("Interrupted asset move restored: " + journal.string());
            return true;
        }
        catch (const std::exception& error)
        {
            MarkDirty(s_LastScanRoot);
            ConsoleLog::Error("Recovery stopped; journal retained: " + journal.string() + ": " + error.what());
            return false;
        }
    }

    bool AssetDatabase::MoveAsset(const std::filesystem::path& from, const std::filesystem::path& to)
    {
        std::error_code ec;
        if (GetAssetKind(from) == AssetKind::Unknown || GetAssetKind(to) == AssetKind::Unknown)
            return false;
        if (!std::filesystem::exists(from, ec) || ec || std::filesystem::exists(to, ec))
            return false;

        auto toParent = to.parent_path();
        if (!toParent.empty())
            std::filesystem::create_directories(toParent, ec);
        if (ec)
            return false;

        auto toMeta = GetMetaPath(to);

        // 에셋 이동은 파일과 meta를 한 묶음으로 처리한다.
        // 그래야 씬과 프리팹이 들고 있는 GUID가 이름 변경 뒤에도 그대로 이어진다.
        if (!MoveAssetBundleFiles(from, to))
            return false;

        AssetMetadata movedMetadata;
        if (ReadMetaFile(toMeta, movedMetadata) && !movedMetadata.Guid.empty())
        {
            // MoveAsset은 복사가 아니라 같은 에셋의 위치 변경이다.
            // 이전 경로로 남아 있는 GUID 캐시를 지우고 다시 등록해야 중복 GUID 방어 로직이 새 GUID를 발급하지 않는다.
            s_GuidToMetadata.erase(movedMetadata.Guid);
        }

        s_PathToGuid.erase(NormalizeKey(from));
        EnsureMetaFile(to);
        RecordAssetPathRedirect(from, to);
        MarkDirty(s_LastScanRoot);
        return true;
    }

    bool AssetDatabase::RenameAsset(const std::filesystem::path& assetPath, const std::string& newName)
    {
        if (newName.empty())
            return false;

        std::filesystem::path target = assetPath.parent_path() / newName;
        if (target.extension().empty())
            target.replace_extension(assetPath.extension());

        return MoveAsset(assetPath, target);
    }

    bool AssetDatabase::DeleteAsset(const std::filesystem::path& assetPath)
    {
        std::error_code ec;
        const bool generated = std::filesystem::exists(GetGeneratedRecordPath(assetPath), ec);
        if (ec || generated)
        {
            ConsoleLog::Warning("Permanent delete refused for generated asset; use recoverable Asset Browser deletion.");
            return false;
        }
        if (GetAssetKind(assetPath) == AssetKind::Unknown || !std::filesystem::exists(assetPath, ec) || ec)
            return false;

        std::filesystem::remove(assetPath, ec);
        if (ec)
            return false;

        return DeleteMetaFile(assetPath);
    }

    bool AssetDatabase::RecycleAsset(const std::filesystem::path& assetPath)
    {
        std::error_code ec;
        if (!std::filesystem::exists(assetPath, ec) || ec)
            return false;

        bool isDirectory = std::filesystem::is_directory(assetPath, ec) && !ec;
        bool isRegularFile = std::filesystem::is_regular_file(assetPath, ec) && !ec;
        if (!isDirectory && !isRegularFile)
            return false;

        if (isRegularFile && GetAssetKind(assetPath) == AssetKind::Unknown)
            return false;

        auto metaPath = GetMetaPath(assetPath);

        const bool hasGeneratedRecord = std::filesystem::exists(GetGeneratedRecordPath(assetPath), ec);
        if (ec) return false;
        if (isRegularFile && hasGeneratedRecord)
        {
            // 휴지통 호출을 파일마다 나누면 일부만 삭제될 수 있다. 묶음을 폴더 하나로 전달한다.
            // 생성 이력 내용은 바꾸지 않아 이름 변경 후에도 소유권을 임의로 재승인하지 않는다.
            const auto staging = assetPath.parent_path() /
                (".ccrecycle_" + std::to_string(std::random_device{}()));
            if (!std::filesystem::create_directory(staging, ec) || ec) return false;
            const auto stagedAsset = staging / assetPath.filename();
            if (!MoveAssetBundleFiles(assetPath, stagedAsset))
            {
                std::filesystem::remove(staging, ec);
                return false;
            }
            if (!MovePathToRecycleBin(staging))
            {
                if (!MoveAssetBundleFiles(stagedAsset, assetPath))
                    ConsoleLog::Error("Recycle recovery required; preserve folder: " + staging.string());
                std::filesystem::remove(staging, ec);
                MarkDirty(s_LastScanRoot);
                return false;
            }
            UnregisterMetadataForPath(assetPath);
            MarkDirty(s_LastScanRoot);
            return true;
        }

        // 삭제는 즉시 제거하지 않고 OS 휴지통으로 보낸다.
        // 파일과 sidecar meta를 함께 처리해야 복구했을 때 GUID가 그대로 살아난다.
        if (!MovePathToRecycleBin(assetPath))
            return false;

        if (std::filesystem::exists(metaPath, ec) && !ec)
            MovePathToRecycleBin(metaPath);

        if (isDirectory)
            UnregisterMetadataUnderDirectory(assetPath);
        else
            UnregisterMetadataForPath(assetPath);

        MarkDirty(s_LastScanRoot);
        return true;
    }

    bool AssetDatabase::DeleteMetaFile(const std::filesystem::path& assetPath)
    {
        std::error_code ec;
        auto key = NormalizeKey(assetPath);
        auto guidIt = s_PathToGuid.find(key);
        if (guidIt != s_PathToGuid.end())
            s_GuidToMetadata.erase(guidIt->second);

        auto metaPath = GetMetaPath(assetPath);
        if (std::filesystem::exists(metaPath, ec) && !ec)
            std::filesystem::remove(metaPath, ec);

        s_PathToGuid.erase(key);
        MarkDirty(s_LastScanRoot);
        return !ec;
    }

    AssetReferenceValidationReport AssetDatabase::ValidateProjectReferences(const std::filesystem::path& rootDirectory, bool repairFiles)
    {
        AssetReferenceValidationReport report;
        Scan(rootDirectory);
        AppendOrphanMetaIssues(report);

        std::error_code ec;
        std::vector<std::filesystem::path> filesToValidate;
        std::filesystem::path projectFile = std::filesystem::current_path() / "project.ccproject";
        if (std::filesystem::exists(projectFile, ec) && !ec)
            filesToValidate.push_back(projectFile);
        ec.clear();

        if (std::filesystem::exists(rootDirectory, ec) && !ec)
        {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(
                rootDirectory,
                std::filesystem::directory_options::skip_permission_denied,
                ec))
            {
                if (ec)
                {
                    ec.clear();
                    continue;
                }

                if (!entry.is_regular_file(ec) || ec)
                {
                    ec.clear();
                    continue;
                }

                std::string extension = entry.path().extension().string();
                std::transform(extension.begin(), extension.end(), extension.begin(),
                    [](unsigned char c) { return (char)std::tolower(c); });

                if (extension == ".ccscene" || extension == ".ccprefab" || extension == ".ccmat" || extension == ".hlsl" || extension == ".ccshader" || extension == ".ccvshader" || extension == ".ccanimcontroller" || extension == ".ccavatar")
                    filesToValidate.push_back(entry.path());
            }
        }

        for (const auto& filePath : filesToValidate)
        {
            if (!ValidateReferenceFile(filePath, repairFiles, report))
                ConsoleLog::Warning("Asset reference validation skipped unreadable file: " + filePath.string());
        }

        if (repairFiles && report.RepairedReferences > 0)
        {
            MarkDirty(rootDirectory);
            Scan(rootDirectory);
        }

        LogValidationReport(report, true);

        return report;
    }

    AssetReferenceValidationReport AssetDatabase::ValidateKnownProjectReferences(const std::filesystem::path& rootDirectory, bool repairFiles, bool logCleanReport)
    {
        AssetReferenceValidationReport report;

        // 자동 검증은 에디터 조작 중 자주 호출된다.
        // 전체 assets 재귀 순회는 수동 검사에 맡기고, 여기서는 이미 AssetDatabase가 알고 있는 씬/프리팹만 확인한다.
        ScanIfNeeded(rootDirectory);
        AppendOrphanMetaIssues(report);

        std::vector<std::filesystem::path> filesToValidate;
        std::unordered_set<std::string> seenFiles;

        auto addFile = [&](const std::filesystem::path& path)
            {
                if (path.empty())
                    return;

                std::error_code ec;
                if (!std::filesystem::exists(path, ec) || ec)
                    return;

                std::string key = NormalizeKey(path);
                if (seenFiles.insert(key).second)
                    filesToValidate.push_back(path);
            };

        addFile(std::filesystem::current_path() / "project.ccproject");

        for (const auto& [guid, metadata] : s_GuidToMetadata)
        {
            if (metadata.Type == AssetKind::Scene || metadata.Type == AssetKind::Prefab || metadata.Type == AssetKind::AnimatorController || metadata.Type == AssetKind::Avatar)
                addFile(metadata.SourcePath);
        }

        for (const auto& filePath : filesToValidate)
        {
            if (!ValidateReferenceFile(filePath, repairFiles, report))
                ConsoleLog::Warning("Asset reference validation skipped unreadable file: " + filePath.string());
        }

        if (repairFiles && report.RepairedReferences > 0)
            MarkDirty(rootDirectory);

        LogValidationReport(report, logCleanReport);

        return report;
    }

    std::string AssetDatabase::AssetKindToString(AssetKind kind)
    {
        switch (kind)
        {
            case AssetKind::Scene: return "Scene";
            case AssetKind::Prefab: return "Prefab";
            case AssetKind::Material: return "Material";
            case AssetKind::Shader: return "Shader";
            case AssetKind::VisualShader: return "VisualShader";
            case AssetKind::AnimatorController: return "AnimatorController";
            case AssetKind::Avatar: return "Avatar";
            case AssetKind::Model: return "Model";
            case AssetKind::Texture: return "Texture";
            case AssetKind::Audio: return "Audio";
            case AssetKind::Script: return "Script";
            default: return "Unknown";
        }
    }

    AssetKind AssetDatabase::AssetKindFromString(const std::string& text)
    {
        if (text == "Scene") return AssetKind::Scene;
        if (text == "Prefab") return AssetKind::Prefab;
        if (text == "Material") return AssetKind::Material;
        if (text == "Shader") return AssetKind::Shader;
        if (text == "VisualShader") return AssetKind::VisualShader;
        if (text == "AnimatorController") return AssetKind::AnimatorController;
        if (text == "Avatar") return AssetKind::Avatar;
        if (text == "Model") return AssetKind::Model;
        if (text == "Texture") return AssetKind::Texture;
        if (text == "Audio") return AssetKind::Audio;
        if (text == "Script") return AssetKind::Script;
        return AssetKind::Unknown;
    }
}
