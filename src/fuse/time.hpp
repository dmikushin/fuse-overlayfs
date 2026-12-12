// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: time.rs -- the tree's clock: an instant is std::chrono::system_clock::time_point (C++20
// [time.clock.system]: its epoch is 1970-01-01), a span is a std::chrono::duration (ll::Duration is
// std::chrono::nanoseconds), and no code anywhere assumes what one clockwise tick of the clock
// costs. That assumption is what used to break the build: system_clock::duration is nanoseconds
// under libstdc++ and MICROSECONDS under libc++ (measured with NDK r28c), so
// `time_since_epoch().count()` is 1000x a nanosecond count there, and
// `time_point{nanoseconds{n}}` does not even construct (a nanosecond count does not convert to a
// microsecond one implicitly, the conversion is narrowing).
//
// Exactly two places change the representation, one function each:
//   * time_from_system_time / system_time_from_time: instant <-> the FUSE wire form
//     (u64 seconds + u32 nanoseconds), fuser's own pair of functions;
//   * timespec_from_time / time_from_timespec: instant <-> struct timespec, the form the syscalls
//     take (futimens/utimensat) and a stat returns (st_atim).
// Everything else in the tree is a chrono expression: duration_cast, floor<seconds>,
// time_point_cast, or arithmetic on time_points and durations.
//
// Namespace (ruling F1, as asked by llreq2): fuser's time.rs is a crate-root module, and both of
// its functions are used from `ll` here -- system_time_from_time by ll/request.hpp (SetAttr),
// time_from_system_time by ll/reply.hpp -- so they live in ovl::fuse::ll, where each caller writes
// them unqualified. src/fuse/fuse.hpp re-exports the crate-root surface.

#ifndef OVL_FUSE_TIME_HPP
#define OVL_FUSE_TIME_HPP

#include <chrono>
#include <cstdint>
#include <ctime>
#include <utility>

namespace ovl::fuse::ll {

// fuser: UNIX_EPOCH, the SystemTime at 0. C++20 [time.clock.system] fixes system_clock's epoch at
// 1970-01-01T00:00:00Z, so it is the default-constructed time_point.
inline constexpr std::chrono::system_clock::time_point UNIX_EPOCH{};

// 1e9, read from the duration type rather than typed out as a magic number.
inline constexpr int64_t kNanosPerSecond =
    std::chrono::nanoseconds{std::chrono::seconds{1}}.count();

namespace detail {

// An instant as the pair Rust's SystemTime::duration_since(UNIX_EPOCH) reports: whole seconds
// (floor, so an instant before the epoch with a non-zero remainder gets the more negative second
// count) and a nanosecond remainder in [0, 1e9). Pure chrono: duration_cast and floor do the
// arithmetic in whatever tick system_clock has.
//
// The split goes through truncating seconds and their remainder, not through
// floor<seconds>() first: converting the floor of the clock's most negative instant back into the
// clock's tick is itself an overflow (kClockMin is -9223372037 s, i.e. one second below INT64_MIN
// nanoseconds), while the truncated second count (-9223372036) converts safely and the negative
// remainder finishes the floor.
inline constexpr std::pair<int64_t, uint32_t>
split_since_epoch(const std::chrono::system_clock::time_point &t) {
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch());
    const auto rem = t.time_since_epoch() - secs; // |rem| < 1 s, in the clock's own duration
    int64_t whole = secs.count();
    int64_t nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(rem).count();
    if (nanos < 0) {
        nanos += kNanosPerSecond;
        --whole;
    }
    return {whole, static_cast<uint32_t>(nanos)};
}

} // namespace detail

// The ends of this clock in the same (seconds, nanoseconds) form. They are read from the clock, not
// assumed: (9223372036, 854775807) i.e. INT64_MAX nanoseconds on libstdc++, and
// (9223372036854, 775808000) i.e. INT64_MAX microseconds on libc++.
inline constexpr std::pair<int64_t, uint32_t> kClockMax =
    detail::split_since_epoch(std::chrono::system_clock::time_point::max());
inline constexpr std::pair<int64_t, uint32_t> kClockMin =
    detail::split_since_epoch(std::chrono::system_clock::time_point::min());
// |kClockMin|: the largest magnitude an instant before the epoch can have. -(kClockMin) =
// (-kClockMin.first - 1) s + (1e9 - kClockMin.second) ns, e.g. (9223372036, 854775808) for the
// nanosecond clock.
inline constexpr std::pair<int64_t, uint32_t> kClockMinMagnitude = {
    -kClockMin.first - 1, static_cast<uint32_t>(kNanosPerSecond - kClockMin.second)};

