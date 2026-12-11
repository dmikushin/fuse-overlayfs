// SPDX-License-Identifier: GPL-2.0-or-later
//
// Raw /dev/fuse syscalls. All unsafe libc FFI of the FUSE session lives here.
//
// SAFETY (applies to all functions): Each wraps a single libc call with valid
// fd arguments and a caller-owned buffer. Return values are checked; a failure
// becomes the errno, never an exception.

#include "sys/fuse_dev.hpp"

#include <climits> // IOV_MAX
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace ovl::sys {

namespace {

// _IOC of <asm-generic/ioctl.h>: dir (2 bits) << 30, size << 16, type << 8, nr.
// Spelled out because nix's ioctl_read!/ioctl_write_ptr! macros are what fuser
// compiles to, and <sys/ioctl.h> exposes only the _IOW/_IOR macros, not the
// direction constants with stable names.
constexpr unsigned IOC_NRBITS = 8;
constexpr unsigned IOC_TYPEBITS = 8;
constexpr unsigned IOC_SIZEBITS = 14;
constexpr unsigned IOC_NRSHIFT = 0;
constexpr unsigned IOC_TYPESHIFT = IOC_NRSHIFT + IOC_NRBITS;
constexpr unsigned IOC_SIZESHIFT = IOC_TYPESHIFT + IOC_TYPEBITS;
constexpr unsigned IOC_DIRSHIFT = IOC_SIZESHIFT + IOC_SIZEBITS;
constexpr unsigned IOC_WRITE = 1;
constexpr unsigned IOC_READ = 2;

} // namespace

// _IOW: the encoding of nix ioctl_write_ptr!(name, type, nr, T) and
// ioctl_read!/ioctl_readwrite!'s read half. Static asserts against the kernel
// ABI are in the unit test (fuse_dev_test.cpp).
unsigned long fuse_ioc_write(unsigned type, unsigned nr, unsigned long size) noexcept {
    return (static_cast<unsigned long>(IOC_WRITE) << IOC_DIRSHIFT) |
           (static_cast<unsigned long>(type) << IOC_TYPESHIFT) |
           (static_cast<unsigned long>(nr) << IOC_NRSHIFT) | (size << IOC_SIZESHIFT);
}

unsigned long fuse_ioc_read(unsigned type, unsigned nr, unsigned long size) noexcept {
    return (static_cast<unsigned long>(IOC_READ) << IOC_DIRSHIFT) |
           (static_cast<unsigned long>(type) << IOC_TYPESHIFT) |
           (static_cast<unsigned long>(nr) << IOC_NRSHIFT) | (size << IOC_SIZESHIFT);
}

// Rust: OpenOptions::new().read(true).write(true).open("/dev/fuse")
// (dev_fuse.rs DevFuse::open). std adds O_CLOEXEC to every File it opens.
int dev_fuse_open() noexcept { return ::open(DEV_FUSE_PATH, O_RDWR | O_CLOEXEC); }

// Rust nix::unistd::read(&self.0, buffer): the bare read(2), no retry — the
// retrying policy is fuser's Channel::receive_retrying, in the caller.
std::expected<size_t, FsError> dev_fuse_read(int fd, uint8_t *buf, size_t len) noexcept {
    const ssize_t ret = ::read(fd, buf, len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

// Rust nix::sys::uio::writev(&self.0, bufs).
std::expected<void, FsError> dev_fuse_writev(int fd, std::span<const struct iovec> bufs) noexcept {
    // C++ deviation: the slice list is passed straight to writev instead of
    // nix building its own Vec<iovec> from it: struct iovec is what nix wraps,
    // so nothing is copied. writev itself rejects more than IOV_MAX elements
    // with EINVAL, which the caller reports as fuser's "Failed to send FUSE
    // reply: {err}".
    if (bufs.size() > static_cast<size_t>(IOV_MAX)) {
        return std::unexpected(FsError::from_errno(EINVAL));
    }
    const ssize_t ret = ::writev(fd, bufs.data(), static_cast<int>(bufs.size()));
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    // fuser: debug_assert_eq!(bufs.iter().map(|b| b.len()).sum::<usize>(), rc)
    // — a partial write is not an error at the libc level, and in a product
    // build fuser ignores it ("writev is atomic, so do not need to check how
    // many bytes are written"), so no check here either.
    return {};
}

std::expected<int, FsError> fcntl_getfl(int fd) noexcept {
    const int ret = ::fcntl(fd, F_GETFL);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return ret;
}

// Rust: the daemon's own duplicate of the device fd (main.rs keeps one to see
// whether the kernel ended the connection). F_DUPFD_CLOEXEC, min fd 3, as
// FcntlArg::F_DUPFD_CLOEXEC.
std::expected<int, FsError> dup_fd_cloexec(int fd) noexcept {
    const int ret = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return ret;
}

// Rust lib.rs 389: page_size::get().
uint32_t page_size() noexcept {
    const long page = ::getpagesize();
    return page > 0 ? static_cast<uint32_t>(page) : 4096u;
}

std::expected<int, FsError> fuse_dev_ioc_clone(int new_fd, int source_fd) noexcept {
    unsigned int source = static_cast<unsigned int>(source_fd);
    const int ret = ::ioctl(new_fd, fuse_ioc_read(FUSE_DEV_IOC, 0, sizeof(source)), &source);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<int>(source);
}

std::expected<int, FsError> fuse_dev_ioc_backing_open(int fd, const FuseBackingMap &map) noexcept {
    const int ret = ::ioctl(fd, fuse_ioc_write(FUSE_DEV_IOC, 1, sizeof(FuseBackingMap)),
                            const_cast<FuseBackingMap *>(&map));
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    // The kernel returns the new backing id as the ioctl result
    // (linux fs/fuse/dev.c fuse_dev_do_ioctl: ret = backing->id).
    return ret;
}

std::expected<void, FsError> fuse_dev_ioc_backing_close(int fd, uint32_t backing_id) noexcept {
    const int ret = ::ioctl(fd, fuse_ioc_write(FUSE_DEV_IOC, 2, sizeof(backing_id)), &backing_id);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

} // namespace ovl::sys
