// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: ll/request.rs -- low-level filesystem operation request.
//
// A request represents information about a filesystem operation the kernel driver wants us to
// perform.
//
// This is the WHOLE header of the file: every type, constant, free function and method of
// fuser's ll/request.rs, both halves. The two translation units that implement it are
//   request_a.cpp -- lines 1-940 of the Rust file: RequestError, the ids (RequestId, INodeNo,
//                     FileHandle, LockOwner, Version), Lock, FilenameInDir, validate_off_t and
//                     the operation structs Lookup .. RemoveXAttr, with their accessors;
//   request_b.cpp -- lines 941-2336: the operation structs Flush .. CuseInit, op::parse, the
//                     Operation variant and its Display, AnyRequest with its TryFrom<&[u8]>, and
//                     the tests.
// Each of the two files defines exactly the members declared here, in Rust order.
//
// Translation cheatsheet (PLAN.md section 3, applied to Rust references):
//   struct X<'a> { .. }         struct X (the lifetime is the lifetime of the byte slice the
//                               accessors read; nothing is owned). `&'a T` becomes `const T&`.
//   &'a OsStr (a name)          std::string_view (raw bytes, no NUL: fetch_str stops before it),
//                               Rust's `name.as_ref()` for a `&Path`: the same view
//   &'a Path                    std::string_view (raw bytes; Rust never validates a Path)
//   &'a [u8]                    std::string_view of bytes (data(), size()); kEmpty for &[]
//   Option<T>                   std::optional<T>
//   Result<T, Errno>            std::expected<T, Errno>
//   Option<Operation<'a>>       std::optional<Operation> (op::parse)
//   Result<Operation, Err>      std::expected<Operation, RequestError> (AnyRequest::operation)
//   Vec<u8> (ResponseData)      std::string of bytes
//   impl Display for `{:#x}`    format_flags_hex()
//   impl Display for `{:o}`     format_octal(); `{:#05o}` -> format_mode5()
//   {} of a Debug-only struct   detail::fmt_via_stream() (operator<< sends `{:?}` to the stream)
//
// Ruling F1 (coordinator, PLAN2 section 7): this header defines in ovl::fuse::ll exactly the
// types of fuser's ll/request.rs, INodeNo / FileHandle / LockOwner / RequestId / Lock
// included; fuse.hpp re-exports them with using-declarations and drops its adapter copies.
// It therefore does NOT include fuse.hpp, and it DECLARES no flag set. Every flag set the
// accessors return is abi's and lives in ll, whatever module it was in Rust (ruling F1):
// FattrFlags, GetattrFlags, ReadFlags, ReleaseFlags, FsyncFlags, PollFlags, AccessFlags,
// RenameFlags, BsdFileFlags in ll/flags.hpp, OpenFlags in ll/open_flags.hpp, PollEvents in
// ll/poll_events.hpp -- all included below, so every TU that includes this header sees one
// definition of each name. fuse.hpp re-exports them for the crate root, as lib.rs does.

#ifndef OVL_FUSE_LL_REQUEST_HPP
#define OVL_FUSE_LL_REQUEST_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

// The kernel-interface structs are INCLUDED, not forward-declared: the operation structs hold
// references to them and op::parse (request_b.cpp) needs the complete types, and this header
// is also the single place both halves of request.* get abi from (fuser: `use
// crate::ll::fuse_abi as abi;`, so `fuse_in_header` below means `abi::fuse_in_header`).
#include "fuse/ll/flags.hpp" // FattrFlags, GetattrFlags, ReadFlags, and the crate-root flag
//                               sets (AccessFlags, RenameFlags, BsdFileFlags, ...) that the
//                               accessors return: abi owns them all, in ll (ruling F1), so
//                               every TU that includes this header sees the same definitions.
#include "fuse/ll/fuse_abi.hpp"   // the wire structs and FUSE_OPCODE (owner: abi)
#include "fuse/ll/mod.hpp"        // Errno, TimeOrNow (owner: llreply)
#include "fuse/ll/open_flags.hpp"   // OpenFlags (owner: abi)
#include "fuse/ll/poll_events.hpp" // PollEvents (owner: abi)
#include "fuse/poll_handle.hpp" // ovl::fuse::PollHandle, notify.rs 13-14 (owner: session)
#include "fuse/time.hpp"        // system_time_from_time (time.rs, owner: abi)

namespace ovl::fuse::ll {

// fuser: ll/request.rs 1378 `-> PollHandle` resolves to crate::notify::PollHandle; that name is
// fuse/poll_handle.hpp's, included above (it declares ovl::fuse::PollHandle and aliases it into
// this namespace). Nothing is declared again here.

// fuser: `use crate::ll::fuse_abi as abi;` (ll/request.rs 24): the operation structs and
// op::parse name the kernel structs and the FUSE_* values through abi. In C++ those structs
// live in this namespace (fuse_abi.hpp, owner: abi), so the alias refers to the enclosing one
// and every `abi::fuse_*` below is `ovl::fuse::ll::fuse_*`: the same names Rust reaches
// through `crate::ll::fuse_abi::*`.
namespace abi = ::ovl::fuse::ll;

// fuser: ll/request.rs 22-26 `use crate::Errno; .. use crate::ll::fuse_abi ..; use
// crate::KernelConfig` and ll/mod.rs's `use`-list. The types are their owners':
//   Errno (llreply, ll/mod.hpp), TimeOrNow (llreply, ll/mod.hpp), OpenFlags (abi,
//   ll/open_flags.hpp), FattrFlags / GetattrFlags / ReadFlags (abi, ll/flags.hpp),
//   KernelConfig (dispatch, fuse/filesystem.hpp, declared before it is used below).
// All of them are declared in THIS namespace, so nothing is imported; request.hpp is part of
// the same ll module Rust keeps in one crate, and ruling F1 puts the module's types here.
class KernelConfig; // fuser: crate::KernelConfig, handed to Init::reply (owner: dispatch)
class ResponseData; // fuser: ll::ResponseData, returned by Init::reply (owner: llreply)

// fuser: notify.rs 13-14 `pub struct PollHandle(pub u64)`: ll/request.rs 1378 names it as
// crate::notify::PollHandle, and it is DECLARED once in C++ -- in src/fuse/poll_handle.hpp
// (owner: session), included at the top of this header, which also aliases the name into this
// namespace. Nothing about it is declared again here: a second declaration in either namespace
// (or a using-declaration that races another header's definition of the same name) is the
// "conflicts with a previous declaration" that dispatch and build measured twice.

// ---------------------------------------------------------------------------
// Newtypes and Value types (fuser: ll/request.rs 51-195)
// ---------------------------------------------------------------------------
//
// Shape of every tuple newtype here (Rust `pub struct X(pub u64);` under `#[derive(..)]
// pub struct X(pub u64)`):
//   - the payload is the public field `v` (Rust: `.0`);
//   - the constructor takes `uint64_t` exactly (a narrower Rust value is cast at the Rust
//     expression it comes from, as `as u64` would be: `INodeNo(-1)` is written
//     `INodeNo(static_cast<uint64_t>(-1))`, and no implicit narrowing conversion happens);
//   - `explicit` for RequestId, as Rust has no implicit u64 -> RequestId; the others keep an
//     implicit constructor and an implicit operator uint64_t, as they may appear where a u64
//     is expected (`u64::from(ino)`, `{:#018x}` of a nodeid);
//   - Debug (`{:?}`) is the plain decimal value of the payload, as Rust's derived Debug of a
//     tuple newtype prints it;
//   - Display is the decimal value for INodeNo, FileHandle, LockOwner and Version ("M.m").

// fuser: #[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash)] pub struct
// RequestId(pub u64).
struct RequestId {
    uint64_t v = 0;
    constexpr RequestId() = default;
    constexpr explicit RequestId(uint64_t value) : v(value) {}
    friend constexpr bool operator==(const RequestId &a, const RequestId &b) { return a.v == b.v; }
    friend constexpr bool operator!=(const RequestId &a, const RequestId &b) { return a.v != b.v; }
    // fuser: impl From<RequestId> for u64
    constexpr uint64_t into_u64() const { return v; }
};

// fuser: /// A newtype for inode numbers
//         ///
//         /// These are generated by the filesystem implementation and returned to the
//         /// kernel in response to a call to `Lookup`, `Create`, `MkNod`, `MkDir` or
//         /// `SymLink`.  The kernel will then pass these numbers back to the filesystem
//         /// implementation when it needs to refer to a given file.  Every request has
//         /// an associated [`INodeNo`], accessible as `Request::nodeid`.
//         ///
//         /// Reference Counting
//         /// ------------------
//         ///
//         /// Every time the kernel receives a given inode number in a response to a
//         /// `Lookup`, `Create`, `MkNod`, `MkDir` or `SymLink` request it increments an
//         /// internal counter for that inode.  The filesystem implementation should do
//         /// the same.  When the kernel is no longer interested in this inode it will
//         /// send a `Forget` message with that counter.  The filesystem implementation
//         /// should decrement its own counter and if it reaches 0 then the inode number
//         /// may be recycled and your filesystem implementation may clean up its
//         /// internal data-structures relating to that inode.
struct INodeNo {
    uint64_t v = 0;
    constexpr INodeNo() = default;
    constexpr INodeNo(uint64_t value)
        : v(value) {}

