// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the #[cfg(test)] module of src/sys/dir.rs. Test names are the Rust
// names verbatim (PLAN section 6: every Rust #[test] exists as a TEST() with the
// same name).
//
// Rust used tempfile::tempdir() and std::fs to build the tree; here the
// directory comes from mkdtemp in TMPDIR and the tree from ovl::sys::stdfs, the
// module that owns every std::fs call of the port. The tests then open the
// directory with libc open() exactly as the Rust tests did, because the point is
// a DirStream built from a descriptor the caller owns.

#include "sys/dir.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "sys/stdfs.hpp"

namespace {

struct TempDir {
    std::string path;

    TempDir() {
        const char *tmpdir = ::getenv("TMPDIR");
        std::string tmpl = std::string(tmpdir != nullptr && *tmpdir != '\0' ? tmpdir : "/tmp") +
                           "/ovl_sysdir_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) != nullptr) {
            path = buf.data();
        }
    }

    ~TempDir() {
        if (!path.empty()) {
            auto ignored = ovl::sys::stdfs::remove_dir_all(path);
            (void)ignored;
        }
    }

    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
};

bool contains(const std::vector<std::string> &names, std::string_view want) {
    for (const auto &name : names) {
        if (name == want) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST(SysDir, test_dir_stream_lists_entries) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    ASSERT_TRUE(ovl::sys::stdfs::write(dir.path + "/file1", "").has_value());
    ASSERT_TRUE(ovl::sys::stdfs::write(dir.path + "/file2", "").has_value());
    ASSERT_TRUE(ovl::sys::stdfs::create_dir(dir.path + "/subdir").has_value());

    int fd = ::open(dir.path.c_str(), O_DIRECTORY | O_RDONLY);
    ASSERT_GE(fd, 0);

    auto stream = ovl::sys::DirStream::from_raw_fd(fd);
    ASSERT_TRUE(stream.has_value());
    std::vector<std::string> names;
    while (auto entry = stream->next_entry()) {
        names.push_back(entry->name);
    }

    ::close(fd);

    ASSERT_TRUE(contains(names, "."));
    ASSERT_TRUE(contains(names, ".."));
    ASSERT_TRUE(contains(names, "file1"));
    ASSERT_TRUE(contains(names, "file2"));
    ASSERT_TRUE(contains(names, "subdir"));
}

TEST(SysDir, test_dir_stream_empty_dir) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    int fd = ::open(dir.path.c_str(), O_DIRECTORY | O_RDONLY);
    ASSERT_GE(fd, 0);

    auto stream = ovl::sys::DirStream::from_raw_fd(fd);
    ASSERT_TRUE(stream.has_value());
    std::vector<std::string> names;
    while (auto entry = stream->next_entry()) {
        names.push_back(entry->name);
    }

    ::close(fd);

    // Empty dir should only have . and ..
    ASSERT_EQ(names.size(), 2u);
    ASSERT_TRUE(contains(names, "."));
    ASSERT_TRUE(contains(names, ".."));
}
