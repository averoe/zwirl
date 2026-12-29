#include "zwirl/ml/results_table.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <set>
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

std::string to_lower(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool try_parse_double(const std::string& s, double& out) {
    std::string t = trim(s);
    if (t.empty()) {
        return false;
    }
    char* end = nullptr;
    out = std::strtod(t.c_str(), &end);
    return end != t.c_str() && *end == '\0' && std::isfinite(out);
}

std::string format_double(double v) {
    std::ostringstream oss;
    oss << std::setprecision(6) << v;
    return oss.str();
}

bool is_reserved_recorded_column(const std::string& col) {
    if (col == "run_id" || col == "name" || col == "status" || col == "duration_sec" ||
        col == "exit_code" || col == "snapshot_hash" || col == "command") {
        return true;
    }
    return col.rfind("params.", 0) == 0 || col.rfind("metrics.", 0) == 0;
}

std::string html_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string csv_escape(const std::string& raw) {
    std::string s = raw;
    if (!s.empty() && (s[0] == '=' || s[0] == '+' || s[0] == '-' || s[0] == '@')) {
        double dummy = 0.0;
        if (!(s[0] == '-' && try_parse_double(s, dummy))) {
            s.insert(s.begin(), '\'');
        }
    }
    bool needs_quote = s.find_first_of(",\"\r\n") != std::string::npos;
    if (!needs_quote) {
        return s;
    }
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::string markdown_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '|') out += "\\|";
        else if (c == '\r') continue;
        else if (c == '\n') out += " ";
        else out.push_back(c);
    }
    return out;
}

std::string latex_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\textbackslash{}"; break;
            case '{': out += "\\{"; break;
            case '}': out += "\\}"; break;
            case '$': out += "\\$"; break;
            case '~': out += "\\textasciitilde{}"; break;
            case '^': out += "\\textasciicircum{}"; break;
            case '_': out += "\\_"; break;
            case '%': out += "\\%"; break;
            case '&': out += "\\&"; break;
            case '#': out += "\\#"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::vector<std::vector<std::string>> parse_csv_rfc4180(const std::string& content) {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string cur;
    bool in_quotes = false;
    for (std::size_t i = 0; i < content.size(); ++i) {
        char c = content[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < content.size() && content[i + 1] == '"') {
                    cur.push_back('"');
                    ++i;
                } else {
                    in_quotes = false;
                }
            } else {
                cur.push_back(c);
            }
        } else {
            if (c == '"') {
                in_quotes = true;
            } else if (c == ',') {
                row.push_back(cur);
                cur.clear();
            } else if (c == '\r') {
                continue;
            } else if (c == '\n') {
                row.push_back(cur);
                cur.clear();
                rows.push_back(std::move(row));
                row.clear();
            } else {
                cur.push_back(c);
            }
        }
    }
    if (!cur.empty() || !row.empty()) {
        row.push_back(cur);
        rows.push_back(std::move(row));
    }
    return rows;
}

double student_t_95(std::size_t n) {
    // Two-tailed 95% t critical values for df = n - 1.
    static constexpr double kT95[] = {
        12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
        2.201,  2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086,
        2.080,  2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042,
    };
    if (n <= 1) return 0.0;
    const std::size_t df = n - 1;
    if (df <= 30) return kT95[df - 1];
    return 1.96;
}

bool eval_single_predicate(const TableRow& row, const std::string& pred) {
    std::string p = trim(pred);
    if (p.empty()) {
        return true;
    }
    const std::vector<std::string> ops = {"!=", ">=", "<=", "=", ">", "<"};
    std::string op;
    std::size_t pos = std::string::npos;
    for (const auto& candidate : ops) {
        auto found = p.find(candidate);
        if (found != std::string::npos) {
            op = candidate;
            pos = found;
            break;
        }
    }
    if (pos == std::string::npos) {
        auto it = row.cells.find(p);
        return it != row.cells.end() && !it->second.value.empty();
    }
    std::string lhs = trim(p.substr(0, pos));
    std::string rhs = trim(p.substr(pos + op.size()));
    if (rhs.size() >= 2 && ((rhs.front() == '"' && rhs.back() == '"') ||
                            (rhs.front() == '\'' && rhs.back() == '\''))) {
        rhs = rhs.substr(1, rhs.size() - 2);
    }

    auto it = row.cells.find(lhs);
    std::string actual = (it != row.cells.end()) ? it->second.value : "";

    double d_actual = 0.0;
    double d_rhs = 0.0;
    bool numeric = try_parse_double(actual, d_actual) && try_parse_double(rhs, d_rhs);
    if (op == "=") {
        return numeric ? (std::abs(d_actual - d_rhs) < 1e-12) : (actual == rhs);
    }
    if (op == "!=") {
        return numeric ? (std::abs(d_actual - d_rhs) >= 1e-12) : (actual != rhs);
    }
    if (!numeric) {
        return false;
    }
    if (op == ">") return d_actual > d_rhs;
    if (op == "<") return d_actual < d_rhs;
    if (op == ">=") return d_actual >= d_rhs;
    if (op == "<=") return d_actual <= d_rhs;
    return false;
}

