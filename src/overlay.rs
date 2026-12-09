// SPDX-License-Identifier: GPL-2.0-or-later
//
// Core overlay filesystem implementation.
// Implements the fuser::Filesystem trait with all FUSE lowlevel operations.
//
// All node references use NodeId (arena-based), no raw pointers.
// All unsafe code lives in src/sys/.

// libc stat field types (st_ino, st_dev, st_mode) vary across architectures
// (u32 on 32-bit, u64 on 64-bit), so casts are needed for portability.
#![allow(clippy::unnecessary_cast)]

use crate::config::OverlayConfig;
use crate::datasource::{self, StatOverrideMode};
use crate::error::{FsError, FsResult};
use crate::layer::OvlLayer;
use crate::mapping::{self, OverflowIds};
use crate::node::{self, InodeKey, InodeTable, NodeArena, NodeId, OvlNode};
use crate::sys::{statx as sstatx, xattr as sxattr};
use crate::whiteout;
use crate::xattr;
use fuser::{
    BackingId, Errno, FileAttr, FileHandle, FileType, Filesystem, FopenFlags, Generation, INodeNo,
    InitFlags, KernelConfig, OpenFlags, ReplyAttr, ReplyCreate, ReplyData, ReplyDirectory,
    ReplyDirectoryPlus, ReplyEmpty, ReplyEntry, ReplyIoctl, ReplyLseek, ReplyOpen, ReplyStatfs,
    ReplyWrite, ReplyXattr, Request, TimeOrNow,
};
use log::{debug, error, info, warn};

use crate::sys::openat2::open_parent_safe_cstr as safe_parent;
use parking_lot::RwLock;
use rustc_hash::FxHashMap;
use std::ffi::{CString, OsStr};
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::OsStrExt;
use std::sync::Arc;
use std::sync::OnceLock;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

/// The first workdir entry number no earlier mount can have used: one past
/// the highest all-digit name in the workdir.  Removed directories stay there
/// as `N`; with the numbering restarting at 1 at every mount, the first
/// removal after a remount renamed onto the entry the previous mount left and
/// failed with EEXIST.  Names that are not all digits are not ours and are
/// ignored; an unreadable workdir starts at 1 as before.
fn first_free_wd_number(workdir_fd: RawFd) -> u64 {
    if workdir_fd < 0 {
        return 1;
    }
    let Ok(mut stream) = crate::sys::dir::DirStream::from_raw_fd(workdir_fd) else {
        return 1;
    };
    let mut highest = 0u64;
    while let Some(entry) = stream.next_entry() {
        if entry.name.is_empty() || !entry.name.iter().all(u8::is_ascii_digit) {
            continue;
        }
        if let Some(n) = std::str::from_utf8(&entry.name)
            .ok()
            .and_then(|t| t.parse::<u64>().ok())
        {
            highest = highest.max(n);
        }
    }
    highest.saturating_add(1)
}

/// Remove all entries from a directory on the upper layer (used before rename
/// to clear out whiteout files so renameat() doesn't fail with ENOTEMPTY).
fn empty_upper_dir(upper: &OvlLayer, path: &[u8]) -> FsResult<()> {
    use crate::sys::dir::DirStream;
    let fd = upper
        .ds
        .openat(path, libc::O_RDONLY | libc::O_DIRECTORY, 0)?;
    let dir_raw = fd.as_raw_fd();
    let mut stream = DirStream::from_raw_fd(dir_raw)?;
    while let Some(entry) = stream.next_entry() {
        if entry.name == b"." || entry.name == b".." {
            continue;
        }
        if let Ok(c_name) = crate::error::cstr_bytes(&entry.name) {
            if entry.dtype == libc::DT_DIR {
                let _ = crate::sys::fs::unlinkat(dir_raw, &c_name, libc::AT_REMOVEDIR);
            } else {
                let _ = crate::sys::fs::unlinkat(dir_raw, &c_name, 0);
            }
        }
    }
    Ok(())
}

/// max_upper_bytes: the data charge of the file at PATH before an open
/// with FLAGS truncates it (None: no O_TRUNC, or no bound).
fn trunc_charge(layer: &OvlLayer, path: &[u8], flags: i32) -> Option<u64> {
    if flags & libc::O_TRUNC == 0 || !crate::quota::active() {
        return None;
    }
    layer
        .ds
        .statat(path, libc::AT_SYMLINK_NOFOLLOW, libc::STATX_BASIC_STATS)
        .ok()
        .map(|st| crate::quota::allocated(&st))
}

/// Give back what the truncating open of FD freed (BEFORE: trunc_charge).
fn trunc_release(before: Option<u64>, fd: RawFd) {
    if let Some(b) = before {
        match crate::sys::fs::fstat(fd) {
            Ok(st) => crate::quota::release(b.saturating_sub(crate::quota::allocated(&st))),
            Err(_) => crate::quota::freed(),
        }
    }
}

/// Clear SUID/SGID bits on a file descriptor after a content-modifying operation.
/// max_upper_bytes (quota.rs): the allocation of FD now, and the growth a
/// data write of LEN bytes at OFFSET may cause.  A write inside the size of a
/// file without holes allocates nothing; anything else is charged in full.
fn write_growth(fd: RawFd, offset: u64, len: u64) -> (u64, u64) {
    match crate::sys::fs::fstat(fd) {
        Ok(st) => {
            let before = crate::quota::allocated(&st);
            let inside =
                offset.saturating_add(len) <= st.st_size as u64 && before >= st.st_size as u64;
            (before, if inside { 0 } else { len })
        }
        Err(_) => (0, len),
    }
}

/// Meter one data call on FD (quota.rs): reserve the growth writing LEN
/// bytes at OFFSET may cause (ENOSPC when it does not fit), run F, then
/// replace the reservation by the measured allocation change.
fn metered<T>(fd: RawFd, offset: u64, len: u64, f: impl FnOnce() -> T) -> Result<T, i32> {
    if !crate::quota::active() {
        return Ok(f());
    }
    let (before, growth) = write_growth(fd, offset, len);
    let ticket = crate::quota::reserve(growth)?;
    let r = f();
    let after = crate::sys::fs::fstat(fd)
        .map(|st| crate::quota::allocated(&st))
        .unwrap_or(before);
    if after < before {
        crate::quota::release(before - after);
    }
    crate::quota::settle(ticket, after.saturating_sub(before));
    Ok(r)
}

fn clear_suid_sgid(fd: RawFd) -> FsResult<()> {
    let st = crate::sys::fs::fstat(fd)?;
    if st.st_mode & (libc::S_ISUID | libc::S_ISGID) != 0 {
        let new_mode = st.st_mode & !(libc::S_ISUID | libc::S_ISGID);
        crate::sys::fs::fchmod(fd, new_mode)?;
    }
    Ok(())
}

/// The main overlay filesystem state.
pub struct OverlayFs {
    config: OverlayConfig,
    inner: RwLock<OverlayInner>,
    /// Open file handles, separated from inner for concurrent I/O.
    open_files: RwLock<FxHashMap<u64, Arc<OwnedFd>>>,
    next_fh: AtomicU64,
    /// Open directory handles, separated from inner for concurrent readdir.
    open_dirs: RwLock<FxHashMap<u64, Arc<DirHandle>>>,
    next_dh: AtomicU64,
    /// Passthrough backing IDs keyed by FUSE inode, reused across concurrent opens.
    /// The usize tracks how many open file handles reference this backing.
    inode_backings: RwLock<FxHashMap<u64, (Arc<BackingId>, usize)>>,
    /// Map from file handle to FUSE inode for backing cleanup on release.
    fh_to_ino: RwLock<FxHashMap<u64, u64>>,
    /// Whether kernel negotiated passthrough support.
    passthrough_enabled: AtomicBool,
    /// Notifier for sending cache invalidation requests to the kernel.
    /// Set after Session creation via OnceLock.
    notifier: Arc<OnceLock<fuser::Notifier>>,
    /// Bytes per entry (<ns>-<seq> directory) of the trash, oldest first;
    /// read from the trash directory at the first use.
    trash_shared: Arc<TrashShared>,
    /// The classifying thread is started at the first wake, inside a request:
    /// a thread started in `new` runs before the daemonizing fork, which
    /// copies only the forking thread -- a lock it held at that instant stays
    /// held forever in the daemon, and the next removal into the trash hangs
    /// (rm -rf through a daemonized mount, measured 2026-12-08 13:58; the
    /// foreground daemon did not hang).
    classifier_started: std::sync::Once,
    /// lockfile=PATH: PATH.busy, held LOCK_EX while any file or directory
    /// handle is open (see [`BusyLock`]).
    busy: BusyLock,
}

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
pub struct BusyLock {
    fd: Option<OwnedFd>,
    open: parking_lot::Mutex<u64>,
}

impl BusyLock {
    pub fn new(fd: Option<OwnedFd>) -> Self {
        BusyLock {
            fd,
            open: parking_lot::Mutex::new(0),
        }
    }

    /// Count one more open handle, taking the lock at the 0 to 1
    /// transition. The returned hold is handed to alloc_fh/alloc_dh, or
    /// released when dropped (the open failed later).
    fn hold(&self) -> BusyHold<'_> {
        let mut n = self.open.lock();
        if *n == 0 {
            if let Some(fd) = &self.fd {
                if let Err(e) = crate::sys::fs::ofd_setlk(fd.as_raw_fd(), libc::F_WRLCK) {
                    warn!(
                        "busy lock: taking the .busy lock failed ({}): another process holds a lock on it; the open proceeds",
                        std::io::Error::from_raw_os_error(e.0)
                    );
                }
            }
        }
        *n += 1;
        BusyHold(self)
    }

    fn closed(&self) {
        let mut n = self.open.lock();
        *n = n.saturating_sub(1);
        if *n == 0 {
            if let Some(fd) = &self.fd {
                let _ = crate::sys::fs::ofd_setlk(fd.as_raw_fd(), libc::F_UNLCK);
            }
        }
    }
}

/// One counted handle of a [`BusyLock`]; given back by `closed` on release
/// of the handle (`keep`), or on drop when the open failed.
#[must_use]
struct BusyHold<'a>(&'a BusyLock);

impl BusyHold<'_> {
    /// The handle exists now: its release calls `closed`.
    fn keep(self) {
        std::mem::forget(self);
    }
}

impl Drop for BusyHold<'_> {
    fn drop(&mut self) {
        self.0.closed();
    }
}

struct OverlayInner {
    layers: Vec<OvlLayer>,
    inodes: InodeTable,
    nodes: NodeArena,
    root_id: NodeId,
    workdir_fd: RawFd,
    ino_passthrough: bool,
    overflow: OverflowIds,
    wd_counter: u64,
    can_mknod: bool,
    /// fsync copied-up files before they become visible (`config.fsync`).
    sync_copyup: bool,
}

struct DirHandle {
    entries: Vec<DirEntry>,
}

struct DirEntry {
    name: Vec<u8>,
    ino: u64,
    mode: u32,
    attr: Option<FileAttr>,
    node_id: Option<NodeId>,
}

impl OverlayFs {
    /// Wake the trash classifier (see [`TrashShared::notify`]), starting its
    /// thread at the first wake (see `classifier_started`).
    fn trash_wake(&self, recheck: bool) {
        if self.config.trash.is_some() && self.config.trash_max > 0 {
            self.classifier_started.call_once(|| {
                let shared = Arc::clone(&self.trash_shared);
                if let Err(e) = std::thread::Builder::new()
                    .name("trash-classify".into())
                    .spawn(move || trash_classifier(shared))
                {
                    error!(
                        "trash: starting the classifying thread failed ({}); entries stay precious (never evicted)",
                        e
                    );
                }
            });
        }
        self.trash_shared.notify(recheck);
    }

    pub fn new(
        config: OverlayConfig,
        layers: Vec<OvlLayer>,
        workdir_fd: RawFd,
        notifier: Arc<OnceLock<fuser::Notifier>>,
        busy: BusyLock,
    ) -> Self {
        let ino_passthrough = crate::layer::all_same_device(&layers);
        let overflow = OverflowIds::read();

        let mut nodes = NodeArena::new();
        let root = OvlNode::new(b"".to_vec(), 0, 0, 0, true);
        let root_id = nodes.insert(root);

        let mut inodes = InodeTable::new();
        inodes.set_same_device(ino_passthrough);
        let sync_copyup = config.fsync;
        let trash_shared = Arc::new(TrashShared::new(
            config.trash.clone(),
            config.mountpoint.clone(),
            config.git_refs.clone(),
            config
                .upperdir
                .iter()
                .cloned()
                .chain(
                    config
                        .lowerdir
                        .iter()
                        .flat_map(|l| crate::config::parse_lowerdir(l)),
                )
                .map(std::path::PathBuf::from)
                .collect(),
            config.git_dir.clone(),
        ));

        OverlayFs {
            config,
            inner: RwLock::new(OverlayInner {
                layers,
                inodes,
                nodes,
                root_id,
                workdir_fd,
                ino_passthrough,
                overflow,
                wd_counter: first_free_wd_number(workdir_fd),
                can_mknod: std::env::var("FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT").is_err(),
                sync_copyup,
            }),
            open_files: RwLock::new(FxHashMap::default()),
            next_fh: AtomicU64::new(1),
            open_dirs: RwLock::new(FxHashMap::default()),
            next_dh: AtomicU64::new(1),
            inode_backings: RwLock::new(FxHashMap::default()),
            trash_shared,
            classifier_started: std::sync::Once::new(),
            fh_to_ino: RwLock::new(FxHashMap::default()),
            passthrough_enabled: AtomicBool::new(false),
            notifier,
            busy,
        }
    }

    fn timeout(&self) -> Duration {
        Duration::from_secs_f64(self.config.timeout)
    }

    /// Allocate a file handle and store the fd.
    fn alloc_fh(&self, fd: OwnedFd, busy: BusyHold<'_>) -> u64 {
        let fh = self.next_fh.fetch_add(1, Ordering::Relaxed);
        busy.keep();
        self.open_files.write().insert(fh, Arc::new(fd));
        fh
    }

    /// Allocate a directory handle and store it.
    fn alloc_dh(&self, handle: DirHandle, busy: BusyHold<'_>) -> u64 {
        let dh = self.next_dh.fetch_add(1, Ordering::Relaxed);
        busy.keep();
        self.open_dirs.write().insert(dh, Arc::new(handle));
        dh
    }

    /// Get a clone of an open file's Arc<OwnedFd>.
    fn get_file(&self, fh: u64) -> Option<Arc<OwnedFd>> {
        self.open_files.read().get(&fh).cloned()
    }

    /// Try to open a file with FUSE passthrough; fall back to normal open.
    /// Reuses BackingId for the same FUSE inode (kernel requires same backing
    /// for concurrent opens of the same inode).
    /// `may_passthrough` must be false when a copy-up could still replace the
    /// file behind `ino`, see [`OverlayInner::may_passthrough`].
    fn reply_open_maybe_passthrough(
        &self,
        ino: u64,
        fd: OwnedFd,
        may_passthrough: bool,
        busy: BusyHold<'_>,
        reply: ReplyOpen,
    ) {
        let mut fuse_flags = FopenFlags::empty();
        if self.config.timeout > 0.0 {
            fuse_flags |= FopenFlags::FOPEN_KEEP_CACHE;
        }

        // With max_upper_bytes every data write must reach write() to be
        // metered; a passthrough fd would write the upper behind its back.
        if may_passthrough
            && !crate::quota::active()
            && self.passthrough_enabled.load(Ordering::Relaxed)
        {
            // Check if we already have a BackingId for this inode (concurrent open).
            // Use a single write lock to avoid TOCTOU race with concurrent release().
            {
                let mut backings = self.inode_backings.write();
                if let Some((backing_id, count)) = backings.get_mut(&ino) {
                    let fh = self.next_fh.fetch_add(1, Ordering::Relaxed);
                    let backing_id = Arc::clone(backing_id);
                    *count += 1;
                    drop(backings);
                    busy.keep();
                    self.open_files.write().insert(fh, Arc::new(fd));
                    self.fh_to_ino.write().insert(fh, ino);
                    debug!("open: reusing passthrough for fh={}, ino={}", fh, ino);
                    // FOPEN_KEEP_CACHE is incompatible with passthrough
                    reply.opened_passthrough(FileHandle(fh), FopenFlags::empty(), &backing_id);
                    return;
                }
            }

            // Create a new BackingId for this inode.
            match reply.open_backing(&fd) {
                Ok(backing_id) => {
                    let fh = self.next_fh.fetch_add(1, Ordering::Relaxed);
                    let backing_id = Arc::new(backing_id);

                    // Re-check under lock: another thread may have inserted a
                    // backing for this inode between our check above and now.
                    let mut backings = self.inode_backings.write();
                    if let Some((existing_id, count)) = backings.get_mut(&ino) {
                        // Another thread won the race — reuse its backing and
                        // discard the one we just created (it drops on scope exit).
                        let existing_id = Arc::clone(existing_id);
                        *count += 1;
                        drop(backings);
                        busy.keep();
                        self.open_files.write().insert(fh, Arc::new(fd));
                        self.fh_to_ino.write().insert(fh, ino);
                        debug!(
                            "open: race resolved, reusing passthrough for fh={}, ino={}",
                            fh, ino
                        );
                        reply.opened_passthrough(FileHandle(fh), FopenFlags::empty(), &existing_id);
                    } else {
                        backings.insert(ino, (Arc::clone(&backing_id), 1));
                        drop(backings);
                        busy.keep();
                        self.open_files.write().insert(fh, Arc::new(fd));
                        self.fh_to_ino.write().insert(fh, ino);
                        debug!("open: using passthrough for fh={}, ino={}", fh, ino);
                        reply.opened_passthrough(FileHandle(fh), FopenFlags::empty(), &backing_id);
                    }
                    return;
                }
                Err(e) => {
                    // Passthrough not supported at runtime, disable for future opens
                    info!("passthrough disabled at runtime: {}", e);
                    self.passthrough_enabled.store(false, Ordering::Relaxed);
                    node::STAT_PASSTHROUGH.store(false, Ordering::Relaxed);
                }
            }
        }

        let fh = self.alloc_fh(fd, busy);
        reply.opened(FileHandle(fh), fuse_flags);
    }

    /// The size of the upper-layer file behind NODE_ID (0 when it has none).
    fn upper_size(&self, inner: &OverlayInner, node_id: NodeId) -> u64 {
        let Some(upperdir) = self.config.upperdir.as_deref() else {
            return 0;
        };
        let path = inner.node_path(node_id);
        let rel = trim_rel(&path);
        std::fs::symlink_metadata(std::path::Path::new(upperdir).join(OsStr::from_bytes(rel)))
            .map(|m| m.len())
            .unwrap_or(0)
    }

    fn upper_file(&self, inner: &OverlayInner, node_id: NodeId) -> bool {
        self.config.trash.is_some()
            && inner.upper_layer().is_some()
            && inner
                .nodes
                .get(&node_id)
                .is_some_and(|n| n.layer_idx == 0 && !n.is_dir())
    }

    /// What keeping the upper-layer file behind NODE_ID takes (an lstat;
    /// no data is read): Ok(None) when there is nothing to keep. COPY: the
    /// file is about to be truncated in place, so its content is copied.
    /// The caller holds the inode lock and decided with upper_file.
    fn trash_plan(
        &self,
        inner: &OverlayInner,
        node_id: NodeId,
        copy: bool,
    ) -> Result<Option<KeepPlan>, i32> {
        let (Some(_), Some(upperdir)) = (
            self.config.trash.as_deref(),
            self.config.upperdir.as_deref(),
        ) else {
            return Ok(None);
        };
        if inner.nodes.get(&node_id).is_none() {
            return Ok(None);
        }
        let path = inner.node_path(node_id);
        let rel = trim_rel(&path).to_vec();
        if rel.is_empty() || rel == b"." {
            return Ok(None);
        }
        // trash_exclude: nothing is kept, so nothing is classified or
        // refused for the trash bound (every caller stages only a plan).
        if self
            .config
            .trash_exclude
            .iter()
            .any(|p| rel.starts_with(p) && (rel.len() == p.len() || rel[p.len()] == b'/'))
        {
            return Ok(None);
        }
        let src = std::path::Path::new(upperdir).join(OsStr::from_bytes(&rel));
        let meta = std::fs::symlink_metadata(&src).map_err(|e| {
            warn!(
                "trash: lstat of {} failed ({}); the operation is refused",
                src.display(),
                e
            );
            e.raw_os_error().unwrap_or(libc::EIO)
        })?;
        use std::os::unix::fs::MetadataExt;
        let ft = meta.file_type();
        // A file with one link is kept by a hard link (no copy, same bytes).
        // A regular file with more links is copied: another name could still
        // change or empty the kept version. A symlink with more links is
        // recreated (readlink + symlink), never copied through: its target
        // may be anything. Other files with more links (FIFO, socket,
        // device) hold no data: a hard link keeps them exactly, and nothing
        // is ever opened (opening a FIFO blocks until a writer comes).
        let kind = if copy {
            if !ft.is_file() {
                return Ok(None);
            }
            KeepKind::Copy
        } else if meta.nlink() > 1 && ft.is_file() {
            KeepKind::Copy
        } else if meta.nlink() > 1 && ft.is_symlink() {
            KeepKind::Symlink
        } else {
            KeepKind::Link
        };
        Ok(Some(KeepPlan {
            src,
            rel,
            kind,
            size: meta.len(),
            ident: (
                meta.dev(),
                meta.ino(),
                meta.size(),
                meta.mtime(),
                meta.mtime_nsec(),
            ),
        }))
    }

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
    fn trash_stage(&self, plan: KeepPlan, may_wait: bool) -> Result<Staged, i32> {
        if may_wait {
            self.trash_wait_fit(plan.size);
        }
        let Some(trash) = self.config.trash.as_deref() else {
            return Ok(Staged { plan, stamp: None });
        };
        let stamp = self.trash_new_stamp(trash);
        {
            let mut guard = self.trash_shared.entries.lock();
            let entries = guard.get_or_insert_with(|| trash_load(trash));
            trash_consume_expired(trash, entries);
            let max = self.config.trash_max;
            if max > 0 {
                let kept = TrashHolding::of(entries);
                let fits =
                    |k: &TrashHolding| k.fixed_bytes() + plan.size <= max || k.fixed_count() == 0;
                let entries = guard.get_or_insert_with(|| trash_load(trash));
                // Evict only when the new entry then fits: evicting for a
                // removal that is refused anyway would lose recoverable
                // deleted files for nothing (evict-on-fit).
                if !fits(&kept)
                    && !(trash_fits_after_eviction(entries, plan.size, max) && kept.in_git.0 > 0)
                {
                    let pending = if kept.unclassified.0 > 0 && kept.precious.1 + plan.size <= max {
                        format!(
                            "; {} trash entries pending classification after waiting up to {} s (classify_wait); retry",
                            kept.unclassified.0,
                            if may_wait {
                                self.config.classify_wait
                            } else {
                                0.0
                            }
                        )
                    } else {
                        String::new()
                    };
                    warn!(
                        "trash: full: keeping {} ({} bytes) needs {} bytes more than trash_max={} allows; the trash holds {} precious entries ({} bytes, content not in git) and {} not yet classified ({} bytes), which are never evicted, and {} whose content is in git ({} bytes); the removal is refused (ENOSPC){}",
                        String::from_utf8_lossy(&plan.rel),
                        plan.size,
                        kept.short_by(plan.size, max),
                        max,
                        kept.precious.0,
                        kept.precious.1,
                        kept.unclassified.0,
                        kept.unclassified.1,
                        kept.in_git.0,
                        kept.in_git.1,
                        pending
                    );
                    trash_log_refused(trash, &plan.rel, plan.size, max, &kept);
                    drop(guard);
                    // Content may have been committed since: check again.
                    self.trash_wake(true);
                    return Err(libc::ENOSPC);
                }
                trash_make_room(trash, entries, plan.size, max);
            }
            guard.get_or_insert_with(|| trash_load(trash)).insert(
                stamp.clone(),
                TrashEntry {
                    bytes: plan.size,
                    rel: plan.rel.clone(),
                    class: None,
                },
            );
        }
        let dir = std::path::Path::new(trash).join(&stamp);
        let dst = dir.join(OsStr::from_bytes(&plan.rel));
        let sync = self.config.fsync;
        let made = (|| -> std::io::Result<()> {
            if let Some(parent) = dst.parent() {
                std::fs::create_dir_all(parent)?;
            }
            match plan.kind {
                KeepKind::Link => std::fs::hard_link(&plan.src, &dst)?,
                KeepKind::Symlink => {
                    let target = std::fs::read_link(&plan.src)?;
                    std::os::unix::fs::symlink(target, &dst)?;
                }
                KeepKind::Copy => {
                    trash_copy_regular(&plan.src, &dst, plan.ident, sync)?;
                }
            }
            if sync {
                trash_sync_dirs(std::path::Path::new(trash), &dst)?;
            }
            Ok(())
        })();
        match made {
            Ok(()) => {
                // Classified in the background (removal and truncation alike).
                self.trash_wake(false);
                Ok(Staged {
                    plan,
                    stamp: Some(stamp),
                })
            }
            Err(e) => {
                let _ = std::fs::remove_dir_all(&dir);
                if let Some(entries) = self.trash_shared.entries.lock().as_mut() {
                    entries.remove(&stamp);
                }
                warn!(
                    "trash: keeping {} failed ({}); the operation is refused and the trash is left as it was",
                    String::from_utf8_lossy(&plan.rel),
                    e
                );
                Err(e.raw_os_error().unwrap_or(libc::EIO))
            }
        }
    }

    /// Before a removal or truncation that keeps SIZE bytes, with no inode
    /// lock held: when the entry fits only once entries not yet classified
    /// turn out to be in git, wait for the classifying thread (it runs git;
    /// this request never does) for at most classify_wait= seconds (default
    /// 10: a burst of removals of large committed files needed more than 3
    /// s once). Only a removal that would otherwise be refused waits. The
    /// classifier never goes through the mount (it reads the layers), so the
    /// directory lock the kernel holds for this request cannot stall it.
    fn trash_wait_fit(&self, size: u64) {
        let (Some(trash), max) = (self.config.trash.as_deref(), self.config.trash_max) else {
            return;
        };
        if max == 0 {
            return;
        }
        let deadline = std::time::Instant::now()
            + std::time::Duration::from_secs_f64(self.config.classify_wait);
        loop {
            {
                let mut guard = self.trash_shared.entries.lock();
                let entries = guard.get_or_insert_with(|| trash_load(trash));
                // Evict-on-fit here too: the wait loop only ever evicts when
                // the waiting removal then fits, so a removal that ends up
                // refused leaves every trash entry intact.
                let k0 = TrashHolding::of(entries);
                let fits0 = k0.fixed_bytes() + size <= max || k0.fixed_count() == 0;
                if !fits0 && k0.in_git.0 > 0 && trash_fits_after_eviction(entries, size, max) {
                    trash_make_room(trash, entries, size, max);
                }
                let k = TrashHolding::of(entries);
                let fits = k.fixed_bytes() + size <= max || k.fixed_count() == 0;
                if fits || k.unclassified.0 == 0 || k.precious.1 + size > max {
                    return;
                }
            }
            if std::time::Instant::now() >= deadline {
                return;
            }
            let mut rounds = self.trash_shared.rounds.lock();
            let seen = *rounds;
            self.trash_wake(false);
            while *rounds == seen && std::time::Instant::now() < deadline {
                self.trash_shared
                    .round_done
                    .wait_until(&mut rounds, deadline);
            }
        }
    }

    /// A staged entry whose operation did not happen: removed again.
    fn trash_discard(&self, staged: Staged) {
        if let (Some(trash), Some(stamp)) = (self.config.trash.as_deref(), staged.stamp) {
            let _ = std::fs::remove_dir_all(std::path::Path::new(trash).join(&stamp));
            if let Some(entries) = self.trash_shared.entries.lock().as_mut() {
                entries.remove(&stamp);
            }
        }
    }

    /// The next stamp <ns>-<seq>. The sequence orders the versions
    /// (undelete --version): it continues after the highest one kept, so a
    /// wall clock stepping backwards (the ns part) cannot reorder them,
    /// across remounts too.
    fn trash_new_stamp(&self, trash: &str) -> String {
        self.trash_shared
            .entries
            .lock()
            .get_or_insert_with(|| trash_load(trash));
        let ns = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        let seq = TRASH_SEQ.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        format!("{:020}-{}", ns, seq)
    }

