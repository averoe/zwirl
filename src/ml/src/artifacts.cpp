#include "zwirl/ml/artifacts.hpp"

#include <algorithm>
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

core::Result<std::string> store_blob_file(const std::filesystem::path& blobs_dir,
                                          const std::filesystem::path& src,
                                          std::uint64_t& out_size) {
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) {
        return core::Error{core::ErrorCode::IoError, "Cannot open artifact file: " + src.string()};
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    out_size = static_cast<std::uint64_t>(bytes.size());
    std::string digest = core::Blake3Hash::from_string(bytes).hex();
    auto dest = blobs_dir / digest;
    if (!std::filesystem::exists(dest)) {
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return core::Error{core::ErrorCode::IoError, "Cannot write blob: " + dest.string()};
        }
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    return digest;
}

std::pair<std::string, std::optional<std::uint32_t>> parse_ref(const std::string& ref) {
    auto colon = ref.rfind(':');
    if (colon == std::string::npos) {
        return {ref, std::nullopt};
    }
    std::string name = ref.substr(0, colon);
    std::string ver_str = ref.substr(colon + 1);
    if (ver_str == "latest") {
        return {name, std::nullopt};
    }
    if (!ver_str.empty() && (ver_str[0] == 'v' || ver_str[0] == 'V')) {
        ver_str = ver_str.substr(1);
    }
    try {
        auto v = static_cast<std::uint32_t>(std::stoul(ver_str));
        return {name, v};
    } catch (...) {
        return {ref, std::nullopt};
    }
}

}  // namespace

ArtifactStore::~ArtifactStore() { close(); }

