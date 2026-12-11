#include "zwirl/merge/merge.hpp"
#include "zwirl/merge/structural_merge.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>

using namespace zwirl::core;
using namespace zwirl::merge;
using namespace zwirl::store;

TEST(StructuralMergeTest, JsonConcurrentKeyInsertionsAutoResolve) {
    const std::string base = R"({
  "name": "zwirl"
})";
    const std::string ours = R"({
  "name": "zwirl",
  "port": 8080
})";
    const std::string theirs = R"({
  "name": "zwirl",
  "host": "localhost"
})";

    // Line merge conflicts on adjacent lines after `"name": "zwirl"`
    auto lm = three_way_line_merge(base, ours, theirs);
    EXPECT_FALSE(lm.clean);

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto sm = StructuralMerger::merge(LanguageId::Json, base, ours, theirs, cfg);
    ASSERT_TRUE(sm.resolved) << sm.fallback_reason;
    EXPECT_TRUE(sm.auto_resolved);

    const auto parsed = nlohmann::json::parse(sm.merged_text);
    EXPECT_EQ(parsed["name"], "zwirl");
    EXPECT_EQ(parsed["port"], 8080);
    EXPECT_EQ(parsed["host"], "localhost");
}

TEST(StructuralMergeTest, JsonDuplicateKeyWithDifferentValuesFallsBack) {
    const std::string base = R"({"name": "zwirl"})";
    const std::string ours = R"({"name": "zwirl", "port": 8080})";
    const std::string theirs = R"({"name": "zwirl", "port": 9090})";

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto sm = StructuralMerger::merge(LanguageId::Json, base, ours, theirs, cfg);
    EXPECT_FALSE(sm.resolved);
    EXPECT_TRUE(sm.fell_back);
}

TEST(StructuralMergeTest, JavaConcurrentImportsAndMethodsAutoResolve) {
    const std::string base =
        "import java.util.List;\n\n"
        "public class App {\n"
        "  public void run() {}\n"
        "}\n";
    const std::string ours =
        "import java.util.List;\n"
        "import java.util.Map;\n\n"
        "public class App {\n"
        "  public void run() {}\n"
        "  public int alpha() { return 1; }\n"
        "}\n";
    const std::string theirs =
        "import java.util.List;\n"
        "import java.util.Set;\n\n"
        "public class App {\n"
        "  public void run() {}\n"
        "  public int beta() { return 2; }\n"
        "}\n";

    // Line merge conflicts on both imports and class body
    auto lm = three_way_line_merge(base, ours, theirs);
    EXPECT_FALSE(lm.clean);

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto sm = StructuralMerger::merge(LanguageId::Java, base, ours, theirs, cfg);
    ASSERT_TRUE(sm.resolved) << sm.fallback_reason;
    EXPECT_NE(sm.merged_text.find("import java.util.Map;"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("import java.util.Set;"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("alpha()"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("beta()"), std::string::npos);
}

TEST(StructuralMergeTest, JavaDuplicateMethodSignatureFallsBack) {
    const std::string base = "public class App {\n  public void run() {}\n}\n";
    const std::string ours =
        "public class App {\n  public void run() {}\n  public int calc(int x) { return x + 1; }\n}\n";
    const std::string theirs =
        "public class App {\n  public void run() {}\n  public int calc(int x) { return x * 2; }\n}\n";

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto sm = StructuralMerger::merge(LanguageId::Java, base, ours, theirs, cfg);
    EXPECT_FALSE(sm.resolved);
    EXPECT_TRUE(sm.fell_back);
}

TEST(StructuralMergeTest, TreeMergeUsesStructuralMergerWhenAutomatic) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("zwirl_sm_tree_" + UuidV7::generate().to_string());
    ObjectStore store(dir / ".zwirl");
    ASSERT_TRUE(store.init().ok());

    auto put = [&](std::string_view s) {
        return store.put_bytes(std::as_bytes(std::span{s.data(), s.size()})).value();
    };

    const auto fid = UuidV7::generate();
    const auto h_b = put("{\n  \"a\": 1\n}");
    const auto h_o = put("{\n  \"a\": 1,\n  \"b\": 2\n}");
    const auto h_t = put("{\n  \"a\": 1,\n  \"c\": 3\n}");

    TreeObject base{{{fid, "pkg.json", h_b, 12, 0644}}};
    TreeObject ours{{{fid, "pkg.json", h_o, 20, 0644}}};
    TreeObject theirs{{{fid, "pkg.json", h_t, 20, 0644}}};

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto res = three_way_tree_merge(base, ours, theirs, store, cfg);
    ASSERT_TRUE(res.ok());
    EXPECT_FALSE(res.value().has_conflicts());
    ASSERT_EQ(res.value().auto_resolved_paths.size(), 1u);
    EXPECT_EQ(res.value().auto_resolved_paths[0], "pkg.json");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(StructuralMergeTest, TypeScriptNamedImportsAndInterfaceAutoResolve) {
    const std::string base =
        "import { alpha } from './mod';\n"
        "interface Config {\n"
        "  name: string;\n"
        "}\n";
    const std::string ours =
        "import { alpha, beta } from './mod';\n"
        "interface Config {\n"
        "  name: string;\n"
        "  port: number;\n"
        "}\n";
    const std::string theirs =
        "import { alpha, gamma } from './mod';\n"
        "interface Config {\n"
        "  name: string;\n"
        "  host: string;\n"
        "}\n";

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto sm = StructuralMerger::merge(LanguageId::TypeScript, base, ours, theirs, cfg);
    ASSERT_TRUE(sm.resolved) << sm.fallback_reason;
    EXPECT_NE(sm.merged_text.find("beta"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("gamma"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("port"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("host"), std::string::npos);
}

TEST(StructuralMergeTest, PythonFromImportNamesAutoResolve) {
    const std::string base = "from typing import List\n";
    const std::string ours = "from typing import List, Dict\n";
    const std::string theirs = "from typing import List, Optional\n";

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    auto sm = StructuralMerger::merge(LanguageId::Python, base, ours, theirs, cfg);
    ASSERT_TRUE(sm.resolved) << sm.fallback_reason;
    EXPECT_NE(sm.merged_text.find("Dict"), std::string::npos);
    EXPECT_NE(sm.merged_text.find("Optional"), std::string::npos);
}
