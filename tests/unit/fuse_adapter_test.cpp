// SPDX-License-Identifier: GPL-2.0-or-later
//
// The adapter's conversions that need no mount (fuser shapes -> libfuse3
// values): flag bit values, Errno, Duration::from_secs_f64, KernelConfig's
// arithmetic, mount option strings, Filesystem's defaults and the reply
// objects' answers on a null request.

#include "fuse/fuse.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include <fcntl.h>
#include <unistd.h>
#include <cstring>

#define FUSE_USE_VERSION 318
#include <fuse3/fuse_lowlevel.h>

using namespace ovl::fuse;

// fuse.cpp's internal conversions, through the test hooks below. The functions
// live outside the ovl::fuse namespace so that they are not part of the API.
namespace ovl::fuse {
KernelConfig kernel_config_for_test(struct fuse_conn_info *conn);
void apply_kernel_config_for_test(struct fuse_conn_info *conn, const KernelConfig &cfg);
} // namespace ovl::fuse

// fuser ll/flags/*.rs: the bit values, unchanged by the adapter.
TEST(FuseAdapter, flag_values_match_fuser) {
    EXPECT_EQ(FopenFlags::FOPEN_KEEP_CACHE.bits(), 1u << 1);
    EXPECT_EQ(FopenFlags::FOPEN_PASSTHROUGH.bits(), 1u << 7);
    EXPECT_EQ(WriteFlags::FUSE_WRITE_CACHE.bits(), 1u << 0);
    EXPECT_EQ(IoctlFlags::FUSE_IOCTL_COMPAT_.bits(), 1u);
    EXPECT_EQ(IoctlFlags::FUSE_IOCTL_UNRESTRICTED_.bits(), 2u);
    EXPECT_EQ(RenameFlags::RENAME_EXCHANGE_.bits(), 2u);
    EXPECT_EQ(AccessFlags::R_OK_.bits(), 4u);
    // fuse.h: FUSE_DONT_MASK = 1 << 6, FUSE_PASSTHROUGH = 1 << 37
    EXPECT_EQ(InitFlags::FUSE_DONT_MASK_.bits(), 1ull << 6);
    EXPECT_EQ(InitFlags::FUSE_PASSTHROUGH_.bits(), 1ull << 37);
    EXPECT_TRUE(InitFlags{}.is_empty());
    EXPECT_FALSE((InitFlags::FUSE_DONT_MASK_ | InitFlags::FUSE_PASSTHROUGH_).is_empty());
}

// fuse.hpp: the flags set operations behave like bitflags.
TEST(FuseAdapter, flags_set_operations) {
    FopenFlags flags{};
    flags |= FopenFlags::FOPEN_KEEP_CACHE;
    EXPECT_TRUE(flags.contains(FopenFlags::FOPEN_KEEP_CACHE));
    EXPECT_FALSE(flags.contains(FopenFlags::FOPEN_DIRECT_IO));
    const FopenFlags both = flags | FopenFlags::FOPEN_DIRECT_IO;
    EXPECT_TRUE(both.contains(FopenFlags::FOPEN_KEEP_CACHE));
    EXPECT_TRUE(both.contains(FopenFlags::FOPEN_DIRECT_IO));
    EXPECT_TRUE((both & FopenFlags::FOPEN_KEEP_CACHE) == FopenFlags::FOPEN_KEEP_CACHE);
    EXPECT_EQ(fmt_flags(both), "3");
}

// fuser ll/mod.rs Errno::from_i32: EIO for anything not positive.
TEST(FuseAdapter, errno_from_i32_defaults_to_eio) {
    EXPECT_EQ(Errno::from_i32(2).code(), 2);
    EXPECT_EQ(Errno::from_i32(0).code(), 5);
    EXPECT_EQ(Errno::from_i32(-13).code(), 5);
    EXPECT_EQ(Errno::ENOENT_.code(), ENOENT);
    EXPECT_EQ(Errno::ENOSYS_.code(), ENOSYS);
    EXPECT_EQ(Errno::NO_XATTR_.code(), ENODATA);
    // fuse_reply_err takes the positive number (measured: the negative made
    // every error reply "bad error value").
    EXPECT_GT(Errno::ENOENT_.code(), 0);
}

