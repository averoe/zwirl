#include "zwirl/hub/hub_server.hpp"

#include "zwirl/core/hash.hpp"
#include "zwirl/core/snapshot.hpp"
#include "zwirl/security/rbac.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

namespace zwirl::hub {

namespace {

void close_socket(SocketHandle s) noexcept {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

std::optional<std::uint64_t> parse_u64_strict(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
    if (sv.empty()) return std::nullopt;
    std::uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return val;
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_safe_rel_path(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.front() == '\\') return false;
    if (path.find("..") != std::string_view::npos) return false;
    return true;
}

std::string make_http_response(int status,
                               std::string_view status_text,
                               std::string_view content_type,
                               std::string_view body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text << "\r\n"
        << "Access-Control-Allow-Origin: http://127.0.0.1\r\n"
        << "Access-Control-Allow-Methods: GET, POST, PUT, OPTIONS\r\n"
        << "Access-Control-Allow-Headers: Authorization, Content-Type\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n";
    std::string out = oss.str();
    out.append(body);
    return out;
}

std::string json_err(int code, std::string_view msg) {
    return make_http_response(code, "Error", "application/json",
                              nlohmann::json{{"error", msg}}.dump());
}

}  // namespace

struct HubServer::Impl {
    HubServerConfig config;
    sync::LocalHub backend;
    std::atomic<bool> running{false};
    SocketHandle listen_sock{kInvalidSocket};
    std::uint16_t bound_port{0};
    std::thread accept_thread;
    std::mutex queue_mu;
    std::condition_variable queue_cv;
    std::queue<SocketHandle> client_queue;
    std::vector<std::thread> worker_threads;

    struct TokenRecord {
        std::string token_sha256;
        std::string actor_id;
        std::string role;  // viewer | contributor | approver | admin
        std::int64_t expires_at_epoch_s{0};
        bool revoked{false};
    };
    std::mutex rbac_mu;
    std::vector<TokenRecord> rbac_tokens;
    security::AuditLog audit_log;
    std::unordered_map<std::string, std::vector<std::int64_t>> auth_failures;

    explicit Impl(HubServerConfig cfg)
        : config(std::move(cfg)), backend(config.data_dir) {
        load_rbac_tokens();
    }

    static std::int64_t epoch_s() {
        using namespace std::chrono;
        return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
    }

    static int role_rank(std::string_view r) noexcept {
        if (r == "admin") return 4;
        if (r == "approver") return 3;
        if (r == "contributor") return 2;
        if (r == "viewer") return 1;
        return 0;
    }

    void load_rbac_tokens() {
        const auto p = config.data_dir / "rbac_tokens.json";
        std::ifstream in(p);
        if (!in.is_open()) return;
        auto j = nlohmann::json::parse(in, nullptr, false);
        if (!j.is_array()) return;
        std::lock_guard<std::mutex> lk(rbac_mu);
        rbac_tokens.clear();
        for (const auto& item : j) {
            TokenRecord tr;
            tr.token_sha256 = item.value("token_sha256", "");
            tr.actor_id = item.value("actor_id", "");
            tr.role = item.value("role", "viewer");
            tr.expires_at_epoch_s = item.value("expires_at_epoch_s", std::int64_t{0});
            tr.revoked = item.value("revoked", false);
            if (!tr.token_sha256.empty() && !tr.actor_id.empty()) {
                rbac_tokens.push_back(std::move(tr));
            }
        }
    }

    void save_rbac_tokens_locked() const {
        std::error_code ec;
        std::filesystem::create_directories(config.data_dir, ec);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& tr : rbac_tokens) {
            arr.push_back({{"token_sha256", tr.token_sha256},
                           {"actor_id", tr.actor_id},
                           {"role", tr.role},
                           {"expires_at_epoch_s", tr.expires_at_epoch_s},
                           {"revoked", tr.revoked}});
        }
        std::ofstream out(config.data_dir / "rbac_tokens.json", std::ios::trunc);
        if (out.is_open()) out << arr.dump(2) << "\n";
    }