bool eval_query(const TableRow& row, const std::string& query) {
    std::string q = trim(query);
    if (q.empty()) {
        return true;
    }
    std::string lower = to_lower(q);
    std::size_t start = 0;
    while (start < q.size()) {
        std::size_t next = lower.find(" and ", start);
        std::string part = (next == std::string::npos)
                               ? q.substr(start)
                               : q.substr(start, next - start);
        if (!eval_single_predicate(row, part)) {
            return false;
        }
        if (next == std::string::npos) {
            break;
        }
        start = next + 5;
    }
    return true;
}

std::optional<double> eval_arithmetic_expr(const TableRow& row, const std::string& expr) {
    std::string e = trim(expr);
    if (e.empty()) {
        return std::nullopt;
    }
    // Simple left-to-right + / - / * / / evaluator on column names or literals.
    // First split by '+' or '-', then '*' or '/'.
    auto eval_term = [&](const std::string& term) -> std::optional<double> {
        std::vector<std::string> factors;
        std::vector<char> ops;
        std::size_t cur_start = 0;
        for (std::size_t i = 0; i < term.size(); ++i) {
            if (term[i] == '*' || term[i] == '/') {
                factors.push_back(trim(term.substr(cur_start, i - cur_start)));
                ops.push_back(term[i]);
                cur_start = i + 1;
            }
        }
        factors.push_back(trim(term.substr(cur_start)));
        auto resolve_val = [&](const std::string& tok) -> std::optional<double> {
            double v = 0.0;
            if (try_parse_double(tok, v)) {
                return v;
            }
            auto it = row.cells.find(tok);
            if (it != row.cells.end() && try_parse_double(it->second.value, v)) {
                return v;
            }
            return std::nullopt;
        };
        auto acc = resolve_val(factors[0]);
        if (!acc.has_value()) {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < ops.size(); ++i) {
            auto rhs = resolve_val(factors[i + 1]);
            if (!rhs.has_value()) {
                return std::nullopt;
            }
            if (ops[i] == '*') {
                *acc *= *rhs;
            } else {
                if (std::abs(*rhs) < 1e-15) {
                    return std::nullopt;
                }
                *acc /= *rhs;
            }
        }
        return acc;
    };

    std::vector<std::string> terms;
    std::vector<char> ops;
    std::size_t cur_start = 0;
    for (std::size_t i = 0; i < e.size(); ++i) {
        if ((e[i] == '+' || e[i] == '-') && i > 0) {
            terms.push_back(trim(e.substr(cur_start, i - cur_start)));
            ops.push_back(e[i]);
            cur_start = i + 1;
        }
    }
    terms.push_back(trim(e.substr(cur_start)));
    auto acc = eval_term(terms[0]);
    if (!acc.has_value()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < ops.size(); ++i) {
        auto rhs = eval_term(terms[i + 1]);
        if (!rhs.has_value()) {
            return std::nullopt;
        }
        *acc = (ops[i] == '+') ? (*acc + *rhs) : (*acc - *rhs);
    }
    return acc;
}

}  // namespace

std::string cell_source_to_string(CellSource src) {
    switch (src) {
        case CellSource::Recorded: return "recorded";
        case CellSource::Manual: return "manual";
        case CellSource::Computed: return "computed";
        case CellSource::External: return "external";
        case CellSource::Imported: return "imported";
    }
    return "recorded";
}

