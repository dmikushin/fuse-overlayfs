// SPDX-License-Identifier: GPL-2.0-or-later
//
// Core overlay filesystem implementation: declarations of src/overlay.rs.
// The FUSE lowlevel operations are methods of OverlayFs, which derives from
// ovl::fuse::Filesystem (libfuse3 behind a fuser 0.17 shaped adapter).
//
// All node references use NodeId (arena-based), no raw pointers.
// All unsafe code lives in src/sys/.
//
// C++: the whole of overlay.rs, mechanically translated from the Rust
// signatures, in Rust order (types next to their first use, free functions as
// declared, the Filesystem impl last). Names are the Rust names, except where
// a Rust identifier is a C++ keyword (`class` -> `class_`). Definitions are
// split by owner:
//   src/overlay/core.cpp        overlay.rs 1-518, 1237-1696, 5306-5664
//   src/overlay/dir.cpp         overlay.rs 1697-2510 (+ acl_create_masq)
//   src/overlay/ops_attr.cpp    overlay.rs 2511-3112
//   src/overlay/ops_create.cpp  overlay.rs 3113-3383, 3414-3522, 3896-4010, 4556-4768
//   src/overlay/ops_rename.cpp  overlay.rs 1028-1236, 3384-3413, 3523-3895
//   src/overlay/ops_io.cpp      overlay.rs 4011-4282, 4962-4991, 5057-5305
//   src/overlay/ops_xattr_dir.cpp overlay.rs 4283-4555, 4769-4961, 4992-5056
//   src/overlay/trash.cpp       overlay.rs 519-1027, 5665-5961
//   src/overlay/trash_git.cpp   overlay.rs 5962-6661, 6909-end
// Whoever needs a declaration changed messages ovcore, which owns this file.
//
// Type mapping (PLAN section 3): Result<T, i32> -> std::expected<T, int> (errno,
// positive), Result<T, FsError> -> std::expected<T, FsError>, Option<T> ->
// std::optional<T>, &[u8]/&str/&OsStr -> std::string_view, Vec<u8>/String ->
// std::string, Arc<OwnedFd> -> std::shared_ptr<sys::UniqueFd>, Arc<T> ->
// std::shared_ptr<T>, parking_lot::Mutex<T> -> std::mutex guarding one member
// `<field>` (named `<field>_mutex`), RwLock<T> -> ovl::RwLock<T> (sync.hpp),
// Duration/Instant -> std::chrono::nanoseconds / steady_clock.

#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "config.hpp"
#include "copyup.hpp"
#include "datasource.hpp"
#include "error.hpp"
#include "fuse/barrier.hpp"
#include "fuse/fuse.hpp"
#include "gate.hpp"
#include "layer.hpp"
#include "log.hpp"
#include "mapping.hpp"
#include "node.hpp"
#include "quota.hpp"
#include "sync.hpp"
#include "sys/dir.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/statx.hpp"
#include "sys/xattr.hpp"
#include "util.hpp"
#include "whiteout.hpp"
#include "xattr.hpp"

namespace ovl {

// ---- The `use fuser::{...}` list of overlay.rs ----

using fuse::AccessFlags;
using fuse::BackingId;
using fuse::BsdFileFlags;
using fuse::CopyFileRangeFlags;
using fuse::Errno;
using fuse::FileAttr;
using fuse::FileHandle;
using fuse::FileType;
using fuse::Filesystem;
using fuse::FopenFlags;
using fuse::Generation;
using fuse::INodeNo;
using fuse::InitFlags;
using fuse::IoctlFlags;
using fuse::KernelConfig;
using fuse::LockOwner;
using fuse::OpenFlags;
using fuse::ReplyAttr;
using fuse::ReplyCreate;
using fuse::ReplyData;
using fuse::ReplyDirectory;
using fuse::ReplyDirectoryPlus;
using fuse::ReplyEmpty;
using fuse::ReplyEntry;
using fuse::ReplyIoctl;
using fuse::ReplyLseek;
using fuse::ReplyOpen;
using fuse::ReplyStatfs;
using fuse::ReplyWrite;
using fuse::ReplyXattr;
using fuse::Request;
using fuse::TimeOrNow;

// ---- Small types of overlay.rs, in Rust order ----

/// How a trash entry is made (trash_plan).
enum class KeepKind {
    /// A hard link to the upper file (one link, or no data: FIFO, socket,
    /// device).
    Link,
    /// A new symlink with the same target (a symlink with more links).
    Symlink,
    /// A copy of a regular file's data (more links, or before truncation).
    Copy,
};

/// What keeping one upper file takes: its upper path, its overlay path
/// (bytes, never re-encoded), and its identity when planned
/// (dev, ino, size, mtime, mtime_nsec).
struct KeepPlan {
    std::string src;
    std::string rel;
    KeepKind kind;
    uint64_t size;
    std::tuple<uint64_t, uint64_t, uint64_t, int64_t, int64_t> ident;

    // C++: Rust `#[derive(Debug)]` equality of the tuple members.
};

/// A trash entry made (and counted) whose operation may still fail: then
/// removed again (trash_discard). STAMP None: nothing was kept.
struct Staged {
    KeepPlan plan;
    std::optional<std::string> stamp;
};

/// A trash entry's class (trash_classifier).
enum class TrashClass {
    /// Its content is a blob in the worktree's git repository: evictable,
    /// oldest first.
    InGit,
    /// Its content is not in git (a changed tracked file, an untracked or
    /// ignored file, a symlink, a special file): never evicted.
    Precious,
};

/// One trash entry (a <ns>-<seq> directory holding one file at REL).
struct TrashEntry {
    uint64_t bytes;
    /// The overlay path, as bytes (names need not be UTF-8).
    std::string rel;
    /// None: not classified yet, or git failed or timed out (retried on the
    /// next round): precious until then.
    /// C++: the Rust field `class` is a C++ keyword.
    std::optional<TrashClass> class_;
    /// False while trash_stage is still making the entry's directory and file
    /// (the entry is counted in the map before they exist, to reserve its
    /// bytes): the classifier must not hash a missing or half-written file and
    /// bake in Precious.
    bool ready = true;
};

/// The trash's entries by stamp: the mount's own accounting.
using TrashEntries = std::map<std::string, TrashEntry>;

/// What the trash holds, as (count, bytes) per class of entry.
struct TrashHolding {
    std::pair<uint64_t, uint64_t> precious;
    std::pair<uint64_t, uint64_t> unclassified;
    std::pair<uint64_t, uint64_t> in_git;

    static TrashHolding of(const TrashEntries& entries);

    /// Entries never evicted (precious, unclassified).
    uint64_t fixed_count() const;

    uint64_t fixed_bytes() const;

