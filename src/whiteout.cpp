// SPDX-License-Identifier: GPL-2.0-or-later
//
// Whiteout operations: create/delete whiteouts, opaque directory detection.
// Port of src/whiteout.rs.

#include "whiteout.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <span>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>

// C++: sysb flattens the sys::* modules into namespace ovl::sys, so the calls
// below are sys::fstatat / sys::safe_openat rather than sys::fs::fstatat /
// sys::openat2::safe_openat.
#include "sys/fs.hpp"
#include "sys/openat2.hpp"
#include "sys/xattr.hpp"
#include "xattr.hpp"

namespace ovl::whiteout {
namespace {

/// Whether the current process can use mknod to create char device whiteouts.
std::atomic<bool> CAN_MKNOD{true};

/// Rust: `crate::error::cstr_bytes` -- only used to reject interior NULs, since
/// the C wrappers in src/sys/ take std::string_view.
FsResult<std::string_view> checked_name(std::string_view name) {
    if (auto converted = cstr_bytes(name); !converted) {
        return std::unexpected(converted.error());
    }
    return name;
}

}  // namespace

FsResult<bool> is_directory_opaque(const DataSource &ds, std::string_view path) {
    std::array<uint8_t, 16> buf{};

    // Try xattr-based detection first
    for (const std::string_view attr : {xattr::PRIVILEGED_OPAQUE_XATTR,
                                        xattr::UNPRIVILEGED_OPAQUE_XATTR, xattr::OPAQUE_XATTR}) {
        const auto got = ds.getxattr(path, attr, std::span<uint8_t>(buf));
        if (got && *got > 0 && buf[0] == 'y') {
            return true;
        }
    }

    // Fallback: check for .wh..wh..opq sentinel file
    std::string opq_path(path);
    opq_path.push_back('/');
    opq_path.append(xattr::OPAQUE_WHITEOUT);
    const auto exists = ds.file_exists(opq_path);
    if (exists) {
        return *exists;
    }
    if (exists.error().err == ENOENT) {
        return false;
    }
    return std::unexpected(exists.error());
}

FsResult<void> set_fd_opaque(int fd) {
    // Try privileged xattr first
    bool xattr_set = false;
    const std::string_view value("y");
    if (const auto set = sys::fsetxattr(fd, xattr::PRIVILEGED_OPAQUE_XATTR, value, 0)) {
        xattr_set = true;
    } else if (set.error().err == ENOTSUP) {
        // ignored, as in the Rust: only ENOTSUP falls through here
    } else if (set.error().err == EPERM) {
        // Fall back to unprivileged xattr
        const auto unprivileged =
            sys::fsetxattr(fd, xattr::UNPRIVILEGED_OPAQUE_XATTR, value, 0);
        if (unprivileged) {
            xattr_set = true;
        } else if (unprivileged.error().err == ENOTSUP) {
            // ignored
        } else {
            return std::unexpected(unprivileged.error());
        }
    } else {
        return std::unexpected(set.error());
    }

    // Also create the sentinel file
    const auto opq_result =
        sys::safe_openat(fd, xattr::OPAQUE_WHITEOUT,
                                  O_CREAT | O_WRONLY | O_NONBLOCK, 0700);

    if (opq_result || xattr_set) {
        return {};
    }
    return std::unexpected(opq_result.error());
}

FsResult<void> delete_whiteout(int upper_fd, std::optional<int> dirfd, std::string_view parent_path,
                               std::string_view name) {
    // Safely get parent dirfd
    std::optional<sys::SafeFd> parent_safe;
    if (!dirfd && parent_path != ".") {
        auto opened = sys::safe_openat(
            upper_fd, parent_path, O_DIRECTORY | O_NOFOLLOW | O_PATH, 0);
        if (!opened) {
            return std::unexpected(opened.error());
        }
        parent_safe = std::move(*opened);
    }
    const int dfd = dirfd ? *dirfd
                          : (parent_safe ? parent_safe->as_raw_fd() : upper_fd);

    // Try mknod-style whiteout (char device 0,0)
    if (CAN_MKNOD.load(std::memory_order_relaxed)) {
        const auto c_name = checked_name(name);
        if (!c_name) {
            return std::unexpected(c_name.error());
        }
        const auto st = sys::fstatat(dfd, *c_name, AT_SYMLINK_NOFOLLOW);
        if (st && (st->st_mode & S_IFMT) == S_IFCHR && major(st->st_rdev) == 0 &&
            minor(st->st_rdev) == 0) {
            if (const auto removed = sys::unlinkat(dfd, *c_name, 0); !removed) {
                return std::unexpected(removed.error());
            }
        }
    }

    // Also delete .wh.-style whiteout
    std::string wh_bytes = ".wh.";
    wh_bytes.append(name);
    const auto c_wh = checked_name(wh_bytes);
    if (!c_wh) {
        return std::unexpected(c_wh.error());
    }
    const auto removed = sys::unlinkat(dfd, *c_wh, 0);
    if (removed || removed.error().err == ENOENT) {
        return {};
    }
    return std::unexpected(removed.error());
}

FsResult<void> create_whiteout(int dirfd, std::string_view parent_path, std::string_view name,
                               bool can_mknod) {
    // Safely open the parent directory to avoid symlink traversal
    std::optional<sys::SafeFd> parent_fd;
    if (parent_path != ".") {
        auto opened = sys::safe_openat(
            dirfd, parent_path, O_DIRECTORY | O_NOFOLLOW | O_PATH, 0);
        if (!opened) {
            return std::unexpected(opened.error());
        }
        parent_fd = std::move(*opened);
    }
    const int pfd = parent_fd ? parent_fd->as_raw_fd() : dirfd;

    if (can_mknod) {
        const auto c_name = checked_name(name);
        if (!c_name) {
            return std::unexpected(c_name.error());
        }
        const auto made =
            sys::mknodat(pfd, *c_name, S_IFCHR | 0700, makedev(0, 0));
        if (made) {
            return {};
        }
        if (made.error().err == EEXIST) {
            // Check whether it is already a whiteout
            const auto st = sys::fstatat(pfd, *c_name, AT_SYMLINK_NOFOLLOW);
            if (st && (st->st_mode & S_IFMT) == S_IFCHR && major(st->st_rdev) == 0 &&
                minor(st->st_rdev) == 0) {
                return {};
            }
            return std::unexpected(FsError{EEXIST});
        }
        if (made.error().err == EPERM || made.error().err == ENOTSUP) {
            // Fall through to .wh. file
            CAN_MKNOD.store(false, std::memory_order_relaxed);
        } else {
            return std::unexpected(made.error());
        }
    }

    // Fallback: create .wh.<name> regular file in the safely-opened parent
    std::string wh_bytes = ".wh.";
    wh_bytes.append(name);
    const auto opened =
        sys::safe_openat(pfd, wh_bytes, O_CREAT | O_WRONLY | O_NONBLOCK, 0700);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    return {};  // the fd is dropped here, as in the Rust
}

}  // namespace ovl::whiteout
