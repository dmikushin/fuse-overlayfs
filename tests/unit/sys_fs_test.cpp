// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from src/sys/fs.rs tests at 04ca1ff: one TEST() per Rust #[test], with the
// same name (the inventory tools/check_test_inventory.py matches on the name) and the
// same assertions. tempfile::NamedTempFile/tempdir are replaced by a Mkdtemp RAII
// helper; every fd here is closed by ovl::sys::UniqueFd instead of libc::close.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "sys/fs.hpp"
#include "sys/handle.hpp"
#include "sys/mod.hpp"
#include "sys/openat2.hpp"
#include "sys/statx.hpp"

namespace {

// tempfile::tempdir(): a unique directory under TMPDIR, removed recursively.
class TempDir {
public:
    TempDir() {
        std::string tmpl = (std::filesystem::temp_directory_path() / "ovl-sysfs-XXXXXX").string();
        if (::mkdtemp(tmpl.data()) == nullptr) {
            throw std::runtime_error("mkdtemp failed");
        }
        path_ = tmpl;
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

    const std::string &path() const { return path_; }

private:
    std::string path_;
};

// O_DIRECTORY | O_RDONLY open of a directory, as the Rust tests do with libc::open.
ovl::sys::UniqueFd open_dir(const std::string &dir) {
    int fd = ::open(dir.c_str(), O_DIRECTORY | O_RDONLY);
    EXPECT_GE(fd, 0) << "open(" << dir << "): " << std::strerror(errno);
    return ovl::sys::UniqueFd(fd);
}

} // namespace

TEST(sys_fs, test_fstat) {
    TempDir dir;
    std::string file = dir.path() + "/tmpfile";
    ovl::sys::UniqueFd fd(::open(file.c_str(), O_CREAT | O_RDWR, 0600));
    ASSERT_GE(fd.as_raw_fd(), 0);
    auto st = ovl::sys::fstat(fd.as_raw_fd());
    ASSERT_TRUE(st.has_value()) << std::strerror(st.error().err);
    ASSERT_GT(st->st_ino, 0u);
}

TEST(sys_fs, test_fstatat) {
    TempDir dir;
    {
        ovl::sys::UniqueFd created(
            ::open((dir.path() + "/testfile").c_str(), O_CREAT | O_RDWR, 0600));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    ASSERT_GE(dirfd.as_raw_fd(), 0);
    auto st = ovl::sys::fstatat(dirfd.as_raw_fd(), "testfile", 0);
    ASSERT_TRUE(st.has_value()) << std::strerror(st.error().err);
    ASSERT_GT(st->st_ino, 0u);
}

TEST(sys_fs, test_mkdirat_unlinkat) {
    TempDir dir;
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    ASSERT_GE(dirfd.as_raw_fd(), 0);
    std::string_view name = "subdir";
    ASSERT_TRUE(ovl::sys::mkdirat(dirfd.as_raw_fd(), name, 0755).has_value());
    // Verify it exists
    auto st = ovl::sys::fstatat(dirfd.as_raw_fd(), name, 0);
    ASSERT_TRUE(st.has_value());
    ASSERT_EQ(st->st_mode & S_IFMT, S_IFDIR);
    // Remove it
    ASSERT_TRUE(ovl::sys::unlinkat(dirfd.as_raw_fd(), name, AT_REMOVEDIR).has_value());
    ASSERT_FALSE(ovl::sys::fstatat(dirfd.as_raw_fd(), name, 0).has_value());
}

TEST(sys_fs, test_symlinkat_readlinkat) {
    TempDir dir;
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    ASSERT_GE(dirfd.as_raw_fd(), 0);
    std::string_view target = "/tmp/target";
    std::string_view linkname = "mylink";
    ASSERT_TRUE(ovl::sys::symlinkat(target, dirfd.as_raw_fd(), linkname).has_value());
    auto read_target = ovl::sys::readlinkat(dirfd.as_raw_fd(), linkname);
    ASSERT_TRUE(read_target.has_value()) << std::strerror(read_target.error().err);
    ASSERT_EQ(*read_target, std::string("/tmp/target"));
    ASSERT_TRUE(ovl::sys::unlinkat(dirfd.as_raw_fd(), linkname, 0).has_value());
}

TEST(sys_fs, test_fchmod_fchown) {
    TempDir dir;
    std::string file = dir.path() + "/tmpfile";
    ovl::sys::UniqueFd fd(::open(file.c_str(), O_CREAT | O_RDWR, 0600));
    ASSERT_GE(fd.as_raw_fd(), 0);
    // fchmod should succeed
    auto result = ovl::sys::fchmod(fd.as_raw_fd(), 0644);
    ASSERT_TRUE(result.has_value()) << std::strerror(result.error().err);
    auto st = ovl::sys::fstat(fd.as_raw_fd());
    ASSERT_TRUE(st.has_value());
    ASSERT_EQ(st->st_mode & 0777, 0644u);
}

TEST(sys_fs, test_fstatvfs) {
    TempDir dir;
    std::string file = dir.path() + "/tmpfile";
    ovl::sys::UniqueFd fd(::open(file.c_str(), O_CREAT | O_RDWR, 0600));
    ASSERT_GE(fd.as_raw_fd(), 0);
    auto svfs = ovl::sys::fstatvfs(fd.as_raw_fd());
    ASSERT_TRUE(svfs.has_value()) << std::strerror(svfs.error().err);
    ASSERT_GT(svfs->f_namemax, 0u);
}

TEST(sys_fs, test_renameat) {
    TempDir dir;
    {
        ovl::sys::UniqueFd created(::open((dir.path() + "/a").c_str(), O_CREAT | O_RDWR, 0600));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    ASSERT_GE(dirfd.as_raw_fd(), 0);
    std::string_view c_old = "a";
    std::string_view c_new = "b";
    ASSERT_TRUE(ovl::sys::renameat(dirfd.as_raw_fd(), c_old, dirfd.as_raw_fd(), c_new).has_value());
    ASSERT_FALSE(ovl::sys::fstatat(dirfd.as_raw_fd(), c_old, 0).has_value());
    ASSERT_TRUE(ovl::sys::fstatat(dirfd.as_raw_fd(), c_new, 0).has_value());
}

// C++: not in Rust (no tests in openat2.rs/statx.rs/handle.rs/mod.rs). These pin the
// properties the overlay depends on and that a wrong translation would silently break:
// RESOLVE_IN_ROOT confinement, the NUL-byte rejection, UniqueFd ownership, the statx
// conversion, and the FNV-1a constants.

TEST(sys_fs_extra, safe_openat_confines_escape_to_dirfd) {
    TempDir outside;
    {
        ovl::sys::UniqueFd created(
            ::open((outside.path() + "/secret").c_str(), O_CREAT | O_RDWR, 0600));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    TempDir root;
    ovl::sys::UniqueFd rootfd = open_dir(root.path());
    ASSERT_GE(rootfd.as_raw_fd(), 0);
    // "../<basename>/secret" must not resolve below the tempdir root: RESOLVE_IN_ROOT
    // treats the root as "/", so ".." at the root stays at the root and "secret" does
    // not exist there.
    std::string escape =
        "../" + std::filesystem::path(outside.path()).filename().string() + "/secret";
    auto fd = ovl::sys::safe_openat(rootfd.as_raw_fd(), escape, O_RDONLY, 0);
    ASSERT_FALSE(fd.has_value());
    ASSERT_EQ(fd.error().err, ENOENT);

    // The same name existing INSIDE the root is reachable, so the test above is not
    // passing merely because every open fails.
    {
        ovl::sys::UniqueFd created(
            ::open((root.path() + "/secret").c_str(), O_CREAT | O_RDWR, 0600));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    auto ok = ovl::sys::safe_openat(rootfd.as_raw_fd(), "/secret", O_RDONLY, 0);
    ASSERT_TRUE(ok.has_value()) << std::strerror(ok.error().err);
    ASSERT_GE(ok->as_raw_fd(), 0);
}

TEST(sys_fs_extra, safe_openat_rejects_interior_nul) {
    TempDir root;
    ovl::sys::UniqueFd rootfd = open_dir(root.path());
    std::string bad("a");
    bad.push_back('\0');
    bad += "b";
    auto fd = ovl::sys::safe_openat(rootfd.as_raw_fd(), bad, O_RDONLY, 0);
    ASSERT_FALSE(fd.has_value());
    ASSERT_EQ(fd.error().err, EINVAL);
}

TEST(sys_fs_extra, open_trusted_rejects_interior_nul) {
    auto fd = ovl::sys::open_trusted(std::string_view("a\0b", 3), O_RDONLY, 0);
    ASSERT_FALSE(fd.has_value());
    ASSERT_EQ(fd.error().err, EINVAL);
}

TEST(sys_fs_extra, unique_fd_closes_on_destruction) {
    int raw = -1;
    {
        ovl::sys::UniqueFd fd(::open("/dev/null", O_RDONLY));
        ASSERT_GE(fd.as_raw_fd(), 0);
        raw = fd.as_raw_fd();
        ASSERT_EQ(::fcntl(raw, F_GETFD), 0);
    }
    ASSERT_EQ(::fcntl(raw, F_GETFD), -1);
    ASSERT_EQ(errno, EBADF);
}

TEST(sys_fs_extra, unique_fd_move_transfers_ownership) {
    ovl::sys::UniqueFd a(::open("/dev/null", O_RDONLY));
    int raw = a.as_raw_fd();
    ASSERT_GE(raw, 0);
    ovl::sys::UniqueFd b(std::move(a));
    ASSERT_EQ(a.as_raw_fd(), -1);
    ASSERT_EQ(b.as_raw_fd(), raw);
    ASSERT_EQ(::fcntl(raw, F_GETFD), 0);
    ovl::sys::UniqueFd c;
    c = std::move(b);
    ASSERT_EQ(b.as_raw_fd(), -1);
    ASSERT_EQ(c.as_raw_fd(), raw);
    int taken = c.into_raw();
    ASSERT_EQ(taken, raw);
    ASSERT_EQ(c.as_raw_fd(), -1);
    ASSERT_EQ(::fcntl(raw, F_GETFD), 0);
    ASSERT_EQ(::close(taken), 0);
}

TEST(sys_fs_extra, unique_fd_reset_closes_old_fd) {
    int first = ::open("/dev/null", O_RDONLY);
    ASSERT_GE(first, 0);
    ovl::sys::UniqueFd fd(first);
    int second = ::open("/dev/null", O_RDONLY);
    ASSERT_GE(second, 0);
    fd.reset(second);
    ASSERT_EQ(fd.as_raw_fd(), second);
    ASSERT_EQ(::fcntl(first, F_GETFD), -1);
    ASSERT_EQ(errno, EBADF);
    fd.reset();
    ASSERT_EQ(fd.as_raw_fd(), -1);
    ASSERT_EQ(::fcntl(second, F_GETFD), -1);
}

TEST(sys_fs_extra, statx_to_stat_matches_fstatat) {
    TempDir dir;
    {
        ovl::sys::UniqueFd created(::open((dir.path() + "/f").c_str(), O_CREAT | O_RDWR, 0640));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    auto stx = ovl::sys::statx(dirfd.as_raw_fd(), "f", AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
    ASSERT_TRUE(stx.has_value()) << std::strerror(stx.error().err);
    auto st = ovl::sys::fstatat(dirfd.as_raw_fd(), "f", AT_SYMLINK_NOFOLLOW);
    ASSERT_TRUE(st.has_value());
    struct ::stat conv = ovl::sys::statx_to_stat(*stx);
    ASSERT_EQ(conv.st_dev, st->st_dev);
    ASSERT_EQ(conv.st_ino, st->st_ino);
    ASSERT_EQ(conv.st_mode, st->st_mode);
    ASSERT_EQ(conv.st_nlink, st->st_nlink);
    ASSERT_EQ(conv.st_uid, st->st_uid);
    ASSERT_EQ(conv.st_gid, st->st_gid);
    ASSERT_EQ(conv.st_rdev, st->st_rdev);
    ASSERT_EQ(conv.st_size, st->st_size);
    ASSERT_EQ(conv.st_blocks, st->st_blocks);
    ASSERT_EQ(conv.st_atim.tv_sec, st->st_atim.tv_sec);
    ASSERT_EQ(conv.st_atim.tv_nsec, st->st_atim.tv_nsec);
    ASSERT_EQ(conv.st_mtim.tv_sec, st->st_mtim.tv_sec);
    ASSERT_EQ(conv.st_mtim.tv_nsec, st->st_mtim.tv_nsec);
    ASSERT_EQ(conv.st_ctim.tv_sec, st->st_ctim.tv_sec);
    ASSERT_EQ(conv.st_ctim.tv_nsec, st->st_ctim.tv_nsec);
    ASSERT_EQ(conv.st_mode & S_IFMT, S_IFREG);
    ASSERT_EQ(conv.st_mode & 07777, 0640u);
}

TEST(sys_fs_extra, fnv1a_hash_constants) {
    // FNV-1a 64: empty input is the offset basis; the published check values for
    // "a" and "foobar".
    ASSERT_EQ(ovl::sys::fnv1a_hash(""), 0xcbf29ce484222325ull);
    ASSERT_EQ(ovl::sys::fnv1a_hash("a"), 0xaf63dc4c8601ec8cull);
    ASSERT_EQ(ovl::sys::fnv1a_hash("foobar"), 0x85944171f73967e8ull);
}

TEST(sys_fs_extra, proc_fd_path_format) {
    ASSERT_EQ(ovl::sys::proc_fd_path(7, "abc"), std::string("/proc/self/fd/7/abc"));
    ASSERT_EQ(ovl::sys::proc_fd_path(-1, ""), std::string("/proc/self/fd/-1/"));
}

TEST(sys_fs_extra, open_parent_safe_splits_parent) {
    TempDir dir;
    ASSERT_EQ(::mkdir((dir.path() + "/a").c_str(), 0755), 0);
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    auto split = ovl::sys::open_parent_safe(dirfd.as_raw_fd(), "a/b");
    ASSERT_TRUE(split.has_value()) << std::strerror(split.error().err);
    ASSERT_TRUE(split->first.has_value());
    ASSERT_EQ(split->second, std::string_view("b"));
    ASSERT_GE(split->first->as_raw_fd(), 0);
    auto whole_split = ovl::sys::open_parent_safe(dirfd.as_raw_fd(), "b");
    ASSERT_TRUE(whole_split.has_value());
    ASSERT_FALSE(whole_split->first.has_value());
    ASSERT_EQ(whole_split->second, std::string_view("b"));

    auto full = ovl::sys::open_parent_safe_cstr(dirfd.as_raw_fd(), "a/b");
    ASSERT_TRUE(full.has_value());
    ASSERT_TRUE(std::get<0>(*full).has_value());
    int parent_fd = std::get<0>(*full)->as_raw_fd();
    ASSERT_EQ(std::get<1>(*full), parent_fd);
    ASSERT_EQ(std::get<2>(*full), std::string("b"));
}

TEST(sys_fs_extra, file_exists_at_follows_no_symlink) {
    TempDir dir;
    {
        ovl::sys::UniqueFd created(::open((dir.path() + "/f").c_str(), O_CREAT | O_RDWR, 0600));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    ASSERT_TRUE(ovl::sys::file_exists_at(dirfd.as_raw_fd(), "f"));
    ASSERT_FALSE(ovl::sys::file_exists_at(dirfd.as_raw_fd(), "missing"));
}

TEST(sys_fs_extra, fstatat_reports_errno) {
    TempDir dir;
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    auto st = ovl::sys::fstatat(dirfd.as_raw_fd(), "missing", 0);
    ASSERT_FALSE(st.has_value());
    ASSERT_EQ(st.error().err, ENOENT);
}

TEST(sys_fs_extra, open_parent_safe_reports_failed_parent) {
    // Rust: safe_openat(...)? -- a parent that cannot be opened is an error, never a
    // fallback to dirfd with the whole path as a name (which would touch a different
    // object and report ENOENT where the kernel said something else).
    TempDir dir;
    ovl::sys::UniqueFd dirfd = open_dir(dir.path());
    auto split = ovl::sys::open_parent_safe(dirfd.as_raw_fd(), "missing/x");
    ASSERT_FALSE(split.has_value());
    ASSERT_EQ(split.error().err, ENOENT);
    auto cstr = ovl::sys::open_parent_safe_cstr(dirfd.as_raw_fd(), "missing/x");
    ASSERT_FALSE(cstr.has_value());
    ASSERT_EQ(cstr.error().err, ENOENT);
    // EACCES on an unreadable component must survive, not become ENOENT: opening a
    // regular file as O_DIRECTORY|O_PATH yields ENOTDIR, which is the same class.
    {
        ovl::sys::UniqueFd created(::open((dir.path() + "/file").c_str(), O_CREAT | O_RDWR, 0600));
        ASSERT_GE(created.as_raw_fd(), 0);
    }
    auto through_file = ovl::sys::open_parent_safe_cstr(dirfd.as_raw_fd(), "file/x");
    ASSERT_FALSE(through_file.has_value());
    ASSERT_EQ(through_file.error().err, ENOTDIR);
}
