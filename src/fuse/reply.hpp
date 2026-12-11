// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 src/reply.rs: the high-level reply objects and the
// ReplyRaw / ReplySender / Reply plumbing they share.
//
// A reply is passed to a filesystem operation implementation and must be used
// to send back the result of an operation (reply.rs 1-7). The reply can
// optionally be sent to another thread to asynchronously work on an operation
// and provide the result later. It also allows replying with a block of data
// without cloning the data. A reply *must always* be used (by calling either
// `ok()` or `error()` exactly once).
//
// Translation cheatsheet (PLAN.md section 3):
//   ReplySender::Channel(ChannelSender)  ReplySender (copyable; built from ChannelSender)
//   ReplySender::Assert/Sync              ReplySender test hooks (Assert/Sync), reply.rs tests
//   &[IoSlice<'_>]                        std::span<const struct iovec>  (llreply carrier)
//   ll::RequestId                         ovl::fuse::RequestId          (llreq1 ll/request.hpp)
//   reply.with_iovec(unique, |iov| f)     with_iovec(reply, unique, [&](auto iov){...})
//   Reply::new(unique, sender)            Type::new_(unique, sender)    (`new` is not a name)
//
// A reply object takes the request to the kernel exactly once. In Rust the
// reply method consumes `self`; in C++ the methods are rvalue-qualified (&&),
// the ReplyRaw hands its sender out and is left dead, and a reply object
// destroyed without a reply method answers EIO (reply.rs 139-149, ReplyRaw's
// Drop), which is the "reply not sent" fallback.
//
// Seams (fuser include graph):
//   ReplyRaw/ReplySender/Reply*/   this header (reply.rs)
//   Response family, with_iovec, Attr, ll::DirEntList, ll::DirEntPlusList, fuse_abi:
//       llreply owns "fuse/ll/reply.hpp".
//   RequestId, Lock: llreq1 owns "fuse/ll/request.hpp".
//   ChannelSender: session owns "fuse/channel.hpp".
//   BackingId: session owns "fuse/backing_id.hpp".
//   FileAttr, FileType, ll::INodeNo, ll::FileHandle, ll::Generation, ll::Errno, ll::Duration,
//   ll::FopenFlags, ll::PollEvents, TimeOrNow: the shared fuser types in "fuse/fuse.hpp".

#ifndef OVL_FUSE_REPLY_HPP
#define OVL_FUSE_REPLY_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/uio.h>

#include "fuse/filesystem.hpp"     // FileAttr, FileType (dispatch; fuser lib.rs)
#include "fuse/request_param.hpp"  // RequestId (abi; fuser request_param.rs)
#include "fuse/ll/mod.hpp"         // ll::Generation, ll::Errno, ll::Duration, TimeOrNow (llreply)
#include "fuse/ll/flags.hpp"       // ll::FopenFlags (abi)
#include "fuse/ll/poll_events.hpp" // ll::PollEvents (abi)
#include "fuse/ll/reply.hpp"       // Response family, Attr, ll::DirEntList, with_iovec (llreply)
#include "fuse/ll/request.hpp"     // ll::RequestId, ll::Lock, ll::INodeNo, ll::FileHandle (llreq1)
#include "fuse/channel.hpp"        // ChannelSender (session; fuser channel.rs)
#include "fuse/backing_id.hpp"     // BackingId (session; fuser passthrough.rs)

namespace ovl::fuse {

// fuser: ReplySender (reply.rs 38-72): generic reply callback to send data.
// In production it is ReplySender::Channel(ChannelSender) (a cheap, copyable
// clone of the /dev/fuse writer, like Rust's Arc<DevFuse> clone). The Assert
// and Sync variants are test-only (reply.rs 74-90, 1186-1193); they are
// compiled unconditionally, because the C++ port has no #[cfg(test)] split.
//
// It is implicitly constructible from a ChannelSender, so dispatch builds a
// reply as `ReplyEntry::new_(unique, channel_sender)` (fuser's
// ReplySender::Channel(ch)); a test passes an AssertSender instead.
class ReplySender {
public:
    // fuser: SyncSender<()> (std::sync::mpsc), test only: a one-shot signal a
    // test waits on after a reply is sent on another thread (reply.rs 1186-1193).
    struct SyncSignal {
        std::atomic<bool> sent{false};
        void send(); // fuser: SyncSender::send(()) (reply.rs 56)
        void recv(); // fuser: Receiver::recv()
    };

