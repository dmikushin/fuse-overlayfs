#!/bin/bash
# Fix review scenario: 20 branch switches with deletions in a worktree with
# trash_max must neither fill the trash with in-git versions nor half-apply
# a checkout (fix-review 49d6407 failed at switch 12 with ENOSPC).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }

fresh; R=$T/repo; mkdir -p $R; git -C $R init -q -b A
G0="git -C $R -c user.name=x -c user.email=x"
head -c 100000 /dev/urandom > $R/data.bin; echo a > $R/only-a.txt; $G0 add -A; $G0 commit -qm a
$G0 checkout -qb B; head -c 100000 /dev/urandom > $R/data.bin; git -C $R rm -q only-a.txt
head -c 50000 /dev/urandom > $R/only-b.bin; $G0 add -A; $G0 commit -qm b
$G0 checkout -q A
cp $R/data.bin $R/only-a.txt l1/; echo "gitdir: $R/.git" > l1/.git
# Both branches are durable refs (the client declares them): the version a
# switch deletes is the other branch's blob, recoverable from that ref.
mnt "trash=$T/trash,trash_max=1000000,git_refs=HEAD:refs/heads/A:refs/heads/B"
G="git --git-dir=$R/.git --work-tree=$T/mnt"
for n in $(seq 1 20); do
    b=$([ $((n % 2)) = 1 ] && echo B || echo A)
    $G checkout -q $b 2>err || fail "switch #$n to $b failed: $(cat err)"
    [ -s err ] && fail "switch #$n to $b: $(head -1 err)"
    [ "$($G rev-parse --abbrev-ref HEAD)" = $b ] || fail "switch #$n: HEAD is not $b"
    [ -z "$($G status --porcelain)" ] || fail "switch #$n: half-applied: $($G status --porcelain | head -2)"
done
bytes=$(du -sb --apparent-size trash | cut -f1); [ "$bytes" -le 1000000 ] || fail "trash holds $bytes bytes"
echo tmp > mnt/x.tmp; rm mnt/x.tmp || fail "rm of a new file failed after 20 switches"
grep -q '"refused"' trash.log 2>/dev/null && fail "a removal was refused: $(grep refused trash.log | head -1)"
ok branch_switch_20
umnt
echo "$pass passed"
