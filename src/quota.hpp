// SPDX-License-Identifier: GPL-2.0-or-later
//
// -o max_upper_bytes=N: a bound on what the worktree costs its filesystem.
// Translated from src/quota.rs (commit 04ca1ff).

#ifndef OVL_QUOTA_HPP
#define OVL_QUOTA_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace ovl::quota {

/// Minimum interval between two background measurements.
//  const RECONCILE: Duration = Duration::from_secs(1);
inline constexpr std::chrono::seconds RECONCILE{1};

/// Fixed cost of one inode with its directory entry: tmpfs keeps a
/// shmem_inode_info (~0.8 KiB) and a dentry (~0.2 KiB) per name.
//  pub const INODE_COST: u64 = 1024;
inline constexpr uint64_t INODE_COST = 1024;

/// PAGE is private to quota.rs (const PAGE: u64 = 4096); the translation keeps
/// it in an unnamed namespace of quota.cpp so that a caller cannot round a
/// charge by a page size other than the one measured with.

/// State mirrors quota.rs `struct State`; private to quota.cpp.
/// UpperQuota mirrors quota.rs `pub struct UpperQuota`: one per process,
/// created by init() and reached only through QUOTA.
/// QUOTA: OnceLock<UpperQuota> -> the function-local static of state().

/// A reservation of `bytes`; hand it back with `settle`.
/// Rust: #[must_use] pub struct Ticket(u64); Drop returns the reservation.
/// C++: the destructor of Ticket calls settle(0) unless the ticket was
/// settled; there is no std::mem::forget in settle, so `reserved` is saved.
namespace detail {
/// Rust: the module scope a Drop impl shares with its struct. The two Drop
/// impls (Ticket, Held) and init() are defined here in quota.cpp.
void ticket_drop(uint64_t bytes) noexcept;
void held_drop(uint64_t bytes) noexcept;
} // namespace ovl::quota::detail

class Ticket {
public:
    Ticket(Ticket &&other) noexcept : bytes_(other.bytes_), active_(other.active_) {
        other.active_ = false;
    }
    Ticket &operator=(Ticket &&other) noexcept {
        if (this != &other) {
            drop();
            bytes_ = other.bytes_;
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }
    /// Rust: `impl Drop for Ticket` -> apply(self.0, 0) (the call failed
    /// before growing anything).
    ~Ticket() { drop(); }
    Ticket(const Ticket &) = delete;
    Ticket &operator=(const Ticket &) = delete;

    uint64_t bytes() const noexcept { return bytes_; }
    /// Rust: std::mem::forget(t): the destructor must not return the
    /// reservation a second time (settle() and hold() hand it on).
    void disarm() noexcept { active_ = false; }

    /// Not in Rust (there the tuple field is the door); the one way to build
    /// a Ticket from reserve() and hold().
    static Ticket of(uint64_t bytes) noexcept { return Ticket(bytes); }

private:
    /// Rust: `pub struct Ticket(u64)` -- the field is reachable inside the
    /// module only; C++: a private constructor, reached by Ticket::of().
    Ticket(uint64_t bytes) noexcept : bytes_(bytes) {}
    void drop() noexcept {
        if (active_) {
            active_ = false;
            detail::ticket_drop(bytes_);
        }
    }
    uint64_t bytes_;
    bool active_ = true;
};

/// A reservation kept as the charge when dropped: for metadata growth whose
/// measured size is not worth a stat (an inode, an xattr); the next
/// measurement replaces the estimate.
class Held {
public:
    Held(Held &&other) noexcept : bytes_(other.bytes_), active_(other.active_) {
        other.active_ = false;
    }
    Held &operator=(Held &&other) noexcept {
        if (this != &other) {
            drop();
            bytes_ = other.bytes_;
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }
    /// Rust: `impl Drop for Held` -> apply(self.0, self.0).
    ~Held() { drop(); }

    Held(const Held &) = delete;
    Held &operator=(const Held &) = delete;

    /// Not in Rust (there the tuple field is the door); the one way to build
    /// a Held from hold().
    static Held of(uint64_t bytes) noexcept { return Held(bytes); }

private:
    explicit Held(uint64_t bytes) noexcept : bytes_(bytes) {}
    void drop() noexcept {
        if (active_) {
            active_ = false;
            detail::held_drop(bytes_);
        }
    }
    uint64_t bytes_;
    bool active_ = true;
};

/// Arm the bound for this process (one mount per process).  `cap == 0` or no
/// upper directory leaves every operation unmetered. The first measurement
/// runs on a background thread.
void init(uint64_t cap, const std::string *upperdir);

/// Start the measuring thread. Called after the daemonizing fork: fork
/// copies only the calling thread, so a thread started before it is lost in
/// the daemon, with any lock it held at that instant (the daemon's quota
/// state mutex: every growth then waits forever).
void start();

/// Measure the upper now, instead of start()'s first background measurement:
/// after a restore the counter is exact before the first request. Called
/// before start().
void measure_now();

bool active();

/// The data charge of `st`: for a regular file its size rounded up to whole
/// pages, or its allocation when that is larger (fallocate beyond the
/// size); for anything else its allocation.
uint64_t allocated(const struct stat &st);

/// The data charge of a regular file of SIZE bytes without allocation
/// beyond it.
uint64_t size_charge(uint64_t size);

/// Data charge + INODE_COST of the inode M describes (xattrs not counted:
/// the background measurement adds them).
uint64_t meta_charge(const struct stat &m);

/// Reserve `growth` bytes, or fail with ENOSPC. Never measures: a refusal
/// asks the background thread for a measurement and returns at once.
std::expected<Ticket, int> reserve(uint64_t growth);

/// Replace the reservation T by the measured growth ACTUAL.
void settle(Ticket t, uint64_t actual);

/// BYTES measured as given back (a removal, a truncation, an eviction).
void release(uint64_t bytes);

/// Some space may have been released but was not measured: the background
/// thread measures again.
void freed();

/// The measure of one inode (see the module documentation).
uint64_t inode_charge(std::string_view path, const struct stat &m);

/// The measure of every distinct inode below ROOTS (the roots themselves
/// excluded: they exist without the worktree's doing).
uint64_t measure(const std::vector<std::string> &roots);

std::expected<Held, int> hold(uint64_t growth);

} // namespace ovl::quota

#endif // OVL_QUOTA_HPP
