//! `-o max_upper_bytes=N`: a bound on the bytes allocated in the upper layer.
//!
//! The quantity bounded is what the upper costs its filesystem: the sum of
//! `st_blocks * 512` over the distinct inodes below the upper directory (hard
//! links counted once, holes of sparse files not counted).  Every operation of
//! this mount that allocates upper data (write, fallocate, copy_file_range,
//! copy-up of a lower file) first estimates its growth; when `used + growth`
//! would exceed N it fails with ENOSPC.  After it ran, the actual change of
//! the file's `st_blocks` is added to `used`.
//!
//! Space is released by operations this mount does not meter one by one
//! (unlink, rename over, truncate, hole punch) and by processes writing the
//! upper directly; they only mark the counter stale.  A refusal re-measures
//! the upper first when the counter is stale or older than RESCAN, so
//! deleting files makes writes work again at once, and a writer that keeps
//! hitting the cap without freeing anything costs no rescans.
//!
//! Limits: metadata (inodes, directory entries, xattrs) is not counted;
//! concurrent writers can together overshoot N by at most their in-flight
//! request sizes.  An upper already larger than N at mount is accepted
//! as is: nothing is deleted, every growth fails until it shrinks.

use std::os::unix::fs::MetadataExt;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::OnceLock;
use std::time::{Duration, Instant};

const RESCAN: Duration = Duration::from_secs(1);

pub struct UpperQuota {
    cap: u64,
    upperdir: String,
    used: AtomicU64,
    stale: AtomicBool,
    scanned_at: parking_lot::Mutex<Instant>,
}

static QUOTA: OnceLock<UpperQuota> = OnceLock::new();

/// Arm the bound for this process (one mount per process).  `cap == 0` or no
/// upper directory leaves every operation unmetered.
pub fn init(cap: u64, upperdir: Option<&str>) {
    let (Some(upperdir), true) = (upperdir, cap > 0) else {
        return;
    };
    let q = UpperQuota {
        cap,
        upperdir: upperdir.to_string(),
        used: AtomicU64::new(0),
        stale: AtomicBool::new(false),
        scanned_at: parking_lot::Mutex::new(Instant::now()),
    };
    q.rescan();
    let used = q.used.load(Ordering::Relaxed);
    if used > cap {
        log::warn!("max_upper_bytes: upper {} holds {} bytes, above the cap {}; growth fails with ENOSPC until it shrinks", upperdir, used, cap);
    }
    let _ = QUOTA.set(q);
}

pub fn active() -> bool {
    QUOTA.get().is_some()
}

/// Allocated bytes of `st`.
pub fn allocated(st: &libc::stat) -> u64 {
    (st.st_blocks as u64).saturating_mul(512)
}

/// Fail with ENOSPC when `growth` more bytes would exceed the cap.
pub fn reserve(growth: u64) -> Result<(), i32> {
    let Some(q) = QUOTA.get() else { return Ok(()) };
    if growth == 0 || q.used.load(Ordering::Relaxed).saturating_add(growth) <= q.cap {
        return Ok(());
    }
    let due = q.stale.load(Ordering::Relaxed) || q.scanned_at.lock().elapsed() >= RESCAN;
    if due {
        q.rescan();
        if q.used.load(Ordering::Relaxed).saturating_add(growth) <= q.cap {
            return Ok(());
        }
    }
    Err(libc::ENOSPC)
}

/// Record the measured change of an upper file's allocation.
pub fn account(before: u64, after: u64) {
    let Some(q) = QUOTA.get() else { return };
    if after > before {
        q.used.fetch_add(after - before, Ordering::Relaxed);
    } else if after < before {
        q.stale.store(true, Ordering::Relaxed);
    }
}

/// Some upper space may have been released: re-measure at the next refusal.
pub fn freed() {
    if let Some(q) = QUOTA.get() {
        q.stale.store(true, Ordering::Relaxed);
    }
}

impl UpperQuota {
    fn rescan(&self) {
        let mut seen = std::collections::HashSet::new();
        let mut total = 0u64;
        let mut stack = vec![std::path::PathBuf::from(&self.upperdir)];
        while let Some(dir) = stack.pop() {
            let Ok(rd) = std::fs::read_dir(&dir) else { continue };
            for e in rd.flatten() {
                let Ok(m) = e.metadata() else { continue };
                if m.is_dir() {
                    stack.push(e.path());
                }
                if m.nlink() > 1 && !m.is_dir() && !seen.insert((m.dev(), m.ino())) {
                    continue;
                }
                total = total.saturating_add(m.blocks().saturating_mul(512));
            }
        }
        self.used.store(total, Ordering::Relaxed);
        self.stale.store(false, Ordering::Relaxed);
        *self.scanned_at.lock() = Instant::now();
    }
}
