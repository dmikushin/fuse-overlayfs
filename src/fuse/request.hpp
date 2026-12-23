// SPDX-License-Identifier: GPL-2.0-or-later
//
// Translation of fuser 0.17 request.rs: a request read from the kernel, its
// sender, and the dispatch of that request to the Filesystem methods.
//
// fuser's `RequestWithSender<'a>` is generic over `FS: Filesystem` only because
// Rust's trait is generic; in C++ the one base class Filesystem (filesystem.hpp)
// is the receiver, so the type is not a template. `AnyRequest<'a>` borrows the
// buffer the request was read into, so a RequestWithSender lives no longer than
// that buffer: session.rs reads into one FuseReadBuf and dispatches before the
// next read.

#ifndef OVL_FUSE_REQUEST_HPP
#define OVL_FUSE_REQUEST_HPP

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>
#include <variant>

#include "fuse/channel.hpp"
#include "fuse/filesystem.hpp"
#include "fuse/ll/mod.hpp"
#include "fuse/ll/request.hpp"
#include "fuse/reply.hpp"
#include "fuse/request_param.hpp"

namespace ovl::fuse {

// fuser: pub(crate) struct SessionEventLoop<FS> (session.rs 511-518), owned by
// session.hpp. Only references to it appear below, so a forward declaration is
// enough, and it must be one: session.hpp is reached from fuse.hpp and reaches
// request_param.hpp/notify.hpp, so including session.hpp here would close the
// cycle and leave this header parsed before SessionEventLoop exists.
// request.cpp includes session.hpp for the members the dispatch reads.
class SessionEventLoop;

namespace detail {

// Thread-local: does the dispatch running in this thread hold a reply object
// for its request? Set by reply()/reply_sized() -- the only places the port
// builds one -- and cleared at the start of every dispatch (ReplyInFlight).
//
// It decides what dispatch() does when an exception escapes, and the two cases
// differ:
//   - a reply object EXISTS: the exception unwinds through its destructor,
//     which answers EIO (reply.rs 139-149, ReplyRaw's Drop). A second reply
//     would answer a request the kernel has already released (it rejects the
//     write and logs "Failed to send FUSE reply"), so dispatch() adds nothing;
//   - no reply object yet (the exception came from the dispatch's own work:
//     the operation parser, the ACL check, the debug record): nothing else can
//     answer, so dispatch() sends the error reply itself.
// One request, exactly one reply, either way.
inline thread_local bool reply_in_flight = false;

/// Clears reply_in_flight for the request about to be dispatched.
struct ReplyInFlight {
    ReplyInFlight() { reply_in_flight = false; }
    ReplyInFlight(const ReplyInFlight &) = delete;
    ReplyInFlight &operator=(const ReplyInFlight &) = delete;
};

} // namespace detail

// fuser: pub(crate) struct RequestWithSender<'a> (request.rs 32-563)
class RequestWithSender {
public:
    // fuser: RequestWithSender::new, "Create a new request from the given data";
    // None after logging the parse error.
    static std::optional<RequestWithSender> from_bytes(ChannelSender ch, std::string_view data);

    // fuser: RequestWithSender::dispatch, "Dispatch request to the given
    // filesystem. This calls the appropriate filesystem operation method for the
    // request and sends back the returned reply to the kernel"
    void dispatch(const SessionEventLoop &se) const;

    // fuser session.rs 533-539: the event loop answers FUSE_DESTROY itself, before
    // dispatch ("if let Ok(Operation::Destroy(_)) = req.request.operation() {
    // req.reply::<ReplyEmpty>().ok(); return Ok(()) }"), because a dispatch that
    // saw Destroy would answer EIO. Two members rather than a public reply<T>(),
    // so the reply type stays dispatch's business.
    bool is_destroy() const {
        const std::expected<ll::Operation, ll::RequestError> op = request.operation();
        return op.has_value() && std::holds_alternative<ll::Destroy>(op->payload);
    }
    void reply_destroy_ok() const { reply<ReplyEmpty>().ok(); }

    // fuser: pub(crate) request: ll::AnyRequest<'a>
    ll::AnyRequest request;

private:
    // Declaration order: `request` is the public member and comes first, so it
    // is initialized first (-Wreorder).
    RequestWithSender(ChannelSender ch, ll::AnyRequest request)
        : request(request), ch_(std::move(ch)) {}

    // fuser: RequestWithSender::dispatch_req
    std::expected<std::optional<ll::ResponseData>, ll::Errno>
    dispatch_req(const SessionEventLoop &se) const;

    // fuser: RequestWithSender::reply, "Create a reply object for this request
    // that can be passed to the filesystem implementation and makes sure that a
    // request is replied exactly once"
    template <class T> T reply() const {
        T r = T::new_(request.unique().v, ch_);
        detail::reply_in_flight = true;
        return r;
    }

    // fuser: ReplyDirectory::new / ReplyDirectoryPlus::new (reply.rs 626-630,
    // 673-677) build the directory reply with the buffer size the request
    // carries, so dispatch_req cannot go through reply<T>() for them.
    template <class T> T reply_sized(size_t size) const {
        T r = T::new_(request.unique().v, ch_, size);
        detail::reply_in_flight = true;
        return r;
    }

    // The answer for a request whose dispatch threw: an error reply if the
    // throw happened before a reply object existed (detail::reply_in_flight
    // says which), nothing otherwise -- the unwound reply object answers EIO.
    void reply_failed(ll::Errno err) const;

    // fuser: RequestWithSender::request_header
    Request request_header() const { return Request::from_header(request.header_()); }

    ChannelSender ch_;
};

} // namespace ovl::fuse

#endif // OVL_FUSE_REQUEST_HPP