    /// How many bytes an entry of BYTES lacks under MAX once every
    /// evictable entry is gone.
    uint64_t short_by(uint64_t bytes, uint64_t max) const;
};

/// Where a path stands to the protect= patterns.
enum class ProtectState {
    /// Neither protected nor a place a protected path could be below.
    Free,
    /// A directory here could hold a protected path (`modules/x` for
    /// `modules/**/config`).
    OnWay,
    /// The path or one of its ancestors matches a pattern.
    Protected,
};

/// Where the worktree's git objects are, for the classifier.
struct GitdirState {
    enum class Kind {
        /// No root `.git`: nothing is in git.
        None,
        /// A `.git` that is not a `gitdir:` file, or a git directory inside the
        /// mount (git there would issue requests to this mount): never asked.
        Refused,
        Dir,
    };
    Kind kind;
    /// REFUSED: why; DIR: the directory. Empty for NONE.
    std::string text;

    static GitdirState none();
    static GitdirState refused(std::string why);
    static GitdirState dir(std::string path);
};

/// Every git run of the classifier is bounded: a git directory on a
/// stalled disk must not hold the classification of later entries forever.
inline constexpr std::chrono::seconds GIT_LIMIT{5};

/// How often entries left unclassified (git failed or timed out) are
/// retried.
inline constexpr std::chrono::seconds CLASSIFY_RETRY{2};

/// The trash state shared by the requests and the classifying thread.
///
/// C++: parking_lot::Mutex<T> is one std::mutex guarding one plain member,
/// `<field>_mutex` guarding `<field>` (PLAN section 3); `cv` waits on
/// `wake_mutex`, `round_done` on `rounds_mutex`.
struct TrashShared {
    TrashShared(std::optional<std::string> trash, std::optional<std::string> mountpoint,
                std::vector<std::string> git_refs, std::vector<std::string> layers,
                std::optional<std::string> git_dir);

    /// Wake the classifier (RECHECK: also check precious entries again,
    /// after a refusal: content may have been committed since).
    void notify(bool recheck);

    std::mutex entries_mutex;
    std::optional<TrashEntries> entries; // guarded by entries_mutex
    /// (work is waiting, precious entries should be checked again).
    std::mutex wake_mutex;
    std::pair<bool, bool> wake{false, false}; // guarded by wake_mutex
    std::condition_variable_any cv;
    /// Classification rounds completed (waited on by a removal that only
    /// fits once pending entries are classified).
    std::mutex rounds_mutex;
    uint64_t rounds{0}; // guarded by rounds_mutex
    std::condition_variable round_done;
    std::optional<std::string> trash;
    std::optional<std::string> mountpoint;
    /// git_refs=: the refs whose trees make content "in git".
    std::vector<std::string> git_refs;
    /// The layer directories, top first (the classifier reads the root
    /// `.git` from them, never through the mount).
    std::vector<std::string> layers;
    /// git_dir=: the service-owned git directory the classifier uses; when
    /// set, the root `.git` is never read.
    std::optional<std::string> git_dir;

    TrashShared(const TrashShared&) = delete;
    TrashShared& operator=(const TrashShared&) = delete;
};

/// One counted handle of a [`BusyLock`]; given back by `closed` on release
/// of the handle (`keep`), or on drop when the open failed.
///
/// C++: Rust `BusyHold<'a>` is a drop guard. `keep` turns this hold into an
/// outstanding handle (the destructor then gives nothing back).
class BusyHold {
public:
    explicit BusyHold(const class BusyLock& lock);
    ~BusyHold();

    BusyHold(const BusyHold&) = delete;
    BusyHold& operator=(const BusyHold&) = delete;

    /// The handle exists now: its release calls `closed`.
    void keep();

private:
    const class BusyLock& lock_;
    bool kept_ = false;
};

/// `<lockfile>.busy`: the daemon holds an OFD write lock (fcntl
/// F_OFD_SETLK, F_WRLCK) on its own open file description of it while it
/// has at least one open file or directory handle (an mmap keeps its handle
/// until munmap), and releases it when the last one is released. A caller
/// asks "is this mount in use?" with fcntl(F_OFD_GETLK): a query that never
/// takes the lock, so it never contends with the daemon and never makes an
/// open fail, in any mount namespace and of any uid that can open the file.
/// A process whose only hold is its cwd opens no handle and is not seen.
/// The daemon never waits for this lock and never fails an open because of
/// it: when another process holds a conflicting lock the daemon logs it and
/// the open proceeds (the file then reports "in use" anyway).
class BusyLock {
public:
    explicit BusyLock(std::optional<sys::UniqueFd> fd);
    /// C++: Rust moves a `BusyLock` into OverlayFs::new by value; main builds
    /// it from the opened .busy descriptor. A move carries the fd and the
    /// handle count (a moved-from lock holds no fd).
    BusyLock(BusyLock&& other) noexcept;
    BusyLock& operator=(BusyLock&&) = delete;

    /// Count one more open handle, taking the lock at the 0 to 1
    /// transition. The returned hold is handed to alloc_fh/alloc_dh, or
    /// released when dropped (the open failed later).
    BusyHold hold() const;

    void closed() const;

    /// C++: the Rust review test reads `busy.open`; the count is kept
    /// behind the same lock and exposed read-only.
    uint64_t open_count() const;

private:
    std::optional<sys::UniqueFd> fd_;
    mutable std::mutex open_mutex_;
    mutable uint64_t open{0}; // guarded by open_mutex_
};

/// One entry of a directory listing (overlay.rs `DirEntry`; the datasource
/// module's readdir entry is `SourceDirEntry`).
struct DirEntry {
    std::string name;
    uint64_t ino;
    uint32_t mode;
    std::optional<FileAttr> attr;
    std::optional<NodeId> node_id;
};

/// One file handle: the upper or lower file, and the FUSE inode it was opened as.
struct OpenFile {
    std::shared_ptr<sys::UniqueFd> fd;
    uint64_t ino;
};

/// One directory handle: the entries one opendir listed.
struct DirHandle {
    std::vector<DirEntry> entries;
};

/// Compute the overlay-relative path for a node.
///
/// C++: the Rust struct `OverlayInner` with its member order and names.
struct OverlayInner {
    std::vector<OvlLayer> layers;
    InodeTable inodes;
    NodeArena nodes;
    NodeId root_id;
    int workdir_fd;
    bool ino_passthrough;
    mapping::OverflowIds overflow;
    uint64_t wd_counter;
    bool can_mknod;
    /// fsync copied-up files before they become visible (`config.fsync`).
    bool sync_copyup;

    /// Compute the overlay-relative path for a node.
    std::string node_path(NodeId id) const;

    /// Get a node by id, returning ENOENT on missing. `_mut` is the Rust
    /// `get_mut` (the non-const side of the read/write lock).
    std::expected<const OvlNode*, FsError> node(const NodeId& id) const;
    std::expected<OvlNode*, FsError> node_mut(const NodeId& id);

    /// Returns true if the node is missing from the arena.
    bool is_whiteout_or_missing(const NodeId& id) const;

    /// Get a layer by index, returning ENOENT on out-of-bounds (`_mut`: the
    /// write side).
    std::expected<const OvlLayer*, FsError> layer(size_t idx) const;
    std::expected<OvlLayer*, FsError> layer_mut(size_t idx);