CellSource cell_source_from_string(const std::string& s) {
    if (s == "manual") return CellSource::Manual;
    if (s == "computed") return CellSource::Computed;
    if (s == "external") return CellSource::External;
    if (s == "imported") return CellSource::Imported;
    return CellSource::Recorded;
}

ResultsTable::~ResultsTable() { close(); }

core::Result<void> ResultsTable::open(const std::filesystem::path& zwirl_dir) {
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
    sqlite3_exec(db_, "PRAGMA busy_timeout=5000;", nullptr, nullptr, nullptr);
    return ensure_schema();
}

void ResultsTable::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> ResultsTable::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_table_cells (
            run_id TEXT NOT NULL,
            column_name TEXT NOT NULL,
            value TEXT NOT NULL,
            source TEXT NOT NULL,
            updated_at_ms INTEGER NOT NULL,
            PRIMARY KEY (run_id, column_name)
        );
        CREATE TABLE IF NOT EXISTS ml_table_edits (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            column_name TEXT NOT NULL,
            old_value TEXT NOT NULL,
            new_value TEXT NOT NULL,
            source TEXT NOT NULL,
            note TEXT NOT NULL,
            edited_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_external_rows (
            row_id TEXT PRIMARY KEY,
            name TEXT NOT NULL,
            cells_json TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL
        );
    )SQL";
    char* errmsg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg) != SQLITE_OK) {
        std::string msg = errmsg ? errmsg : "schema error";
        sqlite3_free(errmsg);
        return core::Error{core::ErrorCode::IoError, msg};
    }
    return {};
}

core::Result<void> ResultsTable::set_manual_cell(const std::string& run_id,
                                                 const std::string& column,
                                                 const std::string& value,
                                                 CellSource source,
                                                 const std::string& note) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ResultsTable not open"};
    }
    if (run_id.empty() || column.empty()) {
        return core::Error{core::ErrorCode::InvalidArgument, "run_id and column required"};
    }
    if (is_reserved_recorded_column(column)) {
        return core::Error{core::ErrorCode::InvalidArgument,
                           "Cannot overwrite recorded column: " + column};
    }

    std::string old_val;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* q = "SELECT value FROM ml_table_cells WHERE run_id=?1 AND column_name=?2;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, column.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (txt != nullptr) old_val = txt;
            }
            sqlite3_finalize(stmt);
        }
    }

    const auto ts = now_ms();
    const std::string src_str = cell_source_to_string(source);

    {
        sqlite3_stmt* stmt = nullptr;
        const char* up =
            "INSERT INTO ml_table_cells (run_id, column_name, value, source, updated_at_ms) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(run_id, column_name) DO UPDATE SET "
            "value=excluded.value, source=excluded.source, updated_at_ms=excluded.updated_at_ms;";
        if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
        }
        sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, column.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, value.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, src_str.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(ts));
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
        }
        sqlite3_finalize(stmt);
    }

    {
        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT INTO ml_table_edits (run_id, column_name, old_value, new_value, source, note, edited_at_ms) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, column.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, old_val.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, value.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, src_str.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, note.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(ts));
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }
    return {};
}

core::Result<void> ResultsTable::add_external_row(const std::string& row_id,
                                                  const std::string& name,
                                                  const std::map<std::string, std::string>& cells) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ResultsTable not open"};
    }
    nlohmann::json j = cells;
    sqlite3_stmt* stmt = nullptr;
    const char* up =
        "INSERT INTO ml_external_rows (row_id, name, cells_json, created_at_ms) "
        "VALUES (?1, ?2, ?3, ?4) "
        "ON CONFLICT(row_id) DO UPDATE SET name=excluded.name, cells_json=excluded.cells_json;";
    if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    const std::string dumped = j.dump();
    sqlite3_bind_text(stmt, 1, row_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, dumped.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(now_ms()));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_finalize(stmt);
    return {};
}

