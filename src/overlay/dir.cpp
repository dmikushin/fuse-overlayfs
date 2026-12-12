// SPDX-License-Identifier: GPL-2.0-or-later
//
// Directory lookup and loading, node hiding, and the ACL creation mask.
// Translated from src/overlay.rs 1697-2510.

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "copyup.hpp"
#include "error.hpp"
#include "layer.hpp"
#include "log.hpp"
#include "node.hpp"
#include "overlay.hpp"
#include "sys/fs.hpp"
#include "sys/openat2.hpp"
#include "util.hpp"
#include "whiteout.hpp"
#include "xattr.hpp"

namespace ovl {

// Resolve the inode of the lower directory an upper directory was
// copied up from, using the origin xattr stored on copy-up.
// Returns the (ino, dev) of the lowest layer where the origin is visible.
std::optional<std::pair<uint64_t, uint64_t>>
OverlayInner::lookup_origin(std::string_view path, std::optional<size_t> last_layer_stop) const {
    // The parent does not merge any lower layer.
    if (last_layer_stop.has_value() && *last_layer_stop == 0) {
        return std::nullopt;
    }

    // Rust: `let mut buf = vec![0u8; libc::PATH_MAX as usize]`. The byte buffer
    // is a vector<uint8_t> so the DataSource span needs no cast; the one cast
    // is on the read side, where paths are char bytes (std::string_view).
    std::vector<uint8_t> buf(static_cast<size_t>(PATH_MAX), 0);
    auto len = this->layers[0].ds->getxattr(path, xattr::ORIGIN_XATTR, buf);
    if (!len) {
        return std::nullopt;
    }
    std::string_view raw(reinterpret_cast<const char *>(buf.data()), *len);
    // buf[..len].split(|&b| b == 0).next(): the bytes before the first NUL.
    std::string_view origin = raw.substr(0, raw.find('\0'));
    if (origin.empty()) {
        return std::nullopt;
    }

    // An opaque upper directory does not merge its origin; a lazy
    // lookup reports the upper inode for it, so do the same here.
    if (this->is_opaque_dir_at(0, path)) {
        return std::nullopt;
    }

    std::string_view origin_parent;
    std::string_view origin_name;
    if (auto pos = origin.rfind('/'); pos != std::string_view::npos) {
        origin_parent = origin.substr(0, pos);
        origin_name = origin.substr(pos + 1);
    } else {
        origin_parent = ".";
        origin_name = origin;
    }

    // Walk the lower layers like a lookup does: stop at whiteouts,
    // non-directories and opaque directories, which hide the layers
    // below them.
    std::optional<std::pair<uint64_t, uint64_t>> found;
    for (size_t layer_idx = 1; layer_idx < this->layers.size(); layer_idx++) {
        const OvlLayer &layer = this->layers[layer_idx];
        if (this->is_wh_file(layer_idx, origin_parent, origin_name)) {
            break;
        }
        auto st = layer.ds->statat(origin, AT_SYMLINK_NOFOLLOW, STATX_TYPE | STATX_INO);
        if (!st) {
            if (st.error().err == ENOENT || st.error().err == ENOTDIR) {
                // keep looking
            } else {
                break;
            }
        } else if ((st->st_mode & S_IFMT) == S_IFDIR) {
            found = std::make_pair(static_cast<uint64_t>(st->st_ino),
                                   static_cast<uint64_t>(st->st_dev));
            if (this->is_opaque_dir_at(layer_idx, origin)) {
                break;
            }
        } else {
            break;
        }
        if (last_layer_stop.has_value() && *last_layer_stop == layer_idx) {
            break;
        }
    }
    return found;
}

// Load directory entries from all layers into a node.
void OverlayInner::load_dir_entries(NodeId parent_id, std::string_view path,
                                    const OverlayConfig &config) {
    this->load_dir_impl(parent_id, path, std::nullopt, config);
}

// Deepest layer a directory can pull entries from.  The synthetic root is
// present in every layer, so it always merges all of them; any other
// directory stops at the last layer it was actually found in, including
// layer 0 for upper-only or opaque directories.
std::optional<size_t> OverlayInner::dir_last_layer(NodeId node_id) const {
    if (node_id == this->root_id) {
        return std::optional<size_t>(this->layers.empty() ? 0 : this->layers.size() - 1);
    }
    const OvlNode *n = this->nodes.get(node_id);
    if (n == nullptr) {
        return std::nullopt;
    }
    return std::optional<size_t>(n->last_layer_idx);
}

// Whether `path` is an opaque directory on layer `layer_idx`.  Errors
// other than a missing path are logged and treated as not opaque.
bool OverlayInner::is_opaque_dir_at(size_t layer_idx, std::string_view path) const {
    auto opaque = whiteout::is_directory_opaque(*this->layers[layer_idx].ds, path);
    if (!opaque) {
        if (opaque.error().err == ENOENT || opaque.error().err == ENOTDIR) {
            return false;
        }
        LOG_DEBUG("cannot check opaque state for {}: {}", dbg(from_utf8_lossy(path)),
                  opaque.error().err);
        return false;
    }
    return *opaque;
}

// Shared implementation for loading directory entries from all layers.
// `last_layer_stop`: if Some(idx), stop after processing that layer index.
void OverlayInner::load_dir_impl(NodeId parent_id, std::string_view path,
                                 std::optional<size_t> last_layer_stop,
                                 const OverlayConfig &config) {
    bool stop_lookup = false;

    for (size_t layer_idx = 0; layer_idx < this->layers.size(); layer_idx++) {
        if (stop_lookup) {
            break;
        }
        if (last_layer_stop.has_value() && *last_layer_stop == layer_idx) {
            stop_lookup = true;
        }

        auto stat_result =
            this->layers[layer_idx].ds->statat(path, AT_SYMLINK_NOFOLLOW, STATX_TYPE);
        if (!stat_result) {
            if (stat_result.error().err == ENOENT || stat_result.error().err == ENOTDIR) {
                continue;
            }
            break;
        }
        if ((stat_result->st_mode & S_IFMT) != S_IFDIR) {
            break;
        }

        auto dir = this->layers[layer_idx].ds->opendir(path);
        if (!dir) {
            continue;
        }

        while (auto entry = (*dir)->next_entry()) {
            // C++: the name is a std::string and OPAQUE_WHITEOUT is a
            // std::string_view; comparing the two needs a std::string/string_view
            // operator that is not portable across standard libraries, so the
            // comparison is made between two views.
            const std::string_view entry_name = entry->name;
            if (entry_name == "." || entry_name == ".." || entry_name == xattr::OPAQUE_WHITEOUT) {
                continue;
            }

            // If already seen from a higher layer, update last_layer_idx
            std::optional<NodeId> existing_id;
            if (const OvlNode *p = this->nodes.get(parent_id)) {
                existing_id = p->get_child(entry->name);
            }
            if (existing_id.has_value()) {
                // An opaque directory hides the same directory on the
                // layers below it: keep last_layer_idx pointing to the
                // layer where the opaque directory was found.
                std::optional<size_t> seen_dir_layer;
                if (const OvlNode *existing_node = this->nodes.get(*existing_id)) {
                    if (existing_node->is_dir() && existing_node->last_layer_idx < layer_idx) {
                        seen_dir_layer = existing_node->last_layer_idx;
                    }
                }
                if (seen_dir_layer.has_value()) {
                    std::string child_path = OverlayInner::child_path(path, entry->name);
                    if (this->is_opaque_dir_at(*seen_dir_layer, child_path)) {
                        continue;
                    }
                }
                if (OvlNode *existing = this->nodes.get_mut(*existing_id)) {
                    existing->last_layer_idx = layer_idx;
                }
                continue;
            }

            // If whited out by a higher layer, skip
            if (const OvlNode *p = this->nodes.get(parent_id)) {
                if (p->is_whiteout(entry->name)) {
                    continue;
                }
            }

            // Check for .wh.<name> file whiteout
            if (this->is_wh_file(layer_idx, path, entry->name)) {
                if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                    parent->insert_whiteout(entry->name);
                }
                continue;
            }

            // Check if entry itself is a .wh. prefix whiteout
            if (auto whited_name = OverlayInner::wh_prefix_name(entry->name)) {
                // If the whited-out name already exists from a higher layer, skip
                bool already_exists = false;
                if (const OvlNode *p = this->nodes.get(parent_id)) {
                    already_exists = p->get_child(*whited_name).has_value();
                }
                if (already_exists) {
                    continue;
                }
                if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                    parent->insert_whiteout(std::string(*whited_name));
                }
                continue;
            }

            // Check for char device (0,0) whiteout
            if (entry->dtype == DT_CHR || entry->dtype == DT_UNKNOWN) {
                std::string node_path = OverlayInner::child_path(path, entry->name);
                auto st =
                    this->layers[layer_idx].ds->statat(node_path, AT_SYMLINK_NOFOLLOW, STATX_TYPE);
                if (st && OverlayInner::is_chardev_whiteout(*st)) {
                    if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                        parent->insert_whiteout(entry->name);
                    }
                    continue;
                }
            }

