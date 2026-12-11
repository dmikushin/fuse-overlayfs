// Unit tests of the session layer: the capability-log name table of fuser
// session.rs 431-446 (the "(1 << {bit})" numbering was a measured defect) and
// the FuseReadBuf alignment rule of read_buf.rs. No mount is involved.

#include <cstring>
#include <string>

#include <gtest/gtest.h>

#include "fuse/ll/fuse_abi.hpp"
#include "fuse/ll/flags.hpp"
#include "fuse/read_buf.hpp"

namespace ovl::fuse {

// session.cpp's capability-log name table (fuser session.rs 443-447), through
// the one-line test hook next to it.
std::string init_flag_name(unsigned bit);
// The capability-log "known" set of session.rs 440.
const ll::InitFlags kKnownInitFlags = [] {
    uint64_t bits = 0;
    for (unsigned bit = 0; bit <= 42; ++bit) {
        bits |= uint64_t{1} << bit;
    }
    return ll::InitFlags::from_bits_retain(bits);
}();

// The capability-log name table of session.cpp: every name fuser has sits on
// fuser's bit (measured defect: the table once printed "(1 << 37)" for
// FUSE_PASSTHROUGH and "(1 << 47)" for REQUEST_TIMEOUT).
TEST(fuse_session, capability_log_names_are_fusers_bit_order) {
    // fuser ll/flags/init_flags.rs, name -> bit. ll/flags.hpp carries the same
    // constants; the pair is what the table must match.
    const std::pair<const char *, uint64_t> expected[] = {
        {"FUSE_ASYNC_READ", 0},
        {"FUSE_POSIX_LOCKS", 1},
        {"FUSE_FILE_OPS", 2},
        {"FUSE_ATOMIC_O_TRUNC", 3},
        {"FUSE_EXPORT_SUPPORT", 4},
        {"FUSE_BIG_WRITES", 5},
        {"FUSE_DONT_MASK", 6},
        {"FUSE_SPLICE_WRITE", 7},
        {"FUSE_SPLICE_MOVE", 8},
        {"FUSE_SPLICE_READ", 9},
        {"FUSE_FLOCK_LOCKS", 10},
        {"FUSE_HAS_IOCTL_DIR", 11},
        {"FUSE_AUTO_INVAL_DATA", 12},
        {"FUSE_DO_READDIRPLUS", 13},
        {"FUSE_READDIRPLUS_AUTO", 14},
        {"FUSE_ASYNC_DIO", 15},
        {"FUSE_WRITEBACK_CACHE", 16},
        {"FUSE_NO_OPEN_SUPPORT", 17},
        {"FUSE_PARALLEL_DIROPS", 18},
        {"FUSE_HANDLE_KILLPRIV", 19},
        {"FUSE_POSIX_ACL", 20},
        {"FUSE_ABORT_ERROR", 21},
        {"FUSE_MAX_PAGES", 22},
        {"FUSE_CACHE_SYMLINKS", 23},
        {"FUSE_NO_OPENDIR_SUPPORT", 24},
        {"FUSE_EXPLICIT_INVAL_DATA", 25},
        {"FUSE_MAP_ALIGNMENT", 26},
        {"FUSE_SUBMOUNTS", 27},
        {"FUSE_HANDLE_KILLPRIV_V2", 28},
        {"FUSE_SETXATTR_EXT", 29},
        {"FUSE_INIT_EXT", 30},
        {"FUSE_INIT_RESERVED", 31},
        {"FUSE_SECURITY_CTX", 32},
        {"FUSE_HAS_INODE_DAX", 33},
        {"FUSE_CREATE_SUPP_GROUP", 34},
        {"FUSE_HAS_EXPIRE_ONLY", 35},
        {"FUSE_DIRECT_IO_ALLOW_MMAP", 36},
        {"FUSE_PASSTHROUGH", 37},
        {"FUSE_NO_EXPORT_SUPPORT", 38},
        {"FUSE_HAS_RESEND", 39},
        {"FUSE_ALLOW_IDMAP", 40},
        {"FUSE_OVER_IO_URING", 41},
        {"FUSE_REQUEST_TIMEOUT", 42},
    };
    static_assert(sizeof(expected) / sizeof(expected[0]) == 43);
    // ll/flags.hpp's constants: the ledger the table indexes into.
    EXPECT_EQ(ll::InitFlags::FUSE_PASSTHROUGH_.bits(), uint64_t{1} << 37);
    EXPECT_EQ(ll::InitFlags::FUSE_ALLOW_IDMAP_.bits(), uint64_t{1} << 40);
    EXPECT_EQ(ll::InitFlags::FUSE_OVER_IO_URING_.bits(), uint64_t{1} << 41);
    EXPECT_EQ(ll::InitFlags::FUSE_REQUEST_TIMEOUT_.bits(), uint64_t{1} << 42);
    for (const auto &entry : expected) {
        const char *name = entry.first;
        const uint64_t bit = entry.second;
        EXPECT_EQ(init_flag_name(static_cast<unsigned>(bit)), name) << "bit " << bit;
    }
    // Every bit above 42 and the unnamed ones below have no name in fuser: the
    // log prints "(1 << N)".
    EXPECT_EQ(init_flag_name(43), "(1 << 43)");
    EXPECT_EQ(init_flag_name(63), "(1 << 63)");
}

// read_buf.rs 22-36: as_mut() returns storage aligned like fuse_in_header.
TEST(fuse_session, read_buf_is_aligned_for_fuse_in_header) {
    FuseReadBuf buffer;
    for (int i = 0; i < 4; ++i) {
        const std::span<uint8_t> slice = buffer.as_mut();
        EXPECT_EQ(reinterpret_cast<uintptr_t>(slice.data()) % alignof(ll::fuse_in_header), 0u);
        EXPECT_GE(slice.size(), ovl::sys::MAX_WRITE_SIZE);
    }
    EXPECT_EQ(ovl::sys::MAX_WRITE_SIZE + 4096, FUSE_READ_BUF_SIZE);
}

// fuser: InitFlags::all() is the union of the NAMED flags (bits 0..=42), so a
// bit above 42 is not "known" and the log stays silent about it unless the
// kernel offers it. Measured defect: an all-bits known set logged 21 extra
// "(1 << N)" lines that the oracle never prints.
TEST(fuse_session, known_init_flags_are_the_named_bits_only) {
    EXPECT_TRUE(kKnownInitFlags.contains(ll::InitFlags::FUSE_REQUEST_TIMEOUT_));
    EXPECT_FALSE(kKnownInitFlags.intersects(ll::InitFlags::from_bits_retain(uint64_t{1} << 43)));
    EXPECT_FALSE(kKnownInitFlags.intersects(ll::InitFlags::from_bits_retain(~uint64_t{0} << 43)));
    EXPECT_EQ(kKnownInitFlags.bits(), (uint64_t{1} << 43) - 1);
}

} // namespace ovl::fuse
