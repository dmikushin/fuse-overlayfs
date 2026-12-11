// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: ll/request.rs 941-2336 (fuser 0.17.0) -- the second half of the low-level
// request module:
//   * the operation structs from `Flush` to `CuseInit` (Rust 941-1631), except the
//     accessors op::parse's own dispatch needs, which live here too;
//   * op::parse (Rust 1633-1881), the opcode -> Operation dispatch;
//   * the `Operation` variant and its Display (Rust 1882-2124);
//   * `AnyRequest` with its TryFrom<&[u8]> and Display (Rust 2126-2216).
// The tests are in tests/unit/fuse_ll_request_test.cpp.
//
// The first half (lines 1-940: RequestError, the ids, Lock, FilenameInDir,
// validate_off_t and the operation structs Lookup..RemoveXAttr) is
// request_a.cpp, same header.
//
// Translation rules follow ll/request.hpp's cheatsheet. Two Rust constructs have a
// C++ deviation, each marked at the site:
//   * `assert!` inside op::parse (Write and SetXAttr check that the payload length
//     equals the size the kernel announced) would abort the daemon; this process
//     must never crash (AGENTS.md), so the request is rejected as malformed
//     (op::parse returns std::nullopt = Rust's None / InsufficientData).
//   * `data[40..header.len]` in TryFrom would panic when header.len < 40; the
//     packet is rejected with ShortRead instead.

#include "request.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "argument.hpp"
#include "fuse/ll/reply.hpp" // ll::ResponseData (ll/reply.rs, owner: llreply)
#include "util.hpp"          // ovl::dbg_os: Rust `{:?}` of an OsStr/Path

// rust: `use crate::KernelConfig;` (ll/request.rs 250-278 imports it): lib.rs 210's
// KernelConfig, owned by dispatch (PLAN2 section 4).
#include "fuse/filesystem.hpp"
// fuser: notify.rs 13-14 `PollHandle(pub u64)`, the complete type behind Poll::kernel_handle
// (ll/request.hpp aliases ll::PollHandle to it). Leaf header: owner session (ruling F2).
#include "fuse/poll_handle.hpp"

namespace ovl::fuse::ll {

namespace {

// --- Debug rendering of the types the operation Display prints with `{:?}` ----
//
// Measured with tools/fmt_oracle.rs (rustc, the same format strings and the same
// type declarations as fuser): a Rust tuple newtype's derived Debug prints
// `Name(payload)`, so `{:?}` of a FileHandle is `FileHandle(3)`, not `3`, and
// `{:?}` of an Option<LockOwner> is `Some(LockOwner(3))` / `None`.

std::string dbg_inode_no(const INodeNo &x) { return std::format("INodeNo({})", x.v); }
std::string dbg_file_handle(const FileHandle &x) { return std::format("FileHandle({})", x.v); }
std::string dbg_lock_owner(const LockOwner &x) { return std::format("LockOwner({})", x.v); }
std::string dbg_request_id(const RequestId &x) { return std::format("RequestId({})", x.v); }

std::string dbg_option_lock_owner(const std::optional<LockOwner> &x) {
    return x.has_value() ? std::format("Some({})", dbg_lock_owner(*x)) : std::string("None");
}

// fuser: `{:?}` of `Result<u64, Errno>`: `Ok(5)` / `Err(Errno(22))`.
std::string dbg_offset(const std::expected<std::uint64_t, Errno> &x) {
    return x.has_value() ? std::format("Ok({})", *x)
                         : std::format("Err(Errno({}))", x.error().code());
}

// fuser: `{:?}` of `Result<CopyFileRangeFile, Errno>`; CopyFileRangeFile derives Debug,
// so the Ok arm prints the struct in the derived `Name { field: value }` shape.
std::string dbg_copy_file_range(const std::expected<CopyFileRangeFile, Errno> &x) {
    if (!x.has_value()) {
        return std::format("Err(Errno({}))", x.error().code());
    }
    return std::format(
        "Ok(CopyFileRangeFile {{ inode: INodeNo({}), file_handle: FileHandle({}), offset: {} }})",
        x->inode.v, x->file_handle.v, x->offset);
}

// fuser: `{:?}` of `GetXAttrSizeEnum { GetSize(GetXAttrSize), Size(NonZeroU32) }`.
std::string dbg_getxattr_size(const GetXAttrSizeEnum &x) {
    if (x.kind == GetXAttrSizeEnum::Kind::Size) {
        // fuser: GetXAttrSizeEnum::Size(NonZeroU32) where NonZeroU32 is std's, whose
        // Debug prints the number alone: `Size(4096)` (tools/fmt_ops_oracle.rs).
        return std::format("Size({})", x.v);
    }
    return std::string("GetSize(GetXAttrSize)");
}

// fuser: `{:?}` of `&[fuse_forget_one]`: the derived element Debug in a slice,
// `[fuse_forget_one { nodeid: 1, nlookup: 2 }]`, `[]` when empty.
std::string dbg_forget_one_slice(std::string_view bytes) {
    std::string out = "[";
    const std::size_t count = bytes.size() / sizeof(abi::fuse_forget_one);
    for (std::size_t i = 0; i < count; ++i) {
        // Copied into an aligned local: the packet is 8-byte aligned in practice, but
        // the C++ port must not depend on it (rust reads through zerocopy).
        abi::fuse_forget_one one{};
        std::memcpy(&one, bytes.data() + i * sizeof(one), sizeof(one));
        if (i != 0) {
            out += ", ";
        }
        out +=
            std::format("fuse_forget_one {{ nodeid: {}, nlookup: {} }}", one.nodeid, one.nlookup);
    }
    out += "]";
    return out;
}

// The byte image of one of the kernel structs: every struct of ll/fuse_abi.hpp is
// repr(C) with explicit padding fields, so the object's bytes are the ABI image (Rust:
// zerocopy's IntoBytes, which refuses types that could have padding).  abi's
// fuse_abi.hpp already has `as_bytes(T) -> const uint8_t*`; this is that pointer as a
// byte string.
template <class T> std::string_view struct_bytes(const T &value) {
    static_assert(std::is_trivially_copyable_v<T>);
    return std::string_view(reinterpret_cast<const char *>(&value), sizeof(T));
}

// fuser: format_args!("{:#x}", x) for an integer (LowerHex, alternate form). The three
// helpers below render the `{:#x}` and `{:#05o}` of Operation's Display: std::format
// spells those differently ("0x" is the same, but its octal alternate form is a bare "0"
// prefix), so the Rust text is reproduced here rather than in the format string.
// They are file-local: ll/request.hpp leaves them to request_b.cpp.
std::string format_hex(std::uint64_t x) { return std::format("{:#x}", x); }

// fuser: format_args!("{:#x}", flags): bitflags forwards LowerHex to its bits.
std::string format_flags_hex(std::uint64_t bits) { return std::format("{:#x}", bits); }

// fuser: format!("{:#05o}", mode): "0o" + the octal digits zero-padded to at least
// three, so a total width of at least five. Measured with tools/fmt_oracle.rs:
// 0o644, 0o005 (5), 0o000 (0), 0o100000 (0x8000), 0o37777777777 (0xffffffff).
std::string format_mode5(std::uint32_t mode) {
    std::string digits = std::format("{:o}", mode);
    if (digits.size() < 3) {
        digits.insert(0, 3 - digits.size(), '0');
    }
    return "0o" + digits;
}

// ArgumentIterator (ll/argument.hpp) reads std::span<const uint8_t>; a packet is a byte
// string here, so every construction converts.
std::string_view sv(std::span<const std::uint8_t> bytes) {
    return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

std::span<const std::uint8_t> as_span(std::string_view bytes) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                         bytes.size());
}

} // namespace

