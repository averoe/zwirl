#include "zwirl/store/meta_db.hpp"

#include "zwirl/core/snapshot.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <utility>

namespace zwirl::store {

namespace {

constexpr const char* kSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS schema_migrations (
    version INTEGER PRIMARY KEY,
    applied_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS workspaces (
    id TEXT PRIMARY KEY,
    name TEXT NOT NULL UNIQUE,
    owner TEXT NOT NULL,
    base TEXT,
    local_head TEXT,
    synced_head TEXT,
    state TEXT NOT NULL DEFAULT 'active'
);

CREATE TABLE IF NOT EXISTS changes (
    id TEXT PRIMARY KEY,
    workspace_id TEXT NOT NULL,
    parent_change TEXT,
    state TEXT NOT NULL,
    message TEXT NOT NULL DEFAULT '',
    FOREIGN KEY (workspace_id) REFERENCES workspaces(id)
);

CREATE TABLE IF NOT EXISTS snapshots (
    id TEXT PRIMARY KEY,
    tree TEXT NOT NULL,
    parents TEXT NOT NULL,
    change_id TEXT NOT NULL,
    authors TEXT NOT NULL,
    kind TEXT NOT NULL,
    state_meta TEXT
);

CREATE TABLE IF NOT EXISTS files (
    file_id TEXT NOT NULL,
    workspace_id TEXT NOT NULL,
    path TEXT NOT NULL,
    hash TEXT NOT NULL,
    size INTEGER NOT NULL,
    mtime INTEGER NOT NULL,
    mode INTEGER NOT NULL,
    PRIMARY KEY (workspace_id, path),
    FOREIGN KEY (workspace_id) REFERENCES workspaces(id)
);

CREATE INDEX IF NOT EXISTS idx_files_file_id ON files(file_id);

CREATE TABLE IF NOT EXISTS events (
    event_id TEXT PRIMARY KEY,
    project_id TEXT NOT NULL,
    workspace_id TEXT NOT NULL,
    device_id TEXT NOT NULL,
    actor_ids TEXT NOT NULL,
    seq INTEGER NOT NULL,
    type TEXT NOT NULL,
    schema INTEGER NOT NULL DEFAULT 1,
    objects TEXT NOT NULL,
    payload TEXT NOT NULL,
    acked_at INTEGER,
    UNIQUE (device_id, seq)
);

CREATE INDEX IF NOT EXISTS idx_events_workspace_seq ON events(workspace_id, seq);

CREATE TABLE IF NOT EXISTS conflicts (
    id TEXT PRIMARY KEY,
    kind TEXT NOT NULL,
    file_id TEXT NOT NULL,
    base TEXT,
    ours TEXT,
    theirs TEXT,
    status TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS cursors (
    project_id TEXT PRIMARY KEY,
    uploaded_seq INTEGER NOT NULL DEFAULT 0,
    downloaded_seq INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS tags (
    name TEXT PRIMARY KEY,
    snapshot_id TEXT NOT NULL
);
)SQL";

class StmtGuard {
public:
    StmtGuard() = default;
    explicit StmtGuard(sqlite3_stmt* stmt) noexcept : stmt_(stmt) {}
    ~StmtGuard() {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
        }
    }

    StmtGuard(const StmtGuard&) = delete;
    StmtGuard& operator=(const StmtGuard&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }
    [[nodiscard]] sqlite3_stmt** out() noexcept { return &stmt_; }

private:
    sqlite3_stmt* stmt_{nullptr};
};

core::Result<void> exec_sql(sqlite3* db, const char* sql) {
    char* err_msg = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        std::string msg = err_msg ? err_msg : sqlite3_errmsg(db);
        if (err_msg != nullptr) {
            sqlite3_free(err_msg);
        }
        return core::make_error(core::ErrorCode::DatabaseError, std::move(msg));
    }
    return core::ok();
}

void bind_text(sqlite3_stmt* stmt, int idx, std::string_view val) {
    sqlite3_bind_text(stmt, idx, val.data(), static_cast<int>(val.size()), SQLITE_TRANSIENT);
}

void bind_opt_hash(sqlite3_stmt* stmt, int idx, const std::optional<core::Blake3Hash>& val) {
    if (val.has_value()) {
        const std::string s = val->prefixed();
        bind_text(stmt, idx, s);
    } else {
        sqlite3_bind_null(stmt, idx);
    }
}

std::string col_text(sqlite3_stmt* stmt, int idx) {
    const auto* ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
    if (ptr == nullptr) return {};
    const int len = sqlite3_column_bytes(stmt, idx);
    return std::string(ptr, static_cast<std::size_t>(len));
}

std::optional<core::Blake3Hash> col_opt_hash(sqlite3_stmt* stmt, int idx) {
    if (sqlite3_column_type(stmt, idx) == SQLITE_NULL) {
        return std::nullopt;
    }
    auto res = core::Blake3Hash::parse(col_text(stmt, idx));
    if (!res) return std::nullopt;
    return res.value();
}

core::EventType parse_event_type(std::string_view s) {
    if (s == "FileCreated") return core::EventType::FileCreated;
    if (s == "FileModified") return core::EventType::FileModified;
    if (s == "FileDeleted") return core::EventType::FileDeleted;
    if (s == "FileRenamed") return core::EventType::FileRenamed;
    if (s == "WorkspaceCreated") return core::EventType::WorkspaceCreated;
    if (s == "ChangeSaved") return core::EventType::ChangeSaved;
    if (s == "CheckpointCreated") return core::EventType::CheckpointCreated;
    return core::EventType::FileModified;
}

}  // namespace

struct MetaDb::Impl {
    std::filesystem::path db_path;
    sqlite3* db{nullptr};

