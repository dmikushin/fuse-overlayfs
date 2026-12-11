// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit tests of src/quota.rs, ported one to one (PLAN section 1: every Rust
// #[test] exists as a GoogleTest TEST() with the same name).
//
// C++: the test lives here, but it needs data_charge(), which quota.rs keeps
// private and whose assertions (blocks, a directory, a symlink) the public
// allocated() carries. A _test.cpp cannot be built on its own either
// (tests/unit/CMakeLists.txt), so this file includes src/quota.cpp with
// OVL_QUOTA_TESTS: the TEST() below sits in the module, the way the Rust one
// does. Defined in a #ifdef, it is invisible to the ovl library build; the
// file that keeps unit_tests linking the ovl objects is
// tests/unit/quota_link_quota.cpp.

// The test hook of src/quota.cpp (see above). OVL_QUOTA_TESTS is set
// OVL_QUOTA_TEST_HOOK_INCLUDED here and the file is not included: both TUs
// include src/quota.cpp.
#ifndef OVL_QUOTA_TEST_HOOK_INCLUDED
#error "OVL_QUOTA_TEST_HOOK_INCLUDED missing: build this file with -DOVL_QUOTA_TEST_HOOK_INCLUDED"
#endif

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
