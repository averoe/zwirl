#include "zwirl/sync/http_hub.hpp"

#include <nlohmann/json.hpp>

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
using Sock = SOCKET;
constexpr Sock kBadSock = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using Sock = int;
constexpr Sock kBadSock = -1;
#endif

namespace zwirl::sync {

namespace {

void close_sock(Sock s) noexcept {
    if (s == kBadSock) return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

}  // namespace

HttpSyncHub::HttpSyncHub(std::string host, std::uint16_t port, std::string auth_token)
    : host_(std::move(host)), port_(port), auth_token_(std::move(auth_token)) {}

core::Result<HttpSyncHub::HttpResponse> HttpSyncHub::request(
    std::string_view method,
    std::string_view path,
    std::string_view content_type,
    std::string_view body) const {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return core::make_error(core::ErrorCode::IoError, "WSAStartup failed");
    }
#endif

    Sock sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kBadSock) {
        return core::make_error(core::ErrorCode::IoError, "Failed to create socket");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
        close_sock(sock);
        return core::make_error(core::ErrorCode::InvalidArgument, "Invalid hub IP: " + host_);
    }

    if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_sock(sock);
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to connect to hub at " + host_ + ":" +
                                    std::to_string(port_));
    }

    // Set socket timeouts to prevent hanging (10 seconds for send/recv)
#ifdef _WIN32
    DWORD timeout = 10000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval timeout{};
    timeout.tv_sec = 10;
    timeout.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif

    std::ostringstream oss;
    oss << method << " " << path << " HTTP/1.1\r\n"
        << "Host: " << host_ << ":" << port_ << "\r\n"
        << "Connection: close\r\n";
    if (!auth_token_.empty()) {
        oss << "Authorization: Bearer " << auth_token_ << "\r\n";
    }
    if (!body.empty() || method == "POST" || method == "PUT") {
        oss << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n";
    }
    oss << "\r\n";
    std::string req = oss.str();
    req.append(body);

    std::size_t sent = 0;
    while (sent < req.size()) {
#ifdef _WIN32
        const int n = ::send(sock, req.data() + sent, static_cast<int>(req.size() - sent), 0);
#else
        const ssize_t n = ::send(sock, req.data() + sent, req.size() - sent, 0);
#endif
        if (n <= 0) {
            close_sock(sock);
            return core::make_error(core::ErrorCode::IoError, "Socket send failed");
        }
        sent += static_cast<std::size_t>(n);
    }

    std::string raw;
    char buf[8192];
    while (true) {
#ifdef _WIN32
        const int n = ::recv(sock, buf, sizeof(buf), 0);
#else
        const ssize_t n = ::recv(sock, buf, sizeof(buf), 0);
#endif
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    close_sock(sock);

    const auto hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
        return core::make_error(core::ErrorCode::IoError, "Malformed HTTP response");
    }

    const std::string status_line = raw.substr(0, raw.find("\r\n"));
    std::istringstream sls(status_line);
    std::string http_ver;
    int status_code = 0;
    sls >> http_ver >> status_code;

    return HttpResponse{status_code, raw.substr(hdr_end + 4)};
}

core::Result<WelcomeMessage> HttpSyncHub::hello(const HelloMessage& msg) {
    const std::string body = nlohmann::json{
        {"project_id", msg.project_id.to_string()},
        {"workspace_id", msg.workspace_id.to_string()},
        {"device_id", msg.device_id},
        {"cursor_seq", msg.cursor_seq},
    }
                                 .dump();
    auto r = request("POST", "/v1/hello", "application/json", body);
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::PermissionDenied, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    if (j.is_discarded()) return core::make_error(core::ErrorCode::IoError, "Invalid JSON");

    WelcomeMessage w;
    if (const auto s = j.value("workspace_head", ""); !s.empty()) {
        if (auto h = core::Blake3Hash::parse(s)) w.workspace_head = h.value();
    }
    if (const auto s = j.value("device_head", ""); !s.empty()) {
        if (auto h = core::Blake3Hash::parse(s)) w.device_head = h.value();
    }
    w.server_seq = j.value("server_seq", std::uint64_t{0});
    return w;
}

