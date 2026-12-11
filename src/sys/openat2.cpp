// SPDX-License-Identifier: GPL-2.0-or-later
//
// safe_openat: openat2 with RESOLVE_IN_ROOT to prevent path traversal.
// SafeFd: newtype that can only be constructed through safe_openat.

#include "sys/openat2.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ovl::sys {

namespace {

constexpr uint64_t OPENAT2_RESOLVE_IN_ROOT = 0x10;

// openat2(2) syscall number — 437 on all Linux architectures.
constexpr long SYS_OPENAT2 = SYS_openat2;

// Valid open flags mask (matching the C code's VALID_OPEN_FLAGS).
constexpr uint64_t VALID_OPEN_FLAGS =
    (uint64_t)(O_RDONLY | O_WRONLY | O_RDWR | O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_APPEND |
               O_NONBLOCK | O_SYNC | O_DSYNC | O_DIRECT | O_LARGEFILE | O_DIRECTORY | O_NOFOLLOW |
               O_NOATIME | O_CLOEXEC | O_PATH | O_TMPFILE);

struct OpenHow {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};

int syscall_openat2(int dirfd, const char *path, uint64_t flags, uint64_t mode, uint64_t resolve) {
    OpenHow how{
        flags & VALID_OPEN_FLAGS,
        (flags & (uint64_t)O_CREAT) != 0 ? mode & 07777 : 0,
        resolve,
    };
    return (int)::syscall(SYS_OPENAT2, dirfd, path, &how, sizeof(OpenHow), 0);
}

// FsError::last(): the errno of the call that just failed, EIO if errno is unset.
FsError last_error() { return FsError(errno); }

} // namespace

/// Open a file relative to dirfd, using openat2 with RESOLVE_IN_ROOT to prevent
/// path traversal attacks. Returns an error if openat2 is not supported.
std::expected<SafeFd, FsError> safe_openat(int dirfd, std::string_view pathname, int flags,
                                           mode_t mode) {
    // C++: src/error's cstr_bytes() is reproduced here for the same reason Rust calls it:
    // CString::new() rejects a path with a NUL byte with EINVAL instead of letting the
    // kernel see a truncated path.
    std::string c_path(pathname);
    if (c_path.find('\0') != std::string::npos) {
        return std::unexpected(FsError(EINVAL));
    }

    uint64_t open_flags = (uint64_t)flags;
    int ret =
        syscall_openat2(dirfd, c_path.c_str(), open_flags, (uint64_t)mode, OPENAT2_RESOLVE_IN_ROOT);
    if (ret < 0 && (open_flags & (uint64_t)O_NOATIME) != 0 && errno == EPERM) {
        // O_NOATIME is an optimization. UID mappings can make stat report the
        // caller as the owner even though the lower file has a different owner.
        ret = syscall_openat2(dirfd, c_path.c_str(), open_flags & ~(uint64_t)O_NOATIME,
                              (uint64_t)mode, OPENAT2_RESOLVE_IN_ROOT);
    }
    if (ret >= 0) {
        return SafeFd(UniqueFd(ret));
    }
    return std::unexpected(last_error());
}

/// Open a trusted path (not user-controlled). Used only for:
/// - Mount-time layer directory opens
/// - Workdir initialization
/// - /proc reads
/// - Plugin directory scanning
std::expected<UniqueFd, FsError> open_trusted(std::string_view path, int flags, mode_t mode) {
    std::string c_path(path);
    // C++: cstr() as in Rust: a NUL byte means EINVAL, never a truncated path.
    if (c_path.find('\0') != std::string::npos) {
        return std::unexpected(FsError(EINVAL));
    }
    int ret = ::open(c_path.c_str(), flags, mode);
    if (ret < 0) {
        return std::unexpected(last_error());
    } else {
        return UniqueFd(ret);
    }
}

/// Open the parent directory of a multi-component path safely (via safe_openat),
/// returning (parent_fd, basename). For single-component paths, returns None
/// (meaning the dirfd itself is the parent).
///
/// This is used to convert unsafe multi-component operations like
/// `mknodat(root_fd, "a/b/c", ...)` into safe sequences:
/// `open_parent_safe(root_fd, "a/b/c")` → `(fd_for_a/b, "c")`
/// then `mknodat(fd_for_a/b, "c", ...)`.
std::pair<std::optional<SafeFd>, std::string_view> open_parent_safe(int dirfd,
                                                                    std::string_view path) {
    size_t pos = path.rfind('/');
    if (pos != std::string_view::npos) {
        std::string_view parent = path.substr(0, pos);
        std::string_view basename = path.substr(pos + 1);
        auto parent_fd = safe_openat(dirfd, parent, O_DIRECTORY | O_PATH, 0);
        if (parent_fd.has_value()) {
            return {std::optional<SafeFd>(std::move(*parent_fd)), basename};
        }
    }
    return {std::nullopt, path};
}

/// Like `open_parent_safe` but also converts the basename to CString.
std::expected<std::tuple<std::optional<SafeFd>, int, std::string>, FsError>
open_parent_safe_cstr(int dirfd, std::string_view path) {
    size_t pos = path.rfind('/');
    if (pos != std::string_view::npos) {
        std::string_view parent = path.substr(0, pos);
        std::string_view basename = path.substr(pos + 1);
        auto parent_fd = safe_openat(dirfd, parent, O_DIRECTORY | O_PATH, 0);
        if (!parent_fd.has_value()) {
            return std::unexpected(parent_fd.error());
        }
        int dirfd_raw = parent_fd->as_raw_fd();
        // C++: cstr_bytes(basename): a NUL byte is EINVAL.
        if (basename.find('\0') != std::string_view::npos) {
            return std::unexpected(FsError(EINVAL));
        }
        return std::make_tuple(std::optional<SafeFd>(std::move(*parent_fd)), dirfd_raw,
                               std::string(basename));
    }
    if (path.find('\0') != std::string_view::npos) {
        return std::unexpected(FsError(EINVAL));
    }
    return std::make_tuple(std::nullopt, dirfd, std::string(path));
}

/// Build a `/proc/self/fd/<fd>/<basename>` path as raw bytes.
std::string proc_fd_path(int fd, std::string_view basename) {
    std::string path;
    path.reserve(20 + basename.size());
    // Rust: write!(path, "/proc/self/fd/{}/", fd)
    char head[32];
    int n = std::snprintf(head, sizeof(head), "/proc/self/fd/%d/", fd);
    path.append(head, (size_t)n);
    path.append(basename);
    return path;
}

/// Check if a file exists at the given path relative to dirfd.
bool file_exists_at(int dirfd, std::string_view pathname) {
    // Rust: CString::new(pathname); a NUL byte means false.
    if (pathname.find('\0') != std::string_view::npos) {
        return false;
    }
    std::string c_path(pathname);

    constexpr int at_eaccess = AT_EACCESS;

    int ret = ::faccessat(dirfd, c_path.c_str(), F_OK, AT_SYMLINK_NOFOLLOW | at_eaccess);

    int current_errno = errno;

    if (ret < 0 && current_errno == EINVAL) {
        struct ::stat buf{};
        int ret2 = ::fstatat(dirfd, c_path.c_str(), &buf, AT_SYMLINK_NOFOLLOW);
        return ret2 == 0;
    }
    return ret == 0;
}

} // namespace ovl::sys
