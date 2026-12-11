//! `-o max_upper_bytes=N`: a bound on what the worktree costs its filesystem.
//!
//! The measure is, over the distinct inodes below the upper directory
//! (hard links counted once; the trash is not counted: it has its own bound,
//! trash_max, so deleting a file always gives its charge back): the data
//! charge (see [`allocated`]:
//! for a regular file its size rounded up to pages, or its allocation when
//! that is larger; holes inside the size are charged as data) + INODE_COST
//! (the inode and its directory entry, a fixed cost) + the bytes of its
//! xattr names and values.
//!
//! Holes are charged because the writeback of a shared mmap cannot be
//! refused: a store into a hole of a mapped file reaches this daemon only
//! when the kernel writes the page back, after the writer was told it
//! succeeded, and a refusal there loses the data with no error. Charging
//! the size means the growth is refused where a caller can see it: at
//! ftruncate (setattr), write, fallocate, copy_file_range or copy-up. For
//! the same reason the writeback cache is off while the bound is active (a
//! buffered write() must reach write() to be refused), see overlay.rs init.
//!
//! Every operation of this mount that adds to the measure first reserves its
//! estimated growth: the reservation is a check-and-add under one lock, so
//! concurrent callers cannot all pass the same check. After the call the
//! reservation is replaced by the measured growth. Releases (unlink, rename
//! over, truncation, hole punch) subtract their measured
//! charge at once, so deleting files makes writes work again immediately.
//!
//! The counter lives in memory: no refusal ever walks a directory. A
//! background thread measures the trees: once at start (the mount does not
//! wait for it), and again after a refusal or a release that could not be
//! measured exactly, at most once per RECONCILE, to correct what the counter
//! cannot see (writers bypassing the mount, whiteouts, copied-up
//! directories). Growth admitted while a measurement runs is added to its
//! result (a file counted twice is corrected by the next measurement; one
//! missed never is). Until the first measurement completes, growth is
//! admitted while the growth since start fits in N.
//!
//! An upper already above N at mount is accepted as is: nothing is deleted,
//! every growth fails until it shrinks.

use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::MetadataExt;
use std::sync::OnceLock;
use std::time::{Duration, Instant};

/// Minimum interval between two background measurements.
const RECONCILE: Duration = Duration::from_secs(1);

/// Fixed cost of one inode with its directory entry: tmpfs keeps a
/// shmem_inode_info (~0.8 KiB) and a dentry (~0.2 KiB) per name.
pub const INODE_COST: u64 = 1024;

const PAGE: u64 = 4096;

struct State {
    /// Measured (or settled) bytes.
    used: u64,
    /// Bytes reserved by calls in progress.
    inflight: u64,
    /// The first measurement completed.
    measured: bool,
    /// A measurement is running: growth settled meanwhile, added to its
    /// result.
    scanning: bool,
    grown_during_scan: u64,
    /// A measurement was asked for (refusal, or a release not measured).
    wanted: bool,
    /// When <upperdir>.quota was last written.
    reported: Option<Instant>,
}

pub struct UpperQuota {
    cap: u64,
    roots: Vec<String>,
    /// <upperdir>.quota: the last refusal, for a daemonized mount whose
    /// stderr is /dev/null.
    report: String,
    state: parking_lot::Mutex<State>,
    wake: parking_lot::Condvar,
}

static QUOTA: OnceLock<UpperQuota> = OnceLock::new();

/// A reservation of `bytes`; hand it back with `settle`.
#[must_use]
pub struct Ticket(u64);

/// Arm the bound for this process (one mount per process).  `cap == 0` or no
/// upper directory leaves every operation unmetered. The first measurement
/// runs on a background thread.
pub fn init(cap: u64, upperdir: Option<&str>) {
    let (Some(upperdir), true) = (upperdir, cap > 0) else {
        return;
    };
    let roots = vec![upperdir.to_string()];
    let q = UpperQuota {
        cap,
        roots,
        report: format!("{}.quota", upperdir.trim_end_matches('/')),
        state: parking_lot::Mutex::new(State {
            used: 0,
            inflight: 0,
            measured: false,
            scanning: false,
            grown_during_scan: 0,
            wanted: true,
            reported: None,
        }),
        wake: parking_lot::Condvar::new(),
    };
    let _ = QUOTA.set(q);
}

