#include "zwirl/agent/ipc.hpp"

#include "zwirl/core/hash.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <atomic>
#include <future>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdio>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace zwirl::agent {

std::string default_ipc_endpoint(const std::filesystem::path& project_root) {
    std::error_code ec;
    const auto canon = std::filesystem::weakly_canonical(project_root, ec);
    const std::string key = ec ? project_root.string() : canon.string();
    const std::string tag = core::Blake3Hash::from_string(key).hex().substr(0, 16);
#ifdef _WIN32
    return "\\\\.\\pipe\\zwirl-" + tag;
#else
    return "/tmp/zwirl-" + tag + ".sock";
#endif
}

namespace {

#ifndef _WIN32
bool write_all_fd(int fd, std::string_view data) noexcept {
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += static_cast<std::size_t>(w);
    }
    return true;
}
#endif

}  // namespace

struct IpcServer::Impl {
    std::string endpoint;
    RequestHandler handler;
    std::atomic<bool> running{false};
    std::thread accept_thread;
#ifndef _WIN32
    int listen_fd{-1};
#endif

    Impl(std::string ep, RequestHandler h)
        : endpoint(std::move(ep)), handler(std::move(h)) {}

    void serve_loop(std::promise<void>* ready) {
#ifdef _WIN32
        bool signaled = false;
        while (running.load(std::memory_order_acquire)) {
            HANDLE pipe = CreateNamedPipeA(
                endpoint.c_str(),
                PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                PIPE_UNLIMITED_INSTANCES,
                65536,
                65536,
                0,
                nullptr);
            if (!signaled && ready != nullptr) {
                ready->set_value();
                signaled = true;
            }
            if (pipe == INVALID_HANDLE_VALUE) {
                if (!running.load(std::memory_order_acquire)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
                continue;
            }

            const BOOL connected = ConnectNamedPipe(pipe, nullptr)
                                       ? TRUE
                                       : (GetLastError() == ERROR_PIPE_CONNECTED);
            if (!running.load(std::memory_order_acquire)) {
                CloseHandle(pipe);
                break;
            }
            if (connected) {
                std::string req;
                char buf[4096];
                DWORD read_bytes = 0;
                while (ReadFile(pipe, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
                    req.append(buf, read_bytes);
                    if (req.find('\n') != std::string::npos) break;
                }
                while (!req.empty() && (req.back() == '\n' || req.back() == '\r')) {
                    req.pop_back();
                }
                std::string resp = handler ? handler(req) : "{}";
                resp.push_back('\n');
                DWORD written = 0;
                WriteFile(pipe, resp.data(), static_cast<DWORD>(resp.size()), &written, nullptr);
                FlushFileBuffers(pipe);
                DisconnectNamedPipe(pipe);
            }
            CloseHandle(pipe);
        }
#else
        if (ready != nullptr) {
            ready->set_value();
        }
        while (running.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = listen_fd;
            pfd.events = POLLIN;
            const int prc = ::poll(&pfd, 1, 50);
            if (prc <= 0) continue;

            const int client_fd = ::accept(listen_fd, nullptr, nullptr);
            if (client_fd < 0) {
                if (!running.load(std::memory_order_acquire)) break;
                continue;
            }
            std::string req;
            char buf[4096];
            ssize_t n = 0;
            while ((n = ::read(client_fd, buf, sizeof(buf))) > 0) {
                req.append(buf, static_cast<std::size_t>(n));
                if (req.find('\n') != std::string::npos) break;
            }
            while (!req.empty() && (req.back() == '\n' || req.back() == '\r')) {
                req.pop_back();
            }
            std::string resp = handler ? handler(req) : "{}";
            resp.push_back('\n');
            (void)write_all_fd(client_fd, resp);
            (void)::close(client_fd);
        }
#endif
    }
};

IpcServer::IpcServer(std::string endpoint, RequestHandler handler)
    : impl_(std::make_unique<Impl>(std::move(endpoint), std::move(handler))) {}

IpcServer::~IpcServer() {
    stop();
}

core::Result<void> IpcServer::start() {
    if (impl_->running.load(std::memory_order_acquire)) {
        return core::ok();
    }
#ifndef _WIN32
    ::unlink(impl_->endpoint.c_str());
    impl_->listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (impl_->listen_fd < 0) {
        return core::make_error(core::ErrorCode::IoError, "Failed to create Unix socket");
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (impl_->endpoint.size() >= sizeof(addr.sun_path)) {
        ::close(impl_->listen_fd);
        impl_->listen_fd = -1;
        return core::make_error(core::ErrorCode::InvalidArgument, "Socket path too long");
    }
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", impl_->endpoint.c_str());
    if (::bind(impl_->listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(impl_->listen_fd, 16) != 0) {
        ::close(impl_->listen_fd);
        impl_->listen_fd = -1;
        return core::make_error(core::ErrorCode::IoError, "Failed to bind/listen Unix socket");
    }
#endif
    impl_->running.store(true, std::memory_order_release);
    std::promise<void> ready;
    auto fut = ready.get_future();
    impl_->accept_thread = std::thread([this, p = &ready] { impl_->serve_loop(p); });
    fut.wait();
    return core::ok();
}

void IpcServer::stop() noexcept {
    if (!impl_) return;
    if (!impl_->running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
#ifdef _WIN32
    // Poke the named pipe to unblock ConnectNamedPipe
    HANDLE h = CreateFileA(impl_->endpoint.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
#else
    if (impl_->listen_fd >= 0) {
        ::shutdown(impl_->listen_fd, SHUT_RDWR);
        ::close(impl_->listen_fd);
        impl_->listen_fd = -1;
    }
    ::unlink(impl_->endpoint.c_str());
#endif
    if (impl_->accept_thread.joinable()) {
        impl_->accept_thread.join();
    }
}

const std::string& IpcServer::endpoint() const noexcept {
    return impl_->endpoint;
}

core::Result<std::string> IpcClient::call(
    std::string_view endpoint, std::string_view request_json) {
    const std::string ep(endpoint);
    std::string payload(request_json);
    payload.push_back('\n');

#ifdef _WIN32
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 25; ++attempt) {
        pipe = CreateFileA(ep.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        const DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            WaitNamedPipeA(ep.c_str(), 100);
        } else if (err == ERROR_FILE_NOT_FOUND) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        } else {
            break;
        }
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        return core::make_error(core::ErrorCode::NotFound, "Agent IPC pipe unavailable");
    }
    DWORD written = 0;
    if (!WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr)) {
        CloseHandle(pipe);
        return core::make_error(core::ErrorCode::IoError, "Failed to write to agent pipe");
    }
    std::string resp;
    char buf[4096];
    DWORD read_bytes = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
        resp.append(buf, read_bytes);
        if (resp.find('\n') != std::string::npos) break;
    }
    CloseHandle(pipe);
    while (!resp.empty() && (resp.back() == '\n' || resp.back() == '\r')) resp.pop_back();
    return resp;
#else
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return core::make_error(core::ErrorCode::IoError, "Failed to create Unix client socket");
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ep.c_str());
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return core::make_error(core::ErrorCode::NotFound, "Agent IPC socket unavailable");
    }
    if (!write_all_fd(fd, payload)) {
        ::close(fd);
        return core::make_error(core::ErrorCode::IoError, "Failed to write IPC request");
    }
    std::string resp;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        resp.append(buf, static_cast<std::size_t>(n));
        if (resp.find('\n') != std::string::npos) break;
    }
    ::close(fd);
    while (!resp.empty() && (resp.back() == '\n' || resp.back() == '\r')) resp.pop_back();
    return resp;
