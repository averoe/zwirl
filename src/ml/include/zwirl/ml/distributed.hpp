#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/metric_store.hpp"

struct sqlite3;

namespace zwirl::ml {

enum class ReduceOp {
    Mean,
    Sum,
};

std::string reduce_op_to_string(ReduceOp op);
ReduceOp reduce_op_from_string(const std::string& s);

struct ReducedMetricResult {
    bool committed{false};
    std::uint32_t arrived_ranks{0};
    std::uint32_t world_size{1};
    double reduced_value{0.0};
};

struct BarrierStatus {
    std::string run_id;
    std::int64_t step{0};
    std::uint32_t arrived_ranks{0};
    std::uint32_t world_size{1};
    bool released{false};
    std::string coherent_digest;
};

class DistributedCoordinator {
public:
    DistributedCoordinator() = default;
    ~DistributedCoordinator();

    DistributedCoordinator(const DistributedCoordinator&) = delete;
    DistributedCoordinator& operator=(const DistributedCoordinator&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Reports a metric value from `rank` out of `world_size`.
    /// When all ranks report for `(run_id, series, step)`, computes Mean or Sum
    /// and commits the single reduced point into `metrics`.
    core::Result<ReducedMetricResult> report_rank_metric(MetricStore& metrics,
                                                         const std::string& run_id,
                                                         const std::string& series,
                                                         std::int64_t step,
                                                         std::uint32_t rank,
                                                         std::uint32_t world_size,
                                                         double value,
                                                         ReduceOp op = ReduceOp::Mean);

    /// Synchronizes checkpoint barrier across ranks at `step`.
    /// Once all `world_size` ranks arrive, `released == true` and `coherent_digest`
    /// combines all rank checkpoint digests deterministically.
    core::Result<BarrierStatus> arrive_checkpoint_barrier(const std::string& run_id,
                                                          std::int64_t step,
                                                          std::uint32_t rank,
                                                          std::uint32_t world_size,
                                                          const std::string& rank_ckpt_digest);

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