    /// Get a node and its associated layer, returning ENOENT if either is missing.
    std::expected<std::pair<const OvlNode*, const OvlLayer*>, FsError>
    node_and_layer(NodeId id) const;
    std::expected<std::pair<OvlNode*, OvlLayer*>, FsError> node_and_layer_mut(NodeId id);

    /// Get the upper (writable) layer, returning EROFS if not available
    /// (`_mut`: the write side).
    std::expected<const OvlLayer*, FsError> upper() const;
    std::expected<OvlLayer*, FsError> upper_mut();

    /// Resolve the parent directory for a file creation operation.
    /// Looks up the parent, copies it up if needed, and returns
    /// (pnode_id, pnode_path, upper_fd, child_path).
    std::expected<std::tuple<NodeId, std::string, int, std::string>, FsError>
    prepare_create_parent(uint64_t parent_ino, std::string_view name, const OverlayConfig& config);

    /// Stat a newly created child on the upper layer and register it in the
    /// overlay tree.  Returns `(fuse_ino, attr)` on success.
    std::expected<std::pair<uint64_t, FileAttr>, FsError>
    stat_and_register_child(NodeId pnode_id, std::string_view name, std::string_view child_path,
                            const OverlayConfig& config);

    /// Translate the owner of an upper/lower-layer stat to what the mount
    /// presents (uid/gid mappings, squash_to_root, squash_to_uid/gid).
    /// Every reply carrying attributes goes through here: a creation reply
    /// that skipped it showed the daemon's own uid under squash, and the
    /// kernel (default_permissions) refused chmod with EPERM until a remount.
    void present_ids(sys::Stat& st, const OverlayConfig& config) const;

    /// Map a FUSE-provided UID to host UID for writing to disk.
    uint32_t map_uid(uint32_t id, const OverlayConfig& config) const;

    /// Map a FUSE-provided GID to host GID for writing to disk.
    uint32_t map_gid(uint32_t id, const OverlayConfig& config) const;

    /// The parent's default ACL (system.posix_acl_default xattr bytes), if
    /// it has one and ACLs are on.
    std::optional<std::string> parent_default_acl(NodeId parent_id,
                                                  const OverlayConfig& config) const;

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
    std::expected<void, FsError> init_created_object(NodeId parent_id, int fd, uint32_t mode,
                                                     uint32_t umask, bool is_dir,
                                                     const OverlayConfig& config) const;

    /// Insert a child node into the arena and register it under the parent.
    /// Avoids the `unwrap()` pattern on re-reading child name / parent from the arena.
    NodeId insert_child_node(NodeId parent_id, OvlNode child);

    /// Build a child path from parent path and child name.
    static std::string child_path(std::string_view parent_path, std::string_view name);

    /// Check if an entry is whiteout via .wh.<name> file on a given layer.
    bool is_wh_file(size_t layer_idx, std::string_view parent_path, std::string_view name) const;

    /// Check if a name is a .wh. prefix whiteout entry (e.g. ".wh.foo" whiteouts "foo").
    /// Returns the whited-out name, or None if not a whiteout prefix.
    static std::optional<std::string_view> wh_prefix_name(std::string_view name);

    /// Check if a stat result represents a char device (0,0) whiteout.
    static bool is_chardev_whiteout(const sys::Stat& st);

    /// Look up a node by FUSE inode number. Returns the NodeId.
    std::optional<NodeId> lookup_node_id(uint64_t ino) const;

    /// Stat a node using a pre-computed path.
    std::expected<sys::Stat, FsError> do_stat_with_path(const OvlNode& node, int fd,
                                                        std::string_view path) const;

    /// Get the inode number for a node with a pre-computed path.
    /// Avoids redundant path computation when the caller already has the path.
    uint64_t get_st_ino_with_path(const OvlNode& node, std::string_view path,
                                  const OverlayConfig& config) const;

    size_t get_fs_namemax() const;

    /// Full stat with UID/GID mapping and nlink computation, using a pre-computed path.
    std::expected<sys::Stat, FsError> rpl_stat_with_path(NodeId node_id, int fd,
                                                         const OverlayConfig& config,
                                                         std::string_view path) const;

    /// Full stat with UID/GID mapping and nlink computation (computes path internally).
    std::expected<sys::Stat, FsError> rpl_stat(NodeId node_id, int fd,
                                               const OverlayConfig& config) const;

    std::optional<FileAttr> do_getattr(NodeId node_id, const OverlayConfig& config) const;

    void ensure_root_loaded(const OverlayConfig& config);

    /// Resolve the inode of the lower directory an upper directory was
    /// copied up from, using the origin xattr stored on copy-up.
    /// Returns the (ino, dev) of the lowest layer where the origin is visible.
    std::optional<std::pair<uint64_t, uint64_t>>
    lookup_origin(std::string_view path, std::optional<size_t> last_layer_stop) const;

    /// Load directory entries from all layers into a node.
    void load_dir_entries(NodeId parent_id, std::string_view path, const OverlayConfig& config);

    /// Deepest layer a directory can pull entries from.  The synthetic root is
    /// present in every layer, so it always merges all of them; any other
    /// directory stops at the last layer it was actually found in, including
    /// layer 0 for upper-only or opaque directories.
    std::optional<size_t> dir_last_layer(NodeId node_id) const;

    /// Whether `path` is an opaque directory on layer `layer_idx`.  Errors
    /// other than a missing path are logged and treated as not opaque.
    bool is_opaque_dir_at(size_t layer_idx, std::string_view path) const;

    /// Shared implementation for loading directory entries from all layers.
    /// `last_layer_stop`: if Some(idx), stop after processing that layer index.
    void load_dir_impl(NodeId parent_id, std::string_view path,
                       std::optional<size_t> last_layer_stop, const OverlayConfig& config);

    /// Look up a file by parent inode and name.
    std::optional<NodeId> do_lookup_file(uint64_t parent_ino, std::optional<std::string_view> name,
                                         const OverlayConfig& config);

    /// Perform lazy lookup for a single entry across layers.
    std::optional<NodeId> do_lazy_lookup(NodeId parent_id, std::string_view name,
                                         const OverlayConfig& config);

    /// Reload a directory's children from all layers.
    bool reload_dir(NodeId node_id, const OverlayConfig& config);

    std::vector<DirEntry> build_dir_entries(NodeId node_id, const OverlayConfig& config);

    uint64_t next_wd_counter();

    std::optional<const OvlLayer*> upper_layer() const;
    std::optional<OvlLayer*> upper_layer_mut();