    // Filesystem root inode number.
    // fuser: pub const ROOT: INodeNo = INodeNo(1);
    static const INodeNo ROOT;

    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(const INodeNo &a, const INodeNo &b) { return a.v == b.v; }
    friend constexpr bool operator!=(const INodeNo &a, const INodeNo &b) { return a.v != b.v; }
    friend constexpr bool operator<(const INodeNo &a, const INodeNo &b) { return a.v < b.v; }
};

// fuser: /// A newtype for file handles
//         ///
//         /// This corresponds to a single file description in a client program.  These
//         /// are generated by the filesystem implementation in replies to `Open`,
//         /// `OpenDir` and `Create` requests.  It's used as a correlation id across
//         /// `Read`, `Write`, `FSync`, `IoCtl`, `Poll`, `FAllocate`, `ReadDir`,
//         /// `FSyncDir`, `GetLk`, `SetLk`, `SetLkW`, `ReadDirPlus`, `Lseek` and
//         /// `CopyFileRange` requests.
//         ///
//         /// A filesystem implementation may store arbitrary data as the [`FileHandle`], as
//         /// long as it fits into 64-bits and doesn't need to change for over the lifetime
//         /// of the [`FileHandle`].  Typically this might consist of an index into an array
//         /// of [`FileHandle`]s that the filesystem implementation maintains.
//         ///
//         /// Filesystems may instead implement stateless file I/O and use `0` as the
//         /// [`FileHandle`] - although this makes it impossible to correctly implement
//         /// resumable `ReadDir` in the presence of mutable directories (see `OpenDir`).
//         ///
//         /// Lifecycle
//         /// ---------
//         ///
//         /// A [`FileHandle`] is owned by one or more file-descriptors (or memory
//         /// mappings) in the client program.  Multiple file descriptors can point to
//         /// the same [`FileHandle`], just as a single `INode` can have multiple
//         /// [`FileHandle`]s open at one time.  Every time a single file-descriptor is
//         /// closed a `Flush` request is made.  This gives filesystem implementations
//         /// an opportunity to return an error message from that `close()` call.  After
//         /// all the file-descriptors are closed that own a given [`FileHandle`] the
//         /// `Release`/`ReleaseDir` request will be made.  This is an opportunity for
//         /// the filesystem implementation to free any internal per-FileHandle data
//         /// structures it has allocated.
struct FileHandle {
    uint64_t v = 0;
    constexpr FileHandle() = default;
    constexpr FileHandle(uint64_t value)
        : v(value) {}

    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(const FileHandle &a, const FileHandle &b) {
        return a.v == b.v;
    }
    friend constexpr bool operator<(const FileHandle &a, const FileHandle &b) { return a.v < b.v; }
};

// fuser: /// A newtype for lock owners
//         ///
//         /// TODO: Document lock lifecycle and how and when to implement file locking.
//         ///
//         /// See `Read`, `Write`, `Release`, `Flush`, `GetLk`, `SetLk`, `SetLkW`.
struct LockOwner {
    uint64_t v = 0;
    constexpr LockOwner() = default;
    constexpr LockOwner(uint64_t value)
        : v(value) {}

    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(const LockOwner &a, const LockOwner &b) { return a.v == b.v; }
    friend constexpr bool operator<(const LockOwner &a, const LockOwner &b) { return a.v < b.v; }
};

// fuser: ll/mod.rs 191-195 /// A newtype for ABI version
//         pub struct Version(pub u32, pub u32);
struct Version {
    // Major version number. C++ deviation: the members carry a trailing underscore because
    // glibc's <sys/sysmacros.h> #defines `major` and `minor` as macros (they expand to
    // gnu_dev_major/gnu_dev_minor), and any TU that includes that header would rewrite these
    // names; the same convention as Errno::EIO_ in fuse.hpp. Rust's field names are major and
    // minor (ll/mod.rs 192-194).
    uint32_t major_ = 0;
    // Minor version number.
    uint32_t minor_ = 0;

    constexpr Version() = default;
    constexpr Version(uint32_t major_value, uint32_t minor_value)
        : major_(major_value), minor_(minor_value) {}

    friend constexpr bool operator==(const Version &a, const Version &b) {
        return a.major_ == b.major_ && a.minor_ == b.minor_;
    }
    friend constexpr bool operator!=(const Version &a, const Version &b) { return !(a == b); }
    // fuser: #[derive(PartialOrd, Ord)] on the tuple: major first, then minor.
    friend constexpr bool operator<(const Version &a, const Version &b) {
        return a.major_ != b.major_ ? a.major_ < b.major_ : a.minor_ < b.minor_;
    }
    friend constexpr bool operator<=(const Version &a, const Version &b) { return !(b < a); }
    // fuser: impl Display for Version: write!(f, "{}.{}", self.0, self.1)
    std::string format() const;
};

// fuser: impl Display for INodeNo / FileHandle / LockOwner: Display::fmt(&self.0, f)
std::string format(const INodeNo &x);
std::string format(const FileHandle &x);
std::string format(const LockOwner &x);
// fuser: impl Debug for the newtypes: the derived `Name(val)` shape is what `{:?}` prints
// only through fuser's Debug wrapper, which prints the same text as the payload's Display
// (`Some(FileHandle(3))`). These are the payload texts, called explicitly by the operation
// Display code (see the note on Operation::format).
std::ostream &operator<<(std::ostream &os, const INodeNo &x);
std::ostream &operator<<(std::ostream &os, const FileHandle &x);
std::ostream &operator<<(std::ostream &os, const LockOwner &x);
std::ostream &operator<<(std::ostream &os, const Version &x);

// ---------------------------------------------------------------------------
// kEmpty: Rust's `&[]` as a data() returns it
// ---------------------------------------------------------------------------

// Rust's empty slice `&[]` has no data pointer of its own: `slice.as_ptr()` on it returns
// core's dangling aligned sentinel, never null, and C++ code that hands `data()` to a syscall
// or a memcpy with len 0 must not get a null pointer from the kernel's own empty case (the
// IOCTL arm with in_size 0, an empty xattr value). struct members of this layer that are
// `&[u8]` default to this view, so an empty payload reads exactly as Rust's `&[]`.
// C++ deviation: Rust spells it `&[]`, C++ cannot (a reference member cannot be left
// uninitialised); the member is a std::string_view whose default-constructed value is
// kEmpty -- which is also what `std::string_view{}` is.
inline constexpr std::string_view kEmpty = std::string_view{};

// ---------------------------------------------------------------------------
// RequestError
// ---------------------------------------------------------------------------

// Error that may occur while reading and parsing a request from the kernel driver.
enum class RequestErrorKind {
    // Not enough data for parsing header (short read).
    ShortReadHeader,
    // Kernel requested an unknown operation.
    UnknownOperation,
    // Not enough data for arguments (short read).
    ShortRead,
    // Insufficient argument data.
    InsufficientData,
};

// fuser: #[derive(Debug)] pub(crate) enum RequestError { ShortReadHeader(usize),
// UnknownOperation(u32), ShortRead(usize, usize), InsufficientData }. C++ deviation: an enum
// with payloads has one integer layout per compiler; a kind plus its operands keeps the
// identity comparison of the Rust tests (`match e { ShortRead(a, b) => .. }`) and leaves the
// std::expected value trivially copyable. a and b are the operands of each variant in Rust
// order (a=len, b=total); 0 when the variant carries none.
class RequestError {
public:
    RequestErrorKind kind() const { return kind_; }
    size_t a() const { return a_; }
    size_t b() const { return b_; }

