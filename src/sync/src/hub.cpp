#include "zwirl/sync/hub.hpp"

#include "zwirl/store/object_store.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace zwirl::sync {

namespace {

constexpr const char* kHubSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS hub_heads (
    kind TEXT NOT NULL,
    scope_id TEXT NOT NULL,
    head TEXT NOT NULL,
    PRIMARY KEY (kind, scope_id)
);

CREATE TABLE IF NOT EXISTS hub_snapshots (
    id TEXT PRIMARY KEY,
    tree TEXT NOT NULL,
    parents TEXT NOT NULL,
    change_id TEXT NOT NULL,
    authors TEXT NOT NULL,
    kind TEXT NOT NULL,
    state_meta TEXT
);

CREATE TABLE IF NOT EXISTS hub_events (
    server_seq INTEGER PRIMARY KEY AUTOINCREMENT,
    event_id TEXT NOT NULL UNIQUE,
    project_id TEXT NOT NULL,
    workspace_id TEXT NOT NULL,
    device_id TEXT NOT NULL,
    seq INTEGER NOT NULL,
    type TEXT NOT NULL,
    objects TEXT NOT NULL,
    payload TEXT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_hub_events_proj_seq ON hub_events(project_id, server_seq);
)SQL";

core::Result<void> exec_hub_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : sqlite3_errmsg(db);
        if (err) sqlite3_free(err);
        return core::make_error(core::ErrorCode::DatabaseError, std::move(msg));
    }
    return core::ok();
}

struct HubStmt {
    sqlite3_stmt* s{nullptr};
    ~HubStmt() {
        if (s) sqlite3_finalize(s);
    }
};

void bind_t(sqlite3_stmt* s, int idx, std::string_view v) {
    sqlite3_bind_text(s, idx, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
}

std::string col_t(sqlite3_stmt* s, int idx) {
    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s, idx));
    if (!p) return {};
    return std::string(p, static_cast<std::size_t>(sqlite3_column_bytes(s, idx)));
}

}  // namespace

struct LocalHub::Impl {
    std::filesystem::path hub_dir;
    store::ObjectStore objects;
    sqlite3* db{nullptr};

    // Redis-style in-memory hot cache backed by SQLite Kafka-style durable log
    std::mutex mu;
    std::unordered_map<std::string, core::Blake3Hash> workspace_heads;
    std::unordered_map<std::string, core::Blake3Hash> shared_heads;
    std::unordered_map<std::string, core::Blake3Hash> device_heads;
    std::unordered_map<std::string, core::SnapshotRecord> snapshots;
    std::unordered_map<std::string, std::uint64_t> project_seq;
    std::set<std::string> seen_event_ids;

    explicit Impl(std::filesystem::path dir)
        : hub_dir(std::move(dir)), objects(hub_dir) {}

    ~Impl() {
        if (db != nullptr) {
            sqlite3_close_v2(db);
            db = nullptr;
        }
    }
};

LocalHub::LocalHub(std::filesystem::path hub_dir)
    : impl_(std::make_unique<Impl>(std::move(hub_dir))) {}

LocalHub::~LocalHub() = default;

core::Result<void> LocalHub::init() {
    auto obj_res = impl_->objects.init();
    if (!obj_res) return obj_res;

    std::lock_guard lock(impl_->mu);
    if (impl_->db != nullptr) return core::ok();

    const std::filesystem::path db_path = impl_->hub_dir / "hub.db";
    if (sqlite3_open_v2(db_path.string().c_str(), &impl_->db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string err = impl_->db ? sqlite3_errmsg(impl_->db) : "hub.db open failed";
        return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
    }

    auto res = exec_hub_sql(impl_->db,
                            "PRAGMA journal_mode = WAL;"
                            "PRAGMA synchronous = FULL;"
                            "PRAGMA busy_timeout = 5000;");
    if (!res) return res;
    res = exec_hub_sql(impl_->db, kHubSchemaSql);
    if (!res) return res;

    // Warm Redis-style hot cache from durable SQLite tables
    {
        HubStmt st;
        if (sqlite3_prepare_v2(impl_->db, "SELECT kind, scope_id, head FROM hub_heads;", -1,
                               &st.s, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st.s) == SQLITE_ROW) {
                const std::string kind = col_t(st.s, 0);
                const std::string scope = col_t(st.s, 1);
                auto h = core::Blake3Hash::parse(col_t(st.s, 2));
                if (!h) continue;
                if (kind == "workspace") impl_->workspace_heads[scope] = h.value();
                else if (kind == "shared") impl_->shared_heads[scope] = h.value();
                else if (kind == "device") impl_->device_heads[scope] = h.value();
            }
        }
    }
    {
        HubStmt st;
        if (sqlite3_prepare_v2(impl_->db,
                               "SELECT event_id, project_id, MAX(server_seq) OVER (PARTITION BY project_id) "
                               "FROM hub_events;",
                               -1, &st.s, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st.s) == SQLITE_ROW) {
                impl_->seen_event_ids.insert(col_t(st.s, 0));
                const std::string pid = col_t(st.s, 1);
                const auto seq = static_cast<std::uint64_t>(sqlite3_column_int64(st.s, 2));
                if (seq > impl_->project_seq[pid]) impl_->project_seq[pid] = seq;
            }
        }
    }

    return core::ok();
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

    if (impl_->db != nullptr) {
        HubStmt st;
        if (sqlite3_prepare_v2(
                impl_->db,
                "INSERT OR IGNORE INTO hub_snapshots "
                "(id, tree, parents, change_id, authors, kind, state_meta) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);",
                -1, &st.s, nullptr) == SQLITE_OK) {
            const std::string id_s = snap.id.prefixed();
            const std::string tr_s = snap.tree.prefixed();
            nlohmann::json pa = nlohmann::json::array();
            for (const auto& p : snap.parents) pa.push_back(p.prefixed());
            const std::string pa_s = pa.dump();
            const std::string cid_s = snap.change_id.to_string();
            const std::string au_s = nlohmann::json(snap.authors).dump();
            bind_t(st.s, 1, id_s);
            bind_t(st.s, 2, tr_s);
            bind_t(st.s, 3, pa_s);
            bind_t(st.s, 4, cid_s);
            bind_t(st.s, 5, au_s);
            bind_t(st.s, 6, core::to_string(snap.kind));
            if (snap.state_meta.has_value()) {
                const std::string sm = snap.state_meta->prefixed();
                bind_t(st.s, 7, sm);
            } else {
                sqlite3_bind_null(st.s, 7);
            }
            (void)sqlite3_step(st.s);
        }
    }

    impl_->snapshots.insert_or_assign(snap.id.prefixed(), snap);
    return core::ok();
}

