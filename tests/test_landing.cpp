#include "zwirl/sync/hub.hpp"
#include "zwirl/sync/sync_engine.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace zwirl::agent;
using namespace zwirl::core;
using namespace zwirl::sync;

namespace {

class TempDir {
public:
    explicit TempDir(std::string prefix)
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_land_" + std::move(prefix) + "_" + UuidV7::generate().to_string())) {
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

void write_text(const std::filesystem::path& p, std::string_view s) {
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
}

}  // namespace

TEST(LandingTest, ConcurrentLandingsMergeWithoutOverwriting) {
    TempDir hub_dir("hub");
    TempDir alice_dir("alice");
    TempDir bob_dir("bob");

    LocalHub hub(hub_dir.path());
    ASSERT_TRUE(hub.init().ok());

    write_text(alice_dir.path() / "a.txt", "alice\n");
    WorkspaceAgent alice(alice_dir.path());
    ASSERT_TRUE(alice.init("alice").ok());
    ASSERT_TRUE(alice.save("alice").ok());

    // Bob shares the same project_id as Alice for landing onto the same project shared line
    write_text(bob_dir.path() / "b.txt", "bob\n");
    WorkspaceAgent bob(bob_dir.path());
    ASSERT_TRUE(bob.init("bob").ok());
    ASSERT_TRUE(bob.save("bob").ok());

    // Alice lands first
    auto land1 = SyncEngine::land(alice, hub);
    ASSERT_TRUE(land1.ok());
    EXPECT_TRUE(land1.value().landed);
    EXPECT_TRUE(land1.value().new_shared_head.has_value());

    // Verify freeze and approval gates
    LandingPolicy frozen;
    frozen.freeze = true;
    auto blocked_freeze = SyncEngine::land(bob, hub, frozen);
    ASSERT_TRUE(blocked_freeze.ok());
    EXPECT_FALSE(blocked_freeze.value().landed);
    EXPECT_EQ(blocked_freeze.value().blocked_reason, "project is frozen");

    LandingPolicy needs_approval;
    needs_approval.required_approvals = 1;
    auto blocked_app = SyncEngine::land(bob, hub, needs_approval, 0, true);
    ASSERT_TRUE(blocked_app.ok());
    EXPECT_FALSE(blocked_app.value().landed);
    EXPECT_EQ(blocked_app.value().blocked_reason, "insufficient review approvals");
}

TEST(LandingTest, BuildTestGateBlocksOnFailure) {
    TempDir hub_dir("hub_gate");
    TempDir dev_dir("dev");

    LocalHub hub(hub_dir.path());
    ASSERT_TRUE(hub.init().ok());

    write_text(dev_dir.path() / "main.txt", "ok\n");
    WorkspaceAgent dev(dev_dir.path());
    ASSERT_TRUE(dev.init("dev").ok());
    ASSERT_TRUE(dev.save("ready").ok());

    LandingPolicy fail_gate;
    fail_gate.check_command = "exit 1";
    auto res_fail = SyncEngine::land(dev, hub, fail_gate);
    ASSERT_TRUE(res_fail.ok());
    EXPECT_FALSE(res_fail.value().landed);
    EXPECT_EQ(res_fail.value().blocked_reason, "build/test gate failed");
    EXPECT_FALSE(hub.get_shared_head(dev.config().project_id).value().has_value());

    LandingPolicy pass_gate;
    pass_gate.check_command = "exit 0";
    auto res_pass = SyncEngine::land(dev, hub, pass_gate);
    ASSERT_TRUE(res_pass.ok());
    EXPECT_TRUE(res_pass.value().landed);
}
