#pragma once

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/core/error.hpp"
#include "zwirl/core/hash.hpp"
#include "zwirl/ml/checkpoint.hpp"
#include "zwirl/ml/metric_store.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace zwirl::ml {

enum class RunStatus {
    Open,
    Finished,
    Failed,
    Preempted,
    Lost
};

[[nodiscard]] std::string_view to_string(RunStatus s) noexcept;
[[nodiscard]] RunStatus parse_run_status(std::string_view s) noexcept;

struct RunRecord {
    std::string run_id;
    std::string experiment{"default"};
    std::string name;
    RunStatus status{RunStatus::Open};
    std::string command;
    std::string working_dir;
    std::optional<core::Blake3Hash> code_snapshot;
    std::optional<core::Blake3Hash> final_seal;
    std::string params_json{"{}"};
    std::string env_json{"{}"};
    std::string hardware_json{"{}"};
    std::string git_json{"{}"};
    std::string notes;
    std::string tags_json{"[]"};
    std::optional<core::Blake3Hash> stdout_hash;
    std::optional<core::Blake3Hash> stderr_hash;
    int exit_code{0};
    std::int64_t started_at_ms{0};
    std::int64_t finished_at_ms{0};
    std::uint64_t dropped_metrics{0};
};

struct RunDiagnostic {
    std::string severity;  // info | warning | critical
    std::string code;
    std::string message;
    std::string suggestion;
};

struct HealthReport {
    bool healthy{true};
    std::vector<std::string> checks;
    std::vector<std::string> warnings;
    std::size_t repaired_segments{0};
    std::size_t removed_tmp_files{0};
};

/// Manages ML runs, seals, checkpoints, artifacts, diagnostics, and health checks in `.zwirl/`.
class RunManager {
public:
    explicit RunManager(std::filesystem::path project_root);
    ~RunManager();

    RunManager(const RunManager&) = delete;
    RunManager& operator=(const RunManager&) = delete;

    [[nodiscard]] core::Result<void> open();

    /// Creates a new open run with preflight code snapshot, environment, and hardware info.
    [[nodiscard]] core::Result<RunRecord> start_run(
        agent::WorkspaceAgent& agent,
        std::string command,
        std::string experiment = "default",
        std::string name = "",
        std::string params_json = "{}");

    /// Updates run parameters/tags/notes (append-only style metadata update).
    [[nodiscard]] core::Result<void> set_run_params(
        std::string_view run_id, std::string_view params_json);

    /// Registers and verifies a checkpoint file, storing it in ObjectStore and creating a seal.
    [[nodiscard]] core::Result<CheckpointRecord> register_checkpoint(
        agent::WorkspaceAgent& agent,
        std::string_view run_id,
        std::int64_t step,
        const std::filesystem::path& file_path,
        double metric_value = 0.0);

    /// Seals and finishes a run with exit code and captured stdout/stderr logs.
    [[nodiscard]] core::Result<RunRecord> finish_run(
        agent::WorkspaceAgent& agent,
        std::string_view run_id,
        RunStatus status,
        int exit_code,
        std::string_view stdout_text = "",
        std::string_view stderr_text = "");

    [[nodiscard]] core::Result<std::optional<RunRecord>> get_run(std::string_view run_id);
    [[nodiscard]] core::Result<std::vector<RunRecord>> list_runs(
        std::string_view experiment = "", std::size_t limit = 100);
    [[nodiscard]] core::Result<std::vector<CheckpointRecord>> list_checkpoints(
        std::string_view run_id);

    /// Evaluates run diagnostics (NaN/Inf loss, divergence, missing checkpoints, etc.).
    [[nodiscard]] core::Result<std::vector<RunDiagnostic>> diagnose_run(std::string_view run_id);

    /// Runs `zwirl health` checks and optional `--fix` repairs.
    [[nodiscard]] core::Result<HealthReport> health_check(
        agent::WorkspaceAgent& agent, bool fix = false);

    [[nodiscard]] MetricStore& metrics();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Launches a child command for `zwirl run`, captures stdout/stderr, forwards signals,
/// and seals the run record.
[[nodiscard]] core::Result<RunRecord> execute_ml_run(
    agent::WorkspaceAgent& agent,
    RunManager& runs,
    const std::vector<std::string>& command_args,
    std::string experiment = "default",
    std::string name = "",
    std::filesystem::path working_dir = {});

}  // namespace zwirl::ml
