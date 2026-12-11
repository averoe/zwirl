#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/snapshot.hpp"
#include "zwirl/merge/structural_merge.hpp"
#include "zwirl/store/object_store.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::merge {

enum class ConflictKind {
    Content,
    Rename,
    DeleteEdit,
    NameCollision,
    Binary
};

struct ConflictItem {
    core::UuidV7 id;
    ConflictKind kind{ConflictKind::Content};
    core::UuidV7 file_id;
    std::string path;
    std::optional<core::Blake3Hash> base;
    std::optional<core::Blake3Hash> ours;
    std::optional<core::Blake3Hash> theirs;
    std::string status{"open"};
};

struct LineMergeResult {
    bool clean{true};
    std::string merged;
};

struct TreeMergeResult {
    core::TreeObject merged_tree;
    std::vector<ConflictItem> conflicts;
    std::vector<std::string> auto_resolved_paths;

    [[nodiscard]] bool has_conflicts() const noexcept { return !conflicts.empty(); }
};

/// Returns true if `data` appears to be binary (contains NUL byte or invalid UTF-8).
[[nodiscard]] bool is_binary_bytes(std::span<const std::byte> data) noexcept;

/// Three-way line merge (base, ours, theirs).
/// Non-overlapping edits and identical edits merge cleanly.
/// Overlapping or adjacent edits return `clean = false` (and `merged` with conflict markers if requested).
[[nodiscard]] LineMergeResult three_way_line_merge(
    std::string_view base,
    std::string_view ours,
    std::string_view theirs,
    bool emit_markers = false);

/// Three-way tree + content merge per Zwirl design Section 8.
/// On conflict, the working tree keeps `ours` (if present) and records base/ours/theirs in `conflicts`.
[[nodiscard]] core::Result<TreeMergeResult> three_way_tree_merge(
    const core::TreeObject& base,
    const core::TreeObject& ours,
    const core::TreeObject& theirs,
    store::ObjectStore& objects,
    const StructuralMergeConfig& structural_cfg = {});

}  // namespace zwirl::merge