    ~Impl() {
        if (db != nullptr) {
            sqlite3_close_v2(db);
            db = nullptr;
        }
    }
};

MetaDb::MetaDb(std::filesystem::path db_path)
    : impl_(std::make_unique<Impl>(Impl{std::move(db_path), nullptr})) {}

MetaDb::~MetaDb() = default;
MetaDb::MetaDb(MetaDb&&) noexcept = default;
MetaDb& MetaDb::operator=(MetaDb&&) noexcept = default;

core::Result<void> MetaDb::open() {
    if (impl_->db != nullptr) {
        return core::ok();
    }

    std::error_code ec;
    if (impl_->db_path.has_parent_path()) {
        std::filesystem::create_directories(impl_->db_path.parent_path(), ec);
        if (ec) {
            return core::make_error(core::ErrorCode::IoError,
                                    "Failed to create DB parent dir: " + ec.message());
        }
    }

    const std::string path_utf8 = impl_->db_path.string();
    const int rc = sqlite3_open_v2(
        path_utf8.c_str(),
        &impl_->db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);

    if (rc != SQLITE_OK) {
        std::string err = impl_->db ? sqlite3_errmsg(impl_->db) : "sqlite3_open_v2 failed";
        close();
        return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
    }

    // Configure busy_timeout FIRST, then WAL mode and FULL synchronous durability
    auto res = exec_sql(impl_->db,
                        "PRAGMA busy_timeout = 15000;"
                        "PRAGMA journal_mode = WAL;"
                        "PRAGMA synchronous = NORMAL;"
                        "PRAGMA foreign_keys = ON;");
    if (!res) return res;

    res = exec_sql(impl_->db, kSchemaSql);
    if (!res) return res;

    // Safe migration for pre-existing DBs without state_meta column
    (void)exec_sql(impl_->db, "ALTER TABLE snapshots ADD COLUMN state_meta TEXT;");

    res = exec_sql(impl_->db,
                   "INSERT OR IGNORE INTO schema_migrations (version, applied_at) "
                   "VALUES (1, strftime('%s','now'));");
    return res;
}

void MetaDb::close() noexcept {
    if (impl_ && impl_->db != nullptr) {
        sqlite3_close_v2(impl_->db);
        impl_->db = nullptr;
    }
}

core::Result<void> MetaDb::commit_captures(std::span<const CaptureCommitItem> items) {
    if (items.empty()) {
        return core::ok();
    }
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    auto begin_res = exec_sql(impl_->db, "BEGIN IMMEDIATE;");
    if (!begin_res) return begin_res;

    auto rollback = [&]() { (void)exec_sql(impl_->db, "ROLLBACK;"); };

    // Allocate device sequence numbers atomically inside BEGIN IMMEDIATE to prevent
    // parallel-process UNIQUE(device_id, seq) collisions.
    std::map<std::string, std::uint64_t> next_seq_by_device;
    {
        StmtGuard seq_stmt;
        if (sqlite3_prepare_v2(
                impl_->db,
                "SELECT COALESCE(MAX(seq), 0) + 1 FROM events WHERE device_id = ?1;",
                -1, seq_stmt.out(), nullptr) != SQLITE_OK) {
            std::string err = sqlite3_errmsg(impl_->db);
            rollback();
            return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
        }
        for (const auto& item : items) {
            if (next_seq_by_device.find(item.event.device_id) == next_seq_by_device.end()) {
                sqlite3_reset(seq_stmt.get());
                sqlite3_clear_bindings(seq_stmt.get());
                bind_text(seq_stmt.get(), 1, item.event.device_id);
                if (sqlite3_step(seq_stmt.get()) == SQLITE_ROW) {
                    next_seq_by_device[item.event.device_id] =
                        static_cast<std::uint64_t>(sqlite3_column_int64(seq_stmt.get(), 0));
                } else {
                    next_seq_by_device[item.event.device_id] = 1;
                }
            }
        }
    }

    StmtGuard insert_event;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO events "
            "(event_id, project_id, workspace_id, device_id, actor_ids, seq, type, schema, objects, payload, acked_at) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);",
            -1, insert_event.out(), nullptr) != SQLITE_OK) {
        rollback();
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    StmtGuard upsert_file;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO files (file_id, workspace_id, path, hash, size, mtime, mode) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
            "ON CONFLICT(workspace_id, path) DO UPDATE SET "
            "file_id = excluded.file_id, hash = excluded.hash, "
            "size = excluded.size, mtime = excluded.mtime, mode = excluded.mode;",
            -1, upsert_file.out(), nullptr) != SQLITE_OK) {
        rollback();
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    StmtGuard delete_file;
    if (sqlite3_prepare_v2(
            impl_->db,
            "DELETE FROM files WHERE workspace_id = ?1 AND path = ?2;",
            -1, delete_file.out(), nullptr) != SQLITE_OK) {
        rollback();
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    for (const auto& item : items) {
        // 1. Insert journal event
        sqlite3_reset(insert_event.get());
        sqlite3_clear_bindings(insert_event.get());

        const std::string event_id = item.event.event_id.to_string();
        const std::string project_id = item.event.project_id.to_string();
        const std::string workspace_id = item.event.workspace_id.to_string();
        const std::string actors_json = nlohmann::json(item.event.actor_ids).dump();
        nlohmann::json obj_arr = nlohmann::json::array();
        for (const auto& h : item.event.objects) {
            obj_arr.push_back(h.prefixed());
        }
        const std::string objects_json = obj_arr.dump();
        const std::string_view type_str = core::to_string(item.event.type);

        const std::uint64_t assigned_seq = next_seq_by_device[item.event.device_id]++;
        bind_text(insert_event.get(), 1, event_id);
        bind_text(insert_event.get(), 2, project_id);
        bind_text(insert_event.get(), 3, workspace_id);
        bind_text(insert_event.get(), 4, item.event.device_id);
        bind_text(insert_event.get(), 5, actors_json);
        sqlite3_bind_int64(insert_event.get(), 6, static_cast<sqlite3_int64>(assigned_seq));
        bind_text(insert_event.get(), 7, type_str);
        sqlite3_bind_int(insert_event.get(), 8, static_cast<int>(item.event.schema));
        bind_text(insert_event.get(), 9, objects_json);
        bind_text(insert_event.get(), 10, item.event.payload_json);
        if (item.event.acked_at.has_value()) {
            sqlite3_bind_int64(insert_event.get(), 11, *item.event.acked_at);
        } else {
            sqlite3_bind_null(insert_event.get(), 11);
        }

        if (sqlite3_step(insert_event.get()) != SQLITE_DONE) {
            std::string err = sqlite3_errmsg(impl_->db);
            rollback();
            return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
        }

        // 2. Upsert or delete file view
        if (item.file_upsert.has_value()) {
            const auto& f = *item.file_upsert;
            sqlite3_reset(upsert_file.get());
            sqlite3_clear_bindings(upsert_file.get());

            const std::string fid = f.file_id.to_string();
            const std::string wid = f.workspace_id.to_string();
            const std::string hash_str = f.hash.prefixed();

            bind_text(upsert_file.get(), 1, fid);
            bind_text(upsert_file.get(), 2, wid);
            bind_text(upsert_file.get(), 3, f.path);
            bind_text(upsert_file.get(), 4, hash_str);
            sqlite3_bind_int64(upsert_file.get(), 5, static_cast<sqlite3_int64>(f.size));
            sqlite3_bind_int64(upsert_file.get(), 6, f.mtime_ns);
            sqlite3_bind_int(upsert_file.get(), 7, static_cast<int>(f.mode));

            if (sqlite3_step(upsert_file.get()) != SQLITE_DONE) {
                std::string err = sqlite3_errmsg(impl_->db);
                rollback();
                return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
            }
        } else if (item.file_delete_path.has_value()) {
            sqlite3_reset(delete_file.get());
            sqlite3_clear_bindings(delete_file.get());
            bind_text(delete_file.get(), 1, workspace_id);
            bind_text(delete_file.get(), 2, *item.file_delete_path);

            if (sqlite3_step(delete_file.get()) != SQLITE_DONE) {
                std::string err = sqlite3_errmsg(impl_->db);
                rollback();
                return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
            }
        }
    }

    return exec_sql(impl_->db, "COMMIT;");
}

core::Result<std::uint64_t> MetaDb::next_device_seq(std::string_view device_id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT COALESCE(MAX(seq), 0) + 1 FROM events WHERE device_id = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    bind_text(stmt.get(), 1, device_id);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 0));
    }
    return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
}

