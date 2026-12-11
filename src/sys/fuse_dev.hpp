// SPDX-License-Identifier: GPL-2.0-or-later
//
// Raw /dev/fuse syscalls: read(2), writev(2), open(2) of the device and the
// FUSE_DEV_IOC_* ioctls. This header is the ONLY place in the tree that talks
// to the fuse kernel device; src/fuse/{dev_fuse,channel,passthrough,notify}.cpp
// call it instead of libc, as AGENTS.md requires ("No syscalls outside
// src/sys/").
//
// Source: fuser 0.17 ll/ioctl.rs (the ioctl wrappers of nix's
// ioctl_read!/ioctl_write_ptr! — the same _IOW/_IOR encodings, same
// FUSE_DEV_IOC_MAGIC 229), session.rs MAX_WRITE_SIZE, mnt/fuse_pure.rs (the
// mount helper keeps only RESET_REF_ITER: none needed).
//
// SAFETY (applies to all functions): each wraps one libc call with a valid fd
// and a buffer the caller owns; every failure is returned as the errno, never
// thrown.

#pragma once

#include <sys/uio.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "error.hpp"

namespace ovl::sys {

// fuser dev_fuse.rs: DevFuse::PATH, "/dev/fuse".
inline constexpr const char *DEV_FUSE_PATH = "/dev/fuse";

// Rust io::IoSlice is a thin wrapper around exactly this type, and it is what
// writev takes, so the port uses struct iovec directly instead of inventing a
// parallel slice type (<sys/uio.h>, a system header: allowed everywhere,
// PLAN.md section 3). The Rust code builds replies and notifications as a list
// of slices that writev sends in one atomic call (channel.rs: "writev is
// atomic, so do not need to check how many bytes are written"), so the wrapper
// takes the list, not a concatenated copy.

// fuser ioctl.rs: fuse_backing_map, the ioctl payload of
// FUSE_DEV_IOC_BACKING_OPEN. C++ deviation: `fd` is int32_t like the kernel's
// struct (linux/fuse.h fuse_backing_map: `__s32 fd`), fuser declares u32; same
// size, same _IOW encoding.
struct FuseBackingMap {
    int32_t fd = -1;
    uint32_t flags = 0;
    uint64_t padding = 0;
};

// fuser session.rs 54: MAX_WRITE_SIZE, 16 MiB ("The max size of write requests
// from the kernel. The absolute minimum is 4k, FUSE recommends at least 128k,
// max 16M").
inline constexpr size_t MAX_WRITE_SIZE = 16 * 1024 * 1024;

// ---- plain I/O on the device ----

// Rust: OpenOptions::new().read(true).write(true).open(DevFuse::PATH) (dev_fuse.rs
// DevFuse::open; also channel.rs clone_fd's new_dev). The descriptor is
// close-on-exec: Rust opens it with O_CLOEXEC (std sets it atomically).
int dev_fuse_open() noexcept;

// Rust nix::unistd::read(&self.0, buffer) (channel.rs Channel::receive).
// Returns the byte count; 0 means the connection was closed by the kernel (for
// a fuse device: the filesystem was unmounted).
std::expected<size_t, FsError> dev_fuse_read(int fd, uint8_t *buf, size_t len) noexcept;

// Rust nix::sys::uio::writev(&self.0, bufs) (channel.rs ChannelSender::send).
// writev on /dev/fuse is atomic per request; a short write is a protocol
// error the caller reports, never retried here.
std::expected<void, FsError> dev_fuse_writev(int fd, std::span<const struct iovec> bufs) noexcept;

// Rust fcntl(fd, F_GETFL) & O_ACCMODE (the check of mnt/fuse_pure.rs, kept for
// the clone path: the ioctl needs the device opened read-write).
std::expected<int, FsError> fcntl_getfl(int fd) noexcept;

// Rust: F_DUPFD_CLOEXEC duplicate (main.rs keeps its own copy of the device fd).
std::expected<int, FsError> dup_fd_cloexec(int fd) noexcept;

// Rust lib.rs 389: `page_size::get()`, the system page size. "Returns the
// number of bytes in a page" -- getpagesize(2), which cannot fail on Linux;
// a non-positive answer (never observed) is reported as 4096.
uint32_t page_size() noexcept;

// ---- FUSE_DEV_IOC_* (fuser ll/ioctl.rs) ----

// FUSE_DEV_IOC_MAGIC = 229, and the ioctl numbers 0/1/2 (ioctl.rs 8-12).
inline constexpr unsigned FUSE_DEV_IOC = 229;

// ioctl_read!(fuse_dev_ioc_clone, 229, 0, u32): on NEW_FD, with *SOURCE_FD the
// device descriptor of the connection to clone; returns the new connection
// descriptor (the ioctl writes it through the pointer). fuser channel.rs
// Channel::clone_fd: "This creates a new fd that can read FUSE requests
// independently, enabling true parallel request processing. The kernel
// distributes requests across all cloned fds."
std::expected<int, FsError> fuse_dev_ioc_clone(int new_fd, int source_fd) noexcept;

// ioctl_write_ptr!(fuse_dev_ioc_backing_open, 229, 1, fuse_backing_map): on the
// session's device fd, with MAP describing the backing file; the POSITIVE
// return value IS the backing id (nix returns it as the raw c_long result;
// only a negative result is an error).
std::expected<int, FsError> fuse_dev_ioc_backing_open(int fd, const FuseBackingMap &map) noexcept;

// ioctl_write_ptr!(fuse_dev_ioc_backing_close, 229, 2, u32): on the same device
// fd, with the backing id.
std::expected<void, FsError> fuse_dev_ioc_backing_close(int fd, uint32_t backing_id) noexcept;

// The _IOW encoding nix computes (ioctl_write_ptr!):
// _IOC(_IOC_WRITE, type, nr, sizeof(size)). Exposed so the unit test checks the
// numbers against <sys/ioctl.h>'s _IOW and the kernel's fuse.h.
unsigned long fuse_ioc_write(unsigned type, unsigned nr, unsigned long size) noexcept;
// The _IOR encoding (ioctl_read!).
unsigned long fuse_ioc_read(unsigned type, unsigned nr, unsigned long size) noexcept;

} // namespace ovl::sys
