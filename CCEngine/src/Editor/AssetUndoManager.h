#pragma once

#include "Core.h"

#include <filesystem>
#include <string>
#include <vector>
#include <optional>
#include <functional>

namespace CCEngine
{
    class CC_API AssetUndoManager
    {
    public:
        enum class Kind
        {
            CreateFolder = 0,
            Rename,
            Move,
            Import,
            RecycleDelete,
            EditText
        };

        struct Item
        {
            std::filesystem::path FromPath;
            std::filesystem::path ToPath;
            std::filesystem::path BackupPath;
            std::filesystem::path BackupMetaPath;
            bool IsDirectory = false;
            std::string BeforeText;
            std::string AfterText;
            std::filesystem::path RecoveryJournalPath;
        };

        struct MaterialBindingChange
        {
            std::string ModelPath;
            unsigned int SourceSlot = 0;
            std::string BeforePath;
            std::string AfterPath;
            std::string BeforeGuid;
            std::string AfterGuid;
            std::string SourceName;
            std::string ModelGuid;
        };

        struct Command
        {
            Kind Operation = Kind::Move;
            std::string Label;
            std::vector<Item> Items;
            std::optional<MaterialBindingChange> BindingChange;
        };

        void Push(const Command& command);
        bool EditTextFile(const std::filesystem::path& path, const std::string& before, const std::string& after, const std::string& label);
        bool EditTextFiles(const std::vector<Item>& items, const std::string& label,
            const std::optional<MaterialBindingChange>& bindingChange = std::nullopt);
        void SetOnMaterialBindingChanged(std::function<bool(const MaterialBindingChange&, bool)> callback)
        { m_OnMaterialBindingChanged = std::move(callback); }
        bool CanUndo() const { return !m_UndoStack.empty(); }
        bool CanRedo() const { return !m_RedoStack.empty(); }
        bool Undo(std::filesystem::path* preferredDirectory = nullptr);
        bool Redo(std::filesystem::path* preferredDirectory = nullptr);
        bool Seek(size_t targetAppliedCount, std::filesystem::path* preferredDirectory = nullptr);
        size_t GetAppliedCount() const { return m_UndoStack.size(); }
        std::vector<std::string> GetHistoryLabels() const;
        void CollectImageAuditReferences(std::vector<std::string>& documents, std::vector<std::string>& protectionReasons) const;

        bool PrepareDeleteBackup(const std::filesystem::path& source, Item& item) const;
        bool PrepareImportBackup(const std::filesystem::path& importedPath, Item& item) const;

    private:
        bool ApplyCommand(const Command& command, bool undo, std::filesystem::path* preferredDirectory);
        bool MoveAssetBundle(const std::filesystem::path& from, const std::filesystem::path& to, bool isDirectory) const;
        bool RemoveCreatedAssetForUndo(const Item& item) const;
        bool RestoreAssetFromBackupTo(const Item& item, const std::filesystem::path& targetPath, const std::string& logPrefix) const;
        bool RestoreDeletedAssetFromBackup(const Item& item) const;
        void CleanupCommandBackups(const Command& command) const;
        std::filesystem::path MakeDeleteBackupPath(const std::filesystem::path& source) const;
        std::string FormatLabel(const Command& command) const;
        std::filesystem::path GetPreferredDirectory(const Command& command) const;

        // 에셋 히스토리는 디스크 상태를 움직이므로 패널별로 나누지 않는다.
        // 여러 에셋 브라우저가 열려도 같은 프로젝트 히스토리를 바라봐야 한다.
        std::vector<Command> m_UndoStack;
        std::vector<Command> m_RedoStack;
        bool m_RecoveryRequired = false;
        std::function<bool(const MaterialBindingChange&, bool)> m_OnMaterialBindingChanged;
        static constexpr size_t s_MaxCommands = 100;
    };
}
