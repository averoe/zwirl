#include "zwirl/ml/registry.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <sqlite3.h>
#include <sstream>

#include "zwirl/core/hash.hpp"

namespace zwirl::ml {

namespace {

std::atomic<std::uint64_t> g_req_seq{0};

std::string normalize_identity(std::string s) {
    auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

}  // namespace

std::string model_stage_to_string(ModelStage s) {
    switch (s) {
        case ModelStage::None: return "none";
        case ModelStage::Staging: return "staging";
        case ModelStage::Production: return "production";
        case ModelStage::Archived: return "archived";
    }
    return "none";
}

ModelStage model_stage_from_string(const std::string& s) {
    if (s == "staging") return ModelStage::Staging;
    if (s == "production") return ModelStage::Production;
    if (s == "archived") return ModelStage::Archived;
    return ModelStage::None;
}

ModelRegistry::~ModelRegistry() { close(); }

core::Result<void> ModelRegistry::open(const std::filesystem::path& zwirl_dir) {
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

void ModelRegistry::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> ModelRegistry::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_model_versions (
            model_name TEXT NOT NULL,
            version INTEGER NOT NULL,
            run_id TEXT NOT NULL,
            artifact_ref TEXT NOT NULL,
            content_hash TEXT NOT NULL,
            stage TEXT NOT NULL,
            model_card_md TEXT NOT NULL,
            created_by TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL,
            PRIMARY KEY (model_name, version)
        );
        CREATE TABLE IF NOT EXISTS ml_model_aliases (
            model_name TEXT NOT NULL,
            alias TEXT NOT NULL,
            version INTEGER NOT NULL,
            PRIMARY KEY (model_name, alias)
        );
        CREATE TABLE IF NOT EXISTS ml_promotion_requests (
            request_id TEXT PRIMARY KEY,
            model_name TEXT NOT NULL,
            version INTEGER NOT NULL,
            target_stage TEXT NOT NULL,
            requested_by TEXT NOT NULL,
            approved_by TEXT NOT NULL,
            status TEXT NOT NULL,
            reason TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL,
            decided_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_registry_users (
            username TEXT PRIMARY KEY,
            role TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_registry_audit (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            actor TEXT NOT NULL,
            action TEXT NOT NULL,
            target TEXT NOT NULL,
            detail TEXT NOT NULL,
            prev_hash TEXT NOT NULL,
            entry_hash TEXT NOT NULL,
            timestamp_ms INTEGER NOT NULL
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

void ModelRegistry::append_audit(const std::string& actor,
                                 const std::string& action,
                                 const std::string& target,
                                 const std::string& detail) {
    std::string prev_hash = "GENESIS";
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT entry_hash FROM ml_registry_audit ORDER BY id DESC LIMIT 1;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                prev_hash = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
    }
    const auto ts = now_ms();
    std::string material = prev_hash + "|" + actor + "|" + action + "|" + target + "|" + detail +
                           "|" + std::to_string(ts);
    std::string entry_hash = core::Blake3Hash::from_string(material).hex();

    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_registry_audit (actor, action, target, detail, prev_hash, entry_hash, timestamp_ms) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, actor.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, action.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, target.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, detail.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, prev_hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, entry_hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(ts));
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

core::Result<ModelVersionRecord> ModelRegistry::register_version(
    const std::string& model_name,
    const std::string& run_id,
    const std::string& artifact_ref,
    const std::string& content_hash,
    const std::string& actor,
    const std::string& model_card_md) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "ModelRegistry not open");
    }
    std::uint32_t next_ver = 1;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "SELECT MAX(version) FROM ml_model_versions WHERE model_name=?1;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, model_name.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
                next_ver = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 0)) + 1;
            }
            sqlite3_finalize(stmt);
        }
    }

    ModelVersionRecord rec;
    rec.model_name = model_name;
    rec.version = next_ver;
    rec.run_id = run_id;
    rec.artifact_ref = artifact_ref;
    rec.content_hash = content_hash;
    rec.stage = ModelStage::None;
    rec.model_card_md = model_card_md;
    rec.created_by = actor;
    rec.created_at_ms = now_ms();

    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_model_versions "
        "(model_name, version, run_id, artifact_ref, content_hash, stage, model_card_md, created_by, created_at_ms) "
        "VALUES (?1,?2,?3,?4,?5,'none',?6,?7,?8);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, rec.model_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, static_cast<int>(rec.version));
    sqlite3_bind_text(stmt, 3, rec.run_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, rec.artifact_ref.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, rec.content_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, rec.model_card_md.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, rec.created_by.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 8, static_cast<sqlite3_int64>(rec.created_at_ms));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    append_audit(actor, "register_version", model_name + ":v" + std::to_string(next_ver),
                 content_hash);
    return rec;
}

