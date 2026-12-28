#include "zwirl/ml/diagnostics.hpp"

#include <chrono>
#include <cmath>
#include <sqlite3.h>

namespace zwirl::ml {

namespace {

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

}  // namespace

DiagnosticsEngine::~DiagnosticsEngine() { close(); }

core::Result<void> DiagnosticsEngine::open(const std::filesystem::path& zwirl_dir) {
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

void DiagnosticsEngine::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> DiagnosticsEngine::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_diagnostics (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            severity TEXT NOT NULL,
            code TEXT NOT NULL,
            message TEXT NOT NULL,
            suggestion TEXT NOT NULL,
            recorded_at_ms INTEGER NOT NULL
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

core::Result<std::vector<RunDiagnostic>> DiagnosticsEngine::analyze_and_store(
    RunManager& mgr,
    const std::string& run_id,
    const DiagnosticConfig& cfg,
    AlertManager* alerts) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DiagnosticsEngine not open");
    }
    auto run_res = mgr.get_run(run_id);
    if (!run_res.ok()) return run_res.error();
    if (!run_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Run not found: " + run_id);
    }
    const auto& run = *run_res.value();

    std::vector<RunDiagnostic> findings;
    auto series_res = mgr.metrics().list_series(run_id);
    if (series_res.ok()) {
        for (const auto& s : series_res.value()) {
            if (alerts != nullptr) {
                AlertEvalContext mctx;
                mctx.run_id = run_id;
                mctx.status = std::string(to_string(run.status));
                mctx.metric_key = s.name;
                mctx.metric_value = s.last_val;
                mctx.has_metric = true;
                (void)alerts->evaluate_and_enqueue(mctx);
            }
            auto pts_res = mgr.metrics().read_series(run_id, s.name);
            if (!pts_res.ok()) continue;
            const auto& pts = pts_res.value();
            if (pts.empty()) continue;

            bool has_nan = false;
            double best_val = std::numeric_limits<double>::infinity();
            double max_abs = 0.0;
            for (const auto& p : pts) {
                if (!std::isfinite(p.value)) {
                    has_nan = true;
                } else {
                    best_val = std::min(best_val, p.value);
                    max_abs = std::max(max_abs, std::abs(p.value));
                }
            }
            if (has_nan) {
                findings.push_back({"critical", "NAN_INF_METRIC",
                                    "Series '" + s.name + "' contains NaN or Inf values",
                                    "Lower learning rate or enable gradient clipping"});
            }
            if (s.name.find("loss") != std::string::npos && std::isfinite(best_val) &&
                std::isfinite(s.last_val)) {
                const bool diverged =
                    (best_val > 0.0 && s.last_val > best_val * cfg.divergence_factor) ||
                    (best_val <= 0.0 &&
                     s.last_val >
                         best_val + std::max(10.0, std::abs(best_val) * cfg.divergence_factor));
                if (diverged) {
                    findings.push_back({"critical", "LOSS_DIVERGENCE",
                                        "Loss series '" + s.name + "' diverged from best " +
                                            std::to_string(best_val),
                                        "Check learning rate warmup and weight decay"});
                }
            }
            if (s.name.find("grad") != std::string::npos && max_abs > cfg.grad_norm_threshold) {
                findings.push_back({"warning", "GRADIENT_EXPLOSION",
                                    "Gradient series '" + s.name + "' exceeded threshold",
                                    "Apply gradient norm clipping"});
            }
            if (pts.size() >= cfg.plateau_window) {
                double min_w = pts[pts.size() - cfg.plateau_window].value;
                double max_w = min_w;
                for (std::size_t i = pts.size() - cfg.plateau_window; i < pts.size(); ++i) {
                    min_w = std::min(min_w, pts[i].value);
                    max_w = std::max(max_w, pts[i].value);
                }
                if (std::isfinite(min_w) && std::isfinite(max_w) &&
                    (max_w - min_w) <= cfg.plateau_epsilon) {
                    findings.push_back({"info", "METRIC_PLATEAU",
                                        "Series '" + s.name + "' plateaued over last " +
                                            std::to_string(cfg.plateau_window) + " points",
                                        "Consider learning rate decay or early stopping"});
                }
            }
        }
    }

    if (run.dropped_metrics > 0) {
        findings.push_back({"warning", "DROPPED_METRICS",
                            "Run dropped " + std::to_string(run.dropped_metrics) + " metrics",
                            "Reduce metric logging frequency or use async IPC"});
    }

    if (cfg.warn_missing_checkpoint && run.status == RunStatus::Finished) {
        auto ckpts = mgr.list_checkpoints(run_id);
        if (ckpts.ok() && ckpts.value().empty()) {
            findings.push_back({"warning", "NO_CHECKPOINTS",
                                "Finished run has no registered checkpoints",
                                "Call zwirl.save_state() at evaluation intervals"});
        }
    }

    // Replace stored diagnostics for this run_id.
    {
        sqlite3_stmt* dstmt = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM ml_diagnostics WHERE run_id=?1;",
                               -1, &dstmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(dstmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(dstmt);
            sqlite3_finalize(dstmt);
        }
    }

    const auto ts = now_ms();
    for (const auto& f : findings) {
        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT INTO ml_diagnostics (run_id, severity, code, message, suggestion, recorded_at_ms) "
            "VALUES (?1,?2,?3,?4,?5,?6);";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, f.severity.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, f.code.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, f.message.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, f.suggestion.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(ts));
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
        if (alerts != nullptr) {
            AlertEvalContext actx;
            actx.run_id = run_id;
            actx.status = std::string(to_string(run.status));
            actx.diagnostic_severity = f.severity;
            (void)alerts->evaluate_and_enqueue(actx);
        }
    }

    if (alerts != nullptr && findings.empty()) {
        AlertEvalContext actx;
        actx.run_id = run_id;
        actx.status = std::string(to_string(run.status));
        (void)alerts->evaluate_and_enqueue(actx);
    }

    if (alerts != nullptr) {
        (void)alerts->deliver_pending(AlertManager::default_transport);
    }

    return findings;
}

core::Result<std::vector<RunDiagnostic>> DiagnosticsEngine::get_stored(
    const std::string& run_id) const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DiagnosticsEngine not open");
    }
    sqlite3_stmt* stmt = nullptr;
    const char* q =
        "SELECT severity, code, message, suggestion FROM ml_diagnostics WHERE run_id=?1 ORDER BY id ASC;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    std::vector<RunDiagnostic> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        RunDiagnostic d;
        d.severity = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        d.code = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        d.message = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        d.suggestion = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        out.push_back(std::move(d));
    }
    sqlite3_finalize(stmt);
    return out;
}

}  // namespace zwirl::ml
