#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/metric_store.hpp"
#include "zwirl/ml/run_manager.hpp"

namespace zwirl::ml {

struct TelemetrySample {
    std::int64_t timestamp_ms{0};
    double cpu_pct{0.0};
    double ram_used_mb{0.0};
    double ram_total_mb{0.0};
    bool gpu_available{false};
    double gpu_util_pct{0.0};
    double vram_used_mb{0.0};
    double vram_total_mb{0.0};
    double disk_read_mb{0.0};
    double disk_write_mb{0.0};
};

class HardwareTelemetrySampler {
public:
    HardwareTelemetrySampler() = default;

    /// Samples host CPU, RAM, disk I/O, and optional NVIDIA GPU metrics.
    TelemetrySample sample_once();

    /// Records a telemetry sample into `MetricStore` under `sys.*` series
    /// and returns any detected bottlenecks or near-OOM warnings.
    std::vector<RunDiagnostic> record_and_analyze(MetricStore& metrics,
                                                  const std::string& run_id,
                                                  std::int64_t step,
                                                  const TelemetrySample& sample);

    /// Pure analysis helper for unit testing and diagnostics.
    static std::vector<RunDiagnostic> analyze_sample(const TelemetrySample& sample,
                                                     double vram_peak_mb = 0.0);

    double vram_peak_mb() const noexcept { return vram_peak_mb_; }

private:
    double vram_peak_mb_{0.0};
    std::uint64_t prev_cpu_idle_{0};
    std::uint64_t prev_cpu_total_{0};
    bool has_prev_cpu_{false};
};

}  // namespace zwirl::ml
