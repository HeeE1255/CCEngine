#pragma once
#include "Core.h"
#include "Core/Layer.h"
#include "Scene/Scene.h"
#include "Renderer/Framebuffer.h"
#include "Renderer/MaterialAsset.h"
#include "Editor/EditorCamera.h"
#include "Editor/AssetFileWatcher.h"
#include "Editor/AssetUndoManager.h"
#include "Editor/AssetPickerService.h"
#include "Editor/AnimatorEditorService.h"
#include "Editor/EditorUndoManager.h"
#include "Core/ConsoleLog.h"
#include "Core/ProjectSettings.h"

//#include "imgui.h" 
//#include "ImGuizmo.h"
#include <DirectXMath.h>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

// 자체 UI 시스템 헤더
#include "UI/Panel.h"
#include "UI/ImageWidget.h"
#include "UI/Button.h"
#include "UI/AssetBrowserPanel.h"
#include "UI/AssetReferenceValidatorPanel.h"
#include "UI/BuildSettingsPanel.h"
#include "UI/ConsolePanel.h"
#include "UI/ProjectSettingsPanel.h"
#include "UI/WindowPanel.h"
#include "UI/VBoxContainer.h"
#include "UI/HierarchyPanel.h"
#include "UI/InspectorPanel.h"
#include "UI/KeyBindingInput.h"
#include "UI/MaterialGraphPanel.h"
#include "GizmoSystem.h"

#include <chrono>

namespace CCEngine {
    struct ExtractedImageAuditSnapshot;
    struct ImageAuditLease;

    class CC_API EditorLayer : public Layer
    {
    public:
        EditorLayer();
        virtual ~EditorLayer() = default;

        virtual void OnAttach() override;
        virtual void OnDetach() override;
        virtual void OnUpdate(float deltaTime) override;
        virtual void OnEvent(Event& e) override;
        virtual void OnImGuiRender() override;

    private:
        enum class SceneGridMode
        {
            Off,
            RGB,
            Gray
        };

        enum class PhysicsDebugDimension
        {
            Both,
            TwoD,
            ThreeD
        };

