#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/types.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct sqlite3;

namespace zwirl::store {

struct CaptureCommitItem {
    core::JournalEvent event;
    std::optional<core::FileEntry> file_upsert;
    std::optional<std::string> file_delete_path;
};

/// SQLite WAL-mode metadata and journal database (`.zwirl/meta.db`).
/// Uses PRAGMA synchronous = FULL for crash durability.
class MetaDb {
public:
    explicit MetaDb(std::filesystem::path db_path);
    ~MetaDb();

    MetaDb(const MetaDb&) = delete;
    MetaDb& operator=(const MetaDb&) = delete;
    MetaDb(MetaDb&&) noexcept;
    MetaDb& operator=(MetaDb&&) noexcept;

    /// Opens the database, configures WAL + FULL sync, and runs schema migrations.
    [[nodiscard]] core::Result<void> open();

    /// Closes the database handle if open.
    void close() noexcept;

    /// Atomically commits a batch of journal events and file view updates in one transaction.
    [[nodiscard]] core::Result<void> commit_captures(std::span<const CaptureCommitItem> items);

    /// Returns the next monotonic sequence number for a device.
    [[nodiscard]] core::Result<std::uint64_t> next_device_seq(std::string_view device_id);

    /// Workspace operations.
    [[nodiscard]] core::Result<void> upsert_workspace(const core::WorkspaceRecord& ws);
    [[nodiscard]] core::Result<std::optional<core::WorkspaceRecord>> get_workspace(
        const core::UuidV7& id);
    [[nodiscard]] core::Result<std::optional<core::WorkspaceRecord>> get_workspace_by_name(
        std::string_view name);
    [[nodiscard]] core::Result<std::vector<core::WorkspaceRecord>> list_workspaces();

    /// File view queries.
    [[nodiscard]] core::Result<std::optional<core::FileEntry>> get_file(
        const core::UuidV7& workspace_id, std::string_view path);
    [[nodiscard]] core::Result<std::vector<core::FileEntry>> list_files(
        const core::UuidV7& workspace_id);
    /// Fast path for scan_and_commit: returns path -> (size, mtime_ns) without sorting or hash parsing.
    [[nodiscard]] core::Result<std::unordered_map<std::string, std::pair<std::uint64_t, std::int64_t>>>
    list_file_stats(const core::UuidV7& workspace_id);
    [[nodiscard]] core::Result<void> replace_workspace_files(
        const core::UuidV7& workspace_id, std::span<const core::FileEntry> entries);

    /// Journal event queries.
    [[nodiscard]] core::Result<std::vector<core::JournalEvent>> list_events(
        const core::UuidV7& workspace_id, std::uint64_t after_seq = 0);

    /// Change and snapshot operations.
    [[nodiscard]] core::Result<void> upsert_change(const core::ChangeRecord& change);
    [[nodiscard]] core::Result<std::optional<core::ChangeRecord>> get_change(
        const core::UuidV7& id);
    [[nodiscard]] core::Result<std::optional<core::ChangeRecord>> get_open_change(
        const core::UuidV7& workspace_id);

    [[nodiscard]] core::Result<void> insert_snapshot(const core::SnapshotRecord& snap);
    [[nodiscard]] core::Result<std::optional<core::SnapshotRecord>> get_snapshot(
        const core::Blake3Hash& id);
    [[nodiscard]] core::Result<std::vector<core::SnapshotRecord>> list_all_snapshots();

    /// Conflict persistence.
    struct ConflictRecord {
        core::UuidV7 id;
        std::string kind;
        core::UuidV7 file_id;
        std::optional<core::Blake3Hash> base;
        std::optional<core::Blake3Hash> ours;
        std::optional<core::Blake3Hash> theirs;
        std::string status{"open"};
    };
    [[nodiscard]] core::Result<void> upsert_conflict(const ConflictRecord& c);
    [[nodiscard]] core::Result<std::vector<ConflictRecord>> list_conflicts(
        std::string_view status = "open");
    [[nodiscard]] core::Result<void> update_conflict_status(
        const core::UuidV7& id, std::string_view status);

    /// Sync cursor persistence.
    struct CursorRecord {
        core::UuidV7 project_id;
        std::uint64_t uploaded_seq{0};
        std::uint64_t downloaded_seq{0};
    };
    [[nodiscard]] core::Result<void> upsert_cursor(const CursorRecord& cursor);
    [[nodiscard]] core::Result<std::optional<CursorRecord>> get_cursor(
        const core::UuidV7& project_id);

    /// Immutable snapshot tags (Stage 9).
    struct TagRecord {
        std::string name;
        core::Blake3Hash snapshot_id;
    };
    [[nodiscard]] core::Result<void> create_tag(std::string_view name,
                                                const core::Blake3Hash& snapshot_id);
    [[nodiscard]] core::Result<std::vector<TagRecord>> list_tags();

    /// Runs PRAGMA integrity_check.
    [[nodiscard]] core::Result<void> integrity_check();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::store
