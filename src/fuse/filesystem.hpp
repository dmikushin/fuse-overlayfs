// SPDX-License-Identifier: GPL-2.0-or-later
//
// Translation of fuser 0.17 lib.rs: FileType, FileAttr, KernelConfig and the
// Filesystem trait (as a class with fuser's default implementations).
//
// The Rust sources are the specification: same names, same order, same
// arithmetic, same defaults. fuser's `trait Filesystem` becomes a class whose
// methods have default bodies; `impl Filesystem for OverlayFs` in overlay.rs
// becomes `class OverlayFs : public ovl::fuse::Filesystem` with `override`.
//
// Rules carried over (PLAN2 section 3, AGENTS.md):
//   Option<T>            -> std::optional<T>
//   &OsStr, &[u8]        -> std::string_view (raw bytes)
//   &Path                -> std::string_view (the port keeps paths as bytes)
//   &[u8] parameter      -> (const void *, size_t), as everywhere else in src/
//   io::Result<()>       -> std::expected<void, int> (errno)
//   Result<T, u32>       -> std::expected<T, uint32_t>
//   Send + Sync + 'static: the Filesystem lives for the whole session
//
// fuser's trait object methods take `&self` and `init`/`destroy` take
// `&mut self`; here every method is non-const, because OverlayFs mutates its
// state under its own locks and init runs before any dispatch can call the
// others (the OVERLAY code, src/overlay.hpp, declares them identically).

#ifndef OVL_FUSE_FILESYSTEM_HPP
#define OVL_FUSE_FILESYSTEM_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "fuse/ll/flags.hpp"
#include "fuse/ll/fuse_abi.hpp"
#include "fuse/ll/mod.hpp"
#include "fuse/ll/request.hpp"
#include "fuse/ll/open_flags.hpp"
#include "fuse/ll/poll_events.hpp"

namespace ovl::fuse::ll {

// fuser: pub enum FileType (lib.rs 131-146), variant order kept.
enum class FileType { NamedPipe, CharDevice, BlockDevice, Directory, RegularFile, Symlink, Socket };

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

// fuser: pub struct KernelConfig (lib.rs 208-392), "Configuration of the fuse
// kernel module connection", handed to Filesystem::init. Ruling F1 and llreq2:
// ll/request.hpp declares ll::KernelConfig (Init::reply takes it by const&), so
// the definition lives here in ll and ovl::fuse re-exports it as lib.rs does. The accessors fuser
// keeps private (requested, max_readahead, max_background, max_write,
// time_gran, max_pages, max_stack_depth) are public here: the INIT reply is
// built by ll::Init::reply (ll/request_b.cpp) and the session's handshake
// (session.rs 412-471) reads them across module boundaries.
class KernelConfig {
public:
    // fuser: KernelConfig::new
    KernelConfig(InitFlags capabilities, uint32_t max_readahead, Version kernel_abi);

    // Set the maximum stacking depth of the filesystem
    std::expected<uint32_t, uint32_t> set_max_stack_depth(uint32_t value);
    // Set the timestamp granularity
    std::expected<Duration, Duration> set_time_granularity(Duration value);
    // Set the maximum write size for a single request
    std::expected<uint32_t, uint32_t> set_max_write(uint32_t value);
    // Set the maximum readahead size
    std::expected<uint32_t, uint32_t> set_max_readahead(uint32_t value);
    // Query kernel capabilities.
    InitFlags capabilities() const;
    // Kernel ABI version.
    Version kernel_abi() const { return kernel_abi_; }
    // Add a set of capabilities. Err: the bits the kernel does not support.
    std::expected<void, InitFlags> add_capabilities(InitFlags capabilities_to_add);
    // Set the maximum number of pending background requests
    std::expected<uint16_t, uint16_t> set_max_background(uint16_t value);
    // Set the congestion threshold of background requests
    std::expected<uint16_t, uint16_t> set_congestion_threshold(uint16_t value);

