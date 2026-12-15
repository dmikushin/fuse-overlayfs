// SPDX-License-Identifier: GPL-2.0-or-later
//
// Regression test for the counter reconciliation race in src/quota.cpp
// (cobble_libstop): a release during a running measurement was overwritten by
// the measurement's result.  CI run 49577102878, test-review-8-quota-counters
// (no-ovl-whiteouts, daemonized): the first measurement of a 200k-inode upper
// was still running while the test wrote and deleted the fill file; when the
// walk finished, s.used = total + grown_during_scan (total 205004800 bytes
// measured, 304094239 bytes grown meanwhile) came to 509099039 bytes over a
// 300000000 cap, although the file was deleted: the refusal that followed
// said "charge 509099039 bytes".
//
// The test starts the first measurement on a tree large enough that the walk
// takes tens of milliseconds, then settles growth and releases it again in a
// tight loop until the walk ends.  The release is what the old formula lost:
// it added every settle to grown_during_scan but never subtracted a release,
// so bytes that were created and deleted during the walk stayed charged.
//
// One TEST per binary: the quota slot is a process-wide OnceLock, and the
// measuring thread lives until the process exits.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "quota.hpp"

namespace ovl {
namespace {

class TempDir {
public:
    TempDir() {
        const char *base = std::getenv("TMPDIR");
        std::string pattern =
            std::string(base != nullptr ? base : "/tmp") + "/ovl-quota-rec-XXXXXX";
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) != nullptr) {
            path_ = buf.data();
        }
    }
    ~TempDir() {
        std::error_code ec;
        if (!path_.empty()) {
            std::filesystem::remove_all(path_, ec);
        }
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

    const std::string &path() const { return path_; }

private:
    std::string path_;
};

void create_file(const std::string &path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ::close(fd);
    }
}

} // namespace

// A release during a running measurement must not be overwritten by the
// measurement's total: bytes grown and released during the walk stay released.
TEST(QuotaReconcile, release_during_scan_is_kept) {
    TempDir tmp;
    ASSERT_FALSE(tmp.path().empty());
    const std::string upper = tmp.path() + "/up";
    ASSERT_EQ(::mkdir(upper.c_str(), 0755), 0);
    constexpr int DIRS = 100;
    constexpr int FILES = 1000;
    for (int d = 0; d < DIRS; ++d) {
        const std::string sub = upper + "/d" + std::to_string(d);
        ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
        for (int f = 0; f < FILES; ++f) {
            create_file(sub + "/f" + std::to_string(f));
        }
    }

    // The measured baseline; also the cost of one walk of this tree, used to
    // bound the wait for the background measurement.
    const std::vector<std::string> roots{upper};
    const auto walk_start = std::chrono::steady_clock::now();
    const uint64_t baseline = quota::measure(roots);
    const auto walk_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - walk_start)
                             .count();
    ASSERT_GE(baseline, static_cast<uint64_t>(DIRS * FILES) * quota::INODE_COST);
    ASSERT_GT(walk_ms, 0);

    // G is the growth one operation settles and releases during the walk.  The
    // cap leaves room for G from an empty counter and for a probe of G/2 from
    // the true baseline, but not from the old buggy counter (baseline + G...).
    const uint64_t G = baseline;
    const uint64_t cap = baseline + G / 2;

    quota::init(cap, &upper);
    ASSERT_TRUE(quota::active());
    quota::start();

    // Settle growth and release it again, back to back, until a reserve of G
    // fails: that happens as soon as the measurement finishes and the counter
    // is at least the baseline (the old formula leaves baseline + n*G; the
    // fixed one baseline).  Every cycle that runs during the walk is a
    // create-then-delete pair as far as the counter is concerned.
    int cycles = 0;
    bool scan_done = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        auto ticket = quota::reserve(G);
        if (!ticket.has_value()) {
            scan_done = true;
            break;
        }
        quota::settle(std::move(*ticket), G);
        quota::release(G);
        ++cycles;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(scan_done) << "the background measurement did not finish; cycles=" << cycles;
    // At least one create/release completed while the scan was running (the
    // walk takes many milliseconds and a cycle takes microseconds).
    ASSERT_GT(cycles, 2);

    // The baseline is charged (the scan finished and set it), and the growth
    // settled and released during the scan left no charge behind: a write of
    // G/2 fits under the cap.  With the old formula used = baseline + n*G
    // (n >= 1) and this reserve fails with ENOSPC.
    auto probe = quota::reserve(G / 2);
    EXPECT_TRUE(probe.has_value())
        << "reserve after the scan failed (errno " << (probe ? 0 : probe.error()) << ") after "
        << cycles << " settle/release cycles during the measurement";
}

} // namespace ovl
