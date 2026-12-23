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
// No syscall is issued from this file: everything goes through sys:: (plan,
// section 3).
//
// Translation notes, used throughout:
//   * `let mut inner = self.inner.write();` -> `auto inner = self.inner.write();`
//     (the guard's `->` reaches the OverlayInner, as in Rust).
//   * `inner.nodes.get(&id)` -> `inner.nodes.get(id)` returning OvlNode* or
//     nullptr; `Option<&mut T>` -> `T*`, `Option<T>` -> std::optional<T>.
//   * `FsError(e)` -> `e` (int errno) so that `Err(e.0)` is `return e;`.
//   * `bail!(Errno::from_i32(e))` -> `OPS_RENAME_BAIL(e)` (the macro below),
//     which replies and returns from the method, exactly as the Rust one.
//   * `{:?}` of a lossy name -> `{}` with `ovl::dbg(...)` (util.hpp).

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
#include "sys/fs.hpp"
#include "sys/openat2.hpp"
#include "util.hpp"
#include "whiteout.hpp"

namespace ovl {

// ---------------------------------------------------------------------------
// overlay.rs 1028: whiteout_name
// ---------------------------------------------------------------------------

/// With protect set: a name in the overlay's own whiteout namespace
/// (`.wh.*`) cannot be created or renamed to anywhere through the mount;
/// such a file would hide entries of the layers below after a remount.
bool OverlayFs::whiteout_name(std::string_view name) const {
    return !config.protect.empty() && name.starts_with(".wh.");
}

// ---------------------------------------------------------------------------
// overlay.rs 1032-1058: upper_meta, removal_release
// ---------------------------------------------------------------------------

/// The upper-layer file's lstat behind NODE_ID (None: not on the upper).
std::optional<sys::Stat> OverlayFs::upper_meta(const OverlayInner &inner, NodeId node_id) const {
    // let upperdir = self.config.upperdir.as_deref()?;
    if (!config.upperdir.has_value()) {
        return std::nullopt;
    }
    // if inner.nodes.get(&node_id)?.layer_idx != 0 || inner.upper_layer().is_none()
    const OvlNode *entry = inner.nodes.get(node_id);
    if (entry == nullptr || entry->layer_idx != 0 || !inner.upper_layer().has_value()) {
        return std::nullopt;
    }
    // std::fs::symlink_metadata(upperdir.join(trim_rel(&path))).ok()
    const std::string path = inner.node_path(node_id);
    const std::string_view rel = trim_rel(path);
    std::string joined = *config.upperdir;
    // C++: Path::join inserts one separator unless the base already ends in one.
    if (!joined.empty() && joined.back() != '/') {
        joined.push_back('/');
    }
    joined.append(rel);
    auto st = sys::fstatat(AT_FDCWD, joined, AT_SYMLINK_NOFOLLOW);
    if (!st.has_value()) {
        return std::nullopt;
    }
    return std::optional<sys::Stat>(std::move(*st));
}

/// The max_upper_bytes charge the removal of the upper file behind
/// NODE_ID gives back: its whole charge when this is its last link in
/// the upper (a link the trash makes is the trash's, not counted by
/// max_upper_bytes), else nothing. Called before the trash links it.
uint64_t OverlayFs::removal_release(const OverlayInner &inner, NodeId node_id) const {
    if (!quota::active()) {
        return 0;
    }
    std::optional<sys::Stat> m = upper_meta(inner, node_id);
    // match self.upper_meta(inner, node_id) { Some(m) if m.is_dir() || m.nlink() <= 1 => .., _ => 0
    // }
    if (m.has_value() && (S_ISDIR(m->st_mode) || m->st_nlink <= 1)) {
        return quota::meta_charge(*m);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// overlay.rs 1060-1110: do_rm
// ---------------------------------------------------------------------------

// C++: do_rm carries no function-wide `#pragma GCC diagnostic ignored
// "-Wmaybe-uninitialized"` for gcc 16.2's false positive on the engaged flag
// of the std::expected local `outcome` (diagnostic points into <optional>:586).
// Narrowing the pragma does not work: around the assignment alone or around
// the read alone it still fires (measured, -O2 -g -DNDEBUG). The loop returns
// its value instead, which gcc 16.2 accepts warning-free at -O0, -O1, -O2 and
// -O3 (measured by opscreate on the same file).
void OverlayFs::do_rm(uint64_t parent, std::string_view name, bool is_dir, ReplyEmpty reply) {
    // A file the trash must copy is copied first, with no lock held
    // (trash_prestage); the removal then checks it is still that file,
    // and starts again when it is not.
    // let mut outcome = Err(libc::EAGAIN);
    std::expected<std::optional<uint64_t>, int> outcome = [&]() {
        // Given back before the inval_inode below (gate.hpp).
        const auto pass = gate.enter();
        for (int round = 0; round < 8; ++round) {
            // let pre = if is_dir { None } else { match self.trash_prestage(parent, name) { .. } };
            std::optional<Staged> pre;
            if (!is_dir) {
                std::expected<std::optional<Staged>, int> p = trash_prestage(parent, name);
                if (!p.has_value()) {
                    return std::expected<std::optional<uint64_t>, int>(std::unexpected(p.error()));
                }
                pre = std::move(*p);
            }
            // match self.do_rm_locked(parent, name, is_dir, pre) { Some(r) => {..} None => continue
            // }
            std::optional<std::expected<std::optional<uint64_t>, int>> r =
                do_rm_locked(parent, name, is_dir, std::move(pre));
            if (r.has_value()) {
                return std::move(*r);
            }
        }
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(EAGAIN));
    }();
    // let inval_fuse_ino = match outcome { Ok(i) => i, Err(e) => { ... } };
    if (!outcome.has_value()) {
        const int e = outcome.error();
        if (e == EAGAIN) {
            LOG_WARN("rm {}: the file kept changing while the trash copied it; refused (EAGAIN)",
                     from_utf8_lossy(name));
        }
        reply.error(Errno::from_i32(e));
        return;
    }
    std::optional<uint64_t> inval_fuse_ino = std::move(*outcome);
    reply.ok();

    // Invalidate the kernel's cached inode attributes so that
    // surviving hardlink names get a fresh GETATTR on next access.
    // Without this, the kernel VFS may reject linkat() with ENOENT
    // after unlinking one name of a hardlink pair.
    if (inval_fuse_ino.has_value()) {
        // if let Some(fuse_ino) = inval_fuse_ino && let Some(notifier) = self.notifier.get()
        // C++: OverlayFs::notifier is ovcore's NotifierSlot (Rust's
        // Arc<OnceLock<Notifier>>); notifier_get is the shape of .get().
        auto notifier = notifier_get(this->notifier);
        if (notifier.has_value()) {
            // let _ = notifier.inval_inode(INodeNo(fuse_ino), 0, 0);
            const auto ignored = notifier->inval_inode(INodeNo(*inval_fuse_ino), 0, 0);
            (void)ignored;
        }
    }
    trash_wake(false);
}

// ---------------------------------------------------------------------------
// overlay.rs 1112-1231: do_rm_locked
// ---------------------------------------------------------------------------

/// do_rm under the write lock. None: the file changed since PRE was
/// copied; start again. Some(Ok(ino)): removed (ino: a FUSE inode whose
/// other names survive, to invalidate).
std::optional<std::expected<std::optional<uint64_t>, int>>
OverlayFs::do_rm_locked(uint64_t parent, std::string_view name, bool is_dir,
                        std::optional<Staged> pre) {
    auto inner = this->inner.write();
    // let discard = |pre: Option<Staged>| { if let Some(s) = pre { self.trash_discard(s); } };
    auto discard = [this](std::optional<Staged> &p) {
        if (p.has_value()) {
            trash_discard(std::move(*p));
            p.reset();
        }
    };

    // let node_id = match inner.do_lookup_file(parent, Some(name), &self.config) { .. };
    std::optional<NodeId> node_id = inner->do_lookup_file(parent, name, config);
    if (!node_id.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOENT));
    }
    if (inner->is_whiteout_or_missing(*node_id)) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOENT));
    }

    if (is_dir) {
        inner->reload_dir(*node_id, config);
        // let empty = inner.nodes.get(&node_id).and_then(|n| n.children())
        //     .map(|ch| ch.values().all(|cid| inner.nodes.get(cid).map(|c|
        //     c.hidden).unwrap_or(true))) .unwrap_or(true);
        bool empty = true;
        const OvlNode *dir_node = inner->nodes.get(*node_id);
        if (dir_node != nullptr && dir_node->children() != nullptr) {
            empty = std::ranges::all_of(*dir_node->children(), [&inner](const auto &entry) {
                const OvlNode *child = inner->nodes.get(entry.second);
                return child == nullptr || child->hidden;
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
    const bool keep = upper_file(*inner, *node_id);
    if (auto up = inner->get_node_up(*node_id); !up.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(up.error().err));
    }

    std::optional<NodeId> pnode_id = inner->do_lookup_file(parent, std::nullopt, config);
    if (!pnode_id.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(ENOENT));
    }
    if (auto up = inner->get_node_up(*pnode_id); !up.has_value()) {
        discard(pre);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(up.error().err));
    }

    const uint64_t release = this->removal_release(*inner, *node_id);
    // let staged = if keep { match self.trash_keep_locked(&inner, node_id, pre) { .. } } else {
    // discard(pre); None };
    std::optional<Staged> staged;
    if (keep) {
        std::expected<std::optional<Staged>, std::optional<int>> kept =
            trash_keep_locked(*inner, *node_id, std::move(pre));
        pre.reset();
        // C++: Rust `Err(e)` of Result<Option<Staged>, Option<i32>>: the error
        // value itself is the Option, so `Err(None)` is an error whose value is
        // None, not an empty outer optional.
        if (!kept.has_value()) {
            if (!kept.error().has_value()) {
                // Err(None): the file changed; start again (the guard drops here).
                return std::nullopt;
            }
            // Err(Some(e))
            return std::expected<std::optional<uint64_t>, int>(std::unexpected(*kept.error()));
        }
        staged = std::move(*kept);
    } else {
        discard(pre);
    }
    if (auto hidden = inner->hide_node(*node_id, true); !hidden.has_value()) {
        discard(staged);
        return std::expected<std::optional<uint64_t>, int>(std::unexpected(hidden.error().err));
    }
    quota::release(release);

    // Remove from parent's children, clean up inode table, and drop from arena.
    // If other hardlink names still reference the same inode, remember the
    // FUSE inode number so we can invalidate it after replying.
    std::optional<uint64_t> inval_fuse_ino;
    // if let Some(removed_id) = inner.nodes.get_mut(&pnode_id).and_then(|p| p.remove_child(name))
    std::optional<NodeId> removed_id;
    if (OvlNode *parent_node = inner->nodes.get_mut(*pnode_id); parent_node != nullptr) {
        removed_id = parent_node->remove_child(name);
    }
    if (removed_id.has_value()) {
        if (const OvlNode *node = inner->nodes.get(*removed_id); node != nullptr) {
            const InodeKey key{node->tmp_ino, node->tmp_dev};
            // Check if surviving hardlinks exist before removing this node.
            if (std::optional<uint64_t> fuse_ino = inner->inodes.key_to_fuse_ino(key);
                fuse_ino.has_value()) {
                // let surviving = inner.inodes.get_by_key(&key)
                //     .map(|oi| oi.nodes.iter().any(|id| *id != removed_id &&
                //     inner.nodes.contains_key(id))) .unwrap_or(false);
                bool surviving = false;
                if (const OvlIno *oi = inner->inodes.get_by_key(key); oi != nullptr) {
                    surviving =
                        std::ranges::any_of(oi->nodes, [&inner, &removed_id](const NodeId &id) {
                            return id != *removed_id && inner->nodes.contains_key(id);
                        });
                }
                if (surviving) {
                    inval_fuse_ino = fuse_ino;
                }
            }
            inner->inodes.remove_node_id(key, *removed_id);
        }
        // Rust drops the removed node here (its Drop removes the workdir
        // rename); the unique_ptr the arena returns dies at this point too.
        const std::unique_ptr<OvlNode> dropped = inner->nodes.remove(*removed_id);
        (void)dropped;
    }

    return std::expected<std::optional<uint64_t>, int>(std::move(inval_fuse_ino));
}

