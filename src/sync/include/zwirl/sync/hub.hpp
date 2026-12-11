#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/snapshot.hpp"
#include "zwirl/core/types.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace zwirl::sync {

struct HelloMessage {
    core::UuidV7 project_id;
    core::UuidV7 workspace_id;
    std::string device_id;
    std::optional<core::Blake3Hash> local_head;
    std::optional<core::Blake3Hash> synced_head;
    std::uint64_t cursor_seq{0};
};

struct WelcomeMessage {
    std::optional<core::Blake3Hash> workspace_head;
    std::optional<core::Blake3Hash> device_head;
    std::uint64_t server_seq{0};
};

struct MoveHeadResult {
    bool moved{false};
    std::optional<core::Blake3Hash> current_head;
};

struct HubEvent {
    std::uint64_t server_seq{0};
    core::JournalEvent event;
};

/// Abstract Zwirl Hub interface (used by LocalHub in dev/tests and HTTPS/WS Hub in prod).
class SyncHub {
public:
    virtual ~SyncHub() = default;

    [[nodiscard]] virtual core::Result<WelcomeMessage> hello(const HelloMessage& msg) = 0;

    [[nodiscard]] virtual core::Result<std::vector<core::Blake3Hash>> want_objects(
        std::span<const core::Blake3Hash> have_candidates) = 0;

    [[nodiscard]] virtual core::Result<void> put_object(
        const core::Blake3Hash& expected_hash, std::span<const std::byte> raw_bytes) = 0;

    [[nodiscard]] virtual core::Result<std::vector<std::byte>> get_object(
        const core::Blake3Hash& hash) = 0;

    [[nodiscard]] virtual core::Result<void> put_snapshot(const core::SnapshotRecord& snap) = 0;

    [[nodiscard]] virtual core::Result<std::optional<core::SnapshotRecord>> get_snapshot(
        const core::Blake3Hash& id) = 0;

    [[nodiscard]] virtual core::Result<std::uint64_t> push_events(
        std::span<const core::JournalEvent> events) = 0;

    [[nodiscard]] virtual core::Result<void> update_device_head(
        const core::UuidV7& workspace_id,
        std::string_view device_id,
        const core::Blake3Hash& head) = 0;

    [[nodiscard]] virtual core::Result<MoveHeadResult> move_workspace_head(
        const core::UuidV7& workspace_id,
        const std::optional<core::Blake3Hash>& expected_head,
        const core::Blake3Hash& new_head) = 0;

    [[nodiscard]] virtual core::Result<std::optional<core::Blake3Hash>> get_workspace_head(
        const core::UuidV7& workspace_id) = 0;

    [[nodiscard]] virtual core::Result<std::vector<HubEvent>> replay_events(
        const core::UuidV7& project_id, std::uint64_t after_server_seq) = 0;

    [[nodiscard]] virtual core::Result<std::optional<core::Blake3Hash>> get_shared_head(
        const core::UuidV7& project_id) = 0;

    [[nodiscard]] virtual core::Result<MoveHeadResult> move_shared_head(
        const core::UuidV7& project_id,
        const std::optional<core::Blake3Hash>& expected_head,
        const core::Blake3Hash& new_head) = 0;
};

/// Local folder-backed Hub implementation for development and multi-device testing.
/// Verifies every object hash, deduplicates events by event_id, assigns gapless server_seq,
/// and enforces compare-and-swap on workspace_head.
class LocalHub final : public SyncHub {
public:
    explicit LocalHub(std::filesystem::path hub_dir);
    ~LocalHub() override;

    [[nodiscard]] core::Result<void> init();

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
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::sync
