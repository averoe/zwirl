#include "zwirl/sync/collaboration.hpp"

#include <sstream>

namespace zwirl::sync {

namespace {

std::vector<std::string_view> split_lines_sv(std::string_view s) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start < s.size()) {
        const std::size_t nl = s.find('\n', start);
        if (nl == std::string_view::npos) {
            lines.push_back(s.substr(start));
            break;
        }
        lines.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    return lines;
}

}  // namespace

core::UuidV7 ReviewManager::add_comment(core::UuidV7 change_id,
                                        core::Blake3Hash snapshot_id,
                                        std::string file_path,
                                        std::size_t line,
                                        std::string line_text,
                                        std::string author,
                                        std::string body) {
    const auto id = core::UuidV7::generate();
    comments_.push_back(ReviewComment{
        id,
        change_id,
        snapshot_id,
        std::move(file_path),
        line,
        std::move(line_text),
        std::move(author),
        std::move(body),
        false,
    });
    return id;
}

void ReviewManager::reposition_comments(std::string_view file_path,
                                        const core::Blake3Hash& new_snapshot_id,
                                        std::string_view new_content) {
    const auto lines = split_lines_sv(new_content);
    for (auto& c : comments_) {
        if (c.file_path != file_path || c.outdated) continue;

        if (c.line >= 1 && c.line <= lines.size() && lines[c.line - 1] == c.line_text) {
            c.snapshot_id = new_snapshot_id;
            continue;
        }

        // Search nearby / whole file for exact line text
        bool found = false;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (lines[i] == c.line_text) {
                c.line = i + 1;
                c.snapshot_id = new_snapshot_id;
                found = true;
                break;
            }
        }
        if (!found) {
            c.outdated = true;
        }
    }
}

void ReviewManager::approve(
    core::UuidV7 change_id, core::Blake3Hash snapshot_id, std::string reviewer) {
    for (auto& a : approvals_) {
        if (a.change_id == change_id && a.reviewer == reviewer) {
            a.snapshot_id = snapshot_id;
            return;
        }
    }
    approvals_.push_back(ReviewApproval{change_id, snapshot_id, std::move(reviewer)});
}

std::size_t ReviewManager::active_approvals(
    const core::UuidV7& change_id, const core::Blake3Hash& current_snapshot_id) const {
    std::size_t count = 0;
    for (const auto& a : approvals_) {
        if (a.change_id == change_id && a.snapshot_id == current_snapshot_id) {
            ++count;
        }
    }
    return count;
}

void NotificationManager::push_notification(
    std::string user_id, std::string kind, std::string message) {
    notifications_.push_back(Notification{
        core::UuidV7::generate(),
        std::move(user_id),
        std::move(kind),
        std::move(message),
        false,
    });
}

std::vector<Notification> NotificationManager::unread_for(std::string_view user_id) const {
    std::vector<Notification> out;
    for (const auto& n : notifications_) {
        if (n.user_id == user_id && !n.read) out.push_back(n);
    }
    return out;
}

core::UuidV7 NotificationManager::register_webhook(std::string url, std::string secret) {
    const auto id = core::UuidV7::generate();
    webhooks_.push_back(WebhookConfig{id, std::move(url), std::move(secret), 0, false});
    return id;
}

std::string NotificationManager::sign_webhook_payload(
    std::string_view secret, std::string_view payload) {
    // Domain-separated BLAKE3 signature
    std::string combined;
    combined.reserve(secret.size() + 1 + payload.size());
    combined.append(secret);
    combined.push_back(':');
    combined.append(payload);
    return core::Blake3Hash::from_string(combined).prefixed();
}

void NotificationManager::record_webhook_attempt(const core::UuidV7& id, bool success) {
    for (auto& w : webhooks_) {
        if (w.id != id) continue;
        if (success) {
            w.failure_count = 0;
        } else {
            ++w.failure_count;
            if (w.failure_count >= 5) {
                w.disabled = true;
            }
        }
        return;
    }
}

}  // namespace zwirl::sync