// ---------------------------------------------------------------------------
// op, second half: Flush .. CuseInit
// ---------------------------------------------------------------------------

namespace op {

// fuser: fn capabilities(&self) -> InitFlags (ll/request.rs 982-996).
InitFlags Init::capabilities() const {
    InitFlags flags = InitFlags::from_bits_retain(static_cast<uint64_t>(arg.flags));
    if (flags.contains(InitFlags::FUSE_INIT_EXT_)) {
        return InitFlags::from_bits_retain(static_cast<uint64_t>(arg.flags) |
                                           (static_cast<uint64_t>(arg.flags2) << 32));
    }
    return flags;
}

// fuser: fn reply(&self, config: &crate::KernelConfig) -> ResponseData (ll/request.rs 998-1032).
ResponseData Init::reply(const KernelConfig &config) const {
    InitFlags flags = config.requested() | InitFlags::FUSE_INIT_EXT_;
    // use requested features and reported as capable
    flags = flags & capabilities();

    abi::fuse_init_out init{
        .major = abi::FUSE_KERNEL_VERSION,
        .minor = abi::FUSE_KERNEL_MINOR_VERSION,
        .max_readahead = config.max_readahead(),
        .flags = flags.pair().first,
        .max_background = config.max_background(),
        .congestion_threshold = config.congestion_threshold(),
        .max_write = config.max_write(),
        .time_gran = static_cast<uint32_t>(config.time_gran().count()),
        .max_pages = config.max_pages(),
        .unused2 = 0,
        .flags2 = flags.pair().second,
        .max_stack_depth = 0,
        .reserved = {},
    };

    if (flags.contains(InitFlags::FUSE_PASSTHROUGH_)) {
        init.max_stack_depth = config.max_stack_depth();
    }

    std::string_view bytes = struct_bytes(init);
    // fuser: `let init = &init[..FUSE_COMPAT_INIT_OUT_SIZE]` and the 7.22 form when the
    // kernel is older; a shorter reply is what those kernels expect.
    if (arg.minor < 5) {
        bytes = bytes.substr(0, abi::FUSE_COMPAT_INIT_OUT_SIZE);
    } else if (arg.minor < 23) {
        bytes = bytes.substr(0, abi::FUSE_COMPAT_22_INIT_OUT_SIZE);
    }
    // fuser: ResponseData::new_data(init) -- not an error reply.
    return ResponseData::new_data(bytes);
}

// fuser: fn reply_version_only(&self) -> ResponseData (ll/request.rs 1034-1053).
ResponseData Init::reply_version_only() const {
    abi::fuse_init_out init{
        .major = abi::FUSE_KERNEL_VERSION,
        .minor = abi::FUSE_KERNEL_MINOR_VERSION,
        .max_readahead = 0,
        .flags = 0,
        .max_background = 0,
        .congestion_threshold = 0,
        .max_write = 0,
        .time_gran = 0,
        .max_pages = 0,
        .unused2 = 0,
        .flags2 = 0,
        .max_stack_depth = 0,
        .reserved = {},
    };
    return ResponseData::new_data(struct_bytes(init));
}

// fuser: fn flags(&self) -> OpenFlags (ll/request.rs 1095-1099).
OpenFlags OpenDir::flags() const { return OpenFlags(arg.flags); }

// fuser: fn release_flags(&self) -> ReleaseFlags (ll/request.rs 1145-1149).
ReleaseFlags ReleaseDir::release_flags() const {
    return ReleaseFlags::from_bits_retain(arg.release_flags);
}

// fuser: fn flush(&self) -> bool (ll/request.rs 1150-1153).
bool ReleaseDir::flush() const {
    return release_flags().contains(ReleaseFlags::FUSE_RELEASE_FLUSH_);
}

// fuser: fn lock_owner(&self) -> Option<LockOwner> (ll/request.rs 1154-1164).
std::optional<LockOwner> ReleaseDir::lock_owner() const {
    if (release_flags().contains(ReleaseFlags::FUSE_RELEASE_FLOCK_UNLOCK_)) {
        return LockOwner(arg.lock_owner);
    }
    return std::nullopt;
}

// fuser: fn flags(&self) -> OpenFlags (ll/request.rs 1165-1168).
OpenFlags ReleaseDir::flags() const { return OpenFlags(arg.flags); }

// fuser: fn fdatasync(&self) -> bool (ll/request.rs 1201-1206).
bool FSyncDir::fdatasync() const {
    return FsyncFlags::from_bits_retain(arg.fsync_flags)
        .contains(FsyncFlags::FUSE_FSYNC_FDATASYNC_);
}

// fuser: fn mask(&self) -> AccessFlags (ll/request.rs 1320-1324).
AccessFlags Access::mask() const { return AccessFlags::from_bits_retain(arg.mask); }

// fuser: fn in_data(&self) -> &[u8] (ll/request.rs 1399-1401).
std::string_view IoCtl::in_data() const {
    return data_.substr(0, static_cast<size_t>(arg.in_size));
}

// fuser: fn unrestricted(&self) -> bool (ll/request.rs 1402-1405).
bool IoCtl::unrestricted() const { return flags().contains(IoctlFlags::FUSE_IOCTL_UNRESTRICTED_); }

// fuser: fn flags(&self) -> IoctlFlags (ll/request.rs 1410-1413).
IoctlFlags IoCtl::flags() const { return IoctlFlags::from_bits_retain(arg.flags); }

// fuser: fn kernel_handle(&self) -> PollHandle (ll/request.rs 1378-1380).
PollHandle Poll::kernel_handle() const { return PollHandle(arg.kh); }

// fuser: fn events(&self) -> PollEvents (ll/request.rs 1439-1444).
PollEvents Poll::events() const { return PollEvents::from_bits_retain(arg.events); }

// fuser: fn flags(&self) -> PollFlags (ll/request.rs 1446-1449).
PollFlags Poll::flags() const { return PollFlags::from_bits_retain(arg.flags); }

// fuser: fn offset(&self) -> Result<u64, Errno> (ll/request.rs 1487-1492).
std::expected<std::uint64_t, Errno> FAllocate::offset() const {
    std::expected<void, Errno> valid = validate_off_t("fuse_allocate_in.arg.offset", arg.offset);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    return arg.offset;
}

// fuser: fn len(&self) -> Result<u64, Errno> (ll/request.rs 1493-1498).
std::expected<std::uint64_t, Errno> FAllocate::len() const {
    std::expected<void, Errno> valid = validate_off_t("fuse_allocate_in.arg.length", arg.length);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    return arg.length;
}

// fuser: fn from(&self) -> FilenameInDir<'a> (ll/request.rs 1533-1538). The member is
// from_name(): see the declaration.
FilenameInDir Rename2::from_name() const { return FilenameInDir{old_parent, name_}; }

// fuser: fn to(&self) -> FilenameInDir<'a> (ll/request.rs 1539-1544).
FilenameInDir Rename2::to() const { return FilenameInDir{INodeNo(arg.newdir), newname_}; }

// fuser: fn flags(&self) -> crate::RenameFlags (ll/request.rs 1545-1553).
RenameFlags Rename2::flags() const { return RenameFlags::from_bits_retain(arg.flags); }

// fuser: fn src(&self) -> Result<CopyFileRangeFile, Errno> (ll/request.rs 1611-1621).
std::expected<CopyFileRangeFile, Errno> CopyFileRange::src() const {
    const uint64_t offset = static_cast<uint64_t>(arg.off_in);
    std::expected<void, Errno> valid = validate_off_t("fuse_copy_file_range_in.arg.off_in", offset);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    return CopyFileRangeFile{INodeNo(header.nodeid), FileHandle(arg.fh_in), offset};
}

// fuser: fn dest(&self) -> Result<CopyFileRangeFile, Errno> (ll/request.rs 1622-1632).
std::expected<CopyFileRangeFile, Errno> CopyFileRange::dest() const {
    const uint64_t offset = static_cast<uint64_t>(arg.off_out);
    std::expected<void, Errno> valid =
        validate_off_t("fuse_copy_file_range_in.arg.off_out", offset);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    return CopyFileRangeFile{INodeNo(arg.nodeid_out), FileHandle(arg.fh_out), offset};
}

// fuser: fn flags(&self) -> CopyFileRangeFlags (ll/request.rs 1634-1637).
CopyFileRangeFlags CopyFileRange::flags() const {
    return CopyFileRangeFlags::from_bits_retain(arg.flags);
}

// ---------------------------------------------------------------------------
// op::parse (ll/request.rs 1633-1881)
// ---------------------------------------------------------------------------

namespace {

// fuser: the `Operation::X(x)` arm of parse's `match`, i.e. constructing one variant.
// A helper only because C++ needs the payload type spelled twice.
template <class T> Operation make_operation(T &&value) {
    return Operation{OperationPayload{std::in_place_type<std::decay_t<T>>, std::forward<T>(value)}};
}

} // namespace

// fuser: fn parse<'a>(header, opcode, data) -> Option<Operation<'a>> (ll/request.rs 1634-1876).
// std::nullopt is Rust's None: some fetch ran out of bytes.
std::optional<Operation> parse(const abi::fuse_in_header &header, abi::FuseOpcode opcode,
                               std::string_view data) {
    ArgumentIterator iter(as_span(data));
    switch (opcode) {
    case abi::FuseOpcode::FUSE_LOOKUP: {
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(Lookup{*name});
    }
    case abi::FuseOpcode::FUSE_FORGET: {
        // rust keeps `header` here too (dead field); the port does not store it, and the
        // reference is unused (see the declaration).
        const abi::fuse_forget_in *arg = iter.fetch<abi::fuse_forget_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Forget{*arg});
    }
    case abi::FuseOpcode::FUSE_GETATTR: {
        const abi::fuse_getattr_in *arg = iter.fetch<abi::fuse_getattr_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(GetAttr{*arg});
    }
    case abi::FuseOpcode::FUSE_SETATTR: {
        const abi::fuse_setattr_in *arg = iter.fetch<abi::fuse_setattr_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(SetAttr{*arg});
    }
    case abi::FuseOpcode::FUSE_READLINK:
        return make_operation(ReadLink{});
    case abi::FuseOpcode::FUSE_SYMLINK: {
        std::optional<std::string_view> link_name = iter.fetch_str();
        if (!link_name) {
            return std::nullopt;
        }
        std::optional<std::string_view> target = iter.fetch_str();
        if (!target) {
            return std::nullopt;
        }
        return make_operation(SymLink{*target, *link_name});
    }
    case abi::FuseOpcode::FUSE_MKNOD: {
        const abi::fuse_mknod_in *arg = iter.fetch<abi::fuse_mknod_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(MkNod{*arg, *name});
    }
    case abi::FuseOpcode::FUSE_MKDIR: {
        const abi::fuse_mkdir_in *arg = iter.fetch<abi::fuse_mkdir_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(MkDir{*arg, *name});
    }
    case abi::FuseOpcode::FUSE_UNLINK: {
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(Unlink{*name});
    }
    case abi::FuseOpcode::FUSE_RMDIR: {
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(RmDir{*name});
    }
    case abi::FuseOpcode::FUSE_RENAME: {
        const abi::fuse_rename_in *arg = iter.fetch<abi::fuse_rename_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        std::optional<std::string_view> newname = iter.fetch_str();
        if (!newname) {
            return std::nullopt;
        }
        return make_operation(Rename{header, *arg, *name, *newname});
    }
    case abi::FuseOpcode::FUSE_LINK: {
        const abi::fuse_link_in *arg = iter.fetch<abi::fuse_link_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(Link{header, *arg, *name});
    }
    case abi::FuseOpcode::FUSE_OPEN: {
        const abi::fuse_open_in *arg = iter.fetch<abi::fuse_open_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Open{*arg});
    }
    case abi::FuseOpcode::FUSE_READ: {
        const abi::fuse_read_in *arg = iter.fetch<abi::fuse_read_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Read{*arg});
    }
    case abi::FuseOpcode::FUSE_WRITE: {
        const abi::fuse_write_in *arg = iter.fetch<abi::fuse_write_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::string_view payload = sv(iter.fetch_all());
        // fuser: assert!(out.data().len() == out.arg.size as usize). C++ deviation: the
        // process must never abort (AGENTS.md), so a packet whose payload length does not
        // match the announced size is rejected as malformed instead.
        if (payload.size() != static_cast<size_t>(arg->size)) {
            return std::nullopt;
        }
        return make_operation(Write{*arg, payload});
    }
    case abi::FuseOpcode::FUSE_STATFS:
        return make_operation(StatFs{});
    case abi::FuseOpcode::FUSE_RELEASE: {
        const abi::fuse_release_in *arg = iter.fetch<abi::fuse_release_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Release{*arg});
    }
    case abi::FuseOpcode::FUSE_FSYNC: {
        const abi::fuse_fsync_in *arg = iter.fetch<abi::fuse_fsync_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(FSync{*arg});
    }
    case abi::FuseOpcode::FUSE_SETXATTR: {
        const abi::fuse_setxattr_in *arg = iter.fetch<abi::fuse_setxattr_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        std::string_view value = sv(iter.fetch_all());
        // fuser: assert!(out.value.len() == out.arg.size as usize). C++ deviation: reject
        // instead of aborting, as for Write above.
        if (value.size() != static_cast<size_t>(arg->size)) {
            return std::nullopt;
        }
        return make_operation(SetXAttr{*arg, *name, value});
    }
    case abi::FuseOpcode::FUSE_GETXATTR: {
        const abi::fuse_getxattr_in *arg = iter.fetch<abi::fuse_getxattr_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(GetXAttr{*arg, *name});
    }
    case abi::FuseOpcode::FUSE_LISTXATTR: {
        const abi::fuse_getxattr_in *arg = iter.fetch<abi::fuse_getxattr_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(ListXAttr{*arg});
    }
    case abi::FuseOpcode::FUSE_REMOVEXATTR: {
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(RemoveXAttr{*name});
    }
    case abi::FuseOpcode::FUSE_FLUSH: {
        const abi::fuse_flush_in *arg = iter.fetch<abi::fuse_flush_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Flush{*arg});
    }
    case abi::FuseOpcode::FUSE_INIT: {
        // fuse_init_in may be truncated in an old version of kernel
        // or on macOS, or on FreeBSD.
        // So we copy as much as available, and zerofill the rest.
        abi::fuse_init_in arg{};
        std::string_view init_data = sv(iter.fetch_all());
        // The oldest version of FUSE we support has four fields.
        if (init_data.size() < offsetof(abi::fuse_init_in, flags2)) {
            return std::nullopt;
        }
        const size_t prefix = std::min(init_data.size(), sizeof(arg));
        std::memcpy(&arg, init_data.data(), prefix);
        return make_operation(Init{header, arg});
    }
    case abi::FuseOpcode::FUSE_OPENDIR: {
        const abi::fuse_open_in *arg = iter.fetch<abi::fuse_open_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(OpenDir{*arg});
    }
    case abi::FuseOpcode::FUSE_READDIR: {
        const abi::fuse_read_in *arg = iter.fetch<abi::fuse_read_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(ReadDir{*arg});
    }
    case abi::FuseOpcode::FUSE_RELEASEDIR: {
        const abi::fuse_release_in *arg = iter.fetch<abi::fuse_release_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(ReleaseDir{*arg});
    }
    case abi::FuseOpcode::FUSE_FSYNCDIR: {
        const abi::fuse_fsync_in *arg = iter.fetch<abi::fuse_fsync_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(FSyncDir{*arg});
    }
    case abi::FuseOpcode::FUSE_GETLK: {
        const abi::fuse_lk_in *arg = iter.fetch<abi::fuse_lk_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(GetLk{*arg});
    }
    case abi::FuseOpcode::FUSE_SETLK: {
        const abi::fuse_lk_in *arg = iter.fetch<abi::fuse_lk_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        SetLk out{*arg};
        out.wait = false;
        return make_operation(out);
    }
    case abi::FuseOpcode::FUSE_SETLKW: {
        const abi::fuse_lk_in *arg = iter.fetch<abi::fuse_lk_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        SetLk out{*arg};
        out.wait = true;
        return make_operation(out);
    }
    case abi::FuseOpcode::FUSE_ACCESS: {
        const abi::fuse_access_in *arg = iter.fetch<abi::fuse_access_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Access{*arg});
    }
    case abi::FuseOpcode::FUSE_CREATE: {
        const abi::fuse_create_in *arg = iter.fetch<abi::fuse_create_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        return make_operation(Create{*arg, *name});
    }
    case abi::FuseOpcode::FUSE_INTERRUPT: {
        const abi::fuse_interrupt_in *arg = iter.fetch<abi::fuse_interrupt_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Interrupt{*arg});
    }
    case abi::FuseOpcode::FUSE_BMAP: {
        const abi::fuse_bmap_in *arg = iter.fetch<abi::fuse_bmap_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(BMap{*arg});
    }
    case abi::FuseOpcode::FUSE_DESTROY:
        return make_operation(Destroy{});
    case abi::FuseOpcode::FUSE_IOCTL: {
        const abi::fuse_ioctl_in *arg = iter.fetch<abi::fuse_ioctl_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(IoCtl{*arg, sv(iter.fetch_all())});
    }
    case abi::FuseOpcode::FUSE_POLL: {
        const abi::fuse_poll_in *arg = iter.fetch<abi::fuse_poll_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Poll{*arg});
    }
    case abi::FuseOpcode::FUSE_NOTIFY_REPLY:
        return make_operation(NotifyReply{sv(iter.fetch_all())});
    case abi::FuseOpcode::FUSE_BATCH_FORGET: {
        const abi::fuse_batch_forget_in *arg = iter.fetch<abi::fuse_batch_forget_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::span<const abi::fuse_forget_one>> nodes =
            iter.fetch_slice<abi::fuse_forget_one>(static_cast<size_t>(arg->count));
        if (!nodes) {
            return std::nullopt;
        }
        // The variant holds the raw bytes of the array (ll/request.hpp's BatchForget).
        std::string_view bytes(reinterpret_cast<const char *>(nodes->data()), nodes->size_bytes());
        return make_operation(BatchForget{*arg, bytes});
    }
    case abi::FuseOpcode::FUSE_FALLOCATE: {
        const abi::fuse_fallocate_in *arg = iter.fetch<abi::fuse_fallocate_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(FAllocate{*arg});
    }
    case abi::FuseOpcode::FUSE_READDIRPLUS: {
        const abi::fuse_read_in *arg = iter.fetch<abi::fuse_read_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(ReadDirPlus{*arg});
    }
    case abi::FuseOpcode::FUSE_RENAME2: {
        const abi::fuse_rename2_in *arg = iter.fetch<abi::fuse_rename2_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        std::optional<std::string_view> name = iter.fetch_str();
        if (!name) {
            return std::nullopt;
        }
        std::optional<std::string_view> newname = iter.fetch_str();
        if (!newname) {
            return std::nullopt;
        }
        return make_operation(Rename2{*arg, *name, *newname, INodeNo(header.nodeid)});
    }
    case abi::FuseOpcode::FUSE_LSEEK: {
        const abi::fuse_lseek_in *arg = iter.fetch<abi::fuse_lseek_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(Lseek{*arg});
    }
    case abi::FuseOpcode::FUSE_COPY_FILE_RANGE: {
        const abi::fuse_copy_file_range_in *arg = iter.fetch<abi::fuse_copy_file_range_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(CopyFileRange{header, *arg});
    }
    case abi::FuseOpcode::CUSE_INIT: {
        const abi::fuse_init_in *arg = iter.fetch<abi::fuse_init_in>();
        if (arg == nullptr) {
            return std::nullopt;
        }
        return make_operation(CuseInit{*arg});
    }
    }
    // Not reached: every enumerator of abi::FuseOpcode has an arm (a warning would show
    // otherwise), and op::parse is only called with a value produced by abi::try_from.
    return std::nullopt;
}

} // namespace op

