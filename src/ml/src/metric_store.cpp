#include "zwirl/ml/metric_store.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>

namespace zwirl::ml {

namespace {

constexpr std::size_t kRecordBytes = 28;  // 8 (step) + 8 (ts) + 8 (val) + 4 (crc32)

constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> tbl{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
        tbl[i] = c;
    }
    return tbl;
}

constexpr auto kCrc32Table = make_crc32_table();

std::uint32_t crc32_compute(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::byte b : data) {
        const auto idx = static_cast<std::uint8_t>((crc ^ static_cast<std::uint8_t>(b)) & 0xFFu);
        crc = (crc >> 8) ^ kCrc32Table[idx];
    }
    return ~crc;
}

std::string sanitize_name(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.') {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out.empty() ? "series" : out;
}

std::string unsanitize_name(std::string_view s) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_val(s[i + 1]);
            const int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

void encode_record(const MetricPoint& p, std::array<std::byte, kRecordBytes>& buf) noexcept {
    std::memcpy(buf.data(), &p.step, 8);
    std::memcpy(buf.data() + 8, &p.timestamp_ms, 8);
    std::memcpy(buf.data() + 16, &p.value, 8);
    const std::uint32_t crc = crc32_compute(std::span<const std::byte>{buf.data(), 24});
    std::memcpy(buf.data() + 24, &crc, 4);
}

bool decode_record(std::span<const std::byte, kRecordBytes> buf, MetricPoint& out) noexcept {
    const std::uint32_t expected = crc32_compute(buf.subspan(0, 24));
    std::uint32_t actual = 0;
    std::memcpy(&actual, buf.data() + 24, 4);
    if (expected != actual) {
        return false;
    }
    std::memcpy(&out.step, buf.data(), 8);
    std::memcpy(&out.timestamp_ms, buf.data() + 8, 8);
    std::memcpy(&out.value, buf.data() + 16, 8);
    return true;
}

}  // namespace

MetricStore::MetricStore(std::filesystem::path metrics_dir)
    : metrics_dir_(std::move(metrics_dir)) {}

core::Result<void> MetricStore::init() {
    std::error_code ec;
    std::filesystem::create_directories(metrics_dir_, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to create metrics dir: " + ec.message());
    }
    return core::ok();
}

std::filesystem::path MetricStore::segment_path(
    std::string_view run_id, std::string_view series_name) const {
    return metrics_dir_ / sanitize_name(run_id) / (sanitize_name(series_name) + ".seg");
}

core::Result<void> MetricStore::append(
    std::string_view run_id, std::string_view series_name, std::span<const MetricPoint> points) {
    if (points.empty()) return core::ok();
    const auto path = segment_path(run_id, series_name);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to create run metrics dir: " + ec.message());
    }

    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to open metric segment: " + path.string());
    }

    std::vector<std::byte> batch(points.size() * kRecordBytes);
    for (std::size_t i = 0; i < points.size(); ++i) {
        std::array<std::byte, kRecordBytes> rec{};
        encode_record(points[i], rec);
        std::memcpy(batch.data() + i * kRecordBytes, rec.data(), kRecordBytes);
    }
    out.write(reinterpret_cast<const char*>(batch.data()),
              static_cast<std::streamsize>(batch.size()));
    out.flush();
    if (!out) {
        return core::make_error(core::ErrorCode::IoError, "Failed to flush metric segment");
    }
    return core::ok();
}

core::Result<std::vector<MetricPoint>> MetricStore::read_series(
    std::string_view run_id, std::string_view series_name) const {
    return read_series_file(segment_path(run_id, series_name));
}