    // fuser: AssertSender { expected: Vec<u8> } (reply.rs 76-90), test only.
    //
    // Rust asserts equality inside send (assert_eq!, reply.rs 87). The C++ port
    // must not abort (AGENTS.md), so the outcome is recorded in a shared
    // collector the test keeps a copy of; the test asserts on it after the
    // reply object (which owns the sender) has sent and been consumed.
    struct AssertCollector {
        std::string expected;
        std::string received;
        bool called = false;
        bool matched = false;
        // fuser's tests reply exactly once per request; a full count makes a
        // second send (the spurious EIO a moved-from ReplyRaw would emit)
        // observable instead of only "the last one matched".
        int sends = 0;
    };
    struct AssertSender {
        std::shared_ptr<AssertCollector> box;

        // fuser: AssertSender::send (reply.rs 82-89): concatenate the iovecs
        // into `v`, compare with `expected`. Returns EIO on mismatch (the
        // caller logs it like an io::Error); the test reads `box`.
        std::expected<void, int> send(std::span<const struct ::iovec> data) const;
    };

    enum class Kind { Channel, Assert, Sync };

    // fuser: ReplySender::Channel(ChannelSender). Implicit: dispatch builds
    // replies from a ChannelSender (fuser ReplySender::Channel(ch)).
    // ChannelSender has no default constructor, so the channel arm is an
    // optional; the Assert/Sync (test) arms leave it empty, exactly fuser's
    // AssertSender/SyncSender variants which never hold a channel.
    ReplySender(ChannelSender sender) : kind_(Kind::Channel), channel_(std::move(sender)) {}
    // fuser: ReplySender::Assert(AssertSender)  (test)
    ReplySender(AssertSender sender) : kind_(Kind::Assert), assert_(std::move(sender)) {}
    // fuser: ReplySender::Sync(SyncSender<()>)   (test)
    ReplySender(std::shared_ptr<SyncSignal> signal) : kind_(Kind::Sync), sync_(std::move(signal)) {}

    // fuser: ReplySender is Clone and cheap. Channel arm: copy of ChannelSender
    // (shared_ptr<DevFuse>). Assert arm: the shared collector is copied.
    ReplySender(const ReplySender &) = default;
    ReplySender &operator=(const ReplySender &) = default;
    // C++ deviation: the move copies the Assert/Sync arms. They are test
    // harnesses held by shared_ptr (fuser's AssertSender is Copy), and a copy
    // keeps a moved-from reply's collector alive so a spurious reply from it is
    // observable; the channel arm moves, because Rust moves its ChannelSender.
    ReplySender(ReplySender &&other) noexcept
        : kind_(other.kind_), channel_(std::move(other.channel_)), assert_(other.assert_),
          sync_(other.sync_) {}
    ReplySender &operator=(ReplySender &&other) noexcept {
        if (this != &other) {
            kind_ = other.kind_;
            channel_ = std::move(other.channel_);
            assert_ = other.assert_;
            sync_ = other.sync_;
        }
        return *this;
    }

    // fuser: ReplySender::send(&[IoSlice]) -> io::Result<()> (reply.rs 47-60).
    // Err is an errno (io::Error carries one).
    std::expected<void, int> send(std::span<const struct ::iovec> data) const;

    // fuser: ReplySender::open_backing(BorrowedFd) -> io::Result<BackingId>
    // (reply.rs 62-71). The Assert/Sync arms are unreachable!() in Rust; here
    // they return ENOTSUP (the daemon must not abort).
    // Err is FsError, not an int: fuser's io::Error Displays as
    // "<strerror> (os error N)", and the overlay logs this value with `{}`
    // ("passthrough disabled at runtime: ..."), so an int would print "1"
    // instead of "Operation not permitted (os error 1)".
    std::expected<BackingId, FsError> open_backing(int fd) const;