/// Start the measuring thread. Called after the daemonizing fork: fork
/// copies only the calling thread, so a thread started before it is lost in
/// the daemon, with any lock it held at that instant (the daemon's quota
/// state mutex: every growth then waits forever).
pub fn start() {
    if QUOTA.get().is_none() {
        return;
    }
    if let Err(e) = std::thread::Builder::new()
        .name("upper-quota".into())
        .spawn(reconciler)
    {
        log::error!(
            "max_upper_bytes: starting the measuring thread failed ({}); the counter is never corrected",
            e
        );
    }
}

/// The background measurer: waits for a request, then measures (at most
/// once per RECONCILE).
fn reconciler() {
    let Some(q) = QUOTA.get() else { return };
    let mut last: Option<Instant> = None;
    loop {
        {
            let mut s = q.state.lock();
            while !s.wanted {
                q.wake.wait(&mut s);
            }
        }
        if let Some(at) = last {
            let since = at.elapsed();
            if since < RECONCILE {
                std::thread::sleep(RECONCILE - since);
            }
        }
        {
            let mut s = q.state.lock();
            s.wanted = false;
            s.scanning = true;
            s.grown_during_scan = 0;
        }
        let started = Instant::now();
        let total = measure(&q.roots);
        let mut s = q.state.lock();
        let first = !s.measured;
        s.used = total.saturating_add(s.grown_during_scan);
        log::info!(
            "max_upper_bytes: measured {} bytes over {:?} in {} ms ({} bytes grown meanwhile)",
            total,
            q.roots,
            started.elapsed().as_millis(),
            s.grown_during_scan
        );
        // Growth during the walk may be counted twice (seen by the walk and
        // settled): measure again to correct it.
        if s.grown_during_scan > 0 {
            s.wanted = true;
        }
        s.scanning = false;
        s.measured = true;
        last = Some(Instant::now());
        if first && s.used > q.cap {
            log::warn!(
                "max_upper_bytes: {:?} charge {} bytes, above the cap {}; growth fails with ENOSPC until it shrinks",
                q.roots,
                s.used,
                q.cap
            );
        }
    }
}

fn request_measure(q: &UpperQuota, s: &mut State) {
    if !s.wanted {
        s.wanted = true;
        q.wake.notify_one();
    }
}

pub fn active() -> bool {
    QUOTA.get().is_some()
}

/// The data charge of `st`: for a regular file its size rounded up to whole
/// pages, or its allocation when that is larger (fallocate beyond the
/// size); for anything else its allocation.
pub fn allocated(st: &libc::stat) -> u64 {
    data_charge(st.st_mode, st.st_size as u64, st.st_blocks as u64)
}

fn data_charge(mode: u32, size: u64, blocks: u64) -> u64 {
    let alloc = blocks.saturating_mul(512);
    if mode & libc::S_IFMT == libc::S_IFREG {
        alloc.max(size.next_multiple_of(PAGE))
    } else {
        alloc
    }
}

/// The data charge of a regular file of SIZE bytes without allocation
/// beyond it.
pub fn size_charge(size: u64) -> u64 {
    size.next_multiple_of(PAGE)
}

/// Data charge + INODE_COST of the inode M describes (xattrs not counted:
/// the background measurement adds them).
pub fn meta_charge(m: &std::fs::Metadata) -> u64 {
    data_charge(m.mode(), m.size(), m.blocks()) + INODE_COST
}

/// Reserve `growth` bytes, or fail with ENOSPC. Never measures: a refusal
/// asks the background thread for a measurement and returns at once.
pub fn reserve(growth: u64) -> Result<Ticket, i32> {
    let Some(q) = QUOTA.get() else {
        return Ok(Ticket(0));
    };
    let mut s = q.state.lock();
    // Before the first measurement `used` holds only the growth since start.
    if growth == 0 || s.used.saturating_add(s.inflight).saturating_add(growth) <= q.cap {
        s.inflight += growth;
        return Ok(Ticket(growth));
    }
    request_measure(q, &mut s);
    log::warn!(
        "max_upper_bytes: refused {} bytes (ENOSPC): {:?} charge {} bytes{}, {} more reserved by calls in progress, cap {}; the trash is not counted",
        growth,
        q.roots,
        s.used,
        if s.measured {
            ""
        } else {
            " (first measurement still running: growth since start only)"
        },
        s.inflight,
        q.cap
    );
    report(q, &mut s, growth);
    Err(libc::ENOSPC)
}