            // Normal entry
            bool is_dir = entry->dtype == DT_DIR;
            std::string node_path = OverlayInner::child_path(path, entry->name);

            uint64_t ino;
            uint64_t dev;
            uint32_t mode;
            uint64_t nlink;
            if (config.fast_ino_check) {
                ino = entry->ino;
                dev = 0;
                mode = is_dir ? S_IFDIR : 0;
                nlink = 1;
            } else {
                auto st = this->layers[layer_idx].ds->statat(node_path, AT_SYMLINK_NOFOLLOW,
                                                             STATX_TYPE | STATX_MODE | STATX_NLINK |
                                                                 STATX_INO);
                if (st) {
                    ino = static_cast<uint64_t>(st->st_ino);
                    dev = static_cast<uint64_t>(st->st_dev);
                    mode = st->st_mode;
                    nlink = static_cast<uint64_t>(st->st_nlink);
                } else {
                    ino = entry->ino;
                    dev = 0;
                    mode = is_dir ? S_IFDIR : 0;
                    nlink = 1;
                }
            }

            bool actual_is_dir = (mode & S_IFMT) == S_IFDIR || is_dir;

            // A directory copied up from a lower layer keeps the inode
            // of its origin, as it had before the copy-up.
            if (!config.fast_ino_check && actual_is_dir && layer_idx == 0 &&
                this->upper_layer().has_value()) {
                if (auto origin = this->lookup_origin(node_path, last_layer_stop)) {
                    ino = origin->first;
                    dev = origin->second;
                }
            }