        bool SaveScene();
        bool SaveSceneAs();
        void OpenScene();
        void OpenScene(const std::string& filepath);
        void LoadSceneAdditive(const std::string& filepath);
        void SaveSelectedPrefab();
        void SaveSelectedPrefabToCurrentAssetFolder();
        void SavePrefabToDirectory(Entity entity, const std::filesystem::path& directory);
        void InstantiatePrefab();
        void InstantiatePrefab(const std::string& filepath);
        void ImportModelAsset(const std::string& filepath);
        void HandleAssetDropped(const std::string& filepath, const std::string& assetType, float mouseX, float mouseY);
        bool ApplyTextureAssetToEntity(Entity entity, const std::string& filepath);
        bool ApplyMaterialAssetToEntity(Entity entity, const std::string& filepath);
        bool AssignAnimatorControllerToEntity(Entity entity, const std::filesystem::path& controllerPath, bool openGraph);
        void BeginMaterialBinding(const std::string& modelPath);
        void BeginAssetPick(const std::string& label, const std::vector<std::string>& acceptedTypes,
            std::function<bool(const std::filesystem::path&, const std::string&)> onPicked,
            std::function<void()> onClosed = {});
        void BeginBuildAlwaysIncludePick();
        void BeginAnimatorClipPick(Entity entity, int layerIndex, int stateIndex);
        bool ApplyAnimatorClipAssetToState(Entity entity, int layerIndex, int stateIndex, const std::filesystem::path& assetPath);
        void SelectAssetForInspection(const std::filesystem::path& assetPath, const std::string& assetType);
        void ClearMissingInspectorAssetSelections();
        void ApplyMaterialAssetPreview(const std::filesystem::path& materialPath, const MaterialAsset& material);
        void RefreshMaterialAssetReferences(const std::filesystem::path& materialPath, const MaterialAsset* prepared = nullptr);
        bool ApplyMaterialBindingToScenes(const AssetUndoManager::MaterialBindingChange& change, bool undo);
        bool RefreshReimportedMaterials(const std::vector<std::string>& paths,
            const std::vector<TextureReloadRequest>& directTextures = {},
            std::vector<std::shared_ptr<Texture2D>>* preparedDirectTextures = nullptr);
        bool RefreshChangedTextures(const std::vector<std::filesystem::path>& paths);
        std::vector<std::string> AuditExtractedImages(const std::filesystem::path& model, const std::filesystem::path& root, bool recheck,
            std::shared_ptr<ImageAuditLease>* lease = nullptr);
        std::vector<std::string> CleanupExtractedImages(const std::filesystem::path& model, const std::filesystem::path& root);
        std::shared_ptr<ExtractedImageAuditSnapshot> m_ExtractedImageAuditBaseline;
        uint64_t m_ScriptReferenceProvider = 0;
        Entity PickSceneEntityAt(float mouseX, float mouseY) const;
        void ShowObjectContextMenu(float x, float y, bool allowDelete);
        void ShowMeshObjectSubmenu();
        void HideObjectContextMenu();
        Entity CreateEmptyObject();
        Entity CreatePrimitiveObject(const std::string& name, int meshType);
        Entity CreateLightObject();
        Entity CreateCameraObject();
        void DeleteSelectedObject();
        void DuplicateSelectedObject();
        void HandleShortcuts();
        bool CommitPendingScriptFields();
        void UpdateGameKeyboardTarget();
        bool HandleGlobalKeyPressed(KeyPressedEvent& e);
        void ConfigureUndoManager();
        UI::AssetBrowserPanel* FindAssetBrowserAt(float mouseX, float mouseY) const;
        void RememberActiveAssetBrowserFromMouse(float mouseX, float mouseY);
        bool TryUndoAssetOperation();
        bool TryRedoAssetOperation();
        void RebuildHistoryPanel();
        void MarkHistoryPanelDirty();
        void RefreshEditorSelection(Entity selected = {});
        void RebindScenePanels(Entity selected = {});
        void SetActiveScene(Scene* scene, Entity selected = {});
        bool IsInPlayMode() const;
        bool EnterPlayMode();
        bool ExitPlayMode();
        void TogglePausePlayMode();
        void UpdatePlayModeButtons();
        void FrameSelectedEntity();
        void UpdateSceneToolButtons();
        void ConfigureColliderEditCallbacks(UI::InspectorPanel* inspector);
        void RefreshColliderEditInspectors();
        void SetCurrentSceneAsProjectStartScene();
        void OpenProjectStartScene();
        bool SaveProjectSettings();
        void RestartEditorForGraphicsAPI();
        std::string CaptureSceneSnapshot() const;
        bool HasUnsavedSceneChanges() const;
        void UpdateSavedSceneSnapshot();
        void ApplyProjectGameResolution();
        void ValidateAssetReferences(bool fullScan);
        void QueueAssetReferenceValidation();
        void ProcessAssetFileWatcher();
        void OpenEditorWindow(int windowKind);
        void OpenProjectSettingsWindow();
        void OpenBuildSettingsWindow();
        void NavigateToBuildDiagnostic(const GameBuildMessage& message);
        void OpenAssetReferenceValidatorWindow();
        void OpenMaterialGraphEditorWindow(const std::filesystem::path& graphPath);
        void OpenAnimatorGraphEditorWindow(Entity entity);
        void OpenCodeAssetInExternalEditor(const std::filesystem::path& assetPath);
        void OpenKeyBindingPickerWindow(UI::KeyBindingInput* targetInput);
        void ProcessAnimatorGraphOpenRequests();
        void BringEditorOverlaysToFront();
        void RenderPhysicsDebugView(const PerspectiveCamera& camera, const std::vector<Entity>& selectedEntities);
        void RenderRootMotionDebugView(const PerspectiveCamera& camera, const std::vector<Entity>& selectedEntities);
        void RenderSceneGrid(const PerspectiveCamera& camera);
        void UpdatePhysicsDebugButton();
        void UpdatePhysicsDebugOptionButtons();
        void UpdateSceneGridButton();
        void UpdateSceneHDRButtons();
        void UpdateRootMotionDebugButton();
        void UpdateRootMotionDebugOptionButtons();
        void ClearRootMotionDebugPaths();
        void SetRootMotionDebugPathLimit(size_t maxPoints);
        void HideRootMotionDebugDropdown();
        void HidePhysicsDebugDropdown();
        bool CreateAnimatorStateMachineTestScene();
        bool RunEditorQualityAssurance(bool closeWhenFinished);

