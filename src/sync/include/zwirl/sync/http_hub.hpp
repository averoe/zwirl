#pragma once

#include "zwirl/sync/hub.hpp"

#include <cstdint>
#include <string>

namespace zwirl::sync {

/// HTTP/1.1 client implementing SyncHub against a networked `zwirl-hub` server.
class HttpSyncHub final : public SyncHub {
public:
    HttpSyncHub(std::string host, std::uint16_t port, std::string auth_token = "");

    core::Result<WelcomeMessage> hello(const HelloMessage& msg) override;
    core::Result<std::vector<core::Blake3Hash>> want_objects(
        std::span<const core::Blake3Hash> have_candidates) override;
    core::Result<void> put_object(
        const core::Blake3Hash& expected_hash, std::span<const std::byte> raw_bytes) override;
    core::Result<std::vector<std::byte>> get_object(const core::Blake3Hash& hash) override;
    core::Result<void> put_snapshot(const core::SnapshotRecord& snap) override;
    core::Result<std::optional<core::SnapshotRecord>> get_snapshot(
        const core::Blake3Hash& id) override;
    core::Result<std::uint64_t> push_events(std::span<const core::JournalEvent> events) override;
    core::Result<void> update_device_head(
        const core::UuidV7& workspace_id,
        std::string_view device_id,
        const core::Blake3Hash& head) override;
    core::Result<MoveHeadResult> move_workspace_head(
        const core::UuidV7& workspace_id,
        const std::optional<core::Blake3Hash>& expected_head,
        const core::Blake3Hash& new_head) override;
    core::Result<std::optional<core::Blake3Hash>> get_workspace_head(
        const core::UuidV7& workspace_id) override;
    core::Result<std::vector<HubEvent>> replay_events(
        const core::UuidV7& project_id, std::uint64_t after_server_seq) override;
    core::Result<std::optional<core::Blake3Hash>> get_shared_head(
        const core::UuidV7& project_id) override;
    core::Result<MoveHeadResult> move_shared_head(
        const core::UuidV7& project_id,
        const std::optional<core::Blake3Hash>& expected_head,
        const core::Blake3Hash& new_head) override;

private:
    struct HttpResponse {
        int status{0};
        std::string body;
    };

    [[nodiscard]] core::Result<HttpResponse> request(
        std::string_view method,
        std::string_view path,
        std::string_view content_type,
        std::string_view body) const;

    std::string host_;
    std::uint16_t port_;
    std::string auth_token_;
};

}  // namespace zwirl::sync