            OvlNode child = OvlNode(entry->name, layer_idx, ino, dev, actual_is_dir);
            child.mode = mode;
            child.tmp_nlink = nlink;
            child.last_layer_idx = layer_idx;
            child.parent = parent_id;
            this->insert_child_node(parent_id, std::move(child));
        }

        auto opaque = whiteout::is_directory_opaque(*this->layers[layer_idx].ds, path);
        if (opaque && *opaque) {
            stop_lookup = true;
        }
    }

    if (OvlNode *n = this->nodes.get_mut(parent_id)) {
        n->mark_loaded();
    }
}

// Look up a file by parent inode and name.
std::optional<NodeId> OverlayInner::do_lookup_file(uint64_t parent_ino,
                                                   std::optional<std::string_view> name,
                                                   const OverlayConfig &config) {
    auto parent_id = this->lookup_node_id(parent_ino);
    if (!parent_id) {
        return std::nullopt;
    }

    if (!name.has_value()) {
        return *parent_id;
    }

    // Check children first
    if (const OvlNode *p = this->nodes.get(*parent_id)) {
        if (auto child_id = p->get_child(*name)) {
            return *child_id;
        }
    }

    // Check if name is whiteout (deleted by upper layer)
    if (const OvlNode *p = this->nodes.get(*parent_id)) {
        if (p->is_whiteout(*name)) {
            return std::nullopt;
        }
    }

    // If not loaded, do a lazy lookup
    bool loaded = true;
    if (const OvlNode *p = this->nodes.get(*parent_id)) {
        loaded = p->is_loaded();
    }
    if (!loaded) {
        return this->do_lazy_lookup(*parent_id, *name, config);
    }
    return std::nullopt;
}

