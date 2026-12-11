#include "zwirl/capture/ignore.hpp"
#include "zwirl/capture/watcher.hpp"
#include "zwirl/core/ids.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

using namespace zwirl::capture;
using namespace zwirl::core;

TEST(IgnoreRulesTest, DefaultsAndZwirlignore) {
    IgnoreRules rules;
    EXPECT_TRUE(rules.is_ignored(".zwirl/meta.db", false));
    EXPECT_TRUE(rules.is_ignored("node_modules/pkg/index.js", false));
    EXPECT_TRUE(rules.is_ignored("debug.log", false));
    EXPECT_TRUE(rules.is_ignored(".env.local", false));
    EXPECT_TRUE(rules.is_ignored("keys/server.pem", false));
    EXPECT_FALSE(rules.is_ignored("src/main.cpp", false));

    // `.zwirl/` is locked and cannot be un-ignored
    rules.add_pattern("!.zwirl/", false);
    EXPECT_TRUE(rules.is_ignored(".zwirl/meta.db", false));

    // User pattern can ignore and un-ignore other files
    rules.add_pattern("*.tmp", false);
    rules.add_pattern("!keep.tmp", false);
    EXPECT_TRUE(rules.is_ignored("scratch.tmp", false));
    EXPECT_FALSE(rules.is_ignored("keep.tmp", false));
}

TEST(ScannerTest, ScansOnlyNonIgnoredFiles) {
    const auto root = std::filesystem::temp_directory_path() /
                      ("zwirl_scan_" + UuidV7::generate().to_string());
    std::filesystem::create_directories(root / "src");
    std::filesystem::create_directories(root / "node_modules" / "foo");
    std::filesystem::create_directories(root / ".zwirl");

    {
        std::ofstream(root / "src" / "app.cpp") << "int x = 1;";
        std::ofstream(root / "node_modules" / "foo" / "bar.js") << "ignored";
        std::ofstream(root / ".zwirl" / "meta.db") << "ignored";
    }

    IgnoreRules rules;
    auto res = scan_directory(root, rules);
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().size(), 1u);
    EXPECT_EQ(res.value()[0].rel_path, "src/app.cpp");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}
