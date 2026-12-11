// SPDX-License-Identifier: GPL-2.0-or-later
//
// Removal and rename of the overlay filesystem, translated from src/overlay.rs
// (commit 04ca1ff):
//
//   1028-1030  whiteout_name
//   1032-1043  upper_meta
//   1045-1058  removal_release
//   1060-1110  do_rm
//   1112-1231  do_rm_locked
//   3384-3397  unlink
//   3399-3412  rmdir
//   3523-3894  rename
//
// DRAFT: written against the Rust names before src/overlay.hpp (ovcore) and
// src/fuse/fuse.hpp (glue) are in the tree; method names, fields and helpers
// are the Rust ones, and the deltas to the real declarations are fixed (and
// the file compiled) as soon as those headers land. No syscall is issued from
// this file: everything goes through sys:: (plan, section 3).
//
// Translation notes, used throughout:
//   * `let mut inner = self.inner.write();` -> `auto inner = self.inner_write();`
//     (`inner` is an OverlayInner&; the guard lives to the end of its block).
//   * `inner.nodes.get(&id)` -> `inner.nodes.get(id)` returning OvlNode* or
//     nullptr; `Option<&mut T>` -> `T*`, `Option<T>` -> std::optional<T>.
//   * `FsError(e)` -> `e` (int errno) so that `Err(e.0)` is `return e;`.
//   * `bail!(Errno::from_i32(e.0))` -> `bail_(e)` (the macro below), which
//     replies and returns from the method, exactly as the Rust macro does.

#include "overlay.hpp"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fuse/fuse.hpp"
#include "log.hpp"
#include "node.hpp"
#include "quota.hpp"
#include "sys/dir.hpp"
#include "sys/fs.hpp"
#include "sys/openat2.hpp"
#include "util.hpp"
#include "whiteout.hpp"