    // The four constructors of the Rust variants.
    static RequestError ShortReadHeader(size_t len) {
        return RequestError(RequestErrorKind::ShortReadHeader, len, 0);
    }
    static RequestError UnknownOperation(uint32_t opcode) {
        return RequestError(RequestErrorKind::UnknownOperation, opcode, 0);
    }
    static RequestError ShortRead(size_t len, size_t total) {
        return RequestError(RequestErrorKind::ShortRead, len, total);
    }
    static RequestError InsufficientData() {
        return RequestError(RequestErrorKind::InsufficientData, 0, 0);
    }

    // fuser: impl Display for RequestError (ll/request.rs 208-223), byte for byte.
    std::string format() const;
    // fuser: impl error::Error for RequestError: Debug and Display print the same text.
    std::string format_debug() const { return format(); }

private:
    constexpr RequestError(RequestErrorKind kind, size_t a, size_t b)
        : kind_(kind), a_(a), b_(b) {}
    RequestErrorKind kind_;
    size_t a_;
    size_t b_;
};

// let err: RequestError = ..; error!("{err}") / format!("{err}") without format! available:
// `e.to_string()` is standard::to_string(e.format()) (leaf), and `"{}", e` in this package
// calls format() directly. The stream operator is the `{err}` of an ostream-based logger.
inline std::ostream &operator<<(std::ostream &os, const RequestError &e) { return os << e.format(); }

// ---------------------------------------------------------------------------
// Lock, FilenameInDir
// ---------------------------------------------------------------------------

// fuser: struct Lock (ll/request.rs 162-179): the POSIX lock of GetLk/SetLk.
struct Lock {
    // Unfortunately this can't be a std::ops::Range because Range is not Copy:
    // https://github.com/rust-lang/rfcs/issues/2848
    // Rust `(u64, u64)`; the destinations are .first and .second.
    std::pair<uint64_t, uint64_t> range{0, 0};
    // TODO: Make typ an enum
    int32_t typ = 0;
    uint32_t pid = 0;
};

// fuser: impl Lock { fn from_abi(x: &abi::fuse_file_lock) -> Lock } (ll/request.rs 171-179).
Lock lock_from_abi(const abi::fuse_file_lock &x);

// Represents a filename in a directory
// fuser: struct FilenameInDir<'a> (ll/request.rs 197-206).
struct FilenameInDir {
    // The Inode number of the directory
    INodeNo dir{};
    // Name of the file. This refers to a name directly in this directory, rather than any
    // subdirectory so is guaranteed not to contain '\0' or '/'.  It may be literally "." or ".."
    // however.
    std::string_view name;
};

// fuser: impl Display for FilenameInDir (derived through #[derive(Debug)]: RENAME prints
// `{:?}` of it). Its Debug is the derived one: `FilenameInDir { dir: 1, name: "foo" }`.
std::string format_debug(const FilenameInDir &x);
std::ostream &operator<<(std::ostream &os, const FilenameInDir &x);

// ---------------------------------------------------------------------------
// validate_off_t
// ---------------------------------------------------------------------------

// fuser: time.rs system_time_from_time(secs: i64, nsecs: u32) -> SystemTime, the timestamp of
// a fuse_*_in argument. abi's time.hpp defines it inline in ovl::fuse::ll, because time is a
// crate-root module of the same crate ll belongs to (ruling F1).

// Rust `{:?}` of a `SystemTime` (std 1.8x): "SystemTime { tv_sec: <i64>, tv_nsec: <i64> }".
// Needed by SetAttr's Display (CRTIME/CHGTIME/BKUPTIME/ATIME/MTIME/CTIME in `{:?}`).
std::string debug_system_time(std::chrono::system_clock::time_point t);

// fuser: fn validate_off_t(name: &'static str, value: u64) -> Result<(), Errno>
// (ll/request.rs 227-235): Err(EINVAL) and the warn! line for a value above i64::MAX.
std::expected<void, Errno> validate_off_t(std::string_view name, uint64_t value);

// ---------------------------------------------------------------------------
// mod op: the operation structs
// ---------------------------------------------------------------------------
//
// fuser: mod op { .. } (ll/request.rs 237-1877), then `use op::*` (1878): its items are
// `super::`-visible and are re-exported into ll::request. C++ has no module-private items, so
// they are declared in ll::op and brought into ll by using-declarations at the end of this
// header (fuser's `use op::*`), which is what the enclosing namespaces present.

// Formatting helpers of the two halves (fuser: the parts of the Display/Debug impls that more
// than one op needs). Declared here so both request_a.cpp and request_b.cpp can use them; each
// is implemented where the Rust code that needs it lives.

// fuser: the text `{:?}` gives a tuple struct with one field, "Name(inner)": the Debug derive
// of FileHandle/LockOwner/INodeNo/RequestId/Version (``Name(<field's Debug>)``, a number),
// filenames and FilenameInDir embed it. `inner` is the field already rendered.
std::string debug_tuple(std::string_view name, std::string_view inner);

// fuser: `{:?}` of an `Option<T>` (core's impl, independent of T's Debug): "Some(<Debug of
// T>)" / "None". Rust formats the payload through T's Debug and the value's Display is never
// used, which the oracle measured: `self.mode()` is `Some(2541)`, `Some(FileHandle(77))`,
// "Some(SpecificTime(SystemTime { tv_sec: -4, tv_nsec: 300000000 }))".
std::string debug_opt_file_handle(const std::optional<FileHandle> &h);
std::string debug_opt_bsd_flags(const std::optional<BsdFileFlags> &f);
std::string debug_opt_time_or_now(const std::optional<TimeOrNow> &t);
std::string debug_opt_system_time(const std::optional<std::chrono::system_clock::time_point> &t);
// `Some(644)` / "None" for the Option<u32> and Option<u64> of SetAttr's Display.
std::string debug_opt_u32(const std::optional<uint32_t> &v);
std::string debug_opt_u64(const std::optional<uint64_t> &v);

// fuser: `{:#05o}` of a mode: at least 3 octal digits with the 0o/0b/0x prefix, e.g. "0o644",
// "0o600"; Rust pads to width 5 including the prefix. Used by MKNOD/MKDIR/CREATE/ACCESS.
std::string format_hash_05o(uint32_t v);

// fuser: enum Operation (ll/request.rs 1882), the operand and result of op::parse. Declared
// here, before namespace op, because op::parse's signature names it while the variant of
// payload structs is still being built; a declaration inside op would name op::Operation.
struct Operation;

namespace op {

// fuser: op imports the crate-root names by `use crate::AccessFlags; .. use crate::Errno;`
// (ll/request.rs 250-278); they are declared in this namespace already (see the note above op).

// Look up a directory entry by name and get its attributes.
//
// Implementations allocate and assign [`INodeNo`]s in this request.  Learn more
// about `INode` lifecycle and the relationship between [`Lookup`] and [`Forget`] in the
// documentation for [`INodeNo`].
struct Lookup {
    // Rust: #[expect(dead_code)] header: &'a fuse_in_header (no accessor; the request layer's
    // AnyRequest keeps the header). Not stored: an unused member would still have to be
    // constructed, and the reference is not needed by name().
    // name: &'a OsStr
    std::string_view name_;

