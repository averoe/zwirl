#include "zwirl/ml/importers.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sstream>

namespace zwirl::ml {

namespace {

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

std::string trim(std::string s) {
    auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream in(p);
    if (!in.is_open()) return "";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::map<std::string, std::string> parse_simple_kv_yaml(const std::filesystem::path& p) {
    std::map<std::string, std::string> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = trim(line.substr(0, colon));
        std::string v = trim(line.substr(colon + 1));
        if (!v.empty() && ((v.front() == '"' && v.back() == '"') ||
                           (v.front() == '\'' && v.back() == '\''))) {
            v = v.substr(1, v.size() - 2);
        }
        if (!k.empty()) out[k] = v;
    }
    return out;
}

struct ImportedMetricSeries {
    std::string key;
    std::vector<MetricPoint> points;
};

struct ImportedRunSpec {
    std::string source_id;
    std::string experiment{"imported"};
    std::string name;
    std::string command{"imported"};
    std::map<std::string, std::string> params;
    std::vector<ImportedMetricSeries> metrics;
};

// Minimal TFRecord + protobuf wire parser for TensorBoard `events.out.tfevents.*` scalar summaries.
bool read_varint(const std::string& buf, std::size_t& pos, std::uint64_t& val) {
    val = 0;
    int shift = 0;
    while (pos < buf.size() && shift < 64) {
        auto b = static_cast<std::uint8_t>(buf[pos++]);
        val |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) return true;
        shift += 7;
    }
    return false;
}

void parse_tb_summary(const std::string& msg,
                      std::int64_t step,
                      std::map<std::string, std::vector<MetricPoint>>& out_metrics) {
    std::size_t pos = 0;
    while (pos < msg.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(msg, pos, tag)) break;
        std::uint64_t field = tag >> 3;
        std::uint64_t wire = tag & 7u;
        if (field == 1 && wire == 2) {  // Summary.value
            std::uint64_t len = 0;
            if (!read_varint(msg, pos, len) || pos + len > msg.size()) break;
            std::string vmsg = msg.substr(pos, len);
            pos += len;

            std::string mtag;
            double simple_val = 0.0;
            bool has_val = false;
            std::size_t vp = 0;
            while (vp < vmsg.size()) {
                std::uint64_t vtag = 0;
                if (!read_varint(vmsg, vp, vtag)) break;
                std::uint64_t vf = vtag >> 3;
                std::uint64_t vw = vtag & 7u;
                if (vf == 1 && vw == 2) {  // tag string
                    std::uint64_t slen = 0;
                    if (!read_varint(vmsg, vp, slen) || vp + slen > vmsg.size()) break;
                    mtag = vmsg.substr(vp, slen);
                    vp += slen;
                } else if (vf == 2 && vw == 5) {  // float simple_value (fixed32)
                    if (vp + 4 > vmsg.size()) break;
                    float f = 0.0f;
                    std::memcpy(&f, vmsg.data() + vp, 4);
                    vp += 4;
                    simple_val = static_cast<double>(f);
                    has_val = true;
                } else if (vw == 0) {
                    std::uint64_t dummy = 0;
                    if (!read_varint(vmsg, vp, dummy)) break;
                } else if (vw == 1) {
                    vp += 8;
                } else if (vw == 2) {
                    std::uint64_t slen = 0;
                    if (!read_varint(vmsg, vp, slen)) break;
                    vp += slen;
                } else if (vw == 5) {
                    vp += 4;
                } else {
                    break;
                }
            }
            if (!mtag.empty() && has_val) {
                out_metrics[mtag].push_back({step, 0, simple_val});
            }
        } else if (wire == 0) {
            std::uint64_t dummy = 0;
            if (!read_varint(msg, pos, dummy)) break;
        } else if (wire == 1) {
            pos += 8;
        } else if (wire == 2) {
            std::uint64_t len = 0;
            if (!read_varint(msg, pos, len)) break;
            pos += len;
        } else if (wire == 5) {
            pos += 4;
        } else {
            break;
        }
    }
}

