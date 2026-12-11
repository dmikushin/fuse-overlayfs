// SPDX-License-Identifier: GPL-2.0-or-later
//
// The fuser 0.17 behaviour behind src/fuse/fuse.hpp, on the libfuse3 3.18
// low-level API.
//
// fuser owns the FUSE wire protocol itself: ll/request.rs parses and dispatches
// requests, ll/reply.rs serialises the answers, reply.rs answers EIO for a reply
// object dropped unused, session.rs runs one read/dispatch loop per thread and
// sends the INIT reply, mnt/fuse_pure.rs mounts. libfuse3 does all of that in
// its own loop, so what remains here is the translation at the edges:
//   - libfuse3 callbacks (fuse_lowlevel_ops) -> Filesystem methods, with the
//     Request header read from fuse_req_ctx() and one reply object per request;
//   - reply objects -> fuse_reply_* calls, answered exactly once, EIO when
//     destroyed unanswered (fuser reply.rs 139-149);
//   - the kernel capability negotiation of init (fuse_conn_info <->
//     KernelConfig, fuser lib.rs 208-392 and session.rs 412-473);
//   - passthrough backing files (fuse_passthrough_open in place of fuser's
//     FUSE_DEV_IOC_BACKING_OPEN), notifications (fuse_lowlevel_notify_*), mount
//     options (fuser MountOption -> argv of fuse_session_new), and the session
//     loop (fuse_session_loop_mt with the n_threads/clone_fd of fuser Config).
//
// No exception crosses back into libfuse's threads and no callback aborts: the
// process must never crash (AGENTS.md).

#include "fuse/fuse.hpp"

#include "log.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <fuse3/fuse_lowlevel.h>
#include <fuse3/fuse_opt.h>
#include <sys/ioctl.h>

// struct fuse_backing_map and FUSE_DEV_IOC_BACKING_OPEN, as libfuse3's own
// fuse_lowlevel.c has them (they are not in any public header; <linux/fuse.h>
// cannot be included here because its FUSE_* macros collide with fuse.hpp's
// flag constants). fuser ll/ioctl.rs declares the same struct and the same
// _IOW('fuse', 1, struct fuse_backing_map) request.
struct ovl_fuse_backing_map {
    int32_t fd;
    uint32_t flags;
    uint64_t padding;
};
#define OVL_FUSE_DEV_IOC_BACKING_OPEN _IOW(229, 1, struct ovl_fuse_backing_map)
#define OVL_FUSE_DEV_IOC_BACKING_CLOSE _IOW(229, 2, uint32_t)
static_assert(sizeof(ovl_fuse_backing_map) == 16, "fuse_backing_map is 16 bytes");
static_assert(offsetof(ovl_fuse_backing_map, fd) == 0, "fuse_backing_map.fd first");


namespace ovl::fuse {

// ---------------------------------------------------------------------------
// Constants of fuser (lib.rs, session.rs)
// ---------------------------------------------------------------------------

// fuser session.rs 54: MAX_WRITE_SIZE, "The max size of write requests from the
// kernel. The absolute minimum is 4k, FUSE recommends at least 128k, max 16M."
constexpr uint32_t MAX_WRITE_SIZE_VALUE = 16u * 1024u * 1024u;

// fuser lib.rs 120-126: the INIT flags of every fuser filesystem, plus
// FUSE_MAX_PAGES when the kernel offers it.
InitFlags default_init_flags(InitFlags capabilities) {
    InitFlags flags = InitFlags::FUSE_ASYNC_READ_ | InitFlags::FUSE_BIG_WRITES_;
    if (capabilities.contains(InitFlags::FUSE_MAX_PAGES_)) {
        flags |= InitFlags::FUSE_MAX_PAGES_;
    }
    return flags;
}

// fuser lib.rs 389-391: max_pages = (max(max_write, max_readahead) - 1) /
// page size + 1 (page_size::get() is getpagesize()).
uint16_t max_pages_of(uint32_t max_write, uint32_t max_readahead) {
    const uint32_t largest = max_write > max_readahead ? max_write : max_readahead;
    const long page = sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096;
    return static_cast<uint16_t>(((largest > 0 ? largest - 1 : 0) / page) + 1);
}

// ---------------------------------------------------------------------------
// RequestScope (fuse.hpp): the readdir reply buffer size of the request
// ---------------------------------------------------------------------------

// fuser: fuse_readdir's size selects the reply buffer; libfuse3 hands the size
// to the callback, the adapter attaches it to the request before dispatch and
// the directory reply object reads it.
struct RequestScope {
    size_t readdir_size = 0;
};

// ---------------------------------------------------------------------------
// Time helper
// ---------------------------------------------------------------------------

// fuser: Duration::from_secs_f64. Rust (core/time.rs from_secs_f64) computes
// nanos = secs * 1e9, adds 0.5 and truncates, i.e. rounds half up to the
// nearest nanosecond, and takes only a finite, non-negative argument. The
// overlay passes a parsed non-negative timeout; anything else is outside the
// Rust domain and maps to ZERO_DURATION here, so no reply carries a bad TTL.
Duration secs_f64(double secs) {
    if (!std::isfinite(secs) || secs <= 0.0) {
        return ZERO_DURATION;
    }
    const double seconds = std::floor(secs);
    const double fraction = secs - seconds;
    // The exact sum Rust forms; secs * 1e9 alone would round twice.
    const double nanos = seconds * 1e9 + fraction * 1e9 + 0.5;
    if (nanos >= 9.2233720368547758e18) {
        return ZERO_DURATION;
    }
    return Duration(static_cast<int64_t>(nanos));
}

namespace {

// ---------------------------------------------------------------------------
// Conversions FileAttr -> struct stat and times (fuser ll/reply.rs)
// ---------------------------------------------------------------------------

int64_t seconds_of(std::chrono::system_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

long nanos_of(std::chrono::system_clock::time_point t) {
    const int64_t ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    return static_cast<long>(ns % 1000000000LL);
}

// fuser: the S_IFMT bits of a FileType.
mode_t type_bits(FileType kind) {
    switch (kind) {
    case FileType::NamedPipe:
        return S_IFIFO;
    case FileType::CharDevice:
        return S_IFCHR;
    case FileType::BlockDevice:
        return S_IFBLK;
    case FileType::Directory:
        return S_IFDIR;
    case FileType::Symlink:
        return S_IFLNK;
    case FileType::Socket:
        return S_IFSOCK;
    case FileType::RegularFile:
        break;
    }
    return S_IFREG;
}

void set_stat(const FileAttr &attr, struct stat *st) {
    std::memset(st, 0, sizeof(*st));
    st->st_ino = static_cast<ino_t>(attr.ino.v);
    st->st_size = static_cast<off_t>(attr.size);
    st->st_blocks = static_cast<blkcnt_t>(attr.blocks);
    st->st_atim.tv_sec = static_cast<time_t>(seconds_of(attr.atime));
    st->st_atim.tv_nsec = nanos_of(attr.atime);
    st->st_mtim.tv_sec = static_cast<time_t>(seconds_of(attr.mtime));
    st->st_mtim.tv_nsec = nanos_of(attr.mtime);
    st->st_ctim.tv_sec = static_cast<time_t>(seconds_of(attr.ctime));
    st->st_ctim.tv_nsec = nanos_of(attr.ctime);
    st->st_nlink = static_cast<nlink_t>(attr.nlink);
    st->st_uid = static_cast<uid_t>(attr.uid);
    st->st_gid = static_cast<gid_t>(attr.gid);
    st->st_rdev = static_cast<dev_t>(attr.rdev);
    st->st_blksize = static_cast<blksize_t>(attr.blksize);
    st->st_mode = type_bits(attr.kind) | static_cast<mode_t>(attr.perm & 07777);
}

void set_entry(const FileAttr &attr, Generation generation, struct fuse_entry_param *e) {
    std::memset(e, 0, sizeof(*e));
    e->ino = static_cast<fuse_ino_t>(attr.ino.v);
    e->generation = generation.v;
    set_stat(attr, &e->attr);
}

// fuser: Duration -> the double seconds of fuse_entry_param's timeouts and of
// fuse_reply_attr's attr_valid (libfuse3 takes them as double seconds).
double seconds_of_duration(const Duration &d) { return static_cast<double>(d.count()) / 1e9; }

std::chrono::system_clock::time_point time_point_of(const struct timespec &ts) {
    return std::chrono::system_clock::time_point(std::chrono::seconds(ts.tv_sec) +
                                                 std::chrono::nanoseconds(ts.tv_nsec));
}

// fuser's FopenFlags on a fuse_file_info for fuse_reply_open/create: the file
// handle, the flags libfuse has a bit for, and the backing id (-1: none).
void apply_fopen_flags(struct fuse_file_info *fi, FopenFlags flags, int backing_id, FileHandle fh) {
    fi->fh = fh.v;
    fi->direct_io = flags.contains(FopenFlags::FOPEN_DIRECT_IO) ? 1 : 0;
    fi->keep_cache = flags.contains(FopenFlags::FOPEN_KEEP_CACHE) ? 1 : 0;
    fi->nonseekable = flags.contains(FopenFlags::FOPEN_NONSEEKABLE) ? 1 : 0;
    fi->cache_readdir = flags.contains(FopenFlags::FOPEN_CACHE_DIR) ? 1 : 0;
    fi->noflush = flags.contains(FopenFlags::FOPEN_NOFLUSH) ? 1 : 0;
    fi->parallel_direct_writes = flags.contains(FopenFlags::FOPEN_PARALLEL_DIRECT_WRITES) ? 1 : 0;
    fi->backing_id = backing_id;
}

} // namespace

// ---------------------------------------------------------------------------
// ReplyCore: one request, answered once
// ---------------------------------------------------------------------------

// Every reply object of a request shares a ReplyCore. The first reply method
// takes the request handle and marks it answered; a reply object destroyed
// without one sends EIO, as fuser's ReplyRaw Drop does (reply.rs 139-149).
// A null core (a reply object a caller built empty) answers nothing.
class ReplyCore {
public:
    ReplyCore(fuse_req_t req, fuse_session *se) : req_(req), session_(se) {}
    ReplyCore(const ReplyCore &) = delete;
    ReplyCore &operator=(const ReplyCore &) = delete;
    ~ReplyCore() {
        if (req_ != nullptr) {
            fuse_reply_err(req_, EIO);
        }
    }

    // The request handle, handed out once (nullptr afterwards).
    fuse_req_t take() {
        fuse_req_t r = req_;
        req_ = nullptr;
        return r;
    }
    // The request handle, untouched: fuse_passthrough_open takes the request of
    // the open that is being answered.
    fuse_req_t peek() const { return req_; }
    // The session, for anything that needs the connection after the reply.
    fuse_session *session() const { return session_; }
    // A successful reply: fuse_reply_err(req, 0), fuser's ResponseEmpty.
    void ok() {
        fuse_req_t r = take();
        if (r != nullptr) {
            fuse_reply_err(r, 0);
        }
    }
    // fuse_reply_err on the request with an errno (Errno's positive code).
    // Measured: Errno(0) maps to EIO by design (fuser's from_i32), so the
    // success path must not go through it - ok() above is what unlink, rmdir,
    // rename, fsync and the xattr ops answer.
    void err(Errno err) {
        fuse_req_t r = take();
        if (r != nullptr) {
            fuse_reply_err(r, err.code());
        }
    }

private:
    fuse_req_t req_;
    fuse_session *session_;
};

namespace {

// The reply of one request on session SE (null: a reply object that answers
// nothing). SCOPE, when not null, is the request's RequestScope.
std::shared_ptr<ReplyCore> core_of(fuse_req_t req, fuse_session *se,
                                   const RequestScope *scope = nullptr) {
    (void)scope; // the readdir size travels through the reply constructor
    if (req == nullptr) {
        return nullptr;
    }
    return std::make_shared<ReplyCore>(req, se);
}

// fuser: the text of a failing call, as io::Error Displays it ("<text> (os
// error <n>)"), logged by the overlay, e.g. "passthrough disabled at runtime".
std::string error_text(int err) {
    return std::string(std::strerror(err)) + " (os error " + std::to_string(err) + ")";
}

// The umask of a request (fuse_req_ctx); fuser reads it from fuse_in_header.
uint32_t umask_of(fuse_req_t req) {
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    return ctx != nullptr ? static_cast<uint32_t>(ctx->umask) : 0;
}

// fuser ll/request.rs: the lock owner of read/write/release, Some when the
// kernel sent one (ABI >= 7.9; libfuse3 stores it in fi->lock_owner).
std::optional<LockOwner> lock_owner_of(const struct fuse_file_info *fi) {
    if (fi == nullptr) {
        return std::nullopt;
    }
    return LockOwner(fi->lock_owner);
}

} // namespace

// ---------------------------------------------------------------------------
// Reply types (fuser reply.rs); each method takes the request once
// ---------------------------------------------------------------------------

ReplyEmpty::~ReplyEmpty() = default;
ReplyData::~ReplyData() = default;
ReplyEntry::~ReplyEntry() = default;
ReplyAttr::~ReplyAttr() = default;
ReplyWrite::~ReplyWrite() = default;
ReplyStatfs::~ReplyStatfs() = default;
ReplyCreate::~ReplyCreate() = default;
ReplyIoctl::~ReplyIoctl() = default;
ReplyLseek::~ReplyLseek() = default;
ReplyXattr::~ReplyXattr() = default;

void ReplyEmpty::ok() {
    if (core_) {
        core_->ok();
    }
}

void ReplyEmpty::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyData::data(const void *buf, size_t len) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req != nullptr) {
        fuse_reply_buf(req, static_cast<const char *>(buf), len);
    }
}

