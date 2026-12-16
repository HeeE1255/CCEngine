#pragma once
#include "Core.h"
#include "Scene/Scene.h"
#include "Scene/Entity.h"
#include "Renderer/Model.h"
#include <string>
#include <memory>
#include <unordered_map>
#include <utility>
#include <filesystem>
#include <vector>
#include <array>

namespace CCEngine {
    struct ModelComponent;
    struct MaterialAsset;

    struct MaterialBindingEdit
    {
        std::filesystem::path Path;
        std::string Before;
        std::string After;
    };

    enum class ImageReferenceDomain : size_t
    {
        ScenesAndSceneHistory, AssetHistory, MaterialEditors, RuntimeExecution,
        ExternalConsumers, OtherEditorDomains, Count
    };

    enum class ImageReferenceCoverage { Unknown, Verified, Blocked };

    struct ImageReferenceDomainResult
    {
        ImageReferenceCoverage Coverage = ImageReferenceCoverage::Unknown;
        std::string Detail;
    };

    struct ExtractedImageAuditContext
    {
        std::vector<std::string> ReferenceDocuments;
        std::vector<std::filesystem::path> IncludedAssetPaths;
        std::vector<std::string> ProtectedReasons;
        // 기본값은 미확인이다. 수집기를 추가하지 않은 영역이 빈 목록이라는 이유로 안전 판정을 받으면 안 된다.
        std::array<ImageReferenceDomainResult, static_cast<size_t>(ImageReferenceDomain::Count)> Domains{};
    };

    struct ExtractedImageAuditSnapshot
    {
        struct Image
        {
            std::filesystem::path Path;
            std::string Metadata;
            std::string Record;
            std::string Fingerprint;
            std::filesystem::file_time_type Modified;
            bool ReviewCandidate = false;
            std::array<std::string, 3> MoveFingerprints;
        };
        std::filesystem::path ModelPath;
        std::filesystem::path Root;
        std::string ModelMetadata;
        std::string ModelFingerprint;
        uintmax_t ModelSize = 0;
        std::filesystem::file_time_type ModelModified;
        std::vector<Image> Images;
        std::vector<std::string> CoverageContract;
        bool ReferenceCoverageComplete = false;
        bool Complete = false;
    };

    struct ImageAuditLease
    {
        virtual ~ImageAuditLease() = default;
        virtual void Verify() const = 0;
        virtual void ReleaseMoveFiles(const std::vector<std::filesystem::path>& paths) = 0;
    };

    class CC_API ModelImporter
    {
    public:
        // 파일 경로와 씬을 넘겨주면, 모델을 파싱해서 씬에 조립하고 루트 엔티티를 반환합니다.
        static Entity ImportModel(Scene* scene, const std::string& filepath);
        static void ExpandModelRoot(Entity root);
        static void ClearCache();
        static bool ReimportMaterials(const std::string& filepath, bool adoptLegacyBaseline = false,
            std::vector<std::string>* refreshedMaterials = nullptr);
        static bool BindMaterial(const std::string& filepath, unsigned int slot, const std::string& expectedName, const std::string& materialPath);
        static bool PlanMaterialBinding(const std::string& filepath, unsigned int slot, const std::string& expectedName,
            const std::string& materialPath, std::vector<MaterialBindingEdit>& edits, std::string* previousBinding = nullptr);
        // 등록된 재질과 모델 전용 폴더의 명시 연결을 읽기만 한다. 중복 파일은 자동 수정하지 않는다.
        static std::vector<std::string> AuditMaterialBindings(const std::filesystem::path& modelPath);
        // 삭제 승인 목록이 아닌 보수적인 정리 검토 보고서다. 동적/미저장 참조는 별도 확인이 필요하다.
        static std::vector<std::string> AuditExtractedImages(const std::filesystem::path& modelPath,
            const std::filesystem::path& assetsRoot, const ExtractedImageAuditContext* context = nullptr,
            ExtractedImageAuditSnapshot* snapshot = nullptr, std::shared_ptr<ImageAuditLease>* lease = nullptr);
        // 두 스냅샷은 같은 메인 스레드 작업에서 비교한다. true여도 실제 삭제 권한이나 파일 잠금은 아니다.
        static bool ValidateExtractedImageSnapshots(const ExtractedImageAuditSnapshot& before,
            const ExtractedImageAuditSnapshot& current, std::vector<std::string>& diagnostics);
        // 전체 스냅샷은 유지하고 검토 대상만 별도로 전달한다. 성공은 삭제/이동 승인이 아니다.
        static bool ValidateExtractedImageSelection(const ExtractedImageAuditSnapshot& before,
            const ExtractedImageAuditSnapshot& current, const std::vector<std::filesystem::path>& selected,
            std::vector<std::string>& diagnostics);

    private:
        using ImportedMaterialMap = std::unordered_map<unsigned int,
            std::pair<std::string, std::shared_ptr<MaterialAsset>>>;
        static ImportedMaterialMap PrepareMaterials(const Model& model, bool reimport = false, bool adoptLegacyBaseline = false,
            int explicitSlot = -1, const std::string& explicitPath = {}, std::vector<MaterialBindingEdit>* bindingEdits = nullptr,
            std::string* previousBinding = nullptr, std::vector<std::string>* publishedMaterials = nullptr);
        // 내부에서 재귀적으로 트리를 구성하는 헬퍼 함수
        static void BuildTree(Scene* scene, const ModelNode& node, entt::entity parentHandle, bool isRootNode, ModelComponent& modelComponent, const ImportedMaterialMap& materials);
    };

}