    /// Whether the file behind `node_id` may be handed to the kernel as a
    /// FUSE passthrough backing.
    ///
    /// The kernel binds one backing file per inode and keeps routing I/O to it
    /// for as long as any passthrough handle is open, so a copy-up that happens
    /// meanwhile leaves the kernel reading and *writing* the read-only lower
    /// file.  It cannot be repaired either, because it insists that all opens
    /// of an inode agree on passthrough or none of them use it, so we cannot
    /// switch the inode over to plain FUSE I/O once a backing exists.
    ///
    /// The answer must therefore stay the same for the whole life of the inode,
    /// which rules out `layer_idx`: copy-up resets it to 0 and the same inode
    /// would flip from cached to passthrough halfway through.  `last_layer_idx`
    /// survives copy-up, so `== 0` means the name exists on the top layer only
    /// and nothing can ever replace the file behind it.  A mount without an
    /// upper layer cannot copy up at all, so everything there qualifies.
    ///
    /// `config` is read for the options whose correctness depends on this
    /// daemon handling the file's data writes (see
    /// [`daemon_must_see_data_writes`]): a mount that meters or keeps those
    /// writes must not hand them to the kernel.
    ///
    /// C++: the `config` parameter is the one divergence from overlay.rs
    /// 04ca1ff `may_passthrough(&self, node_id)`, which reads `self.config`.
    /// It makes the option rule one function that a unit test can drive
    /// without a mount (tests/unit/overlay_dir_extra_test.cpp), instead of
    /// one that only a root mount can exercise.
    bool may_passthrough(NodeId node_id, const OverlayConfig& config) const;

    /// Ensure a node is on the upper layer (copy-up if needed).
    std::expected<void, FsError> get_node_up(NodeId node_id);

    /// Hide a node: move it to workdir and create whiteout if needed.
    std::expected<void, FsError> hide_node(NodeId node_id, bool unlink_src);

    /// Helper to get a node_id for write operations that need to find by FUSE ino.
    /// Resolve a FUSE inode to a NodeId, checking for existence and whiteouts.
    std::expected<NodeId, FsError> resolve_node(uint64_t ino) const;

    /// Resolve a FUSE inode to a NodeId for write operations (no whiteout check).
    std::expected<NodeId, FsError> resolve_node_for_write(uint64_t ino);

    /// Create a child node, insert into arena and parent, register in inode table.
    /// Returns (child_id, fuse_ino) or error.
    std::optional<std::pair<NodeId, uint64_t>> create_and_register_child(NodeId parent_id,
                                                                        std::string_view name,
                                                                        const sys::Stat& st,
                                                                        bool is_dir);
};

/// Whether an active option needs this daemon to handle the data writes of a
/// file it serves -- write(2), ftruncate(2), fallocate(2), copy_file_range(2)
/// -- because it meters them or keeps what they replace.
///
/// A FUSE passthrough handle defeats such an option: the kernel sends that
/// handle's read(2)/write(2) and mmap(2) to the backing file itself
/// (Documentation/filesystems/fuse-passthrough.rst), so the daemon never sees
/// the growth or the truncation. Defined in src/overlay/dir.cpp, next to the
/// one decision that uses it.
bool daemon_must_see_data_writes(const OverlayConfig& config);

/// The slot a [`fuse::Notifier`] is published through once the session
/// exists (Rust `OnceLock<fuser::Notifier>`: written once in main, read by
/// every request afterwards).
struct NotifierSlot {
    std::mutex m;
    std::optional<fuse::Notifier> v; // guarded by m
};

/// Rust `notifier_lock.set(session.notifier())`: publish N into SLOT. A
/// second call replaces the value (OnceLock::set would fail); main calls it
/// once.
void set_notifier(const std::shared_ptr<NotifierSlot>& slot, fuse::Notifier n);

/// Rust `self.notifier.get()`: the published notifier, nullopt before
/// set_notifier.
std::optional<fuse::Notifier> notifier_get(const std::shared_ptr<NotifierSlot>& slot);

/// The main overlay filesystem state.
class OverlayFs : public Filesystem {
public:
    /// Wake the trash classifier (see [`TrashShared::notify`]), starting its
    /// thread at the first wake (see `classifier_started`).
    void trash_wake(bool recheck);

    OverlayFs(OverlayConfig config, std::vector<OvlLayer> layers, int workdir_fd,
              std::shared_ptr<NotifierSlot> notifier, BusyLock busy);

    std::chrono::nanoseconds timeout() const;

    /// Allocate a file handle and store the fd.
    uint64_t alloc_fh(std::shared_ptr<sys::UniqueFd> fd, uint64_t ino, BusyHold& busy);

    /// Allocate a directory handle and store it.
    uint64_t alloc_dh(DirHandle handle, BusyHold& busy);

    /// Get a clone of an open file's Arc<OwnedFd>.
    std::shared_ptr<sys::UniqueFd> get_file(uint64_t fh) const;

    /// Have the kernel write back every dirty page of the files open for reading
    /// and writing (a shared mapping that can be written needs such a handle,
    /// and keeps it), and wait for it: inval_inode. It needs no access to the
    /// files, which the client a mount is squashed to may deny this process.
    /// BARRIER waits for the write-backs that had already begun. False when the
    /// kernel refused, or BARRIER had to give up after LIMIT.
    bool flush_mapped(fuse::RequestBarrier& barrier, std::chrono::milliseconds limit) const;

    /// Try to open a file with FUSE passthrough; fall back to normal open.
    /// Reuses BackingId for the same FUSE inode (kernel requires same backing
    /// for concurrent opens of the same inode).
    /// `may_passthrough` must be false when a copy-up could still replace the
    /// file behind `ino`, see [`OverlayInner::may_passthrough`].
    void reply_open_maybe_passthrough(uint64_t ino, std::shared_ptr<sys::UniqueFd> fd,
                                      bool may_passthrough, BusyHold& busy, ReplyOpen reply);

    /// The size of the upper-layer file behind NODE_ID (0 when it has none).
    uint64_t upper_size(const OverlayInner& inner, NodeId node_id) const;

    bool upper_file(const OverlayInner& inner, NodeId node_id) const;

    /// What keeping the upper-layer file behind NODE_ID takes (an lstat;
    /// no data is read): Ok(None) when there is nothing to keep. COPY: the
    /// file is about to be truncated in place, so its content is copied.
    /// The caller holds the inode lock and decided with upper_file.
    std::expected<std::optional<KeepPlan>, int> trash_plan(const OverlayInner& inner,
                                                           NodeId node_id, bool copy) const;

    /// Make the trash entry PLAN describes, as <trash>/<ns>-<seq>/<rel>.
    /// Called with no inode lock held when PLAN copies data (Copy), under
    /// it otherwise (a link or a symlink: metadata only).
    ///
    /// No removal ever succeeds without its file in the trash. With
    /// trash_max, room is made by evicting entries whose content is in git
    /// (oldest first); precious entries (content not in git) and entries not
    /// classified yet are never evicted. One entry larger than trash_max is
    /// kept whole when nothing else would remain in the trash. Anything else
    /// that does not fit is refused with ENOSPC, the log saying what is full
    /// and by how much. The entry is counted here, before its file is made,
    /// so concurrent removals cannot all pass the same check. A failure
    /// keeps nothing, removes nothing else from the trash, and is returned
    /// for the caller to refuse its operation with. With fsync (the
    /// default) the kept file and the directories leading to it are synced
    /// before the caller removes or truncates the original.
    std::expected<Staged, int> trash_stage(KeepPlan plan, bool may_wait);

