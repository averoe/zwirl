#include "zwirl/store/chunker.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <fstream>

namespace zwirl::store {

namespace {

constexpr std::array<std::uint64_t, 256> make_gear_table() {
    std::array<std::uint64_t, 256> tbl{};
    std::uint64_t state = 0x9e3779b97f4a7c15ULL;
    for (std::size_t i = 0; i < 256; ++i) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        tbl[i] = state;
    }
    return tbl;
}

constexpr auto kGearTable = make_gear_table();

std::uint64_t mask_for_size(std::size_t target) {
    std::uint64_t bits = 0;
    std::size_t v = target;
    while (v > 1) {
        v >>= 1;
        ++bits;
    }
    return bits >= 64 ? ~0ULL : ((1ULL << bits) - 1ULL);
}

}  // namespace

std::vector<ChunkSlice> FastCdcChunker::chunk_boundaries(
    std::span<const std::byte> data, const ChunkConfig& cfg) {
    std::vector<ChunkSlice> slices;
    if (data.empty()) return slices;

    const std::uint64_t mask_small = mask_for_size(cfg.avg_size) << 1 | 1ULL;
    const std::uint64_t mask_large = mask_for_size(cfg.avg_size) >> 1;

    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t remaining = data.size() - offset;
        if (remaining <= cfg.min_size) {
            const auto span = data.subspan(offset, remaining);
            slices.push_back(ChunkSlice{offset, remaining, core::Blake3Hash::from_bytes(span)});
            break;
        }

        const std::size_t max_len = std::min(remaining, cfg.max_size);
        const std::size_t normal_len = std::min(remaining, cfg.avg_size);
        std::size_t cut = max_len;
        std::uint64_t fp = 0;

        for (std::size_t i = cfg.min_size; i < normal_len; ++i) {
            fp = (fp << 1) + kGearTable[static_cast<std::uint8_t>(data[offset + i])];
            if ((fp & mask_small) == 0) {
                cut = i + 1;
                break;
            }
        }
        if (cut == max_len) {
            for (std::size_t i = normal_len; i < max_len; ++i) {
                fp = (fp << 1) + kGearTable[static_cast<std::uint8_t>(data[offset + i])];
                if ((fp & mask_large) == 0) {
                    cut = i + 1;
                    break;
                }
            }
        }

        const auto span = data.subspan(offset, cut);
        slices.push_back(ChunkSlice{offset, cut, core::Blake3Hash::from_bytes(span)});
        offset += cut;
    }

    return slices;
}

core::Result<core::Blake3Hash> FastCdcChunker::put_chunked(
    ObjectStore& store, std::span<const std::byte> data, const ChunkConfig& cfg) {
    const auto slices = chunk_boundaries(data, cfg);
    nlohmann::json chunks_json = nlohmann::json::array();

    for (const auto& s : slices) {
        auto h = store.put_bytes(data.subspan(s.offset, s.length));
        if (!h) return h.error();
        chunks_json.push_back(nlohmann::json{
            {"offset", s.offset},
            {"length", s.length},
            {"hash", h.value().prefixed()},
        });
    }

    const std::string manifest = nlohmann::json{
        {"kind", "chunk_manifest"},
        {"schema", 1},
        {"total_size", data.size()},
        {"chunks", std::move(chunks_json)},
    }
                                     .dump();

    return store.put_bytes(std::as_bytes(std::span{manifest.data(), manifest.size()}));
}

core::Result<std::vector<std::byte>> FastCdcChunker::get_chunked(
    const ObjectStore& store, const core::Blake3Hash& manifest_hash) {
    auto mb = store.get_bytes(manifest_hash);
    if (!mb) return mb.error();

    const std::string_view sv(reinterpret_cast<const char*>(mb.value().data()), mb.value().size());
    const auto j = nlohmann::json::parse(sv, nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("kind", "") != "chunk_manifest" ||
        !j.contains("chunks") || !j["chunks"].is_array()) {
        return core::make_error(core::ErrorCode::CorruptObject, "Invalid chunk manifest");
    }

    const std::size_t total_size = j.value("total_size", std::size_t{0});
    std::vector<std::byte> out;
    out.reserve(total_size);

    for (const auto& c : j["chunks"]) {
        auto h = core::Blake3Hash::parse(c.value("hash", ""));
        if (!h) return h.error();
        auto cb = store.get_bytes(h.value());
        if (!cb) return cb.error();
        out.insert(out.end(), cb.value().begin(), cb.value().end());
    }

    return out;
}

