#include "zwirl/ml/data_table.hpp"

#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "zwirl/core/hash.hpp"

namespace zwirl::ml {

namespace {

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

}  // namespace

DataTableStore::~DataTableStore() { close(); }

core::Result<void> DataTableStore::open(const std::filesystem::path& zwirl_dir) {
    close();
    zwirl_dir_ = zwirl_dir;
    std::error_code ec;
    std::filesystem::create_directories(zwirl_dir_ / "media" / "blobs", ec);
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

void DataTableStore::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> DataTableStore::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_data_tables (
            run_id TEXT NOT NULL,
            table_name TEXT NOT NULL,
            step INTEGER NOT NULL,
            columns_json TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL,
            PRIMARY KEY (run_id, table_name, step)
        );
        CREATE TABLE IF NOT EXISTS ml_data_table_rows (
            run_id TEXT NOT NULL,
            table_name TEXT NOT NULL,
            step INTEGER NOT NULL,
            row_index INTEGER NOT NULL,
            values_json TEXT NOT NULL,
            media_json TEXT NOT NULL,
            PRIMARY KEY (run_id, table_name, step, row_index)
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

core::Result<MediaRef> DataTableStore::put_media_bytes(const std::string& bytes,
                                                       const std::string& mime_type) {
    if (zwirl_dir_.empty()) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DataTableStore not open");
    }
    const std::string digest = core::Blake3Hash::from_string(bytes).hex();
    const auto blob_path = zwirl_dir_ / "media" / "blobs" / digest;
    if (!std::filesystem::exists(blob_path)) {
        std::ofstream out(blob_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return core::make_error(core::ErrorCode::IoError,
                                    "Cannot write media blob: " + blob_path.string());
        }
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    return MediaRef{digest, mime_type, static_cast<std::uint64_t>(bytes.size())};
}

core::Result<MediaRef> DataTableStore::put_media_file(const std::filesystem::path& path,
                                                      const std::string& mime_type) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return core::make_error(core::ErrorCode::NotFound, "Media file not found: " + path.string());
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return put_media_bytes(bytes, mime_type);
}

core::Result<void> DataTableStore::log_rows(const std::string& run_id,
                                            const std::string& table_name,
                                            std::uint64_t step,
                                            const std::vector<std::string>& columns,
                                            const std::vector<DataTableRow>& rows) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DataTableStore not open");
    }
    sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    {
        sqlite3_stmt* stmt = nullptr;
        const char* up =
            "INSERT INTO ml_data_tables (run_id, table_name, step, columns_json, created_at_ms) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(run_id, table_name, step) DO UPDATE SET columns_json=excluded.columns_json;";
        if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        std::string cols_s = nlohmann::json(columns).dump();
        sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, table_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(step));
        sqlite3_bind_text(stmt, 4, cols_s.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(now_ms()));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    sqlite3_stmt* rstmt = nullptr;
    const char* ins =
        "INSERT OR REPLACE INTO ml_data_table_rows "
        "(run_id, table_name, step, row_index, values_json, media_json) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";
    if (sqlite3_prepare_v2(db_, ins, -1, &rstmt, nullptr) != SQLITE_OK) {
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        std::uint64_t idx = (r.row_index > 0 || i == 0) ? r.row_index : static_cast<std::uint64_t>(i);
        nlohmann::json vj = r.values;
        nlohmann::json mj = nlohmann::json::object();
        for (const auto& [col, mref] : r.media) {
            mj[col] = {{"digest", mref.digest},
                       {"mime_type", mref.mime_type},
                       {"size_bytes", mref.size_bytes}};
        }
        std::string vs = vj.dump();
        std::string ms = mj.dump();
        sqlite3_reset(rstmt);
        sqlite3_bind_text(rstmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(rstmt, 2, table_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(rstmt, 3, static_cast<sqlite3_int64>(step));
        sqlite3_bind_int64(rstmt, 4, static_cast<sqlite3_int64>(idx));
        sqlite3_bind_text(rstmt, 5, vs.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(rstmt, 6, ms.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(rstmt) != SQLITE_DONE) {
            sqlite3_finalize(rstmt);
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
    }
    sqlite3_finalize(rstmt);
    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
    return {};
}

core::Result<DataTableSnapshot> DataTableStore::read_table(const std::string& run_id,
                                                           const std::string& table_name,
                                                           std::uint64_t step,
                                                           std::size_t limit,
                                                           std::size_t offset) const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "DataTableStore not open");
    }
    DataTableSnapshot snap;
    snap.run_id = run_id;
    snap.table_name = table_name;
    snap.step = step;

    {
        sqlite3_stmt* stmt = nullptr;
        const char* q =
            "SELECT columns_json FROM ml_data_tables WHERE run_id=?1 AND table_name=?2 AND step=?3;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, table_name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(step));
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                try {
                    snap.columns = nlohmann::json::parse(
                        reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)))
                                       .get<std::vector<std::string>>();
                } catch (...) {
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    sqlite3_stmt* stmt = nullptr;
    const char* rq =
        "SELECT row_index, values_json, media_json FROM ml_data_table_rows "
        "WHERE run_id=?1 AND table_name=?2 AND step=?3 "
        "ORDER BY row_index ASC LIMIT ?4 OFFSET ?5;";
    if (sqlite3_prepare_v2(db_, rq, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, table_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(step));
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(limit));
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(offset));

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        DataTableRow row;
        row.row_index = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 0));
        try {
            auto vj = nlohmann::json::parse(
                reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)));
            if (vj.is_object()) {
                for (auto it = vj.begin(); it != vj.end(); ++it) {
                    row.values[it.key()] =
                        it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
                }
            }
            auto mj = nlohmann::json::parse(
                reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2)));
            if (mj.is_object()) {
                for (auto it = mj.begin(); it != mj.end(); ++it) {
                    row.media[it.key()] = {it.value().value("digest", ""),
                                           it.value().value("mime_type", "image/png"),
                                           it.value().value("size_bytes", std::uint64_t{0})};
                }
            }
        } catch (...) {
        }
        snap.rows.push_back(std::move(row));
    }
    sqlite3_finalize(stmt);
    return snap;
}

