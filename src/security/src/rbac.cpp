#include "zwirl/security/rbac.hpp"

#include <nlohmann/json.hpp>

namespace zwirl::security {

namespace {

constexpr std::int64_t kLeaseTtlSeconds = 72 * 3600;

bool resource_matches(std::string_view pattern, std::string_view target) {
    if (pattern == "*" || pattern == target) return true;
    if (pattern.ends_with("*")) {
        const auto prefix = pattern.substr(0, pattern.size() - 1);
        return target.starts_with(prefix);
    }
    return false;
}

}  // namespace

std::set<std::string> default_permissions_for_role(Role role) {
    switch (role) {
        case Role::OrgOwner:
            return {"*"};
        case Role::OrgAdmin:
            return {"org.manage", "team.manage", "policy.manage"};  // No automatic source access
        case Role::SecurityAdmin:
            return {"device.revoke", "device.keys", "security.policy", "audit.read"};
        case Role::ProjectAdmin:
            return {"project.settings", "project.members", "source.read", "change.land"};
        case Role::Maintainer:
            return {"source.read", "change.save", "change.share", "change.land", "release.tag"};
        case Role::Developer:
            return {"source.read", "workspace.create", "change.save", "change.share", "change.land"};
        case Role::Reviewer:
            return {"source.read", "review.comment", "review.approve"};
        case Role::Contributor:
            return {"source.read", "workspace.assigned", "change.save"};
        case Role::Viewer:
            return {"source.read"};
        case Role::Auditor:
            return {"audit.read"};
        case Role::ServiceAccount:
            return {};  // Explicitly granted actions only
    }
    return {};
}

bool OfflineLease::is_valid(std::int64_t now_epoch_s, std::string_view action) const noexcept {
    if (now_epoch_s > expires_at_epoch_s) return false;
    return granted_actions.contains("*") || granted_actions.contains(std::string(action));
}

void AuditLog::record(std::string actor_id,
                      std::string action,
                      std::string resource,
                      bool allowed,
                      std::string reason) {
    AuditEntry entry;
    entry.seq = entries_.size() + 1;
    entry.actor_id = std::move(actor_id);
    entry.action = std::move(action);
    entry.resource = std::move(resource);
    entry.allowed = allowed;
    entry.reason = std::move(reason);
    entry.prev_hash = head_hash_;

    const std::string payload = nlohmann::json{
        {"seq", entry.seq},
        {"actor_id", entry.actor_id},
        {"action", entry.action},
        {"resource", entry.resource},
        {"allowed", entry.allowed},
        {"reason", entry.reason},
        {"prev_hash", entry.prev_hash.prefixed()},
    }
                                    .dump();

    entry.entry_hash = core::Blake3Hash::from_string(payload);
    head_hash_ = entry.entry_hash;
    entries_.push_back(std::move(entry));
}

bool AuditLog::verify_chain() const {
    core::Blake3Hash expected_prev;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const auto& e = entries_[i];
        if (e.seq != i + 1 || e.prev_hash != expected_prev) {
            return false;
        }
        const std::string payload = nlohmann::json{
            {"seq", e.seq},
            {"actor_id", e.actor_id},
            {"action", e.action},
            {"resource", e.resource},
            {"allowed", e.allowed},
            {"reason", e.reason},
            {"prev_hash", e.prev_hash.prefixed()},
        }
                                        .dump();
        if (core::Blake3Hash::from_string(payload) != e.entry_hash) {
            return false;
        }
        expected_prev = e.entry_hash;
    }
    return true;
}

void AccessController::assign_role(RoleAssignment assignment) {
    assignments_.push_back(std::move(assignment));
}

void AccessController::add_policy_rule(PolicyRule rule) {
    rules_.push_back(std::move(rule));
}

bool AccessController::authorize(const AuthContext& ctx,
                                 Scope scope,
                                 std::string_view resource,
                                 std::string_view action,
                                 AuditLog& audit) const {
    auto finish = [&](bool allowed, std::string reason) {
        audit.record(ctx.actor_id, std::string(action), std::string(resource), allowed,
                     std::move(reason));
        return allowed;
    };

    // 1. Authenticate & 2. Check revocation
    if (!ctx.authenticated) {
        return finish(false, "unauthenticated");
    }
    if (ctx.token_revoked) {
        return finish(false, "token revoked");
    }

    // 3. Apply explicit denies (explicit deny wins)
    for (const auto& rule : rules_) {
        if (!rule.allow && (rule.actor_id == "*" || rule.actor_id == ctx.actor_id) &&
            (rule.action == "*" || rule.action == action) &&
            resource_matches(rule.resource, resource)) {
            return finish(false, "explicit deny");
        }
    }

    // 4. Collect grants from explicit allow rules and role assignments
    for (const auto& rule : rules_) {
        if (rule.allow && (rule.actor_id == "*" || rule.actor_id == ctx.actor_id) &&
            (rule.action == "*" || rule.action == action) &&
            resource_matches(rule.resource, resource)) {
            return finish(true, "policy grant");
        }
    }

    for (const auto& asgn : assignments_) {
        if (asgn.actor_id == ctx.actor_id &&
            static_cast<int>(asgn.scope) <= static_cast<int>(scope) &&
            resource_matches(asgn.resource, resource)) {
            const auto perms = default_permissions_for_role(asgn.role);
            if (perms.contains("*") || perms.contains(std::string(action))) {
                return finish(true, "role grant");
            }
        }
    }

    return finish(false, "no matching grant");
}

OfflineLease AccessController::issue_offline_lease(
    std::string actor_id, std::string device_id, std::int64_t now_epoch_s) const {
    OfflineLease lease;
    lease.lease_id = core::UuidV7::generate();
    lease.actor_id = actor_id;
    lease.device_id = std::move(device_id);
    lease.expires_at_epoch_s = now_epoch_s + kLeaseTtlSeconds;

    for (const auto& asgn : assignments_) {
        if (asgn.actor_id == actor_id) {
            const auto perms = default_permissions_for_role(asgn.role);
            lease.granted_actions.insert(perms.begin(), perms.end());
        }
    }
    return lease;
}

}  // namespace zwirl::security
