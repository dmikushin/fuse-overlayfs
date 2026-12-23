fuse-overlayfs 1 "User Commands"
================================

# NAME

fuse-overlayfs - combine directory trees in userspace

# SYNOPSIS

mounting
:   **fuse-overlayfs** [**-f**] [**-d**] [**-o** _OPTION_[,_OPTION2_, ...]] _mountpoint_

unmounting
:   **fusermount -u** _mountpoint_

# DESCRIPTION

**fuse-overlayfs** combines (overlays) two or more directory trees into one. It
can be used by unprivileged users in an user namespace. It is built with FUSE
and works with Linux 4.18 or newer.

# OPTIONS

**-f**
:   Run in foreground.

**-d**, **--debug**, **-o debug**
:   Enable debugging mode, can be very noisy.

**-o lowerdir**=_low1_[_:low2..._]
:   A list of directories separated by `:`.  Their content is merged.

**-o upperdir**=_upperdir_
:   A directory merged on top of all the lowerdirs where all the changes done
to the file system will be written.

**-o workdir**=_workdir_
:   A directory used internally by fuse-overlays, must be on the same file
system as the upperdir.

**-o uidmapping**=_UID:MAPPED-UID:LEN_[_,UID2:MAPPED-UID2:LEN2_]

**-o gidmapping**=_GID:MAPPED-GID:LEN_[_,GID2:MAPPED-GID2:LEN2_]
:   Specify the dynamic UID/GID mapping used by fuse-overlayfs when
reading/writing files to the system.

**-o squash_to_root**
:   Make every file and directory owned by the root user (0:0).

**-o squash_to_uid**=_uid_

**-o squash_to_gid**=_gid_
:   Make every file and directory owned by the specified uid or gid. It has
higher precedence over **squash_to_root**.

**-o static_nlink**
:   Set `st_nlink` to the static value 1 for all directories. This can be
useful for higher latency file systems such as NFS, where counting the number
of hard links for a directory with many files can be a slow operation. With
this option enabled, the number of hard links reported when running stat for
any directory is 1.

**-o noacl**
:   Disable ACL support in the FUSE file system.

**-o auto_unmount**
:   Automatically unmount the filesystem when the fuse-overlayfs process exits.
This option requires **allow_other** or **allow_root**. For unprivileged users,
**allow_other** must also be enabled in /etc/fuse.conf.

**-o xino**=**off**|**auto**|**on**
:   Controls how `st_ino` values are generated for files returned by
fuse-overlayfs. When all lower and upper layers reside on the same underlying
device, fuse-overlayfs exposes the real inode number from the underlying
filesystem. When layers span multiple devices, an opaque inode number is
generated; by default this value is not stable across mounts.

The `xino` option modifies this behavior:

**xino**=**off**
:   Disables extended inode generation. This matches the default behavior: when
all layers are on the same device, the underlying inode number is used;
otherwise an opaque, non‑stable inode number is returned.

**xino**=**auto**
:   Attempts to generate stable inode numbers across mounts by hashing the file
handle returned by `name_to_handle_at(2)`. This mode is used only if all layers
support `name_to_handle_at(2)`; if any layer does not, behavior falls back to
`xino=off`. If all layers are on the same device, the underlying inode number
is still used, regardless of this setting.

**xino**=**on**
:   Requires that all layers support `name_to_handle_at(2)`. If they do, inode
numbers are derived from a hash of the file handle and remain stable across
mounts. If any layer does not support `name_to_handle_at(2)`, the mount fails.
As with other modes, when all layers are on the same device, the underlying
inode number always takes precedence.

**-o ino32_t**
:   Forces all returned `st_ino` values to be truncated to 32 bits. This option
exists solely for compatibility with older 32‑bit userspaces that cannot
correctly handle 64‑bit inode numbers. It has no functional benefit on modern
systems and should not be used unless required for legacy compatibility.

**-o threads**=_N_
:   FUSE worker threads, 1-1024 (default 8).

**-o trash**=_dir_
:   Keep every upper-layer file removed through the mount (unlink, or replaced
by a rename) or truncated in place in _dir_, see TRASH.

