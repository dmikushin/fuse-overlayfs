// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tests for src/overlay/dir.cpp: the ACL creation mask (overlay.rs 5413-5468).

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>

#include "overlay.hpp"

namespace {

// The ACL xattr form: u32 version 2, then u16 tag, u16 perm, u32 id per entry.
std::string acl(std::initializer_list<std::tuple<uint16_t, uint16_t, uint32_t>> entries) {
    std::string v;
    v.push_back('\x02');
    v.push_back('\0');
    v.push_back('\0');
    v.push_back('\0');
    for (const auto &[tag, perm, id] : entries) {
        v.push_back(static_cast<char>(tag & 0xff));
        v.push_back(static_cast<char>((tag >> 8) & 0xff));
        v.push_back(static_cast<char>(perm & 0xff));
        v.push_back(static_cast<char>((perm >> 8) & 0xff));
        v.push_back(static_cast<char>(id & 0xff));
        v.push_back(static_cast<char>((id >> 8) & 0xff));
        v.push_back(static_cast<char>((id >> 16) & 0xff));
        v.push_back(static_cast<char>((id >> 24) & 0xff));
    }
    return v;
}

} // namespace

// acl_create_masq follows the kernel's posix_acl_create_masq; the
// expected values are what tmpfs gives for the same default ACL
// (tests/test-cap-recreate-5-default-acl.sh compares the two live).
TEST(OverlayDir, acl_create_masq_like_kernel) {
    const uint32_t ID = std::numeric_limits<uint32_t>::max(); // ACL_UNDEFINED_ID
    // u::rwx,u:0:rwx,g::r-x,m::rwx,o::--- ; file 0666 -> 0660, mask rw-
    std::string d = acl({{1, 7, ID}, {2, 7, 0}, {4, 5, ID}, {0x10, 7, ID}, {0x20, 0, ID}});
    auto r = ovl::acl_create_masq(d, 0666);
    ASSERT_TRUE(r.has_value());
    const auto &[a, mode, ext] = *r;
    EXPECT_EQ(mode, 0660);
    EXPECT_EQ(ext, true);
    EXPECT_EQ(a, acl({{1, 6, ID}, {2, 7, 0}, {4, 5, ID}, {0x10, 6, ID}, {0x20, 0, ID}}));
    // directory 0777 -> 0770, mask rwx
    auto r777 = ovl::acl_create_masq(d, 0777);
    ASSERT_TRUE(r777.has_value());
    EXPECT_EQ(std::get<1>(*r777), 0770);
    // minimal ACL u::rwx,g::rwx,o::r-x: file 0666 -> 0664, no ACL stored
    std::string m = acl({{1, 7, ID}, {4, 7, ID}, {0x20, 5, ID}});
    auto rm = ovl::acl_create_masq(m, 0666);
    ASSERT_TRUE(rm.has_value());
    EXPECT_EQ(std::get<1>(*rm), 0664);
    EXPECT_EQ(std::get<2>(*rm), false);
    // malformed: wrong version, truncated entry, unknown tag
    std::string bad = m;
    bad[0] = 1;
    EXPECT_TRUE(ovl::acl_create_masq(bad, 0666) == std::nullopt);
    EXPECT_TRUE(ovl::acl_create_masq(std::string_view(m).substr(0, m.size() - 1), 0666) ==
                std::nullopt);
    EXPECT_TRUE(ovl::acl_create_masq(acl({{0x40, 7, ID}}), 0666) == std::nullopt);
}
