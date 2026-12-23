// SPDX-License-Identifier: GPL-2.0-or-later
//
// OverlayFs FUSE operations on inode attributes: init, destroy, lookup, forget,
// getattr, setattr, readlink.
//
// Translated from src/overlay.rs lines 2511-3112 (commit 04ca1ff), function by
// function and in the same order. The methods belong to the one class declared
// in src/overlay.hpp (owner: ovcore); the FUSE surface they are written against
// is src/fuse/fuse.hpp (owner: glue), a libfuse3 adapter shaped like fuser 0.17.
//
// setattr carries three things whose reasons live in the history of
// overlay.rs (read with `git log -L2762,3088:src/overlay.rs`):
//   - protect= entries and the mount root's own mode/owner are refused with
//     EPERM before anything is touched (4fbfabd, 93a7a12: a chmod 0 of the root
//     made the whole upper unreadable, a hard link to .git a way around it);
//   - a truncation that shrinks the caller's own file copies its content into
//     the trash first, and a failure below discards that entry (4c80750,
//     12b9851 F-3: O_TRUNC/truncate/ftruncate emptied an upper-only file with
//     no copy);
//   - max_upper_bytes: extending a file reserves the new size (holes are
//     charged), shrinking gives the difference back (ad78737, a495c84 F5/F8:
//     a store into a hole reaches the daemon only at writeback, where a
//     refusal loses the data silently);
//   - SUID/SGID are cleared after a truncation (311ff4f: the kernel VFS
//     clearing is bypassed for FUSE).

#include "overlay.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "datasource.hpp"
#include "error.hpp"
#include "fuse/time.hpp"
#include "layer.hpp"
#include "log.hpp"
#include "node.hpp"
#include "quota.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/xattr.hpp"
#include "util.hpp"

namespace ovl {

namespace {

/// Rust: `u64::from(ino)` -- fuser's `impl From<INodeNo> for u64`.
uint64_t ino_u64(INodeNo ino) { return static_cast<uint64_t>(ino); }

/// Rust: `u64::from(fh_val)` -- fuser's `impl From<FileHandle> for u64`.
uint64_t fh_u64(FileHandle fh) { return static_cast<uint64_t>(fh); }

/// Rust: `t.duration_since(UNIX_EPOCH).unwrap_or_default()` -- a time before
/// the epoch becomes `Duration::ZERO`, which is (0 s, 0 ns).
struct timespec duration_since_epoch(const fuse::Instant &t) {
    return fuse::ll::timespec_from_time(t < fuse::UNIX_EPOCH ? fuse::UNIX_EPOCH : t);
}

/// Rust: `std::str::from_utf8(s).is_ok()` -- well-formed UTF-8 only: no
/// overlong forms, no surrogates, nothing above U+10FFFF.
bool utf8_valid(std::string_view s) {
    const auto *bytes = reinterpret_cast<const unsigned char *>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = bytes[i];
        size_t len;
        uint32_t cp;
        if (c < 0x80) {
            i += 1;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > n) {
            return false;
        }
        for (size_t k = 1; k < len; ++k) {
            const unsigned char cc = bytes[i + k];
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
            return false;
        }
        i += len;
    }
    return true;
}

/// Rust: `a.saturating_sub(b)` on u64.
uint64_t saturating_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

} // namespace

// ---------------------------------------------------------------------------
// init / destroy (overlay.rs 2512-2581)
// ---------------------------------------------------------------------------

