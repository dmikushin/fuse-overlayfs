// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/reply.rs: encoding a FUSE reply into the bytes the kernel
// reads from /dev/fuse. Translated type by type from
// ~/.cargo/registry/src/index.crates.io-1949cf8c6b5b557f/fuser-0.17.0/src/ll/reply.rs
// (abi-7-40, no libfuse feature, no experimental feature), in the same order,
// with the same names. Every byte is identical to what fuser writes: the
// header (abi::fuse_out_header) followed by the payload slices, exactly the
// iovecs fuser builds in Response::with_iovec.
//
// Translation notes (PLAN.md section 2, PLAN2.md sections 2 and 3):
//   SmallVec<[u8; INLINE_DATA_THRESHOLD]>   ResponseBuf (32 bytes inline, heap beyond)
//   IoSlice<'_>                             struct iovec (<sys/uio.h>), the native
//                                           writev(2) carrier; a slice list is a
//                                           std::span<const struct iovec>
//   &[u8], &Path, &OsStr                    std::string_view (raw bytes, never re-encoded)
//   Duration                                ovl::fuse::Duration (std::chrono::nanoseconds)
//   Response (trait)                        Response (abstract base class)
//   impl ResponseStruct<fuse_entry_out>     template <> ResponseStruct<abi::fuse_entry_out>
//   Errno, Generation, TimeOrNow            ll/mod.hpp (owner: llreply)
//   INodeNo, FileHandle, RequestId, Lock    ll/request.hpp (owner: llreq1)
//   FileType, FileAttr                      fuse/filesystem.hpp (owner: dispatch)
//   FopenFlags, PollEvents                  ll/flags.hpp, ll/poll_events.hpp (owner: abi)
//   the wire structs, fuse_notify_code      ll/fuse_abi.hpp (owner: abi)
// Namespace: ovl::fuse::ll (ruling F1: one home per type, the header that
// translates the fuser file defining it).
//
// The reply never sends itself: with_iovec() hands the slices to the caller's
// lambda, as fuser's Response::with_iovec hands them to
// `|iov| sender.send(iov)`.

#ifndef OVL_FUSE_LL_REPLY_HPP
#define OVL_FUSE_LL_REPLY_HPP

#include <sys/uio.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fuse/filesystem.hpp"  // FileAttr, FileType (owner: dispatch)
#include "fuse/ll/flags.hpp"    // FopenFlags (owner: abi)
#include "fuse/ll/fuse_abi.hpp" // the wire structs, fuse_notify_code (owner: abi)
#include "fuse/ll/mod.hpp"      // Errno, Generation (owner: llreply)
#include "fuse/ll/request.hpp"  // RequestId, Lock, INodeNo, FileHandle, PollEvents (owner: llreq1)
#include "fuse/time.hpp"        // time_from_system_time (owner: abi)

namespace ovl::fuse::ll {

// fuser: const INLINE_DATA_THRESHOLD: usize = size_of::<u64>() * 4;
inline constexpr size_t INLINE_DATA_THRESHOLD = sizeof(uint64_t) * 4;

// fuser: pub(crate) type ResponseBuf = SmallVec<[u8; INLINE_DATA_THRESHOLD]>;
// Holds up to INLINE_DATA_THRESHOLD bytes without touching the heap, like
// SmallVec; the bytes after that live in a vector. bytes() stays valid until
// the next mutation.
class ResponseBuf {
public:
    ResponseBuf() = default;
    // fuser: ResponseBuf::from_slice(data) -- copies.
    explicit ResponseBuf(std::string_view data);
    // fuser: ResponseBuf::from_vec(data) -- takes the buffer over.
    explicit ResponseBuf(std::string &&data);
    // C++: a moved-from SmalledVec cannot be observed in Rust; here it can, so
    // the source is left EMPTY rather than with the old length over a moved-out
    // buffer (which would send len_ bytes of garbage). Same lesson as the reply
    // layer's moved-from sender: reset the source.
    ResponseBuf(ResponseBuf &&other) noexcept;
    ResponseBuf &operator=(ResponseBuf &&other) noexcept;

    // fuser: SmallVec::len
    size_t len() const { return len_; }
    // fuser: SmallVec::is_empty
    bool is_empty() const { return len_ == 0; }
    // fuser: SmallVec::reserve
    void reserve(size_t additional);
    // fuser: SmallVec::extend_from_slice
    void extend_from_slice(std::string_view data);
    // fuser: SmallVec::resize(len + n, value)
    void resize(size_t new_len, uint8_t value);