// Perform lazy lookup for a single entry across layers.
std::optional<NodeId> OverlayInner::do_lazy_lookup(NodeId parent_id, std::string_view name,
                                                   const OverlayConfig &) {
    std::string parent_path = this->node_path(parent_id);
    auto last_layer_idx_opt = this->dir_last_layer(parent_id);
    if (!last_layer_idx_opt) {
        return std::nullopt;
    }
    size_t last_layer_idx = *last_layer_idx_opt;
    std::optional<OvlNode> found_node;
    bool stop_lookup = false;

    for (size_t layer_idx = 0; layer_idx < this->layers.size(); layer_idx++) {
        if (stop_lookup) {
            break;
        }
        if (last_layer_idx == layer_idx) {
            stop_lookup = true;
        }

        std::string path = OverlayInner::child_path(parent_path, name);

        auto stat_result = this->layers[layer_idx].ds->statat(
            path, AT_SYMLINK_NOFOLLOW, STATX_TYPE | STATX_MODE | STATX_NLINK | STATX_INO);

        if (!stat_result) {
            int err = stat_result.error().err;
            if (err == ENOENT || err == ENOTDIR || err == EACCES) {
                if (found_node.has_value()) {
                    continue;
                }
                // Whiteout found: record in parent's whiteout set and stop
                if (this->is_wh_file(layer_idx, parent_path, name)) {
                    if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                        parent->insert_whiteout(std::string(name));
                    }
                    return std::nullopt;
                }
                continue;
            }
            return std::nullopt;
        }
        const sys::Stat &st = *stat_result;
        if (found_node.has_value()) {
            found_node->tmp_ino = static_cast<uint64_t>(st.st_ino);
            found_node->tmp_dev = static_cast<uint64_t>(st.st_dev);
            found_node->tmp_nlink = static_cast<uint64_t>(st.st_nlink);
            found_node->last_layer_idx = layer_idx;
            // An opaque directory hides the layers below it.
            if (found_node->is_dir() && (st.st_mode & S_IFMT) == S_IFDIR &&
                this->is_opaque_dir_at(layer_idx, path)) {
                stop_lookup = true;
            }
            continue;
        }

        // Whiteout found: record in parent's whiteout set and stop
        if (this->is_wh_file(layer_idx, parent_path, name)) {
            if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                parent->insert_whiteout(std::string(name));
            }
            return std::nullopt;
        }

        if (auto whited = OverlayInner::wh_prefix_name(name)) {
            if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                parent->insert_whiteout(std::string(*whited));
            }
            return std::nullopt;
        }
        if (OverlayInner::is_chardev_whiteout(st)) {
            if (OvlNode *parent = this->nodes.get_mut(parent_id)) {
                parent->insert_whiteout(std::string(name));
            }
            return std::nullopt;
        }

        bool is_dir = (st.st_mode & S_IFMT) == S_IFDIR;
        OvlNode child = OvlNode(std::string(name), layer_idx, static_cast<uint64_t>(st.st_ino),
                                static_cast<uint64_t>(st.st_dev), is_dir);
        child.mode = st.st_mode;
        child.tmp_nlink = static_cast<uint64_t>(st.st_nlink);
        child.last_layer_idx = layer_idx;
        child.parent = parent_id;

        if (is_dir) {
            auto opaque = whiteout::is_directory_opaque(*this->layers[layer_idx].ds, path);
            if (opaque && *opaque) {
                child.last_layer_idx = layer_idx;
                stop_lookup = true;
            }
        }

        found_node = std::move(child);
    }

    if (found_node) {
        OvlNode child = std::move(*found_node);
        std::string child_name = child.name;
        uint64_t tmp_ino = child.tmp_ino;
        uint64_t tmp_dev = child.tmp_dev;
        uint32_t mode = child.mode;
        bool is_lower = this->layers[child.layer_idx].low;

        NodeId child_id = this->nodes.insert(std::move(child));

        if (tmp_ino != 0) {
            this->inodes.register_node(this->nodes, child_id, tmp_ino, tmp_dev, mode, is_lower);
        }

        OvlNode *parent = this->nodes.get_mut(parent_id);
        if (parent == nullptr) {
            return std::nullopt;
        }
        parent->insert_child(child_name, child_id);
        return child_id;
    }
    return std::nullopt;
}

// Reload a directory's children from all layers.
bool OverlayInner::reload_dir(NodeId node_id, const OverlayConfig &config) {
    if (const OvlNode *n = this->nodes.get(node_id)) {
        if (n->is_loaded()) {
            return true;
        }
    } else {
        return true;
    }

    std::string path = this->node_path(node_id);
    auto last_layer = this->dir_last_layer(node_id);
    if (!last_layer) {
        return false;
    }

    this->load_dir_impl(node_id, path, *last_layer, config);
    return true;
}