std::expected<void, int> OverlayFs::init(const Request & /*req*/, KernelConfig &config) {
    LOG_DEBUG("init");

    (void)config.add_capabilities(
        InitFlags::FUSE_DONT_MASK_ | InitFlags::FUSE_SPLICE_READ_ | InitFlags::FUSE_SPLICE_WRITE_ |
        InitFlags::FUSE_SPLICE_MOVE_ | InitFlags::FUSE_PARALLEL_DIROPS_ |
        InitFlags::FUSE_HANDLE_KILLPRIV_ | InitFlags::FUSE_CACHE_SYMLINKS_ |
        InitFlags::FUSE_DO_READDIRPLUS_ | InitFlags::FUSE_READDIRPLUS_AUTO_);
    // Passthrough and writeback cache are mutually exclusive in the kernel.
    // Prefer passthrough when available (direct kernel I/O, zero FUSE overhead).
    // C++: `this->` because the parameter `config` shadows the member, as in Rust.
    const bool no_passthrough =
        std::getenv("FUSE_OVERLAYFS_NO_PASSTHROUGH") != nullptr || this->config.verify_cost ||
        this->config.control.has_value();
    // Passthrough bypasses FUSE for data I/O, so the FUSE fsync handler is
    // never called.  When fsync=0 (volatile mode) we rely on FUSE returning
    // ENOSYS to suppress fsyncs.  Passthrough would defeat that optimisation.
    bool passthrough;
    if (no_passthrough) {
        LOG_INFO("FUSE passthrough disabled by FUSE_OVERLAYFS_NO_PASSTHROUGH, verify_cost or "
                 "control");
        passthrough = false;
    } else if (!this->config.fsync) {
        LOG_INFO("FUSE passthrough disabled: incompatible with volatile (fsync=0) mode");
        passthrough = false;
    } else {
        (void)config.add_capabilities(InitFlags::FUSE_PASSTHROUGH_);
        (void)config.set_max_stack_depth(2);
        passthrough = config.capabilities().contains(InitFlags::FUSE_PASSTHROUGH_);
    }
    if (this->config.control) {
        // Room between what is usually in work and the point where the kernel
        // holds write-backs back, which a snapshot has to rule out
        // (fuse/barrier.hpp).
        (void)config.set_max_background(1024);
    }
    // max_upper_bytes: no writeback cache. With it a buffered write() or
    // a store into a shared mapping reaches this daemon only at
    // writeback, after the writer was told it succeeded: a refusal there
    // loses the data with no error (quota.rs).
    if (quota::active() && this->config.writeback) {
        LOG_INFO("writeback cache off: max_upper_bytes must refuse growth in the write() call "
                 "itself");
    }
    if (!passthrough && this->config.writeback && !quota::active()) {
        (void)config.add_capabilities(InitFlags::FUSE_WRITEBACK_CACHE_);
    }
    if (!this->config.noacl) {
        (void)config.add_capabilities(InitFlags::FUSE_POSIX_ACL_);
    }
    {
        auto inner = this->inner.read();
        if (!inner->ino_passthrough && this->config.nfs_filehandles == 0) {
            (void)config.add_capabilities(InitFlags::FUSE_NO_EXPORT_SUPPORT_);
        }
    }
    this->passthrough_enabled.store(passthrough, std::memory_order_relaxed);
    // C++: node.rs `node::STAT_PASSTHROUGH` is ovl::STAT_PASSTHROUGH (node.hpp).
    STAT_PASSTHROUGH.store(passthrough, std::memory_order_relaxed);
    LOG_INFO("FUSE passthrough: {}", passthrough ? "enabled" : "not supported by kernel");
    return {};
}

void OverlayFs::destroy() { LOG_DEBUG("destroy"); }

// ---------------------------------------------------------------------------
// lookup (overlay.rs 2583-2727)
// ---------------------------------------------------------------------------