// fuser: Duration::from_secs_f64, half-up to the nearest nanosecond.
TEST(FuseAdapter, secs_f64_matches_rust) {
    EXPECT_EQ(secs_f64(0.0), ZERO_DURATION);
    EXPECT_EQ(secs_f64(-1.0), ZERO_DURATION);
    EXPECT_EQ(secs_f64(1.0), Duration(1000000000LL));
    EXPECT_EQ(secs_f64(1e-9), Duration(1));
    EXPECT_EQ(secs_f64(0.0000000005), Duration(1)); // half up
    EXPECT_EQ(secs_f64(12.5), Duration(12500000000LL));
    EXPECT_EQ(secs_f64(1e300), ZERO_DURATION); // out of range, not UB
}

// fuser lib.rs 208-392: KernelConfig's defaults and refusals.
TEST(FuseAdapter, kernel_config_negotiation) {
    KernelConfig cfg(InitFlags::FUSE_DONT_MASK_ | InitFlags::FUSE_MAX_PAGES_,
                     /*max_readahead=*/131072, Version{7, 38});
    // fuser's default requested flags, for the capabilities the kernel has.
    EXPECT_TRUE(cfg.requested().contains(InitFlags::FUSE_ASYNC_READ_));
    EXPECT_TRUE(cfg.requested().contains(InitFlags::FUSE_MAX_PAGES_));
    EXPECT_TRUE(cfg.capabilities().contains(InitFlags::FUSE_DONT_MASK_));

    const auto refused =
        cfg.add_capabilities(InitFlags::FUSE_DONT_MASK_ | InitFlags::FUSE_POSIX_ACL_);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().bits(), InitFlags::FUSE_POSIX_ACL_.bits());
    EXPECT_TRUE(cfg.add_capabilities(InitFlags::FUSE_DONT_MASK_).has_value());
    EXPECT_TRUE(cfg.requested().contains(InitFlags::FUSE_DONT_MASK_));

    EXPECT_EQ(cfg.kernel_abi().major, 7u);
    EXPECT_EQ(cfg.congestion_threshold(), 12u); // 3/4 of 16
    EXPECT_EQ(cfg.set_max_stack_depth(2).value(), 0u);
    EXPECT_EQ(cfg.set_max_stack_depth(3).error(), 2u);
    EXPECT_EQ(cfg.set_max_write(0).error(), 1u);
    EXPECT_EQ(cfg.set_max_write(32u * 1024u * 1024u).error(), 16u * 1024u * 1024u);
    EXPECT_EQ(cfg.set_max_write(65536).value(), 16u * 1024u * 1024u);
    EXPECT_EQ(cfg.set_max_readahead(131072u * 2u).error(), 131072u);
    EXPECT_EQ(cfg.set_time_granularity(Duration(1)).value(), Duration(1));
    EXPECT_EQ(cfg.set_time_granularity(Duration(3)).error(), Duration(1));
}

// fuser mnt/mount_options.rs: option_to_string, as fuse_session_new takes it.
TEST(FuseAdapter, mount_option_strings) {
    EXPECT_EQ(MountOption::FSName("fuse-overlayfs").to_string(), "fsname=fuse-overlayfs");
    EXPECT_EQ(MountOption::CUSTOM("max_write=1048576").to_string(), "max_write=1048576");
    EXPECT_EQ(MountOption::AutoUnmount.to_string(), "auto_unmount");
    EXPECT_EQ(MountOption::DefaultPermissions.to_string(), "default_permissions");
    EXPECT_EQ(MountOption::NoDev.to_string(), "nodev");
    EXPECT_EQ(MountOption::NoSuid.to_string(), "nosuid");
    EXPECT_EQ(MountOption::NoExec.to_string(), "noexec");
    EXPECT_EQ(MountOption::NoAtime.to_string(), "noatime");
    // The unit test of main.rs compares with contains(&MountOption::...).
    Config cfg;
    cfg.mount_options.push_back(MountOption::AutoUnmount);
    bool found = false;
    for (const MountOption &o : cfg.mount_options) {
        found = found || o == MountOption::AutoUnmount;
    }
    EXPECT_TRUE(found);
    EXPECT_FALSE(MountOption::CUSTOM("auto_unmount") == MountOption::AutoUnmount);
    // fuser check_option_conflicts: ro with rw, suid with nosuid.
    Config conflict;
    conflict.mount_options = {MountOption::RO, MountOption::RW};
    EXPECT_FALSE(check_option_conflicts(conflict).has_value());
    Config clean;
    clean.mount_options = {MountOption::RO, MountOption::NoExec};
    EXPECT_TRUE(check_option_conflicts(clean).has_value());
}

