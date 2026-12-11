// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from src/main.rs lines 376-389 at 04ca1ff: the Rust #[test] as a
// TEST() with the same name and the same assertions (the inventory
// tools/check_test_inventory.py matches on the name).
//
// build_fuse_mount_options lives in src/main_options.cpp (libovl), declared
// in src/main.hpp; this file includes the header only, so the test binary has
// gtest_main's main() and not the daemon's.

#include <algorithm>

#include <gtest/gtest.h>

#include "main.hpp"

TEST(Main, auto_unmount_is_forwarded_as_a_fuser_option) {
    const std::vector<std::string> options{"auto_unmount", "allow_other"};
    auto [mount_options, acl] = ovl::main::build_fuse_mount_options(options);

    using ovl::fuse::MountOption;
    using ovl::fuse::SessionACL;
    // Rust: assert!(mount_options.contains(&MountOption::AutoUnmount));
    EXPECT_NE(std::find(mount_options.begin(), mount_options.end(), MountOption::AutoUnmount),
              mount_options.end());
    // Rust: assert!(!mount_options.contains(&MountOption::CUSTOM("auto_unmount".to_string())));
    EXPECT_EQ(
        std::find(mount_options.begin(), mount_options.end(), MountOption::CUSTOM("auto_unmount")),
        mount_options.end());
    // Rust: assert_eq!(acl, SessionACL::All);
    EXPECT_EQ(acl, SessionACL::All);
}
