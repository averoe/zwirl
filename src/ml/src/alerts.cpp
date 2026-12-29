#include "zwirl/ml/alerts.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "zwirl/core/hash.hpp"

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

bool match_condition(const std::string& cond, const AlertEvalContext& ctx) {
    std::string c = trim(cond);
    if (c.empty()) return false;
    const std::vector<std::string> ops = {"==", "!=", ">=", "<=", ">", "<"};
    std::string op;
    std::size_t pos = std::string::npos;
    for (const auto& candidate : ops) {
        auto f = c.find(candidate);
        if (f != std::string::npos) {
            op = candidate;
            pos = f;
            break;
        }
    }
    if (pos == std::string::npos) return false;
    std::string lhs = trim(c.substr(0, pos));
    std::string rhs = trim(c.substr(pos + op.size()));

    if (lhs == "status") {
        if (op == "==") return ctx.status == rhs;
        if (op == "!=") return ctx.status != rhs;
        return false;
    }
    if (lhs == "diagnostic") {
        if (op == "==") return ctx.diagnostic_severity == rhs;
        if (op == "!=") return ctx.diagnostic_severity != rhs;
        return false;
    }
    if (ctx.has_metric && (lhs == ctx.metric_key || lhs == "metric." + ctx.metric_key)) {
        char* end = nullptr;
        double thr = std::strtod(rhs.c_str(), &end);
        if (end == rhs.c_str() || *end != '\0') return false;
        if (op == ">") return ctx.metric_value > thr;
        if (op == "<") return ctx.metric_value < thr;
        if (op == ">=") return ctx.metric_value >= thr;
        if (op == "<=") return ctx.metric_value <= thr;
        if (op == "==") return ctx.metric_value == thr;
        if (op == "!=") return ctx.metric_value != thr;
    }
    return false;
}

}  // namespace

std::string alert_sink_to_string(AlertSink s) {
    switch (s) {
        case AlertSink::Webhook: return "webhook";
        case AlertSink::Slack: return "slack";
        case AlertSink::Discord: return "discord";
        case AlertSink::Teams: return "teams";
        case AlertSink::Smtp: return "smtp";
        case AlertSink::Desktop: return "desktop";
        case AlertSink::Command: return "command";
    }
    return "webhook";
}

AlertSink alert_sink_from_string(const std::string& s) {
    if (s == "slack") return AlertSink::Slack;
    if (s == "discord") return AlertSink::Discord;
    if (s == "teams") return AlertSink::Teams;
    if (s == "smtp") return AlertSink::Smtp;
    if (s == "desktop") return AlertSink::Desktop;
    if (s == "command") return AlertSink::Command;
    return AlertSink::Webhook;
}

AlertManager::~AlertManager() { close(); }