namespace ovl {

// ---------------------------------------------------------------------------
// overlay.rs 1028: protect= puts the names `.wh.*` out of reach.
// ---------------------------------------------------------------------------

/// With protect set: a name in the overlay's own whiteout namespace
/// (`.wh.*`) cannot be created or renamed to anywhere through the mount;
/// such a file would hide entries of the layers below after a remount.
bool OverlayFs::whiteout_name(std::string_view name) {
    return !config.protect.empty() && name.starts_with(".wh.");
}

// ---------------------------------------------------------------------------
// overlay.rs 1032-1058: the max_upper_bytes charge a removal gives back.
// ---------------------------------------------------------------------------

/// The upper-layer file's lstat behind NODE_ID (None: not on the upper).
std::optional<struct stat> OverlayFs::upper_meta(const OverlayInner &inner, NodeId node_id) {
    // let upperdir = self.config.upperdir.as_deref()?;
    if (!config.upperdir.has_value()) {
        return std::nullopt;
    }
    const std::string &upperdir = *config.upperdir;
    // if inner.nodes.get(&node_id)?.layer_idx != 0 || inner.upper_layer().is_none()
    const OvlNode *entry = inner.nodes.get(node_id);
    if (entry == nullptr || entry->layer_idx != 0 || inner.upper_layer() == nullptr) {
        return std::nullopt;
    }
    // std::fs::symlink_metadata(upperdir.join(trim_rel(&path))).ok()
    const std::string path = inner.node_path(node_id);
    const std::string_view rel = trim_rel(path);
    std::string joined(upperdir);
    if (!joined.empty() && joined.back() != '/') {
        joined.push_back('/');
    }
    joined.append(rel);
    auto st = sys::fstatat(AT_FDCWD, joined, AT_SYMLINK_NOFOLLOW);
    if (!st.has_value()) {
        return std::nullopt;
    }
    return st;
}

/// The max_upper_bytes charge the removal of the upper file behind
/// NODE_ID gives back: its whole charge when this is its last link in
/// the upper (a link the trash makes is the trash's, not counted by
/// max_upper_bytes), else nothing. Called before the trash links it.
uint64_t OverlayFs::removal_release(const OverlayInner &inner, NodeId node_id) {
    if (!quota::active()) {
        return 0;
    }
    std::optional<struct stat> m = upper_meta(inner, node_id);
    if (m.has_value() && (S_ISDIR(m->st_mode) || m->st_nlink <= 1)) {
        return quota::meta_charge(*m);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// overlay.rs 1060-1231: unlink/rmdir, two-phase around the trash.
// ---------------------------------------------------------------------------

void OverlayFs::do_rm(uint64_t parent, const std::string &name, bool is_dir,
                      fuse::ReplyEmpty reply) {
    // A file the trash must copy is copied first, with no lock held
    // (trash_prestage); the removal then checks it is still that file,
    // and starts again when it is not.
    // let mut outcome = Err(libc::EAGAIN);
    std::expected<std::optional<uint64_t>, int> outcome = std::unexpected(EAGAIN);
    for (int i = 0; i < 8; ++i) {
        // let pre = if is_dir { None } else { match trash_prestage(..) }
        std::optional<Staged> pre;
        if (!is_dir) {
            auto p = trash_prestage(parent, name);
            if (!p.has_value()) {
                outcome = std::unexpected(p.error());
                break;
            }
            pre = std::move(*p);
        }
        // match self.do_rm_locked(parent, name, is_dir, pre) { Some(r) => {..} None => continue }
        std::optional<std::expected<std::optional<uint64_t>, int>> r =
            do_rm_locked(parent, name, is_dir, std::move(pre));
        if (r.has_value()) {
            outcome = std::move(*r);
            break;
        }
        continue;
    }
    // let inval_fuse_ino = match outcome { Ok(i) => i, Err(e) => { ... reply.error; return } }
    if (!outcome.has_value()) {
        const int e = outcome.error();
        if (e == EAGAIN) {
            LOG_WARN("rm {}: the file kept changing while the trash copied it; refused (EAGAIN)",
                     from_utf8_lossy(name));
        }
        reply.error(fuse::Errno::from_i32(e));
        return;
    }
    std::optional<uint64_t> inval_fuse_ino = std::move(*outcome);
    reply.ok();

    // Invalidate the kernel's cached inode attributes so that
    // surviving hardlink names get a fresh GETATTR on next access.
    // Without this, the kernel VFS may reject linkat() with ENOENT
    // after unlinking one name of a hardlink pair.
    if (inval_fuse_ino.has_value()) {
        if (fuse::Notifier *notifier = this->notifier.get()) {
            const auto _ = notifier->inval_inode(fuse::INodeNo(*inval_fuse_ino), 0, 0);
            (void)_;
        }
    }
    trash_wake(false);
}

/// do_rm under the write lock. None: the file changed since PRE was
/// copied; start again. Some(Ok(ino)): removed (ino: a FUSE inode whose
/// other names survive, to invalidate).
std::optional<std::expected<std::optional<uint64_t>, int>>
OverlayFs::do_rm_locked(uint64_t parent, const std::string &name, bool is_dir,
                        std::optional<Staged> pre) {
    auto inner = inner_write();
    auto discard = [this](std::optional<Staged> &p) {
        if (p.has_value()) {
            trash_discard(std::move(*p));
            p.reset();
        }
    };

    // let node_id = match lookup { Some(id) => id, None => { discard(pre); return Some(Err(ENOENT)) } }
    std::optional<NodeId> node_id = inner.do_lookup_file(parent, &name, config);
    if (!node_id.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOENT));
    }
    if (inner.is_whiteout_or_missing(*node_id)) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOENT));
    }

    if (is_dir) {
        inner.reload_dir(*node_id, config);
        // let empty = inner.nodes.get(&node_id).and_then(|n| n.children())
        //     .map(|ch| ch.values().all(|cid| inner.nodes.get(cid).map(|c| c.hidden).unwrap_or(true)))
        //     .unwrap_or(true);
        bool empty = true;
        const OvlNode *dir_node = inner.nodes.get(*node_id);
        if (dir_node != nullptr && dir_node->children() != nullptr) {
            empty = std::ranges::all_of(*dir_node->children(), [&inner](const auto &entry) {
                const OvlNode *c = inner.nodes.get(entry.second);
                return c == nullptr || c->hidden;
            });
        }
        if (!empty) {
            discard(pre);
            return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOTEMPTY));
        }
    }

    // Decided before the copy-up below: only a file the upper layer
    // already held is the caller's own (an unchanged lower file is
    // committed content, restored by git, not trash).
    const bool keep = upper_file(inner, *node_id);
    if (auto up = inner.get_node_up(*node_id); !up.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(up.error()));
    }

    std::optional<NodeId> pnode_id = inner.do_lookup_file(parent, nullptr, config);
    if (!pnode_id.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOENT));
    }
    if (auto up = inner.get_node_up(*pnode_id); !up.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(up.error()));
    }

    const uint64_t release = removal_release(inner, *node_id);
    // let staged = if keep { trash_keep_locked(&inner, node_id, pre) } else { discard(pre); None };
    std::optional<Staged> staged;
    if (keep) {
        auto kept = trash_keep_locked(inner, *node_id, std::move(pre));
        pre.reset();
        if (!kept.has_value()) {
            // Err(None): the file changed; start again (lock dropped by return).
            return std::nullopt;
        }
        if (!kept->has_value()) {
            // Err(Some(e))
            return std::expected<std::optional<uint64_t>, int>(std::unexpected(kept->error()));
        }
        staged = std::move(**kept);
    } else {
        discard(pre);
    }
    if (auto hidden = inner.hide_node(*node_id, true); !hidden.has_value()) {
        discard(staged);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(hidden.error()));
    }
    quota::release(release);

    // Remove from parent's children, clean up inode table, and drop from arena.
    // If other hardlink names still reference the same inode, remember the
    // FUSE inode number so we can invalidate it after replying.
    std::optional<uint64_t> inval_fuse_ino;
    std::optional<NodeId> removed_id;
    OvlNode *parent_node = inner.nodes.get_mut(*pnode_id);
    if (parent_node != nullptr) {
        removed_id = parent_node->remove_child(name);
    }
    if (removed_id.has_value()) {
        const OvlNode *node = inner.nodes.get(*removed_id);
        if (node != nullptr) {
            const InodeKey key{node->tmp_ino, node->tmp_dev};
            // Check if surviving hardlinks exist before removing this node.
            std::optional<uint64_t> fuse_ino = inner.inodes.key_to_fuse_ino(key);
            if (fuse_ino.has_value()) {
                // let surviving = inner.inodes.get_by_key(&key)
                //     .map(|oi| oi.nodes.iter().any(|id| *id != removed_id && inner.nodes.contains_key(id)))
                //     .unwrap_or(false);
                bool surviving = false;
                const OvlIno *oi = inner.inodes.get_by_key(key);
                if (oi != nullptr) {
                    surviving = std::ranges::any_of(oi->nodes, [&inner, &removed_id](const NodeId &id) {
                        return id != *removed_id && inner.nodes.contains_key(id);
                    });
                }
                if (surviving) {
                    inval_fuse_ino = fuse_ino;
                }
            }
            inner.inodes.remove_node_id(key, *removed_id);
        }
        inner.nodes.remove(*removed_id);
    }

    return std::expected<std::optional<uint64_t>, int>(std::move(inval_fuse_ino));
}