/// Keep the refusal of GROWTH as one JSON object in <upperdir>.quota
/// (replaced through a rename, never appended; at most once per RECONCILE):
/// a daemonized mount's log goes to /dev/null, so without it the numbers
/// reach nobody.
fn report(q: &UpperQuota, s: &mut State, growth: u64) {
    if s.reported.is_some_and(|t| t.elapsed() < RECONCILE) {
        return;
    }
    s.reported = Some(Instant::now());
    let secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let line = format!(
        "{{\"time\": {}, \"refused_bytes\": {}, \"upper_bytes\": {}, \"measured\": {}, \"inflight_bytes\": {}, \"cap_bytes\": {}}}\n",
        secs, growth, s.used, s.measured, s.inflight, q.cap
    );
    let tmp = format!("{}.tmp", q.report);
    if let Err(e) = std::fs::write(&tmp, line).and_then(|()| std::fs::rename(&tmp, &q.report)) {
        log::warn!("max_upper_bytes: writing {}: {}", q.report, e);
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
    if s.scanning {
        s.grown_during_scan = s.grown_during_scan.saturating_add(actual);
    }
}

/// A ticket dropped unsettled (the call failed before growing anything)
/// returns its reservation.
impl Drop for Ticket {
    fn drop(&mut self) {
        apply(self.0, 0);
    }
}

/// BYTES measured as given back (a removal, a truncation, an eviction).
pub fn release(bytes: u64) {
    if bytes == 0 {
        return;
    }
    if let Some(q) = QUOTA.get() {
        let mut s = q.state.lock();
        s.used = s.used.saturating_sub(bytes);
    }
}

/// Some space may have been released but was not measured: the background
/// thread measures again.
pub fn freed() {
    if let Some(q) = QUOTA.get() {
        let mut s = q.state.lock();
        request_measure(q, &mut s);
    }
}

/// The measure of one inode (see the module documentation).
pub fn inode_charge(path: &std::path::Path, m: &std::fs::Metadata) -> u64 {
    meta_charge(m) + xattr_bytes(path)
}

fn xattr_bytes(path: &std::path::Path) -> u64 {
    let p = path.as_os_str().as_bytes();
    let mut buf = vec![0u8; 4096];
    let n = loop {
        match crate::sys::xattr::llistxattr(p, &mut buf) {
            Ok(n) => break n,
            Err(e) if e.0 == libc::ERANGE && buf.len() <= (1 << 24) => buf.resize(buf.len() * 4, 0),
            Err(_) => return 0,
        }
    };
    let mut total = 0u64;
    for name in buf[..n].split(|b| *b == 0).filter(|n| !n.is_empty()) {
        let Ok(name) = std::str::from_utf8(name) else {
            continue;
        };
        // An empty buffer asks for the value's size.
        let v = crate::sys::xattr::lgetxattr(p, name, &mut []).unwrap_or(0);
        total += name.len() as u64 + v as u64;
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
        let Ok(rd) = std::fs::read_dir(&dir) else {
            continue;
        };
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn holes_are_charged_as_data() {
        // A sparse 8 MiB regular file: charged its size, not its blocks.
        assert_eq!(data_charge(libc::S_IFREG | 0o644, 8 << 20, 0), 8 << 20);
        // Allocation beyond the size (fallocate KEEP_SIZE) is charged.
        assert_eq!(data_charge(libc::S_IFREG | 0o644, 10, 16), 8192);
        // Rounded up to a page.
        assert_eq!(data_charge(libc::S_IFREG | 0o644, 1, 0), 4096);
        // A directory or a symlink: its allocation.
        assert_eq!(data_charge(libc::S_IFDIR | 0o755, 4096, 0), 0);
        assert_eq!(data_charge(libc::S_IFLNK | 0o777, 30, 8), 4096);
    }
}
