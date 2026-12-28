#include "zwirl/ml/sweep.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace zwirl::ml {

namespace {

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

// Low-discrepancy Halton-like deterministic sampler per trial_index so restarts never duplicate.
double unit_sample(std::uint32_t index, std::uint32_t dim) {
    std::uint32_t base = 2 + dim * 2 + 1;  // odd primes/bases >= 3
    if (dim == 0) base = 2;
    double f = 1.0;
    double r = 0.0;
    std::uint32_t i = index + 1;
    while (i > 0) {
        f /= static_cast<double>(base);
        r += f * static_cast<double>(i % base);
        i /= base;
    }
    return r;
}

}  // namespace

SweepController::~SweepController() { close(); }

core::Result<void> SweepController::open(const std::filesystem::path& zwirl_dir) {
    close();
    zwirl_dir_ = zwirl_dir;
    std::error_code ec;
    std::filesystem::create_directories(zwirl_dir_, ec);
    const auto db_path = (zwirl_dir_ / "ml.db").string();
    if (sqlite3_open_v2(db_path.c_str(), &db_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        std::string err = db_ ? sqlite3_errmsg(db_) : "sqlite open failed";
        close();
        return core::make_error(core::ErrorCode::IoError, std::move(err));
    }
    sqlite3_exec(db_, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA busy_timeout=5000;", nullptr, nullptr, nullptr);
    return ensure_schema();
}

void SweepController::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> SweepController::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_sweeps (
            sweep_id TEXT PRIMARY KEY,
            metric_key TEXT NOT NULL,
            direction TEXT NOT NULL,
            space_json TEXT NOT NULL,
            max_trials INTEGER NOT NULL,
            created_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_sweep_trials (
            sweep_id TEXT NOT NULL,
            trial_index INTEGER NOT NULL,
            params_json TEXT NOT NULL,
            status TEXT NOT NULL,
            objective_value REAL NOT NULL,
            job_id TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL,
            finished_at_ms INTEGER NOT NULL,
            PRIMARY KEY (sweep_id, trial_index)
        );
        CREATE TABLE IF NOT EXISTS ml_sweep_intermediates (
            sweep_id TEXT NOT NULL,
            trial_index INTEGER NOT NULL,
            step INTEGER NOT NULL,
            value REAL NOT NULL,
            PRIMARY KEY (sweep_id, trial_index, step)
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

core::Result<void> SweepController::create_sweep(const std::string& sweep_id,
                                                 const std::string& metric_key,
                                                 const std::string& direction,
                                                 const std::vector<SweepParamSpec>& space,
                                                 std::uint32_t max_trials) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "SweepController not open");
    }
    if (direction != "min" && direction != "max") {
        return core::make_error(core::ErrorCode::InvalidArgument,
                                "Invalid sweep direction (expected 'min' or 'max'): " + direction);
    }
    if (space.empty()) {
        return core::make_error(core::ErrorCode::InvalidArgument,
                                "Sweep space must contain at least one parameter");
    }
    for (const auto& p : space) {
        if (p.name.empty()) {
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Sweep parameter missing 'name'");
        }
        if (p.type == "categorical") {
            if (p.choices.empty()) {
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Categorical parameter '" + p.name + "' has empty choices");
            }
        } else if (p.type == "float" || p.type == "int") {
            if (p.low > p.high) {
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Parameter '" + p.name + "' has low > high");
            }
        } else {
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Unknown parameter type '" + p.type + "' for '" + p.name + "'");
        }
    }
    nlohmann::json sj = nlohmann::json::array();
    for (const auto& p : space) {
        sj.push_back({{"name", p.name},
                      {"type", p.type},
                      {"low", p.low},
                      {"high", p.high},
                      {"choices", p.choices}});
    }
    std::string sj_str = sj.dump();
    {
        sqlite3_stmt* chk = nullptr;
        if (sqlite3_prepare_v2(
                db_, "SELECT metric_key, direction, space_json FROM ml_sweeps WHERE sweep_id=?1;",
                -1, &chk, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(chk, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(chk) == SQLITE_ROW) {
                const std::string ex_metric =
                    reinterpret_cast<const char*>(sqlite3_column_text(chk, 0));
                const std::string ex_dir =
                    reinterpret_cast<const char*>(sqlite3_column_text(chk, 1));
                const std::string ex_space =
                    reinterpret_cast<const char*>(sqlite3_column_text(chk, 2));
                sqlite3_finalize(chk);
                if (ex_metric != metric_key || ex_dir != direction || ex_space != sj_str) {
                    return core::make_error(
                        core::ErrorCode::InvalidArgument,
                        "Sweep '" + sweep_id + "' already exists with a different configuration");
                }
                return {};
            }
            sqlite3_finalize(chk);
        }
    }
    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT OR IGNORE INTO ml_sweeps (sweep_id, metric_key, direction, space_json, max_trials, created_at_ms) "
        "VALUES (?1,?2,?3,?4,?5,?6);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, metric_key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, direction.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, sj_str.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 5, static_cast<int>(max_trials));
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(now_ms()));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    return {};
}

core::Result<std::optional<SweepTrial>> SweepController::next_trial(const std::string& sweep_id,
                                                                    const std::string& job_id) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "SweepController not open");
    }
    std::uint32_t max_trials = 0;
    std::string space_str;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT max_trials, space_json FROM ml_sweeps WHERE sweep_id=?1;",
                               -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            return core::make_error(core::ErrorCode::NotFound, "Sweep not found: " + sweep_id);
        }
        max_trials = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 0));
        space_str = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        sqlite3_finalize(stmt);
    }

    std::uint32_t next_idx = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "SELECT COUNT(*) FROM ml_sweep_trials WHERE sweep_id=?1;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                next_idx = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
    }
    if (next_idx >= max_trials) {
        return std::optional<SweepTrial>{std::nullopt};
    }

    nlohmann::json params = nlohmann::json::object();
    try {
        auto arr = nlohmann::json::parse(space_str);
        std::uint32_t dim = 0;
        for (const auto& item : arr) {
            std::string name = item.value("name", "");
            std::string type = item.value("type", "float");
            double u = unit_sample(next_idx, dim++);
            if (type == "categorical" && item.contains("choices") &&
                !item["choices"].empty()) {
                auto& ch = item["choices"];
                std::size_t ci = static_cast<std::size_t>(u * static_cast<double>(ch.size()));
                if (ci >= ch.size()) ci = ch.size() - 1;
                params[name] = ch[ci];
            } else if (type == "int") {
                double lo = item.value("low", 0.0);
                double hi = item.value("high", 1.0);
                params[name] = static_cast<std::int64_t>(std::llround(lo + u * (hi - lo)));
            } else {
                double lo = item.value("low", 0.0);
                double hi = item.value("high", 1.0);
                params[name] = lo + u * (hi - lo);
            }
        }
    } catch (...) {
    }

    SweepTrial t;
    t.sweep_id = sweep_id;
    t.trial_index = next_idx;
    t.params_json = params.dump();
    t.status = "running";
    t.job_id = job_id;
    t.created_at_ms = now_ms();

    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_sweep_trials "
        "(sweep_id, trial_index, params_json, status, objective_value, job_id, created_at_ms, finished_at_ms) "
        "VALUES (?1,?2,?3,'running',0.0,?4,?5,0);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, t.sweep_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, static_cast<int>(t.trial_index));
    sqlite3_bind_text(stmt, 3, t.params_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, t.job_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(t.created_at_ms));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    return std::optional<SweepTrial>{t};
}

