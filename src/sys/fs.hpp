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
// C++: libc's `struct stat` here means the kernel layout (as with Rust's
// libc::stat, i.e. the same bytes the Rust code saw). Paths are byte views
// (std::string_view) passed straight to the `*at` syscalls.

#pragma once

// C++: glibc declares `int stat(const char*, struct stat*)` as well as the struct,
// so in C++ the structure type must always be spelled `struct stat` (or
// `struct ::stat`) to disambiguate it from the function.

#include <fcntl.h>
// C++: struct statx must come from <sys/stat.h> alone; adding <linux/stat.h>
// redefines it under musl (see the note in sys/statx.hpp).
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

// FsError lives in src/error.hpp (owner: leaf).
#include "error.hpp"

namespace ovl::sys {

// Return a zero-initialized libc::stat.
struct ::stat zeroed_stat();

// C++: `struct stat` is the type of the stat-like output of fstatat; statx
// results are returned as the kernel `struct statx` (see statx.hpp).
using Stat = struct ::stat;

std::expected<Stat, FsError> fstat(int fd);

std::expected<Stat, FsError> fstatat(int dirfd, std::string_view path, int flags);

std::expected<struct statvfs, FsError> fstatvfs(int fd);

std::expected<struct statfs, FsError> statfs(std::string_view path);

std::expected<struct statvfs, FsError> statvfs(std::string_view path);

std::expected<struct statx, FsError> statx(int dirfd, std::string_view path, int flags,
                                           uint32_t mask);

std::expected<void, FsError> fchown(int fd, uint32_t uid, uint32_t gid);

std::expected<void, FsError> fchownat(int dirfd, std::string_view path, uint32_t uid, uint32_t gid,
                                      int flags);

std::expected<void, FsError> fchmod(int fd, uint32_t mode);

std::expected<void, FsError> fchmodat(int dirfd, std::string_view path, uint32_t mode, int flags);

std::expected<void, FsError> futimens(int fd, const std::array<struct timespec, 2> &times);

std::expected<void, FsError> utimensat(int dirfd, std::string_view path,
                                       const std::array<struct timespec, 2> &times, int flags);

std::expected<void, FsError> mkdirat(int dirfd, std::string_view path, uint32_t mode);

std::expected<void, FsError> mknodat(int dirfd, std::string_view path, uint32_t mode, uint64_t dev);

std::expected<void, FsError> unlinkat(int dirfd, std::string_view path, int flags);

std::expected<void, FsError> linkat(int olddirfd, std::string_view oldpath, int newdirfd,
                                    std::string_view newpath, int flags);

std::expected<void, FsError> symlinkat(std::string_view target, int dirfd,
                                       std::string_view linkpath);

std::expected<std::string, FsError> readlinkat(int dirfd, std::string_view path);

std::expected<void, FsError> renameat(int olddirfd, std::string_view oldpath, int newdirfd,
                                      std::string_view newpath);

std::expected<void, FsError> renameat2(int olddirfd, std::string_view oldpath, int newdirfd,
                                       std::string_view newpath, uint32_t flags);

std::expected<void, FsError> fallocate(int fd, int mode, int64_t offset, int64_t len);

// An open-file-description lock (fcntl F_OFD_SETLK, never waiting) of
// type L_TYPE (F_WRLCK, F_RDLCK or F_UNLCK) over the whole file FD.
std::expected<void, FsError> ofd_setlk(int fd, int l_type);

std::expected<void, FsError> truncate(std::string_view path, int64_t length);

std::expected<std::string, FsError> realpath(std::string_view path);

} // namespace ovl::sys