void OverlayFs::lookup(const Request & /*req*/, INodeNo parent, std::string_view name,
                       ReplyEntry reply) {
    // C++: Rust shadows the parameter with `let parent = u64::from(parent);`.
    const uint64_t parent_ino = ino_u64(parent);
    LOG_DEBUG("lookup(parent={}, name={})", parent_ino, from_utf8_lossy(name));

    if (name.starts_with(".wh.")) {
        reply.error(Errno::ENOENT_);
        return;
    }

    const std::chrono::nanoseconds timeout = this->timeout();

    // FAST PATH: read lock for cache hits (child exists + inode registered).
    // Avoids serializing all lookups behind a write lock.
    {
        auto inner = this->inner.read();
        const std::optional<NodeId> parent_id = inner->lookup_node_id(parent_ino);
        if (parent_id) {
            // Fast-path whiteout check: name is known-deleted
            const OvlNode *p = inner->nodes.get(*parent_id);
            if (p != nullptr && p->is_whiteout(name)) {
                reply.error(Errno::ENOENT_);
                return;
            }
        }
        if (parent_id) {
            const OvlNode *p = inner->nodes.get(*parent_id);
            const std::optional<NodeId> child_id =
                p != nullptr ? p->get_child(name) : std::optional<NodeId>{};
            if (child_id) {
                const OvlNode *node = inner->nodes.get(*child_id);
                if (node == nullptr || node->hidden) {
                    reply.error(Errno::ENOENT_);
                    return;
                }
                const auto registered =
                    inner->inodes.lookup_registered(*child_id, node->tmp_ino, node->tmp_dev);
                if (registered) {
                    const uint64_t fuse_ino = registered->first;
                    const InodeKey lookup_key = registered->second;
                    const std::string path = inner->node_path(*child_id);
                    if (auto st = inner->rpl_stat_with_path(*child_id, -1, this->config, path)) {
                        inner->inodes.inc_lookup(lookup_key);
                        const std::chrono::nanoseconds entry_ttl =
                            inner->inodes.is_underlying_hardlink(fuse_ino)
                                ? std::chrono::nanoseconds::zero()
                                : timeout;
                        FileAttr attr = stat_to_attr(*st);
                        attr.ino = INodeNo(fuse_ino);
                        reply.entry(entry_ttl, attr, Generation(0));
                        return;
                    }
                }
            }
        }
    }

    // SLOW PATH: write lock (cache miss, first inode registration, dir reload).
    auto inner = this->inner.write();

    const std::optional<NodeId> looked_up =
        inner->do_lookup_file(parent_ino, std::optional<std::string_view>(name), this->config);
    if (!looked_up) {
        LOG_DEBUG("lookup({}, {}) -> ENOENT (no node)", parent_ino, dbg(from_utf8_lossy(name)));
        reply.error(Errno::ENOENT_);
        return;
    }
    const NodeId node_id = *looked_up;

    if (inner->is_whiteout_or_missing(node_id)) {
        LOG_DEBUG("lookup({}, {}) -> ENOENT (whiteout)", parent_ino, dbg(from_utf8_lossy(name)));
        reply.error(Errno::ENOENT_);
        return;
    }

    {
        const OvlNode *n = inner->nodes.get(node_id);
        const bool is_dir_node = n != nullptr && n->is_dir();
        if (!this->config.static_nlink && is_dir_node &&
            !inner->reload_dir(node_id, this->config)) {
            reply.error(Errno::EIO_);
            return;
        }
    }

    auto st = inner->rpl_stat(node_id, -1, this->config);
    if (!st) {
        reply.error(Errno::from_i32(st.error().err));
        return;
    }

    auto node = inner->node(node_id);
    if (!node) {
        reply.error(Errno::from_i32(node.error().err));
        return;
    }
    const uint64_t tmp_ino = (*node)->tmp_ino;
    const uint64_t tmp_dev = (*node)->tmp_dev;
    const bool is_lower = inner->layers[(*node)->layer_idx].low;

    // Register unconditionally.  The Rust oracle this was translated from fell
    // back to `fuse_ino = INodeNo::ROOT` when tmp_ino == 0 and the node was
    // not a directory; that hands the kernel a reserved nodeid in an entry
    // reply.  fs/fuse/dir.c fuse_lookup_name(): "Zero nodeid is same as
    // -ENOENT, but with valid timeout" -- a zero nodeid leaves a negative
    // dentry that fuse_dentry_revalidate keeps valid for the entry timeout
    // (1e9 s by default), so the name stays ENOENT forever; nodeid
    // FUSE_ROOT_ID marks the root inode FUSE_I_BAD in fuse_iget() and
    // fuse_lookup() then answers EIO.  A node can have tmp_ino == 0 (the layer
    // reported d_ino 0, or the scan's statat failed and fell back to d_ino; see
    // load_dir_impl in src/overlay/dir.cpp); InodeTable::register_node gives
    // such a node its own synthetic Fuse inode, and every path through it
    // yields a value >= 2 (compute_fuse_ino maps 0/1 away and the loops skip
    // them), so the invariant holds here without a reserved-id branch.
    OverlayInner &oi = *inner;
    auto registered = oi.inodes.register_node(oi.nodes, node_id, tmp_ino, tmp_dev,
                                              static_cast<uint32_t>(st->st_mode), is_lower);
    if (!registered) {
        reply.error(Errno::ENOMEM_);
        return;
    }
    const uint64_t fuse_ino = registered->first;
    if (fuse_ino == 0 || fuse_ino == INodeNo::ROOT.v) {
        // Unreachable by construction (register_node never returns 0 or 1);
        // refuse rather than send the kernel a reserved nodeid.
        reply.error(Errno::EIO_);
        return;
    }
    oi.inodes.inc_lookup(registered->second);

    const std::chrono::nanoseconds entry_ttl =
        inner->inodes.is_underlying_hardlink(fuse_ino) ? std::chrono::nanoseconds::zero() : timeout;
    FileAttr attr = stat_to_attr(*st);
    attr.ino = INodeNo(fuse_ino);
    reply.entry(entry_ttl, attr, Generation(0));
}

