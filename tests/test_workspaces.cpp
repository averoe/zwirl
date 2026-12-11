#include "zwirl/agent/workspace_agent.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace zwirl::agent;
using namespace zwirl::core;

namespace {

class TempRepo {
public:
    TempRepo()
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_ws_" + UuidV7::generate().to_string())) {
        std::filesystem::create_directories(path_);
    }
    ~TempRepo() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

std::string read_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_text(const std::filesystem::path& p, std::string_view text) {
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path());
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << text;
}

}  // namespace

TEST(WorkspacesTest, WorkspacesSwitchAndRestoreIndependently) {
    TempRepo repo;
    const auto file_a = repo.path() / "src" / "a.txt";
    const auto file_b = repo.path() / "src" / "b.txt";
    const auto ignored_file = repo.path() / "node_modules" / "keep.js";

    write_text(file_a, "main v1\n");
    write_text(ignored_file, "ignored content\n");

    WorkspaceAgent agent(repo.path());
    ASSERT_TRUE(agent.init("alice").ok());
    auto snap1 = agent.save("initial main");
    ASSERT_TRUE(snap1.ok());

    // Start feature-a workspace
    auto ws_a = agent.start_workspace("feature-a", "alice");
    ASSERT_TRUE(ws_a.ok());

    write_text(file_a, "feature-a v1\n");
    write_text(file_b, "only in feature-a\n");
    auto snap_a = agent.save("feature-a work");
    ASSERT_TRUE(snap_a.ok());

    // Switch back to main: a.txt reverts, b.txt disappears, ignored folder stays
    auto sw_main = agent.switch_workspace("main");
    ASSERT_TRUE(sw_main.ok());
    EXPECT_EQ(read_text(file_a), "main v1\n");
    EXPECT_FALSE(std::filesystem::exists(file_b));
    EXPECT_TRUE(std::filesystem::exists(ignored_file));
    EXPECT_EQ(read_text(ignored_file), "ignored content\n");

    // Switch back to feature-a: both files return
    auto sw_feat = agent.switch_workspace("feature-a");
    ASSERT_TRUE(sw_feat.ok());
    EXPECT_EQ(read_text(file_a), "feature-a v1\n");
    EXPECT_EQ(read_text(file_b), "only in feature-a\n");

    // Undo in feature-a restores parent snapshot as a new Restore snapshot
    auto undo_res = agent.undo();
    ASSERT_TRUE(undo_res.ok());
    EXPECT_EQ(read_text(file_a), "main v1\n");
    EXPECT_FALSE(std::filesystem::exists(file_b));

    // Log preserves all history (Restore -> Saved -> Checkpoint/initial)
    auto hist = agent.log(10);
    ASSERT_TRUE(hist.ok());
    ASSERT_GE(hist.value().size(), 3u);
    EXPECT_EQ(hist.value()[0].snapshot.kind, SnapshotKind::Restore);

    // Explicit restore of snap_a brings feature-a work back
    auto rest = agent.restore(snap_a.value().id);
    ASSERT_TRUE(rest.ok());
    EXPECT_EQ(read_text(file_a), "feature-a v1\n");
    EXPECT_EQ(read_text(file_b), "only in feature-a\n");
}
