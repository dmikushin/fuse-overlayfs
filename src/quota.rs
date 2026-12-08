//! `-o max_upper_bytes=N`: a bound on what the worktree costs its filesystem.
//!
//! The measure is, over the distinct inodes below the upper directory and
//! the trash directory (hard links counted once, so a trash entry linked to
//! an upper file costs nothing extra): `st_blocks * 512` (data, including
//! symlink target pages; holes are free) + INODE_COST (the inode and its
//! directory entry, a fixed cost) + the bytes of its xattr names and values.
//!
//! Every operation of this mount that adds to it first reserves its
//! estimated growth: write, fallocate, copy_file_range, copy-up of a lower
//! file, create, mknod, mkdir, symlink, setxattr.  The reservation is a
//! check-and-add under one lock, so concurrent callers cannot all pass the
//! same check: the bound is exceeded only by the difference between an
//! estimate and the actual growth (an estimate is never below the data size
//! of the call).  When the reservation would exceed N, the mount first
//! re-measures (if anything was released since the last measurement, or the
//! last one is older than RESCAN), then evicts trash entries (the trash's
//! own order, each eviction logged to <trash>.log) and, when nothing is left
//! to evict, fails the call with ENOSPC.  After the call the reservation is
//! replaced by the measured growth.
//!
//! Releases (unlink, rename over, truncate, hole punch, removexattr, writers
//! bypassing the mount) only mark the counter stale; the next refusal
//! re-measures, so deleting files makes writes work again.  A deletion is
//! never refused for the cap: trash copies are charged after the fact;
//! whiteouts and the directories a copy-up creates are not metered as they
//! happen, the next measurement counts them.
//! An upper already above N at mount is accepted as is: nothing is deleted
//! (except trash entries, by eviction), every growth fails until it shrinks.

use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::MetadataExt;
use std::sync::OnceLock;
use std::time::{Duration, Instant};

const RESCAN: Duration = Duration::from_secs(1);

/// Fixed cost of one inode with its directory entry: tmpfs keeps a
/// shmem_inode_info (~0.8 KiB) and a dentry (~0.2 KiB) per name.
pub const INODE_COST: u64 = 1024;

struct State {
    /// Measured (or settled) bytes.
    used: u64,
    /// Bytes reserved by calls in progress.
    inflight: u64,
    stale: bool,
    scanned_at: Instant,
}

pub struct UpperQuota {
    cap: u64,
    roots: Vec<String>,
    state: parking_lot::Mutex<State>,
    scan: parking_lot::Mutex<()>,
    evictor: OnceLock<Box<dyn Fn() -> bool + Send + Sync>>,
}

static QUOTA: OnceLock<UpperQuota> = OnceLock::new();

/// A reservation of `bytes`; hand it back with `settle`.
#[must_use]
pub struct Ticket(u64);

/// Arm the bound for this process (one mount per process).  `cap == 0` or no
/// upper directory leaves every operation unmetered.
pub fn init(cap: u64, upperdir: Option<&str>, trash: Option<&str>) {
    let (Some(upperdir), true) = (upperdir, cap > 0) else {
        return;
    };
    let mut roots = vec![upperdir.to_string()];
    roots.extend(trash.map(str::to_string));
    let q = UpperQuota {
        cap,
        roots,
        state: parking_lot::Mutex::new(State { used: 0, inflight: 0, stale: false, scanned_at: Instant::now() }),
        scan: parking_lot::Mutex::new(()),
        evictor: OnceLock::new(),
    };
    q.rescan();
    let used = q.state.lock().used;
    if used > cap {
        log::warn!("max_upper_bytes: {:?} charge {} bytes, above the cap {}; growth fails with ENOSPC until it shrinks", q.roots, used, cap);
    }
    let _ = QUOTA.set(q);
}

/// EVICT frees one trash entry and says whether there was one.  It is
/// called from `reserve`, so no caller of `reserve` may hold the lock EVICT
/// takes (the trash's); callers hold at most the overlay's inode lock.
pub fn set_evictor(evict: Box<dyn Fn() -> bool + Send + Sync>) {
    if let Some(q) = QUOTA.get() {
        let _ = q.evictor.set(evict);
    }
}

pub fn active() -> bool {
    QUOTA.get().is_some()
}

/// Allocated data bytes of `st`.
pub fn allocated(st: &libc::stat) -> u64 {
    (st.st_blocks as u64).saturating_mul(512)
}

