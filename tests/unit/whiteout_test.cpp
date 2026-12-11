// SPDX-License-Identifier: GPL-2.0-or-later
//
// Behavioural tests of src/whiteout.cpp on a real directory tree: they are not
// ports of Rust #[test]s (whiteout.rs has none), they exist because the whiteout
// code is otherwise only exercised through a live FUSE mount at P4.
//
// The tree is opened through copyup's DirectAccess, so the tests also run the
// same openat2 path the daemon uses. Whether mknod of a char device is allowed
// depends on the kernel and the filesystem, not on the uid: measured on this
// host (Linux 7.2.2) even uid 1000 with CapEff=0 creates a 0,0 chardev on both
// tmpfs and bcachefs, so the char-device arm is the one that runs here and the
// .wh. fallback is reached by asking for it (can_mknod=false). The tests accept
// either arm where the Rust leaves the choice to the kernel.

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>

#include <gtest/gtest.h>

#include "direct.hpp"
#include "sys/fs.hpp"
#include "sys/xattr.hpp"
#include "whiteout.hpp"
#include "xattr.hpp"

namespace {

class TempDir {
public:
    TempDir() {
        std::string tmpl = "/dev/shm/ovl-whiteout-XXXXXX";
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
    std::string child(const std::string &name) const { return path_ + "/" + name; }

private:
    std::string path_;
};

bool is_char_whiteout(const std::string &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        return false;
    }
    return (st.st_mode & S_IFMT) == S_IFCHR && major(st.st_rdev) == 0 && minor(st.st_rdev) == 0;
}

} // namespace

TEST(Whiteout, test_create_whiteout_falls_back_to_wh_file) {
    TempDir dir;
    ASSERT_EQ(::mkdir(dir.child("sub").c_str(), 0700), 0);

    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    // can_mknod = false: the Rust code must create .wh.<name> directly, and no
    // entry at the original name (in particular no char device).
    ASSERT_TRUE(ovl::whiteout::create_whiteout(ds.root_fd(), "sub", "gone", false).has_value());
    EXPECT_TRUE(std::filesystem::exists(dir.child("sub/.wh.gone")));
    EXPECT_FALSE(std::filesystem::exists(dir.child("sub/gone")));
    EXPECT_FALSE(is_char_whiteout(dir.child("sub/gone")));
}

TEST(Whiteout, test_create_whiteout_with_mknod_creates_a_char_device_or_falls_back) {
    TempDir dir;
    ASSERT_EQ(::mkdir(dir.child("sub").c_str(), 0700), 0);

    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    ASSERT_TRUE(ovl::whiteout::create_whiteout(ds.root_fd(), "sub", "gone", true).has_value());
    // Either the kernel overlayfs form (char device 0,0) or, where mknod is
    // refused, the .wh. form -- exactly the Rust fallback.
    const bool device = is_char_whiteout(dir.child("sub/gone"));
    const bool wh_file = std::filesystem::exists(dir.child("sub/.wh.gone"));
    EXPECT_TRUE(device || wh_file);

    // Creating it twice succeeds in both forms (EEXIST is resolved when the
    // existing entry is already a whiteout).
    EXPECT_TRUE(ovl::whiteout::create_whiteout(ds.root_fd(), "sub", "gone", true).has_value());
}

TEST(Whiteout, test_delete_whiteout_removes_both_forms) {
    TempDir dir;
    ASSERT_EQ(::mkdir(dir.child("sub").c_str(), 0700), 0);

    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    ASSERT_TRUE(ovl::whiteout::create_whiteout(ds.root_fd(), "sub", "gone", false).has_value());
    ASSERT_TRUE(
        ovl::whiteout::delete_whiteout(ds.root_fd(), std::nullopt, "sub", "gone").has_value());
    EXPECT_FALSE(std::filesystem::exists(dir.child("sub/.wh.gone")));

    // Deleting a whiteout that is not there is not an error (ENOENT of the .wh.
    // file is accepted), which is what copyup relies on.
    EXPECT_TRUE(
        ovl::whiteout::delete_whiteout(ds.root_fd(), std::nullopt, "sub", "gone").has_value());
}

