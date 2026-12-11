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

// fuser: UNIX_EPOCH, the SystemTime at 0 (C++20 [time.clock.system]: the system_clock's epoch is
// 1970-01-01, and it is time_point{}).
inline constexpr std::chrono::system_clock::time_point UNIX_EPOCH{};

// fuser: system_time_from_time builds UNIX_EPOCH +- Duration::new(secs, nsecs) and
// time_from_system_time reads a SystemTime back. fuser's SystemTime holds a signed 64-bit second
// count and a nanosecond field with no limit (Duration::from_secs of any u64 is a valid
// SystemTime there); C++ system_clock holds an int64 count of nanoseconds, so an instant outside
// about +-292.5 years of the epoch cannot exist here (INT64_MAX ns is 9223372036 s 854775807 ns).
// C++ deviation, measured and intentional: such an instant saturates at the clock's end, while
// fuser's exact value is (INT64_MAX s, nsecs) or (INT64_MIN s, nsecs). The round trip through
// system_time_from_time then yields the saturated instant's value instead of the input: e.g.
// system_time_from_time(INT64_MIN, 0) -> time_from_system_time = (-9223372037, 145224192) here,
// (-9223372038, 854775808) in fuser (fuser computes (INT64_MIN, 0) only when it is handed a
// SystemTime it could not build from C++'s clock). Inside the clock's range every step is
// fuser's, done on (seconds, nanoseconds) pairs, so nothing overflows.
inline constexpr uint64_t kNsPerSec = 1'000'000'000;
inline constexpr uint64_t kClockMaxSecs = static_cast<uint64_t>(INT64_MAX) / kNsPerSec;
inline constexpr uint32_t kClockMaxNanos =
    static_cast<uint32_t>(static_cast<uint64_t>(INT64_MAX) % kNsPerSec);
// The clock's negative end is INT64_MIN ns from the epoch: 2^63 ns, which is kClockMinSecs,
// kClockMinNanos.
inline constexpr uint64_t kClockMinSecs = static_cast<uint64_t>(INT64_MAX) / kNsPerSec;
inline constexpr uint32_t kClockMinNanos =
    static_cast<uint32_t>(static_cast<uint64_t>(INT64_MAX) % kNsPerSec) + 1;

// fuser: Duration::new(secs, nanos). Rust's Duration::new moves whole seconds out of nanos and
// saturates the result at Duration::MAX = (u64::MAX, 999_999_999) when the seconds carry; the
// only panic is a carry past u64::MAX.
struct DurationValue {
    uint64_t secs;  // Duration::as_secs()
    uint32_t nanos; // Duration::subsec_nanos()
};

inline DurationValue duration_new(uint64_t secs, uint32_t nanos) {
    const uint64_t carry = static_cast<uint64_t>(nanos) / kNsPerSec;
    const uint32_t rest = static_cast<uint32_t>(static_cast<uint64_t>(nanos) % kNsPerSec);
    if (carry > UINT64_MAX - secs) {
        return {UINT64_MAX, 999'999'999}; // Duration::MAX
    }
    return {secs + carry, rest};
}

