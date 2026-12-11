// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 src/reply.rs (implementation). Each reply method mirrors
// the Rust body function by function: it builds the ll::Response the Rust code
// builds and sends it through the reply's ReplyRaw, which writes the
// serialized bytes on the /dev/fuse channel (session's ChannelSender) through
// llreply's Response::with_iovec.

#include "fuse/reply.hpp"

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/uio.h>

#include "log.hpp"  // LOG_ERROR / LOG_WARN (leaf; fuser log::{error,warn})
#include "util.hpp" // io_error_display (leaf; fuser io::Error Display)

namespace ovl::fuse {

// The encoders live in ovl::fuse::ll (llreply, src/fuse/ll/reply.hpp); fuser's
// reply.rs imports them from ll, so the bodies below name them unqualified.
using ll::Attr;
using ll::DirEntList;
using ll::DirEntOffset;
using ll::DirEntPlusList;
using ll::DirEntry;
using ll::DirEntryPlus;
using ll::ResponseData;
using ll::ResponseEmpty;
using ll::ResponseErrno;
using ll::ResponseIoctl;
using ll::ResponseSlice;
using ll::ResponseStruct;
using ll::with_iovec;

namespace {

// The one iovec over a byte range, as fuser ReplyIoctl::ioctl does with
// `[IoSlice::new(data)]` (reply.rs 578-579).
struct iovec iovec_of(const void *buf, size_t len) {
    struct iovec iov;
    iov.iov_base = const_cast<void *>(buf);
    iov.iov_len = len;
    return iov;
}

} // namespace

// ---------------------------------------------------------------------------
// ReplySender (reply.rs 47-90)
// ---------------------------------------------------------------------------

void ReplySender::SyncSignal::send() {
    // fuser: SyncSender::send(()) (reply.rs 56-57): hand the value over.
    sent.store(true, std::memory_order_release);
}

void ReplySender::SyncSignal::recv() {
    // fuser: Receiver::recv(): block until a value is available. Spin with a
    // yield, because the signal is one bit and only used by tests.
    while (!sent.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

std::expected<void, int>
ReplySender::AssertSender::send(std::span<const struct ::iovec> data) const {
    // fuser: AssertSender::send (reply.rs 82-89):
    //   let mut v = vec![]; for x in data { v.extend_from_slice(x); }
    //   assert_eq!(self.expected, v);
    if (!box) {
        return {};
    }
    box->received.clear();
    for (const struct ::iovec &x : data) {
        const char *p = static_cast<const char *>(x.iov_base);
        box->received.append(p, x.iov_len);
    }
    box->called = true;
    ++box->sends;
    box->matched = (box->received == box->expected);
    if (!box->matched) {
        return std::unexpected(EIO);
    }
    return {};
}

std::expected<void, int> ReplySender::send(std::span<const struct ::iovec> data) const {
    // fuser: ReplySender::send (reply.rs 49-59).
    switch (kind_) {
    case Kind::Channel: {
        auto r = channel_->send(data);
        if (!r)
            return std::unexpected(r.error().err);
        return {};
    }
    case Kind::Assert:
        return assert_.send(data);
    case Kind::Sync:
        sync_->send();
        return {};
    }
    return {}; // unreachable; every Kind is handled above. No abort (AGENTS.md).
}

std::expected<BackingId, FsError> ReplySender::open_backing(int fd) const {
    // fuser: ReplySender::open_backing (reply.rs 63-71). The error stays an
    // FsError (fuser's io::Error), because its Display is what the caller logs.
    switch (kind_) {
    case Kind::Channel: {
        if (!channel_.has_value()) {
            return std::unexpected(FsError::from_errno(EBADF));
        }
        auto r = channel_->open_backing(fd);
        if (!r) {
            return std::unexpected(r.error());
        }
        return std::move(*r);
    }
    case Kind::Assert:
    case Kind::Sync:
        // fuser: unreachable!() for the test senders; never abort here.
        return std::unexpected(FsError::from_errno(ENOTSUP));
    }
    return std::unexpected(FsError::from_errno(ENOTSUP));
}

// ---------------------------------------------------------------------------
// ReplyRaw (reply.rs 118-149)
// ---------------------------------------------------------------------------

void ReplyRaw::log_send_error(int err) {
    // fuser: error!("Failed to send FUSE reply: {err}") (reply.rs 126).
    LOG_ERROR("Failed to send FUSE reply: {}", io_error_display(err));
}

ReplyRaw::~ReplyRaw() {
    // fuser: ReplyRaw::drop (reply.rs 139-149):
    //   if self.sender.is_some() { warn!("Reply not sent for operation {},
    //   replying with I/O error", self.unique.0);
    //   self.send_ll_mut(&ll::ResponseErrno(ll::Errno::EIO)); }
    if (sender_.has_value()) {
        LOG_WARN("Reply not sent for operation {}, replying with I/O error", unique_);
        send_ll_mut(ResponseErrno(ll::Errno::EIO_));
    }
}

void ReplyRaw::error(ll::Errno err) {
    // fuser: self.send_ll(&ll::ResponseErrno(err)) (reply.rs 134-136).
    send_ll_mut(ResponseErrno(err));
}

std::expected<BackingId, FsError> ReplyRaw::open_backing(int fd) const {
    // fuser: self.sender.as_ref().unwrap().open_backing(fd) (reply.rs 335, 474).
    if (!sender_.has_value()) {
        return std::unexpected(FsError::from_errno(ENOTSUP));
    }
    return sender_->open_backing(fd);
}

// ---------------------------------------------------------------------------
// The reply types
// ---------------------------------------------------------------------------

// fuser ReplyEmpty::ok (reply.rs 168-170).
void ReplyEmpty::ok() { std::move(reply_).send_ll(ResponseEmpty()); }
// fuser ReplyEmpty::error (reply.rs 172-176).
void ReplyEmpty::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyData::data (reply.rs 195-199): send_ll(ResponseSlice(data)).
void ReplyData::data(const void *buf, size_t len) {
    std::move(reply_).send_ll(ResponseSlice(std::string_view(static_cast<const char *>(buf), len)));
}
void ReplyData::data(std::string_view buf) { std::move(*this).data(buf.data(), buf.size()); }
void ReplyData::data(const std::vector<uint8_t> &buf) {
    std::move(*this).data(buf.data(), buf.size());
}
// fuser ReplyData::error (reply.rs 201-204).
void ReplyData::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyEntry::entry (reply.rs 223-233): new_entry(attr.ino, generation,
// &attr.into(), *ttl, *ttl).
void ReplyEntry::entry(const Duration &ttl, const FileAttr &attr, Generation generation) {
    std::move(reply_).send_ll(
        ResponseStruct<ll::fuse_entry_out>::new_entry(attr.ino, generation, Attr(attr), ttl, ttl));
}
void ReplyEntry::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyAttr::attr (reply.rs 257-262): new_attr(ttl, &attr.into()).
void ReplyAttr::attr(const Duration &ttl, const FileAttr &attr) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_attr_out>::new_attr(ttl, Attr(attr)));
}
void ReplyAttr::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyOpen::opened (reply.rs 323-327): assert !FOPEN_PASSTHROUGH;
// new_open(fh, flags, 0).
void ReplyOpen::opened(FileHandle fh, FopenFlags flags) {
    // Rust: assert!(!flags.contains(FOPEN_PASSTHROUGH)); a C++ port must not
    // abort, so a violating call is answered EINVAL instead (AGENTS.md).
    if (flags.contains(FopenFlags::FOPEN_PASSTHROUGH)) {
        std::move(reply_).error(ll::Errno::EINVAL_);
        return;
    }
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_open_out>::new_open(fh, flags, 0));
}
// fuser ReplyOpen::open_backing (reply.rs 333-336).
std::expected<BackingId, FsError> ReplyOpen::open_backing(int fd) const {
    return reply_.open_backing(fd);
}
// fuser ReplyOpen::opened_passthrough (reply.rs 340-348): flags | FOPEN_PASSTHROUGH,
// new_open(fh, flags, backing_id.backing_id).
void ReplyOpen::opened_passthrough(FileHandle fh, FopenFlags flags, const BackingId &backing_id) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_open_out>::new_open(
        fh, flags | FopenFlags::FOPEN_PASSTHROUGH, backing_id.backing_id()));
}
void ReplyOpen::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyWrite::written (reply.rs 374-376): new_write(size).
void ReplyWrite::written(uint32_t size) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_write_out>::new_write(size));
}
void ReplyWrite::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyStatfs::statfs (reply.rs 402-417).
void ReplyStatfs::statfs(uint64_t blocks, uint64_t bfree, uint64_t bavail, uint64_t files,
                         uint64_t ffree, uint32_t bsize, uint32_t namelen, uint32_t frsize) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_statfs_out>::new_statfs(
        blocks, bfree, bavail, files, ffree, bsize, namelen, frsize));
}
void ReplyStatfs::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyCreate::created (reply.rs 445-462): assert !FOPEN_PASSTHROUGH;
// new_create(ttl, &attr.into(), generation, fh, flags, 0).
void ReplyCreate::created(const Duration &ttl, const FileAttr &attr, Generation generation,
                          FileHandle fh, FopenFlags flags) {
    if (flags.contains(FopenFlags::FOPEN_PASSTHROUGH)) {
        std::move(reply_).error(ll::Errno::EINVAL_);
        return;
    }
    std::move(reply_).send_ll(
        ResponseStruct<ll::fuse_create_out>::new_create(ttl, Attr(attr), generation, fh, flags, 0));
}
void ReplyCreate::error(ll::Errno err) { std::move(reply_).error(err); }
// fuser ReplyCreate::open_backing (reply.rs 473-475).
std::expected<BackingId, FsError> ReplyCreate::open_backing(int fd) const {
    return reply_.open_backing(fd);
}
// fuser ReplyCreate::created_passthrough (reply.rs 479-496).
void ReplyCreate::created_passthrough(const Duration &ttl, const FileAttr &attr,
                                      Generation generation, FileHandle fh, FopenFlags flags,
                                      const BackingId &backing_id) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_create_out>::new_create(
        ttl, Attr(attr), generation, fh, flags | FopenFlags::FOPEN_PASSTHROUGH,
        backing_id.backing_id()));
}

