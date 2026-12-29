#include "zwirl/ml/run_manager.hpp"

#include "zwirl/core/ids.hpp"
#include "zwirl/core/snapshot.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace zwirl::ml {

namespace {

constexpr const char* kMlSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS ml_runs (
    run_id TEXT PRIMARY KEY,
    experiment TEXT NOT NULL,
    name TEXT NOT NULL,
    status TEXT NOT NULL,
    command TEXT NOT NULL,
    working_dir TEXT NOT NULL,
    code_snapshot TEXT,
    final_seal TEXT,
    params_json TEXT NOT NULL,
    env_json TEXT NOT NULL,
    hardware_json TEXT NOT NULL,
    git_json TEXT NOT NULL,
    notes TEXT NOT NULL DEFAULT '',
    tags_json TEXT NOT NULL DEFAULT '[]',
    stdout_hash TEXT,
    stderr_hash TEXT,
    exit_code INTEGER NOT NULL DEFAULT 0,
    started_at_ms INTEGER NOT NULL,
    finished_at_ms INTEGER NOT NULL DEFAULT 0,
    dropped_metrics INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS ml_checkpoints (
    id TEXT PRIMARY KEY,
    run_id TEXT NOT NULL,
    step INTEGER NOT NULL,
    path TEXT NOT NULL,
    hash TEXT NOT NULL,
    format TEXT NOT NULL,
    size_bytes INTEGER NOT NULL,
    pinned INTEGER NOT NULL DEFAULT 0,
    metric_value REAL NOT NULL DEFAULT 0.0
);
)SQL";

std::int64_t now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

core::Result<void> exec_ml_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : sqlite3_errmsg(db);
        if (err) sqlite3_free(err);
        return core::make_error(core::ErrorCode::DatabaseError, std::move(msg));
    }
    return core::ok();
}

struct Stmt {
    sqlite3_stmt* s{nullptr};
    ~Stmt() {
        if (s) sqlite3_finalize(s);
    }
};

void bind_s(sqlite3_stmt* s, int idx, std::string_view v) {
    sqlite3_bind_text(s, idx, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
}

void bind_opt_h(sqlite3_stmt* s, int idx, const std::optional<core::Blake3Hash>& h) {
    if (h.has_value()) {
        const std::string p = h->prefixed();
        bind_s(s, idx, p);
    } else {
        sqlite3_bind_null(s, idx);
    }
}

std::string col_s(sqlite3_stmt* s, int idx) {
    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s, idx));
    if (!p) return {};
    return std::string(p, static_cast<std::size_t>(sqlite3_column_bytes(s, idx)));
}

std::optional<core::Blake3Hash> col_h(sqlite3_stmt* s, int idx) {
    if (sqlite3_column_type(s, idx) == SQLITE_NULL) return std::nullopt;
    auto res = core::Blake3Hash::parse(col_s(s, idx));
    return res ? std::optional<core::Blake3Hash>{res.value()} : std::nullopt;
}

std::string_view format_to_str(CheckpointFormat f) noexcept {
    switch (f) {
        case CheckpointFormat::Generic: return "generic";
        case CheckpointFormat::Safetensors: return "safetensors";
        case CheckpointFormat::PyTorchZip: return "pytorch_zip";
    }
    return "generic";
}

CheckpointFormat parse_format(std::string_view s) noexcept {
    if (s == "safetensors") return CheckpointFormat::Safetensors;
    if (s == "pytorch_zip") return CheckpointFormat::PyTorchZip;
    return CheckpointFormat::Generic;
}

std::atomic<int> g_run_signal{0};
#ifdef _WIN32
std::atomic<void*> g_win_child_proc{nullptr};
void handle_run_signal(int sig) {
    g_run_signal.store(sig, std::memory_order_relaxed);
    void* h = g_win_child_proc.load(std::memory_order_acquire);
    if (h != nullptr) {
        ::TerminateProcess(static_cast<HANDLE>(h), static_cast<UINT>(128 + sig));
    }
}
#else
std::atomic<pid_t> g_posix_child_pgid{0};
void handle_run_signal(int sig) {
    g_run_signal.store(sig, std::memory_order_relaxed);
    const pid_t pgid = g_posix_child_pgid.load(std::memory_order_acquire);
    if (pgid > 0) {
        ::kill(-pgid, sig);
        ::kill(pgid, sig);
    }
}
#endif

