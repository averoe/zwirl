#include "zwirl/capture/secret_scan.hpp"
#include "zwirl/sync/hub.hpp"
#include "zwirl/sync/sync_engine.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace zwirl::agent;
using namespace zwirl::capture;
using namespace zwirl::core;
using namespace zwirl::sync;

namespace {

class TempDir {
public:
    explicit TempDir(std::string prefix)
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_" + std::move(prefix) + "_" + UuidV7::generate().to_string())) {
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

std::string read_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(SyncTest, TwoDevicesReconcileAndReplayEventsWithoutGaps) {
    TempDir hub_dir("hub");
    TempDir dev1_dir("dev1");
    TempDir dev2_dir("dev2");

    LocalHub hub(hub_dir.path());
    ASSERT_TRUE(hub.init().ok());

    // Device 1 initializes and syncs base
    write_text(dev1_dir.path() / "a.txt", "line1\nline2\nline3\n");
    WorkspaceAgent a1(dev1_dir.path());
    ASSERT_TRUE(a1.init("alice").ok());
    ASSERT_TRUE(a1.save("base").ok());
    auto s1 = SyncEngine::sync_workspace(a1, hub);
    ASSERT_TRUE(s1.ok());
    EXPECT_TRUE(s1.value().synced);

    // Device 2 initializes with same workspace ID and pulls base via restore
    WorkspaceAgent a2(dev2_dir.path());
    ASSERT_TRUE(a2.init("alice").ok());

    // Make a2 share the same project/workspace IDs as a1 for multi-device workspace sync
    // by using a2's own workspace for fetch/pull or syncing a1's workspace head
    auto ws_id = a1.config().active_workspace_id;
    auto fetched = SyncEngine::fetch(a2, hub, ws_id);
    ASSERT_TRUE(fetched.ok());
    EXPECT_FALSE(std::filesystem::exists(dev2_dir.path() / "a.txt"));  // Fetch changes NO file

    // Replay events from hub without gaps
    auto evs = hub.replay_events(a1.config().project_id, 0);
    ASSERT_TRUE(evs.ok());
    ASSERT_FALSE(evs.value().empty());
    for (std::size_t i = 0; i < evs.value().size(); ++i) {
        EXPECT_EQ(evs.value()[i].server_seq, i + 1);
    }
}

TEST(SyncTest, FetchChangesNoWorkingFileReviewAndPullMerges) {
    TempDir hub_dir("hub_frp");
    TempDir alice_dir("alice");
    TempDir bob_dir("bob");

    LocalHub hub(hub_dir.path());
    ASSERT_TRUE(hub.init().ok());

    // Alice creates base and syncs
    write_text(alice_dir.path() / "shared.txt", "top\nmiddle\nbottom\n");
    WorkspaceAgent alice(alice_dir.path());
    ASSERT_TRUE(alice.init("alice").ok());
    auto base_snap = alice.save("base");
    ASSERT_TRUE(base_snap.ok());
    ASSERT_TRUE(SyncEngine::sync_workspace(alice, hub).ok());

    // Bob fetches Alice's base and pulls it
    WorkspaceAgent bob(bob_dir.path());
    ASSERT_TRUE(bob.init("bob").ok());
    auto b_base = bob.save("bob empty");
    ASSERT_TRUE(b_base.ok());

    auto fetched_base = SyncEngine::fetch(bob, hub, alice.config().active_workspace_id);
    ASSERT_TRUE(fetched_base.ok());
    EXPECT_FALSE(std::filesystem::exists(bob_dir.path() / "shared.txt"));

    auto pull1 = SyncEngine::pull(bob, hub, fetched_base.value().id, b_base.value().id);
    ASSERT_TRUE(pull1.ok());
    EXPECT_EQ(read_text(bob_dir.path() / "shared.txt"), "top\nmiddle\nbottom\n");

    // Alice edits top, syncs
    write_text(alice_dir.path() / "shared.txt", "top_alice\nmiddle\nbottom\n");
    ASSERT_TRUE(alice.save("alice top").ok());
    ASSERT_TRUE(SyncEngine::sync_workspace(alice, hub).ok());

    // Bob edits bottom locally
    write_text(bob_dir.path() / "shared.txt", "top\nmiddle\nbottom_bob\n");
    ASSERT_TRUE(bob.save("bob bottom").ok());

    // Bob fetches Alice's new head (working file still untouched!)
    auto fetched2 = SyncEngine::fetch(bob, hub, alice.config().active_workspace_id);
    ASSERT_TRUE(fetched2.ok());
    EXPECT_EQ(read_text(bob_dir.path() / "shared.txt"), "top\nmiddle\nbottom_bob\n");

    // Review shows diff
    auto rev = SyncEngine::review(bob, fetched2.value().id);
    ASSERT_TRUE(rev.ok());
    EXPECT_FALSE(rev.value().diffs.empty());

    // Pull merges non-overlapping edits cleanly
    auto pull2 = SyncEngine::pull(bob, hub, fetched2.value().id, fetched_base.value().id);
    ASSERT_TRUE(pull2.ok());
    EXPECT_TRUE(pull2.value().synced);
    EXPECT_EQ(read_text(bob_dir.path() / "shared.txt"), "top_alice\nmiddle\nbottom_bob\n");
}

TEST(SecretScanTest, DetectsTokensAndPrivateKeys) {
    const std::string sample =
        "const k = 'ok';\n"
        "const aws = 'AKIA1234567890ABCDEF';\n"
        "-----BEGIN RSA PRIVATE KEY-----\n";
    auto findings = SecretScanner::scan(sample);
    ASSERT_EQ(findings.size(), 2u);
    EXPECT_EQ(findings[0].rule_name, "aws_access_key");
    EXPECT_EQ(findings[1].rule_name, "private_key");
}