// fuser lib.rs: the trait defaults. A reply object with no request answers
// nothing and does not crash (the adapter's null core), so the defaults can be
// called directly.
TEST(FuseAdapter, filesystem_defaults_reply_without_a_request) {
    struct Bare : Filesystem {};
    Bare fs;
    KernelConfig cfg(InitFlags{}, 0, Version{7, 38});
    EXPECT_TRUE(fs.init(Request(), cfg).has_value());
    Request req;
    fs.forget(req, INodeNo(1), 1);
    fs.destroy();
    fs.open(req, INodeNo(1), OpenFlags(O_RDONLY), ReplyOpen(nullptr, nullptr));
    fs.release(req, INodeNo(1), FileHandle(1), OpenFlags(O_RDONLY), std::nullopt, false,
               ReplyEmpty(nullptr, nullptr));
    fs.statfs(req, INodeNo(1), ReplyStatfs(nullptr, nullptr));
    fs.lookup(req, INodeNo(1), "x", ReplyEntry(nullptr, nullptr));
    fs.getattr(req, INodeNo(1), std::nullopt, ReplyAttr(nullptr, nullptr));
    fs.read(req, INodeNo(1), FileHandle(1), 0, 1, OpenFlags(O_RDONLY), std::nullopt,
            ReplyData(nullptr, nullptr));
    fs.write(req, INodeNo(1), FileHandle(1), 0, "x", 1, WriteFlags{}, OpenFlags(O_WRONLY),
             std::nullopt, ReplyWrite(nullptr, nullptr));
    fs.flush(req, INodeNo(1), FileHandle(1), LockOwner(1), ReplyEmpty(nullptr, nullptr));
    fs.ioctl(req, INodeNo(1), FileHandle(1), IoctlFlags{}, 0x80086601u /* FS_IOC_GETFLAGS */,
             nullptr, 0, 4, ReplyIoctl(nullptr, nullptr));
    fs.lseek(req, INodeNo(1), FileHandle(1), 0, SEEK_SET, ReplyLseek(nullptr, nullptr));
    fs.copy_file_range(req, INodeNo(1), FileHandle(1), 0, INodeNo(2), FileHandle(2), 0, 1,
                       CopyFileRangeFlags{}, ReplyWrite(nullptr, nullptr));
    fs.create(req, INodeNo(1), "x", 0644, 022, O_CREAT, ReplyCreate(nullptr, nullptr));
    fs.symlink(req, INodeNo(1), "l", "t", ReplyEntry(nullptr, nullptr));
    fs.link(req, INodeNo(1), INodeNo(1), "l", ReplyEntry(nullptr, nullptr));
    fs.rename(req, INodeNo(1), "a", INodeNo(1), "b", RenameFlags{}, ReplyEmpty(nullptr, nullptr));
    fs.access(req, INodeNo(1), AccessFlags{}, ReplyEmpty(nullptr, nullptr));
    fs.setxattr(req, INodeNo(1), "user.x", "v", 1, 0, 0, ReplyEmpty(nullptr, nullptr));
    fs.getxattr(req, INodeNo(1), "user.x", 0, ReplyXattr(nullptr, nullptr));
    fs.listxattr(req, INodeNo(1), 0, ReplyXattr(nullptr, nullptr));
    fs.removexattr(req, INodeNo(1), "user.x", ReplyEmpty(nullptr, nullptr));
    fs.mknod(req, INodeNo(1), "n", S_IFREG | 0644, 0, 0, ReplyEntry(nullptr, nullptr));
    fs.mkdir(req, INodeNo(1), "d", 0755, 0, ReplyEntry(nullptr, nullptr));
    fs.opendir(req, INodeNo(1), OpenFlags(O_RDONLY), ReplyOpen(nullptr, nullptr));
    fs.readdir(req, INodeNo(1), FileHandle(1), 0, ReplyDirectory(nullptr, nullptr));
    fs.readdirplus(req, INodeNo(1), FileHandle(1), 0, ReplyDirectoryPlus(nullptr, nullptr));
    fs.releasedir(req, INodeNo(1), FileHandle(1), OpenFlags(O_RDONLY),
                  ReplyEmpty(nullptr, nullptr));
    fs.fsync(req, INodeNo(1), FileHandle(1), false, ReplyEmpty(nullptr, nullptr));
    fs.fsyncdir(req, INodeNo(1), FileHandle(1), false, ReplyEmpty(nullptr, nullptr));
    fs.fallocate(req, INodeNo(1), FileHandle(1), 0, 1, 0, ReplyEmpty(nullptr, nullptr));
    fs.unlink(req, INodeNo(1), "u", ReplyEmpty(nullptr, nullptr));
    fs.rmdir(req, INodeNo(1), "r", ReplyEmpty(nullptr, nullptr));
    SUCCEED();
}

