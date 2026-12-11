#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/types.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::core {

struct TreeEntry {
    UuidV7 file_id;
    std::string path;
    Blake3Hash hash;
    std::uint64_t size{0};
    std::uint32_t mode{0644};
};

struct TreeObject {
    std::vector<TreeEntry> entries;  // Sorted lexicographically by path

    [[nodiscard]] std::string serialize() const;
    [[nodiscard]] static Result<TreeObject> deserialize(std::span<const std::byte> data);
};

/// Canonical serialization of a SnapshotRecord (without `id`) for hashing,
/// and full serialization/deserialization helpers.
[[nodiscard]] std::string serialize_snapshot_body(
    const Blake3Hash& tree,
    const std::vector<Blake3Hash>& parents,
    const UuidV7& change_id,
    const std::vector<std::string>& authors,
    SnapshotKind kind,
    const std::optional<Blake3Hash>& state_meta = std::nullopt);

[[nodiscard]] std::string serialize_state_metadata(const StateMetadata& meta);
[[nodiscard]] Result<StateMetadata> deserialize_state_metadata(std::span<const std::byte> data);

[[nodiscard]] SnapshotKind parse_snapshot_kind(std::string_view s) noexcept;
[[nodiscard]] ChangeState parse_change_state(std::string_view s) noexcept;

}  // namespace zwirl::core