    void worker_loop() {
        while (true) {
            SocketHandle client = kInvalidSocket;
            {
                std::unique_lock<std::mutex> lk(queue_mu);
                queue_cv.wait(lk, [this] {
                    return !client_queue.empty() || !running.load(std::memory_order_acquire);
                });
                if (client_queue.empty() && !running.load(std::memory_order_acquire)) {
                    return;
                }
                client = client_queue.front();
                client_queue.pop();
            }
            try {
                handle_client(client);
            } catch (...) {
                close_socket(client);
            }
        }
    }

    std::string handle_request(std::string_view method,
                               std::string_view target,
                               const std::string& auth_header,
                               std::string_view body) {
        if (method == "OPTIONS") {
            return make_http_response(204, "No Content", "text/plain", "");
        }
        if (target == "/healthz" && method == "GET") {
            return make_http_response(200, "OK", "application/json", R"({"status":"ok"})");
        }

        std::string actor = "anonymous";
        std::string role = "admin";
        {
            std::lock_guard<std::mutex> lk(rbac_mu);
            const std::int64_t now = epoch_s();
            auto& fails = auth_failures["client"];
            std::erase_if(fails, [now](std::int64_t ts) { return (now - ts) > 60; });
            if (fails.size() >= 10) {
                audit_log.record("unknown", std::string(method) + " " + std::string(target),
                                 std::string(target), false, "rate_limited");
                return json_err(429, "too many failed auth attempts");
            }
            if (!config.auth_token.empty() || !rbac_tokens.empty()) {
                std::string token;
                if (auth_header.rfind("Bearer ", 0) == 0) {
                    token = auth_header.substr(7);
                }
                bool authed = false;
                if (!config.auth_token.empty() && token == config.auth_token) {
                    actor = "admin";
                    role = "admin";
                    authed = true;
                } else if (!token.empty()) {
                    const std::string th = core::sha256_hex(
                        std::as_bytes(std::span{token.data(), token.size()}));
                    for (const auto& tr : rbac_tokens) {
                        if (tr.token_sha256 == th && !tr.revoked &&
                            (tr.expires_at_epoch_s == 0 || now < tr.expires_at_epoch_s)) {
                            actor = tr.actor_id;
                            role = tr.role;
                            authed = true;
                            break;
                        }
                    }
                }
                if (!authed) {
                    fails.push_back(now);
                    audit_log.record("unknown", std::string(method) + " " + std::string(target),
                                     std::string(target), false, "unauthorized");
                    return json_err(401, "unauthorized");
                }
            }
        }

        const auto q_pos = target.find('?');
        const std::string_view path =
            (q_pos == std::string_view::npos) ? target : target.substr(0, q_pos);
        const std::string_view query =
            (q_pos == std::string_view::npos) ? std::string_view{} : target.substr(q_pos + 1);

        // Enforce RBAC role per endpoint
        int required_rank = 1;  // viewer
        if (path.rfind("/v1/admin/", 0) == 0) {
            required_rank = 4;  // admin
        } else if (path == "/v1/models/promote") {
            required_rank = 3;  // approver
        } else if (method == "POST" || method == "PUT" || method == "DELETE") {
            required_rank = 2;  // contributor
        }
        if (role_rank(role) < required_rank) {
            std::lock_guard<std::mutex> lk(rbac_mu);
            audit_log.record(actor, std::string(method) + " " + std::string(path),
                             std::string(path), false, "forbidden_role_" + role);
            return json_err(403, "forbidden");
        }
        {
            std::lock_guard<std::mutex> lk(rbac_mu);
            audit_log.record(actor, std::string(method) + " " + std::string(path),
                             std::string(path), true, "allowed");
        }

        if (path == "/v1/admin/tokens" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.contains("actor_id") || !j.contains("token")) {
                return json_err(400, "expected actor_id, token, optional role, expires_in_s");
            }
            const std::string tok = j.value("token", "");
            const std::string act = j.value("actor_id", "");
            const std::string r = j.value("role", "viewer");
            if (tok.empty() || act.empty() || role_rank(r) == 0) {
                return json_err(400, "invalid actor_id, token, or role");
            }
            const std::int64_t exp_in = j.value("expires_in_s", std::int64_t{0});
            TokenRecord tr;
            tr.token_sha256 = core::sha256_hex(std::as_bytes(std::span{tok.data(), tok.size()}));
            tr.actor_id = act;
            tr.role = r;
            tr.expires_at_epoch_s = (exp_in > 0) ? (epoch_s() + exp_in) : 0;
            std::lock_guard<std::mutex> lk(rbac_mu);
            rbac_tokens.push_back(std::move(tr));
            save_rbac_tokens_locked();
            return make_http_response(200, "OK", "application/json", R"({"ok":true})");
        }

