#include "zwirl/ml/job_queue.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace zwirl::ml {

namespace {

std::atomic<std::uint64_t> g_job_seq{0};

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

std::int64_t current_pid() {
#ifdef _WIN32
    return static_cast<std::int64_t>(::_getpid());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

bool is_pid_alive(std::int64_t pid) {
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return false;
    DWORD code = 0;
    const BOOL ok = ::GetExitCodeProcess(h, &code);
    ::CloseHandle(h);
    return ok && code == STILL_ACTIVE;
#else
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno != ESRCH;
#endif
}

void terminate_process_tree(std::int64_t pid) {
    if (pid <= 0) return;
#ifdef _WIN32
    HANDLE h = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h) {
        ::TerminateProcess(h, 1);
        ::WaitForSingleObject(h, 1000);
        ::CloseHandle(h);
    }
#else
    const pid_t p = static_cast<pid_t>(pid);
    (void)::kill(-p, SIGTERM);
    (void)::kill(p, SIGTERM);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    if (is_pid_alive(pid)) {
        (void)::kill(-p, SIGKILL);
        (void)::kill(p, SIGKILL);
    }
#endif
}

std::string generate_job_id() {
    auto seq = g_job_seq.fetch_add(1, std::memory_order_relaxed);
    std::ostringstream oss;
    oss << "job-" << now_ms() << "-" << seq;
    return oss.str();
}

std::string col_text(sqlite3_stmt* stmt, int idx) {
    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
    return p ? std::string(p) : std::string{};
}

JobRecord row_to_job(sqlite3_stmt* stmt) {
    JobRecord j;
    j.job_id = col_text(stmt, 0);
    j.command = col_text(stmt, 1);
    j.name = col_text(stmt, 2);
    j.priority = sqlite3_column_int(stmt, 3);
    j.gpus_required = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 4));
    j.cpus_required = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 5));
    j.memory_mb_required = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 6));
    j.after_job_id = col_text(stmt, 7);
    j.every_sec = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 8));
    j.max_retries = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 9));
    j.retry_count = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 10));
    j.status = job_status_from_string(col_text(stmt, 11));
    j.assigned_gpus = col_text(stmt, 12);
    j.run_id = col_text(stmt, 13);
    j.exit_code = sqlite3_column_int(stmt, 14);
    j.last_error = col_text(stmt, 15);
    j.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 16));
    j.started_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 17));
    j.finished_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 18));
    j.next_run_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 19));
    const std::string args_json = col_text(stmt, 20);
    if (!args_json.empty()) {
        auto arr = nlohmann::json::parse(args_json, nullptr, false);
        if (arr.is_array()) {
            for (const auto& item : arr) {
                if (item.is_string()) j.command_args.push_back(item.get<std::string>());
            }
        }
    }
    j.use_shell = sqlite3_column_int(stmt, 21) != 0;
    j.worker_pid = sqlite3_column_int64(stmt, 22);
    j.child_pid = sqlite3_column_int64(stmt, 23);
    j.heartbeat_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 24));
    return j;
}

constexpr const char* kSelectJobCols =
    "SELECT job_id, command, name, priority, gpus_required, cpus_required, memory_mb_required, "
    "after_job_id, every_sec, max_retries, retry_count, status, assigned_gpus, run_id, "
    "exit_code, last_error, created_at_ms, started_at_ms, finished_at_ms, next_run_at_ms, "
    "command_args_json, use_shell, worker_pid, child_pid, heartbeat_ms ";

}  // namespace

std::string job_status_to_string(JobStatus s) {
    switch (s) {
        case JobStatus::Queued: return "queued";
        case JobStatus::Blocked: return "blocked";
        case JobStatus::Running: return "running";
        case JobStatus::Succeeded: return "succeeded";
        case JobStatus::Failed: return "failed";
        case JobStatus::Cancelled: return "cancelled";
    }
    return "queued";
}

JobStatus job_status_from_string(const std::string& s) {
    if (s == "blocked") return JobStatus::Blocked;
    if (s == "running") return JobStatus::Running;
    if (s == "succeeded") return JobStatus::Succeeded;
    if (s == "failed") return JobStatus::Failed;
    if (s == "cancelled") return JobStatus::Cancelled;
    return JobStatus::Queued;
}

JobQueue::~JobQueue() { close(); }