    /// Before a removal or truncation that keeps SIZE bytes, with no inode
    /// lock held: when the entry fits only once entries not yet classified
    /// turn out to be in git, wait for the classifying thread (it runs git;
    /// this request never does) for at most classify_wait= seconds (default
    /// 10: a burst of removals of large committed files needed more than 3
    /// s once). Only a removal that would otherwise be refused waits. The
    /// classifier never goes through the mount (it reads the layers), so the
    /// directory lock the kernel holds for this request cannot stall it.
    void trash_wait_fit(uint64_t size);

    /// A staged entry whose operation did not happen: removed again.
    void trash_discard(Staged staged);

    /// The next stamp <ns>-<seq>. The sequence orders the versions
    /// (undelete --version): it continues after the highest one kept, so a
    /// wall clock stepping backwards (the ns part) cannot reorder them,
    /// across remounts too.
    std::string trash_new_stamp(std::string_view trash);

    /// Keep the upper-layer file behind (PARENT, NAME) before an unlink or a
    /// rename over it, in two steps, so that no data is copied while the
    /// inode lock is held: (1) here, with no lock held, a file that must be
    /// copied is copied (its identity recorded); (2) trash_keep_locked, under
    /// the write lock of the operation, checks the identity and keeps
    /// anything else (a link) itself. Ok(None): nothing to copy.
    std::expected<std::optional<Staged>, int> trash_prestage(uint64_t parent,
                                                             std::string_view name);

    /// Step (2) of trash_prestage, under the operation's write lock: the
    /// entry for NODE_ID, ready to commit once the operation succeeded.
    /// Err(None): the file changed since PRE was copied (or now needs a
    /// copy): the caller drops the lock and starts again.
    /// C++: Rust `Result<Option<Staged>, Option<i32>>`: the error value is an
    /// `std::optional<int>`, absent meaning "start again".
    std::expected<std::optional<Staged>, std::optional<int>>
    trash_keep_locked(const OverlayInner& inner, NodeId node_id, std::optional<Staged> pre);

    /// Before a truncation of the caller's own (upper-only) file to
    /// NEW_SIZE (None: O_TRUNC): keep a copy of its content. The plan is
    /// taken under the read lock; the copy is made after it is dropped.
    /// The caller discards the returned entry when its truncation fails.
    std::expected<std::optional<Staged>, int> trash_before_truncate(uint64_t ino,
                                                                    std::optional<uint64_t> new_size);

    /// How the path NAME in directory PARENT (a FUSE inode) stands to the
    /// protect= patterns.
    ProtectState protect_state(uint64_t parent, std::string_view name) const;

    /// A protected entry: the path NAME in PARENT is protected (it or one of
    /// its ancestors matches a protect= pattern).
    bool protected_entry(uint64_t parent, std::string_view name) const;

    /// Whether a new entry NAME in PARENT is refused: a protected path, or
    /// (for a symlink, or a directory or symlink renamed there) a path on
    /// the way to a protected one.
    bool protected_new(uint64_t parent, std::string_view name, bool dir_or_link) const;

    /// Whether the entry NAME in PARENT is a directory or a symlink (an
    /// entry that cannot be found counts as one: refuse rather than guess).
    bool dir_or_link_entry(uint64_t parent, std::string_view name);

    /// Whether inode INO is a protected entry, by identity (the overlay
    /// inode of a protected name directly below the root), so a hard link
    /// to it cannot be used to change it.
    bool protected_inode(uint64_t ino);

    /// With protect set: a name in the overlay's own whiteout namespace
    /// (`.wh.*`) cannot be created or renamed to anywhere through the mount;
    /// such a file would hide entries of the layers below after a remount.
    bool whiteout_name(std::string_view name) const;

    /// The upper-layer file's lstat behind NODE_ID (None: not on the upper).
    std::optional<sys::Stat> upper_meta(const OverlayInner& inner, NodeId node_id) const;

    /// The max_upper_bytes charge the removal of the upper file behind
    /// NODE_ID gives back: its whole charge when this is its last link in
    /// the upper (a link the trash makes is the trash's, not counted by
    /// max_upper_bytes), else nothing. Called before the trash links it.
    uint64_t removal_release(const OverlayInner& inner, NodeId node_id) const;

    void do_rm(uint64_t parent, std::string_view name, bool is_dir, ReplyEmpty reply);

    /// do_rm under the write lock. None: the file changed since PRE was
    /// copied; start again. Some(Ok(ino)): removed (ino: a FUSE inode whose
    /// other names survive, to invalidate).
    /// C++: the outer optional absent means "start again".
    std::optional<std::expected<std::optional<uint64_t>, int>>
    do_rm_locked(uint64_t parent, std::string_view name, bool is_dir, std::optional<Staged> pre);

    // ---- Filesystem impl (overlay.rs 2511-5301) ----
    // C++ shapes per PLAN section 4 (fuser 0.17 names behind libfuse3):
    // Option<T> -> std::optional<T>, &OsStr -> std::string_view (raw bytes),
    // &Path -> std::filesystem::path, &[u8] -> std::string_view, Duration ->
    // std::chrono::nanoseconds, SystemTime -> fuse::Instant,
    // io::Result<()> -> std::expected<void, int> (errno).

    std::expected<void, int> init(const Request& req, KernelConfig& config) override;

    void destroy() override;

    void lookup(const Request& req, INodeNo parent, std::string_view name,
                ReplyEntry reply) override;

    void forget(const Request& req, INodeNo ino, uint64_t nlookup) override;

    void getattr(const Request& req, INodeNo ino, std::optional<FileHandle> fh,
                 ReplyAttr reply) override;

    void setattr(const Request &req, INodeNo ino, std::optional<uint32_t> mode,
                 std::optional<uint32_t> uid, std::optional<uint32_t> gid,
                 std::optional<uint64_t> size, std::optional<TimeOrNow> atime,
                 std::optional<TimeOrNow> mtime, std::optional<fuse::Instant> ctime,
                 std::optional<FileHandle> fh, std::optional<fuse::Instant> crtime,
                 std::optional<fuse::Instant> chgtime, std::optional<fuse::Instant> bkuptime,
                 std::optional<BsdFileFlags> flags, ReplyAttr reply) override;

    void readlink(const Request& req, INodeNo ino, ReplyData reply) override;

    void mknod(const Request& req, INodeNo parent, std::string_view name, uint32_t mode,
               uint32_t umask, uint32_t rdev, ReplyEntry reply) override;

    void mkdir(const Request& req, INodeNo parent, std::string_view name, uint32_t mode,
               uint32_t umask, ReplyEntry reply) override;

    void unlink(const Request& req, INodeNo parent, std::string_view name,
                ReplyEmpty reply) override;

    void rmdir(const Request& req, INodeNo parent, std::string_view name,
               ReplyEmpty reply) override;

    void symlink(const Request& req, INodeNo parent, std::string_view link_name,
                 std::string_view target, ReplyEntry reply) override;

    void rename(const Request& req, INodeNo parent, std::string_view name, INodeNo newparent,
                std::string_view newname, fuse::RenameFlags flags, ReplyEmpty reply) override;