void ReplyData::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyEntry::entry(const Duration &ttl, const FileAttr &attr, Generation generation) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct fuse_entry_param e;
    set_entry(attr, generation, &e);
    // fuser reply.rs 223-233: entry() sends new_entry(ino, gen, attr, ttl, ttl),
    // entry_valid and attr_valid both the ttl the caller passes; overlay.rs
    // passes Duration::ZERO for an underlying hardlink (2634-2641, 2716-2723).
    e.entry_timeout = seconds_of_duration(ttl);
    e.attr_timeout = seconds_of_duration(ttl);
    fuse_reply_entry(req, &e);
}

void ReplyEntry::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyAttr::attr(const Duration &ttl, const FileAttr &attr) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct stat st;
    set_stat(attr, &st);
    fuse_reply_attr(req, &st, seconds_of_duration(ttl));
}

void ReplyAttr::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

ReplyOpen::~ReplyOpen() = default;

void ReplyOpen::opened(FileHandle fh, FopenFlags flags) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct fuse_file_info fi;
    std::memset(&fi, 0, sizeof(fi));
    apply_fopen_flags(&fi, flags, -1, fh);
    fuse_reply_open(req, &fi);
}

std::expected<BackingId, std::string> ReplyOpen::open_backing(int fd) const {
    return BackingId::create(core_ ? core_->peek() : nullptr, fd);
}

void ReplyOpen::opened_passthrough(FileHandle fh, FopenFlags flags, const BackingId &backing_id) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct fuse_file_info fi;
    std::memset(&fi, 0, sizeof(fi));
    apply_fopen_flags(&fi, flags | FopenFlags::FOPEN_PASSTHROUGH, backing_id.backing_id(), fh);
    fuse_reply_open(req, &fi);
}

void ReplyOpen::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyWrite::written(uint32_t size) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req != nullptr) {
        fuse_reply_write(req, size);
    }
}

void ReplyWrite::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyStatfs::statfs(uint64_t blocks, uint64_t bfree, uint64_t bavail, uint64_t files,
                         uint64_t ffree, uint32_t bsize, uint32_t namelen, uint32_t frsize) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct statvfs sv;
    std::memset(&sv, 0, sizeof(sv));
    sv.f_blocks = blocks;
    sv.f_bfree = bfree;
    sv.f_bavail = bavail;
    sv.f_files = files;
    sv.f_ffree = ffree;
    sv.f_bsize = bsize;
    sv.f_namemax = namelen;
    sv.f_frsize = frsize;
    fuse_reply_statfs(req, &sv);
}

void ReplyStatfs::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyCreate::created(const Duration &ttl, const FileAttr &attr, Generation generation,
                          FileHandle fh, FopenFlags flags) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct fuse_entry_param e;
    set_entry(attr, generation, &e);
    e.entry_timeout = seconds_of_duration(ttl);
    // fuser reply.rs 445-462: new_create(ttl, attr, ...) sends entry_valid =
    // attr_valid = ttl, as entry() does.
    e.attr_timeout = seconds_of_duration(ttl);
    struct fuse_file_info fi;
    std::memset(&fi, 0, sizeof(fi));
    apply_fopen_flags(&fi, flags, -1, fh);
    fuse_reply_create(req, &e, &fi);
}

std::expected<BackingId, std::string> ReplyCreate::open_backing(int fd) const {
    return BackingId::create(core_ ? core_->peek() : nullptr, fd);
}

void ReplyCreate::created_passthrough(const Duration &ttl, const FileAttr &attr,
                                      Generation generation, FileHandle fh, FopenFlags flags,
                                      const BackingId &backing_id) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    struct fuse_entry_param e;
    set_entry(attr, generation, &e);
    e.entry_timeout = seconds_of_duration(ttl);
    // fuser reply.rs 445-462: new_create(ttl, attr, ...) sends entry_valid =
    // attr_valid = ttl, as entry() does.
    e.attr_timeout = seconds_of_duration(ttl);
    struct fuse_file_info fi;
    std::memset(&fi, 0, sizeof(fi));
    apply_fopen_flags(&fi, flags | FopenFlags::FOPEN_PASSTHROUGH, backing_id.backing_id(), fh);
    fuse_reply_create(req, &e, &fi);
}

void ReplyCreate::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyIoctl::ioctl(int32_t result, const void *buf, size_t len) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req != nullptr) {
        fuse_reply_ioctl(req, result, buf, len);
    }
}

void ReplyIoctl::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyLseek::offset(int64_t offset) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req != nullptr) {
        fuse_reply_lseek(req, offset);
    }
}

void ReplyLseek::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

void ReplyXattr::size(uint32_t size) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req != nullptr) {
        fuse_reply_xattr(req, size);
    }
}

void ReplyXattr::data(const void *buf, size_t len) {
    if (!core_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req != nullptr) {
        fuse_reply_buf(req, static_cast<const char *>(buf), len);
    }
}

void ReplyXattr::error(Errno err) {
    if (core_) {
        core_->err(err);
    }
}

// ---------------------------------------------------------------------------
// Directory replies (fuser: the entries are buffered, add() reports a full
// buffer, ok() answers the buffer)
// ---------------------------------------------------------------------------

namespace {

struct DirEnt {
    uint64_t ino;
    uint64_t offset;
    FileType kind;
    std::string name;
};

struct DirEntPlus {
    INodeNo ino;
    uint64_t offset;
    std::string name;
    Duration ttl;
    FileAttr attr;
    Generation generation;
};

// The length fuse_add_direntry adds for the entry (a null buffer returns the
// length).
size_t dirent_size(uint64_t ino, uint64_t offset, FileType kind, std::string_view name) {
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    st.st_ino = static_cast<ino_t>(ino);
    st.st_mode = type_bits(kind);
    const std::string n(name);
    return fuse_add_direntry(nullptr, nullptr, 0, n.c_str(), &st, static_cast<off_t>(offset));
}

// fuser ll/reply.rs DirEntryPlus::new(attr, attr_ttl, entry_ttl): the size is
// what fuse_add_direntry_plus adds for the entry.
size_t dirent_plus_size(const FileAttr &attr, Generation generation, const Duration &ttl,
                        uint64_t offset, std::string_view name) {
    struct fuse_entry_param e;
    set_entry(attr, generation, &e);
    e.entry_timeout = seconds_of_duration(ttl);
    // fuser ll/reply.rs: attr_valid = attr_ttl = the ttl readdirplus passes,
    // entry_valid = ttl; overlay.rs 4932-4941 passes ttl for both.
    e.attr_timeout = seconds_of_duration(ttl);
    const std::string n(name);
    return fuse_add_direntry_plus(nullptr, nullptr, 0, n.c_str(), &e, static_cast<off_t>(offset));
}

} // namespace

// The state of one ReplyDirectory: the entries and the bytes they take.
struct ReplyDirectory::State {
    std::vector<DirEnt> entries;
    size_t size = 0;
    size_t used = 0;
};

ReplyDirectory::ReplyDirectory(std::shared_ptr<ReplyCore> core, const RequestScope *scope)
    : ReplyEmpty(std::move(core), nullptr), state_(std::make_unique<State>()) {
    if (scope != nullptr) {
        state_->size = scope->readdir_size;
    }
}

ReplyDirectory::ReplyDirectory(ReplyDirectory &&) noexcept = default;
ReplyDirectory &ReplyDirectory::operator=(ReplyDirectory &&) noexcept = default;
ReplyDirectory::~ReplyDirectory() = default;

bool ReplyDirectory::add(INodeNo ino, uint64_t offset, FileType kind, std::string_view name) {
    if (!state_) {
        return true;
    }
    const size_t len = dirent_size(ino, offset, kind, name);
    if (state_->used + len > state_->size) {
        return true;
    }
    state_->used += len;
    state_->entries.push_back(DirEnt{ino.v, offset, kind, std::string(name)});
    return false;
}

