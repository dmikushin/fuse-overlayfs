// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit tests of overlay.rs 5960-6661: the protect= matcher and the git directory
// resolution (review_tests::gitdir_inside_mount_lexically, protect_tests).

#include "overlay.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace ovl {
namespace {

/// Rust: st(&pats, path) in protect_tests.
ProtectState st(const std::vector<std::string> &pats, const std::string &path) {
    return protect_match(pats, path);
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

}  // namespace ovl