    void link(const Request& req, INodeNo ino, INodeNo newparent, std::string_view newname,
              ReplyEntry reply) override;

    void open(const Request& req, INodeNo ino, OpenFlags flags, ReplyOpen reply) override;

    void read(const Request& req, INodeNo ino, FileHandle fh, uint64_t offset, uint32_t size,
              OpenFlags flags, std::optional<LockOwner> lock_owner, ReplyData reply) override;

    void write(const Request& req, INodeNo ino, FileHandle fh, uint64_t offset,
               const void* data, size_t data_len, fuse::WriteFlags write_flags, OpenFlags flags,
               std::optional<LockOwner> lock_owner, ReplyWrite reply) override;

    void release(const Request& req, INodeNo ino, FileHandle fh, OpenFlags flags,
                 std::optional<LockOwner> lock_owner, bool flush, ReplyEmpty reply) override;

    void statfs(const Request& req, INodeNo ino, ReplyStatfs reply) override;

    void setxattr(const Request& req, INodeNo ino, std::string_view name, const void* value,
                  size_t value_len, int32_t flags, uint32_t position, ReplyEmpty reply) override;

    void getxattr(const Request& req, INodeNo ino, std::string_view name, uint32_t size,
                  ReplyXattr reply) override;

    void listxattr(const Request& req, INodeNo ino, uint32_t size, ReplyXattr reply) override;

    void removexattr(const Request& req, INodeNo ino, std::string_view name,
                     ReplyEmpty reply) override;

    void access(const Request& req, INodeNo ino, AccessFlags mask, ReplyEmpty reply) override;

    void create(const Request& req, INodeNo parent, std::string_view name, uint32_t mode,
                uint32_t umask, int32_t flags, ReplyCreate reply) override;

    void opendir(const Request& req, INodeNo ino, OpenFlags flags, ReplyOpen reply) override;

    void readdir(const Request& req, INodeNo ino, FileHandle fh, uint64_t offset,
                 ReplyDirectory reply) override;

    void readdirplus(const Request& req, INodeNo ino, FileHandle fh, uint64_t offset,
                     ReplyDirectoryPlus reply) override;

    void releasedir(const Request& req, INodeNo ino, FileHandle fh, OpenFlags flags,
                    ReplyEmpty reply) override;

    void fsync(const Request& req, INodeNo ino, FileHandle fh, bool datasync,
               ReplyEmpty reply) override;

    void fsyncdir(const Request& req, INodeNo ino, FileHandle fh, bool datasync,
                  ReplyEmpty reply) override;

    void fallocate(const Request& req, INodeNo ino, FileHandle fh, uint64_t offset,
                   uint64_t length, int32_t mode, ReplyEmpty reply) override;

    void lseek(const Request& req, INodeNo ino, FileHandle fh, int64_t offset, int32_t whence,
               ReplyLseek reply) override;

    void copy_file_range(const Request& req, INodeNo ino_in, FileHandle fh_in, uint64_t offset_in,
                         INodeNo ino_out, FileHandle fh_out, uint64_t offset_out, uint64_t len,
                         CopyFileRangeFlags flags, ReplyWrite reply) override;

    void ioctl(const Request& req, INodeNo ino, FileHandle fh, IoctlFlags flags, uint32_t cmd,
               const void* in_data, size_t in_data_len, uint32_t out_size,
               ReplyIoctl reply) override;

    // ---- State (Rust field order). Every field below is read by operations
    // owned by other agents, so they are public; the mutex guarding a member
    // is named after it. ----

    OverlayConfig config;

    // C++: Rust `self.inner`: RwLock<OverlayInner> is ovl::RwLock<OverlayInner>
    // (src/sync.hpp). `self.inner.read()` / `self.inner.write()` are
    // `inner.read()` / `inner.write()`; a guard gives `->` to the members and
    // unlocks at scope exit, like the Rust guard. The Rust field order is
    // config, inner, open_files, next_fh, ...; member order is construction
    // order, so it is kept.
    // C++: mutable, because Rust's `&self` methods (protect_state, upper_size,
    // ...) call RwLock::read(), which is non-const on our side.
    mutable ovl::RwLock<OverlayInner> inner;