void parse_tb_event(const std::string& rec,
                    std::map<std::string, std::vector<MetricPoint>>& out_metrics) {
    std::int64_t step = 0;
    std::string summary_msg;
    std::size_t pos = 0;
    while (pos < rec.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(rec, pos, tag)) break;
        std::uint64_t field = tag >> 3;
        std::uint64_t wire = tag & 7u;
        if (field == 2 && wire == 0) {  // step
            std::uint64_t sv = 0;
            if (!read_varint(rec, pos, sv)) break;
            step = static_cast<std::int64_t>(sv);
        } else if (field == 5 && wire == 2) {  // summary
            std::uint64_t len = 0;
            if (!read_varint(rec, pos, len) || pos + len > rec.size()) break;
            summary_msg = rec.substr(pos, len);
            pos += len;
        } else if (wire == 0) {
            std::uint64_t dummy = 0;
            if (!read_varint(rec, pos, dummy)) break;
        } else if (wire == 1) {
            pos += 8;
        } else if (wire == 2) {
            std::uint64_t len = 0;
            if (!read_varint(rec, pos, len)) break;
            pos += len;
        } else if (wire == 5) {
            pos += 4;
        } else {
            break;
        }
    }
    if (!summary_msg.empty()) {
        parse_tb_summary(summary_msg, step, out_metrics);
    }
}

std::vector<ImportedRunSpec> scan_mlflow(const std::filesystem::path& root) {
    std::vector<ImportedRunSpec> out;
    std::error_code ec;
    for (const auto& exp_dir : std::filesystem::directory_iterator(root, ec)) {
        if (!exp_dir.is_directory()) continue;
        for (const auto& run_dir : std::filesystem::directory_iterator(exp_dir.path(), ec)) {
            if (!run_dir.is_directory()) continue;
            auto meta_path = run_dir.path() / "meta.yaml";
            if (!std::filesystem::exists(meta_path)) continue;
            auto meta = parse_simple_kv_yaml(meta_path);
            ImportedRunSpec spec;
            spec.source_id = meta.count("run_uuid") ? meta["run_uuid"]
                                                    : run_dir.path().filename().string();
            spec.name = meta.count("run_name") ? meta["run_name"] : spec.source_id;
            spec.experiment = "mlflow-" + exp_dir.path().filename().string();

            auto params_dir = run_dir.path() / "params";
            for (const auto& pf : std::filesystem::directory_iterator(params_dir, ec)) {
                if (pf.is_regular_file()) {
                    spec.params[pf.path().filename().string()] = trim(read_text_file(pf.path()));
                }
            }
            auto metrics_dir = run_dir.path() / "metrics";
            for (const auto& mf : std::filesystem::directory_iterator(metrics_dir, ec)) {
                if (!mf.is_regular_file()) continue;
                ImportedMetricSeries ms;
                ms.key = mf.path().filename().string();
                std::ifstream in(mf.path());
                std::string line;
                while (std::getline(in, line)) {
                    std::istringstream iss(line);
                    std::int64_t ts = 0, step = 0;
                    double val = 0.0;
                    if (iss >> ts >> val >> step) {
                        ms.points.push_back({step, ts, val});
                    }
                }
                if (!ms.points.empty()) spec.metrics.push_back(std::move(ms));
            }
            out.push_back(std::move(spec));
        }
    }
    return out;
}

std::vector<ImportedRunSpec> scan_dvc(const std::filesystem::path& root) {
    std::vector<ImportedRunSpec> out;
    ImportedRunSpec spec;
    spec.experiment = "dvc";
    spec.name = "dvc-workspace";
    auto lock_txt = read_text_file(root / "dvc.lock");
    auto params_map = parse_simple_kv_yaml(root / "params.yaml");
    spec.params = params_map;
    std::string metrics_txt = read_text_file(root / "metrics.json");
    if (!metrics_txt.empty()) {
        try {
            auto mj = nlohmann::json::parse(metrics_txt);
            if (mj.is_object()) {
                for (auto it = mj.begin(); it != mj.end(); ++it) {
                    if (it.value().is_number()) {
                        spec.metrics.push_back({it.key(), {{0, 0, it.value().get<double>()}}});
                    }
                }
            }
        } catch (...) {
        }
    }
    if (!lock_txt.empty() || !spec.params.empty() || !spec.metrics.empty()) {
        spec.source_id = "dvc:" + root.filename().string() + ":" +
                           std::to_string(std::hash<std::string>{}(lock_txt + metrics_txt));
        out.push_back(std::move(spec));
    }
    return out;
}

