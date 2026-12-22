// SPDX-License-Identifier: GPL-2.0-or-later
//
// CLI option parsing. Replicates the exact -o key=value syntax from the C version.

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mapping.hpp"

namespace ovl {

/// All configuration parsed from the command line.
struct OverlayConfig {
    // Paths
    std::optional<std::string> lowerdir;
    std::optional<std::string> upperdir;
    std::optional<std::string> workdir;
    std::optional<std::string> mountpoint;
    std::optional<std::string> redirect_dir;
    std::optional<std::string> context;
    std::optional<std::string> plugins;

    // Mapping strings (raw, parsed later)
    std::optional<std::string> uid_str;
    std::optional<std::string> gid_str;
    std::vector<mapping::IdMapping> uid_mappings;
    std::vector<mapping::IdMapping> gid_mappings;

    // Numeric options
    double timeout;
    int32_t xattr_permissions;
    int32_t nfs_filehandles;

    bool threaded;
    bool fsync;
    bool fast_ino_check;
    bool writeback;
    bool disable_xattrs;
    /// Verification-folder profile for build workloads (a kernel-overlay
    /// equivalent of the defaults a build expects): entry/attr timeout 60 s,
    /// no writeback cache, no FUSE passthrough. Coherency is kept by the
    /// daemon's own invalidations and the kernel's dentry revalidation, not by
    /// writeback; see tests/test-verify-cost.sh. Overrides timeout= and
    /// writeback= given on the same command line.
    bool verify_cost;

    std::optional<uint32_t> squash_to_uid;
    std::optional<uint32_t> squash_to_gid;
    /// FUSE worker threads (0: the default, 8). Each worker holds a cloned
    /// /dev/fuse descriptor, so many small mounts need a small count.
    size_t threads;
    /// Protected paths, ':'-separated, relative to the mount root; a
    /// component `*` matches one name, `**` one or more. A protected path
    /// and everything below it cannot be created, removed, renamed,
    /// replaced, truncated, written, chmod/chown'ed or have its xattrs
    /// changed through the mount (EPERM). A path on the way to a protected
    /// one (a directory that could hold it) cannot be a symlink, and no
    /// directory or symlink can be renamed into such a place, so nothing
    /// prepared elsewhere can appear under a protected name. `protect=.git`
    /// keeps a git worktree's link to its repository; a git directory
    /// mounted for a client protects config, commondir, hooks, alternates
    /// and every submodule's config with `modules/**/config` and the like.
    std::vector<std::string> protect;
    /// With trash_max: the git directory the classifier runs git on, a
    /// service-owned path outside the mount. When set, the root `.git` is
    /// never read and git never runs on anything reachable through the
    /// mount.
    std::optional<std::string> git_dir;
    /// With trash_max: the refs whose trees decide that a trash entry's
    /// content is in git (evictable): HEAD and the refs the client declares
    /// durable, ':'-separated (a comma would end the mount option).
    std::vector<std::string> git_refs;
    /// With trash_max: seconds a removal that fits only once pending trash
    /// entries are classified waits for the classifier before ENOSPC.
    double classify_wait;
    /// A directory on the upper layer's filesystem: a file removed from the
    /// upper layer through the mount (unlink, or replaced by a rename) is
    /// hard-linked there first, as <trash>/<ns>-<seq>/<path>, so a removal
    /// through the mount can be undone. Expiry is the caller's business.
    std::optional<std::string> trash;
    /// Bytes the trash may hold (0: unbounded). No removal succeeds
    /// without its file in the trash. Room is made by evicting entries whose
    /// content is a blob in the worktree's git repository (oldest first),
    /// each eviction a JSON line in <trash>.log; precious entries (content
    /// not in git) and entries not classified yet are never evicted. One
    /// entry larger than trash_max is kept whole when nothing else would
    /// remain. A removal that still does not fit fails with ENOSPC, logged
    /// with what is full and by how much. See fuse-overlayfs(1), TRASH.
    uint64_t trash_max;
    /// Path prefixes relative to the mount root, ':'-separated (a comma
    /// would end the mount option), stored without '.' or empty components:
    /// a removal, rename-over or truncation of a path equal to or below one
    /// of them makes no trash entry, makes no classification call and is
    /// never refused because of trash_max. Ignored build outputs that every
    /// rebuild replaces otherwise filled a bounded trash with precious
    /// entries until the build failed with ENOSPC. Upper-layer space is
    /// still counted by max_upper_bytes until it is freed.
    std::vector<std::string> trash_exclude;
    /// Bytes the upper layer may allocate (0: unbounded); growth beyond it
    /// fails with ENOSPC, see quota.rs.
    uint64_t max_upper_bytes;
    /// Lock files PATH.alive and PATH.busy. PATH.alive: flock(LOCK_EX) held
    /// from before the mount until the daemon exits (the kernel drops it when
    /// the process dies, a crash too); a non-blocking flock(LOCK_SH) on it
    /// tells, across uids and mount namespaces, whether a daemon still serves
    /// this mount; taken already, the mount fails. PATH.busy: an OFD write
    /// lock (fcntl F_OFD_SETLK) held by the daemon while it has an open file
    /// or directory handle (an mmap keeps one until munmap); fcntl
    /// F_OFD_GETLK on it tells whether anything uses the mount, without
    /// taking the lock. The daemon never waits for it nor fails an open
    /// because of it.
    std::optional<std::string> lockfile;
    /// A unix socket, made by the daemon with mode 0600, that takes snapshot
    /// requests (snapshot.hpp). The writeback cache and FUSE passthrough are
    /// off while it is set: with either, a write() that already returned may
    /// be in the kernel only, where the daemon can neither see nor pause it.
    std::optional<std::string> control;
    /// A snapshot to fill the (empty) upperdir from before mounting.
    std::optional<std::string> restore;

