#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"

struct sqlite3;

namespace zwirl::ml {

struct SweepParamSpec {
    std::string name;
    std::string type{"float"};  // "float", "int", "categorical"
    double low{0.0};
    double high{1.0};
    std::vector<std::string> choices;
};

struct SweepTrial {
    std::string sweep_id;
    std::uint32_t trial_index{0};
    std::string params_json;
    std::string status{"running"};  // "running", "completed", "pruned", "failed"
    double objective_value{0.0};
    std::string job_id;
    std::uint64_t created_at_ms{0};
    std::uint64_t finished_at_ms{0};
};

class SweepController {
public:
    SweepController() = default;
    ~SweepController();

    SweepController(const SweepController&) = delete;
    SweepController& operator=(const SweepController&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Idempotently creates or resumes a sweep. Restarting a controller preserves existing trials.
    core::Result<void> create_sweep(const std::string& sweep_id,
                                    const std::string& metric_key,
                                    const std::string& direction,
                                    const std::vector<SweepParamSpec>& space,
                                    std::uint32_t max_trials);

    /// Allocates the next trial without duplicating already-created trial indices.
    core::Result<std::optional<SweepTrial>> next_trial(const std::string& sweep_id,
                                                       const std::string& job_id = "");

    /// Records an intermediate value and returns true if the trial should be pruned (median rule).
    core::Result<bool> report_intermediate(const std::string& sweep_id,
                                           std::uint32_t trial_index,
                                           std::uint64_t step,
                                           double value);

    core::Result<void> complete_trial(const std::string& sweep_id,
                                        std::uint32_t trial_index,
                                        double objective_value,
                                        const std::string& status = "completed");

    core::Result<std::vector<SweepTrial>> list_trials(const std::string& sweep_id) const;
    core::Result<std::optional<SweepTrial>> best_trial(const std::string& sweep_id) const;

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