constexpr std::size_t kMaxCapturedMemBytes = 256 * 1024;
void append_capped(std::string& dst, const char* data, std::size_t len) {
    if (dst.size() >= kMaxCapturedMemBytes) return;
    const std::size_t take = std::min(len, kMaxCapturedMemBytes - dst.size());
    dst.append(data, take);
}

std::string detect_hardware_json() {
#ifdef _WIN32
    const std::string os_name = "windows";
#elif defined(__APPLE__)
    const std::string os_name = "macos";
#else
    const std::string os_name = "linux";
#endif
    const unsigned int cpus = std::thread::hardware_concurrency();
    return nlohmann::json{{"os", os_name}, {"cpu_threads", cpus}}.dump();
}

std::string detect_git_json(const std::filesystem::path& project_root) {
    const auto git_head = project_root / ".git" / "HEAD";
    std::ifstream in(git_head);
    if (!in.is_open()) return "{}";
    std::string head_line;
    std::getline(in, head_line);
    while (!head_line.empty() && (head_line.back() == '\r' || head_line.back() == '\n')) {
        head_line.pop_back();
    }
    nlohmann::json j = nlohmann::json::object();
    if (head_line.rfind("ref: ", 0) == 0) {
        const std::string ref = head_line.substr(5);
        j["branch"] = ref;
        std::ifstream rin(project_root / ".git" / ref);
        if (rin.is_open()) {
            std::string commit;
            std::getline(rin, commit);
            while (!commit.empty() && (commit.back() == '\r' || commit.back() == '\n')) {
                commit.pop_back();
            }
            if (!commit.empty()) j["commit"] = commit;
        }
    } else if (!head_line.empty()) {
        j["commit"] = head_line;
    }
    return j.dump();
}

std::string detect_env_json(agent::WorkspaceAgent& agent) {
    nlohmann::json deps = nlohmann::json::array();
    std::string primary_manifest;
    std::string primary_hash;
    for (const auto& e : agent.detect_environments()) {
        std::string mhash;
        const auto mpath = agent.project_root() / e.manifest_file;
        auto h_res = core::Blake3Hash::from_file(mpath);
        if (h_res) mhash = h_res.value().hex();
        if (primary_manifest.empty() && !mhash.empty()) {
            primary_manifest = e.manifest_file;
            primary_hash = mhash;
        }
        deps.push_back({{"ecosystem", e.ecosystem},
                        {"manifest", e.manifest_file},
                        {"manifest_hash", mhash},
                        {"install_command", e.install_command}});
    }
    nlohmann::json out = {{"detected_dependencies", std::move(deps)}};
    if (!primary_manifest.empty()) {
        out["manifest"] = primary_manifest;
        out["manifest_hash"] = primary_hash;
    }
    return out.dump();
}

}  // namespace

std::string_view to_string(RunStatus s) noexcept {
    switch (s) {
        case RunStatus::Open: return "open";
        case RunStatus::Finished: return "finished";
        case RunStatus::Failed: return "failed";
        case RunStatus::Preempted: return "preempted";
        case RunStatus::Lost: return "lost";
    }
    return "open";
}

RunStatus parse_run_status(std::string_view s) noexcept {
    if (s == "finished") return RunStatus::Finished;
    if (s == "failed") return RunStatus::Failed;
    if (s == "preempted") return RunStatus::Preempted;
    if (s == "lost") return RunStatus::Lost;
    return RunStatus::Open;
}

struct RunManager::Impl {
    std::filesystem::path project_root;
    std::filesystem::path zwirl_dir;
    MetricStore metrics;
    sqlite3* db{nullptr};

    explicit Impl(std::filesystem::path root)
        : project_root(std::move(root)),
          zwirl_dir(project_root / ".zwirl"),
          metrics(zwirl_dir / "metrics") {}

    ~Impl() {
        if (db != nullptr) {
            sqlite3_close_v2(db);
            db = nullptr;
        }
    }
};

