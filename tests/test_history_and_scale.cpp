#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/store/chunker.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <set>
#include <vector>

using namespace zwirl::agent;
using namespace zwirl::core;
using namespace zwirl::store;

TEST(HistoryToolsTest, AnnotateTagBisectAndEnvDetect) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("zwirl_hist_" + UuidV7::generate().to_string());
    std::filesystem::create_directories(dir);

    auto write_f = [&](std::string_view name, std::string_view content) {
        std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
        out << content;
    };

    write_f("app.txt", "line1\nline2\n");
    write_f("package.json", R"({"name":"demo"})");

    WorkspaceAgent agent(dir);
    ASSERT_TRUE(agent.init("alice").ok());
    auto s1 = agent.save("v1").value();

    write_f("app.txt", "line1\nline2\nline3_bug\n");
    auto s2 = agent.save("v2").value();

    write_f("app.txt", "line1\nline2\nline3_bug\nline4\n");
    auto s3 = agent.save("v3").value();

    // Annotate attributes lines 1-2 to s1, line 3 to s2, line 4 to s3
    auto ann = agent.annotate("app.txt");
    ASSERT_TRUE(ann.ok());
    ASSERT_EQ(ann.value().size(), 4u);
    EXPECT_EQ(ann.value()[0].change_id, s1.change_id);
    EXPECT_EQ(ann.value()[2].change_id, s2.change_id);
    EXPECT_EQ(ann.value()[3].change_id, s3.change_id);

    // Tags
    ASSERT_TRUE(agent.create_tag("v1.0", s1.id).ok());
    auto tags = agent.list_tags();
    ASSERT_TRUE(tags.ok());
    ASSERT_EQ(tags.value().size(), 1u);
    EXPECT_EQ(tags.value()[0].snapshot_id, s1.id);

    // Bisect finds s2 as the first bad snapshot
    auto bad = agent.bisect(s1.id, s3.id, [&](const SnapshotRecord& snap) {
        return snap.id == s1.id;  // Only s1 is good
    });
    ASSERT_TRUE(bad.ok());
    ASSERT_TRUE(bad.value().has_value());
    EXPECT_EQ(*bad.value(), s2.id);

    // Environment detection
    auto envs = agent.detect_environments();
    ASSERT_EQ(envs.size(), 1u);
    EXPECT_EQ(envs[0].ecosystem, "node");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(ScaleTest, FastCdcChunkingAndGarbageCollection) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("zwirl_scale_" + UuidV7::generate().to_string());
    ObjectStore store(dir / ".zwirl");
    ASSERT_TRUE(store.init().ok());

    // Create 256 KB deterministic buffer and chunk with smaller test thresholds
    std::vector<std::byte> data(256 * 1024);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((i * 131 + 7) & 0xFF);
    }

    ChunkConfig cfg;
    cfg.min_size = 16 * 1024;
    cfg.avg_size = 32 * 1024;
    cfg.max_size = 64 * 1024;

    auto manifest_h = FastCdcChunker::put_chunked(store, data, cfg);
    ASSERT_TRUE(manifest_h.ok());

    auto restored = FastCdcChunker::get_chunked(store, manifest_h.value());
    ASSERT_TRUE(restored.ok());
    EXPECT_EQ(restored.value(), data);

    // Put an unreachable object and verify gc() removes only it
    const std::string garbage = "unreachable garbage";
    auto g_h = store.put_bytes(std::as_bytes(std::span{garbage.data(), garbage.size()})).value();
    EXPECT_TRUE(store.exists(g_h));

    auto removed = store.gc(std::set<Blake3Hash>{manifest_h.value()});
    ASSERT_TRUE(removed.ok());
    EXPECT_GE(removed.value(), 1u);
    EXPECT_FALSE(store.exists(g_h));
    EXPECT_TRUE(store.exists(manifest_h.value()));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