    // fuser: fn name(&self) -> &'a Path
    std::string_view name() const { return name_; }
};

// Forget about an inode.
//
// The `nlookup` parameter indicates the number of lookups previously performed on
// this inode. If the filesystem implements inode lifetimes, it is recommended that
// inodes acquire a single reference on each lookup, and lose nlookup references on
// each forget. The filesystem may ignore forget calls, if the inodes don't need to
// have a limited lifetime.
//
// Learn more about `INode` lifecycle in the documentation for [`INodeNo`].
//
// On unmount it is not guaranteed, that all referenced inodes will receive a forget
// message.
struct Forget {
    // fuser: arg: &'a fuse_forget_in
    const abi::fuse_forget_in &arg;

    // The number of lookups previously performed on this inode
    // fuser: fn nlookup(&self) -> u64
    uint64_t nlookup() const { return arg.nlookup; }
};

// Get file attributes.
struct GetAttr {
    // fuser: arg: &'a fuse_getattr_in
    const abi::fuse_getattr_in &arg;

    // Returns the getattr flags.
    // fuser: fn getattr_flags(&self) -> GetattrFlags
    GetattrFlags getattr_flags() const;
    // fuser: fn file_handle(&self) -> Option<FileHandle>
    std::optional<FileHandle> file_handle() const;
};

// Set file attributes.
struct SetAttr {
    // fuser: arg: &'a fuse_setattr_in
    const abi::fuse_setattr_in &arg;

    // fuser: fn valid(&self) -> FattrFlags (private in Rust)
    FattrFlags valid() const;
    // fuser: fn mode(&self) -> Option<u32>. The accessor and abi::fuse_setattr_in's field
    // `mode` are members of different structs, so both keep the Rust name and nothing shadows
    // anything: `x.mode()` reads the request's, `x.arg.mode` the wire field.
    std::optional<uint32_t> mode() const;
    // fuser: fn uid(&self) -> Option<u32>
    std::optional<uint32_t> uid() const;
    // fuser: fn gid(&self) -> Option<u32>
    std::optional<uint32_t> gid() const;
    // fuser: fn size(&self) -> Option<u64>
    std::optional<uint64_t> size() const;
    // fuser: fn atime(&self) -> Option<TimeOrNow>
    std::optional<TimeOrNow> atime() const;
    // fuser: fn mtime(&self) -> Option<TimeOrNow>
    std::optional<TimeOrNow> mtime() const;
    // fuser: fn ctime(&self) -> Option<SystemTime>
    std::optional<std::chrono::system_clock::time_point> ctime() const;
    // The value set by the [`Open`] method. See [`FileHandle`].
    //
    // This will only be set if the user passed a file-descriptor to set the
    // attributes - i.e. they used [`libc::fchmod`] rather than [`libc::chmod`].
    // fuser: fn file_handle(&self) -> Option<FileHandle>
    std::optional<FileHandle> file_handle() const;
    // fuser: fn crtime(&self) -> Option<SystemTime>
    std::optional<std::chrono::system_clock::time_point> crtime() const;
    // fuser: fn chgtime(&self) -> Option<SystemTime>
    std::optional<std::chrono::system_clock::time_point> chgtime() const;
    // fuser: fn bkuptime(&self) -> Option<SystemTime>
    std::optional<std::chrono::system_clock::time_point> bkuptime() const;
    // fuser: fn flags(&self) -> Option<BsdFileFlags>
    std::optional<BsdFileFlags> flags() const;

    // TODO: Why does *set*attr want to have an attr response?

    // fuser: impl Display for SetAttr
    std::string format() const;
};

// Read symbolic link.
struct ReadLink {};

// Create a symbolic link.
struct SymLink {
    // fuser: target: &'a Path, link_name: &'a Path
    std::string_view target_;
    std::string_view link_name_;

    // fuser: fn target(&self) -> &'a Path
    std::string_view target() const { return target_; }
    // fuser: fn link_name(&self) -> &'a Path
    std::string_view link_name() const { return link_name_; }
};

// Create file node.
// Create a regular file, character device, block device, fifo or socket node.
struct MkNod {
    // fuser: arg: &'a fuse_mknod_in, name: &'a Path
    const abi::fuse_mknod_in &arg;
    std::string_view name_;

    // fuser: fn name(&self) -> &'a Path
    std::string_view name() const { return name_; }
    // fuser: fn mode(&self) -> u32
    uint32_t mode() const { return arg.mode; }
    // fuser: fn umask(&self) -> u32
    uint32_t umask() const { return arg.umask; }
    // fuser: fn rdev(&self) -> u32
    uint32_t rdev() const { return arg.rdev; }
};

// Create a directory.
struct MkDir {
    // fuser: arg: &'a fuse_mkdir_in, name: &'a Path
    const abi::fuse_mkdir_in &arg;
    std::string_view name_;

    // fuser: fn name(&self) -> &'a Path
    std::string_view name() const { return name_; }
    // fuser: fn mode(&self) -> u32
    uint32_t mode() const { return arg.mode; }
    // fuser: fn umask(&self) -> u32
    uint32_t umask() const { return arg.umask; }
};

// Remove a file.
struct Unlink {
    // fuser: name: &'a Path
    std::string_view name_;

    // fuser: fn name(&self) -> &'a Path
    std::string_view name() const { return name_; }
};

// Remove a directory.
struct RmDir {
    // fuser: pub(crate) name: &'a Path (the field itself is pub(crate), besides the accessor:
    // Operation's Display prints x.name, and the dispatch reads it too)
    std::string_view name_;

    // fuser: fn name(&self) -> &'a Path
    std::string_view name() const { return name_; }
};

// Rename a file.
struct Rename {
    // fuser: header: &'a fuse_in_header, arg: &'a fuse_rename_in, name: &'a Path,
    // newname: &'a Path
    const abi::fuse_in_header &header;
    const abi::fuse_rename_in &arg;
    std::string_view name_;
    std::string_view newname_;

    // fuser: fn src(&self) -> FilenameInDir<'a>
    FilenameInDir src() const;
    // fuser: fn dest(&self) -> FilenameInDir<'a>
    FilenameInDir dest() const;
};

// Create a hard link.
struct Link {
    // fuser: header: &'a fuse_in_header, arg: &'a fuse_link_in, name: &'a Path
    const abi::fuse_in_header &header;
    const abi::fuse_link_in &arg;
    std::string_view name_;

    // This is the inode no of the file to be linked.  The inode number in
    // the fuse header is of the directory that it will be linked into.
    // fuser: fn inode_no(&self) -> INodeNo
    INodeNo inode_no() const { return INodeNo(arg.oldnodeid); }
    // fuser: fn dest(&self) -> FilenameInDir<'a>
    FilenameInDir dest() const;
};

// Open a file.
//
// Open flags (with the exception of `O_CREAT`, `O_EXCL`, `O_NOCTTY` and `O_TRUNC`) are
// available in flags. Filesystem may store an arbitrary file handle (pointer, index,
// etc) in fh, and use this in other all other file operations (read, write, flush,
// release, fsync). Filesystem may also implement stateless file I/O and not store
// anything in fh. There are also some flags (`direct_io`, `keep_cache`) which the
// filesystem may set, to change the way the file is opened. See `fuse_file_info`
// structure in <`fuse_common.h`> for more details.
struct Open {
    // fuser: arg: &'a fuse_open_in
    const abi::fuse_open_in &arg;

