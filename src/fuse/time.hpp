// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: time.rs -- time conversion utilities for FUSE operations.
//
// Rust times are std::time::SystemTime (UNIX_EPOCH +- Duration, with nanosecond precision); C++
// times are std::chrono::system_clock::time_point, whose epoch is UNIX_EPOCH (C++20 requires
// system_clock's epoch to be 1970-01-01) and whose duration is whatever libstdc++ chooses. The
// conversions below go through int64 seconds + uint32 nanoseconds exactly as fuser's do, so the
// wire values (fuse_attr.atime/atimensec, ...) are identical whatever the clock's tick.
//
// Namespace (ruling F1, as asked by llreq2): fuser's time.rs is a crate-root module, and both of
// its functions are used from `ll` here -- system_time_from_time by ll/request.hpp (SetAttr),
// time_from_system_time by ll/reply.hpp -- so they live in ovl::fuse::ll, where each caller
// writes them unqualified. src/fuse/fuse.hpp re-exports the crate-root surface.

#ifndef OVL_FUSE_TIME_HPP
#define OVL_FUSE_TIME_HPP

#include <chrono>
#include <cstdint>
#include <utility>

namespace ovl::fuse::ll {

/// Converts a `system_clock::time_point` to a tuple of (seconds, nanoseconds) since the Unix
/// epoch.
///
/// This handles times before the Unix epoch by returning negative seconds.
/// Values that overflow `i64` are saturated to `i64::MAX` or `i64::MIN`.
inline std::pair<int64_t, uint32_t>
time_from_system_time(const std::chrono::system_clock::time_point &system_time) {
    try {
        // Convert to signed 64-bit time with epoch at 0
        const auto since_epoch = system_time.time_since_epoch();
        if (since_epoch >= std::chrono::system_clock::duration::zero()) {
            // Ok(duration) -> (i64::try_from(duration.as_secs()), duration.subsec_nanos())
            const int64_t nanos =
                std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count();
            return {nanos / 1'000'000'000, static_cast<uint32_t>(nanos % 1'000'000'000)};
        }
        // Err(before_epoch_error): d = before_epoch_error.duration(), the magnitude of the
        // (negative) difference, as its as_secs and subsec_nanos. Saturating, because -INT64_MIN
        // is not representable.
        const int64_t nanos =
            std::chrono::duration_cast<std::chrono::nanoseconds>(-since_epoch).count();
        const uint64_t secs = static_cast<uint64_t>(nanos) / 1'000'000'000;
        const uint32_t subsec = static_cast<uint32_t>(static_cast<uint64_t>(nanos) % 1'000'000'000);

        // Minus min representable value.
        if (secs > static_cast<uint64_t>(INT64_MAX)) {
            // Saturate.
            return {INT64_MIN, 0};
        } else if (subsec == 0) {
            return {-static_cast<int64_t>(secs), 0};
        }
        return {-static_cast<int64_t>(secs) - 1, 1'000'000'000 - subsec};
    } catch (const std::exception &) {
        // C++: a time_point outside std::chrono's range on a clock with a finer tick than a
        // nanosecond (fuser's SystemTime has no such limit); saturate as the overflow branch does.
        return system_time < std::chrono::system_clock::time_point{}
                   ? std::pair{INT64_MIN, uint32_t{0}}
                   : std::pair{INT64_MAX, 999'999'999u};
    }
}

/// Converts a tuple of (seconds, nanoseconds) since the Unix epoch to a `time_point`.
///
/// This handles negative seconds (times before the Unix epoch).
inline std::chrono::system_clock::time_point system_time_from_time(int64_t secs, uint32_t nsecs) {
    using std::chrono::duration_cast;
    using std::chrono::nanoseconds;
    using std::chrono::system_clock;
    if (secs >= 0) {
        return system_clock::time_point(duration_cast<system_clock::duration>(
            nanoseconds{secs} * 1'000'000'000 + nanoseconds{nsecs}));
    }
    // TODO: overflow
    // TODO: 1_000_000_000 - nsec
    return system_clock::time_point(
        duration_cast<system_clock::duration>(-(nanoseconds{-(secs + 1)} * 1'000'000'000 +
                                                nanoseconds{nsecs} + nanoseconds{1'000'000'000})));
}

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_TIME_HPP
