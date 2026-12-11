#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/sync/hub.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace zwirl::hub {

struct HubServerConfig {
    std::string bind_host{"127.0.0.1"};
    std::uint16_t port{0};  // 0 = ephemeral OS port
    std::filesystem::path data_dir;
    std::string auth_token;  // Optional Bearer token; empty = open dev mode
    std::size_t max_body_bytes{16 * 1024 * 1024};
};

/// Cross-platform HTTP/1.1 Zwirl Hub server backed by LocalHub,
/// enforcing Bearer token auth, path traversal checks, and request size limits.
class HubServer {
public:
    explicit HubServer(HubServerConfig config);
    ~HubServer();

    HubServer(const HubServer&) = delete;
    HubServer& operator=(const HubServer&) = delete;

    [[nodiscard]] core::Result<void> start();
    void stop() noexcept;
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::string base_url() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::hub