// ---------------------------------------------------------------------------
// Operation (ll/request.rs 1879-2124)
// ---------------------------------------------------------------------------

// fuser: impl Display for Operation (ll/request.rs 1941-2124), one arm per variant in
// the Rust order, byte for byte. `{:#x}` and `{:#05o}` are pre-rendered with the
// helpers below because std::format spells them differently ("0" and "0" prefixes).
std::string Operation::format() const {
    if (const auto *x = std::get_if<Lookup>(&payload)) {
        return std::format("LOOKUP name {}", ovl::dbg_os(x->name()));
    }
    if (const auto *x = std::get_if<Forget>(&payload)) {
        return std::format("FORGET nlookup {}", x->nlookup());
    }
    if (std::holds_alternative<GetAttr>(payload)) {
        return std::string("GETATTR");
    }
    if (const auto *x = std::get_if<SetAttr>(&payload)) {
        return x->format();
    }
    if (std::holds_alternative<ReadLink>(payload)) {
        return std::string("READLINK");
    }
    if (const auto *x = std::get_if<SymLink>(&payload)) {
        return std::format("SYMLINK target {}, link_name {}", ovl::dbg_os(x->target()),
                           ovl::dbg_os(x->link_name()));
    }
    if (const auto *x = std::get_if<MkNod>(&payload)) {
        return std::format("MKNOD name {}, mode {}, rdev {}", ovl::dbg_os(x->name()),
                           format_mode5(x->mode()), x->rdev());
    }
    if (const auto *x = std::get_if<MkDir>(&payload)) {
        return std::format("MKDIR name {}, mode {}", ovl::dbg_os(x->name()),
                           format_mode5(x->mode()));
    }
    if (const auto *x = std::get_if<Unlink>(&payload)) {
        return std::format("UNLINK name {}", ovl::dbg_os(x->name()));
    }
    if (const auto *x = std::get_if<RmDir>(&payload)) {
        // fuser prints the field directly (`x.name`), which is the same view.
        return std::format("RMDIR name {}", ovl::dbg_os(x->name_));
    }
    if (const auto *x = std::get_if<Rename>(&payload)) {
        return std::format("RENAME src {}, dest {}", format_debug(x->src()),
                           format_debug(x->dest()));
    }
    if (const auto *x = std::get_if<Link>(&payload)) {
        return std::format("LINK ino {}, dest {}", dbg_inode_no(x->inode_no()),
                           format_debug(x->dest()));
    }
    if (const auto *x = std::get_if<Open>(&payload)) {
        return std::format("OPEN flags {}",
                           format_hex(static_cast<uint32_t>(static_cast<int32_t>(x->flags()))));
    }
    if (const auto *x = std::get_if<Read>(&payload)) {
        return std::format("READ fh {}, offset {}, size {}", dbg_file_handle(x->file_handle()),
                           dbg_offset(x->offset()), x->size());
    }
    if (const auto *x = std::get_if<Write>(&payload)) {
        return std::format("WRITE fh {}, offset {}, size {}, write flags {}",
                           dbg_file_handle(x->file_handle()), dbg_offset(x->offset()),
                           x->data().size(), format_flags_hex(x->write_flags().bits()));
    }
    if (std::holds_alternative<StatFs>(payload)) {
        return std::string("STATFS");
    }
    if (const auto *x = std::get_if<Release>(&payload)) {
        return std::format("RELEASE fh {}, flags {}, flush {}, lock owner {}",
                           dbg_file_handle(x->file_handle()),
                           format_hex(static_cast<uint32_t>(static_cast<int32_t>(x->flags()))),
                           x->flush(), dbg_option_lock_owner(x->lock_owner()));
    }
    if (const auto *x = std::get_if<FSync>(&payload)) {
        return std::format("FSYNC fh {}, fsync fdatasync {}", dbg_file_handle(x->file_handle()),
                           x->fdatasync());
    }
    if (const auto *x = std::get_if<SetXAttr>(&payload)) {
        return std::format("SETXATTR name {}, size {}, flags {}", ovl::dbg_os(x->name()),
                           x->value().size(), format_hex(static_cast<uint32_t>(x->flags())));
    }
    if (const auto *x = std::get_if<GetXAttr>(&payload)) {
        return std::format("GETXATTR name {}, size {}", ovl::dbg_os(x->name()),
                           dbg_getxattr_size(x->size()));
    }
    if (const auto *x = std::get_if<ListXAttr>(&payload)) {
        return std::format("LISTXATTR size {}", x->size());
    }
    if (const auto *x = std::get_if<RemoveXAttr>(&payload)) {
        return std::format("REMOVEXATTR name {}", ovl::dbg_os(x->name()));
    }
    if (const auto *x = std::get_if<Flush>(&payload)) {
        return std::format("FLUSH fh {}, lock owner {}", dbg_file_handle(x->file_handle()),
                           dbg_lock_owner(x->lock_owner()));
    }
    if (const auto *x = std::get_if<Init>(&payload)) {
        return std::format("INIT kernel ABI {}, capabilities {}, max readahead {}",
                           x->version().format(), format_flags_hex(x->capabilities().bits()),
                           x->max_readahead());
    }
    if (const auto *x = std::get_if<OpenDir>(&payload)) {
        return std::format("OPENDIR flags {}",
                           format_hex(static_cast<uint32_t>(static_cast<int32_t>(x->flags()))));
    }
    if (const auto *x = std::get_if<ReadDir>(&payload)) {
        return std::format("READDIR fh {}, offset {}, size {}", dbg_file_handle(x->file_handle()),
                           x->offset(), x->size());
    }
    if (const auto *x = std::get_if<ReleaseDir>(&payload)) {
        return std::format("RELEASEDIR fh {}, flags {}, flush {}, lock owner {}",
                           dbg_file_handle(x->file_handle()),
                           format_hex(static_cast<uint32_t>(static_cast<int32_t>(x->flags()))),
                           x->flush(), dbg_option_lock_owner(x->lock_owner()));
    }
    if (const auto *x = std::get_if<FSyncDir>(&payload)) {
        return std::format("FSYNCDIR fh {}, fsync fdatasync: {}", dbg_file_handle(x->file_handle()),
                           x->fdatasync());
    }
    if (const auto *x = std::get_if<GetLk>(&payload)) {
        return std::format("GETLK fh {}, lock owner {}", dbg_file_handle(x->file_handle()),
                           dbg_lock_owner(x->lock_owner()));
    }
    if (const auto *x = std::get_if<SetLk>(&payload)) {
        return std::format("{} fh {}, lock owner {}", x->sleep() ? "SETLKW" : "SETLK",
                           dbg_file_handle(x->file_handle()), dbg_lock_owner(x->lock_owner()));
    }
    if (const auto *x = std::get_if<Access>(&payload)) {
        return std::format("ACCESS mask {}", format_mode5(static_cast<uint32_t>(
                                                 static_cast<int32_t>(x->mask().bits()))));
    }
    if (const auto *x = std::get_if<Create>(&payload)) {
        return std::format("CREATE name {}, mode {}, flags {}", ovl::dbg_os(x->name()),
                           format_mode5(x->mode()), format_hex(static_cast<uint32_t>(x->flags())));
    }
    if (const auto *x = std::get_if<Interrupt>(&payload)) {
        return std::format("INTERRUPT unique {}", dbg_request_id(x->unique()));
    }
    if (const auto *x = std::get_if<BMap>(&payload)) {
        return std::format("BMAP blocksize {}, ids {}", x->block_size(), x->block());
    }
    if (std::holds_alternative<Destroy>(payload)) {
        return std::string("DESTROY");
    }
    if (const auto *x = std::get_if<IoCtl>(&payload)) {
        return std::format("IOCTL fh {}, cmd {}, data size {}, flags {}",
                           dbg_file_handle(x->file_handle()), x->command(), x->in_data().size(),
                           format_flags_hex(x->flags().bits()));
    }
    if (const auto *x = std::get_if<Poll>(&payload)) {
        return std::format("POLL fh {}", dbg_file_handle(x->file_handle()));
    }
    if (std::holds_alternative<NotifyReply>(payload)) {
        return std::string("NOTIFYREPLY");
    }
    if (const auto *x = std::get_if<BatchForget>(&payload)) {
        return std::format("BATCHFORGET nodes {}", dbg_forget_one_slice(x->nodes()));
    }
    if (std::holds_alternative<FAllocate>(payload)) {
        return std::string("FALLOCATE");
    }
    if (const auto *x = std::get_if<ReadDirPlus>(&payload)) {
        return std::format("READDIRPLUS fh {}, offset {}, size {}",
                           dbg_file_handle(x->file_handle()), x->offset(), x->size());
    }
    if (const auto *x = std::get_if<Rename2>(&payload)) {
        return std::format("RENAME2 from {}, to {}", format_debug(x->from_name()),
                           format_debug(x->to()));
    }
    if (const auto *x = std::get_if<Lseek>(&payload)) {
        return std::format("LSEEK fh {}, offset {}, whence {}", dbg_file_handle(x->file_handle()),
                           x->offset(), x->whence());
    }
    if (const auto *x = std::get_if<CopyFileRange>(&payload)) {
        return std::format("COPY_FILE_RANGE src {}, dest {}, len {}", dbg_copy_file_range(x->src()),
                           dbg_copy_file_range(x->dest()), x->len());
    }
    if (std::holds_alternative<CuseInit>(payload)) {
        return std::string("CUSE_INIT");
    }
    // std::monostate: never held (ll/request.hpp), and Rust's match is exhaustive.
    return {};
}