core::Result<void> ModelRegistry::set_alias(const std::string& model_name,
                                            const std::string& alias,
                                            std::uint32_t version,
                                            const std::string& actor) {
    sqlite3_stmt* stmt = nullptr;
    const char* up =
        "INSERT OR REPLACE INTO ml_model_aliases (model_name, alias, version) VALUES (?1,?2,?3);";
    if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, model_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, alias.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, static_cast<int>(version));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    append_audit(actor, "set_alias", model_name + "@" + alias, "v" + std::to_string(version));
    return {};
}

core::Result<void> ModelRegistry::set_user_role(const std::string& username,
                                                const std::string& role,
                                                const std::string& actor) {
    const std::string norm_user = normalize_identity(username);
    const std::string norm_role = normalize_identity(role);
    const std::string norm_actor = normalize_identity(actor);
    if (norm_user.empty() ||
        (norm_role != "viewer" && norm_role != "developer" && norm_role != "maintainer" &&
         norm_role != "admin")) {
        return core::make_error(core::ErrorCode::InvalidArgument, "Invalid username or role");
    }
    if (norm_actor != "system") {
        // Bootstrap admin if table is empty; otherwise require actor to already be an admin.
        int user_count = 0;
        sqlite3_stmt* cstmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM ml_registry_users;", -1, &cstmt, nullptr) ==
            SQLITE_OK) {
            if (sqlite3_step(cstmt) == SQLITE_ROW) {
                user_count = sqlite3_column_int(cstmt, 0);
            }
            sqlite3_finalize(cstmt);
        }
        if (user_count == 0) {
            if (norm_actor == "admin") {
                sqlite3_stmt* bstmt = nullptr;
                if (sqlite3_prepare_v2(
                        db_, "INSERT OR IGNORE INTO ml_registry_users (username, role) VALUES ('admin', 'admin');",
                        -1, &bstmt, nullptr) == SQLITE_OK) {
                    sqlite3_step(bstmt);
                    sqlite3_finalize(bstmt);
                }
            } else if (norm_role != "admin" || norm_user != norm_actor) {
                return core::make_error(core::ErrorCode::PermissionDenied,
                                        "Bootstrap admin first before assigning roles");
            }
        } else {
            auto a_role = get_user_role(norm_actor);
            if (!a_role.ok() || a_role.value() != "admin") {
                append_audit(actor, "set_user_role_denied", norm_user, norm_role);
                return core::make_error(core::ErrorCode::PermissionDenied,
                                        "Only an existing admin can assign roles");
            }
        }
    }
    sqlite3_stmt* stmt = nullptr;
    const char* up =
        "INSERT OR REPLACE INTO ml_registry_users (username, role) VALUES (?1, ?2);";
    if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, norm_user.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, norm_role.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    append_audit(actor, "set_user_role", norm_user, norm_role);
    return {};
}

core::Result<std::string> ModelRegistry::get_user_role(const std::string& username) const {
    const std::string norm_user = normalize_identity(username);
    sqlite3_stmt* stmt = nullptr;
    const char* q = "SELECT role FROM ml_registry_users WHERE username=?1;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, norm_user.c_str(), -1, SQLITE_TRANSIENT);
    std::string role;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        role = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    if (role.empty()) {
        return core::make_error(core::ErrorCode::NotFound, "User not registered: " + username);
    }
    return role;
}

