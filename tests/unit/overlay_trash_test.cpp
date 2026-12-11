// Unit tests of src/overlay/trash.cpp: the Rust #[test]s of overlay.rs 6680-6840 (review_tests)
// and 6909-6948 (protect_tests), same names, same assertions, plus the protect walker's.
//
// The translation is included as a TU with -DOVL_TRASH_STANDALONE (standalone/trash_compat.hpp
// declares what the other owners' headers will): until the real headers land, the unit test is
// the only way to run these functions.
#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <string>

#include "overlay/trash.cpp"

namespace ovl {
namespace {

std::string scratch(const std::string &name) {
    const std::string d = "/home/marcusmae/scratch/fuse-overlayfs/cpp-port/logs/trash-tests/" + name +
                          "-" + std::to_string(::getpid());
    (void)sys::stdfs::remove_dir_all(d);
    if (!sys::stdfs::create_dir_all(d)) {
        ADD_FAILURE() << "mkdir " << d;
    }
    return d;
}

TrashEntry entry(std::uint64_t bytes, std::optional<TrashClass> class_) {
    return TrashEntry{.bytes = bytes, .rel = "f", .class_ = class_};
}

} // namespace

/// F-1: room is made from entries whose content is in git, oldest
/// first; precious and unclassified entries are never evicted.
TEST(OverlayTrash, make_room_evicts_in_git_oldest_first_only) {
    const std::string d = scratch("room");
    TrashEntries e;
    e["00000000000000000001-1"] = entry(100, TrashClass::Precious);
    e["00000000000000000002-2"] = entry(100, std::nullopt);
    e["00000000000000000003-3"] = entry(50, TrashClass::InGit);
    e["00000000000000000004-4"] = entry(80, TrashClass::InGit);
    // 330 held, max 330: 10 more evicts the oldest in-git entry only.
    trash_make_room(d, e, 10, 330);
    ASSERT_FALSE(e.contains("00000000000000000003-3"));
    ASSERT_TRUE(e.contains("00000000000000000004-4"));
    // 1000 more: the other in-git entry goes; precious and unclassified
    // stay although the room is still short.
    trash_make_room(d, e, 1000, 330);
    ASSERT_FALSE(e.contains("00000000000000000004-4"));
    ASSERT_TRUE(e.contains("00000000000000000001-1"))
        << "the oldest, precious entry is never evicted";
    ASSERT_TRUE(e.contains("00000000000000000002-2")) << "an unclassified entry is never evicted";
    const TrashHolding h = TrashHolding::of(e);
    ASSERT_EQ(std::make_tuple(h.fixed_count(), h.fixed_bytes(), h.in_git.first),
              std::make_tuple(2u, 200u, 0u));
    ASSERT_EQ(h.short_by(150, 300), 50u);
    (void)sys::stdfs::remove_dir_all(d);
}

/// Evict-on-fit: whether a new entry fits once every in-git entry is
/// evicted decides if eviction may happen at all; precious and
/// unclassified entries are fixed, and the oversize exception (an entry
/// larger than max kept into an otherwise empty trash) holds only when
/// nothing else would remain.
TEST(OverlayTrash, fits_after_eviction_counts_only_fixed_entries) {
    TrashEntries e;
    e["00000000000000000001-1"] = entry(100, TrashClass::Precious);
    e["00000000000000000002-2"] = entry(100, std::nullopt);
    e["00000000000000000003-3"] = entry(50, TrashClass::InGit);
    e["00000000000000000004-4"] = entry(80, TrashClass::InGit);
    // 200 fixed (precious + unclassified); 130 in-git evictable.
    // 200 + 200 <= 400: fits after evicting both in-git entries.
    ASSERT_TRUE(trash_fits_after_eviction(e, 200, 400));
    // 200 + 201 > 400: does not fit even with the trash emptied of
    // everything evictable.
    ASSERT_FALSE(trash_fits_after_eviction(e, 201, 400));
    // The oversize exception: nothing fixed remains.
    TrashEntries empty;
    empty["00000000000000000005-5"] = entry(50, TrashClass::InGit);
    ASSERT_TRUE(trash_fits_after_eviction(empty, 10'000, 400));
    // But not beside a fixed entry.
    empty["00000000000000000006-6"] = entry(1, TrashClass::Precious);
    ASSERT_FALSE(trash_fits_after_eviction(empty, 10'000, 400));
}

/// Evict-on-fit: trash_make_room evicts the in-git entries oldest first
/// (sequence, then name) and stops as soon as the need fits, leaving the
/// newer in-git entries and every precious/unclassified one.
TEST(OverlayTrash, make_room_stops_once_the_need_fits) {
    const std::string d = scratch("room2");
    TrashEntries e;
    e["00000000000000000001-1"] = entry(100, TrashClass::InGit);
    e["00000000000000000002-2"] = entry(100, TrashClass::InGit);
    e["00000000000000000003-3"] = entry(100, TrashClass::InGit);
    e["00000000000000000004-4"] = entry(100, TrashClass::Precious);
    // 400 held, max 450: 100 more needs one eviction (the oldest), the
    // two newer in-git entries and the precious one stay.
    trash_make_room(d, e, 100, 450);
    ASSERT_FALSE(e.contains("00000000000000000001-1"));
    ASSERT_TRUE(e.contains("00000000000000000002-2"));
    ASSERT_TRUE(e.contains("00000000000000000003-3"));
    ASSERT_TRUE(e.contains("00000000000000000004-4"));
    (void)sys::stdfs::remove_dir_all(d);
}

/// Defect 1: copying a FIFO never opens it for reading (that blocks
/// until a writer comes): the copy refuses anything not regular.
TEST(OverlayTrash, copy_regular_never_blocks_on_a_fifo) {
    const std::string d = scratch("fifo");
    const std::string p = d + "/p";
    ASSERT_EQ(::mkfifo(p.c_str(), 0644), 0);
    auto m = sys::fstatat(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW);
    ASSERT_TRUE(m.has_value());
    ASSERT_TRUE(S_ISFIFO(m->st_mode));
    // Rust (m.dev(), m.ino(), 0, 0, 0).
    const KeepPlan plan_ident_unused = KeepPlan{"", "", KeepKind::Copy, 0,
                                                {m->st_dev, m->st_ino, 0, 0, 0}};
    const auto &ident = plan_ident_unused.ident;
    auto r = trash_copy_regular(p, d + "/q", ident, true);
    ASSERT_FALSE(r.has_value());
    ASSERT_EQ(r.error().err, EAGAIN);
    ASSERT_FALSE(sys::stdfs::path_exists(d + "/q"));
    (void)sys::stdfs::remove_dir_all(d);
}

/// Defect 2: a git directory inside the mount is recognised lexically
/// (no filesystem access), `..` included.
TEST(OverlayTrash, gitdir_inside_mount_lexically) {
    ASSERT_TRUE(lexical_normalize("/m/w/inner.git").starts_with("/m/w"));
    ASSERT_TRUE(lexical_normalize("/m/w/sub/../inner.git").starts_with("/m/w"));
    ASSERT_FALSE(lexical_normalize("/m/w/../repo/.git").starts_with("/m/w"));
    ASSERT_FALSE(lexical_normalize("/m/wx/.git").starts_with("/m/w"));
    ASSERT_EQ(trim_rel("//a/b"), "a/b");
}


namespace {

/// The protect= walker (overlay.rs 6036-6080): literal names protect themselves and everything
/// below them, `*` one name, `**` one or more names.
ProtectState st(const std::vector<std::string> &pats, std::string_view path) {
    return protect_match(pats, path);
}

TEST(OverlayTrashProtect, literal_and_below) {
    const std::vector<std::string> p{"keep"};
    ASSERT_EQ(st(p, "keep"), ProtectState::Protected);
    ASSERT_EQ(st(p, "keep/x"), ProtectState::Protected);
    ASSERT_EQ(st(p, "keep/x/y"), ProtectState::Protected);
    ASSERT_EQ(st(p, "other"), ProtectState::Free);
    ASSERT_EQ(st(p, "keepx"), ProtectState::Free);
    // A directory on the way to a deeper pattern.
    const std::vector<std::string> q{"modules/a/config"};
    ASSERT_EQ(st(q, "modules"), ProtectState::OnWay);
    ASSERT_EQ(st(q, "modules/a"), ProtectState::OnWay);
    ASSERT_EQ(st(q, "modules/a/config"), ProtectState::Protected);
    ASSERT_EQ(st(q, "refs"), ProtectState::Free);
}

TEST(OverlayTrashProtect, wildcards) {
    const std::vector<std::string> p{"modules/**/config"};
    ASSERT_EQ(st(p, "modules/a/config"), ProtectState::Protected);
    ASSERT_EQ(st(p, "modules/a/b/config"), ProtectState::Protected);
    ASSERT_EQ(st(p, "modules/config"), ProtectState::OnWay);
    ASSERT_EQ(st(p, "modules/a/b"), ProtectState::OnWay);
    ASSERT_EQ(st(p, "refs/a/config"), ProtectState::Free);
    ASSERT_EQ(st({"worktrees/*/gitdir"}, "worktrees/w/gitdir"), ProtectState::Protected);
    ASSERT_EQ(st({"worktrees/*/gitdir"}, "worktrees/w/x/gitdir"), ProtectState::Free);
}

} // namespace


} // namespace ovl