    Kind kind() const { return kind_; }

private:
    Kind kind_ = Kind::Channel;
    // fuser: the enum payloads are mutually exclusive; C++ keeps them as
    // members, the unused ones default. Channel must be optional because
    // ChannelSender is not default-constructible.
    std::optional<ChannelSender> channel_;
    AssertSender assert_;
    std::shared_ptr<SyncSignal> sync_;
};

// fuser: Reply (reply.rs 92-96), the generic reply trait
// `fn new(unique: RequestId, sender: ReplySender) -> Self`. In C++ the trait
// is the family of `new_` factories (see each type). There is no virtual base:
// fuser uses it only to construct. `new` is a keyword-adjacent name, so the
// factories are spelled `new_`.

///
/// Raw reply
///
// fuser: ReplyRaw (reply.rs 100-149). Owns the unique id and an Option of the
// sender. send_ll_mut takes the sender, sends the response's iovecs and logs
// `Failed to send FUSE reply: {err}` on failure; Drop warns and sends EIO
// (reply.rs 139-149) if still unconsumed. send_ll(const ll::ResponseData&)
// is the dispatch envelope's reply (fuser request.rs 61-63).
class ReplyRaw {
public:
    ReplyRaw() = default;
    // fuser: Reply::new(unique, sender). `unique` is the request's unique id
    // (dispatch passes request.unique(), a RequestId with implicit u64); the
    // body wraps it in ll::RequestId for with_iovec.
    ReplyRaw(uint64_t unique, ReplySender sender) : unique_(unique), sender_(std::move(sender)) {}

    // C++ deviation, measured (llreply's spurious_eio harness): a defaulted move
    // leaves the source's std::optional<ReplySender> ENGAGED, and its destructor
    // then answers EIO -- one spurious failed write per request, or a second
    // reply on a live channel. Rust's move empties the source (None), so the
    // move here resets it, which is what fuser's `Option::take` amounts to.
    ReplyRaw(ReplyRaw &&other) noexcept
        : unique_(other.unique_), sender_(std::move(other.sender_)) {
        other.sender_.reset();
    }
    ReplyRaw &operator=(ReplyRaw &&other) noexcept {
        if (this != &other) {
            unique_ = other.unique_;
            sender_ = std::move(other.sender_);
            other.sender_.reset();
        }
        return *this;
    }
    ReplyRaw(const ReplyRaw &) = delete;
    ReplyRaw &operator=(const ReplyRaw &) = delete;
    ~ReplyRaw();

    // fuser: send_ll_mut(&mut self, &impl Response) (reply.rs 121-128).
    template <class Response> void send_ll_mut(const Response &response) {
        if (!sender_.has_value()) {
            return; // Rust: assert!(self.sender.is_some()); C++ never aborts.
        }
        ReplySender sender = std::move(*sender_);
        sender_.reset();
        // fuser: response.with_iovec(self.unique, |iov| sender.send(iov))
        auto res =
            with_iovec(response, ll::RequestId(unique_),
                       [&sender](std::span<const struct ::iovec> iov) { return sender.send(iov); });
        if (!res.has_value()) {
            log_send_error(res.error());
        }
    }
    // fuser: send_ll(mut self, &impl Response) (reply.rs 129-131). ResponseData
    // is a Response, so the dispatch envelope's
    // `self.reply::<ReplyRaw>().send_ll(&resp)` (request.rs 61-63) and the reply
    // objects' sends both go through this one template.
    template <class Response> void send_ll(const Response &response) && { send_ll_mut(response); }

    // fuser: ReplyRaw::error(self, ll::Errno) (reply.rs 134-136).
    void error(ll::Errno err);

    uint64_t unique() const { return unique_; }
    bool has_sender() const { return sender_.has_value(); }