    /// Keep the upper-layer file behind (PARENT, NAME) before an unlink or a
    /// rename over it, in two steps, so that no data is copied while the
    /// inode lock is held: (1) here, with no lock held, a file that must be
    /// copied is copied (its identity recorded); (2) trash_keep_locked, under
    /// the write lock of the operation, checks the identity and keeps
    /// anything else (a link) itself. Ok(None): nothing to copy.
    fn trash_prestage(&self, parent: u64, name: &[u8]) -> Result<Option<Staged>, i32> {
        if self.config.trash.is_none() {
            return Ok(None);
        }
        let plan = {
            let mut inner = self.inner.write();
            let Some(node_id) = inner.do_lookup_file(parent, Some(name), &self.config) else {
                return Ok(None);
            };
            if inner.is_whiteout_or_missing(&node_id) || !self.upper_file(&inner, node_id) {
                return Ok(None);
            }
            match self.trash_plan(&inner, node_id, false)? {
                Some(p) => p,
                None => return Ok(None),
            }
        };
        if plan.kind != KeepKind::Copy {
            // Kept under the write lock (a link): only make sure it fits,
            // waiting here, with no lock held, if it has to.
            self.trash_wait_fit(plan.size);
            return Ok(None);
        }
        self.trash_stage(plan, true).map(Some)
    }

    /// Step (2) of trash_prestage, under the operation's write lock: the
    /// entry for NODE_ID, ready to commit once the operation succeeded.
    /// Err(None): the file changed since PRE was copied (or now needs a
    /// copy): the caller drops the lock and starts again.
    fn trash_keep_locked(
        &self,
        inner: &OverlayInner,
        node_id: NodeId,
        pre: Option<Staged>,
    ) -> Result<Option<Staged>, Option<i32>> {
        let plan = match self.trash_plan(inner, node_id, false) {
            Ok(Some(p)) => p,
            Ok(None) => {
                if let Some(s) = pre {
                    self.trash_discard(s);
                }
                return Ok(None);
            }
            Err(e) => {
                if let Some(s) = pre {
                    self.trash_discard(s);
                }
                return Err(Some(e));
            }
        };
        if plan.kind == KeepKind::Copy {
            return match pre {
                Some(s) if s.plan.ident == plan.ident && s.plan.rel == plan.rel => Ok(Some(s)),
                other => {
                    if let Some(s) = other {
                        self.trash_discard(s);
                    }
                    Err(None)
                }
            };
        }
        if let Some(s) = pre {
            self.trash_discard(s);
        }
        self.trash_stage(plan, false).map(Some).map_err(Some)
    }

    /// Before a truncation of the caller's own (upper-only) file to
    /// NEW_SIZE (None: O_TRUNC): keep a copy of its content. The plan is
    /// taken under the read lock; the copy is made after it is dropped.
    /// The caller discards the returned entry when its truncation fails.
    fn trash_before_truncate(
        &self,
        ino: u64,
        new_size: Option<u64>,
    ) -> Result<Option<Staged>, i32> {
        if self.config.trash.is_none() {
            return Ok(None);
        }
        let plan = {
            let inner = self.inner.read();
            let Some(nid) = inner.lookup_node_id(ino) else {
                return Ok(None);
            };
            if !self.upper_file(&inner, nid) {
                return Ok(None);
            }
            let size = self.upper_size(&inner, nid);
            if size == 0 || new_size.is_some_and(|n| n >= size) {
                return Ok(None);
            }
            self.trash_plan(&inner, nid, true)?
        };
        match plan {
            Some(plan) => self.trash_stage(plan, true).map(Some),
            None => Ok(None),
        }
    }

    /// How the path NAME in directory PARENT (a FUSE inode) stands to the
    /// protect= patterns.
    fn protect_state(&self, parent: u64, name: &[u8]) -> ProtectState {
        if self.config.protect.is_empty() {
            return ProtectState::Free;
        }
        let mut path = if parent == 1 {
            Vec::new()
        } else {
            let inner = self.inner.read();
            match inner.lookup_node_id(parent) {
                Some(id) => inner.node_path(id),
                // An unknown parent: treat as protected rather than guess.
                None => return ProtectState::Protected,
            }
        };
        if !path.is_empty() && path != b"." {
            path.push(b'/');
        } else {
            path.clear();
        }
        path.extend_from_slice(name);
        protect_match(&self.config.protect, &path)
    }

    /// A protected entry: the path NAME in PARENT is protected (it or one of
    /// its ancestors matches a protect= pattern).
    fn protected_entry(&self, parent: u64, name: &[u8]) -> bool {
        self.protect_state(parent, name) == ProtectState::Protected
    }

    /// Whether a new entry NAME in PARENT is refused: a protected path, or
    /// (for a symlink, or a directory or symlink renamed there) a path on
    /// the way to a protected one.
    fn protected_new(&self, parent: u64, name: &[u8], dir_or_link: bool) -> bool {
        match self.protect_state(parent, name) {
            ProtectState::Protected => true,
            ProtectState::OnWay => dir_or_link,
            ProtectState::Free => false,
        }
    }

    /// Whether the entry NAME in PARENT is a directory or a symlink (an
    /// entry that cannot be found counts as one: refuse rather than guess).
    fn dir_or_link_entry(&self, parent: u64, name: &[u8]) -> bool {
        let mut inner = self.inner.write();
        let Some(id) = inner.do_lookup_file(parent, Some(name), &self.config) else {
            return true;
        };
        let Some(n) = inner.nodes.get(&id) else {
            return true;
        };
        if n.is_dir() {
            return true;
        }
        match n.mode & libc::S_IFMT {
            libc::S_IFLNK => true,
            0 => match self.upper_meta(&inner, id) {
                Some(m) => m.file_type().is_symlink() || m.is_dir(),
                None => {
                    let (layer, path) = (n.layer_idx, inner.node_path(id));
                    match inner.layers.get(layer) {
                        Some(l) => l
                            .ds
                            .statat(trim_rel(&path), libc::AT_SYMLINK_NOFOLLOW, libc::STATX_TYPE)
                            .map(|st| {
                                let t = st.st_mode & libc::S_IFMT;
                                t == libc::S_IFLNK || t == libc::S_IFDIR
                            })
                            .unwrap_or(true),
                        None => true,
                    }
                }
            },
            _ => false,
        }
    }

    /// Whether inode INO is a protected entry, by identity (the overlay
    /// inode of a protected name directly below the root), so a hard link
    /// to it cannot be used to change it.
    fn protected_inode(&self, ino: u64) -> bool {
        if self.config.protect.is_empty() {
            return false;
        }
        let mut inner = self.inner.write();
        let Some(node_id) = inner.lookup_node_id(ino) else {
            return false;
        };
        // By path: the node or one of its ancestors matches a pattern.
        let path = inner.node_path(node_id);
        if path != b"." && protect_match(&self.config.protect, &path) == ProtectState::Protected {
            return true;
        }
        let Some(target) = inner
            .nodes
            .get(&node_id)
            .map(|n| (n.tmp_ino, n.tmp_dev, n.layer_idx))
        else {
            return false;
        };
        // By the file underneath (inode and device on its layer), so a hard
        // link to a protected entry, made through the mount or beside it in
        // the upper layer, is the protected entry too.
        for name in &self.config.protect {
            if name.contains(&b'/') || name.as_slice() == b"*" || name.as_slice() == b"**" {
                continue;
            }
            if let Some(pid) = inner.do_lookup_file(1, Some(name), &self.config) {
                if let Some(p) = inner.nodes.get(&pid) {
                    if !p.hidden && (p.tmp_ino, p.tmp_dev, p.layer_idx) == target {
                        return true;
                    }
                }
            }
        }
        false
    }

    /// With protect set: a name in the overlay's own whiteout namespace
    /// (`.wh.*`) cannot be created or renamed to anywhere through the mount;
    /// such a file would hide entries of the layers below after a remount.
    fn whiteout_name(&self, name: &[u8]) -> bool {
        !self.config.protect.is_empty() && name.starts_with(b".wh.")
    }

    /// The upper-layer file's lstat behind NODE_ID (None: not on the upper).
    fn upper_meta(&self, inner: &OverlayInner, node_id: NodeId) -> Option<std::fs::Metadata> {
        let upperdir = self.config.upperdir.as_deref()?;
        if inner.nodes.get(&node_id)?.layer_idx != 0 || inner.upper_layer().is_none() {
            return None;
        }
        let path = inner.node_path(node_id);
        std::fs::symlink_metadata(
            std::path::Path::new(upperdir).join(OsStr::from_bytes(trim_rel(&path))),
        )
        .ok()
    }

    /// The max_upper_bytes charge the removal of the upper file behind
    /// NODE_ID gives back: its whole charge when this is its last link in
    /// the upper (a link the trash makes is the trash's, not counted by
    /// max_upper_bytes), else nothing. Called before the trash links it.
    fn removal_release(&self, inner: &OverlayInner, node_id: NodeId) -> u64 {
        if !crate::quota::active() {
            return 0;
        }
        use std::os::unix::fs::MetadataExt;
        match self.upper_meta(inner, node_id) {
            Some(m) if m.is_dir() || m.nlink() <= 1 => crate::quota::meta_charge(&m),
            _ => 0,
        }
    }

