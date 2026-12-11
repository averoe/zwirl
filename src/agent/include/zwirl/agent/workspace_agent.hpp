#pragma once

#include "zwirl/capture/ignore.hpp"
#include "zwirl/capture/watcher.hpp"
#include "zwirl/core/error.hpp"
#include "zwirl/core/types.hpp"
#include "zwirl/store/meta_db.hpp"
#include "zwirl/store/object_store.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zwirl::agent {

struct ProjectConfig {
    core::UuidV7 project_id;
    core::UuidV7 active_workspace_id;
    std::string device_id;
    std::string owner;
    std::string remote_url;
    std::string remote_branch{"main"};
};

struct AgentStatus {
    ProjectConfig config;
    std::string workspace_name;
    std::optional<core::Blake3Hash> local_head;
    std::size_t tracked_files{0};
    std::uint64_t last_seq{0};
};

struct LogEntry {
    core::SnapshotRecord snapshot;
    std::optional<core::ChangeRecord> change;
};

enum class DiffKind {
    Added,
    Modified,
    Deleted
};

struct DiffEntry {
    std::string path;
    DiffKind kind{DiffKind::Modified};
};

struct AnnotatedLine {
    std::size_t line_number{0};
    core::UuidV7 change_id;
    std::string author;
    std::string text;
};

struct EnvSuggestion {
    std::string ecosystem;
    std::string manifest_file;
    std::string install_command;
};

struct LoadedState {
    core::SnapshotRecord snapshot;
    std::optional<core::StateMetadata> state_metadata;
    bool env_recreated{false};
};

struct GraphNode {
    core::Blake3Hash snapshot_id;
    std::vector<core::Blake3Hash> parents;
    core::UuidV7 change_id;
    core::SnapshotKind kind{core::SnapshotKind::Checkpoint};
    std::vector<std::string> authors;
    std::vector<std::string> workspace_heads;
    bool has_state_meta{false};
};

/// Manages local capture, object storage, and journal commits for a Zwirl project.
/// Enforces strict durability: objects are flushed and renamed before SQLite COMMIT,
/// and commits are grouped on a 20 ms window.
class WorkspaceAgent {
public:
    using SavedCallback = std::function<void(std::size_t committed_events)>;

    explicit WorkspaceAgent(std::filesystem::path project_root);
    ~WorkspaceAgent();

    WorkspaceAgent(const WorkspaceAgent&) = delete;
    WorkspaceAgent& operator=(const WorkspaceAgent&) = delete;

    /// Initializes a new `.zwirl/` repository in `project_root`.
    [[nodiscard]] core::Result<ProjectConfig> init(std::string owner = "local");

    /// Opens an existing `.zwirl/` repository.
    [[nodiscard]] core::Result<void> open();

    /// Performs a startup/rescan pass over `project_root` and commits any changes durably.
    [[nodiscard]] core::Result<std::size_t> scan_and_commit();

    /// Starts background file watching and 20 ms grouped commit loop.
    [[nodiscard]] core::Result<void> start_watching(SavedCallback on_saved = nullptr);

    /// Flushes any pending 20 ms batch and stops watching.
    void stop_watching() noexcept;

    /// Processes a list of debounced events immediately and commits durably.
    [[nodiscard]] core::Result<std::size_t> process_events(
        std::vector<capture::DebouncedEvent> events);

    /// Stage 2: Snapshots, workspaces, history, restore, undo.
    [[nodiscard]] core::Result<core::SnapshotRecord> create_checkpoint();
    [[nodiscard]] core::Result<core::SnapshotRecord> save(
        std::string message,
        std::optional<core::ExecutionState> execution = std::nullopt);
    [[nodiscard]] core::Result<LoadedState> load_state(
        const core::Blake3Hash& snapshot_id, bool recreate_env = false);
    [[nodiscard]] core::Result<core::WorkspaceRecord> start_workspace(
        std::string name, std::string owner = "local");
    [[nodiscard]] core::Result<core::WorkspaceRecord> fork_workspace_from_snapshot(
        const core::Blake3Hash& snapshot_id, std::string name, std::string owner = "local");
    [[nodiscard]] core::Result<std::vector<GraphNode>> snapshot_graph();
    [[nodiscard]] core::Result<core::WorkspaceRecord> switch_workspace(std::string_view name);
    [[nodiscard]] core::Result<std::vector<core::WorkspaceRecord>> list_workspaces();
    [[nodiscard]] core::Result<std::vector<LogEntry>> log(std::size_t limit = 20);
    [[nodiscard]] core::Result<core::SnapshotRecord> restore(
        const core::Blake3Hash& snapshot_id,
        std::optional<std::string_view> only_path = std::nullopt);
    [[nodiscard]] core::Result<core::SnapshotRecord> undo();
    [[nodiscard]] core::Result<std::vector<DiffEntry>> diff(
        std::optional<core::Blake3Hash> from_snap = std::nullopt,
        std::optional<core::Blake3Hash> to_snap = std::nullopt);
    [[nodiscard]] core::Result<void> resolve_conflict(
        const core::UuidV7& conflict_id, std::string_view choice);

    /// Stage 9: History tools (annotate, tag, bisect) and environment detection.
    [[nodiscard]] core::Result<std::vector<AnnotatedLine>> annotate(std::string_view path);
    [[nodiscard]] core::Result<void> create_tag(
        std::string_view name, std::optional<core::Blake3Hash> snapshot_id = std::nullopt);
    [[nodiscard]] core::Result<std::vector<store::MetaDb::TagRecord>> list_tags();
    [[nodiscard]] core::Result<std::optional<core::Blake3Hash>> bisect(
        const core::Blake3Hash& good_snap,
        const core::Blake3Hash& bad_snap,
        const std::function<bool(const core::SnapshotRecord&)>& predicate);
    [[nodiscard]] std::vector<EnvSuggestion> detect_environments() const;

    [[nodiscard]] core::Result<AgentStatus> status();
    [[nodiscard]] store::ObjectStore& objects();
    [[nodiscard]] store::MetaDb& db();
    [[nodiscard]] const ProjectConfig& config() const noexcept;
    [[nodiscard]] const std::filesystem::path& project_root() const noexcept;
    [[nodiscard]] core::Result<void> set_remote(std::string remote_url, std::string branch = "main");

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::agent
