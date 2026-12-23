// SPDX-License-Identifier: GPL-2.0-or-later
//
// Core overlay filesystem: free helpers, construction and the inode-tree
// primitives. Port of src/overlay.rs lines 1-518, 1237-1696 and 5306-5664
// (file-scope helpers; OverlayFs::new, timeout and the handle/reply helpers;
// OverlayInner's node/attr/resolution helpers; and the stat-override and path
// helpers at the end of the file).
//
// Rust names are kept (snake_case); the mapping is PLAN section 3:
// Result<T, i32> -> std::expected<T, int>, Option<T> -> std::optional<T>,
// &[u8] -> std::string_view, Arc<OwnedFd> -> std::shared_ptr<sys::UniqueFd>.
// Calls into libc go through src/sys (stdfs, fs, io, xattr, dir, openat2).

#include "overlay.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "fuse/time.hpp"

#include "node.hpp"
#include "quota.hpp"
#include "sys/dir.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"
#include "util.hpp"
#include "xattr.hpp"

namespace ovl {

namespace {

/// Rust `str::parse::<u64>()`: an optional leading '+', then 1..n ASCII
/// digits, nothing else; None on overflow. (Rust rejects '-' for u64, leading
/// or trailing spaces and every other character.)
std::optional<uint64_t> parse_u64(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    size_t i = 0;
    if (s.front() == '+') {
        i = 1;
    }
    if (i == s.size()) {
        return std::nullopt;
    }
    uint64_t v = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return std::nullopt; // overflow: Rust's parse returns Err
        }
        v = v * 10 + d;
    }
    return v;
}

/// Rust `u32::from_str_radix(s, 8)` for the mode field of an override xattr:
/// digits 0-7 only, no sign, no prefix, no overflow.
std::optional<uint32_t> parse_octal_u32(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '7') {
            return std::nullopt;
        }
        v = v * 8 + static_cast<uint64_t>(c - '0');
        if (v > UINT32_MAX) {
            return std::nullopt;
        }
    }
    return static_cast<uint32_t>(v);
}

/// Rust `str::parse::<u32>()` as used for the uid/gid/MAJ/MIN fields.
std::optional<uint32_t> parse_u32(std::string_view s) {
    auto v = parse_u64(s);
    if (!v || *v > UINT32_MAX) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(*v);
}

/// Rust `str::splitn(n, ':')`: at most N parts, the last one holding the rest
/// (delimiters included). `parts.len() < 3` in the callers means "fewer than
/// three separators were found", which is what this vector's size says.
std::vector<std::string_view> splitn_colon(std::string_view s, size_t n) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (out.size() + 1 < n) {
        const size_t at = s.find(':', start);
        if (at == std::string_view::npos) {
            break;
        }
        out.push_back(s.substr(start, at - start));
        start = at + 1;
    }
    out.push_back(s.substr(start));
    return out;
}

/// Rust `str::starts_with(prefix)` on a raw byte view.
bool starts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

/// Rust `str::strip_prefix(prefix)`: the rest, or None.
std::optional<std::string_view> strip_prefix(std::string_view s, std::string_view prefix) {
    if (!starts_with(s, prefix)) {
        return std::nullopt;
    }
    return s.substr(prefix.size());
}


namespace {

} // namespace
} // namespace

// ---- File-scope helpers (overlay.rs 41-159) ----

