#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include "zwirl/ml/alerts.hpp"
#include "zwirl/ml/job_queue.hpp"
#include "zwirl/ml/run_manager.hpp"
#include "zwirl/ml/telemetry.hpp"

namespace zwirl::ml {

struct TuiOptions {
    std::string focus_run_id;
    std::size_t sparkline_width{32};
    bool ascii_only{false};
    int refresh_ms{1000};
    bool once{false};
};

class TerminalDashboard {
public:
    static std::string render_sparkline(const std::vector<double>& values,
                                        std::size_t width = 32,
                                        bool ascii_only = false);

    static std::string render_frame(RunManager& mgr,
                                    const std::filesystem::path& zwirl_dir,
                                    const TelemetrySample& telemetry,
                                    const TuiOptions& opts = {});

    static void run_loop(RunManager& mgr,
                         const std::filesystem::path& zwirl_dir,
                         HardwareTelemetrySampler& sampler,
                         const TuiOptions& opts,
                         const std::atomic<bool>& stop_flag);
};

}  // namespace zwirl::ml
