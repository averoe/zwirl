#pragma once

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/core/error.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace zwirl::agent {

/// Returns the user-scoped local IPC endpoint for a project root:
/// Windows: `\\.\pipe\zwirl-<16-hex>`
/// POSIX:   `/tmp/zwirl-<16-hex>.sock`
[[nodiscard]] std::string default_ipc_endpoint(const std::filesystem::path& project_root);

/// Local IPC server (Windows Named Pipe / POSIX Unix Domain Socket) allowing
/// CLI and SDK clients to communicate with the single-writer WorkspaceAgent.
class IpcServer {
public:
    using RequestHandler = std::function<std::string(std::string_view request_json)>;

    IpcServer(std::string endpoint, RequestHandler handler);
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    [[nodiscard]] core::Result<void> start();
    void stop() noexcept;
    [[nodiscard]] const std::string& endpoint() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Local IPC client for sending JSON-RPC requests to a running WorkspaceAgent.
class IpcClient {
public:
    [[nodiscard]] static core::Result<std::string> call(
        std::string_view endpoint, std::string_view request_json);
};

/// Dispatches a JSON-RPC request against a live WorkspaceAgent.
[[nodiscard]] std::string handle_agent_ipc_request(
    WorkspaceAgent& agent, std::string_view request_json);

}  // namespace zwirl::agent