core::Result<PromotionRequest> ModelRegistry::request_promotion(const std::string& model_name,
                                                                std::uint32_t version,
                                                                ModelStage target_stage,
                                                                const std::string& requested_by,
                                                                const std::string& reason) {
    if (target_stage == ModelStage::None) {
        return core::make_error(core::ErrorCode::InvalidArgument, "Invalid target stage");
    }
    {
        sqlite3_stmt* vstmt = nullptr;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT 1 FROM ml_model_versions WHERE model_name=?1 AND version=?2;",
                -1, &vstmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(vstmt, 1, model_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(vstmt, 2, static_cast<int>(version));
        const bool exists = (sqlite3_step(vstmt) == SQLITE_ROW);
        sqlite3_finalize(vstmt);
        if (!exists) {
            return core::make_error(core::ErrorCode::NotFound,
                                    "Model version not found: " + model_name + ":v" +
                                        std::to_string(version));
        }
    }
    PromotionRequest req;
    req.request_id = "promo-" + std::to_string(now_ms()) + "-" +
                     std::to_string(g_req_seq.fetch_add(1, std::memory_order_relaxed));
    req.model_name = model_name;
    req.version = version;
    req.target_stage = target_stage;
    req.requested_by = requested_by;
    req.status = "pending";
    req.reason = reason;
    req.created_at_ms = now_ms();

    sqlite3_stmt* stmt = nullptr;
    const char* ins =
        "INSERT INTO ml_promotion_requests "
        "(request_id, model_name, version, target_stage, requested_by, approved_by, status, reason, created_at_ms, decided_at_ms) "
        "VALUES (?1,?2,?3,?4,?5,'','pending',?6,?7,0);";
    if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    std::string stg = model_stage_to_string(target_stage);
    sqlite3_bind_text(stmt, 1, req.request_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, req.model_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, static_cast<int>(req.version));
    sqlite3_bind_text(stmt, 4, stg.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, req.requested_by.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, req.reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(req.created_at_ms));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    append_audit(requested_by, "request_promotion",
                 model_name + ":v" + std::to_string(version) + "->" + stg, reason);
    return req;
}

core::Result<PromotionRequest> ModelRegistry::approve_promotion(const std::string& request_id,
                                                                const std::string& approver,
                                                                const std::string& approver_role,
                                                                bool gate_passed) {
    // N15: Prefer stored role from ml_registry_users when configured (or when role is empty).
    std::string effective_role = normalize_identity(approver_role);
    {
        sqlite3_stmt* cnt_stmt = nullptr;
        int user_count = 0;
        if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM ml_registry_users;", -1, &cnt_stmt,
                               nullptr) == SQLITE_OK) {
            if (sqlite3_step(cnt_stmt) == SQLITE_ROW) {
                user_count = sqlite3_column_int(cnt_stmt, 0);
            }
            sqlite3_finalize(cnt_stmt);
        }
        if (user_count > 0 || effective_role.empty()) {
            auto stored = get_user_role(approver);
            effective_role = stored.ok() ? stored.value() : "";
        }
    }

    if (effective_role != "maintainer" && effective_role != "admin") {
        append_audit(approver, "approve_denied_rbac", request_id, "role=" + effective_role);
        return core::make_error(core::ErrorCode::PermissionDenied,
                                "Role '" + effective_role + "' cannot approve promotions");
    }

    PromotionRequest req;
    {
        sqlite3_stmt* stmt = nullptr;
        const char* q =
            "SELECT request_id, model_name, version, target_stage, requested_by, status, reason, created_at_ms "
            "FROM ml_promotion_requests WHERE request_id=?1;";
        if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        sqlite3_bind_text(stmt, 1, request_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            return core::make_error(core::ErrorCode::NotFound, "Request not found: " + request_id);
        }
        req.request_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        req.model_name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        req.version = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 2));
        req.target_stage = model_stage_from_string(
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)));
        req.requested_by = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        req.status = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        req.reason = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        req.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
        sqlite3_finalize(stmt);
    }

    if (req.status != "pending") {
        append_audit(approver, "approve_denied_state", request_id, "status=" + req.status);
        return core::make_error(core::ErrorCode::InvalidArgument,
                                "Promotion request is already " + req.status);
    }

    if (normalize_identity(approver) == normalize_identity(req.requested_by)) {
        append_audit(approver, "approve_denied_sod", request_id, "self-approval blocked");
        return core::make_error(core::ErrorCode::PermissionDenied,
                                "Separation of duties: requester cannot approve own promotion");
    }
    if (!gate_passed) {
        append_audit(approver, "approve_denied_gate", request_id, "regression gate failed");
        return core::make_error(core::ErrorCode::InvalidArgument,
                                "Regression gate did not pass");
    }

    req.approved_by = approver;
    req.status = "approved";
    req.decided_at_ms = now_ms();
    std::string stg = model_stage_to_string(req.target_stage);

    {
        sqlite3_stmt* stmt = nullptr;
        const char* up =
            "UPDATE ml_promotion_requests SET status='approved', approved_by=?1, decided_at_ms=?2 "
            "WHERE request_id=?3 AND status='pending';";
        if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, approver.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(req.decided_at_ms));
            sqlite3_bind_text(stmt, 3, request_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
        if (sqlite3_changes(db_) != 1) {
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Promotion request already decided");
        }
    }
    {
        sqlite3_stmt* stmt = nullptr;
        const char* up =
            "UPDATE ml_model_versions SET stage=?1 WHERE model_name=?2 AND version=?3;";
        if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, stg.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, req.model_name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 3, static_cast<int>(req.version));
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    append_audit(approver, "approve_promotion",
                 req.model_name + ":v" + std::to_string(req.version) + "->" + stg, request_id);
    return req;
}

