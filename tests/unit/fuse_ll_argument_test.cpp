// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the #[cfg(test)] module of fuser 0.17.0 ll/argument.rs: the same tests, the same
// names, the same assertions. One test per Rust #[test].

#include "fuse/ll/argument.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace {

using ovl::fuse::ll::ArgumentIterator;

// fuser: ll/mod.rs `AlignedData<T>`: a byte array aligned like the kernel buffer. fuser needs it
// because ArgumentIterator only accepts FromBytes data (aligned); the C++ iterator checks the
// alignment itself, so the test data must be aligned the same way.
alignas(8) constexpr uint8_t TEST_DATA[10] = {0x66, 0x6f, 0x6f, 0x00, 0x62,
                                              0x61, 0x72, 0x00, 0x62, 0x61};

// fuser: #[repr(C)] struct TestArgument { p1: u8, p2: u8, p3: u16 }.
struct TestArgument {
    uint8_t p1;
    uint8_t p2;
    uint16_t p3;
};
static_assert(sizeof(TestArgument) == 4);

std::span<const uint8_t> test_data() { return std::span<const uint8_t>(TEST_DATA); }

// fuser: fn all_data()
TEST(fuse_ll_argument, all_data) {
    ArgumentIterator it(test_data());
    it.fetch_str();
    const std::span<const uint8_t> arg = it.fetch_all();
    const uint8_t want[6] = {0x62, 0x61, 0x72, 0x00, 0x62, 0x61};
    ASSERT_EQ(arg.size(), sizeof(want));
    EXPECT_EQ(std::memcmp(arg.data(), want, sizeof(want)), 0);
}

// fuser: fn generic_argument()
TEST(fuse_ll_argument, generic_argument) {
    ArgumentIterator it(test_data());
    const TestArgument *arg = it.fetch<TestArgument>();
    ASSERT_NE(arg, nullptr);
    EXPECT_EQ(arg->p1, 0x66);
    EXPECT_EQ(arg->p2, 0x6f);
    EXPECT_EQ(arg->p3, 0x006f);
    arg = it.fetch<TestArgument>();
    ASSERT_NE(arg, nullptr);
    EXPECT_EQ(arg->p1, 0x62);
    EXPECT_EQ(arg->p2, 0x61);
    EXPECT_EQ(arg->p3, 0x0072);
    EXPECT_EQ(it.len(), 2u);
}

// fuser: fn string_argument()
TEST(fuse_ll_argument, string_argument) {
    ArgumentIterator it(test_data());
    EXPECT_EQ(it.fetch_str().value_or(""), std::string_view("foo"));
    EXPECT_EQ(it.fetch_str().value_or(""), std::string_view("bar"));
    EXPECT_EQ(it.len(), 2u);
}

// fuser: fn mixed_arguments()
TEST(fuse_ll_argument, mixed_arguments) {
    ArgumentIterator it(test_data());
    const TestArgument *arg = it.fetch<TestArgument>();
    ASSERT_NE(arg, nullptr);
    EXPECT_EQ(arg->p1, 0x66);
    EXPECT_EQ(arg->p2, 0x6f);
    EXPECT_EQ(arg->p3, 0x006f);
    EXPECT_EQ(it.fetch_str().value_or(""), std::string_view("bar"));
    const std::span<const uint8_t> arg2 = it.fetch_all();
    ASSERT_EQ(arg2.size(), 2u);
    EXPECT_EQ(arg2[0], 0x62);
    EXPECT_EQ(arg2[1], 0x61);
}

// fuser: fn out_of_data()
TEST(fuse_ll_argument, out_of_data) {
    ArgumentIterator it(test_data());
    EXPECT_NE(it.fetch<uint64_t>(), nullptr);
    EXPECT_EQ(it.fetch<TestArgument>(), nullptr);
    EXPECT_EQ(it.len(), 2u);
    EXPECT_FALSE(it.fetch_str().has_value());
    EXPECT_EQ(it.len(), 2u);
}

} // namespace
