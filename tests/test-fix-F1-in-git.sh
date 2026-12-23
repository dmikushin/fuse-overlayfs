#!/bin/bash
# Fix review F-1 (fix-review 49d6407): every kept version of a path in the
# index was "tracked" and never evicted, so rewriting a tracked file with
# committed content filled trash_max and then every removal failed.  Now an
# entry whose content is a blob in the repository is evictable, oldest
# first; content not in git (precious) is never evicted.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }

fresh; R=$T/repo; mkdir -p $R; git -C $R init -q
head -c 100000 /dev/urandom > $R/src.c; git -C $R add -A; git -C $R -c user.name=x -c user.email=x commit -qm a
cp $R/src.c committed.c; cp $R/src.c l1/; echo "gitdir: $R/.git" > l1/.git
mnt "trash=$T/trash,trash_max=350000"
# Precious work first: an untracked file's content exists nowhere else.
head -c 100000 /dev/urandom > mnt/notes.txt; cp mnt/notes.txt want_notes; rm mnt/notes.txt
# Make src.c the worktree's own, then rewrite it 12 times with committed
# content (a checkout of the file): each kept version is in git.
echo x >> mnt/src.c; cp committed.c mnt/src.c
for n in $(seq 1 12); do
    cp committed.c mnt/src.c 2>err || fail "in_git: rewrite #$n failed: $(cat err)"
done
k=$(find trash -name notes.txt); [ -n "$k" ] && cmp -s "$k" want_notes || fail "precious: the untracked entry was evicted"
grep -q '"class": "in-git"' trash.log || fail "in_git: no in-git eviction logged"
bytes=$(du -sb --apparent-size trash | cut -f1); [ "$bytes" -le 400000 ] || fail "in_git: trash holds $bytes bytes"
echo tmp > mnt/x.tmp; rm mnt/x.tmp || fail "in_git: rm of a new file failed after the rewrites"
ok in_git_evicted_precious_kept
# The class is recorded generically on each entry.
n=$(for d in trash/*; do getfattr --only-values -n user.trash.class "$d" 2>/dev/null; echo; done | grep -c 'in-git\|precious')
[ "$n" -ge 1 ] || fail "xattr: no user.trash.class recorded"
ok class_xattr
umnt
echo "$pass passed"