core::Result<void> JobQueue::open(const std::filesystem::path& zwirl_dir) {
    close();
    zwirl_dir_ = zwirl_dir;
    std::error_code ec;
    std::filesystem::create_directories(zwirl_dir_, ec);
    const auto db_path = (zwirl_dir_ / "ml.db").string();
    if (sqlite3_open_v2(db_path.c_str(), &db_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        std::string err = db_ ? sqlite3_errmsg(db_) : "sqlite open failed";
        close();
        return core::Error{core::ErrorCode::IoError, err};
    }
    sqlite3_exec(db_, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA busy_timeout=15000;", nullptr, nullptr, nullptr);
    return ensure_schema();
}

void JobQueue::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> JobQueue::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_jobs (
            job_id TEXT PRIMARY KEY,
            command TEXT NOT NULL,
            name TEXT NOT NULL,
            priority INTEGER NOT NULL,
            gpus_required INTEGER NOT NULL,
            cpus_required INTEGER NOT NULL,
            memory_mb_required INTEGER NOT NULL,
            after_job_id TEXT NOT NULL,
            every_sec INTEGER NOT NULL,
            max_retries INTEGER NOT NULL,
            retry_count INTEGER NOT NULL,
            status TEXT NOT NULL,
            assigned_gpus TEXT NOT NULL,
            run_id TEXT NOT NULL,
            exit_code INTEGER NOT NULL,
            last_error TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL,
            started_at_ms INTEGER NOT NULL,
            finished_at_ms INTEGER NOT NULL,
            next_run_at_ms INTEGER NOT NULL,
            command_args_json TEXT NOT NULL DEFAULT '[]',
            use_shell INTEGER NOT NULL DEFAULT 0,
            worker_pid INTEGER NOT NULL DEFAULT 0,
            child_pid INTEGER NOT NULL DEFAULT 0,
            heartbeat_ms INTEGER NOT NULL DEFAULT 0
        );
    )SQL";
    char* errmsg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg) != SQLITE_OK) {
        std::string msg = errmsg ? errmsg : "schema error";
        sqlite3_free(errmsg);
        return core::Error{core::ErrorCode::IoError, msg};
    }
    // Migrate pre-0.2.2 databases safely (ignoring "duplicate column name").
    sqlite3_exec(db_, "ALTER TABLE ml_jobs ADD COLUMN command_args_json TEXT NOT NULL DEFAULT '[]';",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "ALTER TABLE ml_jobs ADD COLUMN use_shell INTEGER NOT NULL DEFAULT 0;",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "ALTER TABLE ml_jobs ADD COLUMN worker_pid INTEGER NOT NULL DEFAULT 0;",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "ALTER TABLE ml_jobs ADD COLUMN child_pid INTEGER NOT NULL DEFAULT 0;",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "ALTER TABLE ml_jobs ADD COLUMN heartbeat_ms INTEGER NOT NULL DEFAULT 0;",
                 nullptr, nullptr, nullptr);
    return {};
}

core::Result<JobRecord> JobQueue::submit(const JobSubmitRequest& req) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "JobQueue not open"};
    }
    if (req.command.empty() && req.command_args.empty()) {
        return core::Error{core::ErrorCode::InvalidArgument, "Job command required"};
    }
    JobRecord job;
    job.job_id = generate_job_id();
    job.command_args = req.command_args;
    job.use_shell = req.use_shell;
    if (!req.command.empty()) {
        job.command = req.command;
    } else {
        for (std::size_t i = 0; i < req.command_args.size(); ++i) {
            if (i > 0) job.command += ' ';
            job.command += req.command_args[i];
        }
    }
    job.name = req.name.empty() ? job.job_id : req.name;
    job.priority = req.priority;
    job.gpus_required = req.gpus_required;
    job.cpus_required = req.cpus_required;
    job.memory_mb_required = req.memory_mb_required;
    job.after_job_id = req.after_job_id;
    job.every_sec = req.every_sec;
    job.max_retries = req.max_retries;
    job.status = JobStatus::Queued;
    job.created_at_ms = now_ms();
    job.next_run_at_ms = job.created_at_ms;

    const std::string args_json = nlohmann::json(job.command_args).dump();

    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_jobs "
        "(job_id, command, name, priority, gpus_required, cpus_required, memory_mb_required, "
        "after_job_id, every_sec, max_retries, retry_count, status, assigned_gpus, run_id, "
        "exit_code, last_error, created_at_ms, started_at_ms, finished_at_ms, next_run_at_ms, "
        "command_args_json, use_shell, worker_pid, child_pid, heartbeat_ms) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,0,'queued','','',0,'',?11,0,0,?12,?13,?14,0,0,0);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_text(stmt, 1, job.job_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, job.command.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, job.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, job.priority);
    sqlite3_bind_int(stmt, 5, static_cast<int>(job.gpus_required));
    sqlite3_bind_int(stmt, 6, static_cast<int>(job.cpus_required));
    sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(job.memory_mb_required));
    sqlite3_bind_text(stmt, 8, job.after_job_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 9, static_cast<sqlite3_int64>(job.every_sec));
    sqlite3_bind_int(stmt, 10, static_cast<int>(job.max_retries));
    sqlite3_bind_int64(stmt, 11, static_cast<sqlite3_int64>(job.created_at_ms));
    sqlite3_bind_int64(stmt, 12, static_cast<sqlite3_int64>(job.next_run_at_ms));
    sqlite3_bind_text(stmt, 13, args_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 14, job.use_shell ? 1 : 0);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_finalize(stmt);
    return job;
}

