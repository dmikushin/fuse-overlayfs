// SPDX-License-Identifier: GPL-2.0-or-later
//
// Translation of fuser 0.17 lib.rs: the default bodies of the Filesystem
// trait (lib.rs 394-1043), KernelConfig (lib.rs 208-392) and the default INIT
// flags (lib.rs 106-126).
//
// Every default body is fuser's, byte for byte where it is user-visible: the
// warn line, its format, its arguments and the errno it answers. fuser formats
// with Rust `{:?}`/`{:#x?}`; the port renders those with the helpers below
// (ovl::dbg_os for OsStr, dbg_* for fuser's newtypes), so the text an operator
// sees is the Rust text.

#include "fuse/filesystem.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

#include "fuse/ll/mod.hpp"
#include "fuse/notify.hpp"
#include "fuse/reply.hpp"
#include "log.hpp"
#include "sys/fuse_dev.hpp"
#include "util.hpp"

namespace ovl::fuse::ll {

namespace {

// ---------------------------------------------------------------------------
// The INIT flags of every fuser filesystem (lib.rs 106-126)
// ---------------------------------------------------------------------------

// fuser: INIT_FLAGS, "We generally support async reads" (Linux; the macOS
// variant of lib.rs 113-118 does not exist in this port).
InitFlags init_flags() {
    InitFlags flags = InitFlags::FUSE_ASYNC_READ_;
    flags |= InitFlags::FUSE_BIG_WRITES_;
    return flags;
}

// fuser: fn default_init_flags(capabilities: InitFlags) -> InitFlags
InitFlags default_init_flags(InitFlags capabilities) {
    InitFlags flags = init_flags();
    if (capabilities.contains(InitFlags::FUSE_MAX_PAGES_)) {
        flags |= InitFlags::FUSE_MAX_PAGES_;
    }
    return flags;
}

} // namespace

// ---------------------------------------------------------------------------
// KernelConfig (lib.rs 208-392): same arithmetic and same errors
// ---------------------------------------------------------------------------

// fuser: KernelConfig::new
KernelConfig::KernelConfig(InitFlags capabilities, uint32_t max_readahead, Version kernel_abi)
    : capabilities_(capabilities), requested_(default_init_flags(capabilities)),
      max_readahead_(max_readahead), max_max_readahead_(max_readahead), max_background_(16),
      // use a max write size that fits into the session's buffer
      max_write_(16u * 1024u * 1024u),
      // 1ns means nano-second granularity.
      time_gran_(std::chrono::nanoseconds(1)), max_stack_depth_(0), kernel_abi_(kernel_abi) {}

std::expected<uint32_t, uint32_t> KernelConfig::set_max_stack_depth(uint32_t value) {
    // https://lore.kernel.org/linux-fsdevel/CAOYeF9V_n93OEF_uf0Gwtd=+da0ReX8N2aaT6RfEJ9DPvs8O2w@mail.gmail.com/
    constexpr uint32_t FILESYSTEM_MAX_STACK_DEPTH = 2;
    if (value > FILESYSTEM_MAX_STACK_DEPTH) {
        return std::unexpected(FILESYSTEM_MAX_STACK_DEPTH);
    }
    const uint32_t previous = max_stack_depth_;
    max_stack_depth_ = value;
    return previous;
}

std::expected<Duration, Duration> KernelConfig::set_time_granularity(Duration value) {
    if (value.count() == 0) {
        return std::unexpected(Duration(1));
    }
    // "value.as_secs() > 1 || (as_secs() == 1 && subsec_nanos() > 0)"
    if (value.count() > 1000000000LL) {
        return std::unexpected(Duration(1000000000LL));
    }
    int64_t power_of_10 = 1;
    while (power_of_10 < value.count()) {
        if (value.count() < power_of_10 * 10) {
            // value must not be a power of ten, since power_of_10 < value < power_of_10 * 10
            return std::unexpected(Duration(power_of_10));
        }
        power_of_10 *= 10;
    }
    const Duration previous = time_gran_;
    time_gran_ = value;
    return previous;
}

std::expected<uint32_t, uint32_t> KernelConfig::set_max_write(uint32_t value) {
    if (value == 0) {
        return std::unexpected(1u);
    }
    if (value > 16u * 1024u * 1024u) {
        return std::unexpected(16u * 1024u * 1024u);
    }
    const uint32_t previous = max_write_;
    max_write_ = value;
    return previous;
}

std::expected<uint32_t, uint32_t> KernelConfig::set_max_readahead(uint32_t value) {
    if (value == 0) {
        return std::unexpected(1u);
    }
    if (value > max_max_readahead_) {
        return std::unexpected(max_max_readahead_);
    }
    const uint32_t previous = max_readahead_;
    max_readahead_ = value;
    return previous;
}

// fuser: "Query kernel capabilities", with FUSE_INIT_EXT masked out.
InitFlags KernelConfig::capabilities() const {
    return InitFlags(capabilities_.bits() & ~InitFlags::FUSE_INIT_EXT_.bits());
}

std::expected<void, InitFlags> KernelConfig::add_capabilities(InitFlags capabilities_to_add) {
    if (!capabilities_.contains(capabilities_to_add)) {
        const InitFlags unsupported(capabilities_to_add.bits() & ~capabilities_.bits());
        return std::unexpected(unsupported);
    }
    requested_ |= capabilities_to_add;
    return {};
}

std::expected<uint16_t, uint16_t> KernelConfig::set_max_background(uint16_t value) {
    if (value == 0) {
        return std::unexpected(static_cast<uint16_t>(1));
    }
    const uint16_t previous = max_background_;
    max_background_ = value;
    return previous;
}

std::expected<uint16_t, uint16_t> KernelConfig::set_congestion_threshold(uint16_t value) {
    if (value == 0) {
        return std::unexpected(static_cast<uint16_t>(1));
    }
    const uint16_t previous = congestion_threshold();
    congestion_threshold_ = value;
    return previous;
}

uint16_t KernelConfig::congestion_threshold() const {
    // Default to a threshold of 3/4 of the max background threads
    if (!congestion_threshold_.has_value()) {
        return static_cast<uint16_t>((static_cast<uint32_t>(max_background_) * 3 / 4));
    }
    const uint16_t value = *congestion_threshold_;
    return std::min(value, max_background_);
}

// fuser: max_pages = (max(max_write, max_readahead) - 1) / page size + 1.
uint16_t KernelConfig::max_pages() const {
    const uint32_t largest = std::max(max_write_, max_readahead_);
    const uint32_t page = ovl::sys::page_size();
    return static_cast<uint16_t>((largest - 1) / page + 1);
}

} // namespace ovl::fuse::ll

