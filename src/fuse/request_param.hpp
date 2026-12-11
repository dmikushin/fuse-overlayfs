// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: request_param.rs -- FUSE request parameters.
//
// Request is #[repr(transparent)] over fuse_in_header: the kernel's request header, borrowed, not
// copied. fuser obtains one from the receive buffer with Request::ref_cast(&header)
// (`#[ref_cast_custom]`), so a Request is a view of bytes the session owns and outlives it only
// while the request is being dispatched.
//
// C++: Request holds a pointer to the header and is built with Request::from_header(const
// fuse_in_header &) -- the name the request parser (dispatch, src/fuse/request.hpp) calls as
// `Request::from_header(request.header_())` and the session calls for the INIT request. A
// Request default-constructed or from_header(nullptr) is the "no request" value: uid(), gid()
// and pid() are 0 and unique() is RequestId(0); the old adapter's value constructor
// Request(unique, uid, gid, pid) is gone with the libfuse3 adapter.
//
// RequestId (fuser: ll/request.rs 51-57, re-exported as fuser::RequestId) lives here rather than
// in an identifier header because this is the only fuser module of this port that publishes it.

#ifndef OVL_FUSE_REQUEST_PARAM_HPP
#define OVL_FUSE_REQUEST_PARAM_HPP

#include <cstdint>

#include "fuse/ll/fuse_abi.hpp"

namespace ovl::fuse {

// fuser: pub struct RequestId(pub u64): the kernel's unique id of a request.
// `u64::from(id)` is the implicit conversion; `.v` is the field.
struct RequestId {
    uint64_t v = 0;
    constexpr RequestId() = default;
    constexpr explicit RequestId(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(RequestId a, RequestId b) { return a.v == b.v; }
    friend constexpr bool operator<(RequestId a, RequestId b) { return a.v < b.v; }
};

// fuser: pub struct Request (request_param.rs), #[repr(transparent)] over fuse_in_header.
class Request {
public:
    // fuser: Request::ref_cast(&fuse_in_header) (`#[ref_cast_custom]`): a Request that views
    // this header. The header must outlive the Request; the session guarantees it for the
    // duration of one dispatch.
    static Request from_header(const ll::fuse_in_header &header) noexcept {
        return Request(&header);
    }
    // The value fuser has no equivalent of: a Request with no header (a default-constructed
    // Request is never used by fuser, which always has a header when it builds one).
    static Request from_header(const ll::fuse_in_header *header) noexcept {
        return Request(header);
    }

    // Returns the unique identifier of this request
    RequestId unique() const noexcept {
        return RequestId(header_ != nullptr ? header_->unique : 0);
    }
    // Returns the uid of this request
    uint32_t uid() const noexcept { return header_ != nullptr ? header_->uid : 0; }
    // Returns the gid of this request
    uint32_t gid() const noexcept { return header_ != nullptr ? header_->gid : 0; }
    // Returns the pid of this request
    uint32_t pid() const noexcept { return header_ != nullptr ? header_->pid : 0; }

    Request() = default;

private:
    explicit Request(const ll::fuse_in_header *header) noexcept : header_(header) {}
    const ll::fuse_in_header *header_ = nullptr;
};

} // namespace ovl::fuse

#endif // OVL_FUSE_REQUEST_PARAM_HPP
