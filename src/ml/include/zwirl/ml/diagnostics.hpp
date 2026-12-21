#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/alerts.hpp"
#include "zwirl/ml/run_manager.hpp"

struct sqlite3;

namespace zwirl::ml {

struct DiagnosticConfig {
    double divergence_factor{5.0};
    std::size_t plateau_window{10};
    double plateau_epsilon{1e-6};
    double grad_norm_threshold{100.0};
    bool warn_missing_checkpoint{false};
};

class DiagnosticsEngine {
public:
    DiagnosticsEngine() = default;
    ~DiagnosticsEngine();

    DiagnosticsEngine(const DiagnosticsEngine&) = delete;
    DiagnosticsEngine& operator=(const DiagnosticsEngine&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Evaluates all diagnostic rules on `run_id` with configurable thresholds,
    /// stores findings in `ml_diagnostics`, and optionally dispatches alerts.
    core::Result<std::vector<RunDiagnostic>> analyze_and_store(
        RunManager& mgr,
        const std::string& run_id,
        const DiagnosticConfig& cfg = {},
        AlertManager* alerts = nullptr);

    core::Result<std::vector<RunDiagnostic>> get_stored(const std::string& run_id) const;

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