    // The INIT flags this filesystem asks the kernel for (fuser:
    // KernelConfig::requested, read by Init::reply and by the session's
    // capability log).
    const InitFlags &requested() const { return requested_; }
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

} // namespace ovl::fuse::ll

namespace ovl::fuse {

// fuser: `use crate::ll::fuse_abi as abi;` (ll/request.rs 24, ll/reply.rs, ...):
// the kernel wire structs, published by abi inside ovl::fuse::ll. The ll headers
// declare the same alias inside namespace ll; this one makes `abi::fuse_in_header`
// spell exactly fuser's name from ovl::fuse code (filesystem.cpp, session's
// notify.hpp, reply.cpp).
namespace abi = ::ovl::fuse::ll;

// fuser: pub struct Request (request_param.rs), the kernel request header the
// Filesystem methods receive; request_param.hpp defines it. A reference to an
// incomplete type is all a declaration needs, and filesystem.cpp never touches
// the value, so the header does not include request_param.hpp.
class Request;

// Ruling F1: the names are re-exported here exactly as fuser's lib.rs
// re-exports them (`pub use crate::ll::...`), so `ovl::fuse::FileAttr` keeps
// working at every existing call site. fuse.hpp repeats the list; a
// using-declaration of the same entity twice is legal.
using ll::AccessFlags;
using ll::BsdFileFlags;
using ll::CopyFileRangeFlags;
using ll::Errno;
using ll::FileAttr;
using ll::FileHandle;
using ll::FileType;
using ll::FopenFlags;
using ll::Generation;
using ll::InitFlags;
using ll::INodeNo;
using ll::IoctlFlags;
using ll::KernelConfig;
using ll::LockOwner;
using ll::OpenFlags;
using ll::PollEvents;
using ll::PollFlags;
using ll::RenameFlags;
using ll::TimeOrNow;
using ll::Version;
using ll::WriteFlags;

// fuser: std::time::Duration (ll/mod.hpp aliases it; re-exported here as lib.rs
// re-exports it).
using ll::Duration;
// fuser: Duration::ZERO
inline constexpr Duration ZERO_DURATION{0};
// fuser: Duration::from_secs_f64(secs), the rounding Rust applies; see
// filesystem.cpp.
Duration secs_f64(double secs);
// fuser: UNIX_EPOCH
inline constexpr std::chrono::system_clock::time_point UNIX_EPOCH{};

// The reply object types (fuser reply.rs), owned by src/fuse/reply.hpp. Only
// forward declarations are needed here: a class declaration may take an
// incomplete type by value, and filesystem.cpp includes reply.hpp.
class ReplyAttr;
class ReplyBmap;
class ReplyCreate;
class ReplyData;
class ReplyDirectory;
class ReplyDirectoryPlus;
class ReplyEmpty;
class ReplyEntry;
class ReplyIoctl;
class ReplyLock;
class ReplyLseek;
class ReplyOpen;
class ReplyPoll;
class ReplyStatfs;
class ReplyWrite;
class ReplyXattr;
// fuser: PollNotifier (notify.rs), owned by src/fuse/notify.hpp.
class PollNotifier;

// fuser: ForgetOne (forget_one.rs), a #[repr(transparent)] wrapper over
// fuse_forget_one, handed to Filesystem::batch_forget.
class ForgetOne {
public:
    ForgetOne() = default;
    explicit ForgetOne(ll::fuse_forget_one inner) : forget_one_(inner) {}

    // fuser: ForgetOne::nodeid
    INodeNo nodeid() const { return INodeNo(forget_one_.nodeid); }
    // fuser: ForgetOne::nlookup
    uint64_t nlookup() const { return forget_one_.nlookup; }

    // fuser: ForgetOne::slice_from_inner, the transmute of &[fuse_forget_one]
    // into &[ForgetOne], allowed there by #[repr(transparent)]. Same guarantee
    // here: ForgetOne is a class with one fuse_forget_one member and nothing
    // else, so the two arrays have the same layout (static_assert below).
    static const ForgetOne *slice_from_inner(const ll::fuse_forget_one *inner) {
        return reinterpret_cast<const ForgetOne *>(inner);
    }

private:
    ll::fuse_forget_one forget_one_{};
};
static_assert(sizeof(ForgetOne) == sizeof(ll::fuse_forget_one),
              "ForgetOne must overlay fuse_forget_one (fuser: repr(transparent))");

// fuser: pub trait Filesystem (lib.rs 394-1043), "This trait must be
// implemented to provide a userspace filesystem via FUSE. These methods
// correspond to fuse_lowlevel_ops in libfuse. Reasonable default
// implementations are provided here to get a mountable filesystem that does
// nothing."
//
// The default bodies (filesystem.cpp) log fuser's "[Not Implemented] ..." warn
// line and answer ENOSYS, except open/opendir (an empty open), release/
// releasedir (ok), forget/batch_forget (nothing), init (ok), destroy (nothing)
// and statfs (zeros); symlink and link answer EPERM. A method a filesystem
// answers must reply exactly once (AGENTS.md: never leave a request unanswered
// except forget/batch_forget, which take no reply).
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
    // fuser: batch_forget(req, nodes: &[ForgetOne]); the default falls back to
    // forget for every node.
    virtual void batch_forget(const Request &req, const ForgetOne *nodes, size_t nodes_len);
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
    virtual void getlk(const Request &req, INodeNo ino, FileHandle fh, LockOwner lock_owner,
                       uint64_t start, uint64_t end, int32_t typ, uint32_t pid, ReplyLock reply);
    virtual void setlk(const Request &req, INodeNo ino, FileHandle fh, LockOwner lock_owner,
                       uint64_t start, uint64_t end, int32_t typ, uint32_t pid, bool sleep,
                       ReplyEmpty reply);
    virtual void bmap(const Request &req, INodeNo ino, uint32_t blocksize, uint64_t idx,
                      ReplyBmap reply);
    virtual void ioctl(const Request &req, INodeNo ino, FileHandle fh, IoctlFlags flags,
                       uint32_t cmd, const void *in_data, size_t in_data_len, uint32_t out_size,
                       ReplyIoctl reply);
    virtual void poll(const Request &req, INodeNo ino, FileHandle fh, PollNotifier ph,
                      PollEvents events, PollFlags flags, ReplyPoll reply);
    virtual void fallocate(const Request &req, INodeNo ino, FileHandle fh, uint64_t offset,
                           uint64_t length, int32_t mode, ReplyEmpty reply);
    virtual void lseek(const Request &req, INodeNo ino, FileHandle fh, int64_t offset,
                       int32_t whence, ReplyLseek reply);
    virtual void copy_file_range(const Request &req, INodeNo ino_in, FileHandle fh_in,
                                 uint64_t offset_in, INodeNo ino_out, FileHandle fh_out,
                                 uint64_t offset_out, uint64_t len, CopyFileRangeFlags flags,
                                 ReplyWrite reply);
};

} // namespace ovl::fuse

#endif // OVL_FUSE_FILESYSTEM_HPP