// fuser ReplyLock::locked (reply.rs 517-521): new_lock(&ll::Lock{ range:(start,end),
// typ, pid }).
void ReplyLock::locked(uint64_t start, uint64_t end, int32_t typ, uint32_t pid) {
    ll::Lock lock;
    lock.range = {start, end};
    lock.typ = typ;
    lock.pid = pid;
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_lk_out>::new_lock(lock));
}
void ReplyLock::lock(const ll::Lock &lock) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_lk_out>::new_lock(lock));
}
void ReplyLock::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyBmap::bmap (reply.rs 549-551): new_bmap(block).
void ReplyBmap::bmap(uint64_t block) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_bmap_out>::new_bmap(block));
}
void ReplyBmap::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyIoctl::ioctl (reply.rs 577-580): new_ioctl(result, &[IoSlice::new(data)]).
void ReplyIoctl::ioctl(int32_t result, const void *buf, size_t len) {
    const struct ::iovec iov = iovec_of(buf, len);
    std::move(reply_).send_ll(
        ResponseIoctl::new_ioctl(result, std::span<const struct ::iovec>(&iov, 1)));
}
void ReplyIoctl::ioctl(int32_t result, std::string_view buf) {
    std::move(*this).ioctl(result, buf.data(), buf.size());
}
void ReplyIoctl::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyPoll::poll (reply.rs 605-610): new_poll(revents).
void ReplyPoll::poll(PollEvents revents) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_poll_out>::new_poll(revents));
}
void ReplyPoll::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyDirectory::new (reply.rs 626-632): data: DirEntList::new(size).
ReplyDirectory::ReplyDirectory(ReplyRaw reply, size_t size)
    : reply_(std::move(reply)), data_(DirEntList(size)) {}

