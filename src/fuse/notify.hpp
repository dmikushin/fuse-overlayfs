// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 notify.rs: Notifier, the handle an application uses to
// send notifications to the kernel (cache invalidation, poll wakeup, store),
// and PollNotifier.
//
// The notification payloads are ll/notify.rs (owner: llreply): fuser's
// `notification.with_iovec(code, |iov| sender.send(iov))` becomes
// `notification.with_iovec(code, f)` with f = ChannelSender::send, the same
// list of slices (struct iovec, the type Rust's IoSlice wraps).
//
// fuser's Notifier is a newtype over ChannelSender and therefore Clone; a C++
// copy shares the same /dev/fuse handle. Only inval_inode and inval_entry are
// used by fuse-overlayfs (overlay.rs 1195, 4092, 4139); poll, store and delete
// are ported for completeness, as fuser has them on the same type.
//
// PollHandle is fuser's `pub struct PollHandle(pub u64)` of notify.rs 13-14. It
// is defined ONCE, in fuse/poll_handle.hpp (ruling F2: session owns notify.rs),
// which this header includes; ll/request.hpp and ll/notify.hpp include the same
// file, so the ll layer and this one name one type.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

#include <sys/uio.h>

#include "error.hpp"
#include "fuse/channel.hpp"
#include "fuse/ll/mod.hpp"     // Ioslice, abi spelling used by ll/notify.hpp (owner: llreply)
#include "fuse/ll/notify.hpp"  // ll::Notification (owner: llreply)
#include "fuse/ll/request.hpp" // ll::INodeNo (owner: llreq1)
#include "fuse/poll_handle.hpp" // PollHandle (ruling F2)

// ll/mod.hpp declares `namespace abi = ::ovl::fuse::ll;` INSIDE ovl::fuse::ll,
// so the alias is ll::abi, not abi. Mirrored here at namespace scope, which is
// also where fuser puts its `use crate::ll::fuse_abi as abi;`. A namespace
// alias may be reopened with the same target, so this does not conflict.
namespace ovl::fuse {
namespace abi = ::ovl::fuse::ll;
}

namespace ovl::fuse {

// fuser notify.rs 50-130: `pub struct Notifier(ChannelSender)`.
class Notifier {
public:
    // fuser: Notifier::new(cs)
    explicit Notifier(ChannelSender cs) : sender_(std::move(cs)) {}
    Notifier() = default;
    Notifier(const Notifier &) = default;
    Notifier &operator=(const Notifier &) = default;

    // fuser: Notifier::poll(kh): "Notify poll clients of I/O readiness".
    // C++ deviation: the token is taken by value (see PollHandle above).
    std::expected<void, FsError> poll(uint64_t kh) const;

    // fuser: Notifier::inval_entry(parent, name): "Invalidate the kernel cache
    // for a given directory entry". Err: EINVAL (fuser's TryFromIntError "Data
    // too large") when the name does not fit, the writev's errno otherwise.
    std::expected<void, FsError> inval_entry(ll::INodeNo parent, std::string_view name) const;

    // fuser: Notifier::inval_inode(ino, offset, len): "Invalidate the kernel
    // cache for a given inode (metadata and data in the given range)".
    std::expected<void, FsError> inval_inode(ll::INodeNo ino, int64_t offset, int64_t len) const;

    // fuser: Notifier::store(ino, offset, data): "Update the kernel's cached
    // copy of a given inode's data".
    std::expected<void, FsError> store(ll::INodeNo ino, uint64_t offset,
                                       std::string_view data) const;

    // fuser: Notifier::delete(parent, child, name): "Invalidate the kernel
    // cache for a given directory entry and inform inotify watchers of a file
    // deletion."
    std::expected<void, FsError> delete_entry(ll::INodeNo parent, ll::INodeNo child,
                                              std::string_view name) const;

    // The /dev/fuse handle (ChannelSender) the notifier writes to.
    const ChannelSender &sender() const { return sender_; }

private:
    // fuser: Notifier::send_inval(code, notification): send, and ignore the
    // kernel's "no such entry" answer -- "ENOENT is harmless for an
    // invalidation (the kernel may have already dropped the cached entry on
    // its own anyway)". The kernel answers ENODATA (61) for an unknown
    // nodeid/name; fuser's io::ErrorKind::NotFound covers ENOENT and ENODATA
    // alike, and this device produces ENODATA, so both are swallowed.
    std::expected<void, FsError> send_inval(const ll::Notification &notification,
                                            abi::FuseNotifyCode code) const;

    // fuser: Notifier::send(code, notification):
    // notification.with_iovec(code, |iov| self.0.send(iov)).
    std::expected<void, FsError> send_notification(const ll::Notification &notification,
                                                   abi::FuseNotifyCode code) const;

    ChannelSender sender_;
};

// fuser notify.rs 17-47: PollNotifier, "A handle to a pending `poll()` request
// coupled with notifier reference." The Rust Debug impl prints
// `PollHandle(<v>)`, which poll_notifier_debug() renders.
class PollNotifier {
public:
    // fuser: PollNotifier::new(cs, PollHandle) --
    // `Self { handle: kh, notifier: Notifier::new(cs) }`.
    PollNotifier(ChannelSender cs, PollHandle kh) : handle_(kh), notifier_(std::move(cs)) {}
    PollNotifier(const PollNotifier &) = default;
    PollNotifier &operator=(const PollNotifier &) = default;

    // fuser: PollNotifier::handle
    PollHandle handle() const { return handle_; }
    // fuser: PollNotifier::notify(self): "Notify the kernel that the
    // associated file handle is ready to be polled."
    std::expected<void, FsError> notify() const;

private:
    PollHandle handle_;
    Notifier notifier_;
};

// fuser: impl Debug for PollNotifier -- f.debug_tuple("PollHandle")
// .field(&self.handle).finish()
std::string poll_notifier_debug(const PollNotifier &pn);

} // namespace ovl::fuse
