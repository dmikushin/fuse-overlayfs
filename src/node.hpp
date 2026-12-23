// SPDX-License-Identifier: GPL-2.0-or-later
//
// Node and inode management for the overlay filesystem.
//
// Uses a NodeId-based arena instead of raw pointers.
// All nodes live in a NodeArena (HashMap<NodeId, OvlNode>), referenced by
// opaque NodeId handles. Parent/child relationships use NodeIds.
//
// The FUSE protocol uses inode numbers to identify files. We maintain:
// - OvlIno: represents a unique (ino, dev) pair, tracks FUSE lookup count
// - OvlNode: represents a named entry in the overlay tree, linked to an OvlIno
//
// The FUSE inode number exposed to the kernel equals the underlying filesystem's
// st_ino (matching the C code's ovl_node_get_ino behavior).

#pragma once

#include <fcntl.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

// C++: node.rs names fuser::INodeNo (fuser::INodeNo::ROOT in forget()); the
// adapter (owner: glue) declares it.
#include "fuse/fuse.hpp"
// Filesystem error type (owner: leaf).
#include "error.hpp"
// Open-addressing table replacing std::unordered_map for the hot maps below.
#include "fxhash_map.hpp"

namespace ovl {

/// Opaque handle for a node in the arena. Never zero.
/// C++: Rust derives Debug, Clone, Copy, PartialEq, Eq, Hash; the hash is
/// FxHash below (the Rust maps keyed by a NodeId take it as hasher).
struct NodeId {
    uint64_t value = 0;

    NodeId() = default;
    constexpr explicit NodeId(uint64_t v) : value(v) {}

    constexpr bool operator==(const NodeId &) const = default;
};

/// Key for the inode hash table: (ino, dev) pair from the underlying filesystem.
/// C++: Rust derives Debug, Clone, Copy, PartialEq, Eq, Hash.
struct InodeKey {
    uint64_t ino = 0;
    uint64_t dev = 0;

    constexpr bool operator==(const InodeKey &) const = default;
};

} // namespace ovl

// C++: replaces the `#[derive(Hash)]` of NodeId and InodeKey, which are hash-map
// keys here (Rust's HashMap takes them through the derive). The containers are
// used below, so the specializations are declared before them. FxHashMap and
// FxHashSet iterate over names (std::string); the Rust maps they replace keyed
// by NodeId or InodeKey belong to the arena and the inode table, which take
// FxHash as their hasher.
// The hash itself is the oracle's: the Rust maps are rustc_hash::FxHashMap,
// i.e. FxHasher over the key's u64 fields (fxhash::add in fxhash_map.hpp).
// The port's previous specializations used std::hash<uint64_t> (the identity
// on libstdc++) and ino*31+dev; measured on the stat workload the node-based
// std::unordered_map built on them took NodeArena::get 30-32% of the daemon's
// user cycles (cycles:u profiles, reports/hashtbl.md).
// The primary template inherits a deleted-pair type, so a key without its own
// specialization is a compile error instead of a silent std::hash fallback: the
// libstdc++ fallback for a non-hashable key type is an integral conversion and
// would hash pointers.
namespace node_hash {
template <typename T> struct hash_disabled {
    hash_disabled() = delete;
    hash_disabled(const hash_disabled &) = delete;
    hash_disabled &operator=(const hash_disabled &) = delete;
};

template <typename T> struct hash_impl : hash_disabled<T> {};

template <> struct hash_impl<uint64_t> {
    size_t operator()(uint64_t v) const noexcept { return ovl::fxhash::one(v); }
};

template <> struct hash_impl<ovl::NodeId> {
    size_t operator()(ovl::NodeId v) const noexcept { return ovl::fxhash::one(v.value); }
};

template <> struct hash_impl<ovl::InodeKey> {
    size_t operator()(ovl::InodeKey v) const noexcept { return ovl::fxhash::two(v.ino, v.dev); }
};
} // namespace node_hash