core::Result<void> AlertManager::open(const std::filesystem::path& zwirl_dir) {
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

void AlertManager::close() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

core::Result<void> AlertManager::ensure_schema() {
    const char* sql = R"SQL(
        CREATE TABLE IF NOT EXISTS ml_alert_rules (
            rule_id TEXT PRIMARY KEY,
            name TEXT NOT NULL,
            condition TEXT NOT NULL,
            sink TEXT NOT NULL,
            target_ref TEXT NOT NULL,
            secret_env_var TEXT NOT NULL,
            cooldown_sec INTEGER NOT NULL,
            last_fired_ms INTEGER NOT NULL,
            enabled INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_alert_queue (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            rule_id TEXT NOT NULL,
            run_id TEXT NOT NULL,
            sink TEXT NOT NULL,
            target_ref TEXT NOT NULL,
            payload_json TEXT NOT NULL,
            status TEXT NOT NULL,
            attempts INTEGER NOT NULL,
            next_attempt_ms INTEGER NOT NULL,
            signature_hmac TEXT NOT NULL,
            last_error TEXT NOT NULL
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

std::string AlertManager::redact_secrets(const std::string& text) {
    std::string out = text;
    const std::vector<std::string> prefixes = {
        "xoxb-", "ghp_", "sk-", "hooks.slack.com/services/", "discord.com/api/webhooks/"};
    for (const auto& p : prefixes) {
        std::size_t pos = 0;
        while ((pos = out.find(p, pos)) != std::string::npos) {
            std::size_t end = pos + p.size();
            while (end < out.size() && !std::isspace(static_cast<unsigned char>(out[end])) &&
                   out[end] != '"' && out[end] != '\'') {
                out[end] = '*';
                ++end;
            }
            pos = end;
        }
    }
    return out;
}

std::string AlertManager::sign_payload_hex(const std::string& payload, const std::string& secret) {
    if (secret.empty()) return "";
    return core::Blake3Hash::from_string(secret + ":" + payload).hex();
}

core::Result<AlertRule> AlertManager::add_rule(const AlertRule& rule) {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "AlertManager not open");
    }
    {
        std::string cond = trim(rule.condition);
        const std::vector<std::string> ops = {"==", "!=", ">=", "<=", ">", "<"};
        bool valid_cond = false;
        for (const auto& op : ops) {
            auto pos = cond.find(op);
            if (pos != std::string::npos) {
                std::string lhs = trim(cond.substr(0, pos));
                std::string rhs = trim(cond.substr(pos + op.size()));
                if (!lhs.empty() && !rhs.empty()) {
                    valid_cond = true;
                }
                break;
            }
        }
        if (!valid_cond) {
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Invalid alert condition: '" + rule.condition + "'");
        }
    }
    AlertRule saved = rule;
    if (saved.rule_id.empty()) {
        saved.rule_id = "rule-" + std::to_string(now_ms());
    }
    saved.target_ref = redact_secrets(saved.target_ref);

    sqlite3_stmt* stmt = nullptr;
    const char* up =
        "INSERT OR REPLACE INTO ml_alert_rules "
        "(rule_id, name, condition, sink, target_ref, secret_env_var, cooldown_sec, last_fired_ms, enabled) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9);";
    if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    std::string sink_s = alert_sink_to_string(saved.sink);
    sqlite3_bind_text(stmt, 1, saved.rule_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, saved.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, saved.condition.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, sink_s.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, saved.target_ref.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, saved.secret_env_var.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(saved.cooldown_sec));
    sqlite3_bind_int64(stmt, 8, static_cast<sqlite3_int64>(saved.last_fired_ms));
    sqlite3_bind_int(stmt, 9, saved.enabled ? 1 : 0);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    sqlite3_finalize(stmt);
    return saved;
}

core::Result<std::vector<AlertRule>> AlertManager::list_rules() const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "AlertManager not open");
    }
    sqlite3_stmt* stmt = nullptr;
    const char* q =
        "SELECT rule_id, name, condition, sink, target_ref, secret_env_var, cooldown_sec, "
        "last_fired_ms, enabled FROM ml_alert_rules;";
    if (sqlite3_prepare_v2(db_, q, -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    std::vector<AlertRule> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AlertRule r;
        r.rule_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        r.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        r.condition = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        r.sink = alert_sink_from_string(
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)));
        r.target_ref = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        r.secret_env_var = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        r.cooldown_sec = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 6));
        r.last_fired_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
        r.enabled = sqlite3_column_int(stmt, 8) != 0;
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<std::vector<AlertEvent>> AlertManager::evaluate_and_enqueue(
    const AlertEvalContext& ctx, std::uint64_t now_override_ms) {
    auto rules_res = list_rules();
    if (!rules_res.ok()) return rules_res.error();
    const std::uint64_t now = (now_override_ms > 0) ? now_override_ms : now_ms();
    std::vector<AlertEvent> fired;

    for (const auto& rule : rules_res.value()) {
        if (!rule.enabled) continue;
        if (rule.last_fired_ms > 0 &&
            (now - rule.last_fired_ms) < rule.cooldown_sec * 1000) {
            continue;
        }
        if (!match_condition(rule.condition, ctx)) continue;

        nlohmann::json pj = {{"rule_id", rule.rule_id},
                             {"rule_name", rule.name},
                             {"run_id", ctx.run_id},
                             {"status", ctx.status},
                             {"condition", rule.condition}};
        if (ctx.has_metric) {
            pj["metric_key"] = ctx.metric_key;
            pj["metric_value"] = ctx.metric_value;
        }
        std::string payload = redact_secrets(pj.dump());
        std::string secret_val;
        if (!rule.secret_env_var.empty()) {
            const char* env = std::getenv(rule.secret_env_var.c_str());
            if (env != nullptr) secret_val = env;
        }
        std::string sig = sign_payload_hex(payload, secret_val);

        sqlite3_stmt* stmt = nullptr;
        const char* ins =
            "INSERT INTO ml_alert_queue "
            "(rule_id, run_id, sink, target_ref, payload_json, status, attempts, next_attempt_ms, signature_hmac, last_error) "
            "VALUES (?1,?2,?3,?4,?5,'pending',0,?6,?7,'');";
        if (sqlite3_prepare_v2(db_, ins, -1, &stmt, nullptr) != SQLITE_OK) {
            return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
        }
        std::string sink_s = alert_sink_to_string(rule.sink);
        sqlite3_bind_text(stmt, 1, rule.rule_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, ctx.run_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, sink_s.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, rule.target_ref.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, payload.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(now));
        sqlite3_bind_text(stmt, 7, sig.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        AlertEvent ev;
        ev.id = sqlite3_last_insert_rowid(db_);
        ev.rule_id = rule.rule_id;
        ev.run_id = ctx.run_id;
        ev.sink = rule.sink;
        ev.target_ref = rule.target_ref;
        ev.payload_json = payload;
        ev.status = "pending";
        ev.next_attempt_ms = now;
        ev.signature_hmac = sig;
        fired.push_back(std::move(ev));

        sqlite3_stmt* ustmt = nullptr;
        if (sqlite3_prepare_v2(db_, "UPDATE ml_alert_rules SET last_fired_ms=?1 WHERE rule_id=?2;",
                               -1, &ustmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(ustmt, 1, static_cast<sqlite3_int64>(now));
            sqlite3_bind_text(ustmt, 2, rule.rule_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(ustmt);
            sqlite3_finalize(ustmt);
        }
    }
    return fired;
}

core::Result<std::vector<AlertEvent>> AlertManager::list_queue(
    const std::string& status_filter) const {
    if (db_ == nullptr) {
        return core::make_error(core::ErrorCode::InvalidArgument, "AlertManager not open");
    }
    std::string sql =
        "SELECT id, rule_id, run_id, sink, target_ref, payload_json, status, attempts, "
        "next_attempt_ms, signature_hmac, last_error FROM ml_alert_queue ";
    if (!status_filter.empty()) sql += "WHERE status=?1 ";
    sql += "ORDER BY id ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return core::make_error(core::ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    if (!status_filter.empty()) {
        sqlite3_bind_text(stmt, 1, status_filter.c_str(), -1, SQLITE_TRANSIENT);
    }
    std::vector<AlertEvent> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AlertEvent e;
        e.id = sqlite3_column_int64(stmt, 0);
        e.rule_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        e.run_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        e.sink = alert_sink_from_string(
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)));
        e.target_ref = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        e.payload_json = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        e.status = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        e.attempts = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 7));
        e.next_attempt_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 8));
        e.signature_hmac = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 9));
        e.last_error = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 10));
        out.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    return out;
}