core::Result<JobRecord> JobQueue::get_job(const std::string& job_id) const {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "JobQueue not open"};
    }
    sqlite3_stmt* stmt = nullptr;
    const std::string q = std::string(kSelectJobCols) + "FROM ml_jobs WHERE job_id=?1;";
    if (sqlite3_prepare_v2(db_, q.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_text(stmt, 1, job_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::NotFound, "Job not found: " + job_id};
    }
    JobRecord j = row_to_job(stmt);
    sqlite3_finalize(stmt);
    return j;
}

core::Result<std::vector<JobRecord>> JobQueue::list_jobs() const {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "JobQueue not open"};
    }
    sqlite3_stmt* stmt = nullptr;
    const std::string q =
        std::string(kSelectJobCols) + "FROM ml_jobs ORDER BY priority DESC, created_at_ms ASC;";
    if (sqlite3_prepare_v2(db_, q.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    std::vector<JobRecord> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        out.push_back(row_to_job(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<void> JobQueue::cancel_job(const std::string& job_id) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "JobQueue not open"};
    }
    auto cur = get_job(job_id);
    if (!cur.ok()) return cur.error();

    sqlite3_stmt* stmt = nullptr;
    const char* up =
        "UPDATE ml_jobs SET status='cancelled', finished_at_ms=?1 "
        "WHERE job_id=?2 AND status IN ('queued','blocked','running');";
    if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(now_ms()));
    sqlite3_bind_text(stmt, 2, job_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_finalize(stmt);
    if (sqlite3_changes(db_) == 0) {
        return core::Error{core::ErrorCode::NotFound, "Job not found or already finished: " + job_id};
    }
    // Q2: signal and terminate any running child process/group.
    if (cur.value().child_pid > 0) {
        terminate_process_tree(cur.value().child_pid);
    } else if (cur.value().worker_pid > 0 && cur.value().worker_pid != current_pid()) {
        terminate_process_tree(cur.value().worker_pid);
    }
    return {};
}

core::Result<std::optional<JobRecord>> JobQueue::schedule_next(ResourcePool& pool,
                                                               std::uint64_t now_override_ms) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "JobQueue not open"};
    }
    const std::uint64_t now = (now_override_ms > 0) ? now_override_ms : now_ms();
    const std::int64_t self_pid = current_pid();

    for (int attempt = 0; attempt < 25; ++attempt) {
        const int beg_rc = sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
        if (beg_rc == SQLITE_BUSY || beg_rc == SQLITE_LOCKED) {
            sqlite3_sleep(10 + attempt * 5);
            continue;
        }
        if (beg_rc != SQLITE_OK) {
            return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
        }

        auto jobs_res = list_jobs();
        if (!jobs_res.ok()) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            return jobs_res.error();
        }

        // Q4: Reclaim stale running jobs whose worker process is no longer alive.
        for (auto& j : jobs_res.value()) {
            if (j.status == JobStatus::Running && j.worker_pid > 0 &&
                j.worker_pid != self_pid && !is_pid_alive(j.worker_pid)) {
                sqlite3_stmt* rstmt = nullptr;
                const char* rq =
                    "UPDATE ml_jobs SET status='failed', finished_at_ms=?1, "
                    "last_error='Worker process died unexpectedly' "
                    "WHERE job_id=?2 AND status='running';";
                if (sqlite3_prepare_v2(db_, rq, -1, &rstmt, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(rstmt, 1, static_cast<sqlite3_int64>(now));
                    sqlite3_bind_text(rstmt, 2, j.job_id.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(rstmt);
                    sqlite3_finalize(rstmt);
                }
                j.status = JobStatus::Failed;
            }
        }

        for (auto& j : jobs_res.value()) {
            if (j.status != JobStatus::Queued) continue;
            if (j.next_run_at_ms > now) continue;
            if (!j.after_job_id.empty()) {
                auto dep = get_job(j.after_job_id);
                if (!dep.ok()) {
                    continue;
                }
                const auto ds = dep.value().status;
                if (ds == JobStatus::Failed || ds == JobStatus::Cancelled ||
                    ds == JobStatus::Blocked) {
                    // Q5: Mark dependent job as blocked with a clear reason.
                    const std::string reason =
                        "Blocked: dependency " + j.after_job_id + " " + job_status_to_string(ds);
                    sqlite3_stmt* bstmt = nullptr;
                    if (sqlite3_prepare_v2(
                            db_,
                            "UPDATE ml_jobs SET status='blocked', last_error=?1 "
                            "WHERE job_id=?2 AND status='queued';",
                            -1, &bstmt, nullptr) == SQLITE_OK) {
                        sqlite3_bind_text(bstmt, 1, reason.c_str(), -1, SQLITE_TRANSIENT);
                        sqlite3_bind_text(bstmt, 2, j.job_id.c_str(), -1, SQLITE_TRANSIENT);
                        sqlite3_step(bstmt);
                        sqlite3_finalize(bstmt);
                    }
                    continue;
                }
                if (ds != JobStatus::Succeeded) {
                    continue;
                }
            }
            if (j.gpus_required > pool.available_gpus.size() ||
                j.cpus_required > pool.available_cpus ||
                j.memory_mb_required > pool.available_memory_mb) {
                continue;
            }

            std::ostringstream gpu_oss;
            for (std::uint32_t i = 0; i < j.gpus_required; ++i) {
                if (i > 0) gpu_oss << ",";
                gpu_oss << pool.available_gpus.front();
                pool.available_gpus.erase(pool.available_gpus.begin());
            }
            pool.available_cpus -= j.cpus_required;
            pool.available_memory_mb -= j.memory_mb_required;

            j.status = JobStatus::Running;
            j.assigned_gpus = gpu_oss.str();
            j.started_at_ms = now;
            j.worker_pid = self_pid;
            j.heartbeat_ms = now;

            sqlite3_stmt* stmt = nullptr;
            const char* up =
                "UPDATE ml_jobs SET status='running', assigned_gpus=?1, started_at_ms=?2, "
                "worker_pid=?3, heartbeat_ms=?4 WHERE job_id=?5 AND status='queued';";
            if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
                std::string err = sqlite3_errmsg(db_);
                sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
                return core::Error{core::ErrorCode::IoError, std::move(err)};
            }
            sqlite3_bind_text(stmt, 1, j.assigned_gpus.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(j.started_at_ms));
            sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(j.worker_pid));
            sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(j.heartbeat_ms));
            sqlite3_bind_text(stmt, 5, j.job_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                std::string err = sqlite3_errmsg(db_);
                sqlite3_finalize(stmt);
                sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
                return core::Error{core::ErrorCode::IoError, std::move(err)};
            }
            const int changed = sqlite3_changes(db_);
            sqlite3_finalize(stmt);
            if (changed == 1) {
                sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
                return std::optional<JobRecord>{j};
            }
        }

        sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
        return std::optional<JobRecord>{std::nullopt};
    }

    return core::Error{core::ErrorCode::IoError, "JobQueue lock contention exceeded retries"};
}

