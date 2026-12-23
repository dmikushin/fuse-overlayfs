#!/bin/bash
# Fix review F-1 refinement: "in git" means recoverable from durable state:
# the kept content equals the blob that the tree of HEAD (or of a ref named
# by -o git_refs) records at that path.  A blob merely present in the object
# store (dangling: `git gc` may drop it) is precious and never evicted.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }

class_of() { # NAME: the class of the trash entry keeping NAME, polled
    local e c
    for _ in $(seq 100); do
        e=$(dirname "$(find trash -name "$1" | head -1)")
        c=$(getfattr --only-values -n user.trash.class "$e" 2>/dev/null)
        [ -n "$c" ] && { echo "$c"; return; }
        sleep 0.05
    done
    echo none
}

fresh; R=$T/repo; mkdir -p $R; git -C $R init -q -b main
G0="git -C $R -c user.name=x -c user.email=x"
head -c 100000 /dev/urandom > A; head -c 100000 /dev/urandom > B; head -c 100000 /dev/urandom > C
cp A $R/f; $G0 add -A; $G0 commit -qm main
$G0 checkout -qb published; cp C $R/g; $G0 add -A; $G0 commit -qm published; $G0 checkout -q main
git -C $R hash-object -w "$T/B" >/dev/null || fail "setup: hash-object -w"   # present in the object store, in no tree
[ "$(git -C $R cat-file -t "$(git -C $R hash-object "$T/B")")" = blob ] || fail "setup: the dangling blob is not in the store"
cp A l1/f; echo "gitdir: $R/.git" > l1/.git
mnt "trash=$T/trash,trash_max=250000"
cp B mnt/x; rm mnt/x
[ "$(class_of x)" = precious ] || fail "dangling: a blob in no listed tree is '$(class_of x)', not precious"
cp A mnt/f; cp A mnt/f              # the second keeps A (HEAD's blob for f)
[ "$(class_of f)" = in-git ] || fail "head: HEAD's content for f is '$(class_of f)', not in-git"
cp A mnt/f || fail "head: the third rewrite was refused"   # needs room: evicts A, never B
[ -n "$(find trash -name x)" ] && cmp -s "$(find trash -name x)" B || fail "dangling: the precious entry was evicted"
grep -q '"class": "in-git"' trash.log || fail "head: no in-git eviction logged"
ok dangling_precious_head_evicted
# C is published's blob for g: in git only when published is a listed ref.
cp C mnt/g; rm mnt/g
[ "$(class_of g)" = precious ] || fail "refs: g is '$(class_of g)' with git_refs=HEAD"
umnt
rm -rf trash trash.log; mkdir trash
mnt "trash=$T/trash,trash_max=250000,git_refs=HEAD:refs/heads/published"
cp C mnt/g2; mv mnt/g2 mnt/g; rm mnt/g
[ "$(class_of g)" = in-git ] || fail "refs: g is '$(class_of g)' with git_refs=HEAD:refs/heads/published"
ok git_refs_durable_ref
umnt
echo "$pass passed"
