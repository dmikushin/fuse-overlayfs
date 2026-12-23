#!/bin/bash
# Fix review F-5 (fix-review 49d6407): the daemon named a project's command
# (`worktree trash --empty`) and used a project xattr namespace.  Now the
# refusal says what is full and by how much, the class xattr is
# user.trash.class, and the expiry protocol is in the fork's man page.
# Read the man page now, relative to $0: review-lib.sh changes directory, and in
# the CI namespace readlink -f cannot resolve the workspace (see review-lib.sh).
MAN_TEXT=$(cat -- "$(dirname -- "$0")/../fuse-overlayfs.1.md")
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash,trash_max=100000"
head -c 80000 /dev/urandom > mnt/a; rm mnt/a
head -c 80000 /dev/urandom > mnt/b
rm mnt/b 2>/dev/null && fail "refusal: rm b succeeded although a precious entry fills the trash"
grep -q 'trash: full: keeping b (80000 bytes) needs 60000 bytes more than trash_max=100000' daemon.log \
    || fail "refusal: the message does not say what is full and by how much: $(grep 'trash:' daemon.log | tail -1)"
grep -qi 'worktree\|overlayfs-pipeline' daemon.log trash.log && fail "refusal: names a project: $(grep -hi 'worktree\|overlayfs-pipeline' daemon.log trash.log | head -1)"
grep -q '"short_by": 60000' trash.log || fail "refusal: trash.log has no short_by"
ok generic_refusal
for _ in $(seq 50); do c=$(getfattr --only-values -n user.trash.class trash/* 2>/dev/null); [ -n "$c" ] && break; sleep 0.1; done
[ "$c" = precious ] || fail "xattr: user.trash.class is '$c'"
getfattr -d -m - trash/* 2>/dev/null | grep -q overlayfs-pipeline && fail "xattr: a project namespace is used"
ok generic_xattr
umnt
[ -n "$MAN_TEXT" ] || fail "doc: the man page could not be read relative to $0"
grep -q '^# TRASH' <<<"$MAN_TEXT" && grep -q 'expired.d' <<<"$MAN_TEXT" && grep -q 'user.trash.class' <<<"$MAN_TEXT" || fail "doc: the man page does not describe the trash and its expiry protocol"
ok documented
echo "$pass passed"