core::Result<std::vector<TableEditRecord>> ResultsTable::get_edit_history(
    const std::string& run_id, const std::string& column) const {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ResultsTable not open"};
    }
    std::vector<TableEditRecord> out;
    std::string sql =
        "SELECT id, run_id, column_name, old_value, new_value, source, note, edited_at_ms "
        "FROM ml_table_edits WHERE run_id=?1 ";
    if (!column.empty()) {
        sql += "AND column_name=?2 ";
    }
    sql += "ORDER BY id ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    if (!column.empty()) {
        sqlite3_bind_text(stmt, 2, column.c_str(), -1, SQLITE_TRANSIENT);
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        TableEditRecord rec;
        rec.id = sqlite3_column_int64(stmt, 0);
        rec.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        rec.column = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        rec.old_value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        rec.new_value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        rec.source = cell_source_from_string(
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5)));
        rec.note = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        rec.edited_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
        out.push_back(std::move(rec));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<ResultsTableView> ResultsTable::build_table(
    RunManager& mgr,
    const std::string& query,
    const std::string& sort_by,
    bool descending,
    const std::map<std::string, std::string>& computed_cols,
    const std::vector<std::string>& visible_cols) const {
    auto runs_res = mgr.list_runs();
    if (!runs_res.ok()) {
        return runs_res.error();
    }

    // Load manual/imported cells per run_id.
    std::map<std::string, std::map<std::string, TableCell>> manual_map;
    if (db_ != nullptr) {
        sqlite3_stmt* stmt = nullptr;
        const char* q =
            "SELECT run_id, column_name, value, source, updated_at_ms FROM ml_table_cells;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                std::string rid = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                std::string col = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
                TableCell cell;
                cell.value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
                cell.source = cell_source_from_string(
                    reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)));
                cell.updated_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 4));
                manual_map[rid][col] = std::move(cell);
            }
            sqlite3_finalize(stmt);
        }
    }

    std::vector<TableRow> all_rows;
    std::set<std::string> discovered_cols = {"run_id", "name", "status", "duration_sec"};

    for (const auto& run : runs_res.value()) {
        TableRow row;
        row.run_id = run.run_id;
        row.name = run.name;
        row.status = std::string(to_string(run.status));
        if (run.finished_at_ms > run.started_at_ms) {
            row.duration_sec = static_cast<double>(run.finished_at_ms - run.started_at_ms) / 1000.0;
        }
        const auto started_u = static_cast<std::uint64_t>(std::max<std::int64_t>(0, run.started_at_ms));
        const auto finished_u = static_cast<std::uint64_t>(std::max<std::int64_t>(0, run.finished_at_ms));
        row.cells["run_id"] = {run.run_id, CellSource::Recorded, started_u};
        row.cells["name"] = {run.name, CellSource::Recorded, started_u};
        row.cells["status"] = {row.status, CellSource::Recorded, finished_u};
        row.cells["duration_sec"] = {format_double(row.duration_sec), CellSource::Recorded,
                                     finished_u};

        if (!run.params_json.empty()) {
            try {
                auto pj = nlohmann::json::parse(run.params_json);
                if (pj.is_object()) {
                    for (auto it = pj.begin(); it != pj.end(); ++it) {
                        std::string col = "params." + it.key();
                        std::string val = it.value().is_string() ? it.value().get<std::string>()
                                                                 : it.value().dump();
                        row.cells[col] = {val, CellSource::Recorded, started_u};
                        discovered_cols.insert(col);
                    }
                }
            } catch (...) {
            }
        }

        auto summaries = mgr.metrics().list_series(run.run_id);
        if (summaries.ok()) {
            for (const auto& s : summaries.value()) {
                std::string c_last = "metrics." + s.name + ".last";
                std::string c_min = "metrics." + s.name + ".min";
                std::string c_max = "metrics." + s.name + ".max";
                row.cells[c_last] = {format_double(s.last_val), CellSource::Recorded,
                                     finished_u};
                row.cells[c_min] = {format_double(s.min_val), CellSource::Recorded,
                                    finished_u};
                row.cells[c_max] = {format_double(s.max_val), CellSource::Recorded,
                                    finished_u};
                discovered_cols.insert(c_last);
                discovered_cols.insert(c_min);
                discovered_cols.insert(c_max);
            }
        }

        auto mit = manual_map.find(run.run_id);
        if (mit != manual_map.end()) {
            for (const auto& [col, cell] : mit->second) {
                if (row.cells.find(col) == row.cells.end()) {
                    row.cells[col] = cell;
                    discovered_cols.insert(col);
                }
            }
        }

        for (const auto& [cname, expr] : computed_cols) {
            auto val = eval_arithmetic_expr(row, expr);
            if (val.has_value()) {
                row.cells[cname] = {format_double(*val), CellSource::Computed, now_ms()};
                discovered_cols.insert(cname);
            }
        }

        all_rows.push_back(std::move(row));
    }

    // External baseline rows.
    if (db_ != nullptr) {
        sqlite3_stmt* stmt = nullptr;
        const char* q = "SELECT row_id, name, cells_json, created_at_ms FROM ml_external_rows;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                TableRow row;
                row.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                row.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
                row.status = "external";
                row.is_external = true;
                auto ts = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 3));
                row.cells["run_id"] = {row.run_id, CellSource::External, ts};
                row.cells["name"] = {row.name, CellSource::External, ts};
                row.cells["status"] = {"external", CellSource::External, ts};
                try {
                    auto j = nlohmann::json::parse(
                        reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2)));
                    if (j.is_object()) {
                        for (auto it = j.begin(); it != j.end(); ++it) {
                            std::string val = it.value().is_string()
                                                  ? it.value().get<std::string>()
                                                  : it.value().dump();
                            row.cells[it.key()] = {val, CellSource::External, ts};
                            discovered_cols.insert(it.key());
                        }
                    }
                } catch (...) {
                }
                all_rows.push_back(std::move(row));
            }
            sqlite3_finalize(stmt);
        }
    }

    if (!trim(query).empty()) {
        std::string q = trim(query);
        std::string lower = to_lower(q);
        std::size_t start = 0;
        const std::vector<std::string> ops = {">=", "<=", "!=", "=", ">", "<"};
        while (start < q.size()) {
            std::size_t next = lower.find(" and ", start);
            std::string part = trim((next == std::string::npos)
                                        ? q.substr(start)
                                        : q.substr(start, next - start));
            if (part.empty()) {
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Invalid empty predicate in --query");
            }
            std::string op;
            std::size_t pos = std::string::npos;
            for (const auto& candidate : ops) {
                auto found = part.find(candidate);
                if (found != std::string::npos) {
                    op = candidate;
                    pos = found;
                    break;
                }
            }
            if (pos == std::string::npos) {
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Invalid --query syntax '" + part +
                                            "' (expected column <op> value with =,!=,>,<,>=,<=)");
            }
            std::string lhs = trim(part.substr(0, pos));
            std::string rhs = trim(part.substr(pos + op.size()));
            if (lhs.empty() || rhs.empty()) {
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Invalid --query predicate '" + part + "'");
            }
            if (!all_rows.empty() && discovered_cols.find(lhs) == discovered_cols.end()) {
                std::string valid;
                for (const auto& c : discovered_cols) {
                    if (!valid.empty()) valid += ", ";
                    valid += c;
                }
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Unknown --query column '" + lhs +
                                            "' (valid columns: " + valid + ")");
            }
            if (next == std::string::npos) break;
            start = next + 5;
        }
    }

    ResultsTableView view;
    for (auto& r : all_rows) {
        if (eval_query(r, query)) {
            view.rows.push_back(std::move(r));
        }
    }

    if (!sort_by.empty()) {
        std::sort(view.rows.begin(), view.rows.end(), [&](const TableRow& a, const TableRow& b) {
            auto ita = a.cells.find(sort_by);
            auto itb = b.cells.find(sort_by);
            std::string sa = (ita != a.cells.end()) ? ita->second.value : "";
            std::string sb = (itb != b.cells.end()) ? itb->second.value : "";
            double da = 0.0, db = 0.0;
            bool na = try_parse_double(sa, da);
            bool nb = try_parse_double(sb, db);
            bool less = (na && nb) ? (da < db) : (sa < sb);
            return descending ? !less : less;
        });
    }

    if (!visible_cols.empty()) {
        view.columns = visible_cols;
    } else {
        view.columns = {"run_id", "name", "status", "duration_sec"};
        for (const auto& c : discovered_cols) {
            if (c != "run_id" && c != "name" && c != "status" && c != "duration_sec") {
                view.columns.push_back(c);
            }
        }
    }
    return view;
}