    // Boolean flags
    bool debug;
    bool foreground;
    bool squash_to_root;
    bool ino_t_32;
    bool static_nlink;
    /// Report every regular file served from a lower layer as a file of its
    /// own: st_nlink 1 and an st_ino derived from its path (see
    /// private_lower_ino), so inode-sharing lower layers are invisible.
    bool private_lower_links;
    bool volatile_mode;
    bool noacl;

    // FUSE mount options to pass through
    std::vector<std::string> fuse_options;

    // Process info
    uint32_t euid;

    OverlayConfig();
};

/// FUSE mount options that are passed through to the kernel.
extern const char *const FUSE_PASSTHROUGH_OPTS[21];

/// C++: the two requests config.rs answers by printing and exiting inside its own
/// argv loop (--help/-h, --version/-V). The library does not exit, so parse_args
/// reports the request to its caller at the very element it meets, keeping the
/// position of config.rs; main prints with print_help(argv[0]) / print_version()
/// and exits 0.
struct HelpRequest {};
struct VersionRequest {};

/// C++: the failure side of parse_args, in place of the Rust String error: a
/// message main prints as "fuse-overlayfs: <msg>" and exits 1, or a help/version
/// request.
struct ParseMessage {
    std::string message;
};

using ParseExit = std::variant<ParseMessage, HelpRequest, VersionRequest>;

/// Parse command-line arguments, replicating the C version's behavior exactly.
///
/// Syntax: fuse-overlayfs [-f] [-d] [-o OPT[,OPT2,...]] MOUNTPOINT
///
/// C++: on "-o" with no following argument returns ParseMessage("missing argument
///     for -o") instead of exiting the process.
/// C++: --help/-h and --version/-V return HelpRequest/VersionRequest at the element
///     where config.rs prints and exits; an element before them that fails returns
///     ParseMessage first, as the single Rust loop does.
std::expected<OverlayConfig, ParseExit> parse_args(const std::vector<std::string> &args);

/// Parse a comma-separated option string (from -o opt1,opt2,key=val,...).
std::expected<void, std::string> parse_option_string(std::string_view opts, OverlayConfig &config);

/// Split option string on commas, respecting backslash escaping and quoted strings.
std::vector<std::string> split_options(std::string_view s);

/// Parse a single key=value or key option.
std::expected<void, std::string> parse_single_option(std::string_view opt, OverlayConfig &config);

/// Split lowerdir string on colons, handling backslash-escaped colons (\:)
/// and plugin syntax (//plugin_name/data/path).
std::vector<std::string> parse_lowerdir(std::string_view lowerdir);

/// Check if a lowerdir path uses the plugin syntax: //plugin_name/data/path
std::optional<std::pair<std::string_view, std::string_view>>
parse_plugin_path(std::string_view path);

void print_help(std::string_view program);

void print_version();

} // namespace ovl