core::Result<std::size_t> AlertManager::deliver_pending(const TransportFn& transport,
                                                        std::uint64_t now_override_ms) {
    auto pending = list_queue("pending");
    if (!pending.ok()) return pending.error();
    const std::uint64_t now = (now_override_ms > 0) ? now_override_ms : now_ms();
    std::size_t delivered = 0;

    for (const auto& ev : pending.value()) {
        if (ev.next_attempt_ms > now) continue;
        std::string err;
        bool ok = transport ? transport(ev, err) : true;
        err = redact_secrets(err);

        sqlite3_stmt* stmt = nullptr;
        if (ok) {
            const char* up =
                "UPDATE ml_alert_queue SET status='delivered', attempts=attempts+1, last_error='' WHERE id=?1;";
            if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(stmt, 1, ev.id);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
            ++delivered;
        } else {
            std::uint32_t next_attempts = ev.attempts + 1;
            std::uint64_t backoff_ms = static_cast<std::uint64_t>(1000) << std::min<std::uint32_t>(next_attempts, 6);
            std::string next_status = (next_attempts >= 5) ? "failed" : "pending";
            const char* up =
                "UPDATE ml_alert_queue SET status=?1, attempts=?2, next_attempt_ms=?3, last_error=?4 WHERE id=?5;";
            if (sqlite3_prepare_v2(db_, up, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, next_status.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(stmt, 2, static_cast<int>(next_attempts));
                sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(now + backoff_ms));
                sqlite3_bind_text(stmt, 4, err.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(stmt, 5, ev.id);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
    }
    return delivered;
}

bool AlertManager::default_transport(const AlertEvent& ev, std::string& err_out) {
    if (ev.sink == AlertSink::Desktop) {
        std::cerr << "[zwirl-alert] " << ev.payload_json << "\n";
        return true;
    }
    if (ev.sink == AlertSink::Command) {
        if (ev.target_ref.empty()) {
            err_out = "empty command target";
            return false;
        }
        const int rc = std::system(ev.target_ref.c_str());
        if (rc != 0) err_out = "command exited with " + std::to_string(rc);
        return rc == 0;
    }
    auto resolve_target_ref = [](const std::string& ref) -> std::string {
        if (!ref.empty() && ref.front() == '$') {
            const char* env_v = std::getenv(ref.substr(1).c_str());
            return env_v != nullptr ? std::string(env_v) : std::string{};
        }
        if (ref.rfind("env:", 0) == 0) {
            const char* env_v = std::getenv(ref.substr(4).c_str());
            return env_v != nullptr ? std::string(env_v) : std::string{};
        }
        return ref;
    };

    if (ev.sink == AlertSink::Smtp) {
        std::string target = resolve_target_ref(ev.target_ref);
        if (target.empty()) {
            const char* env_h = std::getenv("ZWIRL_SMTP_URL");
            if (env_h) target = env_h;
        }
        if (target.rfind("smtp://", 0) != 0) {
            err_out = "Invalid SMTP target (expected smtp://host[:port][?from=...&to=...] or $ENV_VAR)";
            return false;
        }
        std::string rest = target.substr(7);
        std::string query;
        const auto qpos = rest.find('?');
        if (qpos != std::string::npos) {
            query = rest.substr(qpos + 1);
            rest = rest.substr(0, qpos);
        }
        const auto sl = rest.find('/');
        if (sl != std::string::npos) rest = rest.substr(0, sl);
        std::string host = rest;
        std::string port = "25";
        const auto colon = rest.rfind(':');
        if (colon != std::string::npos) {
            host = rest.substr(0, colon);
            port = rest.substr(colon + 1);
        }
        std::string from_addr = "zwirl@localhost";
        std::string to_addr = "alerts@localhost";
        if (const char* ef = std::getenv("ZWIRL_SMTP_FROM")) from_addr = ef;
        if (const char* et = std::getenv("ZWIRL_SMTP_TO")) to_addr = et;
        std::istringstream qss(query);
        std::string kv;
        while (std::getline(qss, kv, '&')) {
            const auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            const auto k = kv.substr(0, eq);
            const auto v = kv.substr(eq + 1);
            if (k == "from" && !v.empty()) from_addr = v;
            if (k == "to" && !v.empty()) to_addr = v;
        }
        if (host.empty()) {
            err_out = "SMTP host is empty";
            return false;
        }

#ifdef _WIN32
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            err_out = "WSAStartup failed";
            return false;
        }
#endif
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || res == nullptr) {
            err_out = "Failed to resolve SMTP host";
            return false;
        }
#ifdef _WIN32
        SOCKET sock = INVALID_SOCKET;
#else
        int sock = -1;
#endif
        for (auto* p = res; p != nullptr; p = p->ai_next) {
            sock = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
#ifdef _WIN32
            if (sock == INVALID_SOCKET) continue;
            DWORD tv = 5000;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
            if (::connect(sock, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) break;
            ::closesocket(sock);
            sock = INVALID_SOCKET;
#else
            if (sock < 0) continue;
            timeval tv{5, 0};
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            if (::connect(sock, p->ai_addr, p->ai_addrlen) == 0) break;
            ::close(sock);
            sock = -1;
#endif
        }
        ::freeaddrinfo(res);
#ifdef _WIN32
        if (sock == INVALID_SOCKET) {
#else
        if (sock < 0) {
#endif
            err_out = "Failed to connect to SMTP server";
            return false;
        }

        auto smtp_read_code = [&]() -> int {
            char rbuf[512];
#ifdef _WIN32
            const int rn = ::recv(sock, rbuf, sizeof(rbuf) - 1, 0);
#else
            const ssize_t rn = ::recv(sock, rbuf, sizeof(rbuf) - 1, 0);
#endif
            if (rn < 3) return 0;
            rbuf[rn] = '\0';
            return std::atoi(rbuf);
        };
        auto smtp_cmd = [&](const std::string& cmd, int expected_min, int expected_max) -> bool {
            const std::string line = cmd + "\r\n";
#ifdef _WIN32
            ::send(sock, line.data(), static_cast<int>(line.size()), 0);
#else
            (void)::send(sock, line.data(), line.size(), 0);
#endif
            const int c = smtp_read_code();
            if (c < expected_min || c > expected_max) {
                err_out = "SMTP unexpected response " + std::to_string(c) + " for " + cmd;
                return false;
            }
            return true;
        };

        bool ok = true;
        const int greet = smtp_read_code();
        if (greet < 200 || greet >= 400) {
            err_out = "SMTP greeting failed: " + std::to_string(greet);
            ok = false;
        }
        if (ok) ok = smtp_cmd("EHLO zwirl.local", 200, 299);
        if (ok) ok = smtp_cmd("MAIL FROM:<" + from_addr + ">", 200, 299);
        if (ok) ok = smtp_cmd("RCPT TO:<" + to_addr + ">", 200, 299);
        if (ok) ok = smtp_cmd("DATA", 300, 399);
        if (ok) {
            std::ostringstream msg;
            msg << "From: " << from_addr << "\r\n"
                << "To: " << to_addr << "\r\n"
                << "Subject: [Zwirl Alert] " << ev.rule_id << " (" << ev.run_id << ")\r\n"
                << "X-Zwirl-Signature: sha256=" << ev.signature_hmac << "\r\n\r\n"
                << ev.payload_json << "\r\n.\r\n";
            const std::string mstr = msg.str();
#ifdef _WIN32
            ::send(sock, mstr.data(), static_cast<int>(mstr.size()), 0);
#else
            (void)::send(sock, mstr.data(), mstr.size(), 0);
#endif
            const int dc = smtp_read_code();
            if (dc < 200 || dc >= 300) {
                err_out = "SMTP DATA rejected: " + std::to_string(dc);
                ok = false;
            }
        }
        if (ok) {
            const std::string q = "QUIT\r\n";
#ifdef _WIN32
            ::send(sock, q.data(), static_cast<int>(q.size()), 0);
#else
            (void)::send(sock, q.data(), q.size(), 0);
#endif
        }
#ifdef _WIN32
        ::closesocket(sock);
#else
        ::close(sock);
#endif
        return ok;
    }

    // Webhook / Slack / Discord / Teams: resolve target_ref ($VAR or env:VAR)
    std::string url = resolve_target_ref(ev.target_ref);
    const bool is_https = (url.rfind("https://", 0) == 0);
    const bool is_http = (url.rfind("http://", 0) == 0);
    if (!is_http && !is_https) {
        err_out = "Invalid webhook target URL";
        return false;
    }

    std::string body = ev.payload_json;
    if (ev.sink == AlertSink::Slack || ev.sink == AlertSink::Teams) {
        body = nlohmann::json{{"text", ev.payload_json}}.dump();
    } else if (ev.sink == AlertSink::Discord) {
        body = nlohmann::json{{"content", ev.payload_json}}.dump();
    }

    if (is_https) {
#ifdef _WIN32
        std::string rest = url.substr(8);
        std::string path = "/";
        const auto slash = rest.find('/');
        if (slash != std::string::npos) {
            path = rest.substr(slash);
            rest = rest.substr(0, slash);
        }
        std::string host = rest;
        INTERNET_PORT port_num = INTERNET_DEFAULT_HTTPS_PORT;
        const auto colon = rest.rfind(':');
        if (colon != std::string::npos) {
            host = rest.substr(0, colon);
            port_num = static_cast<INTERNET_PORT>(std::atoi(rest.substr(colon + 1).c_str()));
        }
        auto to_wide = [](const std::string& s) -> std::wstring {
            if (s.empty()) return {};
            const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            std::wstring w(static_cast<std::size_t>(n), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
            return w;
        };
        HINTERNET hSession = ::WinHttpOpen(L"Zwirl/0.2.3", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) {
            err_out = "WinHttpOpen failed";
            return false;
        }
        ::WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 5000);
        HINTERNET hConnect = ::WinHttpConnect(hSession, to_wide(host).c_str(), port_num, 0);
        if (!hConnect) {
            ::WinHttpCloseHandle(hSession);
            err_out = "WinHttpConnect failed";
            return false;
        }
        HINTERNET hRequest = ::WinHttpOpenRequest(
            hConnect, L"POST", to_wide(path).c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            ::WinHttpCloseHandle(hConnect);
            ::WinHttpCloseHandle(hSession);
            err_out = "WinHttpOpenRequest failed";
            return false;
        }
        const std::wstring hdrs =
            L"Content-Type: application/json\r\nX-Zwirl-Signature: sha256=" +
            to_wide(ev.signature_hmac) + L"\r\n";
        BOOL ok = ::WinHttpSendRequest(
            hRequest, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
            const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
            static_cast<DWORD>(body.size()), 0);
        if (ok) ok = ::WinHttpReceiveResponse(hRequest, nullptr);
        DWORD status_code = 0;
        DWORD sz = sizeof(status_code);
        if (ok) {
            ::WinHttpQueryHeaders(hRequest,
                                  WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz,
                                  WINHTTP_NO_HEADER_INDEX);
        } else {
            err_out = "HTTPS request failed (error " + std::to_string(::GetLastError()) + ")";
        }
        ::WinHttpCloseHandle(hRequest);
        ::WinHttpCloseHandle(hConnect);
        ::WinHttpCloseHandle(hSession);
        if (!ok) return false;
        if (status_code < 200 || status_code >= 300) {
            err_out = "HTTPS webhook status " + std::to_string(status_code);
            return false;
        }
        return true;
#else
        int in_pipe[2]{-1, -1};
        int out_pipe[2]{-1, -1};
        if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) {
            err_out = "Failed to create pipe for curl";
            return false;
        }
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::close(in_pipe[1]);
            ::close(out_pipe[0]);
            ::dup2(in_pipe[0], STDIN_FILENO);
            ::dup2(out_pipe[1], STDOUT_FILENO);
            ::close(in_pipe[0]);
            ::close(out_pipe[1]);
            const std::string sig_hdr = "X-Zwirl-Signature: sha256=" + ev.signature_hmac;
            const char* argv_c[] = {
                "curl", "-sS", "-o", "/dev/null", "-w", "%{http_code}",
                "--max-time", "10", "-X", "POST",
                "-H", "Content-Type: application/json",
                "-H", sig_hdr.c_str(),
                "--data-binary", "@-",
                url.c_str(), nullptr};
            ::execvp("curl", const_cast<char* const*>(argv_c));
            _exit(127);
        }
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);
        std::size_t off = 0;
        while (off < body.size()) {
            const ssize_t w = ::write(in_pipe[1], body.data() + off, body.size() - off);
            if (w <= 0) break;
            off += static_cast<std::size_t>(w);
        }
        ::close(in_pipe[1]);
        char cbuf[32]{};
        const ssize_t rn = ::read(out_pipe[0], cbuf, sizeof(cbuf) - 1);
        ::close(out_pipe[0]);
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        const int code = (rn > 0) ? std::atoi(cbuf) : 0;
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || code < 200 || code >= 300) {
            err_out = "HTTPS webhook failed (status " + std::to_string(code) + ")";
            return false;
        }
        return true;
#endif
    }

    std::string rest = url.substr(7);
    std::string path = "/";
    const auto slash = rest.find('/');
    if (slash != std::string::npos) {
        path = rest.substr(slash);
        rest = rest.substr(0, slash);
    }
    std::string host = rest;
    std::string port = "80";
    const auto colon = rest.rfind(':');
    if (colon != std::string::npos) {
        host = rest.substr(0, colon);
        port = rest.substr(colon + 1);
    }

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        err_out = "WSAStartup failed";
        return false;
    }