std::vector<SeedStats> ResultsTable::compute_seed_stats(const std::vector<TableRow>& rows,
                                                          const std::string& group_by_col,
                                                          const std::string& metric_col) {
    std::map<std::string, std::vector<double>> grouped;
    for (const auto& r : rows) {
        auto git = r.cells.find(group_by_col);
        auto mit = r.cells.find(metric_col);
        if (git == r.cells.end() || mit == r.cells.end()) {
            continue;
        }
        double val = 0.0;
        if (try_parse_double(mit->second.value, val)) {
            grouped[git->second.value].push_back(val);
        }
    }
    std::vector<SeedStats> out;
    for (const auto& [gval, vals] : grouped) {
        if (vals.empty()) continue;
        SeedStats s;
        s.group_value = gval;
        s.metric_column = metric_col;
        s.count = vals.size();
        double sum = 0.0;
        for (double v : vals) sum += v;
        s.mean = sum / static_cast<double>(vals.size());
        if (vals.size() > 1) {
            double sq = 0.0;
            for (double v : vals) {
                double d = v - s.mean;
                sq += d * d;
            }
            s.stddev = std::sqrt(sq / static_cast<double>(vals.size() - 1));
            double se = s.stddev / std::sqrt(static_cast<double>(vals.size()));
            double tcrit = student_t_95(vals.size());
            s.ci95_low = s.mean - tcrit * se;
            s.ci95_high = s.mean + tcrit * se;
        } else {
            s.stddev = 0.0;
            s.ci95_low = s.mean;
            s.ci95_high = s.mean;
        }
        s.low_sample_warning = (s.count < 5);
        out.push_back(std::move(s));
    }
    return out;
}

