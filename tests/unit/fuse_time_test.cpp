// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the #[cfg(test)] module of fuser 0.17.0 time.rs: the same tests, the same names, the same
// assertions, plus three that pin what the port added (the two normalisations of time_from_unix,
// the wire-vs-timespec difference before the epoch, and the nanosecond tick of the instant type).
//
// The instant is ll::Instant -- a system_clock time point whose tick is a nanosecond on every
// platform -- so nothing here has to be written around the clock's own resolution: under libstdc++
// system_clock::duration IS nanoseconds and the two types are the same, under libc++ it is
// microseconds and Instant is the finer one that keeps Rust's SystemTime semantics.

#include "fuse/time.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <ratio>
#include <type_traits>
#include <utility>

namespace {

using ovl::fuse::ll::Instant;
using ovl::fuse::ll::system_time_from_time;
using ovl::fuse::ll::time_from_system_time;
using ovl::fuse::ll::time_from_timespec;
using ovl::fuse::ll::time_from_unix;
using ovl::fuse::ll::timespec_from_time;
using namespace std::chrono;

// fuser: UNIX_EPOCH is system_clock's epoch in C++ (C++20 [time.clock.system]: 1970-01-01).
constexpr Instant UNIX_EPOCH{};

// An instant a whole number of milliseconds from the epoch.
constexpr Instant at_ms(int64_t ms) { return UNIX_EPOCH + milliseconds{ms}; }

// Rust's Duration::new(secs, nanos) normalised to a (seconds, nanoseconds) pair with the
// nanosecond field in [0, 1e9), i.e. the pair Duration stores.
constexpr std::pair<int64_t, uint32_t> normalise(int64_t secs, int64_t nanos) {
    int64_t carry = nanos / 1'000'000'000;
    int64_t rest = nanos % 1'000'000'000;
    if (rest < 0) {
        rest += 1'000'000'000;
        --carry;
    }
    return {secs + carry, static_cast<uint32_t>(rest)};
}

// fuser: fn test_time_from_system_time_negative()
TEST(fuse_time, test_time_from_system_time_negative) {
    const Instant before_epoch = at_ms(-1200); // -1.2 s
    const std::pair<int64_t, uint32_t> got = time_from_system_time(before_epoch);
    EXPECT_EQ(-2, got.first);
    EXPECT_EQ(800'000'000u, got.second);
}

// fuser: fn test_time_from_system_time_i64_min_boundary()
//
// The rule the Rust test pins is fuser's Err branch of SystemTime::duration_since(UNIX_EPOCH)
// (time.rs 26-36): for a signed count `n` of nanoseconds before the epoch,
// secs = floor(n / 1e9), nanos = n - secs * 1e9, saturating to (i64::MIN, 0) at
// |n| = i64::MAX + 1. The saturation arm cannot be reached from an Instant at all (its range is
// 2^63 nanoseconds), so what is checked is the branch formula itself -- unchanged from the Rust
// test -- and then the split at the smallest and largest instants the type can hold, which is the
// same number on every platform (INT64_MIN and INT64_MAX nanoseconds from the epoch).
TEST(fuse_time, test_time_from_system_time_i64_min_boundary) {
    const auto fuser_err_branch = [](uint64_t secs,
                                     uint32_t nanos) -> std::pair<int64_t, uint32_t> {
        // Minus min representable value.
        if (secs > static_cast<uint64_t>(INT64_MAX)) {
            // Saturate.
            return {INT64_MIN, 0};
        } else if (nanos == 0) {
            return {-static_cast<int64_t>(secs), 0};
        }
        return {-static_cast<int64_t>(secs) - 1, 1'000'000'000 - nanos};
    };
    EXPECT_EQ(fuser_err_branch(static_cast<uint64_t>(INT64_MAX) + 1, 0).first, INT64_MIN);
    EXPECT_EQ(fuser_err_branch(static_cast<uint64_t>(INT64_MAX) + 1, 0).second, 0u);
    EXPECT_EQ(fuser_err_branch(static_cast<uint64_t>(INT64_MAX), 800'000'000).first, INT64_MIN);
    EXPECT_EQ(fuser_err_branch(static_cast<uint64_t>(INT64_MAX), 800'000'000).second, 200'000'000u);
    EXPECT_EQ(fuser_err_branch(static_cast<uint64_t>(INT64_MAX), 0).first, INT64_MIN + 1);

    // The same rule at the smallest instant an Instant can hold: INT64_MIN nanoseconds before the
    // epoch is -9223372037 s + 145224192 ns, and one nanosecond later moves only the nanoseconds.
    std::pair<int64_t, uint32_t> got = time_from_system_time(Instant::min());
    EXPECT_EQ(ovl::fuse::ll::kClockMin.first, got.first);
    EXPECT_EQ(ovl::fuse::ll::kClockMin.second, got.second);
    EXPECT_EQ(-9223372037, got.first);
    EXPECT_EQ(145'224'192u, got.second);
    got = time_from_system_time(Instant::min() + nanoseconds{1});
    EXPECT_EQ(-9223372037, got.first);
    EXPECT_EQ(145'224'193u, got.second);
}

// fuser's time.rs compiled verbatim (a copy of the file with its two functions renamed and a main
// added, rustc 1.100.1) produced the expected values below for system_time_from_time(secs, nsecs)
// followed by time_from_system_time. Every case runs now: the instant type holds the nanosecond
// digit the vectors carry, whatever the platform clock's tick is.
TEST(fuse_time, test_round_trip_against_fuser) {
    struct Case {
        int64_t secs;
        uint32_t nsecs;
        int64_t want_secs;
        uint32_t want_nanos;
    };
    const Case cases[] = {
        {-1, 1'500'000'000, -3, 500'000'000}, // Duration::new carries nsecs >= 1e9
        {-1, 2'000'000'000, -3, 0},
        {-2, 500'000'000, -3, 500'000'000},
        {0, 1'500'000'000, 1, 500'000'000},
        {-1, 0, -1, 0},
        {-5, 0, -5, 0},
        {0, 0, 0, 0},
        {0, 1, 0, 1},
        {5, 0, 5, 0},
        {-3, 0, -3, 0},
        {-4, 999'999'999, -5, 1},
        {-1'000'000'000, 0, -1'000'000'000, 0},
        {1'000'000'000, 0, 1'000'000'000, 0},
        {-9223372036LL, 709'551'616, -9223372037, 290'448'384},
        {9223372036LL, 854'775'807, 9223372036, 854'775'807},   // INT64_MAX ns
        {-9223372036LL, 854'775'808, -9223372037, 145'224'192}, // INT64_MIN ns
    };
    for (const Case &c : cases) {
        const std::pair<int64_t, uint32_t> got =
            time_from_system_time(system_time_from_time(c.secs, c.nsecs));
        EXPECT_EQ(c.want_secs, got.first) << "secs=" << c.secs << " nsecs=" << c.nsecs;
        EXPECT_EQ(c.want_nanos, got.second) << "secs=" << c.secs << " nsecs=" << c.nsecs;
    }
}

// The extremes of the range: INT64_MAX and INT64_MIN nanoseconds, saturated, on every platform.
TEST(fuse_time, test_time_from_system_time_extremes) {
    std::pair<int64_t, uint32_t> got = time_from_system_time(Instant::max());
    EXPECT_EQ(INT64_MAX / 1'000'000'000, got.first);
    EXPECT_EQ(INT64_MAX % 1'000'000'000, got.second);
    EXPECT_EQ(Instant::max(), time_from_unix(got.first, got.second));
    EXPECT_EQ(Instant::max(), time_from_unix(got.first, got.second + 1));

    got = time_from_system_time(UNIX_EPOCH - nanoseconds{1});
    EXPECT_EQ(-1, got.first);
    EXPECT_EQ(999'999'999u, got.second);

    got = time_from_system_time(Instant::min());
    EXPECT_EQ(Instant::min(), time_from_unix(got.first, got.second));
    EXPECT_EQ(Instant::min(), time_from_unix(ovl::fuse::ll::kClockMin.first, 0));
    EXPECT_EQ(Instant::max(), time_from_unix(INT64_MAX, INT64_MAX));
    EXPECT_EQ(Instant::min(), time_from_unix(INT64_MIN, INT64_MIN));
}

// New with the chrono port: time_from_unix carries nanoseconds into seconds (Rust's Duration::new)
// and floors, so every (secs, nanos) pair survives a split round trip in its normalised form, and
// the two functions agree on both sides of the epoch. The pairs are the ones fuser's tests use
// plus the internal branches (a negative nanosecond field, a field of several seconds).
TEST(fuse_time, test_time_from_unix_normalises_and_round_trips) {
    const std::pair<int64_t, int64_t> pairs[] = {
        {0, 0},  {0, 1},  {0, 999'999'999}, {0, 999'999'000},      {1, 0},
        {-1, 0}, {0, -1}, {-1, -1},         {0, 1'500'000'000},    {-2, 2'500'000'000},
        {5, -1}, {-5, 1}, {-4, 1'000},      {-1'000'000'000, 123}, {1'600'000'000, 123'456'789},
    };
    for (const auto &[secs, nanos] : pairs) {
        const auto want = normalise(secs, nanos);
        const Instant t = time_from_unix(secs, nanos);
        const auto got = time_from_system_time(t);
        EXPECT_EQ(want, got) << "secs=" << secs << " nanos=" << nanos;
        // And the pair denotes the same instant after the round trip.
        EXPECT_EQ(t, time_from_unix(got.first, got.second));
    }
}

// New with the chrono port: the wire form and struct timespec are the two representations that
// convert, and they disagree about a negative value on purpose (see src/fuse/time.hpp).
TEST(fuse_time, test_wire_and_timespec_disagree_before_the_epoch) {
    // Wire: a negative second count carries the nanosecond field as part of its magnitude, so
    // fuser's (-1, 500000) is 1969-12-31T23:59:58.9995.
    const Instant wire = system_time_from_time(-1, 500'000);
    EXPECT_EQ(std::make_pair(int64_t(-2), 999'500'000u), time_from_system_time(wire));
    // struct timespec: tv_sec and tv_nsec are a true pair, so the same instant is
    // (tv_sec = -2, tv_nsec = 999500000), and (tv_sec = -1, tv_nsec = 500000) is a different
    // instant, 0.9995 s before the epoch.
    const struct timespec minus_one_point_five = {.tv_sec = -2, .tv_nsec = 999'500'000};
    EXPECT_EQ(wire, time_from_timespec(minus_one_point_five));
    const struct timespec minus_zero_point_five = {.tv_sec = -1, .tv_nsec = 500'000};
    EXPECT_EQ(std::make_pair(int64_t(-1), 500'000u),
              time_from_system_time(time_from_timespec(minus_zero_point_five)));
    // A pre-1970 timestamp survives the timespec round trip.
    const struct timespec back = timespec_from_time(time_from_timespec(minus_one_point_five));
    EXPECT_EQ(minus_one_point_five.tv_sec, back.tv_sec);
    EXPECT_EQ(minus_one_point_five.tv_nsec, back.tv_nsec);
    // A whole-second instant keeps its nanosecond field at zero.
    EXPECT_EQ(0, timespec_from_time(at_ms(-1000)).tv_nsec);
    EXPECT_EQ(-1, timespec_from_time(at_ms(-1000)).tv_sec);
}

// New with the chrono port: the instant type keeps all nine digits on every platform. This is the
// property the port exists for -- under libc++ system_clock::duration is microseconds, and an
// instant stored in the clock's own time_point would truncate 123456789 to 123456000 -- so it is
// asserted on the type (at compile time) and on both conversions (at run time).
TEST(fuse_time, test_instant_keeps_nanoseconds_on_every_clock) {
    static_assert(std::ratio_equal_v<Instant::period, std::nano>,
                  "an Instant ticks in nanoseconds");
    static_assert(Instant::duration::period::den == 1'000'000'000);
    // The clock's own time_point converts into an Instant without narrowing; the other direction is
    // the narrowing one, and only system_now() performs it.
    static_assert(std::is_convertible_v<system_clock::time_point, Instant>);

    // A value with all nine digits: (1600000000 s, 123456789 ns).
    const Instant nine_digits = time_from_unix(1'600'000'000, 123'456'789);
    EXPECT_EQ(123'456'789,
              duration_cast<nanoseconds>(nine_digits.time_since_epoch()).count() % 1'000'000'000);
    EXPECT_EQ(std::make_pair(int64_t(1'600'000'000), 123'456'789u),
              time_from_system_time(nine_digits));
    EXPECT_EQ(123'456'789, timespec_from_time(nine_digits).tv_nsec);
    // ... and it comes back through both conversions unchanged.
    EXPECT_EQ(nine_digits, time_from_unix(1'600'000'000, 123'456'789));
    EXPECT_EQ(nine_digits, time_from_timespec(timespec_from_time(nine_digits)));
    // A pre-1970 instant keeps them too (1969-12-31T23:59:58.876543211).
    const Instant before = time_from_unix(-2, 876'543'211);
    EXPECT_EQ(std::make_pair(int64_t(-2), 876'543'211u), time_from_system_time(before));
    EXPECT_EQ(before, time_from_timespec(timespec_from_time(before)));
}

} // namespace
