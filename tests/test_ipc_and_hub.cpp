#include "zwirl/agent/ipc.hpp"
#include "zwirl/capture/hooks.hpp"
#include "zwirl/hub/hub_server.hpp"
#include "zwirl/sync/collaboration.hpp"
#include "zwirl/sync/http_hub.hpp"
#include "zwirl/sync/sync_engine.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>

using namespace zwirl::agent;
using namespace zwirl::capture;
using namespace zwirl::core;
using namespace zwirl::hub;
using namespace zwirl::sync;

namespace {

class TempDir {
public:
    explicit TempDir(std::string prefix)
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_ih_" + std::move(prefix) + "_" + UuidV7::generate().to_string())) {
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

}  // namespace

TEST(IpcTest, LocalPipeOrUnixSocketRoundTrip) {
    TempDir dir("ipc");
    {
        std::ofstream(dir.path() / "a.txt") << "hello ipc\n";
    }
    WorkspaceAgent agent(dir.path());
    ASSERT_TRUE(agent.init("alice").ok());
    ASSERT_TRUE(agent.scan_and_commit().ok());

    const std::string ep = default_ipc_endpoint(dir.path());
    IpcServer srv(ep, [&](std::string_view req) { return handle_agent_ipc_request(agent, req); });
    ASSERT_TRUE(srv.start().ok());

    auto ping = IpcClient::call(ep, R"({"method":"ping"})");
    ASSERT_TRUE(ping.ok()) << ping.error().message;
    EXPECT_EQ(nlohmann::json::parse(ping.value())["result"], "pong");

    auto st = IpcClient::call(ep, R"({"method":"status"})");
    ASSERT_TRUE(st.ok());
    auto sj = nlohmann::json::parse(st.value());
    EXPECT_TRUE(sj["ok"].get<bool>());
    EXPECT_EQ(sj["result"]["tracked_files"], 1);

    auto sv = IpcClient::call(ep, R"({"method":"save","message":"via ipc"})");
    ASSERT_TRUE(sv.ok());
    EXPECT_TRUE(nlohmann::json::parse(sv.value())["ok"].get<bool>());

    srv.stop();
}

TEST(HubHttpTest, NetworkedHubSyncAuthAndFetch) {
    TempDir hub_dir("http_hub");
    TempDir alice_dir("alice_http");
    TempDir bob_dir("bob_http");

    HubServerConfig cfg;
    cfg.data_dir = hub_dir.path();
    cfg.auth_token = "secret-dev-token";
    cfg.port = 0;  // Ephemeral port

    HubServer server(cfg);
    ASSERT_TRUE(server.start().ok());
    const std::uint16_t port = server.port();
    ASSERT_GT(port, 0);

    {
        std::ofstream(alice_dir.path() / "app.txt") << "networked hub\n";
    }
    WorkspaceAgent alice(alice_dir.path());
    ASSERT_TRUE(alice.init("alice").ok());
    ASSERT_TRUE(alice.save("initial").ok());

    // Wrong token must fail
    HttpSyncHub bad_client("127.0.0.1", port, "wrong-token");
    HelloMessage hm{alice.config().project_id, alice.config().active_workspace_id,
                    alice.config().device_id, std::nullopt, std::nullopt, 0};
    EXPECT_FALSE(bad_client.hello(hm).ok());

    // Valid token syncs over HTTP/1.1
    HttpSyncHub client("127.0.0.1", port, "secret-dev-token");
    auto sync_res = SyncEngine::sync_workspace(alice, client);
    ASSERT_TRUE(sync_res.ok()) << sync_res.error().message;
    EXPECT_TRUE(sync_res.value().synced);

    // Bob fetches Alice's workspace over HTTP/1.1
    WorkspaceAgent bob(bob_dir.path());
    ASSERT_TRUE(bob.init("bob").ok());
    auto fetched = SyncEngine::fetch(bob, client, alice.config().active_workspace_id);
    ASSERT_TRUE(fetched.ok());
    EXPECT_FALSE(std::filesystem::exists(bob_dir.path() / "app.txt"));

    server.stop();
}

TEST(CollaborationTest, ReviewCommentRepositioningApprovalsAndWebhooks) {
    ReviewManager rm;
    const auto cid = UuidV7::generate();
    const auto s1 = Blake3Hash::from_string("snap1");
    const auto s2 = Blake3Hash::from_string("snap2");
    const auto s3 = Blake3Hash::from_string("snap3");

    rm.add_comment(cid, s1, "src/a.cpp", 2, "int x = 1;", "bob", "Check this");
    rm.approve(cid, s1, "bob");
    EXPECT_EQ(rm.active_approvals(cid, s1), 1u);
    EXPECT_EQ(rm.active_approvals(cid, s2), 0u);  // Cleared on new snapshot

    // Line shifted down by 1 -> comment repositions to line 3
    rm.reposition_comments("src/a.cpp", s2, "// header\nint y = 0;\nint x = 1;\n");
    EXPECT_EQ(rm.comments()[0].line, 3u);
    EXPECT_FALSE(rm.comments()[0].outdated);

    // Line removed -> marked outdated
    rm.reposition_comments("src/a.cpp", s3, "// header\nint y = 0;\n");
    EXPECT_TRUE(rm.comments()[0].outdated);

    NotificationManager nm;
    nm.push_notification("alice", "review", "Bob commented");
    EXPECT_EQ(nm.unread_for("alice").size(), 1u);

    const auto wid = nm.register_webhook("https://example.com/hook", "shh");
    const auto sig = NotificationManager::sign_webhook_payload("shh", R"({"ev":1})");
    EXPECT_TRUE(sig.starts_with("b3:"));
    for (int i = 0; i < 5; ++i) nm.record_webhook_attempt(wid, false);
    EXPECT_TRUE(nm.webhooks()[0].disabled);
}

TEST(HooksTest, UserConfiguredHookRunsAndCanBlock) {
    TempDir dir("hooks");
    std::filesystem::create_directories(dir.path() / ".zwirl");
    {
        std::ofstream(dir.path() / ".zwirl" / "hooks.toml")
            << "pre_save = \"exit 0\"\npre_share = \"exit 1\"\n";
    }
    HookRunner runner(dir.path() / ".zwirl");
    EXPECT_TRUE(runner.run("pre_save", dir.path()).ok());
    EXPECT_FALSE(runner.run("pre_share", dir.path()).ok());
}

TEST(HubPersistenceTest, KafkaLogAndHeadsSurviveRestartAndReplay) {
    TempDir hub_dir("persist_hub");
    TempDir dev_dir("persist_dev");

    {
        std::ofstream(dev_dir.path() / "x.txt") << "persistent event\n";
    }
    WorkspaceAgent dev(dev_dir.path());
    ASSERT_TRUE(dev.init("alice").ok());
    ASSERT_TRUE(dev.save("first").ok());

    {
        LocalHub hub1(hub_dir.path());
        ASSERT_TRUE(hub1.init().ok());
        auto s = SyncEngine::sync_workspace(dev, hub1);
        ASSERT_TRUE(s.ok());
        EXPECT_TRUE(s.value().synced);
    }

    // Reopen LocalHub on the same directory -> heads and event log must persist
    LocalHub hub2(hub_dir.path());
    ASSERT_TRUE(hub2.init().ok());
    auto w = hub2.hello(HelloMessage{dev.config().project_id, dev.config().active_workspace_id,
                                     dev.config().device_id, std::nullopt, std::nullopt, 0});
    ASSERT_TRUE(w.ok());
    EXPECT_TRUE(w.value().workspace_head.has_value());

    auto replayed = hub2.replay_events(dev.config().project_id, 0);
    ASSERT_TRUE(replayed.ok());
    ASSERT_FALSE(replayed.value().empty());
    EXPECT_EQ(replayed.value()[0].server_seq, 1u);
}
