#pragma once

#include "zwirl/core/hash.hpp"
#include "zwirl/core/ids.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::sync {

struct ReviewComment {
    core::UuidV7 id;
    core::UuidV7 change_id;
    core::Blake3Hash snapshot_id;
    std::string file_path;
    std::size_t line{1};
    std::string line_text;
    std::string author;
    std::string body;
    bool outdated{false};
};

struct ReviewApproval {
    core::UuidV7 change_id;
    core::Blake3Hash snapshot_id;
    std::string reviewer;
};

struct Notification {
    core::UuidV7 id;
    std::string user_id;
    std::string kind;
    std::string message;
    bool read{false};
};

struct WebhookConfig {
    core::UuidV7 id;
    std::string url;
    std::string secret;
    std::size_t failure_count{0};
    bool disabled{false};
};

/// Manages line-anchored review comments (with repositioning on new snapshots)
/// and snapshot-scoped approvals (Section 11).
class ReviewManager {
public:
    core::UuidV7 add_comment(core::UuidV7 change_id,
                             core::Blake3Hash snapshot_id,
                             std::string file_path,
                             std::size_t line,
                             std::string line_text,
                             std::string author,
                             std::string body);

    /// Repositions comments on `file_path` for `new_snapshot_id` based on `new_content`.
    /// Marks a comment `outdated = true` if its anchored line text no longer appears.
    void reposition_comments(std::string_view file_path,
                             const core::Blake3Hash& new_snapshot_id,
                             std::string_view new_content);

    void approve(core::UuidV7 change_id, core::Blake3Hash snapshot_id, std::string reviewer);

    /// Returns count of approvals matching the exact `current_snapshot_id`.
    [[nodiscard]] std::size_t active_approvals(
        const core::UuidV7& change_id, const core::Blake3Hash& current_snapshot_id) const;

    [[nodiscard]] const std::vector<ReviewComment>& comments() const noexcept { return comments_; }

private:
    std::vector<ReviewComment> comments_;
    std::vector<ReviewApproval> approvals_;
};

/// Manages signed webhooks and in-app notifications (Section 10).
class NotificationManager {
public:
    void push_notification(std::string user_id, std::string kind, std::string message);
    [[nodiscard]] std::vector<Notification> unread_for(std::string_view user_id) const;

    core::UuidV7 register_webhook(std::string url, std::string secret);
    [[nodiscard]] static std::string sign_webhook_payload(
        std::string_view secret, std::string_view payload);
    void record_webhook_attempt(const core::UuidV7& id, bool success);
    [[nodiscard]] const std::vector<WebhookConfig>& webhooks() const noexcept { return webhooks_; }

private:
    std::vector<Notification> notifications_;
    std::vector<WebhookConfig> webhooks_;
};

}  // namespace zwirl::sync