namespace ovl {

// C++: Rust derives Hash for NodeId and InodeKey; this is the hasher of the
// maps that take them as keys (arena slots, inode table, OvlIno::nodes).
template <typename T> using FxHash = node_hash::hash_impl<T>;

// C++: `use rustc_hash::{FxHashMap, FxHashSet}` and `use
// std::sync::atomic::{AtomicU64, Ordering}` are C++ includes/namespaces.
using FxHashMap = std::unordered_map<std::string, NodeId>;
using FxHashSet = std::unordered_set<std::string>;

/// Directory state for an overlay node.
/// Replaces the old `children: Option<HashMap> + loaded: bool` pattern,
/// making it impossible for non-directories to have children.
struct DirState {
    struct NotADir {};

    struct Dir {
        FxHashMap children;
        FxHashSet whiteouts;
        bool loaded = false;
    };

    // C++: `enum DirState { NotADir, Dir { .. } }` -> a variant.
    std::variant<NotADir, Dir> value;

    DirState() : value(NotADir{}) {}
    explicit DirState(Dir d) : value(std::move(d)) {}

    bool is_dir() const { return std::holds_alternative<Dir>(value); }
    bool is_loaded() const {
        const Dir *d = dir();
        return d != nullptr && d->loaded;
    }
    Dir *dir() { return std::get_if<Dir>(&value); }
    const Dir *dir() const { return std::get_if<Dir>(&value); }
};

/// Global node/inode statistics (for SIGUSR1 reporting).
extern std::atomic<uint64_t> STAT_NODES;
extern std::atomic<uint64_t> STAT_INODES;
/// Whether FUSE passthrough was negotiated (set by init(), read by SIGUSR1).
extern std::atomic<bool> STAT_PASSTHROUGH;

/// Arena that owns all OvlNode instances. Nodes are accessed by NodeId.
// C++: FxHashMap<NodeId, OvlNode> -> FlatMap<NodeId, std::unique_ptr<OvlNode>,
// FxHash<NodeId>> (the oracle's hashbrown table in open-addressing form; see
// fxhash_map.hpp). Rust's arena stores nodes by value and hands out
// &OvlNode/&mut OvlNode; the nodes are boxed here so that a reference stays
// valid while the node sits in its slot, whatever the map does to its slots
// (OvlNode holds move-only child maps, and a lookup or insertion elsewhere
// must not relocate the node a caller is looking at).
// Ids come from a monotonic counter and are never reused: overlay's
// lookup_node_id breaks ties between live nodes of one hardlink group by the
// smallest NodeId, so a reused id would reorder that choice.
class NodeArena {
public:
    NodeArena();

    /// Insert a node into the arena. Returns its NodeId.
    NodeId insert(class OvlNode node);

    /// Get a shared reference to a node.
    const OvlNode *get(const NodeId &id) const;
    OvlNode *get(const NodeId &id);

    /// Get a mutable reference to a node.
    OvlNode *get_mut(const NodeId &id);

    /// Remove a node from the arena, returning it. Triggers Drop (cleanup).
    /// C++: Rust returns the node by value; it is returned here instead, held
    /// alive by the caller for the statement -- Rust's caller drops it at the
    /// same point, so Drop runs exactly when the Rust code runs it.
    std::unique_ptr<OvlNode> remove(const NodeId &id);