core::Result<void> MetaDb::upsert_workspace(const core::WorkspaceRecord& ws) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO workspaces (id, name, owner, base, local_head, synced_head, state) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
            "ON CONFLICT(id) DO UPDATE SET "
            "name = excluded.name, owner = excluded.owner, base = excluded.base, "
            "local_head = excluded.local_head, synced_head = excluded.synced_head, "
            "state = excluded.state;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string id_str = ws.id.to_string();
    bind_text(stmt.get(), 1, id_str);
    bind_text(stmt.get(), 2, ws.name);
    bind_text(stmt.get(), 3, ws.owner);
    bind_opt_hash(stmt.get(), 4, ws.base);
    bind_opt_hash(stmt.get(), 5, ws.local_head);
    bind_opt_hash(stmt.get(), 6, ws.synced_head);
    bind_text(stmt.get(), 7, ws.state);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<std::optional<core::WorkspaceRecord>> MetaDb::get_workspace(const core::UuidV7& id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, name, owner, base, local_head, synced_head, state "
            "FROM workspaces WHERE id = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string id_str = id.to_string();
    bind_text(stmt.get(), 1, id_str);

    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
        return std::optional<core::WorkspaceRecord>{std::nullopt};
    }
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    core::WorkspaceRecord ws;
    ws.id = id;
    ws.name = col_text(stmt.get(), 1);
    ws.owner = col_text(stmt.get(), 2);
    ws.base = col_opt_hash(stmt.get(), 3);
    ws.local_head = col_opt_hash(stmt.get(), 4);
    ws.synced_head = col_opt_hash(stmt.get(), 5);
    ws.state = col_text(stmt.get(), 6);
    return std::optional<core::WorkspaceRecord>{std::move(ws)};
}