// ---------------------------------------------------------------------------
// overlay.rs 3384-3412: the FUSE entry points.
// ---------------------------------------------------------------------------

void OverlayFs::unlink(const fuse::Request &_req, fuse::INodeNo parent, std::string_view name,
                       fuse::ReplyEmpty reply) {
    if (protected_entry(static_cast<uint64_t>(parent), name)) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    const uint64_t parent_raw = static_cast<uint64_t>(parent);
    const std::string_view name_bytes = name;
    // debug!("unlink(parent={}, name={:?})", parent, String::from_utf8_lossy(name_bytes))
    LOG_DEBUG("unlink(parent={}, name={})", parent_raw, dbg(from_utf8_lossy(name_bytes)));
    do_rm(parent_raw, std::string(name_bytes), false, std::move(reply));
}

void OverlayFs::rmdir(const fuse::Request &_req, fuse::INodeNo parent, std::string_view name,
                      fuse::ReplyEmpty reply) {
    if (protected_entry(static_cast<uint64_t>(parent), name)) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    const uint64_t parent_raw = static_cast<uint64_t>(parent);
    const std::string_view name_bytes = name;
    LOG_DEBUG("rmdir(parent={}, name={})", parent_raw, dbg(from_utf8_lossy(name_bytes)));
    do_rm(parent_raw, std::string(name_bytes), true, std::move(reply));
}