void ReplyDirectory::ok() {
    if (!core_ || !state_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    std::vector<char> buf(state_->size);
    size_t pos = 0;
    for (const DirEnt &e : state_->entries) {
        struct stat st;
        std::memset(&st, 0, sizeof(st));
        st.st_ino = static_cast<ino_t>(e.ino);
        st.st_mode = type_bits(e.kind);
        const size_t n = fuse_add_direntry(req, buf.data() + pos, state_->size - pos,
                                           e.name.c_str(), &st, static_cast<off_t>(e.offset));
        if (n > state_->size - pos) {
            break;
        }
        pos += n;
    }
    fuse_reply_buf(req, buf.data(), pos);
}

struct ReplyDirectoryPlus::State {
    std::vector<DirEntPlus> entries;
    size_t size = 0;
    size_t used = 0;
};

ReplyDirectoryPlus::ReplyDirectoryPlus(std::shared_ptr<ReplyCore> core, const RequestScope *scope)
    : ReplyEmpty(std::move(core), nullptr), state_(std::make_unique<State>()) {
    if (scope != nullptr) {
        state_->size = scope->readdir_size;
    }
}

ReplyDirectoryPlus::ReplyDirectoryPlus(ReplyDirectoryPlus &&) noexcept = default;
ReplyDirectoryPlus &ReplyDirectoryPlus::operator=(ReplyDirectoryPlus &&) noexcept = default;
ReplyDirectoryPlus::~ReplyDirectoryPlus() = default;

bool ReplyDirectoryPlus::add(INodeNo ino, uint64_t offset, std::string_view name,
                             const Duration &ttl, const FileAttr &attr, Generation generation) {
    if (!state_) {
        return true;
    }
    const size_t len = dirent_plus_size(attr, generation, ttl, offset, name);
    if (state_->used + len > state_->size) {
        return true;
    }
    state_->used += len;
    state_->entries.push_back(DirEntPlus{ino, offset, std::string(name), ttl, attr, generation});
    return false;
}

void ReplyDirectoryPlus::ok() {
    if (!core_ || !state_) {
        return;
    }
    fuse_req_t req = core_->take();
    if (req == nullptr) {
        return;
    }
    std::vector<char> buf(state_->size);
    size_t pos = 0;
    for (const DirEntPlus &e : state_->entries) {
        struct fuse_entry_param entry;
        set_entry(e.attr, e.generation, &entry);
        entry.entry_timeout = seconds_of_duration(e.ttl);
        // fuser ll/reply.rs: attr_valid = the ttl readdirplus passes (both).
        entry.attr_timeout = seconds_of_duration(e.ttl);
        const size_t n =
            fuse_add_direntry_plus(req, buf.data() + pos, state_->size - pos, e.name.c_str(),
                                   &entry, static_cast<off_t>(e.offset));
        if (n > state_->size - pos) {
            break;
        }
        pos += n;
    }
    fuse_reply_buf(req, buf.data(), pos);
}

// ---------------------------------------------------------------------------
// BackingId (fuser passthrough.rs)
// ---------------------------------------------------------------------------

BackingId::BackingId(BackingId &&other) noexcept
    : backing_id_(other.backing_id_), session_fd_(other.session_fd_),
      target_fd_(other.target_fd_) {
    other.backing_id_ = -1;
    other.target_fd_ = -1;
    other.session_fd_ = -1;
}

BackingId &BackingId::operator=(BackingId &&other) noexcept {
    if (this != &other) {
        release();
        backing_id_ = other.backing_id_;
        target_fd_ = other.target_fd_;
        session_fd_ = other.session_fd_;
        other.backing_id_ = -1;
        other.target_fd_ = -1;
        other.session_fd_ = -1;
    }
    return *this;
}

BackingId::~BackingId() { release(); }

void BackingId::release() {
    // fuser's Drop: FUSE_DEV_IOC_BACKING_CLOSE on the channel's fd, logging a
    // failure (passthrough.rs Drop). The id is a u32 by value (_IOW of u32).
    if (backing_id_ >= 0 && session_fd_ >= 0) {
        uint32_t id = static_cast<uint32_t>(backing_id_);
        if (::ioctl(session_fd_, OVL_FUSE_DEV_IOC_BACKING_CLOSE, &id) != 0) {
            LOG_ERROR("Failed to close backing fd: {}", error_text(errno));
        }
    }
    if (target_fd_ >= 0) {
        ::close(target_fd_);
        target_fd_ = -1;
    }
    backing_id_ = -1;
    session_fd_ = -1;
}

// fuser BackingId::create (passthrough.rs): FUSE_DEV_IOC_BACKING_OPEN on the
// session's /dev/fuse, with struct fuse_backing_map { fd, flags, padding }.
// C++ deviation: libfuse3's fuse_passthrough_open is not used, because it
// prints "fuse: passthrough_open: <err>" on stderr for every failure, and
// resolves the id with a plain check that hid a failed attempt (measured,
// unprivileged uid: the kernel answers EPERM, the overlay logged "open: using
// passthrough" and the kernel ignored the bogus id). The ioctl is the one
// fuser issues; its result is what the overlay acts on.
std::expected<BackingId, std::string> BackingId::create(fuse_req_t req, int fd) {
    if (fd < 0 || req == nullptr) {
        return std::unexpected(error_text(EINVAL));
    }
    // fuse_req_t begins with the fuse_session it belongs to (fuse_lowlevel.h:
    // the request handle of the low-level API); libfuse3 offers no accessor.
    const int fuse_fd = ::fuse_session_fd(*reinterpret_cast<fuse_session **>(req));
    if (fuse_fd < 0) {
        return std::unexpected(error_text(EBADF));
    }
    // The kernel takes the id even when it refuses the fd; fuser keeps its own
    // open file for the whole life of the id, so the adapter does too.
    const int target = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (target < 0) {
        return std::unexpected(error_text(errno));
    }
    struct ovl_fuse_backing_map map;
    std::memset(&map, 0, sizeof(map));
    map.fd = target;
    map.flags = 0;
    // fuser's nix ioctl_write_ptr! returns the raw result and treats only a
    // NEGATIVE value as failure (-errno); the positive result IS the backing
    // id (passthrough.rs: `let id = ioctl(..)?; Ok(BackingId{id as u32})`).
    // Measured (root strace): the kernel returns 1 with the map untouched.
    const int ret = ::ioctl(fuse_fd, OVL_FUSE_DEV_IOC_BACKING_OPEN, &map);
    if (ret < 0) {
        const int err = errno != 0 ? errno : EIO;
        ::close(target);
        return std::unexpected(error_text(err));
    }
    return BackingId(ret, target, fuse_fd);
}

// ---------------------------------------------------------------------------
// The adapter of one session (fuser session.rs 124-141) and the access check
// of its dispatch (request.rs 72-98)
// ---------------------------------------------------------------------------

namespace {

// The callbacks of fuse_lowlevel_ops (fuser request.rs 106-548). Declared here,
// defined below the adapter state they dispatch into.
void cb_init(void *userdata, struct fuse_conn_info *conn);
void cb_destroy(void *userdata);
void cb_lookup(fuse_req_t req, fuse_ino_t parent, const char *name);
void cb_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup);
void cb_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
                struct fuse_file_info *fi);
void cb_readlink(fuse_req_t req, fuse_ino_t ino);
void cb_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, dev_t rdev);
void cb_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode);
void cb_unlink(fuse_req_t req, fuse_ino_t parent, const char *name);
void cb_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name);
void cb_symlink(fuse_req_t req, const char *link, fuse_ino_t parent, const char *name);
void cb_rename(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t newparent,
               const char *newname, unsigned int flags);
void cb_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char *newname);
void cb_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi);
void cb_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size, off_t off,
              struct fuse_file_info *fi);
void cb_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi);
void cb_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi);
void cb_readdirplus(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                    struct fuse_file_info *fi);
void cb_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi);
void cb_statfs(fuse_req_t req, fuse_ino_t ino);
void cb_setxattr(fuse_req_t req, fuse_ino_t ino, const char *name, const char *value, size_t size,
                 int flags);
void cb_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name, size_t size);
void cb_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size);
void cb_removexattr(fuse_req_t req, fuse_ino_t ino, const char *name);
void cb_access(fuse_req_t req, fuse_ino_t ino, int mask);
void cb_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
               struct fuse_file_info *fi);
void cb_fallocate(fuse_req_t req, fuse_ino_t ino, int mode, off_t offset, off_t length,
                  struct fuse_file_info *fi);
void cb_lseek(fuse_req_t req, fuse_ino_t ino, off_t off, int whence, struct fuse_file_info *fi);
void cb_copy_file_range(fuse_req_t req, fuse_ino_t ino_in, off_t off_in,
                        struct fuse_file_info *fi_in, fuse_ino_t ino_out, off_t off_out,
                        struct fuse_file_info *fi_out, size_t len, int flags);
void cb_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void *arg,
              struct fuse_file_info *fi, unsigned flags, const void *in_buf, size_t in_bufsz,
              size_t out_bufsz);
void cb_getlk(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct flock *lock);
void cb_setlk(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct flock *lock,
              int sleep);
void cb_bmap(fuse_req_t req, fuse_ino_t ino, size_t blocksize, uint64_t idx);
void cb_poll(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct fuse_pollhandle *ph);
void cb_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data *forgets);

// Declared here, defined after every callback below.
void cb_init(void *userdata, struct fuse_conn_info *conn);
void cb_destroy(void *userdata);
void cb_lookup(fuse_req_t req, fuse_ino_t parent, const char *name);
void cb_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup);
void cb_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
                struct fuse_file_info *fi);
void cb_readlink(fuse_req_t req, fuse_ino_t ino);
void cb_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, dev_t rdev);
void cb_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode);
void cb_unlink(fuse_req_t req, fuse_ino_t parent, const char *name);
void cb_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name);
void cb_symlink(fuse_req_t req, const char *link, fuse_ino_t parent, const char *name);
void cb_rename(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t newparent,
               const char *newname, unsigned int flags);
void cb_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char *newname);
void cb_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi);
void cb_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size, off_t off,
              struct fuse_file_info *fi);
void cb_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi);
void cb_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi);
void cb_readdirplus(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                    struct fuse_file_info *fi);
void cb_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi);
void cb_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi);
void cb_statfs(fuse_req_t req, fuse_ino_t ino);
void cb_setxattr(fuse_req_t req, fuse_ino_t ino, const char *name, const char *value, size_t size,
                 int flags);
void cb_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name, size_t size);
void cb_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size);
void cb_removexattr(fuse_req_t req, fuse_ino_t ino, const char *name);
void cb_access(fuse_req_t req, fuse_ino_t ino, int mask);
void cb_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
               struct fuse_file_info *fi);
void cb_fallocate(fuse_req_t req, fuse_ino_t ino, int mode, off_t offset, off_t length,
                  struct fuse_file_info *fi);
void cb_lseek(fuse_req_t req, fuse_ino_t ino, off_t off, int whence, struct fuse_file_info *fi);
void cb_copy_file_range(fuse_req_t req, fuse_ino_t ino_in, off_t off_in,
                        struct fuse_file_info *fi_in, fuse_ino_t ino_out, off_t off_out,
                        struct fuse_file_info *fi_out, size_t len, int flags);
void cb_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void *arg,
              struct fuse_file_info *fi, unsigned flags, const void *in_buf, size_t in_bufsz,
              size_t out_bufsz);
void cb_getlk(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct flock *lock);
void cb_setlk(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct flock *lock,
              int sleep);
void cb_bmap(fuse_req_t req, fuse_ino_t ino, size_t blocksize, uint64_t idx);
void cb_poll(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct fuse_pollhandle *ph);
void cb_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data *forgets);

struct AdapterOps; // defined below: the fuse_lowlevel_ops table of the session

struct SessionState {
    Filesystem *filesystem = nullptr;
    // fuser session.rs 131-136: the ACL and session_owner = geteuid().
    SessionACL acl = SessionACL::Owner;
    uint32_t owner = 0;
    fuse_session *se = nullptr;
    std::shared_ptr<AdapterOps> ops; // AdapterOps is defined at the end of this file
    std::mutex threads_lock;
    std::vector<std::thread::id> thread_ids;
    std::vector<std::string> thread_names;
    // The filesystem's init() error (fuser session.rs 421-427), 0 when init
    // succeeded; read back by Session::new_ after the handshake.
    int init_error = 0;
    // Set once the filesystem's init callback has run (the INIT is answered).
    bool init_done = false;
    std::atomic<uint64_t> unique{0};

    // fuser request.rs 72-98: RootAndOwner admits the owner and root, Owner
    // only the owner, All everybody.
    bool acl_allows(uint32_t uid) const {
        if (acl == SessionACL::RootAndOwner) {
            return uid == owner || uid == 0;
        }
        if (acl == SessionACL::Owner) {
            return uid == owner;
        }
        return true;
    }
    uint64_t next_unique() { return ++unique; }

    // The loop thread's name, fuser's "fuser-<i>" (session.rs 291).
    std::string thread_name() const {
        std::lock_guard<std::mutex> guard(const_cast<std::mutex &>(threads_lock));
        const std::thread::id self = std::this_thread::get_id();
        for (size_t i = 0; i < thread_ids.size(); ++i) {
            if (thread_ids[i] == self) {
                return thread_names[i];
            }
        }
        return std::string("fuse");
    }
    void remember_thread(const std::string &name) {
        std::lock_guard<std::mutex> guard(threads_lock);
        thread_ids.push_back(std::this_thread::get_id());
        thread_names.push_back(name);
    }
};

// fuser: the request header of fuse_req_t. libfuse3 keeps it inside the
// request; fuse_req_ctx() is its accessor. The unique id is libfuse3's private
// sequence, replaced by the session's counter; the overlay reads only uid, gid
// and pid (overlay.rs 4700).
Request request_of(SessionState *st, fuse_req_t req) {
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    const uint64_t unique = st->next_unique();
    if (ctx == nullptr) {
        return Request(unique, 0, 0, 0);
    }
    return Request(unique, static_cast<uint32_t>(ctx->uid), static_cast<uint32_t>(ctx->gid),
                   static_cast<uint32_t>(ctx->pid));
}

