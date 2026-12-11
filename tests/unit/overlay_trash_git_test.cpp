// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit tests of overlay.rs 5960-6661: the protect= matcher, the git directory
// resolution and trash_scan (review_tests::gitdir_inside_mount_lexically and
// trash_scan_keeps_raw_name_bytes, protect_tests).

#include "overlay.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdlib>
#include <string>
#include <vector>

#include "sys/stdfs.hpp"

namespace ovl {
namespace {

/// Rust: st(&pats, path) in protect_tests.
ProtectState st(const std::vector<std::string> &pats, const std::string &path) {
    return protect_match(pats, path);
}

/// Rust: scratch(name) in review_tests -- std::env::temp_dir().join(format!(...)).
std::string scratch(const std::string &name) {
    const char *tmp = std::getenv("TMPDIR");
    const std::string dir = std::string(tmp != nullptr ? tmp : "/tmp") + "/fo-review-" + name +
                            "-" + std::to_string(::getpid());
    (void)sys::stdfs::remove_dir_all(dir);
    (void)sys::stdfs::create_dir_all(dir);
    return dir;
}

}  // namespace

/// Defect 2: a git directory inside the mount is recognised lexically (no filesystem
/// access), `..` included.
TEST(OverlayTrashGit, gitdir_inside_mount_lexically) {
    EXPECT_TRUE(path_starts_with(lexical_normalize("/m/w/inner.git"), "/m/w"));
    EXPECT_TRUE(path_starts_with(lexical_normalize("/m/w/sub/../inner.git"), "/m/w"));
    EXPECT_FALSE(path_starts_with(lexical_normalize("/m/w/../repo/.git"), "/m/w"));
    EXPECT_FALSE(path_starts_with(lexical_normalize("/m/wx/.git"), "/m/w"));
    EXPECT_EQ(trim_rel("//a/b"), "a/b");
}

TEST(OverlayTrashGit, literal_and_below) {
    EXPECT_EQ(st({"hooks"}, "hooks"), ProtectState::Protected);
    EXPECT_EQ(st({"hooks"}, "hooks/pre-commit"), ProtectState::Protected);
    EXPECT_EQ(st({"hooks"}, "hooksx"), ProtectState::Free);
    EXPECT_EQ(st({"objects/info/alternates"}, "objects/info"), ProtectState::OnWay);
    EXPECT_EQ(st({"objects/info/alternates"}, "objects/info/packs"), ProtectState::Free);
}

TEST(OverlayTrashGit, wildcards) {
    const std::vector<std::string> p = {"modules/**/config"};
    EXPECT_EQ(st(p, "modules/a/config"), ProtectState::Protected);
    EXPECT_EQ(st(p, "modules/a/b/config"), ProtectState::Protected);
    EXPECT_EQ(st(p, "modules/config"), ProtectState::OnWay);
    EXPECT_EQ(st(p, "modules/a/b"), ProtectState::OnWay);
    EXPECT_EQ(st(p, "refs/a/config"), ProtectState::Free);
    EXPECT_EQ(st({"worktrees/*/gitdir"}, "worktrees/w/gitdir"), ProtectState::Protected);
    EXPECT_EQ(st({"worktrees/*/gitdir"}, "worktrees/w/x/gitdir"), ProtectState::Free);
}

/// Defect 4: trash paths stay bytes: names that differ only in invalid UTF-8 do not
/// collide, and the scan reads the name back unchanged.
TEST(OverlayTrashGit, trash_scan_keeps_raw_name_bytes) {
    const std::string d = scratch("bytes");
    for (const std::pair<std::string, std::string> &e :
         std::vector<std::pair<std::string, std::string>>{
             {"00000000000000000001-1", "a\xff"},
             {"00000000000000000002-2", "a\xef\xbf\xbd"}}) {  // "a\u{FFFD}"
        const std::string dir = d + "/" + e.first;
        (void)sys::stdfs::create_dir_all(dir);
        (void)sys::stdfs::write(dir + "/" + e.second, "x");
    }
    const TrashEntries scanned = trash_scan(d);
    ASSERT_EQ(scanned.count("00000000000000000001-1"), 1u);
    ASSERT_EQ(scanned.count("00000000000000000002-2"), 1u);
    EXPECT_EQ(scanned.at("00000000000000000001-1").rel, "a\xff");
    EXPECT_EQ(scanned.at("00000000000000000002-2").rel, "a\xef\xbf\xbd");
    (void)sys::stdfs::remove_dir_all(d);
}

}  // namespace ovl