core::Result<void> ArtifactStore::open(const std::filesystem::path& zwirl_dir) {
    close();
    zwirl_dir_ = zwirl_dir;
    std::error_code ec;
    std::filesystem::create_directories(zwirl_dir_ / "artifacts" / "blobs", ec);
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

void ArtifactStore::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> ArtifactStore::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_artifacts (
            name TEXT NOT NULL,
            version INTEGER NOT NULL,
            kind TEXT NOT NULL,
            content_hash TEXT NOT NULL,
            run_id TEXT NOT NULL,
            total_bytes INTEGER NOT NULL,
            created_at_ms INTEGER NOT NULL,
            metadata_json TEXT NOT NULL,
            manifest_json TEXT NOT NULL,
            PRIMARY KEY (name, version)
        );
        CREATE TABLE IF NOT EXISTS ml_lineage (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            artifact_name TEXT NOT NULL,
            version INTEGER NOT NULL,
            direction TEXT NOT NULL,
            recorded_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_histograms (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            key TEXT NOT NULL,
            step INTEGER NOT NULL,
            bin_edges_json TEXT NOT NULL,
            counts_json TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_confusion_matrices (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            key TEXT NOT NULL,
            step INTEGER NOT NULL,
            labels_json TEXT NOT NULL,
            matrix_json TEXT NOT NULL,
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

core::Result<ArtifactRecord> ArtifactStore::log_artifact(const std::string& run_id,
                                                         const std::string& name,
                                                         const std::filesystem::path& source_path,
                                                         const std::string& kind,
                                                         const std::string& metadata_json) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ArtifactStore not open"};
    }
    if (!std::filesystem::exists(source_path)) {
        return core::Error{core::ErrorCode::NotFound,
                           "Artifact path not found: " + source_path.string()};
    }

    const auto blobs_dir = zwirl_dir_ / "artifacts" / "blobs";
    std::vector<ArtifactFileEntry> entries;
    std::uint64_t total_bytes = 0;

    if (std::filesystem::is_regular_file(source_path)) {
        std::uint64_t sz = 0;
        auto digest = store_blob_file(blobs_dir, source_path, sz);
        if (!digest.ok()) return digest.error();
        entries.push_back({source_path.filename().string(), digest.value(), sz});
        total_bytes += sz;
    } else if (std::filesystem::is_directory(source_path)) {
        std::error_code ec;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(source_path, ec)) {
            if (!entry.is_regular_file()) continue;
            std::uint64_t sz = 0;
            auto digest = store_blob_file(blobs_dir, entry.path(), sz);
            if (!digest.ok()) return digest.error();
            auto rel = std::filesystem::relative(entry.path(), source_path, ec).generic_string();
            entries.push_back({rel, digest.value(), sz});
            total_bytes += sz;
        }
        std::sort(entries.begin(), entries.end(),
                  [](const ArtifactFileEntry& a, const ArtifactFileEntry& b) {
                      return a.rel_path < b.rel_path;
                  });
    }

    nlohmann::json manifest = nlohmann::json::array();
    for (const auto& f : entries) {
        manifest.push_back({{"path", f.rel_path}, {"sha256", f.sha256}, {"size", f.size_bytes}});
    }
    const std::string manifest_str = manifest.dump();
    const std::string content_hash = core::Blake3Hash::from_string(manifest_str).hex();

    // Atomically resolve version and insert inside BEGIN IMMEDIATE with retry on SQLITE_BUSY/LOCKED.
    std::uint32_t next_ver = 1;
    const auto ts = now_ms();
    for (int attempt = 0; attempt < 25; ++attempt) {
        char* beg_err = nullptr;
        const int beg_rc = sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &beg_err);
        if (beg_rc == SQLITE_BUSY || beg_rc == SQLITE_LOCKED) {
            if (beg_err) sqlite3_free(beg_err);
            sqlite3_sleep(10 + attempt * 5);
            continue;
        }
        if (beg_rc != SQLITE_OK) {
            std::string msg = beg_err ? beg_err : sqlite3_errmsg(db_);
            if (beg_err) sqlite3_free(beg_err);
            return core::Error{core::ErrorCode::IoError, std::move(msg)};
        }

        std::optional<ArtifactRecord> dedup_rec;
        next_ver = 1;
        {
            sqlite3_stmt* stmt = nullptr;
            const char* q =
                "SELECT version, content_hash, kind, run_id, total_bytes, created_at_ms, metadata_json "
                "FROM ml_artifacts WHERE name=?1 ORDER BY version DESC LIMIT 1;";
            if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    auto latest_ver = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 0));
                    std::string latest_hash =
                        reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
                    if (latest_hash == content_hash) {
                        ArtifactRecord rec;
                        rec.name = name;
                        rec.version = latest_ver;
                        rec.kind = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
                        rec.content_hash = latest_hash;
                        rec.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
                        rec.total_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 4));
                        rec.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 5));
                        rec.metadata_json = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
                        rec.files = std::move(entries);
                        dedup_rec = std::move(rec);
                    } else {
                        next_ver = latest_ver + 1;
                    }
                }
                sqlite3_finalize(stmt);
            }
        }

        if (dedup_rec.has_value()) {
            sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
            return *dedup_rec;
        }

        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT INTO ml_artifacts "
            "(name, version, kind, content_hash, run_id, total_bytes, created_at_ms, metadata_json, manifest_json) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
            std::string err = sqlite3_errmsg(db_);
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            return core::Error{core::ErrorCode::IoError, std::move(err)};
        }
        sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, static_cast<int>(next_ver));
        sqlite3_bind_text(stmt, 3, kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, content_hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(total_bytes));
        sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(ts));
        sqlite3_bind_text(stmt, 8, metadata_json.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 9, manifest_str.c_str(), -1, SQLITE_TRANSIENT);
        const int ins_rc = sqlite3_step(stmt);
        std::string ins_err = (ins_rc != SQLITE_DONE) ? sqlite3_errmsg(db_) : std::string{};
        sqlite3_finalize(stmt);
        if (ins_rc == SQLITE_BUSY || ins_rc == SQLITE_LOCKED) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            sqlite3_sleep(10 + attempt * 5);
            continue;
        }
        if (ins_rc != SQLITE_DONE) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            return core::Error{core::ErrorCode::IoError, std::move(ins_err)};
        }
        sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
        break;
    }

    if (!run_id.empty()) {
        sqlite3_stmt* stmt = nullptr;
        const char* lin =
            "INSERT INTO ml_lineage (run_id, artifact_name, version, direction, recorded_at_ms) "
            "VALUES (?1, ?2, ?3, 'output', ?4);";
        if (sqlite3_prepare_v2(db_, lin, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 3, static_cast<int>(next_ver));
            sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(ts));
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    ArtifactRecord rec;
    rec.name = name;
    rec.version = next_ver;
    rec.kind = kind;
    rec.content_hash = content_hash;
    rec.run_id = run_id;
    rec.total_bytes = total_bytes;
    rec.created_at_ms = ts;
    rec.metadata_json = metadata_json;
    rec.files = std::move(entries);
    return rec;
}

core::Result<void> ArtifactStore::use_artifact(const std::string& run_id, const std::string& ref) {
    auto art = get_artifact(ref);
    if (!art.ok()) return art.error();
    sqlite3_stmt* stmt = nullptr;
    const char* lin =
        "INSERT INTO ml_lineage (run_id, artifact_name, version, direction, recorded_at_ms) "
        "VALUES (?1, ?2, ?3, 'input', ?4);";
    if (sqlite3_prepare_v2(db_, lin, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, art.value().name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, static_cast<int>(art.value().version));
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(now_ms()));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_finalize(stmt);
    return {};
}

