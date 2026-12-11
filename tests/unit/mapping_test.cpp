// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from src/mapping.rs tests at 04ca1ff: one TEST() per Rust #[test], with
// the same name (tools/check_test_inventory.py matches on the name) and the same
// assertions.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "mapping.hpp"

using ovl::mapping::find_mapping;
using ovl::mapping::IdMapping;
using ovl::mapping::parse_mappings;

TEST(Mapping, test_parse_mappings) {
    const auto m = parse_mappings("0:1000:1");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->size(), 1u);
    EXPECT_EQ((*m)[0].host, 0u);
    EXPECT_EQ((*m)[0].to, 1000u);
    EXPECT_EQ((*m)[0].len, 1u);
}

TEST(Mapping, test_parse_mappings_multiple) {
    const auto m = parse_mappings("0:1000:1:1:1001:65535");
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->size(), 2u);
}

TEST(Mapping, test_parse_mappings_leading_colon) {
    const auto m = parse_mappings(":0:100:10000");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->size(), 1u);
    EXPECT_EQ((*m)[0].host, 0u);
    EXPECT_EQ((*m)[0].to, 100u);
    EXPECT_EQ((*m)[0].len, 10000u);
}

TEST(Mapping, test_parse_mappings_invalid) {
    EXPECT_FALSE(parse_mappings("0:1000").has_value());
    EXPECT_FALSE(parse_mappings("abc:1000:1").has_value());
    // Rust: format!("invalid mapping specified: {}", s), echoed verbatim.
    const auto err = parse_mappings("0:1000");
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), "invalid mapping specified: 0:1000");
    const auto bad_number = parse_mappings("abc:1000:1");
    ASSERT_FALSE(bad_number.has_value());
    EXPECT_EQ(bad_number.error(), "invalid mapping specified: abc:1000:1");
}

TEST(Mapping, test_find_mapping_direct) {
    const std::vector<IdMapping> m{{1000, 0, 1}};
    // host 1000 -> container 0
    EXPECT_EQ(find_mapping(1000, m, true, false, std::nullopt, 65534), 0u);
    // host 1001 -> overflow
    EXPECT_EQ(find_mapping(1001, m, true, false, std::nullopt, 65534), 65534u);
}

TEST(Mapping, test_find_mapping_reverse) {
    const std::vector<IdMapping> m{{1000, 0, 1}};
    // container 0 -> host 1000
    EXPECT_EQ(find_mapping(0, m, false, false, std::nullopt, 65534), 1000u);
}

TEST(Mapping, test_squash_to_root) {
    const std::vector<IdMapping> m{{1000, 0, 1}};
    EXPECT_EQ(find_mapping(500, m, true, true, std::nullopt, 65534), 0u);
}

TEST(Mapping, test_squash_to_uid) {
    const std::vector<IdMapping> m{{1000, 0, 1}};
    EXPECT_EQ(find_mapping(500, m, true, false, 42, 65534), 42u);
    // squash_to_uid takes precedence over squash_to_root
    EXPECT_EQ(find_mapping(500, m, true, true, 42, 65534), 42u);
}
