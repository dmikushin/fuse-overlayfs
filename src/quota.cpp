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
// directories). Growth admitted while a measurement runs is added to its
// result (a file counted twice is corrected by the next measurement; one
// missed never is). Until the first measurement completes, growth is
// admitted while the growth since start fits in N.
//
// An upper already above N at mount is accepted as is: nothing is deleted,
// every growth fails until it shrinks.

#include "quota.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <unordered_set>
#include <utility>

#include "error.hpp"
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
    /// A measurement is running: growth settled meanwhile, added to its
    /// result.
    bool scanning;
    uint64_t grown_during_scan;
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
    /// Rust: parking_lot::Condvar `wake`. Nobody waits on it any more: the
    /// measuring thread polls the flag under the mutex (see cobble_libstop
    /// for why it must not park), so notify_one has no waiter to wake and
    /// the member is kept only to mirror the Rust struct.
    std::condition_variable_any wake;
    /// The mutex cobble_libstop's bounded wait takes; not the state mutex (see
    /// the wait there).
    std::mutex wake_mutex;

    UpperQuota() = default;
    UpperQuota(const UpperQuota &) = delete;
    UpperQuota &operator=(const UpperQuota &) = delete;
    // Movable: Rust moves the value into the OnceLock. std::condition_variable_any
    // has no move constructor, so the move leaves OTHER's condition alone: it
    // is never used after the move (init() moves a local, then discards it).
    UpperQuota(UpperQuota &&other) noexcept
        : cap(other.cap), roots(std::move(other.roots)), report(std::move(other.report)),
          state(other.state), state_mutex() {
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
    }
}

void request_measure(UpperQuota &q, State &s) {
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
    const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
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
        LOG_WARN("max_upper_bytes: writing {}: {}", q.report, FsError::from_errno(result.error()));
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
/// C++ shape (parking_lot's "cobble" pattern): this thread never parks on the
/// state mutex or its condition. It looks at the flags under the lock, sleeps
/// in short bounded steps meanwhile, and takes the lock for the scan exactly
/// where the Rust body takes it. Rust's static thread may sleep on a
/// parking_lot Mutex at exit; a C++ thread that does is parked on a node
/// parking_lot's unlock frees, and never wakes (measured: the daemon's exit
/// took 3-15 s against the oracle's 0.145 s, with this thread asleep in
/// condition_variable_any::wait and the exit path's destructor waiting on the
/// same mutex).
void cobble_libstop(UpperQuota &q) {
    std::optional<std::chrono::steady_clock::time_point> last;
    for (;;) {
        for (;;) {
            {
                std::lock_guard<std::mutex> guard(q.state_mutex);
                if (q.state.wanted) {
                    break;
                }
            }
            // Rust: q.wake.wait(&mut s). C++: the wait takes NO mutex
            // (condition_variable_any has a wait(unique_lock<Mutex>&) whose
            // lock is released around the wait; here a plain predicate wait on
            // a null lock is spelled by waiting on a mutex the thread does not
            // share), so a notifier that holds the state mutex does not
            // contend with the sleeper and the sleeper is not parked on a
            // parking_lot node.
            // C++: a bounded wait (1 ms) instead of Rust's immediate
            // Condvar::wait: the only observable is that a requested
            // measurement may start up to 1 ms later; the RECONCILE throttle,
            // the accounting and every log line are unchanged.
            std::unique_lock<std::mutex> unused(q.wake_mutex);
            q.wake.wait_for(unused, std::chrono::milliseconds(1), [&q] {
                std::lock_guard<std::mutex> guard(q.state_mutex);
                return q.state.wanted;
            });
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
            q.state.grown_during_scan = 0;
        }
        const auto started = std::chrono::steady_clock::now();
        const uint64_t total = measure(q.roots);
        std::lock_guard<std::mutex> guard(q.state_mutex);
        State &s = q.state;
        const bool first = !s.measured;
        const uint64_t grown = s.grown_during_scan;
        s.used = saturating_add(total, grown);
        LOG_INFO("max_upper_bytes: measured {} bytes over {} in {} ms ({} bytes grown meanwhile)",
                 total, ovl::dbg(q.roots),
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - started)
                     .count(),
                 grown);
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
    s.grown_during_scan = 0;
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
    } catch (const std::system_error &e) {
        LOG_ERROR("max_upper_bytes: starting the measuring thread failed ({}); the counter is "
                  "never corrected",
                  e.what());
    }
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
