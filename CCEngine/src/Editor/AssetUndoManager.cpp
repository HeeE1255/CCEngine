#include "Editor/AssetUndoManager.h"

#include "Core/AssetDatabase.h"
#include "Core/AtomicFile.h"
#include "Core/ConsoleLog.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <fstream>
#include <random>
#include <set>
#include <cctype>
#include <cwctype>
#include <Windows.h>
#include "Renderer/ModelImporter.h"
#include "json.hpp"

namespace CCEngine
{
    void AssetUndoManager::CollectImageAuditReferences(std::vector<std::string>& documents,
        std::vector<std::string>& protectionReasons) const
    {
        size_t bytes = 0;
        for (const auto& document : documents) bytes += document.size();
        const auto append = [&](std::string document)
        {
            bytes += document.size();
            if (bytes > 32u * 1024u * 1024u) throw std::runtime_error("Asset history reference budget exceeded");
            documents.push_back(std::move(document));
        };
        if (m_RecoveryRequired || !AssetDatabase::GetPendingAssetRecoveryJournals().empty())
            protectionReasons.push_back("unresolved asset recovery must be completed before cleanup");
        const auto root = (std::filesystem::current_path() / ".ccengine" / "AssetUndoTrash").lexically_normal();
        std::set<std::filesystem::path> visited;
        size_t entries = 0;
        const auto collectFile = [&](const std::filesystem::path& path)
        {
            const auto absolute = std::filesystem::absolute(path).lexically_normal();
            if (!visited.insert(absolute).second) return;
            if (++entries > 20000) throw std::runtime_error("Asset history entry budget exceeded");
            const auto relative = absolute.lexically_relative(root);
            if (relative.empty() || relative.is_absolute()) throw std::runtime_error("Invalid asset history path");
            auto current = root;
            const auto parentAttributes = GetFileAttributesW(root.parent_path().c_str());
            const auto rootAttributes = GetFileAttributesW(root.c_str());
            if (parentAttributes == INVALID_FILE_ATTRIBUTES || (parentAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                rootAttributes == INVALID_FILE_ATTRIBUTES || (rootAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                throw std::runtime_error("Asset history root is missing or redirected");
            for (const auto& part : relative)
            {
                if (part == "..") throw std::runtime_error("Asset history path escaped backup root");
                current /= part;
                const auto attributes = GetFileAttributesW(current.c_str());
                if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    throw std::runtime_error("Asset history entry is missing or redirected");
            }
            append(nlohmann::json(absolute.generic_string()).dump());
            if (std::filesystem::is_directory(absolute)) return;
            if (!std::filesystem::is_regular_file(absolute)) throw std::runtime_error("Unsupported asset history entry");
            auto extension = absolute.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const auto kind = AssetDatabase::GetAssetKind(absolute);
            const bool json = extension == ".json" || extension == ".meta" || extension == ".ccgenerated" ||
                extension == ".gltf" || kind == AssetKind::Scene || kind == AssetKind::Prefab ||
                kind == AssetKind::Material || kind == AssetKind::VisualShader ||
                kind == AssetKind::AnimatorController || kind == AssetKind::Avatar;
            if (!json)
            {
                if (kind != AssetKind::Texture)
                    protectionReasons.push_back("opaque/script asset history reference coverage unavailable: " + absolute.filename().string());
                else if (!std::filesystem::exists(AssetDatabase::GetMetaPath(absolute)))
                    protectionReasons.push_back("texture backup identity is missing: " + absolute.filename().string());
                return;
            }
            const auto size = std::filesystem::file_size(absolute);
            const auto modified = std::filesystem::last_write_time(absolute);
            if (size > 8u * 1024u * 1024u || size + bytes > 32u * 1024u * 1024u)
                throw std::runtime_error("Asset history JSON budget exceeded");
            std::ifstream input(absolute, std::ios::binary);
            if (!input) throw std::runtime_error("Cannot read asset history JSON");
            std::string text(static_cast<size_t>(size), '\0');
            input.read(text.data(), static_cast<std::streamsize>(text.size()));
            if (!input || input.peek() != std::char_traits<char>::eof() || size != std::filesystem::file_size(absolute) ||
                modified != std::filesystem::last_write_time(absolute)) throw std::runtime_error("Asset history changed while reading");
            if (extension == ".meta")
            {
                const auto metadata = nlohmann::json::parse(text);
                if (!metadata.is_object() || !metadata.contains("guid") || !metadata["guid"].is_string() ||
                    metadata["guid"].get<std::string>().empty())
                    protectionReasons.push_back("backup metadata has no valid identity: " + absolute.filename().string());
            }
            append(std::move(text));
        };
        const auto collectStack = [&](const std::vector<Command>& stack)
        {
            for (const auto& command : stack)
                for (const auto& item : command.Items)
                {
                    append(nlohmann::json::array({item.FromPath.generic_string(), item.ToPath.generic_string(),
                        item.BackupPath.generic_string()}).dump());
                    // 현재 디스크뿐 아니라 Undo/Redo가 되살릴 과거 재질 값도 참조다.
                    if (!item.BeforeText.empty()) append(item.BeforeText);
                    if (!item.AfterText.empty()) append(item.AfterText);
                    if (item.BackupPath.empty()) continue;
                    if (!std::filesystem::exists(item.BackupPath))
                    {
                        const bool sourceExists = !item.FromPath.empty() && std::filesystem::exists(item.FromPath);
                        const bool targetExists = !item.ToPath.empty() && std::filesystem::exists(item.ToPath);
                        if (!sourceExists && !targetExists)
                            protectionReasons.push_back("asset history backup and original are both missing");
                        continue;
                    }
                    collectFile(item.BackupPath);
                    if (std::filesystem::is_directory(item.BackupPath))
                    {
                        for (const auto& entry : std::filesystem::recursive_directory_iterator(item.BackupPath)) collectFile(entry.path());
                    }
                    else
                    {
                        for (const auto& sidecar : {AssetDatabase::GetMetaPath(item.BackupPath), AssetDatabase::GetGeneratedRecordPath(item.BackupPath)})
                            if (std::filesystem::exists(sidecar)) collectFile(sidecar);
                    }
                }
        };
        collectStack(m_UndoStack);
        collectStack(m_RedoStack);
        // 재시작으로 Undo 스택이 비어도 백업은 남는다. 등록된 항목은 visited로 중복 읽기를 피한다.
        if (std::filesystem::exists(root))
        {
            collectFile(root);
            for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) collectFile(entry.path());
        }
    }

    bool AssetUndoManager::EditTextFile(const std::filesystem::path& path, const std::string& before,
        const std::string& after, const std::string& label)
    {
        if (m_RecoveryRequired || before == after) return false;
        Command command;
        command.Operation = Kind::EditText;
        command.Label = label;
        Item item;
        item.FromPath = path;
        item.BeforeText = before;
        item.AfterText = after;
        command.Items.push_back(std::move(item));
        if (!ApplyCommand(command, false, nullptr)) return false;
        Push(command);
        return true;
    }

    void AssetUndoManager::Push(const Command& command)
    {
        if (m_RecoveryRequired)
        {
            ConsoleLog::Error("Asset history is blocked after rollback failure. Preserve recovery files and restart after recovery.");
            return;
        }
        if (command.Items.empty())
            return;

        m_UndoStack.push_back(command);
        if (m_UndoStack.size() > s_MaxCommands)
        {
            Command oldCommand = m_UndoStack.front();
            m_UndoStack.erase(m_UndoStack.begin());

            CleanupCommandBackups(oldCommand);
        }

        for (const Command& redoCommand : m_RedoStack)
            CleanupCommandBackups(redoCommand);
        m_RedoStack.clear();
    }

    bool AssetUndoManager::EditTextFiles(const std::vector<Item>& items, const std::string& label,
        const std::optional<MaterialBindingChange>& bindingChange)
    {
        if (m_RecoveryRequired || items.empty() || items.size() > 2) return false;
        Command command;
        command.Operation = Kind::EditText;
        command.Label = label;
        command.BindingChange = bindingChange;
        for (const auto& item : items)
            if (item.BeforeText != item.AfterText) command.Items.push_back(item);
        if (command.Items.empty()) return true;
        if (!ApplyCommand(command, false, nullptr)) return false;
        Push(command);
        return true;
    }

    bool AssetUndoManager::Undo(std::filesystem::path* preferredDirectory)
    {
        if (m_RecoveryRequired || m_UndoStack.empty())
            return false;

        Command command = m_UndoStack.back();
        if (!ApplyCommand(command, true, preferredDirectory))
            return false;

        m_UndoStack.pop_back();
        m_RedoStack.push_back(command);
        ConsoleLog::Info("Asset Undo: " + command.Label);
        return true;
    }

    bool AssetUndoManager::Redo(std::filesystem::path* preferredDirectory)
    {
        if (m_RecoveryRequired || m_RedoStack.empty())
            return false;

        Command command = m_RedoStack.back();
        if (!ApplyCommand(command, false, preferredDirectory))
            return false;

        m_RedoStack.pop_back();
        m_UndoStack.push_back(command);
        ConsoleLog::Info("Asset Redo: " + command.Label);
        return true;
    }

    bool AssetUndoManager::Seek(size_t targetAppliedCount, std::filesystem::path* preferredDirectory)
    {
        const size_t totalCommands = m_UndoStack.size() + m_RedoStack.size();
        targetAppliedCount = (std::min)(targetAppliedCount, totalCommands);

        bool changed = false;
        while (m_UndoStack.size() > targetAppliedCount)
        {
            if (!Undo(preferredDirectory))
                break;
            changed = true;
        }

        while (m_UndoStack.size() < targetAppliedCount)
        {
            if (!Redo(preferredDirectory))
                break;
            changed = true;
        }

        return changed;
    }

    std::vector<std::string> AssetUndoManager::GetHistoryLabels() const
    {
        std::vector<std::string> labels;
        labels.reserve(m_UndoStack.size() + m_RedoStack.size());

        for (const Command& command : m_UndoStack)
            labels.push_back(FormatLabel(command));

        for (auto it = m_RedoStack.rbegin(); it != m_RedoStack.rend(); ++it)
            labels.push_back(FormatLabel(*it));

        return labels;
    }

    bool AssetUndoManager::PrepareDeleteBackup(const std::filesystem::path& source, Item& item) const
    {
        std::error_code ec;
        if (!std::filesystem::exists(source, ec) || ec)
            return false;

        item.BackupPath = MakeDeleteBackupPath(source);
        item.BackupMetaPath = AssetDatabase::GetMetaPath(item.BackupPath);
        std::filesystem::create_directories(item.BackupPath.parent_path(), ec);
        if (ec)
            return false;

        // 삭제 Undo는 OS 휴지통만 믿지 않고 엔진 내부 백업을 하나 둔다.
        // 그래야 사용자가 Ctrl+Z를 누를 때 원래 프로젝트 경로로 즉시 복구할 수 있다.
        if (item.IsDirectory)
        {
            std::filesystem::copy(
                source,
                item.BackupPath,
                std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing,
                ec);
        }
        else
        {
            std::filesystem::copy_file(source, item.BackupPath, std::filesystem::copy_options::none, ec);
            if (!ec)
            {
                std::filesystem::path sourceMeta = AssetDatabase::GetMetaPath(source);
                if (std::filesystem::exists(sourceMeta, ec) && !ec)
                    std::filesystem::copy_file(sourceMeta, item.BackupMetaPath, std::filesystem::copy_options::none, ec);
            }
            if (!ec)
            {
                const auto record = AssetDatabase::GetGeneratedRecordPath(source);
                if (std::filesystem::exists(record, ec) && !ec)
                    std::filesystem::copy_file(record, AssetDatabase::GetGeneratedRecordPath(item.BackupPath),
                        std::filesystem::copy_options::none, ec);
            }
        }

        if (ec)
        {
            std::error_code cleanupEc;
            std::filesystem::remove_all(item.BackupPath, cleanupEc);
            std::filesystem::remove(item.BackupMetaPath, cleanupEc);
            std::filesystem::remove(AssetDatabase::GetGeneratedRecordPath(item.BackupPath), cleanupEc);
            ConsoleLog::Warning("Failed to prepare delete undo backup: " + source.string());
            return false;
        }

        item.RecoveryJournalPath = AssetDatabase::RegisterDeleteBackupRecovery(source, item.BackupPath);
        if (item.RecoveryJournalPath.empty())
        {
            ConsoleLog::Error("Delete cancelled; backup preserved for manual recovery: " + item.BackupPath.string());
            return false;
        }
        return true;
    }

    bool AssetUndoManager::PrepareImportBackup(const std::filesystem::path& importedPath, Item& item) const
    {
        std::error_code ec;
        if (!std::filesystem::exists(importedPath, ec) || ec)
            return false;

        item.ToPath = importedPath;
        item.IsDirectory = std::filesystem::is_directory(importedPath, ec) && !ec;
        item.BackupPath = MakeDeleteBackupPath(importedPath);
        item.BackupMetaPath = AssetDatabase::GetMetaPath(item.BackupPath);

        // Import Undo는 이 시점에 파일을 복사하지 않는다.
        // Undo 순간의 프로젝트 파일을 백업 위치로 옮겨야, 사용자가 import 직후 바꾼 내용도 Redo 때 유지된다.

        return true;
    }

    bool AssetUndoManager::ApplyCommand(const Command& command, bool undo, std::filesystem::path* preferredDirectory)
    {
        if (command.Items.empty())
            return false;
        if (command.BindingChange && !m_OnMaterialBindingChanged) return false;

        std::filesystem::path textRecovery;
        const auto finishTextRecovery = [&]()
        {
            if (!AssetDatabase::CompleteAssetRecoveryJournal(textRecovery)) m_RecoveryRequired = true;
        };
        if (command.Operation == Kind::EditText)
        {
            if (!AssetDatabase::GetPendingAssetRecoveryJournals().empty()) return false;
            if (command.Items.size() > 2) return false;
            std::set<std::wstring> paths;
            // 첫 파일을 바꾸기 전에 모든 원본을 확인한다. 두 번째 파일의 충돌로 불필요한 부분 저장이 생기지 않게 한다.
            for (const auto& item : command.Items)
            {
                std::error_code error;
                auto path = std::filesystem::canonical(item.FromPath, error).wstring();
                if (error || item.BeforeText.size() > 4u * 1024u * 1024u || item.AfterText.size() > 4u * 1024u * 1024u)
                    return false;
                std::transform(path.begin(), path.end(), path.begin(), [](wchar_t c) { return std::towlower(c); });
                if (!paths.insert(path).second) return false;
                const auto& expected = undo ? item.AfterText : item.BeforeText;
                if (std::filesystem::file_size(item.FromPath, error) != expected.size() || error) return false;
                std::ifstream input(item.FromPath, std::ios::binary);
                const std::string current((std::istreambuf_iterator<char>(input)), {});
                if (!input.is_open() || input.bad() || current != expected)
                {
                    ConsoleLog::Warning("Asset text batch conflict; no changes applied: " + item.FromPath.string());
                    return false;
                }
            }
            if (command.Items.size() > 1)
            {
                // 두 파일을 한 commit 경계로 묶는다. 개별 삭제 백업은 변경 후 내용을 구분하지 못한다.
                std::vector<AssetDatabase::TextRecoveryEntry> entries;
                for (const auto& item : command.Items)
                    entries.push_back({item.FromPath, undo ? item.AfterText : item.BeforeText,
                        undo ? item.BeforeText : item.AfterText});
                textRecovery = AssetDatabase::BeginTextEditRecovery(entries);
                if (textRecovery.empty()) return false;
            }
        }

        auto applyItem = [&](const Item& item, bool undo) -> bool
        {
            switch (command.Operation)
            {
                case Kind::EditText:
                {
                    const auto& expected = undo ? item.AfterText : item.BeforeText;
                    const auto& replacement = undo ? item.BeforeText : item.AfterText;
                    std::error_code ec;
                    if (std::filesystem::file_size(item.FromPath, ec) != expected.size() || ec)
                    {
                        ConsoleLog::Warning("Asset history conflict or missing file; edit refused: " + item.FromPath.string());
                        return false;
                    }
                    std::ifstream input(item.FromPath, std::ios::binary);
                    std::string current((std::istreambuf_iterator<char>(input)), {});
                    if (input.bad() || current != expected)
                    {
                        ConsoleLog::Warning("Asset history conflict; external edits preserved: " + item.FromPath.string());
                        return false;
                    }
                    input.close();
                    std::string error;
                    if (!WriteTextFileAtomic(item.FromPath, replacement, error))
                    {
                        ConsoleLog::Error("Asset text replacement failed: " + error + ": " + item.FromPath.string());
                        return false;
                    }
                    AssetDatabase::MarkDirty();
                    ModelImporter::ClearCache();
                    return true;
                }
                case Kind::CreateFolder:
                {
                    const std::filesystem::path& folderPath = item.ToPath;
                    std::error_code ec;
                    if (undo)
                    {
                        if (!std::filesystem::exists(folderPath, ec) || ec)
                            return false;

                        // 생성 Undo는 빈 폴더만 제거한다.
                        // 사용자가 그 안에 파일을 넣은 뒤라면 데이터 손실을 막기 위해 실패로 처리한다.
                        if (!std::filesystem::is_empty(folderPath, ec) || ec)
                        {
                            ConsoleLog::Warning("Create Folder Undo skipped non-empty folder: " + folderPath.string());
                            return false;
                        }

                        std::filesystem::remove(folderPath, ec);
                        return !ec;
                    }

                    if (std::filesystem::exists(folderPath, ec) && !ec)
                        return false;

                    std::filesystem::create_directories(folderPath, ec);
                    return !ec;
                }
                case Kind::Rename:
                case Kind::Move:
                {
                    const std::filesystem::path& from = undo ? item.ToPath : item.FromPath;
                    const std::filesystem::path& to = undo ? item.FromPath : item.ToPath;
                    return MoveAssetBundle(from, to, item.IsDirectory);
                }
                case Kind::Import:
                {
                    if (undo)
                        return RemoveCreatedAssetForUndo(item);

                    // Import Redo는 삭제 복구와 비슷하지만 원래 위치가 FromPath가 아니라 ToPath다.
                    // Import 명령에서 ToPath는 프로젝트 안에 새로 생긴 파일의 위치를 뜻한다.
                    return RestoreAssetFromBackupTo(item, item.ToPath, "Import Redo");
                }
                case Kind::RecycleDelete:
                {
                    if (undo)
                        return RestoreDeletedAssetFromBackup(item);

                    if (item.RecoveryJournalPath.empty() || AssetDatabase::RegisterDeleteBackupRecovery(
                        item.FromPath, item.BackupPath, item.RecoveryJournalPath).empty()) return false;
                    return MoveAssetBundle(item.FromPath, item.BackupPath, item.IsDirectory);
                }
                default:
                    return false;
            }
        };

        std::filesystem::path commandJournal;
        if (command.Items.size() > 1 && (command.Operation == Kind::Rename || command.Operation == Kind::Move ||
            command.Operation == Kind::Import || command.Operation == Kind::RecycleDelete))
        {
            std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moves;
            for (size_t step = 0; step < command.Items.size(); ++step)
            {
                const auto& item = command.Items[undo ? command.Items.size() - 1 - step : step];
                if (command.Operation == Kind::Import)
                    moves.emplace_back(undo ? item.ToPath : item.BackupPath, undo ? item.BackupPath : item.ToPath);
                else if (command.Operation == Kind::RecycleDelete)
                    moves.emplace_back(undo ? item.BackupPath : item.FromPath, undo ? item.FromPath : item.BackupPath);
                else
                    moves.emplace_back(undo ? item.ToPath : item.FromPath, undo ? item.FromPath : item.ToPath);
            }
            commandJournal = AssetDatabase::BeginAssetMoveRecovery(moves);
            if (commandJournal.empty()) return false;
        }
        std::vector<const Item*> applied;
        for (size_t step = 0; step < command.Items.size(); ++step)
        {
            const auto& item = command.Items[undo ? command.Items.size() - 1 - step : step];
            if (!applyItem(item, undo))
            {
                // 하나만 성공해도 히스토리를 넘기던 동작을 막는다. 성공분을 역순으로 되돌린 뒤 스택을 유지한다.
                for (auto it = applied.rbegin(); it != applied.rend(); ++it)
                    if (!applyItem(**it, !undo)) m_RecoveryRequired = true;
                if (!m_RecoveryRequired) finishTextRecovery();
                if (!m_RecoveryRequired && !AssetDatabase::CompleteAssetRecoveryJournal(commandJournal)) m_RecoveryRequired = true;
                if (!AssetDatabase::GetPendingAssetRecoveryJournals().empty()) m_RecoveryRequired = true;
                ConsoleLog::Error(m_RecoveryRequired ?
                    "Asset history rollback incomplete; recovery required. Backups preserved." :
                    "Asset history operation cancelled; successful items rolled back.");
                return false;
            }
            applied.push_back(&item);
        }

        // 파일과 화면 연결이 같은 방향으로 움직여야 한다. 화면 준비 실패도 명령 실패로 돌려 파일을 복원한다.
        if (command.BindingChange && !m_OnMaterialBindingChanged(*command.BindingChange, undo))
        {
            for (auto it = applied.rbegin(); it != applied.rend(); ++it)
                if (!applyItem(**it, !undo)) m_RecoveryRequired = true;
            if (!m_RecoveryRequired) finishTextRecovery();
            ConsoleLog::Error("Material binding display update failed; file rollback attempted.");
            return false;
        }
        if (!AssetDatabase::CompleteAssetRecoveryJournal(commandJournal)) m_RecoveryRequired = true;
        finishTextRecovery();

        if (preferredDirectory)
            *preferredDirectory = GetPreferredDirectory(command);
        return true;
    }

    bool AssetUndoManager::MoveAssetBundle(const std::filesystem::path& from, const std::filesystem::path& to, bool isDirectory) const
    {
        std::error_code ec;
        if (!std::filesystem::exists(from, ec) || ec)
            return false;

        if (std::filesystem::exists(to, ec) && !ec)
        {
            ConsoleLog::Warning("Asset Undo blocked by existing path: " + to.string());
            return false;
        }

        if (!to.parent_path().empty())
            std::filesystem::create_directories(to.parent_path(), ec);
        if (ec)
            return false;

        if (std::filesystem::is_directory(from, ec) != isDirectory || ec) return false;
        return AssetDatabase::MoveAssetBundleFiles(from, to);
    }

    bool AssetUndoManager::RemoveCreatedAssetForUndo(const Item& item) const
    {
        std::error_code ec;
        if (item.ToPath.empty() || item.BackupPath.empty())
            return false;

        if (!std::filesystem::exists(item.ToPath, ec) || ec)
            return false;

        if (std::filesystem::exists(item.BackupPath, ec) && !ec)
        {
            ConsoleLog::Warning("Import Undo blocked by existing backup: " + item.BackupPath.string());
            return false;
        }

        if (!item.BackupPath.parent_path().empty())
            std::filesystem::create_directories(item.BackupPath.parent_path(), ec);
        if (ec)
            return false;

        // Import Undo는 방금 만든 프로젝트 에셋을 백업 위치로 옮긴다.
        // Redo 때 같은 백업을 다시 원래 위치로 돌려놓기 위해 삭제하지 않는다.
        return MoveAssetBundle(item.ToPath, item.BackupPath, item.IsDirectory);
    }

    bool AssetUndoManager::RestoreDeletedAssetFromBackup(const Item& item) const
    {
        return RestoreAssetFromBackupTo(item, item.FromPath, "Delete Undo");
    }

    bool AssetUndoManager::RestoreAssetFromBackupTo(const Item& item, const std::filesystem::path& targetPath, const std::string& logPrefix) const
    {
        std::error_code ec;
        if (targetPath.empty() || item.BackupPath.empty())
            return false;

        if (std::filesystem::exists(targetPath, ec) && !ec)
        {
            ConsoleLog::Warning(logPrefix + " blocked by existing path: " + targetPath.string());
            return false;
        }

        if (!std::filesystem::exists(item.BackupPath, ec) || ec)
        {
            ConsoleLog::Warning(logPrefix + " backup is missing: " + item.BackupPath.string());
            return false;
        }

        if (!targetPath.parent_path().empty())
            std::filesystem::create_directories(targetPath.parent_path(), ec);
        if (ec)
            return false;

        return MoveAssetBundle(item.BackupPath, targetPath, item.IsDirectory);
    }

    void AssetUndoManager::CleanupCommandBackups(const Command& command) const
    {
        if (m_RecoveryRequired || !AssetDatabase::GetPendingAssetRecoveryJournals().empty()) return;
        // Redo가 버려지거나 히스토리 제한으로 명령이 밀리면 그 백업은 더 이상 사용자에게 닿지 않는다.
        // 이때만 지워야 Undo/Redo 중간에 필요한 복구 파일을 잃지 않는다.
        for (const Item& item : command.Items)
        {
            if (!AssetDatabase::CompleteAssetRecoveryJournal(item.RecoveryJournalPath)) continue;
            std::error_code ec;
            if (!item.BackupPath.empty())
            {
                std::filesystem::remove_all(item.BackupPath, ec);
                std::filesystem::remove(AssetDatabase::GetGeneratedRecordPath(item.BackupPath), ec);
            }
            if (!item.BackupMetaPath.empty())
                std::filesystem::remove(item.BackupMetaPath, ec);
        }
    }

    std::filesystem::path AssetUndoManager::MakeDeleteBackupPath(const std::filesystem::path& source) const
    {
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        std::filesystem::path backupRoot = std::filesystem::current_path() / ".ccengine" / "AssetUndoTrash";

        std::ostringstream name;
        name << now << "_" << source.filename().string();
        std::filesystem::path candidate = backupRoot / name.str();

        int suffix = 1;
        std::error_code ec;
        while (std::filesystem::exists(candidate, ec) && !ec)
        {
            std::ostringstream retryName;
            retryName << now << "_" << suffix++ << "_" << source.filename().string();
            candidate = backupRoot / retryName.str();
        }

        return candidate;
    }

    std::string AssetUndoManager::FormatLabel(const Command& command) const
    {
        std::string label = command.Label.empty() ? "Asset Operation" : command.Label;
        if (command.Items.size() == 1)
        {
            const Item& item = command.Items.front();
            std::filesystem::path displayPath = item.ToPath.empty() ? item.FromPath : item.ToPath;
            if (!displayPath.empty())
                label += " " + displayPath.filename().string();
        }
        else
        {
            label += " (" + std::to_string(command.Items.size()) + ")";
        }

        return label;
    }

    std::filesystem::path AssetUndoManager::GetPreferredDirectory(const Command& command) const
    {
        const Item& item = command.Items.front();
        return item.FromPath.empty() ? item.ToPath.parent_path() : item.FromPath.parent_path();
    }
}
