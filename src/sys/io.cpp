// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for I/O syscalls.
// All unsafe libc FFI calls are contained here.
//
// SAFETY (applies to all functions): Each wraps a single libc FFI call with
// valid fd arguments and Rust-managed buffers. Return values are checked.

#include "sys/io.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <string>

#include "error.hpp"
#include "sys/mod.hpp"

namespace ovl::sys {

// Safe wrapper for libc::pread.
std::expected<size_t, FsError> pread(int fd, uint8_t *buf, size_t len, int64_t offset) {
    ssize_t ret = ::pread(fd, buf, len, static_cast<off_t>(offset));
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Safe wrapper for libc::pwrite.
std::expected<size_t, FsError> pwrite(int fd, const uint8_t *buf, size_t len, int64_t offset) {
    ssize_t ret = ::pwrite(fd, buf, len, static_cast<off_t>(offset));
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Safe wrapper for libc::read.
std::expected<size_t, FsError> read(int fd, uint8_t *buf, size_t len) {
    ssize_t ret = ::read(fd, buf, len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Safe wrapper for libc::write.
std::expected<size_t, FsError> write(int fd, const uint8_t *buf, size_t len) {
    ssize_t ret = ::write(fd, buf, len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Safe wrapper for libc::sendfile.
std::expected<size_t, FsError> sendfile(int out_fd, int in_fd, off_t *offset, size_t count) {
    ssize_t ret = ::sendfile(out_fd, in_fd, offset, count);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Safe wrapper for libc::copy_file_range.
std::expected<size_t, FsError> copy_file_range(int fd_in, int64_t *off_in, int fd_out,
                                               int64_t *off_out, size_t len) {
    // C++: int64_t and off_t are the same 64-bit type on this target; the cast
    // keeps the wrapper compiling if off_t ever differs. Issued through syscall(2) because
    // bionic has no copy_file_range() wrapper below API 30 -- the Rust upstream makes the same
    // call through libc::syscall(SYS_copy_file_range) there (commit 0372c3b) -- and because
    // glibc's wrapper is that syscall with these arguments.
    auto ret = ::syscall(SYS_copy_file_range, fd_in, reinterpret_cast<off_t *>(off_in), fd_out,
                         reinterpret_cast<off_t *>(off_out), len, 0);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Safe wrapper for libc::fsync.
std::expected<void, FsError> fsync(int fd) {
    int ret = ::fsync(fd);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

int access_mode(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : flags & O_ACCMODE;
}

// Safe wrapper for syncfs(2). Through syscall(2): bionic has no wrapper below API 28.
std::expected<void, FsError> syncfs(int fd) {
    if (::syscall(SYS_syncfs, fd) < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

// Safe wrapper for libc::fdatasync.
std::expected<void, FsError> fdatasync(int fd) {
    int ret = ::fdatasync(fd);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

// Safe wrapper for libc::ftruncate.
std::expected<void, FsError> ftruncate(int fd, int64_t length) {
    int ret = ::ftruncate(fd, static_cast<off_t>(length));
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

// Safe wrapper for libc::lseek.
std::expected<int64_t, FsError> lseek(int fd, int64_t offset, int whence) {
    off_t ret = ::lseek(fd, static_cast<off_t>(offset), whence);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<int64_t>(ret);
}

// Safe wrapper for FICLONE ioctl.
std::expected<void, FsError> ficlone(int dest_fd, int src_fd) {
    int ret = ::ioctl(dest_fd, 0x40049409UL, src_fd);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

// Safe wrapper for ioctl with a c_long in/out parameter (e.g. FS_IOC_GETFLAGS/SETFLAGS).
// Returns the value on success; on failure returns FsError.
std::expected<void, FsError> ioctl_long(int fd, unsigned long cmd, long *val) {
    int ret = ::ioctl(fd, cmd, val);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

// Whether the FUSE connection behind the /dev/fuse descriptor FD has ended
// (the kernel reports POLLERR once the filesystem was unmounted or the
// connection aborted), checked without waiting.
bool fuse_connection_gone(int fd) {
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = 0;
    pfd.revents = 0;
    for (;;) {
        int ret = ::poll(&pfd, 1, 0);
        if (ret < 0 && errno == EINTR) {
            continue;
        }
        return ret == 1 && (pfd.revents & (POLLERR | POLLNVAL)) != 0;
    }
}

// C++: not in sys/io.rs. trash.cpp needs std::fs::File::open(dir).sync_all()
// (open O_RDONLY|O_CLOEXEC, fsync, close), which is one syscall wrapper short
// of what io.rs offers; owner sysb asked by message, PLAN section 5 lets the
// owner of a sys file add the wrapper another owner asks for. File::open uses
// O_CLOEXEC and no O_DIRECTORY, so this matches Rust for both files and
// directories.
std::expected<void, FsError> sync_dir(std::string_view path) {
    std::string c_path(path);
    int fd = ::open(c_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(FsError::last());
    }
    UniqueFd owned(fd);
    return fsync(owned.as_raw_fd());
}

} // namespace ovl::sys
