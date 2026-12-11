// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 channel.rs.

#include "fuse/channel.hpp"

#include <cerrno>

namespace ovl::fuse {

// fuser: Channel::receive(buffer): nix::unistd::read(&self.0, buffer).
std::expected<size_t, FsError> Channel::receive(uint8_t *buffer, size_t len) const {
    if (!device_) {
        return std::unexpected(FsError::from_errno(EBADF));
    }
    return ovl::sys::dev_fuse_read(device_->as_fd(), buffer, len);
}

// fuser channel.rs 43-52: retry ENOENT ("Operation interrupted. According to
// FUSE, this is safe to retry."), EINTR ("Interrupted system call, retry.")
// and EAGAIN ("Explicitly instructed to try again."); everything else, and a
// read of 0 (the kernel closed the connection), is returned as is.
std::expected<size_t, FsError> Channel::receive_retrying(uint8_t *buffer, size_t len) const {
    for (;;) {
        auto result = receive(buffer, len);
        if (result.has_value()) {
            return result;
        }
        const int err = result.error().err;
        if (err == ENOENT || err == EINTR || err == EAGAIN) {
            continue;
        }
        return result;
    }
}

// fuser: Channel::sender(): ChannelSender(self.0.clone()).
ChannelSender Channel::sender() const { return ChannelSender(device_); }

// fuser channel.rs 76-98: Channel::clone_fd().
std::expected<Channel, FsError> Channel::clone_fd() const {
    if (!device_) {
        return std::unexpected(FsError::from_errno(EBADF));
    }
    auto new_dev = DevFuse::open();
    if (!new_dev.has_value()) {
        return std::unexpected(new_dev.error());
    }
    // fuser: fuse_dev_ioc_clone(new_dev.as_raw_fd(), &mut source_fd)?; the
    // ioctl's own result is rs (0 on success) and the kernel reports the new
    // connection descriptor through the pointer. On /dev/fuse the kernel does
    // NOT write the pointer (fs/fuse/dev.c fuse_dev_do_ioctl leaves arg
    // untouched for FUSE_DEV_IOC_CLONE: the cloned connection is the fd the
    // ioctl was issued on), so NEW_DEV is the clone and source_fd keeps the
    // value fuser passed. The descriptor the pointer names would be opened by
    // the ioctl in any other case, and the wrapper returns it.
    auto cloned = ovl::sys::fuse_dev_ioc_clone(new_dev->as_raw_fd(), device_->as_raw_fd());
    if (!cloned.has_value()) {
        return std::unexpected(cloned.error());
    }
    return Channel(std::make_shared<const DevFuse>(std::move(*new_dev)));
}

// fuser: ChannelSender::send(bufs): nix::sys::uio::writev(&self.0, bufs).
std::expected<void, FsError> ChannelSender::send(std::span<const IoSlice> bufs) const {
    if (!device_) {
        return std::unexpected(FsError::from_errno(EBADF));
    }
    return ovl::sys::dev_fuse_writev(device_->as_fd(), bufs);
}

// fuser: ChannelSender::open_backing(fd): BackingId::create(&self.0, fd).
std::expected<BackingId, FsError> ChannelSender::open_backing(int fd) const {
    if (!device_) {
        return std::unexpected(FsError::from_errno(EBADF));
    }
    return BackingId::create(device_, fd);
}

} // namespace ovl::fuse