core::Result<std::vector<core::WorkspaceRecord>> MetaDb::list_workspaces() {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, name, owner, base, local_head, synced_head, state FROM workspaces;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    std::vector<core::WorkspaceRecord> result;
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }
        auto id_res = core::UuidV7::parse(col_text(stmt.get(), 0));
        if (!id_res) return id_res.error();

        core::WorkspaceRecord ws;
        ws.id = id_res.value();
        ws.name = col_text(stmt.get(), 1);
        ws.owner = col_text(stmt.get(), 2);
        ws.base = col_opt_hash(stmt.get(), 3);
        ws.local_head = col_opt_hash(stmt.get(), 4);
        ws.synced_head = col_opt_hash(stmt.get(), 5);
        ws.state = col_text(stmt.get(), 6);
        result.push_back(std::move(ws));
    }
    return result;
}

core::Result<std::optional<core::FileEntry>> MetaDb::get_file(
    const core::UuidV7& workspace_id, std::string_view path) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT file_id, hash, size, mtime, mode FROM files "
            "WHERE workspace_id = ?1 AND path = ?2;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string wid = workspace_id.to_string();
    bind_text(stmt.get(), 1, wid);
    bind_text(stmt.get(), 2, path);

    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
        return std::optional<core::FileEntry>{std::nullopt};
    }
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    auto fid = core::UuidV7::parse(col_text(stmt.get(), 0));
    if (!fid) return fid.error();
    auto hash = core::Blake3Hash::parse(col_text(stmt.get(), 1));
    if (!hash) return hash.error();

    core::FileEntry entry;
    entry.file_id = fid.value();
    entry.workspace_id = workspace_id;
    entry.path = std::string(path);
    entry.hash = hash.value();
    entry.size = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 2));
    entry.mtime_ns = sqlite3_column_int64(stmt.get(), 3);
    entry.mode = static_cast<std::uint32_t>(sqlite3_column_int(stmt.get(), 4));
    return std::optional<core::FileEntry>{std::move(entry)};
}