core::Result<core::Blake3Hash> FastCdcChunker::put_file_chunked(
    ObjectStore& store, const std::filesystem::path& file_path, const ChunkConfig& cfg) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Failed to open file: " + file_path.string());
    }

    const std::uint64_t mask_small = mask_for_size(cfg.avg_size) << 1 | 1ULL;
    const std::uint64_t mask_large = mask_for_size(cfg.avg_size) >> 1;

    std::vector<std::byte> buf;
    buf.reserve(cfg.max_size * 2);
    std::array<std::byte, 256 * 1024> read_buf{};
    nlohmann::json chunks_json = nlohmann::json::array();
    std::size_t total_offset = 0;

    auto flush_one_chunk = [&](std::size_t cut) -> core::Result<void> {
        auto h = store.put_bytes(std::span<const std::byte>{buf.data(), cut});
        if (!h) return h.error();
        chunks_json.push_back(nlohmann::json{
            {"offset", total_offset},
            {"length", cut},
            {"hash", h.value().prefixed()},
        });
        total_offset += cut;
        buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(cut));
        return core::ok();
    };

    bool eof = false;
    while (!eof || !buf.empty()) {
        while (!eof && buf.size() < cfg.max_size) {
            in.read(reinterpret_cast<char*>(read_buf.data()),
                    static_cast<std::streamsize>(read_buf.size()));
            const auto got = static_cast<std::size_t>(in.gcount());
            if (got > 0) {
                buf.insert(buf.end(), read_buf.data(), read_buf.data() + got);
            }
            if (in.eof() || got == 0) {
                eof = true;
            }
        }
        if (buf.empty()) break;

        if (buf.size() <= cfg.min_size && eof) {
            auto r = flush_one_chunk(buf.size());
            if (!r) return r.error();
            break;
        }

        const std::size_t max_len = std::min(buf.size(), cfg.max_size);
        const std::size_t normal_len = std::min(buf.size(), cfg.avg_size);
        std::size_t cut = max_len;
        std::uint64_t fp = 0;

        for (std::size_t i = cfg.min_size; i < normal_len; ++i) {
            fp = (fp << 1) + kGearTable[static_cast<std::uint8_t>(buf[i])];
            if ((fp & mask_small) == 0) {
                cut = i + 1;
                break;
            }
        }
        if (cut == max_len) {
            for (std::size_t i = normal_len; i < max_len; ++i) {
                fp = (fp << 1) + kGearTable[static_cast<std::uint8_t>(buf[i])];
                if ((fp & mask_large) == 0) {
                    cut = i + 1;
                    break;
                }
            }
        }

        auto r = flush_one_chunk(cut);
        if (!r) return r.error();
    }

    const std::string manifest = nlohmann::json{
        {"kind", "chunk_manifest"},
        {"schema", 1},
        {"total_size", total_offset},
        {"chunks", std::move(chunks_json)},
    }
                                     .dump();
    return store.put_bytes(std::as_bytes(std::span{manifest.data(), manifest.size()}));
}

core::Result<void> FastCdcChunker::extract_to_file(
    const ObjectStore& store,
    const core::Blake3Hash& hash,
    const std::filesystem::path& dest_path) {
    auto bytes_res = store.get_bytes(hash);
    if (!bytes_res) return bytes_res.error();
    const auto& raw = bytes_res.value();

    std::error_code ec;
    if (dest_path.has_parent_path()) {
        std::filesystem::create_directories(dest_path.parent_path(), ec);
    }
    std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to write file: " + dest_path.string());
    }

    std::vector<core::Blake3Hash> chunks;
    if (collect_manifest_chunks(raw, chunks)) {
        for (const auto& ch : chunks) {
            auto cb = store.get_bytes(ch);
            if (!cb) return cb.error();
            if (!cb.value().empty()) {
                out.write(reinterpret_cast<const char*>(cb.value().data()),
                          static_cast<std::streamsize>(cb.value().size()));
            }
        }
    } else if (!raw.empty()) {
        out.write(reinterpret_cast<const char*>(raw.data()),
                  static_cast<std::streamsize>(raw.size()));
    }
    out.flush();
    if (!out) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to flush file: " + dest_path.string());
    }
    return core::ok();
}

bool FastCdcChunker::collect_manifest_chunks(
    std::span<const std::byte> bytes, std::vector<core::Blake3Hash>& out_hashes) {
    if (bytes.size() < 20 || bytes.size() > 16 * 1024 * 1024) return false;
    const std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (sv.find("\"chunk_manifest\"") == std::string_view::npos) return false;
    const auto j = nlohmann::json::parse(sv, nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("kind", "") != "chunk_manifest" ||
        !j.contains("chunks") || !j["chunks"].is_array()) {
        return false;
    }
    for (const auto& c : j["chunks"]) {
        auto h = core::Blake3Hash::parse(c.value("hash", ""));
        if (h) out_hashes.push_back(h.value());
    }
    return true;
}

}  // namespace zwirl::store
