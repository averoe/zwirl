#include "zwirl/merge/merge.hpp"

#include <gtest/gtest.h>

#include <filesystem>

using namespace zwirl::core;
using namespace zwirl::merge;
using namespace zwirl::store;

TEST(LineMergeTest, NonOverlappingEditsMergeCleanly) {
    const std::string base = "line1\nline2\nline3\nline4\n";
    const std::string ours = "line1_ours\nline2\nline3\nline4\n";
    const std::string theirs = "line1\nline2\nline3\nline4_theirs\n";

    auto res = three_way_line_merge(base, ours, theirs);
    EXPECT_TRUE(res.clean);
    EXPECT_EQ(res.merged, "line1_ours\nline2\nline3\nline4_theirs\n");
}

TEST(LineMergeTest, OverlappingEditsConflictWithoutMarkers) {
    const std::string base = "line1\nline2\nline3\n";
    const std::string ours = "line1\nours2\nline3\n";
    const std::string theirs = "line1\ntheirs2\nline3\n";

    auto res = three_way_line_merge(base, ours, theirs, false);
    EXPECT_FALSE(res.clean);
    EXPECT_EQ(res.merged, ours);
}

TEST(TreeMergeTest, RenamePlusEditAppliesBothAndConflictsLoseNoInput) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("zwirl_merge_" + UuidV7::generate().to_string());
    ObjectStore store(dir / ".zwirl");
    ASSERT_TRUE(store.init().ok());

    auto put_str = [&](std::string_view s) {
        return store.put_bytes(std::as_bytes(std::span{s.data(), s.size()})).value();
    };

    const auto fid_rename = UuidV7::generate();
    const auto fid_conflict = UuidV7::generate();

    const auto h_base = put_str("a\nb\nc\n");
    const auto h_edited = put_str("a\nb_edited\nc\n");
    const auto h_c_base = put_str("x\n");
    const auto h_c_ours = put_str("x_ours\n");
    const auto h_c_theirs = put_str("x_theirs\n");

    TreeObject base_tree{{
        {fid_rename, "old.txt", h_base, 6, 0644},
        {fid_conflict, "c.txt", h_c_base, 2, 0644},
    }};
    TreeObject ours_tree{{
        {fid_rename, "new.txt", h_base, 6, 0644},
        {fid_conflict, "c.txt", h_c_ours, 7, 0644},
    }};
    TreeObject theirs_tree{{
        {fid_rename, "old.txt", h_edited, 13, 0644},
        {fid_conflict, "c.txt", h_c_theirs, 9, 0644},
    }};

    auto res = three_way_tree_merge(base_tree, ours_tree, theirs_tree, store);
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().conflicts.size(), 1u);
    EXPECT_EQ(res.value().conflicts[0].kind, ConflictKind::Content);
    EXPECT_EQ(res.value().conflicts[0].base, h_c_base);
    EXPECT_EQ(res.value().conflicts[0].ours, h_c_ours);
    EXPECT_EQ(res.value().conflicts[0].theirs, h_c_theirs);

    // Rename + edit applied both
    bool found_renamed = false;
    for (const auto& e : res.value().merged_tree.entries) {
        if (e.file_id == fid_rename) {
            found_renamed = true;
            EXPECT_EQ(e.path, "new.txt");
            EXPECT_EQ(e.hash, h_edited);
        }
    }
    EXPECT_TRUE(found_renamed);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
