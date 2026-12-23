// SPDX-License-Identifier: GPL-2.0-or-later
//
// `-o max_upper_bytes=N`: a bound on what the worktree costs its filesystem.
// Translated from src/quota.rs (commit 04ca1ff).
//
// The measure is, over the distinct inodes below the upper directory
// (hard links counted once; the trash is not counted: it has its own bound,
// trash_max, so deleting a file always gives its charge back): the data
// charge (see [`allocated`]:
// for a regular file its size rounded up to pages, or its allocation when
// that is larger; holes inside the size are charged as data) + INODE_COST
// (the inode and its directory entry, a fixed cost) + the bytes of its
// xattr names and values.
//
// Holes are charged because the writeback of a shared mmap cannot be
// refused: a store into a hole of a mapped file reaches this daemon only
// when the kernel writes the page back, after the writer was told it
// succeeded, and a refusal there loses the data with no error. Charging
// the size means the growth is refused where a caller can see it: at
// ftruncate (setattr), write, fallocate, copy_file_range or copy-up. For
// the same reason the writeback cache is off while the bound is active (a
// buffered write() must reach write() to be refused), see overlay.rs init.
//
// Every operation of this mount that adds to the measure first reserves its
// estimated growth: the reservation is a check-and-add under one lock, so
// concurrent callers cannot all pass the same check. After the call the
// reservation is replaced by the measured growth. Releases (unlink, rename
// over, truncation, hole punch) subtract their measured
// charge at once, so deleting files makes writes work again immediately.
//
// The counter lives in memory: no refusal ever walks a directory. A
// background thread measures the trees: once at start (the mount does not
// wait for it), and again after a refusal or a release that could not be
// measured exactly, at most once per RECONCILE, to correct what the counter
// cannot see (writers bypassing the mount, whiteouts, copied-up
// directories). Releases made while a measurement runs cancel growth admitted
// during the same walk, and are not overwritten by the walk's result (a file
// counted twice is corrected by the next measurement; one missed never is;
// after the first measurement the deltas apply over the larger of the walk's
// total and the counter at its start). Until the first measurement completes,
// growth is admitted while the growth since start fits in N.
//
// An upper already above N at mount is accepted as is: nothing is deleted,
// every growth fails until it shrinks.

#include "quota.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <thread>
#include <unordered_set>
#include <utility>

#include "error.hpp"
#include "fuse/time.hpp"
#include "log.hpp"
#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"
#include "util.hpp"

namespace ovl::quota {

namespace {

constexpr uint64_t PAGE = 4096;

struct State {
    /// Measured (or settled) bytes.
    uint64_t used;
    /// Bytes reserved by calls in progress.
    uint64_t inflight;
    /// The first measurement completed.
    bool measured;
    /// A measurement is running: growth and releases settled meanwhile alter
    /// its result.
    bool scanning;
    /// `used` when the running measurement started: its base, so that deltas
    /// observed during the walk are applied to a known state.
    uint64_t scan_base;
    uint64_t grown_during_scan;
    uint64_t released_during_scan;
    /// Growth settled during the running measurement not yet canceled by a
    /// release (the first measurement has no baseline counter to fall back
    /// on: it adds only this to the walk's total).
    uint64_t pending_growth;
    /// A measurement was asked for (refusal, or a release not measured).
    bool wanted;
    /// When <upperdir>.quota was last written.
    std::optional<std::chrono::steady_clock::time_point> reported;
};

struct UpperQuota {
    uint64_t cap;
    std::vector<std::string> roots;
    /// <upperdir>.quota: the last refusal, for a daemonized mount whose
    /// stderr is /dev/null.
    std::string report;
    // Rust: parking_lot::Mutex<State> + parking_lot::Condvar. parking_lot's
    // Condvar waits on a MutexGuard, so the condition and its mutex are one
    // object: std::condition_variable_any can do that, std::condition_variable
    // cannot (it waits on std::unique_lock<std::mutex> only).
    State state;
    std::mutex state_mutex;
    /// Rust: parking_lot::Condvar `wake`, waited on WITH `state_mutex` -- one
    /// mutex for both, so the flag check and the start of the sleep are one
    /// critical section and no notify can fall between them (see
    /// cobble_libstop). A C++ second mutex for the wait loses a wakeup: copyup
    /// measured 500k back-to-back requests parking the thread for ever.
    std::condition_variable wake;

