#include "Scripting/ScriptEngine.h"
#include "Core/ConsoleLog.h"
#include "Core/AssetDatabase.h"
#include "Core/PathContext.h"
#include "Core/GameKeyboardInput.h"
#include "Animation/AnimatorIK.h"
#include "Scene/Components.h"
#include "Scene/Entity.h"
#include "Scene/Scene.h"
#include "Scripting/ScriptMetadata.h"
#include "json.hpp"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <locale>
#include <stdexcept>
#include <unordered_map>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace CCEngine
{
    namespace
    {
        using HostHandle = void*;
        using HostfxrInitializeFn = int(__cdecl*)(const wchar_t*, const void*, HostHandle*);
        using HostfxrGetDelegateFn = int(__cdecl*)(HostHandle, int, void**);
        using HostfxrCloseFn = int(__cdecl*)(HostHandle);
        using LoadAssemblyFn = int(__cdecl*)(const wchar_t*, const wchar_t*, const wchar_t*, const wchar_t*, void*, void**);

        using ManagedInitializeFn = int(__cdecl*)(void*, void*, void*, const wchar_t*);
        using ManagedBindKeyboardFn = int(__cdecl*)(void*);
        using ManagedShutdownFn = void(__cdecl*)();
        using ManagedCreateFn = int(__cdecl*)(uint32_t, const char*, const char*);
        using ManagedSetFieldFn = int(__cdecl*)(uint32_t, const char*, const char*);
        using ManagedAnimatorIKFn = int(__cdecl*)(uint32_t, int);
        using ManagedDestroyFn = void(__cdecl*)(uint32_t);
        using ManagedLifecycleFn = void(__cdecl*)(uint32_t, int, float);
        using ManagedPhysicsEventFn = void(__cdecl*)(uint32_t, int, uint32_t);
        using ManagedAnimationEventFn = void(__cdecl*)(uint32_t, const char*, const char*);
        using ManagedUpdateFn = void(__cdecl*)(uint32_t, float);

        using GetTranslationFn = int(__cdecl*)(uint32_t, float*, float*, float*);
        using SetTranslationFn = void(__cdecl*)(uint32_t, float, float, float);
        using LogFn = void(__cdecl*)(const char*, int);

        struct ScriptEngineData
        {
            HMODULE HostfxrModule = nullptr;
            Scene* ActiveScene = nullptr;
            ManagedInitializeFn Initialize = nullptr;
            ManagedBindKeyboardFn BindKeyboard = nullptr;
            ManagedShutdownFn Shutdown = nullptr;
            ManagedCreateFn Create = nullptr;
            ManagedSetFieldFn SetField = nullptr;
            ManagedAnimatorIKFn InvokeAnimatorIK = nullptr;
            ManagedBindKeyboardFn BindIK = nullptr;
            ManagedBindKeyboardFn BindIKRotation = nullptr;
            ManagedDestroyFn Destroy = nullptr;
            ManagedLifecycleFn InvokeLifecycle = nullptr;
            ManagedPhysicsEventFn InvokePhysicsEvent = nullptr;
            ManagedAnimationEventFn InvokeAnimationEvent = nullptr;
            ManagedUpdateFn Update = nullptr;
            bool RuntimeLoaded = false;
            bool Running = false;
        };

        ScriptEngineData s_Data;
        bool s_ManagedCodeWasLoaded = false;
        thread_local AnimatorIKTarget* s_IKTargets = nullptr;
        thread_local uint32_t s_IKOwner = 0;
        int __cdecl SetIKPosition(uint32_t owner, int goal, float x, float y, float z, float weight)
        {
            if (!s_IKTargets || owner != s_IKOwner || goal < 0 || goal >= 4
                || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(weight))
                return 0;
            s_IKTargets[goal].Position = { x, y, z };
            s_IKTargets[goal].Weight = std::clamp(weight, 0.0f, 1.0f);
            return 1;
        }
        int __cdecl SetIKRotation(uint32_t owner, int goal, float x, float y, float z, float w, float weight)
        {
            const double length = double(x) * x + double(y) * y + double(z) * z + double(w) * w;
            if (!s_IKTargets || owner != s_IKOwner || goal < 0 || goal >= 4
                || !std::isfinite(length) || length < 1e-8 || !std::isfinite(weight)) return 0;
            const double inverse = 1.0 / std::sqrt(length);
            s_IKTargets[goal].Rotation = { float(x * inverse), float(y * inverse), float(z * inverse), float(w * inverse) };
            s_IKTargets[goal].RotationWeight = std::clamp(weight, 0.0f, 1.0f);
            return 1;
        }
        struct FailedCreation
        {
            std::string ClassName;
            std::unordered_map<std::string, std::string> Fields;
        };
        std::unordered_map<uint32_t, FailedCreation> s_FailedCreations;

        int __cdecl ReadKeyboard(int key, int query)
        {
            return s_Data.Running ? GameKeyboardInput::Read(key, query) : 0;
        }

        std::filesystem::path FindHostfxr()
        {
            std::vector<std::filesystem::path> roots;
            // 배포 Player는 실행 폴더의 런타임을 먼저 사용한다. 시스템 DOTNET_ROOT를 먼저 보면
            // 개발 PC에서는 되지만 깨끗한 PC에서 실패하는 패키지가 만들어질 수 있다.
            const auto runtimeRoot = PathContext::RuntimeRoot();
            roots.emplace_back((runtimeRoot.empty() ? PathContext::ProjectRoot() : runtimeRoot) / "Runtime" / "dotnet");
            if (const wchar_t* dotnetRoot = _wgetenv(L"DOTNET_ROOT"))
                roots.emplace_back(dotnetRoot);
            roots.emplace_back(L"C:\\Program Files\\dotnet");

            for (const auto& root : roots)
            {
                std::filesystem::path fxrRoot = root / "host" / "fxr";
                std::error_code ec;
                if (!std::filesystem::exists(fxrRoot, ec))
                    continue;

                std::vector<std::filesystem::path> versions;
                for (const auto& entry : std::filesystem::directory_iterator(fxrRoot, ec))
                {
                    if (entry.is_directory())
                        versions.push_back(entry.path());
                }
                std::sort(versions.begin(), versions.end());
                if (!versions.empty())
                    return versions.back() / "hostfxr.dll";
            }
            return {};
        }

        bool LoadManagedFunction(
            LoadAssemblyFn loadAssembly,
            const std::filesystem::path& assemblyPath,
            const wchar_t* methodName,
            void** function)
        {
            // UnmanagedCallersOnly 메서드는 별도 delegate 형식 없이 네이티브 함수 포인터로 꺼낸다.
            const wchar_t* unmanagedCallersOnly = reinterpret_cast<const wchar_t*>(-1);
            constexpr const wchar_t* typeName = L"CCEngine.Internal.ScriptHost, CCEngine.ScriptCore";
            int result = loadAssembly(
                assemblyPath.c_str(),
                typeName,
                methodName,
                unmanagedCallersOnly,
                nullptr,
                function);
            return result == 0 && *function != nullptr;
        }

        int __cdecl GetTranslation(uint32_t entityID, float* x, float* y, float* z)
        {
            if (!s_Data.ActiveScene || !s_Data.ActiveScene->GetRegistry().valid(static_cast<entt::entity>(entityID)))
                return 0;

            Entity entity{ static_cast<entt::entity>(entityID), s_Data.ActiveScene };
            if (!entity.HasComponent<TransformComponent>())
                return 0;

            const auto& value = entity.GetComponent<TransformComponent>().Translation;
            *x = value.x;
            *y = value.y;
            *z = value.z;
            return 1;
        }

        void __cdecl SetTranslation(uint32_t entityID, float x, float y, float z)
        {
            if (!s_Data.ActiveScene || !s_Data.ActiveScene->GetRegistry().valid(static_cast<entt::entity>(entityID)))
                return;

            Entity entity{ static_cast<entt::entity>(entityID), s_Data.ActiveScene };
            if (entity.HasComponent<TransformComponent>())
                entity.GetComponent<TransformComponent>().Translation = { x, y, z };
        }

        void __cdecl LogFromManaged(const char* message, int level)
        {
            if (!message)
                return;

            // 스크립트 로그는 사용자가 의도적으로 남긴 기록이다.
            // 엔진 내부 이벤트를 자동으로 뿌리지 않고, C# Debug API가 넘긴 레벨만 Console에 반영한다.
            const std::string text = std::string("[C#] ") + message;
            switch (level)
            {
            case 1:
                ConsoleLog::Warning(text);
                break;
            case 2:
                ConsoleLog::Error(text);
                break;
            default:
                ConsoleLog::Info(text);
                break;
            }
        }

        template<typename T>
        T ParseFieldNumber(const std::string& text)
        {
            std::istringstream stream(text);
            stream.imbue(std::locale::classic());
            T value{};
            if (!(stream >> value) || !std::isfinite(static_cast<double>(value)))
                throw std::invalid_argument("expected a finite number");
            stream >> std::ws;
            if (!stream.eof())
                throw std::invalid_argument("unexpected characters after number");
            return value;
        }

        std::vector<float> ParseFloatList(const std::string& text)
        {
            std::vector<float> values;
            std::string token;
            std::stringstream stream(text);
            while (std::getline(stream, token, ','))
            {
                values.push_back(ParseFieldNumber<float>(token));
            }
            if (values.size() != 3 || text.empty() || text.back() == ',')
                throw std::invalid_argument("expected exactly three comma-separated numbers");
            return values;
        }

        nlohmann::json BuildFieldOverrideJson(const ScriptComponent& script)
        {
            nlohmann::json fields = nlohmann::json::object();
            const ScriptClassInfo* classInfo = ScriptMetadata::FindClass(script.ClassName);
            if (!classInfo)
                throw std::invalid_argument("compiled script metadata is missing");

            for (const auto& field : classInfo->Fields)
            {
                auto overrideIt = script.FieldOverrides.find(field.Name);
                if (overrideIt == script.FieldOverrides.end())
                    continue;

                const std::string& value = overrideIt->second;
                try
                {
                    // 저장 값은 문자열이지만, C#에 넘길 때는 원래 필드 타입으로 되돌린다.
                    switch (field.Type)
                    {
                    case ScriptFieldType::Float:
                        fields[field.Name] = ParseFieldNumber<float>(value);
                        break;
                    case ScriptFieldType::Int:
                        fields[field.Name] = ParseFieldNumber<int>(value);
                        break;
                    case ScriptFieldType::Bool:
                        if (value != "true" && value != "True" && value != "1"
                            && value != "false" && value != "False" && value != "0")
                            throw std::invalid_argument("expected true/false or 1/0");
                        fields[field.Name] = (value == "true" || value == "1" || value == "True");
                        break;
                    case ScriptFieldType::String:
                        fields[field.Name] = value;
                        break;
                    case ScriptFieldType::Vector3:
                    {
                        auto values = ParseFloatList(value);
                        fields[field.Name] = {
                            { "X", values.size() > 0 ? values[0] : 0.0f },
                            { "Y", values.size() > 1 ? values[1] : 0.0f },
                            { "Z", values.size() > 2 ? values[2] : 0.0f }
                        };
                        break;
                    }
                    default:
                        throw std::invalid_argument("unsupported field type");
                    }
                }
                catch (const std::exception& exception)
                {
                    throw std::invalid_argument("Invalid script field " + script.ClassName + "." + field.Name
                        + ": " + exception.what());
                }
            }

            return fields;
        }

        bool LoadRuntime()
        {
            if (s_Data.RuntimeLoaded)
                return true;

            const auto scriptsRoot = PathContext::AssetRoot() / "Scripts";
            const auto buildRoot = scriptsRoot / "Build";
            const auto runtimeConfig = buildRoot / "CCEngine.ScriptCore.runtimeconfig.json";
            const auto coreAssembly = buildRoot / "CCEngine.ScriptCore.dll";

            if (!std::filesystem::exists(runtimeConfig) || !std::filesystem::exists(coreAssembly))
            {
                ConsoleLog::Error("C# runtime files are missing. runtimeConfig=" + runtimeConfig.string() +
                    " coreAssembly=" + coreAssembly.string());
                return false;
            }

            const auto hostfxrPath = FindHostfxr();
            if (hostfxrPath.empty())
            {
                ConsoleLog::Error(".NET hostfxr was not found. Install the .NET 8 x64 runtime.");
                return false;
            }

            s_Data.HostfxrModule = LoadLibraryW(hostfxrPath.c_str());
            if (!s_Data.HostfxrModule)
            {
                ConsoleLog::Error("Failed to load hostfxr.dll.");
                return false;
            }

            auto initializeForConfig = reinterpret_cast<HostfxrInitializeFn>(
                GetProcAddress(s_Data.HostfxrModule, "hostfxr_initialize_for_runtime_config"));
            auto getRuntimeDelegate = reinterpret_cast<HostfxrGetDelegateFn>(
                GetProcAddress(s_Data.HostfxrModule, "hostfxr_get_runtime_delegate"));
            auto closeHost = reinterpret_cast<HostfxrCloseFn>(
                GetProcAddress(s_Data.HostfxrModule, "hostfxr_close"));

            if (!initializeForConfig || !getRuntimeDelegate || !closeHost)
            {
                ConsoleLog::Error("The installed hostfxr does not expose the required hosting API.");
                return false;
            }

            HostHandle host = nullptr;
            if (initializeForConfig(runtimeConfig.c_str(), nullptr, &host) != 0 || !host)
            {
                ConsoleLog::Error("Failed to initialize the .NET runtime.");
                return false;
            }

            // hostfxr delegate type 5는 어셈블리에서 정적 진입점을 찾는 함수다.
            LoadAssemblyFn loadAssembly = nullptr;
            int delegateResult = getRuntimeDelegate(host, 5, reinterpret_cast<void**>(&loadAssembly));
            closeHost(host);
            if (delegateResult != 0 || !loadAssembly)
            {
                ConsoleLog::Error("Failed to acquire the .NET assembly loader.");
                return false;
            }

            // Stop/Shutdown만으로 사용자 코드의 정적 객체·백그라운드 참조가 사라졌다고 증명할 수 없다.
            s_ManagedCodeWasLoaded = true;
            bool loaded =
                LoadManagedFunction(loadAssembly, coreAssembly, L"Initialize", reinterpret_cast<void**>(&s_Data.Initialize)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"BindKeyboardInputV1", reinterpret_cast<void**>(&s_Data.BindKeyboard)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"Shutdown", reinterpret_cast<void**>(&s_Data.Shutdown)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"CreateInstance", reinterpret_cast<void**>(&s_Data.Create)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"SetInstanceFieldV1", reinterpret_cast<void**>(&s_Data.SetField)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"InvokeAnimatorIKV1", reinterpret_cast<void**>(&s_Data.InvokeAnimatorIK)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"BindIKPositionV1", reinterpret_cast<void**>(&s_Data.BindIK)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"BindIKRotationV1", reinterpret_cast<void**>(&s_Data.BindIKRotation)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"DestroyInstance", reinterpret_cast<void**>(&s_Data.Destroy)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"InvokeLifecycleInstance", reinterpret_cast<void**>(&s_Data.InvokeLifecycle)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"InvokePhysicsEventInstance", reinterpret_cast<void**>(&s_Data.InvokePhysicsEvent)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"InvokeAnimationEventInstance", reinterpret_cast<void**>(&s_Data.InvokeAnimationEvent)) &&
                LoadManagedFunction(loadAssembly, coreAssembly, L"UpdateInstance", reinterpret_cast<void**>(&s_Data.Update));

            if (!loaded)
            {
                ConsoleLog::Error("Failed to bind C# script entry points. Rebuild ScriptCore and GameScripts for this engine version.");
                return false;
            }

            s_Data.RuntimeLoaded = true;
            return true;
        }
    }

    bool ScriptEngine::Start(Scene* scene)
    {
        s_FailedCreations.clear();
        GameKeyboardInput::Reset();
        if (!scene || !LoadRuntime())
            return false;

        const auto gameAssembly = PathContext::AssetRoot() / "Scripts" / "Build" / "GameScripts.dll";
        if (!std::filesystem::exists(gameAssembly))
        {
            ConsoleLog::Error("GameScripts.dll is missing. Run assets/Scripts/BuildScripts.ps1.");
            return false;
        }

        s_Data.ActiveScene = scene;
        int result = s_Data.Initialize(
            reinterpret_cast<void*>(static_cast<GetTranslationFn>(&GetTranslation)),
            reinterpret_cast<void*>(static_cast<SetTranslationFn>(&SetTranslation)),
            reinterpret_cast<void*>(static_cast<LogFn>(&LogFromManaged)),
            gameAssembly.c_str());
        s_Data.Running = result == 0;
        if (s_Data.Running && (s_Data.BindKeyboard(reinterpret_cast<void*>(&ReadKeyboard)) != 1
            || s_Data.BindIK(reinterpret_cast<void*>(&SetIKPosition)) != 1
            || s_Data.BindIKRotation(reinterpret_cast<void*>(&SetIKRotation)) != 1))
        {
            s_Data.Shutdown();
            s_Data.Running = false;
        }
        if (!s_Data.Running)
        {
            s_Data.ActiveScene = nullptr;
            ConsoleLog::Error("Failed to load the C# game script assembly.");
        }
        return s_Data.Running;
    }

    void ScriptEngine::Stop()
    {
        s_FailedCreations.clear();
        GameKeyboardInput::Reset();
        if (s_Data.Running && s_Data.Shutdown)
            s_Data.Shutdown();
        s_Data.Running = false;
        s_Data.ActiveScene = nullptr;
    }

    void ScriptEngine::Shutdown()
    {
        Stop();

        // hostfxr.dll은 C# 런타임을 붙이기 위해 명시적으로 로드한 모듈이다.
        // 엔진 종료 시 핸들을 놓아야 다음 실행과 누수 검사에서 스크립트 호스트 상태가 남지 않는다.
        if (s_Data.HostfxrModule)
        {
            FreeLibrary(s_Data.HostfxrModule);
            s_Data.HostfxrModule = nullptr;
        }

        s_Data.Initialize = nullptr;
        s_Data.BindKeyboard = nullptr;
        s_Data.Shutdown = nullptr;
        s_Data.Create = nullptr;
        s_Data.SetField = nullptr;
        s_Data.InvokeAnimatorIK = nullptr;
        s_Data.BindIK = nullptr;
        s_Data.BindIKRotation = nullptr;
        s_Data.Destroy = nullptr;
        s_Data.InvokeLifecycle = nullptr;
        s_Data.InvokePhysicsEvent = nullptr;
        s_Data.InvokeAnimationEvent = nullptr;
        s_Data.Update = nullptr;
        s_Data.RuntimeLoaded = false;
    }

    bool ScriptEngine::CreateInstance(uint32_t entityID, const ScriptComponent& script)
    {
        if (!s_Data.Running || script.ClassName.empty())
            return false;

        const auto failure = s_FailedCreations.find(entityID);
        if (failure != s_FailedCreations.end() && failure->second.ClassName == script.ClassName
            && failure->second.Fields == script.FieldOverrides)
            return false;

        // Scene은 아직 생성되지 않은 인스턴스를 매 프레임 확인한다. 같은 실패를 반복하지 않고
        // 타입/저장 값 변경 또는 다음 Play에서 다시 시도한다. 잘못된 값을 기본값으로 숨기지 않는다.
        s_FailedCreations[entityID] = { script.ClassName, script.FieldOverrides };
        try
        {
            const std::string fieldsJson = BuildFieldOverrideJson(script).dump();
            if (s_Data.Create(entityID, script.ClassName.c_str(), fieldsJson.c_str()) != 0)
                return false;
        }
        catch (const std::exception& exception)
        {
            ConsoleLog::Error("C# instance creation failed (entity " + std::to_string(entityID) + ", "
                + script.ClassName + "): " + exception.what() + ". Fix the value/type or restart Play.");
            return false;
        }
        s_FailedCreations.erase(entityID);
        return true;
    }

    bool ScriptEngine::SetInstanceField(uint32_t entityID, const std::string& fieldName, const std::string& value)
    {
        if (!s_Data.Running || !s_Data.ActiveScene || !s_Data.SetField)
            return false;
        const auto handle = static_cast<entt::entity>(entityID);
        auto& registry = s_Data.ActiveScene->GetRegistry();
        if (!registry.valid(handle) || !registry.all_of<ScriptComponent>(handle))
            return false;
        const auto& script = registry.get<ScriptComponent>(handle);
        try
        {
            const auto* metadata = ScriptMetadata::FindClass(script.ClassName);
            if (!metadata)
                throw std::invalid_argument("script metadata is missing");
            const auto field = std::find_if(metadata->Fields.begin(), metadata->Fields.end(),
                [&](const ScriptFieldInfo& item) { return item.Name == fieldName; });
            if (field == metadata->Fields.end() || field->ReadOnly || field->Display == ScriptFieldDisplay::ReadOnly)
                throw std::invalid_argument("field is missing or read-only");

            // 전체 override를 재주입하면 게임 로직이 변경한 다른 필드를 덮어쓴다. 편집한 값 하나만 보낸다.
            ScriptComponent edit;
            edit.ClassName = script.ClassName;
            edit.FieldOverrides[fieldName] = value;
            const auto fields = BuildFieldOverrideJson(edit);
            if (!fields.contains(fieldName))
                throw std::invalid_argument("field type cannot be serialized");
            if (s_Data.SetField(entityID, script.ClassName.c_str(), fields.dump().c_str()) != 0)
                return false;
            return true;
        }
        catch (const std::exception& exception)
        {
            ConsoleLog::Error("C# field edit rejected (entity " + std::to_string(entityID) + ", "
                + script.ClassName + "." + fieldName + "): " + exception.what());
            return false;
        }
    }

    void ScriptEngine::DestroyInstance(uint32_t entityID)
    {
        s_FailedCreations.erase(entityID);
        if (s_Data.Running)
            s_Data.Destroy(entityID);
    }

    void ScriptEngine::InvokeLifecycle(uint32_t entityID, ScriptLifecycleEvent eventType, float deltaTime)
    {
        if (s_Data.Running && s_Data.InvokeLifecycle)
            s_Data.InvokeLifecycle(entityID, static_cast<int>(eventType), deltaTime);
    }

    void ScriptEngine::InvokePhysicsEvent(uint32_t entityID, ScriptPhysicsEvent eventType, uint32_t otherEntityID)
    {
        if (s_Data.Running && s_Data.InvokePhysicsEvent)
            s_Data.InvokePhysicsEvent(entityID, static_cast<int>(eventType), otherEntityID);
    }

    void ScriptEngine::InvokeAnimatorIK(uint32_t entityID, int layerIndex, AnimatorIKTarget* targets)
    {
        if (!s_Data.Running || !s_Data.ActiveScene || !s_Data.InvokeAnimatorIK || layerIndex < 0)
            return;
        auto& registry = s_Data.ActiveScene->GetRegistry();
        const auto handle = static_cast<entt::entity>(entityID);
        if (!registry.valid(handle) || !registry.all_of<ScriptComponent, AnimatorComponent>(handle))
            return;
        if (!s_Data.ActiveScene->IsEntityActiveInHierarchy(Entity{ handle, s_Data.ActiveScene }))
            return;
        const auto& script = registry.get<ScriptComponent>(handle);
        const auto& animator = registry.get<AnimatorComponent>(handle);
        if (!script.Enabled || !script.RuntimeInstanceCreated || !script.RuntimeEnabledCalled || !script.RuntimeStartCalled
            || static_cast<size_t>(layerIndex) >= animator.Layers.size())
            return;
        const auto& layer = animator.Layers[layerIndex];
        if (!layer.IKPass || layer.Exited || !std::isfinite(layer.Weight) || layer.Weight <= 0.0001f)
            return;
        // 목표는 해당 콜백·스레드·오브젝트에만 유효하다. 이전 프레임이나 다른 레이어로 넘기지 않는다.
        struct RestoreContext
        {
            AnimatorIKTarget* Targets = s_IKTargets;
            uint32_t Owner = s_IKOwner;
            ~RestoreContext() { s_IKTargets = Targets; s_IKOwner = Owner; }
        } restore;
        s_IKTargets = targets;
        s_IKOwner = entityID;
        if (s_Data.InvokeAnimatorIK(entityID, layerIndex) != 1 && targets)
            for (int i = 0; i < 4; ++i) targets[i] = {};
    }

    void ScriptEngine::InvokeAnimationEvent(uint32_t entityID, const char* functionName, const char* stringArgument)
    {
        if (s_Data.Running && s_Data.InvokeAnimationEvent)
            s_Data.InvokeAnimationEvent(entityID, functionName ? functionName : "", stringArgument ? stringArgument : "");
    }

    void ScriptEngine::UpdateInstance(uint32_t entityID, float deltaTime)
    {
        if (s_Data.Running)
            s_Data.Update(entityID, deltaTime);
    }

    ExternalAssetReferences ScriptEngine::CollectAssetReferences()
    {
        ExternalAssetReferences result;
        result.Complete = !s_ManagedCodeWasLoaded && !s_Data.Running;
        if (!result.Complete)
            result.Reason = "managed code has been loaded; dynamic references remain unverified until a new editor process";
        return result;
    }

    bool ScriptEngine::IsRunning()
    {
        return s_Data.Running;
    }
}
