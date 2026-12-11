// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 API surface used by the Rust fuse-overlayfs, as C++ types over the
// libfuse3 low-level API (fuse_lowlevel.h 3.18).
//
// The Rust sources are the specification: every type, method and constant keeps
// the name and the semantics it has in fuser 0.17, so that
// `impl Filesystem for OverlayFs` (src/overlay.rs 2511) and main.rs translate
// line by line: same method names, same argument order, reply objects taken by
// value and answered exactly once. What fuser implements itself (a
// read/dispatch loop over /dev/fuse, the FUSE wire protocol, mount and unmount,
// passthrough ioctls) is done by libfuse3 plus the glue in fuse.cpp. The places
// where libfuse3 does not expose fuser's mechanism are marked "C++ deviation"
// with the reason, as PLAN.md section 2 requires.
//
// Translation cheatsheet (Rust -> C++):
//   INodeNo(1), u64::from(ino)      INodeNo(1), static_cast<uint64_t>(ino) (implicit too)
//   INodeNo::ROOT                   INodeNo::ROOT (static constexpr uint64_t)
//   Option<T>                       std::optional<T> (or T* / Has<T> for
//                                   references and non-copyable values)
//   Duration, Duration::ZERO        std::chrono::nanoseconds, ZERO_DURATION
//   Duration::from_secs_f64(x)      secs_f64(x)
//   SystemTime, UNIX_EPOCH          std::chrono::system_clock::time_point, UNIX_EPOCH
//   Errno::from_i32(e), Errno::EIO  Errno::from_i32(e), Errno::EIO_ (and the
//                                   rest: a trailing '_', see Errno below)
//   reply.error(e), reply.data(&d)  reply.error(e), reply.data(d)
//   Result<(), String>              std::expected<void, std::string>
//   "{}", e (io::Error)             "{}", ovl::io_error_display(e) (leaf)

#ifndef OVL_FUSE_FUSE_HPP
#define OVL_FUSE_FUSE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <ostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// FUSE_USE_VERSION selects the libfuse3 3.18 API: fuse_lowlevel_ops::ioctl
// takes `unsigned int cmd`, fuse_loop_config is an opaque handle, and
// fuse_session_loop_mt takes a struct fuse_loop_config*. Defined here, before
// <fuse_lowlevel.h>; any other TU that includes the header uses the same value,
// which keeps struct fuse_lowlevel_ops identical across the program.
#ifndef FUSE_USE_VERSION
#define FUSE_USE_VERSION 318
#endif

struct fuse_session;
struct fuse_req;
// libfuse3: fuse_req_t (fuse_lowlevel.h); declared here so that the header does
// not need <fuse_lowlevel.h>.
using fuse_req_t = struct fuse_req *;

namespace ovl::fuse {

// ---------------------------------------------------------------------------
// Newtypes and enums (fuser: ll/request.rs, ll/mod.rs, lib.rs)
// ---------------------------------------------------------------------------

// fuser: INodeNo, FileHandle, LockOwner, Generation: tuple newtypes with From.
// Each converts implicitly to uint64_t (Rust: u64::from(x)).
struct INodeNo {
    uint64_t v = 0;
    constexpr INodeNo() = default;
    constexpr explicit INodeNo(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    // fuser: INodeNo::ROOT (ll/request.rs, the mount root's inode number).
    static constexpr uint64_t ROOT = 1;
    friend constexpr bool operator==(INodeNo a, INodeNo b) { return a.v == b.v; }
};

struct FileHandle {
    uint64_t v = 0;
    constexpr FileHandle() = default;
    constexpr explicit FileHandle(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(FileHandle a, FileHandle b) { return a.v == b.v; }
};

struct LockOwner {
    uint64_t v = 0;
    constexpr LockOwner() = default;
    constexpr explicit LockOwner(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(LockOwner a, LockOwner b) { return a.v == b.v; }
};

struct Generation {
    uint64_t v = 0;
    constexpr Generation() = default;
    constexpr explicit Generation(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(Generation a, Generation b) { return a.v == b.v; }
};

// fuser: Version (ll/mod.rs), the FUSE protocol version.
struct Version {
    uint32_t major = 0;
    uint32_t minor = 0;
    friend constexpr bool operator==(Version a, Version b) {
        return a.major == b.major && a.minor == b.minor;
    }
    friend constexpr bool operator<(Version a, Version b) {
        return a.major != b.major ? a.major < b.major : a.minor < b.minor;
    }
};

// fuser: pub enum FileType, variant order kept.
enum class FileType { NamedPipe, CharDevice, BlockDevice, Directory, RegularFile, Symlink, Socket };

// fuser: OpenAccMode (open_flags.rs), OpenFlags::acc_mode(). C++ deviation: the
// enumerators carry a trailing underscore, because <fcntl.h> defines O_RDONLY
// and friends as macros. The overlay does not use acc_mode (it tests the raw
// bits with O_ACCMODE).
enum class OpenAccMode { O_RDONLY_ = 0, O_WRONLY_ = 1, O_RDWR_ = 2 };

// fuser: pub struct OpenFlags(pub i32): the raw open(2) flags of a request.
// `flags.0` in Rust reads `.v` in C++ (or use the implicit int conversion).
struct OpenFlags {
    int32_t v = 0;
    constexpr OpenFlags() = default;
    constexpr OpenFlags(int32_t value) : v(value) {}
    constexpr operator int32_t() const { return v; }
    constexpr OpenAccMode acc_mode() const {
        // O_ACCMODE is 3 on every Linux architecture.
        switch (v & 3) {
        case 1:
            return OpenAccMode::O_WRONLY_;
        case 2:
            return OpenAccMode::O_RDWR_;
        default:
            return OpenAccMode::O_RDONLY_;
        }
    }
    friend constexpr bool operator==(OpenFlags a, OpenFlags b) { return a.v == b.v; }
};

// fuser: pub struct FileAttr (lib.rs 171-206): same fields, same order, so a
// designated initializer reads like the Rust struct literal. fuser's
// SystemTime fields are std::chrono::system_clock::time_point.
struct FileAttr {
    INodeNo ino{};
    uint64_t size = 0;
    uint64_t blocks = 0;
    std::chrono::system_clock::time_point atime{};
    std::chrono::system_clock::time_point mtime{};
    std::chrono::system_clock::time_point ctime{};
    std::chrono::system_clock::time_point crtime{};
    FileType kind = FileType::RegularFile;
    uint16_t perm = 0;
    uint32_t nlink = 0;
    uint32_t uid = 0;
    uint32_t gid = 0;
    uint32_t rdev = 0;
    uint32_t blksize = 0;
    uint32_t flags = 0;
    friend bool operator==(const FileAttr &, const FileAttr &) = default;
};

// fuser: pub enum TimeOrNow { SpecificTime(SystemTime), Now } (ll/mod.rs).
// `match at { TimeOrNow::SpecificTime(t) => .., TimeOrNow::Now => .. }` becomes
// `if (at.is_now()) { .. } else { auto t = at.time(); .. }`.
// `TimeOrNow::SpecificTime(t)` constructs from a time_point; `TimeOrNow::Now`
// (the constant) is the Now value.
struct TimeOrNow {
    struct NowTag {};
    TimeOrNow() = default;                             // fuser: TimeOrNow::Now
    TimeOrNow(NowTag) {}                               // NOLINT, the same value
    TimeOrNow(std::chrono::system_clock::time_point t) // NOLINT: SpecificTime(t)
        : kind_(Kind::SpecificTime), time_(t) {}
    // fuser: TimeOrNow::SpecificTime(t), spelled TimeOrNow{TimeOrNow::SpecificTime, t}
    TimeOrNow(NowTag, std::chrono::system_clock::time_point t)
        : kind_(Kind::SpecificTime), time_(t) {}

    bool is_now() const { return kind_ == Kind::Now; }
    std::chrono::system_clock::time_point time() const { return time_; }