core::Result<std::vector<core::Blake3Hash>> HttpSyncHub::want_objects(
    std::span<const core::Blake3Hash> have_candidates) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& h : have_candidates) arr.push_back(h.prefixed());
    auto r = request("POST", "/v1/objects/want", "application/json",
                     nlohmann::json{{"hashes", std::move(arr)}}.dump());
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    std::vector<core::Blake3Hash> out;
    if (j.is_object() && j.contains("want") && j["want"].is_array()) {
        for (const auto& s : j["want"]) {
            if (auto h = core::Blake3Hash::parse(s.get<std::string>())) {
                out.push_back(h.value());
            }
        }
    }
    return out;
}

core::Result<void> HttpSyncHub::put_object(
    const core::Blake3Hash& expected_hash, std::span<const std::byte> raw_bytes) {
    const std::string_view sv(reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size());
    auto r = request("PUT", "/v1/objects/" + expected_hash.prefixed(),
                     "application/octet-stream", sv);
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::HashMismatch, r.value().body);
    }
    return core::ok();
}

core::Result<std::vector<std::byte>> HttpSyncHub::get_object(const core::Blake3Hash& hash) {
    auto r = request("GET", "/v1/objects/" + hash.prefixed(), "application/octet-stream", "");
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::NotFound, r.value().body);
    }
    const auto& b = r.value().body;
    std::vector<std::byte> out(b.size());
    for (std::size_t i = 0; i < b.size(); ++i) out[i] = static_cast<std::byte>(b[i]);
    return out;
}

core::Result<void> HttpSyncHub::put_snapshot(const core::SnapshotRecord& snap) {
    nlohmann::json p_arr = nlohmann::json::array();
    for (const auto& p : snap.parents) p_arr.push_back(p.prefixed());
    const std::string body = nlohmann::json{
        {"id", snap.id.prefixed()},
        {"tree", snap.tree.prefixed()},
        {"parents", std::move(p_arr)},
        {"change_id", snap.change_id.to_string()},
        {"authors", snap.authors},
        {"kind", core::to_string(snap.kind)},
    }
                                 .dump();
    auto r = request("POST", "/v1/snapshots", "application/json", body);
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    return core::ok();
}

core::Result<std::optional<core::SnapshotRecord>> HttpSyncHub::get_snapshot(
    const core::Blake3Hash& id) {
    auto r = request("GET", "/v1/snapshots/" + id.prefixed(), "application/json", "");
    if (!r) return r.error();
    if (r.value().status == 404) return std::optional<core::SnapshotRecord>{std::nullopt};
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    auto tree = core::Blake3Hash::parse(j.value("tree", ""));
    auto cid = core::UuidV7::parse(j.value("change_id", ""));
    if (!tree || !cid) return core::make_error(core::ErrorCode::CorruptObject, "Invalid snapshot");

    core::SnapshotRecord snap;
    snap.id = id;
    snap.tree = tree.value();
    snap.change_id = cid.value();
    snap.kind = core::parse_snapshot_kind(j.value("kind", "checkpoint"));
    if (j.contains("parents") && j["parents"].is_array()) {
        for (const auto& p : j["parents"]) {
            if (auto ph = core::Blake3Hash::parse(p.get<std::string>())) {
                snap.parents.push_back(ph.value());
            }
        }
    }
    if (j.contains("authors") && j["authors"].is_array()) {
        for (const auto& a : j["authors"]) snap.authors.push_back(a.get<std::string>());
    }
    return std::optional<core::SnapshotRecord>{std::move(snap)};
}

core::Result<std::uint64_t> HttpSyncHub::push_events(std::span<const core::JournalEvent> events) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& ev : events) {
        nlohmann::json objs = nlohmann::json::array();
        for (const auto& o : ev.objects) objs.push_back(o.prefixed());
        arr.push_back(nlohmann::json{
            {"event_id", ev.event_id.to_string()},
            {"project_id", ev.project_id.to_string()},
            {"workspace_id", ev.workspace_id.to_string()},
            {"device_id", ev.device_id},
            {"seq", ev.seq},
            {"objects", std::move(objs)},
            {"payload", ev.payload_json},
        });
    }
    auto r = request("POST", "/v1/events/push", "application/json",
                     nlohmann::json{{"events", std::move(arr)}}.dump());
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    return j.value("server_seq", std::uint64_t{0});
}