// The one entry point of every operation: the ACL check, the Request, the reply
// object, the call. THE REPLY OBJECT OWNS THE EIO: a call that throws before
// answering destroys it and its destructor replies EIO (fuser reply.rs
// 139-149); a call that threw after answering has already sent its answer.
template <class Reply, class Fn>
void dispatch(fuse_req_t req, Fn fn, const RequestScope *scope = nullptr, bool acl_exempt = false) {
    SessionState *st = static_cast<SessionState *>(fuse_req_userdata(req));
    if (st == nullptr || st->filesystem == nullptr) {
        fuse_reply_err(req, EIO);
        return;
    }
    // fuser request.rs 72-97: with an ACL narrower than All, only the operations
    // the kernel may issue without a uid (read, write, fsync, release, forget,
    // readdir, ...) survive a foreign uid; every other one answers EACCES.
    // libfuse3 hands no opcode to the callbacks, so each excludes itself.
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    const uint32_t uid = ctx != nullptr ? static_cast<uint32_t>(ctx->uid) : 0;
    if (!acl_exempt && !st->acl_allows(uid)) {
        fuse_reply_err(req, EACCES);
        return;
    }
    const Request request = request_of(st, req);
    try {
        Reply reply(core_of(req, st->se, scope), scope);
        fn(st, request, std::move(reply));
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// KernelConfig <-> fuse_conn_info (fuser lib.rs 208-392, session.rs 412-473)
// ---------------------------------------------------------------------------


} // namespace
// C++ deviation: libfuse3 names a capability in a different bit than the
// kernel does (fuse_common.h FUSE_CAP_* against linux/fuse.h FUSE_*):
// HANDLE_KILLPRIV 20 vs 19, POSIX_ACL 19 vs 20, HANDLE_KILLPRIV_V2 21 vs 28,
// and PASSTHROUGH 29 vs 37 (the extended block). The InitFlags bits are the
// kernel's (the ABI), so each capability is translated here for
// conn->capable_ext and conn->want_ext. Measured on 7.2: capable_ext =
// 7fbfffdb has PASSTHROUGH at 1 << 29, not at 1 << 37, which is why every
// check of an extended capability said "not supported by kernel". Capabilities
// libfuse3 does not hand out at all cannot be mapped: FUSE_NO_EXPORT_SUPPORT
// (the kernel's 1 << 38, libfuse3's 1 << 30) never appeared in capable_ext, so
// add_capabilities(FUSE_NO_EXPORT_SUPPORT) is refused here, as if the kernel
// lacked it. Not measured whether the kernel then declines nfs filehandles.
uint64_t to_libfuse_caps(uint64_t kernel_bits) {
    struct {
        uint64_t kernel;
        uint64_t libfuse;
    } const map[] = {
        {InitFlags::FUSE_ASYNC_READ_.bits(), FUSE_CAP_ASYNC_READ},
        {InitFlags::FUSE_POSIX_LOCKS_.bits(), FUSE_CAP_POSIX_LOCKS},
        {InitFlags::FUSE_ATOMIC_O_TRUNC_.bits(), FUSE_CAP_ATOMIC_O_TRUNC},
        {InitFlags::FUSE_EXPORT_SUPPORT_.bits(), FUSE_CAP_EXPORT_SUPPORT},
        {InitFlags::FUSE_DONT_MASK_.bits(), FUSE_CAP_DONT_MASK},
        {InitFlags::FUSE_SPLICE_WRITE_.bits(), FUSE_CAP_SPLICE_WRITE},
        {InitFlags::FUSE_SPLICE_MOVE_.bits(), FUSE_CAP_SPLICE_MOVE},
        {InitFlags::FUSE_SPLICE_READ_.bits(), FUSE_CAP_SPLICE_READ},
        {InitFlags::FUSE_FLOCK_LOCKS_.bits(), FUSE_CAP_FLOCK_LOCKS},
        {InitFlags::FUSE_HAS_IOCTL_DIR_.bits(), FUSE_CAP_IOCTL_DIR},
        {InitFlags::FUSE_AUTO_INVAL_DATA_.bits(), FUSE_CAP_AUTO_INVAL_DATA},
        {InitFlags::FUSE_DO_READDIRPLUS_.bits(), FUSE_CAP_READDIRPLUS},
        {InitFlags::FUSE_READDIRPLUS_AUTO_.bits(), FUSE_CAP_READDIRPLUS_AUTO},
        {InitFlags::FUSE_ASYNC_DIO_.bits(), FUSE_CAP_ASYNC_DIO},
        {InitFlags::FUSE_WRITEBACK_CACHE_.bits(), FUSE_CAP_WRITEBACK_CACHE},
        {InitFlags::FUSE_NO_OPEN_SUPPORT_.bits(), FUSE_CAP_NO_OPEN_SUPPORT},
        {InitFlags::FUSE_PARALLEL_DIROPS_.bits(), FUSE_CAP_PARALLEL_DIROPS},
        {InitFlags::FUSE_HANDLE_KILLPRIV_.bits(), FUSE_CAP_HANDLE_KILLPRIV},
        {InitFlags::FUSE_POSIX_ACL_.bits(), FUSE_CAP_POSIX_ACL},
        {InitFlags::FUSE_CACHE_SYMLINKS_.bits(), FUSE_CAP_CACHE_SYMLINKS},
        {InitFlags::FUSE_NO_OPENDIR_SUPPORT_.bits(), FUSE_CAP_NO_OPENDIR_SUPPORT},
        {InitFlags::FUSE_EXPLICIT_INVAL_DATA_.bits(), FUSE_CAP_EXPLICIT_INVAL_DATA},
        {InitFlags::FUSE_SETXATTR_EXT_.bits(), FUSE_CAP_SETXATTR_EXT},
        {InitFlags::FUSE_DIRECT_IO_ALLOW_MMAP_.bits(), FUSE_CAP_DIRECT_IO_ALLOW_MMAP},
        {InitFlags::FUSE_HANDLE_KILLPRIV_V2_.bits(), FUSE_CAP_HANDLE_KILLPRIV_V2},
        {InitFlags::FUSE_PASSTHROUGH_.bits(), FUSE_CAP_PASSTHROUGH},
    };
    uint64_t out = 0;
    for (const auto &pair : map) {
        if ((kernel_bits & pair.kernel) != 0) {
            out |= pair.libfuse;
        }
    }
    // C++ deviation: FUSE_BIG_WRITES has no libfuse3 name and libfuse3 refuses
    // it in want ("unknown connection 'want' flags: 0x00000020", measured
    // again on 3.18 after this file was written), so it is not forwarded; its
    // effect (writes over 4k) is granted by max_write as well.
    return out;
}

// The inverse: the kernel bits of a libfuse3 capability set.
uint64_t from_libfuse_caps(uint64_t libfuse_bits) {
    struct {
        uint64_t kernel;
        uint64_t libfuse;
    } const map[] = {
        {InitFlags::FUSE_ASYNC_READ_.bits(), FUSE_CAP_ASYNC_READ},
        {InitFlags::FUSE_POSIX_LOCKS_.bits(), FUSE_CAP_POSIX_LOCKS},
        {InitFlags::FUSE_ATOMIC_O_TRUNC_.bits(), FUSE_CAP_ATOMIC_O_TRUNC},
        {InitFlags::FUSE_EXPORT_SUPPORT_.bits(), FUSE_CAP_EXPORT_SUPPORT},
        {InitFlags::FUSE_DONT_MASK_.bits(), FUSE_CAP_DONT_MASK},
        {InitFlags::FUSE_SPLICE_WRITE_.bits(), FUSE_CAP_SPLICE_WRITE},
        {InitFlags::FUSE_SPLICE_MOVE_.bits(), FUSE_CAP_SPLICE_MOVE},
        {InitFlags::FUSE_SPLICE_READ_.bits(), FUSE_CAP_SPLICE_READ},
        {InitFlags::FUSE_FLOCK_LOCKS_.bits(), FUSE_CAP_FLOCK_LOCKS},
        {InitFlags::FUSE_HAS_IOCTL_DIR_.bits(), FUSE_CAP_IOCTL_DIR},
        {InitFlags::FUSE_AUTO_INVAL_DATA_.bits(), FUSE_CAP_AUTO_INVAL_DATA},
        {InitFlags::FUSE_DO_READDIRPLUS_.bits(), FUSE_CAP_READDIRPLUS},
        {InitFlags::FUSE_READDIRPLUS_AUTO_.bits(), FUSE_CAP_READDIRPLUS_AUTO},
        {InitFlags::FUSE_ASYNC_DIO_.bits(), FUSE_CAP_ASYNC_DIO},
        {InitFlags::FUSE_WRITEBACK_CACHE_.bits(), FUSE_CAP_WRITEBACK_CACHE},
        {InitFlags::FUSE_NO_OPEN_SUPPORT_.bits(), FUSE_CAP_NO_OPEN_SUPPORT},
        {InitFlags::FUSE_PARALLEL_DIROPS_.bits(), FUSE_CAP_PARALLEL_DIROPS},
        {InitFlags::FUSE_HANDLE_KILLPRIV_.bits(), FUSE_CAP_HANDLE_KILLPRIV},
        {InitFlags::FUSE_POSIX_ACL_.bits(), FUSE_CAP_POSIX_ACL},
        {InitFlags::FUSE_CACHE_SYMLINKS_.bits(), FUSE_CAP_CACHE_SYMLINKS},
        {InitFlags::FUSE_NO_OPENDIR_SUPPORT_.bits(), FUSE_CAP_NO_OPENDIR_SUPPORT},
        {InitFlags::FUSE_EXPLICIT_INVAL_DATA_.bits(), FUSE_CAP_EXPLICIT_INVAL_DATA},
        {InitFlags::FUSE_SETXATTR_EXT_.bits(), FUSE_CAP_SETXATTR_EXT},
        {InitFlags::FUSE_DIRECT_IO_ALLOW_MMAP_.bits(), FUSE_CAP_DIRECT_IO_ALLOW_MMAP},
        {InitFlags::FUSE_HANDLE_KILLPRIV_V2_.bits(), FUSE_CAP_HANDLE_KILLPRIV_V2},
        {InitFlags::FUSE_PASSTHROUGH_.bits(), FUSE_CAP_PASSTHROUGH},
    };
    uint64_t out = 0;
    for (const auto &pair : map) {
        if ((libfuse_bits & pair.libfuse) != 0) {
            out |= pair.kernel;
        }
    }
    // FUSE_BIG_WRITES has no libfuse3 name and arrives as the kernel's bit.
    out |= libfuse_bits & InitFlags::FUSE_BIG_WRITES_.bits();
    return out;
}


namespace {
// The kernel's own capability word, parsed from the FUSE_INIT request by the
// session's handshake (fuse_session.cpp) BEFORE libfuse3 processes it: fuser
// reads struct fuse_init_in.flags | flags2 << 32 itself (request.rs 982-990,
// session.rs 412) and its InitFlags are kernel bits. libfuse3's
// conn->capable/capable_ext speak FUSE_CAP_* numbers and have no name at all
// for BIG_WRITES, MAX_PAGES and the extended bits it does not model, so they
// cannot answer the question. 0 = not captured (no handshake: unit tests).
std::atomic<uint64_t> kernel_init_flags{0};

KernelConfig kernel_config_impl(const struct fuse_conn_info *conn) {
    // fuser session.rs 412: the kernel's capabilities, its max_readahead and
    // the protocol version it reported.
    // Without a handshake (unit tests that build a fuse_conn_info by hand) the
    // libfuse3 set, translated, stands in for the kernel's word.
    const uint64_t raw = kernel_init_flags.load(std::memory_order_acquire);
    const InitFlags capabilities{
        raw != 0 ? raw : from_libfuse_caps(conn->capable_ext)};
    const Version abi{conn->proto_major, conn->proto_minor};
    return KernelConfig(capabilities, conn->max_readahead, abi);
}

// The INIT reply: the flags the filesystem requested, and the limits it set
// (fuser session.rs 429-473). Exported (fuse.hpp): the session applies it too.
} // namespace

void set_kernel_init_flags(uint64_t flags) {
    kernel_init_flags.store(flags, std::memory_order_release);
}

KernelConfig kernel_config_of(const struct fuse_conn_info *conn) { return kernel_config_impl(conn); }

void apply_kernel_config(struct fuse_conn_info *conn, const KernelConfig &cfg) {
    // add_capabilities refuses what the kernel does not offer, so requested is
    // a subset of the kernel's capabilities.
    //
    // fuser writes the whole set into want_ext (session.rs 469); libfuse3 turns
    // want_ext into fuse_init_out.flags, for the capabilities it names itself
    // (3.18.2 fuse_lowlevel.c _do_init). An unnamed bit is refused
    // (want_flags_valid: want & ~capable_ext -> EPROTO; measured: BIG_WRITES in
    // want -> "unknown connection 'want' flags: 0x20", no mount).
    //
    // fuser's reply still differs in four fields, each traced in that same
    // function to a libfuse3 decision no conn-> field can override:
    //   minor 45 vs 40: outarg.minor = FUSE_KERNEL_MINOR_VERSION, libfuse3's
    //     compiled-in 45; fuser answers with its own 40.
    //   flags & 0x380 (SPLICE_WRITE/MOVE/READ): set from se->op.write_buf and
    //     se->io->splice_* (LL_SET_DEFAULT) at the top of _do_init, before
    //     init() runs; our table has neither.
    //   max_write 1 MiB vs 16 MiB and max_pages 256 vs 4096: _do_init does
    //     max_write = MIN(conn->max_write, bufsize - FUSE_BUFFER_HEADER_SIZE)
    //     with bufsize still the 1 MiB default, because buf_reallocable is
    //     only set by fuse_session_receive_buf_internal (not exported) and by
    //     the kernel's own FUSE_MAX_PAGES request flag; max_pages follows
    //     max_write.
    conn->want_ext = to_libfuse_caps(cfg.requested().bits());
    conn->max_readahead = cfg.max_readahead();
    conn->max_write = cfg.max_write();
    conn->max_background = cfg.max_background();
    conn->congestion_threshold = cfg.congestion_threshold();
    const int64_t gran =
        std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.time_gran()).count();
    conn->time_gran = static_cast<uint32_t>(gran > 0 ? gran : 1);
    // libfuse3 sends max_stack_depth + 1 ("outarg.max_stack_depth includes the
    // fuse stack layer, so it is one more than max_backing_stack_depth"): with
    // 2 the kernel received 3 and refused passthrough (> FILESYSTEM_MAX_STACK_DEPTH
    // 2), so BACKING_OPEN answered EPERM even as uid 0. fuser sends 2.
    conn->max_backing_stack_depth =
        cfg.max_stack_depth() > 0 ? cfg.max_stack_depth() - 1 : 0;
}