#endif
}

std::string handle_agent_ipc_request(WorkspaceAgent& agent, std::string_view request_json) {
    const auto req = nlohmann::json::parse(request_json, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return nlohmann::json{{"ok", false}, {"error", "invalid JSON request"}}.dump();
    }

    const std::string method = req.value("method", "");
    if (method == "status") {
        auto st = agent.status();
        if (!st) return nlohmann::json{{"ok", false}, {"error", st.error().message}}.dump();
        return nlohmann::json{
            {"ok", true},
            {"result",
             {
                 {"project_id", st.value().config.project_id.to_string()},
                 {"workspace_id", st.value().config.active_workspace_id.to_string()},
                 {"workspace_name", st.value().workspace_name},
                 {"local_head", st.value().local_head ? st.value().local_head->prefixed() : ""},
                 {"tracked_files", st.value().tracked_files},
                 {"last_seq", st.value().last_seq},
             }},
        }
            .dump();
    }

    if (method == "save") {
        const std::string msg = req.value("message", "");
        auto res = agent.save(msg);
        if (!res) return nlohmann::json{{"ok", false}, {"error", res.error().message}}.dump();
        return nlohmann::json{
            {"ok", true},
            {"result",
             {
                 {"snapshot_id", res.value().id.prefixed()},
                 {"change_id", res.value().change_id.to_string()},
             }},
        }
            .dump();
    }

    if (method == "ping") {
        return nlohmann::json{{"ok", true}, {"result", "pong"}}.dump();
    }

    return nlohmann::json{{"ok", false}, {"error", "unknown method: " + method}}.dump();
}

}  // namespace zwirl::agent
