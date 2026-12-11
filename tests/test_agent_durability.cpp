#include "zwirl/agent/workspace_agent.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>

using namespace zwirl::agent;
using namespace zwirl::core;

namespace {

class TempProject {
public:
    TempProject()
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_durability_" + UuidV7::generate().to_string())) {
        std::filesystem::create_directories(path_);
    }
    ~TempProject() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace

TEST(AgentDurabilityTest, KillingAgentLosesNothingReportedAsSaved) {
    TempProject proj;
    const auto file_a = proj.path() / "src" / "a.txt";
    std::filesystem::create_directories(file_a.parent_path());

    UuidV7 workspace_id;
    std::size_t saved_count = 0;

    // 1. Initialize and watch project, write files, wait for Saved notification
    {
        WorkspaceAgent agent(proj.path());
        auto init_res = agent.init("tester");
        ASSERT_TRUE(init_res.ok());
        workspace_id = init_res.value().active_workspace_id;

        std::mutex mu;
        std::condition_variable cv;
        std::atomic<std::size_t> total_saved{0};

        ASSERT_TRUE(agent.start_watching([&](std::size_t n) {
            total_saved.fetch_add(n, std::memory_order_release);
            std::lock_guard lock(mu);
            cv.notify_all();
        }).ok());

        {
            std::ofstream out(file_a, std::ios::binary | std::ios::trunc);
            out << "version 1\n";
            out.flush();
        }

        {
            std::unique_lock lock(mu);
            ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds{5}, [&] {
                return total_saved.load(std::memory_order_acquire) >= 1;
            }));
        }
        saved_count = total_saved.load(std::memory_order_acquire);
        // Agent destructor simulates shutdown/kill after reporting Saved
    }

    // 2. Reopen project in a fresh agent instance and verify durability
    {
        WorkspaceAgent reopened(proj.path());
        ASSERT_TRUE(reopened.open().ok());
        ASSERT_TRUE(reopened.db().integrity_check().ok());

        auto st = reopened.status();
        ASSERT_TRUE(st.ok());
        EXPECT_GE(st.value().last_seq, saved_count);

        auto entry = reopened.db().get_file(workspace_id, "src/a.txt");
        ASSERT_TRUE(entry.ok());
        ASSERT_TRUE(entry.value().has_value());

        auto bytes = reopened.objects().get_bytes(entry.value()->hash);
        ASSERT_TRUE(bytes.ok());
        std::string content(reinterpret_cast<const char*>(bytes.value().data()),
                            bytes.value().size());
        EXPECT_EQ(content, "version 1\n");
    }
}

TEST(AgentDurabilityTest, RenamePreservesFileId) {
    TempProject proj;
    const auto file_old = proj.path() / "old.txt";
    const auto file_new = proj.path() / "new.txt";
    {
        std::ofstream out(file_old, std::ios::binary);
        out << "same content for rename";
    }

    WorkspaceAgent agent(proj.path());
    auto init_res = agent.init("tester");
    ASSERT_TRUE(init_res.ok());
    const auto ws_id = init_res.value().active_workspace_id;

    auto scan1 = agent.scan_and_commit();
    ASSERT_TRUE(scan1.ok());
    EXPECT_EQ(scan1.value(), 1u);

    auto f1 = agent.db().get_file(ws_id, "old.txt");
    ASSERT_TRUE(f1.ok() && f1.value().has_value());
    const auto original_id = f1.value()->file_id;

    // Simulate rename as delete + create
    std::filesystem::rename(file_old, file_new);
    auto proc = agent.process_events({
        zwirl::capture::DebouncedEvent{"old.txt", zwirl::capture::RawEventKind::Deleted},
        zwirl::capture::DebouncedEvent{"new.txt", zwirl::capture::RawEventKind::Modified},
    });
    ASSERT_TRUE(proc.ok());
    EXPECT_EQ(proc.value(), 2u);

    auto f2 = agent.db().get_file(ws_id, "new.txt");
    ASSERT_TRUE(f2.ok() && f2.value().has_value());
    EXPECT_EQ(f2.value()->file_id, original_id);
}