// ---------------------------------------------------------------------------
// overlay.rs 3384-3412: unlink, rmdir
// ---------------------------------------------------------------------------

void OverlayFs::unlink(const Request & /*req*/, INodeNo parent, std::string_view name,
                       ReplyEmpty reply) {
    if (protected_entry(static_cast<uint64_t>(parent), name)) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t parent_raw = static_cast<uint64_t>(parent);
    // debug!("unlink(parent={}, name={:?})", parent, String::from_utf8_lossy(name_bytes))
    LOG_DEBUG("unlink(parent={}, name={})", parent_raw, dbg(from_utf8_lossy(name)));
    do_rm(parent_raw, name, false, std::move(reply));
}

void OverlayFs::rmdir(const Request & /*req*/, INodeNo parent, std::string_view name,
                      ReplyEmpty reply) {
    if (protected_entry(static_cast<uint64_t>(parent), name)) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t parent_raw = static_cast<uint64_t>(parent);
    // debug!("rmdir(parent={}, name={:?})", parent, String::from_utf8_lossy(name_bytes))
    LOG_DEBUG("rmdir(parent={}, name={})", parent_raw, dbg(from_utf8_lossy(name)));
    do_rm(parent_raw, name, true, std::move(reply));
}

// ---------------------------------------------------------------------------
// overlay.rs 3523-3894: rename
// ---------------------------------------------------------------------------

