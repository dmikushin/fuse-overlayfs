// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/mod.rs: the Low-level kernel communication module -- the types
// that fuser declares in ll/mod.rs itself (Errno, Generation, TimeOrNow) and
// the module's index. Translated from
// ~/.cargo/registry/src/index.crates.io-1949cf8c6b5b557f/fuser-0.17.0/src/ll/mod.rs
// (abi-7-40, no libfuse, no experimental), same names, same order.
//
// Namespace: ovl::fuse::ll, the home of every ll/*.rs type (ruling F1,
// 2026-12-14). src/fuse/fuse.hpp re-exports them with `using`, the way
// `pub use` re-exports them in fuser's crate root; it no longer defines its own
// copies.
//
// C++: ll/mod.rs also declares `mod argument; mod flags; mod fuse_abi; mod
// ioctl; mod ioslice_concat; mod notify; mod reply; mod request;` and re-exports
// a few types from them. A C++ header cannot do that without an include cycle
// (reply.hpp includes this header for Errno), so this header defines only what
// ll/mod.rs defines and each user includes the submodule header it needs:
//   RequestId, Lock, Version, INodeNo, FileHandle, LockOwner  "fuse/ll/request.hpp"
//   the wire structs and fuse_notify_code                     "fuse/ll/fuse_abi.hpp"
//   FopenFlags and the other flag sets                        "fuse/ll/flags.hpp"
//   PollEvents                                                "fuse/ll/poll_events.hpp"
//   the response encoders                                     "fuse/ll/reply.hpp"
//   the notifications                                         "fuse/ll/notify.hpp"
//   time_from_system_time                                     "fuse/ll/time.hpp"

#ifndef OVL_FUSE_LL_MOD_HPP
#define OVL_FUSE_LL_MOD_HPP

#include <sys/uio.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// fuser: `pub(crate) mod fuse_abi;` (ll/mod.rs 5): the wire structs are part of
// the module, so including this header gives them too.
#include "fuse/ll/fuse_abi.hpp"
#include "fuse/time.hpp"

namespace ovl::fuse::ll {

// fuser: std::time::Duration, std::time::SystemTime -- aliased here so that the
// ll headers do not have to include the public fuse.hpp. SystemTime is the tree's Instant
// (fuse/time.hpp): a system_clock time point with a nanosecond tick, which is what Rust's
// SystemTime holds and what the clock itself does not promise (microseconds under libc++).
using Duration = std::chrono::nanoseconds;
using SystemTime = Instant;

using Ioslice = struct iovec;

// fuser: `use crate::ll::fuse_abi as abi;` -- the port's abi publishes the wire
// structs directly in ovl::fuse::ll (ll/fuse_abi.hpp, owner: abi), so the alias
// points at ll itself and every call site keeps fuser's `abi::` spelling.
namespace abi = ::ovl::fuse::ll;

// The slice list of one message. fuser collects the out header and the payload
// into a SmallVec<[IoSlice; 3]> (IosliceConcat::with_ioslice) or
// SmallVec<[IoSlice; 4]> (Notification::with_iovec); that is a span over a
// fixed array of four slices here, and only a message with more (an ioctl reply
// with more than two out iovecs) spills into a vector. view() stays valid until
// the next push().
class IosliceSink {
public:
    IosliceSink() = default;
    IosliceSink(const IosliceSink &) = delete;
    IosliceSink &operator=(const IosliceSink &) = delete;

    void push(const void *data, size_t len) {
        // struct iovec::iov_base is void * and writev(2) does not write through
        // it; the const_cast keeps the caller's payload const all the way here.
        const Ioslice slice{const_cast<void *>(data), len};
        if (count_ < inline_.size()) {
            inline_[count_++] = slice;
            return;
        }
        if (spill_.empty()) {
            spill_.assign(inline_.begin(), inline_.end());
        }
        spill_.push_back(slice);
        ++count_;
    }

    std::span<const Ioslice> view() const {
        if (!spill_.empty()) {
            return {spill_.data(), spill_.size()};
        }
        return {inline_.data(), count_};
    }

    size_t count() const { return count_; }

private:
    std::array<Ioslice, 4> inline_{};
    size_t count_ = 0;
    std::vector<Ioslice> spill_;
};

// fuser: pub enum TimeOrNow { SpecificTime(SystemTime), Now } (ll/mod.rs 32-37).
// `match at { TimeOrNow::SpecificTime(t) => .., TimeOrNow::Now => .. }` becomes
// `if (at.is_now()) { .. } else { auto t = at.time(); .. }`.
struct TimeOrNow {
    struct NowTag {};
    TimeOrNow() = default;                             // fuser: TimeOrNow::Now
    TimeOrNow(NowTag) {}                               // NOLINT, the same value
    TimeOrNow(Instant t)                               // NOLINT: SpecificTime(t)
        : kind_(Kind::SpecificTime), time_(t) {}
    // fuser: TimeOrNow::SpecificTime(t), spelled TimeOrNow{TimeOrNow::SpecificTime, t}
    TimeOrNow(NowTag, Instant t) : kind_(Kind::SpecificTime), time_(t) {}

