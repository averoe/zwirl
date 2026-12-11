#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/hash.hpp"

#include <cstddef>
#include <filesystem>
#include <set>
#include <span>
#include <vector>

namespace zwirl::store {

/// Content-addressed, zstd-compressed object store under `.zwirl/objects/`
/// with atomic temp-write + flush + rename durability.
class ObjectStore {
public:
    explicit ObjectStore(std::filesystem::path zwirl_dir);

    /// Ensures `objects/` and `tmp/` directories exist.
    [[nodiscard]] core::Result<void> init();

    /// Stores raw bytes, returning their BLAKE3 hash. Deduplicates if already present.
    [[nodiscard]] core::Result<core::Blake3Hash> put_bytes(std::span<const std::byte> data);

    /// Reads a file from disk and stores its bytes.
    [[nodiscard]] core::Result<core::Blake3Hash> put_file(const std::filesystem::path& file_path);

    /// Reads, decompresses, and verifies the BLAKE3 hash of an object.
    [[nodiscard]] core::Result<std::vector<std::byte>> get_bytes(const core::Blake3Hash& hash) const;

    /// Returns true if the object file exists in the store.
    [[nodiscard]] bool exists(const core::Blake3Hash& hash) const noexcept;

    /// Verifies that the stored object decompresses and matches its BLAKE3 hash.
    [[nodiscard]] core::Result<void> verify(const core::Blake3Hash& hash) const;

    /// Removes stored objects not in `reachable`, returning the number of deleted objects.
    [[nodiscard]] core::Result<std::size_t> gc(const std::set<core::Blake3Hash>& reachable);

    [[nodiscard]] std::filesystem::path object_path(const core::Blake3Hash& hash) const;

private:
    std::filesystem::path zwirl_dir_;
    std::filesystem::path objects_dir_;
    std::filesystem::path tmp_dir_;
};

}  // namespace zwirl::store