std::ostream &operator<<(std::ostream &os, const Operation &op) { return os << op.format(); }

// ---------------------------------------------------------------------------
// AnyRequest (ll/request.rs 2126-2216)
// ---------------------------------------------------------------------------

// fuser: fn operation(&self) -> Result<Operation<'a>, RequestError> (ll/request.rs 2163-2171).
std::expected<Operation, RequestError> AnyRequest::operation() const {
    // Parse/check opcode
    std::optional<abi::FuseOpcode> opcode = abi::try_from(header->opcode);
    if (!opcode.has_value()) {
        return std::unexpected(RequestError::UnknownOperation(header->opcode));
    }
    // Parse/check operation arguments
    std::optional<Operation> op = op::parse(*header, *opcode, data_);
    if (!op.has_value()) {
        return std::unexpected(RequestError::InsufficientData());
    }
    return std::move(*op);
}

// fuser: impl<'a> TryFrom<&'a [u8]> for AnyRequest<'a> (ll/request.rs 2195-2216), with the
// error kept, which is what session.rs logs (fuser session.rs 350-356).
std::expected<AnyRequest, RequestError> any_request_from(std::string_view data) {
    // Parse a raw packet as sent by the kernel driver into typed data. Every request always
    // begins with a `fuse_in_header` struct followed by arguments depending on the opcode.
    const size_t data_len = data.size();
    ArgumentIterator arg_iter(as_span(data));
    // Parse header
    const abi::fuse_in_header *header = arg_iter.fetch<abi::fuse_in_header>();
    if (header == nullptr) {
        return std::unexpected(RequestError::ShortReadHeader(arg_iter.len()));
    }
    // Check data size
    if (data_len < static_cast<size_t>(header->len)) {
        return std::unexpected(RequestError::ShortRead(data_len, static_cast<size_t>(header->len)));
    }
    // C++ deviation: rust slices `data[40..header.len]`, which panics when the announced
    // length is shorter than the header it was parsed from. Reject instead of aborting.
    if (static_cast<size_t>(header->len) < sizeof(abi::fuse_in_header)) {
        return std::unexpected(RequestError::ShortRead(data_len, static_cast<size_t>(header->len)));
    }
    return AnyRequest{header,
                      data.substr(sizeof(abi::fuse_in_header),
                                  static_cast<size_t>(header->len) - sizeof(abi::fuse_in_header))};
}

