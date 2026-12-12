// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the #[cfg(test)] module of fuser 0.17.0 time.rs: the same tests, the same names, the same
// assertions wherever the assertion is about fuser's rule rather than about the tick of this
// platform's system_clock.
//
// system_clock::duration is nanoseconds under libstdc++ and microseconds under libc++ (measured
// with NDK r28c), so a test may not spell an instant as `time_point{nanoseconds{n}}` (that does not
// even construct there) nor expect a nanosecond value back from an instant whose nanosecond field
// is not a whole number of ticks. Every instant below is built from a duration the clock can hold
// exactly (milliseconds) or from the clock's own ends, and `kTickNanos` is the one place the
// resolution is named.

#include "fuse/time.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <utility>

namespace {

using ovl::fuse::ll::system_time_from_time;
using ovl::fuse::ll::time_from_system_time;
using ovl::fuse::ll::time_from_timespec;
using ovl::fuse::ll::time_from_unix;
using ovl::fuse::ll::timespec_from_time;
using namespace std::chrono;

// fuser: UNIX_EPOCH is system_clock's epoch in C++ (C++20 [time.clock.system]: 1970-01-01).
constexpr system_clock::time_point UNIX_EPOCH{};

// One tick of this clock, in nanoseconds: 1 on libstdc++ (nanoseconds), 1000 on libc++'s
// microsecond clock. A test that needs more resolution than this cannot be written at all, and
// one that needs exactly this much says so.
constexpr int64_t kTickNanos = nanoseconds{system_clock::duration{1}}.count();

// An instant a whole number of milliseconds from the epoch, which every libc holds exactly.
constexpr system_clock::time_point at_ms(int64_t ms) {
    return time_point_cast<system_clock::duration>(UNIX_EPOCH + milliseconds{ms});
}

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
    const system_clock::time_point before_epoch = at_ms(-1200); // -1.2 s
    const std::pair<int64_t, uint32_t> got = time_from_system_time(before_epoch);
    EXPECT_EQ(-2, got.first);
    EXPECT_EQ(800'000'000u, got.second);
}

// fuser: fn test_time_from_system_time_i64_min_boundary()
//
// The rule the Rust test pins is fuser's Err branch of SystemTime::duration_since(UNIX_EPOCH)
// (time.rs 26-36): for a signed count `n` of nanoseconds before the epoch,
// secs = floor(n / 1e9), nanos = n - secs * 1e9, saturating to (i64::MIN, 0) at
// |n| = i64::MAX + 1. The saturation arm cannot be reached from a C++ time_point at all (a clock
// holds at most 2^63 of its own ticks, i.e. at most 2^63 seconds), so what is checked here is the
// branch formula itself -- unchanged from the Rust test -- and then, at the smallest and largest
// instants this clock can hold, that time_from_system_time reproduces it exactly (a property that
// holds on any clock, see kClockMin/kClockMax).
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

    // The same rule at the smallest instant this clock can hold: its split is the Err branch's
    // result for the clock's own tick count, and it is reproduced by the general function.
    const std::pair<int64_t, uint32_t> low = time_from_system_time(system_clock::time_point::min());
    EXPECT_EQ(ovl::fuse::ll::kClockMin.first, low.first);
    EXPECT_EQ(ovl::fuse::ll::kClockMin.second, low.second);
    EXPECT_LT(low.second, 1'000'000'000u);
    // One tick later, and the second count is still the floor of the (negative) instant.
    const std::pair<int64_t, uint32_t> low_plus_one =
        time_from_system_time(system_clock::time_point::min() + system_clock::duration{1});
    EXPECT_EQ(low.first, low_plus_one.first);
    EXPECT_EQ(low.second + static_cast<uint32_t>(kTickNanos), low_plus_one.second);
}

// fuser's time.rs compiled verbatim (a copy of the file with its two functions renamed and a main
// added, rustc 1.100.1) produced the expected values below for system_time_from_time(secs, nsecs)
// followed by time_from_system_time. A case whose nanosecond field is not a whole number of this
// clock's ticks is skipped when the clock is coarser than a nanosecond: the instant cannot hold
// that digit, so no round trip through a time_point can return it (see src/fuse/time.hpp).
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
        if (c.nsecs % static_cast<uint32_t>(kTickNanos) != 0) {
            continue; // sub-tick digit: not representable on this clock
        }
        const std::pair<int64_t, uint32_t> got =
            time_from_system_time(system_time_from_time(c.secs, c.nsecs));
        EXPECT_EQ(c.want_secs, got.first) << "secs=" << c.secs << " nsecs=" << c.nsecs;
        EXPECT_EQ(c.want_nanos, got.second) << "secs=" << c.secs << " nsecs=" << c.nsecs;
    }
}