std::vector<DirEntry> OverlayInner::build_dir_entries(NodeId node_id, const OverlayConfig &config) {
    this->reload_dir(node_id, config);

    const OvlNode *node = this->nodes.get(node_id);
    if (node == nullptr) {
        return std::vector<DirEntry>();
    }

    // Compute dir path once for all children (avoids N parent-chain walks)
    std::string dir_path = this->node_path(node_id);

    std::vector<DirEntry> entries;

    // "." entry
    uint64_t self_ino = this->get_st_ino_with_path(*node, dir_path, config);
    std::optional<FileAttr> self_attr;
    if (auto st = this->rpl_stat_with_path(node_id, -1, config, dir_path)) {
        self_attr = stat_to_attr(*st);
    }
    entries.push_back(DirEntry{.name = std::string("."),
                               .ino = self_ino,
                               .mode = static_cast<uint32_t>(S_IFDIR),
                               .attr = self_attr,
                               .node_id = node_id});

    // ".." entry
    std::optional<NodeId> parent_id = node->parent;
    uint64_t parent_ino = self_ino;
    std::optional<FileAttr> parent_attr = self_attr;
    if (parent_id.has_value()) {
        if (const OvlNode *parent = this->nodes.get(*parent_id)) {
            std::string parent_path = this->node_path(*parent_id);
            uint64_t ino = this->get_st_ino_with_path(*parent, parent_path, config);
            std::optional<FileAttr> attr;
            if (auto st = this->rpl_stat_with_path(*parent_id, -1, config, parent_path)) {
                attr = stat_to_attr(*st);
            }
            parent_ino = ino;
            parent_attr = attr;
        }
    }
    entries.push_back(DirEntry{.name = std::string(".."),
                               .ino = parent_ino,
                               .mode = static_cast<uint32_t>(S_IFDIR),
                               .attr = parent_attr,
                               .node_id = parent_id});

    // Collect child references without cloning names, sort by reference
    std::vector<std::pair<std::string_view, NodeId>> child_ids;
    if (auto children = node->children()) {
        child_ids.reserve((*children).size());
        for (const auto &[child_name, child_id] : *children) {
            child_ids.emplace_back(std::string_view(child_name), child_id);
        }
    }
    std::sort(child_ids.begin(), child_ids.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });

    // Reusable buffer for child paths (avoids N allocations)
    std::string path_buf;
    path_buf.reserve(dir_path.size() + 256);
    for (const auto &[child_name, child_id] : child_ids) {
        const OvlNode *child = this->nodes.get(child_id);
        if (child != nullptr && !child->hidden) {
            // Build child path in reusable buffer
            path_buf.clear();
            if (dir_path != ".") {
                path_buf.append(dir_path);
                path_buf.push_back('/');
            }
            path_buf.append(child->name);

            uint64_t ino = this->get_st_ino_with_path(*child, path_buf, config);
            std::optional<FileAttr> attr;
            if (auto st = this->rpl_stat_with_path(child_id, -1, config, path_buf)) {
                attr = stat_to_attr(*st);
            }
            entries.push_back(DirEntry{.name = std::string(child_name),
                                       .ino = ino,
                                       .mode = child->mode,
                                       .attr = attr,
                                       .node_id = child_id});
        }
    }

    return entries;
}

uint64_t OverlayInner::next_wd_counter() {
    uint64_t c = this->wd_counter;
    this->wd_counter += 1;
    return c;
}

std::optional<const OvlLayer *> OverlayInner::upper_layer() const {
    if (this->layers.empty() || this->layers.front().low) {
        return std::nullopt;
    }
    return &this->layers.front();
}

// Whether an active option needs this daemon to see the file's data writes.
//
// - max_upper_bytes: the meter reserves every growth of the upper layer in
//   the call that asks for it (write, ftruncate, fallocate,
//   copy_file_range, copy-up), so that call must reach us; a passthrough
//   handle grows the backing file behind the meter's back.  The bound arms
//   only with an upper directory -- the condition quota::init() applies to
//   the same two fields (src/main.cpp passes config.upperdir).
// - trash: a file of the upper layer truncated in place is kept before the
//   truncation (OverlayFs::trash_before_truncate, called from setattr and
//   from an O_TRUNC open), so the daemon must see the truncation.
//
// verify_cost and fsync=0 (volatile) are not here: OverlayFs::init decides
// them for the whole mount, before the first request, by not negotiating
// FUSE_PASSTHROUGH at all (src/overlay/ops_attr.cpp).
bool daemon_must_see_data_writes(const OverlayConfig& config) {
    if (config.max_upper_bytes != 0 && config.upperdir.has_value()) {
        return true;
    }
    return config.trash.has_value();
}

