#include "zwirl/core/hash.hpp"
#include "zwirl/core/ids.hpp"

#include <gtest/gtest.h>

using namespace zwirl::core;

TEST(CoreIdsTest, UuidV7RoundTrip) {
    const auto id1 = UuidV7::generate();
    const auto id2 = UuidV7::generate();

    EXPECT_FALSE(id1.is_nil());
    EXPECT_NE(id1, id2);

    const std::string s = id1.to_string();
    EXPECT_EQ(s.size(), 36u);
    EXPECT_EQ(s[14], '7');  // Version 7

    auto parsed = UuidV7::parse(s);
    ASSERT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value(), id1);
}

TEST(CoreHashTest, Blake3RoundTrip) {
    const auto h1 = Blake3Hash::from_string("hello zwirl");
    const auto h2 = Blake3Hash::from_string("hello zwirl");
    const auto h3 = Blake3Hash::from_string("different");

    EXPECT_EQ(h1, h2);
    EXPECT_NE(h1, h3);
    EXPECT_EQ(h1.hex().size(), 64u);
    EXPECT_TRUE(h1.prefixed().starts_with("b3:"));

    auto parsed = Blake3Hash::parse(h1.prefixed());
    ASSERT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value(), h1);
}