// fuser: UNIX_EPOCH - Duration::new(secs, nsecs), saturated at the clock's negative end.
//
// SystemTime - Duration negates the duration in SystemTime's own (secs, nanos) form: secs
// becomes -secs and nanos becomes -nanos, normalised, so a duration with nanos != 0 goes one
// second further back plus kNsPerSec - nanos. The instant is therefore
// -(secs + (nanos != 0)) s + (kNsPerSec - nanos) ns, and it is compared against the clock's end
// in parts, so that only a value inside the clock's range is multiplied by 1e9.
inline std::chrono::system_clock::time_point epoch_minus(DurationValue d) {
    using std::chrono::nanoseconds;
    using std::chrono::system_clock;
    const bool frac = d.nanos != 0;
    // d.secs + 1 wraps only for d.secs == u64::MAX, far past the clock's end.
    const uint64_t neg_secs = frac && d.secs == UINT64_MAX ? UINT64_MAX : d.secs + (frac ? 1 : 0);
    const uint32_t add_nanos = frac ? static_cast<uint32_t>(kNsPerSec - d.nanos) : 0;
    // The integer part is -(neg_secs), i.e. -neg_secs seconds. With add_nanos > 0 the floor is
    // one second less negative: -neg_secs + 1 seconds and kNsPerSec - add_nanos = d.nanos.
    const uint64_t floor_secs = add_nanos > 0 ? neg_secs - 1 : neg_secs;
    const uint32_t floor_nanos = add_nanos > 0 ? d.nanos : 0;
    // Saturated at INT64_MIN, which is 2^63 ns before the epoch, (kClockMinSecs, kClockMinNanos);
    // floor_secs > 2^63 cannot be represented below and is past the end too.
    if (floor_secs > kClockMinSecs ||
        (floor_secs == kClockMinSecs && floor_nanos >= kClockMinNanos)) {
        return system_clock::time_point{nanoseconds{INT64_MIN}};
    }
    const uint64_t magnitude = floor_secs * kNsPerSec + floor_nanos;
    const int64_t ticks = static_cast<int64_t>(magnitude);
    return system_clock::time_point{nanoseconds{0 - ticks}};
}

// fuser: UNIX_EPOCH + Duration::new(secs, nsecs), saturated at INT64_MAX ns.
inline std::chrono::system_clock::time_point epoch_plus(DurationValue d) {
    using std::chrono::nanoseconds;
    using std::chrono::system_clock;
    if (d.secs > kClockMaxSecs || (d.secs == kClockMaxSecs && d.nanos > kClockMaxNanos)) {
        return system_clock::time_point{nanoseconds{INT64_MAX}};
    }
    const int64_t ticks = static_cast<int64_t>(d.secs * kNsPerSec + d.nanos);
    return system_clock::time_point{nanoseconds{ticks}};
}

// fuser: time_from_system_time. The Ok branch of SystemTime::duration_since(UNIX_EPOCH) is
// (d.as_secs(), d.subsec_nanos()) while as_secs fits an i64 (fuser saturates at (i64::MAX,
// 999_999_999)); the Err branch applies the rule "minus min representable value" to the
// magnitude. This clock reaches neither saturation: its positive end is below 2^62 seconds and
// its negative end is exactly INT64_MIN ns, (INT64_MIN, 0) by the Err rule.
inline std::pair<int64_t, uint32_t>
time_from_system_time(const std::chrono::system_clock::time_point &system_time) {
    const int64_t ticks = system_time.time_since_epoch().count();
    const uint64_t mag =
        ticks < 0 ? 0 - static_cast<uint64_t>(ticks) : static_cast<uint64_t>(ticks);
    const uint64_t secs = mag / kNsPerSec;
    const uint32_t nanos = static_cast<uint32_t>(mag % kNsPerSec);
    if (ticks >= 0) {
        // i64::try_from(duration.as_secs()): always Ok on this clock.
        return {static_cast<int64_t>(secs), nanos};
    }
    // Err(before_epoch_error). Minus min representable value.
    if (secs > static_cast<uint64_t>(INT64_MAX)) {
        // Saturate.
        return {INT64_MIN, 0};
    } else if (nanos == 0) {
        return {-static_cast<int64_t>(secs), 0};
    }
    return {-static_cast<int64_t>(secs) - 1, static_cast<uint32_t>(kNsPerSec - nanos)};
}

/// Converts a tuple of (seconds, nanoseconds) since the Unix epoch to a `time_point`.
///
/// This handles negative seconds (times before the Unix epoch).
inline std::chrono::system_clock::time_point system_time_from_time(int64_t secs, uint32_t nsecs) {
    if (secs >= 0) {
        return epoch_plus(duration_new(static_cast<uint64_t>(secs), nsecs));
    }
    // TODO: overflow
    // TODO: 1_000_000_000 - nsec
    return epoch_minus(duration_new(0 - static_cast<uint64_t>(secs), nsecs));
}

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_TIME_HPP