**-o trash_max**=_bytes_
:   Bound of the trash, see TRASH (0: unbounded).

**-o git_refs**=_ref_[_:ref..._]
:   With trash_max: the refs whose trees decide that a trash entry is in git
(default HEAD). Separated by `:`, as a comma ends the mount option.

**-o trash_exclude**=_prefix_[_:prefix..._]
:   Paths relative to the mount root (separated by `:`) whose files are never
kept: a removal, rename-over or truncation of a path equal to or below a prefix
makes no trash entry, is not classified and is never refused because of
trash_max (meant for ignored build outputs that every rebuild replaces). The
space still counts against max_upper_bytes until it is freed. A prefix that
matches nothing is harmless; an empty prefix or the mount root itself is
refused at mount time.

**-o classify_wait**=_seconds_
:   With trash_max: how long a removal that fits only once pending entries are
classified waits for the classifier (default 10). When it expires the removal
fails with ENOSPC and the log names the entries still pending.

**-o max_upper_bytes**=_bytes_
:   Bytes the upper layer may hold (the trash is not counted). Growth beyond it
fails with ENOSPC in the call that asks for it: write, fallocate,
copy_file_range, copy-up, and ftruncate (a hole is charged as data, because
a store into a shared mapping reaches the daemon only at writeback, too late
to refuse). The writeback cache is off while the bound is set. Removing a
file gives its bytes back at once.
The last refusal is also kept in _upperdir_.quota (one JSON object: time,
refused_bytes, upper_bytes, measured, inflight_bytes, cap_bytes; replaced at
most once a second), because a daemonized mount's log reaches nobody.

**-o lockfile**=_path_
:   The daemon holds flock(LOCK_EX) on _path_.alive from before the mount
until it exits; a second mount with the same lockfile fails. While the daemon
has any open file or directory handle it holds an open-file-description write
lock (fcntl **F_OFD_SETLK**) on _path_.busy. To ask whether the mount is in
use, open _path_.busy and query with fcntl **F_OFD_GETLK**: the query never
takes the lock, so it cannot disturb the daemon. The daemon never waits for
that lock and never fails an open because another process holds one.

**-o control**=_socket_
:   Take snapshot requests on this unix socket (absolute, at most 107 bytes),
created with mode 0600: see SNAPSHOTS. Whoever can connect to it can make the
daemon write a copy of the upper anywhere the daemon can, so keep it out of
reach of the mount's clients. The writeback cache and FUSE passthrough are off
while it is set, because with them the kernel holds writes the daemon has not
seen.

**-o restore**=_dir_
:   Before mounting, fill **upperdir**, which must exist and be empty, with a
copy of the snapshot _dir_: see SNAPSHOTS.

**-o protect**=_path_[_:path..._]
:   Paths below the root that, with everything below them, cannot be created,
removed, renamed, replaced, written, truncated, chmod/chown'ed or have their
xattrs changed (EPERM). A component `*` matches one name, `**` one or more
(`modules/**/config`). A place on the way to a protected path (a directory
that could hold one) cannot be made a symlink, and no directory or symlink
can be renamed there, so nothing prepared elsewhere appears under a
protected name.

**-o git_dir**=_dir_
:   With **trash_max**: the git directory the trash classifier runs git on, a
directory the mount's clients cannot write. The root `.git` is then never
read. Every classifier git run has no global or system config, no hooks, no
fsmonitor, no lazy fetch from a promisor remote and no replace refs.

**-o verify_cost**
:   Verification-build profile, the closest the fork gets to a kernel overlay
    for a build workload (measured on a 1500-file make fixture: clean rebuild
    16.5 s with the defaults vs 8.1 s on a kernel overlay, 15.8-18.2 s with
    this option; incremental 2.7-2.9 s vs 1.4 s, 2.8-3.7 s with this option;
    `git status` 0.11-0.15 s vs 0.04 s, unchanged). It sets **timeout**=60,
    disables the **writeback** cache and FUSE passthrough, and overrides
    timeout= and writeback= on the same command line. What a build observes is
    unchanged: writes are visible to other processes immediately (no
    writeback delay) and a removal is visible to a fresh stat at once; the
    daemon's own invalidations and the kernel's dentry revalidation keep the
    caches coherent, see tests/test-verify-cost.sh. Meant for verification
    folders only; agent folders keep the defaults.