core::Result<ModelVersionRecord> ModelRegistry::fetch_model(const std::string& ref) const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "ModelRegistry not open");
    }
    std::string model_name = ref;
    std::optional<std::uint32_t> ver;
    std::string stage_or_alias;

    if (auto at = ref.find('@'); at != std::string::npos) {
        model_name = ref.substr(0, at);
        stage_or_alias = ref.substr(at + 1);
    } else if (auto colon = ref.find(':'); colon != std::string::npos) {
        model_name = ref.substr(0, colon);
        std::string vstr = ref.substr(colon + 1);
        if (!vstr.empty() && (vstr[0] == 'v' || vstr[0] == 'V')) vstr = vstr.substr(1);
        try {
            ver = static_cast<std::uint32_t>(std::stoul(vstr));
        } catch (...) {
        }
    }

    if (!stage_or_alias.empty()) {
        sqlite3_stmt* astmt = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "SELECT version FROM ml_model_aliases WHERE model_name=?1 AND alias=?2;",
                               -1, &astmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(astmt, 1, model_name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(astmt, 2, stage_or_alias.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(astmt) == SQLITE_ROW) {
                ver = static_cast<std::uint32_t>(sqlite3_column_int(astmt, 0));
            }
            sqlite3_finalize(astmt);
        }
    }

    std::string sql =
        "SELECT model_name, version, run_id, artifact_ref, content_hash, stage, model_card_md, "
        "created_by, created_at_ms FROM ml_model_versions WHERE model_name=?1 ";
    if (ver.has_value()) {
        sql += "AND version=?2 ";
    } else if (!stage_or_alias.empty()) {
        sql += "AND stage=?2 ";
    }
    sql += "ORDER BY version DESC LIMIT 1;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_bind_text(stmt, 1, model_name.c_str(), -1, SQLITE_TRANSIENT);
    if (ver.has_value()) {
        sqlite3_bind_int(stmt, 2, static_cast<int>(*ver));
    } else if (!stage_or_alias.empty()) {
        sqlite3_bind_text(stmt, 2, stage_or_alias.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::NotFound, "Model not found: " + ref);
    }
    ModelVersionRecord rec;
    rec.model_name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    rec.version = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 1));
    rec.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
    rec.artifact_ref = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
    rec.content_hash = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
    rec.stage = model_stage_from_string(
        reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5)));
    rec.model_card_md = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
    rec.created_by = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
    rec.created_at_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 8));
    sqlite3_finalize(stmt);
    return rec;
}

core::Result<std::vector<RegistryAuditEntry>> ModelRegistry::audit_log() const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "ModelRegistry not open");
    }
    sqlite3_stmt* stmt = nullptr;
    const char* q =
        "SELECT id, actor, action, target, detail, prev_hash, entry_hash, timestamp_ms "
        "FROM ml_registry_audit ORDER BY id ASC;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    std::vector<RegistryAuditEntry> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        RegistryAuditEntry e;
        e.id = sqlite3_column_int64(stmt, 0);
        e.actor = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        e.action = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        e.target = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        e.detail = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        e.prev_hash = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        e.entry_hash = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        e.timestamp_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
        out.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<bool> ModelRegistry::verify_audit_chain() const {
    auto entries = audit_log();
    if (!entries.ok()) return entries.error();
    std::string expected_prev = "GENESIS";
    for (const auto& e : entries.value()) {
        if (e.prev_hash != expected_prev) return false;
        std::string material = e.prev_hash + "|" + e.actor + "|" + e.action + "|" + e.target +
                               "|" + e.detail + "|" + std::to_string(e.timestamp_ms);
        if (core::Blake3Hash::from_string(material).hex() != e.entry_hash) {
            return false;
        }
        expected_prev = e.entry_hash;
    }
    return true;
}

}  // namespace zwirl::ml
