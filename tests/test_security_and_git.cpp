#include "zwirl/git/git_bridge.hpp"
#include "zwirl/git/git_host.hpp"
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

TEST(GitHostAdapterTest, ProviderDetectionAndApiSpecs) {
    EXPECT_EQ(GitHostAdapter::detect_provider("https://github.com/averoe/zwirl.git"),
              GitProvider::GitHub);
    EXPECT_EQ(GitHostAdapter::detect_provider("https://gitlab.com/org/proj.git"),
              GitProvider::GitLab);
    EXPECT_EQ(GitHostAdapter::detect_provider("https://codeberg.org/user/repo.git"),
              GitProvider::Codeberg);

    const auto gh = GitHostAdapter::build_pull_request_spec(
        GitProvider::GitHub, "averoe", "zwirl", "feat", "main", "Title", "Body");
    EXPECT_EQ(gh.api_url, "https://api.github.com/repos/averoe/zwirl/pulls");

    const auto gl = GitHostAdapter::build_pull_request_spec(
        GitProvider::GitLab, "averoe", "Zwirl", "feat", "main", "Title", "Body");
    EXPECT_EQ(gl.api_url, "https://gitlab.com/api/v4/projects/averoe%2FZwirl/merge_requests");

    const auto cb = GitHostAdapter::build_pull_request_spec(
        GitProvider::Codeberg, "averoe", "Zwirl", "feat", "main", "Title", "Body");
    EXPECT_EQ(cb.api_url, "https://codeberg.org/api/v1/repos/averoe/Zwirl/pulls");
}

TEST(GitHostAdapterTest, RemotePushPullAndExternalPushProtection) {
    const auto base_dir = std::filesystem::temp_directory_path() /
                          ("zwirl_ghost_" + UuidV7::generate().to_string());
    const auto bare_remote = base_dir / "remote.git";
    const auto alice_ws = base_dir / "alice_ws";
    const auto alice_mirror = base_dir / "alice_mirror";
    const auto bob_clone = base_dir / "bob_clone";
    const auto charlie_ws = base_dir / "charlie_ws";
    const auto charlie_mirror = base_dir / "charlie_mirror";
    std::filesystem::create_directories(bare_remote);
    std::filesystem::create_directories(alice_ws);
    std::filesystem::create_directories(charlie_ws);

    ASSERT_EQ(std::system(("git init --bare \"" + bare_remote.string() + "\"").c_str()), 0);

    {
        std::ofstream(alice_ws / "main.txt") << "v1 from alice\n";
    }
    WorkspaceAgent alice(alice_ws);
    ASSERT_TRUE(alice.init("alice").ok());
    auto snap1 = alice.save("v1");
    ASSERT_TRUE(snap1.ok());

    GitRemoteConfig cfg;
    cfg.provider = GitProvider::GenericGit;
    cfg.remote_url = bare_remote.string();
    cfg.branch = "main";

    auto push1 = GitHostAdapter::push_snapshot(alice, snap1.value().id, alice_mirror, cfg, "v1");
    ASSERT_TRUE(push1.ok()) << push1.error().message;
    EXPECT_FALSE(push1.value().external_push_detected);

    // Simulate an external Git user (Bob) pushing directly to the bare remote
    ASSERT_EQ(
        std::system(("git clone -b main \"" + bare_remote.string() + "\" \"" +
                     bob_clone.string() + "\"")
                        .c_str()),
        0);
    ASSERT_EQ(std::system(("git -C \"" + bob_clone.string() + "\" config user.name Bob").c_str()),
              0);
    ASSERT_EQ(std::system(("git -C \"" + bob_clone.string() + "\" config user.email bob@x").c_str()),
              0);
    {
        std::ofstream(bob_clone / "bob.txt") << "external commit\n";
    }
    ASSERT_EQ(std::system(("git -C \"" + bob_clone.string() + "\" add -A").c_str()), 0);
    ASSERT_EQ(std::system(("git -C \"" + bob_clone.string() + "\" commit -m \"bob external\"")
                              .c_str()),
              0);
    ASSERT_EQ(std::system(("git -C \"" + bob_clone.string() + "\" push origin main").c_str()), 0);

    // Alice tries to push without pulling Bob's external commit -> must refuse to force-push
    {
        std::ofstream(alice_ws / "main.txt") << "v2 from alice\n";
    }
    auto snap2 = alice.save("v2");
    ASSERT_TRUE(snap2.ok());
    auto push2 = GitHostAdapter::push_snapshot(alice, snap2.value().id, alice_mirror, cfg, "v2");
    ASSERT_TRUE(push2.ok()) << push2.error().message;
    EXPECT_TRUE(push2.value().external_push_detected);

    // Charlie pulls and imports from the bare remote, receiving Bob's external file
    WorkspaceAgent charlie(charlie_ws);
    ASSERT_TRUE(charlie.init("charlie").ok());
    auto pull_c = GitHostAdapter::fetch_and_import(charlie, charlie_mirror, cfg);
    ASSERT_TRUE(pull_c.ok()) << pull_c.error().message;
    EXPECT_TRUE(std::filesystem::exists(charlie_ws / "bob.txt"));

    std::error_code ec;
    std::filesystem::remove_all(base_dir, ec);
}
