#include "zwirl/ml/distributed.hpp"

#include <chrono>
#include <sqlite3.h>
#include <sstream>

#include "zwirl/core/hash.hpp"

namespace zwirl::ml {

namespace {

std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

std::string reduce_op_to_string(ReduceOp op) {
    return (op == ReduceOp::Sum) ? "sum" : "mean";
}

ReduceOp reduce_op_from_string(const std::string& s) {
    return (s == "sum") ? ReduceOp::Sum : ReduceOp::Mean;
}

DistributedCoordinator::~DistributedCoordinator() { close(); }

core::Result<void> DistributedCoordinator::open(const std::filesystem::path& zwirl_dir) {
    close();
    zwirl_dir_ = zwirl_dir;
    std::error_code ec;
    std::filesystem::create_directories(zwirl_dir_, ec);
    const auto db_path = (zwirl_dir_ / "ml.db").string();
    if (sqlite3_open_v2(db_path.c_str(), &db_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string err = db_ ? sqlite3_errmsg(db_) : "sqlite open failed";
        close();
        return core::make_error(core::ErrorCode::IoError, std::move(err));
    }
    sqlite3_exec(db_, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA busy_timeout=5000;", nullptr, nullptr, nullptr);
    return ensure_schema();
}

void DistributedCoordinator::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> DistributedCoordinator::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_dist_metrics (
            run_id TEXT NOT NULL,
            series TEXT NOT NULL,
            step INTEGER NOT NULL,
            rank INTEGER NOT NULL,
            value REAL NOT NULL,
            PRIMARY KEY (run_id, series, step, rank)
        );
        CREATE TABLE IF NOT EXISTS ml_dist_barriers (
            run_id TEXT NOT NULL,
            step INTEGER NOT NULL,
            rank INTEGER NOT NULL,
            digest TEXT NOT NULL,
            arrived_at_ms INTEGER NOT NULL,
            PRIMARY KEY (run_id, step, rank)
        );
    )SQL";
    char* errmsg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg) != SQLITE_OK) {
        std::string msg = errmsg ? errmsg : "schema error";
        sqlite3_free(errmsg);
        return core::make_error(core::ErrorCode::IoError, std::move(msg));
    }
    return {};
}

core::Result<ReducedMetricResult> DistributedCoordinator::report_rank_metric(
    MetricStore& metrics,
    const std::string& run_id,
    const std::string& series,
    std::int64_t step,
    std::uint32_t rank,
    std::uint32_t world_size,
    double value,
    ReduceOp op) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DistributedCoordinator not open");
    }
    if (world_size == 0) world_size = 1;

    {
        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT OR REPLACE INTO ml_dist_metrics (run_id, series, step, rank, value) "
            "VALUES (?1,?2,?3,?4,?5);";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, series.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 3, step);
        sqlite3_bind_int(stmt, 4, static_cast<int>(rank));
        sqlite3_bind_double(stmt, 5, value);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_finalize(stmt);
    }

    std::uint32_t count = 0;
    double sum = 0.0;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* q =
            "SELECT COUNT(*), COALESCE(SUM(value), 0.0) FROM ml_dist_metrics "
            "WHERE run_id=?1 AND series=?2 AND step=?3;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, series.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 3, step);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 0));
            sum = sqlite3_column_double(stmt, 1);
        }
        sqlite3_finalize(stmt);
    }

    ReducedMetricResult res;
    res.arrived_ranks = count;
    res.world_size = world_size;
    if (count >= world_size) {
        res.reduced_value =
            (op == ReduceOp::Sum) ? sum : (sum / static_cast<double>(count));
        std::vector<MetricPoint> pts = {{step, now_ms(), res.reduced_value}};
        auto app = metrics.append(run_id, series, pts);
        if (!app.ok()) return app.error();
        res.committed = true;
    }
    return res;
}

core::Result<BarrierStatus> DistributedCoordinator::arrive_checkpoint_barrier(
    const std::string& run_id,
    std::int64_t step,
    std::uint32_t rank,
    std::uint32_t world_size,
    const std::string& rank_ckpt_digest) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DistributedCoordinator not open");
    }
    if (world_size == 0) world_size = 1;

    {
        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT OR REPLACE INTO ml_dist_barriers (run_id, step, rank, digest, arrived_at_ms) "
            "VALUES (?1,?2,?3,?4,?5);";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, step);
        sqlite3_bind_int(stmt, 3, static_cast<int>(rank));
        sqlite3_bind_text(stmt, 4, rank_ckpt_digest.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 5, now_ms());
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_finalize(stmt);
    }

    BarrierStatus status;
    status.run_id = run_id;
    status.step = step;
    status.world_size = world_size;

    std::ostringstream mat;
    sqlite3_stmt* stmt = nullptr;
    const char* q =
        "SELECT rank, digest FROM ml_dist_barriers WHERE run_id=?1 AND step=?2 ORDER BY rank ASC;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, step);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int r = sqlite3_column_int(stmt, 0);
        const char* d = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        mat << r << ":" << (d ? d : "") << ";";
        status.arrived_ranks += 1;
    }
    sqlite3_finalize(stmt);

    if (status.arrived_ranks >= world_size) {
        status.released = true;
        status.coherent_digest = core::Blake3Hash::from_string(mat.str()).prefixed();
    }
    return status;
}

}  // namespace zwirl::ml