core::Result<bool> SweepController::report_intermediate(const std::string& sweep_id,
                                                        std::uint32_t trial_index,
                                                        std::uint64_t step,
                                                        double value) {
    {
        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT OR REPLACE INTO ml_sweep_intermediates (sweep_id, trial_index, step, value) "
            "VALUES (?1,?2,?3,?4);";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, static_cast<int>(trial_index));
        sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(step));
        sqlite3_bind_double(stmt, 4, value);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    std::string direction = "min";
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT direction FROM ml_sweeps WHERE sweep_id=?1;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                direction = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
    }

    std::vector<double> peer_vals;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* q =
            "SELECT value FROM ml_sweep_intermediates WHERE sweep_id=?1 AND step=?2 AND trial_index!=?3;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(step));
            sqlite3_bind_int(stmt, 3, static_cast<int>(trial_index));
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                peer_vals.push_back(sqlite3_column_double(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
    }

    if (peer_vals.size() < 2) return false;
    std::sort(peer_vals.begin(), peer_vals.end());
    double median = peer_vals[peer_vals.size() / 2];
    bool prune = (direction == "max") ? (value < median) : (value > median);
    if (prune) {
        (void)complete_trial(sweep_id, trial_index, value, "pruned");
    }
    return prune;
}

core::Result<void> SweepController::complete_trial(const std::string& sweep_id,
                                                   std::uint32_t trial_index,
                                                   double objective_value,
                                                   const std::string& status) {
    sqlite3_stmt* stmt = nullptr;
    const char* up =
        "UPDATE ml_sweep_trials SET status=?1, objective_value=?2, finished_at_ms=?3 "
        "WHERE sweep_id=?4 AND trial_index=?5;";
    if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt, 2, objective_value);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(now_ms()));
    sqlite3_bind_text(stmt, 4, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 5, static_cast<int>(trial_index));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    return {};
}

core::Result<std::vector<SweepTrial>> SweepController::list_trials(
    const std::string& sweep_id) const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "SweepController not open");
    }
    sqlite3_stmt* stmt = nullptr;
    const char* q =
        "SELECT sweep_id, trial_index, params_json, status, objective_value, job_id, created_at_ms, finished_at_ms "
        "FROM ml_sweep_trials WHERE sweep_id=?1 ORDER BY trial_index ASC;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
    std::vector<SweepTrial> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        SweepTrial t;
        t.sweep_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        t.trial_index = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 1));
        t.params_json = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        t.status = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        t.objective_value = sqlite3_column_double(stmt, 4);
        t.job_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        t.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 6));
        t.finished_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
        out.push_back(std::move(t));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<std::optional<SweepTrial>> SweepController::best_trial(
    const std::string& sweep_id) const {
    std::string direction = "min";
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT direction FROM ml_sweeps WHERE sweep_id=?1;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, sweep_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                direction = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
    }
    auto trials = list_trials(sweep_id);
    if (!trials.ok()) return trials.error();
    std::optional<SweepTrial> best;
    for (const auto& t : trials.value()) {
        if (t.status != "completed") continue;
        if (!best.has_value()) {
            best = t;
            continue;
        }
        bool better = (direction == "max") ? (t.objective_value > best->objective_value)
                                           : (t.objective_value < best->objective_value);
        if (better) best = t;
    }
    return best;
}

}  // namespace zwirl::ml
