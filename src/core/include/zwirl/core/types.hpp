#pragma once

#include "zwirl/core/hash.hpp"
#include "zwirl/core/ids.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace zwirl::core {

enum class ChangeState {
    Open,
    Saved,
    Shared,
    InReview,
    Landed,
    Abandoned
};

enum class SnapshotKind {
    Checkpoint,
    Saved,
    Merge,
    Landing,
    Restore
};

enum class EventType {
    FileCreated,
    FileModified,
    FileDeleted,
    FileRenamed,
    WorkspaceCreated,
    ChangeSaved,
    CheckpointCreated
};

[[nodiscard]] std::string_view to_string(ChangeState state) noexcept;
[[nodiscard]] std::string_view to_string(SnapshotKind kind) noexcept;
[[nodiscard]] std::string_view to_string(EventType type) noexcept;

struct FileEntry {
    UuidV7 file_id;
    UuidV7 workspace_id;
    std::string path;  // Normalized forward-slash project-relative path
    Blake3Hash hash;
    std::uint64_t size{0};
    std::int64_t mtime_ns{0};
    std::uint32_t mode{0644};
};

struct WorkspaceRecord {
    UuidV7 id;
    std::string name;
    std::string owner;
    std::optional<Blake3Hash> base;
    std::optional<Blake3Hash> local_head;
    std::optional<Blake3Hash> synced_head;
    std::string state{"active"};
};

struct ChangeRecord {
    UuidV7 id;
    UuidV7 workspace_id;
    std::optional<UuidV7> parent_change;
    ChangeState state{ChangeState::Open};
    std::string message;
};

struct SnapshotRecord {
    Blake3Hash id;
    Blake3Hash tree;
    std::vector<Blake3Hash> parents;
    UuidV7 change_id;
    std::vector<std::string> authors;
    SnapshotKind kind{SnapshotKind::Checkpoint};
    std::optional<Blake3Hash> state_meta;  // ExecutionState + DependencySpec manifest hash
};

struct ExecutionState {
    std::string command;
    int exit_code{0};
    std::optional<Blake3Hash> stdout_hash;
    std::optional<Blake3Hash> stderr_hash;
    std::string working_dir;
};

struct DependencySpec {
    std::string ecosystem;
    std::string manifest_path;
    std::optional<Blake3Hash> manifest_hash;
    std::string install_command;
};

struct StateMetadata {
    std::optional<ExecutionState> execution;
    std::vector<DependencySpec> dependencies;
};

struct JournalEvent {
    UuidV7 event_id;
    UuidV7 project_id;
    UuidV7 workspace_id;
    std::string device_id;
    std::vector<std::string> actor_ids;
    std::uint64_t seq{0};
    EventType type{EventType::FileModified};
    std::uint32_t schema{1};
    std::vector<Blake3Hash> objects;
    std::string payload_json;
    std::optional<std::int64_t> acked_at;
};

}  // namespace zwirl::core
