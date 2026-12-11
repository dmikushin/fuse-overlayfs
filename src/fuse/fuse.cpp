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

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/poll.h>
#include <unistd.h>

#include <fuse3/fuse_lowlevel.h>
#include <fuse3/fuse_opt.h>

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
    InitFlags flags = InitFlags::FUSE_ASYNC_READ | InitFlags::FUSE_BIG_WRITES;
    if (capabilities.contains(InitFlags::FUSE_MAX_PAGES)) {
        flags |= InitFlags::FUSE_MAX_PAGES;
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
double seconds_of_duration(const Duration &d) {
    return static_cast<double>(d.count()) / 1e9;
}

std::chrono::system_clock::time_point time_point_of(const struct timespec &ts) {
    return std::chrono::system_clock::time_point(std::chrono::seconds(ts.tv_sec) +
                                                 std::chrono::nanoseconds(ts.tv_nsec));
}

// fuser's FopenFlags on a fuse_file_info for fuse_reply_open/create: the file
// handle, the flags libfuse has a bit for, and the backing id (-1: none).
void apply_fopen_flags(struct fuse_file_info *fi, FopenFlags flags, int backing_id,
                       FileHandle fh) {
    fi->fh = fh.v;
    fi->direct_io = flags.contains(FopenFlags::FOPEN_DIRECT_IO) ? 1 : 0;
    fi->keep_cache = flags.contains(FopenFlags::FOPEN_KEEP_CACHE) ? 1 : 0;
    fi->nonseekable = flags.contains(FopenFlags::FOPEN_NONSEEKABLE) ? 1 : 0;
    fi->cache_readdir = flags.contains(FopenFlags::FOPEN_CACHE_DIR) ? 1 : 0;
    fi->noflush = flags.contains(FopenFlags::FOPEN_NOFLUSH) ? 1 : 0;
    fi->parallel_direct_writes =
        flags.contains(FopenFlags::FOPEN_PARALLEL_DIRECT_WRITES) ? 1 : 0;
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
    // fuse_reply_err on the request: fuser's reply error() and ok() (code 0).
    void err(Errno err) {
        fuse_req_t r = take();
        if (r != nullptr) {
            fuse_reply_err(r, err.raw());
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
        core_->err(Errno(0));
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

size_t dirent_plus_size(const FileAttr &attr, Generation generation, const Duration &ttl,
                        uint64_t offset, std::string_view name) {
    struct fuse_entry_param e;
    set_entry(attr, generation, &e);
    e.entry_timeout = seconds_of_duration(ttl);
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
        const size_t n = fuse_add_direntry(req, buf.data() + pos, state_->size - pos, e.name.c_str(),
                                           &st, static_cast<off_t>(e.offset));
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

ReplyDirectoryPlus::ReplyDirectoryPlus(std::shared_ptr<ReplyCore> core,
                                       const RequestScope *scope)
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
        entry.attr_timeout = seconds_of_duration(e.ttl);
        const size_t n = fuse_add_direntry_plus(req, buf.data() + pos, state_->size - pos,
                                                e.name.c_str(), &entry,
                                                static_cast<off_t>(e.offset));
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
    : backing_id_(other.backing_id_), target_fd_(other.target_fd_) {
    other.backing_id_ = -1;
    other.target_fd_ = -1;
}

BackingId &BackingId::operator=(BackingId &&other) noexcept {
    if (this != &other) {
        release();
        backing_id_ = other.backing_id_;
        target_fd_ = other.target_fd_;
        other.backing_id_ = -1;
        other.target_fd_ = -1;
    }
    return *this;
}

BackingId::~BackingId() { release(); }

void BackingId::release() {
    if (target_fd_ >= 0) {
        ::close(target_fd_);
        target_fd_ = -1;
    }
    // fuser's Drop sends FUSE_DEV_IOC_BACKING_CLOSE on the /dev/fuse fd, which
    // it holds independently of any request; libfuse3's fuse_passthrough_close
    // requires the request that registered the id, and that request was
    // answered when the open/create reply was sent. C++ deviation: without a
    // request at release time the kernel keeps the backing map entry until the
    // connection ends. Not measured: whether test-passthrough.sh (plan P4) can
    // tell, the kernel dropping it with the inode's last open handle.
    backing_id_ = -1;
}

// fuser BackingId::create (passthrough.rs): FUSE_DEV_IOC_BACKING_OPEN on the
// session's /dev/fuse becomes libfuse3's fuse_passthrough_open(req, fd). The
// kernel keeps its reference to the open file; fuse_passthrough_open does not
// take an fd, so the adapter keeps its own copy while the id lives.
std::expected<BackingId, std::string> BackingId::create(fuse_req_t req, int fd) {
    if (fd < 0 || req == nullptr) {
        return std::unexpected(error_text(EINVAL));
    }
    const int target = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (target < 0) {
        return std::unexpected(error_text(errno));
    }
    const int backing = fuse_passthrough_open(req, target);
    if (backing < 0) {
        const int err = errno != 0 ? errno : EINVAL;
        ::close(target);
        return std::unexpected(error_text(err));
    }
    return BackingId(backing, target);
}




// ---------------------------------------------------------------------------
// The adapter of one session (fuser session.rs 124-141) and the access check
// of its dispatch (request.rs 72-98)
// ---------------------------------------------------------------------------

struct AdapterOps;

struct SessionState {
    Filesystem *filesystem = nullptr;
    // fuser session.rs 131-136: the ACL and session_owner = geteuid().
    SessionACL acl = SessionACL::Owner;
    uint32_t owner = 0;
    fuse_session *se = nullptr;
    std::shared_ptr<AdapterOps> ops;
    std::mutex threads_lock;
    std::vector<std::thread::id> thread_ids;
    std::vector<std::string> thread_names;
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

namespace {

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
void dispatch(fuse_req_t req, Fn fn, const RequestScope *scope = nullptr) {
    SessionState *st = static_cast<SessionState *>(fuse_req_userdata(req));
    if (st == nullptr || st->filesystem == nullptr) {
        fuse_reply_err(req, EIO);
        return;
    }
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    const uint32_t uid = ctx != nullptr ? static_cast<uint32_t>(ctx->uid) : 0;
    if (!st->acl_allows(uid)) {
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

KernelConfig kernel_config_of(const struct fuse_conn_info *conn) {
    // fuser session.rs 412: the kernel's capabilities, its max_readahead and
    // the protocol version it reported.
    const InitFlags capabilities{conn->capable_ext};
    const Version abi{conn->proto_major, conn->proto_minor};
    return KernelConfig(capabilities, conn->max_readahead, abi);
}

// The INIT reply: the flags the filesystem requested, and the limits it set
// (fuser session.rs 429-473).
void apply_kernel_config(struct fuse_conn_info *conn, const KernelConfig &cfg) {
    // add_capabilities refuses what the kernel does not offer, so requested is
    // a subset of the kernel's capabilities.
    conn->want_ext = cfg.requested().bits();
    conn->want = static_cast<uint32_t>(cfg.requested().bits());
    conn->max_readahead = cfg.max_readahead();
    conn->max_write = cfg.max_write();
    conn->max_background = cfg.max_background();
    conn->congestion_threshold = cfg.congestion_threshold();
    const int64_t gran =
        std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.time_gran()).count();
    conn->time_gran = static_cast<uint32_t>(gran > 0 ? gran : 1);
    conn->max_backing_stack_depth = cfg.max_stack_depth();
}

} // namespace


// ---------------------------------------------------------------------------
// The callbacks of fuse_lowlevel_ops (fuser request.rs 106-548)
// ---------------------------------------------------------------------------
namespace {

// --operations without a reply object--

void cb_init(void *userdata, struct fuse_conn_info *conn) {
    SessionState *st = static_cast<SessionState *>(userdata);
    if (st == nullptr || st->filesystem == nullptr) {
        return;
    }
    try {
        Request request(0, 0, 0, 0);
        KernelConfig cfg = kernel_config_of(conn);
        const std::expected<void, int> res = st->filesystem->init(request, cfg);
        apply_kernel_config(conn, cfg);
        (void)res;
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
    dispatch<ReplyData>(req, [&](SessionState *st, const Request &r, ReplyData reply) {
        st->filesystem->read(r, INodeNo(ino), FileHandle(fi->fh), static_cast<uint64_t>(off),
                             static_cast<uint32_t>(size), OpenFlags(fi->flags),
                             lock_owner_of(fi), std::move(reply));
    });
}

void cb_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size, off_t off,
              struct fuse_file_info *fi) {
    dispatch<ReplyWrite>(req, [&](SessionState *st, const Request &r, ReplyWrite reply) {
        // fuser ll/request.rs write_flags: FUSE_WRITE_CACHE is fi->writepage.
        WriteFlags write_flags{};
        if (fi->writepage != 0) {
            write_flags |= WriteFlags::FUSE_WRITE_CACHE;
        }
        st->filesystem->write(r, INodeNo(ino), FileHandle(fi->fh), static_cast<uint64_t>(off), buf,
                              size, write_flags, OpenFlags(fi->flags), lock_owner_of(fi),
                              std::move(reply));
    });
}

void cb_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->flush(r, INodeNo(ino), FileHandle(fi->fh), LockOwner(fi->lock_owner),
                              std::move(reply));
    });
}

void cb_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->release(r, INodeNo(ino), FileHandle(fi->fh), OpenFlags(fi->flags),
                                lock_owner_of(fi), fi->flush != 0, std::move(reply));
    });
}

void cb_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->fsync(r, INodeNo(ino), FileHandle(fi->fh), datasync != 0,
                              std::move(reply));
    });
}