// C++: `macro_rules! bail` of overlay.rs 3631-3639: a rename that fails after
// the target was kept leaves no trash entry, so every refusal below discards
// it. The macro replies and returns from rename(), like the Rust one.
#define OPS_RENAME_BAIL(errno_value)                                                               \
    do {                                                                                           \
        if (rename_staged.has_value()) {                                                           \
            trash_discard(std::move(*rename_staged));                                              \
            rename_staged.reset();                                                                 \
        }                                                                                          \
        reply.error(Errno::from_i32(errno_value));                                                 \
        return;                                                                                    \
    } while (0)

void OverlayFs::rename(const Request & /*req*/, INodeNo parent, std::string_view name,
                       INodeNo newparent, std::string_view newname, fuse::RenameFlags flags,
                       ReplyEmpty reply) {
    const auto pass = gate.enter();
    if (whiteout_name(newname)) {
        reply.error(Errno::EPERM_);
        return;
    }
    if (protected_entry(static_cast<uint64_t>(parent), name) ||
        protected_entry(static_cast<uint64_t>(newparent), newname)) {
        reply.error(Errno::EPERM_);
        return;
    }
    // Nothing prepared elsewhere moves to where a protected path could
    // be below it: a directory or symlink renamed to a place on the way
    // (either way round for RENAME_EXCHANGE).
    if (!config.protect.empty()) {
        auto onway = [this](INodeNo p, std::string_view n) {
            return protect_state(static_cast<uint64_t>(p), n) == ProtectState::OnWay;
        };
        const bool exchange = (flags.bits() & static_cast<uint32_t>(RENAME_EXCHANGE)) != 0;
        if ((onway(newparent, newname) && dir_or_link_entry(static_cast<uint64_t>(parent), name)) ||
            (exchange && onway(parent, name) &&
             dir_or_link_entry(static_cast<uint64_t>(newparent), newname))) {
            reply.error(Errno::EPERM_);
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
        for (int round = 0; round < 8; ++round) {
            std::expected<std::optional<Staged>, int> pre =
                trash_prestage(static_cast<uint64_t>(newparent), newname);
            if (!pre.has_value()) {
                reply.error(Errno::from_i32(pre.error()));
                return;
            }
            auto inner = this->inner.write();
            std::optional<NodeId> target =
                inner->do_lookup_file(static_cast<uint64_t>(newparent), newname, config);
            if (!target.has_value()) {
                if (pre->has_value()) {
                    trash_discard(std::move(**pre));
                }
                done = true;
                break;
            }
            if (inner->is_whiteout_or_missing(*target)) {
                if (pre->has_value()) {
                    trash_discard(std::move(**pre));
                }
                done = true;
                break;
            }
            const OvlNode *target_node = inner->nodes.get(*target);
            if (!(target_node != nullptr && target_node->is_dir())) {
                release = this->removal_release(*inner, *target);
            }
            // let staged = if self.upper_file(&inner, target) {
            //     match self.trash_keep_locked(&inner, target, pre) { .. }
            // } else { if let Some(s) = pre { self.trash_discard(s); } None };
            std::optional<Staged> staged;
            if (upper_file(*inner, *target)) {
                std::expected<std::optional<Staged>, std::optional<int>> kept =
                    trash_keep_locked(*inner, *target, std::move(*pre));
                // C++: `Err(None)` is an error value of None (start again),
                // `Err(Some(e))` an error value of the errno (refuse).
                if (!kept.has_value()) {
                    if (!kept.error().has_value()) {
                        // Err(None) => continue: the guard drops, start again.
                        continue;
                    }
                    reply.error(Errno::from_i32(*kept.error()));
                    return;
                }
                staged = std::move(*kept);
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
            reply.error(Errno::EAGAIN_);
            return;
        }
    }
    // A rename that fails after the target was kept leaves no trash
    // entry: every refusal below discards it.
    const uint64_t parent_raw = static_cast<uint64_t>(parent);
    const uint64_t newparent_raw = static_cast<uint64_t>(newparent);
    const uint32_t flags_raw = flags.bits();
    LOG_DEBUG("rename(parent={}, name={}, newparent={}, newname={})", parent_raw,
              dbg(from_utf8_lossy(name)), newparent_raw, dbg(from_utf8_lossy(newname)));

    { // Rust: the write guard taken at `let mut inner = self.inner.write()` and
      // dropped explicitly at overlay.rs 3887 before the release and the reply.
        auto inner = this->inner.write();
        if (newname.size() > inner->get_fs_namemax()) {
            OPS_RENAME_BAIL(ENAMETOOLONG);
        }

        std::optional<NodeId> src_id_opt = inner->do_lookup_file(parent_raw, name, config);
        if (!src_id_opt.has_value()) {
            OPS_RENAME_BAIL(ENOENT);
        }
        const NodeId src_id = *src_id_opt;
        if (inner->is_whiteout_or_missing(src_id)) {
            OPS_RENAME_BAIL(ENOENT);
        }

        // if let Some(node) = inner.nodes.get(&src_id) && node.is_dir() { .. }
        if (const OvlNode *src_node = inner->nodes.get(src_id);
            src_node != nullptr && src_node->is_dir()) {
            inner->reload_dir(src_id, config);
            std::expected<OvlNode *, FsError> src_entry = inner->node_mut(src_id);
            if (!src_entry.has_value()) {
                OPS_RENAME_BAIL(src_entry.error().err);
            }
            if ((*src_entry)->layer_idx > 0 || (*src_entry)->last_layer_idx > 0) {
                OPS_RENAME_BAIL(EXDEV);
            }
        }

        if (auto up = inner->get_node_up(src_id); !up.has_value()) {
            OPS_RENAME_BAIL(up.error().err);
        }

        std::optional<NodeId> sparent_id_opt =
            inner->do_lookup_file(parent_raw, std::nullopt, config);
        if (!sparent_id_opt.has_value()) {
            OPS_RENAME_BAIL(ENOENT);
        }
        const NodeId sparent_id = *sparent_id_opt;
        if (auto up = inner->get_node_up(sparent_id); !up.has_value()) {
            OPS_RENAME_BAIL(up.error().err);
        }

        std::optional<NodeId> dparent_id_opt =
            inner->do_lookup_file(newparent_raw, std::nullopt, config);
        if (!dparent_id_opt.has_value()) {
            OPS_RENAME_BAIL(ENOENT);
        }
        const NodeId dparent_id = *dparent_id_opt;
        if (auto up = inner->get_node_up(dparent_id); !up.has_value()) {
            OPS_RENAME_BAIL(up.error().err);
        }

        const int upper_fd = inner->layers[0].root_fd();
        const std::string src_path = inner->node_path(src_id);
        const std::string dparent_path = inner->node_path(dparent_id);
        const std::string new_path = OverlayInner::child_path(dparent_path, newname);

        // if let Some(dst_id) = inner.do_lookup_file(newparent, Some(newname_bytes), &self.config)
        //     && !inner.is_whiteout_or_missing(&dst_id) { .. }
        std::optional<NodeId> dst_id_opt = inner->do_lookup_file(newparent_raw, newname, config);
        if (dst_id_opt.has_value() && !inner->is_whiteout_or_missing(*dst_id_opt)) {
            const NodeId dst_id = *dst_id_opt;
            if ((flags_raw & 1) != 0) {
                OPS_RENAME_BAIL(EEXIST);
            }

            // if flags & 2 == 0 && let Some(node) = inner.nodes.get(&dst_id) && node.is_dir() { ..
            // }
            const OvlNode *dst_node = inner->nodes.get(dst_id);
            if ((flags_raw & 2) == 0 && dst_node != nullptr && dst_node->is_dir()) {
                inner->reload_dir(dst_id, config);
                if (const OvlNode *reloaded = inner->nodes.get(dst_id);
                    reloaded != nullptr && reloaded->children() != nullptr) {
                    // let has_visible = children.values().any(|cid| inner.nodes.get(cid)
                    //     .map(|c| !c.hidden).unwrap_or(false));
                    const bool has_visible =
                        std::ranges::any_of(*reloaded->children(), [&inner](const auto &entry) {
                            const OvlNode *child = inner->nodes.get(entry.second);
                            return child != nullptr && !child->hidden;
                        });
                    if (has_visible) {
                        OPS_RENAME_BAIL(ENOTEMPTY);
                    }
                }
                // Clean up any remaining files (whiteouts, hidden entries) on
                // the upper layer so that the underlying renameat() doesn't
                // fail with ENOTEMPTY.
                const std::string dst_path = inner->node_path(dst_id);
                const auto ignored = empty_upper_dir(inner->layers[0], dst_path);
                (void)ignored;
            }
        }

        // If the source is a directory, remove any whiteout at the destination
        // so that renameat() doesn't fail with ENOTDIR.
        bool src_is_dir = false;
        if (const OvlNode *n = inner->nodes.get(src_id); n != nullptr) {
            src_is_dir = n->is_dir();
        }
        if (src_is_dir) {
            // let _ = whiteout::delete_whiteout(upper_fd, None, &dparent_path, newname_bytes);
            const auto ignored =
                whiteout::delete_whiteout(upper_fd, std::nullopt, dparent_path, newname);
            (void)ignored;
        }

        // Safely resolve both source and destination parents
        // let (_src_guard, src_dirfd, c_old) = match safe_parent(upper_fd, &src_path) { .. };
        // C++: the SafeFd guard must outlive the rename call below.
        auto src_parent = sys::open_parent_safe_cstr(upper_fd, src_path);
        if (!src_parent.has_value()) {
            OPS_RENAME_BAIL(src_parent.error().err);
        }
        [[maybe_unused]] std::optional<sys::SafeFd> &src_guard = std::get<0>(*src_parent);
        const int src_dirfd = std::get<1>(*src_parent);
        const std::string &c_old = std::get<2>(*src_parent);
        auto dst_parent = sys::open_parent_safe_cstr(upper_fd, new_path);
        if (!dst_parent.has_value()) {
            OPS_RENAME_BAIL(dst_parent.error().err);
        }
        [[maybe_unused]] std::optional<sys::SafeFd> &dst_guard = std::get<0>(*dst_parent);
        const int dst_dirfd = std::get<1>(*dst_parent);
        const std::string &c_new = std::get<2>(*dst_parent);

        // let rename_result = if flags != 0 { sys::fs::renameat2(..) } else { sys::fs::renameat(..)
        // };
        // The RENAME_NOREPLACE check (flags & 1) already ran above, under
        // the write lock, against the logical destination: a name hidden by a
        // whiteout is absent and may be replaced.  Pass the flag to the upper
        // renameat2 and a char-device whiteout (the atomic form the daemon
        // itself writes when the upper filesystem supports RENAME_WHITEOUT)
        // physically occupies the name and the kernel answers EEXIST even
        // though the destination is logically absent (measured: Debian 13
        // coreutils 9.7 `mv` uses RENAME_NOREPLACE and intermittently fails
        // test-fix-F1b with EEXIST; the Rust oracle passes the flag through
        // the same way).  Strip it for the upper call; a plain rename
        // replaces the whiteout atomically and keeps the lower entry hidden.
        const uint32_t upper_flags = flags_raw & ~1u;
        std::expected<void, FsError> rename_result;
        if (upper_flags != 0) {
            rename_result = sys::renameat2(src_dirfd, c_old, dst_dirfd, c_new, upper_flags);
        } else {
            rename_result = sys::renameat(src_dirfd, c_old, dst_dirfd, c_new);
        }
        if (!rename_result.has_value()) {
            OPS_RENAME_BAIL(rename_result.error().err);
        }
        if ((flags_raw & 2) == 0) {
            // A .wh.<name> whiteout at the destination does not occupy the
            // name the rename needed, so the renameat above left it behind
            // beside the new entry; remove it now that the name is ours.
            const auto ignored =
                whiteout::delete_whiteout(upper_fd, std::nullopt, dparent_path, newname);
            (void)ignored;
        }

        // let src_last_layer = match inner.nodes.get(&src_id) { Some(n) => n.last_layer_idx, None
        // => 0 };
        size_t src_last_layer = 0;
        if (const OvlNode *n = inner->nodes.get(src_id); n != nullptr) {
            src_last_layer = n->last_layer_idx;
        }

        if (OvlNode *p = inner->nodes.get_mut(sparent_id); p != nullptr) {
            p->mark_unloaded();
        }
        if (dparent_id != sparent_id) {
            if (OvlNode *p = inner->nodes.get_mut(dparent_id); p != nullptr) {
                p->mark_unloaded();
            }
        }

        if ((flags_raw & 2) != 0) {
            // let src_child = inner.nodes.get_mut(&sparent_id).and_then(|p|
            // p.remove_child(name_bytes));
            std::optional<NodeId> src_child;
            std::optional<NodeId> dst_child;
            if (OvlNode *p = inner->nodes.get_mut(sparent_id); p != nullptr) {
                src_child = p->remove_child(name);
            }
            if (OvlNode *p = inner->nodes.get_mut(dparent_id); p != nullptr) {
                dst_child = p->remove_child(newname);
            }

            // let (sid, did) = match (src_child, dst_child) { (Some(s), Some(d)) => (s, d), _ => {
            // .. } };
            if (!src_child.has_value() || !dst_child.has_value()) {
                LOG_ERROR("RENAME_EXCHANGE: in-memory children missing after successful renameat2");
                OPS_RENAME_BAIL(EIO);
            }
            const NodeId sid = *src_child;
            const NodeId did = *dst_child;
            // let (src_name_old, src_parent_old) = match inner.nodes.get(&sid) { .. None =>
            // bail!(EIO) };
            const OvlNode *src_n = inner->nodes.get(sid);
            if (src_n == nullptr) {
                OPS_RENAME_BAIL(EIO);
            }
            const std::string src_name_old = src_n->name;
            const std::optional<NodeId> src_parent_old = src_n->parent;
            const OvlNode *dst_n = inner->nodes.get(did);
            if (dst_n == nullptr) {
                OPS_RENAME_BAIL(EIO);
            }
            const std::string dst_name_old = dst_n->name;
            const std::optional<NodeId> dst_parent_old = dst_n->parent;

            if (OvlNode *snode = inner->nodes.get_mut(sid); snode != nullptr) {
                snode->name = dst_name_old;
                snode->name_hash = fnv1a_name_hash_pub(snode->name);
                snode->parent = dst_parent_old;
                if (snode->is_dir()) {
                    snode->mark_unloaded();
                }
            }
            if (OvlNode *dnode = inner->nodes.get_mut(did); dnode != nullptr) {
                dnode->name = src_name_old;
                dnode->name_hash = fnv1a_name_hash_pub(dnode->name);
                dnode->parent = src_parent_old;
                if (dnode->is_dir()) {
                    dnode->mark_unloaded();
                }
            }

            if (OvlNode *p = inner->nodes.get_mut(dparent_id); p != nullptr) {
                p->insert_child(std::string(newname), sid);
            }
            if (OvlNode *p = inner->nodes.get_mut(sparent_id); p != nullptr) {
                p->insert_child(std::string(name), did);
            }
        } else {
            // Remove destination node if it exists (regular rename replaces it)
            size_t dst_last_layer = 0;
            std::optional<NodeId> dst_id_opt2 =
                inner->do_lookup_file(newparent_raw, newname, config);
            if (dst_id_opt2.has_value() && !inner->is_whiteout_or_missing(*dst_id_opt2)) {
                const NodeId dst_id = *dst_id_opt2;
                if (const OvlNode *node = inner->nodes.get(dst_id); node != nullptr) {
                    dst_last_layer = node->last_layer_idx;
                    const InodeKey key{node->tmp_ino, node->tmp_dev};
                    inner->inodes.remove_node_id(key, dst_id);
                }
                if (OvlNode *p = inner->nodes.get_mut(dparent_id); p != nullptr) {
                    p->remove_child(newname);
                }
                // Rust drops the replaced node here (its Drop removes the workdir rename).
                const std::unique_ptr<OvlNode> dropped = inner->nodes.remove(dst_id);
                (void)dropped;
            }

            // let removed = inner.nodes.get_mut(&sparent_id).and_then(|p|
            // p.remove_child(name_bytes));
            std::optional<NodeId> removed;
            if (OvlNode *p = inner->nodes.get_mut(sparent_id); p != nullptr) {
                removed = p->remove_child(name);
            }
            if (removed.has_value()) {
                const NodeId child_id = *removed;
                if (OvlNode *child = inner->nodes.get_mut(child_id); child != nullptr) {
                    child->name = std::string(newname);
                    child->name_hash = fnv1a_name_hash_pub(newname);
                    child->parent = dparent_id;
                    // The name still hides the replaced lower entry: a later
                    // unlink or rename-away must write a whiteout for it.
                    child->last_layer_idx = std::max(child->last_layer_idx, dst_last_layer);
                }
                if (OvlNode *p = inner->nodes.get_mut(dparent_id); p != nullptr) {
                    p->insert_child(std::string(newname), child_id);
                }
            }
        }

        if ((flags_raw & 2) == 0 && src_last_layer > 0) {
            const std::string sparent_path = inner->node_path(sparent_id);
            // let _ = whiteout::create_whiteout(upper_fd, &sparent_path, name_bytes,
            // inner.can_mknod);
            const auto ignored =
                whiteout::create_whiteout(upper_fd, sparent_path, name, inner->can_mknod);
            (void)ignored;
        }
    } // Rust: drop(inner) at overlay.rs 3887 -- the guard dies here, before the
      // quota release, the reply and the classifier wake below run unlocked.

    if ((flags_raw & 2) == 0) {
        quota::release(release);
    }
    reply.ok();
    trash_wake(false);
}

#undef OPS_RENAME_BAIL

} // namespace ovl
