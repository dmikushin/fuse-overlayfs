// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tests of the mount layer (owner: mnt). The first four are fuser's own tests,
// ported with the same names:
//   option_checking   <- fuser mnt/mount_options.rs 172-188
//   option_round_trip <- fuser mnt/mount_options.rs 189-214
//   fuse_args         <- fuser mnt/mod.rs 231-253
//   mount_unmount     <- fuser mnt/mod.rs 270-302
// The rest pin what the translation of fuse_pure.rs adds: the option groups of
// option_group, the MS_* bits of option_to_flag, the ACL mount option, and the
// text of check_option_conflicts.

#include <cerrno>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "fuse/dev_fuse.hpp"
#include "fuse/mnt/mount.hpp"
#include "fuse/mnt/mount_options.hpp"
#include "sys/mount.hpp"
#include "util.hpp"

namespace {

using ovl::fuse::Config;
using ovl::fuse::MountOption;
using ovl::fuse::SessionACL;
using ovl::fuse::mnt::MountOptionGroup;
using ovl::fuse::mnt::option_group;
using ovl::fuse::mnt::option_to_flag;
using ovl::fuse::mnt::option_to_string;

// fuser: MountOption::from_str (mount_options.rs 76-98), a #[cfg(test)] helper
// in the Rust source and one here for the same reason.
MountOption from_str(const std::string &s) {
    if (s == "auto_unmount") {
        return MountOption::AutoUnmount;
    }
    if (s == "default_permissions") {
        return MountOption::DefaultPermissions;
    }
    if (s == "dev") {
        return MountOption::Dev;
    }
    if (s == "nodev") {
        return MountOption::NoDev;
    }
    if (s == "suid") {
        return MountOption::Suid;
    }
    if (s == "nosuid") {
        return MountOption::NoSuid;
    }
    if (s == "ro") {
        return MountOption::RO;
    }
    if (s == "rw") {
        return MountOption::RW;
    }
    if (s == "exec") {
        return MountOption::Exec;
    }
    if (s == "noexec") {
        return MountOption::NoExec;
    }
    if (s == "atime") {
        return MountOption::Atime;
    }
    if (s == "noatime") {
        return MountOption::NoAtime;
    }
    if (s == "dirsync") {
        return MountOption::DirSync;
    }
    if (s == "sync") {
        return MountOption::Sync;
    }
    if (s == "async") {
        return MountOption::Async;
    }
    if (s.rfind("fsname=", 0) == 0) {
        return MountOption::FSName(s.substr(7));
    }
    if (s.rfind("subtype=", 0) == 0) {
        return MountOption::Subtype(s.substr(8));
    }
    return MountOption::CUSTOM(s);
}

// A directory that the test owns; removed when the test ends.
class TempDir {
public:
    TempDir() {
        const char *base = ::getenv("TMPDIR");
        std::string pattern = std::string(base != nullptr && base[0] != '\0' ? base : "/tmp") +
                              "/ovl_mnt_test_XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const char *created = ::mkdtemp(buffer.data());
        if (created != nullptr) {
            path_ = created;
        }
    }
    ~TempDir() {
        if (!path_.empty()) {
            ::rmdir(path_.c_str());
        }
    }
    const std::string &path() const { return path_; }

private:
    std::string path_;
};

// The /proc/self/mounts line of a mount point, "" when there is none.
std::string mount_line(const std::string &point) {
    std::FILE *f = ::fopen("/proc/self/mounts", "re");
    if (f == nullptr) {
        return {};
    }
    char *line = nullptr;
    size_t capacity = 0;
    std::string found;
    while (::getline(&line, &capacity, f) >= 0) {
        std::string text(line);
        if (text.find(point + " ") != std::string::npos) {
            found = text;
            break;
        }
    }
    ::free(line);
    ::fclose(f);
    return found;
}

} // namespace

