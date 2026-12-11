#pragma once

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/capture/secret_scan.hpp"
#include "zwirl/merge/merge.hpp"
#include "zwirl/sync/hub.hpp"

#include <optional>
#include <string>
#include <vector>

namespace zwirl::sync {

struct SyncResult {
    bool synced{false};
    bool had_conflicts{false};
    std::optional<core::Blake3Hash> new_head;
    std::vector<merge::ConflictItem> conflicts;
    std::vector<capture::SecretFinding> secret_warnings;
};

struct InterferenceWarning {
    std::string symbol;
    std::string removed_or_renamed_in;
    std::string used_in;
};

struct ReviewReport {
    core::Blake3Hash target_snapshot;
    std::vector<agent::DiffEntry> diffs;
    std::vector<InterferenceWarning> interference_warnings;
};

struct LandingPolicy {
    bool freeze{false};
    bool require_trusted_device{true};
    std::size_t required_approvals{0};
    bool confirm_interference{false};
    std::string check_command;  // Optional build/test command run on merged snapshot
    merge::StructuralMergeConfig structural_merge;
};

struct LandResult {
    bool landed{false};
    std::string blocked_reason;
    std::optional<core::Blake3Hash> new_shared_head;
    std::vector<merge::ConflictItem> conflicts;
    std::vector<InterferenceWarning> interference_warnings;
    int check_exit_code{0};
};

/// Implements multi-device workspace sync (CAS + 3-way merge) and teamwork (fetch, review, pull).
class SyncEngine {
public:
    /// Syncs the active workspace with `hub` per Zwirl design Section 9:
    /// 1. Secret scan before upload
    /// 2. Upload missing objects, snapshots, and events; update device_head
    /// 3. Compare-and-swap workspace_head; if moved, download & 3-way merge with synced_head as base
    /// 4. On conflict, persist conflicts and pause workspace_head movement
    [[nodiscard]] static core::Result<SyncResult> sync_workspace(
        agent::WorkspaceAgent& agent, SyncHub& hub);

    /// Downloads a teammate's workspace head, tree, and objects without modifying any working file.
    [[nodiscard]] static core::Result<core::SnapshotRecord> fetch(
        agent::WorkspaceAgent& agent, SyncHub& hub, const core::UuidV7& remote_workspace_id);

    /// Computes diff and lexical interference warnings for a fetched snapshot vs current workspace.
    [[nodiscard]] static core::Result<ReviewReport> review(
        agent::WorkspaceAgent& agent, const core::Blake3Hash& remote_snapshot_id);

    /// Merges all or selected files from `remote_snapshot_id` into the active workspace
    /// after creating a checkpoint.
    [[nodiscard]] static core::Result<SyncResult> pull(
        agent::WorkspaceAgent& agent,
        SyncHub& hub,
        const core::Blake3Hash& remote_snapshot_id,
        const core::Blake3Hash& common_base_id,
        std::vector<std::string> selected_paths = {});

    /// Stage 7: Lands the active workspace onto the project's protected shared line.
    /// Enforces policy, 3-way merge, interference check, build/test gate, and CAS shared_head.
    [[nodiscard]] static core::Result<LandResult> land(
        agent::WorkspaceAgent& agent,
        SyncHub& hub,
        const LandingPolicy& policy = {},
        std::size_t approvals_count = 0,
        bool device_trusted = true);
};

}  // namespace zwirl::sync