core::Result<JobRecord> JobQueue::complete_job(const std::string& job_id,
                                               int exit_code,
                                               std::uint64_t runtime_ms,
                                               bool preempted,
                                               bool oom,
                                               const std::string& error_msg,
                                               const std::string& run_id) {
    auto job_res = get_job(job_id);
    if (!job_res.ok()) return job_res.error();
    JobRecord j = job_res.value();

    // Q2: Never overwrite a cancelled job with a later result.
    if (j.status == JobStatus::Cancelled) {
        return j;
    }

    const auto ts = now_ms();
    j.exit_code = exit_code;
    j.last_error = error_msg;
    if (!run_id.empty()) j.run_id = run_id;

    bool should_retry = false;
    if (exit_code == 0) {
        j.status = JobStatus::Succeeded;
        j.finished_at_ms = ts;
    } else {
        bool fast_deterministic = (runtime_ms < 2000 && !preempted && !oom);
        if (!fast_deterministic && (preempted || oom) && j.retry_count < j.max_retries) {
            should_retry = true;
            j.retry_count += 1;
            j.status = JobStatus::Queued;
            j.next_run_at_ms = ts;
        } else {
            j.status = JobStatus::Failed;
            j.finished_at_ms = ts;
        }
    }

    {
        sqlite3_stmt* stmt = nullptr;
        const char* up =
            "UPDATE ml_jobs SET status=?1, retry_count=?2, exit_code=?3, last_error=?4, "
            "run_id=?5, finished_at_ms=?6, next_run_at_ms=?7 "
            "WHERE job_id=?8 AND status!='cancelled';";
        if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
        }
        std::string st = job_status_to_string(j.status);
        sqlite3_bind_text(stmt, 1, st.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, static_cast<int>(j.retry_count));
        sqlite3_bind_int(stmt, 3, j.exit_code);
        sqlite3_bind_text(stmt, 4, j.last_error.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, j.run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(j.finished_at_ms));
        sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(j.next_run_at_ms));
        sqlite3_bind_text(stmt, 8, j.job_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
        }
        const int changed = sqlite3_changes(db_);
        sqlite3_finalize(stmt);
        if (changed == 0) {
            auto latest = get_job(job_id);
            if (latest.ok()) return latest.value();
        }
    }

    if (!should_retry && j.status == JobStatus::Succeeded && j.every_sec > 0) {
        JobSubmitRequest next_req;
        next_req.command = j.command;
        next_req.command_args = j.command_args;
        next_req.use_shell = j.use_shell;
        next_req.name = j.name;
        next_req.priority = j.priority;
        next_req.gpus_required = j.gpus_required;
        next_req.cpus_required = j.cpus_required;
        next_req.memory_mb_required = j.memory_mb_required;
        next_req.every_sec = j.every_sec;
        next_req.max_retries = j.max_retries;
        auto next_res = submit(next_req);
        if (next_res.ok()) {
            sqlite3_stmt* stmt = nullptr;
            const char* up = "UPDATE ml_jobs SET next_run_at_ms=?1 WHERE job_id=?2;";
            if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(
                    stmt, 1, static_cast<sqlite3_int64>(ts + j.every_sec * 1000));
                sqlite3_bind_text(stmt, 2, next_res.value().job_id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
    }

    return j;
}

core::Result<std::optional<JobRecord>> JobQueue::run_next_blocking(
    agent::WorkspaceAgent& agent, RunManager& mgr, ResourcePool& pool) {
    auto sched = schedule_next(pool);
    if (!sched.ok()) return sched.error();
    if (!sched.value().has_value()) {
        return std::optional<JobRecord>{std::nullopt};
    }
    JobRecord job = *sched.value();
    const auto t0 = now_ms();
    std::vector<std::string> cmd_args;
    if (job.use_shell) {
#ifdef _WIN32
        cmd_args = {"cmd.exe", "/C", job.command};
#else
        cmd_args = {"sh", "-c", job.command};
#endif
    } else if (!job.command_args.empty()) {
        cmd_args = job.command_args;
    } else {
        std::istringstream iss(job.command);
        std::string tok;
        while (iss >> tok) cmd_args.push_back(std::move(tok));
    }
    auto run_res = execute_ml_run(agent, mgr, cmd_args, "queue", job.name);
    const auto runtime_ms = now_ms() - t0;

    if (!job.assigned_gpus.empty()) {
        std::istringstream iss(job.assigned_gpus);
        std::string tok;
        while (std::getline(iss, tok, ',')) {
            if (!tok.empty()) pool.available_gpus.push_back(std::stoi(tok));
        }
    }
    pool.available_cpus += job.cpus_required;
    pool.available_memory_mb += job.memory_mb_required;

    if (!run_res.ok()) {
        auto comp = complete_job(job.job_id, 1, runtime_ms, false, false, run_res.error().message);
        if (!comp.ok()) return comp.error();
        return std::optional<JobRecord>{comp.value()};
    }
    auto comp = complete_job(job.job_id, run_res.value().exit_code, runtime_ms, false, false, "",
                             run_res.value().run_id);
    if (!comp.ok()) return comp.error();
    return std::optional<JobRecord>{comp.value()};
}

}  // namespace zwirl::ml