core::Result<std::vector<core::FileEntry>> MetaDb::list_files(const core::UuidV7& workspace_id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT file_id, path, hash, size, mtime, mode FROM files "
            "WHERE workspace_id = ?1 ORDER BY path;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string wid = workspace_id.to_string();
    bind_text(stmt.get(), 1, wid);

    std::vector<core::FileEntry> result;
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }

        auto fid = core::UuidV7::parse(col_text(stmt.get(), 0));
        if (!fid) return fid.error();
        auto hash = core::Blake3Hash::parse(col_text(stmt.get(), 2));
        if (!hash) return hash.error();

        core::FileEntry entry;
        entry.file_id = fid.value();
        entry.workspace_id = workspace_id;
        entry.path = col_text(stmt.get(), 1);
        entry.hash = hash.value();
        entry.size = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 3));
        entry.mtime_ns = sqlite3_column_int64(stmt.get(), 4);
        entry.mode = static_cast<std::uint32_t>(sqlite3_column_int(stmt.get(), 5));
        result.push_back(std::move(entry));
    }
    return result;
}

core::Result<std::unordered_map<std::string, std::pair<std::uint64_t, std::int64_t>>>
MetaDb::list_file_stats(const core::UuidV7& workspace_id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT path, size, mtime FROM files WHERE workspace_id = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string wid = workspace_id.to_string();
    bind_text(stmt.get(), 1, wid);

    std::unordered_map<std::string, std::pair<std::uint64_t, std::int64_t>> result;
    result.reserve(1024);
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }
        const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 0));
        const int plen = sqlite3_column_bytes(stmt.get(), 0);
        std::string path(p ? p : "", static_cast<std::size_t>(plen > 0 ? plen : 0));
        const auto sz = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 1));
        const auto mt = sqlite3_column_int64(stmt.get(), 2);
        result.emplace(std::move(path), std::make_pair(sz, mt));
    }
    return result;
}

core::Result<std::vector<core::JournalEvent>> MetaDb::list_events(
    const core::UuidV7& workspace_id, std::uint64_t after_seq) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT event_id, project_id, device_id, actor_ids, seq, type, schema, objects, payload, acked_at "
            "FROM events WHERE workspace_id = ?1 AND seq > ?2 ORDER BY seq ASC;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string wid = workspace_id.to_string();
    bind_text(stmt.get(), 1, wid);
    sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(after_seq));

    std::vector<core::JournalEvent> result;
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }

        auto eid = core::UuidV7::parse(col_text(stmt.get(), 0));
        if (!eid) return eid.error();
        auto pid = core::UuidV7::parse(col_text(stmt.get(), 1));
        if (!pid) return pid.error();

        core::JournalEvent ev;
        ev.event_id = eid.value();
        ev.project_id = pid.value();
        ev.workspace_id = workspace_id;
        ev.device_id = col_text(stmt.get(), 2);

        const auto actors_json = nlohmann::json::parse(col_text(stmt.get(), 3), nullptr, false);
        if (actors_json.is_array()) {
            for (const auto& a : actors_json) {
                if (a.is_string()) ev.actor_ids.push_back(a.get<std::string>());
            }
        }

        ev.seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 4));
        ev.type = parse_event_type(col_text(stmt.get(), 5));
        ev.schema = static_cast<std::uint32_t>(sqlite3_column_int(stmt.get(), 6));

        const auto objs_json = nlohmann::json::parse(col_text(stmt.get(), 7), nullptr, false);
        if (objs_json.is_array()) {
            for (const auto& o : objs_json) {
                if (o.is_string()) {
                    auto h = core::Blake3Hash::parse(o.get<std::string>());
                    if (h) ev.objects.push_back(h.value());
                }
            }
        }

        ev.payload_json = col_text(stmt.get(), 8);
        if (sqlite3_column_type(stmt.get(), 9) != SQLITE_NULL) {
            ev.acked_at = sqlite3_column_int64(stmt.get(), 9);
        }

        result.push_back(std::move(ev));
    }
    return result;
}

