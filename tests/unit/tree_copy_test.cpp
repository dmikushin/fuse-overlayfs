// SPDX-License-Identifier: GPL-2.0-or-later
//
// WriteGate and copy_tree by themselves; the whole path through a mount is
// tests/test-snapshot.sh.

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "gate.hpp"
#include "snapshot.hpp"
#include "tree_copy.hpp"

namespace fs = std::filesystem;

namespace {

class TreeCopy : public ::testing::Test {
protected:
    void SetUp() override {
        std::string pattern = (fs::temp_directory_path() / "tree-copy.XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        top = pattern;
        fs::create_directories(top / "src");
        fs::create_directories(top / "dst");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(top, ec);
    }
    auto copy() {
        const int s = ::open((top / "src").c_str(), O_RDONLY | O_DIRECTORY);
        const int d = ::open((top / "dst").c_str(), O_RDONLY | O_DIRECTORY);
        auto r = ovl::copy_tree(s, d, 4);
        ::close(s);
        ::close(d);
        return r;
    }
    struct stat at(const std::string &p) {
        struct stat st{};
        EXPECT_EQ(::lstat((top / p).c_str(), &st), 0) << p;
        return st;
    }
    fs::path top;
};

} // namespace

TEST_F(TreeCopy, whiteout_links_holes_and_modes) {
    ASSERT_EQ(::mknod((top / "src/white").c_str(), S_IFCHR | 0700, makedev(0, 0)), 0);
    std::ofstream(top / "src/a") << "data";
    fs::create_directory(top / "src/d");
    fs::create_hard_link(top / "src/a", top / "src/d/b");
    std::ofstream(top / "src/hole") << "x";
    fs::resize_file(top / "src/hole", 64 << 20);
    std::ofstream(top / "src/d/locked") << "secret";
    ASSERT_EQ(::chmod((top / "src/d/locked").c_str(), 0), 0);
    ASSERT_EQ(::chmod((top / "src/d").c_str(), 0), 0);

    const auto r = copy();
    ASSERT_TRUE(r.has_value()) << r.error().what << " " << r.error().err;
    EXPECT_EQ(r->entries, 6u);
    EXPECT_LT(r->copied_bytes, 1u << 20); // the hole was not read as data

    EXPECT_EQ(at("src/d").st_mode & 07777, 0u); // unlocked for the copy only
    EXPECT_EQ(at("dst/d").st_mode & 07777, 0u);
    ::chmod((top / "src/d").c_str(), 0700);
    ::chmod((top / "dst/d").c_str(), 0700);
    EXPECT_EQ(at("src/d/locked").st_mode & 07777, 0u);
    EXPECT_EQ(at("dst/d/locked").st_mode & 07777, 0u);
    EXPECT_EQ(at("dst/d/locked").st_size, 6);
    const struct stat white = at("dst/white");
    EXPECT_TRUE(S_ISCHR(white.st_mode) && white.st_rdev == makedev(0, 0));
    EXPECT_EQ(at("dst/a").st_ino, at("dst/d/b").st_ino);
    EXPECT_EQ(at("dst/hole").st_size, 64 << 20);
    EXPECT_LT(at("dst/hole").st_blocks, 1000);
}

TEST_F(TreeCopy, a_failure_names_the_entry_and_restores_modes) {
    fs::create_directories(top / "src/d");
    std::ofstream(top / "src/d/f") << "x";
    ASSERT_EQ(::chmod((top / "src/d/f").c_str(), 0), 0);
    fs::create_directories(top / "dst/d"); // the copy's mkdir collides
    const auto r = copy();
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().err, EEXIST);
    EXPECT_EQ(r.error().what, "mkdir d");
    EXPECT_EQ(at("src/d/f").st_mode & 07777, 0u);
}

TEST_F(TreeCopy, refuses_to_copy_into_itself) {
    fs::create_directories(top / "src/x/dst");
    const int s = ::open((top / "src").c_str(), O_RDONLY | O_DIRECTORY);
    const int d = ::open((top / "src/x/dst").c_str(), O_RDONLY | O_DIRECTORY);
    const auto r = ovl::copy_tree(s, d, 4);
    ::close(s);
    ::close(d);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().err, EINVAL);
}

TEST_F(TreeCopy, a_closed_umask_changes_nothing) {
    fs::create_directories(top / "src/d/e");
    std::ofstream(top / "src/d/e/f") << "data";
    std::ofstream(top / "src/large") << std::string(3 << 20, 'l');
    ASSERT_EQ(::chmod((top / "src/d").c_str(), 0751), 0);
    ASSERT_EQ(::chmod((top / "src/large").c_str(), 0640), 0);
    fs::create_directory(top / "upper");
    const mode_t old = ::umask(0777);
    const auto r = ovl::snapshot::restore(top / "src", top / "upper");
    ::umask(old);
    ASSERT_TRUE(r.has_value()) << r.error();
    EXPECT_EQ(at("upper/d").st_mode & 07777, 0751u);
    EXPECT_EQ(at("upper/large").st_mode & 07777, 0640u);
    EXPECT_EQ(at("upper/large").st_size, 3 << 20);
    EXPECT_EQ(at("upper/d/e/f").st_size, 4);
}

// A copy interrupted before its rename already has its final modes: nobody but
// root may remove an entry of such a directory as it is.
TEST_F(TreeCopy, a_leftover_with_closed_directories_is_replaced) {
    std::ofstream(top / "src/f") << "data";
    fs::create_directory(top / "upper");
    fs::create_directories(top / "upper.partial/ro/shut/in");
    std::ofstream(top / "upper.partial/ro/junk") << "x";
    fs::create_directory(top / "outside");
    fs::create_directory_symlink(top / "outside", top / "upper.partial/ro/link");
    ASSERT_EQ(::chmod((top / "outside").c_str(), 0500), 0);
    ASSERT_EQ(::chmod((top / "upper.partial/ro/shut").c_str(), 0), 0);
    ASSERT_EQ(::chmod((top / "upper.partial/ro").c_str(), 0555), 0);
    const auto r = ovl::snapshot::restore(top / "src", top / "upper");
    ASSERT_TRUE(r.has_value()) << r.error();
    EXPECT_EQ(at("upper/f").st_size, 4);
    EXPECT_FALSE(fs::exists(top / "upper/ro"));
    EXPECT_FALSE(fs::exists(fs::symlink_status(top / "upper.partial")));
    EXPECT_EQ(at("outside").st_mode & 07777, 0500u); // the link was not followed
}

TEST(WriteGate, closed_sees_no_operation_and_loses_none) {
    ovl::WriteGate gate;
    std::atomic<int> inside{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> done{0};
    std::vector<std::thread> writers;
    for (int i = 0; i < 8; ++i) {
        writers.emplace_back([&] {
            while (!stop) {
                const auto pass = gate.enter();
                ++inside;
                ++done;
                --inside;
            }
        });
    }
    // Closing against writers that never pause must not starve.
    for (int i = 0; i < 200; ++i) {
        const ovl::WriteGate::Closed closed(gate);
        const uint64_t before = done;
        EXPECT_EQ(inside, 0);
        std::this_thread::yield();
        EXPECT_EQ(done, before);
    }
    const uint64_t at_open = done;
    while (done < at_open + 100) {
        std::this_thread::yield();
    }
    stop = true;
    for (auto &w : writers) {
        w.join();
    }
}