        if (path == "/v1/admin/revoke" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.contains("actor_id")) {
                return json_err(400, "expected actor_id");
            }
            const std::string act = j.value("actor_id", "");
            std::lock_guard<std::mutex> lk(rbac_mu);
            std::size_t count = 0;
            for (auto& tr : rbac_tokens) {
                if (tr.actor_id == act && !tr.revoked) {
                    tr.revoked = true;
                    ++count;
                }
            }
            save_rbac_tokens_locked();
            return make_http_response(200, "OK", "application/json",
                                      nlohmann::json{{"revoked", count}}.dump());
        }

        if (path == "/v1/audit" && method == "GET") {
            std::lock_guard<std::mutex> lk(rbac_mu);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& e : audit_log.entries()) {
                arr.push_back({{"seq", e.seq},
                               {"actor_id", e.actor_id},
                               {"action", e.action},
                               {"resource", e.resource},
                               {"allowed", e.allowed},
                               {"reason", e.reason},
                               {"entry_hash", e.entry_hash.prefixed()}});
            }
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{{"chain_valid", audit_log.verify_chain()}, {"entries", std::move(arr)}}
                    .dump());
        }

        if (path == "/v1/hello" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return json_err(400, "invalid json");
            auto pid = core::UuidV7::parse(j.value("project_id", ""));
            auto wid = core::UuidV7::parse(j.value("workspace_id", ""));
            if (!pid || !wid) return json_err(400, "invalid ids");

            sync::HelloMessage msg;
            msg.project_id = pid.value();
            msg.workspace_id = wid.value();
            msg.device_id = j.value("device_id", "");
            msg.cursor_seq = j.value("cursor_seq", std::uint64_t{0});

            auto w = backend.hello(msg);
            if (!w) return json_err(500, w.error().message);
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{
                    {"workspace_head",
                     w.value().workspace_head ? w.value().workspace_head->prefixed() : ""},
                    {"device_head",
                     w.value().device_head ? w.value().device_head->prefixed() : ""},
                    {"server_seq", w.value().server_seq},
                }
                    .dump());
        }

        if (path == "/v1/objects/want" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.contains("hashes") || !j["hashes"].is_array()) {
                return json_err(400, "invalid json");
            }
            std::vector<core::Blake3Hash> candidates;
            for (const auto& item : j["hashes"]) {
                auto h = core::Blake3Hash::parse(item.get<std::string>());
                if (h) candidates.push_back(h.value());
            }
            auto want = backend.want_objects(candidates);
            if (!want) return json_err(500, want.error().message);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& h : want.value()) arr.push_back(h.prefixed());
            return make_http_response(200, "OK", "application/json",
                                      nlohmann::json{{"want", std::move(arr)}}.dump());
        }

        if (path.starts_with("/v1/objects/")) {
            const std::string_view hash_str = path.substr(std::string_view("/v1/objects/").size());
            auto h = core::Blake3Hash::parse(hash_str);
            if (!h) return json_err(400, "invalid hash");

            if (method == "PUT") {
                auto put = backend.put_object(
                    h.value(), std::as_bytes(std::span{body.data(), body.size()}));
                if (!put) return json_err(400, put.error().message);
                return make_http_response(200, "OK", "application/json", R"({"ok":true})");
            }
            if (method == "GET") {
                auto get = backend.get_object(h.value());
                if (!get) return json_err(404, get.error().message);
                return make_http_response(
                    200, "OK", "application/octet-stream",
                    std::string_view(reinterpret_cast<const char*>(get.value().data()),
                                     get.value().size()));
            }
        }

        if (path == "/v1/snapshots" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return json_err(400, "invalid json");
            auto id = core::Blake3Hash::parse(j.value("id", ""));
            auto tree = core::Blake3Hash::parse(j.value("tree", ""));
            auto cid = core::UuidV7::parse(j.value("change_id", ""));
            if (!id || !tree || !cid) return json_err(400, "invalid snapshot fields");

            core::SnapshotRecord snap;
            snap.id = id.value();
            snap.tree = tree.value();
            snap.change_id = cid.value();
            snap.kind = core::parse_snapshot_kind(j.value("kind", "checkpoint"));
            if (j.contains("parents") && j["parents"].is_array()) {
                for (const auto& p : j["parents"]) {
                    auto ph = core::Blake3Hash::parse(p.get<std::string>());
                    if (ph) snap.parents.push_back(ph.value());
                }
            }
            if (j.contains("authors") && j["authors"].is_array()) {
                for (const auto& a : j["authors"]) snap.authors.push_back(a.get<std::string>());
            }
            auto res = backend.put_snapshot(snap);
            if (!res) return json_err(400, res.error().message);
            return make_http_response(200, "OK", "application/json", R"({"ok":true})");
        }

        if (path.starts_with("/v1/snapshots/") && method == "GET") {
            const std::string_view hash_str =
                path.substr(std::string_view("/v1/snapshots/").size());
            auto h = core::Blake3Hash::parse(hash_str);
            if (!h) return json_err(400, "invalid snapshot hash");
            auto res = backend.get_snapshot(h.value());
            if (!res || !res.value().has_value()) return json_err(404, "not found");
            const auto& s = *res.value();
            nlohmann::json p_arr = nlohmann::json::array();
            for (const auto& p : s.parents) p_arr.push_back(p.prefixed());
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{
                    {"id", s.id.prefixed()},
                    {"tree", s.tree.prefixed()},
                    {"parents", std::move(p_arr)},
                    {"change_id", s.change_id.to_string()},
                    {"authors", s.authors},
                    {"kind", core::to_string(s.kind)},
                }
                    .dump());
        }

        if (path == "/v1/events/push" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.contains("events") || !j["events"].is_array()) {
                return json_err(400, "invalid json");
            }
            std::vector<core::JournalEvent> evs;
            for (const auto& ej : j["events"]) {
                auto eid = core::UuidV7::parse(ej.value("event_id", ""));
                auto pid = core::UuidV7::parse(ej.value("project_id", ""));
                auto wid = core::UuidV7::parse(ej.value("workspace_id", ""));
                if (!eid || !pid || !wid) return json_err(400, "invalid event ids");
                const std::string payload = ej.value("payload", "");
                auto pj = nlohmann::json::parse(payload, nullptr, false);
                if (pj.is_object() && pj.contains("path") && pj["path"].is_string()) {
                    if (!is_safe_rel_path(pj["path"].get<std::string>())) {
                        return json_err(400, "unsafe path rejected");
                    }
                }
                core::JournalEvent ev;
                ev.event_id = eid.value();
                ev.project_id = pid.value();
                ev.workspace_id = wid.value();
                ev.device_id = ej.value("device_id", "");
                ev.seq = ej.value("seq", std::uint64_t{0});
                ev.payload_json = payload;
                if (ej.contains("objects") && ej["objects"].is_array()) {
                    for (const auto& o : ej["objects"]) {
                        auto oh = core::Blake3Hash::parse(o.get<std::string>());
                        if (oh) ev.objects.push_back(oh.value());
                    }
                }
                evs.push_back(std::move(ev));
            }
            auto ack = backend.push_events(evs);
            if (!ack) return json_err(400, ack.error().message);
            return make_http_response(200, "OK", "application/json",
                                      nlohmann::json{{"server_seq", ack.value()}}.dump());
        }

        if (path == "/v1/events/replay" && method == "GET") {
            std::string pid_str;
            std::uint64_t after = 0;
            std::istringstream qs{std::string(query)};
            std::string kv;
            while (std::getline(qs, kv, '&')) {
                const auto eq = kv.find('=');
                if (eq == std::string::npos) continue;
                const auto k = kv.substr(0, eq);
                const auto v = kv.substr(eq + 1);
                if (k == "project_id") pid_str = v;
                else if (k == "after_seq") {
                    auto parsed = parse_u64_strict(v);
                    if (!parsed) return json_err(400, "invalid after_seq");
                    after = *parsed;
                }
            }
            auto pid = core::UuidV7::parse(pid_str);
            if (!pid) return json_err(400, "invalid project_id");
            auto evs = backend.replay_events(pid.value(), after);
            if (!evs) return json_err(500, evs.error().message);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& he : evs.value()) {
                arr.push_back({{"server_seq", he.server_seq},
                               {"event_id", he.event.event_id.to_string()},
                               {"device_id", he.event.device_id},
                               {"seq", he.event.seq}});
            }
            return make_http_response(200, "OK", "application/json",
                                      nlohmann::json{{"events", std::move(arr)}}.dump());
        }

        if (path == "/v1/heads/device" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return json_err(400, "invalid json");
            auto wid = core::UuidV7::parse(j.value("workspace_id", ""));
            auto h = core::Blake3Hash::parse(j.value("head", ""));
            if (!wid || !h) return json_err(400, "invalid fields");
            auto res = backend.update_device_head(wid.value(), j.value("device_id", ""), h.value());
            if (!res) return json_err(500, res.error().message);
            return make_http_response(200, "OK", "application/json", R"({"ok":true})");
        }

        if (path == "/v1/heads/workspace/move" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return json_err(400, "invalid json");
            auto wid = core::UuidV7::parse(j.value("workspace_id", ""));
            auto nh = core::Blake3Hash::parse(j.value("new_head", ""));
            if (!wid || !nh) return json_err(400, "invalid fields");
            std::optional<core::Blake3Hash> exp;
            if (j.contains("expected_head") && j["expected_head"].is_string() &&
                !j["expected_head"].get<std::string>().empty()) {
                auto eh = core::Blake3Hash::parse(j["expected_head"].get<std::string>());
                if (eh) exp = eh.value();
            }
            auto res = backend.move_workspace_head(wid.value(), exp, nh.value());
            if (!res) return json_err(500, res.error().message);
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{
                    {"moved", res.value().moved},
                    {"current_head",
                     res.value().current_head ? res.value().current_head->prefixed() : ""},
                }
                    .dump());
        }

        if (path.starts_with("/v1/heads/workspace/") && method == "GET") {
            auto wid = core::UuidV7::parse(
                path.substr(std::string_view("/v1/heads/workspace/").size()));
            if (!wid) return json_err(400, "invalid workspace_id");
            auto res = backend.get_workspace_head(wid.value());
            if (!res) return json_err(500, res.error().message);
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{{"head", res.value() ? res.value()->prefixed() : ""}}.dump());
        }

        if (path == "/v1/heads/shared/move" && method == "POST") {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return json_err(400, "invalid json");
            auto pid = core::UuidV7::parse(j.value("project_id", ""));
            auto nh = core::Blake3Hash::parse(j.value("new_head", ""));
            if (!pid || !nh) return json_err(400, "invalid fields");
            std::optional<core::Blake3Hash> exp;
            if (j.contains("expected_head") && j["expected_head"].is_string() &&
                !j["expected_head"].get<std::string>().empty()) {
                auto eh = core::Blake3Hash::parse(j["expected_head"].get<std::string>());
                if (eh) exp = eh.value();
            }
            auto res = backend.move_shared_head(pid.value(), exp, nh.value());
            if (!res) return json_err(500, res.error().message);
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{
                    {"moved", res.value().moved},
                    {"current_head",
                     res.value().current_head ? res.value().current_head->prefixed() : ""},
                }
                    .dump());
        }

        if (path.starts_with("/v1/heads/shared/") && method == "GET") {
            auto pid = core::UuidV7::parse(
                path.substr(std::string_view("/v1/heads/shared/").size()));
            if (!pid) return json_err(400, "invalid project_id");
            auto res = backend.get_shared_head(pid.value());
            if (!res) return json_err(500, res.error().message);
            return make_http_response(
                200, "OK", "application/json",
                nlohmann::json{{"head", res.value() ? res.value()->prefixed() : ""}}.dump());
        }

        return json_err(404, "not found");
    }

    void handle_client(SocketHandle client) {
        // Set socket receive timeout to prevent hanging
#ifdef _WIN32
        DWORD timeout = 5000;  // 5 seconds
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval timeout{};
        timeout.tv_sec = 5;
        timeout.tv_usec = 0;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

        std::string raw;
        char buf[8192];
        std::size_t header_end = std::string::npos;
        std::size_t content_length = 0;

#ifdef _WIN32
        while (raw.size() < config.max_body_bytes + 16384) {
            const int n = ::recv(client, buf, sizeof(buf), 0);
#else
        while (raw.size() < config.max_body_bytes + 16384) {
            const ssize_t n = ::recv(client, buf, sizeof(buf), 0);
#endif
            if (n <= 0) break;
            raw.append(buf, static_cast<std::size_t>(n));
            if (header_end == std::string::npos) {
                header_end = raw.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    const std::string hdrs_lower = to_lower(raw.substr(0, header_end));
                    const auto cl_pos = hdrs_lower.find("content-length:");
                    if (cl_pos != std::string::npos) {
                        const auto val_start = cl_pos + 15;
                        const auto line_end = hdrs_lower.find("\r\n", val_start);
                        const std::string_view cl_sv =
                            std::string_view(hdrs_lower).substr(
                                val_start,
                                line_end == std::string::npos ? std::string_view::npos
                                                              : (line_end - val_start));
                        const auto parsed_cl = parse_u64_strict(cl_sv);
                        if (!parsed_cl) {
                            const std::string resp = json_err(400, "invalid content-length");
#ifdef _WIN32
                            ::send(client, resp.data(), static_cast<int>(resp.size()), 0);
#else
                            (void)::send(client, resp.data(), resp.size(), 0);
#endif
                            close_socket(client);
                            return;
                        }
                        if (*parsed_cl > config.max_body_bytes) {
                            const std::string resp = json_err(413, "payload too large");
#ifdef _WIN32
                            ::send(client, resp.data(), static_cast<int>(resp.size()), 0);
#else
                            (void)::send(client, resp.data(), resp.size(), 0);
#endif
                            close_socket(client);
                            return;
                        }
                        content_length = static_cast<std::size_t>(*parsed_cl);
                    }
                }
            }
            if (header_end != std::string::npos &&
                raw.size() >= header_end + 4 + content_length) {
                break;
            }
        }

        if (header_end == std::string::npos) {
            close_socket(client);
            return;
        }

        const std::string header_block = raw.substr(0, header_end);
        const std::string body = raw.substr(header_end + 4, content_length);

        std::istringstream hss(header_block);
        std::string request_line;
        std::getline(hss, request_line);
        if (!request_line.empty() && request_line.back() == '\r') request_line.pop_back();

        std::istringstream rls(request_line);
        std::string method;
        std::string target;
        rls >> method >> target;

        std::string auth_header;
        std::string line;
        while (std::getline(hss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto colon = line.find(':');
            if (colon != std::string::npos) {
                if (to_lower(line.substr(0, colon)) == "authorization") {
                    auth_header = line.substr(colon + 1);
                    while (!auth_header.empty() && auth_header.front() == ' ') {
                        auth_header.erase(auth_header.begin());
                    }
                }
            }
        }

        const std::string resp = handle_request(method, target, auth_header, body);
        std::size_t sent = 0;
        while (sent < resp.size()) {
#ifdef _WIN32
            const int n = ::send(client, resp.data() + sent,
                                 static_cast<int>(resp.size() - sent), 0);
#else
            const ssize_t n = ::send(client, resp.data() + sent, resp.size() - sent, 0);
#endif
            if (n <= 0) break;
            sent += static_cast<std::size_t>(n);
        }
        close_socket(client);
    }

    void serve_loop() {
        while (running.load(std::memory_order_acquire)) {
#ifdef _WIN32
            // On Windows, use select with timeout to check for incoming connections
            fd_set read_fds;
            FD_ZERO(&read_fds);
            FD_SET(listen_sock, &read_fds);
            
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 50000;  // 50ms timeout
            
            const int select_result = ::select(0, &read_fds, nullptr, nullptr, &tv);
            if (select_result <= 0) continue;
#else
            pollfd pfd{};
            pfd.fd = listen_sock;
            pfd.events = POLLIN;
            const int poll_result = ::poll(&pfd, 1, 50);
            if (poll_result <= 0) continue;
#endif
            SocketHandle client = ::accept(listen_sock, nullptr, nullptr);
            if (client == kInvalidSocket) {
                if (!running.load(std::memory_order_acquire)) break;
                continue;
            }
            {
                std::lock_guard<std::mutex> lk(queue_mu);
                if (client_queue.size() >= 256) {
                    close_socket(client);
                    continue;
                }
                client_queue.push(client);
            }
            queue_cv.notify_one();
        }
    }
};

