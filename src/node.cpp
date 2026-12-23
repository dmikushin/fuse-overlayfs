// SPDX-License-Identifier: GPL-2.0-or-later
//
// Node and inode management for the overlay filesystem (port of src/node.rs).

#include "node.hpp"

#include <algorithm>

// C++: `crate::sys::fs::unlinkat` (owner: sysa), used by OvlNode's Drop.
#include "sys/fs.hpp"

namespace ovl {

/// Global node/inode statistics (for SIGUSR1 reporting).
std::atomic<uint64_t> STAT_NODES{0};
std::atomic<uint64_t> STAT_INODES{0};
/// Whether FUSE passthrough was negotiated (set by init(), read by SIGUSR1).
std::atomic<bool> STAT_PASSTHROUGH{false};

NodeArena::NodeArena() { next_id = 1; }

/// Insert a node into the arena. Returns its NodeId.
NodeId NodeArena::insert(OvlNode node) {
    NodeId id(next_id);
    next_id += 1;
    STAT_NODES.fetch_add(1, std::memory_order_relaxed);
    map.insert_or_assign(id, std::make_unique<OvlNode>(std::move(node)));
    return id;
}

/// Get a shared reference to a node.
const OvlNode *NodeArena::get(const NodeId &id) const {
    auto it = map.find(id);
    if (it == map.end()) {
        return nullptr;
    }
    return it->second.get();
}

/// Get a shared reference to a node, from a mutable arena (const overload).
OvlNode *NodeArena::get(const NodeId &id) {
    const NodeArena &self = *this;
    return const_cast<OvlNode *>(self.get(id));
}

/// Get a mutable reference to a node.
OvlNode *NodeArena::get_mut(const NodeId &id) { return get(id); }

/// Remove a node from the arena, returning it. Triggers Drop (cleanup).
std::unique_ptr<OvlNode> NodeArena::remove(const NodeId &id) {
    auto it = map.find(id);
    if (it == map.end()) {
        return nullptr;
    }
    std::unique_ptr<OvlNode> node = std::move(it->second);
    map.erase(it);
    STAT_NODES.fetch_sub(1, std::memory_order_relaxed);
    return node;
}

/// Check if a node exists.
bool NodeArena::contains_key(const NodeId &id) const { return map.find(id) != map.end(); }

/// Create a new node (not yet in the arena, call arena.insert() after).
/// Set `parent` after insertion to link into the tree. Path is computed
/// lazily via `compute_path()`.
OvlNode::OvlNode(std::string name_in, size_t layer_idx_in, uint64_t ino, uint64_t dev,
                 bool is_dir_in) {
    uint64_t name_hash = fnv1a_name_hash_pub(name_in);

    if (is_dir_in) {
        dir_state = DirState(DirState::Dir{});
    } else {
        dir_state = DirState{};
    }

    parent = std::nullopt;
    layer_idx = layer_idx_in;
    last_layer_idx = layer_idx_in;
    tmp_ino = ino;
    tmp_dev = dev;
    tmp_nlink = 1;
    name = std::move(name_in);
    hidden_path = std::nullopt;
    hidden_dirfd = -1;
    this->name_hash = name_hash;
    n_links = 0;
    mode = is_dir_in ? S_IFDIR : 0;
    do_unlink = false;
    do_rmdir = false;
    hidden = false;
}

OvlNode::~OvlNode() {
    // Clean up hidden files (moved to workdir for deferred deletion)
    if (hidden_path.has_value()) {
        const std::string &path = *hidden_path;
        // C++: `CString::new(path.as_bytes())` errors on an interior NUL and
        // the Rust code then deletes nothing; so does this.
        if (path.find('\0') != std::string::npos) {
            return;
        }
        if (do_unlink) {
            (void)sys::unlinkat(hidden_dirfd, path, 0);
        }
        if (do_rmdir) {
            (void)sys::unlinkat(hidden_dirfd, path, AT_REMOVEDIR);
        }
    }
}

bool OvlNode::is_dir() const { return dir_state.is_dir(); }

bool OvlNode::is_loaded() const { return dir_state.is_loaded(); }

void OvlNode::mark_loaded() {
    if (DirState::Dir *d = dir_state.dir()) {
        d->loaded = true;
    }
}

/// Mark directory as needing re-scan. Preserves existing children;
/// they remain valid, but missing names may exist on lower layers.
void OvlNode::mark_unloaded() {
    if (DirState::Dir *d = dir_state.dir()) {
        d->loaded = false;
    }
}

/// Look up a child by name, returning its NodeId.
std::optional<NodeId> OvlNode::get_child(std::string_view name_in) const {
    if (const DirState::Dir *d = dir_state.dir()) {
        auto it = d->children.find(std::string(name_in));
        if (it != d->children.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

/// Get a reference to the children map (directories only).
const FxHashMap *OvlNode::children() const {
    if (const DirState::Dir *d = dir_state.dir()) {
        return &d->children;
    }
    return nullptr;
}

/// Get a mutable reference to the children map (directories only).
FxHashMap *OvlNode::children_mut() {
    if (DirState::Dir *d = dir_state.dir()) {
        return &d->children;
    }
    return nullptr;
}

/// Insert a child NodeId. Returns the old child's NodeId if one existed.
/// Also removes any whiteout for this name since the child now exists.
std::optional<NodeId> OvlNode::insert_child(std::string name_in, NodeId child_id) {
    if (DirState::Dir *d = dir_state.dir()) {
        d->whiteouts.erase(name_in);
        // C++: HashMap::insert returns the OLD value for the key. The iterator
        // that insert_or_assign hands back reads the NEW one, so the old id is
        // taken before the write.
        auto it = d->children.find(name_in);
        if (it != d->children.end()) {
            NodeId old = it->second;
            d->children.insert_or_assign(std::move(name_in), child_id);
            return old;
        }
        d->children.insert_or_assign(std::move(name_in), child_id);
    }
    return std::nullopt;
}

/// Remove a child by name, returning its NodeId.
std::optional<NodeId> OvlNode::remove_child(std::string_view name_in) {
    FxHashMap *children_map = children_mut();
    if (children_map == nullptr) {
        return std::nullopt;
    }
    auto it = children_map->find(std::string(name_in));
    if (it == children_map->end()) {
        return std::nullopt;
    }
    NodeId id = it->second;
    children_map->erase(it);
    return id;
}

/// Check if a name is whiteout (deleted by an upper layer).
bool OvlNode::is_whiteout(std::string_view name_in) const {
    if (const DirState::Dir *d = dir_state.dir()) {
        return d->whiteouts.contains(std::string(name_in));
    }
    return false;
}

/// Mark a name as whiteout (deleted by an upper layer).
void OvlNode::insert_whiteout(std::string name_in) {
    if (DirState::Dir *d = dir_state.dir()) {
        d->whiteouts.insert(std::move(name_in));
    }
}

/// Compute a FUSE inode number from an (ino, dev) pair.
/// When all layers are on the same device, we use the raw inode number.
/// When layers span devices, we hash (ino, dev) to produce a unique-ish value.
/// The result must never be 0 or 1 (FUSE_ROOT_ID).
uint64_t compute_fuse_ino(uint64_t ino, uint64_t dev, bool same_device) {
    if (same_device) {
        if (ino <= 1) {
            return ino + 2;
        }
        return ino;
    }
    uint64_t hash = ino;
    hash ^= dev * 0x9e3779b97f4a7c15ULL;
    hash = hash * 0x517cc1b727220a95ULL;
    hash ^= hash >> 32;
    if (hash <= 1) {
        return hash + 2;
    }
    return hash;
}

InodeTable::InodeTable() {
    STAT_INODES.store(0, std::memory_order_relaxed);
    // C++: the Rust body repeats the field defaults of `InodeTable::new()`
    // (`same_device: true`, `next_fallback: 0x8000_0000_0000_0000`).
    same_device = true;
    next_fallback = 0x8000000000000000ULL;
}

void InodeTable::set_same_device(bool same) { same_device = same; }

/// Look up an OvlIno by its FUSE inode number.
const OvlIno *InodeTable::fuse_to_ino(uint64_t fuse_ino) const {
    auto key_it = fuse_map.find(fuse_ino);
    if (key_it == fuse_map.end()) {
        return nullptr;
    }
    const InodeKey &key = key_it->second;
    auto it = table.find(key);
    if (it == table.end()) {
        return nullptr;
    }
    return it->second.get();
}

/// Look up by InodeKey.
const OvlIno *InodeTable::get_by_key(const InodeKey &key) const {
    auto it = table.find(key);
    if (it == table.end()) {
        return nullptr;
    }
    return it->second.get();
}

/// Register a node in the inode table. If an inode with the same (ino, dev)
/// already exists, the node is linked to it (hardlink tracking).
/// Returns the FUSE inode number and the InodeKey to use for inc_lookup.
std::optional<std::pair<uint64_t, InodeKey>> InodeTable::register_node(const NodeArena &arena,
                                                                       NodeId node_id, uint64_t ino,
                                                                       uint64_t dev, uint32_t mode,
                                                                       bool is_lower) {
    auto nm_it = node_map.find(node_id);
    if (nm_it != node_map.end()) {
        const InodeKey &existing_key = nm_it->second;
        auto existing_it = table.find(existing_key);
        if (existing_it != table.end()) {
            return std::make_pair(existing_it->second->fuse_ino, existing_key);
        }
    }

    if (ino == 0) {
        // No underlying inode identity: `ino == 0` is what a layer reports
        // when it has none (sys/statx passes st_ino through; a readdir entry
        // with d_ino 0 or a scan whose statat failed and fell back to d_ino
        // gives a node with tmp_ino 0, see src/overlay/dir.cpp load_dir_impl).
        // Keying such a node under {0, dev} would make every unknown-inode
        // node one "hardlink" of all the others -- they would all share one
        // FUSE inode, and two distinct directories would get the same nodeid
        // (a directory is registered even with tmp_ino 0). Give the node its
        // own monotonic FUSE inode instead, as a broken lower hardlink gets,
        // but with the normal entry timeout (`underlying_hardlink` false: the
        // number is unique and never reused).
        return register_synthetic(node_id, mode, false);
    }

    InodeKey key{ino, dev};

    // Break lower-layer hardlinks eagerly.  A lower-layer non-directory with
    // more than one link may be reachable under several paths in the merged
    // tree.  If such aliases shared a FUSE inode we could not tell which path
    // a copy-up/chmod targets, and using the raw inode number as the FUSE
    // inode is unsafe: it is non-deterministic which alias registers first
    // (concurrent readdirplus), and once that node is forgotten the raw
    // number can be reused for a different alias, so the kernel's cached
    // path->inode mapping would resolve to the wrong file.  Giving every
    // lower hardlink alias its own stable, never-reused FUSE inode (as the C
    // implementation does via per-node inode identity) avoids all of this.
    bool is_dir_mode = (mode & S_IFMT) == S_IFDIR;
    if (is_lower && !is_dir_mode) {
        uint64_t nlink = 1;
        if (const OvlNode *n = arena.get(node_id)) {
            nlink = n->tmp_nlink;
        }
        if (nlink > 1) {
            auto existing_it = table.find(key);
            if (existing_it != table.end()) {
                // HashSet::retain, a test over every element.
                std::unordered_set<NodeId, FxHash<NodeId>> &nodes = existing_it->second->nodes;
                for (auto it = nodes.begin(); it != nodes.end();) {
                    if (!arena.contains_key(*it)) {
                        it = nodes.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (!existing_it->second->nodes.empty()) {
                    existing_it->second->underlying_hardlink = true;
                }
            }
            return register_broken_hardlink(node_id, key, mode);
        }
    }

    auto existing_it = table.find(key);
    if (existing_it != table.end()) {
        OvlIno &existing_ino = *existing_it->second;
        // Prune dead nodes (removed from arena but not yet forgotten)
        for (auto it = existing_ino.nodes.begin(); it != existing_ino.nodes.end();) {
            if (!arena.contains_key(*it)) {
                it = existing_ino.nodes.erase(it);
            } else {
                ++it;
            }
        }

        if (!existing_ino.nodes.empty()) {
            // Check if this is a duplicate (same path or directory)
            std::string new_path = compute_path(arena, node_id);
            for (const NodeId &existing_id : existing_ino.nodes) {
                const OvlNode *existing_node = arena.get(existing_id);
                if (existing_node != nullptr &&
                    (existing_node->is_dir() || compute_path(arena, existing_id) == new_path)) {
                    return std::make_pair(existing_ino.fuse_ino, key);
                }
            }

            if (is_lower) {
                // C++: Rust sets the flag, then calls register_broken_hardlink,
                // which inserts into table under a different key; the write is
                // kept because std::unique_ptr keeps the OvlIno in place.
                existing_ino.underlying_hardlink = true;
                return register_broken_hardlink(node_id, key, mode);
            }

            // New hardlink to the same physical inode (upper layer)
            existing_ino.nodes.insert(node_id);
            existing_ino.mode = mode;
            return std::make_pair(existing_ino.fuse_ino, key);
        }

        // All nodes are dead: the filesystem recycled this inode number.
        // Remove the table entry but keep the fuse_map entry as a
        // tombstone so that compute_fuse_ino's collision check forces a
        // different FUSE inode number.  Reusing the old number would let
        // the kernel serve stale icache data (ESTALE / ENOENT).
        // The tombstone is cleaned up when the kernel sends forget().
        table.erase(existing_it);
        STAT_INODES.fetch_sub(1, std::memory_order_relaxed);
    }

    // Compute FUSE inode from the real (ino, dev) pair
    uint64_t fuse_ino = compute_fuse_ino(key.ino, key.dev, same_device);

    // Handle collisions, skipping reserved FUSE inode values 0 and 1
    while (fuse_map.contains(fuse_ino) || fuse_ino <= 1) {
        fuse_ino = next_fallback;
        next_fallback = next_fallback + 1;
        // Skip reserved values on wraparound
        if (next_fallback <= 1) {
            next_fallback = 2;
        }
    }

    std::unique_ptr<OvlIno> ino_entry = std::make_unique<OvlIno>();
    ino_entry->nodes.insert(node_id);
    ino_entry->mode = mode;
    ino_entry->fuse_ino = fuse_ino;
    // C++: `lookups: AtomicI64::new(0)` and `underlying_hardlink: false` are
    // the member initializers of OvlIno.

    STAT_INODES.fetch_add(1, std::memory_order_relaxed);
    fuse_map.insert_or_assign(fuse_ino, key);
    table.insert_or_assign(key, std::move(ino_entry));
    return std::make_pair(fuse_ino, key);
}

/// Allocate a separate OvlIno for a lower-layer hardlink so it gets
/// its own FUSE inode.  Mirrors kernel overlayfs which breaks hardlinks
/// on copy-up.
std::optional<std::pair<uint64_t, InodeKey>>
InodeTable::register_broken_hardlink(NodeId node_id, InodeKey, uint32_t mode) {
    return register_synthetic(node_id, mode, true);
}

std::optional<std::pair<uint64_t, InodeKey>>
InodeTable::register_synthetic(NodeId node_id, uint32_t mode, bool underlying_hardlink) {
    // Always allocate from the monotonic fallback counter, never from the
    // raw inode number.  The raw number is shared by every hardlink alias
    // and is recyclable once forgotten; using it here would let a freed
    // number be handed to a different alias, so the kernel's cached
    // path->inode mapping could resolve to the wrong file.  Fallback values
    // are effectively never reused, giving each alias a stable identity.
    uint64_t fuse_ino = next_fallback;
    next_fallback = next_fallback + 1;
    if (next_fallback <= 1) {
        next_fallback = 2;
    }
    while (fuse_map.contains(fuse_ino) || fuse_ino <= 1) {
        fuse_ino = next_fallback;
        next_fallback = next_fallback + 1;
        if (next_fallback <= 1) {
            next_fallback = 2;
        }
    }
    InodeKey synthetic_key{fuse_ino, UINT64_MAX};

    std::unique_ptr<OvlIno> ino_entry = std::make_unique<OvlIno>();
    ino_entry->nodes.insert(node_id);
    ino_entry->mode = mode;
    ino_entry->fuse_ino = fuse_ino;
    ino_entry->underlying_hardlink = underlying_hardlink;

    STAT_INODES.fetch_add(1, std::memory_order_relaxed);
    fuse_map.insert_or_assign(fuse_ino, synthetic_key);
    node_map.insert_or_assign(node_id, synthetic_key);
    table.insert_or_assign(synthetic_key, std::move(ino_entry));
    return std::make_pair(fuse_ino, synthetic_key);
}

/// Check whether a FUSE inode is a broken-out lower-layer hardlink.
bool InodeTable::is_underlying_hardlink(uint64_t fuse_ino) const {
    const OvlIno *ino = fuse_to_ino(fuse_ino);
    if (ino == nullptr) {
        return false;
    }
    return ino->underlying_hardlink;
}

/// Get the FUSE inode for a given InodeKey (if registered).
std::optional<uint64_t> InodeTable::key_to_fuse_ino(const InodeKey &key) const {
    auto it = table.find(key);
    if (it == table.end()) {
        return std::nullopt;
    }
    return it->second->fuse_ino;
}

/// Check if a node is already registered (via natural key or node_map)
/// and return (fuse_ino, key) if so.  Used by the lookup fast path.
std::optional<std::pair<uint64_t, InodeKey>>
InodeTable::lookup_registered(NodeId node_id, uint64_t ino, uint64_t dev) const {
    auto nm_it = node_map.find(node_id);
    if (nm_it != node_map.end()) {
        const InodeKey &key = nm_it->second;
        auto it = table.find(key);
        if (it != table.end()) {
            return std::make_pair(it->second->fuse_ino, key);
        }
    }
    InodeKey key{ino, dev};
    auto it = table.find(key);
    if (it == table.end()) {
        return std::nullopt;
    }
    const OvlIno &ovl_ino = *it->second;
    if (ovl_ino.nodes.contains(node_id)) {
        return std::make_pair(ovl_ino.fuse_ino, key);
    }
    return std::nullopt;
}

/// Remove a NodeId from the inode entry's node list (e.g., when a hardlink is deleted).
void InodeTable::remove_node_id(const InodeKey &key, NodeId node_id) {
    auto it = table.find(key);
    if (it != table.end()) {
        it->second->nodes.erase(node_id);
    }
}

/// Increment the lookup count for a FUSE inode.
/// Uses atomic operation, safe to call under read lock.
void InodeTable::inc_lookup(const InodeKey &key) const {
    auto it = table.find(key);
    if (it != table.end()) {
        // C++: Rust's `&self` method mutates the atomic through a shared
        // reference; a const method sees a const OvlIno, and the count is
        // atomic, so the cast to the non-const atomic changes nothing else.
        OvlIno &ino = const_cast<OvlIno &>(*it->second);
        ino.lookups.fetch_add(1, std::memory_order_relaxed);
    }
}

/// Process a FUSE forget: decrement lookup count and free if zero.
bool InodeTable::forget(uint64_t fuse_ino, uint64_t nlookup) {
    if (fuse_ino == fuse::INodeNo::ROOT.v || fuse_ino == 0) {
        return false;
    }

    auto km_it = fuse_map.find(fuse_ino);
    if (km_it == fuse_map.end()) {
        return false;
    }
    InodeKey key = km_it->second;

    auto it = table.find(key);
    if (it != table.end()) {
        OvlIno &ino = *it->second;
        if (ino.fuse_ino != fuse_ino) {
            // Stale forget for a recycled inode -- just clean up the
            // fuse_map tombstone left by register().
            fuse_map.erase(fuse_ino);
            return true;
        }
        // C++: `nlookup as i64` truncates u64 to the low 64 bits; the cast
        // does the same for every value.
        int64_t prev = ino.lookups.fetch_sub(static_cast<int64_t>(nlookup));
        if (prev - static_cast<int64_t>(nlookup) <= 0) {
            // C++: the loop reads `ino.nodes` while node_map is mutated; the
            // nodes set is not, and the entry is released by table.erase
            // exactly where Rust drops it.
            for (const NodeId &nid : ino.nodes) {
                node_map.erase(nid);
            }
            STAT_INODES.fetch_sub(1, std::memory_order_relaxed);
            fuse_map.erase(fuse_ino);
            table.erase(key);
        }
        return true;
    }
    // Table entry already removed (recycled inode) -- clean up tombstone.
    fuse_map.erase(fuse_ino);
    return true;
}

/// Compute the path of a node by walking parent pointers.
/// Returns b"." for the root node, b"name" for direct children of root,
/// b"parent/name" for deeper nodes.
std::string compute_path(const NodeArena &arena, NodeId id) {
    // Rust collects `Vec<&[u8]>` -- borrows of the arena slots -- and joins
    // them once, with one allocation for the vector and one for the String.
    // C++: the same, with pointers into the slots instead of copies of the
    // names: copying each name into a std::string (the first version of this
    // port) cost one allocation per path component, and this function is on
    // the create/lookup path. MEASURED (perf, daemon under 32 concurrent
    // clients, -o threads=32): 3.6% of the daemon's user-space cycles in this
    // function and its memcpy share. The slots are not inserted or erased
    // during the walk, so the pointers stay valid for its duration.
    std::vector<const std::string *> parts;
    NodeId current = id;
    while (const OvlNode *node = arena.get(current)) {
        if (!node->parent.has_value()) {
            if (parts.empty()) {
                return ".";
            }
            break;
        }
        parts.push_back(&node->name);
        current = *node->parent;
    }
    size_t len = parts.empty() ? 0 : parts.size() - 1; // the '/' separators
    for (const std::string *part : parts) {
        len += part->size();
    }
    std::string result;
    result.reserve(len);
    // Walk the parents back down (root first) instead of reversing the parts.
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (it != parts.rbegin()) {
            result.push_back('/');
        }
        result.append(**it);
    }
    return result;
}

/// FNV-1a hash for node names.
uint64_t fnv1a_name_hash_pub(std::string_view name) {
    constexpr uint64_t FNV_OFFSET_BASIS = 0xcbf29ce484222325ULL;
    constexpr uint64_t FNV_PRIME = 0x100000001b3ULL;

    uint64_t hash = FNV_OFFSET_BASIS;
    for (char c : name) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
        hash = hash * FNV_PRIME;
    }
    return hash;
}

} // namespace ovl