// ---------------------------------------------------------------------------
// overlay.rs 3523-3894: rename.
// ---------------------------------------------------------------------------

// C++: `macro_rules! bail` of overlay.rs 3631-3639: a rename that fails after
// the target was kept leaves no trash entry, so every refusal below discards
// it. The macro replies and returns from rename(), like the Rust one.
#define OPS_RENAME_BAIL(errno_value)                     \
    do {                                                 \
        if (rename_staged.has_value()) {                 \
            trash_discard(std::move(*rename_staged));    \
            rename_staged.reset();                       \
        }                                                \
        reply.error(fuse::Errno::from_i32(errno_value)); \
        return;                                          \
    } while (0)

void OverlayFs::rename(const fuse::Request &_req, fuse::INodeNo parent, std::string_view name,
                       fuse::INodeNo newparent, std::string_view newname,
                       fuse::RenameFlags flags, fuse::ReplyEmpty reply) {
    if (whiteout_name(newname)) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    if (protected_entry(static_cast<uint64_t>(parent), name) ||
        protected_entry(static_cast<uint64_t>(newparent), newname)) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    // Nothing prepared elsewhere moves to where a protected path could
    // be below it: a directory or symlink renamed to a place on the way
    // (either way round for RENAME_EXCHANGE).
    if (!config.protect.empty()) {
        auto onway = [this](fuse::INodeNo p, std::string_view n) {
            return protect_state(static_cast<uint64_t>(p), n) == ProtectState::OnWay;
        };
        const bool exchange = (flags.bits() & static_cast<uint32_t>(RENAME_EXCHANGE)) != 0;
        if ((onway(newparent, newname) &&
             dir_or_link_entry(static_cast<uint64_t>(parent), name)) ||
            (exchange && onway(parent, name) &&
             dir_or_link_entry(static_cast<uint64_t>(newparent), newname))) {
            reply.error(fuse::Errno::EPERM);
            return;
        }
    }
    // A file the rename replaces leaves the upper layer: keep it (a
    // copy is made with no lock held, see trash_prestage), and give
    // back its max_upper_bytes charge.
    // RENAME_EXCHANGE removes nothing: no trash entry, nothing released.
    uint64_t release = 0;
    std::optional<Staged> rename_staged;
    if ((config.trash.has_value() || quota::active()) &&
        (flags.bits() & static_cast<uint32_t>(RENAME_EXCHANGE)) == 0) {
        bool done = false;
        for (int i = 0; i < 8; ++i) {
            auto pre = trash_prestage(static_cast<uint64_t>(newparent), newname);
            if (!pre.has_value()) {
                reply.error(fuse::Errno::from_i32(pre.error()));
                return;
            }
            auto inner = inner_write();
            std::optional<NodeId> target =
                inner.do_lookup_file(static_cast<uint64_t>(newparent), &newname, config);
            if (!target.has_value()) {
                if (pre->has_value()) {
                    trash_discard(std::move(**pre));
                }
                done = true;
                break;
            }
            if (inner.is_whiteout_or_missing(*target)) {
                if (pre->has_value()) {
                    trash_discard(std::move(**pre));
                }
                done = true;
                break;
            }
            const OvlNode *target_node = inner.nodes.get(*target);
            if (!(target_node != nullptr && target_node->is_dir())) {
                release = removal_release(inner, *target);
            }
            // let staged = if upper_file(&inner, target) { trash_keep_locked(..) } else { discard(pre); None };
            std::optional<Staged> staged;
            if (upper_file(inner, *target)) {
                auto kept = trash_keep_locked(inner, *target, std::move(**pre));
                if (!kept.has_value()) {
                    // Err(None): the file changed; drop the lock and start again.
                    continue;
                }
                if (!kept->has_value()) {
                    reply.error(fuse::Errno::from_i32(kept->error()));
                    return;
                }
                staged = std::move(**kept);
            } else {
                if (pre->has_value()) {
                    trash_discard(std::move(**pre));
                }
            }
            rename_staged = std::move(staged);
            done = true;
            break;
        }
        if (!done) {
            LOG_WARN("rename over {}: the file kept changing while the trash copied it; refused "
                     "(EAGAIN)",
                     from_utf8_lossy(newname));
            reply.error(fuse::Errno::EAGAIN);
            return;
        }
    }
    // A rename that fails after the target was kept leaves no trash
    // entry: every refusal below discards it.
    const uint64_t parent_raw = static_cast<uint64_t>(parent);
    const uint64_t newparent_raw = static_cast<uint64_t>(newparent);
    const uint32_t flags_raw = flags.bits();
    const std::string_view name_bytes = name;
    const std::string_view newname_bytes = newname;
    LOG_DEBUG("rename(parent={}, name={}, newparent={}, newname={})", parent_raw,
              dbg(from_utf8_lossy(name_bytes)), newparent_raw, dbg(from_utf8_lossy(newname_bytes)));

    auto inner = inner_write();
    if (newname_bytes.size() > inner.get_fs_namemax()) {
        OPS_RENAME_BAIL(ENAMETOOLONG);
    }

    std::optional<NodeId> src_id_opt = inner.do_lookup_file(parent_raw, &name_bytes, config);
    if (!src_id_opt.has_value()) {
        OPS_RENAME_BAIL(ENOENT);
    }
    const NodeId src_id = *src_id_opt;
    if (inner.is_whiteout_or_missing(src_id)) {
        OPS_RENAME_BAIL(ENOENT);
    }

    // if let Some(node) = inner.nodes.get(&src_id) && node.is_dir() { ... }
    if (const OvlNode *src_node = inner.nodes.get(src_id); src_node != nullptr && src_node->is_dir()) {
        inner.reload_dir(src_id, config);
        auto node = inner.node(src_id);
        if (!node.has_value()) {
            OPS_RENAME_BAIL(node.error());
        }
        if ((*node)->layer_idx > 0 || (*node)->last_layer_idx > 0) {
            OPS_RENAME_BAIL(EXDEV);
        }
    }

    if (auto up = inner.get_node_up(src_id); !up.has_value()) {
        OPS_RENAME_BAIL(up.error());
    }

    std::optional<NodeId> sparent_id_opt = inner.do_lookup_file(parent_raw, nullptr, config);
    if (!sparent_id_opt.has_value()) {
        OPS_RENAME_BAIL(ENOENT);
    }
    const NodeId sparent_id = *sparent_id_opt;
    if (auto up = inner.get_node_up(sparent_id); !up.has_value()) {
        OPS_RENAME_BAIL(up.error());
    }

    std::optional<NodeId> dparent_id_opt = inner.do_lookup_file(newparent_raw, nullptr, config);
    if (!dparent_id_opt.has_value()) {
        OPS_RENAME_BAIL(ENOENT);
    }
    const NodeId dparent_id = *dparent_id_opt;
    if (auto up = inner.get_node_up(dparent_id); !up.has_value()) {
        OPS_RENAME_BAIL(up.error());
    }

    const int upper_fd = inner.layers[0].ds.root_fd();
    const std::string src_path = inner.node_path(src_id);
    const std::string dparent_path = inner.node_path(dparent_id);
    const std::string new_path = OverlayInner::child_path(dparent_path, newname_bytes);

    // if let Some(dst_id) = lookup(newparent, newname) && !is_whiteout_or_missing(&dst_id) { ... }
    std::optional<NodeId> dst_id_opt = inner.do_lookup_file(newparent_raw, &newname_bytes, config);
    if (dst_id_opt.has_value() && !inner.is_whiteout_or_missing(*dst_id_opt)) {
        const NodeId dst_id = *dst_id_opt;
        if ((flags_raw & 1u) != 0) {
            OPS_RENAME_BAIL(EEXIST);
        }

        // if flags & 2 == 0 && let Some(node) = inner.nodes.get(&dst_id) && node.is_dir()
        const OvlNode *dst_node = inner.nodes.get(dst_id);
        if ((flags_raw & 2u) == 0 && dst_node != nullptr && dst_node->is_dir()) {
            inner.reload_dir(dst_id, config);
            const OvlNode *reloaded = inner.nodes.get(dst_id);
            if (reloaded != nullptr && reloaded->children() != nullptr) {
                const bool has_visible =
                    std::ranges::any_of(*reloaded->children(), [&inner](const auto &entry) {
                        const OvlNode *c = inner.nodes.get(entry.second);
                        return c != nullptr && !c->hidden;
                    });
                if (has_visible) {
                    OPS_RENAME_BAIL(ENOTEMPTY);
                }
            }
            // Clean up any remaining files (whiteouts, hidden entries) on
            // the upper layer so that the underlying renameat() doesn't
            // fail with ENOTEMPTY.
            const std::string dst_path = inner.node_path(dst_id);
            const auto _ = empty_upper_dir(inner.layers[0], dst_path);
            (void)_;
        }
    }

    // If the source is a directory, remove any whiteout at the destination
    // so that renameat() doesn't fail with ENOTDIR.
    bool src_is_dir = false;
    if (const OvlNode *n = inner.nodes.get(src_id); n != nullptr) {
        src_is_dir = n->is_dir();
    }
    if (src_is_dir) {
        const auto _ = whiteout::delete_whiteout(upper_fd, std::nullopt, dparent_path, newname_bytes);
        (void)_;
    }

    // Safely resolve both source and destination parents
    const std::string src_path_owned = src_path;
    auto src_parent = sys::open_parent_safe_cstr(upper_fd, src_path_owned);
    if (!src_parent.has_value()) {
        OPS_RENAME_BAIL(src_parent.error().0);
    }
    std::optional<sys::SafeFd> &src_guard = std::get<0>(*src_parent);
    const int src_dirfd = std::get<1>(*src_parent);
    const std::string &c_old = std::get<2>(*src_parent);
    auto dst_parent = sys::open_parent_safe_cstr(upper_fd, new_path);
    if (!dst_parent.has_value()) {
        OPS_RENAME_BAIL(dst_parent.error().0);
    }
    std::optional<sys::SafeFd> &dst_guard = std::get<0>(*dst_parent);
    const int dst_dirfd = std::get<1>(*dst_parent);
    const std::string &c_new = std::get<2>(*dst_parent);
    (void)src_guard;
    (void)dst_guard;
    // let rename_result = if flags != 0 { renameat2(..) } else { renameat(..) };
    std::expected<void, FsError> rename_result;
    if (flags_raw != 0) {
        rename_result = sys::renameat2(src_dirfd, c_old, dst_dirfd, c_new, flags_raw);
    } else {
        rename_result = sys::renameat(src_dirfd, c_old, dst_dirfd, c_new);
    }
    if (!rename_result.has_value()) {
        OPS_RENAME_BAIL(rename_result.error().0);
    }

    // let src_last_layer = match inner.nodes.get(&src_id) { Some(n) => n.last_layer_idx, None => 0 };
    size_t src_last_layer = 0;
    if (const OvlNode *n = inner.nodes.get(src_id); n != nullptr) {
        src_last_layer = n->last_layer_idx;
    }

    if (OvlNode *p = inner.nodes.get_mut(sparent_id); p != nullptr) {
        p->mark_unloaded();
    }
    if (dparent_id != sparent_id) {
        if (OvlNode *p = inner.nodes.get_mut(dparent_id); p != nullptr) {
            p->mark_unloaded();
        }
    }

    if ((flags_raw & 2u) != 0) {
        std::optional<NodeId> src_child;
        std::optional<NodeId> dst_child;
        if (OvlNode *p = inner.nodes.get_mut(sparent_id); p != nullptr) {
            src_child = p->remove_child(name_bytes);
        }
        if (OvlNode *p = inner.nodes.get_mut(dparent_id); p != nullptr) {
            dst_child = p->remove_child(newname_bytes);
        }

        if (!src_child.has_value() || !dst_child.has_value()) {
            LOG_ERROR("RENAME_EXCHANGE: in-memory children missing after successful renameat2");
            OPS_RENAME_BAIL(EIO);
        }
        const NodeId sid = *src_child;
        const NodeId did = *dst_child;
        const OvlNode *sn = inner.nodes.get(sid);
        if (sn == nullptr) {
            OPS_RENAME_BAIL(EIO);
        }
        const std::string src_name_old = sn->name;
        const std::optional<NodeId> src_parent_old = sn->parent;
        const OvlNode *dn = inner.nodes.get(did);
        if (dn == nullptr) {
            OPS_RENAME_BAIL(EIO);
        }
        const std::string dst_name_old = dn->name;
        const std::optional<NodeId> dst_parent_old = dn->parent;

        if (OvlNode *snode = inner.nodes.get_mut(sid); snode != nullptr) {
            snode->name = dst_name_old;
            snode->name_hash = node::fnv1a_name_hash_pub(snode->name);
            snode->parent = dst_parent_old;
            if (snode->is_dir()) {
                snode->mark_unloaded();
            }
        }
        if (OvlNode *dnode = inner.nodes.get_mut(did); dnode != nullptr) {
            dnode->name = src_name_old;
            dnode->name_hash = node::fnv1a_name_hash_pub(dnode->name);
            dnode->parent = src_parent_old;
            if (dnode->is_dir()) {
                dnode->mark_unloaded();
            }
        }

        if (OvlNode *p = inner.nodes.get_mut(dparent_id); p != nullptr) {
            p->insert_child(std::string(newname_bytes), sid);
        }
        if (OvlNode *p = inner.nodes.get_mut(sparent_id); p != nullptr) {
            p->insert_child(std::string(name_bytes), did);
        }
    } else {
        // Remove destination node if it exists (regular rename replaces it)
        size_t dst_last_layer = 0;
        std::optional<NodeId> dst_id_opt2 = inner.do_lookup_file(newparent_raw, &newname_bytes, config);
        if (dst_id_opt2.has_value() && !inner.is_whiteout_or_missing(*dst_id_opt2)) {
            const NodeId dst_id = *dst_id_opt2;
            if (const OvlNode *node = inner.nodes.get(dst_id); node != nullptr) {
                dst_last_layer = node->last_layer_idx;
                const InodeKey key{node->tmp_ino, node->tmp_dev};
                inner.inodes.remove_node_id(key, dst_id);
            }
            if (OvlNode *p = inner.nodes.get_mut(dparent_id); p != nullptr) {
                p->remove_child(newname_bytes);
            }
            inner.nodes.remove(dst_id);
        }

        std::optional<NodeId> removed;
        if (OvlNode *p = inner.nodes.get_mut(sparent_id); p != nullptr) {
            removed = p->remove_child(name_bytes);
        }
        if (removed.has_value()) {
            const NodeId child_id = *removed;
            if (OvlNode *child = inner.nodes.get_mut(child_id); child != nullptr) {
                child->name = std::string(newname_bytes);
                child->name_hash = node::fnv1a_name_hash_pub(newname_bytes);
                child->parent = dparent_id;
                // The name still hides the replaced lower entry: a later
                // unlink or rename-away must write a whiteout for it.
                child->last_layer_idx = std::max(child->last_layer_idx, dst_last_layer);
            }
            if (OvlNode *p = inner.nodes.get_mut(dparent_id); p != nullptr) {
                p->insert_child(std::string(newname_bytes), child_id);
            }
        }
    }

    if ((flags_raw & 2u) == 0 && src_last_layer > 0) {
        const std::string sparent_path = inner.node_path(sparent_id);
        const auto _ =
            whiteout::create_whiteout(upper_fd, sparent_path, name_bytes, inner.can_mknod);
        (void)_;
    }
    // drop(inner);
    inner.unlock();

    if ((flags_raw & 2u) == 0) {
        quota::release(release);
    }
    reply.ok();
    trash_wake(false);
}

#undef OPS_RENAME_BAIL

}  // namespace ovl
