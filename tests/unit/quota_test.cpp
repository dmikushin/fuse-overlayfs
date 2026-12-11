// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit test of src/quota.rs, ported one to one (PLAN section 1: the Rust
// #[test] exists as a GoogleTest TEST() with the same name).
//
// The Rust test reaches data_charge(), private to the module; its
// assertions are made here through the public functions that use it:
// allocated() for the block counts and the non-regular modes, size_charge()
// is the same data_charge for a regular file with no allocation.

#include <gtest/gtest.h>

#include <sys/stat.h>

#include "quota.hpp"

namespace {

struct stat make_stat(mode_t mode, off_t size, blkcnt_t blocks) {
    struct stat st{};
    st.st_mode = mode;
    st.st_size = size;
    st.st_blocks = blocks;
    return st;
}

} // namespace

TEST(Quota, holes_are_charged_as_data) {
    // A sparse 8 MiB regular file: charged its size, not its blocks.
    EXPECT_EQ(ovl::quota::allocated(make_stat(S_IFREG | 0644, 8 << 20, 0)), 8u << 20);
    // Allocation beyond the size (fallocate KEEP_SIZE) is charged.
    EXPECT_EQ(ovl::quota::allocated(make_stat(S_IFREG | 0644, 10, 16)), 8192u);
    // Rounded up to a page.
    EXPECT_EQ(ovl::quota::allocated(make_stat(S_IFREG | 0644, 1, 0)), 4096u);
    // A directory or a symlink: its allocation.
    EXPECT_EQ(ovl::quota::allocated(make_stat(S_IFDIR | 0755, 4096, 0)), 0u);
    EXPECT_EQ(ovl::quota::allocated(make_stat(S_IFLNK | 0777, 30, 8)), 4096u);
}
