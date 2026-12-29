#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/checkpoint.hpp"
#include "zwirl/ml/metric_store.hpp"
#include "zwirl/ml/run_manager.hpp"

namespace zwirl::ml {

enum class ReproRating {
    ExactSetup,
    EquivalentSetup,
    Degraded,
    Unverifiable,
};

std::string repro_rating_to_string(ReproRating rating);

struct ReconstructTarget {
    std::string raw_spec;
    std::string run_id;
    std::optional<std::uint64_t> at_step;
    std::string snapshot_hash;
};

struct ReconstructView {
    ReconstructTarget target;
    RunRecord run;
    std::vector<SeriesSummary> metrics;
    std::vector<CheckpointRecord> checkpoints;
    std::vector<std::string> log_lines;
};

struct ReconstructReport {
    ReproRating rating{ReproRating::Unverifiable};
    std::filesystem::path workspace_dir;
    std::string run_id;
    std::optional<std::uint64_t> at_step;
    bool code_restored{false};
    bool env_matched{false};
    bool data_matched{false};
    bool checkpoint_valid{false};
    std::string code_status{"not_checked"};
    std::string env_status{"not_checked"};
    std::string data_status{"not_checked"};
    std::string checkpoint_status{"not_checked"};
    std::string hardware_status{"not_checked"};
    std::string selected_checkpoint;
    std::vector<std::string> differences;
    std::string next_command;
};

class ReconstructEngine {
public:
    static core::Result<ReconstructTarget> resolve_spec(RunManager& mgr, const std::string& spec);

    static core::Result<ReconstructView> inspect_state(RunManager& mgr,
                                                       const std::filesystem::path& zwirl_dir,
                                                       const std::string& spec);

    static core::Result<ReconstructReport> resume_state(
        RunManager& mgr,
        const std::filesystem::path& project_root,
        const std::filesystem::path& zwirl_dir,
        const std::string& spec,
        const std::filesystem::path& target_dir = {},
        const std::string& current_env_hash = "",
        const std::string& current_data_hash = "");
};

}  // namespace zwirl::ml
