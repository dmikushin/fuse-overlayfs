// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the #[cfg(test)] module of fuser 0.17.0 time.rs: the same tests, the same names, the
// same assertions.

#include "fuse/time.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <utility>

namespace {

using ovl::fuse::ll::system_time_from_time;
using ovl::fuse::ll::time_from_system_time;
using namespace std::chrono;

// fuser: UNIX_EPOCH is system_clock's epoch in C++ (C++20 [time.clock.system]: 1970-01-01).
constexpr system_clock::time_point UNIX_EPOCH{};

// fuser: Duration::new(secs, nanos): the sum of the two parts.
constexpr nanoseconds duration_new(uint64_t secs, uint32_t nanos) {
    return nanoseconds{static_cast<int64_t>(secs)} * 1'000'000'000 + nanoseconds{nanos};
}

// fuser: fn test_time_from_system_time_negative()
TEST(fuse_time, test_time_from_system_time_negative) {
    const system_clock::time_point before_epoch = UNIX_EPOCH - duration_new(1, 200'000'000);
    const std::pair<int64_t, uint32_t> got = time_from_system_time(before_epoch);
    EXPECT_EQ(-2, got.first);
    EXPECT_EQ(800'000'000u, got.second);
}

// fuser: fn test_time_from_system_time_i64_min_boundary()
//
// C++ deviation, measured: libstdc++'s system_clock is a count of nanoseconds in an int64 (the
// same resolution as fuser's SystemTime, but with int64 range), so UNIX_EPOCH -
// Duration::new(i64::MAX as u64 + 1, 0) is 1 s AFTER the epoch in a C++ time_point and the three
// inputs of the Rust test cannot be represented. The rule the test pins (fuser's Err branch,
// time.rs 26-36) is checked by the expression it is: for a signed count `n` of nanoseconds before
// the epoch, secs = floor(n / 1e9), nanos = n - secs * 1e9, saturating to (i64::MIN, 0) at
// |n| = i64::MAX + 1. time_from_system_time is exact for the whole range a C++ time_point can
// hold (see test_time_from_system_time_negative and test_time_from_system_time_extremes).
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

    // The same rule, reached through the function at the smallest instant a C++ time_point can
    // hold: i64::MIN nanoseconds before the epoch.
    std::pair<int64_t, uint32_t> got = time_from_system_time(UNIX_EPOCH + nanoseconds{INT64_MIN});
    EXPECT_EQ(-9223372037, got.first);
    EXPECT_EQ(145'224'192u, got.second);
    got = time_from_system_time(UNIX_EPOCH + nanoseconds{INT64_MIN + 1});
    EXPECT_EQ(-9223372037, got.first);
    EXPECT_EQ(145'224'193u, got.second);
}

// fuser's time.rs compiled verbatim (a copy of the file with its two functions renamed and a main
// added, rustc 1.100.1) produced the expected values below for system_time_from_time(secs, nsecs)
// followed by time_from_system_time. Cases whose instant does not fit C++'s int64-nanosecond
// clock are not listed (they saturate here; see src/fuse/time.hpp).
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
        EXPECT_EQ(c.want_secs, got.first);
        EXPECT_EQ(c.want_nanos, got.second);
    }
}

// The extremes of the range: i64::MAX and i64::MIN nanoseconds.
TEST(fuse_time, test_time_from_system_time_extremes) {
    std::pair<int64_t, uint32_t> got = time_from_system_time(UNIX_EPOCH + nanoseconds{INT64_MAX});
    EXPECT_EQ(INT64_MAX / 1'000'000'000, got.first);
    EXPECT_EQ(INT64_MAX % 1'000'000'000, got.second);
    got = time_from_system_time(UNIX_EPOCH + nanoseconds{-1});
    EXPECT_EQ(-1, got.first);
    EXPECT_EQ(999'999'999u, got.second);
}

} // namespace
