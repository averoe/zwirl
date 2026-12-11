#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/hash.hpp"
#include "zwirl/core/ids.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::security {

enum class Role {
    OrgOwner,
    OrgAdmin,
    SecurityAdmin,
    ProjectAdmin,
    Maintainer,
    Developer,
    Reviewer,
    Contributor,
    Viewer,
    Auditor,
    ServiceAccount
};

enum class Scope {
    Organisation,
    Team,
    Project,
    Workspace,
    ProtectedPath
};

struct PolicyRule {
    std::string actor_id;
    Scope scope{Scope::Project};
    std::string resource;  // e.g. "*" or project/workspace ID or path prefix
    std::string action;    // e.g. "change.land", "device.revoke", "source.read"
    bool allow{true};
};

struct RoleAssignment {
    std::string actor_id;
    Role role{Role::Viewer};
    Scope scope{Scope::Project};
    std::string resource{"*"};
};

struct AuthContext {
    std::string actor_id;
    std::string device_id;
    bool authenticated{false};
    bool token_revoked{false};
};

struct AuditEntry {
    std::uint64_t seq{0};
    std::string actor_id;
    std::string action;
    std::string resource;
    bool allowed{false};
    std::string reason;
    core::Blake3Hash prev_hash;
    core::Blake3Hash entry_hash;
};

struct OfflineLease {
    core::UuidV7 lease_id;
    std::string actor_id;
    std::string device_id;
    std::set<std::string> granted_actions;
    std::int64_t expires_at_epoch_s{0};  // 72 hours from issuance

    [[nodiscard]] bool is_valid(std::int64_t now_epoch_s, std::string_view action) const noexcept;
};

/// Hash-chained append-only audit log (Section 13).
class AuditLog {
public:
    void record(std::string actor_id,
                std::string action,
                std::string resource,
                bool allowed,
                std::string reason);

    [[nodiscard]] bool verify_chain() const;
    [[nodiscard]] const std::vector<AuditEntry>& entries() const noexcept { return entries_; }

private:
    std::vector<AuditEntry> entries_;
    core::Blake3Hash head_hash_;
};

/// Evaluates Zwirl RBAC + policy rules (explicit deny wins) and records every decision.
class AccessController {
public:
    void assign_role(RoleAssignment assignment);
    void add_policy_rule(PolicyRule rule);

    [[nodiscard]] bool authorize(const AuthContext& ctx,
                                 Scope scope,
                                 std::string_view resource,
                                 std::string_view action,
                                 AuditLog& audit) const;

    [[nodiscard]] OfflineLease issue_offline_lease(
        std::string actor_id,
        std::string device_id,
        std::int64_t now_epoch_s) const;

private:
    std::vector<RoleAssignment> assignments_;
    std::vector<PolicyRule> rules_;
};

[[nodiscard]] std::set<std::string> default_permissions_for_role(Role role);

}  // namespace zwirl::security
