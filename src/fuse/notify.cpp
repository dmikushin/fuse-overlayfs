// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 notify.rs. Function by function in the Rust order.

#include "fuse/notify.hpp"

#include <cerrno>

namespace ovl::fuse {

// fuser notify.rs 28-33: impl Debug for PollNotifier.
std::string poll_notifier_debug(const PollNotifier &pn) {
    return "PollHandle(" + std::to_string(pn.handle().v) + ")";
}

// fuser: PollNotifier::notify(self): `self.notifier.poll(self.handle)` -- the
// notifier it holds is a Notifier (notify.rs 30-31), not the channel.
std::expected<void, FsError> PollNotifier::notify() const { return notifier_.poll(handle_.v); }

// fuser: Notifier::poll(kh): Notification::new_poll(kh), FUSE_POLL.
std::expected<void, FsError> Notifier::poll(uint64_t kh) const {
    const ll::Notification notification = ll::Notification::new_poll(ll::PollHandle(kh));
    return send_notification(notification, abi::FuseNotifyCode::FUSE_POLL);
}

// fuser: Notifier::send(code, notification):
// notification.with_iovec(code, |iov| self.0.send(iov)).
std::expected<void, FsError> Notifier::send_notification(const ll::Notification &notification,
                                                         abi::FuseNotifyCode code) const {
    // ll::Notification::with_iovec returns std::expected<T, int>: the int is
    // EOVERFLOW where fuser's with_iovec returns TryFromIntError, which the
    // inner Result carries as Err before the send happens.
    auto sent = notification.with_iovec(
        code, [this](std::span<const struct iovec> slices) -> std::expected<void, FsError> {
            return sender_.send(slices);
        });
    if (!sent.has_value()) {
        return std::unexpected(FsError::from_errno(sent.error()));
    }
    return *sent;
}

// fuser: Notifier::send_inval(code, notification).
std::expected<void, FsError> Notifier::send_inval(const ll::Notification &notification,
                                                  abi::FuseNotifyCode code) const {
    std::expected<void, FsError> sent = send_notification(notification, code);
    if (!sent.has_value()) {
        // "ENOENT is harmless for an invalidation (the kernel may have already
        // dropped the cached entry on its own anyway), so ignore it.": fuser
        // tests io::ErrorKind::NotFound, which covers ENOENT and ENODATA;
        // this device answers ENODATA (61) for a name or inode the kernel does
        // not know.
        if (sent.error().err == ENOENT || sent.error().err == ENODATA) {
            return {};
        }
    }
    return sent;
}

// fuser: Notifier::inval_entry(parent, name).
std::expected<void, FsError> Notifier::inval_entry(ll::INodeNo parent,
                                                   std::string_view name) const {
    auto notification = ll::Notification::new_inval_entry(parent, name);
    if (!notification.has_value()) {
        // map_err(Self::too_big_err): a name that does not fit u32; the errno
        // is EINVAL's domain only as "cannot encode", never conflated with
        // ENOENT/ENODATA of the send.
        return std::unexpected(FsError::from_errno(notification.error()));
    }
    return send_inval(*notification, abi::FuseNotifyCode::FUSE_NOTIFY_INVAL_ENTRY);
}

// fuser: Notifier::inval_inode(ino, offset, len).
std::expected<void, FsError> Notifier::inval_inode(ll::INodeNo ino, int64_t offset,
                                                   int64_t len) const {
    const ll::Notification notification = ll::Notification::new_inval_inode(ino, offset, len);
    return send_inval(notification, abi::FuseNotifyCode::FUSE_NOTIFY_INVAL_INODE);
}

// fuser: Notifier::store(ino, offset, data).
std::expected<void, FsError> Notifier::store(ll::INodeNo ino, uint64_t offset,
                                             std::string_view data) const {
    auto notification = ll::Notification::new_store(ino, offset, data);
    if (!notification.has_value()) {
        return std::unexpected(FsError::from_errno(notification.error()));
    }
    // "Not strictly an invalidate, but the inode we're operating on may have
    // been evicted anyway, so treat is as such"
    return send_inval(*notification, abi::FuseNotifyCode::FUSE_NOTIFY_STORE);
}

// fuser: Notifier::delete(parent, child, name).
std::expected<void, FsError> Notifier::delete_entry(ll::INodeNo parent, ll::INodeNo child,
                                                    std::string_view name) const {
    auto notification = ll::Notification::new_delete(parent, child, name);
    if (!notification.has_value()) {
        return std::unexpected(FsError::from_errno(notification.error()));
    }
    return send_inval(*notification, abi::FuseNotifyCode::FUSE_NOTIFY_DELETE);
}

} // namespace ovl::fuse