    bool is_now() const { return kind_ == Kind::Now; }
    Instant time() const { return time_; }

    static const TimeOrNow Now;
    // fuser: TimeOrNow::SpecificTime(t), the constructor selector.
    static const NowTag SpecificTime;

private:
    enum class Kind { SpecificTime, Now };
    Kind kind_ = Kind::Now;
    Instant time_{};
};

// fuser: pub struct Errno(NonZeroI32) (ll/mod.rs 54-259): a positive errno
// value, with fuser's constants.
//
// The implicit constructor from int is fuser's Errno::from_i32 ("defaulting to
// EIO if it is not positive") without the assert: a non-positive value becomes
// EIO, so `reply.error(errno_int)` with a positive errno is exact and a zero
// never aborts the daemon (AGENTS.md).
// C++ deviation: <errno.h> defines EPERM & co. as macros, which cannot be class
// members, so every constant carries a trailing underscore: Errno::ENOENT_
// (fuser: Errno::ENOENT), Errno::NO_XATTR_ (fuser: NO_XATTR).
class Errno {
public:
    Errno() = default;
    Errno(int code) : code_((code > 0) ? code : EIO_CODE) {}

    static Errno from_i32(int err) { return Errno(err); }
    // fuser: the positive value (NonZeroI32::get)
    int code() const { return code_; }
    // The value the FUSE out header carries: the negated errno.
    int raw() const { return -code_; }

    friend bool operator==(Errno a, Errno b) { return a.code_ == b.code_; }
    friend bool operator!=(Errno a, Errno b) { return a.code_ != b.code_; }

    static constexpr int EIO_CODE = 5;

    // fuser: the Errno constants of ll/mod.rs 59-245, in the same order.
    static const Errno EPERM_, ENOENT_, ESRCH_, EINTR_, EIO_, ENXIO_, E2BIG_, ENOEXEC_, EBADF_,
        ECHILD_, EAGAIN_, ENOMEM_, EACCES_, EFAULT_, ENOTBLK_, EBUSY_, EEXIST_, EXDEV_, ENODEV_,
        ENOTDIR_, EISDIR_, EINVAL_, ENFILE_, EMFILE_, ENOTTY_, ETXTBSY_, EFBIG_, ENOSPC_, ESPIPE_,
        EROFS_, EMLINK_, EPIPE_, EDOM_, ERANGE_, EDEADLK_, ENAMETOOLONG_, ENOLCK_, ENOSYS_,
        ENOTEMPTY_, ELOOP_, EWOULDBLOCK_, ENOMSG_, EIDRM_, EREMOTE_, ENOLINK_, EPROTO_, EMULTIHOP_,
        EBADMSG_, EOVERFLOW_, EILSEQ_, EUSERS_, ENOTSOCK_, EDESTADDRREQ_, EMSGSIZE_, EPROTOTYPE_,
        ENOPROTOOPT_, EPROTONOSUPPORT_, ESOCKTNOSUPPORT_, EOPNOTSUPP_, EPFNOSUPPORT_, EAFNOSUPPORT_,
        EADDRINUSE_, EADDRNOTAVAIL_, ENETDOWN_, ENETUNREACH_, ENETRESET_, ECONNABORTED_,
        ECONNRESET_, ENOBUFS_, EISCONN_, ENOTCONN_, ESHUTDOWN_, ETOOMANYREFS_, ETIMEDOUT_,
        ECONNREFUSED_, EHOSTDOWN_, EHOSTUNREACH_, EALREADY_, EINPROGRESS_, ESTALE_, EDQUOT_,
        ECANCELED_, EOWNERDEAD_, ENOTRECOVERABLE_, ENOTSUP_, ENODATA_, NO_XATTR_;

private:
    int code_ = EIO_CODE;
};

// fuser: pub struct Generation(pub u64) (ll/mod.rs 278-291).
//
// If the file system will be exported over NFS, the (ino, generation) pairs
// need to be unique over the file system's lifetime (rather than just the
// mount time). So if the file system reuses an inode after it has been
// deleted, it must assign a new, previously unused generation number to the
// inode at the same time.
struct Generation {
    uint64_t v = 0;
    constexpr Generation() = default;
    constexpr explicit Generation(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(Generation a, Generation b) { return a.v == b.v; }
    friend constexpr bool operator!=(Generation a, Generation b) { return a.v != b.v; }
    friend constexpr bool operator<(Generation a, Generation b) { return a.v < b.v; }
    friend constexpr bool operator<=(Generation a, Generation b) { return a.v <= b.v; }
    friend constexpr bool operator>(Generation a, Generation b) { return a.v > b.v; }
    friend constexpr bool operator>=(Generation a, Generation b) { return a.v >= b.v; }
};

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_MOD_HPP