static const char *init_flag_name(uint64_t bit) {
    switch (bit) {
    case 0: return "FUSE_ASYNC_READ";
    case 1: return "FUSE_POSIX_LOCKS";
    case 2: return "FUSE_FILE_OPS";
    case 3: return "FUSE_ATOMIC_O_TRUNC";
    case 4: return "FUSE_EXPORT_SUPPORT";
    case 5: return "FUSE_BIG_WRITES";
    case 6: return "FUSE_DONT_MASK";
    case 7: return "FUSE_SPLICE_WRITE";
    case 8: return "FUSE_SPLICE_MOVE";
    case 9: return "FUSE_SPLICE_READ";
    case 10: return "FUSE_FLOCK_LOCKS";
    case 11: return "FUSE_HAS_IOCTL_DIR";
    case 12: return "FUSE_AUTO_INVAL_DATA";
    case 13: return "FUSE_DO_READDIRPLUS";
    case 14: return "FUSE_READDIRPLUS_AUTO";
    case 15: return "FUSE_ASYNC_DIO";
    case 16: return "FUSE_WRITEBACK_CACHE";
    case 17: return "FUSE_NO_OPEN_SUPPORT";
    case 18: return "FUSE_PARALLEL_DIROPS";
    case 19: return "FUSE_HANDLE_KILLPRIV";
    case 20: return "FUSE_POSIX_ACL";
    case 21: return "FUSE_ABORT_ERROR";
    case 22: return "FUSE_MAX_PAGES";
    case 23: return "FUSE_CACHE_SYMLINKS";
    case 24: return "FUSE_NO_OPENDIR_SUPPORT";
    case 25: return "FUSE_EXPLICIT_INVAL_DATA";
    case 26: return "FUSE_MAP_ALIGNMENT";
    case 27: return "FUSE_SUBMOUNTS";
    case 28: return "FUSE_HANDLE_KILLPRIV_V2";
    case 29: return "FUSE_SETXATTR_EXT";
    case 30: return "FUSE_INIT_EXT";
    case 31: return "FUSE_INIT_RESERVED";
    case 32: return "FUSE_SECURITY_CTX";
    case 33: return "FUSE_HAS_INODE_DAX";
    case 34: return "FUSE_CREATE_SUPP_GROUP";
    case 35: return "FUSE_HAS_EXPIRE_ONLY";
    case 36: return "FUSE_DIRECT_IO_ALLOW_MMAP";
    case 37: return "FUSE_PASSTHROUGH";
    case 38: return "FUSE_NO_EXPORT_SUPPORT";
    case 39: return "FUSE_HAS_RESEND";
    case 40: return "FUSE_ALLOW_IDMAP";
    case 41: return "FUSE_OVER_IO_URING";
    case 42: return "FUSE_REQUEST_TIMEOUT";
    default: return nullptr;
    }
}

static bool init_flag_known(uint64_t bit) { return init_flag_name(bit) != nullptr; }

// fuser session.rs 433-457: one debug record per capability of the INIT, with
// fuser's words, after the reply was built.
void log_capabilities(InitFlags supported, InitFlags requested) {
    for (unsigned bit = 0; bit < 64; ++bit) {
        const uint64_t one = 1ULL << bit;
        if (one == InitFlags::FUSE_INIT_EXT_.bits()) {
            continue;
        }
        const bool kernel_supports = supported.contains(InitFlags(one));
        const bool we_requested = requested.contains(InitFlags(one));
        const std::string name =
            init_flag_known(bit) ? std::string(init_flag_name(bit)) : "(1 << " + std::to_string(bit) + ")";
        if (we_requested && kernel_supports) {
            LOG_DEBUG("capability {} enabled", name);
        } else if (we_requested) {
            LOG_DEBUG("capability {} not supported by kernel", name);
        } else if (kernel_supports) {
            LOG_DEBUG("capability {} not requested by client", name);
        } else if (init_flag_known(bit)) {
            LOG_DEBUG("capability {} not supported nor requested", name);
        }
    }
}

namespace {

} // namespace

namespace {

// The fuse_lowlevel_ops of the session: one table, every callback below.
struct AdapterOps {
    struct fuse_lowlevel_ops ops;
    AdapterOps() {
        std::memset(&ops, 0, sizeof(ops));
        ops.init = cb_init;
        ops.destroy = cb_destroy;
        ops.lookup = cb_lookup;
        ops.forget = cb_forget;
        ops.getattr = cb_getattr;
        ops.setattr = cb_setattr;
        ops.readlink = cb_readlink;
        ops.mknod = cb_mknod;
        ops.mkdir = cb_mkdir;
        ops.unlink = cb_unlink;
        ops.rmdir = cb_rmdir;
        ops.symlink = cb_symlink;
        ops.rename = cb_rename;
        ops.link = cb_link;
        ops.open = cb_open;
        ops.read = cb_read;
        ops.write = cb_write;
        ops.flush = cb_flush;
        ops.release = cb_release;
        ops.fsync = cb_fsync;
        ops.opendir = cb_opendir;
        ops.readdir = cb_readdir;
        ops.releasedir = cb_releasedir;
        ops.fsyncdir = cb_fsyncdir;
        ops.statfs = cb_statfs;
        ops.setxattr = cb_setxattr;
        ops.getxattr = cb_getxattr;
        ops.listxattr = cb_listxattr;
        ops.removexattr = cb_removexattr;
        ops.access = cb_access;
        ops.create = cb_create;
        ops.getlk = cb_getlk;
        ops.setlk = cb_setlk;
        ops.bmap = cb_bmap;
        ops.ioctl = cb_ioctl;
        ops.poll = cb_poll;
        ops.forget_multi = cb_forget_multi;
        ops.fallocate = cb_fallocate;
        ops.readdirplus = cb_readdirplus;
        ops.copy_file_range = cb_copy_file_range;
        ops.lseek = cb_lseek;
    }
};

// ---------------------------------------------------------------------------
// The callbacks of fuse_lowlevel_ops (fuser request.rs 106-548)
// ---------------------------------------------------------------------------

// --operations without a reply object--

void cb_init(void *userdata, struct fuse_conn_info *conn) {
    SessionState *st = static_cast<SessionState *>(userdata);
    if (st == nullptr || st->filesystem == nullptr) {
        return;
    }
    try {
        Request request(0, 0, 0, 0);
        KernelConfig cfg = kernel_config_impl(conn);
        const std::expected<void, int> res = st->filesystem->init(request, cfg);
        ::ovl::fuse::apply_kernel_config(conn, cfg);
        log_capabilities(cfg.capabilities(), cfg.requested());
        st->init_done = true;
        // fuser session.rs 421-427: an init error is the INIT reply's errno and
        // the session ends; run_impl and Session::new_ read it back through
        // adapter_init_error and fail the way fuser's new() does.
        if (!res.has_value()) {
            st->init_error = res.error() > 0 ? res.error() : EIO;
            ::fuse_session_exit(st->se);
        }
    } catch (...) {
    }
}

void cb_destroy(void *userdata) {
    SessionState *st = static_cast<SessionState *>(userdata);
    if (st == nullptr || st->filesystem == nullptr) {
        return;
    }
    try {
        st->filesystem->destroy();
    } catch (...) {
    }
}

void cb_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup) {
    SessionState *st = static_cast<SessionState *>(fuse_req_userdata(req));
    // fuser forget has no reply (request.rs 130-132): libfuse3 wants none.
    if (st != nullptr && st->filesystem != nullptr) {
        try {
            st->filesystem->forget(request_of(st, req), INodeNo(ino), nlookup);
        } catch (...) {
        }
    }
    fuse_reply_none(req);
}

void cb_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data *forgets) {
    SessionState *st = static_cast<SessionState *>(fuse_req_userdata(req));
    if (st != nullptr && st->filesystem != nullptr) {
        try {
            const Request r = request_of(st, req);
            for (size_t i = 0; i < count; ++i) {
                // fuser batch_forget falls back to forget per node (lib.rs 430)
                st->filesystem->forget(r, INodeNo(forgets[i].ino), forgets[i].nlookup);
            }
        } catch (...) {
        }
    }
    fuse_reply_none(req);
}

// --operations with a reply object--

void cb_lookup(fuse_req_t req, fuse_ino_t parent, const char *name) {
    dispatch<ReplyEntry>(req, [&](SessionState *st, const Request &r, ReplyEntry reply) {
        st->filesystem->lookup(r, INodeNo(parent), std::string_view(name), std::move(reply));
    });
}

void cb_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyAttr>(req, [&](SessionState *st, const Request &r, ReplyAttr reply) {
        std::optional<FileHandle> fh;
        if (fi != nullptr) {
            fh = FileHandle(fi->fh);
        }
        st->filesystem->getattr(r, INodeNo(ino), fh, std::move(reply));
    });
}

// setattr: the attributes to set are the FUSE_SET_ATTR_* bits of to_set
// (fuse_lowlevel.h); fuser maps the same fields from fuse_setattr_in.
struct SetAttrArgs {
    std::optional<uint32_t> mode;
    std::optional<uint32_t> uid;
    std::optional<uint32_t> gid;
    std::optional<uint64_t> size;
    std::optional<TimeOrNow> atime;
    std::optional<TimeOrNow> mtime;
    std::optional<std::chrono::system_clock::time_point> ctime;
    std::optional<FileHandle> fh;
};

std::optional<TimeOrNow> time_or_now(const struct timespec &ts, bool set, bool now) {
    if (now) {
        return TimeOrNow::Now;
    }
    if (set) {
        return TimeOrNow{TimeOrNow::SpecificTime, time_point_of(ts)};
    }
    return std::nullopt;
}

