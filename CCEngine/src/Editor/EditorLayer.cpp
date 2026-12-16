#include "EditorLayer.h"
#include "Animation/Animator.h"
#include "Animation/AnimatorControllerAsset.h"
#include "Renderer/Renderer.h"
#include "Renderer/Renderer2D.h"
#include "Renderer/Renderer3D.h"
#include "Renderer/UIRenderer.h"
#include "Renderer/RenderCommand.h"
#include "Renderer/MeshFactory.h"
#include "Renderer/Texture.h"
#include "Renderer/Font.h"
#include "Renderer/RendererHandle.h"
#include "Renderer/ShaderCompiler.h"
#include "Renderer/RuntimeShaderLibrary.h"
#include "Renderer/ShaderAsset.h"
#include "Renderer/VisualShaderAsset.h"
#include "Editor/EditorQATestRunner.h"
#include "Physics/PhysicsWorld3D.h"
#include "Scene/Components.h"
#include "Scene/PrefabSerializer.h"
#include "Scene/SceneSerializer.h"
#include "Scripting/ScriptCompiler.h"
#include "Core/GameKeyboardInput.h"
#include "UI/ScriptFieldWidget.h"
#include "Utils/PlatformUtils.h"
#include "Utils/MathUtils.h"
#include "Renderer/ModelImporter.h"
#include <map>
#include <set>
#include "Application.h"
#include "UI/HierarchyItem.h"
#include "UI/DockManager.h"
#include "UI/AnimatorGraphPanel.h"
#include "UI/InspectorPanel.h"
#include "UI/InspectorRegistry.h"
#include "UI/InspectorItem.h"
#include "UI/InspectorUtils.h"
#include "UI/KeyBindingPickerPanel.h"
#include "UI/MaterialGraphPanel.h"
#include "Core/AssetDatabase.h"
#include <windows.h>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Events/Event.h"
#include "Events/MouseEvent.h"

namespace CCEngine {
    namespace
    {
        // 에디터 프레임 멈춤을 다시 추적할 때만 true로 바꾼다.
        // 기본값은 꺼 둬서 평상시 콘솔 로그와 단계 기록이 프레임을 건드리지 않게 한다.
        constexpr bool kEnableEditorHitchProfiler = false;

        struct EditorHitchStage
        {
            const char* Name = "";
            double Milliseconds = 0.0;
        };

        bool RunColliderUndoRegressionCheck(std::string& message)
        {
            Scene* scene = new Scene();
            Entity selected = scene->CreateEntity("Collider Undo QA");
            Entity secondary = scene->CreateEntity("Collider Undo QA Secondary");
            selected.AddComponent<SphereCollider3DComponent>().Radius = 0.5f;
            secondary.AddComponent<SphereCollider3DComponent>().Radius = 1.0f;

            EditorUndoManager undo;
            undo.SetCallbacks({
                [&scene]() { return scene; },
                [&scene](Scene* replacement)
                {
                    delete scene;
                    scene = replacement;
                },
                [&selected]() { return selected; },
                [&selected](Entity entity) { selected = entity; },
                []() { return false; },
                []() { return false; },
                []() {}
            });

            undo.BeginSceneStructureChange("Edit Collider");
            selected.GetComponent<SphereCollider3DComponent>().Radius = 0.75f;
            secondary.GetComponent<SphereCollider3DComponent>().Radius = 1.25f;
            undo.CommitSceneStructureChange();
            bool recordedOnce = undo.GetSceneUndoStack().size() == 1;

            undo.Undo();
            Entity undoPrimary = scene->FindEntityByName("Collider Undo QA");
            Entity undoSecondary = scene->FindEntityByName("Collider Undo QA Secondary");
            bool undoRestored = undoPrimary && undoSecondary &&
                std::abs(undoPrimary.GetComponent<SphereCollider3DComponent>().Radius - 0.5f) <= 0.0001f &&
                std::abs(undoSecondary.GetComponent<SphereCollider3DComponent>().Radius - 1.0f) <= 0.0001f;
            undo.Redo();
            Entity redoPrimary = scene->FindEntityByName("Collider Undo QA");
            Entity redoSecondary = scene->FindEntityByName("Collider Undo QA Secondary");
            bool redoRestored = redoPrimary && redoSecondary &&
                std::abs(redoPrimary.GetComponent<SphereCollider3DComponent>().Radius - 0.75f) <= 0.0001f &&
                std::abs(redoSecondary.GetComponent<SphereCollider3DComponent>().Radius - 1.25f) <= 0.0001f;

            delete scene;
            if (!recordedOnce || !undoRestored || !redoRestored)
            {
                message = "Collider drag was not recorded as one Undo command or did not restore Radius.";
                return false;
            }

            message = "One Collider edit Undo/Redo restored both selected objects.";
            return true;
        }

        std::filesystem::path GetEditorExecutableDirectory()
        {
            wchar_t path[32768] = {};
            const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
            return length > 0 && length < std::size(path)
                ? std::filesystem::path(path).parent_path()
                : std::filesystem::path{};
        }

        bool RunBuildCancellationRegressionCheck(std::string& message)
        {
            const std::filesystem::path sourceProjectRoot = std::filesystem::current_path();
            GameBuildProfile profile;
            std::string profileError;
            if (!profile.Load(sourceProjectRoot / "BuildProfile.ccbuildprofile", profileError))
            {
                message = "Could not load the build profile: " + profileError;
                return false;
            }

            const auto uniqueId = std::chrono::steady_clock::now().time_since_epoch().count();
            const std::filesystem::path qaRoot = sourceProjectRoot.parent_path() / "local" / "qa" / "editor-build-cancel" / std::to_string(uniqueId);
            const std::filesystem::path projectRoot = qaRoot / "Project";
            const std::filesystem::path outputDirectory = qaRoot / "PreviousBuild";
            const std::filesystem::path sentinel = outputDirectory / "previous-build.txt";
            std::error_code ec;
            std::filesystem::create_directories(outputDirectory, ec);
            if (ec)
            {
                message = "Could not create the cancellation QA directory.";
                return false;
            }

            // 실행 중인 에디터가 원본 ScriptCore DLL을 사용하고 있으므로 같은 프로젝트를
            // 다시 컴파일하면 파일 잠금이 발생한다. 필요한 입력만 격리 복사해 실제 빌드 경로를 검증한다.
            std::filesystem::create_directories(projectRoot / "assets" / "scenes", ec);
            std::filesystem::create_directories(projectRoot / "assets" / "fonts", ec);
            std::filesystem::copy(sourceProjectRoot / "assets" / "Scripts", projectRoot / "assets" / "Scripts",
                std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
            if (!ec)
                std::filesystem::copy(sourceProjectRoot / "assets" / "shaders", projectRoot / "assets" / "shaders",
                    std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
            if (!ec)
            {
                std::filesystem::copy_file(
                    sourceProjectRoot / "assets" / "fonts" / "NotoSansKR-VariableFont_wght.ttf",
                    projectRoot / "assets" / "fonts" / "NotoSansKR-VariableFont_wght.ttf",
                    std::filesystem::copy_options::overwrite_existing, ec);
            }
            if (ec)
            {
                message = "Could not prepare an isolated project for cancellation QA: " + ec.message();
                return false;
            }

            {
                std::ofstream project(projectRoot / "project.ccproject", std::ios::trunc);
                project << R"({"ProjectName":"Build Cancel QA","GameWidth":640,"GameHeight":360,"StartSceneGuid":"ca11ca11ca11ca11ca11ca11ca11ca11","StartScenePath":"assets/scenes/CancelQA.ccscene"})";
                std::ofstream scene(projectRoot / "assets" / "scenes" / "CancelQA.ccscene", std::ios::trunc);
                scene << R"({"Entities":[{"Entity":1048576,"ActiveComponent":{"ActiveSelf":true},"TagComponent":{"Tag":"Main Camera"},"TransformComponent":{"Translation":[0.0,0.0,-5.0],"Rotation":[0.0,0.0,0.0],"QuaternionRotation":[0.0,0.0,0.0,1.0],"Scale":[1.0,1.0,1.0]},"CameraComponent":{"Primary":true,"FOV":45.0,"NearClip":0.1,"FarClip":1000.0}}]})";
            }

            {
                std::ofstream marker(outputDirectory / ".ccengine-build", std::ios::trunc);
                marker << "CCEngine Build Output";
                std::ofstream sentinelOutput(sentinel, std::ios::trunc);
                sentinelOutput << "preserve-me";
            }

            const auto& data = profile.Data();
            GameBuildRequest request;
            request.ProjectRoot = projectRoot;
            request.OutputDirectory = outputDirectory;
            request.BinaryDirectory = GetEditorExecutableDirectory();
            request.ProductName = data.ProductName;
            request.ProductVersion = data.ProductVersion;
            request.UpdateChannel = data.UpdateChannel;
            request.ExecutableName = data.ExecutableName;
            request.DevelopmentBuild = data.Configuration == GameBuildConfiguration::Development;
            request.ManagedRuntime = data.ManagedRuntime;
            request.PlayerWindowMode = data.PlayerWindowMode;
            request.IncludeDebugSymbols = data.IncludeDebugSymbols;
            request.ExcludeLicensedSampleAssets = data.ExcludeLicensedSampleAssets;
            request.VerifyPlayerFrame = true;
            request.AllowDevelopmentShaderFallback = data.AllowDevelopmentShaderFallback;
            request.AlwaysIncludeAssets.clear();
            request.CancelRequested = std::make_shared<std::atomic_bool>(false);

            bool reachedSmokeTest = false;
            request.Progress = [&](const std::string& stage, float, const std::filesystem::path&)
            {
                if (stage == "Player Smoke Test")
                {
                    reachedSmokeTest = true;
                    request.CancelRequested->store(true);
                }
            };

            const GameBuildReport report = GameBuildService().Build(request);
            const bool cancelReported = std::any_of(report.Messages.begin(), report.Messages.end(), [](const GameBuildMessage& item)
            {
                return item.Stage == "Cancel";
            });

            std::ifstream sentinelInput(sentinel);
            std::string sentinelText;
            sentinelInput >> sentinelText;
            const bool previousBuildPreserved = sentinelText == "preserve-me";
            const bool stagingRemoved = !std::filesystem::exists(outputDirectory.string() + ".staging", ec);

            const bool passed = !report.Success && reachedSmokeTest && cancelReported && previousBuildPreserved && stagingRemoved;
            if (passed)
            {
                // 테스트가 만든 소유 폴더만 지운다. 기존 프로젝트 Build 출력은 건드리지 않는다.
                std::filesystem::remove_all(qaRoot, ec);
                message = "Smoke-test cancellation completed, removed staging, and preserved the previous successful output.";
            }
            else
            {
                std::ostringstream details;
                details << "success=" << report.Success
                    << ", reachedSmoke=" << reachedSmokeTest
                    << ", cancelReported=" << cancelReported
                    << ", previousPreserved=" << previousBuildPreserved
                    << ", stagingRemoved=" << stagingRemoved
                    << ", evidence=" << qaRoot.string();
                for (const auto& item : report.Messages)
                    details << " | " << item.Stage << ": " << item.Message;
                message = details.str();
            }
            return passed;
        }

        double ToMilliseconds(std::chrono::steady_clock::duration duration)
        {
            return std::chrono::duration<double, std::milli>(duration).count();
        }

        void AddEditorHitchStage(std::vector<EditorHitchStage>& stages, const char* name, std::chrono::steady_clock::time_point startedAt)
        {
            if (!kEnableEditorHitchProfiler)
                return;

            stages.push_back({ name, ToMilliseconds(std::chrono::steady_clock::now() - startedAt) });
        }

        void ReportEditorHitch(std::chrono::steady_clock::time_point frameStartedAt, const std::vector<EditorHitchStage>& stages)
        {
            if (!kEnableEditorHitchProfiler)
                return;

            double totalMs = ToMilliseconds(std::chrono::steady_clock::now() - frameStartedAt);
            double worstStageMs = 0.0;
            for (const EditorHitchStage& stage : stages)
                worstStageMs = (std::max)(worstStageMs, stage.Milliseconds);

            if (totalMs < 16.0 && worstStageMs < 6.0)
                return;

            static auto s_LastReportTime = std::chrono::steady_clock::now() - std::chrono::seconds(2);
            auto now = std::chrono::steady_clock::now();
            if (now - s_LastReportTime < std::chrono::seconds(1))
                return;
            s_LastReportTime = now;

            // 에디터 히치는 대부분 특정 관리 작업이 프레임 안에 끼어들 때 생긴다.
            // 단계별 시간을 남겨 두면 감으로 고치지 않고 병목을 바로 좁힐 수 있다.
            std::ostringstream stream;
            stream << "[Hitch] EditorLayer total=" << std::fixed << std::setprecision(2) << totalMs << "ms";
            for (const EditorHitchStage& stage : stages)
                stream << " | " << stage.Name << "=" << std::fixed << std::setprecision(2) << stage.Milliseconds << "ms";
            stream << '\n';

            OutputDebugStringA(stream.str().c_str());
            std::cout << stream.str();
        }

        std::shared_ptr<Mesh> CreateDefaultMeshForType(MeshComponent::MeshType type)
        {
            switch (type)
            {
                case MeshComponent::MeshType::Cube: return MeshFactory::CreateCube();
                case MeshComponent::MeshType::Sphere: return MeshFactory::CreateSphere();
                case MeshComponent::MeshType::Capsule: return MeshFactory::CreateCapsule();
                case MeshComponent::MeshType::Cylinder: return MeshFactory::CreateCylinder();
                case MeshComponent::MeshType::Plane: return MeshFactory::CreatePlane();
                case MeshComponent::MeshType::Quad: return MeshFactory::CreateQuad();
                case MeshComponent::MeshType::Torus: return MeshFactory::CreateTorus();
                default: return nullptr;
            }
        }

        std::string MakeSafeAssetFileName(const std::string& name)
        {
            std::string result;
            result.reserve(name.size());

            for (char c : name)
            {
                unsigned char uc = static_cast<unsigned char>(c);
                if (std::isalnum(uc) || c == '_' || c == '-' || c == ' ')
                    result.push_back(c);
                else
                    result.push_back('_');
            }

            while (!result.empty() && result.back() == ' ')
                result.pop_back();

            return result.empty() ? "Prefab" : result;
        }

        std::filesystem::path MakeUniquePrefabPath(const std::filesystem::path& directory, const std::string& baseName)
        {
            std::filesystem::path safeBase = MakeSafeAssetFileName(baseName);
            std::filesystem::path candidate = directory / (safeBase.string() + ".ccprefab");

            int index = 1;
            while (std::filesystem::exists(candidate))
            {
                candidate = directory / (safeBase.string() + " " + std::to_string(index) + ".ccprefab");
                ++index;
            }

            return candidate;
        }

        std::string ToLowerPathString(const std::filesystem::path& path)
        {
            std::string text = path.lexically_normal().generic_string();
            std::transform(text.begin(), text.end(), text.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        std::filesystem::path MakeAbsoluteNormalizedPath(const std::filesystem::path& path)
        {
            std::error_code ec;
            std::filesystem::path absolutePath = std::filesystem::absolute(path, ec);
            if (ec)
                absolutePath = path;
            return absolutePath.lexically_normal();
        }

        bool IsPathUnderDirectory(const std::filesystem::path& path, const std::filesystem::path& directory)
        {
            std::string pathText = ToLowerPathString(MakeAbsoluteNormalizedPath(path));
            std::string directoryText = ToLowerPathString(MakeAbsoluteNormalizedPath(directory));

            if (pathText == directoryText)
                return true;
            if (!directoryText.empty() && directoryText.back() != '/')
                directoryText.push_back('/');

            return pathText.rfind(directoryText, 0) == 0;
        }

        bool HasExtension(const std::filesystem::path& path, const std::string& expectedExtension)
        {
            std::string extension = path.extension().generic_string();
            std::transform(extension.begin(), extension.end(), extension.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return extension == expectedExtension;
        }

        bool IsIgnoredAssetWatcherPath(const std::filesystem::path& path)
        {
            std::filesystem::path assetsRoot = std::filesystem::current_path() / "assets";
            std::filesystem::path scriptBuildDirectory = assetsRoot / "Scripts" / "Build";

            // meta는 AssetDatabase가 에셋을 정리하면서 직접 쓰는 sidecar 파일이다.
            // 이것까지 다시 변경으로 처리하면 "스캔 -> meta 저장 -> 감지 -> 스캔" 루프가 생긴다.
            if (HasExtension(path, ".meta"))
                return true;

            // 스크립트 런타임 DLL/PDB는 에디터가 만들어내는 산출물이다.
            // 이 파일들까지 에셋 변경으로 처리하면 아무 입력이 없어도 전체 assets 스캔이 반복된다.
            if (IsPathUnderDirectory(path, scriptBuildDirectory))
                return true;

            return false;
        }

        DirectX::XMMATRIX GetEditorLocalTransform(Entity entity)
        {
            auto& tc = entity.GetComponent<TransformComponent>();
            return DirectX::XMMatrixScaling(tc.Scale.x, tc.Scale.y, tc.Scale.z) *
                DirectX::XMMatrixRotationQuaternion(DirectX::XMLoadFloat4(&tc.QuaternionRotation)) *
                DirectX::XMMatrixTranslation(tc.Translation.x, tc.Translation.y, tc.Translation.z);
        }

        DirectX::XMMATRIX GetEditorWorldTransform(Entity entity)
        {
            DirectX::XMMATRIX transform = GetEditorLocalTransform(entity);

            if (entity.HasComponent<RelationshipComponent>())
            {
                entt::entity parentID = entity.GetComponent<RelationshipComponent>().Parent;
                if (parentID != entt::null)
                    transform = transform * GetEditorWorldTransform(Entity{ parentID, entity.GetScene() });
            }

            return transform;
        }

        DirectX::XMFLOAT3 GetEditorWorldPosition(Entity entity)
        {
            DirectX::XMFLOAT3 position = { 0.0f, 0.0f, 0.0f };
            if (!entity || !entity.HasComponent<TransformComponent>())
                return position;

            DirectX::XMStoreFloat3(&position, GetEditorWorldTransform(entity).r[3]);
            return position;
        }

        void AccumulateFrameBounds(Entity entity, DirectX::XMVECTOR& minPoint, DirectX::XMVECTOR& maxPoint, bool& hasPoint)
        {
            if (!entity || !entity.HasComponent<TransformComponent>())
                return;

            DirectX::XMFLOAT3 worldPosition = GetEditorWorldPosition(entity);
            DirectX::XMVECTOR point = DirectX::XMLoadFloat3(&worldPosition);

            if (!hasPoint)
            {
                minPoint = point;
                maxPoint = point;
                hasPoint = true;
            }
            else
            {
                minPoint = DirectX::XMVectorMin(minPoint, point);
                maxPoint = DirectX::XMVectorMax(maxPoint, point);
            }

            if (!entity.HasComponent<RelationshipComponent>())
                return;

            for (entt::entity childID : entity.GetComponent<RelationshipComponent>().Children)
                AccumulateFrameBounds(Entity{ childID, entity.GetScene() }, minPoint, maxPoint, hasPoint);
        }

        DirectX::XMFLOAT3 TransformPoint(const DirectX::XMFLOAT3& point, DirectX::XMMATRIX transform)
        {
            DirectX::XMFLOAT3 result;
            DirectX::XMStoreFloat3(&result, DirectX::XMVector3TransformCoord(DirectX::XMLoadFloat3(&point), transform));
            return result;
        }

        void DrawWorldDebugLine(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b, float thickness, const DirectX::XMFLOAT4& color)
        {
            float dx = b.x - a.x;
            float dy = b.y - a.y;
            float length = std::sqrt(dx * dx + dy * dy);
            if (length <= 0.0001f)
                return;

            DirectX::XMFLOAT3 center = {
                (a.x + b.x) * 0.5f,
                (a.y + b.y) * 0.5f,
                (a.z + b.z) * 0.5f
            };

            float angle = std::atan2(dy, dx);
            auto drawLineQuad = [&](float drawThickness, const DirectX::XMFLOAT4& drawColor)
                {
                    DirectX::XMMATRIX transform =
                        DirectX::XMMatrixScaling(length, drawThickness, 1.0f) *
                        DirectX::XMMatrixRotationZ(angle) *
                        DirectX::XMMatrixTranslation(center.x, center.y, center.z + 0.035f);
                    Renderer2D::DrawQuad(transform, drawColor, -1);
                };

            // 밝은 선만 그리면 같은 밝기의 메쉬 위에서 콜라이더 경계가 사라져 보인다.
            // 어두운 받침선을 먼저 깔고 실제 색을 얹어 상용 에디터의 outline처럼 읽히게 한다.
            drawLineQuad(thickness * 1.9f, { 0.02f, 0.02f, 0.02f, 0.82f });
            drawLineQuad(thickness, color);
        }

        void DrawWorldDebugLine3D(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b, const DirectX::XMFLOAT3& cameraPosition, float thickness, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMVECTOR start = DirectX::XMLoadFloat3(&a);
            DirectX::XMVECTOR end = DirectX::XMLoadFloat3(&b);
            DirectX::XMVECTOR line = DirectX::XMVectorSubtract(end, start);
            float length = DirectX::XMVectorGetX(DirectX::XMVector3Length(line));
            if (length <= 0.0001f)
                return;

            DirectX::XMVECTOR center = DirectX::XMVectorScale(DirectX::XMVectorAdd(start, end), 0.5f);
            DirectX::XMVECTOR lineAxis = DirectX::XMVector3Normalize(line);
            DirectX::XMVECTOR camera = DirectX::XMLoadFloat3(&cameraPosition);
            DirectX::XMVECTOR toCamera = DirectX::XMVectorSubtract(camera, center);
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(toCamera)) <= 0.0001f)
                toCamera = DirectX::XMVectorSet(0.0f, 0.0f, -1.0f, 0.0f);

            DirectX::XMVECTOR side = DirectX::XMVector3Cross(lineAxis, toCamera);
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(side)) <= 0.0001f)
                side = DirectX::XMVector3Cross(lineAxis, DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(side)) <= 0.0001f)
                side = DirectX::XMVector3Cross(lineAxis, DirectX::XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f));
            side = DirectX::XMVector3Normalize(side);

            DirectX::XMVECTOR normal = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(side, lineAxis));
            DirectX::XMVECTOR xAxis = DirectX::XMVectorScale(lineAxis, length);
            DirectX::XMVECTOR yAxis = DirectX::XMVectorScale(side, thickness);
            DirectX::XMVECTOR zAxis = DirectX::XMVectorScale(normal, thickness);

            DirectX::XMFLOAT3 x, y, z, c;
            DirectX::XMStoreFloat3(&x, xAxis);
            DirectX::XMStoreFloat3(&y, yAxis);
            DirectX::XMStoreFloat3(&z, zAxis);
            DirectX::XMStoreFloat3(&c, center);

            auto drawBillboardLine = [&](float drawThickness, const DirectX::XMFLOAT4& drawColor)
                {
                    DirectX::XMVECTOR drawYAxis = DirectX::XMVectorScale(side, drawThickness);
                    DirectX::XMFLOAT3 drawY;
                    DirectX::XMStoreFloat3(&drawY, drawYAxis);

                    // 3D 와이어는 선분마다 카메라를 향하는 얇은 사각형으로 그린다.
                    // 별도 라인 렌더러가 없더라도 카메라 회전에서 두께가 납작해지지 않는다.
                    DirectX::XMMATRIX transform(
                        x.x, x.y, x.z, 0.0f,
                        drawY.x, drawY.y, drawY.z, 0.0f,
                        z.x, z.y, z.z, 0.0f,
                        c.x, c.y, c.z, 1.0f);
                    Renderer2D::DrawQuad(transform, drawColor, -1);
                };

            drawBillboardLine(thickness * 2.0f, { 0.02f, 0.02f, 0.02f, 0.78f });
            drawBillboardLine(thickness, color);
        }

        void DrawWorldGridLine3D(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b, const DirectX::XMFLOAT3& cameraPosition, float thickness, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMVECTOR start = DirectX::XMLoadFloat3(&a);
            DirectX::XMVECTOR end = DirectX::XMLoadFloat3(&b);
            DirectX::XMVECTOR line = DirectX::XMVectorSubtract(end, start);
            float length = DirectX::XMVectorGetX(DirectX::XMVector3Length(line));
            if (length <= 0.0001f)
                return;

            DirectX::XMVECTOR center = DirectX::XMVectorScale(DirectX::XMVectorAdd(start, end), 0.5f);
            DirectX::XMVECTOR lineAxis = DirectX::XMVector3Normalize(line);
            DirectX::XMVECTOR toCamera = DirectX::XMVectorSubtract(DirectX::XMLoadFloat3(&cameraPosition), center);
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(toCamera)) <= 0.0001f)
                toCamera = DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);

            DirectX::XMVECTOR side = DirectX::XMVector3Cross(lineAxis, toCamera);
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(side)) <= 0.0001f)
                side = DirectX::XMVector3Cross(lineAxis, DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(side)) <= 0.0001f)
                side = DirectX::XMVector3Cross(lineAxis, DirectX::XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f));
            side = DirectX::XMVector3Normalize(side);

            DirectX::XMVECTOR normal = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(side, lineAxis));
            DirectX::XMFLOAT3 x, y, z, c;
            DirectX::XMStoreFloat3(&x, DirectX::XMVectorScale(lineAxis, length));
            DirectX::XMStoreFloat3(&y, DirectX::XMVectorScale(side, thickness));
            DirectX::XMStoreFloat3(&z, DirectX::XMVectorScale(normal, thickness));
            DirectX::XMStoreFloat3(&c, center);

            DirectX::XMMATRIX transform(
                x.x, x.y, x.z, 0.0f,
                y.x, y.y, y.z, 0.0f,
                z.x, z.y, z.z, 0.0f,
                c.x, c.y, c.z, 1.0f);
            Renderer2D::DrawQuad(transform, color, -1);
        }

        float Length3(const DirectX::XMFLOAT3& v)
        {
            return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        }

        DirectX::XMFLOAT3 Add3(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b)
        {
            return { a.x + b.x, a.y + b.y, a.z + b.z };
        }

        DirectX::XMFLOAT3 Scale3(const DirectX::XMFLOAT3& v, float scale)
        {
            return { v.x * scale, v.y * scale, v.z * scale };
        }

        DirectX::XMFLOAT3 Normalize3(const DirectX::XMFLOAT3& v)
        {
            const float length = Length3(v);
            if (length <= 0.0001f)
                return { 0.0f, 0.0f, 0.0f };
            return { v.x / length, v.y / length, v.z / length };
        }

        void DrawRootMotionArrow3D(const DirectX::XMFLOAT3& from, const DirectX::XMFLOAT3& to, const DirectX::XMFLOAT3& cameraPosition, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMFLOAT3 dir = Normalize3({ to.x - from.x, to.y - from.y, to.z - from.z });
            if (Length3(dir) <= 0.0001f)
                return;

            DrawWorldDebugLine3D(from, to, cameraPosition, 0.035f, color);

            DirectX::XMVECTOR direction = DirectX::XMLoadFloat3(&dir);
            DirectX::XMVECTOR camera = DirectX::XMLoadFloat3(&cameraPosition);
            DirectX::XMVECTOR target = DirectX::XMLoadFloat3(&to);
            DirectX::XMVECTOR toCamera = DirectX::XMVector3Normalize(DirectX::XMVectorSubtract(camera, target));
            DirectX::XMVECTOR side = DirectX::XMVector3Cross(direction, toCamera);
            if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(side)) <= 0.0001f)
                side = DirectX::XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f);
            side = DirectX::XMVector3Normalize(side);

            DirectX::XMFLOAT3 sideVector;
            DirectX::XMStoreFloat3(&sideVector, side);
            DirectX::XMFLOAT3 back = Scale3(dir, -0.18f);
            DirectX::XMFLOAT3 left = Add3(to, Add3(back, Scale3(sideVector, 0.10f)));
            DirectX::XMFLOAT3 right = Add3(to, Add3(back, Scale3(sideVector, -0.10f)));
            DrawWorldDebugLine3D(to, left, cameraPosition, 0.03f, color);
            DrawWorldDebugLine3D(to, right, cameraPosition, 0.03f, color);
        }

        void DrawColliderBoxOutline(DirectX::XMMATRIX entityWorld, const BoxCollider2DComponent& collider, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMMATRIX colliderLocal =
                DirectX::XMMatrixScaling(collider.Size.x, collider.Size.y, 1.0f) *
                DirectX::XMMatrixTranslation(collider.Offset.x, collider.Offset.y, 0.0f);
            DirectX::XMMATRIX colliderWorld = colliderLocal * entityWorld;

            DirectX::XMFLOAT3 corners[4] =
            {
                TransformPoint({ -0.5f, -0.5f, 0.0f }, colliderWorld),
                TransformPoint({  0.5f, -0.5f, 0.0f }, colliderWorld),
                TransformPoint({  0.5f,  0.5f, 0.0f }, colliderWorld),
                TransformPoint({ -0.5f,  0.5f, 0.0f }, colliderWorld)
            };

            constexpr float lineThickness = 0.04f;
            DrawWorldDebugLine(corners[0], corners[1], lineThickness, color);
            DrawWorldDebugLine(corners[1], corners[2], lineThickness, color);
            DrawWorldDebugLine(corners[2], corners[3], lineThickness, color);
            DrawWorldDebugLine(corners[3], corners[0], lineThickness, color);
        }

        void DrawWireBox3D(DirectX::XMMATRIX colliderWorld, const DirectX::XMFLOAT3& cameraPosition, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMFLOAT3 corners[8] =
            {
                TransformPoint({ -0.5f, -0.5f, -0.5f }, colliderWorld),
                TransformPoint({  0.5f, -0.5f, -0.5f }, colliderWorld),
                TransformPoint({  0.5f,  0.5f, -0.5f }, colliderWorld),
                TransformPoint({ -0.5f,  0.5f, -0.5f }, colliderWorld),
                TransformPoint({ -0.5f, -0.5f,  0.5f }, colliderWorld),
                TransformPoint({  0.5f, -0.5f,  0.5f }, colliderWorld),
                TransformPoint({  0.5f,  0.5f,  0.5f }, colliderWorld),
                TransformPoint({ -0.5f,  0.5f,  0.5f }, colliderWorld)
            };

            constexpr std::array<std::pair<int, int>, 12> edges =
            {
                std::pair<int, int>{0, 1}, {1, 2}, {2, 3}, {3, 0},
                {4, 5}, {5, 6}, {6, 7}, {7, 4},
                {0, 4}, {1, 5}, {2, 6}, {3, 7}
            };

            constexpr float lineThickness = 0.035f;
            for (const auto& edge : edges)
                DrawWorldDebugLine3D(corners[edge.first], corners[edge.second], cameraPosition, lineThickness, color);
        }

        void DrawMeshColliderWire3D(const std::shared_ptr<Mesh>& mesh, DirectX::XMMATRIX meshWorld, const DirectX::XMFLOAT3& cameraPosition, const DirectX::XMFLOAT4& color)
        {
            if (!mesh)
                return;

            const std::vector<Vertex3D>& vertices = mesh->GetVertices();
            const std::vector<uint32_t>& indices = mesh->GetIndices();
            if (vertices.empty() || indices.size() < 3)
                return;

            constexpr float lineThickness = 0.006f;
            constexpr size_t maxDebugEdges = 6000;
            std::unordered_set<uint64_t> drawnEdges;
            drawnEdges.reserve((std::min)(indices.size(), maxDebugEdges * 2));

            auto makeEdgeKey = [](uint32_t a, uint32_t b)
                {
                    uint32_t lo = (std::min)(a, b);
                    uint32_t hi = (std::max)(a, b);
                    return (uint64_t)lo << 32 | (uint64_t)hi;
                };

            auto drawEdge = [&](uint32_t a, uint32_t b)
                {
                    if (a >= vertices.size() || b >= vertices.size())
                        return;

                    uint64_t key = makeEdgeKey(a, b);
                    if (!drawnEdges.insert(key).second)
                        return;

                    DirectX::XMFLOAT3 start = TransformPoint(vertices[a].Position, meshWorld);
                    DirectX::XMFLOAT3 end = TransformPoint(vertices[b].Position, meshWorld);
                    DrawWorldDebugLine3D(start, end, cameraPosition, lineThickness, color);
                };

            // 메시 와이어는 렌더 메쉬 정점을 그대로 사용한다.
            // collider.Size는 bounds 표시용 값이므로 여기에 곱하면 실제 모델과 선 위치가 어긋난다.
            // 같은 edge는 한 번만 그리고, 너무 큰 메시에서는 상한을 둬 씬 조작 프레임을 지킨다.
            for (size_t i = 0; i + 2 < indices.size() && drawnEdges.size() < maxDebugEdges; i += 3)
            {
                uint32_t a = indices[i + 0];
                uint32_t b = indices[i + 1];
                uint32_t c = indices[i + 2];
                drawEdge(a, b);
                drawEdge(b, c);
                drawEdge(c, a);
            }
        }

        void DrawBoxCollider3DOutline(DirectX::XMMATRIX entityWorld, const BoxCollider3DComponent& collider, const DirectX::XMFLOAT3& cameraPosition, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMMATRIX colliderWorld =
                DirectX::XMMatrixScaling(collider.Size.x, collider.Size.y, collider.Size.z) *
                DirectX::XMMatrixTranslation(collider.Offset.x, collider.Offset.y, collider.Offset.z) *
                entityWorld;
            DrawWireBox3D(colliderWorld, cameraPosition, color);
        }

        void DrawSphereCollider3DOutline(DirectX::XMMATRIX entityWorld, const SphereCollider3DComponent& collider, const DirectX::XMFLOAT3& cameraPosition, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMMATRIX colliderWorld =
                DirectX::XMMatrixScaling(collider.Radius, collider.Radius, collider.Radius) *
                DirectX::XMMatrixTranslation(collider.Offset.x, collider.Offset.y, collider.Offset.z) *
                entityWorld;

            constexpr int segments = 36;
            constexpr float pi = 3.1415926535f;
            constexpr float lineThickness = 0.03f;

            for (int plane = 0; plane < 3; ++plane)
            {
                DirectX::XMFLOAT3 previous{};
                for (int i = 0; i <= segments; ++i)
                {
                    float angle = (float)i / (float)segments * pi * 2.0f;
                    float c = std::cos(angle);
                    float s = std::sin(angle);
                    DirectX::XMFLOAT3 local =
                        plane == 0 ? DirectX::XMFLOAT3{ c, s, 0.0f } :
                        plane == 1 ? DirectX::XMFLOAT3{ c, 0.0f, s } :
                                     DirectX::XMFLOAT3{ 0.0f, c, s };
                    DirectX::XMFLOAT3 current = TransformPoint(local, colliderWorld);
                    if (i > 0)
                        DrawWorldDebugLine3D(previous, current, cameraPosition, lineThickness, color);
                    previous = current;
                }
            }
        }

        void DrawCylinderCollider3DOutline(DirectX::XMMATRIX entityWorld, const CylinderCollider3DComponent& collider, const DirectX::XMFLOAT3& cameraPosition, const DirectX::XMFLOAT4& color)
        {
            DirectX::XMMATRIX colliderWorld =
                DirectX::XMMatrixTranslation(collider.Offset.x, collider.Offset.y, collider.Offset.z) *
                entityWorld;

            constexpr int segments = 36;
            constexpr float pi = 3.1415926535f;
            constexpr float lineThickness = 0.03f;
            const float halfHeight = collider.Height * 0.5f;

            DirectX::XMFLOAT3 previousTop{};
            DirectX::XMFLOAT3 previousBottom{};
            for (int i = 0; i <= segments; ++i)
            {
                float angle = (float)i / (float)segments * pi * 2.0f;
                float x = std::cos(angle) * collider.Radius;
                float z = std::sin(angle) * collider.Radius;
                DirectX::XMFLOAT3 top = TransformPoint({ x, halfHeight, z }, colliderWorld);
                DirectX::XMFLOAT3 bottom = TransformPoint({ x, -halfHeight, z }, colliderWorld);
                if (i > 0)
                {
                    DrawWorldDebugLine3D(previousTop, top, cameraPosition, lineThickness, color);
                    DrawWorldDebugLine3D(previousBottom, bottom, cameraPosition, lineThickness, color);
                }
                if (i % 9 == 0)
                    DrawWorldDebugLine3D(top, bottom, cameraPosition, lineThickness, color);
                previousTop = top;
                previousBottom = bottom;
            }
        }

        DirectX::XMFLOAT4 GetRigidbodyDebugColor(Rigidbody2DComponent::BodyType type)
        {
            switch (type)
            {
                case Rigidbody2DComponent::BodyType::Dynamic: return { 0.30f, 0.95f, 0.42f, 0.95f };
                case Rigidbody2DComponent::BodyType::Kinematic: return { 0.25f, 0.60f, 1.0f, 0.95f };
                case Rigidbody2DComponent::BodyType::Static:
                default: return { 0.72f, 0.72f, 0.72f, 0.9f };
            }
        }

        DirectX::XMFLOAT4 GetRigidbodyDebugColor(Rigidbody3DComponent::BodyType type)
        {
            switch (type)
            {
                case Rigidbody3DComponent::BodyType::Dynamic: return { 0.30f, 0.92f, 0.48f, 0.95f };
                case Rigidbody3DComponent::BodyType::Kinematic: return { 0.35f, 0.62f, 1.0f, 0.95f };
                case Rigidbody3DComponent::BodyType::Static:
                default: return { 0.72f, 0.72f, 0.72f, 0.92f };
            }
        }
    }

    EditorLayer::EditorLayer()
        : Layer("EditorLayer"), m_Camera(45.0f, 1280.0f / 720.0f, 0.1f, 100.0f)
    {
        m_GizmoSystem.Init(); // 기즈모 시스템 초기화
    }

    void EditorLayer::OnAttach()
    {
        m_AssetUndoManager.SetOnMaterialBindingChanged([this](const auto& change, bool undo) {
            return ApplyMaterialBindingToScenes(change, undo);
        });
        m_ScriptReferenceProvider = AssetDatabase::RegisterReferenceProvider("ManagedScriptRuntime", []
        {
            return ScriptEngine::CollectAssetReferences();
        });
        m_ProjectSettings.Load();
        m_ProjectSettings.Normalize();

        FramebufferSpecification fbSpec;
        fbSpec.Width = 1280;
        fbSpec.Height = 720;
        m_Framebuffer = Framebuffer::Create(fbSpec);

        FramebufferSpecification gameFbSpec;
        gameFbSpec.Width = m_ProjectSettings.Data().GameWidth;
        gameFbSpec.Height = m_ProjectSettings.Data().GameHeight;
        m_GameFramebuffer = Framebuffer::Create(gameFbSpec);
        m_GameViewportSize = { (float)gameFbSpec.Width, (float)gameFbSpec.Height };

        m_ActiveScene = new Scene();

        // ==========================================
        // 씬 기본 오브젝트 세팅 
        // ==========================================
        auto cameraEntity = m_ActiveScene->CreateEntity("Main Camera");
        auto& cameraComp = cameraEntity.AddComponent<CameraComponent>();
        cameraComp.Primary = true;
        auto& camTransform = cameraEntity.GetComponent<TransformComponent>();
        camTransform.Translation = { 0.0f, 3.0f, -6.0f };
        camTransform.Rotation = { DirectX::XMConvertToRadians(20.0f), 0.0f, 0.0f };
        DirectX::XMVECTOR quat = DirectX::XMQuaternionRotationRollPitchYaw(camTransform.Rotation.x, camTransform.Rotation.y, camTransform.Rotation.z);
        DirectX::XMStoreFloat4(&camTransform.QuaternionRotation, quat);

        auto mainLight = m_ActiveScene->CreateEntity("Main Light (Warm)");
        auto& tcMain = mainLight.GetComponent<TransformComponent>();
        tcMain.Rotation = { DirectX::XMConvertToRadians(45.0f), DirectX::XMConvertToRadians(-45.0f), 0.0f };
        DirectX::XMVECTOR qMain = DirectX::XMQuaternionRotationRollPitchYaw(tcMain.Rotation.x, tcMain.Rotation.y, tcMain.Rotation.z);
        DirectX::XMStoreFloat4(&tcMain.QuaternionRotation, qMain);
        auto& lcMain = mainLight.AddComponent<LightComponent>();
        lcMain.LightColor = { 1.0f, 0.9f, 0.8f };
        lcMain.Intensity = 1.0f;

        auto fillLight = m_ActiveScene->CreateEntity("Fill Light (Cool)");
        auto& tcFill = fillLight.GetComponent<TransformComponent>();
        tcFill.Rotation = { DirectX::XMConvertToRadians(15.0f), DirectX::XMConvertToRadians(135.0f), 0.0f };
        DirectX::XMVECTOR qFill = DirectX::XMQuaternionRotationRollPitchYaw(tcFill.Rotation.x, tcFill.Rotation.y, tcFill.Rotation.z);
        DirectX::XMStoreFloat4(&tcFill.QuaternionRotation, qFill);
        auto& lcFill = fillLight.AddComponent<LightComponent>();
        lcFill.LightColor = { 0.4f, 0.5f, 1.0f };
        lcFill.Intensity = 0.5f;

        auto cube1 = m_ActiveScene->CreateEntity("Cube 1 (No Tex)");
        auto& tc1 = cube1.GetComponent<TransformComponent>();
        tc1.Translation = { -2.5f, 0.0f, 2.0f };
        auto& mesh1 = cube1.AddComponent<MeshComponent>(MeshComponent::MeshType::Cube);
        mesh1.MeshData = MeshFactory::CreateCube();
        mesh1.BaseColor = { 0.2f, 0.3f, 0.8f, 1.0f };

        Entity mayoModel = ModelImporter::ImportModel(m_ActiveScene, "assets/Chocolate rice/0.MAYO/FBX/FBX_MAYO.fbx");
        ConsoleLog::Info("Editor scene initialized.");

        // --- 에디터 기본 UI 세팅 ---
        BuildEditorUI();
        ConfigureUndoManager();

        std::filesystem::path assetsRoot = std::filesystem::current_path() / "assets";
        bool assetWatcherStarted = m_AssetFileWatcher.Start(assetsRoot);
        for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
        {
            if (browser)
                browser->SetExternalWatcherActive(assetWatcherStarted);
        }
        ConsoleLog::Info(assetWatcherStarted ? "Asset file watcher started." : "Asset file watcher unavailable. Polling fallback enabled.");

        // --- 인스펙터 패널에 기본 컴포넌트 등록 ---
        UI::InspectorUtils::InitStandardComponents();

        ValidateAssetReferences(true);

        std::string startScenePath = m_ProjectSettings.Data().StartScenePath;
        if (!m_ProjectSettings.Data().StartSceneGuid.empty())
        {
            std::filesystem::path resolved = AssetDatabase::GetPathFromGuid(m_ProjectSettings.Data().StartSceneGuid);
            if (!resolved.empty())
                startScenePath = resolved.string();
        }
        if (!startScenePath.empty())
            OpenScene(startScenePath);

        // 저장되지 않은 기본 씬도 이 시점의 상태를 기준점으로 삼는다.
        // 이후 Inspector, Gizmo, Undo/Redo로 내용이 바뀌면 직렬화 결과가 달라져 재시작 전에 정확히 감지된다.
        UpdateSavedSceneSnapshot();

        Application* app = Application::Get();
        if (app)
        {
            if (app->HasCommandLineFlag("--create-animator-state-machine-test-scene"))
            {
                bool created = CreateAnimatorStateMachineTestScene();
                app->SetExitCode(created ? 0 : 1);
                if (app->HasCommandLineFlag("--exit"))
                    app->GetWindow().SetShouldClose(true);
                return;
            }

            if (app->HasCommandLineFlag("--run-collider-gizmo-qa"))
            {
                std::string message;
                bool passed = RunColliderGizmoRegressionChecks(message);
                if (passed)
                {
                    std::string undoMessage;
                    passed = RunColliderUndoRegressionCheck(undoMessage);
                    message += " " + undoMessage;
                }
                if (passed)
                    ConsoleLog::Info("[PASS] ColliderGizmo.Editing - " + message);
                else
                    ConsoleLog::Error("[FAIL] ColliderGizmo.Editing - " + message);
                printf("[%s] ColliderGizmo.Editing - %s\n", passed ? "PASS" : "FAIL", message.c_str());
                app->SetExitCode(passed ? 0 : 1);
                if (app->HasCommandLineFlag("--exit"))
                    app->GetWindow().SetShouldClose(true);
                return;
            }

            m_RunEditorQAOnStartup = app->HasCommandLineFlag("--run-editor-qa");
            m_CloseAfterEditorQA = app->HasCommandLineFlag("--exit");
        }
    }

    void EditorLayer::OnDetach()
    {
        m_AssetUndoManager.SetOnMaterialBindingChanged({});
        if (m_ScriptReferenceProvider)
        {
            AssetDatabase::UnregisterReferenceProvider(m_ScriptReferenceProvider);
            m_ScriptReferenceProvider = 0;
        }
        m_AssetFileWatcher.Stop();
        m_AssetPickerService.Shutdown();
        m_AnimatorEditorService.Shutdown();

        if (IsInPlayMode())
        {
            if (m_ActiveScene)
            {
                m_ActiveScene->OnRuntimeStop();
                delete m_ActiveScene;
            }
            delete m_EditorScene;
        }
        else
        {
            delete m_ActiveScene;
        }
        m_ActiveScene = nullptr;
        m_EditorScene = nullptr;

        delete m_Framebuffer;
        delete m_GameFramebuffer;
        delete m_RootUI;
    }

    void EditorLayer::OnUpdate(float deltaTime)
    {
        auto editorFrameStartedAt = std::chrono::steady_clock::now();
        std::vector<EditorHitchStage> editorHitchStages;
        auto editorStageStartedAt = std::chrono::steady_clock::now();

        if (m_RunEditorQAOnStartup && !m_EditorQACompleted)
        {
            ++m_EditorQAFramesAfterAttach;
            if (m_EditorQAFramesAfterAttach >= 2)
            {
                // QA는 UI가 한 번 레이아웃된 뒤 실행한다.
                // 버튼 좌표, 드롭다운 hit-test처럼 화면 크기에 의존하는 검사는 초기 배치 전에는 의미가 없다.
                RunEditorQualityAssurance(m_CloseAfterEditorQA);
            }
        }

        m_AssetPickerService.Update();

        // 외부 컴파일 작업의 완료 결과는 메인 스레드에서 Console로 전달한다.
        if (ScriptCompiler::Update())
        {
            // 스크립트 manifest가 바뀌면 인스펙터의 public field 목록도 다시 만들어야 한다.
            for (UI::InspectorPanel* inspector : m_InspectorPanels)
            {
                if (inspector)
                    inspector->RequestRebuild();
            }
        }
        AddEditorHitchStage(editorHitchStages, "ScriptCompiler", editorStageStartedAt);

        editorStageStartedAt = std::chrono::steady_clock::now();
        if (m_PendingAssetReferenceValidation)
        {
            auto now = std::chrono::steady_clock::now();
            if (now - m_AssetReferenceValidationRequestedAt >= std::chrono::milliseconds(350))
            {
                // 에셋 작업 직후에는 History와 브라우저 UI를 먼저 갱신한다.
                // 씬/프리팹 GUID 검사는 파일 전체를 훑을 수 있으므로 짧게 미뤄 연속 작업을 한 번으로 묶는다.
                m_PendingAssetReferenceValidation = false;
                ValidateAssetReferences(false);
            }
        }
        AddEditorHitchStage(editorHitchStages, "AssetReferenceValidation", editorStageStartedAt);

        auto& mainWindow = CCEngine::Application::Get()->GetWindow();

        // 1. 뷰포트 크기 계산 및 프레임버퍼 리사이즈
        auto getVisibleImageSize = [](const std::vector<UI::ImageWidget*>& widgets, DirectX::XMFLOAT2 fallback)
        {
            for (UI::ImageWidget* widget : widgets)
            {
                if (!widget || !widget->IsVisible())
                    continue;
                UI::Widget* parent = widget->GetParent();
                if (parent && !parent->IsVisible())
                    continue;

                auto size = widget->GetCalculatedSize();
                if (size.x > 0.0f && size.y > 0.0f)
                    return size;
            }
            return fallback;
        };

        editorStageStartedAt = std::chrono::steady_clock::now();
        if (!m_ViewportWidgets.empty())
        {
            auto vpSize = getVisibleImageSize(m_ViewportWidgets, m_ViewportSize);
            if (vpSize.x > 0 && vpSize.y > 0) m_ViewportSize = { vpSize.x, vpSize.y };
        }
        if (m_ViewportSize.x > 0.0f && m_ViewportSize.y > 0.0f &&
            (m_Framebuffer->GetSpecification().Width != (uint32_t)m_ViewportSize.x ||
                m_Framebuffer->GetSpecification().Height != (uint32_t)m_ViewportSize.y))
        {
            m_Framebuffer->Resize((uint32_t)m_ViewportSize.x, (uint32_t)m_ViewportSize.y);
            m_Camera.SetProjectionMatrix(m_Camera.GetFOV(), m_ViewportSize.x / m_ViewportSize.y, 0.1f, 100.0f);
        }

        if (!m_GameViewWidgets.empty())
        {
            auto gameSize = getVisibleImageSize(m_GameViewWidgets, m_GameViewportSize);
            // 에디터의 Game View는 창 크기를 따라간다.
            // 프로젝트 해상도는 빌드/플레이 기본값이고, 에디터 패널 크기를 고정하지 않는다.
            if (gameSize.x > 0.0f && gameSize.y > 0.0f)
                m_GameViewportSize = { gameSize.x, gameSize.y };
        }

        if (m_GameViewportSize.x > 0.0f && m_GameViewportSize.y > 0.0f &&
            (m_GameFramebuffer->GetSpecification().Width != (uint32_t)m_GameViewportSize.x ||
                m_GameFramebuffer->GetSpecification().Height != (uint32_t)m_GameViewportSize.y))
        {
            m_GameFramebuffer->Resize((uint32_t)m_GameViewportSize.x, (uint32_t)m_GameViewportSize.y);
        }
        AddEditorHitchStage(editorHitchStages, "ViewportResize", editorStageStartedAt);

        auto isWidgetOrChildOfForUpdate = [](UI::Widget* widget, UI::Widget* parent) -> bool
            {
                while (widget)
                {
                    if (widget == parent)
                        return true;
                    widget = widget->GetParent();
                }
                return false;
            };

        std::function<UI::Widget*(UI::Widget*, float, float)> getTopmostWidgetAtForUpdate =
            [&](UI::Widget* widget, float mouseX, float mouseY) -> UI::Widget*
            {
                if (!widget || !widget->IsVisible() || !widget->IsPointInside(mouseX, mouseY))
                    return nullptr;

                const auto& children = widget->GetChildren();
                for (auto it = children.rbegin(); it != children.rend(); ++it)
                {
                    if (UI::Widget* hit = getTopmostWidgetAtForUpdate(*it, mouseX, mouseY))
                        return hit;
                }
                return widget;
            };

        bool allowSceneCameraNavigation = false;
        if (m_RootUI && m_ViewportWidget)
        {
            auto [mouseX, mouseY] = mainWindow.GetMousePosition();
            UI::Widget* topmost = getTopmostWidgetAtForUpdate(m_RootUI, mouseX, mouseY);
            // 씬 카메라는 뷰포트 위에 다른 창이 없을 때만 움직인다.
            // 창 이동/우클릭 메뉴처럼 위에 떠 있는 UI는 항상 씬 뷰보다 먼저 입력을 가져야 한다.
            allowSceneCameraNavigation =
                m_ViewportWidget->IsPointInside(mouseX, mouseY) &&
                isWidgetOrChildOfForUpdate(topmost, m_ViewportWidget);
        }

        // 2. 카메라 및 로직 업데이트
        editorStageStartedAt = std::chrono::steady_clock::now();
        UpdateGameKeyboardTarget();
        m_Camera.OnUpdate(deltaTime, m_ProjectSettings.Data(), allowSceneCameraNavigation && !GameKeyboardInput::AcceptsInput());
        HandleShortcuts();
        ProcessAnimatorGraphOpenRequests();
        AddEditorHitchStage(editorHitchStages, "CameraShortcuts", editorStageStartedAt);

        editorStageStartedAt = std::chrono::steady_clock::now();
        ProcessAssetFileWatcher();
        AddEditorHitchStage(editorHitchStages, "AssetFileWatcher", editorStageStartedAt);

        // 선택된 엔티티가 있다면 인스펙터 패널에 전달하여 UI 갱신
        editorStageStartedAt = std::chrono::steady_clock::now();
        if (m_HierarchyPanel && m_InspectorPanel)
        {
            Entity selected = m_HierarchyPanel->GetSelectedEntity();
            uint64_t selectionRevision = m_HierarchyPanel->GetSelectionRevision();
            bool hierarchySelectionChanged = selectionRevision != m_LastInspectorSelectionRevision;
            for (UI::InspectorPanel* inspector : m_InspectorPanels)
            {
                if (!inspector)
                    continue;

                if (inspector->IsInspectingAnimatorState() && !hierarchySelectionChanged)
                    continue;

                // Asset Browser에서 선택한 셰이더/머티리얼은 Inspector의 명시적 선택 상태다.
                // 하이어라키 선택이 실제로 바뀐 프레임이 아니라면 기존 오브젝트 선택으로 덮어쓰지 않는다.
                if (!inspector->HasSelectedAsset() || hierarchySelectionChanged)
                    inspector->SetSelectedEntity(selected);
            }
            m_LastInspectorSelectionRevision = selectionRevision;
        }
        AddEditorHitchStage(editorHitchStages, "SelectionSync", editorStageStartedAt);

        editorStageStartedAt = std::chrono::steady_clock::now();
        if (m_RootUI)
        {
            BringEditorOverlaysToFront();

            float winWidth = (float)mainWindow.GetWidth();
            float winHeight = (float)mainWindow.GetHeight();

            if (winWidth >= 50.0f && winHeight >= 50.0f)
            {
                m_RootUI->UpdateLayout({ 0.0f, 0.0f }, { winWidth, winHeight });
            }
        }
        AddEditorHitchStage(editorHitchStages, "RootUILayout", editorStageStartedAt);

        editorStageStartedAt = std::chrono::steady_clock::now();
        if (m_HistoryPanelDirty)
            RebuildHistoryPanel();
        AddEditorHitchStage(editorHitchStages, "HistoryRebuild", editorStageStartedAt);
        // =========================================================================

        // 최신 프레임버퍼 텍스처를 뷰포트 위젯에 연결
        editorStageStartedAt = std::chrono::steady_clock::now();
        RendererHandle editorTexture = m_Framebuffer->GetColorAttachmentRendererID(0);
        for (UI::ImageWidget* viewportWidget : m_ViewportWidgets)
        {
            if (viewportWidget)
                viewportWidget->SetTexture(editorTexture);
        }
        RendererHandle gameTexture = m_GameFramebuffer->GetColorAttachmentRendererID(0);
        for (UI::ImageWidget* gameViewWidget : m_GameViewWidgets)
        {
            if (gameViewWidget)
                gameViewWidget->SetTexture(gameTexture);
        }
        AddEditorHitchStage(editorHitchStages, "ViewportTextureAssign", editorStageStartedAt);

        // 3. 에디터 프레임버퍼 렌더링
        editorStageStartedAt = std::chrono::steady_clock::now();
        // OnUpdate에서는 백버퍼가 바인딩되어 있지 않다. 지울 대상을 먼저 지정한다.
        m_Framebuffer->Bind();
        Renderer::SetClearColor(m_ClearColor[0], m_ClearColor[1], m_ClearColor[2], m_ClearColor[3]);
        Renderer::Clear();
        m_Framebuffer->ClearAttachment(1, -1);

        GameKeyboardInput::BeginFrame();
        m_ActiveScene->OnUpdate(deltaTime);
        auto selectedEntity = m_HierarchyPanel->GetSelectedEntity();
        auto selectedEntities = m_HierarchyPanel->GetSelectedEntities();
        CameraComponent scenePreview;
        scenePreview.HDR = m_SceneHDRPreview;
        scenePreview.ExposureEV = m_SceneExposureEV;
        scenePreview.ToneMapping = m_SceneToneMapping;
        auto renderEditorOverlay = [this, selectedEntity, selectedEntities]()
        {
            // 그리드와 기즈모도 HDR 장면과 같은 깊이 버퍼에 그려 가림 관계를 유지한다.
            RenderSceneGrid(m_Camera);
            RenderPhysicsDebugView(m_Camera, selectedEntities);
            RenderRootMotionDebugView(m_Camera, selectedEntities);
            m_GizmoSystem.OnRenderSkeleton(selectedEntity);
            m_GizmoSystem.OnRender(selectedEntities, selectedEntity, m_Camera.GetViewMatrix(), m_Camera.GetProjectionMatrix());
        };
        Renderer3D::RenderCamera(*m_ActiveScene, m_Camera, scenePreview,
            m_Framebuffer->GetSpecification().Width, m_Framebuffer->GetSpecification().Height,
            m_Framebuffer, renderEditorOverlay);

        m_Framebuffer->Unbind();
        AddEditorHitchStage(editorHitchStages, "EditorSceneRender", editorStageStartedAt);

        // 4. 게임 프레임버퍼 렌더링
        editorStageStartedAt = std::chrono::steady_clock::now();
        m_GameFramebuffer->Bind();
        Renderer::SetClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        Renderer::Clear();

        auto view = m_ActiveScene->GetRegistry().view<CameraComponent>();
        for (auto entity : view)
        {
            auto& cameraComp = view.get<CameraComponent>(entity);
            CCEngine::Entity cameraEntity(entity, m_ActiveScene);
            if (cameraComp.Primary && m_ActiveScene->IsEntityActiveInHierarchy(cameraEntity))
            {
                auto& transformComp = cameraEntity.GetComponent<TransformComponent>();

                float aspect = 16.0f / 9.0f;
                if (m_GameViewportSize.y > 0.001f) {
                    aspect = m_GameViewportSize.x / m_GameViewportSize.y;
                }

                PerspectiveCamera gameCamera(cameraComp.FOV, aspect, cameraComp.NearClip, cameraComp.FarClip);
                gameCamera.SetPosition(transformComp.Translation);
                gameCamera.SetRotation(transformComp.QuaternionRotation);

                Renderer3D::RenderCamera(*m_ActiveScene, gameCamera, cameraComp,
                    m_GameFramebuffer->GetSpecification().Width, m_GameFramebuffer->GetSpecification().Height, m_GameFramebuffer);
                break;
            }
        }
        m_GameFramebuffer->Unbind();
        AddEditorHitchStage(editorHitchStages, "GameSceneRender", editorStageStartedAt);

        editorStageStartedAt = std::chrono::steady_clock::now();
        if (!m_IsMultiTransformUndoOpen)
            m_UndoManager.TrackTransformUndo();
        AddEditorHitchStage(editorHitchStages, "UndoTracking", editorStageStartedAt);
        ReportEditorHitch(editorFrameStartedAt, editorHitchStages);
    }

    void EditorLayer::ProcessAssetFileWatcher()
    {
        std::vector<std::filesystem::path> changedPaths;
        const auto now = std::chrono::steady_clock::now();

        if (m_AssetFileWatcher.ConsumeDebouncedChanges(changedPaths))
        {
            bool collectedProjectAssetChange = false;
            for (const auto& path : changedPaths)
            {
                if (IsIgnoredAssetWatcherPath(path))
                    continue;

                auto found = std::find(
                    m_PendingAssetFileWatcherPaths.begin(),
                    m_PendingAssetFileWatcherPaths.end(),
                    path);

                if (found == m_PendingAssetFileWatcherPaths.end())
                    m_PendingAssetFileWatcherPaths.push_back(path);

                collectedProjectAssetChange = true;
            }

            if (collectedProjectAssetChange)
            {
                // 외부 저장 하나는 create/write/rename 이벤트 여러 개로 들어온다.
                // 마지막 이벤트 뒤에 한 번만 전체 DB를 맞춰야 UI가 순간적으로 멈추지 않는다.
                m_PendingAssetFileRefresh = true;
                m_AssetFileRefreshRequestedAt = now;
            }
        }

        if (!m_PendingAssetFileRefresh)
            return;

        constexpr auto refreshDelay = std::chrono::milliseconds(650);
        if (now - m_AssetFileRefreshRequestedAt < refreshDelay)
            return;

        // Inspector의 지연 저장과 외부 파일 갱신이 경합하면 아직 저장하지 않은 값을 잃을 수 있다.
        if (std::any_of(m_InspectorPanels.begin(), m_InspectorPanels.end(),
            [](auto* panel) { return panel && panel->HasPendingMaterialEdits(); })) return;

        std::filesystem::path assetsRoot = std::filesystem::current_path() / "assets";

        // 파일 감시 스레드는 신호만 모으고, 실제 DB 갱신은 메인 스레드에서 한다.
        // 렌더/UI가 쓰는 캐시를 다른 스레드에서 건드리면 재현 어려운 충돌이 생긴다.
        AssetDatabase::MarkDirty(assetsRoot);
        AssetDatabase::Scan(assetsRoot);

        RefreshChangedTextures(m_PendingAssetFileWatcherPaths);

        m_PendingAssetFileRefresh = false;
        m_PendingAssetFileWatcherPaths.clear();

        for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
        {
            if (browser)
                browser->OnExternalAssetFilesChanged();
        }

        QueueAssetReferenceValidation();
    }

    void EditorLayer::BringEditorOverlaysToFront()
    {
        if (!m_RootUI)
            return;

        auto bringRootBranchToFront = [this](UI::Widget* widget)
        {
            if (!widget || !widget->IsVisible())
                return;

            // 중첩 DockRoot에서는 패널과 최상위 그룹만 올려도 중간 형제 그룹의 그리기 순서가 남는다.
            // 패널부터 RootUI 직계 자식까지 각 단계에서 올려야 화면에 보이는 순서와 입력 순서가 일치한다.
            UI::Widget* branch = widget;
            while (branch && branch != m_RootUI)
            {
                branch->BringToFront();
                branch = branch->GetParent();
            }
        };

        // 그래프/선택창은 Scene View보다 늦게 그려져야 같은 순서로 입력도 먼저 받는다.
        // 렌더 순서만 따로 고치면 보이는 창과 클릭되는 창이 달라지므로 두 문제를 한 번에 해결한다.
        if (m_MaterialGraphPanel && m_MaterialGraphPanel->IsVisible() && !m_MaterialGraphPanel->GetOwnerWindow())
            bringRootBranchToFront(m_MaterialGraphPanel);
        m_AnimatorEditorService.BringEmbeddedPanelToFront(m_RootUI);
        m_AssetPickerService.BringEmbeddedPanelToFront();

        // 공용 툴바는 Scene/Game View의 제목 표시줄보다 위에 있어야 한다.
        // Collider/Root Motion/Play QA 버튼이 창 제목 뒤에 가려지면 기능 자체에 접근할 수 없다.
        if (m_ToolbarPanel) m_ToolbarPanel->BringToFront();

        // 메뉴와 팝업은 모든 일반 창과 툴바보다 높은 최상위 레이어로 취급한다.
        // 움직인 패널이 BringToFront 되어도 드롭다운이 그 아래에 깔리면 안 된다.
        if (m_TitleBarPanel) m_TitleBarPanel->BringToFront();
        if (m_MenuBarPanel) m_MenuBarPanel->BringToFront();
        if (m_ProjectSettingsPanel) m_ProjectSettingsPanel->BringToFront();
        if (m_ObjectContextMenuPanel) m_ObjectContextMenuPanel->BringToFront();
        if (m_MeshObjectSubmenuPanel) m_MeshObjectSubmenuPanel->BringToFront();
        if (m_FileDropdownPanel) m_FileDropdownPanel->BringToFront();
        if (m_EditDropdownPanel) m_EditDropdownPanel->BringToFront();
        if (m_WindowDropdownPanel) m_WindowDropdownPanel->BringToFront();
        if (m_ToolOptionsDropdownPanel) m_ToolOptionsDropdownPanel->BringToFront();
        if (m_SceneViewDropdownPanel) m_SceneViewDropdownPanel->BringToFront();
        if (m_RootMotionDebugDropdownPanel) m_RootMotionDebugDropdownPanel->BringToFront();
        if (m_PhysicsDebugDropdownPanel) m_PhysicsDebugDropdownPanel->BringToFront();
    }

    void EditorLayer::OnEvent(Event& e)
    {
        auto getMousePoint = [](Event& event, float& mouseX, float& mouseY) -> bool
            {
                if (event.GetEventType() == EventType::MouseButtonPressed)
                {
                    auto& mouseEvent = static_cast<MouseButtonPressedEvent&>(event);
                    mouseX = mouseEvent.GetX();
                    mouseY = mouseEvent.GetY();
                    return true;
                }
                if (event.GetEventType() == EventType::MouseMoved)
                {
                    auto& mouseEvent = static_cast<MouseMovedEvent&>(event);
                    mouseX = mouseEvent.GetX();
                    mouseY = mouseEvent.GetY();
                    return true;
                }
                if (event.GetEventType() == EventType::MouseButtonReleased)
                {
                    auto& mouseEvent = static_cast<MouseButtonReleasedEvent&>(event);
                    mouseX = mouseEvent.GetX();
                    mouseY = mouseEvent.GetY();
                    return true;
                }
                return false;
            };

        std::function<UI::Widget*(UI::Widget*, float, float)> getTopmostWidgetAt =
            [&](UI::Widget* widget, float mouseX, float mouseY) -> UI::Widget*
            {
                if (!widget || !widget->IsVisible() || !widget->IsPointInside(mouseX, mouseY))
                    return nullptr;

                const auto& children = widget->GetChildren();
                for (auto it = children.rbegin(); it != children.rend(); ++it)
                {
                    if (UI::Widget* hit = getTopmostWidgetAt(*it, mouseX, mouseY))
                        return hit;
                }
                return widget;
            };

        auto isWidgetOrChildOf = [](UI::Widget* widget, UI::Widget* parent) -> bool
            {
                // 겹친 창에서는 마우스 아래 최상위 위젯만 입력을 가져야 한다.
                // 부모 체인을 타고 올라가며 현재 패널 안쪽 위젯인지 확인한다.
                while (widget)
                {
                    if (widget == parent)
                        return true;
                    widget = widget->GetParent();
                }
                return false;
            };

        float popupMouseX = 0.0f;
        float popupMouseY = 0.0f;
        bool isPopupMouseEvent = getMousePoint(e, popupMouseX, popupMouseY);
        bool hadBlockingPopup =
            (m_FileDropdownPanel && m_FileDropdownPanel->IsVisible()) ||
            (m_EditDropdownPanel && m_EditDropdownPanel->IsVisible()) ||
            (m_WindowDropdownPanel && m_WindowDropdownPanel->IsVisible()) ||
            (m_ToolOptionsDropdownPanel && m_ToolOptionsDropdownPanel->IsVisible()) ||
            (m_SceneViewDropdownPanel && m_SceneViewDropdownPanel->IsVisible()) ||
            (m_RootMotionDebugDropdownPanel && m_RootMotionDebugDropdownPanel->IsVisible()) ||
            (m_PhysicsDebugDropdownPanel && m_PhysicsDebugDropdownPanel->IsVisible()) ||
            (m_ObjectContextMenuPanel && m_ObjectContextMenuPanel->IsVisible()) ||
            (m_MeshObjectSubmenuPanel && m_MeshObjectSubmenuPanel->IsVisible()) ||
            (m_ProjectSettingsPanel && m_ProjectSettingsPanel->IsVisible());

        // 1. 드롭다운 바깥 클릭 시 닫히는 Focus Out 로직 
        if (e.GetEventType() == EventType::MouseButtonPressed)
        {
            MouseButtonPressedEvent& mouseEvent = static_cast<MouseButtonPressedEvent&>(e);
            RememberActiveAssetBrowserFromMouse(mouseEvent.GetX(), mouseEvent.GetY());

            bool insideObjectMenu = m_ObjectContextMenuPanel && m_ObjectContextMenuPanel->IsVisible() &&
                m_ObjectContextMenuPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY());
            bool insideMeshSubmenu = m_MeshObjectSubmenuPanel && m_MeshObjectSubmenuPanel->IsVisible() &&
                m_MeshObjectSubmenuPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY());
            if (m_ObjectContextMenuPanel && m_ObjectContextMenuPanel->IsVisible() &&
                !insideObjectMenu && !insideMeshSubmenu)
            {
                HideObjectContextMenu();
            }

            if (m_FileDropdownPanel && m_FileDropdownPanel->IsVisible())
            {
                if (!m_FileDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    !m_BtnFileMenu->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()))
                {
                    m_FileDropdownPanel->SetVisible(false);
                }
            }

            if (m_EditDropdownPanel && m_EditDropdownPanel->IsVisible())
            {
                if (!m_EditDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    !m_BtnEditMenu->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()))
                {
                    m_EditDropdownPanel->SetVisible(false);
                }
            }

            if (m_WindowDropdownPanel && m_WindowDropdownPanel->IsVisible())
            {
                if (!m_WindowDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    !m_BtnWindowMenu->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()))
                {
                    m_WindowDropdownPanel->SetVisible(false);
                }
            }

            if (m_ToolOptionsDropdownPanel && m_ToolOptionsDropdownPanel->IsVisible())
            {
                if (!m_ToolOptionsDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    (!m_BtnToolOptions || !m_BtnToolOptions->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY())))
                {
                    m_ToolOptionsDropdownPanel->SetVisible(false);
                }
            }

            if (m_SceneViewDropdownPanel && m_SceneViewDropdownPanel->IsVisible())
            {
                if (!m_SceneViewDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    (!m_BtnSceneViewOptions || !m_BtnSceneViewOptions->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY())))
                {
                    m_SceneViewDropdownPanel->SetVisible(false);
                }
            }

            if (m_PhysicsDebugDropdownPanel && m_PhysicsDebugDropdownPanel->IsVisible())
            {
                if (!m_PhysicsDebugDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    (!m_BtnPhysicsDebug || !m_BtnPhysicsDebug->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY())))
                {
                    HidePhysicsDebugDropdown();
                }
            }

            if (m_RootMotionDebugDropdownPanel && m_RootMotionDebugDropdownPanel->IsVisible())
            {
                if (!m_RootMotionDebugDropdownPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()) &&
                    (!m_BtnRootMotionOptions || !m_BtnRootMotionOptions->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY())))
                {
                    HideRootMotionDebugDropdown();
                }
            }

            // 팝업/메뉴가 떠 있던 프레임의 마우스 입력은 아래 하이어라키/씬뷰로 보내지 않는다.
            if (hadBlockingPopup && isPopupMouseEvent)
            {
                if (m_RootUI)
                    m_RootUI->OnEvent(e);

                e.Handled = true;
                return;
            }

            if (mouseEvent.GetButton() == 1)
            {
                float mouseX = mouseEvent.GetX();
                float mouseY = mouseEvent.GetY();
                UI::Widget* topmostWidget = m_RootUI ? getTopmostWidgetAt(m_RootUI, mouseX, mouseY) : nullptr;

                if (m_HierarchyPanel && m_HierarchyPanel->IsPointInside(mouseX, mouseY) &&
                    isWidgetOrChildOf(topmostWidget, m_HierarchyPanel))
                {
                    Entity hoveredEntity = m_HierarchyPanel->GetEntityAt(mouseX, mouseY);
                    if (hoveredEntity && !m_HierarchyPanel->IsSelected(hoveredEntity))
                        m_HierarchyPanel->SetSelectedEntity(hoveredEntity);

                    ShowObjectContextMenu(mouseX, mouseY, hoveredEntity || m_HierarchyPanel->GetSelectedEntity());
                    mouseEvent.Handled = true;
                    return;
                }

                if (m_ViewportWidget && m_ViewportWidget->IsPointInside(mouseX, mouseY) &&
                    isWidgetOrChildOf(topmostWidget, m_ViewportWidget))
                {
                    auto now = std::chrono::steady_clock::now();
                    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_LastViewportRightClickTime).count();
                    float dx = mouseX - m_LastViewportRightClickX;
                    float dy = mouseY - m_LastViewportRightClickY;
                    bool isDoubleRightClick =
                        elapsedMs >= 0 &&
                        elapsedMs <= 350 &&
                        (dx * dx + dy * dy) <= 64.0f;

                    // 씬 뷰의 우클릭은 카메라 조작에 쓰인다.
                    // 컨텍스트 메뉴는 더블 우클릭일 때만 열어 두 기능이 서로 끼어들지 않게 한다.
                    m_LastViewportRightClickTime = now;
                    m_LastViewportRightClickX = mouseX;
                    m_LastViewportRightClickY = mouseY;

                    if (isDoubleRightClick)
                    {
                        ShowObjectContextMenu(mouseX, mouseY, m_HierarchyPanel && m_HierarchyPanel->GetSelectedEntity());
                        mouseEvent.Handled = true;
                        return;
                    }
                }
            }

            if (mouseEvent.GetButton() == 0 && m_HierarchyPanel && m_HierarchyPanel->IsPointInside(mouseEvent.GetX(), mouseEvent.GetY()))
            {
                Entity hoveredEntity = m_HierarchyPanel->GetEntityAt(mouseEvent.GetX(), mouseEvent.GetY());
                if (hoveredEntity)
                {
                    m_PrefabDragEntity = hoveredEntity;
                    m_PrefabDragStartX = mouseEvent.GetX();
                    m_PrefabDragStartY = mouseEvent.GetY();
                    m_IsDraggingPrefabToAssetBrowser = false;
                }
            }
        }

        if (hadBlockingPopup && isPopupMouseEvent)
        {
            if (m_RootUI)
                m_RootUI->OnEvent(e);

            e.Handled = true;
            return;
        }

        if (e.GetEventType() == EventType::MouseMoved && m_PrefabDragEntity)
        {
            MouseMovedEvent& mouseEvent = static_cast<MouseMovedEvent&>(e);
            float dx = mouseEvent.GetX() - m_PrefabDragStartX;
            float dy = mouseEvent.GetY() - m_PrefabDragStartY;

            if ((dx * dx + dy * dy) > 64.0f)
                m_IsDraggingPrefabToAssetBrowser = true;

            if (m_IsDraggingPrefabToAssetBrowser)
            {
                e.Handled = true;
                return;
            }
        }

        if (e.GetEventType() == EventType::MouseButtonReleased)
        {
            MouseButtonReleasedEvent& mouseEvent = static_cast<MouseButtonReleasedEvent&>(e);
            if (mouseEvent.GetButton() == 0 && m_PrefabDragEntity)
            {
                if (m_IsDraggingPrefabToAssetBrowser && m_AssetBrowserPanel &&
                    m_AssetBrowserPanel->IsDropTargetPoint(mouseEvent.GetX(), mouseEvent.GetY()))
                {
                    // 하이어라키 오브젝트를 에셋 브라우저에 놓으면 현재 폴더에 프리팹을 만든다.
                    SavePrefabToDirectory(m_PrefabDragEntity, m_AssetBrowserPanel->GetCurrentAssetDirectory());
                    e.Handled = true;
                }

                m_PrefabDragEntity = {};
                m_IsDraggingPrefabToAssetBrowser = false;
                if (e.Handled)
                    return;
            }
        }

        // 마우스 피킹 콜백
        m_ViewportWidget->SetOnMouseDown([this](float mouseX, float mouseY) {
            auto vpPos = m_ViewportWidget->GetCalculatedPosition();
            float localX = mouseX - vpPos.x;
            float localY = mouseY - vpPos.y;
            int pixelData = m_Framebuffer->ReadPixel((uint32_t)localX, (uint32_t)localY);

            if (pixelData >= 0 && m_ActiveScene->GetRegistry().valid((entt::entity)pixelData))
            {
                CCEngine::Entity clickedEntity{ (entt::entity)pixelData, m_ActiveScene };
                bool isCtrlPressed = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                if (isCtrlPressed)
                {
                    std::vector<Entity> nextSelection = m_HierarchyPanel->GetSelectedEntities();
                    auto existing = std::find_if(nextSelection.begin(), nextSelection.end(),
                        [clickedEntity](Entity selected) { return selected == clickedEntity; });

                    if (existing != nextSelection.end())
                        nextSelection.erase(existing);
                    else
                        nextSelection.push_back(clickedEntity);

                    Entity activeEntity = nextSelection.empty() ? Entity{} : nextSelection.back();
                    m_HierarchyPanel->SetSelectedEntities(nextSelection, activeEntity);
                }
                else
                {
                    m_HierarchyPanel->SetSelectedEntity(clickedEntity);
                }
                std::cout << "[Picking] Picked Entity ID: " << pixelData << std::endl;
            }
            else
            {
                std::cout << "[Picking] Ignored Empty Space!" << std::endl;
            }
            });

        bool shouldRouteUIFirst = true;
        if (m_RootUI && m_ViewportWidget)
        {
            float mouseX = 0.0f;
            float mouseY = 0.0f;
            bool isMouseEvent = true;

            if (e.GetEventType() == EventType::MouseButtonPressed) { auto& me = static_cast<MouseButtonPressedEvent&>(e); mouseX = me.GetX(); mouseY = me.GetY(); }
            else if (e.GetEventType() == EventType::MouseMoved) { auto& me = static_cast<MouseMovedEvent&>(e); mouseX = me.GetX(); mouseY = me.GetY(); }
            else if (e.GetEventType() == EventType::MouseButtonReleased) { auto& me = static_cast<MouseButtonReleasedEvent&>(e); mouseX = me.GetX(); mouseY = me.GetY(); }
            else { isMouseEvent = false; }

            if (isMouseEvent)
            {
                UI::Widget* topmost = getTopmostWidgetAt(m_RootUI, mouseX, mouseY);
                shouldRouteUIFirst = !isWidgetOrChildOf(topmost, m_ViewportWidget);
            }
        }

        auto routeViewportGizmo = [&]()
        {
            if (e.Handled || !m_ViewportWidget)
                return;

            float mouseX = 0.0f; float mouseY = 0.0f;
            if (e.GetEventType() == EventType::MouseButtonPressed) { auto& me = static_cast<MouseButtonPressedEvent&>(e); mouseX = me.GetX(); mouseY = me.GetY(); }
            else if (e.GetEventType() == EventType::MouseMoved) { auto& me = static_cast<MouseMovedEvent&>(e); mouseX = me.GetX(); mouseY = me.GetY(); }
            else if (e.GetEventType() == EventType::MouseButtonReleased) { auto& me = static_cast<MouseButtonReleasedEvent&>(e); mouseX = me.GetX(); mouseY = me.GetY(); }

            auto vpPos = m_ViewportWidget->GetCalculatedPosition();
            auto vpSize = m_ViewportWidget->GetCalculatedSize();

            bool isInsideViewport = (mouseX >= vpPos.x && mouseX <= vpPos.x + vpSize.x && mouseY >= vpPos.y && mouseY <= vpPos.y + vpSize.y);
            UI::Widget* topmost = m_RootUI ? getTopmostWidgetAt(m_RootUI, mouseX, mouseY) : nullptr;
            bool viewportIsTopmost = isWidgetOrChildOf(topmost, m_ViewportWidget);

            if ((isInsideViewport && viewportIsTopmost) || m_GizmoSystem.IsDragging())
            {
                if (e.GetEventType() == EventType::MouseButtonPressed &&
                    static_cast<MouseButtonPressedEvent&>(e).GetButton() == 0)
                {
                    // 씬 조작을 시작하면 이전 Inspector 입력칸의 포커스를 끝낸다.
                    // 그래야 바로 이어서 누른 Ctrl+Z/Y가 입력칸에 흡수되지 않는다.
                    UI::Widget::ClearKeyboardFocus(nullptr);
                }

                auto selectedEntity = m_HierarchyPanel->GetSelectedEntity();
                auto selectedEntities = m_HierarchyPanel->GetSelectedEntities();
                bool wasDragging = m_GizmoSystem.IsDragging();
                m_GizmoSystem.OnEvent(e, selectedEntities, selectedEntity, m_Camera.GetViewMatrix(), m_Camera.GetProjectionMatrix(), vpSize.x, vpSize.y, vpPos.x, vpPos.y);
                bool isDragging = m_GizmoSystem.IsDragging();

                if (!wasDragging && isDragging && m_GizmoSystem.GetMode() == GizmoMode::Collider && !m_IsColliderEditUndoOpen)
                {
                    m_UndoManager.BeginSceneStructureChange("Edit Collider");
                    m_IsColliderEditUndoOpen = true;
                }
                else if (wasDragging && !isDragging && m_IsColliderEditUndoOpen)
                {
                    m_UndoManager.CommitSceneStructureChange();
                    m_IsColliderEditUndoOpen = false;
                }

                if (!wasDragging && isDragging && m_GizmoSystem.GetMode() != GizmoMode::Collider && selectedEntities.size() > 1 && !m_IsMultiTransformUndoOpen)
                {
                    // 여러 오브젝트가 함께 움직일 때는 개별 Transform 기록 대신 씬 스냅샷으로 묶는다.
                    // 그래야 Ctrl+Z 한 번에 선택 묶음 전체가 같은 시점으로 돌아간다.
                    m_UndoManager.BeginSceneStructureChange("Transform Multiple Objects");
                    m_IsMultiTransformUndoOpen = true;
                }
                else if (wasDragging && !isDragging && m_IsMultiTransformUndoOpen)
                {
                    m_UndoManager.CommitSceneStructureChange();
                    m_IsMultiTransformUndoOpen = false;
                }
            }
        };

        if (shouldRouteUIFirst)
        {
            if (!e.Handled && m_RootUI) m_RootUI->OnEvent(e);
            routeViewportGizmo();
        }
        else
        {
            routeViewportGizmo();
            if (!e.Handled && m_RootUI) m_RootUI->OnEvent(e);
        }

        // 4. UI가 이벤트를 먹지 않았다면, 3D 카메라나 씬에 넘겨줌
        if (!e.Handled)
        {
            // m_Camera.OnEvent(e); 
            // m_ActiveScene->OnEvent(e);
        }
    }

    void EditorLayer::OnImGuiRender()
    {}

    void EditorLayer::ShowObjectContextMenu(float x, float y, bool allowDelete)
    {
        if (!m_ObjectContextMenuPanel)
            return;

        float width = 160.0f;
        float height = allowDelete ? 156.0f : 104.0f;
        auto& mainWindow = Application::Get()->GetWindow();
        x = (std::min)(x, (float)mainWindow.GetWidth() - width);
        y = (std::min)(y, (float)mainWindow.GetHeight() - height);
        x = (std::max)(x, 0.0f);
        y = (std::max)(y, 0.0f);

        m_ObjectContextMenuPanel->SetAnchorMin(0.0f, 0.0f);
        m_ObjectContextMenuPanel->SetAnchorMax(0.0f, 0.0f);
        m_ObjectContextMenuPanel->SetOffsetMin(x, y);
        m_ObjectContextMenuPanel->SetOffsetMax(x + width, y + height);
        if (m_BtnDeleteObject)
            m_BtnDeleteObject->SetVisible(allowDelete);
        if (m_BtnCreatePrefab)
            m_BtnCreatePrefab->SetVisible(allowDelete);
        if (m_MeshObjectSubmenuPanel)
            m_MeshObjectSubmenuPanel->SetVisible(false);

        m_ObjectContextMenuPanel->SetVisible(true);
        m_ObjectContextMenuPanel->BringToFront();
    }

    void EditorLayer::ShowMeshObjectSubmenu()
    {
        if (!m_ObjectContextMenuPanel || !m_MeshObjectSubmenuPanel)
            return;

        const auto menuPos = m_ObjectContextMenuPanel->GetCalculatedPosition();
        const auto menuSize = m_ObjectContextMenuPanel->GetCalculatedSize();
        constexpr float submenuWidth = 160.0f;
        constexpr float submenuHeight = 182.0f;
        auto& mainWindow = Application::Get()->GetWindow();

        float x = menuPos.x + menuSize.x;
        float y = menuPos.y + 26.0f;
        if (x + submenuWidth > mainWindow.GetWidth())
            x = menuPos.x - submenuWidth;
        y = (std::min)(y, (float)mainWindow.GetHeight() - submenuHeight);
        y = (std::max)(y, 0.0f);

        m_MeshObjectSubmenuPanel->SetOffsetMin(x, y);
        m_MeshObjectSubmenuPanel->SetOffsetMax(x + submenuWidth, y + submenuHeight);
        m_MeshObjectSubmenuPanel->SetVisible(true);
    }

    void EditorLayer::HideObjectContextMenu()
    {
        if (m_ObjectContextMenuPanel)
            m_ObjectContextMenuPanel->SetVisible(false);
        if (m_MeshObjectSubmenuPanel)
            m_MeshObjectSubmenuPanel->SetVisible(false);
    }

    Entity EditorLayer::CreateEmptyObject()
    {
        if (!m_ActiveScene)
            return {};

        m_UndoManager.BeginSceneStructureChange("Create GameObject");
        Entity entity = m_ActiveScene->CreateEntity("GameObject");
        RefreshEditorSelection(entity);
        m_UndoManager.CommitSceneStructureChange();
        return entity;
    }

    Entity EditorLayer::CreatePrimitiveObject(const std::string& name, int meshTypeValue)
    {
        if (!m_ActiveScene)
            return {};

        MeshComponent::MeshType meshType = static_cast<MeshComponent::MeshType>(meshTypeValue);
        m_UndoManager.BeginSceneStructureChange("Create " + name);
        Entity entity = m_ActiveScene->CreateEntity(name);
        auto& mesh = entity.AddComponent<MeshComponent>(meshType);
        mesh.MeshData = CreateDefaultMeshForType(meshType);
        mesh.BaseColor = { 0.2f, 0.3f, 0.9f, 1.0f };

        RefreshEditorSelection(entity);
        m_UndoManager.CommitSceneStructureChange();
        return entity;
    }

    Entity EditorLayer::CreateLightObject()
    {
        if (!m_ActiveScene)
            return {};

        m_UndoManager.BeginSceneStructureChange("Create Light");
        Entity entity = m_ActiveScene->CreateEntity("Light");
        auto& transform = entity.GetComponent<TransformComponent>();
        auto& light = entity.AddComponent<LightComponent>();

        // 초기 씬의 Fill Light (Cool)과 같은 값을 새 Light의 고정 기본값으로 사용한다.
        transform.Rotation = {
            DirectX::XMConvertToRadians(15.0f),
            DirectX::XMConvertToRadians(135.0f),
            0.0f
        };
        DirectX::XMStoreFloat4(
            &transform.QuaternionRotation,
            DirectX::XMQuaternionRotationRollPitchYaw(
                transform.Rotation.x,
                transform.Rotation.y,
                transform.Rotation.z));
        light.LightColor = { 0.4f, 0.5f, 1.0f };
        light.Intensity = 0.5f;

        RefreshEditorSelection(entity);
        m_UndoManager.CommitSceneStructureChange();
        return entity;
    }

    Entity EditorLayer::CreateCameraObject()
    {
        if (!m_ActiveScene)
            return {};

        m_UndoManager.BeginSceneStructureChange("Create Camera");
        Entity entity = m_ActiveScene->CreateEntity("Camera");
        auto& transform = entity.GetComponent<TransformComponent>();
        auto& camera = entity.AddComponent<CameraComponent>();

        // 초기 Main Camera와 같은 고정 기본 위치/회전을 사용한다.
        transform.Translation = { 0.0f, 3.0f, -6.0f };
        transform.Rotation = { DirectX::XMConvertToRadians(20.0f), 0.0f, 0.0f };
        DirectX::XMStoreFloat4(
            &transform.QuaternionRotation,
            DirectX::XMQuaternionRotationRollPitchYaw(
                transform.Rotation.x,
                transform.Rotation.y,
                transform.Rotation.z));

        // 이미 게임 뷰 카메라가 있으면 보조 카메라, 없으면 즉시 게임 뷰 카메라가 된다.
        bool hasPrimaryCamera = false;
        auto cameraView = m_ActiveScene->GetRegistry().view<TransformComponent, CameraComponent>();
        for (auto source : cameraView)
        {
            if (source == (entt::entity)entity)
                continue;
            if (cameraView.get<CameraComponent>(source).Primary)
            {
                hasPrimaryCamera = true;
                break;
            }
        }
        camera.Primary = !hasPrimaryCamera;

        RefreshEditorSelection(entity);
        m_UndoManager.CommitSceneStructureChange();
        return entity;
    }

    void EditorLayer::DeleteSelectedObject()
    {
        if (!m_ActiveScene || !m_HierarchyPanel)
            return;

        std::vector<Entity> selectedEntities = m_HierarchyPanel->GetSelectedEntities();
        if (selectedEntities.empty())
            return;

        std::unordered_set<entt::entity> selectedSet;
        for (Entity selected : selectedEntities)
        {
            if (selected && m_ActiveScene->GetRegistry().valid((entt::entity)selected))
                selectedSet.insert((entt::entity)selected);
        }
        if (selectedSet.empty())
            return;

        std::vector<Entity> deleteRoots;
        for (Entity selected : selectedEntities)
        {
            if (!selected || !m_ActiveScene->GetRegistry().valid((entt::entity)selected))
                continue;

            bool hasSelectedAncestor = false;
            Entity current = selected;
            while (current.HasComponent<RelationshipComponent>())
            {
                entt::entity parent = current.GetComponent<RelationshipComponent>().Parent;
                if (parent == entt::null)
                    break;

                if (selectedSet.find(parent) != selectedSet.end())
                {
                    hasSelectedAncestor = true;
                    break;
                }
                current = Entity{ parent, m_ActiveScene };
            }

            if (!hasSelectedAncestor)
                deleteRoots.push_back(selected);
        }

        std::string label = deleteRoots.size() > 1 ? "Delete Multiple Objects" : "Delete Object";
        if (deleteRoots.size() == 1 && deleteRoots[0].HasComponent<TagComponent>())
            label = "Delete " + deleteRoots[0].GetComponent<TagComponent>().Tag;
        m_UndoManager.BeginSceneStructureChange(label);

        bool deletedPrimaryCamera = false;
        for (Entity selected : deleteRoots)
        {
            if (!selected || !m_ActiveScene->GetRegistry().valid((entt::entity)selected))
                continue;

            deletedPrimaryCamera = deletedPrimaryCamera ||
                (selected.HasComponent<CameraComponent>() && selected.GetComponent<CameraComponent>().Primary);
            m_ActiveScene->DestroyEntity(selected);
        }

        // 게임 뷰 카메라가 삭제되면 남은 첫 카메라가 자동 승계한다.
        if (deletedPrimaryCamera)
        {
            auto cameraView = m_ActiveScene->GetRegistry().view<CameraComponent>();
            for (auto entity : cameraView)
            {
                cameraView.get<CameraComponent>(entity).Primary = true;
                break;
            }
        }
        RefreshEditorSelection({});
        m_UndoManager.CommitSceneStructureChange();
    }

    void EditorLayer::DuplicateSelectedObject()
    {
        if (!m_ActiveScene || !m_HierarchyPanel)
            return;

        std::vector<Entity> selectedEntities = m_HierarchyPanel->GetSelectedEntities();
        if (selectedEntities.empty())
            return;

        std::string label = selectedEntities.size() > 1 ? "Duplicate Multiple Objects" : "Duplicate Object";
        if (selectedEntities.size() == 1 && selectedEntities[0].HasComponent<TagComponent>())
            label = "Duplicate " + selectedEntities[0].GetComponent<TagComponent>().Tag;

        m_UndoManager.BeginSceneStructureChange(label);
        std::vector<Entity> duplicatedEntities;
        for (Entity selected : selectedEntities)
        {
            if (!selected || !m_ActiveScene->GetRegistry().valid((entt::entity)selected))
                continue;

            Entity duplicated = m_ActiveScene->DuplicateEntity(selected);
            if (duplicated)
                duplicatedEntities.push_back(duplicated);
        }

        if (!duplicatedEntities.empty())
        {
            Entity activeDuplicate = duplicatedEntities.back();
            for (UI::HierarchyPanel* hierarchy : m_HierarchyPanels)
            {
                if (!hierarchy)
                    continue;

                hierarchy->SetSelectedEntities(duplicatedEntities, activeDuplicate);
                hierarchy->Refresh();
            }

            for (UI::InspectorPanel* inspector : m_InspectorPanels)
            {
                if (inspector)
                    inspector->SetSelectedEntity(activeDuplicate);
            }
        }
        m_UndoManager.CommitSceneStructureChange();
    }

    void EditorLayer::RefreshEditorSelection(Entity selected)
    {
        for (UI::HierarchyPanel* hierarchy : m_HierarchyPanels)
        {
            if (!hierarchy)
                continue;
            hierarchy->SetSelectedEntity(selected);
            hierarchy->Refresh();
        }

        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector)
                inspector->SetSelectedEntity(selected);
        }
    }

    void EditorLayer::RebindScenePanels(Entity selected)
    {
        for (UI::HierarchyPanel* hierarchy : m_HierarchyPanels)
        {
            if (!hierarchy)
                continue;

            hierarchy->SetContext(m_ActiveScene);
            hierarchy->SetSelectedEntity(selected);
            hierarchy->Refresh();
        }

        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector)
                inspector->SetSelectedEntity(selected);
        }
    }

    void EditorLayer::SetActiveScene(Scene* scene, Entity selected)
    {
        if (!scene || scene == m_ActiveScene)
        {
            RebindScenePanels(selected);
            return;
        }

        m_ActiveScene = scene;
        RebindScenePanels(selected);
    }

    bool EditorLayer::IsInPlayMode() const
    {
        return m_EditorScene != nullptr;
    }

    bool EditorLayer::EnterPlayMode()
    {
        if (!m_ActiveScene || IsInPlayMode())
            return false;

        if (!CommitPendingScriptFields())
            return false;

        std::string scriptReadinessReason;
        if (!ScriptCompiler::CanEnterPlayMode(scriptReadinessReason))
        {
            ConsoleLog::Warning(scriptReadinessReason);
            return false;
        }

        m_UndoManager.ClearTransformHistory();
        m_UndoManager.ClearSceneStructureHistory();

        m_EditorScene = m_ActiveScene;
        Scene* runtimeScene = Scene::Copy(m_EditorScene);
        if (!runtimeScene)
        {
            m_EditorScene = nullptr;
            ConsoleLog::Error("Failed to create Play Mode scene copy.");
            return false;
        }

        // Play Mode는 에디터 씬을 직접 실행하지 않고 복사본을 실행한다.
        // 런타임에서 스크립트나 물리가 Transform을 바꿔도 Stop 순간 복사본을 버리므로 원본 씬은 그대로 남는다.
        m_ActiveScene = runtimeScene;
        m_ActiveScene->OnRuntimeStart();
        RebindScenePanels({});
        UpdatePlayModeButtons();
        ConsoleLog::Info("Entered Play Mode. Editor scene is isolated.");
        return true;
    }

    bool EditorLayer::ExitPlayMode()
    {
        if (!IsInPlayMode())
            return false;

        if (m_ActiveScene)
        {
            m_ActiveScene->OnRuntimeStop();
            delete m_ActiveScene;
        }

        // Stop은 런타임 복사본을 폐기하고 저장되어 있던 에디터 씬 포인터로 되돌아간다.
        // 이 경계가 있어야 Play 중 실험한 값이 씬 파일이나 Undo 히스토리에 섞이지 않는다.
        m_ActiveScene = m_EditorScene;
        m_EditorScene = nullptr;

        if (m_ActiveScene)
            m_ActiveScene->SetSceneState(SceneState::Edit);

        m_UndoManager.ClearTransformHistory();
        m_UndoManager.ClearSceneStructureHistory();
        RebindScenePanels({});
        UpdatePlayModeButtons();
        ConsoleLog::Info("Exited Play Mode. Runtime scene changes were discarded.");
        return true;
    }

    void EditorLayer::TogglePausePlayMode()
    {
        if (!m_ActiveScene || !IsInPlayMode())
            return;

        SceneState state = m_ActiveScene->GetState();
        if (state == SceneState::Play)
            m_ActiveScene->SetSceneState(SceneState::Pause);
        else if (state == SceneState::Pause)
            m_ActiveScene->SetSceneState(SceneState::Play);

        UpdatePlayModeButtons();
    }

    void EditorLayer::UpdatePlayModeButtons()
    {
        if (m_BtnPlay)
        {
            bool active = m_ActiveScene && m_ActiveScene->GetState() == SceneState::Play;
            m_BtnPlay->SetActive(active);
        }

        if (m_BtnPause)
        {
            bool active = m_ActiveScene && m_ActiveScene->GetState() == SceneState::Pause;
            m_BtnPause->SetActive(active);
        }
    }

    void EditorLayer::FrameSelectedEntity()
    {
        if (!m_HierarchyPanel)
            return;

        std::vector<Entity> selectedEntities = m_HierarchyPanel->GetSelectedEntities();
        if (selectedEntities.empty())
            return;

        DirectX::XMVECTOR minPoint = DirectX::XMVectorZero();
        DirectX::XMVECTOR maxPoint = DirectX::XMVectorZero();
        bool hasPoint = false;
        float radiusFloor = 1.0f;
        for (Entity selected : selectedEntities)
        {
            if (!selected || !selected.HasComponent<TransformComponent>())
                continue;

            AccumulateFrameBounds(selected, minPoint, maxPoint, hasPoint);

            if (selected.HasComponent<MeshComponent>())
            {
                const auto& transform = selected.GetComponent<TransformComponent>();
                radiusFloor = (std::max)(radiusFloor, (std::max)({ transform.Scale.x, transform.Scale.y, transform.Scale.z, 1.0f }));
            }
            if (selected.HasComponent<ModelComponent>())
                radiusFloor = (std::max)(radiusFloor, 3.0f);
        }

        if (!hasPoint)
            return;

        DirectX::XMVECTOR center = DirectX::XMVectorScale(DirectX::XMVectorAdd(minPoint, maxPoint), 0.5f);
        DirectX::XMVECTOR extent = DirectX::XMVectorSubtract(maxPoint, minPoint);
        float radius = DirectX::XMVectorGetX(DirectX::XMVector3Length(extent)) * 0.5f;

        radius = (std::max)(radius, radiusFloor);

        DirectX::XMFLOAT3 target;
        DirectX::XMStoreFloat3(&target, center);

        // 상용 에디터의 Frame Selected와 같은 역할이다.
        // 선택 대상의 계층 위치를 훑어 중심을 잡고, 카메라는 현재 방향을 유지한 채 뒤로 물러난다.
        m_Camera.FrameSelection(target, radius);
    }

    void EditorLayer::UpdateSceneToolButtons()
    {
        GizmoMode mode = m_GizmoSystem.GetMode();

        if (m_BtnToolSelect) m_BtnToolSelect->SetActive(mode == GizmoMode::None);
        if (m_BtnToolMove) m_BtnToolMove->SetActive(mode == GizmoMode::Translate);
        if (m_BtnToolRotate) m_BtnToolRotate->SetActive(mode == GizmoMode::Rotate);
        if (m_BtnToolScale) m_BtnToolScale->SetActive(mode == GizmoMode::Scale);
        if (m_BtnToolCollider) m_BtnToolCollider->SetActive(mode == GizmoMode::Collider);

        if (m_BtnToolSpace)
        {
            bool isLocal = m_GizmoSystem.GetSpace() == GizmoSpace::Local;
            m_BtnToolSpace->SetText(isLocal ? "Space: Local" : "Space: World");
            m_BtnToolSpace->SetActive(isLocal);
        }

        if (m_BtnToolPivot)
        {
            bool isCenter = m_GizmoSystem.GetPivotMode() == GizmoPivotMode::Center;
            m_BtnToolPivot->SetText(isCenter ? "Pivot: Center" : "Pivot: Pivot");
            m_BtnToolPivot->SetActive(isCenter);
        }

        if (m_BtnToolSnap)
        {
            m_BtnToolSnap->SetText(m_GizmoSystem.IsSnappingEnabled() ? "Snap: On" : "Snap: Off");
            m_BtnToolSnap->SetActive(m_GizmoSystem.IsSnappingEnabled());
        }

        UpdateSceneGridButton();
        UpdateSceneHDRButtons();
        UpdatePhysicsDebugButton();
        UpdateRootMotionDebugButton();
    }

    void EditorLayer::ConfigureColliderEditCallbacks(UI::InspectorPanel* inspector)
    {
        if (!inspector)
            return;

        auto toGizmoShape = [](UI::InspectorPanel::ColliderEditShape shape)
        {
            switch (shape)
            {
                case UI::InspectorPanel::ColliderEditShape::Box: return ColliderEditShape::Box;
                case UI::InspectorPanel::ColliderEditShape::Sphere: return ColliderEditShape::Sphere;
                case UI::InspectorPanel::ColliderEditShape::Cylinder: return ColliderEditShape::Cylinder;
                default: return ColliderEditShape::Auto;
            }
        };

        auto toGizmoSnapValue = [](UI::InspectorPanel::ColliderSnapValue value)
        {
            switch (value)
            {
                case UI::InspectorPanel::ColliderSnapValue::Offset: return ColliderSnapValue::Offset;
                case UI::InspectorPanel::ColliderSnapValue::Size: return ColliderSnapValue::Size;
                case UI::InspectorPanel::ColliderSnapValue::Radius: return ColliderSnapValue::Radius;
                case UI::InspectorPanel::ColliderSnapValue::Height: return ColliderSnapValue::Height;
                default: return ColliderSnapValue::Offset;
            }
        };

        inspector->SetColliderEditCallbacks(
            [this, toGizmoShape](Entity entity, UI::InspectorPanel::ColliderEditShape shape)
            {
                return m_GizmoSystem.IsColliderEditTarget(entity, toGizmoShape(shape));
            },
            [this, toGizmoShape](Entity entity, UI::InspectorPanel::ColliderEditShape shape)
            {
                const ColliderEditShape targetShape = toGizmoShape(shape);
                const bool wasEditingTarget = m_GizmoSystem.IsColliderEditTarget(entity, targetShape);
                if (wasEditingTarget)
                {
                    m_GizmoSystem.SetMode(GizmoMode::Translate);
                }
                else
                {
                    m_GizmoSystem.SetMode(GizmoMode::Collider);
                    m_GizmoSystem.SetColliderEditTarget(entity, targetShape);
                    // 인스펙터 버튼은 편집 대상을 정할 뿐, 하이어라키의 다중 선택을 바꾸면 안 된다.
                    // 활성 오브젝트의 손잡이 하나를 움직이면 같은 형상의 선택 대상들이 함께 편집된다.
                }

                UpdateSceneToolButtons();
                RefreshColliderEditInspectors();
            });

        inspector->SetColliderSnapCallbacks(
            [this]() { return m_GizmoSystem.IsSnappingEnabled(); },
            [this](bool enabled)
            {
                m_GizmoSystem.SetSnappingEnabled(enabled);
                UpdateSceneToolButtons();
                RefreshColliderEditInspectors();
            },
            [this, toGizmoSnapValue](UI::InspectorPanel::ColliderSnapValue value)
            {
                return m_GizmoSystem.GetColliderSnapStep(toGizmoSnapValue(value));
            },
            [this, toGizmoSnapValue](UI::InspectorPanel::ColliderSnapValue value, float step)
            {
                m_GizmoSystem.SetColliderSnapStep(toGizmoSnapValue(value), step);
            });
    }

    void EditorLayer::RefreshColliderEditInspectors()
    {
        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector)
                inspector->RequestRebuild();
        }
    }

    void EditorLayer::UpdatePhysicsDebugButton()
    {
        if (!m_BtnPhysicsDebug)
            return;

        if (!m_ShowPhysicsDebug)
        {
            m_BtnPhysicsDebug->SetText("Physics: Off >");
            m_BtnPhysicsDebug->SetActive(false);
            UpdatePhysicsDebugOptionButtons();
            return;
        }

        std::string dimension = "Both";
        if (m_PhysicsDebugDimension == PhysicsDebugDimension::TwoD)
            dimension = "2D";
        else if (m_PhysicsDebugDimension == PhysicsDebugDimension::ThreeD)
            dimension = "3D";

        m_BtnPhysicsDebug->SetText("Physics: " + dimension + (m_PhysicsDebugAllEntities ? "/All >" : "/Sel >"));
        m_BtnPhysicsDebug->SetActive(true);
        UpdatePhysicsDebugOptionButtons();
    }

    void EditorLayer::UpdatePhysicsDebugOptionButtons()
    {
        if (m_BtnPhysicsDebugEnabled)
        {
            m_BtnPhysicsDebugEnabled->SetText(m_ShowPhysicsDebug ? "Enabled: On" : "Enabled: Off");
            m_BtnPhysicsDebugEnabled->SetActive(m_ShowPhysicsDebug);
        }
        if (m_BtnPhysicsDebugDimension)
        {
            const char* text = m_PhysicsDebugDimension == PhysicsDebugDimension::TwoD ? "Dimension: 2D" :
                m_PhysicsDebugDimension == PhysicsDebugDimension::ThreeD ? "Dimension: 3D" : "Dimension: 2D + 3D";
            m_BtnPhysicsDebugDimension->SetText(text);
        }
        if (m_BtnPhysicsDebugScope)
            m_BtnPhysicsDebugScope->SetText(m_PhysicsDebugAllEntities ? "Scope: All" : "Scope: Selected");
        if (m_BtnPhysicsColliderMode)
        {
            m_BtnPhysicsColliderMode->SetText(m_ShowPhysicsColliders ? "Collider Shapes: On" : "Collider Shapes: Off");
            m_BtnPhysicsColliderMode->SetActive(m_ShowPhysicsColliders);
        }
        if (m_BtnPhysicsMeshWireMode)
        {
            m_BtnPhysicsMeshWireMode->SetText(m_ShowPhysicsMeshWire ? "Mesh Wire: On" : "Mesh Wire: Off");
            m_BtnPhysicsMeshWireMode->SetActive(m_ShowPhysicsMeshWire);
        }
        if (m_BtnPhysicsBodyCenters)
        {
            m_BtnPhysicsBodyCenters->SetText(m_ShowPhysicsBodyCenters ? "Body Centers: On" : "Body Centers: Off");
            m_BtnPhysicsBodyCenters->SetActive(m_ShowPhysicsBodyCenters);
        }
        if (m_BtnPhysicsTriggerMode)
        {
            m_BtnPhysicsTriggerMode->SetText(m_PhysicsDebugTriggersOnly ? "Triggers: Only" : "Triggers: Highlight");
            m_BtnPhysicsTriggerMode->SetActive(m_PhysicsDebugTriggersOnly);
        }
    }

    void EditorLayer::HidePhysicsDebugDropdown()
    {
        if (m_PhysicsDebugDropdownPanel)
            m_PhysicsDebugDropdownPanel->SetVisible(false);
    }

    void EditorLayer::UpdateSceneGridButton()
    {
        if (!m_BtnSceneGrid)
            return;

        switch (m_SceneGridMode)
        {
            case SceneGridMode::RGB:
                m_BtnSceneGrid->SetText("Grid: RGB");
                m_BtnSceneGrid->SetActive(true);
                break;
            case SceneGridMode::Gray:
                m_BtnSceneGrid->SetText("Grid: Gray");
                m_BtnSceneGrid->SetActive(true);
                break;
            default:
                m_BtnSceneGrid->SetText("Grid: Off");
                m_BtnSceneGrid->SetActive(false);
                break;
        }
    }

    void EditorLayer::UpdateSceneHDRButtons()
    {
        if (m_BtnSceneHDR)
        {
            m_BtnSceneHDR->SetText(m_SceneHDRPreview ? "HDR Preview: On" : "HDR Preview: Off");
            m_BtnSceneHDR->SetActive(m_SceneHDRPreview);
        }
        std::ostringstream exposure;
        exposure << std::fixed << std::setprecision(1) << m_SceneExposureEV;
        if (m_BtnSceneExposureDown) m_BtnSceneExposureDown->SetText("EV -  (" + exposure.str() + ")");
        if (m_BtnSceneExposureUp) m_BtnSceneExposureUp->SetText("EV +  (" + exposure.str() + ")");
        if (m_BtnSceneToneMapping)
        {
            m_BtnSceneToneMapping->SetText(m_SceneToneMapping == 1 ? "Tone Mapping: Reinhard" : "Tone Mapping: Clamp");
            m_BtnSceneToneMapping->SetActive(m_SceneToneMapping == 1);
        }
    }

    void EditorLayer::UpdateRootMotionDebugButton()
    {
        if (!m_BtnRootMotionDebug)
            return;

        m_BtnRootMotionDebug->SetText(m_ShowRootMotionDebug ? "Root Motion: On" : "Root Motion: Off");
        m_BtnRootMotionDebug->SetActive(m_ShowRootMotionDebug);

        if (m_BtnRootMotionPathShorter)
            m_BtnRootMotionPathShorter->SetText("Limit -");
        if (m_BtnRootMotionPathLonger)
            m_BtnRootMotionPathLonger->SetText("Limit +");
        if (m_BtnRootMotionOptions)
            m_BtnRootMotionOptions->SetText("Root Options (" + std::to_string(m_RootMotionDebugPathLimit) + ") >");
        UpdateRootMotionDebugOptionButtons();
    }

    void EditorLayer::UpdateRootMotionDebugOptionButtons()
    {
        if (m_BtnRootMotionScopeMode)
        {
            m_BtnRootMotionScopeMode->SetText(m_RootMotionDebugAllAnimators ? "Scope: All" : "Scope: Selected");
            m_BtnRootMotionScopeMode->SetActive(m_RootMotionDebugAllAnimators);
        }
        if (m_BtnRootMotionPathMode)
        {
            m_BtnRootMotionPathMode->SetText(m_ShowRootMotionPath ? "Path: On" : "Path: Off");
            m_BtnRootMotionPathMode->SetActive(m_ShowRootMotionPath);
        }
        if (m_BtnRootMotionRootMode)
        {
            m_BtnRootMotionRootMode->SetText(m_ShowRootMotionRoot ? "Root: On" : "Root: Off");
            m_BtnRootMotionRootMode->SetActive(m_ShowRootMotionRoot);
        }
        if (m_BtnRootMotionDeltaMode)
        {
            m_BtnRootMotionDeltaMode->SetText(m_ShowRootMotionDelta ? "Delta: On" : "Delta: Off");
            m_BtnRootMotionDeltaMode->SetActive(m_ShowRootMotionDelta);
        }
        if (m_BtnRootMotionRotationMode)
        {
            m_BtnRootMotionRotationMode->SetText(m_ShowRootMotionRotation ? "Rotation: On" : "Rotation: Off");
            m_BtnRootMotionRotationMode->SetActive(m_ShowRootMotionRotation);
        }
    }

    void EditorLayer::ClearRootMotionDebugPaths()
    {
        if (!m_ActiveScene)
            return;

        auto view = m_ActiveScene->GetRegistry().view<AnimatorComponent>();
        for (auto entityID : view)
        {
            auto& animator = view.get<AnimatorComponent>(entityID);
            // Clear는 디버그 표시용 런타임 기록만 지운다.
            // Animator 설정이나 현재 재생 상태를 건드리지 않아야 Play 테스트가 끊기지 않는다.
            animator.RuntimeRootMotionDelta = { 0.0f, 0.0f, 0.0f };
            animator.RuntimeRootMotionRotationDelta = { 0.0f, 0.0f, 0.0f, 1.0f };
            animator.RuntimeRootMotionRootWorld = { 0.0f, 0.0f, 0.0f };
            animator.RuntimeRootMotionRootMissing = false;
            animator.RuntimeRootMotionWrappedLoop = false;
            animator.RuntimeRootMotionLockXZ = false;
            animator.RuntimeRootMotionLockY = false;
            animator.RuntimeRootMotionLockRotation = false;
            animator.RuntimeRootMotionBaked = false;
            animator.RuntimeRootMotionRotationDegrees = 0.0f;
            animator.RuntimeRootMotionPath.clear();
        }
    }

    void EditorLayer::SetRootMotionDebugPathLimit(size_t maxPoints)
    {
        m_RootMotionDebugPathLimit = std::clamp(maxPoints, (size_t)16, (size_t)2048);
        UpdateRootMotionDebugButton();
        if (!m_ActiveScene)
            return;

        auto view = m_ActiveScene->GetRegistry().view<AnimatorComponent>();
        for (auto entityID : view)
        {
            auto& animator = view.get<AnimatorComponent>(entityID);
            animator.RuntimeRootMotionMaxPathPoints = m_RootMotionDebugPathLimit;
            if (animator.RuntimeRootMotionPath.size() > m_RootMotionDebugPathLimit)
            {
                const size_t removeCount = animator.RuntimeRootMotionPath.size() - m_RootMotionDebugPathLimit;
                animator.RuntimeRootMotionPath.erase(animator.RuntimeRootMotionPath.begin(), animator.RuntimeRootMotionPath.begin() + removeCount);
            }
        }
    }

    void EditorLayer::HideRootMotionDebugDropdown()
    {
        if (m_RootMotionDebugDropdownPanel)
            m_RootMotionDebugDropdownPanel->SetVisible(false);
    }

    void EditorLayer::RenderSceneGrid(const PerspectiveCamera& camera)
    {
        if (m_SceneGridMode == SceneGridMode::Off)
            return;

        const DirectX::XMFLOAT3 cameraPosition = camera.GetPosition();
        constexpr float gridStep = 1.0f;
        const float renderRadius = std::ceil((std::max)(camera.GetFarClip(), 10.0f)) + 2.0f;
        const int minX = static_cast<int>(std::floor(cameraPosition.x - renderRadius));
        const int maxX = static_cast<int>(std::ceil(cameraPosition.x + renderRadius));
        const int minZ = static_cast<int>(std::floor(cameraPosition.z - renderRadius));
        const int maxZ = static_cast<int>(std::ceil(cameraPosition.z + renderRadius));
        const float y = 0.002f;
        constexpr float minorThickness = 0.008f;
        const bool useRgbAxes = m_SceneGridMode == SceneGridMode::RGB;

        Renderer2D::BeginScene(camera);
        // 씬 메시가 그리드를 가리도록 깊이 검사를 켠다. 이를 빼면 바닥선이 오브젝트 위로 비쳐 보인다.
        RenderCommand::SetDepthTest(true);

        // 간격은 항상 1m로 고정한다. 카메라의 Far Clip보다 넓게 생성하면 FOV가 바뀌어도
        // 화면 안에 그리드의 끝점이 들어오지 않고 GPU 깊이 클리핑에서 자연스럽게 정리된다.
        for (int xIndex = minX; xIndex <= maxX; ++xIndex)
        {
            const float x = static_cast<float>(xIndex) * gridStep;
            const bool isAxis = xIndex == 0;
            const bool major = (xIndex % 5) == 0;
            DirectX::XMFLOAT4 color = major
                ? DirectX::XMFLOAT4{ 0.48f, 0.49f, 0.52f, 0.48f }
                : DirectX::XMFLOAT4{ 0.34f, 0.35f, 0.38f, 0.27f };
            if (isAxis)
                color = useRgbAxes ? DirectX::XMFLOAT4{ 0.82f, 0.24f, 0.24f, 0.82f } : DirectX::XMFLOAT4{ 0.64f, 0.65f, 0.68f, 0.72f };

            DrawWorldGridLine3D(
                { x, y, static_cast<float>(minZ) }, { x, y, static_cast<float>(maxZ) }, cameraPosition,
                minorThickness * (isAxis ? 2.2f : major ? 1.7f : 1.0f), color);
        }

        for (int zIndex = minZ; zIndex <= maxZ; ++zIndex)
        {
            const float z = static_cast<float>(zIndex) * gridStep;
            const bool isAxis = zIndex == 0;
            const bool major = (zIndex % 5) == 0;
            DirectX::XMFLOAT4 color = major
                ? DirectX::XMFLOAT4{ 0.48f, 0.49f, 0.52f, 0.48f }
                : DirectX::XMFLOAT4{ 0.34f, 0.35f, 0.38f, 0.27f };
            if (isAxis)
                color = useRgbAxes ? DirectX::XMFLOAT4{ 0.24f, 0.48f, 0.90f, 0.82f } : DirectX::XMFLOAT4{ 0.64f, 0.65f, 0.68f, 0.72f };

            DrawWorldGridLine3D(
                { static_cast<float>(minX), y, z }, { static_cast<float>(maxX), y, z }, cameraPosition,
                minorThickness * (isAxis ? 2.2f : major ? 1.7f : 1.0f), color);
        }

        Renderer2D::EndScene();
        RenderCommand::SetDepthTest(false);
    }

    void EditorLayer::RenderPhysicsDebugView(const PerspectiveCamera& camera, const std::vector<Entity>& selectedEntities)
    {
        if (!m_ActiveScene || !m_ShowPhysicsDebug ||
            (!m_ShowPhysicsColliders && !m_ShowPhysicsMeshWire && !m_ShowPhysicsBodyCenters))
            return;

        const bool draw2D = m_PhysicsDebugDimension != PhysicsDebugDimension::ThreeD;
        const bool draw3D = m_PhysicsDebugDimension != PhysicsDebugDimension::TwoD;

        std::vector<Entity> targets;
        if (!m_PhysicsDebugAllEntities)
        {
            targets = selectedEntities;
        }
        else
        {
            std::unordered_set<entt::entity> uniqueTargets;
            auto addTarget = [&](entt::entity entityID)
                {
                    if (uniqueTargets.insert(entityID).second)
                        targets.emplace_back(entityID, m_ActiveScene);
                };

            if (draw2D)
            {
                if (m_ShowPhysicsColliders)
                {
                    auto view = m_ActiveScene->GetRegistry().view<TransformComponent, BoxCollider2DComponent>();
                    targets.reserve(targets.size() + (size_t)view.size_hint());
                    for (auto entityID : view)
                        addTarget(entityID);
                }
                if (m_ShowPhysicsBodyCenters)
                    m_ActiveScene->GetRegistry().view<TransformComponent, Rigidbody2DComponent>().each([&](auto entityID, auto&, auto&) { addTarget(entityID); });
            }

            if (draw3D)
            {
                if (m_ShowPhysicsColliders)
                {
                    m_ActiveScene->GetRegistry().view<TransformComponent, BoxCollider3DComponent>().each([&](auto entityID, auto&, auto&) { addTarget(entityID); });
                    m_ActiveScene->GetRegistry().view<TransformComponent, SphereCollider3DComponent>().each([&](auto entityID, auto&, auto&) { addTarget(entityID); });
                    m_ActiveScene->GetRegistry().view<TransformComponent, CylinderCollider3DComponent>().each([&](auto entityID, auto&, auto&) { addTarget(entityID); });
                }
                if (m_ShowPhysicsColliders || m_ShowPhysicsMeshWire)
                    m_ActiveScene->GetRegistry().view<TransformComponent, MeshCollider3DComponent>().each([&](auto entityID, auto&, auto&) { addTarget(entityID); });
                if (m_ShowPhysicsBodyCenters)
                    m_ActiveScene->GetRegistry().view<TransformComponent, Rigidbody3DComponent>().each([&](auto entityID, auto&, auto&) { addTarget(entityID); });
            }
        }

        if (targets.empty())
            return;

        struct PhysicsBodyCenterMarker
        {
            DirectX::XMFLOAT3 Position;
            DirectX::XMFLOAT4 Color;
            bool Is3D = false;
        };
        std::vector<PhysicsBodyCenterMarker> bodyCenterMarkers;
        bodyCenterMarkers.reserve(targets.size());

        Renderer2D::BeginScene(camera);
        // 물리 디버그 표시는 장면의 표면 뒤로 숨으면 원인을 찾는 용도로 쓸 수 없다.
        // 특히 중심점은 모든 Collider를 그린 뒤 별도 오버레이로 출력해 깊이와 그리기 순서에 영향받지 않게 한다.
        RenderCommand::SetDepthTest(false);

        for (Entity entity : targets)
        {
            if (!entity || entity.GetScene() != m_ActiveScene)
                continue;

            entt::entity handle = (entt::entity)entity;
            if (!m_ActiveScene->GetRegistry().valid(handle) ||
                !entity.HasComponent<TransformComponent>() ||
                !m_ActiveScene->IsEntityActiveInHierarchy(entity))
            {
                continue;
            }

            DirectX::XMMATRIX entityWorld = GetEditorWorldTransform(entity);
            const bool trigger2D = draw2D && entity.HasComponent<BoxCollider2DComponent>() &&
                entity.GetComponent<BoxCollider2DComponent>().IsTrigger;
            const bool trigger3D = draw3D &&
                ((entity.HasComponent<BoxCollider3DComponent>() && entity.GetComponent<BoxCollider3DComponent>().IsTrigger) ||
                 (entity.HasComponent<SphereCollider3DComponent>() && entity.GetComponent<SphereCollider3DComponent>().IsTrigger) ||
                 (entity.HasComponent<CylinderCollider3DComponent>() && entity.GetComponent<CylinderCollider3DComponent>().IsTrigger) ||
                 (entity.HasComponent<MeshCollider3DComponent>() && entity.GetComponent<MeshCollider3DComponent>().IsTrigger));
            if (m_PhysicsDebugTriggersOnly && !trigger2D && !trigger3D)
                continue;

            if (draw2D && m_ShowPhysicsColliders && entity.HasComponent<BoxCollider2DComponent>())
            {
                const auto& collider = entity.GetComponent<BoxCollider2DComponent>();
                if (!m_PhysicsDebugTriggersOnly || collider.IsTrigger)
                {
                    DirectX::XMFLOAT4 colliderColor = collider.IsTrigger ?
                        DirectX::XMFLOAT4{ 1.0f, 0.63f, 0.18f, 0.92f } :
                        DirectX::XMFLOAT4{ 0.35f, 0.85f, 1.0f, 0.92f };

                    // 물리 디버그 뷰는 RuntimeBodyId를 읽지 않는다.
                    // 에디터에서는 Play 전에도 배치 상태를 봐야 하므로 Transform/Collider 원본 데이터가 기준이다.
                    DrawColliderBoxOutline(entityWorld, collider, colliderColor);
                }

            }

            if (draw2D && m_ShowPhysicsBodyCenters && entity.HasComponent<Rigidbody2DComponent>())
            {
                const auto& rb = entity.GetComponent<Rigidbody2DComponent>();
                bodyCenterMarkers.push_back({
                    TransformPoint({ 0.0f, 0.0f, 0.03f }, entityWorld),
                    GetRigidbodyDebugColor(rb.Type),
                    false
                });
            }

            if (draw3D)
            {
                const DirectX::XMFLOAT3 cameraPosition = camera.GetPosition();
                if (m_ShowPhysicsColliders && entity.HasComponent<BoxCollider3DComponent>())
                {
                    const auto& collider = entity.GetComponent<BoxCollider3DComponent>();
                    if (!m_PhysicsDebugTriggersOnly || collider.IsTrigger)
                    {
                        DirectX::XMFLOAT4 color = collider.IsTrigger ? DirectX::XMFLOAT4{ 1.0f, 0.62f, 0.24f, 0.92f } : DirectX::XMFLOAT4{ 0.35f, 0.85f, 1.0f, 0.92f };
                        DrawBoxCollider3DOutline(entityWorld, collider, cameraPosition, color);
                    }
                }

                if (m_ShowPhysicsColliders && entity.HasComponent<SphereCollider3DComponent>())
                {
                    const auto& collider = entity.GetComponent<SphereCollider3DComponent>();
                    if (!m_PhysicsDebugTriggersOnly || collider.IsTrigger)
                    {
                        DirectX::XMFLOAT4 color = collider.IsTrigger ? DirectX::XMFLOAT4{ 1.0f, 0.62f, 0.24f, 0.92f } : DirectX::XMFLOAT4{ 0.35f, 0.85f, 1.0f, 0.92f };
                        DrawSphereCollider3DOutline(entityWorld, collider, cameraPosition, color);
                    }
                }

                if (m_ShowPhysicsColliders && entity.HasComponent<CylinderCollider3DComponent>())
                {
                    const auto& collider = entity.GetComponent<CylinderCollider3DComponent>();
                    if (!m_PhysicsDebugTriggersOnly || collider.IsTrigger)
                    {
                        DirectX::XMFLOAT4 color = collider.IsTrigger ? DirectX::XMFLOAT4{ 1.0f, 0.62f, 0.24f, 0.92f } : DirectX::XMFLOAT4{ 0.35f, 0.85f, 1.0f, 0.92f };
                        DrawCylinderCollider3DOutline(entityWorld, collider, cameraPosition, color);
                    }
                }

                if (entity.HasComponent<MeshCollider3DComponent>())
                {
                    const auto& collider = entity.GetComponent<MeshCollider3DComponent>();
                    if (!m_PhysicsDebugTriggersOnly || collider.IsTrigger)
                    {
                        DirectX::XMFLOAT4 color = collider.IsTrigger ? DirectX::XMFLOAT4{ 1.0f, 0.62f, 0.24f, 0.92f } : DirectX::XMFLOAT4{ 0.7f, 0.55f, 1.0f, 0.92f };
                        DirectX::XMMATRIX colliderWorld =
                            DirectX::XMMatrixScaling(collider.Size.x, collider.Size.y, collider.Size.z) *
                            DirectX::XMMatrixTranslation(collider.Offset.x, collider.Offset.y, collider.Offset.z) *
                            entityWorld;
                        if (m_ShowPhysicsColliders)
                            DrawWireBox3D(colliderWorld, cameraPosition, color);
                        if (m_ShowPhysicsMeshWire && entity.HasComponent<MeshComponent>())
                        {
                            const auto& meshComponent = entity.GetComponent<MeshComponent>();
                            std::shared_ptr<Mesh> mesh = meshComponent.MeshData ? meshComponent.MeshData : CreateDefaultMeshForType(meshComponent.Type);
                            DirectX::XMMATRIX meshWorld =
                                DirectX::XMMatrixTranslation(collider.Offset.x, collider.Offset.y, collider.Offset.z) *
                                entityWorld;
                            DrawMeshColliderWire3D(mesh, meshWorld, cameraPosition, color);
                        }
                    }
                }

                if (m_ShowPhysicsBodyCenters && entity.HasComponent<Rigidbody3DComponent>())
                {
                    const auto& rb = entity.GetComponent<Rigidbody3DComponent>();
                    bodyCenterMarkers.push_back({
                        TransformPoint({ 0.0f, 0.0f, 0.0f }, entityWorld),
                        GetRigidbodyDebugColor(rb.Type),
                        true
                    });
                }
            }
        }

        const DirectX::XMFLOAT3 cameraPosition = camera.GetPosition();
        for (const PhysicsBodyCenterMarker& marker : bodyCenterMarkers)
        {
            const float distance = Length3({
                marker.Position.x - cameraPosition.x,
                marker.Position.y - cameraPosition.y,
                marker.Position.z - cameraPosition.z
            });
            const float markerSize = std::clamp(distance * 0.018f, 0.18f, 0.48f);
            const float halfSize = markerSize * 0.5f;

            if (marker.Is3D)
            {
                DirectX::XMMATRIX markerWorld =
                    DirectX::XMMatrixScaling(markerSize, markerSize, markerSize) *
                    DirectX::XMMatrixTranslation(marker.Position.x, marker.Position.y, marker.Position.z);
                DrawWireBox3D(markerWorld, cameraPosition, marker.Color);
            }
            else
            {
                DirectX::XMMATRIX markerTransform =
                    DirectX::XMMatrixScaling(markerSize, markerSize, 1.0f) *
                    DirectX::XMMatrixTranslation(marker.Position.x, marker.Position.y, marker.Position.z);
                Renderer2D::DrawQuad(markerTransform, marker.Color, -1);
            }

            DrawWorldDebugLine3D(
                { marker.Position.x - halfSize, marker.Position.y, marker.Position.z },
                { marker.Position.x + halfSize, marker.Position.y, marker.Position.z },
                cameraPosition, 0.035f, marker.Color);
            DrawWorldDebugLine3D(
                { marker.Position.x, marker.Position.y - halfSize, marker.Position.z },
                { marker.Position.x, marker.Position.y + halfSize, marker.Position.z },
                cameraPosition, 0.035f, marker.Color);
        }

        Renderer2D::EndScene();
        RenderCommand::SetDepthTest(false);
    }

    void EditorLayer::RenderRootMotionDebugView(const PerspectiveCamera& camera, const std::vector<Entity>& selectedEntities)
    {
        if (!m_ActiveScene || !m_ShowRootMotionDebug)
            return;

        std::vector<Entity> targets;
        std::unordered_set<entt::entity> uniqueTargets;
        if (m_RootMotionDebugAllAnimators)
        {
            auto view = m_ActiveScene->GetRegistry().view<AnimatorComponent>();
            for (auto entityID : view)
            {
                Entity entity{ entityID, m_ActiveScene };
                if (m_ActiveScene->IsEntityActiveInHierarchy(entity))
                    targets.push_back(entity);
            }
        }
        else
        {
            for (Entity selected : selectedEntities)
            {
                Entity current = selected;
                while (current && current.GetScene() == m_ActiveScene)
                {
                    if (current.HasComponent<AnimatorComponent>())
                    {
                        entt::entity handle = (entt::entity)current;
                        if (uniqueTargets.insert(handle).second)
                            targets.push_back(current);
                        break;
                    }

                    if (!current.HasComponent<RelationshipComponent>() ||
                        current.GetComponent<RelationshipComponent>().Parent == entt::null)
                    {
                        break;
                    }
                    current = { current.GetComponent<RelationshipComponent>().Parent, m_ActiveScene };
                }
            }

            if (targets.empty())
            {
                // Scope: Selected인데 Animator가 선택되지 않았다고 디버그 화면을 완전히 비우면
                // 사용자는 옵션이 고장 났다고 판단하기 쉽다. 선택 대상이 없을 때만 활성 Animator
                // 전체를 안전한 폴백으로 사용하고, 하나라도 선택되면 선택 범위를 그대로 존중한다.
                auto view = m_ActiveScene->GetRegistry().view<AnimatorComponent>();
                for (auto entityID : view)
                {
                    Entity entity{ entityID, m_ActiveScene };
                    if (m_ActiveScene->IsEntityActiveInHierarchy(entity))
                        targets.push_back(entity);
                }
            }
        }

        if (targets.empty())
            return;

        const DirectX::XMFLOAT3 cameraPosition = camera.GetPosition();
        Renderer2D::BeginScene(camera);

        for (Entity entity : targets)
        {
            if (!entity || !entity.HasComponent<TransformComponent>() || !entity.HasComponent<AnimatorComponent>() ||
                !m_ActiveScene->IsEntityActiveInHierarchy(entity))
            {
                continue;
            }

            const auto& animator = entity.GetComponent<AnimatorComponent>();
            if (!animator.ApplyRootMotion && animator.RuntimeRootMotionPath.empty())
                continue;

            const DirectX::XMFLOAT4 pathXZColor = { 0.26f, 0.74f, 1.0f, 0.96f };
            const DirectX::XMFLOAT4 pathYColor = { 1.0f, 0.78f, 0.22f, 0.96f };
            const DirectX::XMFLOAT4 deltaColor = { 0.24f, 1.0f, 0.48f, 0.96f };
            const DirectX::XMFLOAT4 rootColor = animator.RuntimeRootMotionBaked
                ? DirectX::XMFLOAT4{ 0.62f, 0.64f, 0.68f, 0.90f }
                : DirectX::XMFLOAT4{ 1.0f, 0.82f, 0.18f, 0.96f };
            const DirectX::XMFLOAT4 rotationColor = animator.RuntimeRootMotionLockRotation
                ? DirectX::XMFLOAT4{ 0.50f, 0.52f, 0.55f, 0.88f }
                : DirectX::XMFLOAT4{ 1.0f, 0.42f, 0.22f, 0.96f };
            const DirectX::XMFLOAT4 warningColor = { 1.0f, 0.18f, 0.12f, 0.98f };

            if (m_ShowRootMotionPath)
            {
                // 표시 옵션은 계산 데이터와 분리한다.
                // 궤적을 끄더라도 기록은 계속 남겨야 다시 켰을 때 흐름을 바로 확인할 수 있다.
                for (size_t i = 1; i < animator.RuntimeRootMotionPath.size(); ++i)
                {
                    const DirectX::XMFLOAT3 previous = animator.RuntimeRootMotionPath[i - 1];
                    const DirectX::XMFLOAT3 current = animator.RuntimeRootMotionPath[i];
                    const DirectX::XMFLOAT3 xzStep = { current.x, previous.y, current.z };

                    // XZ 이동과 Y 이동을 같은 색으로 그리면 점프/낙하와 평면 이동을 구분하기 어렵다.
                    // 먼저 바닥 방향 이동을 그리고, 높이 변화가 있으면 세로 성분을 따로 그린다.
                    DrawWorldDebugLine3D(previous, xzStep, cameraPosition, 0.025f, pathXZColor);
                    if (std::fabs(current.y - previous.y) > 0.001f)
                        DrawWorldDebugLine3D(xzStep, current, cameraPosition, 0.025f, pathYColor);
                }
            }

            DirectX::XMFLOAT3 rootPosition = animator.RuntimeRootMotionRootWorld;
            if (animator.RuntimeRootMotionPath.empty())
                rootPosition = entity.GetComponent<TransformComponent>().Translation;
            if (m_ShowRootMotionRoot)
            {
                DirectX::XMMATRIX rootMarker =
                    DirectX::XMMatrixScaling(0.18f, 0.18f, 0.18f) *
                    DirectX::XMMatrixTranslation(rootPosition.x, rootPosition.y, rootPosition.z);
                DrawWireBox3D(rootMarker, cameraPosition, rootColor);

                if (animator.RuntimeRootMotionBaked)
                {
                    // Bake가 켜진 루트는 "클립 안에 구워져서 오브젝트가 안 움직이는" 상태다.
                    // 작은 십자 표시를 같이 그려 움직임이 빠진 이유를 Scene View에서 바로 구분한다.
                    DrawWorldDebugLine3D(
                        { rootPosition.x - 0.18f, rootPosition.y, rootPosition.z },
                        { rootPosition.x + 0.18f, rootPosition.y, rootPosition.z },
                        cameraPosition, 0.022f, rootColor);
                    DrawWorldDebugLine3D(
                        { rootPosition.x, rootPosition.y, rootPosition.z - 0.18f },
                        { rootPosition.x, rootPosition.y, rootPosition.z + 0.18f },
                        cameraPosition, 0.022f, rootColor);
                }
            }

            if (m_ShowRootMotionDelta)
            {
                DirectX::XMFLOAT3 previousRoot = {
                    rootPosition.x - animator.RuntimeRootMotionDelta.x,
                    rootPosition.y - animator.RuntimeRootMotionDelta.y,
                    rootPosition.z - animator.RuntimeRootMotionDelta.z
                };
                DrawRootMotionArrow3D(previousRoot, rootPosition, cameraPosition, deltaColor);
            }

            if (m_ShowRootMotionRotation)
            {
                const auto& transform = entity.GetComponent<TransformComponent>();
                DirectX::XMVECTOR rotation = DirectX::XMLoadFloat4(&transform.QuaternionRotation);
                DirectX::XMVECTOR forward = DirectX::XMVector3Rotate(DirectX::XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f), rotation);
                DirectX::XMFLOAT3 forwardOffset;
                DirectX::XMStoreFloat3(&forwardOffset, DirectX::XMVectorScale(DirectX::XMVector3Normalize(forward), 0.65f));
                DirectX::XMFLOAT3 rotationEnd = {
                    rootPosition.x + forwardOffset.x,
                    rootPosition.y + forwardOffset.y,
                    rootPosition.z + forwardOffset.z
                };
                DrawWorldDebugLine3D(rootPosition, rotationEnd, cameraPosition, 0.035f, rotationColor);

                if (animator.RuntimeRootMotionLockRotation)
                {
                    // 회전 Lock이 켜져 있으면 방향선은 남기되, 작은 X표로 "계산은 됐지만 적용하지 않음"을 보인다.
                    // 수치만 숨기면 사용자는 회전 Root Motion이 고장난 것처럼 느낄 수 있다.
                    DrawWorldDebugLine3D(
                        { rootPosition.x - 0.12f, rootPosition.y + 0.12f, rootPosition.z },
                        { rootPosition.x + 0.12f, rootPosition.y - 0.12f, rootPosition.z },
                        cameraPosition, 0.025f, warningColor);
                    DrawWorldDebugLine3D(
                        { rootPosition.x - 0.12f, rootPosition.y - 0.12f, rootPosition.z },
                        { rootPosition.x + 0.12f, rootPosition.y + 0.12f, rootPosition.z },
                        cameraPosition, 0.025f, warningColor);
                }
            }

            if (animator.RuntimeRootMotionRootMissing || animator.RuntimeRootMotionWrappedLoop || Length3(animator.RuntimeRootMotionDelta) > 2.0f)
            {
                const float markerSize = animator.RuntimeRootMotionRootMissing ? 0.34f : 0.24f;
                DirectX::XMMATRIX warningMarker =
                    DirectX::XMMatrixScaling(markerSize, markerSize, markerSize) *
                    DirectX::XMMatrixTranslation(rootPosition.x, rootPosition.y + 0.35f, rootPosition.z);
                DrawWireBox3D(warningMarker, cameraPosition, warningColor);
            }
        }

        Renderer2D::EndScene();
    }

    void EditorLayer::ConfigureUndoManager()
    {
        EditorUndoManager::Callbacks callbacks;
        callbacks.GetActiveScene = [this]() { return m_ActiveScene; };
        callbacks.ReplaceActiveScene = [this](Scene* scene)
        {
            delete m_ActiveScene;
            m_ActiveScene = nullptr;
            SetActiveScene(scene);
        };
        callbacks.GetSelectedEntity = [this]()
        {
            return m_HierarchyPanel ? m_HierarchyPanel->GetSelectedEntity() : Entity{};
        };
        callbacks.SetSelectedEntity = [this](Entity entity)
        {
            RefreshEditorSelection(entity);
        };
        callbacks.IsLeftMouseDown = []()
        {
            return CCEngine::Application::Get()->GetWindow().IsMouseButtonPressed(0);
        };
        callbacks.IsGizmoDragging = [this]()
        {
            return m_GizmoSystem.IsDragging();
        };
        callbacks.OnHistoryChanged = [this]()
        {
            MarkHistoryPanelDirty();
        };

        // UndoManager는 스택과 명령만 관리하고, 씬/선택/UI 접근은 이 콜백을 통해 처리한다.
        m_UndoManager.SetCallbacks(std::move(callbacks));
    }

    // =========================================================================
    // 파일 세이브/로드 및 단축키 로직
    // =========================================================================
    bool EditorLayer::CommitPendingScriptFields()
    {
        bool valid = UI::ScriptFieldWidget::CommitPendingEdits(m_RootUI);
        for (auto* window : Application::Get()->GetSecondaryWindows())
            if (window && !UI::ScriptFieldWidget::CommitPendingEdits(window->GetRootUI()))
                valid = false;
        if (!valid)
            ConsoleLog::Warning("Action cancelled: correct the invalid script field or press Escape in that field to discard its edit.");
        return valid;
    }

    bool EditorLayer::SaveScene()
    {
        if (IsInPlayMode())
        {
            ConsoleLog::Warning("Stop Play Mode before saving the scene. Runtime scene changes are temporary.");
            return false;
        }

        if (!CommitPendingScriptFields())
            return false;

        if (m_CurrentScenePath.empty())
            return SaveSceneAs();

        CCEngine::SceneSerializer serializer(m_ActiveScene);
        if (!serializer.Serialize(m_CurrentScenePath))
        {
            ConsoleLog::Error("Failed to save scene: " + m_CurrentScenePath);
            return false;
        }

        UpdateSavedSceneSnapshot();
        ConsoleLog::Info("Scene saved: " + m_CurrentScenePath);
        printf("Scene Saved to: %s\n", m_CurrentScenePath.c_str());
        return true;
    }

    bool EditorLayer::SaveSceneAs()
    {
        if (IsInPlayMode())
        {
            ConsoleLog::Warning("Stop Play Mode before saving the scene. Runtime scene changes are temporary.");
            return false;
        }

        if (!CommitPendingScriptFields())
            return false;

        std::filesystem::path initialDirPath = std::filesystem::current_path() / "assets" / "scenes";
        std::string initialDirStr = initialDirPath.string();
        std::string filepath = CCEngine::PlatformUtils::SaveFile("CCEngine Scene (*.ccscene)\0*.ccscene\0", initialDirStr.c_str());
        if (filepath.empty())
            return false;

        CCEngine::SceneSerializer serializer(m_ActiveScene);
        if (!serializer.Serialize(filepath))
        {
            ConsoleLog::Error("Failed to save scene as: " + filepath);
            return false;
        }

        m_CurrentScenePath = filepath;
        UpdateSavedSceneSnapshot();
        ConsoleLog::Info("Scene saved as: " + m_CurrentScenePath);
        printf("Scene Saved As: %s\n", m_CurrentScenePath.c_str());
        return true;
    }

    void EditorLayer::OpenScene()
    {
        if (IsInPlayMode())
        {
            ConsoleLog::Warning("Stop Play Mode before opening another scene.");
            return;
        }

        std::filesystem::path initialDirPath = std::filesystem::current_path() / "assets" / "scenes";
        std::string initialDirStr = initialDirPath.string();
        std::string filepath = CCEngine::PlatformUtils::OpenFile("CCEngine Scene (*.ccscene)\0*.ccscene\0", initialDirStr.c_str());
        if (!filepath.empty()) OpenScene(filepath);
    }

    void EditorLayer::OpenScene(const std::string& filepath)
    {
        if (filepath.empty())
            return;
        if (IsInPlayMode())
        {
            ConsoleLog::Warning("Stop Play Mode before opening another scene.");
            return;
        }

        CCEngine::SceneSerializer serializer(m_ActiveScene);
        if (serializer.Deserialize(filepath)) {
            m_CurrentScenePath = filepath;
            m_UndoManager.ClearTransformHistory();
            m_UndoManager.ClearSceneStructureHistory();
            RefreshEditorSelection(CCEngine::Entity{});
            UpdateSavedSceneSnapshot();
            ConsoleLog::Info("Scene loaded: " + m_CurrentScenePath);
            printf("Scene Loaded from: %s\n", m_CurrentScenePath.c_str());
        }
        else
        {
            ConsoleLog::Error("Failed to load scene: " + filepath);
            printf("Failed to load scene: %s\n", filepath.c_str());
        }
    }

    void EditorLayer::LoadSceneAdditive(const std::string& filepath)
    {
        if (filepath.empty())
            return;
        if (IsInPlayMode())
        {
            ConsoleLog::Warning("Stop Play Mode before loading a scene additively.");
            return;
        }

        CCEngine::SceneSerializer serializer(m_ActiveScene);
        Entity sceneRoot = serializer.DeserializeAppend(filepath);
        if (sceneRoot)
        {
            RefreshEditorSelection(sceneRoot);
            ConsoleLog::Info("Scene added: " + filepath);
            printf("Scene Added from: %s\n", filepath.c_str());
        }
        else
        {
            ConsoleLog::Error("Failed to add scene: " + filepath);
            printf("Failed to add scene: %s\n", filepath.c_str());
        }
    }

    void EditorLayer::SetCurrentSceneAsProjectStartScene()
    {
        if (m_CurrentScenePath.empty())
        {
            ConsoleLog::Warning("Save the scene before setting it as start scene.");
            return;
        }

        std::string pathToStore = m_CurrentScenePath;
        try
        {
            pathToStore = std::filesystem::relative(std::filesystem::path(m_CurrentScenePath), std::filesystem::current_path()).string();
        }
        catch (...)
        {
            pathToStore = m_CurrentScenePath;
        }

        m_ProjectSettings.Data().StartScenePath = pathToStore;
        // 시작 씬도 경로만 저장하면 파일명을 바꾸는 순간 끊어진다.
        // GUID를 같이 저장해 두고, 경로는 사람이 읽기 쉬운 보조값으로 남긴다.
        m_ProjectSettings.Data().StartSceneGuid = AssetDatabase::GetGuidFromPath(m_CurrentScenePath);
        SaveProjectSettings();
    }

    void EditorLayer::OpenProjectStartScene()
    {
        std::string startScene = m_ProjectSettings.Data().StartScenePath;
        if (!m_ProjectSettings.Data().StartSceneGuid.empty())
        {
            std::filesystem::path resolved = AssetDatabase::GetPathFromGuid(m_ProjectSettings.Data().StartSceneGuid);
            if (!resolved.empty())
                startScene = resolved.string();
        }
        if (startScene.empty())
        {
            ConsoleLog::Warning("Project start scene is not set.");
            return;
        }

        OpenScene(startScene);
    }

    bool EditorLayer::SaveProjectSettings()
    {
        m_ProjectSettings.Normalize();
        const bool saved = m_ProjectSettings.Save();
        if (m_ProjectSettingsPanel)
            m_ProjectSettingsPanel->OnOpened();
        if (!saved)
            ConsoleLog::Error("Failed to save project settings. Editor restart was not requested.");
        return saved;
    }

    std::string EditorLayer::CaptureSceneSnapshot() const
    {
        if (!m_ActiveScene || IsInPlayMode())
            return {};

        try
        {
            SceneSerializer serializer(m_ActiveScene);
            return serializer.SerializeToString();
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error(std::string("Failed to inspect unsaved scene changes: ") + error.what());
            return {};
        }
    }

    bool EditorLayer::HasUnsavedSceneChanges() const
    {
        const std::string currentSnapshot = CaptureSceneSnapshot();
        // 직렬화 자체가 실패하면 변경 없음으로 단정하지 않는다. 저장 여부를 묻는 쪽이 데이터 손실보다 안전하다.
        return currentSnapshot.empty() || currentSnapshot != m_SavedSceneSnapshot;
    }

    void EditorLayer::UpdateSavedSceneSnapshot()
    {
        m_SavedSceneSnapshot = CaptureSceneSnapshot();
    }

    void EditorLayer::RestartEditorForGraphicsAPI()
    {
        Application* app = Application::Get();
        if (!app)
            return;
        if (IsInPlayMode())
        {
            ConsoleLog::Warning("Stop Play Mode before changing the editor graphics API.");
            return;
        }

        const std::string currentAPI = RendererAPI::GetAPIName(RendererAPI::GetAPI());
        if (currentAPI == m_ProjectSettings.Data().EditorGraphicsAPI)
        {
            SaveProjectSettings();
            ConsoleLog::Info("The selected graphics API is already active.");
            return;
        }

        if (!CommitPendingScriptFields())
            return;

        if (HasUnsavedSceneChanges())
        {
            const int choice = MessageBoxW(
                static_cast<HWND>(app->GetWindow().GetNativeWindow()),
                L"The current scene has unsaved changes.\n\nSave before restarting the editor?",
                L"Restart CCEngine",
                MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
            if (choice == IDCANCEL || choice == 0)
                return;
            if (choice == IDYES && !SaveScene())
                return;
        }

        if (!SaveProjectSettings())
            return;

        ConsoleLog::Info("Restarting editor with graphics API: " + m_ProjectSettings.Data().EditorGraphicsAPI);
        app->RequestRestart();
    }

    void EditorLayer::ApplyProjectGameResolution()
    {
        m_ProjectSettings.Normalize();
        uint32_t width = m_ProjectSettings.Data().GameWidth;
        uint32_t height = m_ProjectSettings.Data().GameHeight;

        // Game View 패널은 창 크기를 따라가고, 이 값은 패널이 없을 때와 플레이어 빌드의 기본값으로 쓴다.
        m_GameViewportSize = { (float)width, (float)height };
        SaveProjectSettings();
        ConsoleLog::Info("Default game resolution saved: " + std::to_string(width) + " x " + std::to_string(height));
    }

    void EditorLayer::ValidateAssetReferences(bool fullScan)
    {
        // 씬과 프리팹은 파일 경로가 아니라 GUID가 기준이다.
        // GUID로 현재 에셋을 찾을 수 있으면 저장 파일의 낡은 경로만 고치고, 둘 다 못 찾는 경우만 Missing으로 남긴다.
        std::filesystem::path assetsRoot = std::filesystem::current_path() / "assets";
        if (fullScan)
        {
            AssetDatabase::ValidateProjectReferences(assetsRoot, true);
            return;
        }

        // 자동 검증은 에셋 이동/이름변경/외부 변경 뒤에 자주 예약된다.
        // 매번 전체 프로젝트를 훑으면 입력 중에도 멈칫하므로, 이미 스캔된 씬/프리팹 목록만 빠르게 검사한다.
        AssetDatabase::ValidateKnownProjectReferences(assetsRoot, true, false);
    }

    void EditorLayer::QueueAssetReferenceValidation()
    {
        m_PendingAssetReferenceValidation = true;
        m_AssetReferenceValidationRequestedAt = std::chrono::steady_clock::now();
    }

    bool EditorLayer::RunEditorQualityAssurance(bool closeWhenFinished)
    {
        m_EditorQACompleted = true;

        if (m_RootUI)
        {
            auto& window = Application::Get()->GetWindow();
            m_RootUI->UpdateLayout({ 0.0f, 0.0f }, { (float)window.GetWidth(), (float)window.GetHeight() });
        }

        EditorQATestRunner runner;

        runner.AddTest("Editor.Scene.Exists", [this]()
            {
                EditorQATestResult result;
                result.Name = "Editor.Scene.Exists";
                result.Passed = m_ActiveScene != nullptr;
                result.Message = result.Passed ? "Active scene is ready." : "Active scene is null.";
                return result;
            });

        runner.AddTest("ColliderGizmo.Editing", []()
            {
                EditorQATestResult result;
                result.Name = "ColliderGizmo.Editing";
                result.Passed = RunColliderGizmoRegressionChecks(result.Message);
                if (result.Passed)
                {
                    std::string undoMessage;
                    result.Passed = RunColliderUndoRegressionCheck(undoMessage);
                    result.Message += " " + undoMessage;
                }
                return result;
            });

        runner.AddTest("Editor.Scene.PrimaryCamera", [this]()
            {
                EditorQATestResult result;
                result.Name = "Editor.Scene.PrimaryCamera";

                if (!m_ActiveScene)
                {
                    result.Passed = false;
                    result.Message = "Active scene is null.";
                    return result;
                }

                bool hasPrimaryCamera = false;
                auto view = m_ActiveScene->GetRegistry().view<CameraComponent>();
                for (auto entity : view)
                {
                    const auto& camera = view.get<CameraComponent>(entity);
                    if (camera.Primary)
                    {
                        hasPrimaryCamera = true;
                        break;
                    }
                }

                result.Passed = hasPrimaryCamera;
                result.Message = hasPrimaryCamera ? "Primary camera found." : "No primary camera found.";
                return result;
            });

        runner.AddTest("PlayMode.SceneCopyIsolation", []()
            {
                EditorQATestResult result;
                result.Name = "PlayMode.SceneCopyIsolation";

                Scene editorScene;
                Entity source = editorScene.CreateEntity("QA Play Object");
                auto& sourceTransform = source.GetComponent<TransformComponent>();
                sourceTransform.Translation = { 1.0f, 2.0f, 3.0f };

                Scene* runtimeScene = Scene::Copy(&editorScene);
                if (!runtimeScene)
                {
                    result.Passed = false;
                    result.Message = "Scene copy returned null.";
                    return result;
                }

                Entity runtimeEntity;
                auto view = runtimeScene->GetRegistry().view<TagComponent, TransformComponent>();
                for (auto entity : view)
                {
                    const auto& tag = view.get<TagComponent>(entity);
                    if (tag.Tag == "QA Play Object")
                    {
                        runtimeEntity = Entity(entity, runtimeScene);
                        break;
                    }
                }

                if (!runtimeEntity)
                {
                    delete runtimeScene;
                    result.Passed = false;
                    result.Message = "Copied scene did not contain the test entity.";
                    return result;
                }

                // Play Mode 검증은 런타임 복사본만 바꿔 본다.
                // 원본 Transform이 그대로면 Stop 때 복사본을 버려도 에디터 씬이 오염되지 않는다는 뜻이다.
                runtimeEntity.GetComponent<TransformComponent>().Translation.x = 99.0f;
                const float originalX = source.GetComponent<TransformComponent>().Translation.x;

                delete runtimeScene;

                result.Passed = std::abs(originalX - 1.0f) < 0.0001f;
                result.Message = result.Passed ? "Runtime scene edits stayed isolated from the editor scene." : "Runtime scene edit changed the editor scene.";
                return result;
            });

        runner.AddTest("Physics3D.RestitutionBounce", []()
            {
                EditorQATestResult result;
                result.Name = "Physics3D.RestitutionBounce";

                PhysicsWorld3D world;

                PhysicsWorld3D::BodyDesc ground;
                ground.EntityID = 1;
                ground.Type = PhysicsWorld3D::BodyType::Static;
                ground.Shape = PhysicsWorld3D::ShapeType::Box;
                ground.Position = { 0.0f, -1.25f, 0.0f };
                ground.Size = { 18.0f, 1.0f, 14.0f };
                world.AddBody(ground);

                PhysicsWorld3D::BodyDesc sphere;
                sphere.EntityID = 2;
                sphere.Type = PhysicsWorld3D::BodyType::Dynamic;
                sphere.Shape = PhysicsWorld3D::ShapeType::Sphere;
                sphere.Position = { 0.0f, 4.0f, 0.0f };
                sphere.Size = { 0.5f, 0.5f, 0.5f };
                sphere.Restitution = 0.85f;
                sphere.LinearDamping = 0.02f;
                world.AddBody(sphere);

                bool contacted = false;
                bool upwardVelocityAfterContact = false;
                float reboundPeakY = -1000.0f;
                for (int frame = 0; frame < 240; ++frame)
                {
                    world.Step(1.0f / 60.0f);

                    PhysicsWorld3D::BodyState state;
                    if (!world.GetBodyState(sphere.EntityID, state))
                    {
                        result.Passed = false;
                        result.Message = "Dynamic sphere body disappeared during simulation.";
                        return result;
                    }

                    if (!world.GetEvents().empty())
                        contacted = true;

                    if (contacted)
                    {
                        upwardVelocityAfterContact |= state.LinearVelocity.y > 1.0f;
                        reboundPeakY = (std::max)(reboundPeakY, state.Position.y);
                    }
                }

                // 최종 정지 위치만 보면 중간의 반등을 놓칠 수 있으므로 속도 반전과 최고점을 함께 검사한다.
                result.Passed = contacted && upwardVelocityAfterContact && reboundPeakY > 1.0f;
                std::ostringstream message;
                message << std::fixed << std::setprecision(3)
                    << "contact=" << (contacted ? "yes" : "no")
                    << ", upward velocity=" << (upwardVelocityAfterContact ? "yes" : "no")
                    << ", rebound peak Y=" << reboundPeakY;
                result.Message = message.str();
                return result;
            });

        runner.AddTest("Physics3D.QASceneRestitutionBounce", []()
            {
                EditorQATestResult result;
                result.Name = "Physics3D.QASceneRestitutionBounce";

                Scene editorScene;
                SceneSerializer serializer(&editorScene);
                if (!serializer.Deserialize("assets/scenes/Physics3D_QA.ccscene"))
                {
                    result.Passed = false;
                    result.Message = "Could not load Physics3D_QA.ccscene.";
                    return result;
                }

                Scene* runtimeScene = Scene::Copy(&editorScene);
                if (!runtimeScene)
                {
                    result.Passed = false;
                    result.Message = "Could not create the Play Mode scene copy.";
                    return result;
                }

                Entity sphere;
                auto tagged = runtimeScene->GetRegistry().view<TagComponent>();
                for (auto entityID : tagged)
                {
                    if (tagged.get<TagComponent>(entityID).Tag == "QA_Bounce_Sphere_Restitution085")
                    {
                        sphere = Entity{ entityID, runtimeScene };
                        break;
                    }
                }

                if (!sphere || !sphere.HasComponent<Rigidbody3DComponent>())
                {
                    delete runtimeScene;
                    result.Passed = false;
                    result.Message = "QA bounce sphere or Rigidbody3D component was not found.";
                    return result;
                }

                runtimeScene->OnRuntimeStart();
                bool descended = false;
                bool rebounded = false;
                float reboundPeakY = -1000.0f;
                for (int frame = 0; frame < 240; ++frame)
                {
                    runtimeScene->OnUpdate(1.0f / 60.0f);
                    const auto& body = sphere.GetComponent<Rigidbody3DComponent>();
                    const float y = sphere.GetComponent<TransformComponent>().Translation.y;
                    descended |= body.LinearVelocity.y < -1.0f;
                    if (descended && body.LinearVelocity.y > 1.0f)
                        rebounded = true;
                    if (rebounded)
                        reboundPeakY = (std::max)(reboundPeakY, y);
                }

                const float restitution = sphere.GetComponent<Rigidbody3DComponent>().Restitution;
                runtimeScene->OnRuntimeStop();
                delete runtimeScene;

                result.Passed = restitution > 0.84f && rebounded && reboundPeakY > 1.0f;
                std::ostringstream message;
                message << std::fixed << std::setprecision(3)
                    << "restitution=" << restitution
                    << ", upward velocity=" << (rebounded ? "yes" : "no")
                    << ", rebound peak Y=" << reboundPeakY;
                result.Message = message.str();
                return result;
            });

        runner.AddTest("RuntimeLifecycle.ScriptOrderAndState", []()
            {
                EditorQATestResult result;
                result.Name = "RuntimeLifecycle.ScriptOrderAndState";

                Scene scene;
                Entity entity = scene.CreateEntity("QA Runtime Script");
                auto& transform = entity.GetComponent<TransformComponent>();
                transform.Translation = { 0.0f, 0.0f, 0.0f };

                auto& script = entity.AddComponent<ScriptComponent>();
                script.ClassName = "Game.MoveUp";
                script.Enabled = true;
                script.FieldOverrides["Speed"] = "1.0";

                scene.OnRuntimeStart();

                if (!script.RuntimeInstanceCreated || !script.RuntimeAwakeCalled || !script.RuntimeEnabledCalled || !script.RuntimeStartCalled)
                {
                    scene.OnRuntimeStop();
                    result.Passed = false;
                    result.Message = "Script did not pass Awake -> OnEnable -> Start setup. Make sure C# scripts are built.";
                    return result;
                }

                scene.OnUpdate(1.0f / 60.0f);
                const float afterUpdateY = transform.Translation.y;

                scene.SetSceneState(SceneState::Pause);
                scene.OnUpdate(1.0f);
                const float afterPauseY = transform.Translation.y;

                scene.SetSceneState(SceneState::Play);
                script.Enabled = false;
                scene.OnUpdate(1.0f);
                const float afterDisabledY = transform.Translation.y;
                const bool disabledStateSent = !script.RuntimeEnabledCalled;

                script.Enabled = true;
                scene.OnUpdate(1.0f / 60.0f);
                const float afterReenabledY = transform.Translation.y;
                const bool reenabledStateSent = script.RuntimeEnabledCalled;

                scene.OnRuntimeStop();
                const bool runtimeFlagsCleared =
                    !script.RuntimeInstanceCreated &&
                    !script.RuntimeAwakeCalled &&
                    !script.RuntimeEnabledCalled &&
                    !script.RuntimeStartCalled;

                const bool updateMoved = afterUpdateY > 0.0f;
                const bool pauseHeld = std::abs(afterPauseY - afterUpdateY) < 0.0001f;
                const bool disabledHeld = std::abs(afterDisabledY - afterPauseY) < 0.0001f;
                const bool reenabledMoved = afterReenabledY > afterDisabledY;

                result.Passed = updateMoved && pauseHeld && disabledHeld && disabledStateSent && reenabledMoved && reenabledStateSent && runtimeFlagsCleared;
                result.Message = result.Passed
                    ? "Script lifecycle setup, pause, disable/enable, update, and stop cleanup passed."
                    : "Script lifecycle state or movement did not match the expected Play/Pause/Enabled behavior.";
                return result;
            });

        runner.AddTest("RuntimeLifecycle.GameObjectActiveHierarchy", []()
            {
                EditorQATestResult result;
                result.Name = "RuntimeLifecycle.GameObjectActiveHierarchy";

                Scene scene;
                Entity parent = scene.CreateEntity("QA Active Parent");
                Entity child = scene.CreateEntity("QA Active Child");

                auto& parentRel = parent.AddComponent<RelationshipComponent>();
                auto& childRel = child.AddComponent<RelationshipComponent>();
                parentRel.Children.push_back((entt::entity)child);
                childRel.Parent = (entt::entity)parent;

                auto& transform = child.GetComponent<TransformComponent>();
                transform.Translation = { 0.0f, 0.0f, 0.0f };

                auto& script = child.AddComponent<ScriptComponent>();
                script.ClassName = "Game.MoveUp";
                script.Enabled = true;
                script.FieldOverrides["Speed"] = "10.0";

                scene.SetEntityActiveSelf(parent, false);
                const bool childInactiveByParent = !scene.IsEntityActiveInHierarchy(child);

                scene.OnRuntimeStart();
                scene.OnUpdate(1.0f / 60.0f);
                const bool scriptNotCreatedWhileInactive = !script.RuntimeInstanceCreated;
                const bool noMoveWhileInactive = std::abs(transform.Translation.y) < 0.0001f;

                scene.SetEntityActiveSelf(parent, true);
                scene.OnUpdate(1.0f / 60.0f);
                const bool scriptCreatedAfterEnable = script.RuntimeInstanceCreated && script.RuntimeAwakeCalled && script.RuntimeEnabledCalled && script.RuntimeStartCalled;
                const bool movedAfterEnable = transform.Translation.y > 0.0f;

                const float yAfterEnable = transform.Translation.y;
                scene.SetEntityActiveSelf(child, false);
                scene.OnUpdate(1.0f / 60.0f);
                const bool disabledStoppedUpdate = std::abs(transform.Translation.y - yAfterEnable) < 0.0001f && !script.RuntimeEnabledCalled;

                scene.OnRuntimeStop();

                result.Passed = childInactiveByParent && scriptNotCreatedWhileInactive && noMoveWhileInactive && scriptCreatedAfterEnable && movedAfterEnable && disabledStoppedUpdate;
                result.Message = result.Passed
                    ? "ActiveSelf and parent ActiveInHierarchy gate script creation, enable, start, and update correctly."
                    : "Active hierarchy did not gate script lifecycle or movement as expected.";
                return result;
            });

        runner.AddTest("RuntimeLifecycle.ScriptAddRemoveDestroyQueue", []()
            {
                EditorQATestResult result;
                result.Name = "RuntimeLifecycle.ScriptAddRemoveDestroyQueue";

                Scene scene;
                Entity scriptEntity = scene.CreateEntity("QA Runtime Add Remove");
                auto& scriptTransform = scriptEntity.GetComponent<TransformComponent>();
                scriptTransform.Translation = { 0.0f, 0.0f, 0.0f };

                scene.OnRuntimeStart();

                auto& script = scene.AddScriptComponent(scriptEntity, "Game.MoveUp", true);
                script.FieldOverrides["Speed"] = "10.0";

                const bool awakeAndEnableNow =
                    script.RuntimeInstanceCreated &&
                    script.RuntimeAwakeCalled &&
                    script.RuntimeEnabledCalled &&
                    !script.RuntimeStartCalled;

                scene.OnUpdate(1.0f / 60.0f);
                const bool startAndUpdateRan = script.RuntimeStartCalled && scriptTransform.Translation.y > 0.0f;

                const float yAfterRemove = scriptTransform.Translation.y;
                scene.RemoveScriptComponent(scriptEntity);
                const bool removedComponent = !scriptEntity.HasComponent<ScriptComponent>();

                scene.OnUpdate(1.0f / 60.0f);
                const bool removedScriptStopped = std::abs(scriptTransform.Translation.y - yAfterRemove) < 0.0001f;

                Entity destroyEntity = scene.CreateEntity("QA Runtime Destroy Queue");
                scene.AddScriptComponent(destroyEntity, "Game.MoveUp", true);
                scene.OnUpdate(1.0f / 60.0f);

                const entt::entity destroyHandle = (entt::entity)destroyEntity;
                scene.DestroyEntity(destroyEntity);
                const bool queuedUntilFrameEnd = scene.GetRegistry().valid(destroyHandle);

                // Destroy는 프레임 중간에 바로 registry를 지우지 않는다.
                // 다음 Update 끝에서 큐를 비워야 view 반복 중 삭제로 인한 크래시를 피할 수 있다.
                scene.OnUpdate(1.0f / 60.0f);
                const bool destroyedAfterFlush = !scene.GetRegistry().valid(destroyHandle);

                scene.OnRuntimeStop();

                result.Passed = awakeAndEnableNow && startAndUpdateRan && removedComponent && removedScriptStopped && queuedUntilFrameEnd && destroyedAfterFlush;
                result.Message = result.Passed
                    ? "Runtime script add/remove and queued destroy behaved safely in Play Mode."
                    : "Runtime script add/remove or destroy queue did not match the expected lifecycle behavior.";
                return result;
            });

        runner.AddTest("RuntimeLifecycle.PhysicsCollisionTriggerQueue", []()
            {
                EditorQATestResult result;
                result.Name = "RuntimeLifecycle.PhysicsCollisionTriggerQueue";

                auto addPhysicsBody = [](Entity entity, Rigidbody2DComponent::BodyType type, bool isTrigger)
                    {
                        auto& rb = entity.AddComponent<Rigidbody2DComponent>();
                        rb.Type = type;

                        auto& collider = entity.AddComponent<BoxCollider2DComponent>();
                        collider.Size = { 1.0f, 1.0f };
                        collider.IsTrigger = isTrigger;
                    };

                Scene scene;

                Entity collisionProbe = scene.CreateEntity("QA Collision Probe");
                collisionProbe.GetComponent<TransformComponent>().Translation = { 0.0f, 0.0f, 0.0f };
                addPhysicsBody(collisionProbe, Rigidbody2DComponent::BodyType::Dynamic, false);
                auto& collisionScript = collisionProbe.AddComponent<ScriptComponent>();
                collisionScript.ClassName = "Game.PhysicsEventProbe";

                Entity collisionWall = scene.CreateEntity("QA Collision Wall");
                collisionWall.GetComponent<TransformComponent>().Translation = { 0.0f, 0.0f, 0.0f };
                addPhysicsBody(collisionWall, Rigidbody2DComponent::BodyType::Static, false);

                Entity triggerProbe = scene.CreateEntity("QA Trigger Probe");
                triggerProbe.GetComponent<TransformComponent>().Translation = { 3.0f, 0.0f, 0.0f };
                addPhysicsBody(triggerProbe, Rigidbody2DComponent::BodyType::Dynamic, false);
                auto& triggerScript = triggerProbe.AddComponent<ScriptComponent>();
                triggerScript.ClassName = "Game.PhysicsEventProbe";

                Entity triggerZone = scene.CreateEntity("QA Trigger Zone");
                triggerZone.GetComponent<TransformComponent>().Translation = { 3.0f, 0.0f, 0.0f };
                addPhysicsBody(triggerZone, Rigidbody2DComponent::BodyType::Static, true);

                scene.OnRuntimeStart();

                scene.OnUpdate(1.0f / 60.0f);
                const auto collisionAfterEnter = collisionProbe.GetComponent<TransformComponent>().Translation;
                const auto triggerAfterEnter = triggerProbe.GetComponent<TransformComponent>().Translation;
                const bool collisionEnter = collisionAfterEnter.x > 9.0f;
                const bool triggerEnter = triggerAfterEnter.x > 39.0f;

                scene.OnUpdate(1.0f / 60.0f);
                const auto collisionAfterStay = collisionProbe.GetComponent<TransformComponent>().Translation;
                const auto triggerAfterStay = triggerProbe.GetComponent<TransformComponent>().Translation;
                const bool collisionStay = collisionAfterStay.y > 19.0f;
                const bool triggerStay = triggerAfterStay.y > 49.0f;

                scene.OnRuntimeStop();

                result.Passed = collisionEnter && collisionStay && triggerEnter && triggerStay;
                result.Message = result.Passed
                    ? "Collision and trigger events were queued after physics and dispatched to C# scripts."
                    : "Collision or trigger queued event dispatch did not reach the C# probe script.";
                return result;
            });

        runner.AddTest("Editor.UI.Root", [this]()
            {
                EditorQATestResult result;
                result.Name = "Editor.UI.Root";
                const bool defaultWindowsReady = m_RootUI != nullptr && m_ViewportWindow != nullptr && m_GameWindow != nullptr;
                const bool compactToolbarReady = m_ToolbarPanel != nullptr &&
                    m_BtnToolOptions != nullptr && m_ToolOptionsDropdownPanel != nullptr &&
                    m_BtnSceneViewOptions != nullptr && m_SceneViewDropdownPanel != nullptr;
                const bool sceneGridReady = m_BtnSceneGrid != nullptr && m_SceneGridMode == SceneGridMode::RGB;
                const bool physicsDebugOptionsReady = m_BtnPhysicsDebug != nullptr && m_PhysicsDebugDropdownPanel != nullptr &&
                    m_BtnPhysicsDebugEnabled != nullptr && m_BtnPhysicsDebugDimension != nullptr &&
                    m_BtnPhysicsDebugScope != nullptr && m_BtnPhysicsColliderMode != nullptr &&
                    m_BtnPhysicsMeshWireMode != nullptr && m_BtnPhysicsBodyCenters != nullptr &&
                    m_BtnPhysicsTriggerMode != nullptr && m_BtnPhysicsLegendColliders != nullptr &&
                    m_BtnPhysicsLegendBodies != nullptr;
                result.Passed = defaultWindowsReady && compactToolbarReady && sceneGridReady && physicsDebugOptionsReady;
                result.Message = result.Passed
                    ? "Root UI, compact toolbar dropdowns, scene grid, and physics debug options are ready."
                    : "Default editor windows, toolbar dropdowns, scene grid, or physics debug options are incomplete.";
                return result;
            });

        runner.AddTest("BuildSettings.MinimumWindowSize", [this]()
            {
                EditorQATestResult result;
                result.Name = "BuildSettings.MinimumWindowSize";
                OpenBuildSettingsWindow();
                Window* owner = m_BuildSettingsPanel ? m_BuildSettingsPanel->GetOwnerWindow() : nullptr;
                if (!owner || !owner->GetNativeWindow())
                {
                    result.Passed = false;
                    result.Message = "Build Settings did not create an owned native window.";
                    return result;
                }

                MINMAXINFO limits{};
                SendMessageW(static_cast<HWND>(owner->GetNativeWindow()), WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&limits));
                result.Passed = limits.ptMinTrackSize.x >= 760 && limits.ptMinTrackSize.y >= 760;
                result.Message = result.Passed
                    ? "Build Settings enforces a 760x760 minimum native window size."
                    : "Build Settings native minimum size is smaller than 760x760.";
                owner->SetShouldClose(true);
                return result;
            });

        runner.AddTest("BuildSettings.AlwaysInclude", [this]()
            {
                EditorQATestResult result;
                result.Name = "BuildSettings.AlwaysInclude";
                result.Passed = m_BuildSettingsPanel && m_BuildSettingsPanel->RunAlwaysIncludeRegressionCheck(result.Message);
                if (!m_BuildSettingsPanel)
                    result.Message = "Build Settings panel is missing.";
                return result;
            });

        runner.AddTest("BuildSettings.CancelDuringSmokeTest", []()
            {
                EditorQATestResult result;
                result.Name = "BuildSettings.CancelDuringSmokeTest";
                result.Passed = RunBuildCancellationRegressionCheck(result.Message);
                return result;
            });

        runner.AddTest("Editor.Selection.MultiSelectionModel", [this]()
            {
                EditorQATestResult result;
                result.Name = "Editor.Selection.MultiSelectionModel";
                if (!m_ActiveScene || !m_HierarchyPanel)
                {
                    result.Passed = false;
                    result.Message = "Active scene or hierarchy panel is missing.";
                    return result;
                }

                std::vector<Entity> candidates;
                auto view = m_ActiveScene->GetRegistry().view<TransformComponent>();
                for (auto handle : view)
                {
                    candidates.emplace_back(handle, m_ActiveScene);
                    if (candidates.size() >= 2)
                        break;
                }

                if (candidates.size() < 2)
                {
                    result.Passed = false;
                    result.Message = "Need at least two transform entities for multi-selection QA.";
                    return result;
                }

                std::vector<Entity> previousSelection = m_HierarchyPanel->GetSelectedEntities();
                Entity previousActive = m_HierarchyPanel->GetSelectedEntity();

                // 다중 선택은 '선택 묶음'과 '마지막 활성 선택'을 따로 검증한다.
                // 인스펙터는 활성 선택을 보고, 하이어라키/기즈모는 선택 묶음을 본다.
                m_HierarchyPanel->SetSelectedEntities(candidates, candidates[1]);
                bool selectedBoth = m_HierarchyPanel->IsSelected(candidates[0]) && m_HierarchyPanel->IsSelected(candidates[1]);
                bool activeIsSecond = m_HierarchyPanel->GetSelectedEntity() == candidates[1];
                bool countIsTwo = m_HierarchyPanel->GetSelectedEntities().size() == 2;

                m_HierarchyPanel->ClearSelection();
                bool cleared = m_HierarchyPanel->GetSelectedEntities().empty() && !m_HierarchyPanel->GetSelectedEntity();

                m_HierarchyPanel->SetSelectedEntities(previousSelection, previousActive);

                result.Passed = selectedBoth && activeIsSecond && countIsTwo && cleared;
                result.Message = result.Passed ? "Multi-selection stores active and selected entities correctly." : "Multi-selection state did not match expected active/list behavior.";
                return result;
            });

        runner.AddTest("AssetBrowser.Panel.Exists", [this]()
            {
                EditorQATestResult result;
                result.Name = "AssetBrowser.Panel.Exists";
                result.Passed = !m_AssetBrowserPanels.empty() && m_AssetBrowserPanel != nullptr;
                result.Message = result.Passed ? "Asset browser panel is registered." : "Asset browser panel is missing.";
                return result;
            });

        runner.AddTest("AssetBrowser.InternalQA", [this]()
            {
                EditorQATestResult result;
                result.Name = "AssetBrowser.InternalQA";
                if (!m_AssetBrowserPanel)
                {
                    result.Passed = false;
                    result.Message = "Asset browser panel is missing.";
                    return result;
                }

                result.Passed = m_AssetBrowserPanel->RunQualityRegressionChecks();
                result.Message = result.Passed ? "Asset browser invariant checks passed." : "See console for asset browser QA failures.";
                return result;
            });

        runner.AddTest("AssetDatabase.ReferenceValidation", [this]()
            {
                EditorQATestResult result;
                result.Name = "AssetDatabase.ReferenceValidation";
                ValidateAssetReferences(false);
                result.Passed = true;
                result.Message = "Known asset references validation completed.";
                return result;
            });

        const std::filesystem::path qaRoot = std::filesystem::current_path() / "assets" / "__qa_temp__";
        auto makeResult = [](const std::string& name, bool passed, const std::string& message)
            {
                EditorQATestResult result;
                result.Name = name;
                result.Passed = passed;
                result.Message = message;
                return result;
            };

        auto resetQARoot = [qaRoot](std::string& errorMessage)
            {
                std::error_code ec;
                std::filesystem::remove_all(qaRoot, ec);
                if (ec)
                {
                    errorMessage = "Failed to clear QA temp folder: " + ec.message();
                    return false;
                }

                std::filesystem::create_directories(qaRoot, ec);
                if (ec)
                {
                    errorMessage = "Failed to create QA temp folder: " + ec.message();
                    return false;
                }

                return true;
            };

        auto cleanupQARoot = [qaRoot]()
            {
                std::error_code ec;
                std::filesystem::remove_all(qaRoot, ec);
                AssetDatabase::MarkDirty(qaRoot.parent_path());
            };

        auto writeSmallFile = [](const std::filesystem::path& path, const std::string& text, std::string& errorMessage)
            {
                if (!path.parent_path().empty())
                {
                    std::error_code ec;
                    std::filesystem::create_directories(path.parent_path(), ec);
                    if (ec)
                    {
                        errorMessage = "Failed to create parent folder: " + ec.message();
                        return false;
                    }
                }

                std::ofstream file(path, std::ios::binary);
                if (!file)
                {
                    errorMessage = "Failed to write file: " + path.string();
                    return false;
                }

                file << text;
                return true;
            };

        runner.AddTest("AssetUndo.CreateFolderUndoRedo", [qaRoot, makeResult, resetQARoot, cleanupQARoot]()
            {
                std::string errorMessage;
                if (!resetQARoot(errorMessage))
                    return makeResult("AssetUndo.CreateFolderUndoRedo", false, errorMessage);

                const std::filesystem::path folderPath = qaRoot / "CreatedFolder";
                std::error_code ec;
                std::filesystem::create_directories(folderPath, ec);
                if (ec)
                {
                    cleanupQARoot();
                    return makeResult("AssetUndo.CreateFolderUndoRedo", false, "Failed to create folder before undo registration.");
                }

                AssetUndoManager undoManager;
                AssetUndoManager::Command command;
                command.Operation = AssetUndoManager::Kind::CreateFolder;
                command.Label = "QA Create Folder";

                AssetUndoManager::Item item;
                item.ToPath = folderPath;
                item.IsDirectory = true;
                command.Items.push_back(item);
                undoManager.Push(command);

                // QA는 실제 에디터 히스토리를 건드리지 않는 별도 매니저를 쓴다.
                // 테스트 실패가 나도 사용자가 작업 중인 Undo 스택에는 영향이 없어야 한다.
                const bool undoOk = undoManager.Undo();
                const bool removedAfterUndo = !std::filesystem::exists(folderPath, ec) && !ec;
                const bool redoOk = undoManager.Redo();
                const bool restoredAfterRedo = std::filesystem::exists(folderPath, ec) && !ec;

                cleanupQARoot();
                const bool passed = undoOk && removedAfterUndo && redoOk && restoredAfterRedo;
                return makeResult("AssetUndo.CreateFolderUndoRedo", passed, passed ? "Create folder undo/redo changed disk state correctly." : "Create folder undo/redo did not restore the expected disk state.");
            });

        runner.AddTest("AssetUndo.RenameUndoRedo", [qaRoot, makeResult, resetQARoot, cleanupQARoot, writeSmallFile]()
            {
                std::string errorMessage;
                if (!resetQARoot(errorMessage))
                    return makeResult("AssetUndo.RenameUndoRedo", false, errorMessage);

                const std::filesystem::path sourcePath = qaRoot / "RenameSource.txt";
                const std::filesystem::path targetPath = qaRoot / "RenameTarget.txt";
                const std::filesystem::path sourceMeta = AssetDatabase::GetMetaPath(sourcePath);
                const std::filesystem::path targetMeta = AssetDatabase::GetMetaPath(targetPath);

                if (!writeSmallFile(sourcePath, "rename source", errorMessage) || !writeSmallFile(sourceMeta, "guid: qa-rename", errorMessage))
                {
                    cleanupQARoot();
                    return makeResult("AssetUndo.RenameUndoRedo", false, errorMessage);
                }

                std::error_code ec;
                std::filesystem::rename(sourcePath, targetPath, ec);
                if (!ec)
                    std::filesystem::rename(sourceMeta, targetMeta, ec);
                if (ec)
                {
                    cleanupQARoot();
                    return makeResult("AssetUndo.RenameUndoRedo", false, "Failed to prepare renamed file state.");
                }

                AssetUndoManager undoManager;
                AssetUndoManager::Command command;
                command.Operation = AssetUndoManager::Kind::Rename;
                command.Label = "QA Rename Asset";

                AssetUndoManager::Item item;
                item.FromPath = sourcePath;
                item.ToPath = targetPath;
                item.IsDirectory = false;
                command.Items.push_back(item);
                undoManager.Push(command);

                // 에셋 이름 변경은 파일과 meta를 한 묶음으로 되돌려야 GUID 참조가 끊기지 않는다.
                const bool undoOk = undoManager.Undo();
                const bool sourceRestored = std::filesystem::exists(sourcePath, ec) && !ec && std::filesystem::exists(sourceMeta, ec) && !ec;
                const bool targetRemoved = !std::filesystem::exists(targetPath, ec) && !ec && !std::filesystem::exists(targetMeta, ec) && !ec;
                const bool redoOk = undoManager.Redo();
                const bool targetRestored = std::filesystem::exists(targetPath, ec) && !ec && std::filesystem::exists(targetMeta, ec) && !ec;
                const bool sourceRemoved = !std::filesystem::exists(sourcePath, ec) && !ec && !std::filesystem::exists(sourceMeta, ec) && !ec;

                cleanupQARoot();
                const bool passed = undoOk && sourceRestored && targetRemoved && redoOk && targetRestored && sourceRemoved;
                return makeResult("AssetUndo.RenameUndoRedo", passed, passed ? "Rename undo/redo moved asset and meta together." : "Rename undo/redo left asset or meta in the wrong place.");
            });

        runner.AddTest("AssetUndo.MoveUndoRedo", [qaRoot, makeResult, resetQARoot, cleanupQARoot, writeSmallFile]()
            {
                std::string errorMessage;
                if (!resetQARoot(errorMessage))
                    return makeResult("AssetUndo.MoveUndoRedo", false, errorMessage);

                const std::filesystem::path sourcePath = qaRoot / "MoveSource" / "MovedAsset.txt";
                const std::filesystem::path targetPath = qaRoot / "MoveTarget" / "MovedAsset.txt";
                const std::filesystem::path sourceMeta = AssetDatabase::GetMetaPath(sourcePath);
                const std::filesystem::path targetMeta = AssetDatabase::GetMetaPath(targetPath);

                if (!writeSmallFile(sourcePath, "move source", errorMessage) || !writeSmallFile(sourceMeta, "guid: qa-move", errorMessage))
                {
                    cleanupQARoot();
                    return makeResult("AssetUndo.MoveUndoRedo", false, errorMessage);
                }

                std::error_code ec;
                std::filesystem::create_directories(targetPath.parent_path(), ec);
                if (!ec)
                    std::filesystem::rename(sourcePath, targetPath, ec);
                if (!ec)
                    std::filesystem::rename(sourceMeta, targetMeta, ec);
                if (ec)
                {
                    cleanupQARoot();
                    return makeResult("AssetUndo.MoveUndoRedo", false, "Failed to prepare moved file state.");
                }

                AssetUndoManager undoManager;
                AssetUndoManager::Command command;
                command.Operation = AssetUndoManager::Kind::Move;
                command.Label = "QA Move Asset";

                AssetUndoManager::Item item;
                item.FromPath = sourcePath;
                item.ToPath = targetPath;
                item.IsDirectory = false;
                command.Items.push_back(item);
                undoManager.Push(command);

                // 이동 Undo도 이름 변경과 같은 원리다.
                // 실제 파일과 meta가 항상 같은 폴더로 따라다녀야 씬과 프리팹의 GUID 참조가 유지된다.
                const bool undoOk = undoManager.Undo();
                const bool sourceRestored = std::filesystem::exists(sourcePath, ec) && !ec && std::filesystem::exists(sourceMeta, ec) && !ec;
                const bool targetRemoved = !std::filesystem::exists(targetPath, ec) && !ec && !std::filesystem::exists(targetMeta, ec) && !ec;
                const bool redoOk = undoManager.Redo();
                const bool targetRestored = std::filesystem::exists(targetPath, ec) && !ec && std::filesystem::exists(targetMeta, ec) && !ec;
                const bool sourceRemoved = !std::filesystem::exists(sourcePath, ec) && !ec && !std::filesystem::exists(sourceMeta, ec) && !ec;

                cleanupQARoot();
                const bool passed = undoOk && sourceRestored && targetRemoved && redoOk && targetRestored && sourceRemoved;
                return makeResult("AssetUndo.MoveUndoRedo", passed, passed ? "Move undo/redo moved asset and meta together." : "Move undo/redo left asset or meta in the wrong place.");
            });

        runner.AddTest("EditorUI.InputSimulator", []()
            {
                return RunEditorUIInputRegressionChecks();
            });

        runner.AddTest("Shader.ReflectionMaterialBindings", []()
            {
                EditorQATestResult result;
                result.Name = "Shader.ReflectionMaterialBindings";

                std::error_code ec;
                std::filesystem::path qaRoot = std::filesystem::current_path() / "local" / "qa" / "shader-reflection";
                std::filesystem::create_directories(qaRoot, ec);
                if (ec)
                {
                    result.Passed = false;
                    result.Message = "Could not create shader reflection QA directory.";
                    return result;
                }

                auto writeShader = [](const std::filesystem::path& path, const std::string& materialBufferRegister) -> bool
                {
                    std::ofstream shader(path, std::ios::trunc);
                    if (!shader.is_open())
                        return false;

                    shader
                        << "// @property Color AlbedoColor = 1,1,1,1\n"
                        << "// @property Texture2D AlbedoTexture\n"
                        << "cbuffer CameraBuffer : register(b0) { matrix ViewProjection; };\n"
                        << "cbuffer ObjectBuffer : register(b1) { matrix Transform; };\n"
                        << "cbuffer MaterialPropertyBuffer : register(" << materialBufferRegister << ") { float4 AlbedoColor; float4 PropertyColors[8]; float4 PropertyScalars[4]; float4 PropertyToggles[4]; float4 SurfaceValues; };\n"
                        << "Texture2D AlbedoTexture : register(t0);\n"
                        << "SamplerState LinearSampler : register(s0);\n"
                        << "struct VSInput { float3 Position : POSITION; float3 Normal : NORMAL; float2 TexCoord : TEXCOORD0; };\n"
                        << "struct PSInput { float4 Position : SV_POSITION; float2 TexCoord : TEXCOORD0; };\n"
                        << "PSInput VSMain(VSInput input) { PSInput output; output.Position = mul(mul(float4(input.Position, 1.0f), Transform), ViewProjection); output.TexCoord = input.TexCoord; return output; }\n"
                        << "float4 PSMain(PSInput input) : SV_TARGET { return AlbedoTexture.Sample(LinearSampler, input.TexCoord) * AlbedoColor; }\n";
                    return shader.good();
                };

                const std::filesystem::path validShader = qaRoot / "ReflectionValid.hlsl";
                const std::filesystem::path invalidShader = qaRoot / "ReflectionInvalid.hlsl";
                if (!writeShader(validShader, "b4") || !writeShader(invalidShader, "b2"))
                {
                    result.Passed = false;
                    result.Message = "Could not write shader reflection QA sources.";
                    return result;
                }

                ShaderCompileResult validResult = ShaderCompiler::CompileHlslFile(validShader, true);
                ShaderCompileResult invalidResult = ShaderCompiler::CompileHlslFile(invalidShader, true);

                // Reflection QA는 Material UI와 HLSL 슬롯 약속이 어긋났을 때 바로 잡아내는지 확인한다.
                // b4는 엔진이 실제로 Material 값을 넣는 슬롯이고, b2는 스킨드 메쉬 본 행렬 슬롯이라 실패해야 한다.
                const bool invalidWasRejectedByReflection =
                    !invalidResult.Success && !invalidResult.ReflectionErrors.empty();

                result.Passed = validResult.Success && invalidWasRejectedByReflection;
                result.Message = result.Passed
                    ? "Shader reflection accepted b4 Material properties and rejected a conflicting b2 Material buffer."
                    : "Shader reflection binding validation did not match expected pass/fail behavior.";
                return result;
            });

        runner.AddTest("Shader.AssetWorkflow", []()
            {
                EditorQATestResult result;
                result.Name = "Shader.AssetWorkflow";

                const std::filesystem::path qaRoot = std::filesystem::current_path() / "assets" / "__qa_shader_workflow";
                const std::filesystem::path shaderPath = qaRoot / "WorkflowShader.hlsl";
                const std::filesystem::path movedShaderPath = qaRoot / "Moved" / "WorkflowShaderRenamed.hlsl";
                const std::filesystem::path materialPath = qaRoot / "WorkflowMaterial.ccmat";
                const std::filesystem::path visualShaderPath = qaRoot / "WorkflowVisual.ccvshader";

                std::error_code ec;
                std::filesystem::remove_all(qaRoot, ec);
                ec.clear();
                std::filesystem::create_directories(qaRoot, ec);
                if (ec)
                {
                    result.Passed = false;
                    result.Message = "Could not prepare shader workflow QA folder.";
                    return result;
                }

                auto fail = [&result, &qaRoot](const std::string& message)
                {
                    std::error_code cleanupEc;
                    std::filesystem::remove_all(qaRoot, cleanupEc);
                    result.Passed = false;
                    result.Message = message;
                    return result;
                };

                ShaderAsset shader = ShaderAsset::CreateTemplate("WorkflowShader", "Lit");
                if (!shader.SaveToFile(shaderPath))
                    return fail("Could not save default HLSL shader asset.");

                AssetDatabase::EnsureMetaFile(shaderPath);
                const std::string shaderGuid = AssetDatabase::GetGuidFromPath(shaderPath);
                if (shaderGuid.empty())
                    return fail("Shader meta GUID was not created.");

                ShaderCompileResult defaultCompile = ShaderCompiler::CompileHlslFile(shaderPath, true);
                if (!defaultCompile.Success)
                    return fail("Default shader template did not compile: " + defaultCompile.Summary);

                std::ofstream customShader(shaderPath, std::ios::trunc);
                if (!customShader.is_open())
                    return fail("Could not rewrite shader for custom property QA.");

                customShader
                    << "// @property Color AlbedoColor = 0.8,0.6,0.4,1\n"
                    << "// @property Texture2D AlbedoTexture\n"
                    << "// @property Float QAIntensity = 0.5 range(0,1)\n"
                    << "cbuffer CameraBuffer : register(b0) { matrix ViewProjection; };\n"
                    << "cbuffer ObjectBuffer : register(b1) { matrix Transform; };\n"
                    << "cbuffer MaterialPropertyBuffer : register(b4) { float4 AlbedoColor; float4 PropertyColors[8]; float4 PropertyScalars[4]; float4 PropertyToggles[4]; float4 SurfaceValues; };\n"
                    << "Texture2D AlbedoTexture : register(t0);\n"
                    << "SamplerState LinearSampler : register(s0);\n"
                    << "struct VSInput { float3 Position : POSITION; float3 Normal : NORMAL; float2 TexCoord : TEXCOORD0; };\n"
                    << "struct PSInput { float4 Position : SV_POSITION; float2 TexCoord : TEXCOORD0; };\n"
                    << "PSInput VSMain(VSInput input) { PSInput output; output.Position = mul(mul(float4(input.Position, 1.0f), Transform), ViewProjection); output.TexCoord = input.TexCoord; return output; }\n"
                    << "float4 PSMain(PSInput input) : SV_TARGET { float intensity = PropertyScalars[0].x; return AlbedoTexture.Sample(LinearSampler, input.TexCoord) * AlbedoColor * intensity; }\n";
                customShader.close();

                ShaderCompileResult customCompile = ShaderCompiler::CompileHlslFile(shaderPath, true);
                if (!customCompile.Success)
                    return fail("Custom shader property compile failed: " + customCompile.Summary);

                ShaderCacheStatus compiledStatus = ShaderCompiler::GetHlslCacheStatus(shaderPath);
                if (!compiledStatus.VertexBytecodeExists || !compiledStatus.PixelBytecodeExists)
                    return fail("Compiled shader bytecode cache was not created.");

                std::ofstream brokenShader(shaderPath, std::ios::trunc);
                if (!brokenShader.is_open())
                    return fail("Could not rewrite shader for failure QA.");
                brokenShader << "this is not valid hlsl\n";
                brokenShader.close();

                ShaderCompileResult brokenCompile = ShaderCompiler::CompileHlslFile(shaderPath, true);
                ShaderCacheStatus afterFailureStatus = ShaderCompiler::GetHlslCacheStatus(shaderPath);

                // 실패한 컴파일은 마지막으로 성공한 bytecode를 지우면 안 된다.
                // 상용 엔진은 사용자가 코드를 고치는 동안 화면을 완전히 잃지 않도록 이전 산출물이나 에러 셰이더를 안전망으로 둔다.
                if (brokenCompile.Success || !afterFailureStatus.VertexBytecodeExists || !afterFailureStatus.PixelBytecodeExists)
                    return fail("Failed shader compile did not preserve the previous bytecode cache.");

                MaterialAsset brokenMaterial = MaterialAsset::CreateDefault("Broken Shader Material");
                brokenMaterial.ShaderGuid = shaderGuid;
                brokenMaterial.ShaderPath = shaderPath.string();

                RuntimeShaderLibrary::Invalidate(shaderPath);
                std::shared_ptr<Shader> runtimeShader = RuntimeShaderLibrary::GetShaderForMaterial(brokenMaterial);
                RuntimeShaderStatus runtimeStatus = RuntimeShaderLibrary::GetStatusForMaterial(brokenMaterial);
                if (!runtimeShader || !runtimeStatus.HasEntry || !runtimeStatus.Failed || !runtimeStatus.UsingErrorShader)
                    return fail("Runtime shader failure did not switch to the error shader status.");

                shader.Source = ShaderAsset::MakeTemplateSource("WorkflowShader", "Lit");
                if (!shader.SaveToFile(shaderPath))
                    return fail("Could not restore valid shader source.");
                ShaderCompileResult restoredCompile = ShaderCompiler::CompileHlslFile(shaderPath, true);
                if (!restoredCompile.Success)
                    return fail("Restored shader source did not compile.");

                MaterialAsset material = MaterialAsset::CreateDefault("WorkflowMaterial");
                material.ShaderGuid = shaderGuid;
                material.ShaderPath = shaderPath.string();
                if (!material.SaveToFile(materialPath))
                    return fail("Could not save material with shader GUID reference.");
                AssetDatabase::EnsureMetaFile(materialPath);

                if (!AssetDatabase::MoveAsset(shaderPath, movedShaderPath))
                    return fail("Could not move shader asset with its meta file.");
                AssetDatabase::Scan(std::filesystem::current_path() / "assets");

                MaterialAsset reloadedMaterial;
                if (!reloadedMaterial.LoadFromFile(materialPath))
                    return fail("Could not reload material after shader move.");

                // Material은 경로가 아니라 GUID를 주 참조로 쓴다.
                // 그래서 셰이더 파일 이름이나 폴더가 바뀌어도 meta GUID만 유지되면 새 경로로 자동 복구된다.
                std::filesystem::path resolvedShaderPath = AssetDatabase::GetPathFromGuid(shaderGuid);
                const bool guidResolvedMove =
                    !resolvedShaderPath.empty() &&
                    std::filesystem::equivalent(resolvedShaderPath, movedShaderPath, ec) &&
                    !ec;
                ec.clear();
                const bool materialResolvedMove =
                    !reloadedMaterial.ShaderPath.empty() &&
                    std::filesystem::equivalent(reloadedMaterial.ShaderPath, movedShaderPath, ec) &&
                    !ec;
                if (!guidResolvedMove || !materialResolvedMove)
                    return fail(
                        "Shader GUID reference did not resolve to the moved shader path. guidResolved=" +
                        std::string(guidResolvedMove ? "true" : "false") +
                        ", materialResolved=" + (materialResolvedMove ? "true" : "false") +
                        ", resolved=" + resolvedShaderPath.string() +
                        ", materialPath=" + reloadedMaterial.ShaderPath);

                VisualShaderAsset visualShader = VisualShaderAsset::CreateDefault("WorkflowVisual");
                if (!visualShader.SaveToFile(visualShaderPath) || !visualShader.SaveGeneratedHlsl(visualShaderPath))
                    return fail("Could not save visual shader graph and generated HLSL.");

                const std::filesystem::path generatedHlslPath = VisualShaderAsset::GetGeneratedHlslPath(visualShaderPath);
                if (!std::filesystem::exists(visualShaderPath, ec) || ec || !std::filesystem::exists(generatedHlslPath, ec) || ec)
                    return fail("Visual shader graph or generated HLSL file is missing.");

                AssetDatabase::EnsureMetaFile(visualShaderPath);
                AssetDatabase::EnsureMetaFile(generatedHlslPath);
                const std::string visualShaderGuid = AssetDatabase::GetGuidFromPath(visualShaderPath);
                const std::string generatedShaderGuid = AssetDatabase::GetGuidFromPath(generatedHlslPath);
                if (visualShaderGuid.empty() || generatedShaderGuid.empty())
                    return fail("Visual shader graph or generated HLSL did not receive a GUID.");

                ShaderCompileResult generatedCompile = ShaderCompiler::CompileHlslFile(generatedHlslPath, true);
                if (!generatedCompile.Success)
                    return fail("Generated visual shader HLSL did not compile: " + generatedCompile.Summary);

                RuntimeShaderLibrary::Invalidate(shaderPath);
                RuntimeShaderLibrary::Invalidate(movedShaderPath);
                RuntimeShaderLibrary::Invalidate(generatedHlslPath);
                std::filesystem::remove_all(qaRoot, ec);

                result.Passed = true;
                result.Message = "Shader assets compile, fail safely, preserve GUID references, and generate Visual Shader HLSL.";
                return result;
            });

        // 테스트 러너는 결과를 구조화해서 모으고, 콘솔 출력은 마지막에 한 번만 한다.
        // 이렇게 해야 나중에 CLI 실행, UI 버튼 실행, 로그 파일 저장이 같은 결과 객체를 공유할 수 있다.
        EditorQATestSummary summary = runner.Run();
        EditorQATestRunner::LogSummary(summary);

        Application* app = Application::Get();
        if (app)
        {
            app->SetExitCode(summary.Passed() ? 0 : 1);
            if (closeWhenFinished)
                app->GetWindow().SetShouldClose(true);
        }

        return summary.Passed();
    }

    void EditorLayer::SaveSelectedPrefab()
    {
        if (!m_HierarchyPanel)
            return;

        Entity selected = m_HierarchyPanel->GetSelectedEntity();
        if (!selected)
        {
            ConsoleLog::Warning("No entity selected. Select an entity before saving a prefab.");
            printf("No entity selected. Select an entity before saving a prefab.\n");
            return;
        }

        std::filesystem::path initialDirPath = std::filesystem::current_path() / "assets" / "prefabs";
        std::filesystem::create_directories(initialDirPath);
        std::string initialDirStr = initialDirPath.string();
        std::string filepath = CCEngine::PlatformUtils::SaveFile("CCEngine Prefab (*.ccprefab)\0*.ccprefab\0", initialDirStr.c_str());

        if (!filepath.empty())
        {
            if (PrefabSerializer::Serialize(m_ActiveScene, selected, filepath))
            {
                AssetDatabase::MarkDirty(std::filesystem::current_path() / "assets");
                for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
                {
                    if (browser)
                        browser->Refresh(true);
                }
                ConsoleLog::Info("Prefab saved: " + filepath);
                printf("Prefab Saved to: %s\n", filepath.c_str());
            }
            else
            {
                ConsoleLog::Error("Failed to save prefab: " + filepath);
                printf("Failed to save prefab: %s\n", filepath.c_str());
            }
        }
    }

    void EditorLayer::SaveSelectedPrefabToCurrentAssetFolder()
    {
        if (!m_HierarchyPanel)
            return;

        Entity selected = m_HierarchyPanel->GetSelectedEntity();
        if (!selected)
        {
            ConsoleLog::Warning("No entity selected. Select an entity before creating a prefab.");
            printf("No entity selected. Select an entity before creating a prefab.\n");
            return;
        }

        std::filesystem::path targetDirectory = std::filesystem::current_path() / "assets" / "prefabs";
        if (m_AssetBrowserPanel)
            targetDirectory = m_AssetBrowserPanel->GetCurrentAssetDirectory();

        SavePrefabToDirectory(selected, targetDirectory);
    }

    void EditorLayer::SavePrefabToDirectory(Entity entity, const std::filesystem::path& directory)
    {
        if (!m_ActiveScene || !entity)
            return;

        std::filesystem::create_directories(directory);

        std::string baseName = "Prefab";
        if (entity.HasComponent<TagComponent>())
            baseName = entity.GetComponent<TagComponent>().Tag;

        // 에셋 브라우저로 만드는 프리팹은 현재 폴더에 바로 생성한다. 같은 이름은 번호를 붙여 보존한다.
        std::filesystem::path filepath = MakeUniquePrefabPath(directory, baseName);
        if (PrefabSerializer::Serialize(m_ActiveScene, entity, filepath.string()))
        {
            AssetDatabase::MarkDirty(std::filesystem::current_path() / "assets");
            if (m_AssetBrowserPanel)
                m_AssetBrowserPanel->Refresh(true);
            ConsoleLog::Info("Prefab created: " + filepath.string());
            printf("Prefab Created: %s\n", filepath.string().c_str());
        }
        else
        {
            ConsoleLog::Error("Failed to create prefab: " + filepath.string());
            printf("Failed to create prefab: %s\n", filepath.string().c_str());
        }
    }

    void EditorLayer::InstantiatePrefab()
    {
        std::filesystem::path initialDirPath = std::filesystem::current_path() / "assets" / "prefabs";
        std::filesystem::create_directories(initialDirPath);
        std::string initialDirStr = initialDirPath.string();
        std::string filepath = CCEngine::PlatformUtils::OpenFile("CCEngine Prefab (*.ccprefab)\0*.ccprefab\0", initialDirStr.c_str());

        if (!filepath.empty()) InstantiatePrefab(filepath);
    }

    void EditorLayer::InstantiatePrefab(const std::string& filepath)
    {
        if (!filepath.empty())
        {
            Entity instance = PrefabSerializer::Deserialize(m_ActiveScene, filepath);
            if (instance)
            {
                if (instance.HasComponent<TransformComponent>())
                    instance.GetComponent<TransformComponent>().Translation = { 0.0f, 0.0f, 0.0f };

                RefreshEditorSelection(instance);
                ConsoleLog::Info("Prefab instantiated: " + filepath);
                printf("Prefab Instantiated from: %s\n", filepath.c_str());
            }
            else
            {
                ConsoleLog::Error("Failed to instantiate prefab: " + filepath);
                printf("Failed to instantiate prefab: %s\n", filepath.c_str());
            }
        }
    }

    void EditorLayer::ImportModelAsset(const std::string& filepath)
    {
        if (filepath.empty())
            return;

        Entity modelEntity = ModelImporter::ImportModel(m_ActiveScene, filepath);
        if (modelEntity)
        {
            RefreshEditorSelection(modelEntity);
            ConsoleLog::Info("Model imported: " + filepath);
            printf("Model Imported from: %s\n", filepath.c_str());
        }
    }

    bool EditorLayer::CreateAnimatorStateMachineTestScene()
    {
        const std::string modelAssetPath = "assets/models/MixamoTest/Mixamo_Standard_Walk.fbx";
        const std::filesystem::path modelPath = std::filesystem::current_path() / modelAssetPath;
        const std::filesystem::path scenePath = std::filesystem::current_path() / "assets" / "scenes" / "AnimatorStateMachineTest.ccscene";

        if (!std::filesystem::exists(modelPath))
        {
            ConsoleLog::Error("Animator state machine test model is missing: " + modelPath.string());
            return false;
        }

        delete m_ActiveScene;
        m_ActiveScene = new Scene();
        RebindScenePanels();

        Entity cameraEntity = m_ActiveScene->CreateEntity("Main Camera");
        auto& cameraComp = cameraEntity.AddComponent<CameraComponent>();
        cameraComp.Primary = true;
        auto& cameraTransform = cameraEntity.GetComponent<TransformComponent>();
        cameraTransform.Translation = { 0.0f, 2.2f, -5.5f };
        cameraTransform.Rotation = { DirectX::XMConvertToRadians(14.0f), 0.0f, 0.0f };
        DirectX::XMStoreFloat4(
            &cameraTransform.QuaternionRotation,
            DirectX::XMQuaternionRotationRollPitchYaw(cameraTransform.Rotation.x, cameraTransform.Rotation.y, cameraTransform.Rotation.z));

        Entity keyLight = m_ActiveScene->CreateEntity("Main Light (Warm)");
        auto& keyLightTransform = keyLight.GetComponent<TransformComponent>();
        keyLightTransform.Rotation = { DirectX::XMConvertToRadians(45.0f), DirectX::XMConvertToRadians(-35.0f), 0.0f };
        DirectX::XMStoreFloat4(
            &keyLightTransform.QuaternionRotation,
            DirectX::XMQuaternionRotationRollPitchYaw(keyLightTransform.Rotation.x, keyLightTransform.Rotation.y, keyLightTransform.Rotation.z));
        auto& keyLightComp = keyLight.AddComponent<LightComponent>();
        keyLightComp.LightColor = { 1.0f, 0.93f, 0.82f };
        keyLightComp.Intensity = 1.1f;

        Entity fillLight = m_ActiveScene->CreateEntity("Fill Light (Cool)");
        auto& fillLightTransform = fillLight.GetComponent<TransformComponent>();
        fillLightTransform.Rotation = { DirectX::XMConvertToRadians(25.0f), DirectX::XMConvertToRadians(140.0f), 0.0f };
        DirectX::XMStoreFloat4(
            &fillLightTransform.QuaternionRotation,
            DirectX::XMQuaternionRotationRollPitchYaw(fillLightTransform.Rotation.x, fillLightTransform.Rotation.y, fillLightTransform.Rotation.z));
        auto& fillLightComp = fillLight.AddComponent<LightComponent>();
        fillLightComp.LightColor = { 0.45f, 0.60f, 1.0f };
        fillLightComp.Intensity = 0.45f;

        Entity modelEntity = ModelImporter::ImportModel(m_ActiveScene, modelAssetPath);
        if (!modelEntity)
        {
            ConsoleLog::Error("Failed to import Mixamo animator test model.");
            return false;
        }

        modelEntity.GetComponent<TagComponent>().Tag = "Mixamo_Animator_StateMachine_Target";
        auto& modelTransform = modelEntity.GetComponent<TransformComponent>();
        modelTransform.Translation = { 0.0f, 0.0f, 0.0f };
        modelTransform.Scale = { 0.02f, 0.02f, 0.02f };

        auto& animator = modelEntity.HasComponent<AnimatorComponent>()
            ? modelEntity.GetComponent<AnimatorComponent>()
            : modelEntity.AddComponent<AnimatorComponent>();

        animator.SourcePath = modelAssetPath;
        animator.SourceAssetGuid = AssetDatabase::GetGuidFromPath(modelAssetPath);
        animator.SelectedClipIndex = 0;
        animator.SelectedClipName = "Mixamo Walk";
        animator.AutoPlay = true;
        animator.PreviewInEdit = false;
        animator.Loop = true;
        animator.Speed = 1.0f;
        animator.ActiveStateIndex = 0;
        animator.EntryStateIndex = 0;
        animator.States.clear();

        AnimatorComponent::State walkState;
        walkState.Name = "Walk";
        walkState.ClipIndex = 0;
        walkState.Loop = true;
        walkState.Speed = 1.0f;
        walkState.WriteDefaults = true;
        animator.States.push_back(walkState);

        // Write Defaults는 상태를 둘로 쪼개는 값이 아니라 State 안에서 바꾸는 재생 옵션이다.
        // 테스트 씬도 Unity처럼 하나의 Walk 상태를 만들고, 그래프의 선택 패널에서 체크박스로 전환한다.
        m_CurrentScenePath = scenePath.string();
        SceneSerializer serializer(m_ActiveScene);
        if (!serializer.Serialize(m_CurrentScenePath))
        {
            ConsoleLog::Error("Failed to save animator state machine test scene: " + m_CurrentScenePath);
            return false;
        }
        UpdateSavedSceneSnapshot();

        RefreshEditorSelection(modelEntity);
        ConsoleLog::Info("Animator state machine test scene created: " + m_CurrentScenePath);
        return true;
    }

    bool EditorLayer::ApplyTextureAssetToEntity(Entity entity, const std::string& filepath)
    {
        if (!entity || !entity.HasComponent<MeshComponent>())
            return false;

        if (AssetDatabase::GetAssetKind(filepath) != AssetKind::Texture)
            return false;

        std::shared_ptr<Texture2D> texture(Texture2D::Create(filepath));
        if (!texture)
            return false;

        m_UndoManager.BeginSceneStructureChange("Apply Texture");

        auto& mesh = entity.GetComponent<MeshComponent>();
        mesh.AlbedoMap = texture;
        // 저장 파일에는 GPU 텍스처 포인터를 남길 수 없다.
        // 경로와 GUID를 같이 남겨야 이름 변경/이동 후에도 같은 에셋을 다시 찾을 수 있다.
        mesh.AlbedoPath = filepath;
        mesh.AlbedoAssetGuid = AssetDatabase::GetGuidFromPath(filepath);

        m_UndoManager.CommitSceneStructureChange();

        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector)
                inspector->RequestRebuild();
        }
        MarkHistoryPanelDirty();
        ConsoleLog::Info("Texture applied: " + filepath);
        return true;
    }

    bool EditorLayer::ApplyMaterialAssetToEntity(Entity entity, const std::string& filepath)
    {
        if (!entity || !entity.HasComponent<MeshComponent>())
            return false;

        if (AssetDatabase::GetAssetKind(filepath) != AssetKind::Material)
            return false;

        auto material = std::make_shared<MaterialAsset>();
        if (!material->LoadFromFile(filepath))
            return false;

        m_UndoManager.BeginSceneStructureChange("Apply Material");

        auto& mesh = entity.GetComponent<MeshComponent>();
        mesh.Material = material;
        // Material 에셋은 값 복사가 아니라 참조로 연결한다.
        // 색/텍스처를 재질 파일에서 바꾸면 같은 재질을 쓰는 오브젝트가 같은 결과를 낼 수 있다.
        mesh.MaterialPath = filepath;
        mesh.MaterialAssetGuid = AssetDatabase::GetGuidFromPath(filepath);

        m_UndoManager.CommitSceneStructureChange();

        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector)
                inspector->RequestRebuild();
        }
        MarkHistoryPanelDirty();
        ConsoleLog::Info("Material applied: " + filepath);
        return true;
    }

    void EditorLayer::SelectAssetForInspection(const std::filesystem::path& assetPath, const std::string& assetType)
    {
        if (m_HierarchyPanel)
            m_LastInspectorSelectionRevision = m_HierarchyPanel->GetSelectionRevision();

        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector && inspector->IsVisible())
                inspector->SetSelectedAsset(assetPath, assetType);
        }
    }

    bool EditorLayer::AssignAnimatorControllerToEntity(Entity entity, const std::filesystem::path& controllerPath, bool openGraph)
    {
        if (!entity || !entity.HasComponent<AnimatorComponent>())
            return false;
        std::string extension = controllerPath.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (controllerPath.empty() ||
            (AssetDatabase::GetAssetKind(controllerPath) != AssetKind::AnimatorController && extension != ".ccanimcontroller"))
            return false;

        auto& animator = entity.GetComponent<AnimatorComponent>();
        animator.ControllerPath = controllerPath.string();
        animator.ControllerAssetGuid = AssetDatabase::GetGuidFromPath(controllerPath);
        if (!AnimatorControllerAsset::LoadFromFile(controllerPath, animator))
        {
            ConsoleLog::Error("Failed to load Animator controller: " + controllerPath.string());
            return false;
        }

        // Controller는 Animator 컴포넌트의 오브젝트 슬롯에 들어가는 공유 에셋이다.
        // 할당 후 Inspector를 Entity 모드로 되돌려야 사용자가 즉시 어떤 Controller가 연결됐는지 볼 수 있다.
        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector && inspector->IsVisible())
                inspector->SetSelectedEntity(entity);
        }

        ConsoleLog::Info("Animator controller assigned: " + controllerPath.filename().string());
        if (openGraph)
            OpenAnimatorGraphEditorWindow(entity);
        return true;
    }

    void EditorLayer::BeginMaterialBinding(const std::string& modelPath)
    {
        try
        {
            const auto wide = [](const std::string& text)
            {
                const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
                if (size <= 0) throw std::runtime_error("Invalid UTF-8 material label");
                std::wstring result(size, L'\0');
                MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size);
                return result;
            };
            Model model(modelPath);
            std::map<unsigned int, std::string> slots;
            for (const auto& mesh : model.GetMeshes())
                if (mesh && mesh->ImportedMaterial)
                    slots.emplace(mesh->ImportedMaterial->SourceIndex, mesh->ImportedMaterial->Name);
            if (slots.empty()) return;
            HMENU menu = CreatePopupMenu();
            if (!menu) return;
            struct MenuGuard { HMENU Handle; ~MenuGuard() { DestroyMenu(Handle); } } guard{ menu };
            std::vector<std::pair<unsigned int, std::string>> choices(slots.begin(), slots.end());
            for (size_t i = 0; i < choices.size(); ++i)
            {
                const auto label = wide(std::to_string(choices[i].first) + ": " + choices[i].second);
                AppendMenuW(menu, MF_STRING, i + 1, label.c_str());
            }
            POINT cursor{};
            GetCursorPos(&cursor);
            const auto choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, cursor.x, cursor.y, 0, GetActiveWindow(), nullptr);
            if (!choice || choice > choices.size()) return;
            const auto [slot, name] = choices[choice - 1];
            BeginAssetPick("Material for slot " + std::to_string(slot) + ": " + name, { "material" },
                [this, modelPath, slot, name, wide](const std::filesystem::path& path, const std::string&)
                {
                    for (auto* inspector : m_InspectorPanels)
                        if (inspector && inspector->HasPendingMaterialEdits()) return false;
                    std::vector<MaterialBindingEdit> planned;
                    std::string previousBinding;
                    if (!ModelImporter::PlanMaterialBinding(modelPath, slot, name, path.string(), planned, &previousBinding)) return false;
                    std::string changedFiles;
                    for (const auto& edit : planned) changedFiles += "\n" + edit.Path.string();
                    const auto message = wide("Model: " + modelPath + "\nSlot: " + std::to_string(slot) + ": " + name +
                        "\nMaterial: " + path.string() + "\n\nPreserve material values and register this source baseline?\n"
                        "Existing explicit binding will return to automatic binding. The selected material's previous source ownership will be replaced.\n"
                        "Files:" + changedFiles + "\n\nThis pins the source index. Reordering or renaming source slots may require relinking.");
                    if (MessageBoxW(GetActiveWindow(), message.c_str(), L"Link Material", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
                        return false;
                    // 확인창을 띄운 사이 원본/연결이 바뀌면 승인하지 않은 파일을 수정하지 않고 다시 선택하게 한다.
                    std::vector<MaterialBindingEdit> checked;
                    std::string checkedPrevious;
                    if (!ModelImporter::PlanMaterialBinding(modelPath, slot, name, path.string(), checked, &checkedPrevious) ||
                        planned.size() != checked.size() || previousBinding != checkedPrevious) return false;
                    std::vector<AssetUndoManager::Item> items;
                    for (size_t i = 0; i < planned.size(); ++i)
                    {
                        if (planned[i].Path != checked[i].Path || planned[i].Before != checked[i].Before || planned[i].After != checked[i].After)
                        {
                            ConsoleLog::Warning("Material binding changed during confirmation; reopen Link Material.");
                            return false;
                        }
                        AssetUndoManager::Item item;
                        item.FromPath = planned[i].Path;
                        item.BeforeText = planned[i].Before;
                        item.AfterText = planned[i].After;
                        items.push_back(std::move(item));
                    }
                    AssetUndoManager::MaterialBindingChange binding;
                    binding.ModelPath = modelPath;
                    binding.ModelGuid = AssetDatabase::GetGuidFromPath(modelPath);
                    binding.SourceSlot = slot;
                    binding.SourceName = name;
                    binding.BeforePath = previousBinding;
                    binding.AfterPath = path.string();
                    if (!previousBinding.empty()) binding.BeforeGuid = AssetDatabase::GetGuidFromPath(previousBinding);
                    binding.AfterGuid = AssetDatabase::GetGuidFromPath(path);
                    if (!m_AssetUndoManager.EditTextFiles(items, "Link / Replace Material", binding)) return false;
                    MarkHistoryPanelDirty();
                    for (auto* browser : m_AssetBrowserPanels) if (browser) browser->Refresh(true);
                    QueueAssetReferenceValidation();
                    ConsoleLog::Info("Material linked: " + path.string());
                    return true;
                });
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Cannot open material binding: " + std::string(error.what()));
        }
    }

    void EditorLayer::BeginAssetPick(const std::string& label, const std::vector<std::string>& acceptedTypes,
        std::function<bool(const std::filesystem::path&, const std::string&)> onPicked,
        std::function<void()> onClosed)
    {
        const std::filesystem::path rootDirectory = m_AssetBrowserPanel ? m_AssetBrowserPanel->GetRootDirectory() : std::filesystem::path{};
        m_AssetPickerService.Configure(
            m_RootUI,
            &m_AssetUndoManager,
            m_AssetFileWatcher.IsRunning(),
            rootDirectory,
            {
                [this]()
                {
                    ClearMissingInspectorAssetSelections();
                    QueueAssetReferenceValidation();
                },
                [this]() { MarkHistoryPanelDirty(); }
            });
        m_AssetPickerService.Begin(label, acceptedTypes, std::move(onPicked), std::move(onClosed));
    }

    void EditorLayer::BeginBuildAlwaysIncludePick()
    {
        if (!m_BuildSettingsPanel || !m_BuildSettingsPanel->IsVisible())
            return;

        Application* application = Application::Get();
        Window* buildWindow = m_BuildSettingsPanel->GetOwnerWindow();
        if (application && buildWindow)
            application->ClearModalInputWindow(buildWindow);

        // Build Settings는 모달 창이다. 선택기가 열려 있는 동안 입력 권한을 메인 창으로 넘기고,
        // 선택 또는 취소가 끝나면 원래 창을 다시 모달로 복구해야 두 창이 동시에 입력을 받지 않는다.
        BeginAssetPick("Always Include Asset",
            { "scene", "prefab", "material", "shader", "visualshader", "animatorcontroller", "avatar", "model", "texture", "audio" },
            [this](const std::filesystem::path& path, const std::string&)
            {
                return m_BuildSettingsPanel && m_BuildSettingsPanel->AddAlwaysIncludeAsset(path);
            },
            [this]()
            {
                if (!m_BuildSettingsPanel || !m_BuildSettingsPanel->IsVisible())
                    return;
                Window* owner = m_BuildSettingsPanel->GetOwnerWindow();
                if (owner && !owner->ShouldClose() && owner->GetRootUI() == m_BuildSettingsPanel)
                    Application::Get()->SetModalInputWindow(owner);
            });

        if (!application)
            return;
        UI::AssetBrowserPanel* picker = m_AssetPickerService.GetPanel();
        if (picker && picker->GetOwnerWindow())
            application->SetModalInputWindow(picker->GetOwnerWindow());
        else
            application->ActivateInputWindow(&application->GetWindow());
    }

    void EditorLayer::BeginAnimatorClipPick(Entity entity, int layerIndex, int stateIndex)
    {
        if (!entity || !entity.HasComponent<AnimatorComponent>() || layerIndex < 0 || stateIndex < 0)
        {
            ConsoleLog::Warning("Animator clip pick ignored: selected state is invalid.");
            return;
        }

        // 슬롯별 선택 UI는 모두 BeginAssetPick을 거친다.
        // 이렇게 해야 Material/Texture/Animator Clip 같은 오브젝트 필드가 같은 UX와 필터 규칙을 공유한다.
        BeginAssetPick("Animator Clip", { "model" },
            [this, entity, layerIndex, stateIndex](const std::filesystem::path& path, const std::string&)
            {
                return ApplyAnimatorClipAssetToState(entity, layerIndex, stateIndex, path);
            });
    }

    bool EditorLayer::ApplyAnimatorClipAssetToState(Entity target, int layerIndex, int stateIndex, const std::filesystem::path& assetPath)
    {
        if (assetPath.empty())
        {
            ConsoleLog::Warning("Animator clip pick expects an animation source asset.");
            return false;
        }

        if (!target || !target.HasComponent<AnimatorComponent>())
        {
            ConsoleLog::Warning("Animator clip pick cancelled: target Animator disappeared.");
            return false;
        }

        auto& animator = target.GetComponent<AnimatorComponent>();
        if (layerIndex < 0 || layerIndex >= (int)animator.Layers.size())
        {
            ConsoleLog::Warning("Animator clip pick cancelled: target layer disappeared.");
            return false;
        }

        auto& layer = animator.Layers[layerIndex];
        if (stateIndex < 0 || stateIndex >= (int)layer.States.size())
        {
            ConsoleLog::Warning("Animator clip pick cancelled: target state disappeared.");
            return false;
        }

        // AssetDatabase가 아직 스캔 중이거나 절대/상대 경로 표기가 달라도 FBX 자체에서
        // 클립을 읽을 수 있으면 유효한 Motion 소스다. 실제 내용 검사가 타입 캐시보다 확실하다.
        const std::vector<AnimationClipInfo> clips = AnimationClip::InspectClips(assetPath.string());
        if (clips.empty())
        {
            ConsoleLog::Warning("Selected model has no animation clips: " + assetPath.string());
            return false;
        }

        auto& state = layer.States[stateIndex];
        const AnimationClipInfo& firstClip = clips.front();
        state.Motion = AnimatorComponent::State::MotionType::Clip;
        state.ClipIndex = (int)firstClip.Index;
        state.MotionPath = assetPath.string();
        state.MotionAssetGuid = AssetDatabase::GetGuidFromPath(assetPath);
        state.Tree.Children.clear();
        if (state.Name.empty() || state.Name == "New State" || state.Name == "State")
            state.Name = firstClip.Name.empty() ? ("Clip " + std::to_string(firstClip.Index)) : firstClip.Name;
        state.ImportSettings.DisplayName = state.Name;
        animator.SelectedClipIndex = state.ClipIndex;
        animator.SelectedClipName = firstClip.Name;
        animator.RuntimeClip.reset();
        animator.RuntimeClipKey.clear();
        animator.AnimPlayer.StopAnimation();
        animator.IsPlaying = false;

        if (!animator.ControllerPath.empty() || !animator.ControllerAssetGuid.empty())
        {
            std::filesystem::path controllerPath = animator.ControllerPath;
            if (!animator.ControllerAssetGuid.empty())
            {
                std::filesystem::path guidPath = AssetDatabase::GetPathFromGuid(animator.ControllerAssetGuid);
                if (!guidPath.empty())
                    controllerPath = guidPath;
            }
            if (!controllerPath.empty())
            {
                AnimatorControllerAsset::Normalize(animator);
                if (AnimatorControllerAsset::SaveToFile(controllerPath, animator))
                    AssetDatabase::EnsureMetaFile(controllerPath);
            }
        }

        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector && inspector->IsVisible())
                inspector->SetSelectedAnimatorState(target, layerIndex, stateIndex);
        }

        ConsoleLog::Info("Animator state clip assigned from Asset Browser: " + assetPath.filename().string());
        return true;
    }

    void EditorLayer::ClearMissingInspectorAssetSelections()
    {
        for (UI::InspectorPanel* inspector : m_InspectorPanels)
        {
            if (inspector)
                inspector->ClearSelectedAssetIfMissing();
        }
    }

    void EditorLayer::ApplyMaterialAssetPreview(const std::filesystem::path& materialPath, const MaterialAsset& material)
    {
        if (!m_ActiveScene || materialPath.empty())
            return;

        const std::string materialGuid = AssetDatabase::GetGuidFromPath(materialPath);
        const std::string materialPathText = materialPath.string();

        auto view = m_ActiveScene->GetRegistry().view<MeshComponent>();
        for (auto entityID : view)
        {
            auto& mesh = view.get<MeshComponent>(entityID);
            const bool sameGuid = !materialGuid.empty() && mesh.MaterialAssetGuid == materialGuid;
            const bool samePath = mesh.MaterialPath == materialPathText;
            if (!sameGuid && !samePath)
                continue;

            // 인스펙터 드래그 중에는 파일을 다시 읽지 않고 현재 메모리 값을 바로 씬에 반영한다.
            // 저장과 검증은 디바운스 후 한 번만 처리해서 머티리얼 편집이 끊기지 않게 한다.
            mesh.Material = std::make_shared<MaterialAsset>(material);
            mesh.MaterialPath = materialPathText;
            mesh.MaterialAssetGuid = materialGuid;
        }

        for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
        {
            if (browser)
                browser->ApplyMaterialPreviewOverride(materialPath, material);
        }
    }

    std::vector<std::string> EditorLayer::CleanupExtractedImages(const std::filesystem::path& model, const std::filesystem::path& root)
    {
        try
        {
            if (!AssetDatabase::PrepareAssetQuarantineStorage()) return {"CLEANUP BLOCKED: unsafe quarantine storage."};
            const auto project = std::filesystem::current_path();
            auto report = AuditExtractedImages(model, root, false);
            const auto baseline = m_ExtractedImageAuditBaseline;
            if (!baseline || !baseline->ReferenceCoverageComplete) return report;
            std::vector<std::filesystem::path> selected;
            for (const auto& image : baseline->Images)
            {
                if (!image.ReviewCandidate) continue;
                const auto prompt = L"Move this unused extracted image and its metadata to recoverable quarantine?\n\n" + image.Path.wstring() +
                    L"\n\nYes: include this image. No: preserve it. Cancel: cancel the entire operation.\nReferences will be checked again before moving any file.";
                const int choice = MessageBoxW(GetActiveWindow(), prompt.c_str(), L"Quarantine Extracted Image", MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
                if (choice == IDCANCEL) return {"CLEANUP CANCELLED: no files moved."};
                if (choice == IDYES) selected.push_back(image.Path);
            }
            if (selected.empty()) return {"CLEANUP: no approved review candidates; no files moved."};
            if (project != std::filesystem::current_path()) return {"CLEANUP BLOCKED: active project changed."};
            std::shared_ptr<ImageAuditLease> lease;
            report = AuditExtractedImages(model, root, false, &lease);
            const auto current = m_ExtractedImageAuditBaseline;
            std::vector<std::string> diagnostics;
            if (!lease || !current || !ModelImporter::ValidateExtractedImageSelection(*baseline, *current, selected, diagnostics))
            {
                report.insert(report.begin(), diagnostics.begin(), diagnostics.end());
                return report;
            }
            std::vector<std::filesystem::path> files;
            std::vector<std::string> expected;
            for (const auto& path : selected)
            {
                const auto found = std::find_if(current->Images.begin(), current->Images.end(), [&](const auto& image) { return image.Path == path; });
                if (found == current->Images.end()) return {"CLEANUP BLOCKED: approved image disappeared."};
                files.insert(files.end(), {path, AssetDatabase::GetMetaPath(path), AssetDatabase::GetGeneratedRecordPath(path)});
                expected.insert(expected.end(), found->MoveFingerprints.begin(), found->MoveFingerprints.end());
            }
            // 참조 문서/부모 폴더 잠금은 유지한다. 이동 파일만 넘겨주고 새 잠금 아래 내용 지문을 다시 대조한다.
            lease->ReleaseMoveFiles(files);
            const auto result = AssetDatabase::QuarantineAssetFiles(files, [&](const auto& fingerprints)
            {
                lease->Verify();
                return fingerprints == expected;
            });
            lease.reset();
            m_ExtractedImageAuditBaseline.reset();
            AssetDatabase::MarkDirty();
            return {std::string(result.Status == AssetFileMoveStatus::Completed ? "CLEANUP COMPLETE: " : "CLEANUP NOT COMPLETED: ") + result.Message,
                "Approved images: " + std::to_string(selected.size()) + ". Restore with Restore Quarantined Assets."};
        }
        catch (const std::exception& error) { return {"CLEANUP BLOCKED: " + std::string(error.what())}; }
    }

    std::vector<std::string> EditorLayer::AuditExtractedImages(const std::filesystem::path& model, const std::filesystem::path& root, bool recheck,
        std::shared_ptr<ImageAuditLease>* lease)
    {
        if (!recheck) m_ExtractedImageAuditBaseline.reset();
        try
        {
            ExtractedImageAuditContext context;
            const auto domain = [&](ImageReferenceDomain id, ImageReferenceCoverage coverage, const std::string& detail)
            {
                context.Domains[static_cast<size_t>(id)] = {coverage, detail};
            };
            std::unordered_set<Scene*> visited;
            std::unordered_set<const MaterialAsset*> materials;
            size_t bytes = 0;
            const auto append = [&](std::string document)
            {
                bytes += document.size();
                if (bytes > 32u * 1024u * 1024u) throw std::runtime_error("Session reference budget exceeded");
                context.ReferenceDocuments.push_back(std::move(document));
            };
            const auto collectScene = [&](Scene* scene)
            {
                if (!scene || !visited.insert(scene).second) return;
                if (visited.size() > 256) throw std::runtime_error("Scene history audit limit exceeded");
                append(SceneSerializer(scene).SerializeToString());
                // 씬 JSON에는 재질 경로만 저장된다. 미저장 재질과 GPU 텍스처의 원본 경로도 따로 보존한다.
                auto meshes = scene->GetRegistry().view<MeshComponent>();
                const auto collectMaterial = [&](const std::shared_ptr<MaterialAsset>& material)
                {
                    if (material && materials.insert(material.get()).second) append(material->ToJson().dump());
                };
                for (auto entity : meshes)
                {
                    const auto& mesh = meshes.get<MeshComponent>(entity);
                    collectMaterial(mesh.Material);
                    for (const auto& slot : mesh.MaterialSlots) collectMaterial(slot.Material);
                    if (mesh.AlbedoMap) append(nlohmann::json(mesh.AlbedoMap->GetSourcePath()).dump());
                }
            };
            collectScene(m_ActiveScene);
            collectScene(m_EditorScene);
            collectScene(m_UndoManager.GetPendingSceneSnapshot().get());
            for (const auto& command : m_UndoManager.GetSceneUndoStack())
            {
                collectScene(command.Before.get());
                collectScene(command.After.get());
            }
            for (const auto& command : m_UndoManager.GetSceneRedoStack())
            {
                collectScene(command.Before.get());
                collectScene(command.After.get());
            }
            domain(ImageReferenceDomain::ScenesAndSceneHistory, ImageReferenceCoverage::Verified,
                "active/edit scenes and pending/undo/redo snapshots collected");
            for (const auto* inspector : m_InspectorPanels)
                if (inspector) for (auto document : inspector->GetMaterialAuditDocuments()) append(std::move(document));
            if (m_MaterialGraphPanel) append(m_MaterialGraphPanel->GetImageReferenceAuditDocument());
            if (!m_SavedSceneSnapshot.empty()) append(m_SavedSceneSnapshot);
            if (const auto* animatorPanel = m_AnimatorEditorService.GetPanel())
                for (auto document : animatorPanel->GetImageReferenceAuditDocuments()) append(std::move(document));
            domain(ImageReferenceDomain::MaterialEditors, ImageReferenceCoverage::Verified,
                "Inspector and material graph buffers/history collected");
            const auto reasonsBeforeHistory = context.ProtectedReasons.size();
            m_AssetUndoManager.CollectImageAuditReferences(context.ReferenceDocuments, context.ProtectedReasons);
            if (!AssetDatabase::GetAssetQuarantineRecords().empty())
                context.ProtectedReasons.push_back("quarantine restore records may retain asset references; restore or review them first");
            bytes = 0;
            for (const auto& document : context.ReferenceDocuments) bytes += document.size();
            const auto& project = m_ProjectSettings.Data();
            append(nlohmann::json::array({project.StartScenePath, project.StartSceneGuid}).dump());
            if (m_BuildSettingsPanel)
            {
                context.IncludedAssetPaths = m_BuildSettingsPanel->GetAuditIncludedAssets();
                nlohmann::json included = nlohmann::json::array();
                for (const auto& path : context.IncludedAssetPaths) included.push_back(path.generic_string());
                append(included.dump());
            }
            domain(ImageReferenceDomain::AssetHistory,
                context.ProtectedReasons.size() == reasonsBeforeHistory ? ImageReferenceCoverage::Verified : ImageReferenceCoverage::Blocked,
                context.ProtectedReasons.size() == reasonsBeforeHistory ? "registered file history collected" : "opaque or unresolved history entries");
            const bool runtimeActive = ScriptEngine::IsRunning() || (m_ActiveScene && m_ActiveScene->GetState() != SceneState::Edit);
            domain(ImageReferenceDomain::RuntimeExecution, runtimeActive ? ImageReferenceCoverage::Blocked : ImageReferenceCoverage::Verified,
                runtimeActive ? "Play/Pause or script execution is active" : "runtime execution stopped");
            // 런타임이 멈췄다는 사실은 외부 코드가 파일을 참조하지 않는다는 증거가 아니다. 두 계약을 분리한다.
            const auto external = AssetDatabase::CollectExternalReferences();
            nlohmann::json externalDocuments = nlohmann::json::array();
            for (const auto& guid : external.Guids) externalDocuments.push_back(guid);
            for (const auto& path : external.Paths)
            {
                externalDocuments.push_back(path.generic_string());
                context.IncludedAssetPaths.push_back(path);
            }
            append(externalDocuments.dump());
            context.ProtectedReasons.insert(context.ProtectedReasons.end(), external.ProtectionReasons.begin(), external.ProtectionReasons.end());
            // 보관한 토큰만으로 등록 상태를 단정하지 않고 이번 수집에 실제 참여했는지 확인한다.
            const bool scriptProviderPresent = m_ScriptReferenceProvider &&
                std::find(external.ProviderTokens.begin(), external.ProviderTokens.end(), m_ScriptReferenceProvider) != external.ProviderTokens.end();
            domain(ImageReferenceDomain::ExternalConsumers,
                scriptProviderPresent && external.Complete ? ImageReferenceCoverage::Verified : ImageReferenceCoverage::Blocked,
                "registered providers revision " + std::to_string(external.Revision) +
                    (scriptProviderPresent ? "" : "; required script provider is missing"));
            const bool editorOperationActive = m_AssetPickerService.IsActive() ||
                (m_BuildSettingsPanel && m_BuildSettingsPanel->IsBuildActive());
            // 기본 창의 데이터 소유자를 대조한 결과다. 선택창 콜백과 빌드 작업은 별도 수명을 가지므로 완료 전 차단한다.
            domain(ImageReferenceDomain::OtherEditorDomains,
                editorOperationActive ? ImageReferenceCoverage::Blocked : ImageReferenceCoverage::Verified,
                editorOperationActive ? "asset picker or build operation is active" :
                    "built-in scene/Animator/settings buffers collected; view/history/browser panels borrow inspected data");
            auto current = std::make_shared<ExtractedImageAuditSnapshot>();
            auto report = ModelImporter::AuditExtractedImages(model, root, &context, current.get(), lease);
            if (recheck)
            {
                std::vector<std::string> diagnostics;
                if (!m_ExtractedImageAuditBaseline)
                    diagnostics.push_back("RECHECK BLOCKED: run Audit Extracted Images for this model first.");
                else
                {
                    std::vector<std::filesystem::path> candidates;
                    for (const auto& image : m_ExtractedImageAuditBaseline->Images)
                        if (image.ReviewCandidate) candidates.push_back(image.Path);
                    if (candidates.empty())
                        diagnostics.push_back("RECHECK PROTECTED: baseline has no review candidates. No files changed.");
                    else
                        ModelImporter::ValidateExtractedImageSelection(*m_ExtractedImageAuditBaseline, *current, candidates, diagnostics);
                }
                report.insert(report.begin(), diagnostics.begin(), diagnostics.end());
                // 재검사는 기준을 갱신하지 않는다. 변경된 결과를 재검사 한 번으로 승인하지 않기 위해서다.
            }
            else if (current->Complete)
                m_ExtractedImageAuditBaseline = std::move(current);
            return report;
        }
        catch (const std::exception& error)
        {
            return { "AUDIT BLOCKED: session reference collection failed: " + std::string(error.what()) + ". All files preserved." };
        }
    }

    bool EditorLayer::RefreshChangedTextures(const std::vector<std::filesystem::path>& paths)
    {
        std::vector<std::filesystem::path> textures;
        for (const auto& path : paths)
            if (AssetDatabase::GetAssetKind(path) == AssetKind::Texture) textures.push_back(path);
        if (textures.empty()) return true;
        if (std::any_of(m_InspectorPanels.begin(), m_InspectorPanels.end(),
            [](auto* panel) { return panel && panel->HasPendingMaterialEdits(); }))
        {
            ConsoleLog::Warning("Texture refresh deferred: pending Material Inspector edits. Retry Reimport after saving.");
            return false;
        }
        const auto changed = [&](const std::string& path)
        {
            if (path.empty()) return false;
            for (const auto& texture : textures)
            {
                std::error_code error;
                // 삭제된 파일도 식별해야 한다. equivalent만 쓰면 두 파일 중 하나가 없어질 때 놓친다.
                auto left = std::filesystem::weakly_canonical(path, error);
                if (error) continue;
                auto right = std::filesystem::weakly_canonical(texture, error);
                if (!error && _wcsicmp(left.c_str(), right.c_str()) == 0) return true;
            }
            return false;
        };
        std::vector<std::string> affected;
        for (const auto& path : AssetDatabase::GetAssetPaths(AssetKind::Material))
        {
            try
            {
                MaterialAsset material;
                if (!material.LoadFromFile(path, false)) continue;
                bool usesTexture = changed(material.AlbedoTexturePath) || changed(material.NormalTexturePath);
                for (const auto& [name, value] : material.ShaderProperties)
                    if (value.Type == ShaderPropertyType::Texture2D && changed(value.TexturePath)) usesTexture = true;
                if (usesTexture) affected.push_back(path.string());
            }
            catch (const std::exception& error)
            {
                ConsoleLog::Warning("Texture dependency scan skipped material: " + path.string() + ": " + error.what());
            }
        }
        std::vector<MeshComponent*> directTargets;
        std::vector<TextureReloadRequest> directRequests;
        const std::array<Scene*, 2> scenes{ m_ActiveScene, m_EditorScene };
        for (size_t i = 0; i < scenes.size(); ++i)
        {
            if (!scenes[i] || (i == 1 && scenes[i] == scenes[0])) continue;
            auto meshes = scenes[i]->GetRegistry().view<MeshComponent>();
            for (auto entity : meshes)
            {
                auto& mesh = meshes.get<MeshComponent>(entity);
                std::string source = mesh.AlbedoPath;
                if (!mesh.AlbedoAssetGuid.empty())
                {
                    const auto resolved = AssetDatabase::GetPathFromGuid(mesh.AlbedoAssetGuid);
                    if (!resolved.empty()) source = resolved.string();
                }
                if (source.empty() && mesh.AlbedoMap) source = mesh.AlbedoMap->GetSourcePath();
                if (!changed(source)) continue;
                directTargets.push_back(&mesh);
                directRequests.push_back({ source, mesh.AlbedoMap ? mesh.AlbedoMap->GetCreateOptions() : TextureCreateOptions{} });
            }
        }
        if (affected.empty() && directRequests.empty()) return true;
        std::vector<std::shared_ptr<Texture2D>> prepared;
        // GPU 준비와 캐시 교체가 성공하기 전에는 ECS의 기존 shared_ptr를 건드리지 않는다.
        // 편집 씬도 함께 교체하므로 Stop 후 이전 이미지가 되살아나지 않는다.
        if (!RefreshReimportedMaterials(affected, directRequests, &prepared)) return false;
        for (size_t i = 0; i < directTargets.size(); ++i)
            directTargets[i]->AlbedoMap = std::move(prepared[i]);
        return true;
    }

    bool EditorLayer::ApplyMaterialBindingToScenes(const AssetUndoManager::MaterialBindingChange& change, bool undo)
    {
        const auto& expectedPath = undo ? change.AfterPath : change.BeforePath;
        const auto& replacementPath = undo ? change.BeforePath : change.AfterPath;
        const auto& expectedGuid = undo ? change.AfterGuid : change.BeforeGuid;
        const auto& replacementGuid = undo ? change.BeforeGuid : change.AfterGuid;
        // 자동 연결을 유일하게 찾지 못한 경우 None이나 사용자 지정 슬롯을 추측해서 바꾸지 않는다.
        if (change.BeforePath.empty()) return true;
        try
        {
            for (auto* inspector : m_InspectorPanels)
                if (inspector && inspector->HasPendingMaterialEdits()) return false;
            std::ifstream modelMetadata(AssetDatabase::GetMetaPath(change.ModelPath));
            nlohmann::json modelIdentity; modelMetadata >> modelIdentity;
            if (change.ModelGuid.empty() || modelIdentity.value("guid", std::string{}) != change.ModelGuid) return false;
            const auto samePath = [](const std::string& a, const std::string& b) {
                if (a.empty() || b.empty()) return false;
                std::error_code error;
                return std::filesystem::equivalent(a, b, error) && !error;
            };
            const auto matches = [&](const std::string& guid, const std::string& path) {
                if (!expectedGuid.empty() && !guid.empty()) return guid == expectedGuid;
                return samePath(path, expectedPath);
            };
            MaterialAsset material;
            if (!material.LoadFromFile(replacementPath, false)) return false;
            MaterialAsset expectedMaterial;
            if (!expectedMaterial.LoadFromFile(expectedPath, false)) return false;
            const auto expectedValues = expectedMaterial.ToJson(false);
            std::ifstream metadata(AssetDatabase::GetMetaPath(replacementPath));
            nlohmann::json identity; metadata >> identity;
            if (replacementGuid.empty() || identity.value("guid", std::string{}) != replacementGuid) return false;
            std::ifstream previousMetadata(AssetDatabase::GetMetaPath(expectedPath));
            nlohmann::json previousIdentity; previousMetadata >> previousIdentity;
            if (expectedGuid.empty() || previousIdentity.value("guid", std::string{}) != expectedGuid) return false;

            struct Pending { MeshComponent* Target; MeshComponent Value; };
            std::vector<Pending> pending;
            const std::array<Scene*, 2> scenes{m_ActiveScene, m_EditorScene};
            for (size_t sceneIndex = 0; sceneIndex < scenes.size(); ++sceneIndex)
            {
                auto* scene = scenes[sceneIndex];
                if (!scene || (sceneIndex == 1 && scene == scenes[0])) continue;
                auto view = scene->GetRegistry().view<MeshComponent>();
                for (auto entity : view)
                {
                    auto& mesh = view.get<MeshComponent>(entity);
                    if (!mesh.MeshData || !mesh.MeshData->ImportedMaterial) continue;
                    const auto& source = *mesh.MeshData->ImportedMaterial;
                    if (source.SourceIndex != change.SourceSlot || source.Name != change.SourceName ||
                        !samePath(source.ModelPath, change.ModelPath)) continue;
                    const bool primary = matches(mesh.MaterialAssetGuid, mesh.MaterialPath);
                    // 현재 단일 구간 렌더링은 주 참조와 slot 0이 같은 대상이다. 둘이 다르면 개별 편집으로 보고 보호한다.
                    if (!primary || (!mesh.MaterialSlots.empty() &&
                        !matches(mesh.MaterialSlots[0].MaterialAssetGuid, mesh.MaterialSlots[0].MaterialPath))) continue;
                    // 같은 에셋을 참조해도 인스턴스에서 바꾼 속성은 덮어쓰지 않는다. 임포트 이력은 비교에서 제외한다.
                    if (!mesh.Material || mesh.Material->ToJson(false) != expectedValues ||
                        (!mesh.MaterialSlots.empty() && (!mesh.MaterialSlots[0].Material ||
                            mesh.MaterialSlots[0].Material->ToJson(false) != expectedValues))) continue;
                    MeshComponent next = mesh;
                    next.Material = std::make_shared<MaterialAsset>(material);
                    next.MaterialPath = replacementPath;
                    next.MaterialAssetGuid = replacementGuid;
                    next.MaterialMissing = false;
                    if (!next.MaterialSlots.empty())
                    {
                        auto& slot = next.MaterialSlots[0];
                        slot.Material = std::make_shared<MaterialAsset>(material);
                        slot.MaterialPath = replacementPath;
                        slot.MaterialAssetGuid = replacementGuid;
                        slot.Missing = false;
                    }
                    pending.push_back({&mesh, std::move(next)});
                }
            }
            if (pending.empty()) return true;
            if (!Renderer3D::PrepareReimportedMaterialResources({material})) return false;
            // 모든 할당과 GPU 준비가 끝난 뒤 참조만 교체한다. 실패 중간에 한 씬만 바뀌는 것을 막는다.
            for (auto& update : pending)
            {
                auto& target = *update.Target;
                target.Material.swap(update.Value.Material);
                target.MaterialPath.swap(update.Value.MaterialPath);
                target.MaterialAssetGuid.swap(update.Value.MaterialAssetGuid);
                target.MaterialMissing = update.Value.MaterialMissing;
                target.MaterialSlots.swap(update.Value.MaterialSlots);
            }
            return true;
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Scene material binding preparation failed: " + std::string(error.what()));
            return false;
        }
    }

    bool EditorLayer::RefreshReimportedMaterials(const std::vector<std::string>& paths,
        const std::vector<TextureReloadRequest>& directTextures,
        std::vector<std::shared_ptr<Texture2D>>* preparedDirectTextures)
    {
        const auto blockPreviews = [&](bool blocked)
        {
            // 창이 아니라 편집 세션이 실패 상태를 소유해야 새 창에서도 잘못된 프리뷰를 다시 만들지 않는다.
            for (const auto& path : paths)
            {
                if (blocked) m_BlockedMaterialPreviewPaths.insert(path);
                else m_BlockedMaterialPreviewPaths.erase(path);
            }
            for (auto* browser : m_AssetBrowserPanels)
                if (browser) browser->SetMaterialRefreshBlocked(paths, blocked);
        };
        std::vector<MaterialAsset> materials;
        try
        {
            materials.reserve(paths.size());
            for (const auto& path : paths)
            {
                MaterialAsset material;
                if (!material.LoadFromFile(path, false))
                    throw std::runtime_error("Cannot read reimported material: " + path);
                materials.push_back(std::move(material));
            }
        }
        catch (const std::exception& error)
        {
            ConsoleLog::Error("Material display update cancelled: " + std::string(error.what()));
            blockPreviews(true);
            return false;
        }
        if (!Renderer3D::PrepareReimportedMaterialResources(materials, directTextures, preparedDirectTextures))
        {
            blockPreviews(true);
            return false;
        }
        blockPreviews(false);
        for (size_t i = 0; i < paths.size(); ++i) RefreshMaterialAssetReferences(paths[i], &materials[i]);
        for (auto* inspector : m_InspectorPanels)
            if (inspector)
                for (const auto& path : paths) inspector->NotifyMaterialReimported(path);
        for (auto* browser : m_AssetBrowserPanels)
            if (browser) browser->RefreshReimportPreviews();
        return true;
    }

    void EditorLayer::RefreshMaterialAssetReferences(const std::filesystem::path& materialPath, const MaterialAsset* prepared)
    {
        if ((!m_ActiveScene && !m_EditorScene) || materialPath.empty())
            return;

        MaterialAsset latestMaterial;
        if (prepared) latestMaterial = *prepared;
        else if (!latestMaterial.LoadFromFile(materialPath, false))
            return;

        const std::string materialGuid = AssetDatabase::GetGuidFromPath(materialPath);
        const std::string materialPathText = materialPath.string();

        const auto matches = [&](const std::string& guid, const std::string& path)
        {
            // GUID가 있으면 경로보다 우선한다. 삭제 후 같은 경로에 만든 다른 에셋을 잘못 연결하지 않는다.
            if (!guid.empty() && !materialGuid.empty()) return guid == materialGuid;
            if (path.empty()) return false;
            std::error_code error;
            return std::filesystem::equivalent(path, materialPath, error) && !error;
        };

        // Play의 복사본만 갱신하면 Stop 시 보관된 편집 씬의 옛 재질이 다시 나타난다.
        // 저장된 에셋 변경만 양쪽에 적용하고, 실행 중 바뀐 Transform/컴포넌트는 복사하지 않는다.
        const std::array<Scene*, 2> scenes{ m_ActiveScene, m_EditorScene };
        for (size_t sceneIndex = 0; sceneIndex < scenes.size(); ++sceneIndex)
        {
            Scene* scene = scenes[sceneIndex];
            if (!scene || (sceneIndex == 1 && scene == scenes[0])) continue;
            auto view = scene->GetRegistry().view<MeshComponent>();
            for (auto entityID : view)
            {
                auto& mesh = view.get<MeshComponent>(entityID);
                if (matches(mesh.MaterialAssetGuid, mesh.MaterialPath))
                {
                    mesh.Material = std::make_shared<MaterialAsset>(latestMaterial);
                    mesh.MaterialPath = materialPathText;
                    mesh.MaterialAssetGuid = materialGuid;
                    mesh.MaterialMissing = false;
                }
                for (auto& slot : mesh.MaterialSlots)
                {
                    if (matches(slot.MaterialAssetGuid, slot.MaterialPath))
                    {
                        // 서로 다른 씬의 가변 Material 인스턴스를 공유하지 않는다.
                        slot.Material = std::make_shared<MaterialAsset>(latestMaterial);
                        slot.MaterialPath = materialPathText;
                        slot.MaterialAssetGuid = materialGuid;
                        slot.Missing = false;
                    }
                }
            }
        }

    }

    Entity EditorLayer::PickSceneEntityAt(float mouseX, float mouseY) const
    {
        if (!m_Framebuffer || !m_ActiveScene)
            return {};

        for (UI::ImageWidget* viewportWidget : m_ViewportWidgets)
        {
            if (!viewportWidget || !viewportWidget->IsVisible())
                continue;

            auto vpPos = viewportWidget->GetCalculatedPosition();
            auto vpSize = viewportWidget->GetCalculatedSize();
            if (vpSize.x <= 0.0f || vpSize.y <= 0.0f)
                continue;

            const bool insideViewport =
                mouseX >= vpPos.x && mouseX <= vpPos.x + vpSize.x &&
                mouseY >= vpPos.y && mouseY <= vpPos.y + vpSize.y;
            if (!insideViewport)
                continue;

            float localX = mouseX - vpPos.x;
            float localY = mouseY - vpPos.y;
            const auto& spec = m_Framebuffer->GetSpecification();
            uint32_t pixelX = (uint32_t)((localX / vpSize.x) * (float)spec.Width);
            uint32_t pixelY = (uint32_t)((localY / vpSize.y) * (float)spec.Height);
            pixelX = (std::min)(pixelX, spec.Width - 1);
            pixelY = (std::min)(pixelY, spec.Height - 1);

            // 화면에 보이는 위치는 UI 좌표이고, 실제 선택은 피킹 버퍼의 엔티티 ID로 판단한다.
            // 그래서 빈 공간이나 MeshComponent가 없는 대상은 이후 단계에서 자연스럽게 걸러진다.
            int pixelData = m_Framebuffer->ReadPixel(pixelX, pixelY);
            if (pixelData >= 0 && m_ActiveScene->GetRegistry().valid((entt::entity)pixelData))
                return Entity{ (entt::entity)pixelData, m_ActiveScene };
        }

        return {};
    }

    void EditorLayer::HandleAssetDropped(const std::string& filepath, const std::string& assetType, float mouseX, float mouseY)
    {
        if (!m_HierarchyPanel)
            return;

        auto [fallbackMouseX, fallbackMouseY] = CCEngine::Application::Get()->GetWindow().GetMousePosition();
        if (mouseX <= 0.0f && mouseY <= 0.0f)
        {
            mouseX = fallbackMouseX;
            mouseY = fallbackMouseY;
        }

        UI::AnimatorGraphPanel* animatorGraph = m_AnimatorEditorService.GetPanel();
        if (animatorGraph && animatorGraph->TryAcceptAssetDrop(filepath, assetType, mouseX, mouseY))
            return;

        if (assetType == "texture")
        {
            for (UI::InspectorPanel* inspector : m_InspectorPanels)
            {
                if (!inspector || !inspector->IsVisible())
                    continue;

                if (inspector->IsAlbedoTextureSlotPoint(mouseX, mouseY))
                {
                    if (!ApplyTextureAssetToEntity(inspector->GetSelectedEntity(), filepath))
                        ConsoleLog::Warning("Texture drop ignored: selected object has no Mesh Renderer.");
                    return;
                }
            }

            Entity target = PickSceneEntityAt(mouseX, mouseY);
            if (target)
            {
                if (!ApplyTextureAssetToEntity(target, filepath))
                    ConsoleLog::Warning("Texture drop ignored: target has no Mesh Renderer.");
                return;
            }

            return;
        }

        if (assetType == "material")
        {
            for (UI::InspectorPanel* inspector : m_InspectorPanels)
            {
                if (!inspector || !inspector->IsVisible())
                    continue;

                if (inspector->IsMaterialSlotPoint(mouseX, mouseY))
                {
                    if (!ApplyMaterialAssetToEntity(inspector->GetSelectedEntity(), filepath))
                        ConsoleLog::Warning("Material drop ignored: selected object has no Mesh Renderer.");
                    return;
                }
            }

            Entity target = PickSceneEntityAt(mouseX, mouseY);
            if (target)
            {
                if (!ApplyMaterialAssetToEntity(target, filepath))
                    ConsoleLog::Warning("Material drop ignored: target has no Mesh Renderer.");
                return;
            }

            return;
        }

        if (assetType == "animatorcontroller")
        {
            for (UI::InspectorPanel* inspector : m_InspectorPanels)
            {
                if (!inspector || !inspector->IsVisible() || !inspector->IsPointInside(mouseX, mouseY))
                    continue;

                Entity selected = inspector->GetSelectedEntity();
                if (!AssignAnimatorControllerToEntity(selected, filepath, false))
                {
                    ConsoleLog::Warning("Animator controller drop ignored: selected object has no Animator.");
                    return;
                }
                return;
            }

            return;
        }

        bool sceneModelDrop = false;
        if (assetType == "model" && m_RootUI)
        {
            // 빈 씬 영역에도 모델을 놓을 수 있어야 한다. 엔티티 피킹 결과 대신
            // 최상위 UI를 검사해 다른 창 뒤에 가려진 뷰포트로 드롭되는 것을 막는다.
            const auto hitTest = [&](auto&& self, UI::Widget* widget) -> UI::Widget*
            {
                if (!widget || !widget->IsVisible() || !widget->IsPointInside(mouseX, mouseY)) return nullptr;
                const auto& children = widget->GetChildren();
                for (auto it = children.rbegin(); it != children.rend(); ++it)
                    if (auto* hit = self(self, *it)) return hit;
                return widget;
            };
            auto* hit = hitTest(hitTest, m_RootUI);
            sceneModelDrop = hit && std::find(m_ViewportWidgets.begin(), m_ViewportWidgets.end(), hit) != m_ViewportWidgets.end();
        }
        if (!m_HierarchyPanel->IsPointInside(mouseX, mouseY) && !sceneModelDrop)
            return;

        if (assetType == "scene")
        {
            LoadSceneAdditive(filepath);
        }
        else if (assetType == "prefab")
        {
            InstantiatePrefab(filepath);
        }
        else if (assetType == "model")
        {
            ImportModelAsset(filepath);
        }
    }

    UI::AssetBrowserPanel* EditorLayer::FindAssetBrowserAt(float mouseX, float mouseY) const
    {
        for (auto it = m_AssetBrowserPanels.rbegin(); it != m_AssetBrowserPanels.rend(); ++it)
        {
            UI::AssetBrowserPanel* browser = *it;
            if (!browser || !browser->IsVisible())
                continue;

            if (!browser->IsPointInside(mouseX, mouseY))
                continue;

            if (browser->IsMouseBlockedByWidgetAbove(mouseX, mouseY))
                continue;

            return browser;
        }

        return nullptr;
    }

    void EditorLayer::RememberActiveAssetBrowserFromMouse(float mouseX, float mouseY)
    {
        if (UI::AssetBrowserPanel* browser = FindAssetBrowserAt(mouseX, mouseY))
        {
            // Edit 메뉴를 누르는 순간 마우스는 메뉴 위에 있으므로, 마지막으로 직접 조작한 에셋 창을 따로 기억한다.
            // 이 포인터는 파일 작업 Undo/Redo의 컨텍스트 역할만 하고, 실제 파일 이동은 AssetBrowserPanel 내부에서 처리한다.
            m_ActiveAssetBrowserPanel = browser;
        }
    }

    bool EditorLayer::TryUndoAssetOperation()
    {
        if (m_ActiveAssetBrowserPanel && m_ActiveAssetBrowserPanel->IsVisible() &&
            m_ActiveAssetBrowserPanel->CanUndoAssetOperation())
        {
            return m_ActiveAssetBrowserPanel->RequestAssetUndo();
        }

        auto& window = CCEngine::Application::Get()->GetWindow();
        auto [mouseX, mouseY] = window.GetMousePosition();
        if (UI::AssetBrowserPanel* browser = FindAssetBrowserAt(mouseX, mouseY))
        {
            m_ActiveAssetBrowserPanel = browser;
            if (browser->CanUndoAssetOperation())
                return browser->RequestAssetUndo();
        }

        return false;
    }

    bool EditorLayer::TryRedoAssetOperation()
    {
        if (m_ActiveAssetBrowserPanel && m_ActiveAssetBrowserPanel->IsVisible() &&
            m_ActiveAssetBrowserPanel->CanRedoAssetOperation())
        {
            return m_ActiveAssetBrowserPanel->RequestAssetRedo();
        }

        auto& window = CCEngine::Application::Get()->GetWindow();
        auto [mouseX, mouseY] = window.GetMousePosition();
        if (UI::AssetBrowserPanel* browser = FindAssetBrowserAt(mouseX, mouseY))
        {
            m_ActiveAssetBrowserPanel = browser;
            if (browser->CanRedoAssetOperation())
                return browser->RequestAssetRedo();
        }

        return false;
    }

    void EditorLayer::UpdateGameKeyboardTarget()
    {
        auto* app = Application::Get();
        if (IsInPlayMode())
        {
            for (auto* image : m_GameViewWidgets)
            {
                if (!UI::Widget::IsKeyboardFocusOwner(image))
                    continue;
                UI::Widget* root = image;
                bool visible = true;
                for (UI::Widget* widget = image; widget; widget = widget->GetParent())
                {
                    visible = visible && widget->IsVisible();
                    root = widget;
                }
                if (!visible) continue;
                Window* owner = app->GetWindow().GetRootUI() == root ? &app->GetWindow() : nullptr;
                for (auto* window : app->GetSecondaryWindows())
                    if (window && window->GetRootUI() == root) owner = window;
                if (!owner) continue;
                GameKeyboardInput::SetTarget(owner, [image]()
                {
                    if (!UI::Widget::IsKeyboardFocusOwner(image)) return false;
                    for (UI::Widget* widget = image; widget; widget = widget->GetParent())
                        if (!widget->IsVisible()) return false;
                    return true;
                });
                return;
            }
        }
        GameKeyboardInput::SetTarget(nullptr);
    }

    void EditorLayer::HandleShortcuts()
    {
        bool isRightMouseDown = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        bool isCtrlPressed = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        bool isShiftPressed = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        bool isSPressedNow = (GetAsyncKeyState('S') & 0x8000) != 0;
        static bool s_IsOPressedLastFrame = false;
        static bool s_IsDPressedLastFrame = false;
        static bool s_IsFPressedLastFrame = false;
        static bool s_IsXPressedLastFrame = false;
        static bool s_IsVPressedLastFrame = false;
        bool isOPressedNow = (GetAsyncKeyState('O') & 0x8000) != 0;
        bool isDPressedNow = (GetAsyncKeyState('D') & 0x8000) != 0;
        bool isFPressedNow = (GetAsyncKeyState('F') & 0x8000) != 0;
        bool isXPressedNow = (GetAsyncKeyState('X') & 0x8000) != 0;
        bool isVPressedNow = (GetAsyncKeyState('V') & 0x8000) != 0;

        if (GameKeyboardInput::AcceptsInput())
        {
            s_IsOPressedLastFrame = isOPressedNow;
            s_IsDPressedLastFrame = isDPressedNow;
            s_IsFPressedLastFrame = isFPressedNow;
            s_IsXPressedLastFrame = isXPressedNow;
            s_IsVPressedLastFrame = isVPressedNow;
            m_IsSPressedLastFrame = isSPressedNow;
            return;
        }

        if (!isRightMouseDown)
        {
            bool toolChanged = false;
            const GizmoMode previousMode = m_GizmoSystem.GetMode();

            if (!isCtrlPressed && isXPressedNow && !s_IsXPressedLastFrame)
            {
                m_GizmoSystem.ToggleSpace();
                toolChanged = true;
            }

            if (!isCtrlPressed && isVPressedNow && !s_IsVPressedLastFrame)
            {
                m_GizmoSystem.TogglePivotMode();
                toolChanged = true;
            }

            if (!isCtrlPressed && isFPressedNow && !s_IsFPressedLastFrame)
                FrameSelectedEntity();

            if (GetAsyncKeyState(VK_ESCAPE) & 0x8000)
            {
                for (UI::HierarchyPanel* hierarchy : m_HierarchyPanels)
                {
                    if (hierarchy)
                        hierarchy->ClearSelection();
                }
            }

            if (toolChanged)
            {
                UpdateSceneToolButtons();
                if (previousMode != m_GizmoSystem.GetMode())
                    RefreshColliderEditInspectors();
            }
        }

        if (isSPressedNow && !m_IsSPressedLastFrame)
        {
            if (isCtrlPressed && isShiftPressed) SaveSceneAs();
            else if (isCtrlPressed && !isShiftPressed) SaveScene();
        }

        if (isCtrlPressed && isDPressedNow && !s_IsDPressedLastFrame)
        {
            DuplicateSelectedObject();
        }
        if (isCtrlPressed && isOPressedNow && !s_IsOPressedLastFrame) OpenScene();
        s_IsOPressedLastFrame = isOPressedNow;
        s_IsDPressedLastFrame = isDPressedNow;
        s_IsFPressedLastFrame = isFPressedNow;
        s_IsXPressedLastFrame = isXPressedNow;
        s_IsVPressedLastFrame = isVPressedNow;
        m_IsSPressedLastFrame = isSPressedNow;
    }

    bool EditorLayer::HandleGlobalKeyPressed(KeyPressedEvent& e)
    {
        if (GameKeyboardInput::AcceptsInput())
            return true;
        if (!e.IsControlDown() && m_ViewportWidget)
        {
            auto [mouseX, mouseY] = Application::Get()->GetWindow().GetMousePosition();
            const bool viewportShortcut = m_ViewportWidget->IsPointInside(mouseX, mouseY) &&
                (GetAsyncKeyState(VK_RBUTTON) & 0x8000) == 0;
            if (viewportShortcut)
            {
                const GizmoMode previousMode = m_GizmoSystem.GetMode();
                bool handled = true;
                switch (e.GetKeyCode())
                {
                    case 'Q': m_GizmoSystem.SetMode(GizmoMode::None); break;
                    case 'W': m_GizmoSystem.SetMode(GizmoMode::Translate); break;
                    case 'E': m_GizmoSystem.SetMode(GizmoMode::Rotate); break;
                    case 'R': m_GizmoSystem.SetMode(GizmoMode::Scale); break;
                    case 'S':
                        if (!e.IsRepeat())
                            m_GizmoSystem.ToggleSnapping();
                        break;
                    default: handled = false; break;
                }

                if (handled)
                {
                    UpdateSceneToolButtons();
                    if (previousMode != m_GizmoSystem.GetMode() || e.GetKeyCode() == 'S')
                        RefreshColliderEditInspectors();
                    e.Handled = true;
                    return true;
                }
            }
        }

        if (!e.IsControlDown() || (e.GetKeyCode() != 'Z' && e.GetKeyCode() != 'Y'))
            return false;

        const bool redo = e.GetKeyCode() == 'Y' || (e.GetKeyCode() == 'Z' && e.IsShiftDown());
        UI::AnimatorGraphPanel* animatorGraph = m_AnimatorEditorService.GetPanel();
        bool animatorGraphOwnsShortcut = false;
        if (animatorGraph && animatorGraph->IsVisible())
        {
            auto [mouseX, mouseY] = Application::Get()->GetWindow().GetMousePosition();
            animatorGraphOwnsShortcut = UI::Widget::IsKeyboardFocusOwner(animatorGraph) ||
                animatorGraph->IsPointInside(mouseX, mouseY);
        }

        // 빠른 키 조합은 다음 프레임 전에 키가 풀릴 수 있다. WM_KEYDOWN 이벤트에서 바로 처리해야
        // 실제 입력과 자동 입력 모두 같은 Undo 한 번으로 정확히 기록된다.
        if (animatorGraphOwnsShortcut)
        {
            if (redo)
                animatorGraph->RequestRedoShortcut();
            else
                animatorGraph->RequestUndoShortcut();
        }
        else if (redo)
        {
            if (!TryRedoAssetOperation())
                m_UndoManager.Redo();
        }
        else if (!TryUndoAssetOperation())
        {
            m_UndoManager.Undo();
        }

        e.Handled = true;
        return true;
    }


    void EditorLayer::RebuildHistoryPanel()
    {
        // UndoStack + RedoStack을 합쳐 포토샵/유니티식 History 목록으로 다시 그린다.
        // UndoStack 크기가 현재 적용된 작업 위치이며, 해당 항목을 활성 표시한다.
        m_HistoryPanelDirty = false;
        if (m_HistoryContentPanels.empty())
            return;

        const auto& transformUndoStack = m_UndoManager.GetTransformUndoStack();
        const auto& transformRedoStack = m_UndoManager.GetTransformRedoStack();
        const auto& sceneUndoStack = m_UndoManager.GetSceneUndoStack();
        const auto& sceneRedoStack = m_UndoManager.GetSceneRedoStack();

        UI::AssetBrowserPanel* assetHistoryBrowser = nullptr;
        std::vector<std::string> assetHistoryLabels;
        for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
        {
            if (!browser)
                continue;

            std::vector<std::string> labels = browser->GetAssetHistoryLabels();
            if (!labels.empty())
            {
                assetHistoryBrowser = browser;
                assetHistoryLabels = std::move(labels);
                break;
            }
        }

        std::string historySignature;
        if (assetHistoryBrowser && !assetHistoryLabels.empty())
        {
            historySignature = "asset:" + std::to_string(assetHistoryBrowser->GetAppliedAssetHistoryCount()) + ":";
            for (const std::string& label : assetHistoryLabels)
                historySignature += label + "|";
        }
        else if (transformUndoStack.empty() && transformRedoStack.empty() &&
            (!sceneUndoStack.empty() || !sceneRedoStack.empty()))
        {
            historySignature = "scene:" + std::to_string(sceneUndoStack.size()) + ":" + std::to_string(sceneRedoStack.size()) + ":";
            for (const auto& command : sceneUndoStack)
                historySignature += command.Label + "|";
            for (const auto& command : sceneRedoStack)
                historySignature += command.Label + "|";
        }
        else
        {
            historySignature = "transform:" + std::to_string(transformUndoStack.size()) + ":" + std::to_string(transformRedoStack.size()) + ":";
            for (const auto& command : transformUndoStack)
                historySignature += command.EntityPath.empty() ? "Entity|" : command.EntityPath.back() + "|";
            for (const auto& command : transformRedoStack)
                historySignature += command.EntityPath.empty() ? "Entity|" : command.EntityPath.back() + "|";
        }
        historySignature += "panels:" + std::to_string(m_HistoryContentPanels.size());

        if (historySignature == m_LastHistoryPanelSignature)
            return;
        m_LastHistoryPanelSignature = historySignature;

        for (UI::Panel* historyContent : m_HistoryContentPanels)
        {
            if (!historyContent)
                continue;

            historyContent->ClearChildren();

        if (assetHistoryBrowser && !assetHistoryLabels.empty())
        {
            size_t appliedCount = assetHistoryBrowser->GetAppliedAssetHistoryCount();
            float itemHeight = 24.0f;

            auto createAssetHistoryButton = [&](size_t stateIndex, const std::string& text)
            {
                // 에셋 히스토리는 씬 오브젝트가 아니라 디스크 파일 상태를 움직인다.
                // 실제 스택은 공용 AssetUndoManager에 있고, 브라우저는 새로고침 컨텍스트만 제공한다.
                UI::Button* button = new UI::Button("HistoryItem", text);
                button->SetAnchorMin(0.0f, 0.0f);
                button->SetAnchorMax(1.0f, 0.0f);
                button->SetOffsetMin(0.0f, (float)stateIndex * itemHeight);
                button->SetOffsetMax(0.0f, ((float)stateIndex + 1.0f) * itemHeight);
                button->SetNormalColor({ 0.14f, 0.14f, 0.15f, 1.0f });
                button->SetHoverColor({ 0.22f, 0.22f, 0.24f, 1.0f });
                button->SetClickColor({ 0.10f, 0.10f, 0.11f, 1.0f });
                button->SetActive(stateIndex == appliedCount);
                button->SetOnClick([assetHistoryBrowser, stateIndex]() { assetHistoryBrowser->SeekAssetHistory(stateIndex); });
                historyContent->AddChild(button);
            };

            createAssetHistoryButton(0, "Asset Start");
            for (size_t i = 0; i < assetHistoryLabels.size(); ++i)
                createAssetHistoryButton(i + 1, std::to_string(i + 1) + ". " + assetHistoryLabels[i]);

            continue;
        }

        if (transformUndoStack.empty() && transformRedoStack.empty() &&
            (!sceneUndoStack.empty() || !sceneRedoStack.empty()))
        {
            std::vector<EditorUndoManager::SceneStructureCommand> history = sceneUndoStack;
            for (auto it = sceneRedoStack.rbegin(); it != sceneRedoStack.rend(); ++it)
                history.push_back(*it);

            size_t appliedCount = sceneUndoStack.size();
            float itemHeight = 24.0f;

            auto createSceneHistoryButton = [&](size_t stateIndex, const std::string& text)
            {
                UI::Button* button = new UI::Button("HistoryItem", text);
                button->SetAnchorMin(0.0f, 0.0f);
                button->SetAnchorMax(1.0f, 0.0f);
                button->SetOffsetMin(0.0f, (float)stateIndex * itemHeight);
                button->SetOffsetMax(0.0f, ((float)stateIndex + 1.0f) * itemHeight);
                button->SetNormalColor({ 0.14f, 0.14f, 0.15f, 1.0f });
                button->SetHoverColor({ 0.22f, 0.22f, 0.24f, 1.0f });
                button->SetClickColor({ 0.10f, 0.10f, 0.11f, 1.0f });
                button->SetActive(stateIndex == appliedCount);
                button->SetOnClick([this, stateIndex]() { m_UndoManager.SeekSceneHistory(stateIndex); });
                historyContent->AddChild(button);
            };

            createSceneHistoryButton(0, "Scene Start");
            for (size_t i = 0; i < history.size(); ++i)
            {
                std::string label = std::to_string(i + 1) + ". " + history[i].Label;
                createSceneHistoryButton(i + 1, label);
            }
            continue;
        }

        std::vector<EditorUndoManager::TransformUndoCommand> history = transformUndoStack;
        for (auto it = transformRedoStack.rbegin(); it != transformRedoStack.rend(); ++it)
            history.push_back(*it);

        size_t appliedCount = transformUndoStack.size();
        float itemHeight = 24.0f;

        auto createHistoryButton = [&](size_t stateIndex, const std::string& text)
        {
            // stateIndex는 "이 버튼을 눌렀을 때 적용되어 있어야 하는 작업 개수"다.
            // 0은 Scene Start, 1은 첫 작업 적용 후, 2는 두 번째 작업 적용 후를 뜻한다.
            UI::Button* button = new UI::Button("HistoryItem", text);
            button->SetAnchorMin(0.0f, 0.0f);
            button->SetAnchorMax(1.0f, 0.0f);
            button->SetOffsetMin(0.0f, (float)stateIndex * itemHeight);
            button->SetOffsetMax(0.0f, ((float)stateIndex + 1.0f) * itemHeight);
            button->SetNormalColor({ 0.14f, 0.14f, 0.15f, 1.0f });
            button->SetHoverColor({ 0.22f, 0.22f, 0.24f, 1.0f });
            button->SetClickColor({ 0.10f, 0.10f, 0.11f, 1.0f });
            button->SetActive(stateIndex == appliedCount);
            button->SetOnClick([this, stateIndex]() { m_UndoManager.SeekTransformHistory(stateIndex); });
            historyContent->AddChild(button);
        };

        createHistoryButton(0, "Scene Start");
        for (size_t i = 0; i < history.size(); ++i)
        {
            const EditorUndoManager::TransformUndoCommand& command = history[i];
            std::string actionName = "Transform";
            if (command.Before.Translation.x != command.After.Translation.x ||
                command.Before.Translation.y != command.After.Translation.y ||
                command.Before.Translation.z != command.After.Translation.z)
                actionName = "Move";
            else if (command.Before.Rotation.x != command.After.Rotation.x ||
                command.Before.Rotation.y != command.After.Rotation.y ||
                command.Before.Rotation.z != command.After.Rotation.z)
                actionName = "Rotate";
            else if (command.Before.Scale.x != command.After.Scale.x ||
                command.Before.Scale.y != command.After.Scale.y ||
                command.Before.Scale.z != command.After.Scale.z)
                actionName = "Scale";

            std::string entityName = "Entity";
            if (!command.EntityPath.empty())
                entityName = command.EntityPath.back();

            std::string label = std::to_string(i + 1) + ". " + actionName + " " + entityName;
            createHistoryButton(i + 1, label);
        }
        }
    }

    void EditorLayer::MarkHistoryPanelDirty()
    {
        m_HistoryPanelDirty = true;
    }

    void EditorLayer::OpenEditorWindow(int windowKind)
    {
        if (!m_RootUI)
            return;

        auto showHiddenWindow = [](auto& windows) -> bool
        {
            for (auto* window : windows)
            {
                if (window && !window->IsVisible())
                {
                    window->SetVisible(true);
                    window->BringToFront();
                    return true;
                }
            }
            return false;
        };

        auto configureFloatingWindow = [this](UI::WindowPanel* window, float x, float y, float width, float height)
        {
            window->SetAnchorMin(0.0f, 0.0f);
            window->SetAnchorMax(0.0f, 0.0f);
            window->SetOffsetMin(x, y);
            window->SetOffsetMax(x + width, y + height);
            m_RootUI->AddChild(window);
            window->BringToFront();
        };

        auto configureInspector = [this](UI::InspectorPanel* inspector)
        {
            inspector->SetSceneStructureChangeCallbacks(
                [this](const std::string& label) { m_UndoManager.BeginSceneStructureChange(label); },
                [this]() { m_UndoManager.CommitSceneStructureChange(); });
            inspector->SetAssetChangedCallback(
                [this](const std::filesystem::path& path, const std::string& type)
                {
                    if (type == "material")
                        RefreshMaterialAssetReferences(path);
                    QueueAssetReferenceValidation();
                });
            inspector->SetMaterialPreviewChangedCallback(
                [this](const std::filesystem::path& path, const MaterialAsset& material)
                {
                    ApplyMaterialAssetPreview(path, material);
                });
            inspector->SetMaterialPreviewCapturedCallback(
                [this](const std::filesystem::path& path, uint32_t width, uint32_t height, const std::vector<uint32_t>& pixels)
                {
                    for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
                    {
                        if (browser)
                            browser->ApplyMaterialPreviewCapture(path, width, height, pixels);
                    }
                });
            inspector->SetMaterialPreviewTextureReadyCallback(
                [this](const std::filesystem::path& path, RendererHandle texture)
                {
                    for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
                    {
                        if (browser)
                            browser->ApplyMaterialPreviewTexture(path, texture);
                    }
                });
            inspector->SetShaderEditorOpenCallback(
                [this](const std::filesystem::path& path)
                {
                    if (path.extension() == ".ccvshader")
                        OpenMaterialGraphEditorWindow(path);
                    else
                        OpenCodeAssetInExternalEditor(path);
                });
            inspector->SetAnimatorClipPickRequestedCallback(
                [this](Entity entity, int layerIndex, int stateIndex)
                {
                    BeginAnimatorClipPick(entity, layerIndex, stateIndex);
                });
            ConfigureColliderEditCallbacks(inspector);
            // 새 Inspector를 만들 때 현재 하이어라키 선택을 기본값으로 넣는다.
            // 단, Asset Browser에서 셰이더/머티리얼을 명시적으로 선택한 Inspector는
            // 매 프레임 하이어라키 선택으로 덮어쓰면 안 된다.
            if (m_HierarchyPanel && !inspector->HasSelectedAsset())
                inspector->SetSelectedEntity(m_HierarchyPanel->GetSelectedEntity());
            m_InspectorPanels.push_back(inspector);
        };

        auto configureAssetBrowser = [this](UI::AssetBrowserPanel* browser)
        {
            browser->SetAssetUndoManager(&m_AssetUndoManager);
            browser->SetExternalWatcherActive(m_AssetFileWatcher.IsRunning());
            browser->SetOnPrefabSelected([this](const std::string& path) { InstantiatePrefab(path); });
            browser->SetOnModelSelected([this](const std::string& path) { ImportModelAsset(path); });
            browser->SetOnMaterialBindingRequested([this](const std::string& path) { BeginMaterialBinding(path); });
            browser->SetOnSceneSelected([this](const std::string& path) { OpenScene(path); });
            browser->SetOnAssetSelected([this](const std::string& path, const std::string& type) { SelectAssetForInspection(path, type); });
            browser->SetOnCodeAssetOpened([this](const std::string& path)
                {
                    std::filesystem::path assetPath = path;
                    if (assetPath.extension() == ".ccvshader")
                        OpenMaterialGraphEditorWindow(assetPath);
                    else
                        OpenCodeAssetInExternalEditor(assetPath);
                });
            browser->SetOnAnimatorControllerOpened([this](const std::string& path)
                {
                    Entity selected = m_HierarchyPanel ? m_HierarchyPanel->GetSelectedEntity() : Entity{};
                    if (!AssignAnimatorControllerToEntity(selected, path, true))
                        SelectAssetForInspection(path, "animatorcontroller");
                });
            browser->SetOnAssetDropped([this](const std::string& path, const std::string& type, float x, float y) { HandleAssetDropped(path, type, x, y); });
            browser->SetOnAssetDatabaseChanged([this]()
                {
                    ClearMissingInspectorAssetSelections();
                    QueueAssetReferenceValidation();
                });
            browser->SetOnAssetHistoryChanged([this]() { MarkHistoryPanelDirty(); });
            browser->SetOnMaterialsReimported([this](const std::vector<std::string>& paths) { return RefreshReimportedMaterials(paths); });
            browser->SetOnTexturesReimported([this](const std::vector<std::filesystem::path>& paths) { return RefreshChangedTextures(paths); });
            browser->SetOnExtractedImagesAudit([this](const auto& model, const auto& root, bool recheck) { return AuditExtractedImages(model, root, recheck); });
            browser->SetOnExtractedImagesCleanup([this](const auto& model, const auto& root) { return CleanupExtractedImages(model, root); });
            browser->SetCanReimportMaterials([this]() {
                return std::none_of(m_InspectorPanels.begin(), m_InspectorPanels.end(),
                    [](auto* panel) { return panel && panel->HasPendingMaterialEdits(); });
            });
            browser->SetMaterialRefreshBlocked(std::vector<std::string>(
                m_BlockedMaterialPreviewPaths.begin(), m_BlockedMaterialPreviewPaths.end()), true);
            m_AssetBrowserPanels.push_back(browser);
        };

        switch (windowKind)
        {
            case 0:
            {
                if (showHiddenWindow(m_HierarchyPanels)) return;
                auto* hierarchy = new UI::HierarchyPanel("HierarchyExtra");
                hierarchy->SetContext(m_ActiveScene);
                hierarchy->Refresh();
                m_HierarchyPanels.push_back(hierarchy);
                configureFloatingWindow(hierarchy, 80.0f, 100.0f, 300.0f, 520.0f);
                break;
            }
            case 1:
            {
                if (showHiddenWindow(m_InspectorPanels)) return;
                auto* inspector = new UI::InspectorPanel("InspectorExtra", "Inspector");
                configureInspector(inspector);
                configureFloatingWindow(inspector, 920.0f, 100.0f, 320.0f, 520.0f);
                break;
            }
            case 2:
            {
                if (showHiddenWindow(m_ViewportWindows)) return;
                auto* sceneWindow = new UI::WindowPanel("SceneViewExtra", "Scene View");
                auto* sceneImage = new UI::ImageWidget("SceneViewImageExtra", m_Framebuffer->GetColorAttachmentRendererID(0));
                sceneImage->SetFramebufferSource(true);
                sceneImage->SetAnchorMin(0.0f, 0.0f);
                sceneImage->SetAnchorMax(1.0f, 1.0f);
                sceneImage->SetOffsetMin(0.0f, 24.0f);
                sceneImage->SetOffsetMax(0.0f, 0.0f);
                sceneWindow->AddChild(sceneImage);
                m_ViewportWindows.push_back(sceneWindow);
                m_ViewportWidgets.push_back(sceneImage);
                configureFloatingWindow(sceneWindow, 300.0f, 120.0f, 620.0f, 380.0f);
                break;
            }
            case 3:
            {
                if (showHiddenWindow(m_GameWindows)) return;
                auto* gameWindow = new UI::WindowPanel("GameViewExtra", "Game View");
                auto* gameImage = new UI::ImageWidget("GameViewImageExtra", m_GameFramebuffer->GetColorAttachmentRendererID(0));
                gameImage->SetFramebufferSource(true);
                gameImage->SetOnMouseDown([this, gameImage](float, float)
                {
                    UI::Widget::SetKeyboardFocus(gameImage);
                    UpdateGameKeyboardTarget();
                });
                gameImage->SetAnchorMin(0.0f, 0.0f);
                gameImage->SetAnchorMax(1.0f, 1.0f);
                gameImage->SetOffsetMin(0.0f, 24.0f);
                gameImage->SetOffsetMax(0.0f, 0.0f);
                gameWindow->AddChild(gameImage);
                m_GameWindows.push_back(gameWindow);
                m_GameViewWidgets.push_back(gameImage);
                configureFloatingWindow(gameWindow, 320.0f, 520.0f, 620.0f, 260.0f);
                break;
            }
            case 4:
            {
                if (showHiddenWindow(m_AssetBrowserPanels)) return;
                auto* browser = new UI::AssetBrowserPanel("AssetBrowserExtra");
                configureAssetBrowser(browser);
                configureFloatingWindow(browser, 320.0f, 560.0f, 720.0f, 260.0f);
                break;
            }
            case 5:
            {
                if (showHiddenWindow(m_HistoryPanels)) return;
                auto* history = new UI::WindowPanel("HistoryPanelExtra", "History");
                auto* content = new UI::Panel("HistoryContentExtra", { 0.10f, 0.10f, 0.11f, 1.0f });
                content->SetAnchorMin(0.0f, 0.0f);
                content->SetAnchorMax(1.0f, 1.0f);
                content->SetOffsetMin(0.0f, 24.0f);
                content->SetOffsetMax(0.0f, 0.0f);
                content->SetClipToBounds(true);
                history->AddChild(content);
                m_HistoryPanels.push_back(history);
                m_HistoryContentPanels.push_back(content);
                configureFloatingWindow(history, 960.0f, 420.0f, 300.0f, 260.0f);
                MarkHistoryPanelDirty();
                break;
            }
            case 6:
            {
                if (showHiddenWindow(m_ConsolePanels)) return;
                auto* console = new UI::ConsolePanel("ConsolePanelExtra");
                m_ConsolePanels.push_back(console);
                configureFloatingWindow(console, 960.0f, 600.0f, 360.0f, 260.0f);
                break;
            }
            case 7:
            {
                OpenProjectSettingsWindow();
                break;
            }
            case 8:
            {
                OpenAssetReferenceValidatorWindow();
                break;
            }
            default:
                break;
        }
    }

    void EditorLayer::OpenProjectSettingsWindow()
    {
        if (!m_ProjectSettingsPanel)
            return;

        for (Window* window : Application::Get()->GetSecondaryWindows())
        {
            if (window && !window->ShouldClose() && window->GetRootUI() == m_ProjectSettingsPanel)
            {
                auto [mouseX, mouseY] = Application::Get()->GetWindow().GetScreenMousePosition();
                window->SetPosition(mouseX - 410, mouseY - 24);
                m_ProjectSettingsPanel->SetVisible(true);
                m_ProjectSettingsPanel->OnOpened();
                Application::Get()->SetModalInputWindow(window);
                return;
            }
        }

        if (m_ProjectSettingsPanel->GetParent())
            m_ProjectSettingsPanel->GetParent()->RemoveChild(m_ProjectSettingsPanel);

        Window* settingsWindow = Application::Get()->CreateSecondaryWindow("Project Settings", 820, 560);
        m_ProjectSettingsPanel->SetDockingEnabled(false);
        m_ProjectSettingsPanel->SetOwnerWindow(settingsWindow);
        m_ProjectSettingsPanel->SetVisible(true);
        m_ProjectSettingsPanel->SetAnchorMin(0.0f, 0.0f);
        m_ProjectSettingsPanel->SetAnchorMax(1.0f, 1.0f);
        m_ProjectSettingsPanel->SetOffsetMin(0.0f, 0.0f);
        m_ProjectSettingsPanel->SetOffsetMax(0.0f, 0.0f);
        settingsWindow->SetRootUI(m_ProjectSettingsPanel);
        m_ProjectSettingsPanel->OnOpened();
        Application::Get()->SetModalInputWindow(settingsWindow);
    }

    void EditorLayer::OpenBuildSettingsWindow()
    {
        if (!m_BuildSettingsPanel)
            return;

        for (Window* window : Application::Get()->GetSecondaryWindows())
        {
            if (window && !window->ShouldClose() && window->GetRootUI() == m_BuildSettingsPanel)
            {
                m_BuildSettingsPanel->SetVisible(true);
                m_BuildSettingsPanel->OnOpened();
                Application::Get()->SetModalInputWindow(window);
                return;
            }
        }

        if (m_BuildSettingsPanel->GetParent())
            m_BuildSettingsPanel->GetParent()->RemoveChild(m_BuildSettingsPanel);
        Window* buildWindow = Application::Get()->CreateSecondaryWindow("Build Settings", 820, 820);
		buildWindow->SetMinimumSize(760, 760);
        m_BuildSettingsPanel->SetDockingEnabled(false);
        m_BuildSettingsPanel->SetOwnerWindow(buildWindow);
        m_BuildSettingsPanel->SetVisible(true);
        m_BuildSettingsPanel->SetAnchorMin(0.0f, 0.0f);
        m_BuildSettingsPanel->SetAnchorMax(1.0f, 1.0f);
        m_BuildSettingsPanel->SetOffsetMin(0.0f, 0.0f);
        m_BuildSettingsPanel->SetOffsetMax(0.0f, 0.0f);
        buildWindow->SetRootUI(m_BuildSettingsPanel);
        m_BuildSettingsPanel->OnOpened();
        Application::Get()->SetModalInputWindow(buildWindow);
    }

    void EditorLayer::NavigateToBuildDiagnostic(const GameBuildMessage& message)
    {
        Application* application = Application::Get();
        if (!application)
            return;

        std::filesystem::path path = message.Path;
        if (!path.empty() && !path.is_absolute())
            path = std::filesystem::absolute(path).lexically_normal();

        if (path.filename() == "project.ccproject" ||
            message.Message.find("Project Settings") != std::string::npos)
        {
            OpenProjectSettingsWindow();
            return;
        }

        const std::string extension = path.extension().string();
        if (extension == ".cs" || extension == ".hlsl" || extension == ".ccshader")
        {
            OpenCodeAssetInExternalEditor(path);
            return;
        }

        if (!path.empty() && m_AssetBrowserPanel && m_AssetBrowserPanel->RevealAsset(path))
        {
            application->ClearModalInputWindow(m_BuildSettingsPanel ? m_BuildSettingsPanel->GetOwnerWindow() : nullptr);
            application->ActivateInputWindow(&application->GetWindow());
            return;
        }

        // 파일 위치가 없는 컴파일/검증 오류도 사라지지 않는다.
        // Build 완료 시 같은 진단을 ConsoleLog에 넣었으므로 Console을 열어 전체 내용을 확인한다.
        if (m_ConsolePanel)
        {
            m_ConsolePanel->SetVisible(true);
            m_ConsolePanel->BringToFront();
            application->ClearModalInputWindow(m_BuildSettingsPanel ? m_BuildSettingsPanel->GetOwnerWindow() : nullptr);
            application->ActivateInputWindow(&application->GetWindow());
        }
    }

    void EditorLayer::OpenAssetReferenceValidatorWindow()
    {
        if (!m_AssetReferenceValidatorPanel)
            return;

        for (Window* window : Application::Get()->GetSecondaryWindows())
        {
            if (window && !window->ShouldClose() && window->GetRootUI() == m_AssetReferenceValidatorPanel)
            {
                auto [mouseX, mouseY] = Application::Get()->GetWindow().GetScreenMousePosition();
                window->SetPosition(mouseX - 450, mouseY - 24);
                m_AssetReferenceValidatorPanel->SetVisible(true);
                m_AssetReferenceValidatorPanel->Validate(true);
                Application::Get()->SetModalInputWindow(window);
                return;
            }
        }

        if (m_AssetReferenceValidatorPanel->GetParent())
            m_AssetReferenceValidatorPanel->GetParent()->RemoveChild(m_AssetReferenceValidatorPanel);

        Window* validatorWindow = Application::Get()->CreateSecondaryWindow("Asset Reference Validator", 900, 560);
        // 이 창은 레이아웃 검사용 도구 창이다.
        // 메인 편집 패널처럼 리독 대상에 넣으면 검사 중인 창 자체가 도킹 상태에 끌려가므로,
        // 프로젝트 세팅과 같은 별도 OS 창으로만 열고 도킹 경로는 막아 둔다.
        m_AssetReferenceValidatorPanel->SetDockingEnabled(false);
        m_AssetReferenceValidatorPanel->SetOwnerWindow(validatorWindow);
        m_AssetReferenceValidatorPanel->SetVisible(true);
        m_AssetReferenceValidatorPanel->SetAnchorMin(0.0f, 0.0f);
        m_AssetReferenceValidatorPanel->SetAnchorMax(1.0f, 1.0f);
        m_AssetReferenceValidatorPanel->SetOffsetMin(0.0f, 0.0f);
        m_AssetReferenceValidatorPanel->SetOffsetMax(0.0f, 0.0f);
        validatorWindow->SetRootUI(m_AssetReferenceValidatorPanel);
        m_AssetReferenceValidatorPanel->Validate(true);
        Application::Get()->SetModalInputWindow(validatorWindow);
    }

    void EditorLayer::OpenMaterialGraphEditorWindow(const std::filesystem::path& graphPath)
    {
        if (!m_RootUI || graphPath.empty())
            return;

        if (!m_MaterialGraphPanel)
        {
            m_MaterialGraphPanel = new UI::MaterialGraphPanel("MaterialGraphEditorPanel");
            m_MaterialGraphPanel->SetAnchorMin(0.0f, 0.0f);
            m_MaterialGraphPanel->SetAnchorMax(0.0f, 0.0f);
            m_MaterialGraphPanel->SetOffsetMin(280.0f, 120.0f);
            m_MaterialGraphPanel->SetOffsetMax(1000.0f, 640.0f);
            m_MaterialGraphPanel->SetGraphSavedCallback(
                [this](const std::filesystem::path& savedGraph)
                {
                    for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
                    {
                        if (browser)
                            browser->Refresh(false);
                    }

                    for (UI::InspectorPanel* inspector : m_InspectorPanels)
                    {
                        if (inspector)
                            inspector->RequestRebuild();
                    }

                    QueueAssetReferenceValidation();
                    ConsoleLog::Info("Generated shader updated: " + VisualShaderAsset::GetGeneratedHlslPath(savedGraph).string());
                });
            m_RootUI->AddChild(m_MaterialGraphPanel);
        }

        // .ccvshader는 사용자가 수정하는 원본 그래프이고, generated.hlsl은 저장 시 갱신되는 산출물이다.
        // 두 경로를 섞으면 사용자가 HLSL을 직접 고쳐도 다음 저장에서 덮이는 문제가 생긴다.
        if (!m_MaterialGraphPanel->LoadGraph(graphPath))
        {
            ConsoleLog::Error("Failed to open material graph: " + graphPath.string());
            return;
        }

        // 닫힌 패널을 다시 열 때는 같은 객체를 재사용하므로 visible/front 상태를 명시적으로 복구한다.
        // 창 객체가 살아 있어도 hidden 상태면 사용자는 "열리지 않았다"고 보게 된다.
        m_MaterialGraphPanel->SetVisible(true);
        m_MaterialGraphPanel->BringToFront();
        ConsoleLog::Info("Material graph editor opened: " + graphPath.string());
        BringEditorOverlaysToFront();
    }

    void EditorLayer::OpenCodeAssetInExternalEditor(const std::filesystem::path& assetPath)
    {
        if (assetPath.empty())
            return;

        std::filesystem::path editorPath = m_ProjectSettings.Data().VisualStudioPath;
        if (editorPath.empty() || !std::filesystem::exists(editorPath))
            editorPath = PlatformUtils::FindVisualStudioExecutable();

        // 셰이더/스크립트 코드는 엔진 내부 텍스트 박스가 아니라 외부 IDE가 편집한다.
        // 엔진은 프로젝트 설정에 저장된 IDE 경로와 에셋 GUID만 관리하고, 실제 코드 작성 경험은 Visual Studio에 맡긴다.
        if (PlatformUtils::OpenFileWithApplication(editorPath, assetPath))
        {
            if (!editorPath.empty())
                ConsoleLog::Info("Opened code asset in Visual Studio: " + assetPath.string());
            else
                ConsoleLog::Info("Opened code asset with OS default editor: " + assetPath.string());
            return;
        }

        ConsoleLog::Error("Failed to open code asset: " + assetPath.string());
    }

    void EditorLayer::OpenAnimatorGraphEditorWindow(Entity entity)
    {
        m_AnimatorEditorService.Open(
            m_RootUI,
            entity,
            {
                [this](Entity selectedEntity, int layerIndex, int stateIndex)
                {
                    for (UI::InspectorPanel* inspector : m_InspectorPanels)
                    {
                        if (inspector && inspector->IsVisible())
                        {
                            inspector->SetSelectedAnimatorState(selectedEntity, layerIndex, stateIndex);
                            if (stateIndex >= 0)
                                inspector->BringToFront();
                        }
                    }
                },
                [this](Entity selectedEntity, int layerIndex, int transitionIndex)
                {
                    for (UI::InspectorPanel* inspector : m_InspectorPanels)
                    {
                        if (inspector && inspector->IsVisible())
                        {
                            inspector->SetSelectedAnimatorTransition(selectedEntity, layerIndex, transitionIndex);
                            if (transitionIndex >= 0)
                                inspector->BringToFront();
                        }
                    }
                }
            });
        BringEditorOverlaysToFront();
    }

    void EditorLayer::ProcessAnimatorGraphOpenRequests()
    {
        if (!m_ActiveScene)
            return;

        auto view = m_ActiveScene->GetRegistry().view<AnimatorComponent>();
        for (auto handle : view)
        {
            auto& animator = view.get<AnimatorComponent>(handle);
            if (animator.EditorPickAvatarRequested)
            {
                animator.EditorPickAvatarRequested = false;
                Entity target{ handle, m_ActiveScene };
                BeginAssetPick("Avatar", { "avatar" },
                    [this, target](const std::filesystem::path& path, const std::string&) mutable
                    {
                        if (!target || !target.HasComponent<AnimatorComponent>() ||
                            AssetDatabase::GetAssetKind(path) != AssetKind::Avatar)
                            return false;

                        auto& targetAnimator = target.GetComponent<AnimatorComponent>();
                        targetAnimator.AvatarPath = path.string();
                        targetAnimator.AvatarGuid = AssetDatabase::GetGuidFromPath(path);

                        std::filesystem::path controllerPath = targetAnimator.ControllerPath;
                        if (!targetAnimator.ControllerAssetGuid.empty())
                        {
                            const std::filesystem::path guidPath = AssetDatabase::GetPathFromGuid(targetAnimator.ControllerAssetGuid);
                            if (!guidPath.empty())
                                controllerPath = guidPath;
                        }
                        if (!controllerPath.empty())
                        {
                            AnimatorControllerAsset::Normalize(targetAnimator);
                            if (AnimatorControllerAsset::SaveToFile(controllerPath, targetAnimator))
                                AssetDatabase::EnsureMetaFile(controllerPath);
                        }

                        for (UI::InspectorPanel* inspector : m_InspectorPanels)
                        {
                            if (inspector && inspector->IsVisible())
                                inspector->SetSelectedEntity(target);
                        }
                        return true;
                    });
                break;
            }
            if (animator.EditorOpenAvatarRequested)
            {
                animator.EditorOpenAvatarRequested = false;
                std::filesystem::path avatarPath = animator.AvatarPath;
                if (!animator.AvatarGuid.empty())
                {
                    const std::filesystem::path guidPath = AssetDatabase::GetPathFromGuid(animator.AvatarGuid);
                    if (!guidPath.empty())
                        avatarPath = guidPath;
                }
                if (!avatarPath.empty())
                {
                    for (UI::InspectorPanel* inspector : m_InspectorPanels)
                    {
                        if (inspector && inspector->IsVisible())
                        {
                            inspector->SetSelectedAsset(avatarPath, "avatar");
                            inspector->BringToFront();
                        }
                    }
                }
                break;
            }
            if (animator.EditorPickControllerRequested)
            {
                animator.EditorPickControllerRequested = false;
                const Entity target{ handle, m_ActiveScene };
                BeginAssetPick("Animator Controller", { "animatorcontroller" },
                    [this, target](const std::filesystem::path& path, const std::string&)
                    {
                        return AssignAnimatorControllerToEntity(target, path, false);
                    });
                break;
            }
            if (!animator.EditorOpenGraphRequested)
                continue;

            // Inspector는 어떤 창을 띄울지 알 필요 없이 요청만 남긴다.
            // 실제 패널 생성은 EditorLayer가 처리해 UI 계층 의존성을 한 방향으로 유지한다.
            animator.EditorOpenGraphRequested = false;
            OpenAnimatorGraphEditorWindow({ handle, m_ActiveScene });
            break;
        }
    }

    void EditorLayer::OpenKeyBindingPickerWindow(UI::KeyBindingInput* targetInput)
    {
        if (!targetInput)
            return;

        Window* pickerWindow = Application::Get()->CreateSecondaryWindow("Key Binding", 560, 360);
        auto* pickerPanel = new UI::KeyBindingPickerPanel("KeyBindingPickerPanelUI");
        pickerPanel->SetOwnerWindow(pickerWindow);
        pickerPanel->SetDockingEnabled(false);
        pickerPanel->SetAnchorMin(0.0f, 0.0f);
        pickerPanel->SetAnchorMax(1.0f, 1.0f);
        pickerPanel->SetOffsetMin(0.0f, 0.0f);
        pickerPanel->SetOffsetMax(0.0f, 0.0f);
        pickerPanel->SetInitialBinding(targetInput->GetBinding());
        pickerPanel->SetOnBindingSelected([targetInput](const std::string& binding)
            {
                // 선택 창은 키 문자열만 만들고, 실제 설정 반영은 입력칸의 변경 콜백을 탄다.
                targetInput->SetBinding(binding);
            });

        pickerWindow->SetRootUI(pickerPanel);
        Application::Get()->SetModalInputWindow(pickerWindow);
    }

    void EditorLayer::RefreshHierarchy()
    {}

    void EditorLayer::BuildEditorUI()
    {
        m_RootUI = new UI::Panel("Root", { 0.05f, 0.05f, 0.05f, 1.0f });
        m_RootUI->SetOnKeyPressed([this](KeyPressedEvent& e) { return HandleGlobalKeyPressed(e); });
        m_RootUI->SetAnchorMin(0.0f, 0.0f);
        m_RootUI->SetAnchorMax(1.0f, 1.0f);
        m_RootUI->SetOffsetMin(0.0f, 0.0f);
        m_RootUI->SetOffsetMax(0.0f, 0.0f);

        m_TitleBarPanel = new UI::Panel("TitleBarUI", { 0.15f, 0.15f, 0.17f, 1.0f });
        m_TitleBarPanel->SetAnchorMin(0.0f, 0.0f); m_TitleBarPanel->SetAnchorMax(1.0f, 0.0f);
        m_TitleBarPanel->SetOffsetMin(0.0f, 0.0f); m_TitleBarPanel->SetOffsetMax(0.0f, 24.0f);
        m_RootUI->AddChild(m_TitleBarPanel);

        m_BtnCloseMain = new UI::Button("BtnCloseMain", "X");
        m_BtnCloseMain->SetAnchorMin(1.0f, 0.0f); m_BtnCloseMain->SetAnchorMax(1.0f, 0.0f);
        m_BtnCloseMain->SetOffsetMin(-30.0f, 0.0f); m_BtnCloseMain->SetOffsetMax(0.0f, 24.0f);
        m_BtnCloseMain->SetOnClick([]() { CCEngine::Application::Get()->GetWindow().SetShouldClose(true); });
        m_TitleBarPanel->AddChild(m_BtnCloseMain);

        m_MenuBarPanel = new UI::Panel("MenuBarUI", { 0.12f, 0.12f, 0.12f, 1.0f });
        m_MenuBarPanel->SetAnchorMin(0.0f, 0.0f); m_MenuBarPanel->SetAnchorMax(1.0f, 0.0f);
        m_MenuBarPanel->SetOffsetMin(0.0f, 24.0f); m_MenuBarPanel->SetOffsetMax(0.0f, 48.0f);
        m_RootUI->AddChild(m_MenuBarPanel);

        m_BtnFileMenu = new UI::Button("BtnFileMenu", "File");
        m_BtnFileMenu->SetAnchorMin(0.0f, 0.0f); m_BtnFileMenu->SetAnchorMax(0.0f, 1.0f);
        m_BtnFileMenu->SetOffsetMin(0.0f, 0.0f); m_BtnFileMenu->SetOffsetMax(60.0f, 0.0f);
        m_MenuBarPanel->AddChild(m_BtnFileMenu);

        m_BtnEditMenu = new UI::Button("BtnEditMenu", "Edit");
        m_BtnEditMenu->SetAnchorMin(0.0f, 0.0f); m_BtnEditMenu->SetAnchorMax(0.0f, 1.0f);
        m_BtnEditMenu->SetOffsetMin(60.0f, 0.0f); m_BtnEditMenu->SetOffsetMax(120.0f, 0.0f);
        m_MenuBarPanel->AddChild(m_BtnEditMenu);

        m_BtnWindowMenu = new UI::Button("BtnWindowMenu", "Window");
        m_BtnWindowMenu->SetAnchorMin(0.0f, 0.0f); m_BtnWindowMenu->SetAnchorMax(0.0f, 1.0f);
        m_BtnWindowMenu->SetOffsetMin(120.0f, 0.0f); m_BtnWindowMenu->SetOffsetMax(205.0f, 0.0f);
        m_MenuBarPanel->AddChild(m_BtnWindowMenu);

        m_HierarchyPanel = new UI::HierarchyPanel("Hierarchy");
        m_HierarchyPanel->SetAnchorMin(0.0f, 0.0f);
        m_HierarchyPanel->SetAnchorMax(0.2f, 1.0f);
        m_HierarchyPanel->SetOffsetMin(0.0f, 48.0f);
        m_HierarchyPanel->SetOffsetMax(0.0f, 0.0f);
        m_RootUI->AddChild(m_HierarchyPanel);
        m_HierarchyPanel->SetContext(m_ActiveScene);
        m_HierarchyPanel->Refresh();
        m_HierarchyPanels.push_back(m_HierarchyPanel);

        m_InspectorPanel = new UI::InspectorPanel("InspectorUI", "Inspector");
        m_InspectorPanel->SetAnchorMin(0.8f, 0.0f);
        m_InspectorPanel->SetAnchorMax(1.0f, 0.50f);
        m_InspectorPanel->SetOffsetMin(0.0f, 48.0f);
        m_InspectorPanel->SetOffsetMax(0.0f, 0.0f);
        m_InspectorPanel->SetSceneStructureChangeCallbacks(
            [this](const std::string& label) { m_UndoManager.BeginSceneStructureChange(label); },
            [this]() { m_UndoManager.CommitSceneStructureChange(); });
        m_InspectorPanel->SetAssetChangedCallback(
            [this](const std::filesystem::path& path, const std::string& type)
            {
                if (type == "material")
                    RefreshMaterialAssetReferences(path);
                QueueAssetReferenceValidation();
            });
        m_InspectorPanel->SetMaterialPreviewChangedCallback(
            [this](const std::filesystem::path& path, const MaterialAsset& material)
            {
                ApplyMaterialAssetPreview(path, material);
            });
        m_InspectorPanel->SetMaterialPreviewCapturedCallback(
            [this](const std::filesystem::path& path, uint32_t width, uint32_t height, const std::vector<uint32_t>& pixels)
            {
                for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
                {
                    if (browser)
                        browser->ApplyMaterialPreviewCapture(path, width, height, pixels);
                }
            });
        m_InspectorPanel->SetMaterialPreviewTextureReadyCallback(
            [this](const std::filesystem::path& path, RendererHandle texture)
            {
                for (UI::AssetBrowserPanel* browser : m_AssetBrowserPanels)
                {
                    if (browser)
                        browser->ApplyMaterialPreviewTexture(path, texture);
                }
            });
        m_InspectorPanel->SetShaderEditorOpenCallback(
            [this](const std::filesystem::path& path)
            {
                if (path.extension() == ".ccvshader")
                    OpenMaterialGraphEditorWindow(path);
                else
                    OpenCodeAssetInExternalEditor(path);
            });
        m_InspectorPanel->SetAnimatorClipPickRequestedCallback(
            [this](Entity entity, int layerIndex, int stateIndex)
            {
                BeginAnimatorClipPick(entity, layerIndex, stateIndex);
            });
        ConfigureColliderEditCallbacks(m_InspectorPanel);
        m_RootUI->AddChild(m_InspectorPanel);
        m_InspectorPanels.push_back(m_InspectorPanel);

        m_HistoryPanel = new UI::WindowPanel("HistoryPanelUI", "History");
        m_HistoryPanel->SetAnchorMin(0.8f, 0.50f);
        m_HistoryPanel->SetAnchorMax(1.0f, 0.68f);
        m_HistoryPanel->SetOffsetMin(0.0f, 0.0f);
        m_HistoryPanel->SetOffsetMax(0.0f, 0.0f);
        m_RootUI->AddChild(m_HistoryPanel);

        m_HistoryContentPanel = new UI::Panel("HistoryContentUI", { 0.10f, 0.10f, 0.11f, 1.0f });
        m_HistoryContentPanel->SetAnchorMin(0.0f, 0.0f);
        m_HistoryContentPanel->SetAnchorMax(1.0f, 1.0f);
        m_HistoryContentPanel->SetOffsetMin(0.0f, 24.0f);
        m_HistoryContentPanel->SetOffsetMax(0.0f, 0.0f);
        m_HistoryContentPanel->SetClipToBounds(true);
        m_HistoryPanel->AddChild(m_HistoryContentPanel);
        m_HistoryPanels.push_back(m_HistoryPanel);
        m_HistoryContentPanels.push_back(m_HistoryContentPanel);
        MarkHistoryPanelDirty();

        m_ConsolePanel = new UI::ConsolePanel("ConsolePanelUI");
        m_ConsolePanel->SetAnchorMin(0.8f, 0.68f);
        m_ConsolePanel->SetAnchorMax(1.0f, 1.0f);
        m_ConsolePanel->SetOffsetMin(0.0f, 0.0f);
        m_ConsolePanel->SetOffsetMax(0.0f, 0.0f);
        m_RootUI->AddChild(m_ConsolePanel);
        m_ConsolePanels.push_back(m_ConsolePanel);

        m_ToolbarPanel = new UI::Panel("ToolbarUI", { 0.15f, 0.15f, 0.15f, 1.0f });
        m_ToolbarPanel->SetAnchorMin(0.0f, 0.0f); m_ToolbarPanel->SetAnchorMax(1.0f, 0.0f);
        m_ToolbarPanel->SetOffsetMin(250.0f, 48.0f); m_ToolbarPanel->SetOffsetMax(-300.0f, 88.0f);
        m_RootUI->AddChild(m_ToolbarPanel);

        auto addToolbarButton = [this](const char* name, const char* text, float left, float right)
        {
            auto* button = new UI::Button(name, text);
            button->SetAnchorMin(0.0f, 0.5f);
            button->SetAnchorMax(0.0f, 0.5f);
            button->SetOffsetMin(left, -12.0f);
            button->SetOffsetMax(right, 12.0f);
            m_ToolbarPanel->AddChild(button);
            return button;
        };

        m_BtnToolSelect = addToolbarButton("BtnToolSelect", "Q", 10.0f, 38.0f);
        m_BtnToolMove = addToolbarButton("BtnToolMove", "W", 40.0f, 68.0f);
        m_BtnToolRotate = addToolbarButton("BtnToolRotate", "E", 70.0f, 98.0f);
        m_BtnToolScale = addToolbarButton("BtnToolScale", "R", 100.0f, 128.0f);
        m_BtnToolCollider = addToolbarButton("BtnToolCollider", "C", 130.0f, 158.0f);
        m_BtnToolOptions = addToolbarButton("BtnToolOptions", "Tool v", 170.0f, 244.0f);
        m_BtnSceneViewOptions = addToolbarButton("BtnSceneViewOptions", "View v", 250.0f, 324.0f);

        auto addDropdownButton = [](UI::Panel* panel, const char* name, const char* text, float top, float left = 0.0f, float right = 0.0f)
        {
            auto* button = new UI::Button(name, text);
            button->SetAnchorMin(0.0f, 0.0f);
            button->SetAnchorMax(1.0f, 0.0f);
            button->SetOffsetMin(left, top);
            button->SetOffsetMax(right, top + 26.0f);
            panel->AddChild(button);
            return button;
        };

        m_ToolOptionsDropdownPanel = new UI::Panel("ToolOptionsDropdown", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_ToolOptionsDropdownPanel->SetVisible(false);
        m_ToolOptionsDropdownPanel->SetBlockMouseEvents(true);
        m_ToolOptionsDropdownPanel->SetAnchorMin(0.0f, 0.0f);
        m_ToolOptionsDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_ToolOptionsDropdownPanel->SetOffsetMin(420.0f, 88.0f);
        m_ToolOptionsDropdownPanel->SetOffsetMax(570.0f, 192.0f);
        m_RootUI->AddChild(m_ToolOptionsDropdownPanel);

        m_BtnToolSpace = addDropdownButton(m_ToolOptionsDropdownPanel, "BtnToolSpace", "Space: Local", 0.0f);
        m_BtnToolPivot = addDropdownButton(m_ToolOptionsDropdownPanel, "BtnToolPivot", "Pivot: Pivot", 26.0f);
        m_BtnToolSnap = addDropdownButton(m_ToolOptionsDropdownPanel, "BtnToolSnap", "Snap: Off", 52.0f);
        m_BtnToolFrame = addDropdownButton(m_ToolOptionsDropdownPanel, "BtnToolFrame", "Frame Selected", 78.0f);

        m_SceneViewDropdownPanel = new UI::Panel("SceneViewDropdown", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_SceneViewDropdownPanel->SetVisible(false);
        m_SceneViewDropdownPanel->SetBlockMouseEvents(true);
        m_SceneViewDropdownPanel->SetAnchorMin(0.0f, 0.0f);
        m_SceneViewDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_SceneViewDropdownPanel->SetOffsetMin(500.0f, 88.0f);
        m_SceneViewDropdownPanel->SetOffsetMax(700.0f, 322.0f);
        m_RootUI->AddChild(m_SceneViewDropdownPanel);

        m_BtnSceneGrid = addDropdownButton(m_SceneViewDropdownPanel, "BtnSceneGrid", "Grid: RGB", 0.0f);
        m_BtnPhysicsDebug = addDropdownButton(m_SceneViewDropdownPanel, "BtnPhysicsDebug", "Physics: Off >", 26.0f);
        m_BtnRootMotionDebug = addDropdownButton(m_SceneViewDropdownPanel, "BtnRootMotionDebug", "Root Motion: Off", 52.0f);
        m_BtnRootMotionOptions = addDropdownButton(m_SceneViewDropdownPanel, "BtnRootMotionOptions", "Root Options >", 78.0f);
        m_BtnRootMotionClear = addDropdownButton(m_SceneViewDropdownPanel, "BtnRootMotionClear", "Clear Root Path", 104.0f);
        m_BtnRootMotionPathShorter = addDropdownButton(m_SceneViewDropdownPanel, "BtnRootMotionPathShorter", "Limit -", 130.0f, 0.0f, -100.0f);
        m_BtnRootMotionPathLonger = addDropdownButton(m_SceneViewDropdownPanel, "BtnRootMotionPathLonger", "Limit +", 130.0f, 100.0f, 0.0f);
        m_BtnSceneHDR = addDropdownButton(m_SceneViewDropdownPanel, "BtnSceneHDR", "HDR Preview: Off", 156.0f);
        m_BtnSceneExposureDown = addDropdownButton(m_SceneViewDropdownPanel, "BtnSceneExposureDown", "EV -  (0.0)", 182.0f, 0.0f, -100.0f);
        m_BtnSceneExposureUp = addDropdownButton(m_SceneViewDropdownPanel, "BtnSceneExposureUp", "EV +  (0.0)", 182.0f, 100.0f, 0.0f);
        m_BtnSceneToneMapping = addDropdownButton(m_SceneViewDropdownPanel, "BtnSceneToneMapping", "Tone Mapping: Reinhard", 208.0f);

        m_RootMotionDebugDropdownPanel = new UI::Panel("RootMotionDebugDropdown", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_RootMotionDebugDropdownPanel->SetVisible(false);
        m_RootMotionDebugDropdownPanel->SetBlockMouseEvents(true);
        m_RootMotionDebugDropdownPanel->SetAnchorMin(0.0f, 0.0f);
        m_RootMotionDebugDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_RootMotionDebugDropdownPanel->SetOffsetMin(700.0f, 166.0f);
        m_RootMotionDebugDropdownPanel->SetOffsetMax(902.0f, 296.0f);
        m_RootUI->AddChild(m_RootMotionDebugDropdownPanel);

        m_BtnRootMotionScopeMode = new UI::Button("BtnRootMotionScopeMode", "Scope: Selected");
        m_BtnRootMotionScopeMode->SetAnchorMin(0.0f, 0.0f); m_BtnRootMotionScopeMode->SetAnchorMax(1.0f, 0.0f);
        m_BtnRootMotionScopeMode->SetOffsetMin(0.0f, 0.0f); m_BtnRootMotionScopeMode->SetOffsetMax(0.0f, 26.0f);
        m_RootMotionDebugDropdownPanel->AddChild(m_BtnRootMotionScopeMode);

        m_BtnRootMotionPathMode = new UI::Button("BtnRootMotionPathMode", "Path: On");
        m_BtnRootMotionPathMode->SetAnchorMin(0.0f, 0.0f); m_BtnRootMotionPathMode->SetAnchorMax(1.0f, 0.0f);
        m_BtnRootMotionPathMode->SetOffsetMin(0.0f, 26.0f); m_BtnRootMotionPathMode->SetOffsetMax(0.0f, 52.0f);
        m_RootMotionDebugDropdownPanel->AddChild(m_BtnRootMotionPathMode);

        m_BtnRootMotionRootMode = new UI::Button("BtnRootMotionRootMode", "Root: On");
        m_BtnRootMotionRootMode->SetAnchorMin(0.0f, 0.0f); m_BtnRootMotionRootMode->SetAnchorMax(1.0f, 0.0f);
        m_BtnRootMotionRootMode->SetOffsetMin(0.0f, 52.0f); m_BtnRootMotionRootMode->SetOffsetMax(0.0f, 78.0f);
        m_RootMotionDebugDropdownPanel->AddChild(m_BtnRootMotionRootMode);

        m_BtnRootMotionDeltaMode = new UI::Button("BtnRootMotionDeltaMode", "Delta: On");
        m_BtnRootMotionDeltaMode->SetAnchorMin(0.0f, 0.0f); m_BtnRootMotionDeltaMode->SetAnchorMax(1.0f, 0.0f);
        m_BtnRootMotionDeltaMode->SetOffsetMin(0.0f, 78.0f); m_BtnRootMotionDeltaMode->SetOffsetMax(0.0f, 104.0f);
        m_RootMotionDebugDropdownPanel->AddChild(m_BtnRootMotionDeltaMode);

        m_BtnRootMotionRotationMode = new UI::Button("BtnRootMotionRotationMode", "Rotation: On");
        m_BtnRootMotionRotationMode->SetAnchorMin(0.0f, 0.0f); m_BtnRootMotionRotationMode->SetAnchorMax(1.0f, 0.0f);
        m_BtnRootMotionRotationMode->SetOffsetMin(0.0f, 104.0f); m_BtnRootMotionRotationMode->SetOffsetMax(0.0f, 130.0f);
        m_RootMotionDebugDropdownPanel->AddChild(m_BtnRootMotionRotationMode);

        m_PhysicsDebugDropdownPanel = new UI::Panel("PhysicsDebugDropdown", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_PhysicsDebugDropdownPanel->SetVisible(false);
        m_PhysicsDebugDropdownPanel->SetBlockMouseEvents(true);
        m_PhysicsDebugDropdownPanel->SetAnchorMin(0.0f, 0.0f);
        m_PhysicsDebugDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_PhysicsDebugDropdownPanel->SetOffsetMin(700.0f, 114.0f);
        m_PhysicsDebugDropdownPanel->SetOffsetMax(980.0f, 348.0f);
        m_RootUI->AddChild(m_PhysicsDebugDropdownPanel);

        m_BtnPhysicsDebugEnabled = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsDebugEnabled", "Enabled: Off", 0.0f);
        m_BtnPhysicsDebugDimension = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsDebugDimension", "Dimension: 2D + 3D", 26.0f);
        m_BtnPhysicsDebugScope = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsDebugScope", "Scope: Selected", 52.0f);
        m_BtnPhysicsColliderMode = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsColliderMode", "Collider Shapes: On", 78.0f);
        m_BtnPhysicsMeshWireMode = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsMeshWireMode", "Mesh Wire: Off", 104.0f);
        m_BtnPhysicsBodyCenters = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsBodyCenters", "Body Centers: On", 130.0f);
        m_BtnPhysicsTriggerMode = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsTriggerMode", "Triggers: Highlight", 156.0f);
        m_BtnPhysicsLegendColliders = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsLegendColliders", "Shapes: Solid Cyan / Trigger Orange", 182.0f);
        m_BtnPhysicsLegendBodies = addDropdownButton(m_PhysicsDebugDropdownPanel, "BtnPhysicsLegendBodies", "Bodies: S Gray / D Green / K Blue", 208.0f);
        const DirectX::XMFLOAT4 legendColor = { 0.16f, 0.16f, 0.17f, 1.0f };
        m_BtnPhysicsLegendColliders->SetNormalColor(legendColor);
        m_BtnPhysicsLegendColliders->SetHoverColor(legendColor);
        m_BtnPhysicsLegendColliders->SetClickColor(legendColor);
        m_BtnPhysicsLegendBodies->SetNormalColor(legendColor);
        m_BtnPhysicsLegendBodies->SetHoverColor(legendColor);
        m_BtnPhysicsLegendBodies->SetClickColor(legendColor);

        m_BtnPlay = new UI::Button("BtnPlay", ">");
        m_BtnPlay->SetAnchorMin(0.5f, 0.5f); m_BtnPlay->SetAnchorMax(0.5f, 0.5f);
        m_BtnPlay->SetOffsetMin(-50.0f, -12.0f); m_BtnPlay->SetOffsetMax(-18.0f, 12.0f);
        m_ToolbarPanel->AddChild(m_BtnPlay);

        m_BtnPause = new UI::Button("BtnPause", "||");
        m_BtnPause->SetAnchorMin(0.5f, 0.5f); m_BtnPause->SetAnchorMax(0.5f, 0.5f);
        m_BtnPause->SetOffsetMin(-16.0f, -12.0f); m_BtnPause->SetOffsetMax(16.0f, 12.0f);
        m_ToolbarPanel->AddChild(m_BtnPause);

        m_BtnStop = new UI::Button("BtnStop", "[]");
        m_BtnStop->SetAnchorMin(0.5f, 0.5f); m_BtnStop->SetAnchorMax(0.5f, 0.5f);
        m_BtnStop->SetOffsetMin(18.0f, -12.0f); m_BtnStop->SetOffsetMax(50.0f, 12.0f);
        m_ToolbarPanel->AddChild(m_BtnStop);

        m_ViewportWindow = new UI::WindowPanel("ViewportWindowUI", "Scene View");
        m_ViewportWindow->SetAnchorMin(0.2f, 0.0f);
        m_ViewportWindow->SetAnchorMax(0.8f, 0.55f);
        m_ViewportWindow->SetOffsetMin(0.0f, UI::DockManager::MainWindowReservedTop);
        m_ViewportWindow->SetOffsetMax(0.0f, 0.0f);
        m_RootUI->AddChild(m_ViewportWindow);

        RendererHandle editorTex = m_Framebuffer->GetColorAttachmentRendererID(0);
        m_ViewportWidget = new UI::ImageWidget("ViewportWidget", editorTex);
        m_ViewportWidget->SetFramebufferSource(true);
        m_ViewportWidget->SetAnchorMin(0.0f, 0.0f); m_ViewportWidget->SetAnchorMax(1.0f, 1.0f);
        m_ViewportWidget->SetOffsetMin(0.0f, 24.0f); m_ViewportWidget->SetOffsetMax(0.0f, 0.0f);
        m_ViewportWindow->AddChild(m_ViewportWidget);
        m_ViewportWindows.push_back(m_ViewportWindow);
        m_ViewportWidgets.push_back(m_ViewportWidget);

        m_GameWindow = new UI::WindowPanel("GameWindowUI", "Game View");
        m_GameWindow->SetAnchorMin(0.2f, 0.55f); m_GameWindow->SetAnchorMax(0.8f, 0.75f);
        m_GameWindow->SetOffsetMin(0.0f, 0.0f); m_GameWindow->SetOffsetMax(0.0f, 0.0f);
        m_RootUI->AddChild(m_GameWindow);

        RendererHandle gameTex = m_GameFramebuffer->GetColorAttachmentRendererID(0);
        m_GameViewWidget = new UI::ImageWidget("GameViewWidget", gameTex);
        m_GameViewWidget->SetFramebufferSource(true);
        m_GameViewWidget->SetOnMouseDown([this](float, float)
        {
            UI::Widget::SetKeyboardFocus(m_GameViewWidget);
            UpdateGameKeyboardTarget();
        });
        m_GameViewWidget->SetAnchorMin(0.0f, 0.0f); m_GameViewWidget->SetAnchorMax(1.0f, 1.0f);
        m_GameViewWidget->SetOffsetMin(0.0f, 24.0f); m_GameViewWidget->SetOffsetMax(0.0f, 0.0f);
        m_GameWindow->AddChild(m_GameViewWidget);
        m_GameWindows.push_back(m_GameWindow);
        m_GameViewWidgets.push_back(m_GameViewWidget);

        m_AssetBrowserPanel = new UI::AssetBrowserPanel("AssetBrowserUI");
        m_AssetBrowserPanel->SetAnchorMin(0.2f, 0.75f);
        m_AssetBrowserPanel->SetAnchorMax(0.8f, 1.0f);
        m_AssetBrowserPanel->SetOffsetMin(0.0f, 0.0f);
        m_AssetBrowserPanel->SetOffsetMax(0.0f, 0.0f);
        m_AssetBrowserPanel->SetAssetUndoManager(&m_AssetUndoManager);
        m_AssetBrowserPanel->SetExternalWatcherActive(m_AssetFileWatcher.IsRunning());
        m_AssetBrowserPanel->SetOnPrefabSelected([this](const std::string& path) { InstantiatePrefab(path); });
        m_AssetBrowserPanel->SetOnModelSelected([this](const std::string& path) { ImportModelAsset(path); });
        m_AssetBrowserPanel->SetOnMaterialBindingRequested([this](const std::string& path) { BeginMaterialBinding(path); });
        m_AssetBrowserPanel->SetOnSceneSelected([this](const std::string& path) { OpenScene(path); });
        m_AssetBrowserPanel->SetOnAssetSelected([this](const std::string& path, const std::string& type) { SelectAssetForInspection(path, type); });
        m_AssetBrowserPanel->SetOnCodeAssetOpened([this](const std::string& path)
            {
                std::filesystem::path assetPath = path;
                if (assetPath.extension() == ".ccvshader")
                    OpenMaterialGraphEditorWindow(assetPath);
                else
                    OpenCodeAssetInExternalEditor(assetPath);
            });
        m_AssetBrowserPanel->SetOnAnimatorControllerOpened([this](const std::string& path)
            {
                Entity selected = m_HierarchyPanel ? m_HierarchyPanel->GetSelectedEntity() : Entity{};
                if (!AssignAnimatorControllerToEntity(selected, path, true))
                    SelectAssetForInspection(path, "animatorcontroller");
            });
        m_AssetBrowserPanel->SetOnAssetDropped([this](const std::string& path, const std::string& type, float x, float y) { HandleAssetDropped(path, type, x, y); });
        m_AssetBrowserPanel->SetOnAssetDatabaseChanged([this]()
            {
                ClearMissingInspectorAssetSelections();
                QueueAssetReferenceValidation();
            });
        m_AssetBrowserPanel->SetOnAssetHistoryChanged([this]() { MarkHistoryPanelDirty(); });
        m_AssetBrowserPanel->SetOnMaterialsReimported([this](const std::vector<std::string>& paths) { return RefreshReimportedMaterials(paths); });
        m_AssetBrowserPanel->SetOnTexturesReimported([this](const std::vector<std::filesystem::path>& paths) { return RefreshChangedTextures(paths); });
        m_AssetBrowserPanel->SetOnExtractedImagesAudit([this](const auto& model, const auto& root, bool recheck) { return AuditExtractedImages(model, root, recheck); });
        m_AssetBrowserPanel->SetOnExtractedImagesCleanup([this](const auto& model, const auto& root) { return CleanupExtractedImages(model, root); });
        m_AssetBrowserPanel->SetCanReimportMaterials([this]() {
            return std::none_of(m_InspectorPanels.begin(), m_InspectorPanels.end(),
                [](auto* panel) { return panel && panel->HasPendingMaterialEdits(); });
        });
        m_RootUI->AddChild(m_AssetBrowserPanel);
        m_AssetBrowserPanel->SetMaterialRefreshBlocked(std::vector<std::string>(
            m_BlockedMaterialPreviewPaths.begin(), m_BlockedMaterialPreviewPaths.end()), true);
        m_AssetBrowserPanels.push_back(m_AssetBrowserPanel);

        m_FileDropdownPanel = new UI::Panel("FileDropdownUI", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_FileDropdownPanel->SetVisible(false);
        m_FileDropdownPanel->SetBlockMouseEvents(true);
        m_FileDropdownPanel->SetAnchorMin(0.0f, 0.0f); m_FileDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_FileDropdownPanel->SetOffsetMin(0.0f, 48.0f); m_FileDropdownPanel->SetOffsetMax(180.0f, 48.0f + 175.0f);
        m_RootUI->AddChild(m_FileDropdownPanel);

        m_BtnOpen = new UI::Button("BtnOpen", "Open Scene");
        m_BtnOpen->SetAnchorMin(0.0f, 0.0f); m_BtnOpen->SetAnchorMax(1.0f, 0.0f);
        m_BtnOpen->SetOffsetMin(0.0f, 0.0f); m_BtnOpen->SetOffsetMax(0.0f, 25.0f);
        m_FileDropdownPanel->AddChild(m_BtnOpen);

        m_BtnSave = new UI::Button("BtnSave", "Save");
        m_BtnSave->SetAnchorMin(0.0f, 0.0f); m_BtnSave->SetAnchorMax(1.0f, 0.0f);
        m_BtnSave->SetOffsetMin(0.0f, 25.0f); m_BtnSave->SetOffsetMax(0.0f, 50.0f);
        m_FileDropdownPanel->AddChild(m_BtnSave);

        m_BtnSaveAs = new UI::Button("BtnSaveAs", "Save As...");
        m_BtnSaveAs->SetAnchorMin(0.0f, 0.0f); m_BtnSaveAs->SetAnchorMax(1.0f, 0.0f);
        m_BtnSaveAs->SetOffsetMin(0.0f, 50.0f); m_BtnSaveAs->SetOffsetMax(0.0f, 75.0f);
        m_FileDropdownPanel->AddChild(m_BtnSaveAs);

        m_BtnSavePrefab = new UI::Button("BtnSavePrefab", "Save Prefab");
        m_BtnSavePrefab->SetAnchorMin(0.0f, 0.0f); m_BtnSavePrefab->SetAnchorMax(1.0f, 0.0f);
        m_BtnSavePrefab->SetOffsetMin(0.0f, 75.0f); m_BtnSavePrefab->SetOffsetMax(0.0f, 100.0f);
        m_FileDropdownPanel->AddChild(m_BtnSavePrefab);

        m_BtnInstantiatePrefab = new UI::Button("BtnInstantiatePrefab", "Load Prefab");
        m_BtnInstantiatePrefab->SetAnchorMin(0.0f, 0.0f); m_BtnInstantiatePrefab->SetAnchorMax(1.0f, 0.0f);
        m_BtnInstantiatePrefab->SetOffsetMin(0.0f, 100.0f); m_BtnInstantiatePrefab->SetOffsetMax(0.0f, 125.0f);
        m_FileDropdownPanel->AddChild(m_BtnInstantiatePrefab);

        m_BtnBuildSettings = new UI::Button("BtnBuildSettings", "Build Settings...");
        m_BtnBuildSettings->SetAnchorMin(0.0f, 0.0f); m_BtnBuildSettings->SetAnchorMax(1.0f, 0.0f);
        m_BtnBuildSettings->SetOffsetMin(0.0f, 125.0f); m_BtnBuildSettings->SetOffsetMax(0.0f, 150.0f);
        m_FileDropdownPanel->AddChild(m_BtnBuildSettings);

        m_BtnExit = new UI::Button("BtnExit", "Exit");
        m_BtnExit->SetAnchorMin(0.0f, 0.0f); m_BtnExit->SetAnchorMax(1.0f, 0.0f);
        m_BtnExit->SetOffsetMin(0.0f, 150.0f); m_BtnExit->SetOffsetMax(0.0f, 175.0f);
        m_FileDropdownPanel->AddChild(m_BtnExit);

        m_EditDropdownPanel = new UI::Panel("EditDropdownUI", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_EditDropdownPanel->SetVisible(false);
        m_EditDropdownPanel->SetBlockMouseEvents(true);
        m_EditDropdownPanel->SetAnchorMin(0.0f, 0.0f); m_EditDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_EditDropdownPanel->SetOffsetMin(60.0f, 48.0f); m_EditDropdownPanel->SetOffsetMax(230.0f, 48.0f + 100.0f);
        m_RootUI->AddChild(m_EditDropdownPanel);

        m_BtnEditUndo = new UI::Button("BtnEditUndo", "Undo    Ctrl+Z");
        m_BtnEditUndo->SetAnchorMin(0.0f, 0.0f); m_BtnEditUndo->SetAnchorMax(1.0f, 0.0f);
        m_BtnEditUndo->SetOffsetMin(0.0f, 0.0f); m_BtnEditUndo->SetOffsetMax(0.0f, 25.0f);
        m_EditDropdownPanel->AddChild(m_BtnEditUndo);

        m_BtnEditRedo = new UI::Button("BtnEditRedo", "Redo    Ctrl+Y");
        m_BtnEditRedo->SetAnchorMin(0.0f, 0.0f); m_BtnEditRedo->SetAnchorMax(1.0f, 0.0f);
        m_BtnEditRedo->SetOffsetMin(0.0f, 25.0f); m_BtnEditRedo->SetOffsetMax(0.0f, 50.0f);
        m_EditDropdownPanel->AddChild(m_BtnEditRedo);

        m_BtnEditDuplicate = new UI::Button("BtnEditDuplicate", "Duplicate Ctrl+D");
        m_BtnEditDuplicate->SetAnchorMin(0.0f, 0.0f); m_BtnEditDuplicate->SetAnchorMax(1.0f, 0.0f);
        m_BtnEditDuplicate->SetOffsetMin(0.0f, 50.0f); m_BtnEditDuplicate->SetOffsetMax(0.0f, 75.0f);
        m_EditDropdownPanel->AddChild(m_BtnEditDuplicate);

        m_BtnProjectSettings = new UI::Button("BtnProjectSettings", "Project Settings...");
        m_BtnProjectSettings->SetAnchorMin(0.0f, 0.0f); m_BtnProjectSettings->SetAnchorMax(1.0f, 0.0f);
        m_BtnProjectSettings->SetOffsetMin(0.0f, 75.0f); m_BtnProjectSettings->SetOffsetMax(0.0f, 100.0f);
        m_EditDropdownPanel->AddChild(m_BtnProjectSettings);

        m_WindowDropdownPanel = new UI::Panel("WindowDropdownUI", { 0.18f, 0.18f, 0.18f, 1.0f });
        m_WindowDropdownPanel->SetVisible(false);
        m_WindowDropdownPanel->SetBlockMouseEvents(true);
        m_WindowDropdownPanel->SetAnchorMin(0.0f, 0.0f);
        m_WindowDropdownPanel->SetAnchorMax(0.0f, 0.0f);
        m_WindowDropdownPanel->SetOffsetMin(120.0f, 48.0f);
        m_WindowDropdownPanel->SetOffsetMax(320.0f, 48.0f + 225.0f);
        m_RootUI->AddChild(m_WindowDropdownPanel);

        const char* windowNames[] =
        {
            "Hierarchy",
            "Inspector",
            "Scene View",
            "Game View",
            "Asset Browser",
            "History",
            "Console",
            "Project Settings...",
            "Asset Reference Validator"
        };

        for (int i = 0; i < 9; ++i)
        {
            auto* button = new UI::Button(std::string("BtnWindowMenu") + std::to_string(i), windowNames[i]);
            button->SetAnchorMin(0.0f, 0.0f);
            button->SetAnchorMax(1.0f, 0.0f);
            button->SetOffsetMin(0.0f, (float)i * 25.0f);
            button->SetOffsetMax(0.0f, ((float)i + 1.0f) * 25.0f);
            m_WindowDropdownPanel->AddChild(button);
            m_WindowMenuButtons.push_back(button);
        }

        m_ProjectSettingsPanel = new UI::ProjectSettingsPanel("ProjectSettingsPanelUI");
        m_ProjectSettingsPanel->SetSettings(&m_ProjectSettings);
        m_ProjectSettingsPanel->SetDockingEnabled(false);
        m_ProjectSettingsPanel->SetVisible(false);
        m_ProjectSettingsPanel->SetBlockMouseEvents(true);
        m_ProjectSettingsPanel->SetAnchorMin(0.0f, 0.0f);
        m_ProjectSettingsPanel->SetAnchorMax(1.0f, 1.0f);
        m_ProjectSettingsPanel->SetOffsetMin(0.0f, 0.0f);
        m_ProjectSettingsPanel->SetOffsetMax(0.0f, 0.0f);
        m_ProjectSettingsPanel->SetCallbacks(
            [this]() { SetCurrentSceneAsProjectStartScene(); },
            [this]() { OpenProjectStartScene(); },
            [this]() { SaveProjectSettings(); },
            [this]() { ApplyProjectGameResolution(); },
            [this]() { RestartEditorForGraphicsAPI(); });
        m_ProjectSettingsPanel->SetKeyBindingPickerCallback(
            [this](UI::KeyBindingInput* targetInput) { OpenKeyBindingPickerWindow(targetInput); });

        m_BuildSettingsPanel = new UI::BuildSettingsPanel("BuildSettingsPanelUI");
        m_BuildSettingsPanel->SetProjectSettings(&m_ProjectSettings);
        m_BuildSettingsPanel->SetDiagnosticNavigationCallback(
            [this](const GameBuildMessage& message) { NavigateToBuildDiagnostic(message); });
        m_BuildSettingsPanel->SetAlwaysIncludePickRequestedCallback(
            [this]() { BeginBuildAlwaysIncludePick(); });
        m_BuildSettingsPanel->SetDockingEnabled(false);
        m_BuildSettingsPanel->SetVisible(false);
        m_BuildSettingsPanel->SetBlockMouseEvents(true);

        m_AssetReferenceValidatorPanel = new UI::AssetReferenceValidatorPanel("AssetReferenceValidatorPanelUI");
        m_AssetReferenceValidatorPanel->SetVisible(false);
        m_AssetReferenceValidatorPanel->SetBlockMouseEvents(true);
        m_AssetReferenceValidatorPanel->SetDockingEnabled(false);
        m_AssetReferenceValidatorPanel->SetAnchorMin(0.0f, 0.0f);
        m_AssetReferenceValidatorPanel->SetAnchorMax(1.0f, 1.0f);
        m_AssetReferenceValidatorPanel->SetOffsetMin(0.0f, 0.0f);
        m_AssetReferenceValidatorPanel->SetOffsetMax(0.0f, 0.0f);
        // 이 패널은 메인 루트에 붙이지 않는다.
        // Window 메뉴에서 열 때 보조 창의 Root UI로 연결해야 OS 창 이동/리사이즈가 그대로 적용된다.

        m_ObjectContextMenuPanel = new UI::Panel("ObjectContextMenu", { 0.14f, 0.14f, 0.15f, 1.0f });
        m_ObjectContextMenuPanel->SetVisible(false);
        m_ObjectContextMenuPanel->SetBlockMouseEvents(true);
        m_ObjectContextMenuPanel->SetAnchorMin(0.0f, 0.0f);
        m_ObjectContextMenuPanel->SetAnchorMax(0.0f, 0.0f);
        m_ObjectContextMenuPanel->SetOffsetMin(0.0f, 0.0f);
        m_ObjectContextMenuPanel->SetOffsetMax(160.0f, 130.0f);
        m_RootUI->AddChild(m_ObjectContextMenuPanel);

        m_BtnCreateEmpty = new UI::Button("BtnCreateEmpty", "Create Empty");
        m_BtnCreateEmpty->SetAnchorMin(0.0f, 0.0f); m_BtnCreateEmpty->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateEmpty->SetOffsetMin(0.0f, 0.0f); m_BtnCreateEmpty->SetOffsetMax(0.0f, 26.0f);
        m_ObjectContextMenuPanel->AddChild(m_BtnCreateEmpty);

        m_BtnCreateMeshObject = new UI::Button("BtnCreateMeshObject", "Create Mesh Object >");
        m_BtnCreateMeshObject->SetAnchorMin(0.0f, 0.0f); m_BtnCreateMeshObject->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateMeshObject->SetOffsetMin(0.0f, 26.0f); m_BtnCreateMeshObject->SetOffsetMax(0.0f, 52.0f);
        m_ObjectContextMenuPanel->AddChild(m_BtnCreateMeshObject);

        m_BtnCreateLight = new UI::Button("BtnCreateLight", "Create Light");
        m_BtnCreateLight->SetAnchorMin(0.0f, 0.0f); m_BtnCreateLight->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateLight->SetOffsetMin(0.0f, 52.0f); m_BtnCreateLight->SetOffsetMax(0.0f, 78.0f);
        m_ObjectContextMenuPanel->AddChild(m_BtnCreateLight);

        m_BtnCreateCamera = new UI::Button("BtnCreateCamera", "Create Camera");
        m_BtnCreateCamera->SetAnchorMin(0.0f, 0.0f); m_BtnCreateCamera->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateCamera->SetOffsetMin(0.0f, 78.0f); m_BtnCreateCamera->SetOffsetMax(0.0f, 104.0f);
        m_ObjectContextMenuPanel->AddChild(m_BtnCreateCamera);

        m_BtnCreatePrefab = new UI::Button("BtnCreatePrefab", "Create Prefab");
        m_BtnCreatePrefab->SetAnchorMin(0.0f, 0.0f); m_BtnCreatePrefab->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreatePrefab->SetOffsetMin(0.0f, 104.0f); m_BtnCreatePrefab->SetOffsetMax(0.0f, 130.0f);
        m_ObjectContextMenuPanel->AddChild(m_BtnCreatePrefab);

        m_BtnDeleteObject = new UI::Button("BtnDeleteObject", "Delete Selected");
        m_BtnDeleteObject->SetAnchorMin(0.0f, 0.0f); m_BtnDeleteObject->SetAnchorMax(1.0f, 0.0f);
        m_BtnDeleteObject->SetOffsetMin(0.0f, 130.0f); m_BtnDeleteObject->SetOffsetMax(0.0f, 156.0f);
        m_ObjectContextMenuPanel->AddChild(m_BtnDeleteObject);

        // 메시 프리미티브는 별도 하위 메뉴로 묶는다.
        m_MeshObjectSubmenuPanel = new UI::Panel("MeshObjectSubmenu", { 0.14f, 0.14f, 0.15f, 1.0f });
        m_MeshObjectSubmenuPanel->SetVisible(false);
        m_MeshObjectSubmenuPanel->SetBlockMouseEvents(true);
        m_MeshObjectSubmenuPanel->SetAnchorMin(0.0f, 0.0f);
        m_MeshObjectSubmenuPanel->SetAnchorMax(0.0f, 0.0f);
        m_MeshObjectSubmenuPanel->SetOffsetMin(0.0f, 0.0f);
        m_MeshObjectSubmenuPanel->SetOffsetMax(160.0f, 182.0f);
        m_RootUI->AddChild(m_MeshObjectSubmenuPanel);

        m_BtnCreateCube = new UI::Button("BtnCreateCube", "Create Cube");
        m_BtnCreateCube->SetAnchorMin(0.0f, 0.0f); m_BtnCreateCube->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateCube->SetOffsetMin(0.0f, 0.0f); m_BtnCreateCube->SetOffsetMax(0.0f, 26.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreateCube);

        m_BtnCreateSphere = new UI::Button("BtnCreateSphere", "Create Sphere");
        m_BtnCreateSphere->SetAnchorMin(0.0f, 0.0f); m_BtnCreateSphere->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateSphere->SetOffsetMin(0.0f, 26.0f); m_BtnCreateSphere->SetOffsetMax(0.0f, 52.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreateSphere);

        m_BtnCreateCapsule = new UI::Button("BtnCreateCapsule", "Create Capsule");
        m_BtnCreateCapsule->SetAnchorMin(0.0f, 0.0f); m_BtnCreateCapsule->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateCapsule->SetOffsetMin(0.0f, 52.0f); m_BtnCreateCapsule->SetOffsetMax(0.0f, 78.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreateCapsule);

        m_BtnCreateCylinder = new UI::Button("BtnCreateCylinder", "Create Cylinder");
        m_BtnCreateCylinder->SetAnchorMin(0.0f, 0.0f); m_BtnCreateCylinder->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateCylinder->SetOffsetMin(0.0f, 78.0f); m_BtnCreateCylinder->SetOffsetMax(0.0f, 104.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreateCylinder);

        m_BtnCreatePlane = new UI::Button("BtnCreatePlane", "Create Plane");
        m_BtnCreatePlane->SetAnchorMin(0.0f, 0.0f); m_BtnCreatePlane->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreatePlane->SetOffsetMin(0.0f, 104.0f); m_BtnCreatePlane->SetOffsetMax(0.0f, 130.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreatePlane);

        m_BtnCreateQuad = new UI::Button("BtnCreateQuad", "Create Quad");
        m_BtnCreateQuad->SetAnchorMin(0.0f, 0.0f); m_BtnCreateQuad->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateQuad->SetOffsetMin(0.0f, 130.0f); m_BtnCreateQuad->SetOffsetMax(0.0f, 156.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreateQuad);

        m_BtnCreateTorus = new UI::Button("BtnCreateTorus", "Create Torus");
        m_BtnCreateTorus->SetAnchorMin(0.0f, 0.0f); m_BtnCreateTorus->SetAnchorMax(1.0f, 0.0f);
        m_BtnCreateTorus->SetOffsetMin(0.0f, 156.0f); m_BtnCreateTorus->SetOffsetMax(0.0f, 182.0f);
        m_MeshObjectSubmenuPanel->AddChild(m_BtnCreateTorus);

        // --- 버튼 & 툴바 콜백 등록 ---
        m_BtnFileMenu->SetOnClick([this]()
            {
                m_FileDropdownPanel->SetVisible(!m_FileDropdownPanel->IsVisible());
                m_EditDropdownPanel->SetVisible(false);
                m_WindowDropdownPanel->SetVisible(false);
                m_ToolOptionsDropdownPanel->SetVisible(false);
                m_SceneViewDropdownPanel->SetVisible(false);
                HideRootMotionDebugDropdown();
                HidePhysicsDebugDropdown();
                BringEditorOverlaysToFront();
            });
        m_BtnEditMenu->SetOnClick([this]()
            {
                m_EditDropdownPanel->SetVisible(!m_EditDropdownPanel->IsVisible());
                m_FileDropdownPanel->SetVisible(false);
                m_WindowDropdownPanel->SetVisible(false);
                m_ToolOptionsDropdownPanel->SetVisible(false);
                m_SceneViewDropdownPanel->SetVisible(false);
                HideRootMotionDebugDropdown();
                HidePhysicsDebugDropdown();
                BringEditorOverlaysToFront();
            });
        m_BtnWindowMenu->SetOnClick([this]()
            {
                m_WindowDropdownPanel->SetVisible(!m_WindowDropdownPanel->IsVisible());
                m_FileDropdownPanel->SetVisible(false);
                m_EditDropdownPanel->SetVisible(false);
                m_ToolOptionsDropdownPanel->SetVisible(false);
                m_SceneViewDropdownPanel->SetVisible(false);
                HideRootMotionDebugDropdown();
                HidePhysicsDebugDropdown();
                BringEditorOverlaysToFront();
            });

        for (size_t i = 0; i < m_WindowMenuButtons.size(); ++i)
        {
            m_WindowMenuButtons[i]->SetOnClick([this, i]()
                {
                    m_WindowDropdownPanel->SetVisible(false);
                    OpenEditorWindow((int)i);
                });
        }
        m_BtnOpen->SetOnClick([this]() { m_FileDropdownPanel->SetVisible(false); OpenScene(); });
        m_BtnSave->SetOnClick([this]() { m_FileDropdownPanel->SetVisible(false); SaveScene(); });
        m_BtnSaveAs->SetOnClick([this]() { m_FileDropdownPanel->SetVisible(false); SaveSceneAs(); });
        m_BtnSavePrefab->SetOnClick([this]() { m_FileDropdownPanel->SetVisible(false); SaveSelectedPrefab(); });
        m_BtnInstantiatePrefab->SetOnClick([this]() { m_FileDropdownPanel->SetVisible(false); InstantiatePrefab(); });
        m_BtnBuildSettings->SetOnClick([this]() { m_FileDropdownPanel->SetVisible(false); OpenBuildSettingsWindow(); });
        m_BtnExit->SetOnClick([this]() { CCEngine::Application::Get()->GetWindow().SetShouldClose(true); });
        m_BtnEditUndo->SetOnClick([this]()
            {
                m_EditDropdownPanel->SetVisible(false);
                if (!TryUndoAssetOperation())
                    m_UndoManager.Undo();
            });
        m_BtnEditRedo->SetOnClick([this]()
            {
                m_EditDropdownPanel->SetVisible(false);
                if (!TryRedoAssetOperation())
                    m_UndoManager.Redo();
            });
        m_BtnEditDuplicate->SetOnClick([this]() { m_EditDropdownPanel->SetVisible(false); DuplicateSelectedObject(); });
        m_BtnProjectSettings->SetOnClick([this]()
            {
                m_EditDropdownPanel->SetVisible(false);
                OpenProjectSettingsWindow();
                BringEditorOverlaysToFront();
            });
        m_BtnCreateEmpty->SetOnClick([this]() { CreateEmptyObject(); HideObjectContextMenu(); });
        m_BtnCreateMeshObject->SetOnClick([this]() { ShowMeshObjectSubmenu(); });
        m_BtnCreateLight->SetOnClick([this]() { CreateLightObject(); HideObjectContextMenu(); });
        m_BtnCreateCamera->SetOnClick([this]() { CreateCameraObject(); HideObjectContextMenu(); });
        m_BtnCreatePrefab->SetOnClick([this]() { SaveSelectedPrefab(); HideObjectContextMenu(); });
        m_BtnCreateCube->SetOnClick([this]() { CreatePrimitiveObject("Cube", (int)MeshComponent::MeshType::Cube); HideObjectContextMenu(); });
        m_BtnCreateSphere->SetOnClick([this]() { CreatePrimitiveObject("Sphere", (int)MeshComponent::MeshType::Sphere); HideObjectContextMenu(); });
        m_BtnCreateCapsule->SetOnClick([this]() { CreatePrimitiveObject("Capsule", (int)MeshComponent::MeshType::Capsule); HideObjectContextMenu(); });
        m_BtnCreateCylinder->SetOnClick([this]() { CreatePrimitiveObject("Cylinder", (int)MeshComponent::MeshType::Cylinder); HideObjectContextMenu(); });
        m_BtnCreatePlane->SetOnClick([this]() { CreatePrimitiveObject("Plane", (int)MeshComponent::MeshType::Plane); HideObjectContextMenu(); });
        m_BtnCreateQuad->SetOnClick([this]() { CreatePrimitiveObject("Quad", (int)MeshComponent::MeshType::Quad); HideObjectContextMenu(); });
        m_BtnCreateTorus->SetOnClick([this]() { CreatePrimitiveObject("Torus", (int)MeshComponent::MeshType::Torus); HideObjectContextMenu(); });
        m_BtnDeleteObject->SetOnClick([this]() { DeleteSelectedObject(); HideObjectContextMenu(); });

        auto setSceneTool = [this](GizmoMode mode, bool automaticColliderTarget = false)
        {
            m_GizmoSystem.SetMode(mode);
            if (automaticColliderTarget)
                m_GizmoSystem.ClearColliderEditTarget();
            UpdateSceneToolButtons();
            RefreshColliderEditInspectors();
        };
        m_BtnToolSelect->SetOnClick([setSceneTool]() mutable { setSceneTool(GizmoMode::None); });
        m_BtnToolMove->SetOnClick([setSceneTool]() mutable { setSceneTool(GizmoMode::Translate); });
        m_BtnToolRotate->SetOnClick([setSceneTool]() mutable { setSceneTool(GizmoMode::Rotate); });
        m_BtnToolScale->SetOnClick([setSceneTool]() mutable { setSceneTool(GizmoMode::Scale); });
        m_BtnToolCollider->SetOnClick([setSceneTool]() mutable { setSceneTool(GizmoMode::Collider, true); });
        m_BtnToolOptions->SetOnClick([this]()
            {
                m_ToolOptionsDropdownPanel->SetVisible(!m_ToolOptionsDropdownPanel->IsVisible());
                m_SceneViewDropdownPanel->SetVisible(false);
                m_FileDropdownPanel->SetVisible(false);
                m_EditDropdownPanel->SetVisible(false);
                m_WindowDropdownPanel->SetVisible(false);
                HideRootMotionDebugDropdown();
                HidePhysicsDebugDropdown();
                BringEditorOverlaysToFront();
            });
        m_BtnSceneViewOptions->SetOnClick([this]()
            {
                m_SceneViewDropdownPanel->SetVisible(!m_SceneViewDropdownPanel->IsVisible());
                m_ToolOptionsDropdownPanel->SetVisible(false);
                m_FileDropdownPanel->SetVisible(false);
                m_EditDropdownPanel->SetVisible(false);
                m_WindowDropdownPanel->SetVisible(false);
                HideRootMotionDebugDropdown();
                HidePhysicsDebugDropdown();
                BringEditorOverlaysToFront();
            });
        m_BtnToolSpace->SetOnClick([this]()
            {
                m_GizmoSystem.ToggleSpace();
                UpdateSceneToolButtons();
                m_ToolOptionsDropdownPanel->SetVisible(false);
            });
        m_BtnToolPivot->SetOnClick([this]()
            {
                m_GizmoSystem.TogglePivotMode();
                UpdateSceneToolButtons();
                m_ToolOptionsDropdownPanel->SetVisible(false);
            });
        m_BtnToolSnap->SetOnClick([this]()
            {
                m_GizmoSystem.ToggleSnapping();
                UpdateSceneToolButtons();
                RefreshColliderEditInspectors();
                m_ToolOptionsDropdownPanel->SetVisible(false);
            });
        m_BtnToolFrame->SetOnClick([this]()
            {
                FrameSelectedEntity();
                m_ToolOptionsDropdownPanel->SetVisible(false);
            });
        m_BtnSceneGrid->SetOnClick([this]()
            {
                switch (m_SceneGridMode)
                {
                    case SceneGridMode::RGB: m_SceneGridMode = SceneGridMode::Gray; break;
                    case SceneGridMode::Gray: m_SceneGridMode = SceneGridMode::Off; break;
                    default: m_SceneGridMode = SceneGridMode::RGB; break;
                }
                UpdateSceneGridButton();
            });
        m_BtnSceneHDR->SetOnClick([this]()
            {
                m_SceneHDRPreview = !m_SceneHDRPreview;
                UpdateSceneHDRButtons();
            });
        m_BtnSceneExposureDown->SetOnClick([this]()
            {
                m_SceneExposureEV = std::clamp(m_SceneExposureEV - 0.5f, -16.0f, 16.0f);
                UpdateSceneHDRButtons();
            });
        m_BtnSceneExposureUp->SetOnClick([this]()
            {
                m_SceneExposureEV = std::clamp(m_SceneExposureEV + 0.5f, -16.0f, 16.0f);
                UpdateSceneHDRButtons();
            });
        m_BtnSceneToneMapping->SetOnClick([this]()
            {
                m_SceneToneMapping = m_SceneToneMapping == 1 ? 0 : 1;
                UpdateSceneHDRButtons();
            });
        m_BtnPhysicsDebug->SetOnClick([this]()
            {
                if (!m_PhysicsDebugDropdownPanel)
                    return;

                m_PhysicsDebugDropdownPanel->SetVisible(!m_PhysicsDebugDropdownPanel->IsVisible());
                if (m_FileDropdownPanel) m_FileDropdownPanel->SetVisible(false);
                if (m_EditDropdownPanel) m_EditDropdownPanel->SetVisible(false);
                if (m_WindowDropdownPanel) m_WindowDropdownPanel->SetVisible(false);
                HideRootMotionDebugDropdown();
                m_PhysicsDebugDropdownPanel->BringToFront();
                UpdatePhysicsDebugOptionButtons();
            });
        m_BtnRootMotionDebug->SetOnClick([this]()
            {
                m_ShowRootMotionDebug = !m_ShowRootMotionDebug;
                UpdateRootMotionDebugButton();
            });
        m_BtnRootMotionOptions->SetOnClick([this]()
            {
                if (!m_RootMotionDebugDropdownPanel)
                    return;

                // 루트 모션 디버그는 표시 항목이 많다.
                // 메인 버튼은 전체 기능 On/Off, Options는 화면에 그릴 항목만 고르게 분리한다.
                m_RootMotionDebugDropdownPanel->SetVisible(!m_RootMotionDebugDropdownPanel->IsVisible());
                if (m_FileDropdownPanel) m_FileDropdownPanel->SetVisible(false);
                if (m_EditDropdownPanel) m_EditDropdownPanel->SetVisible(false);
                if (m_WindowDropdownPanel) m_WindowDropdownPanel->SetVisible(false);
                HidePhysicsDebugDropdown();
                m_RootMotionDebugDropdownPanel->BringToFront();
                UpdateRootMotionDebugOptionButtons();
            });
        m_BtnRootMotionClear->SetOnClick([this]()
            {
                ClearRootMotionDebugPaths();
            });
        m_BtnRootMotionPathShorter->SetOnClick([this]()
            {
                SetRootMotionDebugPathLimit(m_RootMotionDebugPathLimit / 2);
            });
        m_BtnRootMotionPathLonger->SetOnClick([this]()
            {
                SetRootMotionDebugPathLimit(m_RootMotionDebugPathLimit * 2);
            });
        m_BtnRootMotionScopeMode->SetOnClick([this]()
            {
                m_RootMotionDebugAllAnimators = !m_RootMotionDebugAllAnimators;
                UpdateRootMotionDebugOptionButtons();
            });
        m_BtnRootMotionPathMode->SetOnClick([this]()
            {
                m_ShowRootMotionPath = !m_ShowRootMotionPath;
                UpdateRootMotionDebugOptionButtons();
            });
        m_BtnRootMotionRootMode->SetOnClick([this]()
            {
                m_ShowRootMotionRoot = !m_ShowRootMotionRoot;
                UpdateRootMotionDebugOptionButtons();
            });
        m_BtnRootMotionDeltaMode->SetOnClick([this]()
            {
                m_ShowRootMotionDelta = !m_ShowRootMotionDelta;
                UpdateRootMotionDebugOptionButtons();
            });
        m_BtnRootMotionRotationMode->SetOnClick([this]()
            {
                m_ShowRootMotionRotation = !m_ShowRootMotionRotation;
                UpdateRootMotionDebugOptionButtons();
            });
        m_BtnPhysicsDebugEnabled->SetOnClick([this]()
            {
                m_ShowPhysicsDebug = !m_ShowPhysicsDebug;
                UpdatePhysicsDebugButton();
            });
        m_BtnPhysicsDebugDimension->SetOnClick([this]()
            {
                switch (m_PhysicsDebugDimension)
                {
                    case PhysicsDebugDimension::Both: m_PhysicsDebugDimension = PhysicsDebugDimension::TwoD; break;
                    case PhysicsDebugDimension::TwoD: m_PhysicsDebugDimension = PhysicsDebugDimension::ThreeD; break;
                    default: m_PhysicsDebugDimension = PhysicsDebugDimension::Both; break;
                }
                UpdatePhysicsDebugButton();
            });
        m_BtnPhysicsDebugScope->SetOnClick([this]()
            {
                m_PhysicsDebugAllEntities = !m_PhysicsDebugAllEntities;
                UpdatePhysicsDebugButton();
            });
        m_BtnPhysicsColliderMode->SetOnClick([this]()
            {
                m_ShowPhysicsColliders = !m_ShowPhysicsColliders;
                UpdatePhysicsDebugOptionButtons();
            });
        m_BtnPhysicsMeshWireMode->SetOnClick([this]()
            {
                m_ShowPhysicsMeshWire = !m_ShowPhysicsMeshWire;
                UpdatePhysicsDebugOptionButtons();
            });
        m_BtnPhysicsBodyCenters->SetOnClick([this]()
            {
                m_ShowPhysicsBodyCenters = !m_ShowPhysicsBodyCenters;
                UpdatePhysicsDebugOptionButtons();
            });
        m_BtnPhysicsTriggerMode->SetOnClick([this]()
            {
                m_PhysicsDebugTriggersOnly = !m_PhysicsDebugTriggersOnly;
                UpdatePhysicsDebugOptionButtons();
            });

        m_BtnPlay->SetOnClick([this]() {
            if (!m_ActiveScene)
                return;

            if (!IsInPlayMode())
            {
                EnterPlayMode();
                return;
            }

            if (m_ActiveScene->GetState() == CCEngine::SceneState::Pause)
            {
                m_ActiveScene->SetSceneState(CCEngine::SceneState::Play);
                UpdatePlayModeButtons();
                return;
            }

            ExitPlayMode();
            });

        m_BtnPause->SetOnClick([this]() {
            TogglePausePlayMode();
            });

        m_BtnStop->SetOnClick([this]() {
            ExitPlayMode();
            });

        UpdatePlayModeButtons();
        UpdateSceneToolButtons();

        CCEngine::Application::Get()->GetWindow().SetRootUI(m_RootUI);
    }
}
