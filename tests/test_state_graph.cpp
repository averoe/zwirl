#include "zwirl/agent/workspace_agent.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace zwirl::agent;
using namespace zwirl::core;

namespace {

class TempDir {
public:
    TempDir()
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_graph_" + UuidV7::generate().to_string())) {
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

void write_f(const std::filesystem::path& p, std::string_view text) {
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string read_f(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(StateGraphTest, SaveLoadExecutionAndDependenciesWithPerUserForks) {
    TempDir dir;
    write_f(dir.path() / "app.js", "console.log('v1');\n");
    write_f(dir.path() / "package.json", R"({"name":"game-state","version":"1.0.0"})");

    WorkspaceAgent agent(dir.path());
    ASSERT_TRUE(agent.init("root").ok());

    ExecutionState exec1;
    exec1.command = "node app.js";
    exec1.exit_code = 0;
    exec1.working_dir = dir.path().string();

    auto s1 = agent.save("base save state", exec1);
    ASSERT_TRUE(s1.ok());
    ASSERT_TRUE(s1.value().state_meta.has_value());

    // Fork s1 into Alice's own branch and make a checkpoint + save
    auto ws_alice = agent.fork_workspace_from_snapshot(s1.value().id, "alice-branch", "alice");
    ASSERT_TRUE(ws_alice.ok());
    write_f(dir.path() / "app.js", "console.log('alice v2');\n");
    auto s_alice = agent.save("alice save");
    ASSERT_TRUE(s_alice.ok());

    // Fork s1 into Bob's own branch independently
    auto ws_bob = agent.fork_workspace_from_snapshot(s1.value().id, "bob-branch", "bob");
    ASSERT_TRUE(ws_bob.ok());
    EXPECT_EQ(read_f(dir.path() / "app.js"), "console.log('v1');\n");
    write_f(dir.path() / "app.js", "console.log('bob v2');\n");
    auto s_bob = agent.save("bob save");
    ASSERT_TRUE(s_bob.ok());

    // Load s1: restores code + execution state + dependency manifest
    auto loaded = agent.load_state(s1.value().id, false);
    ASSERT_TRUE(loaded.ok());
    EXPECT_EQ(read_f(dir.path() / "app.js"), "console.log('v1');\n");
    ASSERT_TRUE(loaded.value().state_metadata.has_value());
    ASSERT_TRUE(loaded.value().state_metadata->execution.has_value());
    EXPECT_EQ(loaded.value().state_metadata->execution->command, "node app.js");
    EXPECT_EQ(loaded.value().state_metadata->execution->exit_code, 0);
    ASSERT_EQ(loaded.value().state_metadata->dependencies.size(), 1u);
    EXPECT_EQ(loaded.value().state_metadata->dependencies[0].ecosystem, "node");

    // Verify full Snapshot DAG graph
    auto graph = agent.snapshot_graph();
    ASSERT_TRUE(graph.ok());
    EXPECT_GE(graph.value().size(), 4u);
}