HubServer::HubServer(HubServerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

HubServer::~HubServer() {
    stop();
}

core::Result<void> HubServer::start() {
    if (impl_->running.load(std::memory_order_acquire)) return core::ok();

    const bool is_loopback = (impl_->config.bind_host == "127.0.0.1" ||
                              impl_->config.bind_host == "::1" ||
                              impl_->config.bind_host == "localhost");
    if (!is_loopback && impl_->config.auth_token.empty()) {
        return core::make_error(
            core::ErrorCode::PermissionDenied,
            "Refusing to bind non-loopback address '" + impl_->config.bind_host +
                "' without an auth token (--token)");
    }

    auto init_res = impl_->backend.init();
    if (!init_res) return init_res;

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return core::make_error(core::ErrorCode::IoError, "WSAStartup failed");
    }
#endif

    impl_->listen_sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (impl_->listen_sock == kInvalidSocket) {
        return core::make_error(core::ErrorCode::IoError, "Failed to create hub socket");
    }

    int opt = 1;
    setsockopt(impl_->listen_sock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(impl_->config.port);
    ::inet_pton(AF_INET, impl_->config.bind_host.c_str(), &addr.sin_addr);

    if (::bind(impl_->listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(impl_->listen_sock, 32) != 0) {
        close_socket(impl_->listen_sock);
        impl_->listen_sock = kInvalidSocket;
        return core::make_error(core::ErrorCode::IoError, "Failed to bind/listen hub socket");
    }

    sockaddr_in actual{};
#ifdef _WIN32
    int len = sizeof(actual);
#else
    socklen_t len = sizeof(actual);
#endif
    if (::getsockname(impl_->listen_sock, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
        impl_->bound_port = ntohs(actual.sin_port);
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->worker_threads.clear();
    const std::size_t n_workers = 8;
    impl_->worker_threads.reserve(n_workers);
    for (std::size_t i = 0; i < n_workers; ++i) {
        impl_->worker_threads.emplace_back([this] { impl_->worker_loop(); });
    }
    impl_->accept_thread = std::thread([this] { impl_->serve_loop(); });
    return core::ok();
}

void HubServer::stop() noexcept {
    if (!impl_) return;
    if (!impl_->running.exchange(false, std::memory_order_acq_rel)) return;
    close_socket(impl_->listen_sock);
    impl_->listen_sock = kInvalidSocket;
    impl_->queue_cv.notify_all();
    if (impl_->accept_thread.joinable()) impl_->accept_thread.join();
    for (auto& t : impl_->worker_threads) {
        if (t.joinable()) t.join();
    }
    impl_->worker_threads.clear();
    std::lock_guard<std::mutex> lk(impl_->queue_mu);
    while (!impl_->client_queue.empty()) {
        close_socket(impl_->client_queue.front());
        impl_->client_queue.pop();
    }
}

std::uint16_t HubServer::port() const noexcept {
    return impl_->bound_port;
}

std::string HubServer::base_url() const {
    return "http://" + impl_->config.bind_host + ":" + std::to_string(impl_->bound_port);
}

}  // namespace zwirl::hub
