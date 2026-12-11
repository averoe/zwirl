#include "zwirl/git/git_bridge.hpp"
#include "zwirl/security/rbac.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

using namespace zwirl::agent;
using namespace zwirl::core;
using namespace zwirl::git;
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

    // OrgAdmin does not have automatic source.read
    AuthContext admin_ctx{"orgadmin", "dev-2", true, false};
    EXPECT_FALSE(ac.authorize(admin_ctx, Scope::Project, "proj-1", "source.read", audit));
    EXPECT_TRUE(ac.authorize(admin_ctx, Scope::Organisation, "*", "org.manage", audit));

    // Revoked token is denied
    AuthContext revoked_ctx{"alice", "dev-1", true, true};
    EXPECT_FALSE(ac.authorize(revoked_ctx, Scope::Project, "proj-1", "change.save", audit));

    // Hash-chained audit log verifies intact
    EXPECT_TRUE(audit.verify_chain());
    EXPECT_EQ(audit.entries().size(), 5u);

    // Offline 72-hour lease
    const auto lease = ac.issue_offline_lease("alice", "dev-1", 1000);
    EXPECT_TRUE(lease.is_valid(1000 + 3600, "change.save"));
    EXPECT_FALSE(lease.is_valid(1000 + 73 * 3600, "change.save"));
}

TEST(GitBridgeTest, ExportAndImportRoundTripPreservesChangeId) {
    const auto base_dir = std::filesystem::temp_directory_path() /
                          ("zwirl_git_" + UuidV7::generate().to_string());
    const auto zwirl_dir = base_dir / "zwirl_repo";
    const auto git_dir = base_dir / "git_repo";
    const auto zwirl_dir2 = base_dir / "zwirl_repo2";
    std::filesystem::create_directories(zwirl_dir);
    std::filesystem::create_directories(zwirl_dir2);

    {
        std::ofstream(zwirl_dir / "hello.txt") << "hello git bridge\n";
    }

    WorkspaceAgent agent(zwirl_dir);
    ASSERT_TRUE(agent.init("alice").ok());
    auto snap = agent.save("export test");
    ASSERT_TRUE(snap.ok());

    auto exp = GitBridge::export_snapshot(agent, snap.value().id, git_dir, "Exported commit");
    ASSERT_TRUE(exp.ok()) << exp.error().message;
    EXPECT_EQ(exp.value().change_id, snap.value().change_id);

    // Copy file into zwirl_dir2 and import from git_dir
    std::filesystem::copy_file(git_dir / "hello.txt", zwirl_dir2 / "hello.txt");
    WorkspaceAgent agent2(zwirl_dir2);
    ASSERT_TRUE(agent2.init("bob").ok());
    auto imp = GitBridge::import_head(agent2, git_dir);
    ASSERT_TRUE(imp.ok()) << imp.error().message;
    ASSERT_TRUE(imp.value().extracted_change_id.has_value());
    EXPECT_EQ(*imp.value().extracted_change_id, snap.value().change_id);

    std::error_code ec;
    std::filesystem::remove_all(base_dir, ec);
}
