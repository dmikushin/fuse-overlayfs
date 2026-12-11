// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: ll/flags/*.rs plus the two flag modules of the crate root whose names fuser publishes
// through lib.rs: access_flags.rs and rename_flags.rs. One class per fuser bitflags! type, the
// same constant names and values, bitflags' methods: empty() (`T{}` here, see below),
// from_bits_retain(), bits(), contains(), intersects(), operator| & |= &= ~, operator==.
//
// C++ deviation: bitflags' Display/Debug of a flag set prints the decimal value; a flag set
// interpolated in a log is formatted by fmt_flags() here.
//
// C++ deviation: some constants carry a trailing underscore (InitFlags::FUSE_DONT_MASK_), because
// <linux/fuse.h>, <fuse3/fuse_common.h>, <stdio.h> and <unistd.h> define those names as macros,
// and a TU that includes any of them (fuse.hpp does, transitively) would otherwise have the
// identifier replaced. macOS-only names (FUSE_ALLOCATE, RENAME_* on non-Linux, ...) are not
// defined: this port is Linux.
//
// The static const members below are declared, not defined here: ll/flags.cpp holds the
// out-of-line definitions, so each one is a complete object that can be bound to a reference.

#ifndef OVL_FUSE_LL_FLAGS_HPP
#define OVL_FUSE_LL_FLAGS_HPP

#include <cstdint>
#include <ostream>
#include <string>

