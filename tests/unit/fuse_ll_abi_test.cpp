// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tests of src/fuse/ll/fuse_abi.hpp. fuser's ll/fuse_abi.rs has no #[test] of its own (the layout
// is proved by zerocopy's derives); the sizes are asserted at compile time in the header, derived
// from the field order and cross-checked against the reply byte vectors of ll/reply.rs. The tests
// here are the byte-level checks that fuser's reply tests pin and that belong to the ABI alone:
// the encoders of ll/reply.rs (llreply) are checked against the same vectors there.

#include "fuse/ll/fuse_abi.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>

namespace {

using namespace ovl::fuse::ll;

// ll/reply.rs test reply_open: out header + fuse_open_out(0x1122, 0x33, 0).
TEST(fuse_ll_abi, reply_open_bytes) {
    const fuse_out_header header{0x20, 0, 0xdeadbeef};
    const fuse_open_out open{0x1122, 0x33, 0};
    uint8_t buf[32];
    std::memcpy(buf, as_bytes(header), 16);
    std::memcpy(buf + 16, as_bytes(open), 16);
    const uint8_t want[32] = {0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad,
                              0xde, 0x00, 0x00, 0x00, 0x00, 0x22, 0x11, 0x00, 0x00, 0x00, 0x00,
                              0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    EXPECT_EQ(std::memcmp(buf, want, 32), 0);
}

// ll/reply.rs test reply_lock payload: fuse_file_lock(0x11, 0x22, 0x33, 0x44).
TEST(fuse_ll_abi, reply_lock_bytes) {
    const fuse_file_lock lk{0x11, 0x22, 0x33, 0x44};
    const uint8_t want[24] = {0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                              0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                              0x33, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00};
    EXPECT_EQ(std::memcmp(as_bytes(lk), want, 24), 0);
}

// fuse_opcode::try_from: every enumerator of ll/fuse_abi.rs maps back, and the values the kernel
// never sends have no opcode (num_enum's TryFromPrimitiveError).
TEST(fuse_ll_abi, opcode_try_from) {
    EXPECT_EQ(try_from(1u), FuseOpcode::FUSE_LOOKUP);
    EXPECT_EQ(try_from(26u), FuseOpcode::FUSE_INIT);
    EXPECT_EQ(try_from(47u), FuseOpcode::FUSE_COPY_FILE_RANGE);
    EXPECT_EQ(try_from(4096u), FuseOpcode::CUSE_INIT);
    EXPECT_EQ(try_from(0u), std::nullopt);
    EXPECT_EQ(try_from(7u), std::nullopt);  // the gap of ll/fuse_abi.rs
    EXPECT_EQ(try_from(19u), std::nullopt); // FUSE_GETDIR was retired
    EXPECT_EQ(try_from(48u), std::nullopt);
}

// fuse_notify_code::try_from.
TEST(fuse_ll_abi, notify_code_try_from) {
    const FuseNotifyCode tag = FuseNotifyCode::FUSE_POLL;
    EXPECT_EQ(try_from(&tag, 1u), FuseNotifyCode::FUSE_POLL);
    EXPECT_EQ(try_from(&tag, 6u), FuseNotifyCode::FUSE_NOTIFY_DELETE);
    EXPECT_EQ(try_from(&tag, 0u), std::nullopt);
    EXPECT_EQ(try_from(&tag, 7u), std::nullopt);
}

// fuser: fuse_setattr_in::atime_now / mtime_now (ll/fuse_abi.rs 336-344).
TEST(fuse_ll_abi, setattr_now) {
    fuse_setattr_in in{};
    in.valid = 1u << 7; // FATTR_ATIME_NOW
    EXPECT_TRUE(fuse_setattr_in_atime_now(in));
    EXPECT_FALSE(fuse_setattr_in_mtime_now(in));
    in.valid = 1u << 8; // FATTR_MTIME_NOW
    EXPECT_FALSE(fuse_setattr_in_atime_now(in));
    EXPECT_TRUE(fuse_setattr_in_mtime_now(in));
}

} // namespace