// The reply objects are move-only and report their empty state through the
// Has wrapper a moving helper needs.
TEST(FuseAdapter, reply_objects_move_through_has) {
    Has<ReplyEmpty> maybe;
    EXPECT_TRUE(maybe.is_none());
    maybe = Has<ReplyEmpty>(ReplyEmpty(nullptr, nullptr));
    EXPECT_TRUE(maybe.is_some());
    Has<ReplyEmpty> taken = maybe.take();
    EXPECT_TRUE(maybe.is_none());
    EXPECT_TRUE(taken.is_some());
}

// libfuse3 names a capability in a different bit than the kernel: the adapter
// translates both ways for the capabilities libfuse3 knows (measured through a
// probe mount: FUSE_CAP_PASSTHROUGH is 1 << 29 in capable_ext, the kernel's
// FUSE_PASSTHROUGH is 1 << 37).
TEST(FuseAdapter, kernel_and_libfuse_capability_bits_differ) {
    struct fuse_conn_info conn;
    std::memset(&conn, 0, sizeof(conn));
    conn.proto_major = 7;
    conn.proto_minor = 38;
    // NO_EXPORT bit 30 is left out: libfuse3 3.18 does not offer it to the
    // filesystem (measured, capable_ext = 7fbfffdb on 7.2), so the adapter
    // cannot map it; the other capability of the extended block is PASSTHROUGH.
    conn.capable_ext =
        FUSE_CAP_PASSTHROUGH | FUSE_CAP_POSIX_ACL | FUSE_CAP_HANDLE_KILLPRIV | FUSE_CAP_DONT_MASK;
    conn.max_readahead = 131072;
    KernelConfig cfg = ovl::fuse::kernel_config_for_test(&conn);
    const InitFlags caps = cfg.capabilities();
    EXPECT_TRUE(caps.contains(InitFlags::FUSE_PASSTHROUGH_));
    EXPECT_TRUE(caps.contains(InitFlags::FUSE_POSIX_ACL_));
    EXPECT_TRUE(caps.contains(InitFlags::FUSE_HANDLE_KILLPRIV_));
    EXPECT_TRUE(caps.contains(InitFlags::FUSE_DONT_MASK_));
    // FUSE_BIG_WRITES is fuser's default request but has no libfuse3 name.
    EXPECT_TRUE(cfg.requested().contains(InitFlags::FUSE_BIG_WRITES_));
    EXPECT_TRUE(cfg.add_capabilities(InitFlags::FUSE_PASSTHROUGH_).has_value());
    struct fuse_conn_info out;
    std::memset(&out, 0, sizeof(out));
    ovl::fuse::apply_kernel_config_for_test(&out, cfg);
    EXPECT_EQ(out.want_ext & FUSE_CAP_PASSTHROUGH, FUSE_CAP_PASSTHROUGH);
    // The kernel's bit numbers must not leak into libfuse3's words.
    EXPECT_EQ(out.want_ext & (1ULL << 37), 0ULL);
    EXPECT_EQ(out.want_ext & (1ULL << 5), 0ULL);
}

// INodeNo::ROOT is fuser's u64::from(INodeNo::ROOT) constant, 1.
TEST(FuseAdapter, root_inode) { EXPECT_EQ(INodeNo::ROOT, 1u); }