std::string ResultsTable::export_csv(const ResultsTableView& view) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < view.columns.size(); ++i) {
        if (i > 0) oss << ",";
        oss << csv_escape(view.columns[i]);
    }
    oss << "\n";
    for (const auto& r : view.rows) {
        for (std::size_t i = 0; i < view.columns.size(); ++i) {
            if (i > 0) oss << ",";
            auto it = r.cells.find(view.columns[i]);
            oss << csv_escape(it != r.cells.end() ? it->second.value : "");
        }
        oss << "\n";
    }
    return oss.str();
}

std::string ResultsTable::export_markdown(const ResultsTableView& view) {
    std::ostringstream oss;
    oss << "|";
    for (const auto& c : view.columns) oss << " " << markdown_escape(c) << " |";
    oss << "\n|";
    for (std::size_t i = 0; i < view.columns.size(); ++i) oss << " --- |";
    oss << "\n";
    for (const auto& r : view.rows) {
        oss << "|";
        for (const auto& c : view.columns) {
            auto it = r.cells.find(c);
            oss << " " << markdown_escape(it != r.cells.end() ? it->second.value : "") << " |";
        }
        oss << "\n";
    }
    return oss.str();
}

std::string ResultsTable::export_latex(const ResultsTableView& view) {
    std::ostringstream oss;
    oss << "\\begin{tabular}{";
    for (std::size_t i = 0; i < view.columns.size(); ++i) oss << "l";
    oss << "}\n\\hline\n";
    for (std::size_t i = 0; i < view.columns.size(); ++i) {
        if (i > 0) oss << " & ";
        oss << latex_escape(view.columns[i]);
    }
    oss << " \\\\\n\\hline\n";
    for (const auto& r : view.rows) {
        for (std::size_t i = 0; i < view.columns.size(); ++i) {
            if (i > 0) oss << " & ";
            auto it = r.cells.find(view.columns[i]);
            oss << latex_escape(it != r.cells.end() ? it->second.value : "");
        }
        oss << " \\\\\n";
    }
    oss << "\\hline\n\\end{tabular}\n";
    return oss.str();
}

