#include "zwirl/core/snapshot.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace zwirl::core {

std::string TreeObject::serialize() const {
    auto sorted = entries;
    std::sort(sorted.begin(), sorted.end(),
              [](const TreeEntry& a, const TreeEntry& b) { return a.path < b.path; });

    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : sorted) {
        arr.push_back(nlohmann::json{
            {"file_id", e.file_id.to_string()},
            {"path", e.path},
            {"hash", e.hash.prefixed()},
            {"size", e.size},
            {"mode", e.mode},
        });
    }
    return nlohmann::json{{"schema", 1}, {"entries", std::move(arr)}}.dump();
}

Result<TreeObject> TreeObject::deserialize(std::span<const std::byte> data) {
    const std::string_view sv(reinterpret_cast<const char*>(data.data()), data.size());
    const auto j = nlohmann::json::parse(sv, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("entries") || !j["entries"].is_array()) {
        return make_error(ErrorCode::CorruptObject, "Invalid tree object JSON");
    }

    TreeObject tree;
    for (const auto& item : j["entries"]) {
        if (!item.is_object()) {
            return make_error(ErrorCode::CorruptObject, "Invalid tree entry");
        }
        auto fid = UuidV7::parse(item.value("file_id", ""));
        if (!fid) return fid.error();
        auto hash = Blake3Hash::parse(item.value("hash", ""));
        if (!hash) return hash.error();

        TreeEntry te;
        te.file_id = fid.value();
        te.path = item.value("path", "");
        te.hash = hash.value();
        te.size = item.value("size", std::uint64_t{0});
        te.mode = item.value("mode", std::uint32_t{0644});
        tree.entries.push_back(std::move(te));
    }
    return tree;
}

std::string serialize_snapshot_body(
    const Blake3Hash& tree,
    const std::vector<Blake3Hash>& parents,
    const UuidV7& change_id,
    const std::vector<std::string>& authors,
    SnapshotKind kind) {
    nlohmann::json p_arr = nlohmann::json::array();
    for (const auto& p : parents) {
        p_arr.push_back(p.prefixed());
    }
    return nlohmann::json{
        {"schema", 1},
        {"tree", tree.prefixed()},
        {"parents", std::move(p_arr)},
        {"change_id", change_id.to_string()},
        {"authors", authors},
        {"kind", to_string(kind)},
    }
        .dump();
}

SnapshotKind parse_snapshot_kind(std::string_view s) noexcept {
    if (s == "checkpoint") return SnapshotKind::Checkpoint;
    if (s == "saved") return SnapshotKind::Saved;
    if (s == "merge") return SnapshotKind::Merge;
    if (s == "landing") return SnapshotKind::Landing;
    if (s == "restore") return SnapshotKind::Restore;
    return SnapshotKind::Checkpoint;
}

ChangeState parse_change_state(std::string_view s) noexcept {
    if (s == "open") return ChangeState::Open;
    if (s == "saved") return ChangeState::Saved;
    if (s == "shared") return ChangeState::Shared;
    if (s == "in_review") return ChangeState::InReview;
    if (s == "landed") return ChangeState::Landed;
    if (s == "abandoned") return ChangeState::Abandoned;
    return ChangeState::Open;
}

}  // namespace zwirl::core