    // fuser: sender.as_ref().unwrap().open_backing(fd) (reply.rs 335, 474).
    std::expected<BackingId, FsError> open_backing(int fd) const;

private:
    // fuser: error!("Failed to send FUSE reply: {err}") (reply.rs 125-127),
    // kept out of the template so this header does not pull the logger.
    static void log_send_error(int err);

    uint64_t unique_ = 0;
    std::optional<ReplySender> sender_;
};

///
/// Empty reply
///
// fuser: ReplyEmpty (reply.rs 152-177).
class ReplyEmpty {
public:
    ReplyEmpty() = default;
    explicit ReplyEmpty(ReplyRaw reply) : reply_(std::move(reply)) {}
    // fuser: Reply::new(unique, sender)
    static ReplyEmpty new_(uint64_t unique, ReplySender sender) {
        return ReplyEmpty(ReplyRaw(unique, std::move(sender)));
    }

    ReplyEmpty(ReplyEmpty &&) noexcept = default;
    ReplyEmpty &operator=(ReplyEmpty &&) noexcept = default;
    ReplyEmpty(const ReplyEmpty &) = delete;
    ReplyEmpty &operator=(const ReplyEmpty &) = delete;
    ~ReplyEmpty() = default;

    // Reply to a request with nothing (reply.rs 168-170: send_ll(ResponseEmpty)).
    void ok();
    // Reply to a request with the given error code (reply.rs 172-176).
    void error(ll::Errno err);

protected:
    ReplyRaw reply_;
};

///
/// Data reply
///
// fuser: ReplyData (reply.rs 180-205).
class ReplyData {
public:
    ReplyData() = default;
    explicit ReplyData(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyData new_(uint64_t unique, ReplySender sender) {
        return ReplyData(ReplyRaw(unique, std::move(sender)));
    }

    ReplyData(ReplyData &&) noexcept = default;
    ReplyData &operator=(ReplyData &&) noexcept = default;
    ReplyData(const ReplyData &) = delete;
    ReplyData &operator=(const ReplyData &) = delete;
    ~ReplyData() = default;

    // Reply to a request with the given data (reply.rs 195-199:
    // send_ll(ResponseSlice(data)))
    void data(const void *buf, size_t len);
    void data(std::string_view buf);
    void data(const std::vector<uint8_t> &buf);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Entry reply
///
// fuser: ReplyEntry (reply.rs 210-239).
class ReplyEntry {
public:
    ReplyEntry() = default;
    explicit ReplyEntry(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyEntry new_(uint64_t unique, ReplySender sender) {
        return ReplyEntry(ReplyRaw(unique, std::move(sender)));
    }

    ReplyEntry(ReplyEntry &&) noexcept = default;
    ReplyEntry &operator=(ReplyEntry &&) noexcept = default;
    ReplyEntry(const ReplyEntry &) = delete;
    ReplyEntry &operator=(const ReplyEntry &) = delete;
    ~ReplyEntry() = default;

    // Reply to a request with the given entry (reply.rs 223-233:
    // new_entry(attr.ino, generation, &attr.into(), *ttl, *ttl))
    void entry(const ll::Duration &ttl, const FileAttr &attr, ll::Generation generation);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Attribute Reply
///
// fuser: ReplyAttr (reply.rs 244-268).
class ReplyAttr {
public:
    ReplyAttr() = default;
    explicit ReplyAttr(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyAttr new_(uint64_t unique, ReplySender sender) {
        return ReplyAttr(ReplyRaw(unique, std::move(sender)));
    }

    ReplyAttr(ReplyAttr &&) noexcept = default;
    ReplyAttr &operator=(ReplyAttr &&) noexcept = default;
    ReplyAttr(const ReplyAttr &) = delete;
    ReplyAttr &operator=(const ReplyAttr &) = delete;
    ~ReplyAttr() = default;

    // Reply to a request with the given attribute (reply.rs 257-262:
    // new_attr(ttl, &attr.into()))
    void attr(const ll::Duration &ttl, const FileAttr &attr);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Open Reply
///
// fuser: ReplyOpen (reply.rs 302-354).
class ReplyOpen {
public:
    ReplyOpen() = default;
    explicit ReplyOpen(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyOpen new_(uint64_t unique, ReplySender sender) {
        return ReplyOpen(ReplyRaw(unique, std::move(sender)));
    }

    ReplyOpen(ReplyOpen &&) noexcept = default;
    ReplyOpen &operator=(ReplyOpen &&) noexcept = default;
    ReplyOpen(const ReplyOpen &) = delete;
    ReplyOpen &operator=(const ReplyOpen &) = delete;
    ~ReplyOpen() = default;

    // Reply to a request with the given open result (reply.rs 323-327)
    void opened(ll::FileHandle fh, ll::FopenFlags flags);
    // Registers a fd for passthrough, returning a BackingId (reply.rs 333-336)
    std::expected<BackingId, FsError> open_backing(int fd) const;
    // Reply to a request with an opened backing id (reply.rs 340-348)
    void opened_passthrough(ll::FileHandle fh, ll::FopenFlags flags, const BackingId &backing_id);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Write Reply
///
// fuser: ReplyWrite (reply.rs 356-382).
class ReplyWrite {
public:
    ReplyWrite() = default;
    explicit ReplyWrite(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyWrite new_(uint64_t unique, ReplySender sender) {
        return ReplyWrite(ReplyRaw(unique, std::move(sender)));
    }

    ReplyWrite(ReplyWrite &&) noexcept = default;
    ReplyWrite &operator=(ReplyWrite &&) noexcept = default;
    ReplyWrite(const ReplyWrite &) = delete;
    ReplyWrite &operator=(const ReplyWrite &) = delete;
    ~ReplyWrite() = default;

    // Reply to a request with the number of bytes written (reply.rs 374-376)
    void written(uint32_t size);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Statfs Reply
///
// fuser: ReplyStatfs (reply.rs 384-423).
class ReplyStatfs {
public:
    ReplyStatfs() = default;
    explicit ReplyStatfs(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyStatfs new_(uint64_t unique, ReplySender sender) {
        return ReplyStatfs(ReplyRaw(unique, std::move(sender)));
    }

    ReplyStatfs(ReplyStatfs &&) noexcept = default;
    ReplyStatfs &operator=(ReplyStatfs &&) noexcept = default;
    ReplyStatfs(const ReplyStatfs &) = delete;
    ReplyStatfs &operator=(const ReplyStatfs &) = delete;
    ~ReplyStatfs() = default;

    // Reply to a statfs request with filesystem information (reply.rs 402-417)
    void statfs(uint64_t blocks, uint64_t bfree, uint64_t bavail, uint64_t files, uint64_t ffree,
                uint32_t bsize, uint32_t namelen, uint32_t frsize);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Create reply
///
// fuser: ReplyCreate (reply.rs 425-497).
class ReplyCreate {
public:
    ReplyCreate() = default;
    explicit ReplyCreate(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyCreate new_(uint64_t unique, ReplySender sender) {
        return ReplyCreate(ReplyRaw(unique, std::move(sender)));
    }

    ReplyCreate(ReplyCreate &&) noexcept = default;
    ReplyCreate &operator=(ReplyCreate &&) noexcept = default;
    ReplyCreate(const ReplyCreate &) = delete;
    ReplyCreate &operator=(const ReplyCreate &) = delete;
    ~ReplyCreate() = default;

    // Reply to a request with a newly created file entry and its open handle
    // (reply.rs 445-462)
    void created(const ll::Duration &ttl, const FileAttr &attr, ll::Generation generation,
                 ll::FileHandle fh, ll::FopenFlags flags);
    void error(ll::Errno err);
    // Registers a fd for passthrough (reply.rs 473-475)
    std::expected<BackingId, FsError> open_backing(int fd) const;
    // Reply to a request with an opened backing id (reply.rs 479-496)
    void created_passthrough(const ll::Duration &ttl, const FileAttr &attr,
                             ll::Generation generation, ll::FileHandle fh, ll::FopenFlags flags,
                             const BackingId &backing_id);

private:
    ReplyRaw reply_;
};

///
/// Lock Reply
///
// fuser: ReplyLock (reply.rs 502-529).
class ReplyLock {
public:
    ReplyLock() = default;
    explicit ReplyLock(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyLock new_(uint64_t unique, ReplySender sender) {
        return ReplyLock(ReplyRaw(unique, std::move(sender)));
    }

    ReplyLock(ReplyLock &&) noexcept = default;
    ReplyLock &operator=(ReplyLock &&) noexcept = default;
    ReplyLock(const ReplyLock &) = delete;
    ReplyLock &operator=(const ReplyLock &) = delete;
    ~ReplyLock() = default;

    // Reply to a request with a file lock (reply.rs 517-521)
    void locked(uint64_t start, uint64_t end, int32_t typ, uint32_t pid);
    // fuser: ReplyLock::lock(const ll::Lock&): ReplyLock takes the ll Lock by
    // reference in dispatch; the fuser public method is locked(start,end,typ,pid).
    void lock(const ll::Lock &lock);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Bmap Reply
///
// fuser: ReplyBmap (reply.rs 531-557).
class ReplyBmap {
public:
    ReplyBmap() = default;
    explicit ReplyBmap(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyBmap new_(uint64_t unique, ReplySender sender) {
        return ReplyBmap(ReplyRaw(unique, std::move(sender)));
    }

    ReplyBmap(ReplyBmap &&) noexcept = default;
    ReplyBmap &operator=(ReplyBmap &&) noexcept = default;
    ReplyBmap(const ReplyBmap &) = delete;
    ReplyBmap &operator=(const ReplyBmap &) = delete;
    ~ReplyBmap() = default;

    // Reply to a request with a bmap (reply.rs 549-551)
    void bmap(uint64_t block);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Ioctl Reply
///
// fuser: ReplyIoctl (reply.rs 559-586).
class ReplyIoctl {
public:
    ReplyIoctl() = default;
    explicit ReplyIoctl(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyIoctl new_(uint64_t unique, ReplySender sender) {
        return ReplyIoctl(ReplyRaw(unique, std::move(sender)));
    }

    ReplyIoctl(ReplyIoctl &&) noexcept = default;
    ReplyIoctl &operator=(ReplyIoctl &&) noexcept = default;
    ReplyIoctl(const ReplyIoctl &) = delete;
    ReplyIoctl &operator=(const ReplyIoctl &) = delete;
    ~ReplyIoctl() = default;

    // Reply to a request with an ioctl (reply.rs 577-580)
    void ioctl(int32_t result, const void *buf, size_t len);
    void ioctl(int32_t result, std::string_view buf);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Poll Reply
///
// fuser: ReplyPoll (reply.rs 588-614).
class ReplyPoll {
public:
    ReplyPoll() = default;
    explicit ReplyPoll(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyPoll new_(uint64_t unique, ReplySender sender) {
        return ReplyPoll(ReplyRaw(unique, std::move(sender)));
    }

    ReplyPoll(ReplyPoll &&) noexcept = default;
    ReplyPoll &operator=(ReplyPoll &&) noexcept = default;
    ReplyPoll(const ReplyPoll &) = delete;
    ReplyPoll &operator=(const ReplyPoll &) = delete;
    ~ReplyPoll() = default;

    // Reply to a request with ready poll events (reply.rs 605-610)
    void poll(ll::PollEvents revents);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Directory reply
///
// fuser: ReplyDirectory (reply.rs 619-660). The byte budget `size` is the
// readdir request's size, captured at creation (fuser request.rs 305-310).
class ReplyDirectory {
public:
    ReplyDirectory() = default;
    ReplyDirectory(ReplyRaw reply, size_t size);
    static ReplyDirectory new_(uint64_t unique, ReplySender sender, size_t size) {
        return ReplyDirectory(ReplyRaw(unique, std::move(sender)), size);
    }

    ReplyDirectory(ReplyDirectory &&) noexcept = default;
    ReplyDirectory &operator=(ReplyDirectory &&) noexcept = default;
    ReplyDirectory(const ReplyDirectory &) = delete;
    ReplyDirectory &operator=(const ReplyDirectory &) = delete;
    ~ReplyDirectory() = default;

    // Add an entry to the directory reply buffer. Returns true if the buffer is
    // full and the entry was not added (reply.rs 637-648:
    // push(&DirEntry::new(ino, DirEntOffset(offset), kind, name)))
    bool add(ll::INodeNo ino, uint64_t offset, FileType kind, std::string_view name);
    // Reply to a request with the filled directory buffer (reply.rs 650-654)
    void ok();
    // Reply to a request with the given error code (reply.rs 656-659)
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
    ll::DirEntList data_;
};

///
/// DirectoryPlus reply
///
// fuser: ReplyDirectoryPlus (reply.rs 662-718).
class ReplyDirectoryPlus {
public:
    ReplyDirectoryPlus() = default;
    ReplyDirectoryPlus(ReplyRaw reply, size_t size);
    static ReplyDirectoryPlus new_(uint64_t unique, ReplySender sender, size_t size) {
        return ReplyDirectoryPlus(ReplyRaw(unique, std::move(sender)), size);
    }

    ReplyDirectoryPlus(ReplyDirectoryPlus &&) noexcept = default;
    ReplyDirectoryPlus &operator=(ReplyDirectoryPlus &&) noexcept = default;
    ReplyDirectoryPlus(const ReplyDirectoryPlus &) = delete;
    ReplyDirectoryPlus &operator=(const ReplyDirectoryPlus &) = delete;
    ~ReplyDirectoryPlus() = default;

    // Add an entry to the directory reply buffer (reply.rs 687-706)
    bool add(ll::INodeNo ino, uint64_t offset, std::string_view name, const ll::Duration &ttl,
             const FileAttr &attr, ll::Generation generation);
    // Reply to a request with the filled directory buffer (reply.rs 708-712)
    void ok();
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
    ll::DirEntPlusList buf_;
};

///
/// Xattr reply
///
// fuser: ReplyXattr (reply.rs 720-752).
class ReplyXattr {
public:
    ReplyXattr() = default;
    explicit ReplyXattr(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyXattr new_(uint64_t unique, ReplySender sender) {
        return ReplyXattr(ReplyRaw(unique, std::move(sender)));
    }

    ReplyXattr(ReplyXattr &&) noexcept = default;
    ReplyXattr &operator=(ReplyXattr &&) noexcept = default;
    ReplyXattr(const ReplyXattr &) = delete;
    ReplyXattr &operator=(const ReplyXattr &) = delete;
    ~ReplyXattr() = default;

    // Reply to a request with the size of an extended attribute (reply.rs 737-740)
    void size(uint32_t size);
    // Reply to a request with the data of an extended attribute (reply.rs 743-745)
    void data(const void *buf, size_t len);
    void data(std::string_view buf);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

///
/// Lseek Reply
///
// fuser: ReplyLseek (reply.rs 754-780).
class ReplyLseek {
public:
    ReplyLseek() = default;
    explicit ReplyLseek(ReplyRaw reply) : reply_(std::move(reply)) {}
    static ReplyLseek new_(uint64_t unique, ReplySender sender) {
        return ReplyLseek(ReplyRaw(unique, std::move(sender)));
    }

    ReplyLseek(ReplyLseek &&) noexcept = default;
    ReplyLseek &operator=(ReplyLseek &&) noexcept = default;
    ReplyLseek(const ReplyLseek &) = delete;
    ReplyLseek &operator=(const ReplyLseek &) = delete;
    ~ReplyLseek() = default;

    // Reply to a request with seeked offset (reply.rs 772-774)
    void offset(int64_t offset);
    void error(ll::Errno err);

private:
    ReplyRaw reply_;
};

} // namespace ovl::fuse

#endif // OVL_FUSE_REPLY_HPP