// fuser: mnt/mount_options.rs 172-188. Ro with Rw, Suid with NoSuid are
// conflicts; Suid with NoExec is not.
TEST(mnt, option_checking) {
    Config conflict;
    conflict.mount_options = {MountOption::Suid, MountOption::NoSuid};
    EXPECT_FALSE(ovl::fuse::check_option_conflicts(conflict).has_value());

    Config clean;
    clean.mount_options = {MountOption::Suid, MountOption::NoExec};
    EXPECT_TRUE(ovl::fuse::check_option_conflicts(clean).has_value());

    // fuser prints the conflicting set with the derived Debug of the enum,
    // in no particular order (a HashSet); this port lists them in the order
    // the configuration holds them.
    Config ro_rw;
    ro_rw.mount_options = {MountOption::RO, MountOption::RW};
    auto result = ovl::fuse::check_option_conflicts(ro_rw);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), "Conflicting mount options found: [RO, RW]");

    // The same option twice does not conflict with itself.
    Config doubled;
    doubled.mount_options = {MountOption::NoDev, MountOption::NoDev};
    EXPECT_TRUE(ovl::fuse::check_option_conflicts(doubled).has_value());
}

// fuser: mnt/mount_options.rs 189-214: every option survives
// option_to_string -> from_str.
TEST(mnt, option_round_trip) {
    const std::vector<MountOption> options = {
        MountOption::FSName("Blah"),
        MountOption::Subtype("Bloo"),
        MountOption::CUSTOM("bongos"),
        MountOption::AutoUnmount,
        MountOption::DefaultPermissions,
        MountOption::Dev,
        MountOption::NoDev,
        MountOption::Suid,
        MountOption::NoSuid,
        MountOption::RO,
        MountOption::RW,
        MountOption::Exec,
        MountOption::NoExec,
        MountOption::Atime,
        MountOption::NoAtime,
        MountOption::DirSync,
        MountOption::Sync,
        MountOption::Async,
    };
    for (const MountOption &option : options) {
        EXPECT_EQ(from_str(option_to_string(option)), option)
            << "option_to_string gave " << option_to_string(option);
    }
}

// fuser: mnt/mod.rs 231-253. with_fuse_args (mod.rs 31-57) fills a `fuse_args`
// for the libfuse mount implementations, which this port does not build; what
// the test checks -- the exact argv it would have produced -- is checked here
// on the same option list, with the same assertions.
TEST(mnt, fuse_args) {
    std::vector<std::string> argv = {"rust-fuse"};
    const std::vector<MountOption> options = {MountOption::CUSTOM("foo"),
                                              MountOption::CUSTOM("bar")};
    for (const MountOption &option : options) {
        argv.push_back("-o");
        argv.push_back(option_to_string(option));
    }
    if (auto acl = ovl::fuse::mnt::acl_to_mount_option(SessionACL::RootAndOwner); acl.has_value()) {
        argv.push_back("-o");
        argv.push_back(std::string(*acl));
    }
    const std::vector<std::string> expected = {"rust-fuse", "-o", "foo",        "-o",
                                               "bar",       "-o", "allow_other"};
    EXPECT_EQ(argv, expected);
}

// fuser: mnt/mod.rs 270-302. Mount and unmount a directory through the same
// path Session::new uses. fuser's test leaks the directory on failure
// (ManuallyDrop) so that no attempt is made to remove a live mount point; here
// the same rule is kept.
TEST(mnt, mount_unmount) {
    TempDir tmp;
    ASSERT_FALSE(tmp.path().empty()) << "mkdtemp failed";

    auto mounted = ovl::fuse::mnt::Mount::new_(tmp.path(), {}, SessionACL::Owner);
    if (!mounted.has_value()) {
        // A container without /dev/fuse, without a setuid fusermount3, or
        // without the privilege to mount has no way to run this test; fuser's
        // test would fail there too, but the ctest gate must not.
        GTEST_SKIP() << "cannot mount in this environment: " << mounted.error();
    }
    const std::string line = mount_line(tmp.path());
    EXPECT_NE(line.find(tmp.path()), std::string::npos) << "fuse mounts:\n" << line;

    EXPECT_TRUE(ovl::fuse::mnt::is_mounted(*mounted->first));
    auto unmounted = mounted->second.umount();
    EXPECT_TRUE(unmounted.has_value()) << (unmounted.has_value() ? "" : unmounted.error());
    // Linux supports MNT_DETACH, so the unmount succeeds even when the
    // filesystem is busy and the mount is gone from the table.
    EXPECT_EQ(mount_line(tmp.path()), "");
}

