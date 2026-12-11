#include "zwirl/merge/merge.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <unordered_map>

namespace zwirl::merge {

namespace {

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t nl = text.find('\n', start);
        if (nl == std::string_view::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, nl - start + 1));
        start = nl + 1;
    }
    return lines;
}

struct EditHunk {
    std::size_t base_start{0};
    std::size_t base_end{0};
    std::vector<std::string_view> replacement;
};

/// Computes LCS-aligned diff hunks from `base` to `side`.
std::vector<EditHunk> diff_hunks(const std::vector<std::string_view>& base,
                                 const std::vector<std::string_view>& side) {
    const std::size_t n = base.size();
    const std::size_t m = side.size();

    // DP table for LCS length
    std::vector<std::vector<std::size_t>> dp(n + 1, std::vector<std::size_t>(m + 1, 0));
    for (std::size_t i = n; i > 0; --i) {
        for (std::size_t j = m; j > 0; --j) {
            if (base[i - 1] == side[j - 1]) {
                dp[i - 1][j - 1] = dp[i][j] + 1;
            } else {
                dp[i - 1][j - 1] = std::max(dp[i][j - 1], dp[i - 1][j]);
            }
        }
    }

    std::vector<EditHunk> hunks;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < n || j < m) {
        if (i < n && j < m && base[i] == side[j]) {
            ++i;
            ++j;
            continue;
        }
        const std::size_t b_start = i;
        std::vector<std::string_view> rep;
        while ((i < n || j < m) && !(i < n && j < m && base[i] == side[j])) {
            if (i < n && (j == m || dp[i + 1][j] >= dp[i][j + 1])) {
                ++i;
            } else {
                rep.push_back(side[j]);
                ++j;
            }
        }
        hunks.push_back(EditHunk{b_start, i, std::move(rep)});
    }
    return hunks;
}

bool hunks_equal(const EditHunk& a, const EditHunk& b) {
    return a.base_start == b.base_start && a.base_end == b.base_end &&
           a.replacement == b.replacement;
}

bool hunks_overlap_or_adjacent(const EditHunk& a, const EditHunk& b) {
    // Adjacent insertions at the same point or overlapping base ranges conflict
    if (a.base_start == a.base_end && b.base_start == b.base_end) {
        return a.base_start == b.base_start;
    }
    return !(a.base_end < b.base_start || b.base_end < a.base_start);
}

}  // namespace

bool is_binary_bytes(std::span<const std::byte> data) noexcept {
    for (std::byte b : data) {
        if (b == std::byte{0}) {
            return true;
        }
    }
    return false;
}

LineMergeResult three_way_line_merge(std::string_view base,
                                     std::string_view ours,
                                     std::string_view theirs,
                                     bool emit_markers) {
    if (ours == theirs) {
        return LineMergeResult{true, std::string(ours)};
    }
    if (ours == base) {
        return LineMergeResult{true, std::string(theirs)};
    }
    if (theirs == base) {
        return LineMergeResult{true, std::string(ours)};
    }

    const auto base_lines = split_lines(base);
    const auto ours_lines = split_lines(ours);
    const auto theirs_lines = split_lines(theirs);

    const auto h_ours = diff_hunks(base_lines, ours_lines);
    const auto h_theirs = diff_hunks(base_lines, theirs_lines);

    LineMergeResult res;
    std::size_t b_pos = 0;
    std::size_t oi = 0;
    std::size_t ti = 0;

    auto emit_base_until = [&](std::size_t target) {
        while (b_pos < target && b_pos < base_lines.size()) {
            res.merged.append(base_lines[b_pos++]);
        }
    };

    auto emit_hunk = [&](const EditHunk& h) {
        emit_base_until(h.base_start);
        for (auto line : h.replacement) {
            res.merged.append(line);
        }
        b_pos = h.base_end;
    };

    while (oi < h_ours.size() && ti < h_theirs.size()) {
        const auto& ho = h_ours[oi];
        const auto& ht = h_theirs[ti];

        if (hunks_equal(ho, ht)) {
            emit_hunk(ho);
            ++oi;
            ++ti;
        } else if (hunks_overlap_or_adjacent(ho, ht)) {
            res.clean = false;
            if (!emit_markers) {
                return LineMergeResult{false, std::string(ours)};
            }
            const std::size_t c_start = std::min(ho.base_start, ht.base_start);
            const std::size_t c_end = std::max(ho.base_end, ht.base_end);
            emit_base_until(c_start);
            res.merged.append("<<<<<<< ours\n");
            for (auto l : ho.replacement) res.merged.append(l);
            res.merged.append("=======\n");
            for (auto l : ht.replacement) res.merged.append(l);
            res.merged.append(">>>>>>> theirs\n");
            b_pos = c_end;
            ++oi;
            ++ti;
        } else if (ho.base_end < ht.base_start) {
            emit_hunk(ho);
            ++oi;
        } else {
            emit_hunk(ht);
            ++ti;
        }
    }

    while (oi < h_ours.size()) {
        emit_hunk(h_ours[oi++]);
    }
    while (ti < h_theirs.size()) {
        emit_hunk(h_theirs[ti++]);
    }
    emit_base_until(base_lines.size());

    return res;
}

