// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from src/main.rs lines 376-389 at 04ca1ff: the Rust #[test] as a
// TEST() with the same name and the same assertions (the inventory
// tools/check_test_inventory.py matches on the name).
//
// main.rs's test lives in the crate-root module and calls
// build_fuse_mount_options; src/main.cpp exports that function in namespace
// ovl::main, so this file includes src/main.cpp (a _test.cpp of this port
// links libovl, which holds every other module).

#include <algorithm>

#include <gtest/gtest.h>

// main() of the daemon is in that file too; the linker keeps only what this
// object references (build_fuse_mount_options), and an unused main() does not
// clash because unit_main_test links no other object defining main.
#include "../../src/main.cpp"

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