std::string ResultsTable::export_html_report(const ResultsTableView& view,
                                             const std::string& title,
                                             const std::vector<SeedStats>& seed_stats) {
    std::ostringstream oss;
    oss << "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        << "<title>" << html_escape(title) << "</title>"
        << "<style>"
        << "body{font-family:system-ui,-apple-system,sans-serif;margin:2rem;color:#111;background:#fafafa}"
        << "table{border-collapse:collapse;width:100%;background:#fff;margin-top:1rem}"
        << "th,td{border:1px solid #ddd;padding:8px 10px;text-align:left;font-size:13px}"
        << "th{background:#f3f4f6;font-weight:600}"
        << ".badge{font-size:10px;padding:1px 5px;border-radius:3px;margin-left:4px;background:#e5e7eb}"
        << ".src-recorded{background:#dcfce7}.src-manual{background:#fef9c3}"
        << ".src-computed{background:#dbeafe}.src-external{background:#f3e8ff}"
        << ".src-imported{background:#ffe4e6}"
        << "</style></head><body>"
        << "<h1>" << html_escape(title) << "</h1>"
        << "<p>Rows: " << view.rows.size() << "</p><table><thead><tr>";
    for (const auto& c : view.columns) {
        oss << "<th>" << html_escape(c) << "</th>";
    }
    oss << "</tr></thead><tbody>";
    for (const auto& r : view.rows) {
        oss << "<tr>";
        for (const auto& c : view.columns) {
            auto it = r.cells.find(c);
            if (it != r.cells.end()) {
                std::string src = cell_source_to_string(it->second.source);
                oss << "<td>" << html_escape(it->second.value)
                    << "<span class=\"badge src-" << src << "\">" << src << "</span></td>";
            } else {
                oss << "<td></td>";
            }
        }
        oss << "</tr>";
    }
    oss << "</tbody></table>";
    if (!seed_stats.empty()) {
        oss << "<h2>Seed Statistics</h2><table><thead><tr>"
            << "<th>Group</th><th>Metric</th><th>N</th><th>Mean</th><th>StdDev</th><th>95% CI</th><th>Note</th>"
            << "</tr></thead><tbody>";
        for (const auto& s : seed_stats) {
            oss << "<tr><td>" << html_escape(s.group_value) << "</td><td>"
                << html_escape(s.metric_column) << "</td><td>" << s.count << "</td><td>"
                << format_double(s.mean) << "</td><td>" << format_double(s.stddev) << "</td><td>["
                << format_double(s.ci95_low) << ", " << format_double(s.ci95_high) << "]</td><td>"
                << (s.low_sample_warning ? "n < 5 (low sample)" : "ok") << "</td></tr>";
        }
        oss << "</tbody></table>";
    }
    oss << "</body></html>\n";
    return oss.str();
}

core::Result<std::size_t> ResultsTable::import_csv(RunManager& mgr,
                                                   const std::string& csv_content) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ResultsTable not open"};
    }
    auto rows = parse_csv_rfc4180(csv_content);
    if (rows.empty()) {
        return core::Error{core::ErrorCode::InvalidArgument, "Empty CSV"};
    }
    const auto& headers = rows[0];
    std::size_t run_id_idx = std::string::npos;
    for (std::size_t i = 0; i < headers.size(); ++i) {
        if (trim(headers[i]) == "run_id") {
            run_id_idx = i;
            break;
        }
    }
    if (run_id_idx == std::string::npos) {
        return core::Error{core::ErrorCode::InvalidArgument, "CSV missing run_id column"};
    }

    std::size_t imported_cells = 0;
    for (std::size_t r_idx = 1; r_idx < rows.size(); ++r_idx) {
        const auto& fields = rows[r_idx];
        if (fields.empty() || (fields.size() == 1 && trim(fields[0]).empty())) continue;
        if (run_id_idx >= fields.size()) continue;
        std::string run_id = trim(fields[run_id_idx]);
        if (run_id.empty()) continue;

        auto existing = mgr.get_run(run_id);
        bool known_run = existing.ok() && existing.value().has_value();

        for (std::size_t i = 0; i < headers.size() && i < fields.size(); ++i) {
            if (i == run_id_idx) continue;
            std::string col = trim(headers[i]);
            std::string val = trim(fields[i]);
            if (col.empty() || val.empty()) continue;
            if (is_reserved_recorded_column(col)) {
                // Never overwrite recorded values.
                continue;
            }
            if (known_run) {
                auto res = set_manual_cell(run_id, col, val, CellSource::Imported, "csv import");
                if (res.ok()) {
                    ++imported_cells;
                }
            } else {
                auto res = set_manual_cell(run_id, col, val, CellSource::Imported,
                                           "csv import (unmatched run)");
                if (res.ok()) {
                    ++imported_cells;
                }
            }
        }
    }
    return imported_cells;
}

}  // namespace zwirl::ml
