#include "zwirl/sync/hub.hpp"

#include "zwirl/store/object_store.hpp"

#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace zwirl::sync {

struct LocalHub::Impl {
    std::filesystem::path hub_dir;
    store::ObjectStore objects;

    std::mutex mu;
    std::unordered_map<std::string, core::Blake3Hash> workspace_heads;
    std::unordered_map<std::string, core::Blake3Hash> shared_heads;
    std::unordered_map<std::string, core::Blake3Hash> device_heads;  // key: ws_id + ":" + dev_id
    std::unordered_map<std::string, core::SnapshotRecord> snapshots;
    std::unordered_map<std::string, std::vector<HubEvent>> project_events;
    std::unordered_map<std::string, std::uint64_t> project_seq;
    std::set<std::string> seen_event_ids;

    explicit Impl(std::filesystem::path dir)
        : hub_dir(std::move(dir)), objects(hub_dir) {}
};

LocalHub::LocalHub(std::filesystem::path hub_dir)
    : impl_(std::make_unique<Impl>(std::move(hub_dir))) {}

LocalHub::~LocalHub() = default;

core::Result<void> LocalHub::init() {
    return impl_->objects.init();
}

core::Result<WelcomeMessage> LocalHub::hello(const HelloMessage& msg) {
    std::lock_guard lock(impl_->mu);
    WelcomeMessage w;
    const std::string wid = msg.workspace_id.to_string();
    const std::string dev_key = wid + ":" + msg.device_id;
    const std::string pid = msg.project_id.to_string();

    if (auto it = impl_->workspace_heads.find(wid); it != impl_->workspace_heads.end()) {
        w.workspace_head = it->second;
    }
    if (auto it = impl_->device_heads.find(dev_key); it != impl_->device_heads.end()) {
        w.device_head = it->second;
    }
    if (auto it = impl_->project_seq.find(pid); it != impl_->project_seq.end()) {
        w.server_seq = it->second;
    }
    return w;
}

core::Result<std::vector<core::Blake3Hash>> LocalHub::want_objects(
    std::span<const core::Blake3Hash> have_candidates) {
    std::lock_guard lock(impl_->mu);
    std::vector<core::Blake3Hash> missing;
    for (const auto& h : have_candidates) {
        if (!impl_->objects.exists(h)) {
            missing.push_back(h);
        }
    }
    return missing;
}

core::Result<void> LocalHub::put_object(
    const core::Blake3Hash& expected_hash, std::span<const std::byte> raw_bytes) {
    const auto actual = core::Blake3Hash::from_bytes(raw_bytes);
    if (actual != expected_hash) {
        return core::make_error(core::ErrorCode::HashMismatch,
                                "Hub rejected object: hash mismatch");
    }
    std::lock_guard lock(impl_->mu);
    auto res = impl_->objects.put_bytes(raw_bytes);
    if (!res) return res.error();
    return core::ok();
}

core::Result<std::vector<std::byte>> LocalHub::get_object(const core::Blake3Hash& hash) {
    std::lock_guard lock(impl_->mu);
    return impl_->objects.get_bytes(hash);
}

core::Result<void> LocalHub::put_snapshot(const core::SnapshotRecord& snap) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->objects.exists(snap.tree)) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Hub rejected snapshot: tree object missing");
    }
    impl_->snapshots.insert_or_assign(snap.id.prefixed(), snap);
    return core::ok();
}

core::Result<std::optional<core::SnapshotRecord>> LocalHub::get_snapshot(
    const core::Blake3Hash& id) {
    std::lock_guard lock(impl_->mu);
    auto it = impl_->snapshots.find(id.prefixed());
    if (it == impl_->snapshots.end()) {
        return std::optional<core::SnapshotRecord>{std::nullopt};
    }
    return std::optional<core::SnapshotRecord>{it->second};
}