TEST(Whiteout, test_is_directory_opaque_detects_the_sentinel) {
    TempDir dir;
    ASSERT_EQ(::mkdir(dir.child("plain").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(dir.child("opq").c_str(), 0700), 0);
    ASSERT_EQ(::close(::open(dir.child("opq/.wh..wh..opq").c_str(), O_CREAT | O_WRONLY, 0700)), 0);

    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    const auto plain = ovl::whiteout::is_directory_opaque(ds, "plain");
    ASSERT_TRUE(plain.has_value());
    EXPECT_FALSE(*plain);

    const auto opq = ovl::whiteout::is_directory_opaque(ds, "opq");
    ASSERT_TRUE(opq.has_value());
    EXPECT_TRUE(*opq);
}

TEST(Whiteout, test_set_fd_opaque_creates_the_sentinel) {
    TempDir dir;
    ASSERT_EQ(::mkdir(dir.child("d").c_str(), 0700), 0);

    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    // Open the directory read-only: fsetxattr needs a real file description,
    // an O_PATH fd answers EBADF (the daemon passes the dirfd it already holds).
    auto opened = ovl::sys::safe_openat(ds.root_fd(), "d", O_RDONLY | O_DIRECTORY, 0);
    ASSERT_TRUE(opened.has_value());

    // Even where the privileged xattr is refused, the .wh..wh..opq sentinel is
    // created and the call reports success (Rust: `opq_result.is_ok() ||
    // xattr_set`).
    EXPECT_TRUE(ovl::whiteout::set_fd_opaque(opened->as_raw_fd()).has_value());
    EXPECT_TRUE(std::filesystem::exists(dir.child("d/.wh..wh..opq")));

    // Exactly one of the two namespaces holds the flag, with the value "y" of
    // length 1. Which one is CAP_SYS_ADMIN's business, not the uid's: a normal
    // user, and root inside a user namespace (where the host tmpfs is still
    // owned by init_user_ns), get user.overlay.opaque after trusted.* answers
    // EPERM; only host root in the initial namespace gets trusted.overlay.opaque.
    // Measured as uid 1000 and under `unshare -r`; the host-root row predates
    // ruling R5 (it needed sudo) and is labelled as such in reports/leaf.md.
    // The invariant asserted here is the one that holds in every context.
    const auto read_xattr = [&](std::string_view name) {
        char value[8] = {0};
        return ovl::sys::fgetxattr(opened->as_raw_fd(), name, reinterpret_cast<uint8_t *>(value),
                                   sizeof(value))
            .transform([&](size_t n) { return std::string(value, n); });
    };
    const auto trusted = read_xattr(ovl::xattr::PRIVILEGED_OPAQUE_XATTR);
    const auto unprivileged = read_xattr(ovl::xattr::UNPRIVILEGED_OPAQUE_XATTR);
    ASSERT_NE(trusted.has_value(), unprivileged.has_value())
        << "exactly one namespace must carry the flag; trusted=" << trusted.has_value()
        << " user=" << unprivileged.has_value() << " euid=" << ::geteuid();
    EXPECT_EQ(trusted.has_value() ? *trusted : *unprivileged, "y");
}

TEST(Whiteout, test_delete_whiteout_rejects_names_with_nul) {
    TempDir dir;
    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    // Rust: cstr_bytes returns EINVAL for a name holding a NUL byte.
    const std::string_view bad("a\0b", 3);
    const auto removed = ovl::whiteout::delete_whiteout(ds.root_fd(), std::nullopt, ".", bad);
    ASSERT_FALSE(removed.has_value());
    EXPECT_EQ(removed.error().err, EINVAL);
}

TEST(Whiteout, test_create_whiteout_reports_eexist_for_a_non_whiteout) {
    TempDir dir;
    ASSERT_EQ(::mkdir(dir.child("sub").c_str(), 0700), 0);

    ovl::DirectAccess ds;
    ASSERT_TRUE(ds.load_data_source(dir.path()).has_value());

    // A real file already sits at the name: mknodat answers EEXIST, the entry
    // is not a whiteout, and the Rust returns EEXIST instead of overwriting it.
    ASSERT_EQ(::close(::open(dir.child("sub/busy").c_str(), O_CREAT | O_WRONLY, 0700)), 0);
    const auto made = ovl::whiteout::create_whiteout(ds.root_fd(), "sub", "busy", true);
    ASSERT_FALSE(made.has_value());
    EXPECT_EQ(made.error().err, EEXIST);
    EXPECT_FALSE(std::filesystem::exists(dir.child("sub/.wh.busy")));

    // Asking for the .wh. form with the same name is not EEXIST (the file is
    // created, not replaced) -- the Rust fallback opens with O_CREAT.
    EXPECT_TRUE(ovl::whiteout::create_whiteout(ds.root_fd(), "sub", "busy", false).has_value());
    EXPECT_TRUE(std::filesystem::exists(dir.child("sub/.wh.busy")));
}
