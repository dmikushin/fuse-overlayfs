// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit tests of src/overlay/core.cpp: the Rust #[test]s of overlay.rs that
// cover this file's ranges, ported with their names and assertions.
//
//   overlay.rs 5413-5639  acl_create_masq, first_free_wd_number, the stat
//                         override parser and private_lower_ino/private_upper_ino
//   overlay.rs 6866-6905  busy_is_an_ofd_lock_queried_with_getlk (PLAN row 9)

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "overlay.hpp"

namespace ovl {
namespace {

// Rust helper of the overlay.rs tests: an ACL in xattr form (u32 version 2,
// then entries u16 tag, u16 perm, u32 id, little endian).
std::string acl_entries(const std::vector<std::tuple<uint16_t, uint16_t, uint32_t>>& entries) {
    std::string v;
    const uint32_t version = 2;
    for (int i = 0; i < 4; ++i) {
        v.push_back(static_cast<char>((version >> (8 * i)) & 0xff));
    }
    for (const auto& [tag, perm, id] : entries) {
        v.push_back(static_cast<char>(tag & 0xff));
        v.push_back(static_cast<char>((tag >> 8) & 0xff));
        v.push_back(static_cast<char>(perm & 0xff));
        v.push_back(static_cast<char>((perm >> 8) & 0xff));
        for (int i = 0; i < 4; ++i) {
            v.push_back(static_cast<char>((id >> (8 * i)) & 0xff));
        }
    }
    return v;
}

/// A scratch directory as the Rust tests make with std::env::temp_dir():
/// under TMPDIR with a per-process name, removed by the caller.
std::filesystem::path scratch(const std::string& name) {
    const std::string d = (std::filesystem::temp_directory_path() / ("fo-" + name + "-" +
                                                                     std::to_string(getpid())))
                              .string();
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
    std::filesystem::create_directories(d, ec);
    return d;
}

/// acl_create_masq follows the kernel's posix_acl_create_masq; the
/// expected values are what tmpfs gives for the same default ACL
/// (tests/test-cap-recreate-5-default-acl.sh compares the two live).
TEST(OverlayCore, acl_create_masq_like_kernel) {
    constexpr uint32_t ID = UINT32_MAX; // ACL_UNDEFINED_ID
    // u::rwx,u:0:rwx,g::r-x,m::rwx,o::--- ; file 0666 -> 0660, mask rw-
    const std::string d =
        acl_entries({{1, 7, ID}, {2, 7, 0}, {4, 5, ID}, {0x10, 7, ID}, {0x20, 0, ID}});
    auto r = acl_create_masq(d, 0666);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(std::pair(std::get<1>(*r), std::get<2>(*r)), std::pair(0660u, true));
    EXPECT_EQ(std::get<0>(*r),
              acl_entries({{1, 6, ID}, {2, 7, 0}, {4, 5, ID}, {0x10, 6, ID}, {0x20, 0, ID}}));
    // directory 0777 -> 0770, mask rwx
    auto r777 = acl_create_masq(d, 0777);
    ASSERT_TRUE(r777.has_value());
    EXPECT_EQ(std::get<1>(*r777), 0770u);
    // minimal ACL u::rwx,g::rwx,o::r-x: file 0666 -> 0664, no ACL stored
    const std::string m = acl_entries({{1, 7, ID}, {4, 7, ID}, {0x20, 5, ID}});
    auto rm = acl_create_masq(m, 0666);
    ASSERT_TRUE(rm.has_value());
    EXPECT_EQ(std::pair(std::get<1>(*rm), std::get<2>(*rm)), std::pair(0664u, false));
    // malformed: wrong version, truncated entry, unknown tag
    std::string bad = m;
    bad[0] = 1;
    EXPECT_FALSE(acl_create_masq(bad, 0666).has_value());
    EXPECT_FALSE(acl_create_masq(m.substr(0, m.size() - 1), 0666).has_value());
    EXPECT_FALSE(acl_create_masq(acl_entries({{0x40, 7, ID}}), 0666).has_value());
}

/// first_free_wd_number: one past the highest all-digit name, other names
/// ignored; the scan of 10 000 entries is timed (printed, see the
/// folder-fixes report: the mount-time cost of the scan).
TEST(OverlayCore, test_first_free_wd_number) {
    const std::filesystem::path dir = scratch("wd-scan");
    std::error_code ec;
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    ASSERT_GE(fd, 0);
    EXPECT_EQ(first_free_wd_number(fd), 1u);
    ::close(fd);
    for (uint32_t n = 1; n <= 10000; ++n) {
        const std::string name = dir / std::to_string(n);
        if (n % 2 == 0) {
            std::filesystem::create_directory(name, ec);
        } else {
            std::FILE* f = std::fopen(name.c_str(), "w");
            std::fclose(f);
        }
    }
    std::FILE* fx = std::fopen((dir / "99999x").c_str(), "w");
    std::fclose(fx);
    std::FILE* fi = std::fopen((dir / "index").c_str(), "w");
    std::fclose(fi);
    fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    ASSERT_GE(fd, 0);
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t next = first_free_wd_number(fd);
    const auto took = std::chrono::steady_clock::now() - t0;
    ::close(fd);
    std::fprintf(stderr, "first_free_wd_number: 10002 entries scanned in %lld us\n",
                 static_cast<long long>(
                     std::chrono::duration_cast<std::chrono::microseconds>(took).count()));
    std::filesystem::remove_all(dir, ec);
    EXPECT_EQ(next, 10001u);
    EXPECT_EQ(first_free_wd_number(-1), 1u);
}

TEST(OverlayCore, test_parse_override_3_fields) {
    sys::Stat st = sys::zeroed_stat();
    st.st_mode = S_IFREG | 0644;
    ASSERT_TRUE(parse_and_apply_override("1000:1000:755", st).has_value());
    EXPECT_EQ(st.st_uid, 1000u);
    EXPECT_EQ(st.st_gid, 1000u);
    EXPECT_EQ(st.st_mode, static_cast<mode_t>(S_IFREG | 0755));
}

TEST(OverlayCore, test_parse_override_with_dir_type) {
    sys::Stat st = sys::zeroed_stat();
    st.st_mode = S_IFREG | 0644;
    ASSERT_TRUE(parse_and_apply_override("0:0:755:dir", st).has_value());
    EXPECT_EQ(st.st_uid, 0u);
    EXPECT_EQ(st.st_gid, 0u);
    EXPECT_EQ(st.st_mode, static_cast<mode_t>(S_IFDIR | 0755));
}

TEST(OverlayCore, test_parse_override_with_file_type) {
    sys::Stat st = sys::zeroed_stat();
    st.st_mode = S_IFDIR | 0755;
    ASSERT_TRUE(parse_and_apply_override("500:500:644:file", st).has_value());
    EXPECT_EQ(st.st_uid, 500u);
    EXPECT_EQ(st.st_gid, 500u);
    EXPECT_EQ(st.st_mode, static_cast<mode_t>(S_IFREG | 0644));
}

TEST(OverlayCore, test_parse_override_block_device) {
    sys::Stat st = sys::zeroed_stat();
    st.st_mode = S_IFREG | 0644;
    ASSERT_TRUE(parse_and_apply_override("0:0:660:block8:0", st).has_value());
    EXPECT_EQ(st.st_uid, 0u);
    EXPECT_EQ(st.st_gid, 0u);
    EXPECT_EQ(st.st_mode, static_cast<mode_t>(S_IFBLK | 0660));
    EXPECT_EQ(major(st.st_rdev), 8u);
    EXPECT_EQ(minor(st.st_rdev), 0u);
}

TEST(OverlayCore, test_parse_override_char_device) {
    sys::Stat st = sys::zeroed_stat();
    st.st_mode = S_IFREG | 0644;
    ASSERT_TRUE(parse_and_apply_override("0:6:666:char1:3", st).has_value());
    EXPECT_EQ(st.st_uid, 0u);
    EXPECT_EQ(st.st_gid, 6u);
    EXPECT_EQ(st.st_mode, static_cast<mode_t>(S_IFCHR | 0666));
    EXPECT_EQ(major(st.st_rdev), 1u);
    EXPECT_EQ(minor(st.st_rdev), 3u);
}

TEST(OverlayCore, test_parse_override_symlink) {
    sys::Stat st = sys::zeroed_stat();
    st.st_mode = S_IFREG | 0644;
    ASSERT_TRUE(parse_and_apply_override("0:0:777:symlink", st).has_value());
    EXPECT_EQ(st.st_mode, static_cast<mode_t>(S_IFLNK | 0777));
}

TEST(OverlayCore, test_parse_override_invalid_too_few_fields) {
    sys::Stat st = sys::zeroed_stat();
    EXPECT_FALSE(parse_and_apply_override("1000:1000", st).has_value());
}

TEST(OverlayCore, test_parse_override_invalid_type) {
    sys::Stat st = sys::zeroed_stat();
    EXPECT_FALSE(parse_and_apply_override("0:0:644:bogus", st).has_value());
}

TEST(OverlayCore, test_parse_override_invalid_uid) {
    sys::Stat st = sys::zeroed_stat();
    EXPECT_FALSE(parse_and_apply_override("abc:0:644", st).has_value());
}

TEST(OverlayCore, test_parse_device) {
    auto dev = parse_device("8:0");
    ASSERT_TRUE(dev.has_value());
    EXPECT_EQ(major(*dev), 8u);
    EXPECT_EQ(minor(*dev), 0u);

    dev = parse_device("1:3");
    ASSERT_TRUE(dev.has_value());
    EXPECT_EQ(major(*dev), 1u);
    EXPECT_EQ(minor(*dev), 3u);

    EXPECT_FALSE(parse_device("").has_value());
    EXPECT_FALSE(parse_device("abc").has_value());
}

/// ranges_are_disjoint: private_lower_ino keeps bit 62 set and bit 63 clear
/// (0x4000..), private_upper_ino stays below 2^62 and at least 2, so an upper
/// file's inode can never equal a lower file's path inode.
TEST(OverlayCore, ranges_are_disjoint) {
    for (std::string_view p : {std::string_view("a"), std::string_view("/a/b"),
                               std::string_view("examples/deep/x/e0.txt"), std::string_view("")}) {
        const uint64_t l = private_lower_ino(p);
        EXPECT_EQ(l >> 62, 1u) << "lower " << std::hex << l;
    }
    const std::tuple<uint64_t, uint64_t, bool> cases[] = {
        {0, 0, true},  {12, 3, true},         {UINT64_MAX, 7, true},
        {1ULL << 62, 1, true}, {UINT64_MAX, 7, false}, {12345, 0xfd00, false},
    };
    for (const auto& [ino, dev, same] : cases) {
        const uint64_t u = private_upper_ino(ino, dev, same);
        EXPECT_TRUE(u < (1ULL << 62) && u >= 2) << "upper " << std::hex << u << " from " << ino;
    }
}

// ---------------------------------------------------------------------------
// F-6: busy-ness is queried, not fought over (overlay.rs 6851-6905)
// ---------------------------------------------------------------------------

/// The query a client makes: F_OFD_GETLK never takes the lock.
int ofd_getlk_type(int fd) {
    struct flock fl{};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    EXPECT_EQ(::fcntl(fd, F_OFD_GETLK, &fl), 0);
    return fl.l_type;
}

/// F-6: busy-ness is queried, not fought over: another process's lock
/// on the file never makes hold() wait or fail, and a client's
/// F_OFD_GETLK sees the daemon's lock exactly while a handle is open.
/// C++: one process cannot make a second conflicting F_OFD_SETLK on the same
/// inode fail on itself (locks are per open file description, and the daemon
/// and the "client" are two descriptions of one process here), so the
/// "another process holds a conflicting lock" half is asserted on the
/// descriptor state (hold() neither waits nor fails) exactly as Rust does,
/// by the elapsed-time bound.
TEST(OverlayCore, busy_is_an_ofd_lock_queried_with_getlk) {
    const std::filesystem::path d = scratch("busy");
    const std::string path = d / "lk.busy";
    const int mine_raw = ::open(path.c_str(), O_CREAT | O_RDWR, 0644);
    ASSERT_GE(mine_raw, 0);
    const int client = ::open(path.c_str(), O_RDWR);
    ASSERT_GE(client, 0);
    BusyLock busy{sys::UniqueFd(mine_raw)};
    EXPECT_EQ(ofd_getlk_type(client), F_UNLCK);
    BusyHold h = busy.hold();
    h.keep();
    EXPECT_EQ(ofd_getlk_type(client), F_WRLCK) << "in use while a handle is open";
    busy.closed();
    EXPECT_EQ(ofd_getlk_type(client), F_UNLCK) << "free after the last close";
    // A client holding a conflicting lock: hold() neither waits nor fails.
    ASSERT_TRUE(sys::ofd_setlk(client, F_WRLCK).has_value());
    const auto t0 = std::chrono::steady_clock::now();
    BusyHold h2 = busy.hold();
    EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100));
    EXPECT_EQ(busy.open_count(), 1u); // h2 still held
    ::close(client);
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
}

} // namespace
} // namespace ovl