    private:
        void BuildEditorUI();
        void RefreshHierarchy();

        bool m_NeedsHierarchyRefresh = false; // 재조립 트리거 (메모리 뻑 방지용)
        std::unordered_set<entt::entity> m_ExpandedNodes; // 열려있는(Expanded) 엔티티들의 ID를 기억하는 장부

        EditorUndoManager m_UndoManager;
        AssetUndoManager m_AssetUndoManager;
        AssetPickerService m_AssetPickerService;
        AnimatorEditorService m_AnimatorEditorService;
        AssetFileWatcher m_AssetFileWatcher;
        bool m_HistoryPanelDirty = false;
        std::string m_LastHistoryPanelSignature;
        bool m_PendingAssetReferenceValidation = false;
        std::chrono::steady_clock::time_point m_AssetReferenceValidationRequestedAt = {};
        bool m_PendingAssetFileRefresh = false;
        std::chrono::steady_clock::time_point m_AssetFileRefreshRequestedAt = {};
        std::vector<std::filesystem::path> m_PendingAssetFileWatcherPaths;
        bool m_RunEditorQAOnStartup = false;
        bool m_CloseAfterEditorQA = false;
        bool m_EditorQACompleted = false;
        int m_EditorQAFramesAfterAttach = 0;

        Scene* m_ActiveScene = nullptr;
        Scene* m_EditorScene = nullptr;
        Framebuffer* m_Framebuffer = nullptr;
        Framebuffer* m_GameFramebuffer = nullptr;

        DirectX::XMFLOAT2 m_ViewportSize = { 1280.f, 720.f };
        DirectX::XMFLOAT2 m_GameViewportSize = { 1280.f, 720.f };
        EditorCamera m_Camera;