/// Reserve `growth` bytes, or fail with ENOSPC (after re-measuring and
/// evicting the trash).
pub fn reserve(growth: u64) -> Result<Ticket, i32> {
    let Some(q) = QUOTA.get() else { return Ok(Ticket(0)) };
    loop {
        let due = {
            let mut s = q.state.lock();
            if growth == 0 || s.used.saturating_add(s.inflight).saturating_add(growth) <= q.cap {
                s.inflight += growth;
                return Ok(Ticket(growth));
            }
            s.stale || s.scanned_at.elapsed() >= RESCAN
        };
        if due {
            q.rescan();
            let s = q.state.lock();
            if s.used.saturating_add(s.inflight).saturating_add(growth) <= q.cap {
                continue;
            }
        }
        match q.evictor.get() {
            Some(evict) if evict() => q.state.lock().stale = true,
            _ => return Err(libc::ENOSPC),
        }
    }
}

/// Replace the reservation T by the measured growth ACTUAL.
pub fn settle(t: Ticket, actual: u64) {
    let reserved = t.0;
    std::mem::forget(t);
    apply(reserved, actual);
}

fn apply(reserved: u64, actual: u64) {
    let Some(q) = QUOTA.get() else { return };
    let mut s = q.state.lock();
    s.inflight = s.inflight.saturating_sub(reserved);
    s.used = s.used.saturating_add(actual);
}

/// A ticket dropped unsettled (the call failed before growing anything)
/// returns its reservation.
impl Drop for Ticket {
    fn drop(&mut self) {
        apply(self.0, 0);
    }
}

/// Growth that is never refused (whiteouts, trash copies, copied-up
/// directories): counted so the next reservation sees it.
pub fn charge(bytes: u64) {
    if let Some(q) = QUOTA.get() {
        let mut s = q.state.lock();
        s.used = s.used.saturating_add(bytes);
    }
}

/// Some space may have been released: re-measure at the next refusal.
pub fn freed() {
    if let Some(q) = QUOTA.get() {
        q.state.lock().stale = true;
    }
}

/// The measure of one inode (see the module documentation).
pub fn inode_charge(path: &std::path::Path, m: &std::fs::Metadata) -> u64 {
    m.blocks().saturating_mul(512) + INODE_COST + xattr_bytes(path)
}

fn xattr_bytes(path: &std::path::Path) -> u64 {
    let Ok(c) = std::ffi::CString::new(path.as_os_str().as_bytes()) else { return 0 };
    let mut buf = vec![0u8; 4096];
    let n = loop {
        // SAFETY: buf is valid for buf.len() bytes.
        let n = unsafe { libc::llistxattr(c.as_ptr(), buf.as_mut_ptr().cast(), buf.len()) };
        if n >= 0 {
            break n as usize;
        }
        if std::io::Error::last_os_error().raw_os_error() != Some(libc::ERANGE) || buf.len() > (1 << 24) {
            return 0;
        }
        buf.resize(buf.len() * 4, 0);
    };
    let mut total = 0u64;
    for name in buf[..n].split(|b| *b == 0).filter(|n| !n.is_empty()) {
        let Ok(cn) = std::ffi::CString::new(name) else { continue };
        // SAFETY: a null buffer with size 0 asks for the value's size.
        let v = unsafe { libc::lgetxattr(c.as_ptr(), cn.as_ptr(), std::ptr::null_mut(), 0) };
        total += name.len() as u64 + v.max(0) as u64;
    }
    total
}

/// The measure of every distinct inode below ROOTS (the roots themselves
/// excluded: they exist without the worktree's doing).
pub fn measure(roots: &[String]) -> u64 {
    let mut seen = std::collections::HashSet::new();
    let mut total = 0u64;
    let mut stack: Vec<std::path::PathBuf> = roots.iter().map(std::path::PathBuf::from).collect();
    while let Some(dir) = stack.pop() {
        let Ok(rd) = std::fs::read_dir(&dir) else { continue };
        for e in rd.flatten() {
            let Ok(m) = e.metadata() else { continue };
            if m.is_dir() {
                stack.push(e.path());
            } else if m.nlink() > 1 && !seen.insert((m.dev(), m.ino())) {
                continue;
            }
            total = total.saturating_add(inode_charge(&e.path(), &m));
        }
    }
    total
}

impl UpperQuota {
    fn rescan(&self) {
        let Some(_scanning) = self.scan.try_lock() else {
            // Another caller is measuring: wait for its result.
            drop(self.scan.lock());
            return;
        };
        // Releases from here on are not in this measurement.
        self.state.lock().stale = false;
        let total = measure(&self.roots);
        let mut s = self.state.lock();
        s.used = total;
        s.scanned_at = Instant::now();
    }
}

/// A reservation kept as the charge when dropped: for metadata growth whose
/// measured size is not worth a stat (an inode, an xattr); the next
/// measurement replaces the estimate.
#[must_use]
pub struct Held(u64);

impl Drop for Held {
    fn drop(&mut self) {
        apply(self.0, self.0);
    }
}

pub fn hold(growth: u64) -> Result<Held, i32> {
    let t = reserve(growth)?;
    let n = t.0;
    std::mem::forget(t);
    Ok(Held(n))
}