// The extremes of the range, as a property that holds whatever the clock's tick is: the split of
// the clock's ends comes back to the same end through time_from_unix, and one nanosecond past the
// end saturates there.
TEST(fuse_time, test_time_from_system_time_extremes) {
    std::pair<int64_t, uint32_t> got = time_from_system_time(system_clock::time_point::max());
    EXPECT_EQ(ovl::fuse::ll::kClockMax.first, got.first);
    EXPECT_EQ(ovl::fuse::ll::kClockMax.second, got.second);
    EXPECT_LT(got.second, 1'000'000'000u);
    EXPECT_EQ(system_clock::time_point::max(), time_from_unix(got.first, got.second));
    EXPECT_EQ(system_clock::time_point::min(),
              time_from_unix(ovl::fuse::ll::kClockMin.first, ovl::fuse::ll::kClockMin.second));

    EXPECT_EQ(system_clock::time_point::max(), time_from_unix(got.first, got.second + 1));
    EXPECT_EQ(system_clock::time_point::min(), time_from_unix(ovl::fuse::ll::kClockMin.first, 0));
    EXPECT_EQ(system_clock::time_point::max(), time_from_unix(INT64_MAX, INT64_MAX));
    EXPECT_EQ(system_clock::time_point::min(), time_from_unix(INT64_MIN, INT64_MIN));

    // One tick before the epoch: the split is (-1, 1e9 - tick) on every clock.
    got = time_from_system_time(UNIX_EPOCH - system_clock::duration{1});
    EXPECT_EQ(-1, got.first);
    EXPECT_EQ(1'000'000'000u - static_cast<uint32_t>(kTickNanos), got.second);
}

// New with the chrono port: time_from_unix carries nanoseconds into seconds (Rust's Duration::new)
// and floors, so every (secs, nanos) pair survives a split round trip in its normalised form, and
// the two functions agree on both sides of the epoch. The pairs are the ones fuser's tests use
// plus the internal branches (a negative nanosecond field, a field of several seconds).
TEST(fuse_time, test_time_from_unix_normalises_and_round_trips) {
    const std::pair<int64_t, int64_t> pairs[] = {
        {0, 0},  {0, 1},  {0, 999'999'999}, {0, 999'999'000},      {1, 0},
        {-1, 0}, {0, -1}, {-1, -1},         {0, 1'500'000'000},    {-2, 2'500'000'000},
        {5, -1}, {-5, 1}, {-4, 1'000},      {-1'000'000'000, 123},
    };
    for (const auto &[secs, nanos] : pairs) {
        const auto want = normalise(secs, nanos);
        if (want.second % static_cast<uint32_t>(kTickNanos) != 0) {
            continue; // sub-tick digit: not representable on this clock
        }
        const system_clock::time_point t = time_from_unix(secs, nanos);
        const auto got = time_from_system_time(t);
        EXPECT_EQ(want, got) << "secs=" << secs << " nanos=" << nanos;
        // And the pair denotes the same instant after the round trip.
        EXPECT_EQ(t, time_from_unix(got.first, got.second));
    }
}

// New with the chrono port: the wire form and struct timespec are the two representations that
// convert, and they disagree about a negative value on purpose (see src/fuse/time.hpp). This is
// the one place both are pinned together.
TEST(fuse_time, test_wire_and_timespec_disagree_before_the_epoch) {
    // Wire: a negative second count carries the nanosecond field as part of its magnitude, so
    // fuser's (-1, 500000) is 1969-12-31T23:59:58.9995.
    const system_clock::time_point wire = system_time_from_time(-1, 500'000);
    EXPECT_EQ(std::make_pair(int64_t(-2), 999'500'000u), time_from_system_time(wire));
    // struct timespec: tv_sec and tv_nsec are a true pair, so the same instant is
    // (tv_sec = -2, tv_nsec = 999500000), and (tv_sec = -1, tv_nsec = 500000) is a different
    // instant, 0.9995 s before the epoch.
    const struct timespec minus_one_point_five = {.tv_sec = -2, .tv_nsec = 999'500'000};
    EXPECT_EQ(wire, time_from_timespec(minus_one_point_five));
    const struct timespec minus_zero_point_five = {.tv_sec = -1, .tv_nsec = 500'000};
    EXPECT_EQ(std::make_pair(int64_t(-1), 500'000u),
              time_from_system_time(time_from_timespec(minus_zero_point_five)));
    // A pre-1970 timestamp survives the timespec round trip on every clock...
    const struct timespec back = timespec_from_time(time_from_timespec(minus_one_point_five));
    EXPECT_EQ(minus_one_point_five.tv_sec, back.tv_sec);
    EXPECT_EQ(minus_one_point_five.tv_nsec, back.tv_nsec);
    // ... and a whole-second instant keeps its nanosecond field at zero.
    EXPECT_EQ(0, timespec_from_time(at_ms(-1000)).tv_nsec);
    EXPECT_EQ(-1, timespec_from_time(at_ms(-1000)).tv_sec);
}

} // namespace