    fn do_rm(&self, parent: u64, name: &[u8], is_dir: bool, reply: ReplyEmpty) {
        // A file the trash must copy is copied first, with no lock held
        // (trash_prestage); the removal then checks it is still that file,
        // and starts again when it is not.
        let mut outcome = Err(libc::EAGAIN);
        for _ in 0..8 {
            let pre = if is_dir {
                None
            } else {
                match self.trash_prestage(parent, name) {
                    Ok(p) => p,
                    Err(e) => {
                        outcome = Err(e);
                        break;
                    }
                }
            };
            match self.do_rm_locked(parent, name, is_dir, pre) {
                Some(r) => {
                    outcome = r;
                    break;
                }
                None => continue,
            }
        }
        let inval_fuse_ino = match outcome {
            Ok(i) => i,
            Err(e) => {
                if e == libc::EAGAIN {
                    warn!(
                        "rm {}: the file kept changing while the trash copied it; refused (EAGAIN)",
                        String::from_utf8_lossy(name)
                    );
                }
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        reply.ok();

        // Invalidate the kernel's cached inode attributes so that
        // surviving hardlink names get a fresh GETATTR on next access.
        // Without this, the kernel VFS may reject linkat() with ENOENT
        // after unlinking one name of a hardlink pair.
        if let Some(fuse_ino) = inval_fuse_ino
            && let Some(notifier) = self.notifier.get()
        {
            let _ = notifier.inval_inode(INodeNo(fuse_ino), 0, 0);
        }
        self.trash_wake(false);
    }

    /// do_rm under the write lock. None: the file changed since PRE was
    /// copied; start again. Some(Ok(ino)): removed (ino: a FUSE inode whose
    /// other names survive, to invalidate).
    fn do_rm_locked(
        &self,
        parent: u64,
        name: &[u8],
        is_dir: bool,
        pre: Option<Staged>,
    ) -> Option<Result<Option<u64>, i32>> {
        let mut inner = self.inner.write();
        let discard = |pre: Option<Staged>| {
            if let Some(s) = pre {
                self.trash_discard(s);
            }
        };

        let node_id = match inner.do_lookup_file(parent, Some(name), &self.config) {
            Some(id) => id,
            None => {
                discard(pre);
                return Some(Err(libc::ENOENT));
            }
        };
        if inner.is_whiteout_or_missing(&node_id) {
            discard(pre);
            return Some(Err(libc::ENOENT));
        }

        if is_dir {
            inner.reload_dir(node_id, &self.config);
            let empty = inner
                .nodes
                .get(&node_id)
                .and_then(|n| n.children())
                .map(|ch| {
                    ch.values()
                        .all(|cid| inner.nodes.get(cid).map(|c| c.hidden).unwrap_or(true))
                })
                .unwrap_or(true);
            if !empty {
                discard(pre);
                return Some(Err(libc::ENOTEMPTY));
            }
        }

        // Decided before the copy-up below: only a file the upper layer
        // already held is the caller's own (an unchanged lower file is
        // committed content, restored by git, not trash).
        let keep = self.upper_file(&inner, node_id);
        if let Err(e) = inner.get_node_up(node_id) {
            discard(pre);
            return Some(Err(e.0));
        }

        let pnode_id = match inner.do_lookup_file(parent, None, &self.config) {
            Some(id) => id,
            None => {
                discard(pre);
                return Some(Err(libc::ENOENT));
            }
        };
        if let Err(e) = inner.get_node_up(pnode_id) {
            discard(pre);
            return Some(Err(e.0));
        }

        let release = self.removal_release(&inner, node_id);
        let staged = if keep {
            match self.trash_keep_locked(&inner, node_id, pre) {
                Ok(s) => s,
                Err(None) => return None,
                Err(Some(e)) => return Some(Err(e)),
            }
        } else {
            discard(pre);
            None
        };
        if let Err(e) = inner.hide_node(node_id, true) {
            discard(staged);
            return Some(Err(e.0));
        }
        crate::quota::release(release);

        // Remove from parent's children, clean up inode table, and drop from arena.
        // If other hardlink names still reference the same inode, remember the
        // FUSE inode number so we can invalidate it after replying.
        let mut inval_fuse_ino: Option<u64> = None;
        if let Some(removed_id) = inner
            .nodes
            .get_mut(&pnode_id)
            .and_then(|p| p.remove_child(name))
        {
            if let Some(node) = inner.nodes.get(&removed_id) {
                let key = InodeKey {
                    ino: node.tmp_ino,
                    dev: node.tmp_dev,
                };
                // Check if surviving hardlinks exist before removing this node.
                if let Some(fuse_ino) = inner.inodes.key_to_fuse_ino(&key) {
                    let surviving = inner
                        .inodes
                        .get_by_key(&key)
                        .map(|oi| {
                            oi.nodes
                                .iter()
                                .any(|id| *id != removed_id && inner.nodes.contains_key(id))
                        })
                        .unwrap_or(false);
                    if surviving {
                        inval_fuse_ino = Some(fuse_ino);
                    }
                }
                inner.inodes.remove_node_id(&key, removed_id);
            }
            inner.nodes.remove(&removed_id);
        }

        Some(Ok(inval_fuse_ino))
    }
}

// ---- Helper functions ----

/// Convert a libc::stat to fuser::FileAttr.
fn stat_to_attr(st: &libc::stat) -> FileAttr {
    let kind = mode_to_filetype(st.st_mode);
    FileAttr {
        ino: INodeNo(st.st_ino as u64),
        size: st.st_size as u64,
        blocks: st.st_blocks as u64,
        atime: UNIX_EPOCH + Duration::new(st.st_atime as u64, st.st_atime_nsec as u32),
        mtime: UNIX_EPOCH + Duration::new(st.st_mtime as u64, st.st_mtime_nsec as u32),
        ctime: UNIX_EPOCH + Duration::new(st.st_ctime as u64, st.st_ctime_nsec as u32),
        crtime: UNIX_EPOCH,
        kind,
        perm: (st.st_mode & 0o7777) as u16,
        nlink: st.st_nlink as u32,
        uid: st.st_uid,
        gid: st.st_gid,
        rdev: st.st_rdev as u32,
        blksize: st.st_blksize as u32,
        flags: 0,
    }
}

fn mode_to_filetype(mode: u32) -> FileType {
    match mode & libc::S_IFMT {
        libc::S_IFDIR => FileType::Directory,
        libc::S_IFREG => FileType::RegularFile,
        libc::S_IFLNK => FileType::Symlink,
        libc::S_IFBLK => FileType::BlockDevice,
        libc::S_IFCHR => FileType::CharDevice,
        libc::S_IFIFO => FileType::NamedPipe,
        libc::S_IFSOCK => FileType::Socket,
        _ => FileType::RegularFile,
    }
}

impl OverlayInner {
    /// Compute the overlay-relative path for a node.
    fn node_path(&self, id: NodeId) -> Vec<u8> {
        node::compute_path(&self.nodes, id)
    }

    /// Get a node by id, returning ENOENT on missing.
    fn node(&self, id: &NodeId) -> FsResult<&OvlNode> {
        self.nodes.get(id).ok_or(FsError(libc::ENOENT))
    }

    /// Returns true if the node is missing from the arena.
    fn is_whiteout_or_missing(&self, id: &NodeId) -> bool {
        !self.nodes.contains_key(id)
    }

    /// Get a layer by index, returning ENOENT on out-of-bounds.
    fn layer(&self, idx: usize) -> FsResult<&OvlLayer> {
        self.layers.get(idx).ok_or(FsError(libc::ENOENT))
    }

    /// Get a node and its associated layer, returning ENOENT if either is missing.
    fn node_and_layer(&self, id: NodeId) -> FsResult<(&OvlNode, &OvlLayer)> {
        let node = self.node(&id)?;
        let layer = self.layer(node.layer_idx)?;
        Ok((node, layer))
    }

    /// Get the upper (writable) layer, returning EROFS if not available.
    fn upper(&self) -> FsResult<&OvlLayer> {
        self.upper_layer().ok_or(FsError(libc::EROFS))
    }

    /// Resolve the parent directory for a file creation operation.
    /// Looks up the parent, copies it up if needed, and returns
    /// (pnode_id, pnode_path, upper_fd, child_path).
    fn prepare_create_parent(
        &mut self,
        parent_ino: u64,
        name: &[u8],
        config: &OverlayConfig,
    ) -> FsResult<(NodeId, Vec<u8>, RawFd, Vec<u8>)> {
        let pnode_id = self
            .do_lookup_file(parent_ino, None, config)
            .ok_or(FsError(libc::ENOENT))?;
        self.get_node_up(pnode_id)?;
        let pnode_path = self.node_path(pnode_id);
        let upper_fd = self.layers[0].ds.root_fd();
        let child_path = OverlayInner::child_path(&pnode_path, name);
        Ok((pnode_id, pnode_path, upper_fd, child_path))
    }

    /// Stat a newly created child on the upper layer and register it in the
    /// overlay tree.  Returns `(fuse_ino, attr)` on success.
    fn stat_and_register_child(
        &mut self,
        pnode_id: NodeId,
        name: &[u8],
        child_path: &[u8],
        config: &OverlayConfig,
    ) -> FsResult<(u64, FileAttr)> {
        let mut st = self.layers[0].ds.statat(
            child_path,
            libc::AT_SYMLINK_NOFOLLOW,
            libc::STATX_BASIC_STATS,
        )?;
        let is_dir = (st.st_mode & libc::S_IFMT) == libc::S_IFDIR;
        match self.create_and_register_child(pnode_id, name, &st, is_dir) {
            Some((_child_id, fuse_ino)) => {
                self.present_ids(&mut st, config);
                let mut attr = stat_to_attr(&st);
                attr.ino = INodeNo(fuse_ino);
                Ok((fuse_ino, attr))
            }
            None => Err(FsError(libc::ENOMEM)),
        }
    }

    /// Translate the owner of an upper/lower-layer stat to what the mount
    /// presents (uid/gid mappings, squash_to_root, squash_to_uid/gid).
    /// Every reply carrying attributes goes through here: a creation reply
    /// that skipped it showed the daemon's own uid under squash, and the
    /// kernel (default_permissions) refused chmod with EPERM until a remount.
    fn present_ids(&self, st: &mut libc::stat, config: &OverlayConfig) {
        st.st_uid = mapping::find_mapping(
            st.st_uid,
            &config.uid_mappings,
            true,
            config.squash_to_root,
            config.squash_to_uid,
            self.overflow.uid,
        );
        st.st_gid = mapping::find_mapping(
            st.st_gid,
            &config.gid_mappings,
            true,
            config.squash_to_root,
            config.squash_to_gid,
            self.overflow.gid,
        );
    }

    /// Map a FUSE-provided UID to host UID for writing to disk.
    fn map_uid(&self, id: u32, config: &OverlayConfig) -> u32 {
        mapping::find_mapping(
            id,
            &config.uid_mappings,
            false,
            config.squash_to_root,
            config.squash_to_uid,
            self.overflow.uid,
        )
    }

    /// Map a FUSE-provided GID to host GID for writing to disk.
    fn map_gid(&self, id: u32, config: &OverlayConfig) -> u32 {
        mapping::find_mapping(
            id,
            &config.gid_mappings,
            false,
            config.squash_to_root,
            config.squash_to_gid,
            self.overflow.gid,
        )
    }

    /// The parent's default ACL (system.posix_acl_default xattr bytes), if
    /// it has one and ACLs are on.
    fn parent_default_acl(&self, parent_id: NodeId, config: &OverlayConfig) -> Option<Vec<u8>> {
        if config.noacl {
            return None;
        }
        let parent_path = self.node_path(parent_id);
        let layer = self.layers.get(self.nodes.get(&parent_id)?.layer_idx)?;
        let mut buf = vec![0u8; 4096];
        match layer.ds.getxattr(&parent_path, ACL_DEFAULT_XATTR, &mut buf) {
            Ok(n) if n > 0 => {
                buf.truncate(n);
                Some(buf)
            }
            _ => None,
        }
    }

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
    fn init_created_object(
        &self,
        parent_id: NodeId,
        fd: RawFd,
        mode: u32,
        umask: u32,
        is_dir: bool,
        config: &OverlayConfig,
    ) -> FsResult<()> {
        let default = match self.parent_default_acl(parent_id, config) {
            None => return crate::sys::fs::fchmod(fd, mode & !umask & 0o7777),
            Some(d) => d,
        };
        match acl_create_masq(&default, mode & 0o7777) {
            Some((access, new_mode, extended)) => {
                crate::sys::fs::fchmod(fd, new_mode)?;
                if extended {
                    crate::sys::xattr::fsetxattr(fd, ACL_ACCESS_XATTR, &access, 0)?;
                }
            }
            // An unparsable default ACL: the mode the kernel would give
            // without one, and no ACL rather than a guessed one.
            None => crate::sys::fs::fchmod(fd, mode & !umask & 0o7777)?,
        }
        if is_dir {
            crate::sys::xattr::fsetxattr(fd, ACL_DEFAULT_XATTR, &default, 0)?;
        }
        Ok(())
    }

    /// Insert a child node into the arena and register it under the parent.
    /// Avoids the `unwrap()` pattern on re-reading child name / parent from the arena.
    fn insert_child_node(&mut self, parent_id: NodeId, child: OvlNode) -> NodeId {
        let name = child.name.clone();
        let child_id = self.nodes.insert(child);
        if let Some(parent) = self.nodes.get_mut(&parent_id) {
            parent.insert_child(name, child_id);
        }
        child_id
    }

    /// Build a child path from parent path and child name.
    fn child_path(parent_path: &[u8], name: &[u8]) -> Vec<u8> {
        if parent_path == b"." {
            name.to_vec()
        } else {
            let mut path = parent_path.to_vec();
            path.push(b'/');
            path.extend_from_slice(name);
            path
        }
    }

    /// Check if an entry is whiteout via .wh.<name> file on a given layer.
    fn is_wh_file(&self, layer_idx: usize, parent_path: &[u8], name: &[u8]) -> bool {
        let mut wh_path = if parent_path == b"." {
            b".wh.".to_vec()
        } else {
            let mut p = parent_path.to_vec();
            p.extend_from_slice(b"/.wh.");
            p
        };
        wh_path.extend_from_slice(name);
        matches!(self.layers[layer_idx].ds.file_exists(&wh_path), Ok(true))
    }

    /// Check if a name is a .wh. prefix whiteout entry (e.g. ".wh.foo" whiteouts "foo").
    /// Returns the whited-out name, or None if not a whiteout prefix.
    fn wh_prefix_name(name: &[u8]) -> Option<&[u8]> {
        if name.starts_with(b".wh.") && name != xattr::OPAQUE_WHITEOUT.as_bytes() {
            Some(&name[4..])
        } else {
            None
        }
    }

    /// Check if a stat result represents a char device (0,0) whiteout.
    fn is_chardev_whiteout(st: &libc::stat) -> bool {
        (st.st_mode & libc::S_IFMT) == libc::S_IFCHR
            && libc::major(st.st_rdev) == 0
            && libc::minor(st.st_rdev) == 0
    }

    /// Look up a node by FUSE inode number. Returns the NodeId.
    fn lookup_node_id(&self, ino: u64) -> Option<NodeId> {
        if ino == u64::from(INodeNo::ROOT) {
            return Some(self.root_id);
        }
        // Pick the lowest live NodeId (skip removed hardlink nodes).  Using the
        // minimum rather than the hash-set iteration order makes resolution
        // deterministic when several nodes share one inode (upper hardlinks).
        let ovl_ino = self.inodes.fuse_to_ino(ino)?;
        ovl_ino
            .nodes
            .iter()
            .copied()
            .filter(|id| self.nodes.contains_key(id))
            .min_by_key(|id| id.0)
    }

    /// Stat a node using a pre-computed path.
    fn do_stat_with_path(&self, node: &OvlNode, fd: RawFd, path: &[u8]) -> FsResult<libc::stat> {
        let layer = self.layer(node.layer_idx)?;
        if fd >= 0 {
            return layer.ds.fstat(fd, path, sstatx::STATX_BASIC_STATS);
        }
        if node.hidden {
            // hidden_path is always a counter string (valid UTF-8)
            let hp = node.hidden_path.as_deref().unwrap_or("");
            let c_path = crate::error::cstr(hp)?;
            return crate::sys::fs::fstatat(node.hidden_dirfd, &c_path, libc::AT_SYMLINK_NOFOLLOW);
        }
        layer
            .ds
            .statat(path, libc::AT_SYMLINK_NOFOLLOW, sstatx::STATX_BASIC_STATS)
    }

    /// Get the inode number for a node with a pre-computed path.
    /// Avoids redundant path computation when the caller already has the path.
    fn get_st_ino_with_path(&self, node: &OvlNode, path: &[u8], config: &OverlayConfig) -> u64 {
        let ino = if config.nfs_filehandles != 0 {
            let layer = match self.layer(node.layer_idx) {
                Ok(l) => l,
                Err(_) => return node.tmp_ino,
            };
            let fh = layer.ds.get_nfs_filehandle(path);
            if fh != 0 { fh } else { node.tmp_ino }
        } else {
            node.tmp_ino
        };
        let ino = crate::node::compute_fuse_ino(ino, node.tmp_dev, self.ino_passthrough);
        if config.ino_t_32 {
            ino as u32 as u64
        } else {
            ino
        }
    }

    fn get_fs_namemax(&self) -> usize {
        if self.layers.is_empty() {
            return 251;
        }
        let fd = self.layers[0].root_fd();
        match crate::sys::fs::fstatvfs(fd) {
            Ok(svfs) => {
                let namemax = svfs.f_namemax as usize;
                // Reserve space for ".wh." whiteout prefix (4 chars)
                if namemax > 4 { namemax - 4 } else { namemax }
            }
            Err(_) => 251,
        }
    }

    /// Full stat with UID/GID mapping and nlink computation, using a pre-computed path.
    fn rpl_stat_with_path(
        &self,
        node_id: NodeId,
        fd: RawFd,
        config: &OverlayConfig,
        path: &[u8],
    ) -> FsResult<libc::stat> {
        let node = self.nodes.get(&node_id).ok_or(FsError(libc::ENOENT))?;
        let mut st = self.do_stat_with_path(node, fd, path)?;
        let (real_ino, real_dev) = (st.st_ino as u64, st.st_dev as u64);

        // Apply stat override from xattr (must be before UID/GID mapping)
        let layer = self.layer(node.layer_idx)?;
        if layer.stat_override_mode() != StatOverrideMode::None {
            let _ = override_mode(layer, fd, path, &mut st);
        }

        self.present_ids(&mut st, config);

        st.st_ino = self.get_st_ino_with_path(node, path, config) as _;

        // Compute nlink
        if node.is_loaded() && node.n_links > 0 {
            st.st_nlink = node.n_links as _;
        } else if node.is_dir() {
            if config.static_nlink {
                st.st_nlink = 1;
            } else {
                let mut nlink: u64 = 2;
                if let Some(children) = node.children() {
                    for child_id in children.values() {
                        if let Some(child) = self.nodes.get(child_id)
                            && child.is_dir()
                        {
                            nlink += 1;
                        }
                    }
                }
                st.st_nlink = nlink as _;
            }
        } else {
            // Count hardlinks via inode table
            if node.tmp_ino != 0 {
                let key = InodeKey {
                    ino: node.tmp_ino,
                    dev: node.tmp_dev,
                };
                if let Some(ovl_ino) = self.inodes.get_by_key(&key) {
                    let count = ovl_ino
                        .nodes
                        .iter()
                        .filter(|id| self.nodes.contains_key(id))
                        .count();
                    if count > 0 {
                        st.st_nlink = count as _;
                    }
                }
            }
        }

        // private_lower_links: a regular file served from a lower layer is
        // reported as a file of its own (st_nlink 1, an st_ino derived from
        // its path), so files that share one inode across or within the
        // lower layers (a deduplicating store) look like a fresh checkout's:
        // cp -a, tar and rsync -H see no hard links between them. An upper
        // regular file reports its own upper inode (from this stat, never the
        // node's remembered lower inode, which after a copy-up is the store's
        // shared one): stable across remounts and link-count changes; it
        // changes once, at the copy-up.
        if config.private_lower_links && (st.st_mode & libc::S_IFMT) == libc::S_IFREG {
            if node.layer_idx != 0 {
                st.st_nlink = 1;
                st.st_ino = private_lower_ino(path) as _;
            } else {
                st.st_ino = private_upper_ino(real_ino, real_dev, self.ino_passthrough) as _;
            }
        }

        Ok(st)
    }

    /// Full stat with UID/GID mapping and nlink computation (computes path internally).
    fn rpl_stat(&self, node_id: NodeId, fd: RawFd, config: &OverlayConfig) -> FsResult<libc::stat> {
        let node = self.nodes.get(&node_id).ok_or(FsError(libc::ENOENT))?;
        let path = if node.hidden {
            node.hidden_path
                .as_deref()
                .unwrap_or("")
                .as_bytes()
                .to_vec()
        } else {
            self.node_path(node_id)
        };
        self.rpl_stat_with_path(node_id, fd, config, &path)
    }

    fn do_getattr(&self, node_id: NodeId, config: &OverlayConfig) -> Option<FileAttr> {
        match self.rpl_stat(node_id, -1, config) {
            Ok(st) => Some(stat_to_attr(&st)),
            Err(_) => None,
        }
    }

    fn ensure_root_loaded(&mut self, config: &OverlayConfig) {
        if self
            .nodes
            .get(&self.root_id)
            .map(|n| n.is_loaded())
            .unwrap_or(true)
        {
            return;
        }
        self.load_dir_entries(self.root_id, b".", config);
    }

    /// Resolve the inode of the lower directory an upper directory was
    /// copied up from, using the origin xattr stored on copy-up.
    /// Returns the (ino, dev) of the lowest layer where the origin is visible.
    fn lookup_origin(&self, path: &[u8], last_layer_stop: Option<usize>) -> Option<(u64, u64)> {
        // The parent does not merge any lower layer.
        if last_layer_stop == Some(0) {
            return None;
        }

        let mut buf = vec![0u8; libc::PATH_MAX as usize];
        let len = self.layers[0]
            .ds
            .getxattr(path, xattr::ORIGIN_XATTR, &mut buf)
            .ok()?;
        let origin = buf[..len].split(|&b| b == 0).next()?;
        if origin.is_empty() {
            return None;
        }

        // An opaque upper directory does not merge its origin; a lazy
        // lookup reports the upper inode for it, so do the same here.
        if self.is_opaque_dir_at(0, path) {
            return None;
        }

        let (origin_parent, origin_name) = match origin.iter().rposition(|&b| b == b'/') {
            Some(pos) => (&origin[..pos], &origin[pos + 1..]),
            None => (&b"."[..], origin),
        };

        // Walk the lower layers like a lookup does: stop at whiteouts,
        // non-directories and opaque directories, which hide the layers
        // below them.
        let mut found = None;
        for (layer_idx, layer) in self.layers.iter().enumerate().skip(1) {
            if self.is_wh_file(layer_idx, origin_parent, origin_name) {
                break;
            }
            match layer.ds.statat(
                origin,
                libc::AT_SYMLINK_NOFOLLOW,
                sstatx::STATX_TYPE | sstatx::STATX_INO,
            ) {
                Ok(st) if (st.st_mode & libc::S_IFMT) == libc::S_IFDIR => {
                    found = Some((st.st_ino as u64, st.st_dev as u64));
                    if self.is_opaque_dir_at(layer_idx, origin) {
                        break;
                    }
                }
                Ok(_) => break,
                Err(e) if e.0 == libc::ENOENT || e.0 == libc::ENOTDIR => {}
                Err(_) => break,
            }
            if last_layer_stop == Some(layer_idx) {
                break;
            }
        }
        found
    }

    /// Load directory entries from all layers into a node.
    fn load_dir_entries(&mut self, parent_id: NodeId, path: &[u8], config: &OverlayConfig) {
        self.load_dir_impl(parent_id, path, None, config);
    }

    /// Deepest layer a directory can pull entries from.  The synthetic root is
    /// present in every layer, so it always merges all of them; any other
    /// directory stops at the last layer it was actually found in, including
    /// layer 0 for upper-only or opaque directories.
    fn dir_last_layer(&self, node_id: NodeId) -> Option<usize> {
        if node_id == self.root_id {
            Some(self.layers.len().saturating_sub(1))
        } else {
            self.nodes.get(&node_id).map(|n| n.last_layer_idx)
        }
    }

    /// Whether `path` is an opaque directory on layer `layer_idx`.  Errors
    /// other than a missing path are logged and treated as not opaque.
    fn is_opaque_dir_at(&self, layer_idx: usize, path: &[u8]) -> bool {
        match whiteout::is_directory_opaque(self.layers[layer_idx].ds.as_ref(), path) {
            Ok(opaque) => opaque,
            Err(e) if e.0 == libc::ENOENT || e.0 == libc::ENOTDIR => false,
            Err(e) => {
                debug!(
                    "cannot check opaque state for {:?}: {}",
                    String::from_utf8_lossy(path),
                    e.0
                );
                false
            }
        }
    }

    /// Shared implementation for loading directory entries from all layers.
    /// `last_layer_stop`: if Some(idx), stop after processing that layer index.
    fn load_dir_impl(
        &mut self,
        parent_id: NodeId,
        path: &[u8],
        last_layer_stop: Option<usize>,
        config: &OverlayConfig,
    ) {
        let mut stop_lookup = false;

        for layer_idx in 0..self.layers.len() {
            if stop_lookup {
                break;
            }
            if last_layer_stop == Some(layer_idx) {
                stop_lookup = true;
            }

            let stat_result = self.layers[layer_idx].ds.statat(
                path,
                libc::AT_SYMLINK_NOFOLLOW,
                sstatx::STATX_TYPE,
            );
            match stat_result {
                Ok(st) => {
                    if (st.st_mode & libc::S_IFMT) != libc::S_IFDIR {
                        break;
                    }
                }
                Err(e) if e.0 == libc::ENOENT || e.0 == libc::ENOTDIR => continue,
                Err(_) => break,
            }

            let mut dir = match self.layers[layer_idx].ds.opendir(path) {
                Ok(d) => d,
                Err(_) => continue,
            };

            while let Some(entry) = dir.next_entry() {
                if entry.name == b"."
                    || entry.name == b".."
                    || entry.name == xattr::OPAQUE_WHITEOUT.as_bytes()
                {
                    continue;
                }

                // If already seen from a higher layer, update last_layer_idx
                if let Some(existing_id) = self
                    .nodes
                    .get(&parent_id)
                    .and_then(|p| p.get_child(&entry.name))
                {
                    // An opaque directory hides the same directory on the
                    // layers below it: keep last_layer_idx pointing to the
                    // layer where the opaque directory was found.
                    let seen_dir_layer = self
                        .nodes
                        .get(&existing_id)
                        .filter(|e| e.is_dir() && e.last_layer_idx < layer_idx)
                        .map(|e| e.last_layer_idx);
                    if let Some(seen_layer) = seen_dir_layer {
                        let child_path = Self::child_path(path, &entry.name);
                        if self.is_opaque_dir_at(seen_layer, &child_path) {
                            continue;
                        }
                    }
                    if let Some(existing) = self.nodes.get_mut(&existing_id) {
                        existing.last_layer_idx = layer_idx;
                    }
                    continue;
                }

                // If whited out by a higher layer, skip
                if self
                    .nodes
                    .get(&parent_id)
                    .map(|p| p.is_whiteout(&entry.name))
                    .unwrap_or(false)
                {
                    continue;
                }

                // Check for .wh.<name> file whiteout
                if self.is_wh_file(layer_idx, path, &entry.name) {
                    if let Some(parent) = self.nodes.get_mut(&parent_id) {
                        parent.insert_whiteout(entry.name);
                    }
                    continue;
                }

                // Check if entry itself is a .wh. prefix whiteout
                if let Some(whited_name) = Self::wh_prefix_name(&entry.name) {
                    // If the whited-out name already exists from a higher layer, skip
                    if self
                        .nodes
                        .get(&parent_id)
                        .and_then(|p| p.get_child(whited_name))
                        .is_some()
                    {
                        continue;
                    }
                    if let Some(parent) = self.nodes.get_mut(&parent_id) {
                        parent.insert_whiteout(whited_name.to_vec());
                    }
                    continue;
                }

                // Check for char device (0,0) whiteout
                if entry.dtype == libc::DT_CHR || entry.dtype == libc::DT_UNKNOWN {
                    let node_path = Self::child_path(path, &entry.name);
                    if let Ok(st) = self.layers[layer_idx].ds.statat(
                        &node_path,
                        libc::AT_SYMLINK_NOFOLLOW,
                        sstatx::STATX_TYPE,
                    ) && Self::is_chardev_whiteout(&st)
                    {
                        if let Some(parent) = self.nodes.get_mut(&parent_id) {
                            parent.insert_whiteout(entry.name);
                        }
                        continue;
                    }
                }

                // Normal entry
                let is_dir = entry.dtype == libc::DT_DIR;
                let node_path = Self::child_path(path, &entry.name);

                let (ino, dev, mode, nlink) = if config.fast_ino_check {
                    (entry.ino, 0, if is_dir { libc::S_IFDIR } else { 0 }, 1)
                } else {
                    match self.layers[layer_idx].ds.statat(
                        &node_path,
                        libc::AT_SYMLINK_NOFOLLOW,
                        sstatx::STATX_TYPE
                            | sstatx::STATX_MODE
                            | sstatx::STATX_NLINK
                            | sstatx::STATX_INO,
                    ) {
                        Ok(st) => (
                            st.st_ino as u64,
                            st.st_dev as u64,
                            st.st_mode,
                            st.st_nlink as u64,
                        ),
                        Err(_) => (entry.ino, 0, if is_dir { libc::S_IFDIR } else { 0 }, 1),
                    }
                };

                let actual_is_dir = (mode & libc::S_IFMT) == libc::S_IFDIR || is_dir;

                // A directory copied up from a lower layer keeps the inode
                // of its origin, as it had before the copy-up.
                let (ino, dev) = if !config.fast_ino_check
                    && actual_is_dir
                    && layer_idx == 0
                    && self.upper_layer().is_some()
                {
                    self.lookup_origin(&node_path, last_layer_stop)
                        .unwrap_or((ino, dev))
                } else {
                    (ino, dev)
                };

                let mut child = OvlNode::new(entry.name, layer_idx, ino, dev, actual_is_dir);
                child.mode = mode;
                child.tmp_nlink = nlink;
                child.last_layer_idx = layer_idx;
                child.parent = Some(parent_id);
                self.insert_child_node(parent_id, child);
            }

            if let Ok(true) =
                whiteout::is_directory_opaque(self.layers[layer_idx].ds.as_ref(), path)
            {
                stop_lookup = true;
            }
        }

        if let Some(n) = self.nodes.get_mut(&parent_id) {
            n.mark_loaded();
        }
    }

    /// Look up a file by parent inode and name.
    fn do_lookup_file(
        &mut self,
        parent_ino: u64,
        name: Option<&[u8]>,
        config: &OverlayConfig,
    ) -> Option<NodeId> {
        let parent_id = self.lookup_node_id(parent_ino)?;

        let name = match name {
            Some(n) => n,
            None => return Some(parent_id),
        };

        // Check children first
        if let Some(child_id) = self.nodes.get(&parent_id).and_then(|p| p.get_child(name)) {
            return Some(child_id);
        }

        // Check if name is whiteout (deleted by upper layer)
        if self
            .nodes
            .get(&parent_id)
            .map(|p| p.is_whiteout(name))
            .unwrap_or(false)
        {
            return None;
        }

        // If not loaded, do a lazy lookup
        let loaded = self
            .nodes
            .get(&parent_id)
            .map(|n| n.is_loaded())
            .unwrap_or(true);
        if !loaded {
            self.do_lazy_lookup(parent_id, name, config)
        } else {
            None
        }
    }

    /// Perform lazy lookup for a single entry across layers.
    fn do_lazy_lookup(
        &mut self,
        parent_id: NodeId,
        name: &[u8],
        _config: &OverlayConfig,
    ) -> Option<NodeId> {
        let parent_path = self.node_path(parent_id);
        let last_layer_idx = self.dir_last_layer(parent_id)?;
        let mut found_node: Option<OvlNode> = None;
        let mut stop_lookup = false;

        for layer_idx in 0..self.layers.len() {
            if stop_lookup {
                break;
            }
            if last_layer_idx == layer_idx {
                stop_lookup = true;
            }

            let path = Self::child_path(&parent_path, name);

            let stat_result = self.layers[layer_idx].ds.statat(
                &path,
                libc::AT_SYMLINK_NOFOLLOW,
                sstatx::STATX_TYPE | sstatx::STATX_MODE | sstatx::STATX_NLINK | sstatx::STATX_INO,
            );

            match stat_result {
                Err(e) if e.0 == libc::ENOENT || e.0 == libc::ENOTDIR || e.0 == libc::EACCES => {
                    if found_node.is_some() {
                        continue;
                    }
                    // Whiteout found: record in parent's whiteout set and stop
                    if self.is_wh_file(layer_idx, &parent_path, name) {
                        if let Some(parent) = self.nodes.get_mut(&parent_id) {
                            parent.insert_whiteout(name.to_vec());
                        }
                        return None;
                    }
                    continue;
                }
                Err(_) => return None,
                Ok(st) => {
                    if let Some(ref mut existing) = found_node {
                        existing.tmp_ino = st.st_ino as u64;
                        existing.tmp_dev = st.st_dev as u64;
                        existing.tmp_nlink = st.st_nlink as u64;
                        existing.last_layer_idx = layer_idx;
                        // An opaque directory hides the layers below it.
                        if existing.is_dir()
                            && (st.st_mode & libc::S_IFMT) == libc::S_IFDIR
                            && self.is_opaque_dir_at(layer_idx, &path)
                        {
                            stop_lookup = true;
                        }
                        continue;
                    }

                    // Whiteout found: record in parent's whiteout set and stop
                    if self.is_wh_file(layer_idx, &parent_path, name) {
                        if let Some(parent) = self.nodes.get_mut(&parent_id) {
                            parent.insert_whiteout(name.to_vec());
                        }
                        return None;
                    }

                    if let Some(whited) = Self::wh_prefix_name(name) {
                        if let Some(parent) = self.nodes.get_mut(&parent_id) {
                            parent.insert_whiteout(whited.to_vec());
                        }
                        return None;
                    }
                    if Self::is_chardev_whiteout(&st) {
                        if let Some(parent) = self.nodes.get_mut(&parent_id) {
                            parent.insert_whiteout(name.to_vec());
                        }
                        return None;
                    }

                    let is_dir = (st.st_mode & libc::S_IFMT) == libc::S_IFDIR;
                    let mut child = OvlNode::new(
                        name.to_vec(),
                        layer_idx,
                        st.st_ino as u64,
                        st.st_dev as u64,
                        is_dir,
                    );
                    child.mode = st.st_mode;
                    child.tmp_nlink = st.st_nlink as u64;
                    child.last_layer_idx = layer_idx;
                    child.parent = Some(parent_id);

                    if is_dir
                        && matches!(
                            whiteout::is_directory_opaque(
                                self.layers[layer_idx].ds.as_ref(),
                                &path
                            ),
                            Ok(true)
                        )
                    {
                        child.last_layer_idx = layer_idx;
                        stop_lookup = true;
                    }

                    found_node = Some(child);
                }
            }
        }

        if let Some(child) = found_node {
            let child_name = child.name.clone();
            let tmp_ino = child.tmp_ino;
            let tmp_dev = child.tmp_dev;
            let mode = child.mode;
            let is_lower = self.layers[child.layer_idx].low;

            let child_id = self.nodes.insert(child);

            if tmp_ino != 0 {
                self.inodes
                    .register(&self.nodes, child_id, tmp_ino, tmp_dev, mode, is_lower);
            }

            self.nodes
                .get_mut(&parent_id)?
                .insert_child(child_name, child_id);
            Some(child_id)
        } else {
            None
        }
    }

    /// Reload a directory's children from all layers.
    fn reload_dir(&mut self, node_id: NodeId, config: &OverlayConfig) -> bool {
        if self
            .nodes
            .get(&node_id)
            .map(|n| n.is_loaded())
            .unwrap_or(true)
        {
            return true;
        }

        let path = self.node_path(node_id);
        let last_layer = match self.dir_last_layer(node_id) {
            Some(l) => l,
            None => return false,
        };

        self.load_dir_impl(node_id, &path, Some(last_layer), config);
        true
    }

    fn build_dir_entries(&mut self, node_id: NodeId, config: &OverlayConfig) -> Vec<DirEntry> {
        self.reload_dir(node_id, config);

        let node = match self.nodes.get(&node_id) {
            Some(n) => n,
            None => return Vec::new(),
        };

        // Compute dir path once for all children (avoids N parent-chain walks)
        let dir_path = self.node_path(node_id);

        let mut entries = Vec::new();

        // "." entry
        let self_ino = self.get_st_ino_with_path(node, &dir_path, config);
        let self_attr = self
            .rpl_stat_with_path(node_id, -1, config, &dir_path)
            .ok()
            .map(|st| stat_to_attr(&st));
        entries.push(DirEntry {
            name: b".".to_vec(),
            ino: self_ino,
            mode: libc::S_IFDIR,
            attr: self_attr,
            node_id: Some(node_id),
        });

        // ".." entry
        let parent_id = node.parent;
        let (parent_ino, parent_attr) = if let Some(pid) = parent_id {
            if let Some(parent) = self.nodes.get(&pid) {
                let parent_path = self.node_path(pid);
                let ino = self.get_st_ino_with_path(parent, &parent_path, config);
                let attr = self
                    .rpl_stat_with_path(pid, -1, config, &parent_path)
                    .ok()
                    .map(|st| stat_to_attr(&st));
                (ino, attr)
            } else {
                (self_ino, self_attr)
            }
        } else {
            (self_ino, self_attr)
        };
        entries.push(DirEntry {
            name: b"..".to_vec(),
            ino: parent_ino,
            mode: libc::S_IFDIR,
            attr: parent_attr,
            node_id: parent_id,
        });

        // Collect child references without cloning names, sort by reference
        let mut child_ids: Vec<(&[u8], NodeId)> = node
            .children()
            .map(|ch| ch.iter().map(|(k, v)| (k.as_slice(), *v)).collect())
            .unwrap_or_default();
        child_ids.sort_unstable_by_key(|(a, _)| *a);

        // Reusable buffer for child paths (avoids N allocations)
        let mut path_buf = Vec::with_capacity(dir_path.len() + 256);
        for (child_name, child_id) in child_ids {
            if let Some(child) = self.nodes.get(&child_id)
                && !child.hidden
            {
                // Build child path in reusable buffer
                path_buf.clear();
                if dir_path != b"." {
                    path_buf.extend_from_slice(&dir_path);
                    path_buf.push(b'/');
                }
                path_buf.extend_from_slice(&child.name);

                let ino = self.get_st_ino_with_path(child, &path_buf, config);
                let attr = self
                    .rpl_stat_with_path(child_id, -1, config, &path_buf)
                    .ok()
                    .map(|st| stat_to_attr(&st));
                entries.push(DirEntry {
                    name: child_name.to_vec(),
                    ino,
                    mode: child.mode,
                    attr,
                    node_id: Some(child_id),
                });
            }
        }

        entries
    }

    fn next_wd_counter(&mut self) -> u64 {
        let c = self.wd_counter;
        self.wd_counter += 1;
        c
    }

    fn upper_layer(&self) -> Option<&OvlLayer> {
        self.layers.first().filter(|l| !l.low)
    }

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
    fn may_passthrough(&self, node_id: NodeId) -> bool {
        self.upper_layer().is_none()
            || self
                .nodes
                .get(&node_id)
                .is_some_and(|n| n.last_layer_idx == 0)
    }

    /// Ensure a node is on the upper layer (copy-up if needed).
    fn get_node_up(&mut self, node_id: NodeId) -> FsResult<()> {
        if self.upper_layer().is_none() {
            return Err(FsError(libc::EROFS));
        }
        let layer_idx = self
            .nodes
            .get(&node_id)
            .ok_or(FsError(libc::ENOENT))?
            .layer_idx;
        if layer_idx == 0 && !self.layer(0)?.low {
            return Ok(());
        }
        crate::copyup::copyup(
            &self.layers,
            &mut self.nodes,
            node_id,
            self.workdir_fd,
            &mut self.wd_counter,
            self.sync_copyup,
        )
    }

    /// Hide a node: move it to workdir and create whiteout if needed.
    fn hide_node(&mut self, node_id: NodeId, unlink_src: bool) -> FsResult<()> {
        let upper_fd = self.upper()?.ds.root_fd();
        let newname = if unlink_src {
            let node_path = self.node_path(node_id);
            let node = self.nodes.get(&node_id).ok_or(FsError(libc::ENOENT))?;
            let node_name = node.name.clone();
            let last_layer_idx = node.last_layer_idx;
            let parent_id = node.parent;

            // The root node's own last_layer_idx stays 0; dir_last_layer()
            // knows it merges every layer, so ask it instead.
            let needs_whiteout = last_layer_idx > 0
                || parent_id
                    .and_then(|pid| self.dir_last_layer(pid))
                    .is_some_and(|l| l > 0);

            // Safely resolve the source path's parent to avoid symlink traversal
            let (_src_guard, src_dirfd, c_name) = safe_parent(upper_fd, &node_path)?;

            // RENAME_NOREPLACE: an entry already in the workdir is never
            // replaced; claim_wd_name takes the next number on EEXIST.
            const RENAME_NOREPLACE: u32 = 1 << 0;
            const RENAME_WHITEOUT: u32 = 1 << 2;
            let wd_fd = self.workdir_fd;
            let into_wd = |c: &std::ffi::CStr, flags: u32| {
                crate::sys::fs::renameat2(src_dirfd, &c_name, wd_fd, c, RENAME_NOREPLACE | flags)
            };
            let renamed_with_whiteout = if needs_whiteout && self.can_mknod {
                crate::copyup::claim_wd_name(&mut self.wd_counter, |c| into_wd(c, RENAME_WHITEOUT))
                    .ok()
            } else {
                None
            };
            let (name, _, ()) = match renamed_with_whiteout {
                Some(claimed) => claimed,
                None => {
                    if needs_whiteout {
                        if let Some(pid) = parent_id {
                            let parent_path = self.node_path(pid);
                            whiteout::create_whiteout(
                                upper_fd,
                                &parent_path,
                                &node_name,
                                self.can_mknod,
                            )?;
                        }
                    }
                    crate::copyup::claim_wd_name(&mut self.wd_counter, |c| into_wd(c, 0))?
                }
            };
            name
        } else {
            format!("{}", self.next_wd_counter())
        };

        // Update node state
        let node = self.nodes.get_mut(&node_id).ok_or(FsError(libc::ENOENT))?;
        node.hidden_dirfd = self.workdir_fd;
        node.hidden_path = Some(newname);
        node.hidden = true;
        let parent_id = node.parent;
        if node.is_dir() {
            node.do_rmdir = true;
        } else {
            node.do_unlink = true;
        }

        if let Some(pid) = parent_id
            && let Some(parent) = self.nodes.get_mut(&pid)
        {
            parent.mark_unloaded();
        }
        if let Some(n) = self.nodes.get_mut(&node_id) {
            n.parent = None;
        }

        Ok(())
    }

    /// Helper to get a node_id for write operations that need to find by FUSE ino.
    /// Resolve a FUSE inode to a NodeId, checking for existence and whiteouts.
    fn resolve_node(&self, ino: u64) -> FsResult<NodeId> {
        let node_id = self.lookup_node_id(ino).ok_or(FsError(libc::ENOENT))?;
        if self.is_whiteout_or_missing(&node_id) {
            return Err(FsError(libc::ENOENT));
        }
        Ok(node_id)
    }

    /// Resolve a FUSE inode to a NodeId for write operations (no whiteout check).
    fn resolve_node_for_write(&mut self, ino: u64) -> FsResult<NodeId> {
        self.lookup_node_id(ino).ok_or(FsError(libc::ENOENT))
    }

    /// Create a child node, insert into arena and parent, register in inode table.
    /// Returns (child_id, fuse_ino) or error.
    fn create_and_register_child(
        &mut self,
        parent_id: NodeId,
        name: &[u8],
        st: &libc::stat,
        is_dir: bool,
    ) -> Option<(NodeId, u64)> {
        let mut child = OvlNode::new(name.to_vec(), 0, st.st_ino as u64, st.st_dev as u64, is_dir);
        child.parent = Some(parent_id);
        child.mode = st.st_mode;
        child.tmp_nlink = st.st_nlink as u64;
        if is_dir {
            child.mark_loaded();
        }

        let child_id = self.nodes.insert(child);
        let (fuse_ino, key) = self.inodes.register(
            &self.nodes,
            child_id,
            st.st_ino as u64,
            st.st_dev as u64,
            st.st_mode,
            false,
        )?;
        self.inodes.inc_lookup(&key);

        self.nodes
            .get_mut(&parent_id)?
            .insert_child(name.to_vec(), child_id);
        Some((child_id, fuse_ino))
    }
}

const ACL_ACCESS_XATTR: &str = "system.posix_acl_access";
const ACL_DEFAULT_XATTR: &str = "system.posix_acl_default";

/// posix_acl_create_masq of the kernel (fs/posix_acl.c) on the xattr form of
/// an ACL (u32 version 2, then entries u16 tag, u16 perm, u32 id, little
/// endian): the access ACL of a new object from the parent's DEFAULT ACL and
/// the requested MODE (permission bits), and the resulting mode. The third
/// value is true when the ACL has entries beyond owner/group/other (it must
/// be stored; otherwise the mode alone says it all). None: malformed.
fn acl_create_masq(default: &[u8], mode: u32) -> Option<(Vec<u8>, u32, bool)> {
    const USER_OBJ: u16 = 0x01;
    const USER: u16 = 0x02;
    const GROUP_OBJ: u16 = 0x04;
    const GROUP: u16 = 0x08;
    const MASK: u16 = 0x10;
    const OTHER: u16 = 0x20;
    if default.len() < 4 || (default.len() - 4) % 8 != 0 {
        return None;
    }
    if u32::from_le_bytes(default[..4].try_into().ok()?) != 2 {
        return None;
    }
    let mut acl = default.to_vec();
    let mut mode = mode;
    let mut extended = false;
    let (mut group_obj, mut mask) = (None, None);
    for off in (4..acl.len()).step_by(8) {
        let tag = u16::from_le_bytes([acl[off], acl[off + 1]]);
        let perm = u16::from_le_bytes([acl[off + 2], acl[off + 3]]) as u32;
        let new_perm = match tag {
            USER_OBJ => {
                let p = perm & (mode >> 6) & 7;
                mode &= (p << 6) | !0o700;
                p
            }
            USER | GROUP => {
                extended = true;
                perm
            }
            GROUP_OBJ => {
                group_obj = Some(off);
                perm
            }
            MASK => {
                extended = true;
                mask = Some(off);
                perm
            }
            OTHER => {
                let p = perm & mode & 7;
                mode &= p | !0o007;
                p
            }
            _ => return None,
        };
        acl[off + 2..off + 4].copy_from_slice(&(new_perm as u16).to_le_bytes());
    }
    let off = mask.or(group_obj)?;
    let perm = u16::from_le_bytes([acl[off + 2], acl[off + 3]]) as u32 & (mode >> 3) & 7;
    mode &= (perm << 3) | !0o070;
    acl[off + 2..off + 4].copy_from_slice(&(perm as u16).to_le_bytes());
    Some((acl, mode, extended))
}

impl Filesystem for OverlayFs {
    fn init(&mut self, _req: &Request, config: &mut KernelConfig) -> std::io::Result<()> {
        debug!("init");

        let _ = config.add_capabilities(
            InitFlags::FUSE_DONT_MASK
                | InitFlags::FUSE_SPLICE_READ
                | InitFlags::FUSE_SPLICE_WRITE
                | InitFlags::FUSE_SPLICE_MOVE
                | InitFlags::FUSE_PARALLEL_DIROPS
                | InitFlags::FUSE_HANDLE_KILLPRIV
                | InitFlags::FUSE_CACHE_SYMLINKS
                | InitFlags::FUSE_DO_READDIRPLUS
                | InitFlags::FUSE_READDIRPLUS_AUTO,
        );
        // Passthrough and writeback cache are mutually exclusive in the kernel.
        // Prefer passthrough when available (direct kernel I/O, zero FUSE overhead).
        let no_passthrough =
            std::env::var("FUSE_OVERLAYFS_NO_PASSTHROUGH").is_ok() || self.config.verify_cost;
        // Passthrough bypasses FUSE for data I/O, so the FUSE fsync handler is
        // never called.  When fsync=0 (volatile mode) we rely on FUSE returning
        // ENOSYS to suppress fsyncs.  Passthrough would defeat that optimisation.
        let passthrough = if no_passthrough {
            info!("FUSE passthrough disabled by FUSE_OVERLAYFS_NO_PASSTHROUGH");
            false
        } else if !self.config.fsync {
            info!("FUSE passthrough disabled: incompatible with volatile (fsync=0) mode");
            false
        } else {
            let _ = config.add_capabilities(InitFlags::FUSE_PASSTHROUGH);
            let _ = config.set_max_stack_depth(2);
            config.capabilities().contains(InitFlags::FUSE_PASSTHROUGH)
        };
        // max_upper_bytes: no writeback cache. With it a buffered write() or
        // a store into a shared mapping reaches this daemon only at
        // writeback, after the writer was told it succeeded: a refusal there
        // loses the data with no error (quota.rs).
        if crate::quota::active() && self.config.writeback {
            info!(
                "writeback cache off: max_upper_bytes must refuse growth in the write() call itself"
            );
        }
        if !passthrough && self.config.writeback && !crate::quota::active() {
            let _ = config.add_capabilities(InitFlags::FUSE_WRITEBACK_CACHE);
        }
        if !self.config.noacl {
            let _ = config.add_capabilities(InitFlags::FUSE_POSIX_ACL);
        }
        {
            let inner = self.inner.read();
            if !inner.ino_passthrough && self.config.nfs_filehandles == 0 {
                let _ = config.add_capabilities(InitFlags::FUSE_NO_EXPORT_SUPPORT);
            }
        }
        self.passthrough_enabled
            .store(passthrough, Ordering::Relaxed);
        node::STAT_PASSTHROUGH.store(passthrough, Ordering::Relaxed);
        info!(
            "FUSE passthrough: {}",
            if passthrough {
                "enabled"
            } else {
                "not supported by kernel"
            }
        );
        Ok(())
    }

    fn destroy(&mut self) {
        debug!("destroy");
    }

    fn lookup(&self, _req: &Request, parent: INodeNo, name: &OsStr, reply: ReplyEntry) {
        let parent = u64::from(parent);
        let name = name.as_bytes();
        debug!(
            "lookup(parent={}, name={})",
            parent,
            String::from_utf8_lossy(name)
        );

        if name.starts_with(b".wh.") {
            reply.error(Errno::ENOENT);
            return;
        }

        let timeout = self.timeout();

        // FAST PATH: read lock for cache hits (child exists + inode registered).
        // Avoids serializing all lookups behind a write lock.
        {
            let inner = self.inner.read();
            let parent_id = inner.lookup_node_id(parent);
            if let Some(parent_id) = parent_id {
                // Fast-path whiteout check: name is known-deleted
                if inner
                    .nodes
                    .get(&parent_id)
                    .map(|p| p.is_whiteout(name))
                    .unwrap_or(false)
                {
                    reply.error(Errno::ENOENT);
                    return;
                }
            }
            if let Some(parent_id) = parent_id
                && let Some(child_id) = inner.nodes.get(&parent_id).and_then(|p| p.get_child(name))
            {
                let node = match inner.nodes.get(&child_id) {
                    Some(n) if !n.hidden => n,
                    _ => {
                        reply.error(Errno::ENOENT);
                        return;
                    }
                };
                if let Some((fuse_ino, lookup_key)) =
                    inner
                        .inodes
                        .lookup_registered(child_id, node.tmp_ino, node.tmp_dev)
                {
                    let path = inner.node_path(child_id);
                    if let Ok(st) = inner.rpl_stat_with_path(child_id, -1, &self.config, &path) {
                        inner.inodes.inc_lookup(&lookup_key);
                        let entry_ttl = if inner.inodes.is_underlying_hardlink(fuse_ino) {
                            Duration::ZERO
                        } else {
                            timeout
                        };
                        let mut attr = stat_to_attr(&st);
                        attr.ino = INodeNo(fuse_ino);
                        reply.entry(&entry_ttl, &attr, Generation(0));
                        return;
                    }
                }
            }
        }

        // SLOW PATH: write lock (cache miss, first inode registration, dir reload).
        let mut inner = self.inner.write();

        let node_id = match inner.do_lookup_file(parent, Some(name), &self.config) {
            Some(id) => id,
            None => {
                debug!(
                    "lookup({}, {:?}) -> ENOENT (no node)",
                    parent,
                    String::from_utf8_lossy(name)
                );
                reply.error(Errno::ENOENT);
                return;
            }
        };

        if inner.is_whiteout_or_missing(&node_id) {
            debug!(
                "lookup({}, {:?}) -> ENOENT (whiteout)",
                parent,
                String::from_utf8_lossy(name)
            );
            reply.error(Errno::ENOENT);
            return;
        }

        if !self.config.static_nlink
            && inner
                .nodes
                .get(&node_id)
                .map(|n| n.is_dir())
                .unwrap_or(false)
            && !inner.reload_dir(node_id, &self.config)
        {
            reply.error(Errno::EIO);
            return;
        }

        match inner.rpl_stat(node_id, -1, &self.config) {
            Ok(st) => {
                let node = match inner.node(&node_id) {
                    Ok(n) => n,
                    Err(e) => {
                        reply.error(Errno::from_i32(e.0));
                        return;
                    }
                };
                let tmp_ino = node.tmp_ino;
                let tmp_dev = node.tmp_dev;
                let is_dir = node.is_dir();
                let is_lower = inner.layers[node.layer_idx].low;

                let fuse_ino = if tmp_ino != 0 || is_dir {
                    let oi = &mut *inner;
                    if let Some((ino_val, key)) = oi
                        .inodes
                        .register(&oi.nodes, node_id, tmp_ino, tmp_dev, st.st_mode, is_lower)
                    {
                        oi.inodes.inc_lookup(&key);
                        ino_val
                    } else {
                        reply.error(Errno::ENOMEM);
                        return;
                    }
                } else {
                    u64::from(INodeNo::ROOT)
                };

                let entry_ttl = if inner.inodes.is_underlying_hardlink(fuse_ino) {
                    Duration::ZERO
                } else {
                    timeout
                };
                let mut attr = stat_to_attr(&st);
                attr.ino = INodeNo(fuse_ino);
                reply.entry(&entry_ttl, &attr, Generation(0));
            }
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn forget(&self, _req: &Request, ino: INodeNo, nlookup: u64) {
        let ino = u64::from(ino);
        debug!("forget(ino={}, nlookup={})", ino, nlookup);
        let mut inner = self.inner.write();
        inner.inodes.forget(ino, nlookup);
    }

    fn getattr(&self, _req: &Request, ino: INodeNo, _fh: Option<FileHandle>, reply: ReplyAttr) {
        let ino = u64::from(ino);
        debug!("getattr(ino={})", ino);
        let inner = self.inner.read();

        if ino == u64::from(INodeNo::ROOT) {
            // Need write lock for ensure_root_loaded, upgrade
            drop(inner);
            let mut inner = self.inner.write();
            inner.ensure_root_loaded(&self.config);
            match inner.rpl_stat(inner.root_id, -1, &self.config) {
                Ok(st) => reply.attr(&self.timeout(), &stat_to_attr(&st)),
                Err(e) => reply.error(Errno::from_i32(e.0)),
            }
            return;
        }

        match inner.resolve_node(ino) {
            Err(e) => reply.error(Errno::from_i32(e.0)),
            Ok(node_id) => match inner.rpl_stat(node_id, -1, &self.config) {
                Ok(st) => reply.attr(&self.timeout(), &stat_to_attr(&st)),
                Err(e) => reply.error(Errno::from_i32(e.0)),
            },
        }
    }

    fn setattr(
        &self,
        _req: &Request,
        ino: INodeNo,
        mode: Option<u32>,
        uid: Option<u32>,
        gid: Option<u32>,
        size: Option<u64>,
        atime: Option<TimeOrNow>,
        mtime: Option<TimeOrNow>,
        _ctime: Option<SystemTime>,
        fh: Option<FileHandle>,
        _crtime: Option<SystemTime>,
        _chgtime: Option<SystemTime>,
        _bkuptime: Option<SystemTime>,
        _flags: Option<fuser::BsdFileFlags>,
        reply: ReplyAttr,
    ) {
        // The mount root's own mode and owner: a chmod 0 of the root made
        // the whole upper unreadable (the protected entries with it).
        if !self.config.protect.is_empty()
            && u64::from(ino) == 1
            && (mode.is_some() || uid.is_some() || gid.is_some())
        {
            reply.error(Errno::EPERM);
            return;
        }
        if (mode.is_some() || uid.is_some() || gid.is_some() || size.is_some())
            && self.protected_inode(u64::from(ino))
        {
            reply.error(Errno::EPERM);
            return;
        }
        let ino = u64::from(ino);
        debug!("setattr(ino={})", ino);
        // A truncation that shrinks the caller's own (upper-only) file keeps
        // its old content in the trash first (copy-on-truncate), after the
        // checks above: a refused truncation keeps nothing, and a failure
        // below discards the entry.
        let mut trunc_staged: Option<Staged> = None;
        if let Some(new_size) = size {
            match self.trash_before_truncate(ino, Some(new_size)) {
                Ok(st) => trunc_staged = st,
                Err(e) => {
                    reply.error(Errno::from_i32(e));
                    return;
                }
            }
        }
        macro_rules! bail {
            ($e:expr) => {{
                if let Some(s) = trunc_staged.take() {
                    self.trash_discard(s);
                }
                reply.error($e);
                return;
            }};
        }
        let mut inner = self.inner.write();

        let node_id = match inner.resolve_node(ino) {
            Ok(id) => id,
            Err(e) => {
                bail!(Errno::from_i32(e.0));
            }
        };

        if let Err(e) = inner.get_node_up(node_id) {
            bail!(Errno::from_i32(e.0));
        }

        let path = inner.node_path(node_id);
        let (_node, layer) = match inner.node_and_layer(node_id) {
            Ok(v) => v,
            Err(e) => {
                bail!(Errno::from_i32(e.0));
            }
        };

        // Get fd from file handle, or safely open the file by path.
        // We always use fd-based operations to avoid symlink traversal in path components.
        let fh_fd = fh.and_then(|fh_val| self.get_file(u64::from(fh_val)));
        let safe_fd = if fh_fd.is_none() {
            let open_flags = libc::O_NOFOLLOW
                | libc::O_NONBLOCK
                | if size.is_some() {
                    libc::O_WRONLY
                } else {
                    libc::O_RDONLY
                };
            layer.ds.openat(&path, open_flags, 0).ok()
        } else {
            None
        };
        let fd: RawFd = if let Some(ref f) = fh_fd {
            f.as_raw_fd()
        } else if let Some(ref sfd) = safe_fd {
            sfd.as_raw_fd()
        } else {
            -1
        };

        // Apply time changes
        let mut times = [
            libc::timespec {
                tv_sec: 0,
                tv_nsec: libc::UTIME_OMIT,
            },
            libc::timespec {
                tv_sec: 0,
                tv_nsec: libc::UTIME_OMIT,
            },
        ];
        if let Some(at) = atime {
            match at {
                TimeOrNow::SpecificTime(t) => {
                    let d = t.duration_since(UNIX_EPOCH).unwrap_or_default();
                    times[0] = libc::timespec {
                        tv_sec: d.as_secs() as _,
                        tv_nsec: d.subsec_nanos() as _,
                    };
                }
                TimeOrNow::Now => {
                    times[0].tv_nsec = libc::UTIME_NOW;
                }
            }
        }
        if let Some(mt) = mtime {
            match mt {
                TimeOrNow::SpecificTime(t) => {
                    let d = t.duration_since(UNIX_EPOCH).unwrap_or_default();
                    times[1] = libc::timespec {
                        tv_sec: d.as_secs() as _,
                        tv_nsec: d.subsec_nanos() as _,
                    };
                }
                TimeOrNow::Now => {
                    times[1].tv_nsec = libc::UTIME_NOW;
                }
            }
        }
        if times[0].tv_nsec != libc::UTIME_OMIT || times[1].tv_nsec != libc::UTIME_OMIT {
            let result = if fd >= 0 {
                crate::sys::fs::futimens(fd, &times)
            } else {
                // Safely resolve parent for path-based fallback
                match safe_parent(layer.ds.root_fd(), &path) {
                    Ok((_guard, dirfd, c_name)) => {
                        crate::sys::fs::utimensat(dirfd, &c_name, &times, libc::AT_SYMLINK_NOFOLLOW)
                    }
                    Err(e) => Err(e),
                }
            };
            if let Err(e) = result {
                bail!(Errno::from_i32(e.0));
            }
        }

        // When stat_override_mode is set, store uid/gid/mode in xattr
        // instead of calling fchown/fchmod (which fail in user namespaces).
        let stat_override_mode = layer.stat_override_mode();
        if stat_override_mode != StatOverrideMode::None
            && (mode.is_some() || uid.is_some() || gid.is_some())
        {
            // Get current stat to fill in unchanged fields
            let current_st = if fd >= 0 {
                crate::sys::fs::fstat(fd)
            } else {
                layer.ds.statat(&path, libc::AT_SYMLINK_NOFOLLOW, 0xfff)
            };
            match current_st {
                Ok(st) => {
                    // Read existing override xattr if present
                    let xattr_name = match stat_override_mode {
                        StatOverrideMode::User | StatOverrideMode::Containers => {
                            datasource::XATTR_OVERRIDE_CONTAINERS_STAT
                        }
                        StatOverrideMode::Privileged => datasource::XATTR_PRIVILEGED_OVERRIDE_STAT,
                        StatOverrideMode::None => unreachable!(),
                    };
                    let (cur_uid, cur_gid, cur_mode) = if fd >= 0 {
                        let mut buf = [0u8; 64];
                        if let Ok(len) = sxattr::fgetxattr(fd, xattr_name, &mut buf) {
                            if let Ok(s) = std::str::from_utf8(&buf[..len]) {
                                parse_override_fields(s, &st)
                            } else {
                                (st.st_uid, st.st_gid, st.st_mode & 0o7777)
                            }
                        } else {
                            (st.st_uid, st.st_gid, st.st_mode & 0o7777)
                        }
                    } else {
                        (st.st_uid, st.st_gid, st.st_mode & 0o7777)
                    };

                    let new_uid = uid
                        .map(|u| inner.map_uid(u, &self.config))
                        .unwrap_or(cur_uid);
                    let new_gid = gid
                        .map(|g| inner.map_gid(g, &self.config))
                        .unwrap_or(cur_gid);
                    let new_mode = mode.map(|m| m & 0o7777).unwrap_or(cur_mode);

                    let override_val = format!("{}:{}:{:o}", new_uid, new_gid, new_mode);
                    let result = if fd >= 0 {
                        sxattr::fsetxattr(fd, xattr_name, override_val.as_bytes(), 0)
                    } else {
                        let full_path =
                            crate::sys::openat2::proc_fd_path(inner.layers[0].ds.root_fd(), &path);
                        sxattr::lsetxattr(&full_path, xattr_name, override_val.as_bytes(), 0)
                    };
                    if let Err(e) = result {
                        bail!(Errno::from_i32(e.0));
                    }
                }
                Err(e) => {
                    bail!(Errno::from_i32(e.0));
                }
            }
        } else {
            if let Some(new_mode) = mode {
                let result = if fd >= 0 {
                    crate::sys::fs::fchmod(fd, new_mode)
                } else {
                    match safe_parent(layer.ds.root_fd(), &path) {
                        Ok((_guard, dirfd, c_name)) => {
                            crate::sys::fs::fchmodat(dirfd, &c_name, new_mode, 0)
                        }
                        Err(e) => Err(e),
                    }
                };
                if let Err(e) = result {
                    bail!(Errno::from_i32(e.0));
                }
            }

            if uid.is_some() || gid.is_some() {
                let new_uid = uid
                    .map(|u| inner.map_uid(u, &self.config))
                    .unwrap_or(u32::MAX);
                let new_gid = gid
                    .map(|g| inner.map_gid(g, &self.config))
                    .unwrap_or(u32::MAX);
                let result = if fd >= 0 {
                    crate::sys::fs::fchown(fd, new_uid, new_gid)
                } else {
                    match safe_parent(layer.ds.root_fd(), &path) {
                        Ok((_guard, dirfd, c_name)) => crate::sys::fs::fchownat(
                            dirfd,
                            &c_name,
                            new_uid,
                            new_gid,
                            libc::AT_SYMLINK_NOFOLLOW,
                        ),
                        Err(e) => Err(e),
                    }
                };
                if let Err(e) = result {
                    bail!(Errno::from_i32(e.0));
                }
            }
        }

        if let Some(new_size) = size {
            // max_upper_bytes: a truncation that extends the file reserves
            // the new size (holes are charged, see quota.rs); one that
            // shrinks it gives the difference back.
            let before = if fd >= 0 {
                crate::sys::fs::fstat(fd)
                    .ok()
                    .map(|st| crate::quota::allocated(&st))
            } else {
                None
            };
            let ticket = match crate::quota::reserve(
                crate::quota::size_charge(new_size).saturating_sub(before.unwrap_or(0)),
            ) {
                Ok(t) => t,
                Err(e) => {
                    bail!(Errno::from_i32(e));
                }
            };
            let result = if fd >= 0 {
                crate::sys::io::ftruncate(fd, new_size as i64)
            } else {
                match safe_parent(layer.ds.root_fd(), &path) {
                    Ok((_guard, dirfd, c_name)) => {
                        let full_path = crate::sys::openat2::proc_fd_path(dirfd, c_name.to_bytes());
                        match CString::new(full_path) {
                            Ok(c) => crate::sys::fs::truncate(&c, new_size as i64),
                            Err(_) => Err(FsError(libc::EINVAL)),
                        }
                    }
                    Err(e) => Err(e),
                }
            };
            if let Err(e) = result {
                bail!(Errno::from_i32(e.0));
            }
            match (
                before,
                crate::sys::fs::fstat(fd)
                    .ok()
                    .map(|st| crate::quota::allocated(&st)),
            ) {
                (Some(b), Some(a)) => {
                    crate::quota::settle(ticket, a.saturating_sub(b));
                    crate::quota::release(b.saturating_sub(a));
                }
                _ => {
                    drop(ticket);
                    crate::quota::freed();
                }
            }
            if fd >= 0 {
                if let Err(e) = clear_suid_sgid(fd) {
                    bail!(Errno::from_i32(e.0));
                }
            }
        }

        match inner.do_getattr(node_id, &self.config) {
            Some(attr) => reply.attr(&self.timeout(), &attr),
            None => reply.error(Errno::EIO),
        }
    }

    fn readlink(&self, _req: &Request, ino: INodeNo, reply: ReplyData) {
        let ino = u64::from(ino);
        debug!("readlink(ino={})", ino);
        let inner = self.inner.read();

        match inner.lookup_node_id(ino) {
            None => reply.error(Errno::ENOENT),
            Some(node_id) => {
                let path = inner.node_path(node_id);
                let (_node, layer) = match inner.node_and_layer(node_id) {
                    Ok(v) => v,
                    Err(e) => {
                        reply.error(Errno::from_i32(e.0));
                        return;
                    }
                };
                match layer.ds.readlinkat(&path) {
                    Ok(target) => reply.data(&target),
                    Err(e) => reply.error(Errno::from_i32(e.0)),
                }
            }
        }
    }

    fn mknod(
        &self,
        req: &Request,
        parent: INodeNo,
        name: &OsStr,
        mode: u32,
        umask: u32,
        rdev: u32,
        reply: ReplyEntry,
    ) {
        // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
        let _held = match crate::quota::hold(crate::quota::INODE_COST + name.len() as u64) {
            Ok(h) => h,
            Err(e) => {
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        if self.whiteout_name(name.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        if self.protected_new(u64::from(parent), name.as_bytes(), false) {
            reply.error(Errno::EPERM);
            return;
        }
        let parent = u64::from(parent);
        let name_bytes = name.as_bytes();
        debug!(
            "mknod(parent={}, name={}, mode={:#o})",
            parent,
            String::from_utf8_lossy(name_bytes),
            mode
        );

        let mut inner = self.inner.write();
        if name_bytes.len() > inner.get_fs_namemax() {
            reply.error(Errno::ENAMETOOLONG);
            return;
        }

        if let Some(eid) = inner.do_lookup_file(parent, Some(name_bytes), &self.config)
            && !inner.is_whiteout_or_missing(&eid)
        {
            reply.error(Errno::EEXIST);
            return;
        }

        let (pnode_id, pnode_path, upper_fd, child_path) =
            match inner.prepare_create_parent(parent, name_bytes, &self.config) {
                Ok(v) => v,
                Err(e) => {
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            };

        let wd_fd = inner.workdir_fd;
        let (wd_name, c_wd, ()) = match crate::copyup::claim_wd_name(&mut inner.wd_counter, |c| {
            crate::sys::fs::mknodat(wd_fd, c, mode | 0o755, rdev as u64)
        }) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        // Mode and ACLs while the daemon still owns the node (see
        // init_created_object). A node that cannot be opened (a device
        // without a driver) gets the umask-masked mode by path.
        let init = match crate::sys::openat2::safe_openat(
            inner.workdir_fd,
            wd_name.as_bytes(),
            libc::O_RDONLY | libc::O_NONBLOCK,
            0,
        ) {
            Ok(fd) => inner.init_created_object(
                pnode_id,
                fd.as_raw_fd(),
                mode,
                umask,
                false,
                &self.config,
            ),
            Err(_) => crate::sys::fs::fchmodat(inner.workdir_fd, &c_wd, mode & !umask & 0o7777, 0),
        };
        if let Err(e) = init {
            let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
            reply.error(Errno::from_i32(e.0));
            return;
        }
        let host_uid = inner.map_uid(req.uid(), &self.config);
        let host_gid = inner.map_gid(req.gid(), &self.config);
        let _ = crate::sys::fs::fchownat(
            inner.workdir_fd,
            &c_wd,
            host_uid,
            host_gid,
            libc::AT_SYMLINK_NOFOLLOW,
        );

        // Safely resolve destination parent for rename
        let (_dst_guard, dst_dirfd, c_dst_name) = match safe_parent(upper_fd, &child_path) {
            Ok(v) => v,
            Err(e) => {
                let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        if let Err(e) = crate::sys::fs::renameat(inner.workdir_fd, &c_wd, dst_dirfd, &c_dst_name) {
            let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let _ = whiteout::delete_whiteout(upper_fd, Some(dst_dirfd), &pnode_path, name_bytes);

        match inner.stat_and_register_child(pnode_id, name_bytes, &child_path, &self.config) {
            Ok((_fuse_ino, attr)) => reply.entry(&self.timeout(), &attr, Generation(0)),
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn mkdir(
        &self,
        req: &Request,
        parent: INodeNo,
        name: &OsStr,
        mode: u32,
        umask: u32,
        reply: ReplyEntry,
    ) {
        // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
        let _held = match crate::quota::hold(crate::quota::INODE_COST + name.len() as u64) {
            Ok(h) => h,
            Err(e) => {
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        if self.whiteout_name(name.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        if self.protected_new(u64::from(parent), name.as_bytes(), false) {
            reply.error(Errno::EPERM);
            return;
        }
        let parent = u64::from(parent);
        let name_bytes = name.as_bytes();
        debug!(
            "mkdir(parent={}, name={}, mode={:#o})",
            parent,
            String::from_utf8_lossy(name_bytes),
            mode
        );

        let mut inner = self.inner.write();
        if name_bytes.len() > inner.get_fs_namemax() {
            reply.error(Errno::ENAMETOOLONG);
            return;
        }

        if let Some(eid) = inner.do_lookup_file(parent, Some(name_bytes), &self.config)
            && !inner.is_whiteout_or_missing(&eid)
        {
            reply.error(Errno::EEXIST);
            return;
        }

        let (pnode_id, pnode_path, upper_fd, child_path) =
            match inner.prepare_create_parent(parent, name_bytes, &self.config) {
                Ok(v) => v,
                Err(e) => {
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            };
        let pnode_last_layer = match inner.dir_last_layer(pnode_id) {
            Some(l) => l,
            None => {
                reply.error(Errno::ENOENT);
                return;
            }
        };

        let wd_fd = inner.workdir_fd;
        let (wd_name, c_wd, ()) = match crate::copyup::claim_wd_name(&mut inner.wd_counter, |c| {
            crate::sys::fs::mkdirat(wd_fd, c, mode)
        }) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };

        if pnode_last_layer > 0
            && let Ok(fd) = crate::sys::openat2::safe_openat(
                inner.workdir_fd,
                wd_name.as_bytes(),
                libc::O_RDONLY | libc::O_DIRECTORY,
                0,
            )
        {
            let _ = whiteout::set_fd_opaque(fd.as_raw_fd());
        }

        // Mode and ACLs while the daemon still owns the directory (see
        // init_created_object).
        let init = crate::sys::openat2::safe_openat(
            inner.workdir_fd,
            wd_name.as_bytes(),
            libc::O_RDONLY | libc::O_DIRECTORY,
            0,
        )
        .and_then(|fd| {
            inner.init_created_object(pnode_id, fd.as_raw_fd(), mode, umask, true, &self.config)
        });
        if let Err(e) = init {
            let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, libc::AT_REMOVEDIR);
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let host_uid = inner.map_uid(req.uid(), &self.config);
        let host_gid = inner.map_gid(req.gid(), &self.config);
        let _ = crate::sys::fs::fchownat(
            inner.workdir_fd,
            &c_wd,
            host_uid,
            host_gid,
            libc::AT_SYMLINK_NOFOLLOW,
        );

        // Safely resolve destination parent for rename
        let (_dst_guard, dst_dirfd, c_dst_name) = match safe_parent(upper_fd, &child_path) {
            Ok(v) => v,
            Err(e) => {
                let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, libc::AT_REMOVEDIR);
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        match crate::sys::fs::renameat(inner.workdir_fd, &c_wd, dst_dirfd, &c_dst_name) {
            Ok(()) => {}
            Err(FsError(libc::ENOTDIR)) => {
                let _ = crate::sys::fs::unlinkat(dst_dirfd, &c_dst_name, 0);
                if let Err(e) =
                    crate::sys::fs::renameat(inner.workdir_fd, &c_wd, dst_dirfd, &c_dst_name)
                {
                    let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, libc::AT_REMOVEDIR);
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            }
            Err(e) => {
                let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, libc::AT_REMOVEDIR);
                reply.error(Errno::from_i32(e.0));
                return;
            }
        }
        let _ = whiteout::delete_whiteout(upper_fd, Some(dst_dirfd), &pnode_path, name_bytes);

        match inner.stat_and_register_child(pnode_id, name_bytes, &child_path, &self.config) {
            Ok((_fuse_ino, attr)) => reply.entry(&self.timeout(), &attr, Generation(0)),
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn unlink(&self, _req: &Request, parent: INodeNo, name: &OsStr, reply: ReplyEmpty) {
        if self.protected_entry(u64::from(parent), name.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        let parent = u64::from(parent);
        let name_bytes = name.as_bytes();
        debug!(
            "unlink(parent={}, name={:?})",
            parent,
            String::from_utf8_lossy(name_bytes)
        );
        self.do_rm(parent, name_bytes, false, reply);
    }

    fn rmdir(&self, _req: &Request, parent: INodeNo, name: &OsStr, reply: ReplyEmpty) {
        if self.protected_entry(u64::from(parent), name.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        let parent = u64::from(parent);
        let name_bytes = name.as_bytes();
        debug!(
            "rmdir(parent={}, name={:?})",
            parent,
            String::from_utf8_lossy(name_bytes)
        );
        self.do_rm(parent, name_bytes, true, reply);
    }

    fn symlink(
        &self,
        req: &Request,
        parent: INodeNo,
        name: &OsStr,
        link: &std::path::Path,
        reply: ReplyEntry,
    ) {
        // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
        let _held = match crate::quota::hold(
            crate::quota::INODE_COST
                + name.len() as u64
                + (link.as_os_str().len() as u64).next_multiple_of(4096),
        ) {
            Ok(h) => h,
            Err(e) => {
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        if self.whiteout_name(name.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        if self.protected_new(u64::from(parent), name.as_bytes(), true) {
            reply.error(Errno::EPERM);
            return;
        }
        let parent = u64::from(parent);
        let name_bytes = name.as_bytes();
        let link_bytes = std::os::unix::ffi::OsStrExt::as_bytes(link.as_os_str());
        debug!(
            "symlink(parent={}, name={:?}, link={:?})",
            parent,
            String::from_utf8_lossy(name_bytes),
            String::from_utf8_lossy(link_bytes)
        );

        let mut inner = self.inner.write();
        if name_bytes.len() > inner.get_fs_namemax() {
            reply.error(Errno::ENAMETOOLONG);
            return;
        }

        if let Some(eid) = inner.do_lookup_file(parent, Some(name_bytes), &self.config)
            && !inner.is_whiteout_or_missing(&eid)
        {
            reply.error(Errno::EEXIST);
            return;
        }

        let (pnode_id, pnode_path, upper_fd, child_path) =
            match inner.prepare_create_parent(parent, name_bytes, &self.config) {
                Ok(v) => v,
                Err(e) => {
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            };

        let c_link = match crate::error::cstr_bytes(link_bytes) {
            Ok(c) => c,
            Err(_) => {
                reply.error(Errno::EINVAL);
                return;
            }
        };
        let wd_fd = inner.workdir_fd;
        let (_wd_name, c_wd, ()) = match crate::copyup::claim_wd_name(&mut inner.wd_counter, |c| {
            crate::sys::fs::symlinkat(&c_link, wd_fd, c)
        }) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let host_uid = inner.map_uid(req.uid(), &self.config);
        let host_gid = inner.map_gid(req.gid(), &self.config);
        let _ = crate::sys::fs::fchownat(
            inner.workdir_fd,
            &c_wd,
            host_uid,
            host_gid,
            libc::AT_SYMLINK_NOFOLLOW,
        );

        // Safely resolve destination parent for rename
        let (_dst_guard, dst_dirfd, c_dst_name) = match safe_parent(upper_fd, &child_path) {
            Ok(v) => v,
            Err(e) => {
                let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        if let Err(e) = crate::sys::fs::renameat(inner.workdir_fd, &c_wd, dst_dirfd, &c_dst_name) {
            let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
            reply.error(Errno::from_i32(e.0));
            return;
        }
        let _ = whiteout::delete_whiteout(upper_fd, Some(dst_dirfd), &pnode_path, name_bytes);

        match inner.stat_and_register_child(pnode_id, name_bytes, &child_path, &self.config) {
            Ok((_fuse_ino, attr)) => reply.entry(&self.timeout(), &attr, Generation(0)),
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn rename(
        &self,
        _req: &Request,
        parent: INodeNo,
        name: &OsStr,
        newparent: INodeNo,
        newname: &OsStr,
        flags: fuser::RenameFlags,
        reply: ReplyEmpty,
    ) {
        if self.whiteout_name(newname.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        if self.protected_entry(u64::from(parent), name.as_bytes())
            || self.protected_entry(u64::from(newparent), newname.as_bytes())
        {
            reply.error(Errno::EPERM);
            return;
        }
        // Nothing prepared elsewhere moves to where a protected path could
        // be below it: a directory or symlink renamed to a place on the way
        // (either way round for RENAME_EXCHANGE).
        if !self.config.protect.is_empty() {
            let onway = |p: INodeNo, n: &OsStr| {
                self.protect_state(u64::from(p), n.as_bytes()) == ProtectState::OnWay
            };
            let exchange = flags.bits() & libc::RENAME_EXCHANGE != 0;
            if (onway(newparent, newname)
                && self.dir_or_link_entry(u64::from(parent), name.as_bytes()))
                || (exchange
                    && onway(parent, name)
                    && self.dir_or_link_entry(u64::from(newparent), newname.as_bytes()))
            {
                reply.error(Errno::EPERM);
                return;
            }
        }
        // A file the rename replaces leaves the upper layer: keep it (a
        // copy is made with no lock held, see trash_prestage), and give
        // back its max_upper_bytes charge.
        // RENAME_EXCHANGE removes nothing: no trash entry, nothing released.
        let mut release = 0;
        let mut rename_staged: Option<Staged> = None;
        if (self.config.trash.is_some() || crate::quota::active())
            && flags.bits() & libc::RENAME_EXCHANGE == 0
        {
            let mut done = false;
            for _ in 0..8 {
                let pre = match self.trash_prestage(u64::from(newparent), newname.as_bytes()) {
                    Ok(p) => p,
                    Err(e) => {
                        reply.error(Errno::from_i32(e));
                        return;
                    }
                };
                let mut inner = self.inner.write();
                let Some(target) = inner.do_lookup_file(
                    u64::from(newparent),
                    Some(newname.as_bytes()),
                    &self.config,
                ) else {
                    if let Some(s) = pre {
                        self.trash_discard(s);
                    }
                    done = true;
                    break;
                };
                if inner.is_whiteout_or_missing(&target) {
                    if let Some(s) = pre {
                        self.trash_discard(s);
                    }
                    done = true;
                    break;
                }
                if !inner.nodes.get(&target).is_some_and(|n| n.is_dir()) {
                    release = self.removal_release(&inner, target);
                }
                let staged = if self.upper_file(&inner, target) {
                    match self.trash_keep_locked(&inner, target, pre) {
                        Ok(s) => s,
                        Err(None) => continue,
                        Err(Some(e)) => {
                            reply.error(Errno::from_i32(e));
                            return;
                        }
                    }
                } else {
                    if let Some(s) = pre {
                        self.trash_discard(s);
                    }
                    None
                };
                rename_staged = staged;
                done = true;
                break;
            }
            if !done {
                warn!(
                    "rename over {}: the file kept changing while the trash copied it; refused (EAGAIN)",
                    String::from_utf8_lossy(newname.as_bytes())
                );
                reply.error(Errno::EAGAIN);
                return;
            }
        }
        // A rename that fails after the target was kept leaves no trash
        // entry: every refusal below discards it.
        macro_rules! bail {
            ($e:expr) => {{
                if let Some(s) = rename_staged.take() {
                    self.trash_discard(s);
                }
                reply.error($e);
                return;
            }};
        }
        let parent = u64::from(parent);
        let newparent = u64::from(newparent);
        let flags: u32 = flags.bits();
        let name_bytes = name.as_bytes();
        let newname_bytes = newname.as_bytes();
        debug!(
            "rename(parent={}, name={:?}, newparent={}, newname={:?})",
            parent,
            String::from_utf8_lossy(name_bytes),
            newparent,
            String::from_utf8_lossy(newname_bytes)
        );

        let mut inner = self.inner.write();
        if newname_bytes.len() > inner.get_fs_namemax() {
            bail!(Errno::ENAMETOOLONG);
        }

        let src_id = match inner.do_lookup_file(parent, Some(name_bytes), &self.config) {
            Some(id) => id,
            None => {
                bail!(Errno::ENOENT);
            }
        };
        if inner.is_whiteout_or_missing(&src_id) {
            bail!(Errno::ENOENT);
        }

        if let Some(node) = inner.nodes.get(&src_id)
            && node.is_dir()
        {
            inner.reload_dir(src_id, &self.config);
            let node = match inner.node(&src_id) {
                Ok(n) => n,
                Err(e) => {
                    bail!(Errno::from_i32(e.0));
                }
            };
            if node.layer_idx > 0 || node.last_layer_idx > 0 {
                bail!(Errno::from_i32(libc::EXDEV));
            }
        }

        if let Err(e) = inner.get_node_up(src_id) {
            bail!(Errno::from_i32(e.0));
        }

        let sparent_id = match inner.do_lookup_file(parent, None, &self.config) {
            Some(id) => id,
            None => {
                bail!(Errno::ENOENT);
            }
        };
        if let Err(e) = inner.get_node_up(sparent_id) {
            bail!(Errno::from_i32(e.0));
        }

        let dparent_id = match inner.do_lookup_file(newparent, None, &self.config) {
            Some(id) => id,
            None => {
                bail!(Errno::ENOENT);
            }
        };
        if let Err(e) = inner.get_node_up(dparent_id) {
            bail!(Errno::from_i32(e.0));
        }

        let upper_fd = inner.layers[0].ds.root_fd();
        let src_path = inner.node_path(src_id);
        let dparent_path = inner.node_path(dparent_id);
        let new_path = OverlayInner::child_path(&dparent_path, newname_bytes);

        if let Some(dst_id) = inner.do_lookup_file(newparent, Some(newname_bytes), &self.config)
            && !inner.is_whiteout_or_missing(&dst_id)
        {
            if flags & 1 != 0 {
                bail!(Errno::EEXIST);
            }

            if flags & 2 == 0
                && let Some(node) = inner.nodes.get(&dst_id)
                && node.is_dir()
            {
                inner.reload_dir(dst_id, &self.config);
                if let Some(node) = inner.nodes.get(&dst_id)
                    && let Some(children) = node.children()
                {
                    let has_visible = children
                        .values()
                        .any(|cid| inner.nodes.get(cid).map(|c| !c.hidden).unwrap_or(false));
                    if has_visible {
                        bail!(Errno::from_i32(libc::ENOTEMPTY));
                    }
                }
                // Clean up any remaining files (whiteouts, hidden entries) on
                // the upper layer so that the underlying renameat() doesn't
                // fail with ENOTEMPTY.
                let dst_path = inner.node_path(dst_id);
                let _ = empty_upper_dir(&inner.layers[0], &dst_path);
            }
        }

        // If the source is a directory, remove any whiteout at the destination
        // so that renameat() doesn't fail with ENOTDIR.
        let src_is_dir = inner
            .nodes
            .get(&src_id)
            .map(|n| n.is_dir())
            .unwrap_or(false);
        if src_is_dir {
            let _ = whiteout::delete_whiteout(upper_fd, None, &dparent_path, newname_bytes);
        }

        // Safely resolve both source and destination parents
        let (_src_guard, src_dirfd, c_old) = match safe_parent(upper_fd, &src_path) {
            Ok(v) => v,
            Err(e) => {
                bail!(Errno::from_i32(e.0));
            }
        };
        let (_dst_guard, dst_dirfd, c_new) = match safe_parent(upper_fd, &new_path) {
            Ok(v) => v,
            Err(e) => {
                bail!(Errno::from_i32(e.0));
            }
        };
        let rename_result = if flags != 0 {
            crate::sys::fs::renameat2(src_dirfd, &c_old, dst_dirfd, &c_new, flags)
        } else {
            crate::sys::fs::renameat(src_dirfd, &c_old, dst_dirfd, &c_new)
        };
        if let Err(e) = rename_result {
            bail!(Errno::from_i32(e.0));
        }

        let src_last_layer = match inner.nodes.get(&src_id) {
            Some(n) => n.last_layer_idx,
            None => 0,
        };

        if let Some(p) = inner.nodes.get_mut(&sparent_id) {
            p.mark_unloaded();
        }
        if dparent_id != sparent_id
            && let Some(p) = inner.nodes.get_mut(&dparent_id)
        {
            p.mark_unloaded();
        }

        if flags & 2 != 0 {
            let src_child = inner
                .nodes
                .get_mut(&sparent_id)
                .and_then(|p| p.remove_child(name_bytes));
            let dst_child = inner
                .nodes
                .get_mut(&dparent_id)
                .and_then(|p| p.remove_child(newname_bytes));

            let (sid, did) = match (src_child, dst_child) {
                (Some(s), Some(d)) => (s, d),
                _ => {
                    error!(
                        "RENAME_EXCHANGE: in-memory children missing after successful renameat2"
                    );
                    bail!(Errno::EIO);
                }
            };
            let (src_name_old, src_parent_old) = match inner.nodes.get(&sid) {
                Some(n) => (n.name.clone(), n.parent),
                None => {
                    bail!(Errno::EIO);
                }
            };
            let (dst_name_old, dst_parent_old) = match inner.nodes.get(&did) {
                Some(n) => (n.name.clone(), n.parent),
                None => {
                    bail!(Errno::EIO);
                }
            };

            if let Some(snode) = inner.nodes.get_mut(&sid) {
                snode.name = dst_name_old.clone();
                snode.name_hash = crate::node::fnv1a_name_hash_pub(&snode.name);
                snode.parent = dst_parent_old;
                if snode.is_dir() {
                    snode.mark_unloaded();
                }
            }
            if let Some(dnode) = inner.nodes.get_mut(&did) {
                dnode.name = src_name_old.clone();
                dnode.name_hash = crate::node::fnv1a_name_hash_pub(&dnode.name);
                dnode.parent = src_parent_old;
                if dnode.is_dir() {
                    dnode.mark_unloaded();
                }
            }

            if let Some(p) = inner.nodes.get_mut(&dparent_id) {
                p.insert_child(newname_bytes.to_vec(), sid);
            }
            if let Some(p) = inner.nodes.get_mut(&sparent_id) {
                p.insert_child(name_bytes.to_vec(), did);
            }
        } else {
            // Remove destination node if it exists (regular rename replaces it)
            let mut dst_last_layer = 0;
            if let Some(dst_id) = inner.do_lookup_file(newparent, Some(newname_bytes), &self.config)
                && !inner.is_whiteout_or_missing(&dst_id)
            {
                if let Some(node) = inner.nodes.get(&dst_id) {
                    dst_last_layer = node.last_layer_idx;
                    let key = InodeKey {
                        ino: node.tmp_ino,
                        dev: node.tmp_dev,
                    };
                    inner.inodes.remove_node_id(&key, dst_id);
                }
                if let Some(p) = inner.nodes.get_mut(&dparent_id) {
                    p.remove_child(newname_bytes);
                }
                inner.nodes.remove(&dst_id);
            }

            let removed = inner
                .nodes
                .get_mut(&sparent_id)
                .and_then(|p| p.remove_child(name_bytes));
            if let Some(child_id) = removed {
                if let Some(child) = inner.nodes.get_mut(&child_id) {
                    child.name = newname_bytes.to_vec();
                    child.name_hash = crate::node::fnv1a_name_hash_pub(newname_bytes);
                    child.parent = Some(dparent_id);
                    // The name still hides the replaced lower entry: a later
                    // unlink or rename-away must write a whiteout for it.
                    child.last_layer_idx = child.last_layer_idx.max(dst_last_layer);
                }
                if let Some(p) = inner.nodes.get_mut(&dparent_id) {
                    p.insert_child(newname_bytes.to_vec(), child_id);
                }
            }
        }

        if flags & 2 == 0 && src_last_layer > 0 {
            let sparent_path = inner.node_path(sparent_id);
            let _ = whiteout::create_whiteout(upper_fd, &sparent_path, name_bytes, inner.can_mknod);
        }
        drop(inner);

        if flags & 2 == 0 {
            crate::quota::release(release);
        }
        reply.ok();
        self.trash_wake(false);
    }

    fn link(
        &self,
        _req: &Request,
        ino: INodeNo,
        newparent: INodeNo,
        newname: &OsStr,
        reply: ReplyEntry,
    ) {
        if self.whiteout_name(newname.as_bytes())
            || self.protected_inode(u64::from(ino))
            || self.protected_new(u64::from(newparent), newname.as_bytes(), false)
        {
            reply.error(Errno::EPERM);
            return;
        }
        let ino = u64::from(ino);
        let newparent = u64::from(newparent);
        let newname_bytes = newname.as_bytes();
        debug!(
            "link(ino={}, newparent={}, newname={:?})",
            ino,
            newparent,
            String::from_utf8_lossy(newname_bytes)
        );

        let mut inner = self.inner.write();
        if newname_bytes.len() > inner.get_fs_namemax() {
            reply.error(Errno::ENAMETOOLONG);
            return;
        }

        let src_id = match inner.do_lookup_file(ino, None, &self.config) {
            Some(id) => id,
            None => {
                reply.error(Errno::ENOENT);
                return;
            }
        };
        if let Err(e) = inner.get_node_up(src_id) {
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let dparent_id = match inner.do_lookup_file(newparent, None, &self.config) {
            Some(id) => id,
            None => {
                reply.error(Errno::ENOENT);
                return;
            }
        };

        // Check if destination already exists
        if let Some(dst_id) = inner.do_lookup_file(newparent, Some(newname_bytes), &self.config)
            && !inner.is_whiteout_or_missing(&dst_id)
        {
            reply.error(Errno::EEXIST);
            return;
        }

        if let Err(e) = inner.get_node_up(dparent_id) {
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let src_path = inner.node_path(src_id);
        let dparent_path = inner.node_path(dparent_id);
        let upper_fd = inner.layers[0].ds.root_fd();
        let new_path = OverlayInner::child_path(&dparent_path, newname_bytes);

        // Delete any whiteout at the destination
        let _ = whiteout::delete_whiteout(upper_fd, None, &dparent_path, newname_bytes);

        // Safely resolve both source and destination parents
        let (_src_guard, src_dirfd, c_old) = match safe_parent(upper_fd, &src_path) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let (_dst_guard, dst_dirfd, c_new_link) = match safe_parent(upper_fd, &new_path) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        if let Err(e) = crate::sys::fs::linkat(src_dirfd, &c_old, dst_dirfd, &c_new_link, 0) {
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let mut st = match inner.layers[0].ds.statat(
            &new_path,
            libc::AT_SYMLINK_NOFOLLOW,
            libc::STATX_BASIC_STATS,
        ) {
            Ok(s) => s,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };

        match inner.create_and_register_child(dparent_id, newname_bytes, &st, false) {
            Some((_child_id, fuse_ino)) => {
                inner.present_ids(&mut st, &self.config);
                let mut attr = stat_to_attr(&st);
                attr.ino = INodeNo(fuse_ino);
                reply.entry(&self.timeout(), &attr, Generation(0));
            }
            None => reply.error(Errno::ENOMEM),
        }
    }

    fn open(&self, _req: &Request, ino: INodeNo, flags: OpenFlags, reply: ReplyOpen) {
        if (flags.0 & (libc::O_WRONLY | libc::O_RDWR | libc::O_TRUNC | libc::O_APPEND)) != 0
            && self.protected_inode(u64::from(ino))
        {
            reply.error(Errno::EPERM);
            return;
        }
        let ino = u64::from(ino);
        let flags_raw: i32 = flags.0;
        debug!("open(ino={}, flags={:#x})", ino, flags_raw);
        // Counted before any lock (BusyLock::hold never waits or fails).
        let busy = self.busy.hold();
        // A truncating open of the caller's own (upper-only) file keeps its
        // old content in the trash first (copy-on-truncate); an open that
        // fails below discards it.
        let mut trunc_staged: Option<Staged> = None;
        if (flags_raw & libc::O_TRUNC) != 0 {
            match self.trash_before_truncate(ino, None) {
                Ok(st) => trunc_staged = st,
                Err(e) => {
                    reply.error(Errno::from_i32(e));
                    return;
                }
            }
        }
        macro_rules! bail {
            ($e:expr) => {{
                if let Some(s) = trunc_staged.take() {
                    self.trash_discard(s);
                }
                reply.error($e);
                return;
            }};
        }

        let mut open_flags = flags_raw | libc::O_NOFOLLOW;
        open_flags &= !libc::O_DIRECT;
        if self.config.writeback && !crate::quota::active() {
            if (open_flags & libc::O_ACCMODE) == libc::O_WRONLY {
                open_flags = (open_flags & !libc::O_ACCMODE) | libc::O_RDWR;
            }
            open_flags &= !libc::O_APPEND;
        }

        let needs_write = (flags_raw
            & (libc::O_APPEND | libc::O_RDWR | libc::O_WRONLY | libc::O_CREAT | libc::O_TRUNC))
            != 0;

        // FAST PATH: read lock when no copy-up is needed (read-only or already on upper).
        {
            let inner = self.inner.read();
            let node_id = match inner.resolve_node(ino) {
                Ok(id) => id,
                Err(e) => {
                    bail!(Errno::from_i32(e.0));
                }
            };
            let node = match inner.node(&node_id) {
                Ok(n) => n,
                Err(e) => {
                    bail!(Errno::from_i32(e.0));
                }
            };
            let layer_idx = node.layer_idx;
            let is_low = inner.layers.get(layer_idx).map(|l| l.low).unwrap_or(false);

            if !needs_write || !is_low {
                // No copy-up needed: open directly under read lock
                let path = inner.node_path(node_id);
                let layer = match inner.layer(layer_idx) {
                    Ok(l) => l,
                    Err(e) => {
                        bail!(Errno::from_i32(e.0));
                    }
                };
                let before = trunc_charge(layer, &path, flags_raw);
                match layer.ds.openat(&path, open_flags, 0o700) {
                    Ok(safe_fd) => {
                        let owned_fd = safe_fd.into_owned();
                        trunc_release(before, owned_fd.as_raw_fd());
                        if (flags_raw & libc::O_TRUNC) != 0 {
                            if let Some(notifier) = self.notifier.get() {
                                let _ = notifier.inval_inode(INodeNo(ino), -1, 0);
                            }
                        }
                        let may_passthrough = inner.may_passthrough(node_id);
                        drop(inner);
                        self.reply_open_maybe_passthrough(
                            ino,
                            owned_fd,
                            may_passthrough,
                            busy,
                            reply,
                        );
                        return;
                    }
                    Err(e) => {
                        bail!(Errno::from_i32(e.0));
                    }
                }
            }
        }

        // SLOW PATH: write lock for copy-up (writable open on a lower-layer file).
        let mut inner = self.inner.write();

        let node_id = match inner.resolve_node(ino) {
            Ok(id) => id,
            Err(e) => {
                bail!(Errno::from_i32(e.0));
            }
        };

        if let Err(e) = inner.get_node_up(node_id) {
            bail!(Errno::from_i32(e.0));
        }
        let path = inner.node_path(node_id);
        let (_node, layer) = match inner.node_and_layer(node_id) {
            Ok(v) => v,
            Err(e) => {
                bail!(Errno::from_i32(e.0));
            }
        };
        let before = trunc_charge(layer, &path, flags_raw);
        match layer.ds.openat(&path, open_flags, 0o700) {
            Ok(safe_fd) => {
                let owned_fd = safe_fd.into_owned();
                trunc_release(before, owned_fd.as_raw_fd());
                if (flags_raw & libc::O_TRUNC) != 0 {
                    if let Some(notifier) = self.notifier.get() {
                        let _ = notifier.inval_inode(INodeNo(ino), -1, 0);
                    }
                }
                let may_passthrough = inner.may_passthrough(node_id);
                drop(inner);
                self.reply_open_maybe_passthrough(ino, owned_fd, may_passthrough, busy, reply);
            }
            Err(e) => bail!(Errno::from_i32(e.0)),
        }
    }

    fn read(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        size: u32,
        _flags: OpenFlags,
        _lock_owner: Option<fuser::LockOwner>,
        reply: ReplyData,
    ) {
        let fh = u64::from(fh);
        debug!("read(fh={}, offset={}, size={})", fh, offset, size);
        match self.get_file(fh) {
            None => reply.error(Errno::EBADF),
            Some(fd) => {
                let alloc_size = std::cmp::min(size as usize, 1 << 21);
                thread_local! {
                    static READ_BUF: std::cell::RefCell<Vec<u8>> = const { std::cell::RefCell::new(Vec::new()) };
                }
                READ_BUF.with(|cell| {
                    let mut buf = cell.borrow_mut();
                    if buf.len() < alloc_size {
                        buf.resize(alloc_size, 0);
                    }
                    match crate::sys::io::pread(
                        fd.as_raw_fd(),
                        &mut buf[..alloc_size],
                        offset as i64,
                    ) {
                        Err(e) => reply.error(Errno::from_i32(e.0)),
                        Ok(n) => reply.data(&buf[..n]),
                    }
                });
            }
        }
    }

    fn write(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        data: &[u8],
        write_flags: fuser::WriteFlags,
        _flags: OpenFlags,
        _lock_owner: Option<fuser::LockOwner>,
        reply: ReplyWrite,
    ) {
        let fh = u64::from(fh);
        debug!("write(fh={}, offset={}, size={})", fh, offset, data.len());
        match self.get_file(fh) {
            None => reply.error(Errno::EBADF),
            Some(fd) => {
                let raw_fd = fd.as_raw_fd();

                // For writepage (cache flush), preserve setuid/setgid bits.
                // The kernel may clear them, but writepage isn't a user write.
                let restore_mode = if write_flags.contains(fuser::WriteFlags::FUSE_WRITE_CACHE) {
                    if let Ok(st) = crate::sys::fs::fstat(raw_fd) {
                        if st.st_mode & (libc::S_ISUID | libc::S_ISGID) != 0 {
                            Some(st.st_mode)
                        } else {
                            None
                        }
                    } else {
                        None
                    }
                } else {
                    None
                };

                let res = match metered(raw_fd, offset, data.len() as u64, || {
                    crate::sys::io::pwrite(raw_fd, data, offset as i64)
                }) {
                    Ok(r) => r,
                    Err(e) => {
                        reply.error(Errno::from_i32(e));
                        return;
                    }
                };
                match res {
                    Err(e) => reply.error(Errno::from_i32(e.0)),
                    Ok(n) => {
                        if let Some(mode) = restore_mode {
                            let _ = crate::sys::fs::fchmod(raw_fd, mode);
                        } else {
                            let _ = clear_suid_sgid(raw_fd);
                        }
                        reply.written(n as u32);
                    }
                }
            }
        }
    }

    fn release(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        _flags: OpenFlags,
        _lock_owner: Option<fuser::LockOwner>,
        _flush: bool,
        reply: ReplyEmpty,
    ) {
        let fh = u64::from(fh);
        let had_backing = if let Some(ino) = self.fh_to_ino.write().remove(&fh) {
            let mut backings = self.inode_backings.write();
            if let Some(entry) = backings.get_mut(&ino) {
                entry.1 -= 1;
                if entry.1 == 0 {
                    backings.remove(&ino);
                }
            }
            true
        } else {
            false
        };
        let had_file = self.open_files.write().remove(&fh).is_some();
        if had_file {
            self.busy.closed();
        }
        debug!(
            "release(fh={}, had_backing={}, had_file={})",
            fh, had_backing, had_file
        );
        reply.ok();
    }

    fn statfs(&self, _req: &Request, _ino: INodeNo, reply: ReplyStatfs) {
        debug!("statfs");
        let inner = self.inner.read();
        if inner.layers.is_empty() {
            reply.error(Errno::ENOSYS);
            return;
        }
        let fd = inner.layers[0].root_fd();
        let svfs = match crate::sys::fs::fstatvfs(fd) {
            Ok(s) => s,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let name_max = if svfs.f_namemax > 4 {
            svfs.f_namemax - 4
        } else {
            svfs.f_namemax
        };
        reply.statfs(
            svfs.f_blocks as u64,
            svfs.f_bfree as u64,
            svfs.f_bavail as u64,
            svfs.f_files as u64,
            svfs.f_ffree as u64,
            svfs.f_bsize as u32,
            name_max as u32,
            svfs.f_frsize as u32,
        );
    }

    fn setxattr(
        &self,
        _req: &Request,
        ino: INodeNo,
        name: &OsStr,
        value: &[u8],
        flags: i32,
        _position: u32,
        reply: ReplyEmpty,
    ) {
        // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
        let _held = match crate::quota::hold(name.len() as u64 + value.len() as u64) {
            Ok(h) => h,
            Err(e) => {
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        if self.protected_inode(u64::from(ino)) {
            reply.error(Errno::EPERM);
            return;
        }
        let ino = u64::from(ino);
        let name_str = match name.to_str() {
            Some(n) => n,
            None => {
                reply.error(Errno::EINVAL);
                return;
            }
        };
        debug!("setxattr(ino={}, name={})", ino, name_str);
        if self.config.disable_xattrs {
            reply.error(Errno::ENOSYS);
            return;
        }

        let mut inner = self.inner.write();
        let node_id = match inner.resolve_node_for_write(ino) {
            Ok(id) => id,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        if let Err(e) = inner.get_node_up(node_id) {
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let path = inner.node_path(node_id);
        let (_node, layer) = match inner.node_and_layer(node_id) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let encoded = match xattr::encode_xattr_name(name_str, layer.stat_override_mode()) {
            Some(n) => n,
            None => {
                reply.error(Errno::EPERM);
                return;
            }
        };
        let full_path = crate::sys::openat2::proc_fd_path(inner.layers[0].ds.root_fd(), &path);
        match sxattr::lsetxattr(&full_path, &encoded, value, flags) {
            Ok(()) => reply.ok(),
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn getxattr(&self, _req: &Request, ino: INodeNo, name: &OsStr, size: u32, reply: ReplyXattr) {
        let ino = u64::from(ino);
        debug!("getxattr(ino={}, name={:?}, size={})", ino, name, size);
        let name_str = match name.to_str() {
            Some(n) => n,
            None => {
                reply.error(Errno::EINVAL);
                return;
            }
        };
        if self.config.disable_xattrs {
            reply.error(Errno::ENOTSUP);
            return;
        }

        let inner = self.inner.read();
        let node_id = match inner.resolve_node(ino) {
            Ok(id) => id,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let path = inner.node_path(node_id);
        let (_node, layer) = match inner.node_and_layer(node_id) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let encoded = match xattr::encode_xattr_name(name_str, layer.stat_override_mode()) {
            Some(n) => n,
            None => {
                #[cfg(not(target_os = "android"))]
                reply.error(Errno::ENODATA);

                #[cfg(target_os = "android")]
                reply.error(Errno::ENOENT); // For Android bionic

                return;
            }
        };

        if size == 0 {
            let mut buf = vec![0u8; 65536];
            match layer.ds.getxattr(&path, &encoded, &mut buf) {
                Ok(s) => reply.size(s as u32),
                Err(e) => reply.error(Errno::from_i32(e.0)),
            }
        } else {
            let alloc_size = std::cmp::min(size as usize, 65536);
            let mut buf = vec![0u8; alloc_size];
            match layer.ds.getxattr(&path, &encoded, &mut buf) {
                Ok(s) => {
                    buf.truncate(s);
                    reply.data(&buf);
                }
                Err(e) => reply.error(Errno::from_i32(e.0)),
            }
        }
    }

    fn listxattr(&self, _req: &Request, ino: INodeNo, size: u32, reply: ReplyXattr) {
        let ino = u64::from(ino);
        debug!("listxattr(ino={}, size={})", ino, size);
        if self.config.disable_xattrs {
            reply.error(Errno::ENOTSUP);
            return;
        }

        let inner = self.inner.read();
        let node_id = match inner.resolve_node(ino) {
            Ok(id) => id,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let path = inner.node_path(node_id);
        let (_node, layer) = match inner.node_and_layer(node_id) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let mut buf = vec![
            0u8;
            if size == 0 {
                65536
            } else {
                std::cmp::min(size as usize, 65536)
            }
        ];
        match layer.ds.listxattr(&path, &mut buf) {
            Ok(s) => {
                buf.truncate(s);
                let filtered = xattr::filter_xattr_list(&buf, layer.stat_override_mode());
                if size == 0 {
                    reply.size(filtered.len() as u32);
                } else if filtered.len() > size as usize {
                    reply.error(Errno::ERANGE);
                } else {
                    reply.data(&filtered);
                }
            }
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn removexattr(&self, _req: &Request, ino: INodeNo, name: &OsStr, reply: ReplyEmpty) {
        crate::quota::freed();
        if self.protected_inode(u64::from(ino)) {
            reply.error(Errno::EPERM);
            return;
        }
        let ino = u64::from(ino);
        let name_str = match name.to_str() {
            Some(n) => n,
            None => {
                reply.error(Errno::EINVAL);
                return;
            }
        };
        debug!("removexattr(ino={}, name={})", ino, name_str);
        if self.config.disable_xattrs {
            reply.error(Errno::ENOSYS);
            return;
        }

        let mut inner = self.inner.write();
        let node_id = match inner.resolve_node_for_write(ino) {
            Ok(id) => id,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        if let Err(e) = inner.get_node_up(node_id) {
            reply.error(Errno::from_i32(e.0));
            return;
        }

        let path = inner.node_path(node_id);
        let (_node, layer) = match inner.node_and_layer(node_id) {
            Ok(v) => v,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let encoded = match xattr::encode_xattr_name(name_str, layer.stat_override_mode()) {
            Some(n) => n,
            None => {
                reply.error(Errno::EPERM);
                return;
            }
        };
        let full_path = crate::sys::openat2::proc_fd_path(inner.layers[0].ds.root_fd(), &path);
        match sxattr::lremovexattr(&full_path, &encoded) {
            Ok(()) => reply.ok(),
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn access(&self, _req: &Request, _ino: INodeNo, _mask: fuser::AccessFlags, reply: ReplyEmpty) {
        reply.ok();
    }

    fn create(
        &self,
        req: &Request,
        parent: INodeNo,
        name: &OsStr,
        mode: u32,
        umask: u32,
        flags: i32,
        reply: ReplyCreate,
    ) {
        // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
        let _held = match crate::quota::hold(crate::quota::INODE_COST + name.len() as u64) {
            Ok(h) => h,
            Err(e) => {
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        if self.whiteout_name(name.as_bytes()) {
            reply.error(Errno::EPERM);
            return;
        }
        if self.protected_new(u64::from(parent), name.as_bytes(), false) {
            reply.error(Errno::EPERM);
            return;
        }
        let busy = self.busy.hold();
        let parent = u64::from(parent);
        let name_bytes = name.as_bytes();
        debug!(
            "create(parent={}, name={:?}, mode={:#o})",
            parent,
            String::from_utf8_lossy(name_bytes),
            mode
        );

        let mut inner = self.inner.write();
        if name_bytes.len() > inner.get_fs_namemax() {
            reply.error(Errno::ENAMETOOLONG);
            return;
        }

        let is_whiteout =
            if let Some(eid) = inner.do_lookup_file(parent, Some(name_bytes), &self.config) {
                if !inner.is_whiteout_or_missing(&eid) {
                    reply.error(Errno::EEXIST);
                    return;
                }
                true
            } else {
                // do_lookup_file returns None for whiteouts (they're in the
                // whiteout set, not as nodes). Check the set so the
                // whiteout-aware creation path handles on-disk cleanup.
                let parent_id = inner.lookup_node_id(parent);
                parent_id
                    .and_then(|pid| inner.nodes.get(&pid))
                    .map(|p| p.is_whiteout(name_bytes))
                    .unwrap_or(false)
            };

        let (pnode_id, pnode_path, upper_fd, child_path) =
            match inner.prepare_create_parent(parent, name_bytes, &self.config) {
                Ok(v) => v,
                Err(e) => {
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            };

        #[allow(unused_mut)]
        let mut open_flags = flags | libc::O_CREAT | libc::O_NOFOLLOW;
        open_flags &= !libc::O_DIRECT;
        if self.config.writeback && !crate::quota::active() {
            if (open_flags & libc::O_ACCMODE) == libc::O_WRONLY {
                open_flags = (open_flags & !libc::O_ACCMODE) | libc::O_RDWR;
            }
            open_flags &= !libc::O_APPEND;
        }

        let fd = if !is_whiteout {
            match inner.layers[0].ds.openat(&child_path, open_flags, mode) {
                Ok(f) => f,
                Err(e) => {
                    warn!(
                        "create({}, {:?}): openat failed: {}",
                        parent,
                        String::from_utf8_lossy(name_bytes),
                        e
                    );
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            }
        } else {
            let wd_fd = inner.workdir_fd;
            let (_wd_name, c_wd, wd_file) =
                match crate::copyup::claim_wd_name(&mut inner.wd_counter, |c| {
                    crate::sys::openat2::safe_openat(
                        wd_fd,
                        c.to_bytes(),
                        open_flags | libc::O_EXCL,
                        mode,
                    )
                }) {
                    Ok(v) => v,
                    Err(e) => {
                        reply.error(Errno::from_i32(e.0));
                        return;
                    }
                };
            // Safely resolve destination parent for rename
            let (_dst_guard, dst_dirfd, c_dst_name) = match safe_parent(upper_fd, &child_path) {
                Ok(v) => v,
                Err(e) => {
                    let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            };
            if let Err(e) =
                crate::sys::fs::renameat(inner.workdir_fd, &c_wd, dst_dirfd, &c_dst_name)
            {
                let _ = crate::sys::fs::unlinkat(inner.workdir_fd, &c_wd, 0);
                reply.error(Errno::from_i32(e.0));
                return;
            }
            let _ = whiteout::delete_whiteout(upper_fd, Some(dst_dirfd), &pnode_path, name_bytes);
            // The file claimed in the workdir is the created file: it was
            // opened with the caller's flags, and the rename keeps it open.
            // Reopening it with O_RDWR OR-ed into an O_WRONLY open gave
            // access mode 3 (neither read nor write): every write returned
            // EBADF whenever writeback had not already turned O_WRONLY
            // into O_RDWR (writeback is off with max_upper_bytes).
            wd_file
        };
        // Mode and ACLs while the daemon still owns the file (see
        // init_created_object), then the owner.
        if let Err(e) =
            inner.init_created_object(pnode_id, fd.as_raw_fd(), mode, umask, false, &self.config)
        {
            reply.error(Errno::from_i32(e.0));
            return;
        }
        let host_uid = inner.map_uid(req.uid(), &self.config);
        let host_gid = inner.map_gid(req.gid(), &self.config);
        let _ = crate::sys::fs::fchown(fd.as_raw_fd(), host_uid, host_gid);

        let mut st =
            match inner.layers[0]
                .ds
                .fstat(fd.as_raw_fd(), &child_path, libc::STATX_BASIC_STATS)
            {
                Ok(s) => s,
                Err(e) => {
                    reply.error(Errno::from_i32(e.0));
                    return;
                }
            };

        match inner.create_and_register_child(pnode_id, name_bytes, &st, false) {
            Some((_child_id, fuse_ino)) => {
                inner.present_ids(&mut st, &self.config);
                let owned_fd = fd.into_owned();
                let mut attr = stat_to_attr(&st);
                attr.ino = INodeNo(fuse_ino);
                let mut fuse_flags = FopenFlags::empty();
                if self.config.timeout > 0.0 {
                    fuse_flags |= FopenFlags::FOPEN_KEEP_CACHE;
                }

                if self.passthrough_enabled.load(Ordering::Relaxed) {
                    match reply.open_backing(&owned_fd) {
                        Ok(backing_id) => {
                            let fh = self.next_fh.fetch_add(1, Ordering::Relaxed);
                            let backing_id = Arc::new(backing_id);
                            self.inode_backings
                                .write()
                                .insert(fuse_ino, (Arc::clone(&backing_id), 1));
                            busy.keep();
                            self.open_files.write().insert(fh, Arc::new(owned_fd));
                            self.fh_to_ino.write().insert(fh, fuse_ino);
                            // FOPEN_KEEP_CACHE is incompatible with passthrough
                            reply.created_passthrough(
                                &self.timeout(),
                                &attr,
                                Generation(0),
                                FileHandle(fh),
                                FopenFlags::empty(),
                                &backing_id,
                            );
                            return;
                        }
                        Err(e) => {
                            info!("passthrough disabled at runtime (create): {}", e);
                            self.passthrough_enabled.store(false, Ordering::Relaxed);
                            node::STAT_PASSTHROUGH.store(false, Ordering::Relaxed);
                        }
                    }
                }

                let fh = self.alloc_fh(owned_fd, busy);
                reply.created(
                    &self.timeout(),
                    &attr,
                    Generation(0),
                    FileHandle(fh),
                    fuse_flags,
                );
            }
            None => reply.error(Errno::ENOMEM),
        }
    }

    fn opendir(&self, _req: &Request, ino: INodeNo, _flags: OpenFlags, reply: ReplyOpen) {
        let ino = u64::from(ino);
        debug!("opendir(ino={})", ino);
        // Counted before the inode lock (BusyLock::hold never waits or fails).
        let busy = self.busy.hold();
        let mut inner = self.inner.write();

        if ino == u64::from(INodeNo::ROOT) {
            inner.ensure_root_loaded(&self.config);
        }

        let node_id = match inner.lookup_node_id(ino) {
            Some(id) => id,
            None => {
                reply.error(Errno::ENOENT);
                return;
            }
        };

        if !inner
            .nodes
            .get(&node_id)
            .map(|n| n.is_dir())
            .unwrap_or(false)
        {
            reply.error(Errno::ENOTDIR);
            return;
        }

        if !inner
            .nodes
            .get(&node_id)
            .map(|n| n.is_loaded())
            .unwrap_or(true)
        {
            inner.reload_dir(node_id, &self.config);
        }

        let entries = inner.build_dir_entries(node_id, &self.config);
        let dh = self.alloc_dh(DirHandle { entries }, busy);
        let mut fuse_flags = FopenFlags::empty();
        if self.config.timeout > 0.0 {
            fuse_flags |= FopenFlags::FOPEN_KEEP_CACHE;
        }
        reply.opened(FileHandle(dh), fuse_flags);
    }

    fn readdir(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        mut reply: ReplyDirectory,
    ) {
        let fh = u64::from(fh);
        debug!("readdir(fh={}, offset={})", fh, offset);
        let dirs = self.open_dirs.read();
        let dh = match dirs.get(&fh) {
            Some(d) => d,
            None => {
                reply.error(Errno::EBADF);
                return;
            }
        };
        let offset = offset as usize;
        for (i, entry) in dh.entries.iter().enumerate().skip(offset) {
            let kind = mode_to_filetype(entry.mode);
            if reply.add(
                INodeNo(entry.ino),
                (i + 1) as u64,
                kind,
                OsStr::from_bytes(&entry.name),
            ) {
                break;
            }
        }
        reply.ok();
    }

    fn readdirplus(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        mut reply: ReplyDirectoryPlus,
    ) {
        let fh = u64::from(fh);
        debug!("readdirplus(fh={}, offset={})", fh, offset);
        let dirs = self.open_dirs.read();
        let dh = match dirs.get(&fh) {
            Some(d) => d,
            None => {
                reply.error(Errno::EBADF);
                return;
            }
        };
        let offset = offset as usize;
        let ttl = Duration::from_secs_f64(self.config.timeout);

        // Collect entries we need to emit (clone to release dirs lock before taking inner lock)
        let entries: Vec<_> = dh
            .entries
            .iter()
            .enumerate()
            .skip(offset)
            .map(|(i, e)| (i, e.name.clone(), e.ino, e.mode, e.attr, e.node_id))
            .collect();
        drop(dirs);

        // Register entries in inode table so FUSE inodes match what lookup would return
        let mut inner = self.inner.write();
        for (i, name, raw_ino, mode, attr, node_id) in &entries {
            let fuse_ino = if let Some(nid) = node_id {
                if let Some(node) = inner.nodes.get(nid) {
                    let tmp_ino = node.tmp_ino;
                    let tmp_dev = node.tmp_dev;
                    let nmode = node.mode;
                    let is_lower = inner.layers[node.layer_idx].low;
                    let oi = &mut *inner;
                    if let Some((ino_val, key)) = oi
                        .inodes
                        .register(&oi.nodes, *nid, tmp_ino, tmp_dev, nmode, is_lower)
                    {
                        oi.inodes.inc_lookup(&key);
                        ino_val
                    } else {
                        *raw_ino
                    }
                } else {
                    *raw_ino
                }
            } else {
                *raw_ino
            };

            let mut a = match attr {
                Some(a) => *a,
                None => FileAttr {
                    ino: INodeNo(fuse_ino),
                    size: 0,
                    blocks: 0,
                    atime: UNIX_EPOCH,
                    mtime: UNIX_EPOCH,
                    ctime: UNIX_EPOCH,
                    crtime: UNIX_EPOCH,
                    kind: mode_to_filetype(*mode),
                    perm: 0o755,
                    nlink: 1,
                    uid: 0,
                    gid: 0,
                    rdev: 0,
                    blksize: 4096,
                    flags: 0,
                },
            };
            a.ino = INodeNo(fuse_ino);
            let entry_ttl = if inner.inodes.is_underlying_hardlink(fuse_ino) {
                Duration::ZERO
            } else {
                ttl
            };
            if reply.add(
                INodeNo(fuse_ino),
                (*i + 1) as u64,
                OsStr::from_bytes(name),
                &entry_ttl,
                &a,
                Generation(0),
            ) {
                break;
            }
        }
        reply.ok();
    }

    fn releasedir(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        _flags: OpenFlags,
        reply: ReplyEmpty,
    ) {
        let fh = u64::from(fh);
        debug!("releasedir(fh={})", fh);
        if self.open_dirs.write().remove(&fh).is_some() {
            self.busy.closed();
        }
        reply.ok();
    }

    fn fsync(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        datasync: bool,
        reply: ReplyEmpty,
    ) {
        let fh = u64::from(fh);
        debug!("fsync(fh={}, datasync={})", fh, datasync);
        if !self.config.fsync {
            reply.error(Errno::ENOSYS);
            return;
        }
        match self.get_file(fh) {
            Some(fd) => {
                let result = if datasync {
                    crate::sys::io::fdatasync(fd.as_raw_fd())
                } else {
                    crate::sys::io::fsync(fd.as_raw_fd())
                };
                match result {
                    Err(e) => reply.error(Errno::from_i32(e.0)),
                    Ok(()) => reply.ok(),
                }
            }
            None => reply.error(Errno::EBADF),
        }
    }

    fn fsyncdir(
        &self,
        _req: &Request,
        ino: INodeNo,
        _fh: FileHandle,
        datasync: bool,
        reply: ReplyEmpty,
    ) {
        let ino = u64::from(ino);
        debug!("fsyncdir(ino={}, datasync={})", ino, datasync);
        if !self.config.fsync {
            reply.error(Errno::ENOSYS);
            return;
        }

        let inner = self.inner.read();
        let node_id = match inner.resolve_node(ino) {
            Ok(id) => id,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let node = match inner.node(&node_id) {
            Ok(n) => n,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };

        if node.layer_idx != 0 || inner.layers.first().map(|l| l.low).unwrap_or(true) {
            reply.ok();
            return;
        }

        let path = inner.node_path(node_id);
        let layer = match inner.layer(node.layer_idx) {
            Ok(l) => l,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        match crate::sys::openat2::safe_openat(
            layer.root_fd(),
            &path,
            libc::O_NOFOLLOW | libc::O_DIRECTORY,
            0,
        ) {
            Ok(fd) => {
                let result = if datasync {
                    crate::sys::io::fdatasync(fd.as_raw_fd())
                } else {
                    crate::sys::io::fsync(fd.as_raw_fd())
                };
                match result {
                    Err(e) => reply.error(Errno::from_i32(e.0)),
                    Ok(()) => reply.ok(),
                }
            }
            Err(e) => reply.error(Errno::from_i32(e.0)),
        }
    }

    fn fallocate(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        length: u64,
        mode: i32,
        reply: ReplyEmpty,
    ) {
        let fh = u64::from(fh);
        debug!(
            "fallocate(fh={}, offset={}, length={}, mode={})",
            fh, offset, length, mode
        );
        match self.get_file(fh) {
            None => reply.error(Errno::EBADF),
            Some(fd) => {
                // A hole punch allocates nothing (metered() sees the release).
                let growth_len = if mode & libc::FALLOC_FL_PUNCH_HOLE != 0 {
                    0
                } else {
                    length
                };
                let res = match metered(fd.as_raw_fd(), offset, growth_len, || {
                    crate::sys::fs::fallocate(fd.as_raw_fd(), mode, offset as i64, length as i64)
                }) {
                    Ok(r) => r,
                    Err(e) => {
                        reply.error(Errno::from_i32(e));
                        return;
                    }
                };
                match res {
                    Err(e) => reply.error(Errno::from_i32(e.0)),
                    Ok(()) => {
                        let _ = clear_suid_sgid(fd.as_raw_fd());
                        reply.ok();
                    }
                }
            }
        }
    }

    fn lseek(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: i64,
        whence: i32,
        reply: ReplyLseek,
    ) {
        let fh = u64::from(fh);
        debug!("lseek(fh={}, offset={}, whence={})", fh, offset, whence);
        match self.get_file(fh) {
            None => reply.error(Errno::EBADF),
            Some(fd) => match crate::sys::io::lseek(fd.as_raw_fd(), offset, whence) {
                Ok(pos) => reply.offset(pos),
                Err(e) => reply.error(Errno::from_i32(e.0)),
            },
        }
    }

    fn copy_file_range(
        &self,
        _req: &Request,
        _ino_in: INodeNo,
        fh_in: FileHandle,
        offset_in: u64,
        _ino_out: INodeNo,
        fh_out: FileHandle,
        offset_out: u64,
        len: u64,
        _flags: fuser::CopyFileRangeFlags,
        reply: ReplyWrite,
    ) {
        let fh_in = u64::from(fh_in);
        let fh_out = u64::from(fh_out);
        debug!(
            "copy_file_range(fh_in={}, fh_out={}, len={})",
            fh_in, fh_out, len
        );
        let fd_in = match self.get_file(fh_in) {
            Some(f) => f,
            None => {
                reply.error(Errno::EBADF);
                return;
            }
        };
        let fd_out = match self.get_file(fh_out) {
            Some(f) => f,
            None => {
                reply.error(Errno::EBADF);
                return;
            }
        };
        let mut off_in = offset_in as i64;
        let mut off_out = offset_out as i64;
        let capped_len = std::cmp::min(len, u32::MAX as u64) as usize;
        let res = match metered(fd_out.as_raw_fd(), offset_out, capped_len as u64, || {
            crate::sys::io::copy_file_range(
                fd_in.as_raw_fd(),
                &mut off_in,
                fd_out.as_raw_fd(),
                &mut off_out,
                capped_len,
            )
        }) {
            Ok(r) => r,
            Err(e) => {
                reply.error(Errno::from_i32(e));
                return;
            }
        };
        match res {
            Err(e) => reply.error(Errno::from_i32(e.0)),
            Ok(n) => {
                let _ = clear_suid_sgid(fd_out.as_raw_fd());
                reply.written(std::cmp::min(n, u32::MAX as usize) as u32);
            }
        }
    }

    fn ioctl(
        &self,
        _req: &Request,
        ino: INodeNo,
        fh: FileHandle,
        flags: fuser::IoctlFlags,
        cmd: u32,
        in_data: &[u8],
        out_size: u32,
        reply: ReplyIoctl,
    ) {
        let ino = u64::from(ino);
        let fh = u64::from(fh);
        debug!("ioctl(ino={}, fh={}, cmd={})", ino, fh, cmd);

        if flags.contains(fuser::IoctlFlags::FUSE_IOCTL_COMPAT) {
            reply.error(Errno::ENOSYS);
            return;
        }

        let mut inner = self.inner.write();

        let node_id = match inner.resolve_node(ino) {
            Ok(id) => id,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };

        let cmd_ioctl = cmd as libc::Ioctl;
        let mut val: libc::c_long = 0;
        let is_set = cmd_ioctl == libc::FS_IOC_SETVERSION || cmd_ioctl == libc::FS_IOC_SETFLAGS;
        let is_get = cmd_ioctl == libc::FS_IOC_GETVERSION || cmd_ioctl == libc::FS_IOC_GETFLAGS;

        if !is_set && !is_get {
            reply.error(Errno::ENOSYS);
            return;
        }

        if is_set {
            if let Err(e) = inner.get_node_up(node_id) {
                reply.error(Errno::from_i32(e.0));
                return;
            }
            if in_data.len() >= std::mem::size_of::<libc::c_long>() {
                match in_data[..std::mem::size_of::<libc::c_long>()].try_into() {
                    Ok(bytes) => val = libc::c_long::from_ne_bytes(bytes),
                    Err(_) => {
                        reply.error(Errno::EINVAL);
                        return;
                    }
                }
            }
        }

        let node_path = inner.node_path(node_id);
        let node = match inner.node(&node_id) {
            Ok(n) => n,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let is_dir = node.is_dir();
        let layer_idx = node.layer_idx;

        if is_get
            && !is_dir
            && fh != 0
            && let Some(f) = self.get_file(fh)
        {
            #[cfg(not(target_os = "android"))]
            let cmd = cmd_ioctl;

            #[cfg(target_os = "android")]
            let cmd = cmd_ioctl as libc::c_ulong;

            if let Err(e) = crate::sys::io::ioctl_long(f.as_raw_fd(), cmd, &mut val) {
                reply.error(Errno::from_i32(e.0));
            } else if out_size > 0 {
                reply.ioctl(0, &val.to_ne_bytes());
            } else {
                reply.ioctl(0, &[]);
            }
            return;
        }

        let layer = match inner.layer(layer_idx) {
            Ok(l) => l,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };
        let opened = match layer
            .ds
            .openat(&node_path, libc::O_RDONLY | libc::O_NONBLOCK, 0o755)
        {
            Ok(f) => f,
            Err(e) => {
                reply.error(Errno::from_i32(e.0));
                return;
            }
        };

        #[cfg(not(target_os = "android"))]
        let cmd = cmd_ioctl;

        #[cfg(target_os = "android")]
        let cmd = cmd_ioctl as libc::c_ulong;

        if let Err(e) = crate::sys::io::ioctl_long(opened.as_raw_fd(), cmd, &mut val) {
            reply.error(Errno::from_i32(e.0));
        } else if out_size > 0 {
            reply.ioctl(0, &val.to_ne_bytes());
        } else {
            reply.ioctl(0, &[]);
        }
    }
}

/// Apply stat override from xattr if the layer has a stat_override_mode set.
/// Only applies to regular files and directories (matching C behavior).
/// Format: "uid:gid:mode" or "uid:gid:mode:type"
fn override_mode(layer: &OvlLayer, fd: RawFd, path: &[u8], st: &mut libc::stat) -> FsResult<()> {
    let file_type = st.st_mode & libc::S_IFMT;
    if file_type != libc::S_IFDIR && file_type != libc::S_IFREG {
        return Ok(());
    }

    let xattr_name = match layer.stat_override_mode() {
        StatOverrideMode::None => return Ok(()),
        StatOverrideMode::User | StatOverrideMode::Containers => {
            datasource::XATTR_OVERRIDE_CONTAINERS_STAT
        }
        StatOverrideMode::Privileged => datasource::XATTR_PRIVILEGED_OVERRIDE_STAT,
    };

    let mut buf = [0u8; 64];
    let len = if fd >= 0 {
        match sxattr::fgetxattr(fd, xattr_name, &mut buf) {
            Ok(n) => n,
            Err(e) if e.0 == libc::ENODATA || e.0 == libc::ENOTSUP => return Ok(()),
            Err(e) => return Err(e),
        }
    } else {
        match layer.ds.getxattr(path, xattr_name, &mut buf) {
            Ok(n) => n,
            Err(e) if e.0 == libc::ENODATA || e.0 == libc::ENOTSUP => return Ok(()),
            Err(e) => return Err(e),
        }
    };

    let s = std::str::from_utf8(&buf[..len]).map_err(|_| FsError(libc::EINVAL))?;
    parse_and_apply_override(s, st)
}

/// Parse uid, gid, mode from an existing override xattr string,
/// falling back to the stat struct values if parsing fails.
fn parse_override_fields(s: &str, st: &libc::stat) -> (u32, u32, u32) {
    let parts: Vec<&str> = s.splitn(4, ':').collect();
    if parts.len() < 3 {
        return (st.st_uid, st.st_gid, st.st_mode & 0o7777);
    }
    let uid = parts[0].parse().unwrap_or(st.st_uid);
    let gid = parts[1].parse().unwrap_or(st.st_gid);
    let mode = u32::from_str_radix(parts[2], 8).unwrap_or(st.st_mode & 0o7777);
    (uid, gid, mode)
}

/// Parse "uid:gid:mode[:type]" and apply to stat struct.
fn parse_and_apply_override(s: &str, st: &mut libc::stat) -> FsResult<()> {
    let parts: Vec<&str> = s.splitn(4, ':').collect();
    if parts.len() < 3 {
        return Err(FsError(libc::EINVAL));
    }

    let uid: u32 = parts[0].parse().map_err(|_| FsError(libc::EINVAL))?;
    let gid: u32 = parts[1].parse().map_err(|_| FsError(libc::EINVAL))?;
    let mode: u32 = u32::from_str_radix(parts[2], 8).map_err(|_| FsError(libc::EINVAL))?;

    let final_mode = if parts.len() == 4 {
        let type_str = parts[3];
        if type_str.starts_with("dir") {
            mode | libc::S_IFDIR
        } else if type_str.starts_with("file") {
            mode | libc::S_IFREG
        } else if type_str.starts_with("symlink") {
            mode | libc::S_IFLNK
        } else if type_str.starts_with("pipe") {
            mode | libc::S_IFIFO
        } else if type_str.starts_with("socket") {
            mode | libc::S_IFSOCK
        } else if let Some(rest) = type_str.strip_prefix("block") {
            if let Some(dev) = parse_device(rest) {
                st.st_rdev = dev;
            }
            mode | libc::S_IFBLK
        } else if let Some(rest) = type_str.strip_prefix("char") {
            if let Some(dev) = parse_device(rest) {
                st.st_rdev = dev;
            }
            mode | libc::S_IFCHR
        } else {
            return Err(FsError(libc::EINVAL));
        }
    } else {
        mode | (st.st_mode & libc::S_IFMT)
    };

    st.st_uid = uid;
    st.st_gid = gid;
    st.st_mode = final_mode;
    Ok(())
}

/// Parse "MAJ:MIN" device string into a dev_t.
fn parse_device(s: &str) -> Option<u64> {
    let parts: Vec<&str> = s.splitn(2, ':').collect();
    if parts.len() != 2 {
        return None;
    }
    let major: u32 = parts[0].parse().ok()?;
    let minor: u32 = parts[1].parse().ok()?;
    Some(libc::makedev(major, minor))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn acl(entries: &[(u16, u16, u32)]) -> Vec<u8> {
        let mut v = 2u32.to_le_bytes().to_vec();
        for &(tag, perm, id) in entries {
            v.extend_from_slice(&tag.to_le_bytes());
            v.extend_from_slice(&perm.to_le_bytes());
            v.extend_from_slice(&id.to_le_bytes());
        }
        v
    }

    /// acl_create_masq follows the kernel's posix_acl_create_masq; the
    /// expected values are what tmpfs gives for the same default ACL
    /// (tests/test-cap-recreate-5-default-acl.sh compares the two live).
    #[test]
    fn acl_create_masq_like_kernel() {
        const ID: u32 = u32::MAX; // ACL_UNDEFINED_ID
        // u::rwx,u:0:rwx,g::r-x,m::rwx,o::--- ; file 0666 -> 0660, mask rw-
        let d = acl(&[
            (1, 7, ID),
            (2, 7, 0),
            (4, 5, ID),
            (0x10, 7, ID),
            (0x20, 0, ID),
        ]);
        let (a, mode, ext) = acl_create_masq(&d, 0o666).unwrap();
        assert_eq!((mode, ext), (0o660, true));
        assert_eq!(
            a,
            acl(&[
                (1, 6, ID),
                (2, 7, 0),
                (4, 5, ID),
                (0x10, 6, ID),
                (0x20, 0, ID)
            ])
        );
        // directory 0777 -> 0770, mask rwx
        assert_eq!(acl_create_masq(&d, 0o777).unwrap().1, 0o770);
        // minimal ACL u::rwx,g::rwx,o::r-x: file 0666 -> 0664, no ACL stored
        let m = acl(&[(1, 7, ID), (4, 7, ID), (0x20, 5, ID)]);
        assert_eq!(
            acl_create_masq(&m, 0o666).map(|r| (r.1, r.2)),
            Some((0o664, false))
        );
        // malformed: wrong version, truncated entry, unknown tag
        let mut bad = m.clone();
        bad[0] = 1;
        assert!(acl_create_masq(&bad, 0o666).is_none());
        assert!(acl_create_masq(&m[..m.len() - 1], 0o666).is_none());
        assert!(acl_create_masq(&acl(&[(0x40, 7, ID)]), 0o666).is_none());
    }

    /// first_free_wd_number: one past the highest all-digit name, other names
    /// ignored; the scan of 10 000 entries is timed (printed, see the
    /// folder-fixes report: the mount-time cost of the scan).
    #[test]
    fn test_first_free_wd_number() {
        use std::os::fd::AsRawFd;
        let dir = std::env::temp_dir().join(format!("wd-scan-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let open = || std::fs::File::open(&dir).unwrap();
        assert_eq!(first_free_wd_number(open().as_raw_fd()), 1);
        for n in 1..=10_000u32 {
            if n % 2 == 0 {
                std::fs::create_dir(dir.join(n.to_string())).unwrap();
            } else {
                std::fs::File::create(dir.join(n.to_string())).unwrap();
            }
        }
        std::fs::File::create(dir.join("99999x")).unwrap();
        std::fs::File::create(dir.join("index")).unwrap();
        let f = open();
        let t = std::time::Instant::now();
        let next = first_free_wd_number(f.as_raw_fd());
        let took = t.elapsed();
        eprintln!("first_free_wd_number: 10002 entries scanned in {:?}", took);
        std::fs::remove_dir_all(&dir).unwrap();
        assert_eq!(next, 10_001);
        assert_eq!(first_free_wd_number(-1), 1);
    }

    #[test]
    fn test_parse_override_3_fields() {
        let mut st = crate::sys::fs::zeroed_stat();
        st.st_mode = libc::S_IFREG | 0o644;
        parse_and_apply_override("1000:1000:755", &mut st).unwrap();
        assert_eq!(st.st_uid, 1000);
        assert_eq!(st.st_gid, 1000);
        assert_eq!(st.st_mode, libc::S_IFREG | 0o755);
    }

    #[test]
    fn test_parse_override_with_dir_type() {
        let mut st = crate::sys::fs::zeroed_stat();
        st.st_mode = libc::S_IFREG | 0o644;
        parse_and_apply_override("0:0:755:dir", &mut st).unwrap();
        assert_eq!(st.st_uid, 0);
        assert_eq!(st.st_gid, 0);
        assert_eq!(st.st_mode, libc::S_IFDIR | 0o755);
    }

    #[test]
    fn test_parse_override_with_file_type() {
        let mut st = crate::sys::fs::zeroed_stat();
        st.st_mode = libc::S_IFDIR | 0o755;
        parse_and_apply_override("500:500:644:file", &mut st).unwrap();
        assert_eq!(st.st_uid, 500);
        assert_eq!(st.st_gid, 500);
        assert_eq!(st.st_mode, libc::S_IFREG | 0o644);
    }

    #[test]
    fn test_parse_override_block_device() {
        let mut st = crate::sys::fs::zeroed_stat();
        st.st_mode = libc::S_IFREG | 0o644;
        parse_and_apply_override("0:0:660:block8:0", &mut st).unwrap();
        assert_eq!(st.st_uid, 0);
        assert_eq!(st.st_gid, 0);
        assert_eq!(st.st_mode, libc::S_IFBLK | 0o660);
        assert_eq!(libc::major(st.st_rdev), 8);
        assert_eq!(libc::minor(st.st_rdev), 0);
    }

    #[test]
    fn test_parse_override_char_device() {
        let mut st = crate::sys::fs::zeroed_stat();
        st.st_mode = libc::S_IFREG | 0o644;
        parse_and_apply_override("0:6:666:char1:3", &mut st).unwrap();
        assert_eq!(st.st_uid, 0);
        assert_eq!(st.st_gid, 6);
        assert_eq!(st.st_mode, libc::S_IFCHR | 0o666);
        assert_eq!(libc::major(st.st_rdev), 1);
        assert_eq!(libc::minor(st.st_rdev), 3);
    }

    #[test]
    fn test_parse_override_symlink() {
        let mut st = crate::sys::fs::zeroed_stat();
        st.st_mode = libc::S_IFREG | 0o644;
        parse_and_apply_override("0:0:777:symlink", &mut st).unwrap();
        assert_eq!(st.st_mode, libc::S_IFLNK | 0o777);
    }

    #[test]
    fn test_parse_override_invalid_too_few_fields() {
        let mut st = crate::sys::fs::zeroed_stat();
        assert!(parse_and_apply_override("1000:1000", &mut st).is_err());
    }

    #[test]
    fn test_parse_override_invalid_type() {
        let mut st = crate::sys::fs::zeroed_stat();
        assert!(parse_and_apply_override("0:0:644:bogus", &mut st).is_err());
    }

    #[test]
    fn test_parse_override_invalid_uid() {
        let mut st = crate::sys::fs::zeroed_stat();
        assert!(parse_and_apply_override("abc:0:644", &mut st).is_err());
    }

    #[test]
    fn test_parse_device() {
        let dev = parse_device("8:0").unwrap();
        assert_eq!(libc::major(dev), 8);
        assert_eq!(libc::minor(dev), 0);

        let dev = parse_device("1:3").unwrap();
        assert_eq!(libc::major(dev), 1);
        assert_eq!(libc::minor(dev), 3);

        assert!(parse_device("").is_none());
        assert!(parse_device("abc").is_none());
    }
}

/// The st_ino private_lower_links reports for the lower file at PATH: an
/// FNV-1a hash of the path in 0x4000.. (bit 62 set, bit 63 clear: apart
/// from the inode table's fallback range 0x8000..).
fn private_lower_ino(path: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for b in path.iter().skip_while(|&&b| b == b'/') {
        h ^= *b as u64;
        h = h.wrapping_mul(0x0000_0100_0000_01b3);
    }
    (h & 0x3fff_ffff_ffff_ffff) | 0x4000_0000_0000_0000
}

/// The st_ino private_lower_links reports for an upper regular file: its
/// own inode, mapped below 2^62 (bits 62 and 63 clear), so it can never
/// equal a lower file's path inode (private_lower_ino: bit 62 set, bit 63
/// clear). A raw inode at or above 2^62, or a hashed one (layers on several
/// devices), is folded into the range.
fn private_upper_ino(ino: u64, dev: u64, same_device: bool) -> u64 {
    let v = crate::node::compute_fuse_ino(ino, dev, same_device);
    if v < (1 << 62) {
        v
    } else {
        ((v ^ (v >> 62)) & ((1 << 62) - 1)).max(2)
    }
}

#[cfg(test)]
mod private_ino_tests {
    use super::{private_lower_ino, private_upper_ino};

    #[test]
    fn ranges_are_disjoint() {
        for p in [&b"a"[..], b"/a/b", b"examples/deep/x/e0.txt", b""] {
            let l = private_lower_ino(p);
            assert_eq!(l >> 62, 1, "lower {:x}", l);
        }
        for (ino, dev, same) in [
            (0u64, 0u64, true),
            (12, 3, true),
            (u64::MAX, 7, true),
            (1 << 62, 1, true),
            (u64::MAX, 7, false),
            (12345, 0xfd00, false),
        ] {
            let u = private_upper_ino(ino, dev, same);
            assert!(u < (1 << 62) && u >= 2, "upper {:x} from {:x}", u, ino);
        }
    }
}

/// An overlay path without its leading '/'.
fn trim_rel(path: &[u8]) -> &[u8] {
    let mut p = path;
    while let [b'/', rest @ ..] = p {
        p = rest;
    }
    p
}

/// PATH with `.` and `..` components resolved lexically.
fn lexical_normalize(path: &std::path::Path) -> std::path::PathBuf {
    let mut out = std::path::PathBuf::new();
    for c in path.components() {
        match c {
            std::path::Component::ParentDir => {
                out.pop();
            }
            std::path::Component::CurDir => {}
            c => out.push(c),
        }
    }
    out
}

/// How a trash entry is made (trash_plan).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum KeepKind {
    /// A hard link to the upper file (one link, or no data: FIFO, socket,
    /// device).
    Link,
    /// A new symlink with the same target (a symlink with more links).
    Symlink,
    /// A copy of a regular file's data (more links, or before truncation).
    Copy,
}

/// What keeping one upper file takes: its upper path, its overlay path
/// (bytes, never re-encoded), and its identity when planned
/// (dev, ino, size, mtime, mtime_nsec).
#[derive(Debug)]
struct KeepPlan {
    src: std::path::PathBuf,
    rel: Vec<u8>,
    kind: KeepKind,
    size: u64,
    ident: (u64, u64, u64, i64, i64),
}

/// A trash entry made (and counted) whose operation may still fail: then
/// removed again (trash_discard). STAMP None: nothing was kept.
#[derive(Debug)]
struct Staged {
    plan: KeepPlan,
    stamp: Option<String>,
}

/// Copy the regular file SRC to the new file DST (same mode), checking that
/// SRC is still the file planned (IDENT: dev, ino) and regular. Opened with
/// O_NONBLOCK and O_NOFOLLOW: nothing here can wait for another process.
/// SYNC: the copy's data reaches the disk before this returns.
fn trash_copy_regular(
    src: &std::path::Path,
    dst: &std::path::Path,
    ident: (u64, u64, u64, i64, i64),
    sync: bool,
) -> std::io::Result<u64> {
    use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
    let mut from = std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NONBLOCK | libc::O_NOFOLLOW)
        .open(src)?;
    let m = from.metadata()?;
    if !m.file_type().is_file() || (m.dev(), m.ino()) != (ident.0, ident.1) {
        return Err(std::io::Error::from_raw_os_error(libc::EAGAIN));
    }
    let mut to = std::fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(m.mode() & 0o7777)
        .open(dst)?;
    let n = std::io::copy(&mut from, &mut to)?;
    if sync {
        to.sync_all()?;
    }
    Ok(n)
}

/// fsync the directories from DST's parent up to TRASH (the entry's new
/// names), so an unclean reset after the original's removal finds the kept
/// file.
fn trash_sync_dirs(trash: &std::path::Path, dst: &std::path::Path) -> std::io::Result<()> {
    let mut d = dst.parent();
    while let Some(dir) = d {
        std::fs::File::open(dir)?.sync_all()?;
        if dir == trash {
            break;
        }
        d = dir.parent();
    }
    Ok(())
}

/// Record an eviction (an entry removed to make room) in <trash>.log.
fn trash_log_eviction(trash: &str, stamp: &str, bytes: u64) {
    use std::io::Write;
    if let Ok(mut log) = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(format!("{}.log", trash))
    {
        let _ = writeln!(
            log,
            "{{\"evicted\": \"{}\", \"bytes\": {}, \"class\": \"in-git\"}}",
            stamp, bytes
        );
    }
    warn!(
        "trash: evicted {} ({} bytes, its content is in git) to stay within trash_max",
        stamp, bytes
    );
}

/// Record a removal refused because its file does not fit in the trash.
fn trash_log_refused(trash: &str, rel: &[u8], bytes: u64, max: u64, kept: &TrashHolding) {
    use std::io::Write;
    let shown = String::from_utf8_lossy(rel);
    if let Ok(mut log) = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(format!("{}.log", trash))
    {
        let _ = writeln!(
            log,
            "{{\"refused\": {:?}, \"bytes\": {}, \"trash_max\": {}, \"short_by\": {}, \"precious\": [{}, {}], \"unclassified\": [{}, {}], \"in_git\": [{}, {}]}}",
            shown,
            bytes,
            max,
            kept.short_by(bytes, max),
            kept.precious.0,
            kept.precious.1,
            kept.unclassified.0,
            kept.unclassified.1,
            kept.in_git.0,
            kept.in_git.1
        );
    }
}

/// What the trash holds, as (count, bytes) per class of entry.
struct TrashHolding {
    precious: (u64, u64),
    unclassified: (u64, u64),
    in_git: (u64, u64),
}

impl TrashHolding {
    fn of(entries: &TrashEntries) -> Self {
        let mut h = TrashHolding {
            precious: (0, 0),
            unclassified: (0, 0),
            in_git: (0, 0),
        };
        for e in entries.values() {
            let slot = match e.class {
                Some(TrashClass::InGit) => &mut h.in_git,
                Some(TrashClass::Precious) => &mut h.precious,
                None => &mut h.unclassified,
            };
            slot.0 += 1;
            slot.1 += e.bytes;
        }
        h
    }

    /// Entries never evicted (precious, unclassified).
    fn fixed_count(&self) -> u64 {
        self.precious.0 + self.unclassified.0
    }

    fn fixed_bytes(&self) -> u64 {
        self.precious.1 + self.unclassified.1
    }

    /// How many bytes an entry of BYTES lacks under MAX once every
    /// evictable entry is gone.
    fn short_by(&self, bytes: u64, max: u64) -> u64 {
        (self.fixed_bytes() + bytes).saturating_sub(max)
    }
}

/// A trash entry's class (trash_classifier).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum TrashClass {
    /// Its content is a blob in the worktree's git repository: evictable,
    /// oldest first.
    InGit,
    /// Its content is not in git (a changed tracked file, an untracked or
    /// ignored file, a symlink, a special file): never evicted.
    Precious,
}

/// One trash entry (a <ns>-<seq> directory holding one file at REL).
#[derive(Debug)]
struct TrashEntry {
    bytes: u64,
    /// The overlay path, as bytes (names need not be UTF-8).
    rel: Vec<u8>,
    /// None: not classified yet, or git failed or timed out (retried on the
    /// next round): precious until then.
    class: Option<TrashClass>,
}

/// Whether NEED more bytes fit in MAX once every evictable (in-git) entry is
/// gone, i.e. whether evicting could ever make room for them. Precious and
/// unclassified entries are never evicted, so they count as fixed. The
/// oversize exception (one entry larger than MAX kept into an otherwise empty
/// trash) is the caller's: it holds only when nothing else would remain.
fn trash_fits_after_eviction(entries: &TrashEntries, need: u64, max: u64) -> bool {
    let fixed: u64 = entries
        .values()
        .filter(|e| e.class != Some(TrashClass::InGit))
        .map(|e| e.bytes)
        .sum();
    let fixed_count = entries
        .values()
        .filter(|e| e.class != Some(TrashClass::InGit))
        .count() as u64;
    fixed + need <= max || fixed_count == 0
}

/// Evict in-git entries, oldest first, until NEED more bytes fit in MAX or
/// none is left. Precious and unclassified entries are never evicted. Callers
/// must have checked trash_fits_after_eviction first: evicting when the
/// removal is going to be refused anyway would lose recoverable deleted files
/// for nothing.
fn trash_make_room(trash: &str, entries: &mut TrashEntries, need: u64, max: u64) {
    while trash_bytes(entries) + need > max {
        let Some(stamp) = entries
            .iter()
            .filter(|(_, e)| e.class == Some(TrashClass::InGit))
            .min_by(|a, b| stamp_order(a.0, b.0))
            .map(|(k, _)| k.clone())
        else {
            return;
        };
        let Some(e) = entries.remove(&stamp) else {
            return;
        };
        match std::fs::remove_dir_all(std::path::Path::new(trash).join(&stamp)) {
            Ok(()) => trash_log_eviction(trash, &stamp, e.bytes),
            Err(err) if err.kind() == std::io::ErrorKind::NotFound => {}
            Err(err) => warn!(
                "trash: evicting {} failed ({}); it is no longer counted",
                stamp, err
            ),
        }
    }
}

/// Stamps by sequence (the version order), then by name.
fn stamp_order(a: &str, b: &str) -> std::cmp::Ordering {
    stamp_seq(a).cmp(&stamp_seq(b)).then_with(|| a.cmp(b))
}

/// The trash's entries by stamp: the mount's own accounting.
type TrashEntries = std::collections::BTreeMap<String, TrashEntry>;

fn trash_bytes(entries: &TrashEntries) -> u64 {
    entries.values().map(|e| e.bytes).sum()
}

/// Consume the reports of the client's expiry: <trash>.expired.d/<name>,
/// each file one `{"expired": "<stamp>", "bytes": N}` (N: the bytes it
/// removed), written whole and renamed into place, so no report is lost
/// or read half-written; names starting with '.' are still being written.
/// A file is removed after it is read. The reported bytes leave the
/// accounting; an entry whose bytes are all reported (or whose directory
/// is gone) leaves it entirely.
fn trash_consume_expired(trash: &str, entries: &mut TrashEntries) {
    let dir = format!("{}.expired.d", trash);
    let Ok(rd) = std::fs::read_dir(&dir) else {
        return;
    };
    for f in rd.flatten() {
        if f.file_name().to_string_lossy().starts_with('.') {
            continue;
        }
        let text = std::fs::read_to_string(f.path()).unwrap_or_default();
        let _ = std::fs::remove_file(f.path());
        for line in text.lines() {
            let field = |key: &str| -> Option<&str> {
                let at = line.find(&format!("\"{}\":", key))? + key.len() + 3;
                let rest = line[at..].trim_start().trim_start_matches('"');
                Some(
                    &rest[..rest
                        .find(|c: char| c == '"' || c == ',' || c == '}')
                        .unwrap_or(rest.len())],
                )
            };
            let (Some(stamp), Some(bytes)) = (
                field("expired"),
                field("bytes").and_then(|b| b.trim().parse::<u64>().ok()),
            ) else {
                warn!(
                    "trash: ignoring a malformed expiry report {}: {}",
                    f.path().display(),
                    line
                );
                continue;
            };
            let gone = !std::path::Path::new(trash).join(stamp).exists();
            if let Some(e) = entries.get_mut(stamp) {
                e.bytes = e.bytes.saturating_sub(bytes);
                if e.bytes == 0 || gone {
                    entries.remove(stamp);
                }
            }
        }
    }
}

/// Every git run of the classifier is bounded: a git directory on a
/// stalled disk must not hold the classification of later entries forever.
const GIT_LIMIT: std::time::Duration = std::time::Duration::from_secs(5);

/// How often entries left unclassified (git failed or timed out) are
/// retried.
const CLASSIFY_RETRY: std::time::Duration = std::time::Duration::from_secs(2);

/// The trash state shared by the requests and the classifying thread.
struct TrashShared {
    entries: parking_lot::Mutex<Option<TrashEntries>>,
    /// (work is waiting, precious entries should be checked again).
    wake: parking_lot::Mutex<(bool, bool)>,
    cv: parking_lot::Condvar,
    /// Classification rounds completed (waited on by a removal that only
    /// fits once pending entries are classified).
    rounds: parking_lot::Mutex<u64>,
    round_done: parking_lot::Condvar,
    trash: Option<String>,
    mountpoint: Option<String>,
    /// git_refs=: the refs whose trees make content "in git".
    git_refs: Vec<String>,
    /// The layer directories, top first (the classifier reads the root
    /// `.git` from them, never through the mount).
    layers: Vec<std::path::PathBuf>,
    /// git_dir=: the service-owned git directory the classifier uses; when
    /// set, the root `.git` is never read.
    git_dir: Option<std::path::PathBuf>,
}

impl TrashShared {
    fn new(
        trash: Option<String>,
        mountpoint: Option<String>,
        git_refs: Vec<String>,
        layers: Vec<std::path::PathBuf>,
        git_dir: Option<std::path::PathBuf>,
    ) -> Self {
        TrashShared {
            entries: parking_lot::Mutex::new(None),
            wake: parking_lot::Mutex::new((false, false)),
            cv: parking_lot::Condvar::new(),
            rounds: parking_lot::Mutex::new(0),
            round_done: parking_lot::Condvar::new(),
            trash,
            mountpoint,
            git_refs,
            layers,
            git_dir,
        }
    }

    /// Wake the classifier (RECHECK: also check precious entries again,
    /// after a refusal: content may have been committed since).
    fn notify(&self, recheck: bool) {
        let mut w = self.wake.lock();
        w.0 = true;
        w.1 |= recheck;
        self.cv.notify_one();
    }
}

/// Where a path stands to the protect= patterns.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum ProtectState {
    /// Neither protected nor a place a protected path could be below.
    Free,
    /// A directory here could hold a protected path (`modules/x` for
    /// `modules/**/config`).
    OnWay,
    /// The path or one of its ancestors matches a pattern.
    Protected,
}

/// How PATH (relative, '/'-separated) stands to PATTERNS (each
/// '/'-separated; a component `*` matches one name, `**` one or more).
fn protect_match(patterns: &[Vec<u8>], path: &[u8]) -> ProtectState {
    let comps: Vec<&[u8]> = path
        .split(|b| *b == b'/')
        .filter(|c| !c.is_empty())
        .collect();
    let mut best = ProtectState::Free;
    for p in patterns {
        let pat: Vec<&[u8]> = p.split(|b| *b == b'/').filter(|c| !c.is_empty()).collect();
        match protect_walk(&pat, &comps) {
            ProtectState::Protected => return ProtectState::Protected,
            ProtectState::OnWay => best = ProtectState::OnWay,
            ProtectState::Free => {}
        }
    }
    best
}

fn protect_walk(pat: &[&[u8]], path: &[&[u8]]) -> ProtectState {
    if pat.is_empty() {
        return ProtectState::Protected; // the pattern matched a prefix of PATH
    }
    if path.is_empty() {
        return ProtectState::OnWay;
    }
    if pat[0] == b"**" {
        let a = protect_walk(&pat[1..], &path[1..]);
        if a == ProtectState::Protected {
            return a;
        }
        let b = protect_walk(pat, &path[1..]);
        if b == ProtectState::Protected || a == ProtectState::OnWay {
            return if b == ProtectState::Protected {
                b
            } else {
                ProtectState::OnWay
            };
        }
        return b;
    }
    if pat[0] == b"*" || pat[0] == path[0] {
        return protect_walk(&pat[1..], &path[1..]);
    }
    ProtectState::Free
}

/// Where the worktree's git objects are, for the classifier.
enum GitdirState {
    /// No root `.git`: nothing is in git.
    None,
    /// A `.git` that is not a `gitdir:` file, or a git directory inside the
    /// mount (git there would issue requests to this mount): never asked.
    Refused(String),
    Dir(std::path::PathBuf),
}

/// The git directory named by the root `.git` of the worktree, read from
/// the layers directly (top first; a whiteout hides the layers below), never
/// through the mount: a removal waiting for the classifier holds the
/// kernel's lock of its directory, and a lookup through the mount could
/// wait for it.
fn trash_gitdir(layers: &[std::path::PathBuf], mountpoint: &str) -> Result<GitdirState, ()> {
    let mut found = None;
    for l in layers {
        if std::fs::symlink_metadata(l.join(".wh..git")).is_ok() {
            break;
        }
        match std::fs::symlink_metadata(l.join(".git")) {
            Ok(m) => {
                use std::os::unix::fs::FileTypeExt;
                if m.file_type().is_char_device() {
                    break; // a whiteout
                }
                found = Some((l.join(".git"), m));
                break;
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => continue,
            Err(_) => return Err(()),
        }
    }
    let Some((dotgit, m)) = found else {
        return Ok(GitdirState::None);
    };
    if !m.is_file() {
        return Ok(GitdirState::Refused(
            "the root .git is not a `gitdir:` file".to_string(),
        ));
    }
    let text = std::fs::read(&dotgit).map_err(|_| ())?;
    let Some(g) = text
        .trim_ascii()
        .strip_prefix(b"gitdir:")
        .map(|s| s.trim_ascii())
    else {
        return Ok(GitdirState::Refused(
            "the root .git is not a `gitdir:` file".to_string(),
        ));
    };
    let g = std::path::Path::new(OsStr::from_bytes(g));
    let g = if g.is_relative() {
        std::path::Path::new(mountpoint).join(g)
    } else {
        g.to_path_buf()
    };
    if resolves_inside(&g, std::path::Path::new(mountpoint)) {
        return Ok(GitdirState::Refused(format!(
            "the git directory {} is inside the mount",
            g.display()
        )));
    }
    Ok(GitdirState::Dir(g))
}

/// Whether PATH, with its symlinks resolved, is MOUNT or below it, decided
/// without ever looking anything up inside MOUNT: components are resolved
/// one by one, and a prefix that is (lexically) inside MOUNT answers yes
/// before it is touched.
fn resolves_inside(path: &std::path::Path, mount: &std::path::Path) -> bool {
    let mount = lexical_normalize(mount);
    let mut todo: Vec<std::ffi::OsString> = lexical_normalize(path)
        .components()
        .rev()
        .map(|c| c.as_os_str().to_os_string())
        .collect();
    let mut cur = std::path::PathBuf::from("/");
    let mut links = 0;
    while let Some(c) = todo.pop() {
        if c == "/" {
            cur = std::path::PathBuf::from("/");
            continue;
        }
        if c == ".." {
            cur.pop();
            continue;
        }
        let next = cur.join(&c);
        if next.starts_with(&mount) {
            return true;
        }
        match std::fs::read_link(&next) {
            Ok(target) if links < 40 => {
                links += 1;
                let t = if target.is_absolute() {
                    target
                } else {
                    cur.join(target)
                };
                for tc in lexical_normalize(&t).components().rev() {
                    todo.push(tc.as_os_str().to_os_string());
                }
                // A relative target was joined to CUR; an absolute one starts at /.
                cur = std::path::PathBuf::from("/");
            }
            _ => cur = next,
        }
    }
    cur.starts_with(&mount)
}

/// The classifying thread: woken after removals (and after a refusal),
/// and every CLASSIFY_RETRY while entries are unclassified.
fn trash_classifier(shared: Arc<TrashShared>) {
    let (Some(trash), Some(mountpoint)) = (shared.trash.clone(), shared.mountpoint.clone()) else {
        return;
    };
    let mut refused_logged = false;
    let mut tree_cache = TreeCache::new();
    loop {
        let recheck = {
            let mut w = shared.wake.lock();
            if !w.0 {
                let unknown = shared
                    .entries
                    .lock()
                    .as_ref()
                    .is_some_and(|e| e.values().any(|e| e.class.is_none()));
                if unknown {
                    shared.cv.wait_for(&mut w, CLASSIFY_RETRY);
                } else {
                    shared.cv.wait(&mut w);
                }
            }
            let r = w.1;
            *w = (false, false);
            r
        };
        // Every pass ends a round, classified or not (a waiting removal
        // re-checks and stops waiting).
        struct Round<'a>(&'a TrashShared);
        impl Drop for Round<'_> {
            fn drop(&mut self) {
                *self.0.rounds.lock() += 1;
                self.0.round_done.notify_all();
            }
        }
        let _round = Round(&shared);
        let todo: Vec<(String, Vec<u8>)> = {
            let guard = shared.entries.lock();
            let Some(entries) = guard.as_ref() else {
                continue;
            };
            entries
                .iter()
                .filter(|(_, e)| {
                    e.class.is_none() || (recheck && e.class == Some(TrashClass::Precious))
                })
                .map(|(k, e)| (k.clone(), e.rel.clone()))
                .collect()
        };
        if todo.is_empty() {
            continue;
        }
        // git_dir=: the service's own git directory, never a path the
        // client wrote; absent (not created yet): nothing is in git.
        let state = match &shared.git_dir {
            Some(d) if d.is_dir() => Ok(GitdirState::Dir(d.clone())),
            Some(_) => Ok(GitdirState::None),
            None => trash_gitdir(&shared.layers, &mountpoint),
        };
        let classes = match state {
            Err(()) => continue, // .git unreadable now: retried
            Ok(GitdirState::None) => todo.iter().map(|_| Some(TrashClass::Precious)).collect(),
            Ok(GitdirState::Refused(why)) => {
                if !refused_logged {
                    warn!(
                        "trash: {}; git is never run on it and every trash entry is precious",
                        why
                    );
                    refused_logged = true;
                }
                todo.iter().map(|_| Some(TrashClass::Precious)).collect()
            }
            Ok(GitdirState::Dir(gitdir)) => {
                trash_in_git(&gitdir, &trash, &todo, &shared.git_refs, &mut tree_cache)
            }
        };
        let mut guard = shared.entries.lock();
        let Some(entries) = guard.as_mut() else {
            continue;
        };
        for ((stamp, _), c) in todo.iter().zip(classes) {
            if let (Some(c), Some(e)) = (c, entries.get_mut(stamp)) {
                if e.class != Some(c) {
                    e.class = Some(c);
                    trash_store_class(&trash, stamp, c);
                }
            }
        }
    }
}

/// For each entry (stamp, rel): Some(InGit) when the content of the kept
/// file (`git hash-object`) is the blob the tree of one of REFS (git_refs=,
/// HEAD and the refs the client declares durable) records at REL (`git
/// ls-tree`): recoverable by a normal git command from durable state. A
/// blob merely present in the object store does not count: `git gc` may
/// remove it. Some(Precious) otherwise (also for non-regular files); None
/// when git failed or timed out (retried later).
fn trash_in_git(
    gitdir: &std::path::Path,
    trash: &str,
    todo: &[(String, Vec<u8>)],
    refs: &[String],
    cache: &mut TreeCache,
) -> Vec<Option<TrashClass>> {
    let mut out: Vec<Option<TrashClass>> = vec![Some(TrashClass::Precious); todo.len()];
    let mut idx = Vec::new();
    let mut input = Vec::new();
    for (i, (stamp, rel)) in todo.iter().enumerate() {
        let path = std::path::Path::new(trash)
            .join(stamp)
            .join(OsStr::from_bytes(rel));
        let bytes = path.as_os_str().as_bytes();
        let regular = std::fs::symlink_metadata(&path).is_ok_and(|m| m.is_file());
        if !regular || bytes.contains(&b'\n') {
            continue;
        }
        input.extend_from_slice(bytes);
        input.push(b'\n');
        idx.push(i);
    }
    if idx.is_empty() {
        return out;
    }
    let cwd = std::path::Path::new(trash);
    let deadline = std::time::Instant::now() + GIT_LIMIT;
    let unknown = |out: &mut Vec<Option<TrashClass>>| {
        for &i in &idx {
            out[i] = None;
        }
    };
    let hashes = match git_run(
        gitdir,
        cwd,
        &["hash-object", "--no-filters", "--stdin-paths"],
        &input,
        deadline,
    ) {
        Ok((0, o)) => o,
        _ => {
            unknown(&mut out);
            return out;
        }
    };
    let hashes: Vec<Vec<u8>> = hashes
        .split(|b| *b == b'\n')
        .filter(|l| !l.is_empty())
        .map(|l| l.to_vec())
        .collect();
    if hashes.len() != idx.len() {
        unknown(&mut out);
        return out;
    }
    // The tree of each durable ref now; a ref that does not exist records
    // nothing.
    let mut trees = Vec::new();
    for r in refs {
        let spec = format!("{}^{{tree}}", r);
        match git_run(
            gitdir,
            cwd,
            &["rev-parse", "--verify", "-q", &spec],
            b"",
            deadline,
        ) {
            Ok((0, o)) => trees.push(o.trim_ascii().to_vec()),
            Ok(_) => {}
            Err(_) => {
                unknown(&mut out);
                return out;
            }
        }
    }
    cache.retain(|(tree, _), _| trees.contains(tree));
    for tree in &trees {
        let missing: Vec<&Vec<u8>> = idx
            .iter()
            .map(|&i| &todo[i].1)
            .filter(|rel| !cache.contains_key(&(tree.clone(), (*rel).clone())))
            .collect();
        for chunk in missing.chunks(256) {
            let mut args: Vec<&OsStr> = ["ls-tree", "-r", "-z", "--full-tree"]
                .iter()
                .map(OsStr::new)
                .collect();
            let tree_s = OsStr::from_bytes(tree);
            args.push(tree_s);
            args.push(OsStr::new("--"));
            args.extend(chunk.iter().map(|r| OsStr::from_bytes(r)));
            let listing = match git_run_os(gitdir, cwd, &args, b"", deadline) {
                Ok((0, o)) => o,
                _ => {
                    unknown(&mut out);
                    return out;
                }
            };
            let mut found: std::collections::HashMap<Vec<u8>, Vec<u8>> =
                std::collections::HashMap::new();
            for rec in listing.split(|b| *b == 0).filter(|r| !r.is_empty()) {
                // "<mode> <type> <oid>\t<path>"
                let Some(tab) = rec.iter().position(|b| *b == b'\t') else {
                    continue;
                };
                let mut f = rec[..tab].split(|b| *b == b' ');
                let (_, Some(kind), Some(oid)) = (f.next(), f.next(), f.next()) else {
                    continue;
                };
                if kind == b"blob" {
                    found.insert(rec[tab + 1..].to_vec(), oid.to_vec());
                }
            }
            for rel in chunk {
                cache.insert((tree.clone(), (*rel).clone()), found.get(*rel).cloned());
            }
        }
    }
    for (k, &i) in idx.iter().enumerate() {
        let rel = &todo[i].1;
        let in_git = trees.iter().any(|t| {
            cache
                .get(&(t.clone(), rel.clone()))
                .is_some_and(|b| b.as_deref() == Some(hashes[k].as_slice()))
        });
        out[i] = Some(if in_git {
            TrashClass::InGit
        } else {
            TrashClass::Precious
        });
    }
    out
}

/// The blob each (tree, path) records, None when it records none: filled by
/// `git ls-tree` once per tree (a ref that moves gets a new tree).
type TreeCache = std::collections::HashMap<(Vec<u8>, Vec<u8>), Option<Vec<u8>>>;

/// git_run with arguments that need not be UTF-8 (paths).
fn git_run_os(
    gitdir: &std::path::Path,
    worktree: &std::path::Path,
    args: &[&OsStr],
    input: &[u8],
    deadline: std::time::Instant,
) -> Result<(i32, Vec<u8>), Option<i32>> {
    git_run_impl(gitdir, worktree, args, input, deadline)
}

fn git_run(
    gitdir: &std::path::Path,
    worktree: &std::path::Path,
    args: &[&str],
    input: &[u8],
    deadline: std::time::Instant,
) -> Result<(i32, Vec<u8>), Option<i32>> {
    let args: Vec<&OsStr> = args.iter().map(OsStr::new).collect();
    git_run_impl(gitdir, worktree, &args, input, deadline)
}

/// The arguments of a git run, for a log line.
fn shown_args(args: &[&OsStr]) -> String {
    args.iter()
        .map(|a| a.to_string_lossy())
        .collect::<Vec<_>>()
        .join(" ")
}

/// Run git on GITDIR with work tree WORKTREE, INPUT on stdin, killed at
/// DEADLINE. Ok((exit code 0 or 1, stdout)); Err(Some(code)) when it
/// failed, Err(None) when it did not finish in time. Only the classifying
/// thread runs git, never a request.
fn git_run_impl(
    gitdir: &std::path::Path,
    worktree: &std::path::Path,
    args: &[&OsStr],
    input: &[u8],
    deadline: std::time::Instant,
) -> Result<(i32, Vec<u8>), Option<i32>> {
    use std::io::{Read, Write};
    // A clean environment: no global or system config, no hooks, no
    // fsmonitor, no lazy fetch from a promisor remote, no replace refs.
    // The repository's own config is still read; only git_dir= (a
    // service-owned directory) keeps that out of the client's hands.
    let mut child = std::process::Command::new("git")
        .args([
            "-c",
            "core.hooksPath=/dev/null",
            "-c",
            "core.fsmonitor=false",
            "-c",
            "protocol.allow=never",
        ])
        .args(args)
        .env("GIT_CONFIG_GLOBAL", "/dev/null")
        .env("GIT_CONFIG_SYSTEM", "/dev/null")
        .env("GIT_CONFIG_NOSYSTEM", "1")
        .env("GIT_NO_LAZY_FETCH", "1")
        .env("GIT_NO_REPLACE_OBJECTS", "1")
        .env("GIT_TERMINAL_PROMPT", "0")
        .env("GIT_DIR", gitdir)
        .env("GIT_OPTIONAL_LOCKS", "0")
        .env("GIT_LITERAL_PATHSPECS", "1")
        .current_dir(worktree)
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .map_err(|e| {
            warn!("trash: running git {} failed: {}", shown_args(args), e);
            Some(-1)
        })?;
    // Output is read on threads: a large listing must not block the child.
    let (Some(mut stdout), Some(mut stderr)) = (child.stdout.take(), child.stderr.take()) else {
        let _ = child.kill();
        let _ = child.wait();
        return Err(Some(-1));
    };
    let out = std::thread::spawn(move || {
        let mut b = Vec::new();
        let _ = stdout.read_to_end(&mut b);
        b
    });
    let err = std::thread::spawn(move || {
        let mut b = Vec::new();
        let _ = stderr.read_to_end(&mut b);
        b
    });
    if let Some(mut stdin) = child.stdin.take() {
        let _ = stdin.write_all(input);
    }
    loop {
        match child.try_wait() {
            Ok(Some(status)) => {
                let out = out.join().unwrap_or_default();
                let err = err.join().unwrap_or_default();
                let code = status.code().unwrap_or(-1);
                if code != 0 && code != 1 {
                    warn!(
                        "trash: git {} exited {}: {}",
                        shown_args(args),
                        code,
                        String::from_utf8_lossy(&err).trim()
                    );
                    return Err(Some(code));
                }
                return Ok((code, out));
            }
            Ok(None) if std::time::Instant::now() < deadline => {
                std::thread::sleep(std::time::Duration::from_millis(10))
            }
            _ => {
                let _ = child.kill();
                let _ = child.wait();
                warn!(
                    "trash: git {} did not finish within {:?}; its entries stay unclassified",
                    shown_args(args),
                    GIT_LIMIT
                );
                return Err(None);
            }
        }
    }
}

/// The next sequence number of a trash stamp (<ns>-<seq>).
static TRASH_SEQ: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

fn stamp_seq(stamp: &str) -> Option<u64> {
    stamp.split_once('-').and_then(|(_, s)| s.parse().ok())
}

/// The xattr on an entry's directory recording its class (`in-git` or
/// `precious`), read back at a remount. Unclassified entries have none.
const TRASH_CLASS_XATTR: &str = "user.trash.class";

fn class_name(class: TrashClass) -> &'static str {
    match class {
        TrashClass::InGit => "in-git",
        TrashClass::Precious => "precious",
    }
}

fn trash_store_class(trash: &str, stamp: &str, class: TrashClass) {
    let path = std::path::Path::new(trash).join(stamp);
    if let Err(e) = sxattr::lsetxattr(
        path.as_os_str().as_bytes(),
        TRASH_CLASS_XATTR,
        class_name(class).as_bytes(),
        0,
    ) {
        warn!(
            "trash: recording the class of {} failed ({}); after a remount it is classified again",
            stamp,
            std::io::Error::from_raw_os_error(e.0)
        );
    }
}

fn trash_load_class(dir: &std::path::Path) -> Option<TrashClass> {
    let mut buf = [0u8; 16];
    let n = sxattr::lgetxattr(dir.as_os_str().as_bytes(), TRASH_CLASS_XATTR, &mut buf).ok()?;
    match &buf[..n] {
        b"in-git" => Some(TrashClass::InGit),
        b"precious" => Some(TrashClass::Precious),
        _ => None,
    }
}

/// The trash's entries (<ns>-<seq> directories): their bytes, the path of
/// the file each keeps (bytes) and the class recorded on it. The stamp
/// sequence continues after the highest one kept.
fn trash_load(trash: &str) -> TrashEntries {
    let scanned = trash_scan(trash);
    let next = scanned
        .keys()
        .filter_map(|k| stamp_seq(k))
        .max()
        .map(|m| m + 1)
        .unwrap_or(0);
    TRASH_SEQ.fetch_max(next, std::sync::atomic::Ordering::Relaxed);
    scanned
}

fn trash_scan(trash: &str) -> TrashEntries {
    fn walk(base: &std::path::Path, dir: &std::path::Path, rel: &mut Option<Vec<u8>>) -> u64 {
        std::fs::read_dir(dir)
            .map(|rd| {
                rd.flatten()
                    .map(|e| match e.metadata() {
                        Ok(m) if m.is_dir() => walk(base, &e.path(), rel),
                        Ok(m) => {
                            if rel.is_none() {
                                *rel = e
                                    .path()
                                    .strip_prefix(base)
                                    .ok()
                                    .map(|p| p.as_os_str().as_bytes().to_vec());
                            }
                            m.len()
                        }
                        Err(_) => 0,
                    })
                    .sum()
            })
            .unwrap_or(0)
    }
    let mut out = TrashEntries::new();
    if let Ok(rd) = std::fs::read_dir(trash) {
        for e in rd.flatten() {
            if let Some(name) = e.file_name().to_str() {
                let mut rel = None;
                let bytes = walk(&e.path(), &e.path(), &mut rel);
                let class = trash_load_class(&e.path());
                out.insert(
                    name.to_string(),
                    TrashEntry {
                        bytes,
                        rel: rel.unwrap_or_default(),
                        class,
                    },
                );
            }
        }
    }
    out
}

#[cfg(test)]
mod review_tests {
    //! The independent review's defects whose logic is in Rust (the
    //! test-review-*.sh scripts check them through a mount).
    use super::*;
    use std::os::unix::fs::FileTypeExt;

    fn scratch(name: &str) -> std::path::PathBuf {
        let d = std::env::temp_dir().join(format!("fo-review-{}-{}", name, std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).unwrap();
        d
    }

    fn entry(bytes: u64, class: Option<TrashClass>) -> TrashEntry {
        TrashEntry {
            bytes,
            rel: b"f".to_vec(),
            class,
        }
    }

    /// F-1: room is made from entries whose content is in git, oldest
    /// first; precious and unclassified entries are never evicted.
    #[test]
    fn make_room_evicts_in_git_oldest_first_only() {
        let d = scratch("room");
        let t = d.to_str().unwrap();
        let mut e = TrashEntries::new();
        e.insert(
            "00000000000000000001-1".into(),
            entry(100, Some(TrashClass::Precious)),
        );
        e.insert("00000000000000000002-2".into(), entry(100, None));
        e.insert(
            "00000000000000000003-3".into(),
            entry(50, Some(TrashClass::InGit)),
        );
        e.insert(
            "00000000000000000004-4".into(),
            entry(80, Some(TrashClass::InGit)),
        );
        // 330 held, max 330: 10 more evicts the oldest in-git entry only.
        trash_make_room(t, &mut e, 10, 330);
        assert!(!e.contains_key("00000000000000000003-3"));
        assert!(e.contains_key("00000000000000000004-4"));
        // 1000 more: the other in-git entry goes; precious and unclassified
        // stay although the room is still short.
        trash_make_room(t, &mut e, 1000, 330);
        assert!(!e.contains_key("00000000000000000004-4"));
        assert!(
            e.contains_key("00000000000000000001-1"),
            "the oldest, precious entry is never evicted"
        );
        assert!(
            e.contains_key("00000000000000000002-2"),
            "an unclassified entry is never evicted"
        );
        let h = TrashHolding::of(&e);
        assert_eq!((h.fixed_count(), h.fixed_bytes(), h.in_git.0), (2, 200, 0));
        assert_eq!(h.short_by(150, 300), 50);
        let _ = std::fs::remove_dir_all(&d);
    }

    /// Evict-on-fit: whether a new entry fits once every in-git entry is
    /// evicted decides if eviction may happen at all; precious and
    /// unclassified entries are fixed, and the oversize exception (an entry
    /// larger than max kept into an otherwise empty trash) holds only when
    /// nothing else would remain.
    #[test]
    fn fits_after_eviction_counts_only_fixed_entries() {
        let mut e = TrashEntries::new();
        e.insert(
            "00000000000000000001-1".into(),
            entry(100, Some(TrashClass::Precious)),
        );
        e.insert("00000000000000000002-2".into(), entry(100, None));
        e.insert(
            "00000000000000000003-3".into(),
            entry(50, Some(TrashClass::InGit)),
        );
        e.insert(
            "00000000000000000004-4".into(),
            entry(80, Some(TrashClass::InGit)),
        );
        // 200 fixed (precious + unclassified); 130 in-git evictable.
        // 200 + 200 <= 400: fits after evicting both in-git entries.
        assert!(trash_fits_after_eviction(&e, 200, 400));
        // 200 + 201 > 400: does not fit even with the trash emptied of
        // everything evictable.
        assert!(!trash_fits_after_eviction(&e, 201, 400));
        // The oversize exception: nothing fixed remains.
        let mut empty = TrashEntries::new();
        empty.insert(
            "00000000000000000005-5".into(),
            entry(50, Some(TrashClass::InGit)),
        );
        assert!(trash_fits_after_eviction(&empty, 10_000, 400));
        // But not beside a fixed entry.
        empty.insert(
            "00000000000000000006-6".into(),
            entry(1, Some(TrashClass::Precious)),
        );
        assert!(!trash_fits_after_eviction(&empty, 10_000, 400));
    }

    /// Evict-on-fit: trash_make_room evicts the in-git entries oldest first
    /// (sequence, then name) and stops as soon as the need fits, leaving the
    /// newer in-git entries and every precious/unclassified one.
    #[test]
    fn make_room_stops_once_the_need_fits() {
        let d = scratch("room2");
        let t = d.to_str().unwrap();
        let mut e = TrashEntries::new();
        e.insert(
            "00000000000000000001-1".into(),
            entry(100, Some(TrashClass::InGit)),
        );
        e.insert(
            "00000000000000000002-2".into(),
            entry(100, Some(TrashClass::InGit)),
        );
        e.insert(
            "00000000000000000003-3".into(),
            entry(100, Some(TrashClass::InGit)),
        );
        e.insert(
            "00000000000000000004-4".into(),
            entry(100, Some(TrashClass::Precious)),
        );
        // 400 held, max 450: 100 more needs one eviction (the oldest), the
        // two newer in-git entries and the precious one stay.
        trash_make_room(t, &mut e, 100, 450);
        assert!(!e.contains_key("00000000000000000001-1"));
        assert!(e.contains_key("00000000000000000002-2"));
        assert!(e.contains_key("00000000000000000003-3"));
        assert!(e.contains_key("00000000000000000004-4"));
        let _ = std::fs::remove_dir_all(&d);
    }

    /// Defect 1: copying a FIFO never opens it for reading (that blocks
    /// until a writer comes): the copy refuses anything not regular.
    #[test]
    fn copy_regular_never_blocks_on_a_fifo() {
        use std::os::unix::fs::MetadataExt;
        let d = scratch("fifo");
        let p = d.join("p");
        let c = std::ffi::CString::new(p.as_os_str().as_bytes()).unwrap();
        crate::sys::fs::mknodat(libc::AT_FDCWD, &c, libc::S_IFIFO | 0o644, 0).unwrap();
        let m = std::fs::symlink_metadata(&p).unwrap();
        assert!(m.file_type().is_fifo());
        let r = trash_copy_regular(&p, &d.join("q"), (m.dev(), m.ino(), 0, 0, 0), true);
        assert_eq!(r.unwrap_err().raw_os_error(), Some(libc::EAGAIN));
        assert!(!d.join("q").exists());
        let _ = std::fs::remove_dir_all(&d);
    }

    /// Defect 4: trash paths stay bytes: names that differ only in invalid
    /// UTF-8 do not collide, and the scan reads the name back unchanged.
    #[test]
    fn trash_scan_keeps_raw_name_bytes() {
        let d = scratch("bytes");
        let t = d.to_str().unwrap();
        for (stamp, name) in [
            ("00000000000000000001-1", &b"a\xff"[..]),
            ("00000000000000000002-2", "a\u{FFFD}".as_bytes()),
        ] {
            let dir = d.join(stamp);
            std::fs::create_dir_all(&dir).unwrap();
            std::fs::write(dir.join(OsStr::from_bytes(name)), b"x").unwrap();
        }
        let e = trash_scan(t);
        assert_eq!(e["00000000000000000001-1"].rel, b"a\xff");
        assert_eq!(e["00000000000000000002-2"].rel, "a\u{FFFD}".as_bytes());
        let _ = std::fs::remove_dir_all(&d);
    }

    /// Defect 2: a git directory inside the mount is recognised lexically
    /// (no filesystem access), `..` included.
    #[test]
    fn gitdir_inside_mount_lexically() {
        assert!(lexical_normalize(std::path::Path::new("/m/w/inner.git")).starts_with("/m/w"));
        assert!(
            lexical_normalize(std::path::Path::new("/m/w/sub/../inner.git")).starts_with("/m/w")
        );
        assert!(!lexical_normalize(std::path::Path::new("/m/w/../repo/.git")).starts_with("/m/w"));
        assert!(!lexical_normalize(std::path::Path::new("/m/wx/.git")).starts_with("/m/w"));
        assert_eq!(trim_rel(b"//a/b"), b"a/b");
    }

    fn ofd_getlk_type(fd: RawFd) -> i32 {
        // The query a client makes: F_OFD_GETLK never takes the lock.
        let mut fl: libc::flock = unsafe { std::mem::zeroed() };
        fl.l_type = libc::F_WRLCK as libc::c_short;
        fl.l_whence = libc::SEEK_SET as libc::c_short;
        assert_eq!(
            unsafe { libc::fcntl(fd, libc::F_OFD_GETLK, &mut fl as *mut libc::flock) },
            0
        );
        fl.l_type as i32
    }

    /// F-6: busy-ness is queried, not fought over: another process's lock
    /// on the file never makes hold() wait or fail, and a client's
    /// F_OFD_GETLK sees the daemon's lock exactly while a handle is open.
    #[test]
    fn busy_is_an_ofd_lock_queried_with_getlk() {
        let d = scratch("busy");
        let path = d.join("lk.busy");
        let mine = std::fs::OpenOptions::new()
            .create(true)
            .truncate(false)
            .read(true)
            .write(true)
            .open(&path)
            .unwrap();
        let client = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .open(&path)
            .unwrap();
        let busy = BusyLock::new(Some(OwnedFd::from(mine)));
        assert_eq!(ofd_getlk_type(client.as_raw_fd()), libc::F_UNLCK);
        let h = busy.hold();
        h.keep();
        assert_eq!(
            ofd_getlk_type(client.as_raw_fd()),
            libc::F_WRLCK,
            "in use while a handle is open"
        );
        busy.closed();
        assert_eq!(
            ofd_getlk_type(client.as_raw_fd()),
            libc::F_UNLCK,
            "free after the last close"
        );
        // A client holding a conflicting lock: hold() neither waits nor fails.
        crate::sys::fs::ofd_setlk(client.as_raw_fd(), libc::F_WRLCK).unwrap();
        let t0 = std::time::Instant::now();
        let h = busy.hold();
        assert!(t0.elapsed() < std::time::Duration::from_millis(100));
        drop(h);
        assert_eq!(*busy.open.lock(), 0);
        let _ = std::fs::remove_dir_all(&d);
    }
}

#[cfg(test)]
mod protect_tests {
    use super::{ProtectState, protect_match};

    fn st(pats: &[&str], path: &str) -> ProtectState {
        let p: Vec<Vec<u8>> = pats.iter().map(|s| s.as_bytes().to_vec()).collect();
        protect_match(&p, path.as_bytes())
    }

    #[test]
    fn literal_and_below() {
        assert_eq!(st(&["hooks"], "hooks"), ProtectState::Protected);
        assert_eq!(st(&["hooks"], "hooks/pre-commit"), ProtectState::Protected);
        assert_eq!(st(&["hooks"], "hooksx"), ProtectState::Free);
        assert_eq!(
            st(&["objects/info/alternates"], "objects/info"),
            ProtectState::OnWay
        );
        assert_eq!(
            st(&["objects/info/alternates"], "objects/info/packs"),
            ProtectState::Free
        );
    }

    #[test]
    fn wildcards() {
        let p = ["modules/**/config"];
        assert_eq!(st(&p, "modules/a/config"), ProtectState::Protected);
        assert_eq!(st(&p, "modules/a/b/config"), ProtectState::Protected);
        assert_eq!(st(&p, "modules/config"), ProtectState::OnWay);
        assert_eq!(st(&p, "modules/a/b"), ProtectState::OnWay);
        assert_eq!(st(&p, "refs/a/config"), ProtectState::Free);
        assert_eq!(
            st(&["worktrees/*/gitdir"], "worktrees/w/gitdir"),
            ProtectState::Protected
        );
        assert_eq!(
            st(&["worktrees/*/gitdir"], "worktrees/w/x/gitdir"),
            ProtectState::Free
        );
    }
}