#endif
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || res == nullptr) {
        err_out = "Failed to resolve webhook host";
        return false;
    }

#ifdef _WIN32
    SOCKET sock = INVALID_SOCKET;
#else
    int sock = -1;
#endif
    for (auto* p = res; p != nullptr; p = p->ai_next) {
        sock = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
#ifdef _WIN32
        if (sock == INVALID_SOCKET) continue;
        DWORD tv = 5000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        if (sock < 0) continue;
        timeval tv{5, 0};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
#ifdef _WIN32
        if (::connect(sock, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) {
#else
        if (::connect(sock, p->ai_addr, p->ai_addrlen) == 0) {
#endif
            break;
        }
#ifdef _WIN32
        ::closesocket(sock);
        sock = INVALID_SOCKET;
#else
        ::close(sock);
        sock = -1;
#endif
    }
    ::freeaddrinfo(res);

#ifdef _WIN32
    if (sock == INVALID_SOCKET) {
#else
    if (sock < 0) {
#endif
        err_out = "Failed to connect to webhook endpoint";
        return false;
    }

    std::ostringstream req;
    req << "POST " << path << " HTTP/1.1\r\n"
        << "Host: " << host << ":" << port << "\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "X-Zwirl-Signature: sha256=" << ev.signature_hmac << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    const std::string req_str = req.str();
#ifdef _WIN32
    const int sent = ::send(sock, req_str.data(), static_cast<int>(req_str.size()), 0);
#else
    const ssize_t sent = ::send(sock, req_str.data(), req_str.size(), 0);
#endif
    char rbuf[512];
    std::string resp;
    if (sent > 0) {
#ifdef _WIN32
        const int rn = ::recv(sock, rbuf, sizeof(rbuf) - 1, 0);
#else
        const ssize_t rn = ::recv(sock, rbuf, sizeof(rbuf) - 1, 0);
#endif
        if (rn > 0) resp.assign(rbuf, static_cast<std::size_t>(rn));
    }
#ifdef _WIN32
    ::closesocket(sock);
#else
    ::close(sock);
#endif

    const auto sp = resp.find(' ');
    if (sp == std::string::npos || resp.size() < sp + 4) {
        err_out = "No HTTP status from webhook endpoint";
        return false;
    }
    const int code = std::atoi(resp.substr(sp + 1, 3).c_str());
    if (code < 200 || code >= 300) {
        err_out = "Webhook HTTP status " + std::to_string(code);
        return false;
    }
    return true;
}

}  // namespace zwirl::ml
