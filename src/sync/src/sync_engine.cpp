#include "zwirl/sync/sync_engine.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <unordered_map>

namespace zwirl::sync {

namespace {

core::Result<void> upload_snapshot_and_objects(
    agent::WorkspaceAgent& agent, SyncHub& hub, const core::SnapshotRecord& snap) {
    auto tree_bytes = agent.objects().get_bytes(snap.tree);
    if (!tree_bytes) return tree_bytes.error();
    auto tree_res = core::TreeObject::deserialize(tree_bytes.value());
    if (!tree_res) return tree_res.error();

    std::vector<core::Blake3Hash> candidates;
    candidates.push_back(snap.id);
    candidates.push_back(snap.tree);
    for (const auto& e : tree_res.value().entries) {
        candidates.push_back(e.hash);
    }

    auto want_res = hub.want_objects(candidates);
    if (!want_res) return want_res.error();

    for (const auto& h : want_res.value()) {
        auto b = agent.objects().get_bytes(h);
        if (!b) return b.error();
        auto put = hub.put_object(h, b.value());
        if (!put) return put;
    }

    return hub.put_snapshot(snap);
}

core::Result<core::SnapshotRecord> download_snapshot_and_objects(
    agent::WorkspaceAgent& agent, SyncHub& hub, const core::Blake3Hash& snap_id) {
    auto snap_res = hub.get_snapshot(snap_id);
    if (!snap_res || !snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Remote snapshot not found on hub: " + snap_id.prefixed());
    }
    const auto& snap = *snap_res.value();

    if (!agent.objects().exists(snap.tree)) {
        auto tb = hub.get_object(snap.tree);
        if (!tb) return tb.error();
        auto put = agent.objects().put_bytes(tb.value());
        if (!put) return put.error();
    }

    auto local_tb = agent.objects().get_bytes(snap.tree);
    if (!local_tb) return local_tb.error();
    auto tree_res = core::TreeObject::deserialize(local_tb.value());
    if (!tree_res) return tree_res.error();

    for (const auto& e : tree_res.value().entries) {
        if (!agent.objects().exists(e.hash)) {
            auto fb = hub.get_object(e.hash);
            if (!fb) return fb.error();
            auto put = agent.objects().put_bytes(fb.value());
            if (!put) return put.error();
        }
    }

    auto ins = agent.db().insert_snapshot(snap);
    if (!ins) return ins.error();

    return snap;
}

std::set<std::string> extract_identifiers(std::string_view text) {
    std::set<std::string> ids;
    std::string cur;
    for (char ch : text) {
        const auto uch = static_cast<unsigned char>(ch);
        if (std::isalnum(uch) || ch == '_') {
            cur.push_back(ch);
        } else {
            if (cur.size() >= 3 && !std::isdigit(static_cast<unsigned char>(cur[0]))) {
                ids.insert(cur);
            }
            cur.clear();
        }
    }
    if (cur.size() >= 3 && !std::isdigit(static_cast<unsigned char>(cur[0]))) {
        ids.insert(cur);
    }
    return ids;
}

void persist_conflicts_to_disk(agent::WorkspaceAgent& agent,
                               const std::vector<merge::ConflictItem>& conflicts,
                               const std::optional<core::Blake3Hash>& pre_merge_head,
                               const core::Blake3Hash& remote_head) {
    std::error_code ec;
    const auto zwirl_dir = agent.project_root() / ".zwirl";
    {
        nlohmann::json ms = {
            {"in_progress", true},
            {"pre_merge_head", pre_merge_head ? pre_merge_head->prefixed() : ""},
            {"remote_head", remote_head.prefixed()},
        };
        std::ofstream mfile(zwirl_dir / "merge_state.json", std::ios::trunc);
        if (mfile.is_open()) {
            mfile << ms.dump(2) << "\n";
        }
    }
    for (const auto& c : conflicts) {
        (void)agent.db().upsert_conflict(store::MetaDb::ConflictRecord{
            c.id, "content", c.file_id, c.base, c.ours, c.theirs, "open"});
        const auto dest = agent.project_root() / c.path;
        if (dest.has_parent_path()) {
            std::filesystem::create_directories(dest.parent_path(), ec);
        }
        std::string ours_txt, theirs_txt;
        bool ours_bin = false, theirs_bin = false;
        if (c.ours) {
            auto ob = agent.objects().get_bytes(*c.ours);
            if (ob) {
                ours_bin = merge::is_binary_bytes(ob.value());
                ours_txt.assign(reinterpret_cast<const char*>(ob.value().data()), ob.value().size());
            }
        }
        if (c.theirs) {
            auto tb = agent.objects().get_bytes(*c.theirs);
            if (tb) {
                theirs_bin = merge::is_binary_bytes(tb.value());
                theirs_txt.assign(reinterpret_cast<const char*>(tb.value().data()), tb.value().size());
            }
        }
        if (!ours_bin && !theirs_bin) {
            std::ofstream out(dest, std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                out << "<<<<<<< ours\n" << ours_txt;
                if (!ours_txt.empty() && ours_txt.back() != '\n') out << "\n";
                out << "=======\n" << theirs_txt;
                if (!theirs_txt.empty() && theirs_txt.back() != '\n') out << "\n";
                out << ">>>>>>> theirs\n";
            }
        } else {
            if (!ours_txt.empty()) {
                std::ofstream o1(dest.string() + ".ours", std::ios::binary | std::ios::trunc);
                o1.write(ours_txt.data(), static_cast<std::streamsize>(ours_txt.size()));
            }
            if (!theirs_txt.empty()) {
                std::ofstream o2(dest.string() + ".theirs", std::ios::binary | std::ios::trunc);
                o2.write(theirs_txt.data(), static_cast<std::streamsize>(theirs_txt.size()));
            }
        }
    }
}

}  // namespace

core::Result<SyncResult> SyncEngine::sync_workspace(
    agent::WorkspaceAgent& agent, SyncHub& hub) {
    SyncResult out;

    // 1. Checkpoint local work
    auto cp_res = agent.create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto ws_res = agent.db().get_workspace(agent.config().active_workspace_id);
    if (!ws_res || !ws_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace not found");
    }
    auto ws = *ws_res.value();
    if (!ws.local_head.has_value()) {
        return out;
    }

    // 2. Secret scan on tracked files before upload
    auto files_res = agent.db().list_files(ws.id);
    if (!files_res) return files_res.error();
    for (const auto& f : files_res.value()) {
        auto bytes = agent.objects().get_bytes(f.hash);
        if (!bytes || merge::is_binary_bytes(bytes.value())) continue;
        const std::string_view sv(reinterpret_cast<const char*>(bytes.value().data()),
                                  bytes.value().size());
        auto findings = capture::SecretScanner::scan(sv);
        for (auto& sf : findings) {
            out.secret_warnings.push_back(std::move(sf));
        }
    }

    // 3. Say Hello and upload missing objects, snapshot, and events
    auto local_snap_res = agent.db().get_snapshot(*ws.local_head);
    if (!local_snap_res || !local_snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Local head snapshot missing");
    }

    auto cursor_res = agent.db().get_cursor(agent.config().project_id);
    const std::uint64_t uploaded_seq =
        (cursor_res && cursor_res.value().has_value()) ? cursor_res.value()->uploaded_seq : 0;

    auto up_res = upload_snapshot_and_objects(agent, hub, *local_snap_res.value());
    if (!up_res) return up_res.error();

    auto events_res = agent.db().list_events(ws.id, uploaded_seq);
    if (!events_res) return events_res.error();
    if (!events_res.value().empty()) {
        std::vector<core::Blake3Hash> event_objs;
        for (const auto& ev : events_res.value()) {
            for (const auto& oh : ev.objects) {
                event_objs.push_back(oh);
            }
        }
        if (!event_objs.empty()) {
            auto missing_ev = hub.want_objects(event_objs);
            if (!missing_ev) return missing_ev.error();
            for (const auto& mh : missing_ev.value()) {
                auto bytes = agent.objects().get_bytes(mh);
                if (!bytes) return bytes.error();
                auto put = hub.put_object(mh, bytes.value());
                if (!put) return put.error();
            }
        }
        auto push_res = hub.push_events(events_res.value());
        if (!push_res) return push_res.error();
        const std::uint64_t max_local_seq = events_res.value().back().seq;
        auto cur_rec = cursor_res && cursor_res.value().has_value()
                           ? *cursor_res.value()
                           : store::MetaDb::CursorRecord{agent.config().project_id, 0, 0};
        cur_rec.uploaded_seq = max_local_seq;
        (void)agent.db().upsert_cursor(cur_rec);
    }

    // Update device backup head
    auto dh_res = hub.update_device_head(ws.id, agent.config().device_id, *ws.local_head);
    if (!dh_res) return dh_res.error();

    // 4. Compare-and-swap workspace_head
    std::optional<core::Blake3Hash> expected_head = ws.synced_head;
    for (int attempt = 0; attempt < 4; ++attempt) {
        auto cas_res = hub.move_workspace_head(ws.id, expected_head, *ws.local_head);
        if (!cas_res) return cas_res.error();

        if (cas_res.value().moved) {
            ws.synced_head = *ws.local_head;
            auto ws_up = agent.db().upsert_workspace(ws);
            if (!ws_up) return ws_up.error();
            out.synced = true;
            out.new_head = ws.synced_head;
            return out;
        }

        // Workspace head moved remotely -> download remote head and 3-way merge
        const auto remote_head = cas_res.value().current_head;
        if (!remote_head.has_value()) {
            // New or empty hub: initialize workspace head on first push.
            expected_head = std::nullopt;
            continue;
        }

        auto remote_snap_res = download_snapshot_and_objects(agent, hub, *remote_head);
        if (!remote_snap_res) return remote_snap_res.error();

        auto load_tree = [&](const core::Blake3Hash& tree_hash)
            -> core::Result<core::TreeObject> {
            auto tb = agent.objects().get_bytes(tree_hash);
            if (!tb) return tb.error();
            return core::TreeObject::deserialize(tb.value());
        };

        core::TreeObject base_tree;
        if (ws.synced_head.has_value()) {
            auto bs = agent.db().get_snapshot(*ws.synced_head);
            if (bs && bs.value().has_value()) {
                auto bt = load_tree(bs.value()->tree);
                if (!bt) return bt.error();
                base_tree = std::move(bt.value());
            }
        }
        auto ours_tree_res = load_tree(local_snap_res.value()->tree);
        if (!ours_tree_res) return ours_tree_res.error();
        auto theirs_tree_res = load_tree(remote_snap_res.value().tree);
        if (!theirs_tree_res) return theirs_tree_res.error();

        auto merge_res = merge::three_way_tree_merge(
            base_tree, ours_tree_res.value(), theirs_tree_res.value(), agent.objects());
        if (!merge_res) return merge_res.error();

        if (merge_res.value().has_conflicts()) {
            persist_conflicts_to_disk(agent, merge_res.value().conflicts, ws.local_head,
                                      *remote_head);
            out.synced = false;
            out.had_conflicts = true;
            out.conflicts = std::move(merge_res.value().conflicts);
            return out;
        }

        // Clean merge: store merged tree + merge snapshot, update disk via restore-like flow
        const std::string merged_tree_json = merge_res.value().merged_tree.serialize();
        auto merged_tree_hash = agent.objects().put_bytes(
            std::as_bytes(std::span{merged_tree_json.data(), merged_tree_json.size()}));
        if (!merged_tree_hash) return merged_tree_hash.error();

        core::ChangeRecord ch;
        ch.id = core::UuidV7::generate();
        ch.workspace_id = ws.id;
        ch.state = core::ChangeState::Saved;
        ch.message = "Sync merge";
        (void)agent.db().upsert_change(ch);

        std::vector<core::Blake3Hash> parents{*ws.local_head, *remote_head};
        std::vector<std::string> authors{agent.config().owner};
        const std::string snap_body = core::serialize_snapshot_body(
            merged_tree_hash.value(), parents, ch.id, authors, core::SnapshotKind::Merge);
        auto merge_snap_id = agent.objects().put_bytes(
            std::as_bytes(std::span{snap_body.data(), snap_body.size()}));
        if (!merge_snap_id) return merge_snap_id.error();

        core::SnapshotRecord merge_snap{
            merge_snap_id.value(),
            merged_tree_hash.value(),
            std::move(parents),
            ch.id,
            std::move(authors),
            core::SnapshotKind::Merge,
            std::nullopt,
        };
        auto ins_snap = agent.db().insert_snapshot(merge_snap);
        if (!ins_snap) return ins_snap.error();

        auto rest_res = agent.restore(merge_snap.id);
        if (!rest_res) return rest_res.error();

        // Update synced_head to remote_head and local_head to restored merge, then upload & retry CAS
        ws.local_head = rest_res.value().id;
        ws.synced_head = remote_head;
        (void)agent.db().upsert_workspace(ws);

        auto up2 = upload_snapshot_and_objects(agent, hub, rest_res.value());
        if (!up2) return up2.error();
        local_snap_res = core::Result<std::optional<core::SnapshotRecord>>{
            std::optional<core::SnapshotRecord>{rest_res.value()}};
    }

    return core::make_error(core::ErrorCode::InternalError, "Sync CAS contention exceeded retries");
}

core::Result<core::SnapshotRecord> SyncEngine::fetch(
    agent::WorkspaceAgent& agent, SyncHub& hub, const core::UuidV7& remote_workspace_id) {
    auto head_res = hub.get_workspace_head(remote_workspace_id);
    if (!head_res) return head_res.error();
    if (!head_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Remote workspace has no head on hub");
    }
    // Downloads snapshot, tree, and objects without touching any working file
    return download_snapshot_and_objects(agent, hub, *head_res.value());
}

core::Result<ReviewReport> SyncEngine::review(
    agent::WorkspaceAgent& agent, const core::Blake3Hash& remote_snapshot_id) {
    auto diff_res = agent.diff(std::nullopt, remote_snapshot_id);
    if (!diff_res) return diff_res.error();

    ReviewReport report;
    report.target_snapshot = remote_snapshot_id;
    report.diffs = std::move(diff_res.value());

    // Lexical interference check: compare identifiers removed in local vs added in remote
    auto ws_res = agent.db().get_workspace(agent.config().active_workspace_id);
    auto remote_snap_res = agent.db().get_snapshot(remote_snapshot_id);
    if (ws_res && ws_res.value().has_value() && ws_res.value()->local_head.has_value() &&
        remote_snap_res && remote_snap_res.value().has_value()) {
        auto ls = agent.db().get_snapshot(*ws_res.value()->local_head);
        if (ls && ls.value().has_value()) {
            auto lt_b = agent.objects().get_bytes(ls.value()->tree);
            auto rt_b = agent.objects().get_bytes(remote_snap_res.value()->tree);
            if (lt_b && rt_b) {
                auto lt = core::TreeObject::deserialize(lt_b.value());
                auto rt = core::TreeObject::deserialize(rt_b.value());
                if (lt && rt) {
                    std::unordered_map<std::string, core::Blake3Hash> local_map;
                    for (const auto& e : lt.value().entries) local_map.emplace(e.path, e.hash);

                    std::set<std::string> removed_ids;
                    std::string removed_path;
                    std::set<std::string> added_ids;
                    std::string added_path;

                    for (const auto& re : rt.value().entries) {
                        auto it = local_map.find(re.path);
                        if (it != local_map.end() && it->second != re.hash) {
                            auto lb = agent.objects().get_bytes(it->second);
                            auto rb = agent.objects().get_bytes(re.hash);
                            if (!lb || !rb || merge::is_binary_bytes(lb.value()) ||
                                merge::is_binary_bytes(rb.value())) {
                                continue;
                            }
                            const auto l_ids = extract_identifiers(std::string_view(
                                reinterpret_cast<const char*>(lb.value().data()),
                                lb.value().size()));
                            const auto r_ids = extract_identifiers(std::string_view(
                                reinterpret_cast<const char*>(rb.value().data()),
                                rb.value().size()));

                            for (const auto& id : l_ids) {
                                if (!r_ids.contains(id)) {
                                    removed_ids.insert(id);
                                    removed_path = re.path;
                                }
                            }
                            for (const auto& id : r_ids) {
                                if (!l_ids.contains(id)) {
                                    added_ids.insert(id);
                                    added_path = re.path;
                                }
                            }
                        }
                    }

                    for (const auto& sym : removed_ids) {
                        if (added_ids.contains(sym)) {
                            report.interference_warnings.push_back(
                                InterferenceWarning{sym, removed_path, added_path});
                        }
                    }
                }
            }
        }
    }

    return report;
}

core::Result<SyncResult> SyncEngine::pull(
    agent::WorkspaceAgent& agent,
    SyncHub& hub,
    const core::Blake3Hash& remote_snapshot_id,
    const core::Blake3Hash& common_base_id,
    std::vector<std::string> selected_paths) {
    auto cp_res = agent.create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto remote_snap_res = download_snapshot_and_objects(agent, hub, remote_snapshot_id);
    if (!remote_snap_res) return remote_snap_res.error();

    auto load_tree = [&](const core::Blake3Hash& tree_hash) -> core::Result<core::TreeObject> {
        auto tb = agent.objects().get_bytes(tree_hash);
        if (!tb) return tb.error();
        return core::TreeObject::deserialize(tb.value());
    };

    core::TreeObject base_tree_val;
    if (common_base_id != core::Blake3Hash{}) {
        auto base_snap_res = agent.db().get_snapshot(common_base_id);
        if (!base_snap_res || !base_snap_res.value().has_value()) {
            auto dl = download_snapshot_and_objects(agent, hub, common_base_id);
            if (!dl) return dl.error();
            auto bt = load_tree(dl.value().tree);
            if (!bt) return bt.error();
            base_tree_val = std::move(bt.value());
        } else {
            auto bt = load_tree(base_snap_res.value()->tree);
            if (!bt) return bt.error();
            base_tree_val = std::move(bt.value());
        }
    }

    auto ours_t = load_tree(cp_res.value().tree);
    auto theirs_t = load_tree(remote_snap_res.value().tree);
    if (!ours_t || !theirs_t) {
        return core::make_error(core::ErrorCode::NotFound, "Failed to load trees for pull");
    }

    // Filter theirs_tree if selective pull is requested
    core::TreeObject filtered_theirs = theirs_t.value();
    if (!selected_paths.empty()) {
        std::set<std::string> sel(selected_paths.begin(), selected_paths.end());
        core::TreeObject selective;
        // Keep base/ours for non-selected paths, take theirs for selected paths
        std::unordered_map<std::string, core::TreeEntry> t_by_path;
        for (const auto& e : theirs_t.value().entries) t_by_path.emplace(e.path, e);
        for (const auto& e : ours_t.value().entries) {
            if (!sel.contains(e.path)) {
                selective.entries.push_back(e);
            }
        }
        for (const auto& p : sel) {
            if (auto it = t_by_path.find(p); it != t_by_path.end()) {
                selective.entries.push_back(it->second);
            }
        }
        filtered_theirs = std::move(selective);
    }

    auto merge_res = merge::three_way_tree_merge(
        base_tree_val, ours_t.value(), filtered_theirs, agent.objects());
    if (!merge_res) return merge_res.error();

    SyncResult out;
    if (merge_res.value().has_conflicts()) {
        persist_conflicts_to_disk(agent, merge_res.value().conflicts, cp_res.value().id,
                                  remote_snapshot_id);
        out.had_conflicts = true;
        out.conflicts = std::move(merge_res.value().conflicts);
        return out;
    }

    const std::string merged_tree_json = merge_res.value().merged_tree.serialize();
    auto merged_tree_hash = agent.objects().put_bytes(
        std::as_bytes(std::span{merged_tree_json.data(), merged_tree_json.size()}));
    if (!merged_tree_hash) return merged_tree_hash.error();

    core::ChangeRecord ch;
    ch.id = core::UuidV7::generate();
    ch.workspace_id = agent.config().active_workspace_id;
    ch.state = core::ChangeState::Saved;
    ch.message = "Pull " + remote_snapshot_id.prefixed();
    (void)agent.db().upsert_change(ch);

    std::vector<core::Blake3Hash> parents{cp_res.value().id, remote_snapshot_id};
    std::vector<std::string> authors{agent.config().owner};
    const std::string snap_body = core::serialize_snapshot_body(
        merged_tree_hash.value(), parents, ch.id, authors, core::SnapshotKind::Merge);
    auto snap_id = agent.objects().put_bytes(
        std::as_bytes(std::span{snap_body.data(), snap_body.size()}));
    if (!snap_id) return snap_id.error();

    core::SnapshotRecord pull_snap{
        snap_id.value(),
        merged_tree_hash.value(),
        std::move(parents),
        ch.id,
        std::move(authors),
        core::SnapshotKind::Merge,
        std::nullopt,
    };
    auto ins = agent.db().insert_snapshot(pull_snap);
    if (!ins) return ins.error();

    auto rest_res = agent.restore(pull_snap.id);
    if (!rest_res) return rest_res.error();

    out.synced = true;
    out.new_head = rest_res.value().id;
    return out;
}

core::Result<LandResult> SyncEngine::land(agent::WorkspaceAgent& agent,
                                          SyncHub& hub,
                                          const LandingPolicy& policy,
                                          std::size_t approvals_count,
                                          bool device_trusted) {
    LandResult out;

    if (policy.freeze) {
        out.blocked_reason = "project is frozen";
        return out;
    }
    if (policy.require_trusted_device && !device_trusted) {
        out.blocked_reason = "device is not trusted";
        return out;
    }
    if (approvals_count < policy.required_approvals) {
        out.blocked_reason = "insufficient review approvals";
        return out;
    }

    auto cp_res = agent.create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto ws_res = agent.db().get_workspace(agent.config().active_workspace_id);
    if (!ws_res || !ws_res.value().has_value() || !ws_res.value()->local_head.has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace or head not found");
    }
    const auto ws = *ws_res.value();
    auto ws_snap_res = agent.db().get_snapshot(*ws.local_head);
    if (!ws_snap_res || !ws_snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Workspace head snapshot missing");
    }
    const auto ws_snap = *ws_snap_res.value();

    auto load_tree = [&](const core::Blake3Hash& tree_hash) -> core::Result<core::TreeObject> {
        auto tb = agent.objects().get_bytes(tree_hash);
        if (!tb) return tb.error();
        return core::TreeObject::deserialize(tb.value());
    };

    for (int attempt = 0; attempt < 4; ++attempt) {
        auto shared_head_res = hub.get_shared_head(agent.config().project_id);
        if (!shared_head_res) return shared_head_res.error();
        const auto expected_shared = shared_head_res.value();

        core::SnapshotRecord candidate_snap = ws_snap;
        if (expected_shared.has_value()) {
            auto sh_snap_res = download_snapshot_and_objects(agent, hub, *expected_shared);
            if (!sh_snap_res) return sh_snap_res.error();

            // Check interference between workspace and shared_head
            auto rev_res = review(agent, *expected_shared);
            if (rev_res && !rev_res.value().interference_warnings.empty()) {
                out.interference_warnings = rev_res.value().interference_warnings;
                if (!policy.confirm_interference) {
                    out.blocked_reason = "interference check warnings require confirmation";
                    return out;
                }
            }

            core::TreeObject base_tree;
            const auto base_id = ws.base ? ws.base : ws.synced_head;
            if (base_id.has_value()) {
                auto bs = agent.db().get_snapshot(*base_id);
                if (bs && bs.value().has_value()) {
                    auto bt = load_tree(bs.value()->tree);
                    if (bt) base_tree = std::move(bt.value());
                }
            }

            auto ours_t = load_tree(ws_snap.tree);
            auto theirs_t = load_tree(sh_snap_res.value().tree);
            if (!ours_t || !theirs_t) {
                return core::make_error(core::ErrorCode::NotFound, "Failed to load landing trees");
            }

            auto merge_res = merge::three_way_tree_merge(
                base_tree, ours_t.value(), theirs_t.value(), agent.objects(),
                policy.structural_merge);
            if (!merge_res) return merge_res.error();

            if (merge_res.value().has_conflicts()) {
                out.conflicts = std::move(merge_res.value().conflicts);
                out.blocked_reason = "merge conflict with shared head";
                return out;
            }

            const std::string merged_tree_json = merge_res.value().merged_tree.serialize();
            auto merged_tree_hash = agent.objects().put_bytes(
                std::as_bytes(std::span{merged_tree_json.data(), merged_tree_json.size()}));
            if (!merged_tree_hash) return merged_tree_hash.error();

            core::ChangeRecord ch;
            ch.id = core::UuidV7::generate();
            ch.workspace_id = ws.id;
            ch.state = core::ChangeState::Landed;
            ch.message = "Land onto shared line";
            (void)agent.db().upsert_change(ch);

            std::vector<core::Blake3Hash> parents{ws_snap.id, *expected_shared};
            std::vector<std::string> authors{agent.config().owner};
            const std::string snap_body = core::serialize_snapshot_body(
                merged_tree_hash.value(), parents, ch.id, authors, core::SnapshotKind::Landing);
            auto snap_id = agent.objects().put_bytes(
                std::as_bytes(std::span{snap_body.data(), snap_body.size()}));
            if (!snap_id) return snap_id.error();

            candidate_snap = core::SnapshotRecord{
                snap_id.value(),
                merged_tree_hash.value(),
                std::move(parents),
                ch.id,
                std::move(authors),
                core::SnapshotKind::Landing,
                std::nullopt,
            };
            (void)agent.db().insert_snapshot(candidate_snap);
        }

        // Run build/test/lint check gate on candidate_snap in an isolated temp sandbox
        if (!policy.check_command.empty()) {
            const auto sandbox_dir = std::filesystem::temp_directory_path() /
                                     ("zwirl_gate_" + core::UuidV7::generate().to_string());
            std::error_code ec;
            std::filesystem::create_directories(sandbox_dir, ec);
            auto cand_tree_res = load_tree(candidate_snap.tree);
            if (!cand_tree_res) {
                std::filesystem::remove_all(sandbox_dir, ec);
                return cand_tree_res.error();
            }
            for (const auto& e : cand_tree_res.value().entries) {
                auto fb = agent.objects().get_bytes(e.hash);
                if (!fb) continue;
                const auto dst = sandbox_dir / std::filesystem::path(e.path);
                if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
                std::ofstream f_out(dst, std::ios::binary | std::ios::trunc);
                if (!fb.value().empty()) {
                    f_out.write(reinterpret_cast<const char*>(fb.value().data()),
                                static_cast<std::streamsize>(fb.value().size()));
                }
            }
            const std::string cmd =
                "cd \"" + sandbox_dir.string() + "\" && " + policy.check_command;
            const int rc = std::system(cmd.c_str());
            std::filesystem::remove_all(sandbox_dir, ec);
            if (rc != 0) {
                out.check_exit_code = rc;
                out.blocked_reason = "build/test gate failed";
                return out;
            }
        }

        auto up_res = upload_snapshot_and_objects(agent, hub, candidate_snap);
        if (!up_res) return up_res.error();

        auto cas_res =
            hub.move_shared_head(agent.config().project_id, expected_shared, candidate_snap.id);
        if (!cas_res) return cas_res.error();
        if (cas_res.value().moved) {
            out.landed = true;
            out.new_shared_head = candidate_snap.id;
            return out;
        }
        // shared_head moved while checks ran -> loop and rerun checks on new shared_head
    }

    out.blocked_reason = "shared head contention exceeded retries";
    return out;
}

}  // namespace zwirl::sync