core::Result<std::vector<ImportedRunSpec>> scan_tensorboard(const std::filesystem::path& root) {
    std::vector<ImportedRunSpec> out;
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    if (std::filesystem::is_regular_file(root, ec)) {
        files.push_back(root);
    } else {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
            if (!entry.is_regular_file()) continue;
            std::string fname = entry.path().filename().string();
            if (fname.find("tfevents") != std::string::npos) {
                files.push_back(entry.path());
            }
        }
    }

    for (const auto& fpath : files) {
        std::ifstream in(fpath, std::ios::binary);
        if (!in.is_open()) {
            return core::make_error(core::ErrorCode::IoError,
                                    "Unreadable TensorBoard file: " + fpath.string());
        }
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (bytes.empty()) continue;
        std::map<std::string, std::vector<MetricPoint>> m_map;
        std::size_t pos = 0;
        bool truncated = false;
        while (pos + 12 <= bytes.size()) {
            std::uint64_t len = 0;
            std::memcpy(&len, bytes.data() + pos, 8);
            pos += 12;  // 8-byte len + 4-byte len_crc
            if (pos + len + 4 > bytes.size()) {
                truncated = true;
                break;
            }
            std::string payload = bytes.substr(pos, len);
            pos += len + 4;  // payload + 4-byte data_crc
            parse_tb_event(payload, m_map);
        }
        if (truncated || (pos < bytes.size()) || m_map.empty()) {
            return core::make_error(core::ErrorCode::CorruptObject,
                                    "Corrupt or unreadable TensorBoard event file: " +
                                        fpath.string());
        }
        ImportedRunSpec spec;
        spec.source_id = "tb:" + fpath.filename().string();
        spec.experiment = "tensorboard";
        spec.name = fpath.parent_path().filename().string();
        for (auto& [k, pts] : m_map) {
            spec.metrics.push_back({k, std::move(pts)});
        }
        out.push_back(std::move(spec));
    }
    return out;
}

std::vector<ImportedRunSpec> scan_wandb(const std::filesystem::path& root) {
    std::vector<ImportedRunSpec> out;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
        if (!entry.is_directory()) continue;
        std::string dname = entry.path().filename().string();
        if (dname.rfind("run-", 0) != 0 && dname.rfind("offline-run-", 0) != 0) continue;
        auto files_dir = entry.path() / "files";
        if (!std::filesystem::exists(files_dir)) files_dir = entry.path();

        ImportedRunSpec spec;
        spec.source_id = dname;
        spec.experiment = "wandb";
        spec.name = dname;

        auto cfg_path = files_dir / "config.yaml";
        if (std::filesystem::exists(cfg_path)) {
            spec.params = parse_simple_kv_yaml(cfg_path);
        }

        std::map<std::string, std::vector<MetricPoint>> m_map;
        auto hist_path = files_dir / "wandb-history.jsonl";
        if (std::filesystem::exists(hist_path)) {
            std::ifstream in(hist_path);
            std::string line;
            std::int64_t row_step = 0;
            while (std::getline(in, line)) {
                try {
                    auto j = nlohmann::json::parse(line);
                    std::int64_t step = j.value("_step", row_step++);
                    for (auto it = j.begin(); it != j.end(); ++it) {
                        if (!it.key().empty() && it.key()[0] == '_') continue;
                        if (it.value().is_number()) {
                            m_map[it.key()].push_back({step, 0, it.value().get<double>()});
                        }
                    }
                } catch (...) {
                }
            }
        }
        for (auto& [k, pts] : m_map) {
            spec.metrics.push_back({k, std::move(pts)});
        }
        out.push_back(std::move(spec));
    }
    return out;
}

std::vector<ImportedRunSpec> scan_csv(const std::filesystem::path& csv_file) {
    std::vector<ImportedRunSpec> out;
    std::ifstream in(csv_file);
    std::string hdr_line;
    if (!std::getline(in, hdr_line)) return out;
    std::vector<std::string> headers;
    {
        std::istringstream iss(hdr_line);
        std::string col;
        while (std::getline(iss, col, ',')) headers.push_back(trim(col));
    }
    std::string line;
    std::size_t row_idx = 0;
    while (std::getline(in, line)) {
        if (trim(line).empty()) continue;
        std::vector<std::string> vals;
        std::istringstream iss(line);
        std::string v;
        while (std::getline(iss, v, ',')) vals.push_back(trim(v));
        ImportedRunSpec spec;
        spec.experiment = "csv";
        spec.source_id = "csv-row-" + std::to_string(row_idx++);
        spec.name = spec.source_id;
        for (std::size_t i = 0; i < headers.size() && i < vals.size(); ++i) {
            if (headers[i] == "run_id" && !vals[i].empty()) {
                spec.source_id = vals[i];
                spec.name = vals[i];
                continue;
            }
            char* end = nullptr;
            double d = std::strtod(vals[i].c_str(), &end);
            if (!vals[i].empty() && end != vals[i].c_str() && *end == '\0') {
                spec.metrics.push_back({headers[i], {{0, 0, d}}});
            } else {
                spec.params[headers[i]] = vals[i];
            }
        }
        out.push_back(std::move(spec));
    }
    return out;
}

}  // namespace