namespace ovl::fuse::ll {

// fuser: bitflags! types. bitflags' methods keep their names, except Self::empty() (the empty
// set, a constant in Rust) which becomes the value `T{}`, and is_empty() (the Rust method).
// C++ deviation: fuser's `impl Display` of a flag set prints its value; fmt_flags() does that,
// and operator<< forwards to it.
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
    static const IoctlFlags FUSE_IOCTL_COMPAT_, FUSE_IOCTL_UNRESTRICTED_, FUSE_IOCTL_RETRY_,
        FUSE_IOCTL_32BIT_, FUSE_IOCTL_DIR_, FUSE_IOCTL_COMPAT_X32_;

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

// fuser: RenameFlags (rename_flags.rs), the renameat2 flags. The three constants carry a
// trailing underscore: glibc stdio.h defines RENAME_NOREPLACE (and siblings) as macros under
// __USE_GNU, a portable C++ TU cannot rely on them being absent.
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

// fuser: AccessFlags (access_flags.rs, `bitflags! { pub struct AccessFlags: i32 }`): i32 storage,
// from_bits_retain(i32), bits() -> i32, and Display prints the signed value. F_OK_ is the empty set
// (<unistd.h> defines F_OK and friends as macros, hence the trailing underscore).
class AccessFlags {
public:
    constexpr AccessFlags() = default;
    constexpr explicit AccessFlags(int32_t bits) : bits_(bits) {}
    static constexpr AccessFlags from_bits_retain(int32_t bits) { return AccessFlags(bits); }
    constexpr int32_t bits() const { return bits_; }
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
    int32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(AccessFlags, int32_t)

// fuser: InitFlags (ll/flags/init_flags.rs), u64. Every constant carries the trailing underscore
// (<linux/fuse.h> defines every FUSE_* capability as a macro). macOS-only names (FUSE_ALLOCATE
// etc.) are not defined: this port is Linux.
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
    // fuser: fn pair(self) -> (u32, u32): the low word carries bits 0-31, the high word bits
    // 32-63 (ll/flags/init_flags.rs).
    constexpr std::pair<uint32_t, uint32_t> pair() const {
        return {static_cast<uint32_t>(bits_), static_cast<uint32_t>(bits_ >> 32)};
    }
    static const InitFlags FUSE_ASYNC_READ_, FUSE_POSIX_LOCKS_, FUSE_FILE_OPS_,
        FUSE_ATOMIC_O_TRUNC_, FUSE_EXPORT_SUPPORT_, FUSE_BIG_WRITES_, FUSE_DONT_MASK_,
        FUSE_SPLICE_WRITE_, FUSE_SPLICE_MOVE_, FUSE_SPLICE_READ_, FUSE_FLOCK_LOCKS_,
        FUSE_HAS_IOCTL_DIR_, FUSE_AUTO_INVAL_DATA_, FUSE_DO_READDIRPLUS_, FUSE_READDIRPLUS_AUTO_,
        FUSE_ASYNC_DIO_, FUSE_WRITEBACK_CACHE_, FUSE_NO_OPEN_SUPPORT_, FUSE_PARALLEL_DIROPS_,
        FUSE_HANDLE_KILLPRIV_, FUSE_POSIX_ACL_, FUSE_ABORT_ERROR_, FUSE_MAX_PAGES_,
        FUSE_CACHE_SYMLINKS_, FUSE_NO_OPENDIR_SUPPORT_, FUSE_EXPLICIT_INVAL_DATA_,
        FUSE_MAP_ALIGNMENT_, FUSE_SUBMOUNTS_, FUSE_HANDLE_KILLPRIV_V2_, FUSE_SETXATTR_EXT_,
        FUSE_INIT_EXT_, FUSE_INIT_RESERVED_, FUSE_SECURITY_CTX_, FUSE_HAS_INODE_DAX_,
        FUSE_CREATE_SUPP_GROUP_, FUSE_HAS_EXPIRE_ONLY_, FUSE_DIRECT_IO_ALLOW_MMAP_,
        FUSE_PASSTHROUGH_, FUSE_NO_EXPORT_SUPPORT_, FUSE_HAS_RESEND_, FUSE_ALLOW_IDMAP_,
        FUSE_OVER_IO_URING_, FUSE_REQUEST_TIMEOUT_;

private:
    uint64_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(InitFlags, uint64_t)

// fuser: BsdFileFlags (bsd_file_flags.rs), macOS only, always None on Linux; kept because
// fuser's trait signature mentions it.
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

// fuser: FsyncFlags (ll/flags/fsync_flags.rs).
class FsyncFlags {
public:
    constexpr FsyncFlags() = default;
    constexpr explicit FsyncFlags(uint32_t bits) : bits_(bits) {}
    static constexpr FsyncFlags from_bits_retain(uint32_t bits) { return FsyncFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(FsyncFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(FsyncFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr FsyncFlags &operator|=(FsyncFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr FsyncFlags &operator&=(FsyncFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    /// Sync data only, not metadata.
    static const FsyncFlags FUSE_FSYNC_FDATASYNC_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(FsyncFlags, uint32_t)

// fuser: GetattrFlags (ll/flags/getattr_flags.rs).
class GetattrFlags {
public:
    constexpr GetattrFlags() = default;
    constexpr explicit GetattrFlags(uint32_t bits) : bits_(bits) {}
    static constexpr GetattrFlags from_bits_retain(uint32_t bits) { return GetattrFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(GetattrFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(GetattrFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr GetattrFlags &operator|=(GetattrFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr GetattrFlags &operator&=(GetattrFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    /// Indicates that `fuse_getattr_in.fh` contains a valid file handle.
    static const GetattrFlags FUSE_GETATTR_FH_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(GetattrFlags, uint32_t)

// fuser: PollFlags (ll/flags/poll_flags.rs). The `FUSE_POLL` name is the opcode's (a scoped enum
// in ll/fuse_abi.hpp), so bitflags' fully-qualified name keeps fuser's enumerator: FUSE_POLL_.
class PollFlags {
public:
    constexpr PollFlags() = default;
    constexpr explicit PollFlags(uint32_t bits) : bits_(bits) {}
    static constexpr PollFlags from_bits_retain(uint32_t bits) { return PollFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(PollFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(PollFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr PollFlags &operator|=(PollFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr PollFlags &operator&=(PollFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    /// Request poll notify.
    static const PollFlags FUSE_POLL_SCHEDULE_NOTIFY_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(PollFlags, uint32_t)

// fuser: ReadFlags (ll/flags/read_flags.rs).
class ReadFlags {
public:
    constexpr ReadFlags() = default;
    constexpr explicit ReadFlags(uint32_t bits) : bits_(bits) {}
    static constexpr ReadFlags from_bits_retain(uint32_t bits) { return ReadFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(ReadFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(ReadFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr ReadFlags &operator|=(ReadFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr ReadFlags &operator&=(ReadFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    /// Indicates that `fuse_read_in.lock_owner` contains lock owner.
    /// Users typically do not need to check this flag.
    static const ReadFlags FUSE_READ_LOCKOWNER_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(ReadFlags, uint32_t)

// fuser: ReleaseFlags (ll/flags/release_flags.rs).
class ReleaseFlags {
public:
    constexpr ReleaseFlags() = default;
    constexpr explicit ReleaseFlags(uint32_t bits) : bits_(bits) {}
    static constexpr ReleaseFlags from_bits_retain(uint32_t bits) { return ReleaseFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(ReleaseFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(ReleaseFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr ReleaseFlags &operator|=(ReleaseFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr ReleaseFlags &operator&=(ReleaseFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    /// Flush the file on release.
    static const ReleaseFlags FUSE_RELEASE_FLUSH_;
    /// Unlock flock on release.
    static const ReleaseFlags FUSE_RELEASE_FLOCK_UNLOCK_;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(ReleaseFlags, uint32_t)

// fuser: FattrFlags (ll/flags/fattr_flags.rs), the fuse_setattr_in.valid bitmask. The fused names
// of the enumerators (FATTR_*) are not macros in any system header.
class FattrFlags {
public:
    constexpr FattrFlags() = default;
    constexpr explicit FattrFlags(uint32_t bits) : bits_(bits) {}
    static constexpr FattrFlags from_bits_retain(uint32_t bits) { return FattrFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(FattrFlags other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(FattrFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr FattrFlags &operator|=(FattrFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr FattrFlags &operator&=(FattrFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    static const FattrFlags FATTR_MODE, FATTR_UID, FATTR_GID, FATTR_SIZE, FATTR_ATIME, FATTR_MTIME,
        FATTR_FH, FATTR_ATIME_NOW, FATTR_MTIME_NOW, FATTR_LOCKOWNER, FATTR_CTIME;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(FattrFlags, uint32_t)

// fuser: CuseInitFlags (ll/flags/cuse_init_flags.rs).
class CuseInitFlags {
public:
    constexpr CuseInitFlags() = default;
    constexpr explicit CuseInitFlags(uint32_t bits) : bits_(bits) {}
    static constexpr CuseInitFlags from_bits_retain(uint32_t bits) { return CuseInitFlags(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(CuseInitFlags other) const {
        return (bits_ & other.bits_) == other.bits_;
    }
    constexpr bool intersects(CuseInitFlags other) const { return (bits_ & other.bits_) != 0; }
    constexpr CuseInitFlags &operator|=(CuseInitFlags other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr CuseInitFlags &operator&=(CuseInitFlags other) {
        bits_ &= other.bits_;
        return *this;
    }
    /// Use unrestricted ioctl.
    static const CuseInitFlags CUSE_UNRESTRICTED_IOCTL;

private:
    uint32_t bits_ = 0;
};
OVL_FUSE_FLAGS_OPERATORS(CuseInitFlags, uint32_t)

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_FLAGS_HPP