core::Result<DataTableSnapshot> DataTableStore::join_tables(const std::string& run_a,
                                                            const std::string& table_a,
                                                            const std::string& run_b,
                                                            const std::string& table_b,
                                                            const std::string& join_col) const {
    auto ta = read_table(run_a, table_a, 0, 100000, 0);
    if (!ta.ok()) return ta.error();
    auto tb = read_table(run_b, table_b, 0, 100000, 0);
    if (!tb.ok()) return tb.error();

    std::map<std::string, const DataTableRow*> index_b;
    for (const auto& rb : tb.value().rows) {
        auto it = rb.values.find(join_col);
        if (it != rb.values.end()) {
            index_b[it->second] = &rb;
        }
    }

    DataTableSnapshot joined;
    joined.run_id = run_a + "+" + run_b;
    joined.table_name = table_a + "_join_" + table_b;
    for (const auto& c : ta.value().columns) joined.columns.push_back("a." + c);
    for (const auto& c : tb.value().columns) {
        if (c != join_col) joined.columns.push_back("b." + c);
    }

    std::uint64_t idx = 0;
    for (const auto& ra : ta.value().rows) {
        auto it = ra.values.find(join_col);
        if (it == ra.values.end()) continue;
        auto bit = index_b.find(it->second);
        if (bit == index_b.end()) continue;
        DataTableRow row;
        row.row_index = idx++;
        for (const auto& [k, v] : ra.values) row.values["a." + k] = v;
        for (const auto& [k, v] : bit->second->values) {
            if (k != join_col) row.values["b." + k] = v;
        }
        for (const auto& [k, m] : ra.media) row.media["a." + k] = m;
        for (const auto& [k, m] : bit->second->media) row.media["b." + k] = m;
        joined.rows.push_back(std::move(row));
    }
    return joined;
}

std::size_t DataTableStore::media_blob_count() const {
    std::size_t cnt = 0;
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::directory_iterator(zwirl_dir_ / "media" / "blobs", ec)) {
        if (entry.is_regular_file()) ++cnt;
    }
    return cnt;
}

}  // namespace zwirl::ml