// Whether the file behind `node_id` may be handed to the kernel as a
// FUSE passthrough backing.
//
// The kernel binds one backing file per inode and keeps routing I/O to it
// for as long as any passthrough handle is open, so a copy-up that happens
// meanwhile leaves the kernel reading and *writing* the read-only lower
// file.  It cannot be repaired either, because it insists that all opens
// of an inode agree on passthrough or none of them use it, so we cannot
// switch the inode over to plain FUSE I/O once a backing exists.
//
// The answer must therefore stay the same for the whole life of the inode,
// which rules out `layer_idx`: copy-up resets it to 0 and the same inode
// would flip from cached to passthrough halfway through.  `last_layer_idx`
// survives copy-up, so `== 0` means the name exists on the top layer only
// and nothing can ever replace the file behind it.  A mount without an
// upper layer cannot copy up at all, so everything there qualifies.
//
// C++: Rust defect (overlay.rs 04ca1ff) fixed here -- the answer ignored the
// options that need the daemon to handle the data writes, and the create
// reply (overlay.rs 4726, src/overlay/ops_create.cpp) never asked this
// question at all, so a file *created* under max_upper_bytes was given a
// passthrough backing and its writes never reached the meter.  Measured by
// the coordinator with sudo: tests/test-max-upper.sh case 1 fails on the
// Rust binary and on this port alike with
// "write beyond cap: expected ENOSPC, got: ok", and both pass 12/12 with
// FUSE_OVERLAYFS_NO_PASSTHROUGH=1.  Unprivileged the kernel refuses
// passthrough, which is why every non-root run passed.
bool OverlayInner::may_passthrough(NodeId node_id, const OverlayConfig& config) const {
    if (!this->upper_layer().has_value()) {
        // Nothing can be written into a mount without an upper layer, so no
        // option has a write to see: keep passthrough there.
        return true;
    }
    if (daemon_must_see_data_writes(config)) {
        return false;
    }
    const OvlNode *n = this->nodes.get(node_id);
    return n != nullptr && n->last_layer_idx == 0;
}

// Ensure a node is on the upper layer (copy-up if needed).
std::expected<void, FsError> OverlayInner::get_node_up(NodeId node_id) {
    if (!this->upper_layer().has_value()) {
        return std::unexpected(FsError{.err = EROFS});
    }
    const OvlNode *node = this->nodes.get(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError{.err = ENOENT});
    }
    size_t layer_idx = node->layer_idx;
    if (layer_idx == 0) {
        auto layer0 = this->layer(0);
        if (!layer0) {
            return std::unexpected(layer0.error());
        }
        if (!(*layer0)->low) {
            return {};
        }
    }
    return copyup(this->layers, this->nodes, node_id, this->workdir_fd, this->wd_counter,
                  this->sync_copyup);
}