std::string import_source_to_string(ImportSource s) {
    switch (s) {
        case ImportSource::Mlflow: return "mlflow";
        case ImportSource::Dvc: return "dvc";
        case ImportSource::TensorBoard: return "tensorboard";
        case ImportSource::Wandb: return "wandb";
        case ImportSource::Csv: return "csv";
    }
    return "mlflow";
}

ImportSource import_source_from_string(const std::string& s) {
    if (s == "dvc") return ImportSource::Dvc;
    if (s == "tensorboard" || s == "tb") return ImportSource::TensorBoard;
    if (s == "wandb") return ImportSource::Wandb;
    if (s == "csv") return ImportSource::Csv;
    return ImportSource::Mlflow;
}

ImporterEngine::~ImporterEngine() { close(); }

core::Result<void> ImporterEngine::open(const std::filesystem::path& zwirl_dir) {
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

void ImporterEngine::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> ImporterEngine::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_imports (
            source_kind TEXT NOT NULL,
            source_run_id TEXT NOT NULL,
            zwirl_run_id TEXT NOT NULL,
            imported_at_ms INTEGER NOT NULL,
            PRIMARY KEY (source_kind, source_run_id)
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

bool ImporterEngine::already_imported(const std::string& source_kind,
                                      const std::string& source_run_id) const {
    sqlite3_stmt* stmt = nullptr;
    const char* q = "SELECT 1 FROM ml_imports WHERE source_kind=?1 AND source_run_id=?2;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, source_kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, source_run_id.c_str(), -1, SQLITE_TRANSIENT);
    bool exists = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return exists;
}

void ImporterEngine::record_imported(const std::string& source_kind,
                                     const std::string& source_run_id,
                                     const std::string& zwirl_run_id) {
    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT OR IGNORE INTO ml_imports (source_kind, source_run_id, zwirl_run_id, imported_at_ms) "
        "VALUES (?1,?2,?3,?4);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, source_kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, source_run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, zwirl_run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(now_ms()));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

core::Result<ImportReport> ImporterEngine::import_from(agent::WorkspaceAgent& agent,
                                                       RunManager& mgr,
                                                       ImportSource source,
                                                       const std::filesystem::path& source_path,
                                                       bool dry_run) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "ImporterEngine not open");
    }
    if (!std::filesystem::exists(source_path)) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Import source not found: " + source_path.string());
    }

    std::vector<ImportedRunSpec> specs;
    switch (source) {
        case ImportSource::Mlflow: specs = scan_mlflow(source_path); break;
        case ImportSource::Dvc: specs = scan_dvc(source_path); break;
        case ImportSource::TensorBoard: {
            auto tb = scan_tensorboard(source_path);
            if (!tb) return tb.error();
            specs = std::move(tb.value());
            break;
        }
        case ImportSource::Wandb: specs = scan_wandb(source_path); break;
        case ImportSource::Csv: specs = scan_csv(source_path); break;
    }

    ImportReport report;
    report.source = source;
    report.dry_run = dry_run;
    report.runs_discovered = specs.size();

    const std::string src_kind = import_source_to_string(source);
    for (const auto& sp : specs) {
        if (already_imported(src_kind, sp.source_id)) {
            report.runs_skipped += 1;
            continue;
        }
        if (dry_run) {
            report.runs_imported += 1;
            report.params_imported += sp.params.size();
            for (const auto& m : sp.metrics) report.metrics_imported += m.points.size();
            continue;
        }

        nlohmann::json pj = sp.params;
        pj["_import_source"] = src_kind;
        pj["_import_id"] = sp.source_id;
        auto run_res = mgr.start_run(agent, sp.command, sp.experiment, sp.name, pj.dump());
        if (!run_res.ok()) {
            report.warnings.push_back("Failed to create run for " + sp.source_id + ": " +
                                      run_res.error().message);
            continue;
        }
        const std::string& rid = run_res.value().run_id;
        for (const auto& m : sp.metrics) {
            if (!m.points.empty()) {
                auto app = mgr.metrics().append(rid, m.key, m.points);
                if (app.ok()) report.metrics_imported += m.points.size();
            }
        }
        (void)mgr.finish_run(agent, rid, RunStatus::Finished, 0);
        record_imported(src_kind, sp.source_id, rid);

        report.runs_imported += 1;
        report.params_imported += sp.params.size();
        report.imported_run_ids.push_back(rid);
    }

    return report;
}

}  // namespace zwirl::ml