void cb_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyOpen>(req, [&](SessionState *st, const Request &r, ReplyOpen reply) {
        st->filesystem->opendir(r, INodeNo(ino), OpenFlags(fi->flags), std::move(reply));
    });
}

void cb_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                struct fuse_file_info *fi) {
    const RequestScope scope{size};
    dispatch<ReplyDirectory>(req, [&](SessionState *st, const Request &r, ReplyDirectory reply) {
        st->filesystem->readdir(r, INodeNo(ino), FileHandle(fi->fh), static_cast<uint64_t>(off),
                                std::move(reply));
    }, &scope);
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
        &scope);
}

void cb_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->releasedir(r, INodeNo(ino), FileHandle(fi->fh), OpenFlags(fi->flags),
                                   std::move(reply));
    });
}

void cb_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi) {
    dispatch<ReplyEmpty>(req, [&](SessionState *st, const Request &r, ReplyEmpty reply) {
        st->filesystem->fsyncdir(r, INodeNo(ino), FileHandle(fi->fh), datasync != 0,
                                 std::move(reply));
    });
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
        st->filesystem->copy_file_range(r, INodeNo(ino_in), FileHandle(fi_in->fh),
                                        static_cast<uint64_t>(off_in), INodeNo(ino_out),
                                        FileHandle(fi_out->fh), static_cast<uint64_t>(off_out),
                                        len, CopyFileRangeFlags(static_cast<uint64_t>(flags)),
                                        std::move(reply));
    });
}