core::Result<TreeMergeResult> three_way_tree_merge(const core::TreeObject& base,
                                                   const core::TreeObject& ours,
                                                   const core::TreeObject& theirs,
                                                   store::ObjectStore& objects,
                                                   const StructuralMergeConfig& structural_cfg) {
    std::unordered_map<std::string, core::TreeEntry> base_map;
    std::unordered_map<std::string, core::TreeEntry> ours_map;
    std::unordered_map<std::string, core::TreeEntry> theirs_map;
    std::set<std::string> all_ids;

    for (const auto& e : base.entries) {
        const auto id = e.file_id.to_string();
        base_map.emplace(id, e);
        all_ids.insert(id);
    }
    for (const auto& e : ours.entries) {
        const auto id = e.file_id.to_string();
        ours_map.emplace(id, e);
        all_ids.insert(id);
    }
    for (const auto& e : theirs.entries) {
        const auto id = e.file_id.to_string();
        theirs_map.emplace(id, e);
        all_ids.insert(id);
    }

    TreeMergeResult result;
    std::map<std::string, core::TreeEntry> by_path;

    auto add_to_path = [&](core::TreeEntry entry) {
        auto it = by_path.find(entry.path);
        if (it == by_path.end()) {
            by_path.emplace(entry.path, std::move(entry));
            return;
        }
        // Two new files at one path
        if (it->second.hash == entry.hash) {
            // Same bytes -> keep the lower file ID
            if (entry.file_id < it->second.file_id) {
                it->second = std::move(entry);
            }
        } else {
            // Name collision -> conflict, keep ours (existing)
            result.conflicts.push_back(ConflictItem{
                core::UuidV7::generate(),
                ConflictKind::NameCollision,
                entry.file_id,
                entry.path,
                std::nullopt,
                it->second.hash,
                entry.hash,
                "open",
            });
        }
    };

    for (const auto& id_str : all_ids) {
        const auto* b = base_map.contains(id_str) ? &base_map.at(id_str) : nullptr;
        const auto* o = ours_map.contains(id_str) ? &ours_map.at(id_str) : nullptr;
        const auto* t = theirs_map.contains(id_str) ? &theirs_map.at(id_str) : nullptr;

        // 1. Deleted on one or both sides
        if (b != nullptr && (o == nullptr || t == nullptr)) {
            if (o == nullptr && t == nullptr) {
                continue;  // Both deleted
            }
            const auto* survivor = o ? o : t;
            const bool survivor_changed =
                (survivor->hash != b->hash || survivor->path != b->path || survivor->mode != b->mode);
            if (!survivor_changed) {
                continue;  // Only one side deleted, other unchanged -> delete
            }
            // One deleted, other edited -> Conflict (keep ours if present)
            result.conflicts.push_back(ConflictItem{
                core::UuidV7::generate(),
                ConflictKind::DeleteEdit,
                b->file_id,
                survivor->path,
                b->hash,
                o ? std::optional<core::Blake3Hash>{o->hash} : std::nullopt,
                t ? std::optional<core::Blake3Hash>{t->hash} : std::nullopt,
                "open",
            });
            if (o != nullptr) {
                add_to_path(*o);
            }
            continue;
        }

        // 2. Added on one or both sides (not in base)
        if (b == nullptr) {
            if (o != nullptr && t == nullptr) {
                add_to_path(*o);
            } else if (t != nullptr && o == nullptr) {
                add_to_path(*t);
            } else if (o != nullptr && t != nullptr) {
                add_to_path(*o);
            }
            continue;
        }

        // 3. Present in base, ours, and theirs
        // Merge path
        std::string merged_path = b->path;
        const bool o_renamed = (o->path != b->path);
        const bool t_renamed = (t->path != b->path);
        if (o_renamed && !t_renamed) {
            merged_path = o->path;
        } else if (t_renamed && !o_renamed) {
            merged_path = t->path;
        } else if (o_renamed && t_renamed) {
            if (o->path == t->path) {
                merged_path = o->path;
            } else {
                // Both renamed differently -> Conflict, keep ours
                merged_path = o->path;
                result.conflicts.push_back(ConflictItem{
                    core::UuidV7::generate(),
                    ConflictKind::Rename,
                    b->file_id,
                    o->path,
                    b->hash,
                    o->hash,
                    t->hash,
                    "open",
                });
            }
        }

        // Merge mode
        std::uint32_t merged_mode = b->mode;
        if (o->mode != b->mode) merged_mode = o->mode;
        else if (t->mode != b->mode) merged_mode = t->mode;

        // Merge content
        core::Blake3Hash merged_hash = b->hash;
        std::uint64_t merged_size = b->size;
        const bool o_edited = (o->hash != b->hash);
        const bool t_edited = (t->hash != b->hash);

        if (o_edited && !t_edited) {
            merged_hash = o->hash;
            merged_size = o->size;
        } else if (t_edited && !o_edited) {
            merged_hash = t->hash;
            merged_size = t->size;
        } else if (o_edited && t_edited) {
            if (o->hash == t->hash) {
                merged_hash = o->hash;
                merged_size = o->size;
            } else {
                auto b_bytes = objects.get_bytes(b->hash);
                auto o_bytes = objects.get_bytes(o->hash);
                auto t_bytes = objects.get_bytes(t->hash);
                if (!b_bytes || !o_bytes || !t_bytes) {
                    return core::make_error(core::ErrorCode::NotFound,
                                            "Missing object during three-way merge");
                }

                if (is_binary_bytes(b_bytes.value()) || is_binary_bytes(o_bytes.value()) ||
                    is_binary_bytes(t_bytes.value())) {
                    result.conflicts.push_back(ConflictItem{
                        core::UuidV7::generate(),
                        ConflictKind::Binary,
                        b->file_id,
                        merged_path,
                        b->hash,
                        o->hash,
                        t->hash,
                        "open",
                    });
                    merged_hash = o->hash;
                    merged_size = o->size;
                } else {
                    const std::string_view b_sv(
                        reinterpret_cast<const char*>(b_bytes.value().data()),
                        b_bytes.value().size());
                    const std::string_view o_sv(
                        reinterpret_cast<const char*>(o_bytes.value().data()),
                        o_bytes.value().size());
                    const std::string_view t_sv(
                        reinterpret_cast<const char*>(t_bytes.value().data()),
                        t_bytes.value().size());

                    auto lm = three_way_line_merge(b_sv, o_sv, t_sv, false);
                    const auto lang = LanguageProfile::detect_from_path(merged_path);
                    bool resolved_structurally = false;
                    if (!lm.clean && lang != LanguageId::Unknown &&
                        structural_cfg.mode == StructuralMergeMode::Automatic) {
                        auto sm = StructuralMerger::merge(lang, b_sv, o_sv, t_sv, structural_cfg);
                        if (sm.resolved) {
                            auto h_res = objects.put_bytes(std::as_bytes(
                                std::span{sm.merged_text.data(), sm.merged_text.size()}));
                            if (!h_res) return h_res.error();
                            merged_hash = h_res.value();
                            merged_size = sm.merged_text.size();
                            result.auto_resolved_paths.push_back(merged_path);
                            resolved_structurally = true;
                        }
                    }

                    if (!resolved_structurally) {
                        if (lm.clean) {
                            auto h_res = objects.put_bytes(
                                std::as_bytes(std::span{lm.merged.data(), lm.merged.size()}));
                            if (!h_res) return h_res.error();
                            merged_hash = h_res.value();
                            merged_size = lm.merged.size();
                        } else {
                            result.conflicts.push_back(ConflictItem{
                                core::UuidV7::generate(),
                                ConflictKind::Content,
                                b->file_id,
                                merged_path,
                                b->hash,
                                o->hash,
                                t->hash,
                                "open",
                            });
                            merged_hash = o->hash;
                            merged_size = o->size;
                        }
                    }
                }
            }
        }

        add_to_path(core::TreeEntry{b->file_id, merged_path, merged_hash, merged_size, merged_mode});
    }

    for (auto& [_, entry] : by_path) {
        result.merged_tree.entries.push_back(std::move(entry));
    }
    return result;
}

}  // namespace zwirl::merge