        float m_ClearColor[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
        bool m_IsSPressedLastFrame = false;
        std::string m_CurrentScenePath = "";
        std::string m_SavedSceneSnapshot;
        ProjectSettings m_ProjectSettings;

        int m_GizmoType = 0;

        // ==========================================
        // [자체 UI 시스템 위젯 트리 포인터들]
        // ==========================================
        UI::Panel* m_RootUI = nullptr;

        // 1. 최상단 타이틀 바 (OS 윈도우 조작용)
        UI::Panel* m_TitleBarPanel = nullptr;
        UI::Button* m_BtnCloseMain = nullptr;

        // 2. 메뉴바 & 드롭다운 (기존)
        UI::Panel* m_MenuBarPanel = nullptr;
        UI::Button* m_BtnFileMenu = nullptr;       // 메뉴바의 "File" 버튼
        UI::Button* m_BtnEditMenu = nullptr;
        UI::Button* m_BtnWindowMenu = nullptr;
        UI::Panel* m_FileDropdownPanel = nullptr;  // 드롭다운 창(배경)
        UI::Panel* m_EditDropdownPanel = nullptr;
        UI::Panel* m_WindowDropdownPanel = nullptr;
        UI::Button* m_BtnOpen = nullptr;
        UI::Button* m_BtnSave = nullptr;
        UI::Button* m_BtnSaveAs = nullptr;
        UI::Button* m_BtnSavePrefab = nullptr;
        UI::Button* m_BtnInstantiatePrefab = nullptr;
        UI::Button* m_BtnBuildSettings = nullptr;
        UI::Button* m_BtnExit = nullptr;
        UI::Button* m_BtnEditUndo = nullptr;
        UI::Button* m_BtnEditRedo = nullptr;
        UI::Button* m_BtnEditDuplicate = nullptr;
        UI::Button* m_BtnProjectSettings = nullptr;
        std::vector<UI::Button*> m_WindowMenuButtons;

        // 3. 좌/우 패널
        UI::HierarchyPanel* m_HierarchyPanel = nullptr;
        UI::InspectorPanel* m_InspectorPanel = nullptr;
        UI::AssetBrowserPanel* m_AssetBrowserPanel = nullptr;
        UI::AssetBrowserPanel* m_ActiveAssetBrowserPanel = nullptr;
        UI::WindowPanel* m_HistoryPanel = nullptr;
        UI::ConsolePanel* m_ConsolePanel = nullptr;
        UI::ProjectSettingsPanel* m_ProjectSettingsPanel = nullptr;
        UI::BuildSettingsPanel* m_BuildSettingsPanel = nullptr;
        UI::AssetReferenceValidatorPanel* m_AssetReferenceValidatorPanel = nullptr;
        UI::MaterialGraphPanel* m_MaterialGraphPanel = nullptr;
        UI::Panel* m_HistoryContentPanel = nullptr;
        UI::VBoxContainer* m_HierarchyContainer = nullptr;


        // 4. 상단 툴바 (Play 로직)
        UI::Panel* m_ToolbarPanel = nullptr;
        UI::Button* m_BtnPlay = nullptr;
        UI::Button* m_BtnPause = nullptr;
        UI::Button* m_BtnStop = nullptr;
        UI::Button* m_BtnToolSelect = nullptr;
        UI::Button* m_BtnToolMove = nullptr;
        UI::Button* m_BtnToolRotate = nullptr;
        UI::Button* m_BtnToolScale = nullptr;
        UI::Button* m_BtnToolCollider = nullptr;
        UI::Button* m_BtnToolSpace = nullptr;
        UI::Button* m_BtnToolPivot = nullptr;
        UI::Button* m_BtnToolSnap = nullptr;
        UI::Button* m_BtnToolFrame = nullptr;
        UI::Button* m_BtnToolOptions = nullptr;
        UI::Panel* m_ToolOptionsDropdownPanel = nullptr;
        UI::Button* m_BtnSceneViewOptions = nullptr;
        UI::Panel* m_SceneViewDropdownPanel = nullptr;
        UI::Button* m_BtnSceneGrid = nullptr;
        UI::Button* m_BtnSceneHDR = nullptr;
        UI::Button* m_BtnSceneExposureDown = nullptr;
        UI::Button* m_BtnSceneExposureUp = nullptr;
        UI::Button* m_BtnSceneToneMapping = nullptr;
        UI::Button* m_BtnPhysicsDebug = nullptr;
        UI::Panel* m_PhysicsDebugDropdownPanel = nullptr;
        UI::Button* m_BtnPhysicsDebugEnabled = nullptr;
        UI::Button* m_BtnPhysicsDebugDimension = nullptr;
        UI::Button* m_BtnPhysicsDebugScope = nullptr;
        UI::Button* m_BtnPhysicsColliderMode = nullptr;
        UI::Button* m_BtnPhysicsMeshWireMode = nullptr;
        UI::Button* m_BtnPhysicsBodyCenters = nullptr;
        UI::Button* m_BtnPhysicsTriggerMode = nullptr;
        UI::Button* m_BtnPhysicsLegendColliders = nullptr;
        UI::Button* m_BtnPhysicsLegendBodies = nullptr;
        UI::Button* m_BtnRootMotionDebug = nullptr;
        UI::Button* m_BtnRootMotionOptions = nullptr;
        UI::Button* m_BtnRootMotionClear = nullptr;
        UI::Button* m_BtnRootMotionPathShorter = nullptr;
        UI::Button* m_BtnRootMotionPathLonger = nullptr;
        UI::Panel* m_RootMotionDebugDropdownPanel = nullptr;
        UI::Button* m_BtnRootMotionScopeMode = nullptr;
        UI::Button* m_BtnRootMotionPathMode = nullptr;
        UI::Button* m_BtnRootMotionRootMode = nullptr;
        UI::Button* m_BtnRootMotionDeltaMode = nullptr;
        UI::Button* m_BtnRootMotionRotationMode = nullptr;
        UI::Panel* m_ObjectContextMenuPanel = nullptr;
        UI::Panel* m_MeshObjectSubmenuPanel = nullptr;
        UI::Button* m_BtnCreateEmpty = nullptr;
        UI::Button* m_BtnCreateMeshObject = nullptr;
        UI::Button* m_BtnCreateLight = nullptr;
        UI::Button* m_BtnCreateCamera = nullptr;
        UI::Button* m_BtnCreatePrefab = nullptr;
        UI::Button* m_BtnCreateCube = nullptr;
        UI::Button* m_BtnCreateSphere = nullptr;
        UI::Button* m_BtnCreateCapsule = nullptr;
        UI::Button* m_BtnCreateCylinder = nullptr;
        UI::Button* m_BtnCreatePlane = nullptr;
        UI::Button* m_BtnCreateQuad = nullptr;
        UI::Button* m_BtnCreateTorus = nullptr;
        UI::Button* m_BtnDeleteObject = nullptr;

        // 5. 화면 위젯
        UI::WindowPanel* m_ViewportWindow = nullptr;
        UI::WindowPanel* m_GameWindow = nullptr;
        UI::ImageWidget* m_ViewportWidget = nullptr;
        UI::ImageWidget* m_GameViewWidget = nullptr;
        std::vector<UI::ImageWidget*> m_ViewportWidgets;
        std::vector<UI::ImageWidget*> m_GameViewWidgets;
        std::vector<UI::WindowPanel*> m_ViewportWindows;
        std::vector<UI::WindowPanel*> m_GameWindows;
        std::vector<UI::WindowPanel*> m_HistoryPanels;
        std::vector<UI::HierarchyPanel*> m_HierarchyPanels;
        std::vector<UI::InspectorPanel*> m_InspectorPanels;
        std::vector<UI::AssetBrowserPanel*> m_AssetBrowserPanels;
        std::unordered_set<std::string> m_BlockedMaterialPreviewPaths;
        std::vector<UI::ConsolePanel*> m_ConsolePanels;
        std::vector<UI::Panel*> m_HistoryContentPanels;

        GizmoSystem m_GizmoSystem;

        Entity m_PrefabDragEntity = {};
        bool m_IsDraggingPrefabToAssetBrowser = false;
        bool m_IsMultiTransformUndoOpen = false;
        bool m_IsColliderEditUndoOpen = false;
        uint64_t m_LastInspectorSelectionRevision = 0;
        float m_PrefabDragStartX = 0.0f;
        float m_PrefabDragStartY = 0.0f;
        std::chrono::steady_clock::time_point m_LastViewportRightClickTime = {};
        float m_LastViewportRightClickX = 0.0f;
        float m_LastViewportRightClickY = 0.0f;
        bool m_ShowPhysicsDebug = false;
        PhysicsDebugDimension m_PhysicsDebugDimension = PhysicsDebugDimension::Both;
        bool m_PhysicsDebugAllEntities = false;
        bool m_ShowPhysicsColliders = true;
        bool m_ShowPhysicsMeshWire = false;
        bool m_ShowPhysicsBodyCenters = true;
        bool m_PhysicsDebugTriggersOnly = false;
        SceneGridMode m_SceneGridMode = SceneGridMode::RGB;
        bool m_SceneHDRPreview = false;
        float m_SceneExposureEV = 0.0f;
        int m_SceneToneMapping = 1;
        bool m_ShowRootMotionDebug = false;
        bool m_RootMotionDebugAllAnimators = false;
        bool m_ShowRootMotionPath = true;
        bool m_ShowRootMotionRoot = true;
        bool m_ShowRootMotionDelta = true;
        bool m_ShowRootMotionRotation = true;
        size_t m_RootMotionDebugPathLimit = 128;

    };

}