    static const TimeOrNow Now;
    // fuser: TimeOrNow::SpecificTime(t), the constructor selector.
    static const NowTag SpecificTime;

private:
    enum class Kind { SpecificTime, Now };
    Kind kind_ = Kind::Now;
    std::chrono::system_clock::time_point time_{};
};

// fuser: bitflags! types (ll/flags/*.rs, access_flags.rs, rename_flags.rs,
// bsd_file_flags.rs). One class per fuser type, same constant names and
// values, bitflags' methods: empty(), from_bits_retain(), bits(), contains(),
// intersects(), operator| & |= &= ~, operator==. C++ deviation: bitflags'
// Display/Debug of a flag set prints the decimal value; a flag set interpolated
// with {} in a log is formatted by fmt_flags() here.
#define OVL_FUSE_BITFLAG_TYPES(X)                                                                  \
    X(FopenFlags)                                                                                  \
    X(WriteFlags)                                                                                  \
    X(IoctlFlags)                                                                                  \
    X(CopyFileRangeFlags)                                                                          \
    X(RenameFlags)                                                                                 \
    X(AccessFlags)                                                                                 \
    X(InitFlags)                                                                                   \
    X(BsdFileFlags)

namespace detail {

// Inherited into T; the bit operations, contains() and empty() are free
// functions below, because inside T a member named `empty` would hide
// bitflags' `T::empty()`.
template <class U> class BitFlagsStorage {
public:
    constexpr BitFlagsStorage() = default;
    constexpr explicit BitFlagsStorage(U bits) : bits_(bits) {}
    constexpr U bits() const { return bits_; }

protected:
    U bits_{0};
};

} // namespace detail

// The fuser flag types below (ll/flags/*.rs, access_flags.rs, rename_flags.rs,
// bsd_file_flags.rs): one small class each, same constant names and values as
// fuser. bitflags' methods keep their names, except Self::empty() (the empty
// set, a constant in Rust) which becomes the value FopenFlags{}, and is_empty()
// (the Rust method). C++ deviation: fuser's `impl Display` of a flag set prints
// its value; fmt_flags() does that, and operator<< forwards to it.
#define OVL_FUSE_FLAGS_OPERATORS(T, U)                                                             \
    constexpr T operator|(T a, T b) { return T(U(a.bits() | b.bits())); }                          \
    constexpr T operator&(T a, T b) { return T(U(a.bits() & b.bits())); }                          \
    constexpr T operator~(T a) { return T(U(~a.bits())); }                                         \
    constexpr bool operator==(T a, T b) { return a.bits() == b.bits(); }                           \
    constexpr bool operator!=(T a, T b) { return a.bits() != b.bits(); }                           \
    inline std::string fmt_flags(T f) { return std::to_string(f.bits()); }                         \
    inline std::ostream &operator<<(std::ostream &os, T f) { return os << fmt_flags(f); }

// fuser: FopenFlags (ll/flags/fopen_flags.rs)
class FopenFlags {
public:
    constexpr FopenFlags() = default;
    constexpr explicit FopenFlags(uint32_t bits) : bits_(bits) {}
    static constexpr FopenFlags from_bits_retain(uint32_t bits) { return FopenFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(FopenFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(FopenFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr FopenFlags &operator|=(FopenFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr FopenFlags &operator&=(FopenFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const FopenFlags FOPEN_DIRECT_IO, FOPEN_KEEP_CACHE, FOPEN_NONSEEKABLE, FOPEN_CACHE_DIR,
        FOPEN_STREAM, FOPEN_NOFLUSH, FOPEN_PARALLEL_DIRECT_WRITES, FOPEN_PASSTHROUGH;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(FopenFlags, uint32_t)
// The named constants: static const members defined out of line (fuse.cpp), so
// that each one is a complete object.

// fuser: WriteFlags (ll/flags/write_flags.rs)
class WriteFlags {
public:
    constexpr WriteFlags() = default;
    constexpr explicit WriteFlags(uint32_t bits) : bits_(bits) {}
    static constexpr WriteFlags from_bits_retain(uint32_t bits) { return WriteFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(WriteFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(WriteFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr WriteFlags &operator|=(WriteFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr WriteFlags &operator&=(WriteFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const WriteFlags FUSE_WRITE_CACHE, FUSE_WRITE_LOCKOWNER, FUSE_WRITE_KILL_SUIDGID;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(WriteFlags, uint32_t)

// fuser: IoctlFlags (ll/flags/ioctl_flags.rs)
class IoctlFlags {
public:
    constexpr IoctlFlags() = default;
    constexpr explicit IoctlFlags(uint32_t bits) : bits_(bits) {}
    static constexpr IoctlFlags from_bits_retain(uint32_t bits) { return IoctlFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(IoctlFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(IoctlFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr IoctlFlags &operator|=(IoctlFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr IoctlFlags &operator&=(IoctlFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const IoctlFlags FUSE_IOCTL_COMPAT, FUSE_IOCTL_UNRESTRICTED, FUSE_IOCTL_RETRY,
        FUSE_IOCTL_32BIT, FUSE_IOCTL_DIR, FUSE_IOCTL_COMPAT_X32;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(IoctlFlags, uint32_t)

// fuser: CopyFileRangeFlags (ll/flags/copy_file_range_flags.rs), u64, no names.
class CopyFileRangeFlags {
public:
    constexpr CopyFileRangeFlags() = default;
    constexpr explicit CopyFileRangeFlags(uint64_t bits) : bits_(bits) {}
    static constexpr CopyFileRangeFlags from_bits_retain(uint64_t bits) {
        return CopyFileRangeFlags(bits);
    }
    constexpr uint64_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(CopyFileRangeFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(CopyFileRangeFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr CopyFileRangeFlags &operator|=(CopyFileRangeFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr CopyFileRangeFlags &operator&=(CopyFileRangeFlags other) {
        bits_ &= other.bits_;
        return *this;
    }

private:
    uint64_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(CopyFileRangeFlags, uint64_t)

// fuser: RenameFlags (rename_flags.rs), the renameat2 flags. C++ deviation:
// glibc stdio.h defines RENAME_NOREPLACE (and siblings) as macros under
// __USE_GNU, a portable C++ TU cannot rely on them being absent, so the three
// constants carry a trailing underscore: RENAME_NOREPLACE_ .
class RenameFlags {
public:
    constexpr RenameFlags() = default;
    constexpr explicit RenameFlags(uint32_t bits) : bits_(bits) {}
    static constexpr RenameFlags from_bits_retain(uint32_t bits) { return RenameFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(RenameFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(RenameFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr RenameFlags &operator|=(RenameFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr RenameFlags &operator&=(RenameFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const RenameFlags RENAME_NOREPLACE_, RENAME_EXCHANGE_, RENAME_WHITEOUT_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(RenameFlags, uint32_t)

// fuser: AccessFlags (access_flags.rs, i32 bitflags). F_OK_ is the empty set
// (<unistd.h> defines F_OK // fuser: AccessFlags (access_flags.rs, i32 bitflags). F_OK is the empty set. co. as macros, hence the trailing underscore).
class AccessFlags {
public:
    constexpr AccessFlags() = default;
    constexpr explicit AccessFlags(uint32_t bits) : bits_(bits) {}
    static constexpr AccessFlags from_bits_retain(uint32_t bits) { return AccessFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(AccessFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(AccessFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr AccessFlags &operator|=(AccessFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr AccessFlags &operator&=(AccessFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const AccessFlags F_OK_, X_OK_, W_OK_, R_OK_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(AccessFlags, uint32_t)

// fuser: InitFlags (ll/flags/init_flags.rs), u64. macOS-only names
// (FUSE_ALLOCATE etc.) are not defined: this port is Linux.
class InitFlags {
public:
    constexpr InitFlags() = default;
    constexpr explicit InitFlags(uint64_t bits) : bits_(bits) {}
    static constexpr InitFlags from_bits_retain(uint64_t bits) { return InitFlags(bits); }
    constexpr uint64_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(InitFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(InitFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr InitFlags &operator|=(InitFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr InitFlags &operator&=(InitFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const InitFlags FUSE_ASYNC_READ, FUSE_POSIX_LOCKS, FUSE_FILE_OPS, FUSE_ATOMIC_O_TRUNC,
        FUSE_EXPORT_SUPPORT, FUSE_BIG_WRITES, FUSE_DONT_MASK, FUSE_SPLICE_WRITE, FUSE_SPLICE_MOVE,
        FUSE_SPLICE_READ, FUSE_FLOCK_LOCKS, FUSE_HAS_IOCTL_DIR, FUSE_AUTO_INVAL_DATA,
        FUSE_DO_READDIRPLUS, FUSE_READDIRPLUS_AUTO, FUSE_ASYNC_DIO, FUSE_WRITEBACK_CACHE,
        FUSE_NO_OPEN_SUPPORT, FUSE_PARALLEL_DIROPS, FUSE_HANDLE_KILLPRIV, FUSE_POSIX_ACL,
        FUSE_ABORT_ERROR, FUSE_MAX_PAGES, FUSE_CACHE_SYMLINKS, FUSE_NO_OPENDIR_SUPPORT,
        FUSE_EXPLICIT_INVAL_DATA, FUSE_MAP_ALIGNMENT, FUSE_SUBMOUNTS, FUSE_HANDLE_KILLPRIV_V2,
        FUSE_SETXATTR_EXT, FUSE_INIT_EXT, FUSE_INIT_RESERVED, FUSE_SECURITY_CTX, FUSE_HAS_INODE_DAX,
        FUSE_CREATE_SUPP_GROUP, FUSE_HAS_EXPIRE_ONLY, FUSE_DIRECT_IO_ALLOW_MMAP, FUSE_PASSTHROUGH,
        FUSE_NO_EXPORT_SUPPORT, FUSE_HAS_RESEND, FUSE_ALLOW_IDMAP, FUSE_OVER_IO_URING,
        FUSE_REQUEST_TIMEOUT;

private:
    uint64_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(InitFlags, uint64_t)

// fuser: BsdFileFlags (bsd_file_flags.rs), macOS only, always None on Linux.
class BsdFileFlags {
public:
    constexpr BsdFileFlags() = default;
    constexpr explicit BsdFileFlags(uint32_t bits) : bits_(bits) {}
    static constexpr BsdFileFlags from_bits_retain(uint32_t bits) { return BsdFileFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(BsdFileFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(BsdFileFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr BsdFileFlags &operator|=(BsdFileFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr BsdFileFlags &operator&=(BsdFileFlags other) {
        bits_ &= other.bits_;
        return *this;
    }

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(BsdFileFlags, uint32_t)

// ---------------------------------------------------------------------------
// Errno (fuser: ll/mod.rs 66-290)
// ---------------------------------------------------------------------------

// fuser: pub struct Errno(NonZeroI32): a positive errno value. The constants
// are the fuser ones. The implicit constructor from int is fuser's
// Errno::from_i32 ("defaulting to EIO if it is not positive") without the
// assert: a non-positive value becomes EIO, so `reply.error(errno_int)` with a
// positive errno is exact and a zero never aborts the daemon (AGENTS.md).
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
    // The value fuse_reply_err takes: the negated errno.
    int raw() const { return -code_; }

    friend bool operator==(Errno a, Errno b) { return a.code_ == b.code_; }
    friend bool operator!=(Errno a, Errno b) { return a.code_ != b.code_; }

    static constexpr int EIO_CODE = 5;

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

// ---------------------------------------------------------------------------
// Time helpers (fuser: std::time)
// ---------------------------------------------------------------------------

using Duration = std::chrono::nanoseconds;
// fuser: Duration::ZERO
inline constexpr Duration ZERO_DURATION{0};
// fuser: Duration::from_secs_f64(secs): rounds to the nearest nanosecond, and
// maps a negative or non-finite value to the Duration that fuser's own
// conversion produces only for finite values; see fuse.cpp.
Duration secs_f64(double secs);
// fuser: UNIX_EPOCH
inline constexpr std::chrono::system_clock::time_point UNIX_EPOCH{};

// fuser: Option<T> for a T that is not copyable (a reply object handed to a
// helper). Has<T> stands for a possibly empty optional WITHOUT stating that its
// payload is copyable, which std::optional<T> would require; Rust moves the
// value out of the Option, and so does take().
template <class T> class Has {
public:
    Has() = default;
    Has(T value)
        : value_(std::make_unique<T>(std::move(value))) {} // NOLINT: implicit, like Some(x)
    Has(const Has &) = delete;
    Has &operator=(const Has &) = delete;
    Has(Has &&) noexcept = default;
    Has &operator=(Has &&) noexcept = default;

    bool has_value() const { return value_ != nullptr; }
    // fuser: Option::is_some / is_none
    bool is_some() const { return has_value(); }
    bool is_none() const { return !has_value(); }
    T &operator*() { return *value_; }
    const T &operator*() const { return *value_; }
    T *operator->() { return value_.get(); }
    const T *operator->() const { return value_.get(); }
    T *get() { return value_.get(); }
    const T *get() const { return value_.get(); }
    // fuser: Option::take()
    Has take() { return Has(std::move(value_)); }

private:
    Has(std::unique_ptr<T> value) : value_(std::move(value)) {}
    std::unique_ptr<T> value_;
};

// ---------------------------------------------------------------------------
// Request (fuser: request_param.rs)
// ---------------------------------------------------------------------------

// fuser: pub struct Request: the kernel's request header. fuser parses the
// header itself; libfuse3 keeps it inside fuse_req_t and exposes it through
// fuse_req_ctx(), so fuse.cpp fills this struct before dispatch.
class Request {
public:
    // Returns the unique identifier of this request
    uint64_t unique() const { return unique_; }
    // Returns the uid of this request
    uint32_t uid() const { return uid_; }
    // Returns the gid of this request
    uint32_t gid() const { return gid_; }
    // Returns the pid of this request
    uint32_t pid() const { return pid_; }

    Request() = default;
    Request(uint64_t unique, uint32_t uid, uint32_t gid, uint32_t pid)
        : unique_(unique), uid_(uid), gid_(gid), pid_(pid) {}

private:
    uint64_t unique_ = 0;
    uint32_t uid_ = 0;
    uint32_t gid_ = 0;
    uint32_t pid_ = 0;
};

// The request context the reply objects read after the fuse_req_t they hold:
// the readdir reply buffer size (fuse_readdir's `size`), which fuser's reply
// objects take as a constructor argument. Defined in fuse.cpp.
struct RequestScope;

// ---------------------------------------------------------------------------
// Replies (fuser: reply.rs)
// ---------------------------------------------------------------------------
//
// In fuser a reply object is consumed by the one reply method called on it ("A
// reply *must always* be used (by calling either `ok()` or `error()` exactly
// once)", reply.rs 6-7) and answered with EIO if dropped unused (reply.rs
// 139-149). Here every reply type is move-only and holds a shared handle to the
// request; the first reply method answers it, and a reply object destroyed
// unanswered answers EIO. All reply methods are void, like fuser's.

// fuser: BackingId (passthrough.rs): a reference to an fd registered with the
// kernel for FUSE passthrough. Created by open_backing (fuse_passthrough_open)
// and released in the destructor (fuse_passthrough_close), like fuser's Drop;
// move-only, shared as std::shared_ptr (Rust: Arc<BackingId>).
class BackingId {
public:
    BackingId() = default;
    BackingId(int backing_id, int target_fd) : backing_id_(backing_id), target_fd_(target_fd) {}
    BackingId(BackingId &&other) noexcept;
    BackingId &operator=(BackingId &&other) noexcept;
    BackingId(const BackingId &) = delete;
    BackingId &operator=(const BackingId &) = delete;
    ~BackingId();

    // fuser: BackingId::backing_id, the value written into fuse_open_out.
    int backing_id() const { return backing_id_; }

    // fuser: BackingId::create (passthrough.rs), used by the reply objects:
    // registers FD with the kernel through the request's /dev/fuse connection
    // (libfuse3: fuse_passthrough_open(req, fd)). Err: the text of the failing
    // ioctl, as fuser's io::Error Displays it.
    static std::expected<BackingId, std::string> create(fuse_req_t req, int fd);

private:
    void release();
    int backing_id_ = -1;
    // C++ deviation: fuser's FUSE_DEV_IOC_BACKING_OPEN keeps the target fd in
    // the kernel and the daemon keeps it open; fuse_passthrough_open does not
    // take ownership of the fd, so the adapter closes the duplicate it made.
    int target_fd_ = -1;
};

class ReplyCore;  // fuse.cpp: one fuse_req_t, answered once

#define OVL_FUSE_REPLY_TYPES(X)                                                                    \
    X(ReplyEmpty)                                                                                  \
    X(ReplyData)                                                                                   \
    X(ReplyEntry)                                                                                  \
    X(ReplyAttr)                                                                                   \
    X(ReplyOpen)                                                                                   \
    X(ReplyWrite)                                                                                  \
    X(ReplyStatfs)                                                                                 \
    X(ReplyCreate)                                                                                 \
    X(ReplyIoctl)                                                                                  \
    X(ReplyLseek)                                                                                  \
    X(ReplyXattr)                                                                                  \
    X(ReplyDirectory)                                                                              \
    X(ReplyDirectoryPlus)

// fuser: ReplyEmpty
class ReplyEmpty {
public:
    ReplyEmpty(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyEmpty(ReplyEmpty &&) noexcept = default;
    ReplyEmpty &operator=(ReplyEmpty &&) noexcept = default;
    ReplyEmpty(const ReplyEmpty &) = delete;
    ReplyEmpty &operator=(const ReplyEmpty &) = delete;
    ~ReplyEmpty();

    // Reply to a request with nothing
    void ok();
    // Reply to a request with the given error code
    void error(Errno err);

protected:
    ReplyEmpty() = default;
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyData
class ReplyData {
public:
    ReplyData(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyData(ReplyData &&) noexcept = default;
    ReplyData &operator=(ReplyData &&) noexcept = default;
    ReplyData(const ReplyData &) = delete;
    ReplyData &operator=(const ReplyData &) = delete;
    ~ReplyData();

    // Reply to a request with the given data (`&[u8]`, `&Vec<u8>`)
    void data(const void *buf, size_t len);
    void data(std::string_view buf) { data(buf.data(), buf.size()); }
    void data(const std::vector<uint8_t> &buf) { data(buf.data(), buf.size()); }
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyEntry
class ReplyEntry {
public:
    ReplyEntry(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyEntry(ReplyEntry &&) noexcept = default;
    ReplyEntry &operator=(ReplyEntry &&) noexcept = default;
    ReplyEntry(const ReplyEntry &) = delete;
    ReplyEntry &operator=(const ReplyEntry &) = delete;
    ~ReplyEntry();

    // Reply to a request with the given entry (fuser sends ttl as entry_valid
    // and as attr_valid, reply.rs 223-233)
    void entry(const Duration &ttl, const FileAttr &attr, Generation generation);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyAttr
class ReplyAttr {
public:
    ReplyAttr(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyAttr(ReplyAttr &&) noexcept = default;
    ReplyAttr &operator=(ReplyAttr &&) noexcept = default;
    ReplyAttr(const ReplyAttr &) = delete;
    ReplyAttr &operator=(const ReplyAttr &) = delete;
    ~ReplyAttr();

    // Reply to a request with the given attribute
    void attr(const Duration &ttl, const FileAttr &attr);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyOpen
class ReplyOpen {
public:
    ReplyOpen(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyOpen(ReplyOpen &&) noexcept = default;
    ReplyOpen &operator=(ReplyOpen &&) noexcept = default;
    ReplyOpen(const ReplyOpen &) = delete;
    ReplyOpen &operator=(const ReplyOpen &) = delete;
    ~ReplyOpen();

    // Reply to a request with the given open result
    void opened(FileHandle fh, FopenFlags flags);
    // Registers a fd for passthrough, returning a BackingId for a later
    // opened_passthrough (fuser reply.rs 325-348). Err: the text fuser's
    // io::Error would Display ("..." from the failing ioctl), logged by the
    // caller as info!("passthrough disabled at runtime: {}", e).
    std::expected<BackingId, std::string> open_backing(int fd) const;
    // Reply to a request with an opened backing id
    void opened_passthrough(FileHandle fh, FopenFlags flags, const BackingId &backing_id);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyWrite
class ReplyWrite {
public:
    ReplyWrite(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyWrite(ReplyWrite &&) noexcept = default;
    ReplyWrite &operator=(ReplyWrite &&) noexcept = default;
    ReplyWrite(const ReplyWrite &) = delete;
    ReplyWrite &operator=(const ReplyWrite &) = delete;
    ~ReplyWrite();

    // Reply to a request with the number of bytes written
    void written(uint32_t size);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyStatfs
class ReplyStatfs {
public:
    ReplyStatfs(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyStatfs(ReplyStatfs &&) noexcept = default;
    ReplyStatfs &operator=(ReplyStatfs &&) noexcept = default;
    ReplyStatfs(const ReplyStatfs &) = delete;
    ReplyStatfs &operator=(const ReplyStatfs &) = delete;
    ~ReplyStatfs();

    // Reply to a statfs request with filesystem information (fuser's argument
    // order, reply.rs 400-417)
    void statfs(uint64_t blocks, uint64_t bfree, uint64_t bavail, uint64_t files, uint64_t ffree,
                uint32_t bsize, uint32_t namelen, uint32_t frsize);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyCreate
class ReplyCreate {
public:
    ReplyCreate(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyCreate(ReplyCreate &&) noexcept = default;
    ReplyCreate &operator=(ReplyCreate &&) noexcept = default;
    ReplyCreate(const ReplyCreate &) = delete;
    ReplyCreate &operator=(const ReplyCreate &) = delete;
    ~ReplyCreate();

    // Reply to a request with a newly created file entry and its open handle
    void created(const Duration &ttl, const FileAttr &attr, Generation generation, FileHandle fh,
                 FopenFlags flags);
    // fuser: ReplyCreate::open_backing
    std::expected<BackingId, std::string> open_backing(int fd) const;
    // Reply to a request with an opened backing id
    void created_passthrough(const Duration &ttl, const FileAttr &attr, Generation generation,
                             FileHandle fh, FopenFlags flags, const BackingId &backing_id);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyIoctl
class ReplyIoctl {
public:
    ReplyIoctl(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyIoctl(ReplyIoctl &&) noexcept = default;
    ReplyIoctl &operator=(ReplyIoctl &&) noexcept = default;
    ReplyIoctl(const ReplyIoctl &) = delete;
    ReplyIoctl &operator=(const ReplyIoctl &) = delete;
    ~ReplyIoctl();

    // Reply to a request with an ioctl: `result` is fuse_ioctl_out's result
    // field, followed by the output data (fuser reply.rs 575-586).
    void ioctl(int32_t result, const void *buf, size_t len);
    void ioctl(int32_t result, std::string_view buf) { ioctl(result, buf.data(), buf.size()); }
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyLseek
class ReplyLseek {
public:
    ReplyLseek(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyLseek(ReplyLseek &&) noexcept = default;
    ReplyLseek &operator=(ReplyLseek &&) noexcept = default;
    ReplyLseek(const ReplyLseek &) = delete;
    ReplyLseek &operator=(const ReplyLseek &) = delete;
    ~ReplyLseek();

    // Reply to a request with seeked offset
    void offset(int64_t offset);
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyXattr
class ReplyXattr {
public:
    ReplyXattr(std::shared_ptr<ReplyCore> core, const RequestScope *scope) : core_(std::move(core)) { (void)scope; }
    ReplyXattr(ReplyXattr &&) noexcept = default;
    ReplyXattr &operator=(ReplyXattr &&) noexcept = default;
    ReplyXattr(const ReplyXattr &) = delete;
    ReplyXattr &operator=(const ReplyXattr &) = delete;
    ~ReplyXattr();

    // Reply to a request with the size of an extended attribute
    void size(uint32_t size);
    // Reply to a request with the data of an extended attribute
    void data(const void *buf, size_t len);
    void data(std::string_view buf) { data(buf.data(), buf.size()); }
    void data(const std::vector<uint8_t> &buf) { data(buf.data(), buf.size()); }
    // Reply to a request with the given error code
    void error(Errno err);

private:
    std::shared_ptr<ReplyCore> core_;
};

// fuser: ReplyDirectory (the request size is captured at creation, as fuser's
// DirEntList)
class ReplyDirectory : public ReplyEmpty {
public:
    ReplyDirectory(std::shared_ptr<ReplyCore> core, const RequestScope *scope);
    ReplyDirectory(ReplyDirectory &&) noexcept;
    ReplyDirectory &operator=(ReplyDirectory &&) noexcept;
    ReplyDirectory(const ReplyDirectory &) = delete;
    ReplyDirectory &operator=(const ReplyDirectory &) = delete;
    ~ReplyDirectory();

    // Add an entry to the directory reply buffer. Returns true if the buffer
    // is full and the entry was not added.
    bool add(INodeNo ino, uint64_t offset, FileType kind, std::string_view name);
    // Reply to a request with the filled directory buffer
    void ok();
    // Reply to a request with the given error code (ReplyEmpty::error)

private:
    struct State; // fuse.cpp: the entries added so far
    std::unique_ptr<State> state_;
};

// fuser: ReplyDirectoryPlus
class ReplyDirectoryPlus : public ReplyEmpty {
public:
    ReplyDirectoryPlus(std::shared_ptr<ReplyCore> core, const RequestScope *scope);
    ReplyDirectoryPlus(ReplyDirectoryPlus &&) noexcept;
    ReplyDirectoryPlus &operator=(ReplyDirectoryPlus &&) noexcept;
    ReplyDirectoryPlus(const ReplyDirectoryPlus &) = delete;
    ReplyDirectoryPlus &operator=(const ReplyDirectoryPlus &) = delete;
    ~ReplyDirectoryPlus();

    // Add an entry to the directory reply buffer (ttl is entry_valid and
    // attr_valid, as fuser reply.rs 687-706). Returns true if the buffer is
    // full and the entry was not added.
    bool add(INodeNo ino, uint64_t offset, std::string_view name, const Duration &ttl,
             const FileAttr &attr, Generation generation);
    // Reply to a request with the filled directory buffer
    void ok();
    // Reply to a request with the given error code (ReplyEmpty::error)

private:
    struct State; // fuse.cpp: the entries added so far
    std::unique_ptr<State> state_;
};

// ---------------------------------------------------------------------------
// Notifier (fuser: notify.rs)
// ---------------------------------------------------------------------------

// fuser: pub struct Notifier(ChannelSender): a handle to send notifications to
// the kernel; copied freely (fuser derives Clone).
class Notifier {
public:
    Notifier() = default;
    explicit Notifier(fuse_session *se) : se_(se) {}

    // Invalidate the kernel cache for a given inode (metadata and data in the
    // given range). ENOENT is harmless for an invalidation and reported as
    // success, as fuser's send_inval does (notify.rs 108-116).
    std::expected<void, Errno> inval_inode(INodeNo ino, int64_t offset, int64_t len) const;
    // Invalidate the kernel cache for a given directory entry.
    std::expected<void, Errno> inval_entry(INodeNo parent, std::string_view name) const;

private:
    fuse_session *se_ = nullptr;
};

// ---------------------------------------------------------------------------
// KernelConfig (fuser: lib.rs 208-392)
// ---------------------------------------------------------------------------

// Configuration of the fuse kernel module connection, handed to
// Filesystem::init.
class KernelConfig {
public:
    // fuser: KernelConfig::new
    KernelConfig(InitFlags capabilities, uint32_t max_readahead, Version kernel_abi);

    // Set the maximum stacking depth of the filesystem (at most 2)
    std::expected<uint32_t, uint32_t> set_max_stack_depth(uint32_t value);
    // Set the timestamp granularity
    std::expected<Duration, Duration> set_time_granularity(Duration value);
    // Set the maximum write size for a single request
    std::expected<uint32_t, uint32_t> set_max_write(uint32_t value);
    // Set the maximum readahead size
    std::expected<uint32_t, uint32_t> set_max_readahead(uint32_t value);
    // Query kernel capabilities (FUSE_INIT_EXT masked out, as fuser)
    InitFlags capabilities() const;
    // Kernel ABI version
    Version kernel_abi() const { return kernel_abi_; }
    // Add a set of capabilities. Err: the bits the kernel does not support.
    std::expected<void, InitFlags> add_capabilities(InitFlags capabilities_to_add);
    // Set the maximum number of pending background requests
    std::expected<uint16_t, uint16_t> set_max_background(uint16_t value);
    // Set the congestion threshold of background requests
    std::expected<uint16_t, uint16_t> set_congestion_threshold(uint16_t value);

    InitFlags requested() const { return requested_; }
    uint32_t max_readahead() const { return max_readahead_; }
    uint32_t max_write() const { return max_write_; }
    uint16_t max_background() const { return max_background_; }
    uint16_t congestion_threshold() const;
    uint32_t max_stack_depth() const { return max_stack_depth_; }
    uint16_t max_pages() const;
    Duration time_gran() const { return time_gran_; }

private:
    InitFlags capabilities_;
    InitFlags requested_;
    uint32_t max_readahead_;
    uint32_t max_max_readahead_;
    uint16_t max_background_;
    std::optional<uint16_t> congestion_threshold_;
    uint32_t max_write_;
    Duration time_gran_;
    uint32_t max_stack_depth_;
    Version kernel_abi_;
};

// ---------------------------------------------------------------------------
// Mount options and session configuration (fuser: mnt/mount_options.rs,
// session.rs)
// ---------------------------------------------------------------------------

// fuser: pub enum MountOption (mount_options.rs 26-73). The parameterless
// enumerators below and the constructors MountOption::FSName(name) etc.
class MountOption {
public:
    enum class Kind {
        FSName,
        Subtype,
        CUSTOM,
        AutoUnmount,
        DefaultPermissions,
        Dev,
        NoDev,
        Suid,
        NoSuid,
        RO,
        RW,
        Exec,
        NoExec,
        Atime,
        NoAtime,
        DirSync,
        Sync,
        Async,
    };

    MountOption() = default;
    MountOption(Kind kind) : kind_(kind) {}
    MountOption(Kind kind, std::string value) : kind_(kind), value_(std::move(value)) {}

    // MountOption::FSName(name), MountOption::Subtype(name), MountOption::CUSTOM(name)
    static MountOption FSName(std::string name) {
        return MountOption(Kind::FSName, std::move(name));
    }
    static MountOption Subtype(std::string name) {
        return MountOption(Kind::Subtype, std::move(name));
    }
    static MountOption CUSTOM(std::string name) {
        return MountOption(Kind::CUSTOM, std::move(name));
    }

    Kind kind() const { return kind_; }
    // The parameter of FSName/Subtype/CUSTOM ("" otherwise)
    const std::string &value() const { return value_; }
    // fuser: option_to_string
    std::string to_string() const;

    friend bool operator==(const MountOption &a, const MountOption &b) {
        return a.kind_ == b.kind_ && a.value_ == b.value_;
    }

    static const MountOption AutoUnmount, DefaultPermissions, Dev, NoDev, Suid, NoSuid, RO, RW,
        Exec, NoExec, Atime, NoAtime, DirSync, Sync, Async;

private:
    Kind kind_ = Kind::CUSTOM;
    std::string value_;
};

// fuser: pub enum SessionACL (session.rs 56-66)
enum class SessionACL { All, RootAndOwner, Owner };

// fuser: pub struct Config (mount_options.rs 9-21)
struct Config {
    std::vector<MountOption> mount_options;
    SessionACL acl = SessionACL::Owner;
    // Number of event loop threads. If unspecified, one thread is used.
    std::optional<size_t> n_threads;
    // Use FUSE_DEV_IOC_CLONE to give each worker thread its own fd.
    bool clone_fd = false;
};

// fuser: check_option_conflicts (mount_options.rs 101-118): Err for
// "Conflicting mount options found: [...]" (Rust Debug of the option set).
std::expected<void, std::string> check_option_conflicts(const Config &config);

// ---------------------------------------------------------------------------
// Filesystem (fuser: lib.rs 394-1043)
// ---------------------------------------------------------------------------

// The filesystem, with fuser's method names, argument order and defaults.
// fuser's trait gets `&self` for the operations and `&mut self` for init and
// destroy; the adapter serialises init and destroy (they run outside the
// dispatch loop), so all methods take no constness.
// Ranges taken by value in fuser (&[u8]) are (const void*, size_t) here;
// Option<&T> is a pointer.
class Filesystem {
public:
    virtual ~Filesystem() = default;

    // Initialize filesystem. io::Result<()> is expected<void, int> (errno).
    virtual std::expected<void, int> init(const Request &req, KernelConfig &config);
    // Clean up filesystem.
    virtual void destroy();

    virtual void lookup(const Request &req, INodeNo parent, std::string_view name,
                        ReplyEntry reply);
    virtual void forget(const Request &req, INodeNo ino, uint64_t nlookup);
    virtual void getattr(const Request &req, INodeNo ino, std::optional<FileHandle> fh,
                         ReplyAttr reply);
    virtual void setattr(const Request &req, INodeNo ino, std::optional<uint32_t> mode,
                         std::optional<uint32_t> uid, std::optional<uint32_t> gid,
                         std::optional<uint64_t> size, std::optional<TimeOrNow> atime,
                         std::optional<TimeOrNow> mtime,
                         std::optional<std::chrono::system_clock::time_point> ctime,
                         std::optional<FileHandle> fh,
                         std::optional<std::chrono::system_clock::time_point> crtime,
                         std::optional<std::chrono::system_clock::time_point> chgtime,
                         std::optional<std::chrono::system_clock::time_point> bkuptime,
                         std::optional<BsdFileFlags> flags, ReplyAttr reply);
    virtual void readlink(const Request &req, INodeNo ino, ReplyData reply);
    virtual void mknod(const Request &req, INodeNo parent, std::string_view name, uint32_t mode,
                       uint32_t umask, uint32_t rdev, ReplyEntry reply);
    virtual void mkdir(const Request &req, INodeNo parent, std::string_view name, uint32_t mode,
                       uint32_t umask, ReplyEntry reply);
    virtual void unlink(const Request &req, INodeNo parent, std::string_view name,
                        ReplyEmpty reply);
    virtual void rmdir(const Request &req, INodeNo parent, std::string_view name, ReplyEmpty reply);
    virtual void symlink(const Request &req, INodeNo parent, std::string_view link_name,
                         std::string_view target, ReplyEntry reply);
    virtual void rename(const Request &req, INodeNo parent, std::string_view name,
                        INodeNo newparent, std::string_view newname, RenameFlags flags,
                        ReplyEmpty reply);
    virtual void link(const Request &req, INodeNo ino, INodeNo newparent, std::string_view newname,
                      ReplyEntry reply);
    virtual void open(const Request &req, INodeNo ino, OpenFlags flags, ReplyOpen reply);
    virtual void read(const Request &req, INodeNo ino, FileHandle fh, uint64_t offset,
                      uint32_t size, OpenFlags flags, std::optional<LockOwner> lock_owner,
                      ReplyData reply);
    virtual void write(const Request &req, INodeNo ino, FileHandle fh, uint64_t offset,
                       const void *data, size_t data_len, WriteFlags write_flags, OpenFlags flags,
                       std::optional<LockOwner> lock_owner, ReplyWrite reply);
    virtual void flush(const Request &req, INodeNo ino, FileHandle fh, LockOwner lock_owner,
                       ReplyEmpty reply);
    virtual void release(const Request &req, INodeNo ino, FileHandle fh, OpenFlags flags,
                         std::optional<LockOwner> lock_owner, bool flush, ReplyEmpty reply);
    virtual void fsync(const Request &req, INodeNo ino, FileHandle fh, bool datasync,
                       ReplyEmpty reply);
    virtual void opendir(const Request &req, INodeNo ino, OpenFlags flags, ReplyOpen reply);
    virtual void readdir(const Request &req, INodeNo ino, FileHandle fh, uint64_t offset,
                         ReplyDirectory reply);
    virtual void readdirplus(const Request &req, INodeNo ino, FileHandle fh, uint64_t offset,
                             ReplyDirectoryPlus reply);
    virtual void releasedir(const Request &req, INodeNo ino, FileHandle fh, OpenFlags flags,
                            ReplyEmpty reply);
    virtual void fsyncdir(const Request &req, INodeNo ino, FileHandle fh, bool datasync,
                          ReplyEmpty reply);
    virtual void statfs(const Request &req, INodeNo ino, ReplyStatfs reply);
    virtual void setxattr(const Request &req, INodeNo ino, std::string_view name, const void *value,
                          size_t value_len, int32_t flags, uint32_t position, ReplyEmpty reply);
    virtual void getxattr(const Request &req, INodeNo ino, std::string_view name, uint32_t size,
                          ReplyXattr reply);
    virtual void listxattr(const Request &req, INodeNo ino, uint32_t size, ReplyXattr reply);
    virtual void removexattr(const Request &req, INodeNo ino, std::string_view name,
                             ReplyEmpty reply);
    virtual void access(const Request &req, INodeNo ino, AccessFlags mask, ReplyEmpty reply);
    virtual void create(const Request &req, INodeNo parent, std::string_view name, uint32_t mode,
                        uint32_t umask, int32_t flags, ReplyCreate reply);
    virtual void ioctl(const Request &req, INodeNo ino, FileHandle fh, IoctlFlags flags,
                       uint32_t cmd, const void *in_data, size_t in_data_len, uint32_t out_size,
                       ReplyIoctl reply);
    virtual void fallocate(const Request &req, INodeNo ino, FileHandle fh, uint64_t offset,
                           uint64_t length, int32_t mode, ReplyEmpty reply);
    virtual void lseek(const Request &req, INodeNo ino, FileHandle fh, int64_t offset,
                       int32_t whence, ReplyLseek reply);
    virtual void copy_file_range(const Request &req, INodeNo ino_in, FileHandle fh_in,
                                 uint64_t offset_in, INodeNo ino_out, FileHandle fh_out,
                                 uint64_t offset_out, uint64_t len, CopyFileRangeFlags flags,
                                 ReplyWrite reply);
};

// ---------------------------------------------------------------------------
// Session and BackgroundSession (fuser: session.rs)
// ---------------------------------------------------------------------------

class BackgroundSession;

// fuser: pub struct Session<FS>: a mounted filesystem and its event loop.
// The adapter owns the Filesystem for the whole session (fuser keeps it inside
// the Session) and is responsible for destroy() after the loop ends.
class Session {
public:
    // fuser: Session::new(filesystem, mountpoint, options): mounts, then sends
    // the INIT reply. Err: the message main.rs logs after "mount failed: ".
    static std::expected<Session, std::string> new_(Filesystem &fs, std::string_view mountpoint,
                                                    const Config &config);
    // The same under fuser's name (open is a companion, since `new` cannot be
    // overloaded with an operator in C++; main.rs uses new_).
    static std::expected<Session, std::string> open(Filesystem &fs, std::string_view mountpoint,
                                                    const Config &config) {
        return new_(fs, mountpoint, config);
    }

    Session(Session &&other) noexcept;
    Session &operator=(Session &&other) noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    ~Session();

    // fuser: Session::notifier
    Notifier notifier() const;
    // fuser: AsFd for Session: the /dev/fuse descriptor.
    int as_fd() const;
    // fuser: Session::unmount
    std::expected<void, std::string> unmount();
    // fuser: Session::spawn: run the loop in a background thread
    std::expected<BackgroundSession, std::string> spawn();
    // fuser: Session::run: run the loop in this thread to its end
    std::expected<void, std::string> run();

    // fuser's config.n_threads.unwrap_or(1)
    size_t n_threads() const;
    // The paths and ACL the loop needs after the Session itself is gone
    // (spawn moves the session into the loop thread).
    std::string_view mountpoint() const;

private:
    Session();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// fuser: pub struct BackgroundSession: `pub guard: JoinHandle<...>` plus the
// mount. main.rs reads `bg.guard` and calls `bg.guard.join()`; here `guard` is
// a value whose join() waits for the loop thread and returns fuser's
// io::Result<()> as expected<void, std::string>.
class BackgroundSession {
public:
    struct Guard {
        struct State;
        std::shared_ptr<State> state;
        // fuser: JoinHandle::join: Ok(Ok(())) when the loop ended cleanly,
        // Ok(Err(e)) for a loop error, Err for a panicked thread.
        std::expected<void, std::string> join();
    };

    BackgroundSession() = default;
    // Unmount the filesystem and join the background thread.
    std::expected<void, std::string> umount_and_join();
    // Returns an object that can be used to send notifications to the kernel
    Notifier notifier() const { return notifier_; }
    // Join the filesystem thread.
    std::expected<void, std::string> join() { return guard.join(); }

    // fuser's public field `guard`
    Guard guard;

private:
    friend class Session;
    Notifier notifier_;
};

// Out-of-line definitions of the named flag constants (declared static const in
// the classes above, so that each is one complete object; fuser: `const NAME =
// ...` inside bitflags!).
const inline FopenFlags FopenFlags::FOPEN_DIRECT_IO{1U << 0};
const inline FopenFlags FopenFlags::FOPEN_KEEP_CACHE{1U << 1};
const inline FopenFlags FopenFlags::FOPEN_NONSEEKABLE{1U << 2};
const inline FopenFlags FopenFlags::FOPEN_CACHE_DIR{1U << 3};
const inline FopenFlags FopenFlags::FOPEN_STREAM{1U << 4};
const inline FopenFlags FopenFlags::FOPEN_NOFLUSH{1U << 5};
const inline FopenFlags FopenFlags::FOPEN_PARALLEL_DIRECT_WRITES{1U << 6};
const inline FopenFlags FopenFlags::FOPEN_PASSTHROUGH{1U << 7};

const inline WriteFlags WriteFlags::FUSE_WRITE_CACHE{1U << 0};
const inline WriteFlags WriteFlags::FUSE_WRITE_LOCKOWNER{1U << 1};
const inline WriteFlags WriteFlags::FUSE_WRITE_KILL_SUIDGID{1U << 2};

const inline IoctlFlags IoctlFlags::FUSE_IOCTL_COMPAT{1U << 0};
const inline IoctlFlags IoctlFlags::FUSE_IOCTL_UNRESTRICTED{1U << 1};
const inline IoctlFlags IoctlFlags::FUSE_IOCTL_RETRY{1U << 2};
const inline IoctlFlags IoctlFlags::FUSE_IOCTL_32BIT{1U << 3};
const inline IoctlFlags IoctlFlags::FUSE_IOCTL_DIR{1U << 4};
const inline IoctlFlags IoctlFlags::FUSE_IOCTL_COMPAT_X32{1U << 5};

const inline RenameFlags RenameFlags::RENAME_NOREPLACE_{1U << 0};
const inline RenameFlags RenameFlags::RENAME_EXCHANGE_{1U << 1};
const inline RenameFlags RenameFlags::RENAME_WHITEOUT_{1U << 2};

const inline AccessFlags AccessFlags::F_OK_{0};
const inline AccessFlags AccessFlags::X_OK_{1};
const inline AccessFlags AccessFlags::W_OK_{2};
const inline AccessFlags AccessFlags::R_OK_{4};

const inline InitFlags InitFlags::FUSE_ASYNC_READ{1ULL << 0};
const inline InitFlags InitFlags::FUSE_POSIX_LOCKS{1ULL << 1};
const inline InitFlags InitFlags::FUSE_FILE_OPS{1ULL << 2};
const inline InitFlags InitFlags::FUSE_ATOMIC_O_TRUNC{1ULL << 3};
const inline InitFlags InitFlags::FUSE_EXPORT_SUPPORT{1ULL << 4};
const inline InitFlags InitFlags::FUSE_BIG_WRITES{1ULL << 5};
const inline InitFlags InitFlags::FUSE_DONT_MASK{1ULL << 6};
const inline InitFlags InitFlags::FUSE_SPLICE_WRITE{1ULL << 7};
const inline InitFlags InitFlags::FUSE_SPLICE_MOVE{1ULL << 8};
const inline InitFlags InitFlags::FUSE_SPLICE_READ{1ULL << 9};
const inline InitFlags InitFlags::FUSE_FLOCK_LOCKS{1ULL << 10};
const inline InitFlags InitFlags::FUSE_HAS_IOCTL_DIR{1ULL << 11};
const inline InitFlags InitFlags::FUSE_AUTO_INVAL_DATA{1ULL << 12};
const inline InitFlags InitFlags::FUSE_DO_READDIRPLUS{1ULL << 13};
const inline InitFlags InitFlags::FUSE_READDIRPLUS_AUTO{1ULL << 14};
const inline InitFlags InitFlags::FUSE_ASYNC_DIO{1ULL << 15};
const inline InitFlags InitFlags::FUSE_WRITEBACK_CACHE{1ULL << 16};
const inline InitFlags InitFlags::FUSE_NO_OPEN_SUPPORT{1ULL << 17};
const inline InitFlags InitFlags::FUSE_PARALLEL_DIROPS{1ULL << 18};
const inline InitFlags InitFlags::FUSE_HANDLE_KILLPRIV{1ULL << 19};
const inline InitFlags InitFlags::FUSE_POSIX_ACL{1ULL << 20};
const inline InitFlags InitFlags::FUSE_ABORT_ERROR{1ULL << 21};
const inline InitFlags InitFlags::FUSE_MAX_PAGES{1ULL << 22};
const inline InitFlags InitFlags::FUSE_CACHE_SYMLINKS{1ULL << 23};
const inline InitFlags InitFlags::FUSE_NO_OPENDIR_SUPPORT{1ULL << 24};
const inline InitFlags InitFlags::FUSE_EXPLICIT_INVAL_DATA{1ULL << 25};
const inline InitFlags InitFlags::FUSE_MAP_ALIGNMENT{1ULL << 26};
const inline InitFlags InitFlags::FUSE_SUBMOUNTS{1ULL << 27};
const inline InitFlags InitFlags::FUSE_HANDLE_KILLPRIV_V2{1ULL << 28};
const inline InitFlags InitFlags::FUSE_SETXATTR_EXT{1ULL << 29};
const inline InitFlags InitFlags::FUSE_INIT_EXT{1ULL << 30};
const inline InitFlags InitFlags::FUSE_INIT_RESERVED{1ULL << 31};
const inline InitFlags InitFlags::FUSE_SECURITY_CTX{1ULL << 32};
const inline InitFlags InitFlags::FUSE_HAS_INODE_DAX{1ULL << 33};
const inline InitFlags InitFlags::FUSE_CREATE_SUPP_GROUP{1ULL << 34};
const inline InitFlags InitFlags::FUSE_HAS_EXPIRE_ONLY{1ULL << 35};
const inline InitFlags InitFlags::FUSE_DIRECT_IO_ALLOW_MMAP{1ULL << 36};
const inline InitFlags InitFlags::FUSE_PASSTHROUGH{1ULL << 37};
const inline InitFlags InitFlags::FUSE_NO_EXPORT_SUPPORT{1ULL << 38};
const inline InitFlags InitFlags::FUSE_HAS_RESEND{1ULL << 39};
const inline InitFlags InitFlags::FUSE_ALLOW_IDMAP{1ULL << 40};
const inline InitFlags InitFlags::FUSE_OVER_IO_URING{1ULL << 41};
const inline InitFlags InitFlags::FUSE_REQUEST_TIMEOUT{1ULL << 42};

// Out-of-line definitions of the Errno constants. C++ deviation: glibc defines
// EPERM & co. as macros (<errno.h>), a macro cannot be a class member, so each
// constant carries a trailing underscore: Errno::ENOENT_ (fuser: Errno::ENOENT).
const inline Errno Errno::EPERM_{EPERM};                     // errno EPERM
const inline Errno Errno::ENOENT_{ENOENT};                   // errno ENOENT
const inline Errno Errno::ESRCH_{ESRCH};                     // errno ESRCH
const inline Errno Errno::EINTR_{EINTR};                     // errno EINTR
const inline Errno Errno::EIO_{EIO};                         // errno EIO
const inline Errno Errno::ENXIO_{ENXIO};                     // errno ENXIO
const inline Errno Errno::E2BIG_{E2BIG};                     // errno E2BIG
const inline Errno Errno::ENOEXEC_{ENOEXEC};                 // errno ENOEXEC
const inline Errno Errno::EBADF_{EBADF};                     // errno EBADF
const inline Errno Errno::ECHILD_{ECHILD};                   // errno ECHILD
const inline Errno Errno::EAGAIN_{EAGAIN};                   // errno EAGAIN
const inline Errno Errno::ENOMEM_{ENOMEM};                   // errno ENOMEM
const inline Errno Errno::EACCES_{EACCES};                   // errno EACCES
const inline Errno Errno::EFAULT_{EFAULT};                   // errno EFAULT
const inline Errno Errno::ENOTBLK_{ENOTBLK};                 // errno ENOTBLK
const inline Errno Errno::EBUSY_{EBUSY};                     // errno EBUSY
const inline Errno Errno::EEXIST_{EEXIST};                   // errno EEXIST
const inline Errno Errno::EXDEV_{EXDEV};                     // errno EXDEV
const inline Errno Errno::ENODEV_{ENODEV};                   // errno ENODEV
const inline Errno Errno::ENOTDIR_{ENOTDIR};                 // errno ENOTDIR
const inline Errno Errno::EISDIR_{EISDIR};                   // errno EISDIR
const inline Errno Errno::EINVAL_{EINVAL};                   // errno EINVAL
const inline Errno Errno::ENFILE_{ENFILE};                   // errno ENFILE
const inline Errno Errno::EMFILE_{EMFILE};                   // errno EMFILE
const inline Errno Errno::ENOTTY_{ENOTTY};                   // errno ENOTTY
const inline Errno Errno::ETXTBSY_{ETXTBSY};                 // errno ETXTBSY
const inline Errno Errno::EFBIG_{EFBIG};                     // errno EFBIG
const inline Errno Errno::ENOSPC_{ENOSPC};                   // errno ENOSPC
const inline Errno Errno::ESPIPE_{ESPIPE};                   // errno ESPIPE
const inline Errno Errno::EROFS_{EROFS};                     // errno EROFS
const inline Errno Errno::EMLINK_{EMLINK};                   // errno EMLINK
const inline Errno Errno::EPIPE_{EPIPE};                     // errno EPIPE
const inline Errno Errno::EDOM_{EDOM};                       // errno EDOM
const inline Errno Errno::ERANGE_{ERANGE};                   // errno ERANGE
const inline Errno Errno::EDEADLK_{EDEADLK};                 // errno EDEADLK
const inline Errno Errno::ENAMETOOLONG_{ENAMETOOLONG};       // errno ENAMETOOLONG
const inline Errno Errno::ENOLCK_{ENOLCK};                   // errno ENOLCK
const inline Errno Errno::ENOSYS_{ENOSYS};                   // errno ENOSYS
const inline Errno Errno::ENOTEMPTY_{ENOTEMPTY};             // errno ENOTEMPTY
const inline Errno Errno::ELOOP_{ELOOP};                     // errno ELOOP
const inline Errno Errno::EWOULDBLOCK_{EWOULDBLOCK};         // errno EWOULDBLOCK
const inline Errno Errno::ENOMSG_{ENOMSG};                   // errno ENOMSG
const inline Errno Errno::EIDRM_{EIDRM};                     // errno EIDRM
const inline Errno Errno::EREMOTE_{EREMOTE};                 // errno EREMOTE
const inline Errno Errno::ENOLINK_{ENOLINK};                 // errno ENOLINK
const inline Errno Errno::EPROTO_{EPROTO};                   // errno EPROTO
const inline Errno Errno::EMULTIHOP_{EMULTIHOP};             // errno EMULTIHOP
const inline Errno Errno::EBADMSG_{EBADMSG};                 // errno EBADMSG
const inline Errno Errno::EOVERFLOW_{EOVERFLOW};             // errno EOVERFLOW
const inline Errno Errno::EILSEQ_{EILSEQ};                   // errno EILSEQ
const inline Errno Errno::EUSERS_{EUSERS};                   // errno EUSERS
const inline Errno Errno::ENOTSOCK_{ENOTSOCK};               // errno ENOTSOCK
const inline Errno Errno::EDESTADDRREQ_{EDESTADDRREQ};       // errno EDESTADDRREQ
const inline Errno Errno::EMSGSIZE_{EMSGSIZE};               // errno EMSGSIZE
const inline Errno Errno::EPROTOTYPE_{EPROTOTYPE};           // errno EPROTOTYPE
const inline Errno Errno::ENOPROTOOPT_{ENOPROTOOPT};         // errno ENOPROTOOPT
const inline Errno Errno::EPROTONOSUPPORT_{EPROTONOSUPPORT}; // errno EPROTONOSUPPORT
const inline Errno Errno::ESOCKTNOSUPPORT_{ESOCKTNOSUPPORT}; // errno ESOCKTNOSUPPORT
const inline Errno Errno::EOPNOTSUPP_{EOPNOTSUPP};           // errno EOPNOTSUPP
const inline Errno Errno::EPFNOSUPPORT_{EPFNOSUPPORT};       // errno EPFNOSUPPORT
const inline Errno Errno::EAFNOSUPPORT_{EAFNOSUPPORT};       // errno EAFNOSUPPORT
const inline Errno Errno::EADDRINUSE_{EADDRINUSE};           // errno EADDRINUSE
const inline Errno Errno::EADDRNOTAVAIL_{EADDRNOTAVAIL};     // errno EADDRNOTAVAIL
const inline Errno Errno::ENETDOWN_{ENETDOWN};               // errno ENETDOWN
const inline Errno Errno::ENETUNREACH_{ENETUNREACH};         // errno ENETUNREACH
const inline Errno Errno::ENETRESET_{ENETRESET};             // errno ENETRESET
const inline Errno Errno::ECONNABORTED_{ECONNABORTED};       // errno ECONNABORTED
const inline Errno Errno::ECONNRESET_{ECONNRESET};           // errno ECONNRESET
const inline Errno Errno::ENOBUFS_{ENOBUFS};                 // errno ENOBUFS
const inline Errno Errno::EISCONN_{EISCONN};                 // errno EISCONN
const inline Errno Errno::ENOTCONN_{ENOTCONN};               // errno ENOTCONN
const inline Errno Errno::ESHUTDOWN_{ESHUTDOWN};             // errno ESHUTDOWN
const inline Errno Errno::ETOOMANYREFS_{ETOOMANYREFS};       // errno ETOOMANYREFS
const inline Errno Errno::ETIMEDOUT_{ETIMEDOUT};             // errno ETIMEDOUT
const inline Errno Errno::ECONNREFUSED_{ECONNREFUSED};       // errno ECONNREFUSED
const inline Errno Errno::EHOSTDOWN_{EHOSTDOWN};             // errno EHOSTDOWN
const inline Errno Errno::EHOSTUNREACH_{EHOSTUNREACH};       // errno EHOSTUNREACH
const inline Errno Errno::EALREADY_{EALREADY};               // errno EALREADY
const inline Errno Errno::EINPROGRESS_{EINPROGRESS};         // errno EINPROGRESS
const inline Errno Errno::ESTALE_{ESTALE};                   // errno ESTALE
const inline Errno Errno::EDQUOT_{EDQUOT};                   // errno EDQUOT
const inline Errno Errno::ECANCELED_{ECANCELED};             // errno ECANCELED
const inline Errno Errno::EOWNERDEAD_{EOWNERDEAD};           // errno EOWNERDEAD
const inline Errno Errno::ENOTRECOVERABLE_{ENOTRECOVERABLE}; // errno ENOTRECOVERABLE
const inline Errno Errno::ENOTSUP_{ENOTSUP};                 // errno ENOTSUP
const inline Errno Errno::ENODATA_{ENODATA};                 // errno ENODATA
const inline Errno Errno::NO_XATTR_{ENODATA};                // errno ENODATA

} // namespace ovl::fuse

#endif // OVL_FUSE_FUSE_HPP
