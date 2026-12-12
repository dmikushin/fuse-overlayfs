// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/reply.rs `mod test` (ll/reply.rs 540-921): the wire bytes of
// every reply, ported test for test with the same names and the same expected
// vectors. The vectors are the oracle's own: a reply whose bytes differ from
// these cannot be read by the kernel the way fuser's was.
//
// fuser's `reply_xtimes` is #[cfg(target_os = "macos")] and has no Linux
// counterpart; it is not ported (the port has no macfuse path).
//
// The fuser tests do not cover four replies the overlay uses; reply_lseek,
// reply_poll, reply_ioctl and reply_directory_plus below pin their bytes the
// same way, with the expected stream assembled from the field layout of
// ll/fuse_abi.rs rather than from the structs under test.

#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "fuse/ll/reply.hpp"
#include "fuse_ll_test_util.hpp"

namespace {

using Bytes = std::vector<uint8_t>;
using namespace ovl::fuse::ll;
// A namespace alias is not reachable through a using-directive, so the test
// repeats ll's own `abi` alias (fuser: `use crate::ll::fuse_abi as abi;`).
namespace abi = ::ovl::fuse::ll;

// fuser: r.with_iovec(RequestId(0xdeadbeef), ioslice_to_vec)
Bytes wire(const Response &r) { return with_iovec(r, RequestId(0xdeadbeef), test::ioslice_to_vec); }

// fuser: UNIX_EPOCH + Duration::new(0x1234, 0x5678)
constexpr int64_t kSecs = 0x1234;
constexpr int64_t kNanos = 0x5678;

// One tick of system_clock in nanoseconds: 1 under libstdc++ (its system_clock is nanoseconds),
// 1000 under libc++'s microsecond clock. fuser's vectors below carry timestamps with nanosecond
// digits (0x5678 ns in the attributes, 0x4321 ns in the TTLs), which a coarser clock cannot hold
// -- a time_point of that clock has no place for them -- so those tests say why they are skipped
// there instead of failing on an instant they could not build.
constexpr int64_t kTickNanos =
    std::chrono::nanoseconds(std::chrono::system_clock::duration(1)).count();
constexpr bool kHoldsNanoseconds = kTickNanos == 1;

FileAttr test_attr(uint32_t blksize) {
    FileAttr attr{};
    attr.ino = INodeNo(0x11);
    attr.size = 0x22;
    attr.blocks = 0x33;
    const SystemTime time = std::chrono::time_point_cast<SystemTime::duration>(
        SystemTime{} + std::chrono::seconds(kSecs) + std::chrono::nanoseconds(kNanos));
    attr.atime = time;
    attr.mtime = time;
    attr.ctime = time;
    attr.crtime = time;
    attr.kind = FileType::RegularFile;
    attr.perm = 0644;
    attr.nlink = 0x55;
    attr.uid = 0x66;
    attr.gid = 0x77;
    attr.rdev = 0x88;
    attr.flags = 0x99;
    attr.blksize = blksize;
    return attr;
}

TEST(FuseLlReply, reply_empty) {
    const ResponseEmpty r;
    const Bytes expected = {
        0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xef, 0xbe, 0xad, 0xde, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_error) {
    // fuser: ResponseErrno(Errno(NonZeroI32::new(66).unwrap()))
    const ResponseErrno r(Errno(66));
    const Bytes expected = {
        0x10, 0x00, 0x00, 0x00, 0xbe, 0xff, 0xff, 0xff,
        0xef, 0xbe, 0xad, 0xde, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_data) {
    const std::string_view data("\xde\xad\xbe\xef", 4);
    const ResponseData r = ResponseData::new_data(data);
    const Bytes expected = {
        0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe,
        0xad, 0xde, 0x00, 0x00, 0x00, 0x00, 0xde, 0xad, 0xbe, 0xef,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_entry) {
    if (!kHoldsNanoseconds) {
        GTEST_SKIP() << "fuser's vector has nanosecond digits (0x5678 ns timestamp, 0x4321 ns "
                        "TTL); this clock's tick is "
                     << kTickNanos << " ns and cannot hold them";
    }
    Bytes expected = {
        0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde, 0x00, 0x00,
        0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x65, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x65, 0x87,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21, 0x43, 0x00, 0x00, 0x21, 0x43, 0x00, 0x00,
        0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x12, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x12,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x56, 0x00, 0x00, 0x78, 0x56, 0x00, 0x00,
        0x78, 0x56, 0x00, 0x00, 0xa4, 0x81, 0x00, 0x00, 0x55, 0x00, 0x00, 0x00, 0x66, 0x00,
        0x00, 0x00, 0x77, 0x00, 0x00, 0x00, 0x88, 0x00, 0x00, 0x00,
    };
    expected.insert(expected.end(), {0xbb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    expected[0] = uint8_t(expected.size());

    const FileAttr attr = test_attr(0xbb);
    const Duration ttl = std::chrono::seconds(0x8765) + std::chrono::nanoseconds(0x4321);
    const auto r = ResponseStruct<abi::fuse_entry_out>::new_entry(INodeNo(0x11), Generation(0xaa),
                                                                  Attr(attr), ttl, ttl);
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_attr) {
    if (!kHoldsNanoseconds) {
        GTEST_SKIP() << "fuser's vector has nanosecond digits (0x5678 ns timestamp, 0x4321 ns "
                        "TTL); this clock's tick is "
                     << kTickNanos << " ns and cannot hold them";
    }
    Bytes expected = {
        0x70, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde, 0x00, 0x00,
        0x00, 0x00, 0x65, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21, 0x43, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x34, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x56, 0x00, 0x00,
        0x78, 0x56, 0x00, 0x00, 0x78, 0x56, 0x00, 0x00, 0xa4, 0x81, 0x00, 0x00, 0x55, 0x00,
        0x00, 0x00, 0x66, 0x00, 0x00, 0x00, 0x77, 0x00, 0x00, 0x00, 0x88, 0x00, 0x00, 0x00,
    };
    expected.insert(expected.end(), {0xbb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    expected[0] = uint8_t(expected.size());

    const FileAttr attr = test_attr(0xbb);
    const Duration ttl = std::chrono::seconds(0x8765) + std::chrono::nanoseconds(0x4321);
    const auto r = ResponseStruct<abi::fuse_attr_out>::new_attr(ttl, Attr(attr));
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_open) {
    const auto r = ResponseStruct<abi::fuse_open_out>::new_open(
        FileHandle(0x1122), FopenFlags::from_bits_retain(0x33), 0);
    const Bytes expected = {
        0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad,
        0xde, 0x00, 0x00, 0x00, 0x00, 0x22, 0x11, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_write) {
    const auto r = ResponseStruct<abi::fuse_write_out>::new_write(0x1122);
    const Bytes expected = {
        0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde,
        0x00, 0x00, 0x00, 0x00, 0x22, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_statfs) {
    const auto r = ResponseStruct<abi::fuse_statfs_out>::new_statfs(0x11, 0x22, 0x33, 0x44, 0x55,
                                                                    0x66, 0x77, 0x88);
    const Bytes expected = {
        0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde, 0x00, 0x00,
        0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x44, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x66, 0x00, 0x00, 0x00, 0x77, 0x00, 0x00, 0x00, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_create) {
    if (!kHoldsNanoseconds) {
        GTEST_SKIP() << "fuser's vector has nanosecond digits (0x5678 ns timestamp, 0x4321 ns "
                        "TTL); this clock's tick is "
                     << kTickNanos << " ns and cannot hold them";
    }
    Bytes expected = {
        0x98, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde, 0x00, 0x00,
        0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x65, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x65, 0x87,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21, 0x43, 0x00, 0x00, 0x21, 0x43, 0x00, 0x00,
        0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x12, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x12,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x56, 0x00, 0x00, 0x78, 0x56, 0x00, 0x00,
        0x78, 0x56, 0x00, 0x00, 0xa4, 0x81, 0x00, 0x00, 0x55, 0x00, 0x00, 0x00, 0x66, 0x00,
        0x00, 0x00, 0x77, 0x00, 0x00, 0x00, 0x88, 0x00, 0x00, 0x00, 0xbb, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xcc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    const size_t insert_at = expected.size() - 16;
    expected.insert(expected.begin() + std::ptrdiff_t(insert_at),
                    {0xdd, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    expected[0] = uint8_t(expected.size());

    const FileAttr attr = test_attr(0xdd);
    const Duration ttl = std::chrono::seconds(0x8765) + std::chrono::nanoseconds(0x4321);
    const auto r = ResponseStruct<abi::fuse_create_out>::new_create(
        ttl, Attr(attr), Generation(0xaa), FileHandle(0xbb), FopenFlags::from_bits_retain(0xcc), 0);
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_lock) {
    Lock lock;
    lock.range = {0x11, 0x22};
    lock.typ = 0x33;
    lock.pid = 0x44;
    const auto r = ResponseStruct<abi::fuse_lk_out>::new_lock(lock);
    const Bytes expected = {
        0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde, 0x00, 0x00,
        0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_bmap) {
    const auto r = ResponseStruct<abi::fuse_bmap_out>::new_bmap(0x1234);
    const Bytes expected = {
        0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde,
        0x00, 0x00, 0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_xattr_size) {
    const auto r = ResponseStruct<abi::fuse_getxattr_out>::new_xattr_size(0x12345678);
    const Bytes expected = {
        0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde,
        0x00, 0x00, 0x00, 0x00, 0x78, 0x56, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

// Not a fuser test: the payload path that leaves ResponseBuf's 32-byte inline
// buffer (SmallVec<[u8; 32]>) and the std::string&& overload of new_data, which
// fuser's from_vec uses so that a big read reply is not copied twice.
TEST(FuseLlReply, reply_data_large) {
    std::string data(64 * 1024, '\0');
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = char(i * 31 + 7);
    }
    const std::string expected_payload = data;
    const ResponseData r = ResponseData::new_data(std::move(data));
    const Bytes actual = wire(r);
    Bytes expected;
    expected.reserve(16 + expected_payload.size());
    // len = 16 + 65536 = 0x10010
    const Bytes header = {0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
                          0xef, 0xbe, 0xad, 0xde, 0x00, 0x00, 0x00, 0x00};
    expected.insert(expected.end(), header.begin(), header.end());
    expected.insert(expected.end(), expected_payload.begin(), expected_payload.end());
    EXPECT_EQ(actual, expected);
}

TEST(FuseLlReply, reply_xattr_data) {
    const std::string_view data("\x11\x22\x33\x44", 4);
    const ResponseData r = ResponseData::new_data(data);
    const Bytes expected = {
        0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe,
        0xad, 0xde, 0x00, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_directory) {
    DirEntList buf(4096);
    EXPECT_FALSE(
        buf.push(DirEntry(INodeNo(0xaabb), DirEntOffset(1), FileType::Directory, "hello")));
    EXPECT_FALSE(
        buf.push(DirEntry(INodeNo(0xccdd), DirEntOffset(2), FileType::RegularFile, "world.rs")));
    const ResponseData r(std::move(buf));
    const Bytes expected = {
        0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xbe, 0xad, 0xde, 0x00, 0x00,
        0x00, 0x00, 0xbb, 0xaa, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x68, 0x65,
        0x6c, 0x6c, 0x6f, 0x00, 0x00, 0x00, 0xdd, 0xcc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00,
        0x00, 0x00, 0x77, 0x6f, 0x72, 0x6c, 0x64, 0x2e, 0x72, 0x73,
    };
    EXPECT_EQ(wire(r), expected);
}

// Not a fuser test: a time before the Unix epoch, which fuser's
// time_from_system_time returns as negative seconds plus a positive nsec
// (time.rs: `(-(secs as i64) - 1, 1_000_000_000 - nanos)`). The wire field is
// i64, so this pins the sign handling of the attr encoding.
TEST(FuseLlReply, reply_attr_negative_time) {
    FileAttr attr{};
    attr.kind = FileType::RegularFile;
    attr.perm = 0644;
    const SystemTime before_epoch =
        std::chrono::system_clock::time_point(-std::chrono::milliseconds(200));
    attr.atime = before_epoch;
    const auto r = ResponseStruct<abi::fuse_attr_out>::new_attr(Duration::zero(), Attr(attr));
    const Bytes actual = wire(r);
    EXPECT_EQ(actual.size(), 16u + 104u);
    if (actual.size() >= 72) {
        // The out header is 16 bytes, fuse_attr_out's own prefix (attr_valid:u64,
        // attr_valid_nsec:u32, dummy:u32) is 16 more, so fuse_attr starts at 32;
        // inside fuse_attr atime is the 4th u64 (ino, size, blocks, atime) at 56,
        // and atimensec follows the six u64 fields at 80.
        const size_t atime_at = 16 + 16 + 3 * 8;
        const Bytes atime(actual.begin() + std::ptrdiff_t(atime_at),
                          actual.begin() + std::ptrdiff_t(atime_at + 8));
        const Bytes expected_atime = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        EXPECT_EQ(atime, expected_atime);
        const size_t atimensec_at = 16 + 16 + 6 * 8;
        const Bytes atimensec(actual.begin() + std::ptrdiff_t(atimensec_at),
                              actual.begin() + std::ptrdiff_t(atimensec_at + 4));
        // 800_000_000 = 0x2faf0800
        const Bytes expected_nsec = {0x00, 0x08, 0xaf, 0x2f};
        EXPECT_EQ(atimensec, expected_nsec);
    }
}

// Not a fuser test: EntListBuf::push returns true when the entry does not fit
// and leaves the buffer untouched (fuser: `if self.buf.len() + entsize >
// self.max_size { return true; }`), which is what the overlay's readdir loop
// relies on: it sends the filled buffer and resumes from the next entry.
TEST(FuseLlReply, directory_buffer_full) {
    DirEntList buf(48);
    EXPECT_FALSE(
        buf.push(DirEntry(INodeNo(0xaabb), DirEntOffset(1), FileType::Directory, "hello")));
    EXPECT_EQ(buf.buf().buf().len(), 32u); // 24-byte fuse_dirent + 5 name + 3 pad
    // 24 + 8 = 32 does not fit into the 16 bytes that are left
    EXPECT_TRUE(
        buf.push(DirEntry(INodeNo(0xccdd), DirEntOffset(2), FileType::RegularFile, "world.rs")));
    EXPECT_EQ(buf.buf().buf().len(), 32u);
    // and the entries already there are intact
    const Bytes wire_bytes = wire(ResponseData(std::move(buf)));
    EXPECT_EQ(wire_bytes.size(), 16u + 32u);
}

// Not a fuser test: a moved-from ResponseBuf is EMPTY, not the old length over
// a moved-out buffer. Rust cannot observe a moved value; C++ can, and the reply
// layer hands ResponseData through move ctors, so the source must not be able to
// send garbage if it is ever touched again.
TEST(FuseLlReply, response_buf_moved_from_is_empty) {
    std::string big(64 * 1024, 'x');
    ResponseBuf source(std::move(big));
    EXPECT_EQ(source.len(), 64u * 1024u);
    ResponseBuf target(std::move(source));
    EXPECT_EQ(target.len(), 64u * 1024u);
    EXPECT_EQ(source.len(), 0u);
    EXPECT_TRUE(source.is_empty());
    EXPECT_TRUE(source.bytes().empty());

    ResponseBuf small(std::string_view("abc"));
    ResponseBuf target2(std::move(small));
    EXPECT_EQ(target2.len(), 3u);
    EXPECT_EQ(small.len(), 0u);
}

// The four replies fuser's own test module does not cover.

TEST(FuseLlReply, reply_lseek) {
    const auto r = ResponseStruct<abi::fuse_lseek_out>::new_lseek(0x1234);
    const Bytes expected = {
        // len = 16 + sizeof(fuse_lseek_out) = 24
        0x18,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // unique
        0xef,
        0xbe,
        0xad,
        0xde,
        0x00,
        0x00,
        0x00,
        0x00,
        // fuse_lseek_out.offset: i64
        0x34,
        0x12,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_poll) {
    // fuser: ResponseStruct::new_poll(PollEvents) -> fuse_poll_out { revents, padding }
    const auto r =
        ResponseStruct<abi::fuse_poll_out>::new_poll(PollEvents::from_bits_retain(0x1 | 0x4));
    const Bytes expected = {
        0x18,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0xef,
        0xbe,
        0xad,
        0xde,
        0x00,
        0x00,
        0x00,
        0x00,
        // fuse_poll_out.revents: u32 (POLLIN | POLLOUT), padding: u32
        0x05,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_ioctl) {
    const char data[] = "\xde\xad";
    const struct iovec iov{const_cast<char *>(data), 2};
    const ResponseIoctl r = ResponseIoctl::new_ioctl(0, std::span(&iov, 1));
    const Bytes expected = {
        // len = 16 + sizeof(fuse_ioctl_out) 16 + 2 payload bytes = 34
        0x22,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0xef,
        0xbe,
        0xad,
        0xde,
        0x00,
        0x00,
        0x00,
        0x00,
        // fuse_ioctl_out { result: i32 0, flags: u32 0, in_iovs: u32 1, out_iovs: u32 1 }
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0xde,
        0xad,
    };
    EXPECT_EQ(wire(r), expected);
}

TEST(FuseLlReply, reply_directory_plus) {
    // One entry: ino 0x11, generation 0, offset 1, name "hi", zero ttls, mode
    // S_IFREG|0644. fuse_direntplus = fuse_entry_out (128) + fuse_dirent (24) =
    // 152 bytes, + 2 name bytes -> rounded up to 160; the message is 16 + 160.
    FileAttr attr{};
    attr.ino = INodeNo(0x11);
    attr.kind = FileType::RegularFile;
    attr.perm = 0644;
    DirEntPlusList list(4096);
    EXPECT_FALSE(list.push(DirEntryPlus(INodeNo(0x11), Generation(0), DirEntOffset(1), "hi",
                                        Duration::zero(), Attr(attr), Duration::zero())));
    const ResponseData r(std::move(list));

    const Bytes expected = {
        // out header: len 0xb0, error 0, unique
        0xb0,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0xef,
        0xbe,
        0xad,
        0xde,
        0x00,
        0x00,
        0x00,
        0x00,
        // fuse_entry_out: nodeid, generation, entry_valid, attr_valid
        0x11,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // entry_valid_nsec, attr_valid_nsec
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // fuse_attr: ino, size, blocks, atime, mtime, ctime
        0x11,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // atimensec, mtimensec, ctimensec
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // mode (S_IFREG | 0644), nlink, uid, gid, rdev, blksize, padding: seven u32
        0xa4,
        0x81,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // fuse_dirent: ino, off, namelen 2, typ (mode >> 12 = 8)
        0x11,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x02,
        0x00,
        0x00,
        0x00,
        0x08,
        0x00,
        0x00,
        0x00,
        // name "hi" and the 6 zero pad bytes up to the 8-byte boundary
        0x68,
        0x69,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
    };
    EXPECT_EQ(wire(r), expected);
}

} // namespace