    /// Check if a node exists.
    bool contains_key(const NodeId &id) const;

private:
    FlatMap<NodeId, std::unique_ptr<OvlNode>, FxHash<NodeId>> map;
    uint64_t next_id = 1;
};

/// Represents a unique inode in the overlay. Multiple OvlNodes (hardlinks)
/// can reference the same OvlIno.
struct OvlIno {
    /// NodeIds of nodes sharing this inode (hardlinks). HashSet for O(1) removal.
    std::unordered_set<NodeId, FxHash<NodeId>> nodes;
    /// FUSE lookup count, decremented by forget(). Atomic to allow inc under read lock.
    std::atomic<int64_t> lookups{0};
    /// File mode (used for type detection).
    uint32_t mode = 0;
    /// The FUSE inode number assigned to this entry.
    uint64_t fuse_ino = 0;
    /// True if this inode represents a lower-layer hardlink that was broken
    /// apart so each path gets its own FUSE inode.  Entry timeout is forced
    /// to zero so the kernel re-LOOKUPs and discovers the independent inode.
    bool underlying_hardlink = false;
};

/// Represents a single named entry in the overlay directory tree.
class OvlNode {
public:
    /// Parent node (None for root).
    std::optional<NodeId> parent;
    /// Directory state: not-a-dir, unloaded, or loaded with children map.
    DirState dir_state;
    /// The layer this node resides on.
    size_t layer_idx = 0;
    /// Index of the last layer where this name exists (for whiteout decisions).
    size_t last_layer_idx = 0;
    /// Inode number from the underlying filesystem.
    uint64_t tmp_ino = 0;
    /// Device number from the underlying filesystem.
    uint64_t tmp_dev = 0;
    /// Link count from the underlying filesystem.  Used to detect lower-layer
    /// hardlinks at registration time so each alias gets its own FUSE inode.
    uint64_t tmp_nlink = 0;
    /// The entry name (basename). Full path is computed on-demand via compute_path().
    std::string name;
    /// When a node is hidden (moved to workdir for deferred deletion),
    /// this stores the temporary name used for cleanup in Drop.
    std::optional<std::string> hidden_path;
    /// File descriptor for hidden nodes (moved to workdir).
    int hidden_dirfd = -1;
    /// Hash of the name.
    uint64_t name_hash = 0;
    /// Number of subdirectory links (for st_nlink).
    size_t n_links = 0;
    /// File mode (S_IFREG, S_IFLNK, S_IFDIR, etc.) for readdir d_type.
    uint32_t mode = 0;

    // Bit flags
    bool do_unlink = false;
    bool do_rmdir = false;
    bool hidden = false;

    /// Create a new node (not yet in the arena, call arena.insert() after).
    /// Set `parent` after insertion to link into the tree. Path is computed
    /// lazily via `compute_path()`.
    OvlNode(std::string name, size_t layer_idx, uint64_t ino, uint64_t dev, bool is_dir);

    // C++: nodes are held through NodeArena and never copied in product code
    // (Rust OvlNode is not Clone either). A copy would run Drop for a second
    // time on the same hidden_path.
    OvlNode(const OvlNode &) = delete;
    OvlNode &operator=(const OvlNode &) = delete;

    // C++: a moved-from node is never read (Rust cannot observe one either);
    // it only exists long enough to reach NodeArena::insert.
    OvlNode(OvlNode &&) = default;
    OvlNode &operator=(OvlNode &&) = default;

    /// C++: replaces Rust `impl Drop for OvlNode`: cleanup of hidden files.
    ~OvlNode();

    bool is_dir() const;
    bool is_loaded() const;
    void mark_loaded();

    /// Mark directory as needing re-scan. Preserves existing children;
    /// they remain valid, but missing names may exist on lower layers.
    void mark_unloaded();

    /// Look up a child by name, returning its NodeId.
    std::optional<NodeId> get_child(std::string_view name) const;

    /// Get a reference to the children map (directories only).
    const FxHashMap *children() const;

    /// Get a mutable reference to the children map (directories only).
    FxHashMap *children_mut();

    /// Insert a child NodeId. Returns the old child's NodeId if one existed.
    /// Also removes any whiteout for this name since the child now exists.
    std::optional<NodeId> insert_child(std::string name, NodeId child_id);

    /// Remove a child by name, returning its NodeId.
    std::optional<NodeId> remove_child(std::string_view name);

    /// Check if a name is whiteout (deleted by an upper layer).
    bool is_whiteout(std::string_view name) const;

    /// Mark a name as whiteout (deleted by an upper layer).
    void insert_whiteout(std::string name);
};

/// Compute a FUSE inode number from an (ino, dev) pair.
/// When all layers are on the same device, we use the raw inode number.
/// When layers span devices, we hash (ino, dev) to produce a unique-ish value.
/// The result must never be 0 or 1 (FUSE_ROOT_ID).
uint64_t compute_fuse_ino(uint64_t ino, uint64_t dev, bool same_device);

/// The inode table: maps (ino, dev) pairs to OvlIno structs.
class InodeTable {
public:
    InodeTable();

    void set_same_device(bool same);

