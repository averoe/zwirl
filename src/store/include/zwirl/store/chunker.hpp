#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/hash.hpp"
#include "zwirl/store/object_store.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace zwirl::store {

struct ChunkConfig {
    std::size_t min_size{64 * 1024};
    std::size_t avg_size{256 * 1024};
    std::size_t max_size{1024 * 1024};
    std::size_t large_file_threshold{8 * 1024 * 1024};  // 8 MB per Section 15
};

struct ChunkSlice {
    std::size_t offset{0};
    std::size_t length{0};
    core::Blake3Hash hash;
};

/// Gear-hash FastCDC content-defined chunker for large files (> 8 MB).
class FastCdcChunker {
public:
    /// Computes content-defined chunk boundaries for `data`.
    [[nodiscard]] static std::vector<ChunkSlice> chunk_boundaries(
        std::span<const std::byte> data, const ChunkConfig& cfg = {});

    /// Stores `data` as FastCDC chunks + a JSON ChunkManifest in `store`, returning manifest hash.
    [[nodiscard]] static core::Result<core::Blake3Hash> put_chunked(
        ObjectStore& store, std::span<const std::byte> data, const ChunkConfig& cfg = {});

    /// Streams `file_path` in bounded memory (<4 MB), storing FastCDC chunks + ChunkManifest.
    [[nodiscard]] static core::Result<core::Blake3Hash> put_file_chunked(
        ObjectStore& store, const std::filesystem::path& file_path, const ChunkConfig& cfg = {});

    /// Reassembles a ChunkManifest from `store` and verifies every chunk's BLAKE3 hash.
    [[nodiscard]] static core::Result<std::vector<std::byte>> get_chunked(
        const ObjectStore& store, const core::Blake3Hash& manifest_hash);

    /// Streams a ChunkManifest (or raw object if not a manifest) directly to `dest_path`.
    [[nodiscard]] static core::Result<void> extract_to_file(
        const ObjectStore& store,
        const core::Blake3Hash& hash,
        const std::filesystem::path& dest_path);

    /// If `bytes` is a valid ChunkManifest, appends all chunk hashes to `out_hashes` and returns true.
    [[nodiscard]] static bool collect_manifest_chunks(
        std::span<const std::byte> bytes, std::vector<core::Blake3Hash>& out_hashes);
};

}  // namespace zwirl::store