// Hide a node: move it to workdir and create whiteout if needed.
std::expected<void, FsError> OverlayInner::hide_node(NodeId node_id, bool unlink_src) {
    auto upper = this->upper();
    if (!upper) {
        return std::unexpected(upper.error());
    }
    int upper_fd = (*upper)->ds->root_fd();
    std::string newname;
    if (unlink_src) {
        std::string node_path = this->node_path(node_id);
        const OvlNode *node = this->nodes.get(node_id);
        if (node == nullptr) {
            return std::unexpected(FsError{.err = ENOENT});
        }
        std::string node_name = node->name;
        size_t last_layer_idx = node->last_layer_idx;
        std::optional<NodeId> parent_id = node->parent;

        // The root node's own last_layer_idx stays 0; dir_last_layer()
        // knows it merges every layer, so ask it instead.
        std::optional<size_t> parent_last;
        if (parent_id.has_value()) {
            parent_last = this->dir_last_layer(*parent_id);
        }
        bool needs_whiteout = last_layer_idx > 0 || (parent_last.has_value() && *parent_last > 0);

        // Safely resolve the source path's parent to avoid symlink traversal
        // C++: Rust aliased sys::openat2::open_parent_safe_cstr as safe_parent.
        auto safe = sys::open_parent_safe_cstr(upper_fd, node_path);
        if (!safe) {
            return std::unexpected(safe.error());
        }
        auto &[src_guard, src_dirfd, c_name] = *safe;

        // RENAME_NOREPLACE: an entry already in the workdir is never
        // replaced; claim_wd_name takes the next number on EEXIST.
        // C++: glibc defines RENAME_NOREPLACE / RENAME_WHITEOUT as macros
        // (<stdio.h> with __USE_GNU, <linux/fs.h>), so the Rust constants keep
        // their values under a _FLAG suffix instead of their names.
        const uint32_t RENAME_NOREPLACE_FLAG = 1u << 0;
        const uint32_t RENAME_WHITEOUT_FLAG = 1u << 2;
        int wd_fd = this->workdir_fd;
        auto into_wd = [&](std::string_view c, uint32_t flags) {
            return sys::renameat2(src_dirfd, c_name, wd_fd, c, RENAME_NOREPLACE_FLAG | flags);
        };
        std::optional<std::string> renamed_with_whiteout;
        if (needs_whiteout && this->can_mknod) {
            auto claimed = claim_wd_name<void>(this->wd_counter, [&](std::string_view c) {
                return into_wd(c, RENAME_WHITEOUT_FLAG);
            });
            if (claimed) {
                renamed_with_whiteout = claimed->name;
            }
        }
        if (renamed_with_whiteout.has_value()) {
            newname = *renamed_with_whiteout;
        } else {
            if (needs_whiteout) {
                if (parent_id.has_value()) {
                    std::string parent_path = this->node_path(*parent_id);
                    // C++: the fallback places a .wh.<name> whiteout and never a
                    // 0,0 char device, which diverges from the Rust oracle on
                    // purpose.  The oracle passed can_mknod here, so when the
                    // renameat2(RENAME_WHITEOUT) above failed the mknod hit the
                    // name this very node still occupies and answered EEXIST:
                    // get_node_up left the file in the upper layer, so the name
                    // is taken, and a same-named whiteout cannot be created
                    // before the rename into the workdir (the C original had no
                    // such conflict: its whiteout was a .wh.<name> file too,
                    // commit 4dd791a).  Measured 2026-12-12 with upperdir on an
                    // overlayfs, which answers EINVAL for every RENAME_WHITEOUT
                    // combination: `rm` through the mount replied EEXIST for a
                    // lower file, for an upper file, for a file in a lower
                    // directory and for a file a rename had just produced.
                    //
                    // The .wh. form is also the only one available there: mknod
                    // of a 0,0 char device through an overlayfs upper answers
                    // EPERM inside a user namespace, even when that overlay's
                    // own upper is a tmpfs of the same namespace.  And it does
                    // not need the name free, which is what keeps this order
                    // crash-safe: the whiteout exists BEFORE the file leaves its
                    // name, so an interruption at any point leaves either the
                    // file or its whiteout at the name and never uncovers the
                    // lower entry.  If the rename below then fails, the reply
                    // carries the error while the next scan reports the name
                    // deleted (the data stays in the upper layer); the reverse
                    // order would leave the name free, which is the revival this
                    // one prevents.  A same-named char device could only be
                    // placed atomically by RENAME_WHITEOUT itself -- the
                    // operation that just failed here.
                    auto r = whiteout::create_whiteout(upper_fd, parent_path, node_name,
                                                       /*can_mknod=*/false);
                    if (!r) {
                        return std::unexpected(r.error());
                    }
                }
            }
            auto claimed = claim_wd_name<void>(this->wd_counter,
                                               [&](std::string_view c) { return into_wd(c, 0); });
            if (!claimed) {
                return std::unexpected(claimed.error());
            }
            newname = claimed->name;
        }
    } else {
        newname = std::to_string(this->next_wd_counter());
    }

    // Update node state
    OvlNode *node = this->nodes.get_mut(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError{.err = ENOENT});
    }
    node->hidden_dirfd = this->workdir_fd;
    node->hidden_path = std::optional<std::string>(newname);
    node->hidden = true;
    std::optional<NodeId> parent_id = node->parent;
    if (node->is_dir()) {
        node->do_rmdir = true;
    } else {
        node->do_unlink = true;
    }

    if (parent_id.has_value()) {
        if (OvlNode *parent = this->nodes.get_mut(*parent_id)) {
            parent->mark_unloaded();
        }
    }
    if (OvlNode *n = this->nodes.get_mut(node_id)) {
        n->parent = std::nullopt;
    }

    return {};
}

// Helper to get a node_id for write operations that need to find by FUSE ino.
// Resolve a FUSE inode to a NodeId, checking for existence and whiteouts.
std::expected<NodeId, FsError> OverlayInner::resolve_node(uint64_t ino) const {
    auto node_id = this->lookup_node_id(ino);
    if (!node_id) {
        return std::unexpected(FsError{.err = ENOENT});
    }
    if (this->is_whiteout_or_missing(*node_id)) {
        return std::unexpected(FsError{.err = ENOENT});
    }
    return *node_id;
}

// Resolve a FUSE inode to a NodeId for write operations (no whiteout check).
std::expected<NodeId, FsError> OverlayInner::resolve_node_for_write(uint64_t ino) {
    auto node_id = this->lookup_node_id(ino);
    if (!node_id) {
        return std::unexpected(FsError{.err = ENOENT});
    }
    return *node_id;
}

