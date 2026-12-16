#pragma once

#include "Core.h"

#include <filesystem>
#include <string>
#include <vector>
#include <functional>
#include <cstdint>

namespace CCEngine
{
    struct ExternalAssetReferences
    {
        bool Complete = false;
        std::vector<std::filesystem::path> Paths;
        std::vector<std::string> Guids;
        std::string Reason;
    };

    struct ExternalAssetReferenceAudit
    {
        bool Complete = false;
        uint64_t Revision = 0;
        std::vector<uint64_t> ProviderTokens;
        std::vector<std::filesystem::path> Paths;
        std::vector<std::string> Guids;
        std::vector<std::string> ProtectionReasons;
    };
    enum class AssetKind
    {
        Unknown = 0,
        Scene,
        Prefab,
        Material,
        Shader,
        VisualShader,
        AnimatorController,
        Avatar,
        Model,
        Texture,
        Audio,
        Script
    };

    struct AssetMetadata
    {
        std::string Guid;
        AssetKind Type = AssetKind::Unknown;
        std::filesystem::path SourcePath;
        std::string Importer;
        std::string FileHash;
        uint32_t Version = 1;
    };

    struct AssetReferenceIssue
    {
        std::filesystem::path SourceFile;
        std::string JsonLocation;
        std::string ReferenceKind;
        std::string Guid;
        std::string StoredPath;
        std::string ResolvedPath;
        std::string Message;
        bool Repaired = false;
    };

    struct AssetReferenceValidationReport
    {
        uint32_t FilesScanned = 0;
        uint32_t ReferencesChecked = 0;
        uint32_t RepairedReferences = 0;
        uint32_t MissingReferences = 0;
        std::vector<AssetReferenceIssue> Issues;
    };

    struct AssetImportResult
    {
        bool Success = false;
        bool SourceMissing = false;
        bool WasChanged = false;
        AssetKind Type = AssetKind::Unknown;
        std::filesystem::path SourcePath;
        std::string Guid;
        std::string Importer;
        std::string Message;
    };

    struct AssetRefreshReport
    {
        uint32_t FilesScanned = 0;
        uint32_t Imported = 0;
        uint32_t Reimported = 0;
        uint32_t Unchanged = 0;
        uint32_t Failed = 0;
        std::vector<AssetImportResult> Results;
    };

    enum class AssetFileMoveStatus { Rejected, Completed, RolledBack, RecoveryRequired };

    struct AssetFileMoveResult
    {
        AssetFileMoveStatus Status = AssetFileMoveStatus::Rejected;
        std::filesystem::path RecoveryJournal;
        std::string Message;
    };

    class CC_API AssetDatabase
    {
    public:
        static void Scan(const std::filesystem::path& rootDirectory = "assets");
        static void ScanIfNeeded(const std::filesystem::path& rootDirectory = "assets");
        static bool LoadRuntimeManifest(const std::filesystem::path& manifestPath, std::string& error);
        static void Shutdown();
        static void MarkDirty(const std::filesystem::path& rootDirectory = {});

        static std::string GetGuidFromPath(const std::filesystem::path& assetPath);
        static std::filesystem::path GetPathFromGuid(const std::string& guid);
        static std::vector<std::filesystem::path> GetAssetPaths(AssetKind kind);
        static std::filesystem::path GetPathFromAddress(const std::string& address);

        static AssetKind GetAssetKind(const std::filesystem::path& assetPath);
        static std::filesystem::path GetMetaPath(const std::filesystem::path& assetPath);

        static bool EnsureMetaFile(const std::filesystem::path& assetPath);
        static AssetImportResult ReimportAsset(const std::filesystem::path& assetPath, bool force = true);
        static AssetRefreshReport RefreshAssets(const std::filesystem::path& rootDirectory = "assets", bool forceReimport = false);
        static bool MoveAsset(const std::filesystem::path& from, const std::filesystem::path& to);
        static bool RenameAsset(const std::filesystem::path& assetPath, const std::string& newName);
        static bool DeleteAsset(const std::filesystem::path& assetPath);
        static bool RecycleAsset(const std::filesystem::path& assetPath);
        static std::filesystem::path GetGeneratedRecordPath(const std::filesystem::path& path);
        // DB 등록 없이 파일 묶음만 이동한다. Undo 백업에도 같은 실패 복구 규칙을 적용한다.
        static bool MoveAssetBundleFiles(const std::filesystem::path& from, const std::filesystem::path& to);
        // 일반 파일의 명시적 목록이다. meta/생성 기록 포함은 호출자가 결정하며 부모 폴더는 미리 존재해야 한다.
        // finalValidation은 전체 잠금 이후 같은 스레드에서 호출된다. UI/재진입/파일 변경 없이 판단만 반환해야 한다.
        // 인자는 files와 같은 순서의 v2 복구 fingerprint이며 이미지 생성 기록의 raw FNV와 다르다.
        static AssetFileMoveResult MoveAssetFileBatch(
            const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& files,
            const std::function<bool(const std::vector<std::string>&)>& finalValidation);
        static AssetFileMoveResult QuarantineAssetFiles(const std::vector<std::filesystem::path>& files,
            const std::function<bool(const std::vector<std::string>&)>& finalValidation);
        static bool PrepareAssetQuarantineStorage();
        static std::vector<std::filesystem::path> GetAssetQuarantineRecords();
        static bool RestoreAssetQuarantine(const std::filesystem::path& record);
        static std::vector<std::filesystem::path> GetPendingAssetRecoveryJournals();
        static bool RecoverAssetBundleMove(const std::filesystem::path& journal);
        struct TextRecoveryEntry { std::filesystem::path Path; std::string Before, After; bool Existed = true; };
        static bool PlanNewMaterialRecovery(const std::filesystem::path& path, const std::string& contents,
            std::vector<TextRecoveryEntry>& entries);
        static std::filesystem::path BeginTextEditRecovery(const std::vector<TextRecoveryEntry>& entries, bool modelReimport = false);
        // 에디터 스레드 전용. 공급자는 살아 있는 동안 등록을 유지하고 안전하게 해제한 뒤 코드를 언로드한다.
        static uint64_t RegisterReferenceProvider(const std::string& owner, std::function<ExternalAssetReferences()> collect);
        static bool UnregisterReferenceProvider(uint64_t token);
        static ExternalAssetReferenceAudit CollectExternalReferences();
        static std::filesystem::path BeginAssetMoveRecovery(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& moves);
        static std::filesystem::path RegisterDeleteBackupRecovery(const std::filesystem::path& source,
            const std::filesystem::path& backup, const std::filesystem::path& journal = {});
        static bool CompleteAssetRecoveryJournal(const std::filesystem::path& journal);
        static bool DeleteMetaFile(const std::filesystem::path& assetPath);
        static AssetReferenceValidationReport ValidateProjectReferences(const std::filesystem::path& rootDirectory = "assets", bool repairFiles = true);
        static AssetReferenceValidationReport ValidateKnownProjectReferences(const std::filesystem::path& rootDirectory = "assets", bool repairFiles = true, bool logCleanReport = false);

        static std::string AssetKindToString(AssetKind kind);
        static AssetKind AssetKindFromString(const std::string& text);
    };
}
