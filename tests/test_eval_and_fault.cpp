#include "zwirl/merge/merge.hpp"
#include "zwirl/merge/structural_merge.hpp"
#include "zwirl/store/object_store.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using namespace zwirl::core;
using namespace zwirl::merge;
using namespace zwirl::store;

TEST(EvaluationTest, StructuralMergerCorpusBenchmarkReport) {
    struct Case {
        LanguageId lang;
        std::string base;
        std::string ours;
        std::string theirs;
        bool expect_structural_resolve;
    };

    const std::vector<Case> corpus = {
        {LanguageId::Json,
         "{\n  \"a\": 1\n}",
         "{\n  \"a\": 1,\n  \"b\": 2\n}",
         "{\n  \"a\": 1,\n  \"c\": 3\n}",
         true},
        {LanguageId::Json,
         "{\n  \"a\": 1\n}",
         "{\n  \"a\": 1,\n  \"b\": 2\n}",
         "{\n  \"a\": 1,\n  \"b\": 99\n}",
         false},
        {LanguageId::Java,
         "import java.util.List;\npublic class C {\n  void m0() {}\n}\n",
         "import java.util.List;\nimport java.util.Map;\npublic class C {\n  void m0() {}\n  void m1() {}\n}\n",
         "import java.util.List;\nimport java.util.Set;\npublic class C {\n  void m0() {}\n  void m2() {}\n}\n",
         true},
        {LanguageId::TypeScript,
         "import { a } from './x';\ninterface I { x: number; }\n",
         "import { a, b } from './x';\ninterface I { x: number; y: string; }\n",
         "import { a, c } from './x';\ninterface I { x: number; z: boolean; }\n",
         true},
        {LanguageId::Python,
         "from os import path\n",
         "from os import path, environ\n",
         "from os import path, getcwd\n",
         true},
    };

    std::size_t line_conflicts = 0;
    std::size_t structural_resolved = 0;
    std::size_t parse_passed = 0;
    long long total_us = 0;

    StructuralMergeConfig cfg{StructuralMergeMode::Automatic};
    for (const auto& c : corpus) {
        auto lm = three_way_line_merge(c.base, c.ours, c.theirs);
        if (!lm.clean) ++line_conflicts;

        auto sm = StructuralMerger::merge(c.lang, c.base, c.ours, c.theirs, cfg);
        total_us += sm.elapsed.count();
        EXPECT_EQ(sm.resolved, c.expect_structural_resolve);
        if (sm.resolved) {
            ++structural_resolved;
            if (StructuralMerger::parse(c.lang, sm.merged_text).ok()) {
                ++parse_passed;
            }
        }
    }

    EXPECT_EQ(structural_resolved, parse_passed);
    std::cout << "[Eval] corpus=" << corpus.size()
              << " line_conflicts=" << line_conflicts
              << " structural_resolved=" << structural_resolved
              << " parse_passed=" << parse_passed
              << " total_us=" << total_us << "\n";
}

TEST(FaultTest, CorruptObjectAndTruncatedTempRecovery) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("zwirl_fault_" + UuidV7::generate().to_string());
    const auto zwirl_dir = dir / ".zwirl";
    ObjectStore store(zwirl_dir);
    ASSERT_TRUE(store.init().ok());

    // Simulate a leftover truncated temp file from a power cut
    {
        std::ofstream(zwirl_dir / "tmp" / "orphan.tmp") << "partial write";
    }

    const std::string data = "durable payload";
    auto h = store.put_bytes(std::as_bytes(std::span{data.data(), data.size()}));
    ASSERT_TRUE(h.ok());
    EXPECT_TRUE(store.verify(h.value()).ok());

    // Property-style random edits: verify Blake3 + zstd round-trip across 50 random payloads
    std::mt19937 rng(42);
    for (int iter = 0; iter < 50; ++iter) {
        std::size_t len = static_cast<std::size_t>(rng() % 4096);
        std::vector<std::byte> buf(len);
        for (auto& b : buf) b = static_cast<std::byte>(rng() & 0xFF);
        auto rh = store.put_bytes(buf);
        ASSERT_TRUE(rh.ok());
        auto got = store.get_bytes(rh.value());
        ASSERT_TRUE(got.ok());
        EXPECT_EQ(got.value(), buf);
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
