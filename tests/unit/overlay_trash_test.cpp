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
#include <vector>

#include "overlay/trash.cpp"

namespace ovl {
namespace {

// A scratch directory under TMPDIR, removed with everything below it: the same
// pattern as tests/unit/copyup_test.cpp's TempDir. It used to be a fixed path
// under the developer's ~/scratch, which is why the three tests that use it
// failed on every GitHub Actions runner (measured: run 48869792432 on
// ubuntu-latest, "mkdir /home/marcusmae/scratch/...") while passing here.
class ScratchDir {
public:
    explicit ScratchDir(const char *name) {
        const char *base = std::getenv("TMPDIR");
        std::string pattern = std::string(base != nullptr && *base != '\0' ? base : "/tmp") +
                              "/ovl-trash-" + name + "-XXXXXX";
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) != nullptr) {
            path_ = buf.data();
        }
    }
    ~ScratchDir() {
        if (!path_.empty()) {
            (void)sys::stdfs::remove_dir_all(path_);
        }
    }
    ScratchDir(const ScratchDir &) = delete;
    ScratchDir &operator=(const ScratchDir &) = delete;

    const std::string &path() const { return path_; }

private:
    std::string path_;
};

TrashEntry entry(std::uint64_t bytes, std::optional<TrashClass> class_) {
    return TrashEntry{.bytes = bytes, .rel = "f", .class_ = class_};
}

} // namespace

/// F-1: room is made from entries whose content is in git, oldest
/// first; precious and unclassified entries are never evicted.
TEST(OverlayTrash, make_room_evicts_in_git_oldest_first_only) {
    ScratchDir dir("room");
    ASSERT_FALSE(dir.path().empty()) << "mkdtemp failed";
    const std::string &d = dir.path();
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
    ScratchDir dir("room2");
    ASSERT_FALSE(dir.path().empty()) << "mkdtemp failed";
    const std::string &d = dir.path();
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
}

/// Defect 1: copying a FIFO never opens it for reading (that blocks
/// until a writer comes): the copy refuses anything not regular.
TEST(OverlayTrash, copy_regular_never_blocks_on_a_fifo) {
    ScratchDir dir("fifo");
    ASSERT_FALSE(dir.path().empty()) << "mkdtemp failed";
    const std::string &d = dir.path();
    const std::string p = d + "/p";
    ASSERT_EQ(::mkfifo(p.c_str(), 0644), 0);
    auto m = sys::fstatat(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW);
    ASSERT_TRUE(m.has_value());
    ASSERT_TRUE(S_ISFIFO(m->st_mode));
    // Rust (m.dev(), m.ino(), 0, 0, 0).
    const KeepPlan plan_ident_unused =
        KeepPlan{"", "", KeepKind::Copy, 0, {m->st_dev, m->st_ino, 0, 0, 0}};
    const auto &ident = plan_ident_unused.ident;
    auto r = trash_copy_regular(p, d + "/q", ident, true);
    ASSERT_FALSE(r.has_value());
    ASSERT_EQ(r.error().err, EAGAIN);
    ASSERT_FALSE(sys::stdfs::path_exists(d + "/q"));
}

// C++: gitdir_inside_mount_lexically (overlay.rs 6841-6850) is trashgit's test, in their file and
// mapped to them by the inventory; it is not repeated here (and its path prefix must be compared
// component-wise, ovl::path_starts_with, not std::string::starts_with).

// C++: protect_match/protect_walk tests are trashgit's (overlay.rs 6036-6080 is their range).

} // namespace ovl