core::Result<std::uint64_t> LocalHub::push_events(std::span<const core::JournalEvent> events) {
    std::lock_guard lock(impl_->mu);
    std::uint64_t latest_seq = 0;

    for (const auto& ev : events) {
        // Verify all referenced objects exist on the hub before accepting event
        for (const auto& obj : ev.objects) {
            if (!impl_->objects.exists(obj)) {
                return core::make_error(core::ErrorCode::NotFound,
                                        "Hub rejected event: missing object " + obj.prefixed());
            }
        }
        const std::string eid = ev.event_id.to_string();
        const std::string pid = ev.project_id.to_string();
        if (impl_->seen_event_ids.contains(eid)) {
            latest_seq = impl_->project_seq[pid];
            continue;  // At-least-once deduplication
        }
        impl_->seen_event_ids.insert(eid);
        const std::uint64_t seq = ++impl_->project_seq[pid];
        impl_->project_events[pid].push_back(HubEvent{seq, ev});
        latest_seq = seq;
    }

    return latest_seq;
}

core::Result<void> LocalHub::update_device_head(
    const core::UuidV7& workspace_id,
    std::string_view device_id,
    const core::Blake3Hash& head) {
    std::lock_guard lock(impl_->mu);
    const std::string key = workspace_id.to_string() + ":" + std::string(device_id);
    impl_->device_heads.insert_or_assign(key, head);
    return core::ok();
}

core::Result<MoveHeadResult> LocalHub::move_workspace_head(
    const core::UuidV7& workspace_id,
    const std::optional<core::Blake3Hash>& expected_head,
    const core::Blake3Hash& new_head) {
    std::lock_guard lock(impl_->mu);
    const std::string wid = workspace_id.to_string();
    auto it = impl_->workspace_heads.find(wid);
    std::optional<core::Blake3Hash> current =
        (it == impl_->workspace_heads.end())
            ? std::nullopt
            : std::optional<core::Blake3Hash>{it->second};

    if (current != expected_head) {
        return MoveHeadResult{false, current};
    }

    impl_->workspace_heads.insert_or_assign(wid, new_head);
    return MoveHeadResult{true, new_head};
}

core::Result<std::optional<core::Blake3Hash>> LocalHub::get_workspace_head(
    const core::UuidV7& workspace_id) {
    std::lock_guard lock(impl_->mu);
    auto it = impl_->workspace_heads.find(workspace_id.to_string());
    if (it == impl_->workspace_heads.end()) {
        return std::optional<core::Blake3Hash>{std::nullopt};
    }
    return std::optional<core::Blake3Hash>{it->second};
}

core::Result<std::vector<HubEvent>> LocalHub::replay_events(
    const core::UuidV7& project_id, std::uint64_t after_server_seq) {
    std::lock_guard lock(impl_->mu);
    std::vector<HubEvent> out;
    auto it = impl_->project_events.find(project_id.to_string());
    if (it == impl_->project_events.end()) {
        return out;
    }
    for (const auto& he : it->second) {
        if (he.server_seq > after_server_seq) {
            out.push_back(he);
        }
    }
    return out;
}

core::Result<std::optional<core::Blake3Hash>> LocalHub::get_shared_head(
    const core::UuidV7& project_id) {
    std::lock_guard lock(impl_->mu);
    auto it = impl_->shared_heads.find(project_id.to_string());
    if (it == impl_->shared_heads.end()) {
        return std::optional<core::Blake3Hash>{std::nullopt};
    }
    return std::optional<core::Blake3Hash>{it->second};
}

core::Result<MoveHeadResult> LocalHub::move_shared_head(
    const core::UuidV7& project_id,
    const std::optional<core::Blake3Hash>& expected_head,
    const core::Blake3Hash& new_head) {
    std::lock_guard lock(impl_->mu);
    const std::string pid = project_id.to_string();
    auto it = impl_->shared_heads.find(pid);
    std::optional<core::Blake3Hash> current =
        (it == impl_->shared_heads.end())
            ? std::nullopt
            : std::optional<core::Blake3Hash>{it->second};
    if (current != expected_head) {
        return MoveHeadResult{false, current};
    }
    impl_->shared_heads.insert_or_assign(pid, new_head);
    return MoveHeadResult{true, new_head};
}

}  // namespace zwirl::sync
