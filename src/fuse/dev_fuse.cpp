// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 dev_fuse.rs.

#include "fuse/dev_fuse.hpp"

#include <unistd.h>

#include "sys/fuse_dev.hpp"

namespace ovl::fuse {

DevFuse &DevFuse::operator=(DevFuse &&other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = other.release();
    }
    return *this;
}

// Rust File's Drop: close(2), whose result the kernel ignores and so do we.
DevFuse::~DevFuse() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

// fuser: DevFuse::open (dev_fuse.rs 28-34).
std::expected<DevFuse, FsError> DevFuse::open() {
    const int fd = ::ovl::sys::dev_fuse_open();
    if (fd < 0) {
        return std::unexpected(FsError::last());
    }
    return DevFuse(fd);
}

} // namespace ovl::fuse