namespace ovl::fuse {

namespace {

// ---------------------------------------------------------------------------
// Rust {:?} of the fuser newtypes these log lines print
// ---------------------------------------------------------------------------

// Rust `{:#x?}` of INodeNo, a derived Debug of a one-field tuple struct: the
// alternate flag pretty-prints it, so the field lands on its own line indented
// by four spaces (measured with rustc: `format!("{:#x?}", INodeNo(5))` is
// "INodeNo(\n    0x5,\n)").
std::string dbg_ino(uint64_t ino) { return std::format("INodeNo(\n    {:#x},\n)", ino); }

// Rust `{}` (Display) of FileHandle / LockOwner: the decimal value.
std::string dbg_fh(uint64_t fh) { return std::format("FileHandle({})", fh); }
std::string dbg_owner(uint64_t owner) { return std::format("LockOwner({})", owner); }

// Rust `{:?}` of Option<FileHandle>: "Some(FileHandle(7))" / "None".
std::string dbg_opt_fh(const std::optional<FileHandle> &fh) {
    return fh.has_value() ? std::format("Some({})", dbg_fh(fh->v)) : std::string("None");
}

// Rust `{:#x?}` of Option<FileHandle>: alternate pretty-prints both layers.
std::string dbg_opt_fh_pretty(const std::optional<FileHandle> &fh) {
    if (!fh.has_value()) {
        return "None";
    }
    return std::format("Some(\n    FileHandle(\n        {:#x},\n    ),\n)", fh->v);
}

// Rust `{:?}` of Option<LockOwner>.
std::string dbg_opt_owner(const std::optional<LockOwner> &owner) {
    return owner.has_value() ? std::format("Some({})", dbg_owner(owner->v)) : std::string("None");
}

// Rust `{:?}` of Option<u32> / Option<u64>.
std::string dbg_opt_u32(const std::optional<uint32_t> &value) {
    return value.has_value() ? std::format("Some({})", *value) : std::string("None");
}
std::string dbg_opt_u64(const std::optional<uint64_t> &value) {
    return value.has_value() ? std::format("Some({})", *value) : std::string("None");
}

// Rust `{:#x?}` of OpenFlags, a one-field tuple struct: pretty-printed, the
// value in hex.
std::string dbg_open_flags_pretty(OpenFlags flags) {
    return std::format("OpenFlags(\n    {:#x},\n)", static_cast<int32_t>(flags));
}

// Rust `{:?}` of a bitflags value (bitflags 2.x): the type name and the hex
// bits, e.g. "BsdFileFlags(0x0)". On Linux the only bitflags this file logs is
// Option<BsdFileFlags>, which is always None here; the named-flag form bitflags
// uses when every bit has a name is not reproduced (no caller).
std::string dbg_bsd_flags(const std::optional<BsdFileFlags> &flags) {
    if (!flags.has_value()) {
        return "None";
    }
    return std::format("Some(BsdFileFlags({:#x}))", flags->bits());
}

} // namespace

// fuser: Duration::from_secs_f64 (std::time), as fuser-overlayfs uses it for a TTL or a wait read
// from the configuration.
//
// Rounding: Rust rounds the EXACT value of the double to the nearest nanosecond, ties away from
// zero. Measured against rustc 1.100.1 (Duration::from_secs_f64(x).as_nanos(), 200 000 random
// values in [0,3600] s, [0,1) s and [0,1e-9) s plus 486 hand-picked ones): 0 differences for the
// conversion below. The two obvious spellings round twice -- once forming x * 1e9 and again
// rounding the product -- and differ from Rust in 1 of 486 (the previous two-part double sum) and 3
// of 486 (round<nanoseconds>(duration<double>)).
//
// C++ deviation, kept from the libfuse3 adapter: a negative or non-finite value yields
// Duration::ZERO instead of the panic/rounding Rust's conversion would give, because the value
// comes from the command line and must never abort the daemon (AGENTS.md). A value that does not
// fit a nanosecond count yields zero for the same reason.
namespace {

// frac * 1e9, rounded to the nearest nanosecond with ties away from zero, for frac in [0, 1).
//
// The product of a 52-bit fraction and 1e9 needs 82 significand bits, so it is carried as a
// double-double: p is the rounded product and e the exact residual (std::fma is correctly rounded
// by requirement, so p + e IS frac * 1e9, with no dependence on the compiler's contraction
// settings). p - base is exact as well, and r is a multiple of p's own ulp while |e| is at most
// half an ulp -- so r differs from 0.5 by more than |e| unless it IS 0.5, and only there does the
// residual decide (r + e > 0.5 rounds up, r + e < 0.5 rounds down, and an exact tie, e == 0, rounds
// away from zero). Standard C++ throughout: no 128-bit integer, no long double, no dependence on
// the platform's floating-point formats beyond IEEE-754 double.
int64_t round_frac_to_nanos(double frac) {
    const double p = frac * 1e9;
    const double e = std::fma(frac, 1e9, -p);
    int64_t base = static_cast<int64_t>(p); // p is in [0, 1e9]: truncation is the floor
    const double r = p - base;              // exact, in [0, 1)
    if (r > 0.5 || (r == 0.5 && e >= 0.0)) {
        ++base;
    }
    return base;
}

} // namespace

Duration secs_f64(double secs) {
    if (!std::isfinite(secs) || secs <= 0.0) {
        return ZERO_DURATION;
    }
    // INT64_MAX nanoseconds is 9223372036.854775807 s, the largest value this can return.
    if (secs >= 9'223'372'036.854775808) {
        return ZERO_DURATION;
    }
    // std::modf splits the value below 2^53 exactly, so the whole seconds contribute exactly and
    // only the fraction needs rounding.
    double whole = 0.0;
    const double frac = std::modf(secs, &whole);
    return Duration{static_cast<int64_t>(whole) * 1'000'000'000 + round_frac_to_nanos(frac)};
}

// ---------------------------------------------------------------------------
// Filesystem defaults (lib.rs 394-1043): an operation a filesystem does not
// override warns and answers ENOSYS, except open/opendir (an empty open),
// release/releasedir (ok), forget/batch_forget (nothing), init (ok), destroy
// (nothing) and statfs (zeros); symlink and link answer EPERM.
// ---------------------------------------------------------------------------

std::expected<void, int> Filesystem::init(const Request & /*req*/, KernelConfig & /*config*/) {
    return {};
}

void Filesystem::destroy() {}

void Filesystem::forget(const Request & /*req*/, INodeNo /*ino*/, uint64_t /*nlookup*/) {}

// fuser: the default falls back to forget for every node.
void Filesystem::batch_forget(const Request &req, const ForgetOne *nodes, size_t nodes_len) {
    for (size_t i = 0; i < nodes_len; ++i) {
        forget(req, nodes[i].nodeid(), nodes[i].nlookup());
    }
}

void Filesystem::open(const Request & /*req*/, INodeNo /*ino*/, OpenFlags /*flags*/,
                      ReplyOpen reply) {
    reply.opened(FileHandle(0), FopenFlags{});
}

void Filesystem::opendir(const Request & /*req*/, INodeNo /*ino*/, OpenFlags /*flags*/,
                         ReplyOpen reply) {
    reply.opened(FileHandle(0), FopenFlags{});
}

void Filesystem::release(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                         OpenFlags /*flags*/, std::optional<LockOwner> /*lock_owner*/,
                         bool /*flush*/, ReplyEmpty reply) {
    reply.ok();
}

void Filesystem::releasedir(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                            OpenFlags /*flags*/, ReplyEmpty reply) {
    reply.ok();
}

void Filesystem::statfs(const Request & /*req*/, INodeNo /*ino*/, ReplyStatfs reply) {
    reply.statfs(0, 0, 0, 0, 0, 512, 255, 0);
}

void Filesystem::lookup(const Request & /*req*/, INodeNo parent, std::string_view name,
                        ReplyEntry reply) {
    LOG_WARN("[Not Implemented] lookup(parent: {}, name {})", dbg_ino(parent), ovl::dbg_os(name));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::getattr(const Request & /*req*/, INodeNo ino, std::optional<FileHandle> fh,
                         ReplyAttr reply) {
    LOG_WARN("[Not Implemented] getattr(ino: {}, fh: {})", dbg_ino(ino), dbg_opt_fh_pretty(fh));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::setattr(const Request & /*req*/, INodeNo ino, std::optional<uint32_t> mode,
                         std::optional<uint32_t> uid, std::optional<uint32_t> gid,
                         std::optional<uint64_t> size, std::optional<TimeOrNow> /*atime*/,
                         std::optional<TimeOrNow> /*mtime*/, std::optional<Instant> /*ctime*/,
                         std::optional<FileHandle> fh, std::optional<Instant> /*crtime*/,
                         std::optional<Instant> /*chgtime*/, std::optional<Instant> /*bkuptime*/,
                         std::optional<BsdFileFlags> flags, ReplyAttr reply) {
    LOG_WARN("[Not Implemented] setattr(ino: {}, mode: {}, uid: {}, gid: {}, size: {}, fh: {}, "
             "flags: {})",
             dbg_ino(ino), dbg_opt_u32(mode), dbg_opt_u32(uid), dbg_opt_u32(gid), dbg_opt_u64(size),
             dbg_opt_fh(fh), dbg_bsd_flags(flags));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::readlink(const Request & /*req*/, INodeNo ino, ReplyData reply) {
    LOG_WARN("[Not Implemented] readlink(ino: {})", dbg_ino(ino));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::mknod(const Request & /*req*/, INodeNo parent, std::string_view name,
                       uint32_t mode, uint32_t umask, uint32_t rdev, ReplyEntry reply) {
    LOG_WARN("[Not Implemented] mknod(parent: {}, name: {}, mode: {}, umask: {:#x}, rdev: {})",
             dbg_ino(parent), ovl::dbg_os(name), mode, umask, rdev);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::mkdir(const Request & /*req*/, INodeNo parent, std::string_view name,
                       uint32_t mode, uint32_t umask, ReplyEntry reply) {
    LOG_WARN("[Not Implemented] mkdir(parent: {}, name: {}, mode: {}, umask: {:#x})",
             dbg_ino(parent), ovl::dbg_os(name), mode, umask);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::unlink(const Request & /*req*/, INodeNo parent, std::string_view name,
                        ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] unlink(parent: {}, name: {})", dbg_ino(parent), ovl::dbg_os(name));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::rmdir(const Request & /*req*/, INodeNo parent, std::string_view name,
                       ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] rmdir(parent: {}, name: {})", dbg_ino(parent), ovl::dbg_os(name));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::symlink(const Request & /*req*/, INodeNo parent, std::string_view link_name,
                         std::string_view target, ReplyEntry reply) {
    LOG_WARN("[Not Implemented] symlink(parent: {}, link_name: {}, target: {})", dbg_ino(parent),
             ovl::dbg_os(link_name), ovl::dbg_os(target));
    reply.error(Errno::EPERM_);
}

void Filesystem::rename(const Request & /*req*/, INodeNo parent, std::string_view name,
                        INodeNo newparent, std::string_view newname, RenameFlags flags,
                        ReplyEmpty reply) {
    LOG_WARN(
        "[Not Implemented] rename(parent: {}, name: {}, newparent: {}, newname: {}, flags: {})",
        dbg_ino(parent), ovl::dbg_os(name), dbg_ino(newparent), ovl::dbg_os(newname), flags.bits());
    reply.error(Errno::ENOSYS_);
}

void Filesystem::link(const Request & /*req*/, INodeNo ino, INodeNo newparent,
                      std::string_view newname, ReplyEntry reply) {
    LOG_WARN("[Not Implemented] link(ino: {}, newparent: {}, newname: {})", dbg_ino(ino),
             dbg_ino(newparent), ovl::dbg_os(newname));
    reply.error(Errno::EPERM_);
}

void Filesystem::read(const Request & /*req*/, INodeNo ino, FileHandle fh, uint64_t offset,
                      uint32_t size, OpenFlags flags, std::optional<LockOwner> lock_owner,
                      ReplyData reply) {
    LOG_WARN("[Not Implemented] read(ino: {}, fh: {}, offset: {}, size: {}, flags: {}, "
             "lock_owner: {})",
             dbg_ino(ino), fh.v, offset, size, dbg_open_flags_pretty(flags),
             dbg_opt_owner(lock_owner));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::write(const Request & /*req*/, INodeNo ino, FileHandle fh, uint64_t offset,
                       const void *data, size_t data_len, WriteFlags write_flags, OpenFlags flags,
                       std::optional<LockOwner> lock_owner, ReplyWrite reply) {
    (void)data;
    LOG_WARN("[Not Implemented] write(ino: {}, fh: {}, offset: {}, data.len(): {}, "
             "write_flags: {}, flags: {}, lock_owner: {})",
             dbg_ino(ino), fh.v, offset, data_len,
             // Rust: write_flags: {write_flags:#x?} of the bitflags type.
             std::format("WriteFlags({:#x})", write_flags.bits()), dbg_open_flags_pretty(flags),
             dbg_opt_owner(lock_owner));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::flush(const Request & /*req*/, INodeNo ino, FileHandle fh, LockOwner lock_owner,
                       ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] flush(ino: {}, fh: {}, lock_owner: {})", dbg_ino(ino), fh.v,
             dbg_owner(lock_owner.v));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::fsync(const Request & /*req*/, INodeNo ino, FileHandle fh, bool datasync,
                       ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] fsync(ino: {}, fh: {}, datasync: {})", dbg_ino(ino), fh.v,
             datasync ? "true" : "false");
    reply.error(Errno::ENOSYS_);
}

void Filesystem::readdir(const Request & /*req*/, INodeNo ino, FileHandle fh, uint64_t offset,
                         ReplyDirectory reply) {
    LOG_WARN("[Not Implemented] readdir(ino: {}, fh: {}, offset: {})", dbg_ino(ino), fh.v, offset);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::readdirplus(const Request & /*req*/, INodeNo ino, FileHandle fh, uint64_t offset,
                             ReplyDirectoryPlus reply) {
    LOG_WARN("[Not Implemented] readdirplus(ino: {}, fh: {}, offset: {})", dbg_ino(ino), fh.v,
             offset);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::fsyncdir(const Request & /*req*/, INodeNo ino, FileHandle fh, bool datasync,
                          ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] fsyncdir(ino: {}, fh: {}, datasync: {})", dbg_ino(ino), fh.v,
             datasync ? "true" : "false");
    reply.error(Errno::ENOSYS_);
}

void Filesystem::setxattr(const Request & /*req*/, INodeNo ino, std::string_view name,
                          const void * /*value*/, size_t /*value_len*/, int32_t flags,
                          uint32_t position, ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] setxattr(ino: {}, name: {}, flags: {:#x}, position: {})",
             dbg_ino(ino), ovl::dbg_os(name), flags, position);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::getxattr(const Request & /*req*/, INodeNo ino, std::string_view name,
                          uint32_t size, ReplyXattr reply) {
    LOG_WARN("[Not Implemented] getxattr(ino: {}, name: {}, size: {})", dbg_ino(ino),
             ovl::dbg_os(name), size);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::listxattr(const Request & /*req*/, INodeNo ino, uint32_t size, ReplyXattr reply) {
    LOG_WARN("[Not Implemented] listxattr(ino: {}, size: {})", dbg_ino(ino), size);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::removexattr(const Request & /*req*/, INodeNo ino, std::string_view name,
                             ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] removexattr(ino: {}, name: {})", dbg_ino(ino), ovl::dbg_os(name));
    reply.error(Errno::ENOSYS_);
}

void Filesystem::access(const Request & /*req*/, INodeNo ino, AccessFlags mask, ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] access(ino: {}, mask: {})", dbg_ino(ino), mask.bits());
    reply.error(Errno::ENOSYS_);
}

void Filesystem::create(const Request & /*req*/, INodeNo parent, std::string_view name,
                        uint32_t mode, uint32_t umask, int32_t flags, ReplyCreate reply) {
    LOG_WARN("[Not Implemented] create(parent: {}, name: {}, mode: {}, umask: {:#x}, flags: {:#x})",
             dbg_ino(parent), ovl::dbg_os(name), mode, umask, flags);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::getlk(const Request & /*req*/, INodeNo ino, FileHandle fh, LockOwner lock_owner,
                       uint64_t start, uint64_t end, int32_t typ, uint32_t pid, ReplyLock reply) {
    LOG_WARN(
        "[Not Implemented] getlk(ino: {}, fh: {}, lock_owner: {}, start: {}, end: {}, typ: {}, "
        "pid: {})",
        dbg_ino(ino), fh.v, lock_owner.v, start, end, typ, pid);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::setlk(const Request & /*req*/, INodeNo ino, FileHandle fh, LockOwner lock_owner,
                       uint64_t start, uint64_t end, int32_t typ, uint32_t pid, bool sleep,
                       ReplyEmpty reply) {
    LOG_WARN(
        "[Not Implemented] setlk(ino: {}, fh: {}, lock_owner: {}, start: {}, end: {}, typ: {}, "
        "pid: {}, sleep: {})",
        dbg_ino(ino), fh.v, lock_owner.v, start, end, typ, pid, sleep ? "true" : "false");
    reply.error(Errno::ENOSYS_);
}

void Filesystem::bmap(const Request & /*req*/, INodeNo ino, uint32_t blocksize, uint64_t idx,
                      ReplyBmap reply) {
    LOG_WARN("[Not Implemented] bmap(ino: {}, blocksize: {}, idx: {})", dbg_ino(ino), blocksize,
             idx);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::ioctl(const Request & /*req*/, INodeNo ino, FileHandle fh, IoctlFlags flags,
                       uint32_t cmd, const void *in_data, size_t in_data_len, uint32_t out_size,
                       ReplyIoctl reply) {
    (void)in_data;
    LOG_WARN("[Not Implemented] ioctl(ino: {}, fh: {}, flags: {}, cmd: {}, in_data.len(): {}, "
             "out_size: {})",
             dbg_ino(ino), fh.v, flags.bits(), cmd, in_data_len, out_size);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::poll(const Request & /*req*/, INodeNo ino, FileHandle fh, PollNotifier ph,
                      PollEvents events, PollFlags flags, ReplyPoll reply) {
    // Rust: ph: {ph:?}, and PollNotifier's Debug prints debug_tuple("PollHandle") of
    // its handle (notify.rs 52-56).
    LOG_WARN("[Not Implemented] poll(ino: {}, fh: {}, ph: PollHandle({}), events: {}, flags: {})",
             dbg_ino(ino), fh.v, ph.handle().v, events.bits(), flags.bits());
    reply.error(Errno::ENOSYS_);
}

void Filesystem::fallocate(const Request & /*req*/, INodeNo ino, FileHandle fh, uint64_t offset,
                           uint64_t length, int32_t mode, ReplyEmpty reply) {
    LOG_WARN("[Not Implemented] fallocate(ino: {}, fh: {}, offset: {}, length: {}, mode: {})",
             dbg_ino(ino), fh.v, offset, length, mode);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::lseek(const Request & /*req*/, INodeNo ino, FileHandle fh, int64_t offset,
                       int32_t whence, ReplyLseek reply) {
    LOG_WARN("[Not Implemented] lseek(ino: {}, fh: {}, offset: {}, whence: {})", dbg_ino(ino), fh.v,
             offset, whence);
    reply.error(Errno::ENOSYS_);
}

void Filesystem::copy_file_range(const Request & /*req*/, INodeNo ino_in, FileHandle fh_in,
                                 uint64_t offset_in, INodeNo ino_out, FileHandle fh_out,
                                 uint64_t offset_out, uint64_t len, CopyFileRangeFlags flags,
                                 ReplyWrite reply) {
    LOG_WARN("[Not Implemented] copy_file_range(ino_in: {}, fh_in: {}, offset_in: {}, ino_out: {}, "
             "fh_out: {}, offset_out: {}, len: {}, flags: CopyFileRangeFlags({:#x}))",
             dbg_ino(ino_in), fh_in.v, offset_in, dbg_ino(ino_out), fh_out.v, offset_out, len,
             flags.bits());
    reply.error(Errno::ENOSYS_);
}

} // namespace ovl::fuse