    UpperQuota() = default;
    UpperQuota(const UpperQuota &) = delete;
    UpperQuota &operator=(const UpperQuota &) = delete;
    // Movable: Rust moves the value into the OnceLock. std::condition_variable_any
    // has no move constructor, so the move leaves OTHER's condition alone: it
    // is never used after the move (init() moves a local, then discards it).
    UpperQuota(UpperQuota &&other) noexcept
        : cap(other.cap), roots(std::move(other.roots)), report(std::move(other.report)),
          state(other.state) {
        other.cap = 0;
    }
    UpperQuota &operator=(UpperQuota &&) = delete;
};

/// Rust: `static QUOTA: OnceLock<UpperQuota>`, reached with OnceLock::get()
/// (a read of an immutable value) and answered by OnceLock::set() (the
/// caller ignores its Err when already set). C++: set once under a mutex.
///
/// One process, one mount (the daemon maps one mount per process), so the
/// slot is never dropped: the reconciler thread started by start() outlives
/// main's return, and destroying a std::mutex or a
/// std::condition_variable_any a live thread waits on never returns -- the
/// daemon then hung at exit with max_upper_bytes (measured by parity: the
/// process stayed in futex_wait forever after the session ended). Rust leaks
/// the same value, a static; this is the leak made deliberate.
UpperQuota *quota_slot = nullptr;
std::mutex quota_slot_mutex;
/// The measuring thread. Rust: a detached Builder-spawned thread whose
/// JoinHandle is dropped, which detaches it. C++: an object destroyed at exit
/// time must not be joinable (std::thread's destructor terminates the
/// process, measured by parity as an abort at exit, rc 134), so it detaches
/// as soon as it is made joinable.
std::thread reconciler_thread;

UpperQuota *get() { return quota_slot; }

/// Rust: a.saturating_add(b) / a.saturating_sub(b) / a.saturating_mul(b).
uint64_t saturating_mul(uint64_t a, uint64_t b) {
    constexpr uint64_t max = ~uint64_t{0};
    return (b != 0 && a > max / b) ? max : a * b;
}

uint64_t saturating_add(uint64_t a, uint64_t b) {
    return a > ~uint64_t{0} - b ? ~uint64_t{0} : a + b;
}

uint64_t saturating_sub(uint64_t a, uint64_t b) { return a < b ? 0 : a - b; }

uint64_t data_charge(uint32_t mode, uint64_t size, uint64_t blocks) {
    const uint64_t alloc = saturating_mul(blocks, 512);
    if ((mode & S_IFMT) == S_IFREG) {
        // Rust: alloc.max(size.next_multiple_of(PAGE)); ovl::next_multiple_of
        // returns value itself for a size of 0, as Rust's does.
        const uint64_t pages = next_multiple_of(size, PAGE);
        return alloc > pages ? alloc : pages;
    }
    return alloc;
}

void apply(uint64_t reserved, uint64_t actual) {
    UpperQuota *q = get();
    if (q == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(q->state_mutex);
    State &s = q->state;
    s.inflight = saturating_sub(s.inflight, reserved);
    s.used = saturating_add(s.used, actual);
    if (s.scanning) {
        s.grown_during_scan = saturating_add(s.grown_during_scan, actual);
        s.pending_growth = saturating_add(s.pending_growth, actual);
    }
}

void request_measure(UpperQuota &q, State &s) {
    // Rust: set under the guard, notify while holding it (parking_lot's
    // Condvar::notify_one) -- the waiter is in the same critical section
    // either way, so no wakeup can be lost.
    if (!s.wanted) {
        s.wanted = true;
        q.wake.notify_one();
    }
}

/// The report line of report(): Rust format! of the JSON object.
std::string report_line(uint64_t secs, uint64_t growth, const State &s, uint64_t cap) {
    std::string line = "{\"time\": " + std::to_string(secs);
    line += ", \"refused_bytes\": " + std::to_string(growth);
    line += ", \"upper_bytes\": " + std::to_string(s.used);
    line += ", \"measured\": ";
    line += s.measured ? "true" : "false";
    line += ", \"inflight_bytes\": " + std::to_string(s.inflight);
    line += ", \"cap_bytes\": " + std::to_string(cap);
    line += "}\n";
    return line;
}

/// Keep the refusal of GROWTH as one JSON object in <upperdir>.quota
/// (replaced through a rename, never appended; at most once per RECONCILE):
/// a daemonized mount's log goes to /dev/null, so without it the numbers
/// reach nobody.
void report(UpperQuota &q, State &s, uint64_t growth) {
    const auto now = std::chrono::steady_clock::now();
    if (s.reported && now - *s.reported < RECONCILE) {
        return;
    }
    s.reported = now;
    const auto since_epoch = fuse::ll::system_now().time_since_epoch();
    // Rust: SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0).
    constexpr auto zero = std::chrono::system_clock::duration::zero();
    const uint64_t secs =
        since_epoch < zero
            ? 0
            : static_cast<uint64_t>(
                  std::chrono::duration_cast<std::chrono::seconds>(since_epoch).count());
    const std::string line = report_line(secs, growth, s, q.cap);
    const std::string tmp = q.report + ".tmp";
    // Rust: std::fs::write(&tmp, line).and_then(|()| std::fs::rename(&tmp, &q.report));
    // R1: std::fs lives in ovl::sys::stdfs; its error prints as FsError /
    // io::Error does ("No such file or directory (os error 2)").
    std::expected<void, int> result = sys::stdfs::write(tmp, line);
    if (result.has_value()) {
        result = sys::stdfs::rename(tmp, q.report);
    }
    if (!result.has_value()) {
        LOG_WARN("max_upper_bytes: writing {}: {}", q.report,
                 FsError::from_errno(result.error()).to_string());
    }
}

} // namespace

namespace detail {

// Rust: the Drop impls, written where the Rust module has them (Drop for
// Ticket, Drop for Held); they read the value back out, which Rust's
// self.0 does with no state of its own.
void ticket_drop(uint64_t bytes) noexcept { apply(bytes, 0); }

void held_drop(uint64_t bytes) noexcept { apply(bytes, bytes); }

} // namespace ovl::quota::detail

namespace {

/// Reads one inode's xattr names and values from PATH (Rust xattr_bytes).
uint64_t xattr_bytes(std::string_view path) {
    std::vector<uint8_t> buf(4096, 0);
    uint64_t n = 0;
    for (;;) {
        auto r = sys::llistxattr(path, buf.data(), buf.size());
        if (r.has_value()) {
            n = *r;
            break;
        }
        // Rust: Err(e) if e.0 == libc::ERANGE && buf.len() <= (1 << 24) => buf.resize(buf.len() *
        // 4, 0), Err(_) => return 0.
        if (r.error().err == ERANGE && buf.size() <= (1u << 24)) {
            buf.resize(buf.size() * 4, 0);
            continue;
        }
        return 0;
    }
    uint64_t total = 0;
    size_t start = 0;
    while (start < static_cast<size_t>(n)) {
        size_t end = start;
        while (end < static_cast<size_t>(n) && buf[end] != 0) {
            ++end;
        }
        // Rust's split advances the iterator; the C++ loop advances start by
        // hand, before every branch that leaves the iteration (the UTF-8 skip
        // included: a `continue` that did not move start rescan the same
        // segment forever).
        const size_t next = end + 1;
        if (end > start) {
            const std::string_view name(reinterpret_cast<const char *>(buf.data() + start),
                                        end - start);
            // Rust: let Ok(name) = std::str::from_utf8(name) else { continue };
            if (!is_valid_utf8(name)) {
                start = next;
                continue;
            }
            // An empty buffer asks for the value's size.
            auto v = sys::lgetxattr(path, name, static_cast<uint8_t *>(nullptr), 0);
            const uint64_t value_len = v.has_value() ? static_cast<uint64_t>(*v) : 0;
            total = saturating_add(total, static_cast<uint64_t>(name.size()) + value_len);
        }
        start = next;
    }
    return total;
}

/// The background measurer: waits for a request, then measures (at most
/// once per RECONCILE).
///
/// The wait is the Rust one, on ONE mutex: `q.wake.wait(state_lock, pred)`
/// takes the state mutex, releases it for the duration of the sleep and takes
/// it back to re-check the flag, so the check and the start of the sleep are
/// one critical section and a notify can never fall between them. No second
/// mutex (copyup measured that shape losing a wakeup under 500k back-to-back
/// requests), no polling, no timeout.
void cobble_libstop(UpperQuota &q) {
    std::optional<std::chrono::steady_clock::time_point> last;
    for (;;) {
        {
            // Rust: `while !s.wanted { q.wake.wait(&mut s); }` -- the flag is
            // read and the sleep started under ONE mutex, the state mutex that
            // condition_variable takes and releases around the wait, so a
            // notify cannot fall between the check and the wait.
            std::unique_lock<std::mutex> state_lock(q.state_mutex);
            q.wake.wait(state_lock, [&q] { return q.state.wanted; });
        }
        if (last) {
            const auto since = std::chrono::steady_clock::now() - *last;
            if (since < RECONCILE) {
                std::this_thread::sleep_for(RECONCILE - since);
            }
        }
        {
            std::lock_guard<std::mutex> guard(q.state_mutex);
            q.state.wanted = false;
            q.state.scanning = true;
            q.state.scan_base = q.state.used;
            q.state.grown_during_scan = 0;
            q.state.released_during_scan = 0;
            q.state.pending_growth = 0;
        }
        // The walk allocates (its directory stack, the path strings, the set of
        // seen inodes). A thread body may not let that exception out: it would
        // reach the std::thread entry point and terminate the daemon, mounted
        // filesystem and all. A round that could not be measured is retried:
        // wanted is re-armed, scanning cleared, and the next wake re-walks.
        try {
            const auto started = std::chrono::steady_clock::now();
            const uint64_t total = measure(q.roots);
            std::lock_guard<std::mutex> guard(q.state_mutex);
            State &s = q.state;
            const bool first = !s.measured;
            const uint64_t grown = s.grown_during_scan;
            const uint64_t released = s.released_during_scan;
            const uint64_t pending = s.pending_growth;
            if (!s.measured) {
                // First measurement: `used` holds only the growth since start
                // (no baseline), so it cannot be a base. The walk's total is
                // the baseline, plus the growth admitted during the walk that
                // no release canceled: bytes created and deleted during the
                // walk (the fill file of test-review-8, the measured failure
                // described below) leave nothing, and a release of pre-existing
                // bytes is not subtracted again (the walk may already have
                // missed the file).
                s.used = saturating_add(total, pending);
            } else if (released == 0) {
                s.used = saturating_add(total, grown);
            } else {
                // C++: the Rust formula `s.used = total + grown_during_scan` is
                // wrong when a release runs during the walk: release() only
                // subtracted from `used`, which the walk's result overwrote,
                // and the growth of bytes created and then deleted during the
                // walk stayed added. Measured: CI run 49577102878,
                // test-review-8-quota-counters (no-ovl-whiteouts, daemonized),
                // the first measurement of a 200k-inode upper ran while the
                // test wrote and deleted the fill file: "measured 205004800
                // bytes ... (304094239 bytes grown meanwhile)" set used =
                // 509099039 over a 300000000 cap and the next write was refused
                // with "charge 509099039 bytes" (reproduced locally with the
                // same numbers; unit test quota_reconcile_test).
                //
                // The walk's total is a snapshot taken over time, so it may
                // include or omit a file released during it. The larger of the
                // total and `used` at the walk's start (`scan_base`) is the
                // base: a total that saw the deleted file is not lowered twice,
                // and a total that missed it does not lose bytes the counter
                // already held. Growth and releases observed during the walk
                // are then applied as the net delta the mount itself made.
                const uint64_t base = total > s.scan_base ? total : s.scan_base;
                s.used = saturating_sub(saturating_add(base, grown), released);
            }
            LOG_INFO(
                "max_upper_bytes: measured {} bytes over {} in {} ms ({} bytes grown, {} bytes "
                "released meanwhile)",
                total, ovl::dbg(q.roots),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count(),
                grown, released);
            // Growth during the walk may be counted twice (seen by the walk and
            // settled): measure again to correct it.
            if (s.grown_during_scan > 0) {
                s.wanted = true;
            }
            s.scanning = false;
            s.measured = true;
            last = std::chrono::steady_clock::now();
            if (first && s.used > q.cap) {
                LOG_WARN("max_upper_bytes: {} charge {} bytes, above the cap {}; growth fails with "
                         "ENOSPC until it shrinks",
                         ovl::dbg(q.roots), s.used, q.cap);
            }
        } catch (const std::exception &e) {
            {
                std::lock_guard<std::mutex> guard(q.state_mutex);
                q.state.scanning = false;
                // The cap keeps being enforced on the growth since start; the
                // next refusal asks for another round.
                q.state.wanted = true;
            }
            // last keeps the loop's RECONCILE back-off, so an exhausted heap is
            // not walked again in a tight loop.
            last = std::chrono::steady_clock::now();
            LOG_WARN("max_upper_bytes: measuring {}: {}; the counter is not corrected this round",
                     ovl::dbg(q.roots), e.what());
        } catch (...) {
            {
                std::lock_guard<std::mutex> guard(q.state_mutex);
                q.state.scanning = false;
                q.state.wanted = true;
            }
            last = std::chrono::steady_clock::now();
            LOG_WARN("max_upper_bytes: measuring {} failed; the counter is not corrected this round",
                     ovl::dbg(q.roots));
        }
    }
}

} // namespace

void init(uint64_t cap, const std::string *upperdir) {
    // Rust: let (Some(upperdir), true) = (upperdir, cap > 0) else { return };
    if (upperdir == nullptr || !(cap > 0)) {
        return;
    }
    std::lock_guard<std::mutex> guard(quota_slot_mutex);
    // Rust: let _ = QUOTA.set(q); -- the first set wins, a later one is ignored.
    if (quota_slot) {
        return;
    }
    UpperQuota q{};
    q.cap = cap;
    q.roots = std::vector<std::string>{*upperdir};
    // Rust: format!("{}.quota", upperdir.trim_end_matches('/'))
    std::string trimmed = *upperdir;
    while (!trimmed.empty() && trimmed.back() == '/') {
        trimmed.pop_back();
    }
    q.report = trimmed + ".quota";
    State &s = q.state;
    s.used = 0;
    s.inflight = 0;
    s.measured = false;
    s.scanning = false;
    s.scan_base = 0;
    s.grown_during_scan = 0;
    s.released_during_scan = 0;
    s.pending_growth = 0;
    s.wanted = true;
    s.reported = std::nullopt;
    // Rust: QUOTA.set(q) -- absent so far (checked above), so this sets it.
    quota_slot = new UpperQuota(std::move(q));
}

void start() {
    if (get() == nullptr) {
        return;
    }
    // Rust: thread::Builder::new().name("upper-quota").spawn(reconciler).
    // C++: std::thread carries no name; nothing in the daemon reads it.
    //
    // The thread is std::thread::detach()-style as Rust's Builder-spawn
    // handle is: it lives for the process. Its exit path is cobble_libstop
    // (the parking_lot "cobble" pattern): parking_lot's Mutex frees its
    // thread-list node inside the unlock, so a destructor that waits on the
    // state mutex while this thread is about to sleep parks on that freed
    // node and never wakes (measured by the owner: the daemon exits 3 to 15 s
    // after unmount with this thread asleep in condition_variable_any::wait,
    // the oracle in 0.145 s). Draining the condition instead of waiting on it
    // keeps the thread going until the process dies.
    UpperQuota *q = get();
    try {
        reconciler_thread = std::thread([q] { cobble_libstop(*q); });
        reconciler_thread.detach();
    } catch (const std::exception &e) {
        // std::exception, not std::system_error: creating a thread throws the
        // former for a refused thread (EAGAIN) and the latter's sibling
        // std::bad_alloc for the state object it allocates, and both mean the
        // same thing here -- no measuring thread.
        LOG_ERROR("max_upper_bytes: starting the measuring thread failed ({}); the counter is "
                  "never corrected",
                  e.what());
    }
}

void measure_now() {
    UpperQuota *q = get();
    if (q == nullptr) {
        return;
    }
    const uint64_t total = measure(q->roots);
    std::lock_guard<std::mutex> guard(q->state_mutex);
    q->state.used = total;
    q->state.measured = true;
    q->state.wanted = false;
}

bool active() { return get() != nullptr; }

uint64_t allocated(const struct stat &st) {
    return data_charge(st.st_mode, static_cast<uint64_t>(st.st_size),
                       static_cast<uint64_t>(st.st_blocks));
}

uint64_t size_charge(uint64_t size) { return next_multiple_of(size, PAGE); }

uint64_t meta_charge(const struct stat &m) {
    // Rust: std::fs::Metadata m.mode(), m.size(), m.blocks() -- the same three
    // fields struct stat carries.
    return data_charge(m.st_mode, static_cast<uint64_t>(m.st_size),
                       static_cast<uint64_t>(m.st_blocks)) +
           INODE_COST;
}

std::expected<Ticket, int> reserve(uint64_t growth) {
    UpperQuota *q = get();
    if (q == nullptr) {
        return Ticket::of(0);
    }
    std::lock_guard<std::mutex> guard(q->state_mutex);
    State &s = q->state;
    // Before the first measurement `used` holds only the growth since start.
    if (growth == 0 || saturating_add(saturating_add(s.used, s.inflight), growth) <= q->cap) {
        s.inflight += growth;
        return Ticket::of(growth);
    }
    request_measure(*q, s);
    LOG_WARN("max_upper_bytes: refused {} bytes (ENOSPC): {} charge {} bytes{}, {} more "
             "reserved by calls in progress, cap {}; the trash is not counted",
             growth, ovl::dbg(q->roots), s.used,
             s.measured ? "" : " (first measurement still running: growth since start only)",
             s.inflight, q->cap);
    report(*q, s, growth);
    return std::unexpected(ENOSPC);
}

void settle(Ticket t, uint64_t actual) {
    // Rust: let reserved = t.0; std::mem::forget(t); apply(reserved, actual);
    // C++: taking the value and disarming the ticket is the forget, so the
    // destructor does not apply (reserved, 0) after this.
    const uint64_t reserved = t.bytes();
    t.disarm();
    apply(reserved, actual);
}

void release(uint64_t bytes) {
    if (bytes == 0) {
        return;
    }
    if (UpperQuota *q = get(); q != nullptr) {
        std::lock_guard<std::mutex> guard(q->state_mutex);
        q->state.used = saturating_sub(q->state.used, bytes);
        if (q->state.scanning) {
            q->state.released_during_scan = saturating_add(q->state.released_during_scan, bytes);
            q->state.pending_growth = saturating_sub(q->state.pending_growth, bytes);
        }
    }
}

void freed() {
    if (UpperQuota *q = get(); q != nullptr) {
        std::lock_guard<std::mutex> guard(q->state_mutex);
        request_measure(*q, q->state);
    }
}

uint64_t inode_charge(std::string_view path, const struct stat &m) {
    return meta_charge(m) + xattr_bytes(path);
}

uint64_t measure(const std::vector<std::string> &roots) {
    // Rust: HashSet<(u64, u64)> of (Dev, Ino).
    struct DevIno {
        uint64_t dev;
        uint64_t ino;
        bool operator==(const DevIno &) const = default;
    };
    struct DevInoHash {
        size_t operator()(const DevIno &k) const noexcept {
            return std::hash<uint64_t>{}(k.ino * 0x9e3779b97f4a7c15ULL + k.dev);
        }
    };
    std::unordered_set<DevIno, DevInoHash> seen;
    uint64_t total = 0;
    std::vector<std::string> stack(roots.begin(), roots.end());
    while (!stack.empty()) {
        std::string dir = std::move(stack.back());
        stack.pop_back();
        // Rust: std::fs::read_dir(&dir) -- Err => continue.
        auto rd = sys::stdfs::read_dir(dir);
        if (!rd.has_value()) {
            continue;
        }
        // Rust: for e in rd.flatten() { let Ok(m) = e.metadata() else { continue }; ... }
        for (const auto &entry : *rd) {
            // Rust: let Ok(m) = e.metadata() else { continue };
            if (!entry.metadata) {
                continue;
            }
            const struct stat &m = *entry.metadata;
            if (S_ISDIR(m.st_mode)) {
                stack.push_back(entry.path);
            } else if (m.st_nlink > 1 && !seen.insert({m.st_dev, m.st_ino}).second) {
                continue;
            }
            total = saturating_add(total, inode_charge(entry.path, m));
        }
    }
    return total;
}

std::expected<Held, int> hold(uint64_t growth) {
    auto t = reserve(growth);
    if (!t.has_value()) {
        return std::unexpected(t.error());
    }
    const uint64_t n = t->bytes();
    t->disarm();
    return Held::of(n);
}

} // namespace ovl::quota