    // The bytes. fuser: the slice SmallVec derefs to.
    std::span<const uint8_t> bytes() const;

private:
    void move_to_heap();

    std::array<uint8_t, INLINE_DATA_THRESHOLD> inline_{};
    size_t len_ = 0;
    std::string heap_; // the storage once the bytes did not fit inline
    bool on_heap_ = false;
};

// The slice list of one message lives in ll/mod.hpp (IosliceSink): the reply
// encoders and the notifications both hand their slices to a caller lambda.

// fuser: trait Response (ll/reply.rs 30-50): the errno of an error reply and
// the payload iovecs, which with_iovec() prefixes with the out header.
class Response {
public:
    Response() = default;
    virtual ~Response() = default;
    Response(const Response &) = delete;
    Response &operator=(const Response &) = delete;
    // C++: fuser's Response values are not moved either, but a reply object is
    // returned from the encoders and may be stored (Init::reply does); moving
    // keeps that possible without a second copy of the payload.
    Response(Response &&) = default;
    Response &operator=(Response &&) = default;

    // fuser: fn errno(&self) -> Option<Errno> { None }
    // C++: <errno.h> defines errno as a macro, so the method carries the
    // trailing underscore that every Errno constant carries too.
    virtual std::optional<Errno> errno_() const { return std::nullopt; }
    // fuser: fn payload(&self) -> impl IosliceConcat, the length half
    // (IosliceConcat::sum_len).
    virtual size_t payload_len() const = 0;
    // fuser: fn payload(&self) -> impl IosliceConcat, the slices half.
    virtual void payload(IosliceSink &out) const = 0;
};

// fuser: Response::with_iovec (ll/reply.rs 37-49): the out header for `unique`
// and the response payload as one slice list, handed to `f`.
//
// C++: fuser's (size_of::<header>() + payload_len).try_into()
// .expect("Too much data") panics on a payload that does not fit in u32; the
// port must not abort (AGENTS.md), so such a reply keeps its unique id and is
// sent as EIO with a header-only message instead of a truncated one.
template <class F> decltype(auto) with_iovec(const Response &response, RequestId unique, F &&f) {
    constexpr size_t kHeaderLen = sizeof(abi::fuse_out_header);
    const size_t payload_len = response.payload_len();
    // fuser: header.unique = unique.0
    abi::fuse_out_header header{};
    header.unique = unique.into_u64();
    // fuser: error: self.errno().map_or(0, |e| -e.0.get())
    const std::optional<Errno> err = response.errno_();
    const bool fits = payload_len <= size_t(UINT32_MAX) - kHeaderLen;
    if (fits) {
        // fuser: len: (size_of::<header>() + payload_len).try_into()
        header.error = err.has_value() ? -err->code() : 0;
        header.len = uint32_t(kHeaderLen + payload_len);
    } else {
        // C++: see the comment above -- fuser would panic here instead of
        // sending a length field that lies about the payload.
        header.error = -Errno::EIO_.code();
        header.len = uint32_t(kHeaderLen);
    }
    IosliceSink sink;
    sink.push(&header, sizeof header);
    if (fits) {
        response.payload(sink);
    }
    return f(std::span<const struct iovec>(sink.view()));
}

// fuser: pub(crate) struct ResponseSlice<'a>(pub(crate) &'a [u8]);
class ResponseSlice : public Response {
public:
    explicit ResponseSlice(std::string_view data) : data_(data) {}
    // fuser: payload() -> Option<[IoSlice; 1]>: None for an empty slice.
    size_t payload_len() const override { return data_.size(); }
    void payload(IosliceSink &out) const override;

private:
    std::string_view data_;
};

// fuser: pub(crate) struct ResponseEmpty;
class ResponseEmpty : public Response {
public:
    size_t payload_len() const override { return 0; }
    void payload(IosliceSink &) const override {}
};

// fuser: pub(crate) struct ResponseErrno(pub(crate) Errno);
class ResponseErrno : public Response {
public:
    explicit ResponseErrno(Errno err) : err_(err) {}
    std::optional<Errno> errno_() const override { return err_; }
    size_t payload_len() const override { return 0; }
    void payload(IosliceSink &) const override {}

private:
    Errno err_;
};

namespace detail {

// The body shared by ResponseStruct<S> and its specialisations: one struct,
// written as one slice. fuser: pub(crate) struct ResponseStruct<S>(pub(crate) S)
// with `fn payload(&self) -> [IoSlice; 1] { [IoSlice::new(self.0.as_bytes())] }`.
template <class S> class ResponseStructBase : public Response {
public:
    explicit ResponseStructBase(const S &value) : value_(value) {}
    const S &value() const { return value_; }
    size_t payload_len() const override { return sizeof(S); }
    void payload(IosliceSink &out) const override { out.push(&value_, sizeof value_); }

private:
    S value_;
};

} // namespace detail

// fuser: fn mode_from_kind_and_perm(kind: FileType, perm: u16) -> u32
uint32_t mode_from_kind_and_perm(FileType kind, uint16_t perm);

// fuser: fn fuse_attr_from_attr(attr: &FileAttr) -> abi::fuse_attr
abi::fuse_attr fuse_attr_from_attr(const FileAttr &attr);

// fuser: pub(crate) struct Attr { attr: abi::fuse_attr } with
// `impl From<&FileAttr> for Attr` and `impl From<FileAttr> for Attr`.
struct Attr {
    Attr() = default;
    Attr(const FileAttr &attr) : attr(fuse_attr_from_attr(attr)) {} // NOLINT: From
    abi::fuse_attr attr{};
};

// fuser: pub(crate) struct ResponseStruct<S: IntoBytes + Immutable>(pub(crate) S);
template <class S> class ResponseStruct : public detail::ResponseStructBase<S> {
public:
    explicit ResponseStruct(const S &value) : detail::ResponseStructBase<S>(value) {}
};

// The named constructors of ll/reply.rs (impl ResponseStruct<..>). Each one
// fills the struct field for field in fuser's order, so a struct literal here
// reads like the Rust one.

template <>
class ResponseStruct<abi::fuse_entry_out> : public detail::ResponseStructBase<abi::fuse_entry_out> {
public:
    explicit ResponseStruct(const abi::fuse_entry_out &value)
        : detail::ResponseStructBase<abi::fuse_entry_out>(value) {}
    // fuser: ResponseStruct::new_entry
    static ResponseStruct new_entry(INodeNo ino, Generation generation, const Attr &attr,
                                    Duration attr_ttl, Duration entry_ttl);
};

template <>
class ResponseStruct<abi::fuse_attr_out> : public detail::ResponseStructBase<abi::fuse_attr_out> {
public:
    explicit ResponseStruct(const abi::fuse_attr_out &value)
        : detail::ResponseStructBase<abi::fuse_attr_out>(value) {}
    // fuser: ResponseStruct::new_attr
    static ResponseStruct new_attr(Duration ttl, const Attr &attr);
};

template <>
class ResponseStruct<abi::fuse_open_out> : public detail::ResponseStructBase<abi::fuse_open_out> {
public:
    explicit ResponseStruct(const abi::fuse_open_out &value)
        : detail::ResponseStructBase<abi::fuse_open_out>(value) {}
    // fuser: ResponseStruct::new_open
    static ResponseStruct new_open(FileHandle fh, FopenFlags flags, uint32_t backing_id);
};

template <>
class ResponseStruct<abi::fuse_lk_out> : public detail::ResponseStructBase<abi::fuse_lk_out> {
public:
    explicit ResponseStruct(const abi::fuse_lk_out &value)
        : detail::ResponseStructBase<abi::fuse_lk_out>(value) {}
    // fuser: ResponseStruct::new_lock
    static ResponseStruct new_lock(const Lock &lock);
};

template <>
class ResponseStruct<abi::fuse_bmap_out> : public detail::ResponseStructBase<abi::fuse_bmap_out> {
public:
    explicit ResponseStruct(const abi::fuse_bmap_out &value)
        : detail::ResponseStructBase<abi::fuse_bmap_out>(value) {}
    // fuser: ResponseStruct::new_bmap
    static ResponseStruct new_bmap(uint64_t block);
};

template <>
class ResponseStruct<abi::fuse_write_out> : public detail::ResponseStructBase<abi::fuse_write_out> {
public:
    explicit ResponseStruct(const abi::fuse_write_out &value)
        : detail::ResponseStructBase<abi::fuse_write_out>(value) {}
    // fuser: ResponseStruct::new_write
    static ResponseStruct new_write(uint32_t written);
};

template <>
class ResponseStruct<abi::fuse_statfs_out>
    : public detail::ResponseStructBase<abi::fuse_statfs_out> {
public:
    explicit ResponseStruct(const abi::fuse_statfs_out &value)
        : detail::ResponseStructBase<abi::fuse_statfs_out>(value) {}
    // fuser: ResponseStruct::new_statfs
    static ResponseStruct new_statfs(uint64_t blocks, uint64_t bfree, uint64_t bavail,
                                     uint64_t files, uint64_t ffree, uint32_t bsize,
                                     uint32_t namelen, uint32_t frsize);
};

template <>
class ResponseStruct<abi::fuse_create_out>
    : public detail::ResponseStructBase<abi::fuse_create_out> {
public:
    explicit ResponseStruct(const abi::fuse_create_out &value)
        : detail::ResponseStructBase<abi::fuse_create_out>(value) {}
    // fuser: ResponseStruct::new_create
    static ResponseStruct new_create(Duration ttl, const Attr &attr, Generation generation,
                                     FileHandle fh, FopenFlags flags, uint32_t backing_id);
};

template <>
class ResponseStruct<abi::fuse_poll_out> : public detail::ResponseStructBase<abi::fuse_poll_out> {
public:
    explicit ResponseStruct(const abi::fuse_poll_out &value)
        : detail::ResponseStructBase<abi::fuse_poll_out>(value) {}
    // fuser: ResponseStruct::new_poll
    static ResponseStruct new_poll(PollEvents revents);
};

template <>
class ResponseStruct<abi::fuse_getxattr_out>
    : public detail::ResponseStructBase<abi::fuse_getxattr_out> {
public:
    explicit ResponseStruct(const abi::fuse_getxattr_out &value)
        : detail::ResponseStructBase<abi::fuse_getxattr_out>(value) {}
    // fuser: ResponseStruct::new_xattr_size
    static ResponseStruct new_xattr_size(uint32_t size);
};

template <>
class ResponseStruct<abi::fuse_lseek_out> : public detail::ResponseStructBase<abi::fuse_lseek_out> {
public:
    explicit ResponseStruct(const abi::fuse_lseek_out &value)
        : detail::ResponseStructBase<abi::fuse_lseek_out>(value) {}
    // fuser: ResponseStruct::new_lseek
    static ResponseStruct new_lseek(int64_t offset);
};

// fuser: pub(crate) struct ResponseIoctl<'a> { out, iovs: &'a [IoSlice<'a>] }
class ResponseIoctl : public Response {
public:
    // fuser: ResponseIoctl::new_ioctl(result, iovs)
    // TODO: Are you allowed to send data while result != 0?
    // The caller's iovecs must outlive the reply, as fuser's &'a [IoSlice<'a>]
    // must. C++: fuser's iovs.len().try_into().expect("Too many ioctls") --
    // more than u32::MAX iovecs cannot be built, struct iovec is 16 bytes each.
    ResponseIoctl(int32_t result, std::span<const struct iovec> iovs);
    static ResponseIoctl new_ioctl(int32_t result, std::span<const struct iovec> iovs) {
        return ResponseIoctl(result, iovs);
    }
    size_t payload_len() const override;
    void payload(IosliceSink &out) const override;

private:
    abi::fuse_ioctl_out out_{};
    std::span<const struct iovec> iovs_;
};

class EntListBuf;
class DirEntList;
class DirEntPlusList;

// fuser: pub(crate) struct ResponseData(ResponseBuf), the payload a filesystem
// produces itself (read data, xattr data, a directory listing).
class ResponseData : public Response {
public:
    // fuser: ResponseData::new_data<T: AsRef<[u8]> + Into<Vec<u8>>>(data): copies
    // when the data is small (ResponseBuf::from_slice) and takes the buffer over
    // when it is big (from_vec). The two overloads are that split: the view
    // always copies, the rvalue reference moves a big buffer and copies a small
    // one. Data that is already bytes uses the rvalue overload to keep the
    // single copy fuser's from_vec avoids.
    static ResponseData new_data(std::string_view data);
    static ResponseData new_data(std::string &&data);
    // fuser: ResponseData::new_directory(list: EntListBuf)
    static ResponseData new_directory(EntListBuf list);
    // fuser: impl From<DirEntList> for ResponseData
    explicit ResponseData(DirEntList &&list);
    // fuser: impl From<DirEntPlusList> for ResponseData
    explicit ResponseData(DirEntPlusList &&list);
    size_t payload_len() const override { return buf_.len(); }
    void payload(IosliceSink &out) const override;

