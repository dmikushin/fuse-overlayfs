// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 passthrough.rs.

#include "fuse/backing_id.hpp"

#include "log.hpp"
#include "sys/fuse_dev.hpp"

namespace ovl::fuse {

BackingId::BackingId(BackingId &&other) noexcept
    : channel_(std::move(other.channel_)), backing_id_(other.backing_id_), valid_(other.valid_) {
    other.valid_ = false;
    other.backing_id_ = 0;
}

BackingId &BackingId::operator=(BackingId &&other) noexcept {
    if (this != &other) {
        // The destructor's close, then take the other id (a move assignment;
        // placement new on `this` would be undefined behaviour).
        this->~BackingId();
        new (static_cast<void *>(this)) BackingId(std::move(other));
    }
    return *this;
}

// fuser passthrough.rs 54-68: Drop for BackingId
//
//     if let Some(ch) = self.channel.upgrade() {
//         if let Err(e) = fuse_dev_ioc_backing_close(ch.as_raw_fd(), &self.backing_id) {
//             error!("Failed to close backing fd: {e}");
//         }
//     }
//
// i.e. a closed channel (the session ended before this id) sends nothing.
BackingId::~BackingId() {
    if (!valid_) {
        return;
    }
    valid_ = false;
    std::shared_ptr<const DevFuse> channel = channel_.lock();
    if (channel) {
        if (auto closed = ovl::sys::fuse_dev_ioc_backing_close(channel->as_raw_fd(), backing_id_);
            !closed.has_value()) {
            // Rust `{}` on io::Error: "<strerror> (os error N)".
            LOG_ERROR("Failed to close backing fd: {}", closed.error().to_string());
        }
    }
}

// fuser passthrough.rs 38-52: BackingId::create(&Arc<DevFuse>, fd).
BackingId BackingId::make(std::shared_ptr<const DevFuse> channel, uint32_t backing_id) {
    BackingId backing(std::weak_ptr<const DevFuse>(std::move(channel)), backing_id);
    backing.valid_ = true;
    return backing;
}

std::expected<BackingId, FsError> BackingId::create(std::shared_ptr<const DevFuse> channel,
                                                    int fd) {
    const ovl::sys::FuseBackingMap map{
        static_cast<int32_t>(fd),
        0,
        0,
    };
    auto id = ovl::sys::fuse_dev_ioc_backing_open(channel->as_raw_fd(), map);
    if (!id.has_value()) {
        return std::unexpected(id.error());
    }
    // nix's ioctl_write_ptr! returns the raw c_long result, 0 meaning "no
    // value" and every positive value being the request's outcome; the kernel
    // (fs/fuse/dev.c fuse_dev_do_ioctl, FUSE_DEV_IOC_BACKING_OPEN) returns the
    // new backing id there. fuser: backing_id: id as u32.
    return make(std::move(channel), static_cast<uint32_t>(*id));
}

} // namespace ovl::fuse
