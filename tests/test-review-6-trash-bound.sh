#!/bin/bash
# Review defect 6: with trash_max the worktree wedged with ENOSPC: a file
# larger than trash_max could not be removed even with the trash empty.
# The rules (coordinator, after the fix review):
# - no removal ever succeeds without its file in the trash;
# - entries whose content is in git are evicted, oldest first; precious
#   entries (content not in git) and unclassified ones never are;
# - one entry larger than trash_max is kept whole when nothing else would
#   remain in the trash;
# - anything else that does not fit is refused with ENOSPC, and the daemon
#   log says what is full and by how much.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash,trash_max=1048576"
head -c 2097152 /dev/urandom > mnt/big.log; cp mnt/big.log want1
rm mnt/big.log || fail "oversize_empty: rm of a 2 MiB file under trash_max=1 MiB with the trash empty failed"
k=$(find trash -name big.log -type f); [ -n "$k" ] && cmp -s "$k" want1 || fail "oversize_empty: the file is not in the trash whole"
ok oversize_kept_when_trash_empty
# Without a repository nothing is in git: the kept entry is precious, so a
# second oversize truncation cannot be kept and is refused.
head -c 2097152 /dev/urandom > mnt/big2.log; cp mnt/big2.log want2
: > mnt/big2.log 2>/dev/null && fail "oversize_second: truncation succeeded although a precious entry fills the trash"
cmp -s mnt/big2.log want2 || fail "oversize_second: big2.log changed by the refused truncation"
k=$(find trash -name big.log -type f); [ -n "$k" ] && cmp -s "$k" want1 || fail "oversize_second: the precious entry was evicted"
ok oversize_second_refused
umnt

command -v git >/dev/null || { echo "SKIP tracked: git not installed"; echo "$pass passed"; exit 0; }
fresh
R=$T/repo; rm -rf $R; mkdir -p $R; git -C $R init -q
for i in 1 2 3; do head -c 300000 /dev/urandom > $R/f$i; done
git -C $R add -A; git -C $R -c user.name=x -c user.email=x commit -qm init
cp $R/f1 $R/f2 $R/f3 l1/; echo "gitdir: $R/.git" > l1/.git
mnt "trash=$T/trash,trash_max=1000000,protect=.git"
# Save 1 replaces the unchanged lower f1 (committed content: not kept);
# saves 2-4 keep 3 tracked versions (900000 bytes), save 5 cannot fit.
for n in 1 2 3 4; do
    head -c 300000 /dev/urandom > mnt/.f1.tmp || fail "tracked: create of temp #$n"
    mv mnt/.f1.tmp mnt/f1 || fail "tracked: save #$n"
    [ $n = 2 ] && first=$(ls trash)
done
cp mnt/f1 want_f1
head -c 300000 /dev/urandom > mnt/.f1.tmp
out=$(mv mnt/.f1.tmp mnt/f1 2>&1) && fail "tracked: save #5 succeeded although only tracked entries fill the trash"
case "$out" in *"No space left"*) ;; *) fail "tracked: expected ENOSPC, got: $out";; esac
cmp -s mnt/f1 want_f1 || fail "tracked: f1 changed by the refused save"
[ -d "trash/$first" ] || fail "tracked: the oldest precious entry was evicted"
[ "$(ls trash | wc -l)" = 3 ] || fail "tracked: trash holds $(ls trash | wc -l) entries, expected 3"
grep -q 'trash: full: keeping f1 (300000 bytes) needs 200000 bytes more than trash_max=1000000' daemon.log \
    || fail "tracked: the refusal does not say what is full and by how much"
grep -q '"short_by": 200000' trash.log || fail "tracked: trash.log does not record the refusal"
ok precious_never_evicted
# (An unchanged lower file is committed content and is never trash: f2 is
# changed first, so it is the worktree's own.)
echo changed >> mnt/f2
out=$(rm mnt/f2 2>&1) && fail "no_drop: rm of a changed tracked file that cannot be kept succeeded"
[ -f mnt/f2 ] || fail "no_drop: f2 gone"
head -c 2097152 /dev/urandom > mnt/huge
out=$(rm mnt/huge 2>&1) && fail "no_drop: rm of an oversize file with a non-empty trash succeeded"
[ -f mnt/huge ] || fail "no_drop: huge gone"
ok no_removal_without_copy
# An untracked file that fits is still removed (and kept).
echo junk > mnt/scratch.txt; rm mnt/scratch.txt || fail "small: rm of a small file that fits"
[ -n "$(find trash -name scratch.txt)" ] || fail "small: not kept"
ok small_fits
umnt
echo "$pass passed"