/// The first workdir entry number no earlier mount can have used: one past
/// the highest all-digit name in the workdir.  Removed directories stay there
/// as `N`; with the numbering restarting at 1 at every mount, the first
/// removal after a remount renamed onto the entry the previous mount left and
/// failed with EEXIST.  Names that are not all digits are not ours and are
/// ignored; an unreadable workdir starts at 1 as before.
uint64_t first_free_wd_number(int workdir_fd) {
    if (workdir_fd < 0) {
        return 1;
    }
    auto stream = sys::DirStream::from_raw_fd(workdir_fd);
    if (!stream) {
        return 1;
    }
    uint64_t highest = 0;
    while (auto entry = stream->next_entry()) {
        if (entry->name.empty() ||
            !std::all_of(entry->name.begin(), entry->name.end(),
                         [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        // entry.name is all ASCII digits in 0..9, so it is valid UTF-8 and
        // parsing cannot fail on the character set; only overflow can.
        if (auto n = parse_u64(entry->name)) {
            highest = std::max(highest, *n);
        }
    }
    return highest == UINT64_MAX ? UINT64_MAX : highest + 1; // u64::saturating_add(1)
}

/// Remove all entries from a directory on the upper layer (used before rename
/// to clear out whiteout files so renameat() doesn't fail with ENOTEMPTY).
std::expected<void, FsError> empty_upper_dir(const OvlLayer& upper, std::string_view path) {
    auto fd = upper.ds->openat(path, O_RDONLY | O_DIRECTORY, 0);
    if (!fd) {
        return std::unexpected(fd.error());
    }
    const int dir_raw = fd->as_raw_fd();
    auto stream = sys::DirStream::from_raw_fd(dir_raw);
    if (!stream) {
        return std::unexpected(stream.error());
    }
    while (auto entry = stream->next_entry()) {
        if (entry->name == "." || entry->name == "..") {
            continue;
        }
        auto c_name = cstr_bytes(entry->name);
        if (c_name) {
            if (entry->dtype == DT_DIR) {
                std::ignore = sys::unlinkat(dir_raw, *c_name, AT_REMOVEDIR);
            } else {
                std::ignore = sys::unlinkat(dir_raw, *c_name, 0);
            }
        }
    }
    return {};
}

/// max_upper_bytes: the data charge of the file at PATH before an open
/// with FLAGS truncates it (None: no O_TRUNC, or no bound).
std::optional<uint64_t> trunc_charge(const OvlLayer& layer, std::string_view path, int flags) {
    if ((flags & O_TRUNC) == 0 || !quota::active()) {
        return std::nullopt;
    }
    auto st = layer.ds->statat(path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
    if (!st) {
        return std::nullopt;
    }
    return quota::allocated(*st);
}

/// Give back what the truncating open of FD freed (BEFORE: trunc_charge).
void trunc_release(std::optional<uint64_t> before, int fd) {
    if (before) {
        auto st = sys::fstat(fd);
        if (st) {
            quota::release(*before > quota::allocated(*st) ? *before - quota::allocated(*st) : 0);
        } else {
            quota::freed();
        }
    }
}

/// max_upper_bytes (quota.rs): the allocation of FD now, and the growth a
/// data write of LEN bytes at OFFSET may cause.  A write inside the size of a
/// file without holes allocates nothing; anything else is charged in full.
std::pair<uint64_t, uint64_t> write_growth(int fd, uint64_t offset, uint64_t len) {
    auto st = sys::fstat(fd);
    if (!st) {
        return {0, len};
    }
    const uint64_t before = quota::allocated(*st);
    // offset.saturating_add(len) <= st_size && before >= st_size
    const bool sum_fits = offset <= UINT64_MAX - len;
    const uint64_t end = sum_fits ? offset + len : UINT64_MAX;
    const bool inside = end <= static_cast<uint64_t>(st->st_size) &&
                        before >= static_cast<uint64_t>(st->st_size);
    return {before, inside ? 0 : len};
}

/// Clear SUID/SGID bits on a file descriptor after a content-modifying operation.
/// (Rust comment reads "on a file descriptor after a content-modifying
/// operation"; the function follows write_growth in the file.)
std::expected<void, FsError> clear_suid_sgid(int fd) {
    auto st = sys::fstat(fd);
    if (!st) {
        return std::unexpected(st.error());
    }
    if ((st->st_mode & (S_ISUID | S_ISGID)) != 0) {
        const uint32_t new_mode = static_cast<uint32_t>(st->st_mode & ~(S_ISUID | S_ISGID));
        auto r = sys::fchmod(fd, new_mode);
        if (!r) {
            return std::unexpected(r.error());
        }
    }
    return {};
}

// ---- BusyLock / BusyHold (overlay.rs 196-266) ----

BusyHold::BusyHold(const BusyLock& lock) : lock_(lock) {}

BusyHold::~BusyHold() {
    // Rust `impl Drop for BusyHold`: give the count back unless `keep` was
    // called (mem::forget there).
    if (!kept_) {
        lock_.closed();
    }
}

void BusyHold::keep() {
    // Rust `std::mem::forget(self)`: the handle's release now calls closed().
    kept_ = true;
}

BusyLock::BusyLock(std::optional<sys::UniqueFd> fd) : fd_(std::move(fd)) {}

BusyLock::BusyLock(BusyLock&& other) noexcept {
    std::lock_guard<std::mutex> guard(other.open_mutex_);
    fd_ = std::move(other.fd_);
    open = other.open;
    other.open = 0;
}

/// Count one more open handle, taking the lock at the 0 to 1
/// transition. The returned hold is handed to alloc_fh/alloc_dh, or
/// released when dropped (the open failed later).
BusyHold BusyLock::hold() const {
    std::lock_guard<std::mutex> guard(open_mutex_);
    if (open == 0) {
        if (fd_) {
            auto r = sys::ofd_setlk(fd_->as_raw_fd(), F_WRLCK);
            if (!r) {
                LOG_WARN(
                    "busy lock: taking the .busy lock failed ({}): another process holds a lock "
                    "on it; the open proceeds",
                    io_error_display(r.error().err));
            }
        }
    }
    open += 1;
    return BusyHold(*this);
}

void BusyLock::closed() const {
    std::lock_guard<std::mutex> guard(open_mutex_);
    open = open > 0 ? open - 1 : 0; // n.saturating_sub(1)
    if (open == 0 && fd_) {
        std::ignore = sys::ofd_setlk(fd_->as_raw_fd(), F_UNLCK);
    }
}

uint64_t BusyLock::open_count() const {
    std::lock_guard<std::mutex> guard(open_mutex_);
    return open;
}

// ---- NotifierSlot (overlay.rs 180, 1104-1108, 4091-4095, 4139-4143) ----

void set_notifier(const std::shared_ptr<NotifierSlot>& slot, fuse::Notifier n) {
    if (!slot) {
        return;
    }
    std::lock_guard<std::mutex> guard(slot->m);
    slot->v = std::move(n);
}

std::optional<fuse::Notifier> notifier_get(const std::shared_ptr<NotifierSlot>& slot) {
    if (!slot) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> guard(slot->m);
    return slot->v;
}

namespace {

/// Rust `OverlayFs::new` (overlay.rs 315-377): the inner state from the
/// arguments -- the ino_passthrough decision, the overflow ids, an arena with
/// the root node, the inode table and the workdir numbering.
OverlayInner make_inner(const OverlayConfig& config, std::vector<OvlLayer> layers,
                        int workdir_fd) {
    OverlayInner inner;
    inner.ino_passthrough = layer::all_same_device(layers);
    inner.overflow = mapping::OverflowIds::read();

    NodeArena nodes;
    const NodeId root_id = nodes.insert(OvlNode(std::string(), 0, 0, 0, true));

    InodeTable inodes;
    inodes.set_same_device(inner.ino_passthrough);
    inner.layers = std::move(layers);
    inner.inodes = std::move(inodes);
    inner.nodes = std::move(nodes);
    inner.root_id = root_id;
    inner.workdir_fd = workdir_fd;
    inner.wd_counter = first_free_wd_number(workdir_fd);
    inner.can_mknod = std::getenv("FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT") == nullptr;
    inner.sync_copyup = config.fsync;
    return inner;
}

/// The layer directories handed to the trash classifier (overlay.rs 336-347):
/// the upper directory, then every lower directory of lowerdir= (top first).
std::vector<std::string> trash_layer_paths(const OverlayConfig& config) {
    std::vector<std::string> out;
    if (config.upperdir) {
        out.push_back(*config.upperdir);
    }
    if (config.lowerdir) {
        for (std::string& l : parse_lowerdir(*config.lowerdir)) {
            out.push_back(std::move(l));
        }
    }
    return out;
}

} // namespace

/// Rust `OverlayFs::new`. `inner` is an ovl::RwLock and therefore not movable,
/// so it is built in place from the other constructor arguments.
OverlayFs::OverlayFs(OverlayConfig config_in, std::vector<OvlLayer> layers_in, int workdir_fd,
                     std::shared_ptr<NotifierSlot> notifier_in, BusyLock busy_in)
    : config(std::move(config_in)),
      inner(make_inner(config, std::move(layers_in), workdir_fd)),
      notifier(std::move(notifier_in)),
      trash_shared(std::make_shared<TrashShared>(config.trash, config.mountpoint, config.git_refs,
                                                 trash_layer_paths(config), config.git_dir)),
      busy(std::move(busy_in)) {}

/// Wake the trash classifier (see [`TrashShared::notify`]), starting its
/// thread at the first wake (see `classifier_started`).
void OverlayFs::trash_wake(bool recheck) {
    if (config.trash && config.trash_max > 0) {
        std::call_once(classifier_started, [this]() {
            auto shared = trash_shared;
            try {
                std::thread t(trash_classifier, shared);
                t.detach();
            } catch (const std::exception& e) {
                // std::system_error for a refused thread, std::bad_alloc for
                // the state object the thread allocates: both mean no
                // classifying thread, and neither may leave the request that
                // woke it (this runs under a request handler's call_once).
                LOG_ERROR(
                    "trash: starting the classifying thread failed ({}); entries stay precious "
                    "(never evicted)",
                    e.what());
            }
        });
    }
    trash_shared->notify(recheck);
}

/// Try to open a file with FUSE passthrough; fall back to normal open.
/// Reuses BackingId for the same FUSE inode (kernel requires same backing
/// for concurrent opens of the same inode).
/// `may_passthrough` must be false when a copy-up could still replace the
/// file behind `ino`, and when an option needs this daemon to handle the
/// data writes (max_upper_bytes, trash): both are part of
/// [`OverlayInner::may_passthrough`], the one place that decides.
void OverlayFs::reply_open_maybe_passthrough(uint64_t ino, std::shared_ptr<sys::UniqueFd> fd,
                                             bool may_passthrough, BusyHold& busy_hold,
                                             ReplyOpen reply) {
    FopenFlags fuse_flags{};
    if (config.timeout > 0.0) {
        fuse_flags |= FopenFlags::FOPEN_KEEP_CACHE;
    }

    // C++: the max_upper_bytes test of overlay.rs 04ca1ff (`!quota::active()`)
    // is not repeated here: it is one of the options may_passthrough weighs,
    // and a second copy would be a second answer to the same question.
    if (may_passthrough && passthrough_enabled.load(std::memory_order_relaxed)) {
        // Check if we already have a BackingId for this inode (concurrent open).
        // Use a single write lock to avoid TOCTOU race with concurrent release().
        {
            std::shared_ptr<BackingId> existing;
            uint64_t fh = 0;
            {
                std::lock_guard<std::mutex> backings_guard(inode_backings_mutex);
                auto it = inode_backings.find(ino);
                if (it == inode_backings.end()) {
                    existing = nullptr;
                } else {
                    fh = next_fh.fetch_add(1, std::memory_order_relaxed);
                    existing = it->second.first;
                    it->second.second += 1;
                }
            }
            if (existing) {
                busy_hold.keep();
                {
                    std::lock_guard<std::mutex> f_guard(open_files_mutex);
                    open_files[fh] = {std::move(fd), ino};
                }
                {
                    std::lock_guard<std::mutex> m_guard(fh_to_ino_mutex);
                    fh_to_ino[fh] = ino;
                }
                LOG_DEBUG("open: reusing passthrough for fh={}, ino={}", fh, ino);
                // FOPEN_KEEP_CACHE is incompatible with passthrough
                reply.opened_passthrough(FileHandle(fh), FopenFlags{}, *existing);
                return;
            }
        }

        // Create a new BackingId for this inode.
        auto backing = reply.open_backing(fd->as_raw_fd());
        if (backing) {
            const uint64_t fh = next_fh.fetch_add(1, std::memory_order_relaxed);
            std::shared_ptr<BackingId> backing_id = std::make_shared<BackingId>(std::move(*backing));

            // Re-check under lock: another thread may have inserted a
            // backing for this inode between our check above and now.
            std::shared_ptr<BackingId> chosen;
            bool raced = false;
            {
                std::lock_guard<std::mutex> backings_guard(inode_backings_mutex);
                auto it = inode_backings.find(ino);
                if (it != inode_backings.end()) {
                    // Another thread won the race -- reuse its backing and
                    // discard the one we just created (it drops on scope exit).
                    it->second.second += 1;
                    chosen = it->second.first;
                    raced = true;
                } else {
                    inode_backings[ino] = std::pair<std::shared_ptr<BackingId>, size_t>(backing_id, 1);
                    chosen = backing_id;
                }
            }
            // Rust drops the backings write guard before touching the open
            // handles (drop(backings)); the three mutexes are never nested.
            busy_hold.keep();
            {
                std::lock_guard<std::mutex> m_guard(fh_to_ino_mutex);
                fh_to_ino[fh] = ino;
            }
            {
                std::lock_guard<std::mutex> f_guard(open_files_mutex);
                open_files[fh] = {std::move(fd), ino};
            }
            if (raced) {
                LOG_DEBUG("open: race resolved, reusing passthrough for fh={}, ino={}", fh, ino);
            } else {
                LOG_DEBUG("open: using passthrough for fh={}, ino={}", fh, ino);
            }
            reply.opened_passthrough(FileHandle(fh), FopenFlags{}, *chosen);
            return;
        }
        // Passthrough not supported at runtime, disable for future opens
        LOG_INFO("passthrough disabled at runtime: {}", backing.error().to_string());
        passthrough_enabled.store(false, std::memory_order_relaxed);
        STAT_PASSTHROUGH.store(false, std::memory_order_relaxed);
    }

    const uint64_t fh = alloc_fh(std::move(fd), ino, busy_hold);
    reply.opened(FileHandle(fh), fuse_flags);
}

/// The size of the upper-layer file behind NODE_ID (0 when it has none).
uint64_t OverlayFs::upper_size(const OverlayInner& inner, NodeId node_id) const {
    if (!config.upperdir) {
        return 0;
    }
    const std::string path = inner.node_path(node_id);
    const std::string_view rel = trim_rel(path);
    std::string full(*config.upperdir);
    if (!full.empty() && full.back() != '/') {
        full.push_back('/');
    }
    full.append(rel);
    auto m = sys::stdfs::symlink_metadata(full);
    if (!m) {
        return 0;
    }
    return static_cast<uint64_t>(m->st_size);
}

bool OverlayFs::upper_file(const OverlayInner& inner, NodeId node_id) const {
    if (!config.trash) {
        return false;
    }
    if (!inner.upper_layer().has_value()) {
        return false;
    }
    const OvlNode* n = inner.nodes.get(node_id);
    return n != nullptr && n->layer_idx == 0 && !n->is_dir();
}

std::chrono::nanoseconds OverlayFs::timeout() const {
    return fuse::secs_f64(config.timeout); // Duration::from_secs_f64
}

/// Allocate a file handle and store the fd.
uint64_t OverlayFs::alloc_fh(std::shared_ptr<sys::UniqueFd> fd, uint64_t ino,
                             BusyHold& busy_hold) {
    const uint64_t fh = next_fh.fetch_add(1, std::memory_order_relaxed);
    busy_hold.keep();
    {
        std::lock_guard<std::mutex> guard(open_files_mutex);
        open_files[fh] = {std::move(fd), ino};
    }
    return fh;
}

/// Allocate a directory handle and store it.
uint64_t OverlayFs::alloc_dh(DirHandle handle, BusyHold& busy_hold) {
    const uint64_t dh = next_dh.fetch_add(1, std::memory_order_relaxed);
    busy_hold.keep();
    {
        // Rust: `self.open_dirs.write().insert(dh, Arc::new(handle))`.
        auto dirs = open_dirs.write();
        (*dirs)[dh] = std::make_shared<DirHandle>(std::move(handle));
    }
    return dh;
}

/// Get a clone of an open file's Arc<OwnedFd>.
std::shared_ptr<sys::UniqueFd> OverlayFs::get_file(uint64_t fh) const {
    std::lock_guard<std::mutex> guard(open_files_mutex);
    auto it = open_files.find(fh);
    if (it == open_files.end()) {
        return nullptr;
    }
    return it->second.fd;
}

bool OverlayFs::flush_mapped(fuse::RequestBarrier& barrier, std::chrono::milliseconds limit) const {
    std::vector<uint64_t> inos;
    {
        std::lock_guard<std::mutex> guard(open_files_mutex);
        for (const auto& [fh, file] : open_files) {
            // mmap(2): a shared mapping that can be written needs O_RDWR.
            if (sys::access_mode(file.fd->as_raw_fd()) == O_RDWR) {
                inos.push_back(file.ino);
            }
        }
    }
    const auto kernel = notifier_get(notifier);
    if (!kernel) {
        return inos.empty();
    }
    std::sort(inos.begin(), inos.end());
    inos.erase(std::unique(inos.begin(), inos.end()), inos.end());
    for (const uint64_t ino : inos) {
        if (const auto r = kernel->inval_inode(INodeNo(ino), 0, 0); !r) {
            LOG_WARN("snapshot: inval_inode {}: {}", ino, r.error().to_string());
            return false;
        }
    }
    return barrier.settle(std::move(inos), limit);
}

// ---- OverlayInner: node, attribute and path helpers (overlay.rs 1271-1696) ----

std::string OverlayInner::node_path(NodeId id) const {
    return compute_path(nodes, id);
}

std::expected<const OvlNode*, FsError> OverlayInner::node(const NodeId& id) const {
    const OvlNode* n = nodes.get(id);
    if (n == nullptr) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    return n;
}

std::expected<OvlNode*, FsError> OverlayInner::node_mut(const NodeId& id) {
    OvlNode* n = nodes.get_mut(id);
    if (n == nullptr) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    return n;
}

bool OverlayInner::is_whiteout_or_missing(const NodeId& id) const {
    return !nodes.contains_key(id);
}

std::expected<const OvlLayer*, FsError> OverlayInner::layer(size_t idx) const {
    if (idx >= layers.size()) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    return &layers[idx];
}

std::expected<OvlLayer*, FsError> OverlayInner::layer_mut(size_t idx) {
    if (idx >= layers.size()) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    return &layers[idx];
}

std::expected<std::pair<const OvlNode*, const OvlLayer*>, FsError>
OverlayInner::node_and_layer(NodeId id) const {
    auto n = node(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    auto l = layer((*n)->layer_idx);
    if (!l) {
        return std::unexpected(l.error());
    }
    return std::pair<const OvlNode*, const OvlLayer*>(*n, *l);
}

std::expected<std::pair<OvlNode*, OvlLayer*>, FsError> OverlayInner::node_and_layer_mut(NodeId id) {
    auto n = node_mut(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    auto l = layer_mut((*n)->layer_idx);
    if (!l) {
        return std::unexpected(l.error());
    }
    return std::pair<OvlNode*, OvlLayer*>(*n, *l);
}

std::expected<const OvlLayer*, FsError> OverlayInner::upper() const {
    auto l = upper_layer();
    if (!l) {
        return std::unexpected(FsError::from_errno(EROFS));
    }
    return *l;
}

std::expected<OvlLayer*, FsError> OverlayInner::upper_mut() {
    auto l = upper_layer_mut();
    if (!l) {
        return std::unexpected(FsError::from_errno(EROFS));
    }
    return *l;
}

/// C++: the non-const forwarders the declaration offers (Rust has one body
/// each, owned by ovdir for upper_layer); the logic stays in the const form.
std::optional<OvlLayer*> OverlayInner::upper_layer_mut() {
    auto l = static_cast<const OverlayInner&>(*this).upper_layer();
    if (!l) {
        return std::nullopt;
    }
    return const_cast<OvlLayer*>(*l);
}

/// Resolve the parent directory for a file creation operation.
/// Looks up the parent, copies it up if needed, and returns
/// (pnode_id, pnode_path, upper_fd, child_path).
std::expected<std::tuple<NodeId, std::string, int, std::string>, FsError>
OverlayInner::prepare_create_parent(uint64_t parent_ino, std::string_view name,
                                    const OverlayConfig& config) {
    auto pnode = do_lookup_file(parent_ino, std::nullopt, config);
    if (!pnode) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    const NodeId pnode_id = *pnode;
    if (auto r = get_node_up(pnode_id); !r) {
        return std::unexpected(r.error());
    }
    std::string pnode_path = node_path(pnode_id);
    const int upper_fd = layers[0].root_fd();
    std::string child = child_path(pnode_path, name);
    return std::make_tuple(pnode_id, std::move(pnode_path), upper_fd, std::move(child));
}

/// Stat a newly created child on the upper layer and register it in the
/// overlay tree.  Returns `(fuse_ino, attr)` on success.
std::expected<std::pair<uint64_t, FileAttr>, FsError>
OverlayInner::stat_and_register_child(NodeId pnode_id, std::string_view name,
                                      std::string_view child_path, const OverlayConfig& config) {
    auto st_r = layers[0].ds->statat(child_path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
    if (!st_r) {
        return std::unexpected(st_r.error());
    }
    sys::Stat st = *st_r;
    const bool is_dir = (st.st_mode & S_IFMT) == S_IFDIR;
    auto made = create_and_register_child(pnode_id, name, st, is_dir);
    if (!made) {
        return std::unexpected(FsError::from_errno(ENOMEM));
    }
    const uint64_t fuse_ino = made->second;
    present_ids(st, config);
    FileAttr attr = stat_to_attr(st);
    attr.ino = INodeNo(fuse_ino);
    return std::pair<uint64_t, FileAttr>(fuse_ino, attr);
}

/// Translate the owner of an upper/lower-layer stat to what the mount
/// presents (uid/gid mappings, squash_to_root, squash_to_uid/gid).
/// Every reply carrying attributes goes through here: a creation reply
/// that skipped it showed the daemon's own uid under squash, and the
/// kernel (default_permissions) refused chmod with EPERM until a remount.
void OverlayInner::present_ids(sys::Stat& st, const OverlayConfig& config) const {
    st.st_uid = mapping::find_mapping(st.st_uid, config.uid_mappings, true, config.squash_to_root,
                                      config.squash_to_uid, overflow.uid);
    st.st_gid = mapping::find_mapping(st.st_gid, config.gid_mappings, true, config.squash_to_root,
                                      config.squash_to_gid, overflow.gid);
}

/// Map a FUSE-provided UID to host UID for writing to disk.
uint32_t OverlayInner::map_uid(uint32_t id, const OverlayConfig& config) const {
    return mapping::find_mapping(id, config.uid_mappings, false, config.squash_to_root,
                                 config.squash_to_uid, overflow.uid);
}

/// Map a FUSE-provided GID to host GID for writing to disk.
uint32_t OverlayInner::map_gid(uint32_t id, const OverlayConfig& config) const {
    return mapping::find_mapping(id, config.gid_mappings, false, config.squash_to_root,
                                 config.squash_to_gid, overflow.gid);
}

/// The parent's default ACL (system.posix_acl_default xattr bytes), if
/// it has one and ACLs are on.
std::optional<std::string> OverlayInner::parent_default_acl(NodeId parent_id,
                                                            const OverlayConfig& config) const {
    if (config.noacl) {
        return std::nullopt;
    }
    const std::string parent_path = node_path(parent_id);
    const OvlNode* pn = nodes.get(parent_id);
    if (pn == nullptr || pn->layer_idx >= layers.size()) {
        return std::nullopt;
    }
    const OvlLayer& layer_ref = layers[pn->layer_idx];
    std::vector<uint8_t> buf(4096, 0);
    auto n_r = layer_ref.ds->getxattr(parent_path, ACL_DEFAULT_XATTR, buf);
    if (n_r && *n_r > 0) {
        buf.resize(*n_r);
        return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
    }
    return std::nullopt;
}

/// Give an object a request just created (FD, still owned by the daemon,
/// before any chown) the mode and ACLs the kernel gives an object created
/// in the parent directly: without a default ACL on the parent, MODE minus
/// the caller's UMASK; with one, the umask is ignored and the access ACL
/// is the default ACL masked by MODE (posix_acl_create), and a directory
/// inherits the default ACL. Set explicitly because the object may be
/// created in the workdir (no default ACL there) and because the daemon's
/// own process umask also stripped the creation mode (sudo's 0077 made
/// every agent file 0600). It runs before the chown: afterwards a daemon
/// without CAP_FOWNER may no longer change the mode or the ACLs.
std::expected<void, FsError> OverlayInner::init_created_object(NodeId parent_id, int fd,
                                                              uint32_t mode, uint32_t umask,
                                                              bool is_dir,
                                                              const OverlayConfig& config) const {
    std::optional<std::string> default_acl = parent_default_acl(parent_id, config);
    if (!default_acl) {
        return sys::fchmod(fd, mode & ~umask & 07777);
    }
    auto masq = acl_create_masq(*default_acl, mode & 07777);
    if (masq) {
        auto& [access, new_mode, extended] = *masq;
        if (auto r = sys::fchmod(fd, new_mode); !r) {
            return std::unexpected(r.error());
        }
        if (extended) {
            auto r = sys::fsetxattr(fd, ACL_ACCESS_XATTR, access, 0);
            if (!r) {
                return std::unexpected(r.error());
            }
        }
    } else {
        // An unparsable default ACL: the mode the kernel would give
        // without one, and no ACL rather than a guessed one.
        if (auto r = sys::fchmod(fd, mode & ~umask & 07777); !r) {
            return std::unexpected(r.error());
        }
    }
    if (is_dir) {
        auto r = sys::fsetxattr(fd, ACL_DEFAULT_XATTR, *default_acl, 0);
        if (!r) {
            return std::unexpected(r.error());
        }
    }
    return {};
}

/// Insert a child node into the arena and register it under the parent.
/// Avoids the `unwrap()` pattern on re-reading child name / parent from the arena.
NodeId OverlayInner::insert_child_node(NodeId parent_id, OvlNode child) {
    std::string name = child.name;
    const NodeId child_id = nodes.insert(std::move(child));
    if (OvlNode* parent = nodes.get_mut(parent_id)) {
        parent->insert_child(std::move(name), child_id);
    }
    return child_id;
}

/// Build a child path from parent path and child name.
std::string OverlayInner::child_path(std::string_view parent_path, std::string_view name) {
    if (parent_path == ".") {
        return std::string(name);
    }
    std::string path(parent_path);
    path.push_back('/');
    path.append(name);
    return path;
}

/// Check if an entry is whiteout via .wh.<name> file on a given layer.
bool OverlayInner::is_wh_file(size_t layer_idx, std::string_view parent_path,
                              std::string_view name) const {
    std::string wh_path;
    if (parent_path == ".") {
        wh_path = ".wh.";
    } else {
        wh_path.assign(parent_path);
        wh_path.append("/.wh.");
    }
    wh_path.append(name);
    auto r = layers[layer_idx].ds->file_exists(wh_path);
    return r && *r;
}

/// Check if a name is a .wh. prefix whiteout entry (e.g. ".wh.foo" whiteouts "foo").
/// Returns the whited-out name, or None if not a whiteout prefix.
std::optional<std::string_view> OverlayInner::wh_prefix_name(std::string_view name) {
    if (starts_with(name, ".wh.") && name != xattr::OPAQUE_WHITEOUT) {
        return name.substr(4);
    }
    return std::nullopt;
}

/// Check if a stat result represents a char device (0,0) whiteout.
bool OverlayInner::is_chardev_whiteout(const sys::Stat& st) {
    return (st.st_mode & S_IFMT) == S_IFCHR && major(st.st_rdev) == 0 && minor(st.st_rdev) == 0;
}

/// Look up a node by FUSE inode number. Returns the NodeId.
std::optional<NodeId> OverlayInner::lookup_node_id(uint64_t ino) const {
    if (ino == INodeNo::ROOT.v) {
        return root_id;
    }
    // Pick the lowest live NodeId (skip removed hardlink nodes).  Using the
    // minimum rather than the hash-set iteration order makes resolution
    // deterministic when several nodes share one inode (upper hardlinks).
    const OvlIno* ovl_ino = inodes.fuse_to_ino(ino);
    if (ovl_ino == nullptr) {
        return std::nullopt;
    }
    std::optional<NodeId> best;
    for (const NodeId& id : ovl_ino->nodes) {
        if (!nodes.contains_key(id)) {
            continue;
        }
        if (!best || id.value < best->value) {
            best = id;
        }
    }
    return best;
}

/// Stat a node using a pre-computed path.
std::expected<sys::Stat, FsError> OverlayInner::do_stat_with_path(const OvlNode& node, int fd,
                                                                 std::string_view path) const {
    auto layer_r = layer(node.layer_idx);
    if (!layer_r) {
        return std::unexpected(layer_r.error());
    }
    const OvlLayer* layer = *layer_r;
    if (fd >= 0) {
        return layer->ds->fstat(fd, path, STATX_BASIC_STATS);
    }
    if (node.hidden) {
        // hidden_path is always a counter string (valid UTF-8)
        const std::string& hp = node.hidden_path.value_or(std::string());
        auto c_path = cstr(hp);
        if (!c_path) {
            return std::unexpected(c_path.error());
        }
        return sys::fstatat(node.hidden_dirfd, *c_path, AT_SYMLINK_NOFOLLOW);
    }
    return layer->ds->statat(path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
}

/// Get the inode number for a node with a pre-computed path.
/// Avoids redundant path computation when the caller already has the path.
uint64_t OverlayInner::get_st_ino_with_path(const OvlNode& node, std::string_view path,
                                            const OverlayConfig& config) const {
    uint64_t ino = node.tmp_ino;
    if (config.nfs_filehandles != 0) {
        auto layer_r = layer(node.layer_idx);
        if (!layer_r) {
            return node.tmp_ino;
        }
        const uint64_t fh = (*layer_r)->ds->get_nfs_filehandle(path);
        ino = fh != 0 ? fh : node.tmp_ino;
    }
    const uint64_t fused = compute_fuse_ino(ino, node.tmp_dev, ino_passthrough);
    if (config.ino_t_32) {
        return static_cast<uint64_t>(static_cast<uint32_t>(fused));
    }
    return fused;
}

size_t OverlayInner::get_fs_namemax() const {
    if (layers.empty()) {
        return 251;
    }
    const int fd = layers[0].root_fd();
    auto svfs = sys::fstatvfs(fd);
    if (svfs) {
        const size_t namemax = svfs->f_namemax;
        // Reserve space for ".wh." whiteout prefix (4 chars)
        return namemax > 4 ? namemax - 4 : namemax;
    }
    return 251;
}

/// Full stat with UID/GID mapping and nlink computation, using a pre-computed path.
std::expected<sys::Stat, FsError> OverlayInner::rpl_stat_with_path(NodeId node_id, int fd,
                                                                  const OverlayConfig& config,
                                                                  std::string_view path) const {
    const OvlNode* node = nodes.get(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    auto st_r = do_stat_with_path(*node, fd, path);
    if (!st_r) {
        return std::unexpected(st_r.error());
    }
    sys::Stat st2 = *st_r;
    const uint64_t real_ino = st2.st_ino;
    const uint64_t real_dev = st2.st_dev;

    // Apply stat override from xattr (must be before UID/GID mapping)
    auto layer_r = layer(node->layer_idx);
    if (!layer_r) {
        return std::unexpected(layer_r.error());
    }
    const OvlLayer* layer = *layer_r;
    if (layer->stat_override_mode() != StatOverrideMode::None) {
        std::ignore = override_mode(*layer, fd, path, st2);
    }

    present_ids(st2, config);

    st2.st_ino = get_st_ino_with_path(*node, path, config);

    // Compute nlink
    if (node->is_loaded() && node->n_links > 0) {
        st2.st_nlink = node->n_links;
    } else if (node->is_dir()) {
        if (config.static_nlink) {
            st2.st_nlink = 1;
        } else {
            uint64_t nlink = 2;
            if (const FxHashMap* children = node->children()) {
                for (const auto& [child_name, child_id] : *children) {
                    (void)child_name;
                    const OvlNode* child = nodes.get(child_id);
                    if (child != nullptr && child->is_dir()) {
                        nlink += 1;
                    }
                }
            }
            st2.st_nlink = nlink;
        }
    } else {
        // Count hardlinks via inode table
        if (node->tmp_ino != 0) {
            const InodeKey key{node->tmp_ino, node->tmp_dev};
            if (const OvlIno* ovl_ino = inodes.get_by_key(key)) {
                uint64_t count = 0;
                for (const NodeId& id : ovl_ino->nodes) {
                    if (nodes.contains_key(id)) {
                        count += 1;
                    }
                }
                if (count > 0) {
                    st2.st_nlink = count;
                }
            }
        }
    }

    // private_lower_links: a regular file served from a lower layer is
    // reported as a file of its own (st_nlink 1, an st_ino derived from
    // its path), so files that share one inode across or within the
    // lower layers (a deduplicating store) look like a fresh checkout's:
    // cp -a, tar and rsync -H see no hard links between them. An upper
    // regular file reports its own upper inode (from this stat, never the
    // node's remembered lower inode, which after a copy-up is the store's
    // shared one): stable across remounts and link-count changes; it
    // changes once, at the copy-up.
    if (config.private_lower_links && (st2.st_mode & S_IFMT) == S_IFREG) {
        if (node->layer_idx != 0) {
            st2.st_nlink = 1;
            st2.st_ino = private_lower_ino(path);
        } else {
            st2.st_ino = private_upper_ino(real_ino, real_dev, ino_passthrough);
        }
    }

    return st2;
}

/// Full stat with UID/GID mapping and nlink computation (computes path internally).
std::expected<sys::Stat, FsError> OverlayInner::rpl_stat(NodeId node_id, int fd,
                                                        const OverlayConfig& config) const {
    const OvlNode* node = nodes.get(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError::from_errno(ENOENT));
    }
    std::string path;
    if (node->hidden) {
        path = node->hidden_path.value_or(std::string());
    } else {
        path = node_path(node_id);
    }
    return rpl_stat_with_path(node_id, fd, config, path);
}

std::optional<FileAttr> OverlayInner::do_getattr(NodeId node_id, const OverlayConfig& config) const {
    auto st = rpl_stat(node_id, -1, config);
    if (!st) {
        return std::nullopt;
    }
    return stat_to_attr(*st);
}

void OverlayInner::ensure_root_loaded(const OverlayConfig& config) {
    const OvlNode* root = nodes.get(root_id);
    if (root == nullptr || root->is_loaded()) {
        return;
    }
    load_dir_entries(root_id, ".", config);
}


// ---- Helper functions (overlay.rs 1234-1269) ----

/// Convert a libc::stat to fuser::FileAttr.
FileAttr stat_to_attr(const sys::Stat& st) {
    const FileType kind = mode_to_filetype(static_cast<uint32_t>(st.st_mode));
    // Rust: UNIX_EPOCH + Duration::new(secs, nsecs). A stat hands out (seconds, nanoseconds)
    // pairs, i.e. exactly struct timespec, so the sum is the tree's one timespec-to-instant
    // conversion (fuse/time.hpp) instead of a second hand-rolled spelling of it.
    FileAttr attr{};
    attr.ino = INodeNo(static_cast<uint64_t>(st.st_ino));
    attr.size = static_cast<uint64_t>(st.st_size);
    attr.blocks = static_cast<uint64_t>(st.st_blocks);
    attr.atime = fuse::ll::time_from_timespec(st.st_atim);
    attr.mtime = fuse::ll::time_from_timespec(st.st_mtim);
    attr.ctime = fuse::ll::time_from_timespec(st.st_ctim);
    attr.crtime = fuse::UNIX_EPOCH;
    attr.kind = kind;
    attr.perm = static_cast<uint16_t>(st.st_mode & 07777);
    attr.nlink = static_cast<uint32_t>(st.st_nlink);
    attr.uid = st.st_uid;
    attr.gid = st.st_gid;
    attr.rdev = static_cast<uint32_t>(st.st_rdev);
    attr.blksize = static_cast<uint32_t>(st.st_blksize);
    attr.flags = 0;
    return attr;
}

FileType mode_to_filetype(uint32_t mode) {
    switch (mode & S_IFMT) {
    case S_IFDIR:
        return FileType::Directory;
    case S_IFREG:
        return FileType::RegularFile;
    case S_IFLNK:
        return FileType::Symlink;
    case S_IFBLK:
        return FileType::BlockDevice;
    case S_IFCHR:
        return FileType::CharDevice;
    case S_IFIFO:
        return FileType::NamedPipe;
    case S_IFSOCK:
        return FileType::Socket;
    default:
        return FileType::RegularFile;
    }
}

// ---- Stat override and path helpers (overlay.rs 5303-5664) ----

/// Apply stat override from xattr if the layer has a stat_override_mode set.
/// Only applies to regular files and directories (matching C behavior).
/// Format: "uid:gid:mode" or "uid:gid:mode:type"
std::expected<void, FsError> override_mode(const OvlLayer& layer, int fd, std::string_view path,
                                           sys::Stat& st) {
    const uint32_t file_type = static_cast<uint32_t>(st.st_mode) & S_IFMT;
    if (file_type != S_IFDIR && file_type != S_IFREG) {
        return {};
    }

    std::string_view xattr_name;
    switch (layer.stat_override_mode()) {
    case StatOverrideMode::None:
        return {};
    case StatOverrideMode::User:
    case StatOverrideMode::Containers:
        xattr_name = XATTR_OVERRIDE_CONTAINERS_STAT;
        break;
    case StatOverrideMode::Privileged:
        xattr_name = XATTR_PRIVILEGED_OVERRIDE_STAT;
        break;
    }

    std::array<uint8_t, 64> buf{};
    size_t len = 0;
    if (fd >= 0) {
        auto n = sys::fgetxattr(fd, xattr_name, buf);
        if (!n) {
            if (n.error().err == ENODATA || n.error().err == ENOTSUP) {
                return {};
            }
            return std::unexpected(n.error());
        }
        len = *n;
    } else {
        auto n = layer.ds->getxattr(path, xattr_name, buf);
        if (!n) {
            if (n.error().err == ENODATA || n.error().err == ENOTSUP) {
                return {};
            }
            return std::unexpected(n.error());
        }
        len = *n;
    }

    // std::str::from_utf8(&buf[..len]).map_err(|_| FsError(EINVAL))
    if (len > buf.size() ||
        !is_valid_utf8(std::string_view(reinterpret_cast<const char*>(buf.data()), len))) {
        return std::unexpected(FsError::from_errno(EINVAL));
    }
    const std::string_view s(reinterpret_cast<const char*>(buf.data()), len);
    return parse_and_apply_override(s, st);
}

/// Parse uid, gid, mode from an existing override xattr string,
/// falling back to the stat struct values if parsing fails.
std::array<uint32_t, 3> parse_override_fields(std::string_view s, const sys::Stat& st) {
    const std::vector<std::string_view> parts = splitn_colon(s, 4);
    if (parts.size() < 3) {
        return {st.st_uid, st.st_gid, static_cast<uint32_t>(st.st_mode) & 07777};
    }
    const uint32_t uid = parse_u32(parts[0]).value_or(st.st_uid);
    const uint32_t gid = parse_u32(parts[1]).value_or(st.st_gid);
    const uint32_t mode =
        parse_octal_u32(parts[2]).value_or(static_cast<uint32_t>(st.st_mode) & 07777);
    return {uid, gid, mode};
}

/// Parse "uid:gid:mode[:type]" and apply to stat struct.
std::expected<void, FsError> parse_and_apply_override(std::string_view s, sys::Stat& st) {
    const std::vector<std::string_view> parts = splitn_colon(s, 4);
    if (parts.size() < 3) {
        return std::unexpected(FsError::from_errno(EINVAL));
    }

    auto uid_r = parse_u32(parts[0]);
    if (!uid_r) {
        return std::unexpected(FsError::from_errno(EINVAL));
    }
    auto gid_r = parse_u32(parts[1]);
    if (!gid_r) {
        return std::unexpected(FsError::from_errno(EINVAL));
    }
    auto mode_r = parse_octal_u32(parts[2]);
    if (!mode_r) {
        return std::unexpected(FsError::from_errno(EINVAL));
    }
    const uint32_t uid = *uid_r;
    const uint32_t gid = *gid_r;
    const uint32_t mode = *mode_r;

    uint32_t final_mode = 0;
    if (parts.size() == 4) {
        const std::string_view type_str = parts[3];
        if (starts_with(type_str, "dir")) {
            final_mode = mode | S_IFDIR;
        } else if (starts_with(type_str, "file")) {
            final_mode = mode | S_IFREG;
        } else if (starts_with(type_str, "symlink")) {
            final_mode = mode | S_IFLNK;
        } else if (starts_with(type_str, "pipe")) {
            final_mode = mode | S_IFIFO;
        } else if (starts_with(type_str, "socket")) {
            final_mode = mode | S_IFSOCK;
        } else if (auto rest = strip_prefix(type_str, "block")) {
            if (auto dev = parse_device(*rest)) {
                st.st_rdev = *dev;
            }
            final_mode = mode | S_IFBLK;
        } else if (auto rest = strip_prefix(type_str, "char")) {
            if (auto dev = parse_device(*rest)) {
                st.st_rdev = *dev;
            }
            final_mode = mode | S_IFCHR;
        } else {
            return std::unexpected(FsError::from_errno(EINVAL));
        }
    } else {
        final_mode = mode | (static_cast<uint32_t>(st.st_mode) & S_IFMT);
    }

    st.st_uid = uid;
    st.st_gid = gid;
    st.st_mode = final_mode;
    return {};
}

/// Parse "MAJ:MIN" device string into a dev_t.
std::optional<uint64_t> parse_device(std::string_view s) {
    const std::vector<std::string_view> parts = splitn_colon(s, 2);
    if (parts.size() != 2) {
        return std::nullopt;
    }
    auto maj = parse_u32(parts[0]);
    if (!maj) {
        return std::nullopt;
    }
    auto min = parse_u32(parts[1]);
    if (!min) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(makedev(*maj, *min));
}

/// The st_ino private_lower_links reports for the lower file at PATH: an
/// FNV-1a hash of the path in 0x4000.. (bit 62 set, bit 63 clear: apart
/// from the inode table's fallback range 0x8000..).
uint64_t private_lower_ino(std::string_view path) {
    uint64_t h = 0xcbf29ce484222325ULL;
    size_t i = 0;
    while (i < path.size() && path[i] == '/') {
        ++i;
    }
    for (; i < path.size(); ++i) {
        h ^= static_cast<uint64_t>(static_cast<unsigned char>(path[i]));
        h *= 0x00000100000001b3ULL;
    }
    return (h & 0x3fffffffffffffffULL) | 0x4000000000000000ULL;
}

/// The st_ino private_lower_links reports for an upper regular file: its
/// own inode, mapped below 2^62 (bits 62 and 63 clear), so it can never
/// equal a lower file's path inode (private_lower_ino: bit 62 set, bit 63
/// clear). A raw inode at or above 2^62, or a hashed one (layers on several
/// devices), is folded into the range.
uint64_t private_upper_ino(uint64_t ino, uint64_t dev, bool same_device) {
    const uint64_t v = compute_fuse_ino(ino, dev, same_device);
    if (v < (1ULL << 62)) {
        return v;
    }
    const uint64_t folded = (v ^ (v >> 62)) & ((1ULL << 62) - 1);
    return folded > 2 ? folded : 2; // .max(2)
}

/// An overlay path without its leading '/'.
std::string_view trim_rel(std::string_view path) {
    std::string_view p = path;
    while (!p.empty() && p.front() == '/') {
        p.remove_prefix(1);
    }
    return p;
}

/// PATH with `.` and `..` components resolved lexically.
///
/// Rust `path.components()` visits a leading "/" as RootDir and each name as a
/// Normal component; ParentDir pops the last component and CurDir is dropped.
/// The result is a path with no redundant `.`/`..`; a Pop on an empty path (or
/// on the root) leaves it unchanged, exactly like Rust's PathBuf::pop.
std::string lexical_normalize(std::string_view path) {
    std::vector<std::string> comps;
    const bool absolute = !path.empty() && path.front() == '/';
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        size_t j = i;
        while (j < path.size() && path[j] != '/') {
            ++j;
        }
        if (j == i) {
            break;
        }
        const std::string_view c = path.substr(i, j - i);
        i = j;
        if (c == ".") {
            continue;
        }
        if (c == "..") {
            // Rust PathBuf::pop(): removes the last component, and on an empty
            // path (or the root) returns false and leaves the path as it is --
            // ".." beyond the start disappears, it is never kept.
            if (!comps.empty()) {
                comps.pop_back();
            }
            continue;
        }
        comps.emplace_back(c);
    }
    // Rust PathBuf::new() is the empty path: with no components left the
    // answer is "" for a relative path and "/" for an absolute one, never ".".
    std::string out;
    if (absolute) {
        out.push_back('/');
    }
    for (size_t k = 0; k < comps.size(); ++k) {
        if (k > 0) {
            out.push_back('/');
        }
        out.append(comps[k]);
    }
    return out;
}

} // namespace ovl