core::Result<void> MetaDb::upsert_change(const core::ChangeRecord& change) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO changes (id, workspace_id, parent_change, state, message) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(id) DO UPDATE SET "
            "state = excluded.state, message = excluded.message;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string cid = change.id.to_string();
    const std::string wid = change.workspace_id.to_string();
    bind_text(stmt.get(), 1, cid);
    bind_text(stmt.get(), 2, wid);
    if (change.parent_change.has_value()) {
        const std::string pcid = change.parent_change->to_string();
        bind_text(stmt.get(), 3, pcid);
    } else {
        sqlite3_bind_null(stmt.get(), 3);
    }
    bind_text(stmt.get(), 4, core::to_string(change.state));
    bind_text(stmt.get(), 5, change.message);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<std::optional<core::WorkspaceRecord>> MetaDb::get_workspace_by_name(
    std::string_view name) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, name, owner, base, local_head, synced_head, state "
            "FROM workspaces WHERE name = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    bind_text(stmt.get(), 1, name);
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
        return std::optional<core::WorkspaceRecord>{std::nullopt};
    }
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    auto id_res = core::UuidV7::parse(col_text(stmt.get(), 0));
    if (!id_res) return id_res.error();

    core::WorkspaceRecord ws;
    ws.id = id_res.value();
    ws.name = col_text(stmt.get(), 1);
    ws.owner = col_text(stmt.get(), 2);
    ws.base = col_opt_hash(stmt.get(), 3);
    ws.local_head = col_opt_hash(stmt.get(), 4);
    ws.synced_head = col_opt_hash(stmt.get(), 5);
    ws.state = col_text(stmt.get(), 6);
    return std::optional<core::WorkspaceRecord>{std::move(ws)};
}

core::Result<void> MetaDb::replace_workspace_files(
    const core::UuidV7& workspace_id, std::span<const core::FileEntry> entries) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    auto begin_res = exec_sql(impl_->db, "BEGIN IMMEDIATE;");
    if (!begin_res) return begin_res;
    auto rollback = [&]() { (void)exec_sql(impl_->db, "ROLLBACK;"); };

    StmtGuard del;
    if (sqlite3_prepare_v2(impl_->db, "DELETE FROM files WHERE workspace_id = ?1;", -1,
                           del.out(), nullptr) != SQLITE_OK) {
        rollback();
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    const std::string wid = workspace_id.to_string();
    bind_text(del.get(), 1, wid);
    if (sqlite3_step(del.get()) != SQLITE_DONE) {
        std::string err = sqlite3_errmsg(impl_->db);
        rollback();
        return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
    }

    StmtGuard ins;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO files (file_id, workspace_id, path, hash, size, mtime, mode) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);",
            -1, ins.out(), nullptr) != SQLITE_OK) {
        rollback();
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    for (const auto& f : entries) {
        sqlite3_reset(ins.get());
        sqlite3_clear_bindings(ins.get());
        const std::string fid = f.file_id.to_string();
        const std::string h = f.hash.prefixed();
        bind_text(ins.get(), 1, fid);
        bind_text(ins.get(), 2, wid);
        bind_text(ins.get(), 3, f.path);
        bind_text(ins.get(), 4, h);
        sqlite3_bind_int64(ins.get(), 5, static_cast<sqlite3_int64>(f.size));
        sqlite3_bind_int64(ins.get(), 6, f.mtime_ns);
        sqlite3_bind_int(ins.get(), 7, static_cast<int>(f.mode));
        if (sqlite3_step(ins.get()) != SQLITE_DONE) {
            std::string err = sqlite3_errmsg(impl_->db);
            rollback();
            return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
        }
    }

    return exec_sql(impl_->db, "COMMIT;");
}

core::Result<std::optional<core::ChangeRecord>> MetaDb::get_change(const core::UuidV7& id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, workspace_id, parent_change, state, message FROM changes WHERE id = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string cid = id.to_string();
    bind_text(stmt.get(), 1, cid);
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) return std::optional<core::ChangeRecord>{std::nullopt};
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    auto wid = core::UuidV7::parse(col_text(stmt.get(), 1));
    if (!wid) return wid.error();

    core::ChangeRecord ch;
    ch.id = id;
    ch.workspace_id = wid.value();
    if (sqlite3_column_type(stmt.get(), 2) != SQLITE_NULL) {
        auto pid = core::UuidV7::parse(col_text(stmt.get(), 2));
        if (pid) ch.parent_change = pid.value();
    }
    ch.state = core::parse_change_state(col_text(stmt.get(), 3));
    ch.message = col_text(stmt.get(), 4);
    return std::optional<core::ChangeRecord>{std::move(ch)};
}

core::Result<std::optional<core::ChangeRecord>> MetaDb::get_open_change(
    const core::UuidV7& workspace_id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, parent_change, message FROM changes "
            "WHERE workspace_id = ?1 AND state = 'open' ORDER BY rowid DESC LIMIT 1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string wid = workspace_id.to_string();
    bind_text(stmt.get(), 1, wid);
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) return std::optional<core::ChangeRecord>{std::nullopt};
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    auto cid = core::UuidV7::parse(col_text(stmt.get(), 0));
    if (!cid) return cid.error();

    core::ChangeRecord ch;
    ch.id = cid.value();
    ch.workspace_id = workspace_id;
    if (sqlite3_column_type(stmt.get(), 1) != SQLITE_NULL) {
        auto pid = core::UuidV7::parse(col_text(stmt.get(), 1));
        if (pid) ch.parent_change = pid.value();
    }
    ch.state = core::ChangeState::Open;
    ch.message = col_text(stmt.get(), 2);
    return std::optional<core::ChangeRecord>{std::move(ch)};
}