// The instant SECS seconds and NANOS nanoseconds after the epoch, on either side of it, saturating
// at the clock's ends. NANOS is normalised the way Rust's Duration::new normalises: whole seconds
// are carried into SECS and the remainder is a floor (non-negative), so callers may pass 1.5e9
// nanoseconds and get 1.5 seconds.
//
// Saturation is a documented deviation from fuser, not a defect: fuser's SystemTime carries a
// signed 64-bit second count and an unlimited nanosecond field, i.e. a range of 2^64 seconds,
// where C++'s clock holds at most INT64_MAX of its own ticks (292 billion years at a nanosecond
// tick, 292 million at libc++'s microsecond tick). An instant outside the clock's range becomes
// time_point::max()/min(), and time_from_system_time then reports the clock's end instead of the
// input. Inside the range every value is exact on a nanosecond clock; on a clock coarser than a
// nanosecond the sub-tick residual is dropped by duration_cast (the clock cannot hold it -- no
// time_point of that clock can), so a value that came from a nanosecond source comes back up to
// one tick nearer the epoch.
inline std::chrono::system_clock::time_point time_from_unix(int64_t secs, int64_t nanos) {
    using std::chrono::nanoseconds;
    using std::chrono::seconds;
    using std::chrono::system_clock;
    // Duration::new: whole seconds out of the nanosecond field. The carry is at most 4 for a u32
    // field (the wire form) and -1, 0 or +1 for a timespec, so with a sane caller the addition
    // cannot overflow; the guard keeps an int64 caller honest without a second range check.
    const int64_t carry = nanos / kNanosPerSecond;
    const bool overflows = carry > 0 ? secs > INT64_MAX - carry : secs < INT64_MIN - carry;
    if (overflows) {
        return carry > 0 ? system_clock::time_point::max() : system_clock::time_point::min();
    }
    secs += carry;
    nanos -= carry * kNanosPerSecond; // now in [0, 1e9)
    // Saturation at the clock's own ends, compared in parts so that nothing is multiplied by 1e9
    // before it is known to fit.
    if (secs > kClockMax.first ||
        (secs == kClockMax.first && nanos > static_cast<int64_t>(kClockMax.second))) {
        return system_clock::time_point::max();
    }
    if (secs < kClockMin.first ||
        (secs == kClockMin.first && nanos < static_cast<int64_t>(kClockMin.second))) {
        return system_clock::time_point::min();
    }
    // In range. A negative instant is split at secs + 1 with a negative remainder first, because
    // kClockMin.first seconds alone (e.g. -9223372037 s) is one tick past what the clock can hold
    // and would overflow it; the sub-second part then pulls it back inside.
    if (secs < 0) {
        ++secs;
        nanos -= kNanosPerSecond;
    }
    // The whole seconds are converted by the clock's own tick (seconds -> its duration is exact),
    // then the sub-second part is converted to that tick and added.
    const auto whole =
        std::chrono::time_point_cast<system_clock::duration>(UNIX_EPOCH + seconds{secs});
    return whole + std::chrono::duration_cast<system_clock::duration>(nanoseconds{nanos});
}

// fuser: time_from_system_time -- the ONE conversion from an instant to the FUSE wire form
// (fuse_attr.atime/atimensec and friends).
//
// Rust's time.rs reads a SystemTime back with duration_since(UNIX_EPOCH): the Ok branch yields
// (d.as_secs(), d.subsec_nanos()), and the Err branch (an instant before the epoch) applies the
// rule "minus the minimum representable value", (secs, nanos) -> (-secs - 1, 1e9 - nanos) for a
// non-zero nanos. Both branches are the floor split below. The Err branch's saturation (secs > i64
// ::MAX) cannot happen for a C++ clock: its whole range is at most 2^63 ticks of one second or
// finer.
inline std::pair<int64_t, uint32_t>
time_from_system_time(const std::chrono::system_clock::time_point &system_time) {
    return detail::split_since_epoch(system_time);
}

// fuser: system_time_from_time(secs: i64, nsecs: u32) -- the ONE conversion from the FUSE wire form
// to an instant. A non-negative second count is UNIX_EPOCH + Duration::new(secs, nsecs); a negative
// one is UNIX_EPOCH - Duration::new(-secs, nsecs), so on that side the nanosecond field is part of
// the MAGNITUDE: fuser's own test pins (-1, 1.5e9) at -3.5 s, not -0.5 s. Saturation at the clock's
// negative end as in time_from_unix.
inline std::chrono::system_clock::time_point system_time_from_time(int64_t secs, uint32_t nsecs) {
    if (secs >= 0) {
        return time_from_unix(secs, nsecs);
    }
    // |secs| as an unsigned magnitude: secs == INT64_MIN has no positive counterpart in int64.
    const uint64_t mag_secs = static_cast<uint64_t>(-(secs + 1)) + 1;
    // Duration::new carries whole seconds out of the nanosecond field before the subtraction.
    const uint64_t carry = static_cast<uint64_t>(nsecs) / static_cast<uint64_t>(kNanosPerSecond);
    const uint32_t mag_nanos = static_cast<uint32_t>(static_cast<uint64_t>(nsecs) %
                                                     static_cast<uint64_t>(kNanosPerSecond));
    const uint64_t mag_total = mag_secs + carry; // cannot wrap: mag_secs <= 2^63, carry <= 4
    if (mag_total > static_cast<uint64_t>(kClockMinMagnitude.first) ||
        (mag_total == static_cast<uint64_t>(kClockMinMagnitude.first) &&
         mag_nanos >= kClockMinMagnitude.second)) {
        return std::chrono::system_clock::time_point::min();
    }
    return time_from_unix(-static_cast<int64_t>(mag_total), -static_cast<int64_t>(mag_nanos));
}

// The ONE conversion from an instant to struct timespec, the form futimens/utimensat take and a
// stat returns. The split is the same floor split the wire form uses, so instant -> timespec ->
// instant is the identity on a nanosecond clock.
inline struct timespec timespec_from_time(const std::chrono::system_clock::time_point &t) {
    const auto [secs, nanos] = detail::split_since_epoch(t);
    return timespec{.tv_sec = static_cast<time_t>(secs), .tv_nsec = static_cast<long>(nanos)};
}

// The ONE conversion from struct timespec to an instant. tv_sec and tv_nsec are a true (seconds,
// nanoseconds) pair -- a pre-1970 timestamp has a negative tv_sec and a non-negative tv_nsec -- so
// this adds them, unlike system_time_from_time, where a negative second count carries the
// nanosecond field as part of its magnitude.
inline std::chrono::system_clock::time_point time_from_timespec(const struct timespec &ts) {
    return time_from_unix(static_cast<int64_t>(ts.tv_sec), static_cast<int64_t>(ts.tv_nsec));
}

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_TIME_HPP