    /// Look up an OvlIno by its FUSE inode number.
    const OvlIno *fuse_to_ino(uint64_t fuse_ino) const;

    /// Look up by InodeKey.
    const OvlIno *get_by_key(const InodeKey &key) const;

    /// Register a node in the inode table. If an inode with the same (ino, dev)
    /// already exists, the node is linked to it (hardlink tracking).
    /// Returns the FUSE inode number and the InodeKey to use for inc_lookup.
    std::optional<std::pair<uint64_t, InodeKey>> register_node(const NodeArena &arena,
                                                               NodeId node_id, uint64_t ino,
                                                               uint64_t dev, uint32_t mode,
                                                               bool is_lower);

    /// Check whether a FUSE inode is a broken-out lower-layer hardlink.
    bool is_underlying_hardlink(uint64_t fuse_ino) const;

    /// Get the FUSE inode for a given InodeKey (if registered).
    std::optional<uint64_t> key_to_fuse_ino(const InodeKey &key) const;

    /// Check if a node is already registered (via natural key or node_map)
    /// and return (fuse_ino, key) if so.  Used by the lookup fast path.
    std::optional<std::pair<uint64_t, InodeKey>> lookup_registered(NodeId node_id, uint64_t ino,
                                                                   uint64_t dev) const;

    /// Remove a NodeId from the inode entry's node list (e.g., when a hardlink is deleted).
    void remove_node_id(const InodeKey &key, NodeId node_id);

    /// Increment the lookup count for a FUSE inode.
    /// Uses atomic operation, safe to call under read lock.
    void inc_lookup(const InodeKey &key) const;

    /// Process a FUSE forget: decrement lookup count and free if zero.
    bool forget(uint64_t fuse_ino, uint64_t nlookup);

private:
    /// Allocate a separate OvlIno for a lower-layer hardlink so it gets
    /// its own FUSE inode.  Mirrors kernel overlayfs which breaks hardlinks
    /// on copy-up.
    std::optional<std::pair<uint64_t, InodeKey>>
    // C++: the Rust parameter `_real_key: InodeKey` is unused there too; a
    // parameter name is not kept because -Wunused-parameter would fire.
    register_broken_hardlink(NodeId node_id, InodeKey, uint32_t mode);

    /// Register a node under a fresh, never-reused synthetic Fuse inode
    /// (key {fuse_ino, UINT64_MAX}, mapped from node_id through node_map so
    /// every later register_node/lookup_registered for the same node returns
    /// the same number).  Used when no underlying inode identity exists
    /// (ino == 0): one per node, so unknown-inode nodes never share an inode.
    /// `underlying_hardlink` is true only for register_broken_hardlink, which
    /// forces a zero entry timeout; an unknown inode has no shared raw number
    /// to hide, so it keeps the normal timeout.
    std::optional<std::pair<uint64_t, InodeKey>>
    register_synthetic(NodeId node_id, uint32_t mode, bool underlying_hardlink);

    /// Map from (ino, dev) key to a heap-allocated OvlIno.
    /// The last three mirror the oracle's FxHashMap fields (node.rs:311-315):
    /// open-addressing FlatMap with the FxHash the Rust side uses, instead of
    /// std::unordered_map's node-based buckets (reports/locks.md section 8).
    FlatMap<InodeKey, std::unique_ptr<OvlIno>, FxHash<InodeKey>> table;
    /// Reverse map from FUSE inode number to InodeKey.
    FlatMap<uint64_t, InodeKey, FxHash<uint64_t>> fuse_map;
    /// Reverse map from NodeId to InodeKey (for broken hardlinks).
    FlatMap<NodeId, InodeKey, FxHash<NodeId>> node_map;
    /// Whether all layers are on the same device.
    bool same_device = false;
    /// Fallback counter for collision resolution.
    uint64_t next_fallback = 0;
};

/// Compute the path of a node by walking parent pointers.
/// Returns b"." for the root node, b"name" for direct children of root,
/// b"parent/name" for deeper nodes.
std::string compute_path(const NodeArena &arena, NodeId id);

/// FNV-1a hash for node names.
uint64_t fnv1a_name_hash_pub(std::string_view name);

} // namespace ovl
