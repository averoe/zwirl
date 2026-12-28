#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/hash.hpp"
#include "zwirl/core/ids.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::ml {

struct MetricPoint {
    std::int64_t step{0};
    std::int64_t timestamp_ms{0};
    double value{0.0};
};

struct SeriesSummary {
    std::string name;
    std::uint64_t count{0};
    double min_val{0.0};
    double max_val{0.0};
    double last_val{0.0};
    std::int64_t last_step{0};
};

/// Append-only binary metric segment store (Section 5.6 & 5.13).
/// Each record is [step:i64][timestamp_ms:i64][value:f64][crc32:u32] (28 bytes)
/// so torn final writes on crash are detected and truncated cleanly.
class MetricStore {
public:
    explicit MetricStore(std::filesystem::path metrics_dir);

    [[nodiscard]] core::Result<void> init();

    /// Appends a batch of points for `run_id` / `series_name`.
    [[nodiscard]] core::Result<void> append(
        std::string_view run_id, std::string_view series_name, std::span<const MetricPoint> points);

    /// Reads all valid points for `run_id` / `series_name` (stopping at any torn tail).
    [[nodiscard]] core::Result<std::vector<MetricPoint>> read_series(
        std::string_view run_id, std::string_view series_name) const;

    /// Reads all valid points directly from a segment file path.
    [[nodiscard]] core::Result<std::vector<MetricPoint>> read_series_file(
        const std::filesystem::path& path) const;

    /// Downsamples a series to at most `max_points` using min-max bucket preservation.
    [[nodiscard]] core::Result<std::vector<MetricPoint>> read_downsampled(
        std::string_view run_id, std::string_view series_name, std::size_t max_points) const;

    /// Lists all series summaries for a run.
    [[nodiscard]] core::Result<std::vector<SeriesSummary>> list_series(
        std::string_view run_id) const;

    /// Repairs any torn tail records in a segment file, returning bytes truncated.
    [[nodiscard]] core::Result<std::size_t> repair_series(
        std::string_view run_id, std::string_view series_name);

    /// Repairs any torn tail records directly in a segment file path.
    [[nodiscard]] core::Result<std::size_t> repair_series_file(
        const std::filesystem::path& path);

private:
    std::filesystem::path metrics_dir_;

    [[nodiscard]] std::filesystem::path segment_path(
        std::string_view run_id, std::string_view series_name) const;
};

}  // namespace zwirl::ml