core::Result<std::optional<core::SnapshotRecord>> LocalHub::get_snapshot(
    const core::Blake3Hash& id) {
    std::lock_guard lock(impl_->mu);
    if (auto it = impl_->snapshots.find(id.prefixed()); it != impl_->snapshots.end()) {
        return std::optional<core::SnapshotRecord>{it->second};
    }
    if (impl_->db != nullptr) {
        HubStmt st;
        if (sqlite3_prepare_v2(
                impl_->db,
                "SELECT tree, parents, change_id, authors, kind, state_meta "
                "FROM hub_snapshots WHERE id = ?1;",
                -1, &st.s, nullptr) == SQLITE_OK) {
            const std::string id_s = id.prefixed();
            bind_t(st.s, 1, id_s);
            if (sqlite3_step(st.s) == SQLITE_ROW) {
                auto tr = core::Blake3Hash::parse(col_t(st.s, 0));
                auto cid = core::UuidV7::parse(col_t(st.s, 2));
                if (tr && cid) {
                    core::SnapshotRecord snap;
                    snap.id = id;
                    snap.tree = tr.value();
                    snap.change_id = cid.value();
                    snap.kind = core::parse_snapshot_kind(col_t(st.s, 4));
                    if (sqlite3_column_type(st.s, 5) != SQLITE_NULL) {
                        if (auto sm = core::Blake3Hash::parse(col_t(st.s, 5))) {
                            snap.state_meta = sm.value();
                        }
                    }
                    const auto pj = nlohmann::json::parse(col_t(st.s, 1), nullptr, false);
                    if (pj.is_array()) {
                        for (const auto& p : pj) {
                            if (auto ph = core::Blake3Hash::parse(p.get<std::string>())) {
                                snap.parents.push_back(ph.value());
                            }
                        }
                    }
                    const auto aj = nlohmann::json::parse(col_t(st.s, 3), nullptr, false);
                    if (aj.is_array()) {
                        for (const auto& a : aj) snap.authors.push_back(a.get<std::string>());
                    }
                    impl_->snapshots.insert_or_assign(id_s, snap);
                    return std::optional<core::SnapshotRecord>{std::move(snap)};
                }
            }
        }
    }
    return std::optional<core::SnapshotRecord>{std::nullopt};
}