    const ResponseBuf &buf() const { return buf_; }

private:
    explicit ResponseData(ResponseBuf buf) : buf_(std::move(buf)) {}
    ResponseBuf buf_;
};

// fuser: pub(crate) struct EntListBuf { max_size: usize, buf: ResponseBuf }
class EntListBuf {
public:
    explicit EntListBuf(size_t max_size) : max_size_(max_size) {}
    // Add an entry to the directory reply buffer. Returns true if the buffer is full.
    // A transparent offset value can be provided for each entry. The kernel uses these
    // value to request the next entries in further readdir calls
    // fuser: push(ent: [&[u8]; 2]) -> bool. fuser debug-asserts that the buffer
    // is 8-byte aligned here; every push pads to 8 bytes, so it cannot fail.
    bool push(const std::array<std::string_view, 2> &ent);

    size_t max_size() const { return max_size_; }
    const ResponseBuf &buf() const { return buf_; }

private:
    friend class ResponseData;
    size_t max_size_;
    ResponseBuf buf_;
};

// fuser: pub(crate) struct DirEntOffset(pub(crate) u64);
struct DirEntOffset {
    uint64_t v = 0;
    constexpr explicit DirEntOffset(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(DirEntOffset a, DirEntOffset b) { return a.v == b.v; }
    friend constexpr bool operator!=(DirEntOffset a, DirEntOffset b) { return a.v != b.v; }
    friend constexpr bool operator<(DirEntOffset a, DirEntOffset b) { return a.v < b.v; }
    friend constexpr bool operator<=(DirEntOffset a, DirEntOffset b) { return a.v <= b.v; }
    friend constexpr bool operator>(DirEntOffset a, DirEntOffset b) { return a.v > b.v; }
    friend constexpr bool operator>=(DirEntOffset a, DirEntOffset b) { return a.v >= b.v; }
};

// fuser: pub(crate) struct DirEntry<T: AsRef<Path>> { ino, offset, kind, name }
// C++: the name is raw bytes (std::string_view), not a Path; fuser only takes
// its bytes (as_os_str().as_bytes()). C++ deviation: the fields are public
// (fuser's are private, with DirEntry::new the only way in); new() is the
// constructor here.
struct DirEntry {
    DirEntry(INodeNo ino, DirEntOffset offset, FileType kind, std::string_view name)
        : ino(ino), offset(offset), kind(kind), name(name) {}

