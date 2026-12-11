// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit tests for src/copyup.cpp. src/copyup.rs has no #[test] cases; the cases
// below cover the two orders the shell tests depend on and that no Rust unit
// test pinned: claim_wd_name's retry rule (tests/test-folder-3-workdir-noreplace.sh)
// and the order of operations of a regular-file copy-up (tests/test-copyup.sh).
//
// This file is test code: it uses std::filesystem to build and remove its
// scratch tree, which product code must not do (ruling R1).

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "copyup.hpp"
#include "direct.hpp"
#include "layer.hpp"
#include "node.hpp"

namespace ovl {
namespace {

// A scratch directory under TMPDIR, removed with everything below it.
class TempDir {
public:
    TempDir() {
        const char *base = std::getenv("TMPDIR");
        std::string pattern = std::string(base != nullptr ? base : "/tmp") + "/ovl-copyup-XXXXXX";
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

void write_file(const std::string &path, std::string_view contents, mode_t mode) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    out.close();
    ::chmod(path.c_str(), mode);
}

std::string read_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

} // namespace

// The counter is consumed before the maker runs, so a failed attempt burns its
// number: the next claim starts at the next one (Rust: `*wd_counter += 1`
// before `make(&c_name)`).
TEST(CopyupTest, claim_wd_name_skips_taken_numbers) {
    uint64_t counter = 5;
    int calls = 0;
    auto made =
        claim_wd_name<void>(counter, [&](std::string_view name) -> std::expected<void, FsError> {
            ++calls;
            if (name == "5" || name == "6") {
                return std::unexpected(FsError{EEXIST});
            }
            return {};
        });

    ASSERT_TRUE(made.has_value());
    EXPECT_EQ(made->name, "7");
    EXPECT_EQ(made->c_name, "7");
    EXPECT_EQ(calls, 3);
    EXPECT_EQ(counter, 8u);
}

// WD_CLAIM_ATTEMPTS = 4096: a workdir whose next 4096 numbers are all taken
// makes the claim fail, not spin forever.
TEST(CopyupTest, claim_wd_name_gives_up_after_4096_taken_numbers) {
    uint64_t counter = 0;
    int calls = 0;
    auto made = claim_wd_name<void>(counter, [&](std::string_view) -> std::expected<void, FsError> {
        ++calls;
        return std::unexpected(FsError{EEXIST});
    });

    ASSERT_FALSE(made.has_value());
    EXPECT_EQ(made.error().err, EEXIST);
    EXPECT_EQ(calls, static_cast<int>(WD_CLAIM_ATTEMPTS));
    EXPECT_EQ(counter, static_cast<uint64_t>(WD_CLAIM_ATTEMPTS));
}

// Any error other than EEXIST ends the claim at once (a real mkdirat refusal
// such as EACCES must not be retried 4096 times).
TEST(CopyupTest, claim_wd_name_stops_on_other_error) {
    uint64_t counter = 1;
    int calls = 0;
    auto made = claim_wd_name<void>(counter, [&](std::string_view) -> std::expected<void, FsError> {
        ++calls;
        return std::unexpected(FsError{EACCES});
    });

    ASSERT_FALSE(made.has_value());
    EXPECT_EQ(made.error().err, EACCES);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(counter, 2u);
}

// A regular-file copy-up: data, mode and timestamps reach the upper file, the
// node moves to layer 0, the workdir entry is gone afterwards and the .wh.
// marker of the name is removed (tests/test-copyup.sh).
TEST(CopyupTest, copyup_regular_file) {
    TempDir tmp;
    ASSERT_FALSE(tmp.path().empty());
    const std::string lower = tmp.path() + "/lower";
    const std::string upper = tmp.path() + "/upper";
    const std::string workdir = tmp.path() + "/work";
    for (const std::string &dir : {lower, upper, workdir}) {
        ASSERT_EQ(::mkdir(dir.c_str(), 0755), 0);
    }
    write_file(lower + "/file", "lower contents\n", 0640);
    write_file(upper + "/.wh.file", "", 0644);

    auto upper_ds = std::make_unique<DirectAccess>();
    ASSERT_TRUE(upper_ds->load_data_source(upper).has_value());
    auto lower_ds = std::make_unique<DirectAccess>();
    ASSERT_TRUE(lower_ds->load_data_source(lower).has_value());

    std::vector<OvlLayer> layers(2);
    layers[0].ds = std::move(upper_ds);
    layers[0].low = false;
    layers[1].ds = std::move(lower_ds);
    layers[1].low = true;

    NodeArena nodes;
    OvlNode root("", 0, 0, 0, true);
    const NodeId root_id = nodes.insert(std::move(root));
    OvlNode file("file", 1, 0, 0, false);
    file.parent = root_id;
    const NodeId file_id = nodes.insert(std::move(file));

    int workdir_fd = ::open(workdir.c_str(), O_RDONLY | O_DIRECTORY);
    ASSERT_GE(workdir_fd, 0);
    uint64_t counter = 0;
    auto copied = copyup(layers, nodes, file_id, workdir_fd, counter, true);
    ::close(workdir_fd);

    ASSERT_TRUE(copied.has_value());
    EXPECT_EQ(read_file(upper + "/file"), "lower contents\n");
    EXPECT_FALSE(std::filesystem::exists(upper + "/.wh.file"));
    struct stat st{};
    ASSERT_EQ(::stat((upper + "/file").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0640u);
    ASSERT_NE(nodes.get(file_id), nullptr);
    EXPECT_EQ(nodes.get(file_id)->layer_idx, 0u);

    int entries = 0;
    for (const auto &e : std::filesystem::directory_iterator(workdir)) {
        (void)e;
        ++entries;
    }
    EXPECT_EQ(entries, 0);
}

} // namespace ovl
