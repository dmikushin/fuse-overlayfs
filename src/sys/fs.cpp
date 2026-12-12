// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for filesystem syscalls.
// All unsafe libc FFI calls are contained here.
//
// SAFETY (applies to all functions in this module):
// Each function wraps a single libc FFI call. The safety invariants are:
// - CStr pointers come from Rust CStr/CString types (guaranteed null-terminated, valid UTF-8 or
// lossy).
// - RawFd values are valid open file descriptors (or AT_FDCWD), enforced by callers.
// - Output structs (stat, statx, statvfs, statfs) are zero-initialized before the syscall.
// - Return values are checked; errno is captured via FsError::last() on failure.
//
// C++: call sites pass a std::string_view of raw bytes instead of &CStr. Each
// path is copied into a std::string (null-terminated since C++11) and handed to
// the `*at` call as path.c_str(): the same syscall, the same arguments, the same
// errno. One difference is recorded here because it is observable: Rust's
// CString::new() rejects a path that contains a NUL byte with EINVAL before the
// syscall, while c_str() would truncate at that byte. Call sites that must keep
// that rejection ask src/error's cstr()/cstr_bytes() first, as the Rust code
// does for its CString arguments; this translation does not silently change a
// name into a different existing name.

#include "sys/fs.hpp"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <sys/syscall.h>

namespace ovl::sys {

// Return a zero-initialized libc::stat.
struct ::stat zeroed_stat() {
    struct ::stat st{};
    return st;
}

std::expected<Stat, FsError> fstat(int fd) {
    struct ::stat st{};
    int ret = ::fstat(fd, &st);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return st;
    }
}

std::expected<Stat, FsError> fstatat(int dirfd, std::string_view path, int flags) {
    struct ::stat st{};
    int ret = ::fstatat(dirfd, std::string(path).c_str(), &st, flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return st;
    }
}

std::expected<struct statvfs, FsError> fstatvfs(int fd) {
    struct statvfs svfs{};
    int ret = ::fstatvfs(fd, &svfs);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return svfs;
    }
}

std::expected<struct statfs, FsError> statfs(std::string_view path) {
    struct statfs sfs{};
    int ret = ::statfs(std::string(path).c_str(), &sfs);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return sfs;
    }
}

std::expected<struct statvfs, FsError> statvfs(std::string_view path) {
    struct statvfs svfs{};
    int ret = ::statvfs(std::string(path).c_str(), &svfs);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return svfs;
    }
}

std::expected<struct statx, FsError> statx(int dirfd, std::string_view path, int flags,
                                           uint32_t mask) {
    struct statx stx{};
    // Issued through syscall(2), as the Rust upstream does on bionic (commit 0372c3b, "Adapt
    // fuse-overlayfs for Android bionic libc"): bionic has the struct and the syscall number
    // but no statx() wrapper on the API levels this daemon supports. On glibc the wrapper is
    // the same syscall with the same arguments and the same errno, so one spelling serves both.
    int ret =
        static_cast<int>(::syscall(SYS_statx, dirfd, std::string(path).c_str(), flags, mask, &stx));
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return stx;
    }
}

std::expected<void, FsError> fchown(int fd, uint32_t uid, uint32_t gid) {
    int ret = ::fchown(fd, uid, gid);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> fchownat(int dirfd, std::string_view path, uint32_t uid, uint32_t gid,
                                      int flags) {
    int ret = ::fchownat(dirfd, std::string(path).c_str(), uid, gid, flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> fchmod(int fd, uint32_t mode) {
    int ret = ::fchmod(fd, mode);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> fchmodat(int dirfd, std::string_view path, uint32_t mode, int flags) {
    int ret = ::fchmodat(dirfd, std::string(path).c_str(), mode, flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> futimens(int fd, const std::array<struct timespec, 2> &times) {
    int ret = ::futimens(fd, times.data());
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> utimensat(int dirfd, std::string_view path,
                                       const std::array<struct timespec, 2> &times, int flags) {
    int ret = ::utimensat(dirfd, std::string(path).c_str(), times.data(), flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> mkdirat(int dirfd, std::string_view path, uint32_t mode) {
    int ret = ::mkdirat(dirfd, std::string(path).c_str(), mode);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> mknodat(int dirfd, std::string_view path, uint32_t mode,
                                     uint64_t dev) {
    int ret = ::mknodat(dirfd, std::string(path).c_str(), mode, dev);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> unlinkat(int dirfd, std::string_view path, int flags) {
    int ret = ::unlinkat(dirfd, std::string(path).c_str(), flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> linkat(int olddirfd, std::string_view oldpath, int newdirfd,
                                    std::string_view newpath, int flags) {
    int ret = ::linkat(olddirfd, std::string(oldpath).c_str(), newdirfd,
                       std::string(newpath).c_str(), flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> symlinkat(std::string_view target, int dirfd,
                                       std::string_view linkpath) {
    int ret = ::symlinkat(std::string(target).c_str(), dirfd, std::string(linkpath).c_str());
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<std::string, FsError> readlinkat(int dirfd, std::string_view path) {
    std::string buf(PATH_MAX, '\0');
    ssize_t ret = ::readlinkat(dirfd, std::string(path).c_str(), buf.data(), buf.size());
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        buf.resize(static_cast<size_t>(ret));
        return buf;
    }
}

std::expected<void, FsError> renameat(int olddirfd, std::string_view oldpath, int newdirfd,
                                      std::string_view newpath) {
    int ret =
        ::renameat(olddirfd, std::string(oldpath).c_str(), newdirfd, std::string(newpath).c_str());
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> renameat2(int olddirfd, std::string_view oldpath, int newdirfd,
                                       std::string_view newpath, uint32_t flags) {
    // Rust issues this through SYS_renameat2 because the libc wrapper may be absent, and it is
    // absent from bionic below API 30: the syscall is used directly on every libc (glibc's
    // renameat2() is the same syscall with the same arguments and the same errno).
    long ret = ::syscall(SYS_renameat2, olddirfd, std::string(oldpath).c_str(), newdirfd,
                         std::string(newpath).c_str(), flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> fallocate(int fd, int mode, int64_t offset, int64_t len) {
    int ret = ::fallocate(fd, mode, offset, len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

// An open-file-description lock (fcntl F_OFD_SETLK, never waiting) of
// type L_TYPE (F_WRLCK, F_RDLCK or F_UNLCK) over the whole file FD.
std::expected<void, FsError> ofd_setlk(int fd, int l_type) {
    struct ::flock fl{};
    fl.l_type = static_cast<short>(l_type);
    fl.l_whence = static_cast<short>(SEEK_SET);
    int ret = ::fcntl(fd, F_OFD_SETLK, &fl);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<void, FsError> truncate(std::string_view path, int64_t length) {
    int ret = ::truncate(std::string(path).c_str(), length);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    } else {
        return {};
    }
}

std::expected<std::string, FsError> realpath(std::string_view path) {
    char *real = ::realpath(std::string(path).c_str(), nullptr);
    if (real == nullptr) {
        return std::unexpected(FsError::last());
    }
    // Rust: CStr::from_ptr(real).to_string_lossy().into_owned(), then libc::free.
    std::string resolved(real);
    std::free(real);
    return resolved;
}

} // namespace ovl::sys
