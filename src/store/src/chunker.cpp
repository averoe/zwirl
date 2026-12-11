#include "zwirl/store/chunker.hpp"

#include <nlohmann/json.hpp>

#include <array>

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

}  // namespace zwirl::store