    // fuser: fn flags(&self) -> OpenFlags
    OpenFlags flags() const { return OpenFlags(arg.flags); }
};

// Read data.
//
// Read should send exactly the number of bytes requested except on EOF or error,
// otherwise the rest of the data will be substituted with zeroes. An exception to
// this is when the file has been opened in `direct_io` mode, in which case the
// return value of the read system call will reflect the return value of this
// operation.
struct Read {
    // fuser: arg: &'a fuse_read_in
    const abi::fuse_read_in &arg;

    // The value set by the [Open] method.
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn offset(&self) -> Result<u64, Errno>
    std::expected<uint64_t, Errno> offset() const;
    // fuser: fn size(&self) -> u32
    uint32_t size() const { return arg.size; }
    // Only supported with ABI >= 7.9
    // fuser: fn lock_owner(&self) -> Option<LockOwner>
    std::optional<LockOwner> lock_owner() const;
    // The file flags, such as `O_SYNC`. Only supported with ABI >= 7.9
    // fuser: fn flags(&self) -> OpenFlags
    OpenFlags flags() const { return OpenFlags(arg.flags); }
    // fuser: fn read_flags(&self) -> ReadFlags
    ReadFlags read_flags() const;
};

// Write data.
//
// Write should return exactly the number of bytes requested except on error. An
// exception to this is when the file has been opened in `direct_io` mode, in
// which case the return value of the write system call will reflect the return
// value of this operation.
struct Write {
    // fuser: arg: &'a fuse_write_in, data: &'a [u8]
    const abi::fuse_write_in &arg;
    std::string_view data_;

    // The value set by the [Open] method.
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn offset(&self) -> Result<u64, Errno>
    std::expected<uint64_t, Errno> offset() const;
    // fuser: fn data(&self) -> &'a [u8]
    std::string_view data() const { return data_; }
    // Will contain `FUSE_WRITE_CACHE`, if this write is from the page cache. If set,
    // the pid, uid, gid, and fh may not match the value that would have been sent if write caching
    // is disabled
    // fuser: fn write_flags(&self) -> WriteFlags
    WriteFlags write_flags() const;
    // `lock_owner`: only supported with ABI >= 7.9
    // fuser: fn lock_owner(&self) -> Option<LockOwner>
    std::optional<LockOwner> lock_owner() const;
    // flags: these are the file flags, such as `O_SYNC`. Only supported with ABI >= 7.9
    // fuser: fn flags(&self) -> OpenFlags
    OpenFlags flags() const { return OpenFlags(arg.flags); }
};

// Get file system statistics.
struct StatFs {};

// Release an open file.
//
// Release is called when there are no more references to an open file: all file
// descriptors are closed and all memory mappings are unmapped. For every [`Open`]
// call there will be exactly one release call. The filesystem may reply with an
// error, but error values are not returned to `close()` or `munmap()` which
// triggered the release.
struct Release {
    // fuser: arg: &'a fuse_release_in
    const abi::fuse_release_in &arg;

    // Release flags.
    // fuser: fn release_flags(&self) -> ReleaseFlags
    ReleaseFlags release_flags() const;
    // fuser: fn flush(&self) -> bool
    bool flush() const;
    // The value set by the [`Open`] method.
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // The same flags as for open.
    // fuser: fn flags(&self) -> OpenFlags
    OpenFlags flags() const { return OpenFlags(arg.flags); }
    // fuser: fn lock_owner(&self) -> Option<LockOwner>
    std::optional<LockOwner> lock_owner() const;
};

// Synchronize file contents.
struct FSync {
    // fuser: arg: &'a fuse_fsync_in
    const abi::fuse_fsync_in &arg;

    // The value set by the [`Open`] method.
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // If set only the user data should be flushed, not the meta data.
    // fuser: fn fdatasync(&self) -> bool
    bool fdatasync() const;
};

// Set an extended attribute.
struct SetXAttr {
    // fuser: arg: &'a fuse_setxattr_in, name: &'a OsStr, value: &'a [u8]
    const abi::fuse_setxattr_in &arg;
    std::string_view name_;
    std::string_view value_;

    // fuser: fn name(&self) -> &'a OsStr
    std::string_view name() const { return name_; }
    // fuser: fn value(&self) -> &'a [u8]
    std::string_view value() const { return value_; }
    // TODO: Document what are valid flags
    // fuser: fn flags(&self) -> i32
    int32_t flags() const { return arg.flags; }
    // This will always be 0 except on `MacOS`.  It's recommended that
    // implementations return EINVAL if this is not 0.
    // fuser: fn position(&self) -> u32
    uint32_t position() const;
};

// Type for [`GetXAttrSizeEnum::GetSize`].
//
// Represents a request from the user to get the size of the data stored in the `XAttr`.
struct GetXAttrSize {};

// Return type for [`GetXAttr::size`].
// fuser: pub(crate) enum GetXAttrSizeEnum { GetSize(GetXAttrSize), Size(NonZeroU32) }. The
// payloads are GetXAttrSize() (no fields) and a NonZeroU32, i.e. a u32 known to be non-zero:
// v is the value, guaranteed != 0 by the constructor the C++ code uses.
struct GetXAttrSizeEnum {
    enum class Kind {
        // User is requesting the size of the data stored in the `XAttr`
        GetSize,
        // User is requesting the data stored in the `XAttr`.  If the data will fit
        // in this number of bytes it should be returned, otherwise return [`Err(Errno::ERANGE)`].
        Size,
    };

    Kind kind = Kind::GetSize;
    // The payload of Size (a NonZeroU32; meaningless for GetSize).
    uint32_t v = 0;

    // fuser: GetXAttrSizeEnum::GetSize(GetXAttrSize())
    static GetXAttrSizeEnum GetSize(GetXAttrSize) { return GetXAttrSizeEnum{Kind::GetSize, 0}; }
    // fuser: GetXAttrSizeEnum::Size(NonZeroU32)
    static GetXAttrSizeEnum Size(uint32_t nonzero) {
        return GetXAttrSizeEnum{Kind::Size, nonzero};
    }
};

// Get an extended attribute.
//
// If the requested `XAttr` doesn't exist, return [`Err(Errno::NO_XATTR)`] which will
// map to the right platform-specific error code.
struct GetXAttr {
    // fuser: arg: &'a fuse_getxattr_in, name: &'a OsStr
    const abi::fuse_getxattr_in &arg;
    std::string_view name_;

    // Name of the `XAttr`
    // fuser: fn name(&self) -> &'a OsStr
    std::string_view name() const { return name_; }
    // See [`GetXAttrSizeEnum`].
    //
    // You only need to check this value as an optimisation where there's a
    // cost difference between checking the size of the data stored in an `XAttr`
    // and actually providing the data.  Otherwise just call [`reply()`] with the
    // data and it will do the right thing.
    // fuser: fn size(&self) -> GetXAttrSizeEnum
    GetXAttrSizeEnum size() const;
    // The size of the buffer the user has allocated to store the `XAttr` value.
    // fuser: fn size_u32(&self) -> u32
    uint32_t size_u32() const { return arg.size; }
};

// List extended attribute names.
struct ListXAttr {
    // fuser: arg: &'a fuse_getxattr_in
    const abi::fuse_getxattr_in &arg;

    // The size of the buffer the caller has allocated to receive the list of
    // `XAttrs`.  If this is 0 the user is just probing to find how much space is
    // required to fit the whole list.
    //
    // You don't need to worry about this except as an optimisation.
    // fuser: fn size(&self) -> u32
    uint32_t size() const { return arg.size; }
};

// Remove an extended attribute.
//
// Return [`Err(Errno::NO_XATTR)`] if the xattr doesn't exist
// Return [`Err(Errno::ENOTSUP)`] if this filesystem doesn't support `XAttrs`
struct RemoveXAttr {
    // fuser: name: &'a OsStr
    std::string_view name_;