// Create a child node, insert into arena and parent, register in inode table.
// Returns (child_id, fuse_ino) or error.
std::optional<std::pair<NodeId, uint64_t>>
OverlayInner::create_and_register_child(NodeId parent_id, std::string_view name,
                                        const sys::Stat &st, bool is_dir) {
    OvlNode child = OvlNode(std::string(name), 0, static_cast<uint64_t>(st.st_ino),
                            static_cast<uint64_t>(st.st_dev), is_dir);
    child.parent = parent_id;
    child.mode = st.st_mode;
    child.tmp_nlink = static_cast<uint64_t>(st.st_nlink);
    if (is_dir) {
        child.mark_loaded();
    }

    NodeId child_id = this->nodes.insert(std::move(child));
    auto registered =
        this->inodes.register_node(this->nodes, child_id, static_cast<uint64_t>(st.st_ino),
                                   static_cast<uint64_t>(st.st_dev), st.st_mode, false);
    if (!registered) {
        return std::nullopt;
    }
    auto [fuse_ino, key] = *registered;
    this->inodes.inc_lookup(key);

    OvlNode *parent = this->nodes.get_mut(parent_id);
    if (parent == nullptr) {
        return std::nullopt;
    }
    parent->insert_child(std::string(name), child_id);
    return std::make_pair(child_id, fuse_ino);
}

// posix_acl_create_masq of the kernel (fs/posix_acl.c) on the xattr form of
// an ACL (u32 version 2, then entries u16 tag, u16 perm, u32 id, little
// endian): the access ACL of a new object from the parent's DEFAULT ACL and
// the requested MODE (permission bits), and the resulting mode. The third
// value is true when the ACL has entries beyond owner/group/other (it must
// be stored; otherwise the mode alone says it all). None: malformed.
std::optional<std::tuple<std::string, uint32_t, bool>> acl_create_masq(std::string_view default_acl,
                                                                       uint32_t mode) {
    const uint16_t USER_OBJ = 0x01;
    const uint16_t USER = 0x02;
    const uint16_t GROUP_OBJ = 0x04;
    const uint16_t GROUP = 0x08;
    const uint16_t MASK = 0x10;
    const uint16_t OTHER = 0x20;
    if (default_acl.size() < 4 || (default_acl.size() - 4) % 8 != 0) {
        return std::nullopt;
    }
    auto le16 = [](const char *p) {
        return static_cast<uint16_t>(static_cast<uint8_t>(p[0]) |
                                     (static_cast<uint8_t>(p[1]) << 8));
    };
    auto le32 = [](const char *p) {
        return static_cast<uint32_t>(static_cast<uint8_t>(p[0])) |
               (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) << 8) |
               (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 16) |
               (static_cast<uint32_t>(static_cast<uint8_t>(p[3])) << 24);
    };
    if (le32(default_acl.data()) != 2) {
        return std::nullopt;
    }
    std::string acl(default_acl);
    uint32_t m = mode;
    bool extended = false;
    std::optional<size_t> group_obj;
    std::optional<size_t> mask;
    for (size_t off = 4; off < acl.size(); off += 8) {
        uint16_t tag = le16(&acl[off]);
        uint32_t perm = static_cast<uint32_t>(le16(&acl[off + 2]));
        uint32_t new_perm;
        switch (tag) {
        case USER_OBJ: {
            uint32_t p = perm & (m >> 6) & 7;
            m &= (p << 6) | ~uint32_t{0700};
            new_perm = p;
            break;
        }
        case USER:
        case GROUP:
            extended = true;
            new_perm = perm;
            break;
        case GROUP_OBJ:
            group_obj = off;
            new_perm = perm;
            break;
        case MASK:
            extended = true;
            mask = off;
            new_perm = perm;
            break;
        case OTHER: {
            uint32_t p = perm & m & 7;
            m &= p | ~uint32_t{0007};
            new_perm = p;
            break;
        }
        default:
            return std::nullopt;
        }
        acl[off + 2] = static_cast<char>(static_cast<uint16_t>(new_perm) & 0xff);
        acl[off + 3] = static_cast<char>((static_cast<uint16_t>(new_perm) >> 8) & 0xff);
    }
    std::optional<size_t> off_opt = mask.has_value() ? mask : group_obj;
    if (!off_opt) {
        return std::nullopt;
    }
    size_t off = *off_opt;
    uint32_t perm = static_cast<uint32_t>(le16(&acl[off + 2])) & (m >> 3) & 7;
    m &= (perm << 3) | ~uint32_t{0070};
    acl[off + 2] = static_cast<char>(static_cast<uint16_t>(perm) & 0xff);
    acl[off + 3] = static_cast<char>((static_cast<uint16_t>(perm) >> 8) & 0xff);
    return std::make_tuple(acl, m, extended);
}

} // namespace ovl