// ---------------------------------------------------------------------------
// forget (overlay.rs 2729-2734)
// ---------------------------------------------------------------------------

void OverlayFs::forget(const Request & /*req*/, INodeNo ino, uint64_t nlookup) {
    const uint64_t ino_val = ino_u64(ino);
    LOG_DEBUG("forget(ino={}, nlookup={})", ino_val, nlookup);
    auto inner = this->inner.write();
    inner->inodes.forget(ino_val, nlookup);
}

// ---------------------------------------------------------------------------
// getattr (overlay.rs 2736-2760)
// ---------------------------------------------------------------------------

void OverlayFs::getattr(const Request & /*req*/, INodeNo ino, std::optional<FileHandle> /*fh*/,
                        ReplyAttr reply) {
    const uint64_t ino_val = ino_u64(ino);
    LOG_DEBUG("getattr(ino={})", ino_val);

    if (ino_val == INodeNo::ROOT.v) {
        // Need write lock for ensure_root_loaded, upgrade
        // C++: the Rust code took the read lock before this test and dropped it
        // here ("upgrade"); the branch is decided from INO alone, so the read
        // guard is never needed and the write lock is taken directly.
        auto inner = this->inner.write();
        inner->ensure_root_loaded(this->config);
        auto st = inner->rpl_stat(inner->root_id, -1, this->config);
        if (st) {
            reply.attr(this->timeout(), stat_to_attr(*st));
        } else {
            reply.error(Errno::from_i32(st.error().err));
        }
        return;
    }

    auto inner = this->inner.read();
    auto node_id = inner->resolve_node(ino_val);
    if (!node_id) {
        reply.error(Errno::from_i32(node_id.error().err));
        return;
    }
    auto st = inner->rpl_stat(*node_id, -1, this->config);
    if (st) {
        reply.attr(this->timeout(), stat_to_attr(*st));
    } else {
        reply.error(Errno::from_i32(st.error().err));
    }
}

// ---------------------------------------------------------------------------
// setattr (overlay.rs 2762-3087)
// ---------------------------------------------------------------------------