RunManager::RunManager(std::filesystem::path project_root)
    : impl_(std::make_unique<Impl>(std::move(project_root))) {}

RunManager::~RunManager() = default;

core::Result<void> RunManager::open() {
    auto m_res = impl_->metrics.init();
    if (!m_res) return m_res;

    if (impl_->db != nullptr) return core::ok();

    std::error_code ec;
    std::filesystem::create_directories(impl_->zwirl_dir, ec);
    const std::filesystem::path db_path = impl_->zwirl_dir / "ml.db";
    if (sqlite3_open_v2(db_path.string().c_str(), &impl_->db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string err = impl_->db ? sqlite3_errmsg(impl_->db) : "ml.db open failed";
        return core::make_error(core::ErrorCode::DatabaseError, std::move(err));
    }

    auto res = exec_ml_sql(impl_->db,
                           "PRAGMA busy_timeout = 15000;"
                           "PRAGMA journal_mode = WAL;"
                           "PRAGMA synchronous = NORMAL;");
    if (res) res = exec_ml_sql(impl_->db, kMlSchemaSql);
    if (!res) {
        const std::string msg = res.error().message;
        if (msg.find("not a database") != std::string::npos ||
            msg.find("malformed") != std::string::npos ||
            msg.find("corrupt") != std::string::npos) {
            sqlite3_close(impl_->db);
            impl_->db = nullptr;
            const auto backup =
                impl_->zwirl_dir / ("ml.db.corrupt." + std::to_string(now_ms()));
            std::filesystem::rename(db_path, backup, ec);
            std::filesystem::remove(db_path.string() + "-wal", ec);
            std::filesystem::remove(db_path.string() + "-shm", ec);
            std::cerr << "Warning: corrupted ml.db backed up to " << backup.string()
                      << "; recreating clean database.\n";
            if (sqlite3_open_v2(db_path.string().c_str(), &impl_->db,
                                SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                                nullptr) != SQLITE_OK) {
                return res;
            }
            auto r2 = exec_ml_sql(impl_->db,
                                  "PRAGMA busy_timeout = 15000;"
                                  "PRAGMA journal_mode = WAL;"
                                  "PRAGMA synchronous = NORMAL;");
            if (!r2) return r2;
            return exec_ml_sql(impl_->db, kMlSchemaSql);
        }
        return res;
    }
    return core::ok();
}

MetricStore& RunManager::metrics() {
    return impl_->metrics;
}

core::Result<RunRecord> RunManager::start_run(agent::WorkspaceAgent& agent,
                                              std::string command,
                                              std::string experiment,
                                              std::string name,
                                              std::string params_json) {
    if (impl_->db == nullptr) {
        auto o = open();
        if (!o) return o.error();
    }

    auto cp_res = agent.create_checkpoint();
    if (!cp_res) return cp_res.error();

    RunRecord rec;
    const auto uuid_str = core::UuidV7::generate().to_string();
    rec.run_id = "run-" + uuid_str.substr(0, 8) + uuid_str.substr(19, 4) + uuid_str.substr(24, 4);
    rec.experiment = std::move(experiment);
    rec.name = name.empty() ? rec.run_id : std::move(name);
    rec.status = RunStatus::Open;
    rec.command = std::move(command);
    rec.working_dir = impl_->project_root.string();
    rec.code_snapshot = cp_res.value().id;
    rec.params_json = std::move(params_json);
    rec.env_json = detect_env_json(agent);
    rec.hardware_json = detect_hardware_json();
    rec.git_json = detect_git_json(impl_->project_root);
    rec.started_at_ms = now_ms();

    Stmt st;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO ml_runs (run_id, experiment, name, status, command, working_dir, "
            "code_snapshot, params_json, env_json, hardware_json, git_json, started_at_ms) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12);",
            -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    bind_s(st.s, 1, rec.run_id);
    bind_s(st.s, 2, rec.experiment);
    bind_s(st.s, 3, rec.name);
    bind_s(st.s, 4, to_string(rec.status));
    bind_s(st.s, 5, rec.command);
    bind_s(st.s, 6, rec.working_dir);
    bind_opt_h(st.s, 7, rec.code_snapshot);
    bind_s(st.s, 8, rec.params_json);
    bind_s(st.s, 9, rec.env_json);
    bind_s(st.s, 10, rec.hardware_json);
    bind_s(st.s, 11, rec.git_json);
    sqlite3_bind_int64(st.s, 12, rec.started_at_ms);

    if (sqlite3_step(st.s) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return rec;
}

core::Result<void> RunManager::set_run_params(
    std::string_view run_id, std::string_view params_json) {
    if (impl_->db == nullptr) return core::make_error(core::ErrorCode::DatabaseError, "DB not open");
    Stmt st;
    if (sqlite3_prepare_v2(impl_->db,
                           "UPDATE ml_runs SET params_json = ?1 WHERE run_id = ?2;", -1,
                           &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    bind_s(st.s, 1, params_json);
    bind_s(st.s, 2, run_id);
    if (sqlite3_step(st.s) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return core::ok();
}

core::Result<CheckpointRecord> RunManager::register_checkpoint(
    agent::WorkspaceAgent& agent,
    std::string_view run_id,
    std::int64_t step,
    const std::filesystem::path& file_path,
    double metric_value) {
    const auto val = CheckpointValidator::validate(file_path);
    if (!val.valid) {
        return core::make_error(core::ErrorCode::CorruptObject,
                                "Invalid checkpoint rejected: " + val.reason);
    }

    auto h_res = agent.objects().put_file(file_path);
    if (!h_res) return h_res.error();

    CheckpointRecord cp;
    cp.id = core::UuidV7::generate().to_string();
    cp.run_id = std::string(run_id);
    cp.step = step;
    cp.path = file_path.generic_string();
    cp.hash = h_res.value();
    cp.format = val.format;
    cp.size_bytes = val.size_bytes;
    cp.metric_value = metric_value;

    Stmt st;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO ml_checkpoints (id, run_id, step, path, hash, format, size_bytes, pinned, metric_value) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
            -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    const std::string h_s = cp.hash.prefixed();
    bind_s(st.s, 1, cp.id);
    bind_s(st.s, 2, cp.run_id);
    sqlite3_bind_int64(st.s, 3, cp.step);
    bind_s(st.s, 4, cp.path);
    bind_s(st.s, 5, h_s);
    bind_s(st.s, 6, format_to_str(cp.format));
    sqlite3_bind_int64(st.s, 7, static_cast<sqlite3_int64>(cp.size_bytes));
    sqlite3_bind_int(st.s, 8, cp.pinned ? 1 : 0);
    sqlite3_bind_double(st.s, 9, cp.metric_value);

    if (sqlite3_step(st.s) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return cp;
}

core::Result<RunRecord> RunManager::finish_run(agent::WorkspaceAgent& agent,
                                               std::string_view run_id,
                                               RunStatus status,
                                               int exit_code,
                                               std::string_view stdout_text,
                                               std::string_view stderr_text) {
    auto existing = get_run(run_id);
    if (!existing || !existing.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Run not found");
    }
    auto rec = *existing.value();

    if (!stdout_text.empty()) {
        auto h = agent.objects().put_bytes(
            std::as_bytes(std::span{stdout_text.data(), stdout_text.size()}));
        if (h) rec.stdout_hash = h.value();
    }
    if (!stderr_text.empty()) {
        auto h = agent.objects().put_bytes(
            std::as_bytes(std::span{stderr_text.data(), stderr_text.size()}));
        if (h) rec.stderr_hash = h.value();
    }

    rec.status = status;
    rec.exit_code = exit_code;
    rec.finished_at_ms = now_ms();

    // Create immutable final seal object
    const std::string seal_json = nlohmann::json{
        {"schema", 1},
        {"run_id", rec.run_id},
        {"status", to_string(rec.status)},
        {"exit_code", rec.exit_code},
        {"code_snapshot", rec.code_snapshot ? rec.code_snapshot->prefixed() : ""},
        {"stdout_hash", rec.stdout_hash ? rec.stdout_hash->prefixed() : ""},
        {"stderr_hash", rec.stderr_hash ? rec.stderr_hash->prefixed() : ""},
    }
                                      .dump();
    auto seal_h = agent.objects().put_bytes(
        std::as_bytes(std::span{seal_json.data(), seal_json.size()}));
    if (seal_h) rec.final_seal = seal_h.value();

    Stmt st;
    if (sqlite3_prepare_v2(
            impl_->db,
            "UPDATE ml_runs SET status = ?1, exit_code = ?2, finished_at_ms = ?3, "
            "stdout_hash = ?4, stderr_hash = ?5, final_seal = ?6 WHERE run_id = ?7;",
            -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    bind_s(st.s, 1, to_string(rec.status));
    sqlite3_bind_int(st.s, 2, rec.exit_code);
    sqlite3_bind_int64(st.s, 3, rec.finished_at_ms);
    bind_opt_h(st.s, 4, rec.stdout_hash);
    bind_opt_h(st.s, 5, rec.stderr_hash);
    bind_opt_h(st.s, 6, rec.final_seal);
    bind_s(st.s, 7, rec.run_id);

    if (sqlite3_step(st.s) != SQLITE_DONE) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    return rec;
}

core::Result<std::optional<RunRecord>> RunManager::get_run(std::string_view run_id) {
    if (impl_->db == nullptr) return core::make_error(core::ErrorCode::DatabaseError, "DB not open");
    Stmt st;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT run_id, experiment, name, status, command, working_dir, code_snapshot, "
            "final_seal, params_json, env_json, hardware_json, git_json, notes, tags_json, "
            "stdout_hash, stderr_hash, exit_code, started_at_ms, finished_at_ms, dropped_metrics "
            "FROM ml_runs WHERE run_id = ?1;",
            -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    bind_s(st.s, 1, run_id);
    const int rc = sqlite3_step(st.s);
    if (rc == SQLITE_DONE) return std::optional<RunRecord>{std::nullopt};
    if (rc != SQLITE_ROW) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }

    RunRecord r;
    r.run_id = col_s(st.s, 0);
    r.experiment = col_s(st.s, 1);
    r.name = col_s(st.s, 2);
    r.status = parse_run_status(col_s(st.s, 3));
    r.command = col_s(st.s, 4);
    r.working_dir = col_s(st.s, 5);
    r.code_snapshot = col_h(st.s, 6);
    r.final_seal = col_h(st.s, 7);
    r.params_json = col_s(st.s, 8);
    r.env_json = col_s(st.s, 9);
    r.hardware_json = col_s(st.s, 10);
    r.git_json = col_s(st.s, 11);
    r.notes = col_s(st.s, 12);
    r.tags_json = col_s(st.s, 13);
    r.stdout_hash = col_h(st.s, 14);
    r.stderr_hash = col_h(st.s, 15);
    r.exit_code = sqlite3_column_int(st.s, 16);
    r.started_at_ms = sqlite3_column_int64(st.s, 17);
    r.finished_at_ms = sqlite3_column_int64(st.s, 18);
    r.dropped_metrics = static_cast<std::uint64_t>(sqlite3_column_int64(st.s, 19));
    return std::optional<RunRecord>{std::move(r)};
}

core::Result<std::vector<RunRecord>> RunManager::list_runs(
    std::string_view experiment, std::size_t limit) {
    if (impl_->db == nullptr) return core::make_error(core::ErrorCode::DatabaseError, "DB not open");
    Stmt st;
    const char* sql =
        experiment.empty()
            ? "SELECT run_id, experiment, name, status, command, exit_code, started_at_ms, "
              "finished_at_ms, params_json, code_snapshot, final_seal, stdout_hash, stderr_hash "
              "FROM ml_runs ORDER BY started_at_ms DESC LIMIT ?1;"
            : "SELECT run_id, experiment, name, status, command, exit_code, started_at_ms, "
              "finished_at_ms, params_json, code_snapshot, final_seal, stdout_hash, stderr_hash "
              "FROM ml_runs WHERE experiment = ?2 ORDER BY started_at_ms DESC LIMIT ?1;";
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    sqlite3_bind_int64(st.s, 1, static_cast<sqlite3_int64>(limit));
    if (!experiment.empty()) bind_s(st.s, 2, experiment);

    std::vector<RunRecord> out;
    while (sqlite3_step(st.s) == SQLITE_ROW) {
        RunRecord r;
        r.run_id = col_s(st.s, 0);
        r.experiment = col_s(st.s, 1);
        r.name = col_s(st.s, 2);
        r.status = parse_run_status(col_s(st.s, 3));
        r.command = col_s(st.s, 4);
        r.exit_code = sqlite3_column_int(st.s, 5);
        r.started_at_ms = sqlite3_column_int64(st.s, 6);
        r.finished_at_ms = sqlite3_column_int64(st.s, 7);
        r.params_json = col_s(st.s, 8);
        r.code_snapshot = col_h(st.s, 9);
        r.final_seal = col_h(st.s, 10);
        r.stdout_hash = col_h(st.s, 11);
        r.stderr_hash = col_h(st.s, 12);
        out.push_back(std::move(r));
    }
    return out;
}

core::Result<std::vector<CheckpointRecord>> RunManager::list_checkpoints(std::string_view run_id) {
    if (impl_->db == nullptr) return core::make_error(core::ErrorCode::DatabaseError, "DB not open");
    Stmt st;
    if (sqlite3_prepare_v2(
            impl_->db,
            "SELECT id, step, path, hash, format, size_bytes, pinned, metric_value "
            "FROM ml_checkpoints WHERE run_id = ?1 ORDER BY step ASC;",
            -1, &st.s, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::DatabaseError, sqlite3_errmsg(impl_->db));
    }
    bind_s(st.s, 1, run_id);

    std::vector<CheckpointRecord> out;
    while (sqlite3_step(st.s) == SQLITE_ROW) {
        const std::string raw_hash = col_s(st.s, 3);
        CheckpointRecord cp;
        if (raw_hash.rfind("sha256:", 0) == 0) {
            cp.hash_algo = "sha256";
            cp.hash_hex = raw_hash.substr(7);
        } else {
            auto h = core::Blake3Hash::parse(raw_hash);
            if (!h) continue;
            cp.hash = h.value();
            cp.hash_algo = "blake3";
            cp.hash_hex = cp.hash.hex();
        }
        cp.id = col_s(st.s, 0);
        cp.run_id = std::string(run_id);
        cp.step = sqlite3_column_int64(st.s, 1);
        cp.path = col_s(st.s, 2);
        cp.format = parse_format(col_s(st.s, 4));
        cp.size_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(st.s, 5));
        cp.pinned = sqlite3_column_int(st.s, 6) != 0;
        cp.metric_value = sqlite3_column_double(st.s, 7);
        out.push_back(std::move(cp));
    }
    return out;
}

core::Result<std::vector<RunDiagnostic>> RunManager::diagnose_run(std::string_view run_id) {
    auto series_res = impl_->metrics.list_series(run_id);
    if (!series_res) return series_res.error();

    std::vector<RunDiagnostic> findings;
    for (const auto& sum : series_res.value()) {
        auto pts_res = impl_->metrics.read_series(run_id, sum.name);
        if (!pts_res) continue;
        const auto& pts = pts_res.value();

        bool has_nan_inf = false;
        for (const auto& pt : pts) {
            if (!std::isfinite(pt.value)) {
                has_nan_inf = true;
                break;
            }
        }
        if (has_nan_inf) {
            findings.push_back(RunDiagnostic{
                "critical",
                "nan_or_inf",
                "Non-finite value detected in series '" + sum.name + "'",
                "Lower learning rate or enable gradient clipping.",
            });
        }

        // Divergence check on loss-like series
        if (sum.name.find("loss") != std::string::npos && pts.size() >= 4 &&
            std::isfinite(pts.front().value) && std::isfinite(pts.back().value) &&
            pts.front().value > 0.0 && pts.back().value > pts.front().value * 5.0) {
            findings.push_back(RunDiagnostic{
                "warning",
                "loss_divergence",
                "Series '" + sum.name + "' increased >5x from start",
                "Inspect learning rate warmup or data normalization.",
            });
        }
    }
    return findings;
}

core::Result<HealthReport> RunManager::health_check(agent::WorkspaceAgent& agent, bool fix) {
    HealthReport rep;
    auto db_ok = agent.db().integrity_check();
    if (db_ok) {
        rep.checks.push_back("meta.db integrity: ok");
    } else {
        rep.healthy = false;
        rep.warnings.push_back("meta.db integrity failed: " + db_ok.error().message);
    }

    // Check leftover tmp files
    std::error_code ec;
    const auto tmp_dir = impl_->zwirl_dir / "tmp";
    if (std::filesystem::exists(tmp_dir, ec)) {
        for (const auto& f : std::filesystem::directory_iterator(tmp_dir, ec)) {
            if (f.is_regular_file(ec)) {
                if (fix && std::filesystem::remove(f.path(), ec)) {
                    ++rep.removed_tmp_files;
                } else {
                    rep.warnings.push_back("Leftover temp file: " + f.path().filename().string());
                }
            }
        }
    }

    // Check / repair any torn metric segments
    if (std::filesystem::exists(impl_->zwirl_dir / "metrics", ec)) {
        for (const auto& run_dir :
             std::filesystem::directory_iterator(impl_->zwirl_dir / "metrics", ec)) {
            if (!run_dir.is_directory(ec)) continue;
            for (const auto& seg : std::filesystem::directory_iterator(run_dir.path(), ec)) {
                if (seg.path().extension() != ".seg") continue;
                if (fix) {
                    auto trunc = impl_->metrics.repair_series_file(seg.path());
                    if (trunc && trunc.value() > 0) ++rep.repaired_segments;
                } else {
                    const auto fsize = std::filesystem::file_size(seg.path(), ec);
                    auto pts = impl_->metrics.read_series_file(seg.path());
                    const std::uint64_t valid_bytes =
                        pts ? static_cast<std::uint64_t>(pts.value().size()) * 28ULL : 0ULL;
                    if (!ec && valid_bytes < fsize) {
                        rep.healthy = false;
                        rep.warnings.push_back("Torn or corrupt metric segment: " +
                                               seg.path().filename().string());
                    }
                }
            }
        }
    }

    rep.checks.push_back("metrics store: ok");
    return rep;
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring quote_win_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}
#endif

core::Result<RunRecord> execute_ml_run(agent::WorkspaceAgent& agent,
                                       RunManager& runs,
                                       const std::vector<std::string>& command_args,
                                       std::string experiment,
                                       std::string name,
                                       std::filesystem::path working_dir) {
    if (command_args.empty()) {
        return core::make_error(core::ErrorCode::InvalidArgument, "No command provided");
    }
    const std::filesystem::path effective_cwd =
        working_dir.empty() ? agent.project_root() : working_dir;

    std::string full_cmd;
    for (std::size_t i = 0; i < command_args.size(); ++i) {
        if (i > 0) full_cmd.push_back(' ');
        full_cmd += command_args[i];
    }

    auto start_res = runs.start_run(agent, full_cmd, std::move(experiment), std::move(name));
    if (!start_res) return start_res.error();
    const auto run = start_res.value();

    const auto zwirl_dir = agent.project_root() / ".zwirl";
    const auto log_path = zwirl_dir / "runs" / run.run_id / "output.log";
    std::error_code ec;
    std::filesystem::create_directories(log_path.parent_path(), ec);
    std::ofstream log_file(log_path, std::ios::binary | std::ios::trunc);

    std::string captured_out;
    int exit_code = 1;
    bool spawned = false;

    g_run_signal.store(0, std::memory_order_relaxed);
    auto prev_sigint = std::signal(SIGINT, handle_run_signal);
    auto prev_sigterm = std::signal(SIGTERM, handle_run_signal);
#ifndef _WIN32
    auto prev_sighup = std::signal(SIGHUP, handle_run_signal);
#endif

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmdline;
        for (std::size_t i = 0; i < command_args.size(); ++i) {
            if (i > 0) cmdline.push_back(L' ');
            cmdline += quote_win_arg(utf8_to_wide(command_args[i]));
        }

        SetEnvironmentVariableW(L"ZWIRL_RUN_ID", utf8_to_wide(run.run_id).c_str());
        SetEnvironmentVariableW(L"ZWIRL_DIR", utf8_to_wide(zwirl_dir.string()).c_str());

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = write_pipe;
        si.hStdError = write_pipe;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

        PROCESS_INFORMATION pi{};
        const std::wstring cwd_w = utf8_to_wide(effective_cwd.string());
        if (CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, 0, nullptr,
                           cwd_w.c_str(), &si, &pi)) {
            spawned = true;
            g_win_child_proc.store(pi.hProcess, std::memory_order_release);
            CloseHandle(write_pipe);
            write_pipe = nullptr;

            std::array<char, 4096> buf{};
            DWORD bytes_read = 0;
            while (ReadFile(read_pipe, buf.data(), static_cast<DWORD>(buf.size()),
                            &bytes_read, nullptr) &&
                   bytes_read > 0) {
                std::cout.write(buf.data(), bytes_read);
                std::cout.flush();
                if (log_file.is_open()) {
                    log_file.write(buf.data(), bytes_read);
                    log_file.flush();
                }
                append_capped(captured_out, buf.data(), bytes_read);
            }
            WaitForSingleObject(pi.hProcess, INFINITE);
            g_win_child_proc.store(nullptr, std::memory_order_release);
            DWORD win_rc = 1;
            if (GetExitCodeProcess(pi.hProcess, &win_rc)) {
                exit_code = static_cast<int>(win_rc);
            }
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        } else {
            CloseHandle(write_pipe);
            exit_code = 127;
        }
        CloseHandle(read_pipe);
    }
#else
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) == 0) {
        const pid_t pid = ::fork();
        if (pid == 0) {
            (void)::setpgid(0, 0);
            ::close(pipefd[0]);
            ::dup2(pipefd[1], STDOUT_FILENO);
            ::dup2(pipefd[1], STDERR_FILENO);
            ::close(pipefd[1]);
            if (::chdir(effective_cwd.c_str()) != 0) {
                _exit(127);
            }
            ::setenv("ZWIRL_RUN_ID", run.run_id.c_str(), 1);
            ::setenv("ZWIRL_DIR", zwirl_dir.c_str(), 1);
            std::vector<char*> argv_exec;
            argv_exec.reserve(command_args.size() + 1);
            for (const auto& a : command_args) {
                argv_exec.push_back(const_cast<char*>(a.c_str()));
            }
            argv_exec.push_back(nullptr);
            ::execvp(argv_exec[0], argv_exec.data());
            _exit(127);
        } else if (pid > 0) {
            spawned = true;
            g_posix_child_pgid.store(pid, std::memory_order_release);
            ::close(pipefd[1]);
            std::array<char, 4096> buf{};
            ssize_t n = 0;
            while ((n = ::read(pipefd[0], buf.data(), buf.size())) > 0) {
                const auto u = static_cast<std::size_t>(n);
                std::cout.write(buf.data(), static_cast<std::streamsize>(u));
                std::cout.flush();
                if (log_file.is_open()) {
                    log_file.write(buf.data(), static_cast<std::streamsize>(u));
                    log_file.flush();
                }
                append_capped(captured_out, buf.data(), u);
            }
            ::close(pipefd[0]);
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            g_posix_child_pgid.store(0, std::memory_order_release);
            if (WIFEXITED(status)) {
                exit_code = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                exit_code = 128 + WTERMSIG(status);
            }
        } else {
            ::close(pipefd[0]);
            ::close(pipefd[1]);
        }
    }
#endif

    std::signal(SIGINT, prev_sigint);
    std::signal(SIGTERM, prev_sigterm);
#ifndef _WIN32
    std::signal(SIGHUP, prev_sighup);
#endif

    if (!spawned) {
        return runs.finish_run(agent, run.run_id, RunStatus::Failed, exit_code, captured_out,
                               "Failed to spawn command: " + command_args[0]);
    }
    const int sig_rcvd = g_run_signal.load(std::memory_order_relaxed);
    const RunStatus st = (sig_rcvd != 0)
                             ? RunStatus::Preempted
                             : ((exit_code == 0) ? RunStatus::Finished : RunStatus::Failed);
    return runs.finish_run(agent, run.run_id, st, exit_code, captured_out, "");
}

}  // namespace zwirl::ml
