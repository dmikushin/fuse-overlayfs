// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 channel.rs.
//
// "A raw communication channel to the FUSE kernel driver" (Channel, a cloneable
// Arc<DevFuse>) and ChannelSender, the writable end a reply or a notification
// uses. Every loop thread gets its own Channel (the same device, or one cloned
// with FUSE_DEV_IOC_CLONE); writev is threadsafe, so the senders share one
// Arc<DevFuse>.
//
// C++: Channel and ChannelSender hold std::shared_ptr<const DevFuse> — Rust's
// Arc clone/Weak pair, so that a BackingId's weak reference can tell whether
// the device is still open. Errors are FsError (errno), fuser's io::Error.

#pragma once

#include <expected>
#include <memory>
#include <span>

#include "error.hpp"
#include "fuse/backing_id.hpp"
#include "fuse/dev_fuse.hpp"
#include "sys/fuse_dev.hpp"

namespace ovl::fuse {

// Rust io::IoSlice -- "A buffer type used with Write::write_vectored" -- is a
// wrapper around exactly struct iovec; the port names the underlying type, so
// callers (reply.rs, ll/notify.rs) build slices with `IoSlice{ptr, len}`.
using IoSlice = struct iovec;

// ll/mod.hpp (owner: llreply) declares its own `ll::Ioslice`; fuser has ONE
// IoSlice and ll/mod.rs's alias is the same type, so both names must denote
// one type. A second alias declaration of an identical alias is legal C++.
namespace ll {
using Ioslice = struct iovec;
} // namespace ll

class Channel;
class ChannelSender;

// fuser channel.rs 15-68: `pub(crate) struct Channel(Arc<DevFuse>)`.
class Channel {
public:
    // An empty Channel is the no-value state of a default-constructed
    // holder (a Session being assembled); as_fd() is -1 and receive() fails
    // EBADF rather than dereferencing null.
    Channel() = default;
    // fuser: Channel::new(device: Arc<DevFuse>)
    explicit Channel(std::shared_ptr<const DevFuse> device) : device_(std::move(device)) {}
    // Rust derives Clone.
    Channel(const Channel &) = default;
    Channel &operator=(const Channel &) = default;
    Channel(Channel &&) = default;
    Channel &operator=(Channel &&) = default;

    // Rust: AsFd for Channel (channel.rs 9-13).
    int as_fd() const { return device_ ? device_->as_fd() : -1; }

    // fuser: Channel::receive(&mut [u8]) -> nix::Result<usize>: one bare
    // read(2) (can block).
    std::expected<size_t, FsError> receive(uint8_t *buffer, size_t len) const;
    // fuser: Channel::receive_retrying(&mut [u8]): "retrying on errors that are
    // safe to retry (ENOENT, EINTR, EAGAIN)".
    std::expected<size_t, FsError> receive_retrying(uint8_t *buffer, size_t len) const;

    // fuser: Channel::sender(): "Since write/writev syscalls are threadsafe, we
    // can simply create a sender by using the same file and use it in other
    // threads."
    ChannelSender sender() const;

    // fuser: Channel::clone_fd(): open a new /dev/fuse and FUSE_DEV_IOC_CLONE
    // it onto this channel's fd. Err: the failed open or ioctl.
    std::expected<Channel, FsError> clone_fd() const;

    // The Arc<DevFuse> fuser's Channel wraps (Arc::clone); used where fuser
    // passes `&Arc<DevFuse>` (passthrough.rs BackingId::create, and
    // BackingId's Weak).
    const std::shared_ptr<const DevFuse> &device() const { return device_; }

private:
    std::shared_ptr<const DevFuse> device_;
};

// fuser channel.rs 70-98: `pub(crate) struct ChannelSender(Arc<DevFuse>)`,
// Clone + Debug.
class ChannelSender {
public:
    // fuser's ChannelSender only exists inside a Channel; the empty value here
    // is a C++ default (std::optional<ChannelSender> in the reply stack, and
    // Notifier's default construction); send()/open_backing() on it are a
    // caller bug and return EBADF instead of dereferencing null.
    ChannelSender() = default;
    explicit ChannelSender(std::shared_ptr<const DevFuse> device) : device_(std::move(device)) {}
    ChannelSender(const ChannelSender &) = default;
    ChannelSender &operator=(const ChannelSender &) = default;
    ChannelSender(ChannelSender &&) = default;
    ChannelSender &operator=(ChannelSender &&) = default;

    // fuser: ChannelSender::send(&[io::IoSlice]) -> io::Result<()>:
    // "writev is atomic, so do not need to check how many bytes are written.
    // libfuse does not do it either".
    std::expected<void, FsError> send(std::span<const IoSlice> bufs) const;

    // fuser: ChannelSender::open_backing(BorrowedFd) -> io::Result<BackingId>
    // (passthrough.rs BackingId::create).
    std::expected<BackingId, FsError> open_backing(int fd) const;

    int as_fd() const { return device_ ? device_->as_fd() : -1; }
    const std::shared_ptr<const DevFuse> &device() const { return device_; }
    bool is_valid() const { return device_ != nullptr; }

private:
    std::shared_ptr<const DevFuse> device_;
};

} // namespace ovl::fuse