core::Result<std::vector<MetricPoint>> MetricStore::read_series_file(
    const std::filesystem::path& path) const {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return std::vector<MetricPoint>{};
    }

    const std::uint64_t fsize = std::filesystem::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to read metric segment: " + path.string());
    }

    std::vector<MetricPoint> out;
    if (!ec && fsize >= kRecordBytes) {
        out.reserve(static_cast<std::size_t>(fsize / kRecordBytes));
    }
    constexpr std::size_t kChunkRecords = 2048;
    std::vector<std::byte> chunk(kChunkRecords * kRecordBytes);
    while (in) {
        in.read(reinterpret_cast<char*>(chunk.data()),
                static_cast<std::streamsize>(chunk.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        const std::size_t complete = (got / kRecordBytes) * kRecordBytes;
        bool torn = false;
        for (std::size_t off = 0; off < complete; off += kRecordBytes) {
            MetricPoint pt;
            if (!decode_record(std::span<const std::byte, kRecordBytes>{chunk.data() + off, kRecordBytes},
                               pt)) {
                torn = true;
                break;
            }
            out.push_back(pt);
        }
        if (torn || got < chunk.size()) {
            break;
        }
    }
    return out;
}

core::Result<std::vector<MetricPoint>> MetricStore::read_downsampled(
    std::string_view run_id, std::string_view series_name, std::size_t max_points) const {
    auto all_res = read_series(run_id, series_name);
    if (!all_res) return all_res.error();
    auto& all = all_res.value();
    if (max_points == 0 || all.size() <= max_points) {
        return all;
    }

    // Min-max bucketing preserves peaks and troughs
    const std::size_t buckets = std::max<std::size_t>(1, max_points / 2);
    const std::size_t bucket_size = (all.size() + buckets - 1) / buckets;
    std::vector<MetricPoint> out;
    out.reserve(buckets * 2);

    for (std::size_t start = 0; start < all.size(); start += bucket_size) {
        const std::size_t end = std::min(all.size(), start + bucket_size);
        std::size_t min_idx = start;
        std::size_t max_idx = start;
        for (std::size_t i = start + 1; i < end; ++i) {
            if (all[i].value < all[min_idx].value) min_idx = i;
            if (all[i].value > all[max_idx].value) max_idx = i;
        }
        if (min_idx <= max_idx) {
            out.push_back(all[min_idx]);
            if (max_idx != min_idx) out.push_back(all[max_idx]);
        } else {
            out.push_back(all[max_idx]);
            out.push_back(all[min_idx]);
        }
    }
    return out;
}

core::Result<std::vector<SeriesSummary>> MetricStore::list_series(
    std::string_view run_id) const {
    const auto dir = metrics_dir_ / sanitize_name(run_id);
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return std::vector<SeriesSummary>{};
    }

    std::vector<SeriesSummary> out;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".seg") continue;
        const std::string name = unsanitize_name(entry.path().stem().string());
        auto pts_res = read_series(run_id, name);
        if (!pts_res || pts_res.value().empty()) continue;

        const auto& pts = pts_res.value();
        SeriesSummary sum;
        sum.name = name;
        sum.count = pts.size();
        sum.min_val = pts[0].value;
        sum.max_val = pts[0].value;
        for (const auto& pt : pts) {
            if (pt.value < sum.min_val) sum.min_val = pt.value;
            if (pt.value > sum.max_val) sum.max_val = pt.value;
        }
        sum.last_val = pts.back().value;
        sum.last_step = pts.back().step;
        out.push_back(std::move(sum));
    }
    std::sort(out.begin(), out.end(),
              [](const SeriesSummary& a, const SeriesSummary& b) { return a.name < b.name; });
    return out;
}

core::Result<std::size_t> MetricStore::repair_series(
    std::string_view run_id, std::string_view series_name) {
    return repair_series_file(segment_path(run_id, series_name));
}

core::Result<std::size_t> MetricStore::repair_series_file(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return std::size_t{0};
    }
    const std::uint64_t orig_size = std::filesystem::file_size(path, ec);
    auto pts_res = read_series_file(path);
    if (!pts_res) return pts_res.error();
    const std::uint64_t valid_bytes = static_cast<std::uint64_t>(pts_res.value().size()) * kRecordBytes;
    if (valid_bytes < orig_size) {
        std::filesystem::resize_file(path, valid_bytes, ec);
        if (ec) {
            return core::make_error(core::ErrorCode::IoError,
                                    "Failed to truncate torn segment: " + ec.message());
        }
        return static_cast<std::size_t>(orig_size - valid_bytes);
    }
    return std::size_t{0};
}

}  // namespace zwirl::ml