SetAttrArgs set_attr_args(const struct stat *attr, int to_set, struct fuse_file_info *fi) {
    SetAttrArgs a;
    if ((to_set & FUSE_SET_ATTR_MODE) != 0) {
        a.mode = static_cast<uint32_t>(attr->st_mode & 07777);
    }
    if ((to_set & FUSE_SET_ATTR_UID) != 0) {
        a.uid = static_cast<uint32_t>(attr->st_uid);
    }
    if ((to_set & FUSE_SET_ATTR_GID) != 0) {
        a.gid = static_cast<uint32_t>(attr->st_gid);
    }
    if ((to_set & FUSE_SET_ATTR_SIZE) != 0) {
        a.size = static_cast<uint64_t>(attr->st_size);
    }
    a.atime = time_or_now(attr->st_atim, (to_set & FUSE_SET_ATTR_ATIME) != 0,
                          (to_set & FUSE_SET_ATTR_ATIME_NOW) != 0);
    a.mtime = time_or_now(attr->st_mtim, (to_set & FUSE_SET_ATTR_MTIME) != 0,
                          (to_set & FUSE_SET_ATTR_MTIME_NOW) != 0);
    if ((to_set & FUSE_SET_ATTR_CTIME) != 0) {
        a.ctime = time_point_of(attr->st_ctim);
    }
    if (fi != nullptr && (to_set & FUSE_SET_ATTR_FILE) != 0) {
        a.fh = FileHandle(fi->fh);
    }
    return a;
}

void cb_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
                struct fuse_file_info *fi) {
    dispatch<ReplyAttr>(req, [&](SessionState *st, const Request &r, ReplyAttr reply) {
        SetAttrArgs a = set_attr_args(attr, to_set, fi);
        st->filesystem->setattr(r, INodeNo(ino), a.mode, a.uid, a.gid, a.size, a.atime, a.mtime,
                                a.ctime, a.fh, std::nullopt, std::nullopt, std::nullopt,
                                std::nullopt, std::move(reply));
    });
}

void cb_readlink(fuse_req_t req, fuse_ino_t ino) {
    dispatch<ReplyData>(req, [&](SessionState *st, const Request &r, ReplyData reply) {
        st->filesystem->readlink(r, INodeNo(ino), std::move(reply));
    });
}

void cb_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, dev_t rdev) {
    const uint32_t umask = umask_of(req);
    dispatch<ReplyEntry>(req, [&](SessionState *st, const Request &r, ReplyEntry reply) {
        st->filesystem->mknod(r, INodeNo(parent), std::string_view(name),
                              static_cast<uint32_t>(mode), umask, static_cast<uint32_t>(rdev),
                              std::move(reply));
    });
}

void cb_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode) {
    const uint32_t umask = umask_of(req);
    dispatch<ReplyEntry>(req, [&](SessionState *st, const Request &r, ReplyEntry reply) {
        st->filesystem->mkdir(r, INodeNo(parent), std::string_view(name),
                              static_cast<uint32_t>(mode), umask, std::move(reply));
    });
}

void cb_unlink(fuse_req_t req, fuse_ino_t parent, const char *name) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->unlink(r, INodeNo(parent), std::string_view(name), std::move(reply));
    });
}

void cb_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->rmdir(r, INodeNo(parent), std::string_view(name), std::move(reply));
    });
}

void cb_symlink(fuse_req_t req, const char *link, fuse_ino_t parent, const char *name) {
    dispatch<ReplyEntry>(req, [&](SessionState *st, const Request &r, ReplyEntry reply) {
        // fuser: symlink(parent, link_name, target); libfuse: (link, parent, name)
        st->filesystem->symlink(r, INodeNo(parent), std::string_view(name), std::string_view(link),
                                std::move(reply));
    });
}

void cb_rename(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t newparent,
               const char *newname, unsigned int flags) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->rename(r, INodeNo(parent), std::string_view(name), INodeNo(newparent),
                               std::string_view(newname), RenameFlags(flags), std::move(reply));
    });
}

void cb_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char *newname) {
    dispatch<ReplyEntry>(req, [&](SessionState *st, const Request &r, ReplyEntry reply) {
        st->filesystem->link(r, INodeNo(ino), INodeNo(newparent), std::string_view(newname),
                             std::move(reply));
    });
}

void cb_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyOpen>(req, [&](SessionState *st, const Request &r, ReplyOpen reply) {
        st->filesystem->open(r, INodeNo(ino), OpenFlags(fi->flags), std::move(reply));
    });
}

void cb_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi) {
    dispatch<ReplyData>(
        req,
        [&](SessionState *st, const Request &r, ReplyData reply) {
            st->filesystem->read(r, INodeNo(ino), FileHandle(fi->fh), static_cast<uint64_t>(off),
                                 static_cast<uint32_t>(size), OpenFlags(fi->flags),
                                 lock_owner_of(fi), std::move(reply));
        },
        nullptr, true);
}

void cb_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size, off_t off,
              struct fuse_file_info *fi) {
    dispatch<ReplyWrite>(
        req,
        [&](SessionState *st, const Request &r, ReplyWrite reply) {
            // fuser ll/request.rs write_flags: FUSE_WRITE_CACHE is fi->writepage.
            WriteFlags write_flags{};
            if (fi->writepage != 0) {
                write_flags |= WriteFlags::FUSE_WRITE_CACHE;
            }
            st->filesystem->write(r, INodeNo(ino), FileHandle(fi->fh), static_cast<uint64_t>(off),
                                  buf, size, write_flags, OpenFlags(fi->flags), lock_owner_of(fi),
                                  std::move(reply));
        },
        nullptr, true);
}

void cb_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->flush(r, INodeNo(ino), FileHandle(fi->fh), LockOwner(fi->lock_owner),
                              std::move(reply));
    });
}

void cb_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(
        req,
        [&](SessionState *st, const Request &r, ReplyEmpty reply) {
            st->filesystem->release(r, INodeNo(ino), FileHandle(fi->fh), OpenFlags(fi->flags),
                                    lock_owner_of(fi), fi->flush != 0, std::move(reply));
        },
        nullptr, true);
}

void cb_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(
        req,
        [&](SessionState *st, const Request &r, ReplyEmpty reply) {
            st->filesystem->fsync(r, INodeNo(ino), FileHandle(fi->fh), datasync != 0,
                                  std::move(reply));
        },
        nullptr, true);
}

void cb_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyOpen>(req, [&](SessionState *st, const Request &r, ReplyOpen reply) {
        st->filesystem->opendir(r, INodeNo(ino), OpenFlags(fi->flags), std::move(reply));
    });
}

void cb_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi) {
    const RequestScope scope{size};
    dispatch<ReplyDirectory>(
        req,
        [&](SessionState *st, const Request &r, ReplyDirectory reply) {
            st->filesystem->readdir(r, INodeNo(ino), FileHandle(fi->fh), static_cast<uint64_t>(off),
                                    std::move(reply));
        },
        &scope, true);
}

void cb_readdirplus(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                    struct fuse_file_info *fi) {
    const RequestScope scope{size};
    dispatch<ReplyDirectoryPlus>(
        req,
        [&](SessionState *st, const Request &r, ReplyDirectoryPlus reply) {
            st->filesystem->readdirplus(r, INodeNo(ino), FileHandle(fi->fh),
                                        static_cast<uint64_t>(off), std::move(reply));
        },
        &scope, true);
}

void cb_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(
        req,
        [&](SessionState *st, const Request &r, ReplyEmpty reply) {
            st->filesystem->releasedir(r, INodeNo(ino), FileHandle(fi->fh), OpenFlags(fi->flags),
                                       std::move(reply));
        },
        nullptr, true);
}

void cb_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(
        req,
        [&](SessionState *st, const Request &r, ReplyEmpty reply) {
            st->filesystem->fsyncdir(r, INodeNo(ino), FileHandle(fi->fh), datasync != 0,
                                     std::move(reply));
        },
        nullptr, true);
}

void cb_statfs(fuse_req_t req, fuse_ino_t ino) {
    dispatch<ReplyStatfs>(req, [&](SessionState *st, const Request &r, ReplyStatfs reply) {
        st->filesystem->statfs(r, INodeNo(ino), std::move(reply));
    });
}

void cb_setxattr(fuse_req_t req, fuse_ino_t ino, const char *name, const char *value, size_t size,
                 int flags) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        // fuser: position is 0 on Linux (the ABI has no position field)
        st->filesystem->setxattr(r, INodeNo(ino), std::string_view(name), value, size, flags, 0,
                                 std::move(reply));
    });
}

void cb_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name, size_t size) {
    dispatch<ReplyXattr>(req, [&](SessionState *st, const Request &r, ReplyXattr reply) {
        st->filesystem->getxattr(r, INodeNo(ino), std::string_view(name),
                                 static_cast<uint32_t>(size), std::move(reply));
    });
}

void cb_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size) {
    dispatch<ReplyXattr>(req, [&](SessionState *st, const Request &r, ReplyXattr reply) {
        st->filesystem->listxattr(r, INodeNo(ino), static_cast<uint32_t>(size), std::move(reply));
    });
}

void cb_removexattr(fuse_req_t req, fuse_ino_t ino, const char *name) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->removexattr(r, INodeNo(ino), std::string_view(name), std::move(reply));
    });
}

void cb_access(fuse_req_t req, fuse_ino_t ino, int mask) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->access(r, INodeNo(ino), AccessFlags(static_cast<uint32_t>(mask)),
                               std::move(reply));
    });
}

void cb_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
               struct fuse_file_info *fi) {
    const uint32_t umask = umask_of(req);
    dispatch<ReplyCreate>(req, [&](SessionState *st, const Request &r, ReplyCreate reply) {
        st->filesystem->create(r, INodeNo(parent), std::string_view(name),
                               static_cast<uint32_t>(mode), umask, fi->flags, std::move(reply));
    });
}

void cb_fallocate(fuse_req_t req, fuse_ino_t ino, int mode, off_t offset, off_t length,
                  struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->fallocate(r, INodeNo(ino), FileHandle(fi->fh),
                                  static_cast<uint64_t>(offset), static_cast<uint64_t>(length),
                                  mode, std::move(reply));
    });
}

void cb_lseek(fuse_req_t req, fuse_ino_t ino, off_t off, int whence, struct fuse_file_info *fi) {
    dispatch<ReplyLseek>(req, [&](SessionState *st, const Request &r, ReplyLseek reply) {
        st->filesystem->lseek(r, INodeNo(ino), FileHandle(fi->fh), static_cast<int64_t>(off),
                              whence, std::move(reply));
    });
}

void cb_copy_file_range(fuse_req_t req, fuse_ino_t ino_in, off_t off_in,
                        struct fuse_file_info *fi_in, fuse_ino_t ino_out, off_t off_out,
                        struct fuse_file_info *fi_out, size_t len, int flags) {
    dispatch<ReplyWrite>(req, [&](SessionState *st, const Request &r, ReplyWrite reply) {
        st->filesystem->copy_file_range(
            r, INodeNo(ino_in), FileHandle(fi_in->fh), static_cast<uint64_t>(off_in),
            INodeNo(ino_out), FileHandle(fi_out->fh), static_cast<uint64_t>(off_out), len,
            CopyFileRangeFlags(static_cast<uint64_t>(flags)), std::move(reply));
    });
}

void cb_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void *arg,
              struct fuse_file_info *fi, unsigned flags, const void *in_buf, size_t in_bufsz,
              size_t out_bufsz) {
    (void)arg; // the request's in/out buffers are in_buf and out_bufsz
    // fuser request.rs 425-439: an unrestricted ioctl is ENOSYS before the
    // filesystem is called.
    if ((flags & IoctlFlags::FUSE_IOCTL_UNRESTRICTED_.bits()) != 0) {
        fuse_reply_err(req, ENOSYS);
        return;
    }
    dispatch<ReplyIoctl>(req, [&](SessionState *st, const Request &r, ReplyIoctl reply) {
        st->filesystem->ioctl(r, INodeNo(ino), FileHandle(fi->fh), IoctlFlags(flags), cmd, in_buf,
                              in_bufsz, static_cast<uint32_t>(out_bufsz), std::move(reply));
    });
}

// fuser lib.rs: the operations the overlay does not implement (getlk, setlk,
// bmap, poll) reply ENOSYS from the trait default.
void cb_getlk(fuse_req_t req, fuse_ino_t /*ino*/, struct fuse_file_info * /*fi*/,
              struct flock * /*lock*/) {
    fuse_reply_err(req, ENOSYS);
}

void cb_setlk(fuse_req_t req, fuse_ino_t /*ino*/, struct fuse_file_info * /*fi*/,
              struct flock * /*lock*/, int /*sleep*/) {
    fuse_reply_err(req, ENOSYS);
}