core::Result<std::uint64_t> LocalHub::push_events(std::span<const core::JournalEvent> events) {
    std::lock_guard lock(impl_->mu);
    std::uint64_t latest_seq = 0;

    if (impl_->db != nullptr) {
        (void)exec_hub_sql(impl_->db, "BEGIN IMMEDIATE;");
    }

    for (const auto& ev : events) {
        for (const auto& obj : ev.objects) {
            if (!impl_->objects.exists(obj)) {
                if (impl_->db != nullptr) (void)exec_hub_sql(impl_->db, "ROLLBACK;");
                return core::make_error(core::ErrorCode::NotFound,
                                        "Hub rejected event: missing object " + obj.prefixed());
            }
        }
        const std::string eid = ev.event_id.to_string();
        const std::string pid = ev.project_id.to_string();
        if (impl_->seen_event_ids.contains(eid)) {
            latest_seq = impl_->project_seq[pid];
            continue;
        }

        if (impl_->db != nullptr) {
            HubStmt st;
            if (sqlite3_prepare_v2(
                    impl_->db,
                    "INSERT INTO hub_events "
                    "(event_id, project_id, workspace_id, device_id, seq, type, objects, payload) "
                    "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8);",
                    -1, &st.s, nullptr) == SQLITE_OK) {
                const std::string wid = ev.workspace_id.to_string();
                nlohmann::json oa = nlohmann::json::array();
                for (const auto& o : ev.objects) oa.push_back(o.prefixed());
                const std::string oa_s = oa.dump();
                bind_t(st.s, 1, eid);
                bind_t(st.s, 2, pid);
                bind_t(st.s, 3, wid);
                bind_t(st.s, 4, ev.device_id);
                sqlite3_bind_int64(st.s, 5, static_cast<sqlite3_int64>(ev.seq));
                bind_t(st.s, 6, core::to_string(ev.type));
                bind_t(st.s, 7, oa_s);
                bind_t(st.s, 8, ev.payload_json);
                (void)sqlite3_step(st.s);
                latest_seq = static_cast<std::uint64_t>(sqlite3_last_insert_rowid(impl_->db));
            }
        } else {
            latest_seq = impl_->project_seq[pid] + 1;
        }

        impl_->seen_event_ids.insert(eid);
        impl_->project_seq[pid] = latest_seq;
    }

    if (impl_->db != nullptr) {
        (void)exec_hub_sql(impl_->db, "COMMIT;");
    }

    return latest_seq;
}

core::Result<void> LocalHub::update_device_head(
    const core::UuidV7& workspace_id,
    std::string_view device_id,
    const core::Blake3Hash& head) {
    std::lock_guard lock(impl_->mu);
    const std::string key = workspace_id.to_string() + ":" + std::string(device_id);
    if (impl_->db != nullptr) {
        HubStmt st;
        if (sqlite3_prepare_v2(
                impl_->db,
                "INSERT INTO hub_heads (kind, scope_id, head) VALUES ('device', ?1, ?2) "
                "ON CONFLICT(kind, scope_id) DO UPDATE SET head = excluded.head;",
                -1, &st.s, nullptr) == SQLITE_OK) {
            const std::string hs = head.prefixed();
            bind_t(st.s, 1, key);
            bind_t(st.s, 2, hs);
            (void)sqlite3_step(st.s);
        }
    }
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

    if (impl_->db != nullptr) {
        HubStmt st;
        if (sqlite3_prepare_v2(
                impl_->db,
                "INSERT INTO hub_heads (kind, scope_id, head) VALUES ('workspace', ?1, ?2) "
                "ON CONFLICT(kind, scope_id) DO UPDATE SET head = excluded.head;",
                -1, &st.s, nullptr) == SQLITE_OK) {
            const std::string hs = new_head.prefixed();
            bind_t(st.s, 1, wid);
            bind_t(st.s, 2, hs);
            (void)sqlite3_step(st.s);
        }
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
    if (impl_->db == nullptr) return out;

    HubStmt st;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT server_seq, event_id, workspace_id, device_id, seq, objects, payload "
            "FROM hub_events WHERE project_id = ?1 AND server_seq > ?2 ORDER BY server_seq ASC;",
            -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string pid = project_id.to_string();
    bind_t(st.s, 1, pid);
    sqlite3_bind_int64(st.s, 2, static_cast<sqlite3_int64>(after_server_seq));

    while (sqlite3_step(st.s) == SQLITE_ROW) {
        auto eid = core::UuidV7::parse(col_t(st.s, 1));
        auto wid = core::UuidV7::parse(col_t(st.s, 2));
        if (!eid || !wid) continue;

        core::JournalEvent ev;
        ev.event_id = eid.value();
        ev.project_id = project_id;
        ev.workspace_id = wid.value();
        ev.device_id = col_t(st.s, 3);
        ev.seq = static_cast<std::uint64_t>(sqlite3_column_int64(st.s, 4));
        ev.payload_json = col_t(st.s, 6);
        const auto oa = nlohmann::json::parse(col_t(st.s, 5), nullptr, false);
        if (oa.is_array()) {
            for (const auto& o : oa) {
                if (auto oh = core::Blake3Hash::parse(o.get<std::string>())) {
                    ev.objects.push_back(oh.value());
                }
            }
        }
        out.push_back(HubEvent{
            static_cast<std::uint64_t>(sqlite3_column_int64(st.s, 0)),
            std::move(ev),
        });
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

    if (impl_->db != nullptr) {
        HubStmt st;
        if (sqlite3_prepare_v2(
                impl_->db,
                "INSERT INTO hub_heads (kind, scope_id, head) VALUES ('shared', ?1, ?2) "
                "ON CONFLICT(kind, scope_id) DO UPDATE SET head = excluded.head;",
                -1, &st.s, nullptr) == SQLITE_OK) {
            const std::string hs = new_head.prefixed();
            bind_t(st.s, 1, pid);
            bind_t(st.s, 2, hs);
            (void)sqlite3_step(st.s);
        }
    }
    impl_->shared_heads.insert_or_assign(pid, new_head);
    return MoveHeadResult{true, new_head};
}

}  // namespace zwirl::sync
