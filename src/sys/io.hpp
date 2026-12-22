// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for I/O syscalls.
// All unsafe libc FFI calls are contained here.
//
// SAFETY (applies to all functions): Each wraps a single libc FFI call with
// valid fd arguments and Rust-managed buffers. Return values are checked.

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <sys/types.h>

#include "error.hpp"

namespace ovl::sys {

/// Safe wrapper for libc::pread.
std::expected<size_t, FsError> pread(int fd, uint8_t *buf, size_t len, int64_t offset);
inline std::expected<size_t, FsError> pread(int fd, std::span<uint8_t> buf, int64_t offset) {
    return pread(fd, buf.data(), buf.size(), offset);
}

/// Safe wrapper for libc::pwrite.
std::expected<size_t, FsError> pwrite(int fd, const uint8_t *buf, size_t len, int64_t offset);
inline std::expected<size_t, FsError> pwrite(int fd, std::span<const uint8_t> buf, int64_t offset) {
    return pwrite(fd, buf.data(), buf.size(), offset);
}
inline std::expected<size_t, FsError> pwrite(int fd, std::string_view buf, int64_t offset) {
    return pwrite(fd, reinterpret_cast<const uint8_t *>(buf.data()), buf.size(), offset);
}

/// Safe wrapper for libc::read.
std::expected<size_t, FsError> read(int fd, uint8_t *buf, size_t len);
inline std::expected<size_t, FsError> read(int fd, std::span<uint8_t> buf) {
    return read(fd, buf.data(), buf.size());
}

/// Safe wrapper for libc::write.
std::expected<size_t, FsError> write(int fd, const uint8_t *buf, size_t len);
inline std::expected<size_t, FsError> write(int fd, std::span<const uint8_t> buf) {
    return write(fd, buf.data(), buf.size());
}
inline std::expected<size_t, FsError> write(int fd, std::string_view buf) {
    return write(fd, reinterpret_cast<const uint8_t *>(buf.data()), buf.size());
}

/// Safe wrapper for libc::sendfile.
std::expected<size_t, FsError> sendfile(int out_fd, int in_fd, off_t *offset, size_t count);

/// Safe wrapper for libc::copy_file_range.
std::expected<size_t, FsError> copy_file_range(int fd_in, int64_t *off_in, int fd_out,
                                               int64_t *off_out, size_t len);

/// Safe wrapper for libc::fsync.
std::expected<void, FsError> fsync(int fd);

/// The access mode FD was opened with (O_RDONLY, O_WRONLY, O_RDWR), -1 on failure.
int access_mode(int fd);

/// Safe wrapper for syncfs(2): the whole filesystem FD is on.
std::expected<void, FsError> syncfs(int fd);

/// Safe wrapper for libc::fdatasync.
std::expected<void, FsError> fdatasync(int fd);

/// Safe wrapper for libc::ftruncate.
std::expected<void, FsError> ftruncate(int fd, int64_t length);

/// Safe wrapper for libc::lseek.
std::expected<int64_t, FsError> lseek(int fd, int64_t offset, int whence);

/// Safe wrapper for FICLONE ioctl.
std::expected<void, FsError> ficlone(int dest_fd, int src_fd);

/// Safe wrapper for ioctl with a c_long in/out parameter (e.g. FS_IOC_GETFLAGS/SETFLAGS).
/// Returns the value on success; on failure returns FsError.
std::expected<void, FsError> ioctl_long(int fd, unsigned long cmd, long *val);

/// C++: not in sys/io.rs -- open the path O_RDONLY|O_CLOEXEC, fsync it, close
/// it. trash.cpp needs the std::fs::File::open(dir).sync_all() sequence of the
/// Rust trash code, and fsync is mine (owner sysb), so the wrapper lives here.
std::expected<void, FsError> sync_dir(std::string_view path);

/// Whether the FUSE connection behind the /dev/fuse descriptor FD has ended
/// (the kernel reports POLLERR once the filesystem was unmounted or the
/// connection aborted), checked without waiting.
bool fuse_connection_gone(int fd);

} // namespace ovl::sys