    /// Open file handles, separated from inner for concurrent I/O.
    ///
    /// C++: the oracle has `RwLock<FxHashMap<u64, Arc<OwnedFd>>>` here
    /// (overlay.rs:166) and a `RwLock` is also what this table's traffic wants:
    /// get_file, the data path's reader, is called once per read()/write().
    /// MEASURED, and the reason this is still a mutex: on glibc a
    /// std::shared_mutex costs 2x what a std::mutex costs for this table's
    /// mix. bench/lockbench, 32 threads, 5 alternating rounds, one read of a
    /// handle to three writes (alloc_fh of the create, alloc_fh of the stat
    /// open, release -- exactly this table under the create workload):
    /// mutex 3777929 ops/s, shared 1905539 ops/s (ratio 0.50, every round).
    /// parking_lot's RwLock does not pay that; pthread_rwlock does. The day
    /// the readers dominate this table (a read-heavy data path), the shared
    /// lock wins -- see open_dirs below, measured the same way at ratio 1.52.
    mutable std::mutex open_files_mutex;
    std::unordered_map<uint64_t, OpenFile> open_files; // open_files_mutex
    std::atomic<uint64_t> next_fh{1};
    /// Open directory handles, separated from inner for concurrent readdir.
    ///
    /// C++: Rust `RwLock<FxHashMap<u64, Arc<DirHandle>>>` (overlay.rs:169). A
    /// read/write lock, unlike the three tables around it, because readdir and
    /// readdirplus hold it for a whole reply loop (thousands of entries in the
    /// measured directory) while only alloc_dh and releasedir write.
    /// MEASURED (bench/lockbench, pattern=readdir, 32 threads, 5 alternating
    /// rounds, one long read of 512 lookups to one short write): mutex 88505
    /// ops/s, shared 134844 ops/s (ratio 1.52).
    mutable ovl::RwLock<std::unordered_map<uint64_t, std::shared_ptr<DirHandle>>> open_dirs;
    std::atomic<uint64_t> next_dh{1};
    /// Passthrough backing IDs keyed by FUSE inode, reused across concurrent opens.
    /// The usize tracks how many open file handles reference this backing.
    /// C++: Rust `RwLock<FxHashMap<u64, (Arc<BackingId>, usize)>>`, but written
    /// only (open, create, release) -- no reader exists, so the read/write lock
    /// buys nothing and costs what open_files costs; kept a mutex.
    mutable std::mutex inode_backings_mutex;
    std::unordered_map<uint64_t, std::pair<std::shared_ptr<BackingId>, size_t>>
        inode_backings; // inode_backings_mutex
    /// Map from file handle to FUSE inode for backing cleanup on release.
    /// C++: Rust `RwLock<FxHashMap<u64, u64>>`, written only (open, create,
    /// release) like inode_backings; kept a mutex for the same measurement.
    mutable std::mutex fh_to_ino_mutex;
    std::unordered_map<uint64_t, uint64_t> fh_to_ino; // fh_to_ino_mutex
    /// Whether kernel negotiated passthrough support.
    std::atomic<bool> passthrough_enabled{false};
    /// Notifier for sending cache invalidation requests to the kernel.
    /// Set after Session creation via OnceLock.
    ///
    /// C++: Rust `Arc<OnceLock<fuser::Notifier>>`. main builds the slot before
    /// the mount, constructs OverlayFs with it and calls set_notifier() once
    /// the session exists; requests read it through notifier_get() (Rust
    /// `self.notifier.get()` -> nullopt until set).
    std::shared_ptr<NotifierSlot> notifier;
    /// Bytes per entry (<ns>-<seq> directory) of the trash, oldest first;
    /// read from the trash directory at the first use.
    std::shared_ptr<TrashShared> trash_shared;
    /// The classifying thread is started at the first wake, inside a request:
    /// a thread started in `new` runs before the daemonizing fork, which
    /// copies only the forking thread -- a lock it held at that instant stays
    /// held forever in the daemon, and the next removal into the trash hangs
    /// (rm -rf through a daemonized mount, measured 2026-12-08 13:58; the
    /// foreground daemon did not hang).
    std::once_flag classifier_started;
    /// Every operation that changes the upper holds a Pass of it; closed while
    /// a snapshot copies the upper (snapshot.hpp).
    WriteGate gate;
    /// lockfile=PATH: PATH.busy, held LOCK_EX while any file or directory
    /// handle is open (see [`BusyLock`]).
    BusyLock busy;
};

// ---- Constants of overlay.rs (the owner's TU defines nothing; they are
// inline so every TU sees one object) ----

/// ACL xattr names (defined in Rust just above acl_create_masq).
inline constexpr std::string_view ACL_ACCESS_XATTR = "system.posix_acl_access";
inline constexpr std::string_view ACL_DEFAULT_XATTR = "system.posix_acl_default";

/// The next sequence number of a trash stamp (<ns>-<seq>).
inline std::atomic<uint64_t> TRASH_SEQ{0};

/// The xattr on an entry's directory recording its class (`in-git` or
/// `precious`), read back at a remount. Unclassified entries have none.
inline constexpr std::string_view TRASH_CLASS_XATTR = "user.trash.class";

// ---- Free functions, in Rust order ----

/// The first workdir entry number no earlier mount can have used: one past
/// the highest all-digit name in the workdir.  Removed directories stay there
/// as `N`; with the numbering restarting at 1 at every mount, the first
/// removal after a remount renamed onto the entry the previous mount left and
/// failed with EEXIST.  Names that are not all digits are not ours and are
/// ignored; an unreadable workdir starts at 1 as before.
uint64_t first_free_wd_number(int workdir_fd);

/// Remove all entries from a directory on the upper layer (used before rename
/// to clear out whiteout files so renameat() doesn't fail with ENOTEMPTY).
std::expected<void, FsError> empty_upper_dir(const OvlLayer& upper, std::string_view path);

/// max_upper_bytes: the data charge of the file at PATH before an open
/// with FLAGS truncates it (None: no O_TRUNC, or no bound).
std::optional<uint64_t> trunc_charge(const OvlLayer& layer, std::string_view path, int flags);

/// Give back what the truncating open of FD freed (BEFORE: trunc_charge).
void trunc_release(std::optional<uint64_t> before, int fd);

/// max_upper_bytes (quota.rs): the allocation of FD now, and the growth a
/// data write of LEN bytes at OFFSET may cause.  A write inside the size of a
/// file without holes allocates nothing; anything else is charged in full.
std::pair<uint64_t, uint64_t> write_growth(int fd, uint64_t offset, uint64_t len);

/// Meter one data call on FD (quota.rs): reserve the growth writing LEN
/// bytes at OFFSET may cause (ENOSPC when it does not fit), run F, then
/// replace the reservation by the measured allocation change.
/// C++: Rust `Result<T, i32>`; T is whatever F returns.
template <typename F>
std::expected<std::invoke_result_t<F>, int> metered(int fd, uint64_t offset, uint64_t len, F&& f) {
    if (!quota::active()) {
        return f();
    }
    const auto [before, growth] = write_growth(fd, offset, len);
    auto ticket = quota::reserve(growth);
    if (!ticket) {
        return std::unexpected<int>(ticket.error());
    }
    auto r = f();
    auto after_st = sys::fstat(fd);
    const uint64_t after = after_st ? quota::allocated(*after_st) : before;
    if (after < before) {
        quota::release(before - after);
    }
    quota::settle(std::move(*ticket), after > before ? after - before : 0);
    return r;
}

/// Clear SUID/SGID bits on a file descriptor after a content-modifying operation.
std::expected<void, FsError> clear_suid_sgid(int fd);

/// Convert a libc::stat to fuser::FileAttr.
FileAttr stat_to_attr(const sys::Stat& st);

FileType mode_to_filetype(uint32_t mode);

/// posix_acl_create_masq of the kernel (fs/posix_acl.c) on the xattr form of
/// an ACL (u32 version 2, then entries u16 tag, u16 perm, u32 id, little
/// endian): the access ACL of a new object from the parent's DEFAULT ACL and
/// the requested MODE (permission bits), and the resulting mode. The third
/// value is true when the ACL has entries beyond owner/group/other (it must
/// be stored; otherwise the mode alone says it all). None: malformed.
std::optional<std::tuple<std::string, uint32_t, bool>> acl_create_masq(std::string_view default_acl,
                                                                       uint32_t mode);

/// Apply stat override from xattr if the layer has a stat_override_mode set.
/// Only applies to regular files and directories (matching C behavior).
/// Format: "uid:gid:mode" or "uid:gid:mode:type"
std::expected<void, FsError> override_mode(const OvlLayer& layer, int fd, std::string_view path,
                                           sys::Stat& st);

/// Parse uid, gid, mode from an existing override xattr string,
/// falling back to the stat struct values if parsing fails.
std::array<uint32_t, 3> parse_override_fields(std::string_view s, const sys::Stat& st);

/// Parse "uid:gid:mode[:type]" and apply to stat struct.
std::expected<void, FsError> parse_and_apply_override(std::string_view s, sys::Stat& st);

/// Parse "MAJ:MIN" device string into a dev_t.
std::optional<uint64_t> parse_device(std::string_view s);

/// The st_ino private_lower_links reports for the lower file at PATH: an
/// FNV-1a hash of the path in 0x4000.. (bit 62 set, bit 63 clear: apart
/// from the inode table's fallback range 0x8000..).
uint64_t private_lower_ino(std::string_view path);

/// The st_ino private_lower_links reports for an upper regular file: its
/// own inode, mapped below 2^62 (bits 62 and 63 clear), so it can never
/// equal a lower file's path inode (private_lower_ino: bit 62 set, bit 63
/// clear). A raw inode at or above 2^62, or a hashed one (layers on several
/// devices), is folded into the range.
uint64_t private_upper_ino(uint64_t ino, uint64_t dev, bool same_device);

/// An overlay path without its leading '/'.
std::string_view trim_rel(std::string_view path);

/// PATH with `.` and `..` components resolved lexically.
std::string lexical_normalize(std::string_view path);

/// Copy the regular file SRC to the new file DST (same mode), checking that
/// SRC is still the file planned (IDENT: dev, ino) and regular. Opened with
/// O_NONBLOCK and O_NOFOLLOW: nothing here can wait for another process.
/// SYNC: the copy's data reaches the disk before this returns.
std::expected<uint64_t, FsError>
trash_copy_regular(std::string_view src, std::string_view dst,
                   const std::tuple<uint64_t, uint64_t, uint64_t, int64_t, int64_t>& ident,
                   bool sync);

/// fsync the directories from DST's parent up to TRASH (the entry's new
/// names), so an unclean reset after the original's removal finds the kept
/// file.
std::expected<void, FsError> trash_sync_dirs(std::string_view trash, std::string_view dst);

/// Record an eviction (an entry removed to make room) in <trash>.log.
void trash_log_eviction(std::string_view trash, std::string_view stamp, uint64_t bytes);

/// Record a removal refused because its file does not fit in the trash.
void trash_log_refused(std::string_view trash, std::string_view rel, uint64_t bytes, uint64_t max,
                       const TrashHolding& kept);

/// Whether NEED more bytes fit in MAX once every evictable (in-git) entry is
/// gone, i.e. whether evicting could ever make room for them. Precious and
/// unclassified entries are never evicted, so they count as fixed. The
/// oversize exception (one entry larger than MAX kept into an otherwise empty
/// trash) is the caller's: it holds only when nothing else would remain.
bool trash_fits_after_eviction(const TrashEntries& entries, uint64_t need, uint64_t max);

/// Evict in-git entries, oldest first, until NEED more bytes fit in MAX or
/// none is left. Precious and unclassified entries are never evicted. Callers
/// must have checked trash_fits_after_eviction first: evicting when the
/// removal is going to be refused anyway would lose recoverable deleted files
/// for nothing.
void trash_make_room(std::string_view trash, TrashEntries& entries, uint64_t need, uint64_t max);

/// Stamps by sequence (the version order), then by name.
std::strong_ordering stamp_order(std::string_view a, std::string_view b);

uint64_t trash_bytes(const TrashEntries& entries);

/// Consume the reports of the client's expiry: <trash>.expired.d/<name>,
/// each file one `{"expired": "<stamp>", "bytes": N}` (N: the bytes it
/// removed), written whole and renamed into place, so no report is lost
/// or read half-written; names starting with '.' are still being written.
/// A file is removed after it is read. The reported bytes leave the
/// accounting; an entry whose bytes are all reported (or whose directory
/// is gone) leaves it entirely.
void trash_consume_expired(std::string_view trash, TrashEntries& entries);

/// How PATH (relative, '/'-separated) stands to PATTERNS (each
/// '/'-separated; a component `*` matches one name, `**` one or more).
ProtectState protect_match(const std::vector<std::string>& patterns, std::string_view path);

ProtectState protect_walk(const std::vector<std::string_view>& pat,
                          const std::vector<std::string_view>& path);

/// The git directory named by the root `.git` of the worktree, read from
/// the layers directly (top first; a whiteout hides the layers below), never
/// through the mount: a removal waiting for the classifier holds the
/// kernel's lock of its directory, and a lookup through the mount could
/// wait for it. nullopt: the Rust Err(()), .git unreadable now: retried.
std::optional<GitdirState> trash_gitdir(const std::vector<std::string>& layers,
                                        std::string_view mountpoint);

/// Rust `Path::starts_with`: whether PATH has BASE as its leading component
/// sequence (whole components only: "/m/wx" does not start with "/m/w").
bool path_starts_with(std::string_view path, std::string_view base);

/// Whether PATH, with its symlinks resolved, is MOUNT or below it, decided
/// without ever looking anything up inside MOUNT: components are resolved
/// one by one, and a prefix that is (lexically) inside MOUNT answers yes
/// before it is touched.
bool resolves_inside(std::string_view path, std::string_view mount);

/// The classifying thread: woken after removals (and after a refusal),
/// and every CLASSIFY_RETRY while entries are unclassified.
void trash_classifier(std::shared_ptr<TrashShared> shared);

/// The blob each (tree, path) records, None when it records none: filled by
/// `git ls-tree` once per tree (a ref that moves gets a new tree).
/// C++: std::map (Rust HashMap keyed by the pair; order is never observed).
using TreeCache = std::map<std::pair<std::string, std::string>, std::optional<std::string>>;

/// For each entry (stamp, rel): Some(InGit) when the content of the kept
/// file (`git hash-object`) is the blob the tree of one of REFS (git_refs=,
/// HEAD and the refs the client declares durable) records at REL (`git
/// ls-tree`): recoverable by a normal git command from durable state. A
/// blob merely present in the object store does not count: `git gc` may
/// remove it. Some(Precious) otherwise (also for non-regular files); None
/// when git failed or timed out (retried later).
std::vector<std::optional<TrashClass>>
trash_in_git(std::string_view gitdir, std::string_view trash,
             const std::vector<std::pair<std::string, std::string>>& todo,
             const std::vector<std::string>& refs, TreeCache& cache);

/// git_run with arguments that need not be UTF-8 (paths).
std::expected<std::pair<int, std::string>, std::optional<int>>
git_run_os(std::string_view gitdir, std::string_view worktree,
           const std::vector<std::string_view>& args, std::string_view input,
           std::chrono::steady_clock::time_point deadline);

std::expected<std::pair<int, std::string>, std::optional<int>>
git_run(std::string_view gitdir, std::string_view worktree,
        const std::vector<std::string_view>& args, std::string_view input,
        std::chrono::steady_clock::time_point deadline);

/// The arguments of a git run, for a log line.
std::string shown_args(const std::vector<std::string_view>& args);

/// Run git on GITDIR with work tree WORKTREE, INPUT on stdin, killed at
/// DEADLINE. Ok((exit code 0 or 1, stdout)); Err(Some(code)) when it
/// failed, Err(None) when it did not finish in time. Only the classifying
/// thread runs git, never a request.
std::expected<std::pair<int, std::string>, std::optional<int>>
git_run_impl(std::string_view gitdir, std::string_view worktree,
             const std::vector<std::string_view>& args, std::string_view input,
             std::chrono::steady_clock::time_point deadline);

std::optional<uint64_t> stamp_seq(std::string_view stamp);

std::string_view class_name(TrashClass class_);

void trash_store_class(std::string_view trash, std::string_view stamp, TrashClass class_);

std::optional<TrashClass> trash_load_class(std::string_view dir);

/// The trash's entries (<ns>-<seq> directories): their bytes, the path of
/// the file each keeps (bytes) and the class recorded on it. The stamp
/// sequence continues after the highest one kept.
TrashEntries trash_load(std::string_view trash);

TrashEntries trash_scan(std::string_view trash);

} // namespace ovl