core::Result<void> MetaDb::insert_snapshot(const core::SnapshotRecord& snap) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT OR IGNORE INTO snapshots (id, tree, parents, change_id, authors, kind, state_meta) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string id_str = snap.id.prefixed();
    const std::string tree_str = snap.tree.prefixed();
    nlohmann::json p_arr = nlohmann::json::array();
    for (const auto& p : snap.parents) {
        p_arr.push_back(p.prefixed());
    }
    const std::string parents_json = p_arr.dump();
    const std::string cid = snap.change_id.to_string();
    const std::string authors_json = nlohmann::json(snap.authors).dump();

    bind_text(stmt.get(), 1, id_str);
    bind_text(stmt.get(), 2, tree_str);
    bind_text(stmt.get(), 3, parents_json);
    bind_text(stmt.get(), 4, cid);
    bind_text(stmt.get(), 5, authors_json);
    bind_text(stmt.get(), 6, core::to_string(snap.kind));
    bind_opt_hash(stmt.get(), 7, snap.state_meta);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<std::optional<core::SnapshotRecord>> MetaDb::get_snapshot(
    const core::Blake3Hash& id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT tree, parents, change_id, authors, kind, state_meta FROM snapshots WHERE id = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string id_str = id.prefixed();
    bind_text(stmt.get(), 1, id_str);
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) return std::optional<core::SnapshotRecord>{std::nullopt};
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    auto tree = core::Blake3Hash::parse(col_text(stmt.get(), 0));
    if (!tree) return tree.error();
    auto cid = core::UuidV7::parse(col_text(stmt.get(), 2));
    if (!cid) return cid.error();

    core::SnapshotRecord snap;
    snap.id = id;
    snap.tree = tree.value();
    snap.change_id = cid.value();
    snap.kind = core::parse_snapshot_kind(col_text(stmt.get(), 4));
    snap.state_meta = col_opt_hash(stmt.get(), 5);

    const auto p_json = nlohmann::json::parse(col_text(stmt.get(), 1), nullptr, false);
    if (p_json.is_array()) {
        for (const auto& p : p_json) {
            if (p.is_string()) {
                auto h = core::Blake3Hash::parse(p.get<std::string>());
                if (h) snap.parents.push_back(h.value());
            }
        }
    }

    const auto a_json = nlohmann::json::parse(col_text(stmt.get(), 3), nullptr, false);
    if (a_json.is_array()) {
        for (const auto& a : a_json) {
            if (a.is_string()) snap.authors.push_back(a.get<std::string>());
        }
    }

    return std::optional<core::SnapshotRecord>{std::move(snap)};
}

core::Result<std::vector<core::SnapshotRecord>> MetaDb::list_all_snapshots() {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, tree, parents, change_id, authors, kind, state_meta FROM snapshots ORDER BY rowid ASC;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    std::vector<core::SnapshotRecord> out;
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }

        auto id = core::Blake3Hash::parse(col_text(stmt.get(), 0));
        auto tree = core::Blake3Hash::parse(col_text(stmt.get(), 1));
        auto cid = core::UuidV7::parse(col_text(stmt.get(), 3));
        if (!id || !tree || !cid) continue;

        core::SnapshotRecord snap;
        snap.id = id.value();
        snap.tree = tree.value();
        snap.change_id = cid.value();
        snap.kind = core::parse_snapshot_kind(col_text(stmt.get(), 5));
        snap.state_meta = col_opt_hash(stmt.get(), 6);

        const auto p_json = nlohmann::json::parse(col_text(stmt.get(), 2), nullptr, false);
        if (p_json.is_array()) {
            for (const auto& p : p_json) {
                if (p.is_string()) {
                    if (auto h = core::Blake3Hash::parse(p.get<std::string>())) {
                        snap.parents.push_back(h.value());
                    }
                }
            }
        }
        const auto a_json = nlohmann::json::parse(col_text(stmt.get(), 4), nullptr, false);
        if (a_json.is_array()) {
            for (const auto& a : a_json) {
                if (a.is_string()) snap.authors.push_back(a.get<std::string>());
            }
        }
        out.push_back(std::move(snap));
    }
    return out;
}