// fuser: AnyRequest::try_from (ll/request.rs 2195-2216) as declared: std::nullopt stands for
// Err, and any_request_from carries the error itself.
std::optional<AnyRequest> AnyRequest::from_bytes(std::string_view data) {
    std::expected<AnyRequest, RequestError> parsed = any_request_from(data);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return std::move(*parsed);
}

// fuser: impl fmt::Display for AnyRequest (ll/request.rs 2177-2193).
std::string format(const AnyRequest &req) {
    std::expected<Operation, RequestError> op = req.operation();
    if (op.has_value()) {
        return std::format("FUSE({:3}) ino {:#018x} {}", req.header->unique, req.header->nodeid,
                           op->format());
    }
    return std::format("FUSE({:3}) ino {:#018x}", req.header->unique, req.header->nodeid);
}

std::ostream &operator<<(std::ostream &os, const AnyRequest &req) { return os << format(req); }

// ---------------------------------------------------------------------------
// Formatting helpers (the Rust formatting this file reproduces)
// ---------------------------------------------------------------------------

// fuser: format_args!("{:#x}", x) for an integer (LowerHex, alternate form).
std::string format_hex(uint64_t x) { return std::format("{:#x}", x); }

// fuser: format_args!("{:#x}", flags): bitflags forwards LowerHex to its bits.
std::string format_flags_hex(uint64_t bits) { return std::format("{:#x}", bits); }

// fuser: format_args!("{:#05o}", mode): "0o" + the octal digits zero-padded to at least
// three, so a total width of at least five. Measured: 0o644, 0o005 (5), 0o000 (0),
// 0o37777777777 (0xffffffff).
std::string format_mode5(uint32_t mode) {
    std::string digits = std::format("{:o}", mode);
    if (digits.size() < 3) {
        digits.insert(0, 3 - digits.size(), '0');
    }
    return "0o" + digits;
}

} // namespace ovl::fuse::ll
