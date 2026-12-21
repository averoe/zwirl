#include "zwirl/security/rbac.hpp"

#include <gtest/gtest.h>

using namespace zwirl::security;

TEST(SecurityRbacTest, ExplicitDenyWinsAndAuditChainVerifies) {
    AccessController ac;
    AuditLog audit;

    ac.assign_role(RoleAssignment{"alice", Role::Developer, Scope::Project, "proj-1"});
    ac.assign_role(RoleAssignment{"orgadmin", Role::OrgAdmin, Scope::Organisation, "*"});
    ac.add_policy_rule(PolicyRule{"alice", Scope::ProtectedPath, "proj-1", "change.land", false});

    AuthContext alice_ctx{"alice", "dev-1", true, false};
    EXPECT_TRUE(ac.authorize(alice_ctx, Scope::Project, "proj-1", "change.save", audit));
    EXPECT_FALSE(ac.authorize(alice_ctx, Scope::ProtectedPath, "proj-1", "change.land", audit));

    AuthContext admin_ctx{"orgadmin", "dev-2", true, false};
    EXPECT_FALSE(ac.authorize(admin_ctx, Scope::Project, "proj-1", "source.read", audit));
    EXPECT_TRUE(ac.authorize(admin_ctx, Scope::Organisation, "*", "org.manage", audit));

    AuthContext revoked_ctx{"alice", "dev-1", true, true};
    EXPECT_FALSE(ac.authorize(revoked_ctx, Scope::Project, "proj-1", "change.save", audit));

    EXPECT_TRUE(audit.verify_chain());
    EXPECT_EQ(audit.entries().size(), 5u);

    const auto lease = ac.issue_offline_lease("alice", "dev-1", 1000);
    EXPECT_TRUE(lease.is_valid(1000 + 3600, "change.save"));
    EXPECT_FALSE(lease.is_valid(1000 + 73 * 3600, "change.save"));
}