    // Name of the `XAttr` to remove
    // fuser: fn name(&self) -> &'a OsStr
    std::string_view name() const { return name_; }
};

// ---- op, second half (translated by llreq2 in request_b.cpp, ll/request.rs 941-1877) ----

// Flush method.
//
// This is called on each `close()` of the opened file. Since file descriptors can
// be duplicated (dup, dup2, fork), for one open call there may be many flush
// calls. Filesystems shouldn't assume that flush will always be called after some
// writes, or that if will be called at all.
//
// NOTE: the name of the method is misleading, since (unlike `fsync`) the filesystem
// is not forced to flush pending writes. One reason to flush data, is if the
// filesystem wants to return write errors. If the filesystem supports file locking
// operations (`setlk`, `getlk`) it should remove all locks belonging to `lock_owner`.
struct Flush {
    // fuser: arg: &'a fuse_flush_in
    const abi::fuse_flush_in &arg;

    // The value set by the open method
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn lock_owner(&self) -> LockOwner
    LockOwner lock_owner() const { return LockOwner(arg.lock_owner); }
};

struct Init {
    // fuser: header: &'a fuse_in_header, arg: Box<fuse_init_in>
    // Unlike other operation we put this in a box,
    // because we memcopy prefix into it instead of casting.
    // The copy lives in the Init: `header` is not stored because no accessor reads it, and
    // version() reads the arg's own major/minor (arg.major, arg.minor), which op::parse
    // filled from the header's prefix before opcode dispatch.
    const abi::fuse_in_header &header;
    abi::fuse_init_in arg;

    // fuser: fn capabilities(&self) -> InitFlags
    InitFlags capabilities() const;
    // fuser: fn max_readahead(&self) -> u32
    uint32_t max_readahead() const { return arg.max_readahead; }
    // fuser: fn version(&self) -> super::Version
    Version version() const { return Version(arg.major, arg.minor); }

    // fuser: fn reply(&self, config: &crate::KernelConfig) -> ResponseData (ll/request.rs
    // 998-1032), where ResponseData is ll::ResponseData (ll/reply.rs, owner: llreply, included
    // by request_b.cpp which defines this function). A return type may be incomplete in a
    // declaration, so the include cycle reply.hpp -> request.hpp is not closed here.
    ResponseData reply(const KernelConfig &config) const;

    // Reply with only our version, used when kernel major version > our major version.
    // The kernel will then send a second INIT request with a compatible version.
    // fuser: fn reply_version_only(&self) -> ResponseData
    ResponseData reply_version_only() const;
};

// Open a directory.
//
// Filesystem may store an arbitrary file handle (pointer, index, etc) in fh, and
// use this in other all other directory stream operations ([`ReadDir`], [`ReleaseDir`],
// [`FSyncDir`]). Filesystem may also implement stateless directory I/O and not store
// anything in `fh`, though that makes it impossible to implement standard conforming
// directory stream operations in case the contents of the directory can change
// between [`OpenDir`] and [`ReleaseDir`].
//
// TODO: Document how to implement "standard conforming directory stream operations"
struct OpenDir {
    // fuser: arg: &'a fuse_open_in
    const abi::fuse_open_in &arg;

    // Flags as passed to open
    // fuser: fn flags(&self) -> OpenFlags
    OpenFlags flags() const;
};

// Read directory.
struct ReadDir {
    // fuser: arg: &'a fuse_read_in
    const abi::fuse_read_in &arg;

    // The value set by the [`OpenDir`] method.
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn offset(&self) -> u64
    uint64_t offset() const { return arg.offset; }
    // fuser: fn size(&self) -> u32
    uint32_t size() const { return arg.size; }
};

// Release an open directory.
//
// For every [`OpenDir`] call there will be exactly one [`ReleaseDir`] call.
struct ReleaseDir {
    // fuser: arg: &'a fuse_release_in
    const abi::fuse_release_in &arg;

    // The value set by the [`OpenDir`] method.
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // Release flags.
    // fuser: fn release_flags(&self) -> ReleaseFlags
    ReleaseFlags release_flags() const;
    // fuser: fn flush(&self) -> bool
    bool flush() const;
    // fuser: fn lock_owner(&self) -> Option<LockOwner>
    std::optional<LockOwner> lock_owner() const;
    // fuser: fn flags(&self) -> OpenFlags
    OpenFlags flags() const;
};

// Synchronize directory contents.
struct FSyncDir {
    // fuser: arg: &'a fuse_fsync_in
    const abi::fuse_fsync_in &arg;

    // The value set by the [`OpenDir`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // If set, then only the directory contents should be flushed, not the meta data.
    // fuser: fn fdatasync(&self) -> bool
    bool fdatasync() const;
};

// Test for a POSIX file lock.
struct GetLk {
    // fuser: arg: &'a fuse_lk_in
    const abi::fuse_lk_in &arg;

    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn lock(&self) -> Lock
    Lock lock() const { return lock_from_abi(arg.lk); }
    // fuser: fn lock_owner(&self) -> LockOwner
    LockOwner lock_owner() const { return LockOwner(arg.owner); }
};

// Acquire, modify or release a POSIX file lock.
//
// For POSIX threads (NPTL) there's a 1-1 relation between pid and owner, but
// otherwise this is not always the case.  For checking lock ownership,
// 'fi->owner' must be used. The `l_pid` field in 'struct `flock`' should only be
// used to fill in this field in `getlk()`. Note: if the locking methods are not
// implemented, the kernel will still allow file locking to work locally.
// Hence these are only interesting for network filesystems and similar.
struct SetLk {
    // fuser: arg: &'a fuse_lk_in, wait: bool
    const abi::fuse_lk_in &arg;
    // If true, block until the lock can be acquired (SETLKW).
    // If false, return immediately if the lock cannot be acquired (SETLK).
    bool wait = false;

    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn lock(&self) -> Lock
    Lock lock() const { return lock_from_abi(arg.lk); }
    // fuser: fn lock_owner(&self) -> LockOwner
    LockOwner lock_owner() const { return LockOwner(arg.owner); }
    // If true, block until the lock can be acquired (SETLKW).
    // If false, return immediately if the lock cannot be acquired (SETLK).
    // fuser: fn sleep(&self) -> bool
    bool sleep() const { return wait; }
};

// Check file access permissions.
//
// This will be called for the `access()` system call. If the `default_permissions`
// mount option is given, this method is not called.
struct Access {
    // fuser: arg: &'a fuse_access_in
    const abi::fuse_access_in &arg;

    // fuser: fn mask(&self) -> AccessFlags
    AccessFlags mask() const;
};

// Create and open a file.
//
// If the file does not exist, first create it with the specified mode, and then
// open it. Open flags (with the exception of `O_NOCTTY`) are available in flags.
// Filesystem may store an arbitrary file handle (pointer, index, etc) in fh,
// and use this in other all other file operations ([`Read`], [`Write`], [`Flush`], [`Release`],
// [`FSync`]). There are also some flags (`direct_io`, `keep_cache`) which the
// filesystem may set, to change the way the file is opened. See `fuse_file_info`
// structure in <`fuse_common.h`> for more details. If this method is not
// implemented or under Linux kernel versions earlier than 2.6.15, the [`MkNod`]
// and [`Open`] methods will be called instead.
struct Create {
    // fuser: arg: &'a fuse_create_in, name: &'a Path
    const abi::fuse_create_in &arg;
    std::string_view name_;