**-h**, **--help**
:   Show additional options, provided by FUSE.

**-V**, **--version**
:   Show versions of fuse-overlayfs and FUSE.

# SNAPSHOTS

**fuse-overlayfs --snapshot** _socket_ _dir_ asks the daemon mounted with
**-o control**=_socket_ to copy its upper layer to the new directory _dir_ (a
path in the daemon's mount namespace, not inside the mount or the upper). The
copy is the upper at one instant between two operations of the mount: every
operation that changes the upper waits while the copy is made; reads go on,
unless waiting writers occupy all the worker threads. Stores into shared
mappings made before the request are included, whoever owns the files and
whatever their modes: the kernel is told to write them back first. If it does
not finish within 5 seconds, or refuses, the snapshot is taken nevertheless and
its answer says `"mapped_flushed": false`: such stores may be missing.
For this the kernel drops its cached pages of every file that is open for reading
and writing at that moment: the next read of such a file goes to the daemon.

The copy is exact: whiteouts, opaque markers, all xattrs, hard links, holes,
FIFOs, socket nodes, owners, modes, modification times. Regular files share
their data with the upper (FICLONE) where the filesystem can. What cannot be
copied fails the request with the entry's name; nothing is left out. The trash
and the workdir are not part of a snapshot, nor are files that are open but
unlinked. The daemon writes _dir_.partial (replacing one that is there), syncs
its filesystem and renames it, so _dir_ exists only when it is complete and on
disk.

The command prints one JSON line and exits 0:
`{"ok": true, "entries": N, "copied_bytes": N, "reflinked_bytes": N, "paused_us": N, "total_us": N, "mapped_flushed": true, "sockets": [...]}`.
_paused_us_ is how long changes waited. _sockets_ lists the socket nodes: they
are copied, but nobody listens on a copy. A failure prints
`{"ok": false, "errno": N, "error": "..."}` and exits 1. When no answer comes at
all (nobody listens on _socket_, or the daemon ended or dropped the request)
there is no JSON line: a message goes to standard error, and the exit status is
1 as well.

An unprivileged daemon cannot read its own file of mode 000, nor search such a
directory. For the time of the copy it adds the missing owner bits (read; read
and search on a directory) to the entry in the upper, or in the snapshot when
restoring, and takes them back before changes go on. A daemon killed during the
copy leaves them added; group and others never gain access.

A daemon killed while the kernel writes shared mappings back for a snapshot can
stay as a zombie that holds the mount and _lockfile_.alive, because the kernel
waits for an answer nobody will give. Writing 1 to
/sys/fs/fuse/connections/_N_/abort (_N_: the minor device number of the mount)
ends it.

A snapshot is an ordinary upper directory. **-o restore**=_dir_ copies it, so
that it can be mounted again; the copy is made beside the upperdir
(_upperdir_.partial) and renamed over it, so an interrupted restore leaves the
upperdir empty. The upperdir must not be a mount point itself. With
**max_upper_bytes** the restored bytes are counted before the mount appears.

# TRASH

With **-o trash**=_dir_, an upper-layer file leaves the worktree only after it
has been kept as _dir_/_ns_-_seq_/_path_ (a hard link, or a copy when other
names could still change it, or when it is truncated in place). _ns_ is the
time in nanoseconds and _seq_ a sequence number that orders the versions. With
fsync (the default) the kept file and its directories are synced before the
original is removed. A file of a lower layer that was never changed is not
kept (it is committed content). A rename that fails, and an exchange, keep
nothing.

With **-o trash_max**, the daemon classifies each entry on a background thread
(never inside a request): an entry is *in git* when its content is a blob of
the worktree's git repository (the root `.git` file names it: `git
hash-object` of the kept file equals the blob that `git ls-tree` shows at
the same path in the tree of HEAD or another ref named by **-o git_refs**):
it can be recovered by a normal git command from durable state. A blob that
is merely present in the object store does not count (`git gc` may remove
it). Every other entry is *precious* (changed or untracked work, symlinks,
special files, or no repository).
Entries start unclassified; an entry git could not classify (failure,
timeout) is retried. The class is recorded in the xattr `user.trash.class`
(`in-git` or `precious`). A git directory inside the mount is never given to
git; its entries are precious.

To make room, entries in git are evicted, oldest first; each eviction is a
line `{"evicted": STAMP, "bytes": N, "class": "in-git"}` in _dir_.log.
Precious and unclassified entries are never evicted. One entry larger than
trash_max is kept whole when nothing else would remain. A removal that still
does not fit fails with ENOSPC: the daemon log and a line
`{"refused": PATH, "bytes": N, "trash_max": M, "short_by": K, ...}` in
_dir_.log say what is full and by how much.

Expiry is outside the daemon. A process that removes entries reports it as
files in _dir_.expired.d/, one `{"expired": STAMP, "bytes": N}` per file,
written under a name starting with `.` and renamed into place; the daemon
reads and deletes each report and stops counting those bytes.

# DYNAMIC UID AND GID MAPPING

The fuse-overlayfs dynamic mapping is an alternative and cheaper way to
chown'ing the files on the host to accommodate the user namespace settings.

It is useful to share the same storage among different user namespaces and
counter effect the mapping done by the user namespace itself, and without
requiring to chown the files.

Take, for example, two files with the following user and group IDs:

```
$ stat -c %u:%g lower/a lower/b
0:0
1:1
```

Also take note of the following user namespace configuration:

```
$ cat /proc/self/uid_map
         0       1000          1
         1     110000      65536
```

After mounting with fuse-overlayfs, the ownership would change:

```
$ stat -c %u:%g merged/a merged/b
65534:65534
65534:65534
```

65534 is the overflow ID used when the UID/GID is not known inside the user
namespace. This happens because neither user IDs 0 nor 1 are mapped.

To map them, we'd mount the fuse-overlayfs file system using the following
namespace configuration:

```
-o uidmapping=0:1000:1:1:110000:65536,gidmapping=0:1000:1:1:110000:65536
```

The result would then be the following:

```
$ stat -c %u:%g merged/a merged/b
0:0
1:1
```

Those are the same IDs visible from outside the user namespace.

# ENVIRONMENT

**FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT**

:   If set (to any value), disable the use of overlay whiteouts (character
    devices with major/minor 0:0, including the atomic
    **renameat2**(**RENAME_WHITEOUT**) path) and always create the portable
    `.wh.` style whiteout files instead.

    Background: the lowerdirs are read-only, so deleting (or replacing) a
    file that exists in a lower layer cannot modify that layer.  Instead
    the deletion is recorded in the upperdir as a *whiteout* entry that
    hides the lower-layer name when the layers are merged.  Container
    image builds rely on this constantly: each `RUN`/`COPY` step commits
    a new layer, so replacing a file from an earlier step means deleting
    it in the new layer.  When whiteout creation silently fails, those
    deletions become no-ops and the subsequent create fails with
    `EEXIST` (`File exists`).

    This is useful on kernels or filesystems where the RENAME_WHITEOUT
    flag or device whiteouts are unavailable or silently broken (e.g.
    inside some virtual machines), since `.wh.` whiteouts only require
    regular file creation.

    For example, nested podman running inside a krun VM (e.g. started
    with `podman --runtime=krun`) can hit a guest kernel that accepts
    **renameat2**(**RENAME_WHITEOUT**) yet never creates the whiteout;
    container builds in the nested podman then fail with errors like:

    ```
    dpkg: error: error creating new backup file '/var/lib/dpkg/status-old': File exists
    Error: building at STEP "COPY . .": ... open /package.json: file exists
    ```

    Setting `FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT=1` in the environment
    of the nested podman (it is inherited by the storage driver's
    `mount_program`) makes such builds work again.

    This is also the mode exercised by the CI "no-ovl-whiteouts" test
    lane.

# SEE ALSO

**fuse**(8), **mount**(8), **user_namespaces**(7)

# AVAILABILITY

The fuse-overlayfs command is available from
**https://github.com/containers/fuse-overlayfs** under GNU GENERAL PUBLIC
LICENSE Version 3 or later.
