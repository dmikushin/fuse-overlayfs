// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 dev_fuse.rs.
//
// "A newtype for `File` that represents the `/dev/fuse` device."
//
// The Rust type is `DevFuse(pub(crate) File)` — owning, shared as Arc<DevFuse>
// by the channel, every sender cloned from it and every BackingId (Weak).
// C++: move-only, held through std::shared_ptr<const DevFuse>; the fd closes
// on destruction (Rust File's Drop). The libc open(2) lives in
// src/sys/fuse_dev.cpp (ovl::sys::dev_fuse_open).

#pragma once

#include <expected>
#include <string_view>

#include "error.hpp"
#include "sys/fuse_dev.hpp"

namespace ovl::fuse {

// fuser session.rs 54: MAX_WRITE_SIZE, "The max size of write requests from
// the kernel. The absolute minimum is 4k, FUSE recommends at least 128k, max
// 16M." The value lives in sys/fuse_dev.hpp, next to the read wrapper whose
// buffer is sized from it; this alias keeps fuser's path (session.MAX_WRITE_SIZE, i.e.
// ovl::fuse::MAX_WRITE_SIZE).
using ovl::sys::MAX_WRITE_SIZE;

class DevFuse {
public:
    // fuser: DevFuse::PATH (dev_fuse.rs 29), "/dev/fuse"; the text
    // fuse_pure.rs 395 puts in "{} not found. Try 'modprobe fuse'". The value
    // is ovl::sys::DEV_FUSE_PATH.
    static constexpr const char *PATH = "/dev/fuse";

    // Rust: DevFuse(File). The fd is owned from here on; FD < 0 is the empty
    // state of a moved-from value.
    explicit DevFuse(int fd) noexcept : fd_(fd) {}
    DevFuse(DevFuse &&other) noexcept : fd_(other.release()) {}
    DevFuse &operator=(DevFuse &&other) noexcept;
    DevFuse(const DevFuse &) = delete;
    DevFuse &operator=(const DevFuse &) = delete;
    // Rust File's Drop: close(2).
    ~DevFuse();

    // Rust: AsFd / AsRawFd (dev_fuse.rs 14-26).
    int as_fd() const noexcept { return fd_; }
    int as_raw_fd() const noexcept { return fd_; }
    bool is_valid() const noexcept { return fd_ >= 0; }

    // fuser: DevFuse::open() -> io::Result<Self>: OpenOptions::new()
    // .read(true).write(true).open(Self::PATH). Err: the errno of open(2).
    // C++ deviation: the name `open` for a static factory next to POSIX
    // ::open reads as a member call at a glance and collides with nothing
    // else in the tree; mnt (fuse_pure.rs 391) calls DevFuse::open().
    static std::expected<DevFuse, FsError> open();

private:
    int release() noexcept {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }
    int fd_ = -1;
};

} // namespace ovl::fuse