    // fuser: fn name(&self) -> &'a Path
    std::string_view name() const { return name_; }
    // fuser: fn mode(&self) -> u32
    uint32_t mode() const { return arg.mode; }
    // Flags as passed to the `create()` call
    // fuser: fn flags(&self) -> i32
    int32_t flags() const { return arg.flags; }
    // fuser: fn umask(&self) -> u32
    uint32_t umask() const { return arg.umask; }
};

// If a process issuing a FUSE filesystem request is interrupted, the
// following will happen:
//
//   1) If the request is not yet sent to userspace AND the signal is
//      fatal (SIGKILL or unhandled fatal signal), then the request is
//      dequeued and returns immediately.
//
//   2) If the request is not yet sent to userspace AND the signal is not
//      fatal, then an 'interrupted' flag is set for the request.  When
//      the request has been successfully transferred to userspace and
//      this flag is set, an INTERRUPT request is queued.
//
//   3) If the request is already sent to userspace, then an INTERRUPT
//      request is queued.
//
// [`Interrupt`] requests take precedence over other requests, so the
// userspace filesystem will receive queued [`Interrupt`]s before any others.
//
// The userspace filesystem may ignore the [`Interrupt`] requests entirely,
// or may honor them by sending a reply to the **original** request, with
// the error set to [`Errno::EINTR`].
//
// It is also possible that there's a race between processing the
// original request and its [`Interrupt`] request.  There are two
// possibilities:
//
// 1. The [`Interrupt`] request is processed before the original request is
//    processed
//
// 2. The [`Interrupt`] request is processed after the original request has
//    been answered
//
// If the filesystem cannot find the original request, it should wait for
// some timeout and/or a number of new requests to arrive, after which it
// should reply to the [`Interrupt`] request with an [`Errno::EAGAIN`] error.
// In case (1) the [`Interrupt`] request will be requeued.  In case (2) the
// [`Interrupt`] reply will be ignored.
struct Interrupt {
    // fuser: arg: &'a fuse_interrupt_in
    const abi::fuse_interrupt_in &arg;

    // fuser: fn unique(&self) -> RequestId
    RequestId unique() const { return RequestId(arg.unique); }
};

// Map block index within file to block index within device.
// Note: This makes sense only for block device backed filesystems mounted
// with the `blkdev` option
struct BMap {
    // fuser: arg: &'a fuse_bmap_in
    const abi::fuse_bmap_in &arg;

    // fuser: fn block_size(&self) -> u32
    uint32_t block_size() const { return arg.blocksize; }
    // fuser: fn block(&self) -> u64
    uint64_t block() const { return arg.block; }
};

struct Destroy {};

// Control device
struct IoCtl {
    // fuser: arg: &'a fuse_ioctl_in, data: &'a [u8]
    const abi::fuse_ioctl_in &arg;
    std::string_view data_;

    // fuser: fn in_data(&self) -> &[u8]
    std::string_view in_data() const;
    // fuser: fn unrestricted(&self) -> bool
    bool unrestricted() const;
    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn flags(&self) -> IoctlFlags
    IoctlFlags flags() const;
    // TODO: What does this mean?
    // fuser: fn command(&self) -> u32
    uint32_t command() const { return arg.cmd; }
    // fuser: fn out_size(&self) -> u32
    uint32_t out_size() const { return arg.out_size; }
};

// Poll.
struct Poll {
    // fuser: arg: &'a fuse_poll_in
    const abi::fuse_poll_in &arg;

    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }

    // The unique id used for the poll context by the kernel
    // fuser: fn kernel_handle(&self) -> PollHandle (defined in request_b.cpp, where the type is
    // complete)
    PollHandle kernel_handle() const;

    // The requested poll events
    // fuser: fn events(&self) -> PollEvents
    PollEvents events() const;

    // The poll request's flags
    // fuser: fn flags(&self) -> PollFlags
    PollFlags flags() const;
};

// `NotifyReply`.  TODO: currently unsupported by fuser
struct NotifyReply {
    // fuser: arg: &'a [u8] (no accessor reads it)
    std::string_view arg_;
};

// `BatchForget`: TODO: merge with Forget
struct BatchForget {
    // fuser: arg: &'a fuse_batch_forget_in, nodes: &'a [fuse_forget_one]
    const abi::fuse_batch_forget_in &arg;
    // The fuse_forget_one array, `arg.count` elements of sizeof(fuse_forget_one) bytes.
    std::string_view nodes_;

    // fuser: fn nodes(&self) -> &'a [fuse_forget_one]
    std::string_view nodes() const { return nodes_; }
};

// Preallocate or deallocate space to a file
//
// Implementations should return EINVAL if offset or length are < 0
struct FAllocate {
    // fuser: arg: &'a fuse_fallocate_in
    const abi::fuse_fallocate_in &arg;

    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn offset(&self) -> Result<u64, Errno>
    std::expected<uint64_t, Errno> offset() const;
    // fuser: fn len(&self) -> Result<u64, Errno>
    std::expected<uint64_t, Errno> len() const;
    // `mode` as passed to fallocate.  See `man 2 fallocate`
    // fuser: fn mode(&self) -> i32
    int32_t mode() const { return arg.mode; }
};

// Read directory.
//
// TODO: Document when this is called rather than `ReadDir`
struct ReadDirPlus {
    // fuser: arg: &'a fuse_read_in
    const abi::fuse_read_in &arg;

    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn offset(&self) -> u64
    uint64_t offset() const { return arg.offset; }
    // fuser: fn size(&self) -> u32
    uint32_t size() const { return arg.size; }
};

// Rename a file.
//
// TODO: Document the differences to [`Rename`] and [`Exchange`]
struct Rename2 {
    // fuser: arg: &'a fuse_rename2_in, name: &'a Path, newname: &'a Path, old_parent: INodeNo
    const abi::fuse_rename2_in &arg;
    std::string_view name_;
    std::string_view newname_;
    INodeNo old_parent;

    // fuser: fn from(&self) -> FilenameInDir<'a>. `from` is a C++ keyword context (`static
    // cast`-free conversion is spelled `from`), so the member is from_name(); the Rust line
    // that calls x.from() reads x.from_name().
    FilenameInDir from_name() const;
    // fuser: fn to(&self) -> FilenameInDir<'a>
    FilenameInDir to() const;
    // Flags as passed to renameat2.  As of Linux 3.18 this is
    // [`libc::RENAME_EXCHANGE`], [`libc::RENAME_NOREPLACE`] and
    // [`libc::RENAME_WHITEOUT`].  If you don't handle a particular flag
    // reply with an EINVAL error.
    // fuser: fn flags(&self) -> crate::RenameFlags
    RenameFlags flags() const;
};

// Reposition read/write file offset
//
// TODO: Document when you need to implement this.  Read and Write provide the offset anyway.
struct Lseek {
    // fuser: arg: &'a fuse_lseek_in
    const abi::fuse_lseek_in &arg;

    // The value set by the [`Open`] method. See [`FileHandle`].
    // fuser: fn file_handle(&self) -> FileHandle
    FileHandle file_handle() const { return FileHandle(arg.fh); }
    // fuser: fn offset(&self) -> i64
    int64_t offset() const { return arg.offset; }
    // TODO: Make this return an enum
    // fuser: fn whence(&self) -> i32
    int32_t whence() const { return arg.whence; }
};

// Copy the specified range from the source inode to the destination inode
struct CopyFileRangeFile {
    INodeNo inode{};
    // The value set by the [`Open`] method. See [`FileHandle`].
    FileHandle file_handle{};
    uint64_t offset = 0;
};

struct CopyFileRange {
    // fuser: header: &'a fuse_in_header, arg: &'a fuse_copy_file_range_in
    const abi::fuse_in_header &header;
    const abi::fuse_copy_file_range_in &arg;

    // File and offset to copy data from
    // fuser: fn src(&self) -> Result<CopyFileRangeFile, Errno>
    std::expected<CopyFileRangeFile, Errno> src() const;
    // File and offset to copy data to
    // fuser: fn dest(&self) -> Result<CopyFileRangeFile, Errno>
    std::expected<CopyFileRangeFile, Errno> dest() const;
    // Number of bytes to copy
    // fuser: fn len(&self) -> u64
    uint64_t len() const { return arg.len; }
    // fuser: fn flags(&self) -> CopyFileRangeFlags
    CopyFileRangeFlags flags() const;
};

// SetVolName, GetXTimes and Exchange are `#[cfg(target_os = "macos")]` (ll/request.rs
// 1567-1624): this port is Linux only, as PLAN2 section 2 requires, so they are not
// translated. op::parse has the same cfg branches and therefore the same match arms.

// TODO: Document
struct CuseInit {
    // fuser: arg: &'a fuse_init_in
    const abi::fuse_init_in &arg;
};

// fuser: fn parse<'a>(header: &'a fuse_in_header, opcode: &fuse_opcode, data: &'a [u8])
// -> Option<Operation<'a>> (ll/request.rs 1634-1876). std::nullopt is Rust's None:
// InsufficientData (any fetch returned None), or the short fuse_init_in of the FUSE_INIT arm.
// abi names the opcode type FuseOpcode (scoped, so the enumerators stay out of the namespace).
std::optional<Operation> parse(const abi::fuse_in_header &header, abi::FuseOpcode opcode,
                               std::string_view data);

} // namespace op