void cb_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void *arg,
              struct fuse_file_info *fi, unsigned flags, const void *in_buf, size_t in_bufsz,
              size_t out_bufsz) {
    (void)arg; // the request's in/out buffers are in_buf and out_bufsz
    // fuser request.rs 425-439: an unrestricted ioctl is ENOSYS before the
    // filesystem is called.
    if ((flags & FUSE_IOCTL_UNRESTRICTED) != 0) {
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

// ---------------------------------------------------------------------------
// fuse_lowlevel_ops, built once per session
// ---------------------------------------------------------------------------

namespace {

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

} // namespace


// ---------------------------------------------------------------------------
// Notifier (fuser notify.rs)
// ---------------------------------------------------------------------------

std::expected<void, Errno> Notifier::inval_inode(INodeNo ino, int64_t offset, int64_t len) const {
    if (se_ == nullptr) {
        return std::unexpected(Errno::ENODEV_);
    }
    const int res = fuse_lowlevel_notify_inval_inode(se_, static_cast<fuse_ino_t>(ino.v), offset,
                                                     len);
    // fuser's send_inval: ENOENT is harmless for an invalidation (notify.rs
    // 108-116).
    if (res == -ENOENT || res == 0) {
        return {};
    }
    return std::unexpected(Errno::from_i32(-res));
}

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
    return InitFlags(capabilities_.bits() & ~InitFlags::FUSE_INIT_EXT.bits());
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

} // namespace ovl::fuse
