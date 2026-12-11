#pragma once

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/core/error.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace zwirl::git {

struct GitExportResult {
    std::string commit_oid;
    core::UuidV7 change_id;
};

struct GitImportResult {
    core::SnapshotRecord snapshot;
    std::optional<core::UuidV7> extracted_change_id;
};

/// Bidirectional Git bridge (Section 15):
/// Maps Zwirl snapshots <-> Git commits while preserving `Zwirl-Change-Id` trailers.
class GitBridge {
public:
    /// Exports a Zwirl snapshot into a Git repository (initializing if needed)
    /// and creates a Git commit with `Zwirl-Change-Id: <uuid>` trailer.
    [[nodiscard]] static core::Result<GitExportResult> export_snapshot(
        agent::WorkspaceAgent& agent,
        const core::Blake3Hash& snapshot_id,
        const std::filesystem::path& git_repo_dir,
        std::string_view message);

    /// Imports the current Git HEAD into the Zwirl workspace as a new snapshot,
    /// extracting `Zwirl-Change-Id` from the commit trailer if present.
    [[nodiscard]] static core::Result<GitImportResult> import_head(
        agent::WorkspaceAgent& agent,
        const std::filesystem::path& git_repo_dir);
};

}  // namespace zwirl::git
