#!/bin/bash
# Review defect 6: with trash_max the worktree wedged with ENOSPC: a file
# larger than trash_max could not be removed or truncated, and editor-style
# saves of a tracked file (write a temp file, mv it over) failed from the
# fifth on, until an external process wrote <trash>.expired.  Now an entry
# larger than trash_max is not kept (logged, naming the bound) and the
# operation proceeds; every entry that fits is kept, the daemon itself
# evicting the oldest entries when needed (logged in <trash>.log).
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

fresh; mnt "trash=$T/trash,trash_max=1048576"
head -c 2097152 /dev/urandom > mnt/big.log
rm mnt/big.log || fail "oversize_rm: rm of a 2 MiB file under trash_max=1 MiB failed"
grep -q "trash_max=1048576" daemon.log || fail "oversize_rm: no log line naming trash_max"
grep -q '"refused"' trash.log || fail "oversize_rm: trash.log does not record the entry not kept"
head -c 2097152 /dev/urandom > mnt/big2.log
: > mnt/big2.log || fail "oversize_truncate: truncation failed"
ok oversize_rm_and_truncate
umnt

command -v git >/dev/null || { echo "SKIP tracked saves: git not installed"; echo "$pass passed"; exit 0; }
fresh
R=$T/repo; rm -rf $R; mkdir -p $R; git -C $R init -q
for i in 1 2 3; do head -c 300000 /dev/urandom > $R/f$i; done
git -C $R add -A; git -C $R -c user.name=x -c user.email=x commit -qm init
cp $R/f1 $R/f2 $R/f3 l1/; echo "gitdir: $R/.git" > l1/.git
mnt "trash=$T/trash,trash_max=1000000,protect=.git"
for n in $(seq 1 12); do
    head -c 300000 /dev/urandom > mnt/.f1.tmp || fail "tracked_saves: create of temp #$n"
    mv mnt/.f1.tmp mnt/f1 || fail "tracked_saves: save #$n"
done
echo junk > mnt/scratch.txt; rm mnt/scratch.txt || fail "tracked_saves: rm of a small file after the saves"
[ ! -e trash.expired ] || fail "tracked_saves: unexpected .expired"
bytes=$(du -sb --apparent-size trash | cut -f1)
[ "$bytes" -le 1000000 ] || fail "tracked_saves: trash holds $bytes bytes, above trash_max"
ok tracked_saves
umnt
echo "$pass passed"