core::Result<ArtifactRecord> ArtifactStore::get_artifact(const std::string& ref) const {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ArtifactStore not open"};
    }
    auto [name, ver] = parse_ref(ref);
    std::string sql =
        "SELECT name, version, kind, content_hash, run_id, total_bytes, created_at_ms, "
        "metadata_json, manifest_json FROM ml_artifacts WHERE name=?1 ";
    sql += ver.has_value() ? "AND version=?2;" : "ORDER BY version DESC LIMIT 1;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    if (ver.has_value()) {
        sqlite3_bind_int(stmt, 2, static_cast<int>(*ver));
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::NotFound, "Artifact not found: " + ref};
    }
    ArtifactRecord rec;
    rec.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    rec.version = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 1));
    rec.kind = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
    rec.content_hash = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
    rec.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
    rec.total_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 5));
    rec.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 6));
    rec.metadata_json = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
    std::string manifest_str = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 8));
    sqlite3_finalize(stmt);
    try {
        auto arr = nlohmann::json::parse(manifest_str);
        if (arr.is_array()) {
            for (const auto& item : arr) {
                rec.files.push_back({item.value("path", ""), item.value("sha256", ""),
                                     item.value("size", std::uint64_t{0})});
            }
        }
    } catch (...) {
    }
    return rec;
}

core::Result<std::vector<ArtifactRecord>> ArtifactStore::list_artifacts(
    const std::string& name) const {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ArtifactStore not open"};
    }
    std::string sql =
        "SELECT name, version, kind, content_hash, run_id, total_bytes, created_at_ms, metadata_json "
        "FROM ml_artifacts ";
    if (!name.empty()) sql += "WHERE name=?1 ";
    sql += "ORDER BY name ASC, version DESC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    if (!name.empty()) {
        sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    }
    std::vector<ArtifactRecord> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ArtifactRecord rec;
        rec.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        rec.version = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 1));
        rec.kind = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        rec.content_hash = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        rec.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        rec.total_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 5));
        rec.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 6));
        rec.metadata_json = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
        out.push_back(std::move(rec));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<std::vector<LineageEdge>> ArtifactStore::get_lineage(const std::string& run_id) const {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ArtifactStore not open"};
    }
    sqlite3_stmt* stmt = nullptr;
    const char* q =
        "SELECT run_id, artifact_name, version, direction, recorded_at_ms "
        "FROM ml_lineage WHERE run_id=?1 ORDER BY id ASC;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    std::vector<LineageEdge> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        LineageEdge e;
        e.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        e.artifact_name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        e.version = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 2));
        e.direction = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        e.recorded_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 4));
        out.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<void> ArtifactStore::log_histogram(const std::string& run_id,
                                                const std::string& key,
                                                std::uint64_t step,
                                                const std::vector<double>& bin_edges,
                                                const std::vector<std::uint64_t>& counts) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ArtifactStore not open"};
    }
    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_histograms (run_id, key, step, bin_edges_json, counts_json, created_at_ms) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    std::string edges_s = nlohmann::json(bin_edges).dump();
    std::string counts_s = nlohmann::json(counts).dump();
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(step));
    sqlite3_bind_text(stmt, 4, edges_s.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, counts_s.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(now_ms()));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_finalize(stmt);
    return {};
}

core::Result<void> ArtifactStore::log_confusion_matrix(
    const std::string& run_id,
    const std::string& key,
    std::uint64_t step,
    const std::vector<std::string>& labels,
    const std::vector<std::vector<std::uint64_t>>& matrix) {
    if (db_ == nullptr) {
        return core::Error{core::ErrorCode::InvalidArgument, "ArtifactStore not open"};
    }
    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_confusion_matrices (run_id, key, step, labels_json, matrix_json, created_at_ms) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    std::string labels_s = nlohmann::json(labels).dump();
    std::string matrix_s = nlohmann::json(matrix).dump();
    sqlite3_bind_text(stmt, 1, run_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(step));
    sqlite3_bind_text(stmt, 4, labels_s.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, matrix_s.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(now_ms()));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::Error{core::ErrorCode::IoError, sqlite3_errmsg(db_)};
    }
    sqlite3_finalize(stmt);
    return {};
}

}  // namespace zwirl::ml