// The classification of fuse_pure.rs 516-537: which path each option takes.
TEST(mnt, option_groups) {
    EXPECT_EQ(option_group(MountOption::FSName("x")), MountOptionGroup::Fusermount);
    EXPECT_EQ(option_group(MountOption::Subtype("x")), MountOptionGroup::Fusermount);
    EXPECT_EQ(option_group(MountOption::AutoUnmount), MountOptionGroup::Fusermount);
    EXPECT_EQ(option_group(MountOption::CUSTOM("x")), MountOptionGroup::KernelOption);
    EXPECT_EQ(option_group(MountOption::DefaultPermissions), MountOptionGroup::KernelOption);
    for (const MountOption &flag : std::vector<MountOption>{
             MountOption::Dev, MountOption::NoDev, MountOption::Suid, MountOption::NoSuid,
             MountOption::RO, MountOption::RW, MountOption::Exec, MountOption::NoExec,
             MountOption::Atime, MountOption::NoAtime, MountOption::DirSync, MountOption::Sync,
             MountOption::Async}) {
        EXPECT_EQ(option_group(flag), MountOptionGroup::KernelFlag)
            << "option " << option_to_string(flag);
    }
}

// fuser: option_to_flag (fuse_pure.rs 540-560): the MS_* bits, and the error
// text for an option that is not a flag.
TEST(mnt, option_to_flag_bits) {
    EXPECT_EQ(option_to_flag(MountOption::Dev).value(), 0UL); // absence of NoDev
    EXPECT_EQ(option_to_flag(MountOption::NoDev).value(), static_cast<unsigned long>(MS_NODEV));
    EXPECT_EQ(option_to_flag(MountOption::Suid).value(), 0UL);
    EXPECT_EQ(option_to_flag(MountOption::NoSuid).value(), static_cast<unsigned long>(MS_NOSUID));
    EXPECT_EQ(option_to_flag(MountOption::RW).value(), 0UL);
    EXPECT_EQ(option_to_flag(MountOption::RO).value(), static_cast<unsigned long>(MS_RDONLY));
    EXPECT_EQ(option_to_flag(MountOption::Exec).value(), 0UL);
    EXPECT_EQ(option_to_flag(MountOption::NoExec).value(), static_cast<unsigned long>(MS_NOEXEC));
    EXPECT_EQ(option_to_flag(MountOption::Atime).value(), 0UL);
    EXPECT_EQ(option_to_flag(MountOption::NoAtime).value(), static_cast<unsigned long>(MS_NOATIME));
    EXPECT_EQ(option_to_flag(MountOption::Async).value(), 0UL);
    EXPECT_EQ(option_to_flag(MountOption::Sync).value(),
              static_cast<unsigned long>(MS_SYNCHRONOUS));
    EXPECT_EQ(option_to_flag(MountOption::DirSync).value(), static_cast<unsigned long>(MS_DIRSYNC));

    auto bad = option_to_flag(MountOption::CUSTOM("nonsense"));
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error(), "Invalid mount option for flag conversion: CUSTOM(\"nonsense\")");
}