// fuser ReplyDirectory::add (reply.rs 637-648):
//   self.data.push(&DirEntry::new(ino, DirEntOffset(offset), kind, name))
bool ReplyDirectory::add(INodeNo ino, uint64_t offset, FileType kind, std::string_view name) {
    return data_.push(DirEntry(ino, DirEntOffset(offset), kind, name));
}
// fuser ReplyDirectory::ok (reply.rs 650-654): let response: ResponseData =
// self.data.into(); self.reply.send_ll(&response).
void ReplyDirectory::ok() { std::move(reply_).send_ll(ResponseData(std::move(data_))); }
void ReplyDirectory::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyDirectoryPlus::new (reply.rs 673-682).
ReplyDirectoryPlus::ReplyDirectoryPlus(ReplyRaw reply, size_t size)
    : reply_(std::move(reply)), buf_(DirEntPlusList(size)) {}

// fuser ReplyDirectoryPlus::add (reply.rs 687-706):
//   self.buf.push(&DirEntryPlus::new(ino, generation, DirEntOffset(offset), name,
//     *ttl, attr.into(), *ttl))
bool ReplyDirectoryPlus::add(INodeNo ino, uint64_t offset, std::string_view name,
                             const Duration &ttl, const FileAttr &attr, Generation generation) {
    return buf_.push(
        DirEntryPlus(ino, generation, DirEntOffset(offset), name, ttl, Attr(attr), ttl));
}
// fuser ReplyDirectoryPlus::ok (reply.rs 708-712): let response: ResponseData =
// self.buf.into(); self.reply.send_ll(&response).
void ReplyDirectoryPlus::ok() { std::move(reply_).send_ll(ResponseData(std::move(buf_))); }
void ReplyDirectoryPlus::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyXattr::size (reply.rs 737-740): new_xattr_size(size).
void ReplyXattr::size(uint32_t size) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_getxattr_out>::new_xattr_size(size));
}
// fuser ReplyXattr::data (reply.rs 743-745): send_ll(ResponseSlice(data)).
void ReplyXattr::data(const void *buf, size_t len) {
    std::move(reply_).send_ll(ResponseSlice(std::string_view(static_cast<const char *>(buf), len)));
}
void ReplyXattr::data(std::string_view buf) { std::move(*this).data(buf.data(), buf.size()); }
// fuser ReplyXattr::error (reply.rs 748-751).
void ReplyXattr::error(ll::Errno err) { std::move(reply_).error(err); }

// fuser ReplyLseek::offset (reply.rs 772-774): new_lseek(offset).
void ReplyLseek::offset(int64_t offset) {
    std::move(reply_).send_ll(ResponseStruct<ll::fuse_lseek_out>::new_lseek(offset));
}
void ReplyLseek::error(ll::Errno err) { std::move(reply_).error(err); }

} // namespace ovl::fuse