core::Result<void> MetaDb::upsert_conflict(const ConflictRecord& c) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO conflicts (id, kind, file_id, base, ours, theirs, status) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
            "ON CONFLICT(id) DO UPDATE SET status = excluded.status, ours = excluded.ours;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    const std::string id_s = c.id.to_string();
    const std::string fid_s = c.file_id.to_string();
    bind_text(stmt.get(), 1, id_s);
    bind_text(stmt.get(), 2, c.kind);
    bind_text(stmt.get(), 3, fid_s);
    bind_opt_hash(stmt.get(), 4, c.base);
    bind_opt_hash(stmt.get(), 5, c.ours);
    bind_opt_hash(stmt.get(), 6, c.theirs);
    bind_text(stmt.get(), 7, c.status);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<std::vector<MetaDb::ConflictRecord>> MetaDb::list_conflicts(std::string_view status) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, kind, file_id, base, ours, theirs, status "
            "FROM conflicts WHERE status = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    bind_text(stmt.get(), 1, status);

    std::vector<ConflictRecord> out;
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }
        auto cid = core::UuidV7::parse(col_text(stmt.get(), 0));
        auto fid = core::UuidV7::parse(col_text(stmt.get(), 2));
        if (!cid || !fid) continue;
        ConflictRecord rec;
        rec.id = cid.value();
        rec.kind = col_text(stmt.get(), 1);
        rec.file_id = fid.value();
        rec.base = col_opt_hash(stmt.get(), 3);
        rec.ours = col_opt_hash(stmt.get(), 4);
        rec.theirs = col_opt_hash(stmt.get(), 5);
        rec.status = col_text(stmt.get(), 6);
        out.push_back(std::move(rec));
    }
    return out;
}

core::Result<void> MetaDb::update_conflict_status(
    const core::UuidV7& id, std::string_view status) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(impl_->db, "UPDATE conflicts SET status = ?1 WHERE id = ?2;", -1,
                           stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    const std::string id_s = id.to_string();
    bind_text(stmt.get(), 1, status);
    bind_text(stmt.get(), 2, id_s);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<void> MetaDb::upsert_cursor(const CursorRecord& cursor) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO cursors (project_id, uploaded_seq, downloaded_seq) "
            "VALUES (?1, ?2, ?3) "
            "ON CONFLICT(project_id) DO UPDATE SET "
            "uploaded_seq = excluded.uploaded_seq, downloaded_seq = excluded.downloaded_seq;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    const std::string pid = cursor.project_id.to_string();
    bind_text(stmt.get(), 1, pid);
    sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(cursor.uploaded_seq));
    sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(cursor.downloaded_seq));
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<std::optional<MetaDb::CursorRecord>> MetaDb::get_cursor(
    const core::UuidV7& project_id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT uploaded_seq, downloaded_seq FROM cursors WHERE project_id = ?1;",
            -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    const std::string pid = project_id.to_string();
    bind_text(stmt.get(), 1, pid);
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) return std::optional<CursorRecord>{std::nullopt};
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return std::optional<CursorRecord>{CursorRecord{
        project_id,
        static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 0)),
        static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 1)),
    }};
}

core::Result<void> MetaDb::create_tag(std::string_view name,
                                      const core::Blake3Hash& snapshot_id) {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(impl_->db,
                           "INSERT INTO tags (name, snapshot_id) VALUES (?1, ?2);",
                           -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    const std::string sid = snapshot_id.prefixed();
    bind_text(stmt.get(), 1, name);
    bind_text(stmt.get(), 2, sid);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::AlreadyExists, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<std::vector<MetaDb::TagRecord>> MetaDb::list_tags() {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(impl_->db,
                           "SELECT name, snapshot_id FROM tags ORDER BY name;",
                           -1, stmt.out(), nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    std::vector<TagRecord> out;
    while (true) {
        const int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
        }
        auto h = core::Blake3Hash::parse(col_text(stmt.get(), 1));
        if (h) {
            out.push_back(TagRecord{col_text(stmt.get(), 0), h.value()});
        }
    }
    return out;
}

core::Result<void> MetaDb::integrity_check() {
    if (impl_->db == nullptr) {
        return core::make_error(core::ErrorCode::DatabaseError, "Database not open");
    }

    StmtGuard stmt;
    if (sqlite3_prepare_v2(impl_->db, "PRAGMA integrity_check;", -1, stmt.out(), nullptr) !=
        SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        const std::string res = col_text(stmt.get(), 0);
        if (res == "ok") {
            return core::ok();
        }
        return core::make_error(core::ErrorCode::DatabaseError,
                                "SQLite integrity_check failed: " + res);
    }
    return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
}

}  // namespace zwirl::store