// fuser: use op::* (ll/request.rs 1878)
using op::Access;
using op::BMap;
using op::BatchForget;
using op::CopyFileRange;
using op::CopyFileRangeFile;
using op::Create;
using op::CuseInit;
using op::Destroy;
using op::FAllocate;
using op::FSync;
using op::FSyncDir;
using op::Flush;
using op::Forget;
using op::GetAttr;
using op::GetLk;
using op::GetXAttr;
using op::GetXAttrSize;
using op::GetXAttrSizeEnum;
using op::Init;
using op::Interrupt;
using op::IoCtl;
using op::Link;
using op::ListXAttr;
using op::Lookup;
using op::Lseek;
using op::MkDir;
using op::MkNod;
using op::NotifyReply;
using op::Open;
using op::OpenDir;
using op::Poll;
using op::Read;
using op::ReadDir;
using op::ReadDirPlus;
using op::ReadLink;
using op::Release;
using op::ReleaseDir;
using op::RemoveXAttr;
using op::Rename;
using op::Rename2;
using op::RmDir;
using op::SetAttr;
using op::SetLk;
using op::SetXAttr;
using op::StatFs;
using op::SymLink;
using op::Unlink;
using op::Write;

// ---------------------------------------------------------------------------
// Operation
// ---------------------------------------------------------------------------

// Filesystem operation (and arguments) the kernel driver wants us to perform. The fields of each
// variant needs to match the actual arguments the kernel driver sends for the specific operation.
// fuser: #[derive(Debug)] #[allow(missing_docs)] pub(crate) enum Operation<'a>
// (ll/request.rs 1882-1939). The variant order is the Rust order; every variant payload is a
// distinct type, so std::variant discriminates on type: the Rust arm
// `Operation::Lookup(x) => ..` is `std::holds_alternative<Lookup>(op)`, which is what value()
// selects. Nothing is stored twice: the operation structs hold references and views into the
// receive buffer, so a variant of structs is copyable exactly as the Rust enum of `&`-holding
// structs is, and Operation is copyable. `std::monostate` is variant index 0 and never held.
using OperationPayload =
    std::variant<std::monostate, Lookup, Forget, GetAttr, SetAttr, ReadLink, SymLink, MkNod, MkDir,
                 Unlink, RmDir, Rename, Link, Open, Read, Write, StatFs, Release, FSync, SetXAttr,
                 GetXAttr, ListXAttr, RemoveXAttr, Flush, Init, OpenDir, ReadDir, ReleaseDir,
                 FSyncDir, GetLk, SetLk, Access, Create, Interrupt, BMap, Destroy, IoCtl, Poll,
                 NotifyReply, BatchForget, FAllocate, ReadDirPlus, Rename2, Lseek, CopyFileRange,
                 CuseInit>;

struct Operation {
    OperationPayload payload;

    // Rust `match op { Operation::Init(x) => .., _ => .. }` is rank() == 1, and
    // `std::holds_alternative<Init>(op.payload)` reads the same.
    size_t rank() const { return payload.index(); }

    // The Rust `Operation::X(x)` pattern; std::bad_variant_access if op is another variant
    // (as an unreachable Rust arm is).
    template <class T> T &get() { return std::get<T>(payload); }
    template <class T> const T &get() const { return std::get<T>(payload); }

    // fuser: impl Display for Operation (ll/request.rs 1941-2122), byte for byte.
    std::string format() const;
};

// fuser: #[derive(Debug)] of Operation: Debug and Display of the enum print the same variants'
// text, so {:?} of an Operation is its Display text too.
inline std::string format_debug(const Operation &op) { return op.format(); }
std::ostream &operator<<(std::ostream &os, const Operation &op);

// ---------------------------------------------------------------------------
// AnyRequest
// ---------------------------------------------------------------------------

// Low-level request of a filesystem operation the kernel driver wants to perform.
// fuser: pub(crate) struct AnyRequest<'a> { header: &'a fuse_in_header, data: &'a [u8] }
// (ll/request.rs 2124-2129). Non-owning: both members view the caller's receive buffer, which
// must outlive the AnyRequest and the Operations parsed from it (main.rs: the request is
// dispatched before the buffer is read into again).
struct AnyRequest {
    const abi::fuse_in_header *header = nullptr;
    std::string_view data_;

    // Returns the unique identifier of this request.
    //
    // The FUSE kernel driver assigns a unique id to every concurrent request. This allows to
    // distinguish between multiple concurrent requests. The unique id of a request may be
    // reused in later requests after it has completed.
    // fuser: fn unique(&self) -> RequestId
    RequestId unique() const { return RequestId(header->unique); }

    // Returns the node id of the inode this request is targeted to.
    // fuser: fn nodeid(&self) -> INodeNo
    INodeNo nodeid() const { return INodeNo(header->nodeid); }

    // Returns the UID that the process that triggered this request runs under.
    // fuser: fn uid(&self) -> Uid; `Uid::from_raw(u32)` is the value here.
    uint32_t uid() const { return header->uid; }

    // Returns the GID that the process that triggered this request runs under.
    // fuser: fn gid(&self) -> Gid (private, #[cfg_attr(not(test), expect(dead_code))])
    uint32_t gid() const { return header->gid; }

    // Returns the PID of the process that triggered this request.
    // fuser: fn pid(&self) -> Pid (private): Pid::from_raw(header.pid as i32)
    uint32_t pid() const { return header->pid; }

    // fuser: fn operation(&self) -> Result<Operation<'a>, RequestError>
    std::expected<Operation, RequestError> operation() const;

    // fuser: fn header(&self) -> &fuse_in_header
    const abi::fuse_in_header &header_() const { return *header; }

    // fuser: impl<'a> TryFrom<&'a [u8]> for AnyRequest<'a> (ll/request.rs 2195-2216), called
    // as `AnyRequest::try_from(&buf[..size])` in Rust's session.rs. Every request always begins
    // with a `fuse_in_header` struct followed by arguments depending on the opcode. std::nullopt
    // stands for Err(..) and any_request_from's expected for the error itself.
    static std::optional<AnyRequest> from_bytes(std::string_view data);
};

// fuser: impl Display for AnyRequest (ll/request.rs 2177-2193), byte for byte.
std::string format(const AnyRequest &req);
std::ostream &operator<<(std::ostream &os, const AnyRequest &req);

// The TryFrom<&[u8]> result with its error, for a caller that logs it: Err is
// ShortReadHeader(remaining) when the header does not fit, ShortRead(data_len, header.len) when
// header.len exceeds the data, and InsufficientData when the buffer is too small or misaligned
// to hold a fuse_in_header (zerocopy panics on a misaligned prefix; the process must not
// crash, and the kernel never sends a misaligned packet).
std::expected<AnyRequest, RequestError> any_request_from(std::string_view data);

// ---------------------------------------------------------------------------
// Formatting helpers (fuser: the Display/Debug impls the operations rely on)
// ---------------------------------------------------------------------------

// format_hex / format_flags_hex / format_mode5 (the `{:#x}` and `{:#05o}` of Operation's
// Display) are llreq2's: request_b.cpp declares and defines them with Operation::format.

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_REQUEST_HPP
