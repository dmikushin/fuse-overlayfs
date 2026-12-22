// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/notify.rs: encoding a FUSE notification -- a message the
// filesystem sends to the kernel on its own, with unique id 0 and the
// notification code in the out header's error field. Translated from
// ~/.cargo/registry/src/index.crates.io-1949cf8c6b5b557f/fuser-0.17.0/src/ll/notify.rs
// (abi-7-40, no libfuse, no experimental), same names, same order.
//
// Translation notes (PLAN.md section 2):
//   enum Notification<'a> { Bare, WithData(Buf, &[u8]), WithName(Buf, &[u8]) }
//                                           Notification with the Kind selector
//   type NotificationBuf = SmallVec<[u8; 32]>  ResponseBuf (ll/reply.hpp), the
//                                           same SmallVec, as fuser's two
//                                           aliases are the same type
//   Result<T, TryFromIntError>              std::expected<T, int> (EOVERFLOW)
//   pub struct PollHandle(pub u64)          ovl::fuse::PollHandle, one
//                                           definition in fuse/poll_handle.hpp
//                                           (notify.rs is session's file;
//                                           rulings F2 and F3), included here
//
// Like the replies, a notification never sends itself: with_iovec() hands the
// slices to the caller's lambda.

#ifndef OVL_FUSE_LL_NOTIFY_HPP
#define OVL_FUSE_LL_NOTIFY_HPP

#include <sys/uio.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <type_traits>

#include "fuse/ll/fuse_abi.hpp" // the notification structs, fuse_notify_code (owner: abi)
#include "fuse/ll/mod.hpp"      // IosliceSink (owner: llreply)
#include "fuse/ll/reply.hpp"    // ResponseBuf (owner: llreply)
#include "fuse/ll/request.hpp"  // INodeNo (owner: llreq1)
#include "fuse/poll_handle.hpp" // PollHandle, the one definition (owner: session)

// fuser: notify.rs 13-14 `pub struct PollHandle(pub u64)`: its one definition is
// session's leaf header fuse/poll_handle.hpp (rulings F2 and F3), which also
// aliases the name into ll (`using ::ovl::fuse::PollHandle;`), so both
// spellings are one type.
namespace ovl::fuse::ll {

class Notification {
public:
    // fuser: pub(crate) enum Notification<'a>
    enum class Kind {
        // For notifications with no additional data
        Bare,
        // For notifications that include a buffer of arbitrary data
        WithData,
        // For notifications that include a NUL-terminated name
        // (directory entry)
        WithName,
    };

    Notification() = default;

    // fuser: Notification::with_iovec(code, f) -> Result<T, TryFromIntError>
    // C++: fuser's (size_of::<header>() + datalen).try_into()? fails when the
    // length does not fit in u32; that is EOVERFLOW here.
    template <class F>
    auto with_iovec(abi::FuseNotifyCode code, F &&f) const
        -> std::expected<std::invoke_result_t<F, std::span<const Ioslice>>, int> {
        using Result = std::invoke_result_t<F, std::span<const Ioslice>>;
        constexpr size_t kHeaderLen = sizeof(abi::fuse_out_header);
        const size_t datalen = payload_len();
        if (datalen > size_t(UINT32_MAX) - kHeaderLen) {
            return std::unexpected(EOVERFLOW);
        }
        abi::fuse_out_header header{};
        header.unique = 0;
        // fuser: error: code as i32 -- the notification code goes in the error
        // field, positive.
        header.error = int32_t(code);
        header.len = uint32_t(kHeaderLen + datalen);

        IosliceSink sink;
        sink.push(&header, sizeof header);
        const std::span<const uint8_t> bytes = buf_.bytes();
        // fuser pushes the struct's slice for every variant, even when it is
        // empty; the byte stream is the same either way.
        sink.push(bytes.data(), bytes.size());
        switch (kind_) {
        case Kind::Bare:
            break;
        case Kind::WithData:
            sink.push(data_.data(), data_.size());
            break;
        case Kind::WithName:
            sink.push(data_.data(), data_.size());
            // NUL terminator required by fuse
            sink.push("", 1);
            break;
        }
        if constexpr (std::is_void_v<Result>) {
            f(std::span<const Ioslice>(sink.view()));
            return {};
        } else {
            return f(std::span<const Ioslice>(sink.view()));
        }
    }

    // fuser: Notification::new_inval_entry
    static std::expected<Notification, int> new_inval_entry(INodeNo parent, std::string_view name);

    // fuser: Notification::new_inval_inode
    static Notification new_inval_inode(INodeNo ino, int64_t offset, int64_t len);

    // Not in fuser: FUSE_NOTIFY_RETRIEVE, answered with a FUSE_NOTIFY_REPLY
    // whose unique is UNIQUE.
    static Notification new_retrieve(uint64_t unique, INodeNo ino, uint64_t offset, uint32_t size);

    // fuser: Notification::new_store
    static std::expected<Notification, int> new_store(INodeNo ino, uint64_t offset,
                                                      std::string_view data);

    // fuser: Notification::new_delete
    static std::expected<Notification, int> new_delete(INodeNo parent, INodeNo child,
                                                       std::string_view name);

    // fuser: Notification::new_poll
    static Notification new_poll(::ovl::fuse::PollHandle kh);

    Kind kind() const { return kind_; }
    const ResponseBuf &buf() const { return buf_; }
    std::string_view data() const { return data_; }

    // fuser: the length arm of with_iovec's `datalen` match
    size_t payload_len() const;

private:
    Notification(Kind kind, ResponseBuf buf, std::string_view data)
        : kind_(kind), buf_(std::move(buf)), data_(data) {}

    // fuser: Notification::from_struct
    template <class T> static Notification from_struct(const T &data) {
        return Notification(
            Kind::Bare,
            ResponseBuf(std::string_view(reinterpret_cast<const char *>(&data), sizeof data)),
            std::string_view());
    }

    // fuser: Notification::from_struct_with_name
    template <class T>
    static Notification from_struct_with_name(const T &buf, std::string_view name) {
        return Notification(
            Kind::WithName,
            ResponseBuf(std::string_view(reinterpret_cast<const char *>(&buf), sizeof buf)), name);
    }

    // fuser: Notification::from_struct_with_data
    template <class T>
    static Notification from_struct_with_data(const T &buf, std::string_view data) {
        return Notification(
            Kind::WithData,
            ResponseBuf(std::string_view(reinterpret_cast<const char *>(&buf), sizeof buf)), data);
    }

    Kind kind_ = Kind::Bare;
    ResponseBuf buf_;
    std::string_view data_;
};

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_NOTIFY_HPP