    INodeNo ino;
    DirEntOffset offset;
    FileType kind;
    std::string_view name;
};

// fuser: pub(crate) struct DirEntList(EntListBuf), the readdir payload
class DirEntList {
public:
    explicit DirEntList(size_t max_size) : buf_(max_size) {}
    // Add an entry to the directory reply buffer. Returns true if the buffer is full.
    // A transparent offset value can be provided for each entry. The kernel uses these
    // value to request the next entries in further readdir calls
    bool push(const DirEntry &ent);

    const EntListBuf &buf() const { return buf_; }

private:
    friend class ResponseData;
    EntListBuf buf_;
};

// fuser: pub(crate) struct DirEntryPlus<T: AsRef<Path>> { ino, generation,
// offset, name, entry_valid, attr, attr_valid }; the ino field is unused ("We
// use `attr.ino` instead") but stays, as fuser keeps it.
struct DirEntryPlus {
    DirEntryPlus(INodeNo ino, Generation generation, DirEntOffset offset, std::string_view name,
                 Duration entry_valid, Attr attr, Duration attr_valid)
        : ino(ino), generation(generation), offset(offset), name(name), entry_valid(entry_valid),
          attr(attr), attr_valid(attr_valid) {}

    // fuser: #[allow(unused)] // We use `attr.ino` instead
    INodeNo ino;
    Generation generation;
    DirEntOffset offset;
    std::string_view name;
    Duration entry_valid;
    Attr attr;
    Duration attr_valid;
};

// fuser: pub(crate) struct DirEntPlusList(EntListBuf), the readdirplus payload
class DirEntPlusList {
public:
    explicit DirEntPlusList(size_t max_size) : buf_(max_size) {}
    bool push(const DirEntryPlus &x);

    const EntListBuf &buf() const { return buf_; }

private:
    friend class ResponseData;
    EntListBuf buf_;
};

// static_asserts: the wire layout fuser's own byte tests pin down (ll/reply.rs
// test module). A wrong size or offset changes every reply byte.
static_assert(sizeof(abi::fuse_out_header) == 16,
              "fuse_out_header is len:u32 error:i32 unique:u64");
static_assert(offsetof(abi::fuse_out_header, error) == 4, "fuse_out_header.error at byte 4");
static_assert(offsetof(abi::fuse_out_header, unique) == 8, "fuse_out_header.unique at byte 8");

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_REPLY_HPP
