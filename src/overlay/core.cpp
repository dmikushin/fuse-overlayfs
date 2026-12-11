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
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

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

std::chrono::nanoseconds OverlayFs::timeout() const {
    return fuse::secs_f64(config.timeout); // Duration::from_secs_f64
}

/// Allocate a file handle and store the fd.
uint64_t OverlayFs::alloc_fh(std::shared_ptr<sys::UniqueFd> fd, BusyHold& busy_hold) {
    const uint64_t fh = next_fh.fetch_add(1, std::memory_order_relaxed);
    busy_hold.keep();
    {
        std::lock_guard<std::mutex> guard(open_files_mutex);
        open_files[fh] = std::move(fd);
    }
    return fh;
}

/// Allocate a directory handle and store it.
uint64_t OverlayFs::alloc_dh(DirHandle handle, BusyHold& busy_hold) {
    const uint64_t dh = next_dh.fetch_add(1, std::memory_order_relaxed);
    busy_hold.keep();
    {
        std::lock_guard<std::mutex> guard(open_dirs_mutex);
        open_dirs[dh] = std::make_shared<DirHandle>(std::move(handle));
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
    return it->second;
}

} // namespace ovl
