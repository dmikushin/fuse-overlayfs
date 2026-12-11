// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: ll/request.rs lines 1-940 -- the first half of the low-level request layer.
//
//   RequestError and its Display (28-235), with validate_off_t
//   the operation structs Lookup .. RemoveXAttr and their accessors (285-944)
//
// The declarations are ll/request.hpp (the whole Rust file); request_b.cpp takes lines
// 941-2336. Translated function by function, in the same order, with the same comments.

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <iterator>

#include <sys/stat.h>

#include "../fuse.hpp"
#include "../../log.hpp"
#include "../../util.hpp"
#include "request.hpp"

namespace ovl::fuse::ll {

namespace {

} // namespace


// fuser: std::fmt::Formatter::debug_tuple(name).finish()
std::string debug_tuple(std::string_view name, std::string_view inner) {
    std::string out(name);
    out += '(';
    out += inner;
    out += ')';
    return out;
}

// fuser: `{:?}` of an `Option<u32>` / `Option<u64>`: "Some(644)" / "None" (core's Option Debug
// formats the payload through ITS Debug, an integer's Debug being its decimal value).
std::string debug_opt_u32(const std::optional<uint32_t> &v) {
    return v ? "Some(" + std::to_string(*v) + ")" : "None";
}
std::string debug_opt_u64(const std::optional<uint64_t> &v) {
    return v ? "Some(" + std::to_string(*v) + ")" : "None";
}

// fuser: `{:?}` of an `Option<FileHandle>`: "Some(FileHandle(7))" / "None".
std::string debug_opt_file_handle(const std::optional<FileHandle> &h) {
    return h ? "Some(" + debug_tuple("FileHandle", std::to_string(h->v)) + ")" : "None";
}

// fuser: `{:?}` of an `Option<BsdFileFlags>` on a linux build: the Display of the flag set is
// its decimal bits, so Some(BsdFileFlags(5)) / None.
std::string debug_opt_bsd_flags(const std::optional<BsdFileFlags> &f) {
    return f ? "Some(" + debug_tuple("BsdFileFlags", std::to_string(f->bits())) + ")" : "None";
}

// fuser: `{:?}` of an `Option<TimeOrNow>`: TimeOrNow has a derived Debug (ll/mod.rs 32-41), so
// "Now" or "SpecificTime(SystemTime { tv_sec: 1, tv_nsec: 2 })".
std::string debug_opt_time_or_now(const std::optional<TimeOrNow> &t) {
    if (!t) {
        return "None";
    }
    if (t->is_now()) {
        return "Some(Now)";
    }
    return "Some(SpecificTime(" + debug_system_time(t->time()) + "))";
}

// fuser: `{:?}` of an `Option<SystemTime>`.
std::string debug_opt_system_time(const std::optional<std::chrono::system_clock::time_point> &t) {
    return t ? "Some(" + debug_system_time(*t) + ")" : "None";
}


// Rust `{:?}` of a `SystemTime` (std's derived Debug of a struct with two i64 fields), in the
// shape std prints: "SystemTime { tv_sec: <i64>, tv_nsec: <i64> }". seconds and microseconds
// are taken apart exactly as SystemTime::duration_since(UNIX_EPOCH) reports them; a time
// before the epoch has a negative tv_sec and a non-negative tv_nsec.
std::string debug_system_time(std::chrono::system_clock::time_point t) {
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    long long sec = ns / 1000000000LL;
    long long nsec = ns % 1000000000LL;
    if (nsec < 0) {
        nsec += 1000000000LL;
        sec -= 1;
    }
    return "SystemTime { tv_sec: " + std::to_string(sec) + ", tv_nsec: " + std::to_string(nsec) +
           " }";
}

// ---------------------------------------------------------------------------
// ll/mod.rs 191-195: impl Display for Version
// ---------------------------------------------------------------------------

std::string Version::format() const { return std::to_string(major) + "." + std::to_string(minor); }

// ---------------------------------------------------------------------------
// impl Display for INodeNo / FileHandle / LockOwner (ll/request.rs 94-160): the decimal value
// ---------------------------------------------------------------------------

std::string format(const INodeNo &x) { return std::to_string(x.v); }
std::string format(const FileHandle &x) { return std::to_string(x.v); }
std::string format(const LockOwner &x) { return std::to_string(x.v); }

std::ostream &operator<<(std::ostream &os, const INodeNo &x) { return os << format(x); }
std::ostream &operator<<(std::ostream &os, const FileHandle &x) { return os << format(x); }
std::ostream &operator<<(std::ostream &os, const LockOwner &x) { return os << format(x); }
std::ostream &operator<<(std::ostream &os, const Version &x) { return os << x.format(); }

// fuser: the newtypes' constant value (ll/request.rs 85).
const INodeNo INodeNo::ROOT = INodeNo(1);

// ---------------------------------------------------------------------------
// impl Display for RequestError (ll/request.rs 208-223)
// ---------------------------------------------------------------------------

std::string RequestError::format() const {
    switch (kind_) {
    case RequestErrorKind::ShortReadHeader:
        return "Short read of FUSE request header (" + std::to_string(a_) + " < " +
               std::to_string(sizeof(abi::fuse_in_header)) + ")";
    case RequestErrorKind::UnknownOperation:
        return "Unknown FUSE opcode (" + std::to_string(a_) + ")";
    case RequestErrorKind::ShortRead:
        return "Short read of FUSE request (" + std::to_string(a_) + " < " + std::to_string(b_) +
               ")";
    case RequestErrorKind::InsufficientData:
        return "Insufficient argument data";
    }
    return "Insufficient argument data";
}

// ---------------------------------------------------------------------------
// Lock (ll/request.rs 162-179)
// ---------------------------------------------------------------------------

Lock lock_from_abi(const abi::fuse_file_lock &x) {
    return Lock{.range = {x.start, x.end}, .typ = x.typ, .pid = x.pid};
}

// fuser: FilenameInDir takes its `{:?}` from #[derive(Debug)] over its fields: `dir:
// <INodeNo's Debug>` (the derived tuple-struct form "INodeNo(1)", measured on the oracle) and
// `name: <OsStr's Debug>`. Display of INodeNo (the decimal value) is NOT what Debug prints.
std::string format_debug(const FilenameInDir &x) {
    std::string out = "FilenameInDir { dir: ";
    out += debug_tuple("INodeNo", std::to_string(x.dir.v));
    out += ", name: ";
    out += ovl::rust_debug_os_str(x.name);
    out += " }";
    return out;
}
std::ostream &operator<<(std::ostream &os, const FilenameInDir &x) {
    return os << format_debug(x);
}

// ---------------------------------------------------------------------------
// fn validate_off_t (ll/request.rs 227-235)
// ---------------------------------------------------------------------------

std::expected<void, Errno> validate_off_t(std::string_view name, uint64_t value) {
    // Value is unsigned, and libfuse silently casts it to signed `off_t`.
    // The value is supposed to be in range `0..=i64::MAX`, so validate.
    if (value > static_cast<uint64_t>(INT64_MAX)) {
        LOG_WARN("{}={} is out of range", name, value);
        return std::unexpected(Errno::EINVAL_);
    }
    return {};
}

namespace op {

// ---------------------------------------------------------------------------
// GetAttr (ll/request.rs 321-342)
// ---------------------------------------------------------------------------

GetattrFlags GetAttr::getattr_flags() const {
    return GetattrFlags::from_bits_retain(arg.getattr_flags);
}

std::optional<FileHandle> GetAttr::file_handle() const {
    if (getattr_flags().contains(GetattrFlags::FUSE_GETATTR_FH_)) {
        return FileHandle(arg.fh);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// SetAttr (ll/request.rs 344-509)
// ---------------------------------------------------------------------------

FattrFlags SetAttr::valid() const { return FattrFlags::from_bits_retain(arg.valid); }

std::optional<uint32_t> SetAttr::mode_to_set() const {
    if (valid().contains(FattrFlags::FATTR_MODE)) {
        return arg.mode;
    }
    return std::nullopt;
}

std::optional<uint32_t> SetAttr::uid() const {
    if (valid().contains(FattrFlags::FATTR_UID)) {
        return arg.uid;
    }
    return std::nullopt;
}

std::optional<uint32_t> SetAttr::gid() const {
    if (valid().contains(FattrFlags::FATTR_GID)) {
        return arg.gid;
    }
    return std::nullopt;
}

std::optional<uint64_t> SetAttr::size() const {
    if (valid().contains(FattrFlags::FATTR_SIZE)) {
        return arg.size;
    }
    return std::nullopt;
}

std::optional<TimeOrNow> SetAttr::atime() const {
    if (valid().contains(FattrFlags::FATTR_ATIME)) {
        return fuse_setattr_in_atime_now(arg)
                   ? TimeOrNow::Now
                   : TimeOrNow(TimeOrNow::SpecificTime, system_time_from_time(arg.atime,
                                                                             arg.atimensec));
    }
    return std::nullopt;
}

std::optional<TimeOrNow> SetAttr::mtime() const {
    if (valid().contains(FattrFlags::FATTR_MTIME)) {
        return fuse_setattr_in_mtime_now(arg)
                   ? TimeOrNow::Now
                   : TimeOrNow(TimeOrNow::SpecificTime, system_time_from_time(arg.mtime,
                                                                             arg.mtimensec));
    }
    return std::nullopt;
}

std::optional<std::chrono::system_clock::time_point> SetAttr::ctime() const {
    if (valid().contains(FattrFlags::FATTR_CTIME)) {
        return system_time_from_time(arg.ctime, arg.ctimensec);
    }
    return std::nullopt;
}

std::optional<FileHandle> SetAttr::file_handle() const {
    if (valid().contains(FattrFlags::FATTR_FH)) {
        return FileHandle(arg.fh);
    }
    return std::nullopt;
}

std::optional<std::chrono::system_clock::time_point> SetAttr::crtime() const {
    // fuser: the whole body is #[cfg(target_os = "macos")] and the function's value on other
    // targets is `None`.
    return std::nullopt;
}

std::optional<std::chrono::system_clock::time_point> SetAttr::chgtime() const { return std::nullopt; }

std::optional<std::chrono::system_clock::time_point> SetAttr::bkuptime() const {
    return std::nullopt;
}

std::optional<BsdFileFlags> SetAttr::flags() const { return std::nullopt; }

// fuser: impl Display for SetAttr (ll/request.rs 488-509), byte for byte.
std::string SetAttr::format() const {
    // fuser: `{:?}` of an Option<u32>/Option<u64>: "Some(644)" / "None".
    return "SETATTR mode: " + debug_opt_u32(mode_to_set()) + ", uid: " + debug_opt_u32(uid()) +
           ", gid: " + debug_opt_u32(gid()) + ", size: " + debug_opt_u64(size()) +
           ", atime: " + debug_opt_time_or_now(atime()) +
           ", mtime: " + debug_opt_time_or_now(mtime()) + ", ctime: " + debug_opt_system_time(ctime()) +
           ", file_handle: " + debug_opt_file_handle(file_handle()) +
           ", crtime: " + debug_opt_system_time(crtime()) +
           ", chgtime: " + debug_opt_system_time(chgtime()) +
           ", bkuptime: " + debug_opt_system_time(bkuptime()) +
           ", flags: " + debug_opt_bsd_flags(flags());
}

// ---------------------------------------------------------------------------
// SymLink (ll/request.rs 518-533): accessors are inline in the header (no work of their own).
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// MkNod / MkDir / Unlink / RmDir (ll/request.rs 535-603): accessors inline.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Rename (ll/request.rs 605-626)
// ---------------------------------------------------------------------------

FilenameInDir Rename::src() const {
    return FilenameInDir{.dir = INodeNo(header.nodeid), .name = name_};
}

FilenameInDir Rename::dest() const {
    return FilenameInDir{.dir = INodeNo(arg.newdir), .name = newname_};
}

// ---------------------------------------------------------------------------
// Link (ll/request.rs 628-647)
// ---------------------------------------------------------------------------

FilenameInDir Link::dest() const {
    return FilenameInDir{.dir = INodeNo(header.nodeid), .name = name_};
}

// ---------------------------------------------------------------------------
// Open (ll/request.rs 649-668): accessor inline.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Read (ll/request.rs 670-710)
// ---------------------------------------------------------------------------

std::expected<uint64_t, Errno> Read::offset() const {
    if (auto v = validate_off_t("fuse_read_in.arg.offset", arg.offset); !v) {
        return std::unexpected(v.error());
    }
    return arg.offset;
}

std::optional<LockOwner> Read::lock_owner() const {
    if (read_flags().contains(ReadFlags::FUSE_READ_LOCKOWNER_)) {
        return LockOwner(arg.lock_owner);
    }
    return std::nullopt;
}

ReadFlags Read::read_flags() const { return ReadFlags::from_bits_retain(arg.read_flags); }

// ---------------------------------------------------------------------------
// Write (ll/request.rs 712-759)
// ---------------------------------------------------------------------------

std::expected<uint64_t, Errno> Write::offset() const {
    const uint64_t offset = static_cast<uint64_t>(arg.offset);
    if (auto v = validate_off_t("fuse_write_in.arg.offset", offset); !v) {
        return std::unexpected(v.error());
    }
    return offset;
}

WriteFlags Write::write_flags() const { return WriteFlags::from_bits_retain(arg.write_flags); }

std::optional<LockOwner> Write::lock_owner() const {
    if (write_flags().contains(WriteFlags::FUSE_WRITE_LOCKOWNER)) {
        return LockOwner(arg.lock_owner);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// StatFs (ll/request.rs 761-766): no accessors.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Release (ll/request.rs 768-808)
// ---------------------------------------------------------------------------

ReleaseFlags Release::release_flags() const {
    return ReleaseFlags::from_bits_retain(arg.release_flags);
}

bool Release::flush() const { return release_flags().contains(ReleaseFlags::FUSE_RELEASE_FLUSH_); }

std::optional<LockOwner> Release::lock_owner() const {
    if (release_flags().contains(ReleaseFlags::FUSE_RELEASE_FLOCK_UNLOCK_)) {
        return LockOwner(arg.lock_owner);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// FSync (ll/request.rs 810-827)
// ---------------------------------------------------------------------------

bool FSync::fdatasync() const {
    return FsyncFlags::from_bits_retain(arg.fsync_flags)
        .contains(FsyncFlags::FUSE_FSYNC_FDATASYNC_);
}

// ---------------------------------------------------------------------------
// SetXAttr (ll/request.rs 829-857)
// ---------------------------------------------------------------------------

uint32_t SetXAttr::position() const {
    // fuser: #[cfg(target_os = "macos")] return self.arg.position; otherwise 0.
    return 0;
}

// ---------------------------------------------------------------------------
// GetXAttr (ll/request.rs 863-909)
// ---------------------------------------------------------------------------

// fuser: let s: Result<NonZeroU32, _> = self.arg.size.try_into();
//       match s { Ok(s) => Size(s), Err(_) => GetSize(GetXAttrSize()) }
GetXAttrSizeEnum GetXAttr::size() const {
    if (arg.size != 0) {
        return GetXAttrSizeEnum::Size(arg.size);
    }
    return GetXAttrSizeEnum::GetSize(GetXAttrSize{});
}

// ---------------------------------------------------------------------------
// Access (ll/request.rs 1210-1224)
// ---------------------------------------------------------------------------

AccessFlags Access::mask() const { return AccessFlags::from_bits_retain(arg.mask); }

// ---------------------------------------------------------------------------
// ListXAttr (ll/request.rs 911-927): accessor inline.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// RemoveXAttr (ll/request.rs 929-944): accessor inline.
// ---------------------------------------------------------------------------

} // namespace op

} // namespace ovl::fuse::ll