void cb_bmap(fuse_req_t req, fuse_ino_t /*ino*/, size_t /*blocksize*/, uint64_t /*idx*/) {
    fuse_reply_err(req, ENOSYS);
}

void cb_poll(fuse_req_t req, fuse_ino_t /*ino*/, struct fuse_file_info * /*fi*/,
             struct fuse_pollhandle * /*ph*/) {
    fuse_reply_err(req, ENOSYS);
}

} // namespace

std::expected<void, Errno> Notifier::inval_entry(INodeNo parent, std::string_view name) const {
    if (se_ == nullptr) {
        return std::unexpected(Errno::ENODEV_);
    }
    const std::string n(name);
    const int res = fuse_lowlevel_notify_inval_entry(se_, static_cast<fuse_ino_t>(parent.v),
                                                     n.c_str(), n.size());
    if (res == -ENOENT || res == 0) {
        return {};
    }
    return std::unexpected(Errno::from_i32(-res));
}

// ---------------------------------------------------------------------------
// KernelConfig (fuser lib.rs 208-392): same arithmetic and same errors
// ---------------------------------------------------------------------------

KernelConfig::KernelConfig(InitFlags capabilities, uint32_t max_readahead, Version kernel_abi)
    : capabilities_(capabilities), requested_(default_init_flags(capabilities)),
      max_readahead_(max_readahead), max_max_readahead_(max_readahead), max_background_(16),
      max_write_(MAX_WRITE_SIZE_VALUE), time_gran_(std::chrono::nanoseconds(1)),
      max_stack_depth_(0), kernel_abi_(kernel_abi) {}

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
            // value is not a power of ten: power_of_10 < value < 10 * it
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
    if (value > MAX_WRITE_SIZE_VALUE) {
        return std::unexpected(MAX_WRITE_SIZE_VALUE);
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

// ---------------------------------------------------------------------------
// Mount options (fuser mnt/mount_options.rs)
// ---------------------------------------------------------------------------

std::string MountOption::to_string() const {
    switch (kind_) {
    case Kind::FSName:
        return "fsname=" + value_;
    case Kind::Subtype:
        return "subtype=" + value_;
    case Kind::CUSTOM:
        return value_;
    case Kind::AutoUnmount:
        return "auto_unmount";
    case Kind::DefaultPermissions:
        return "default_permissions";
    case Kind::Dev:
        return "dev";
    case Kind::NoDev:
        return "nodev";
    case Kind::Suid:
        return "suid";
    case Kind::NoSuid:
        return "nosuid";
    case Kind::RO:
        return "ro";
    case Kind::RW:
        return "rw";
    case Kind::Exec:
        return "exec";
    case Kind::NoExec:
        return "noexec";
    case Kind::Atime:
        return "atime";
    case Kind::NoAtime:
        return "noatime";
    case Kind::DirSync:
        return "dirsync";
    case Kind::Sync:
        return "sync";
    case Kind::Async:
        return "async";
    }
    return {};
}

// ---------------------------------------------------------------------------
// Filesystem defaults (fuser lib.rs 394-1043): an operation a filesystem does
// not override warns and answers ENOSYS, except open/opendir (an empty open),
// release/releasedir (ok), forget (nothing) and statfs (zeros).
// ---------------------------------------------------------------------------

std::expected<void, int> Filesystem::init(const Request & /*req*/, KernelConfig & /*config*/) {
    return {};
}

void Filesystem::destroy() {}

void Filesystem::forget(const Request & /*req*/, INodeNo /*ino*/, uint64_t /*nlookup*/) {}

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

void Filesystem::lookup(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                        ReplyEntry reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::getattr(const Request & /*req*/, INodeNo /*ino*/, std::optional<FileHandle> /*fh*/,
                         ReplyAttr reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::setattr(const Request & /*req*/, INodeNo /*ino*/, std::optional<uint32_t> /*mode*/,
                         std::optional<uint32_t> /*uid*/, std::optional<uint32_t> /*gid*/,
                         std::optional<uint64_t> /*size*/, std::optional<TimeOrNow> /*atime*/,
                         std::optional<TimeOrNow> /*mtime*/,
                         std::optional<std::chrono::system_clock::time_point> /*ctime*/,
                         std::optional<FileHandle> /*fh*/,
                         std::optional<std::chrono::system_clock::time_point> /*crtime*/,
                         std::optional<std::chrono::system_clock::time_point> /*chgtime*/,
                         std::optional<std::chrono::system_clock::time_point> /*bkuptime*/,
                         std::optional<BsdFileFlags> /*flags*/, ReplyAttr reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::readlink(const Request & /*req*/, INodeNo /*ino*/, ReplyData reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::mknod(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                       uint32_t /*mode*/, uint32_t /*umask*/, uint32_t /*rdev*/, ReplyEntry reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::mkdir(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                       uint32_t /*mode*/, uint32_t /*umask*/, ReplyEntry reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::unlink(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                        ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::rmdir(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                       ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::symlink(const Request & /*req*/, INodeNo /*parent*/,
                         std::string_view /*link_name*/, std::string_view /*target*/,
                         ReplyEntry reply) {
    // fuser lib.rs 533: symlink's default is EPERM, not ENOSYS.
    reply.error(Errno::EPERM_);
}

void Filesystem::rename(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                        INodeNo /*newparent*/, std::string_view /*newname*/, RenameFlags /*flags*/,
                        ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::link(const Request & /*req*/, INodeNo /*ino*/, INodeNo /*newparent*/,
                      std::string_view /*newname*/, ReplyEntry reply) {
    // fuser lib.rs 566: link's default is EPERM.
    reply.error(Errno::EPERM_);
}

void Filesystem::read(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                      uint64_t /*offset*/, uint32_t /*size*/, OpenFlags /*flags*/,
                      std::optional<LockOwner> /*lock_owner*/, ReplyData reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::write(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                       uint64_t /*offset*/, const void * /*data*/, size_t /*data_len*/,
                       WriteFlags /*write_flags*/, OpenFlags /*flags*/,
                       std::optional<LockOwner> /*lock_owner*/, ReplyWrite reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::flush(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                       LockOwner /*lock_owner*/, ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::fsync(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                       bool /*datasync*/, ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::readdir(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                         uint64_t /*offset*/, ReplyDirectory reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::readdirplus(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                             uint64_t /*offset*/, ReplyDirectoryPlus reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::fsyncdir(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                          bool /*datasync*/, ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::setxattr(const Request & /*req*/, INodeNo /*ino*/, std::string_view /*name*/,
                          const void * /*value*/, size_t /*value_len*/, int32_t /*flags*/,
                          uint32_t /*position*/, ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::getxattr(const Request & /*req*/, INodeNo /*ino*/, std::string_view /*name*/,
                          uint32_t /*size*/, ReplyXattr reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::listxattr(const Request & /*req*/, INodeNo /*ino*/, uint32_t /*size*/,
                           ReplyXattr reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::removexattr(const Request & /*req*/, INodeNo /*ino*/, std::string_view /*name*/,
                             ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::access(const Request & /*req*/, INodeNo /*ino*/, AccessFlags /*mask*/,
                        ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::create(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                        uint32_t /*mode*/, uint32_t /*umask*/, int32_t /*flags*/,
                        ReplyCreate reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::ioctl(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                       IoctlFlags /*flags*/, uint32_t /*cmd*/, const void * /*in_data*/,
                       size_t /*in_data_len*/, uint32_t /*out_size*/, ReplyIoctl reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::fallocate(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                           uint64_t /*offset*/, uint64_t /*length*/, int32_t /*mode*/,
                           ReplyEmpty reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::lseek(const Request & /*req*/, INodeNo /*ino*/, FileHandle /*fh*/,
                       int64_t /*offset*/, int32_t /*whence*/, ReplyLseek reply) {
    reply.error(Errno::ENOSYS_);
}

void Filesystem::copy_file_range(const Request & /*req*/, INodeNo /*ino_in*/, FileHandle /*fh_in*/,
                                 uint64_t /*offset_in*/, INodeNo /*ino_out*/, FileHandle /*fh_out*/,
                                 uint64_t /*offset_out*/, uint64_t /*len*/,
                                 CopyFileRangeFlags /*flags*/, ReplyWrite reply) {
    reply.error(Errno::ENOSYS_);
}

// ---------------------------------------------------------------------------
// Notifier (fuser notify.rs)
// ---------------------------------------------------------------------------

std::expected<void, Errno> Notifier::inval_inode(INodeNo ino, int64_t offset, int64_t len) const {
    if (se_ == nullptr) {
        return std::unexpected(Errno::ENODEV_);
    }
    const int res =
        fuse_lowlevel_notify_inval_inode(se_, static_cast<fuse_ino_t>(ino.v), offset, len);
    // fuser's send_inval: ENOENT is harmless for an invalidation (notify.rs
    // 108-116).
    if (res == -ENOENT || res == 0) {
        return {};
    }
    return std::unexpected(Errno::from_i32(-res));
}

// fuser: the adapter state of one session, kept alive by the Session.
std::shared_ptr<void> adapter_state_new(Filesystem *fs, SessionACL acl) {
    auto st = std::make_shared<SessionState>();
    st->filesystem = fs;
    st->acl = acl;
    st->owner = static_cast<uint32_t>(::geteuid());
    st->ops = std::make_shared<AdapterOps>();
    return st;
}

const void *adapter_lowlevel_ops(const void *state) {
    const auto *st = static_cast<const SessionState *>(state);
    return st != nullptr && st->ops ? static_cast<const void *>(&st->ops->ops) : nullptr;
}

size_t adapter_lowlevel_ops_size() { return sizeof(struct fuse_lowlevel_ops); }

bool adapter_init_done(const void *state) {
    return static_cast<const SessionState *>(state)->init_done;
}

int adapter_init_error(const void *state) {
    return static_cast<const SessionState *>(state)->init_error;
}

void adapter_session_set(void *state, struct fuse_session *se) {
    static_cast<SessionState *>(state)->se = se;
}

// fuser check_option_conflicts (mnt/mount_options.rs 101-118) and its
// conflicts_with pairs: the options that contradict each other.
std::expected<void, std::string> check_option_conflicts(const Config &config) {
    for (const MountOption &option : config.mount_options) {
        MountOption::Kind opposite = MountOption::Kind::CUSTOM;
        bool paired = true;
        switch (option.kind()) {
        case MountOption::Kind::Dev:
            opposite = MountOption::Kind::NoDev;
            break;
        case MountOption::Kind::NoDev:
            opposite = MountOption::Kind::Dev;
            break;
        case MountOption::Kind::Suid:
            opposite = MountOption::Kind::NoSuid;
            break;
        case MountOption::Kind::NoSuid:
            opposite = MountOption::Kind::Suid;
            break;
        case MountOption::Kind::RO:
            opposite = MountOption::Kind::RW;
            break;
        case MountOption::Kind::RW:
            opposite = MountOption::Kind::RO;
            break;
        case MountOption::Kind::Exec:
            opposite = MountOption::Kind::NoExec;
            break;
        case MountOption::Kind::NoExec:
            opposite = MountOption::Kind::Exec;
            break;
        case MountOption::Kind::Atime:
            opposite = MountOption::Kind::NoAtime;
            break;
        case MountOption::Kind::NoAtime:
            opposite = MountOption::Kind::Atime;
            break;
        case MountOption::Kind::Sync:
            opposite = MountOption::Kind::Async;
            break;
        case MountOption::Kind::Async:
            opposite = MountOption::Kind::Sync;
            break;
        default:
            paired = false;
            break;
        }
        if (!paired) {
            continue;
        }
        for (const MountOption &other : config.mount_options) {
            if (other.kind() == opposite) {
                return std::unexpected(std::string("Conflicting mount options found: [") +
                                       option.to_string() + "], [" + other.to_string() + "]");
            }
        }
    }
    return {};
}

// The fuser constants outside the namespace (non-inline, so that their
// symbols are not uniqued/internal and serve the other translation units).
const Errno Errno::EPERM_{EPERM};
const Errno Errno::ENOENT_{ENOENT};
const Errno Errno::ESRCH_{ESRCH};
const Errno Errno::EINTR_{EINTR};
const Errno Errno::EIO_{EIO};
const Errno Errno::ENXIO_{ENXIO};
const Errno Errno::E2BIG_{E2BIG};
const Errno Errno::ENOEXEC_{ENOEXEC};
const Errno Errno::EBADF_{EBADF};
const Errno Errno::ECHILD_{ECHILD};
const Errno Errno::EAGAIN_{EAGAIN};
const Errno Errno::ENOMEM_{ENOMEM};
const Errno Errno::EACCES_{EACCES};
const Errno Errno::EFAULT_{EFAULT};
const Errno Errno::ENOTBLK_{ENOTBLK};
const Errno Errno::EBUSY_{EBUSY};
const Errno Errno::EEXIST_{EEXIST};
const Errno Errno::EXDEV_{EXDEV};
const Errno Errno::ENODEV_{ENODEV};
const Errno Errno::ENOTDIR_{ENOTDIR};
const Errno Errno::EISDIR_{EISDIR};
const Errno Errno::EINVAL_{EINVAL};
const Errno Errno::ENFILE_{ENFILE};
const Errno Errno::EMFILE_{EMFILE};
const Errno Errno::ENOTTY_{ENOTTY};
const Errno Errno::ETXTBSY_{ETXTBSY};
const Errno Errno::EFBIG_{EFBIG};
const Errno Errno::ENOSPC_{ENOSPC};
const Errno Errno::ESPIPE_{ESPIPE};
const Errno Errno::EROFS_{EROFS};
const Errno Errno::EMLINK_{EMLINK};
const Errno Errno::EPIPE_{EPIPE};
const Errno Errno::EDOM_{EDOM};
const Errno Errno::ERANGE_{ERANGE};
const Errno Errno::EDEADLK_{EDEADLK};
const Errno Errno::ENAMETOOLONG_{ENAMETOOLONG};
const Errno Errno::ENOLCK_{ENOLCK};
const Errno Errno::ENOSYS_{ENOSYS};
const Errno Errno::ENOTEMPTY_{ENOTEMPTY};
const Errno Errno::ELOOP_{ELOOP};
const Errno Errno::EWOULDBLOCK_{EWOULDBLOCK};
const Errno Errno::ENOMSG_{ENOMSG};
const Errno Errno::EIDRM_{EIDRM};
const Errno Errno::EREMOTE_{EREMOTE};
const Errno Errno::ENOLINK_{ENOLINK};
const Errno Errno::EPROTO_{EPROTO};
const Errno Errno::EMULTIHOP_{EMULTIHOP};
const Errno Errno::EBADMSG_{EBADMSG};
const Errno Errno::EOVERFLOW_{EOVERFLOW};
const Errno Errno::EILSEQ_{EILSEQ};
const Errno Errno::EUSERS_{EUSERS};
const Errno Errno::ENOTSOCK_{ENOTSOCK};
const Errno Errno::EDESTADDRREQ_{EDESTADDRREQ};
const Errno Errno::EMSGSIZE_{EMSGSIZE};
const Errno Errno::EPROTOTYPE_{EPROTOTYPE};
const Errno Errno::ENOPROTOOPT_{ENOPROTOOPT};
const Errno Errno::EPROTONOSUPPORT_{EPROTONOSUPPORT};
const Errno Errno::ESOCKTNOSUPPORT_{ESOCKTNOSUPPORT};
const Errno Errno::EOPNOTSUPP_{EOPNOTSUPP};
const Errno Errno::EPFNOSUPPORT_{EPFNOSUPPORT};
const Errno Errno::EAFNOSUPPORT_{EAFNOSUPPORT};
const Errno Errno::EADDRINUSE_{EADDRINUSE};
const Errno Errno::EADDRNOTAVAIL_{EADDRNOTAVAIL};
const Errno Errno::ENETDOWN_{ENETDOWN};
const Errno Errno::ENETUNREACH_{ENETUNREACH};
const Errno Errno::ENETRESET_{ENETRESET};
const Errno Errno::ECONNABORTED_{ECONNABORTED};
const Errno Errno::ECONNRESET_{ECONNRESET};
const Errno Errno::ENOBUFS_{ENOBUFS};
const Errno Errno::EISCONN_{EISCONN};
const Errno Errno::ENOTCONN_{ENOTCONN};
const Errno Errno::ESHUTDOWN_{ESHUTDOWN};
const Errno Errno::ETOOMANYREFS_{ETOOMANYREFS};
const Errno Errno::ETIMEDOUT_{ETIMEDOUT};
const Errno Errno::ECONNREFUSED_{ECONNREFUSED};
const Errno Errno::EHOSTDOWN_{EHOSTDOWN};
const Errno Errno::EHOSTUNREACH_{EHOSTUNREACH};
const Errno Errno::EALREADY_{EALREADY};
const Errno Errno::EINPROGRESS_{EINPROGRESS};
const Errno Errno::ESTALE_{ESTALE};
const Errno Errno::EDQUOT_{EDQUOT};
const Errno Errno::ECANCELED_{ECANCELED};
const Errno Errno::EOWNERDEAD_{EOWNERDEAD};
const Errno Errno::ENOTRECOVERABLE_{ENOTRECOVERABLE};
const Errno Errno::ENOTSUP_{ENOTSUP};
const Errno Errno::ENODATA_{ENODATA};
const Errno Errno::NO_XATTR_{ENODATA};
// Constants outside a namespace so that each is a non-internal object: an
// `inline const` object at namespace scope gets internal/uniqued linkage
// (-fvisibility-inlines-hidden) and cannot serve another object file.
const FopenFlags FopenFlags::FOPEN_DIRECT_IO{1};
const FopenFlags FopenFlags::FOPEN_KEEP_CACHE{2};
const FopenFlags FopenFlags::FOPEN_NONSEEKABLE{4};
const FopenFlags FopenFlags::FOPEN_CACHE_DIR{8};
const FopenFlags FopenFlags::FOPEN_STREAM{16};
const FopenFlags FopenFlags::FOPEN_NOFLUSH{32};
const FopenFlags FopenFlags::FOPEN_PARALLEL_DIRECT_WRITES{64};
const FopenFlags FopenFlags::FOPEN_PASSTHROUGH{128};
const WriteFlags WriteFlags::FUSE_WRITE_CACHE{1};
const WriteFlags WriteFlags::FUSE_WRITE_LOCKOWNER{2};
const WriteFlags WriteFlags::FUSE_WRITE_KILL_SUIDGID{4};
const IoctlFlags IoctlFlags::FUSE_IOCTL_COMPAT_{1};
const IoctlFlags IoctlFlags::FUSE_IOCTL_UNRESTRICTED_{2};
const IoctlFlags IoctlFlags::FUSE_IOCTL_RETRY_{4};
const IoctlFlags IoctlFlags::FUSE_IOCTL_32BIT_{8};
const IoctlFlags IoctlFlags::FUSE_IOCTL_DIR_{16};
const IoctlFlags IoctlFlags::FUSE_IOCTL_COMPAT_X32_{32};
const RenameFlags RenameFlags::RENAME_NOREPLACE_{1};
const RenameFlags RenameFlags::RENAME_EXCHANGE_{2};
const RenameFlags RenameFlags::RENAME_WHITEOUT_{4};
const AccessFlags AccessFlags::F_OK_{0};
const AccessFlags AccessFlags::X_OK_{1};
const AccessFlags AccessFlags::W_OK_{2};
const AccessFlags AccessFlags::R_OK_{4};
const InitFlags InitFlags::FUSE_ASYNC_READ_{1ULL};
const InitFlags InitFlags::FUSE_POSIX_LOCKS_{2ULL};
const InitFlags InitFlags::FUSE_FILE_OPS_{4ULL};
const InitFlags InitFlags::FUSE_ATOMIC_O_TRUNC_{8ULL};
const InitFlags InitFlags::FUSE_EXPORT_SUPPORT_{16ULL};
const InitFlags InitFlags::FUSE_BIG_WRITES_{32ULL};
const InitFlags InitFlags::FUSE_DONT_MASK_{64ULL};
const InitFlags InitFlags::FUSE_SPLICE_WRITE_{128ULL};
const InitFlags InitFlags::FUSE_SPLICE_MOVE_{256ULL};
const InitFlags InitFlags::FUSE_SPLICE_READ_{512ULL};
const InitFlags InitFlags::FUSE_FLOCK_LOCKS_{1024ULL};
const InitFlags InitFlags::FUSE_HAS_IOCTL_DIR_{2048ULL};
const InitFlags InitFlags::FUSE_AUTO_INVAL_DATA_{4096ULL};
const InitFlags InitFlags::FUSE_DO_READDIRPLUS_{8192ULL};
const InitFlags InitFlags::FUSE_READDIRPLUS_AUTO_{16384ULL};
const InitFlags InitFlags::FUSE_ASYNC_DIO_{32768ULL};
const InitFlags InitFlags::FUSE_WRITEBACK_CACHE_{65536ULL};
const InitFlags InitFlags::FUSE_NO_OPEN_SUPPORT_{131072ULL};
const InitFlags InitFlags::FUSE_PARALLEL_DIROPS_{262144ULL};
const InitFlags InitFlags::FUSE_HANDLE_KILLPRIV_{524288ULL};
const InitFlags InitFlags::FUSE_POSIX_ACL_{1048576ULL};
const InitFlags InitFlags::FUSE_ABORT_ERROR_{2097152ULL};
const InitFlags InitFlags::FUSE_MAX_PAGES_{4194304ULL};
const InitFlags InitFlags::FUSE_CACHE_SYMLINKS_{8388608ULL};
const InitFlags InitFlags::FUSE_NO_OPENDIR_SUPPORT_{16777216ULL};
const InitFlags InitFlags::FUSE_EXPLICIT_INVAL_DATA_{33554432ULL};
const InitFlags InitFlags::FUSE_MAP_ALIGNMENT_{67108864ULL};
const InitFlags InitFlags::FUSE_SUBMOUNTS_{134217728ULL};
const InitFlags InitFlags::FUSE_HANDLE_KILLPRIV_V2_{268435456ULL};
const InitFlags InitFlags::FUSE_SETXATTR_EXT_{536870912ULL};
const InitFlags InitFlags::FUSE_INIT_EXT_{1073741824ULL};
const InitFlags InitFlags::FUSE_INIT_RESERVED_{2147483648ULL};
const InitFlags InitFlags::FUSE_SECURITY_CTX_{4294967296ULL};
const InitFlags InitFlags::FUSE_HAS_INODE_DAX_{8589934592ULL};
const InitFlags InitFlags::FUSE_CREATE_SUPP_GROUP_{17179869184ULL};
const InitFlags InitFlags::FUSE_HAS_EXPIRE_ONLY_{34359738368ULL};
const InitFlags InitFlags::FUSE_DIRECT_IO_ALLOW_MMAP_{68719476736ULL};
const InitFlags InitFlags::FUSE_PASSTHROUGH_{137438953472ULL};
const InitFlags InitFlags::FUSE_NO_EXPORT_SUPPORT_{274877906944ULL};
const InitFlags InitFlags::FUSE_HAS_RESEND_{549755813888ULL};
const InitFlags InitFlags::FUSE_ALLOW_IDMAP_{1099511627776ULL};
const InitFlags InitFlags::FUSE_OVER_IO_URING_{2199023255552ULL};
const InitFlags InitFlags::FUSE_REQUEST_TIMEOUT_{4398046511104ULL};

const TimeOrNow TimeOrNow::Now{};
const TimeOrNow::NowTag TimeOrNow::SpecificTime{};
// Test hooks (fuse_adapter_test.cpp): the capability translation between the
// kernel's and libfuse3's bit numbers. They only forward; the adapter uses the
// same two functions.
KernelConfig kernel_config_for_test(struct fuse_conn_info *conn) {
    return kernel_config_impl(conn);
}

void apply_kernel_config_for_test(struct fuse_conn_info *conn, const KernelConfig &cfg) {
    ::ovl::fuse::apply_kernel_config(conn, cfg);
}

} // namespace ovl::fuse
