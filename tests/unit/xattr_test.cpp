// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from src/xattr.rs tests at 04ca1ff: one TEST() per Rust #[test], with
// the same name (tools/check_test_inventory.py matches on the name) and the same
// assertions.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "datasource.hpp"
#include "xattr.hpp"

using ovl::StatOverrideMode;
using namespace ovl::xattr;

TEST(Xattr, test_can_access_xattr) {
    EXPECT_FALSE(can_access_xattr("user.fuseoverlayfs.origin", StatOverrideMode::None));
    EXPECT_FALSE(can_access_xattr("trusted.overlay.opaque", StatOverrideMode::None));
    EXPECT_FALSE(can_access_xattr("user.overlay.opaque", StatOverrideMode::None));
    EXPECT_TRUE(can_access_xattr("user.myattr", StatOverrideMode::None));
    EXPECT_TRUE(can_access_xattr("security.selinux", StatOverrideMode::None));
    // In containers mode, security.* is hidden
    EXPECT_FALSE(can_access_xattr("security.selinux", StatOverrideMode::Containers));
}

TEST(Xattr, test_decode_xattr_name) {
    // Normal accessible xattr
    EXPECT_EQ(decode_xattr_name("user.myattr", StatOverrideMode::None),
              std::optional<std::string_view>("user.myattr"));
    // Internal xattr, hidden
    EXPECT_EQ(decode_xattr_name("user.fuseoverlayfs.origin", StatOverrideMode::None),
              std::nullopt);
    // Encoded container xattr
    EXPECT_EQ(decode_xattr_name("user.containers.override_user.fuseoverlayfs.origin",
                                StatOverrideMode::None),
              std::optional<std::string_view>("user.fuseoverlayfs.origin"));
}

TEST(Xattr, test_encode_xattr_name) {
    // Accessible name returned as-is
    EXPECT_EQ(encode_xattr_name("user.myattr", StatOverrideMode::None),
              std::optional<std::string>("user.myattr"));
    // Internal name in non-containers mode, None
    EXPECT_EQ(encode_xattr_name("user.fuseoverlayfs.origin", StatOverrideMode::None),
              std::nullopt);
    // Internal name in containers mode, encoded
    EXPECT_EQ(encode_xattr_name("user.fuseoverlayfs.origin", StatOverrideMode::Containers),
              std::optional<std::string>("user.containers.override_user.fuseoverlayfs.origin"));
}

TEST(Xattr, test_filter_xattr_list) {
    // C++: a string_view from a literal stops at the first NUL, so the length
    // is given explicitly (Rust's b"..." has the full length).
    const std::string_view input(
        "user.myattr\0user.fuseoverlayfs.origin\0trusted.overlay.opaque\0user.other\0", 72);
    const std::string filtered = filter_xattr_list(input, StatOverrideMode::None);
    std::vector<std::string_view> names;
    size_t i = 0;
    while (i < filtered.size()) {
        const size_t nul = filtered.find('\0', i);
        const size_t end = nul == std::string::npos ? filtered.size() : nul;
        if (end > i) {
            names.push_back(std::string_view(filtered).substr(i, end - i));
        }
        if (nul == std::string::npos) {
            break;
        }
        i = nul + 1;
    }
    const std::vector<std::string_view> want{"user.myattr", "user.other"};
    EXPECT_EQ(names, want);
}