core::Result<void> HttpSyncHub::update_device_head(
    const core::UuidV7& workspace_id, std::string_view device_id, const core::Blake3Hash& head) {
    auto r = request("POST", "/v1/heads/device", "application/json",
                     nlohmann::json{
                         {"workspace_id", workspace_id.to_string()},
                         {"device_id", device_id},
                         {"head", head.prefixed()},
                     }
                         .dump());
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    return core::ok();
}

core::Result<MoveHeadResult> HttpSyncHub::move_workspace_head(
    const core::UuidV7& workspace_id,
    const std::optional<core::Blake3Hash>& expected_head,
    const core::Blake3Hash& new_head) {
    auto r = request("POST", "/v1/heads/workspace/move", "application/json",
                     nlohmann::json{
                         {"workspace_id", workspace_id.to_string()},
                         {"expected_head", expected_head ? expected_head->prefixed() : ""},
                         {"new_head", new_head.prefixed()},
                     }
                         .dump());
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    MoveHeadResult res;
    res.moved = j.value("moved", false);
    if (const auto s = j.value("current_head", ""); !s.empty()) {
        if (auto h = core::Blake3Hash::parse(s)) res.current_head = h.value();
    }
    return res;
}

core::Result<std::optional<core::Blake3Hash>> HttpSyncHub::get_workspace_head(
    const core::UuidV7& workspace_id) {
    auto r = request("GET", "/v1/heads/workspace/" + workspace_id.to_string(),
                     "application/json", "");
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    const auto s = j.value("head", "");
    if (s.empty()) return std::optional<core::Blake3Hash>{std::nullopt};
    auto h = core::Blake3Hash::parse(s);
    if (!h) return std::optional<core::Blake3Hash>{std::nullopt};
    return std::optional<core::Blake3Hash>{h.value()};
}

core::Result<std::vector<HubEvent>> HttpSyncHub::replay_events(
    const core::UuidV7& project_id, std::uint64_t after_server_seq) {
    auto r = request("GET",
                     "/v1/events/replay?project_id=" + project_id.to_string() +
                         "&after_seq=" + std::to_string(after_server_seq),
                     "application/json", "");
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    std::vector<HubEvent> out;
    if (j.is_object() && j.contains("events") && j["events"].is_array()) {
        for (const auto& ej : j["events"]) {
            auto eid = core::UuidV7::parse(ej.value("event_id", ""));
            if (!eid) continue;
            core::JournalEvent ev;
            ev.event_id = eid.value();
            ev.project_id = project_id;
            ev.device_id = ej.value("device_id", "");
            ev.seq = ej.value("seq", std::uint64_t{0});
            out.push_back(HubEvent{ej.value("server_seq", std::uint64_t{0}), std::move(ev)});
        }
    }
    return out;
}

core::Result<std::optional<core::Blake3Hash>> HttpSyncHub::get_shared_head(
    const core::UuidV7& project_id) {
    auto r = request("GET", "/v1/heads/shared/" + project_id.to_string(),
                     "application/json", "");
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    const auto s = j.value("head", "");
    if (s.empty()) return std::optional<core::Blake3Hash>{std::nullopt};
    auto h = core::Blake3Hash::parse(s);
    if (!h) return std::optional<core::Blake3Hash>{std::nullopt};
    return std::optional<core::Blake3Hash>{h.value()};
}

core::Result<MoveHeadResult> HttpSyncHub::move_shared_head(
    const core::UuidV7& project_id,
    const std::optional<core::Blake3Hash>& expected_head,
    const core::Blake3Hash& new_head) {
    auto r = request("POST", "/v1/heads/shared/move", "application/json",
                     nlohmann::json{
                         {"project_id", project_id.to_string()},
                         {"expected_head", expected_head ? expected_head->prefixed() : ""},
                         {"new_head", new_head.prefixed()},
                     }
                         .dump());
    if (!r) return r.error();
    if (r.value().status != 200) {
        return core::make_error(core::ErrorCode::IoError, r.value().body);
    }
    auto j = nlohmann::json::parse(r.value().body, nullptr, false);
    MoveHeadResult res;
    res.moved = j.value("moved", false);
    if (const auto s = j.value("current_head", ""); !s.empty()) {
        if (auto h = core::Blake3Hash::parse(s)) res.current_head = h.value();
    }
    return res;
}

}  // namespace zwirl::sync