// fuser builds its mount(2) failure message from nix::errno::Errno
// (fuse_pure.rs 489-494), whose Display is "<VARIANT>: <desc>" and whose desc
// table is nix's own, not this host's strerror. Every expected string below was
// measured from nix 0.30.1; the whole table matches it for the codes 0..=1100.
TEST(mnt, nix_errno_display) {
    EXPECT_EQ(ovl::sys::nix_errno_display(EPERM), "EPERM: Operation not permitted");
    EXPECT_EQ(ovl::sys::nix_errno_display(EACCES), "EACCES: Permission denied");
    EXPECT_EQ(ovl::sys::nix_errno_display(EINVAL), "EINVAL: Invalid argument");
    EXPECT_EQ(ovl::sys::nix_errno_display(ENOTBLK), "ENOTBLK: Block device required");
    EXPECT_EQ(ovl::sys::nix_errno_display(ENOTDIR), "ENOTDIR: Not a directory");
    // Where nix's table and glibc's strerror differ, nix's text is the one the
    // daemon prints.
    EXPECT_EQ(ovl::sys::nix_errno_display(ELOOP), "ELOOP: Too many symbolic links encountered");
    EXPECT_EQ(ovl::sys::nix_errno_display(EOPNOTSUPP),
              "EOPNOTSUPP: Operation not supported on transport endpoint");
    EXPECT_EQ(ovl::sys::nix_errno_display(0), "UnknownErrno: Unknown errno");
    EXPECT_EQ(ovl::sys::nix_errno_display(4095), "UnknownErrno: Unknown errno");
}

// fuser: SessionACL::to_mount_option (session.rs 69-78).
TEST(mnt, acl_mount_option) {
    EXPECT_EQ(ovl::fuse::mnt::acl_to_mount_option(SessionACL::All), "allow_other");
    EXPECT_EQ(ovl::fuse::mnt::acl_to_mount_option(SessionACL::RootAndOwner), "allow_other");
    EXPECT_FALSE(ovl::fuse::mnt::acl_to_mount_option(SessionACL::Owner).has_value());
}

// fuser: detect_fusermount_bin (fuse_pure.rs 158-184) uses FUSERMOUNT_PATH
// when it is set. With a path that cannot be executed, the unprivileged mount
// path reports the spawn failure, which pins that the variable is honoured.
TEST(mnt, fusermount_path_from_env) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "as root the direct mount(2) path succeeds and the helper is never run";
    }
    TempDir tmp;
    ASSERT_FALSE(tmp.path().empty()) << "mkdtemp failed";

    const char *previous = ::getenv("FUSERMOUNT_PATH");
    const std::string saved = previous != nullptr ? previous : "";
    const bool had_previous = previous != nullptr;
    ASSERT_EQ(::setenv("FUSERMOUNT_PATH", "/nonexistent/fusermount3", 1), 0);
    auto mounted = ovl::fuse::mnt::Mount::new_(tmp.path(), {}, SessionACL::Owner);
    if (had_previous) {
        ::setenv("FUSERMOUNT_PATH", saved.c_str(), 1);
    } else {
        ::unsetenv("FUSERMOUNT_PATH");
    }
    if (mounted.has_value()) {
        // Not a skip: a non-root process cannot mount directly, so a success
        // here means FUSERMOUNT_PATH was ignored. Unmount before failing.
        auto unmounted = mounted->second.umount();
        EXPECT_TRUE(unmounted.has_value());
        ADD_FAILURE() << "mount succeeded although FUSERMOUNT_PATH points nowhere";
        return;
    }
    EXPECT_EQ(mounted.error(),
              std::string(std::strerror(ENOENT)) + " (os error " + std::to_string(ENOENT) + ")");
}

// A mount point that does not exist fails in the canonicalize step, before any
// mount(2), with the io::Error Display text (fuse_pure.rs 64-65).
TEST(mnt, missing_mountpoint) {
    auto mounted = ovl::fuse::mnt::Mount::new_("/nonexistent/ovl-mnt-test", {}, SessionACL::Owner);
    ASSERT_FALSE(mounted.has_value());
    EXPECT_EQ(mounted.error(),
              std::string(std::strerror(ENOENT)) + " (os error " + std::to_string(ENOENT) + ")");
}