void OverlayFs::setattr(const Request & /*req*/, INodeNo ino, std::optional<uint32_t> mode,
                        std::optional<uint32_t> uid, std::optional<uint32_t> gid,
                        std::optional<uint64_t> size, std::optional<TimeOrNow> atime,
                        std::optional<TimeOrNow> mtime, std::optional<fuse::Instant> /*ctime*/,
                        std::optional<FileHandle> fh, std::optional<fuse::Instant> /*crtime*/,
                        std::optional<fuse::Instant> /*chgtime*/,
                        std::optional<fuse::Instant> /*bkuptime*/,
                        std::optional<BsdFileFlags> /*flags*/, ReplyAttr reply) {
    const auto pass = gate.enter();
    // The mount root's own mode and owner: a chmod 0 of the root made
    // the whole upper unreadable (the protected entries with it).
    if (!this->config.protect.empty() && ino_u64(ino) == 1 && (mode || uid || gid)) {
        reply.error(Errno::EPERM_);
        return;
    }
    if ((mode || uid || gid || size) && this->protected_inode(ino_u64(ino))) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t ino_val = ino_u64(ino);
    LOG_DEBUG("setattr(ino={})", ino_val);
    // A truncation that shrinks the caller's own (upper-only) file keeps
    // its old content in the trash first (copy-on-truncate), after the
    // checks above: a refused truncation keeps nothing, and a failure
    // below discards the entry.
    std::optional<Staged> trunc_staged;
    if (size) {
        auto staged = this->trash_before_truncate(ino_val, size);
        if (!staged) {
            reply.error(Errno::from_i32(staged.error()));
            return;
        }
        trunc_staged = std::move(*staged);
    }
    // Rust `macro_rules! bail!` (overlay.rs:2811-2819): discard a staged
    // truncation, reply the error, return. A lambda cannot return from the
    // enclosing function, so the Rust macro is kept as one.
#define OVL_OPSATTR_BAIL(err)                                                                      \
    do {                                                                                           \
        if (trunc_staged) {                                                                        \
            this->trash_discard(std::move(*trunc_staged));                                         \
            trunc_staged.reset();                                                                  \
        }                                                                                          \
        reply.error(Errno::from_i32(err));                                                         \
        return;                                                                                    \
    } while (false)
    auto inner = this->inner.write();

    auto node_id = inner->resolve_node(ino_val);
    if (!node_id) {
        OVL_OPSATTR_BAIL(node_id.error().err);
    }

    if (auto up = inner->get_node_up(*node_id); !up) {
        OVL_OPSATTR_BAIL(up.error().err);
    }

    const std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer) {
        OVL_OPSATTR_BAIL(node_layer.error().err);
    }
    const auto &[_node, layer] = *node_layer;
    (void)_node;

    // Get fd from file handle, or safely open the file by path.
    // We always use fd-based operations to avoid symlink traversal in path components.
    std::shared_ptr<sys::UniqueFd> fh_fd;
    if (fh) {
        fh_fd = this->get_file(fh_u64(*fh));
    }
    std::optional<sys::SafeFd> safe_fd;
    if (!fh_fd) {
        const int open_flags = O_NOFOLLOW | O_NONBLOCK | (size ? O_WRONLY : O_RDONLY);
        if (auto opened = layer->ds->openat(path, open_flags, 0)) {
            safe_fd = std::move(*opened);
        }
    }
    const int fd = fh_fd ? fh_fd->as_raw_fd() : (safe_fd ? safe_fd->as_raw_fd() : -1);

    // Apply time changes
    std::array<struct timespec, 2> times{};
    times[0].tv_sec = 0;
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = 0;
    times[1].tv_nsec = UTIME_OMIT;
    if (atime) {
        if (atime->is_now()) {
            times[0].tv_nsec = UTIME_NOW;
        } else {
            times[0] = duration_since_epoch(atime->time());
        }
    }
    if (mtime) {
        if (mtime->is_now()) {
            times[1].tv_nsec = UTIME_NOW;
        } else {
            times[1] = duration_since_epoch(mtime->time());
        }
    }
    if (times[0].tv_nsec != UTIME_OMIT || times[1].tv_nsec != UTIME_OMIT) {
        std::expected<void, FsError> result;
        if (fd >= 0) {
            result = sys::futimens(fd, times);
        } else {
            // Safely resolve parent for path-based fallback
            auto parent = sys::open_parent_safe_cstr(layer->ds->root_fd(), path);
            if (parent) {
                result = sys::utimensat(std::get<1>(*parent), std::get<2>(*parent), times,
                                        AT_SYMLINK_NOFOLLOW);
            } else {
                result = std::unexpected(parent.error());
            }
        }
        if (!result) {
            OVL_OPSATTR_BAIL(result.error().err);
        }
    }

    // When stat_override_mode is set, store uid/gid/mode in xattr
    // instead of calling fchown/fchmod (which fail in user namespaces).
    const StatOverrideMode stat_override_mode = layer->stat_override_mode();
    if (stat_override_mode != StatOverrideMode::None && (mode || uid || gid)) {
        // Get current stat to fill in unchanged fields
        std::expected<sys::Stat, FsError> current_st =
            fd >= 0 ? sys::fstat(fd) : layer->ds->statat(path, AT_SYMLINK_NOFOLLOW, 0xfff);
        if (!current_st) {
            OVL_OPSATTR_BAIL(current_st.error().err);
        }
        const sys::Stat &st = *current_st;
        // Read existing override xattr if present
        std::string_view xattr_name;
        switch (stat_override_mode) {
        case StatOverrideMode::User:
        case StatOverrideMode::Containers:
            xattr_name = XATTR_OVERRIDE_CONTAINERS_STAT;
            break;
        case StatOverrideMode::Privileged:
            xattr_name = XATTR_PRIVILEGED_OVERRIDE_STAT;
            break;
        case StatOverrideMode::None:
            // Rust: `StatOverrideMode::None => unreachable!()`. The condition
            // above excludes None; a process that must never abort (AGENTS.md)
            // refuses instead of panicking.
            OVL_OPSATTR_BAIL(EINVAL);
        }
        std::array<uint32_t, 3> cur{};
        if (fd >= 0) {
            std::array<uint8_t, 64> buf{};
            auto len = sys::fgetxattr(fd, xattr_name, buf);
            if (len) {
                const std::string_view s(reinterpret_cast<const char *>(buf.data()), *len);
                if (utf8_valid(s)) {
                    cur = parse_override_fields(s, st);
                } else {
                    cur = {st.st_uid, st.st_gid, static_cast<uint32_t>(st.st_mode & 07777)};
                }
            } else {
                cur = {st.st_uid, st.st_gid, static_cast<uint32_t>(st.st_mode & 07777)};
            }
        } else {
            cur = {st.st_uid, st.st_gid, static_cast<uint32_t>(st.st_mode & 07777)};
        }
        const uint32_t cur_uid = cur[0];
        const uint32_t cur_gid = cur[1];
        const uint32_t cur_mode = cur[2];

        const uint32_t new_uid = uid ? inner->map_uid(*uid, this->config) : cur_uid;
        const uint32_t new_gid = gid ? inner->map_gid(*gid, this->config) : cur_gid;
        const uint32_t new_mode = mode ? (*mode & 07777) : cur_mode;

        const std::string override_val = std::format("{}:{}:{:o}", new_uid, new_gid, new_mode);
        std::expected<void, FsError> result;
        if (fd >= 0) {
            result = sys::fsetxattr(fd, xattr_name, override_val, 0);
        } else {
            const std::string full_path = sys::proc_fd_path(inner->layers[0].ds->root_fd(), path);
            result = sys::lsetxattr(full_path, xattr_name, override_val, 0);
        }
        if (!result) {
            OVL_OPSATTR_BAIL(result.error().err);
        }
    } else {
        if (mode) {
            std::expected<void, FsError> result;
            if (fd >= 0) {
                result = sys::fchmod(fd, *mode);
            } else {
                auto parent = sys::open_parent_safe_cstr(layer->ds->root_fd(), path);
                if (parent) {
                    result = sys::fchmodat(std::get<1>(*parent), std::get<2>(*parent), *mode, 0);
                } else {
                    result = std::unexpected(parent.error());
                }
            }
            if (!result) {
                OVL_OPSATTR_BAIL(result.error().err);
            }
        }

        if (uid || gid) {
            const uint32_t new_uid = uid ? inner->map_uid(*uid, this->config) : UINT32_MAX;
            const uint32_t new_gid = gid ? inner->map_gid(*gid, this->config) : UINT32_MAX;
            std::expected<void, FsError> result;
            if (fd >= 0) {
                result = sys::fchown(fd, new_uid, new_gid);
            } else {
                auto parent = sys::open_parent_safe_cstr(layer->ds->root_fd(), path);
                if (parent) {
                    result = sys::fchownat(std::get<1>(*parent), std::get<2>(*parent), new_uid,
                                           new_gid, AT_SYMLINK_NOFOLLOW);
                } else {
                    result = std::unexpected(parent.error());
                }
            }
            if (!result) {
                OVL_OPSATTR_BAIL(result.error().err);
            }
        }
    }

    if (size) {
        const uint64_t new_size = *size;
        // max_upper_bytes: a truncation that extends the file reserves
        // the new size (holes are charged, see quota.rs); one that
        // shrinks it gives the difference back.
        std::optional<uint64_t> before;
        if (fd >= 0) {
            if (auto st = sys::fstat(fd)) {
                before = quota::allocated(*st);
            }
        }
        auto ticket =
            quota::reserve(saturating_sub(quota::size_charge(new_size), before.value_or(0)));
        if (!ticket) {
            OVL_OPSATTR_BAIL(ticket.error());
        }
        std::expected<void, FsError> result;
        if (fd >= 0) {
            result = sys::ftruncate(fd, static_cast<int64_t>(new_size));
        } else {
            auto parent = sys::open_parent_safe_cstr(layer->ds->root_fd(), path);
            if (parent) {
                const std::string full_path =
                    sys::proc_fd_path(std::get<1>(*parent), std::get<2>(*parent));
                // Rust 3049-3053: a path that cannot become a C string (an
                // embedded NUL) is EINVAL, not a syscall with a truncated name.
                auto c_path = cstr_bytes(full_path);
                if (c_path) {
                    result = sys::truncate(*c_path, static_cast<int64_t>(new_size));
                } else {
                    result = std::unexpected(FsError::from_errno(EINVAL));
                }
            } else {
                result = std::unexpected(parent.error());
            }
        }
        if (!result) {
            OVL_OPSATTR_BAIL(result.error().err);
        }
        std::optional<uint64_t> after;
        if (auto st = sys::fstat(fd)) {
            after = quota::allocated(*st);
        }
        if (before && after) {
            quota::settle(std::move(*ticket), saturating_sub(*after, *before));
            quota::release(saturating_sub(*before, *after));
        } else {
            // Rust: `drop(ticket); quota::freed();`
            {
                [[maybe_unused]] quota::Ticket dropped = std::move(*ticket);
            }
            quota::freed();
        }
        if (fd >= 0) {
            if (auto cleared = clear_suid_sgid(fd); !cleared) {
                OVL_OPSATTR_BAIL(cleared.error().err);
            }
        }
    }

    if (auto attr = inner->do_getattr(*node_id, this->config)) {
        reply.attr(this->timeout(), *attr);
    } else {
        reply.error(Errno::EIO_);
    }
#undef OVL_OPSATTR_BAIL
}

// ---------------------------------------------------------------------------
// readlink (overlay.rs 3089-3111)
// ---------------------------------------------------------------------------

void OverlayFs::readlink(const Request & /*req*/, INodeNo ino, ReplyData reply) {
    const uint64_t ino_val = ino_u64(ino);
    LOG_DEBUG("readlink(ino={})", ino_val);
    auto inner = this->inner.read();

    const std::optional<NodeId> node_id = inner->lookup_node_id(ino_val);
    if (!node_id) {
        reply.error(Errno::ENOENT_);
        return;
    }
    const std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer) {
        reply.error(Errno::from_i32(node_layer.error().err));
        return;
    }
    const auto &[_node, layer] = *node_layer;
    (void)_node;
    auto target = layer->ds->readlinkat(path);
    if (target) {
        reply.data(*target);
    } else {
        reply.error(Errno::from_i32(target.error().err));
    }
}

} // namespace ovl
