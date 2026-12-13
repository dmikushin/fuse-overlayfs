#!/bin/bash
# Evict-on-fit, case 2: a removal that cannot fit even after evicting every
# evictable (in-git) entry is refused with ENOSPC and leaves every trash entry
# byte-identical.  On 6fcb11d this FAILS: the base evicts the in-git entries
# first and only then discovers the removal still does not fit, so recoverable
# deleted files are lost for nothing (engine scenario
# review_trash_b_tracked_kept asserts the same: nothing is evicted when the
# removal is refused).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; echo "$pass passed"; exit 0; }

R=$T/repo; rm -rf $R; mkdir -p $R; git -C $R init -q
for i in 1 2 3 4; do head -c 100 /dev/urandom > $R/f$i; done
git -C $R add -A; git -C $R -c user.name=x -c user.email=x commit -qm c

wait_classified() {
    for _ in $(seq 200); do
        n=0; c=0
        for d in trash/*/; do
            [ -d "$d" ] || continue
            n=$((n+1))
            python3 -c "import os,sys; sys.exit(0 if 'user.trash.class' in os.listxattr(sys.argv[1]) else 1)" "$d" && c=$((c+1))
        done
        [ "$n" -gt 0 ] && [ "$n" = "$c" ] && return 0
        sleep 0.05
    done
    fail "the trash entries were not classified in time"
}

# snapshot: relative path + md5 of every file below trash
trash_snapshot() { (cd "$1" && find . -type f | sort | xargs md5sum); }

fresh
echo "gitdir: $R/.git" > l1/.git
mnt "trash=$T/trash,trash_max=1000"
# Four in-git entries of 100 bytes each = 400 evictable, then one precious
# entry of 600 bytes: 400 + 600 = 1000, exactly at the max.
for i in 1 2 3 4; do cp $R/f$i mnt/f$i; rm mnt/f$i; done
head -c 600 /dev/urandom > mnt/p; rm mnt/p
wait_classified
n_before=$(ls trash | wc -l); [ "$n_before" = 5 ] || fail "setup: trash holds $n_before entries, expected 5"
# A 500-byte uncommitted file: even with every in-git entry evicted,
# 600 (precious) + 500 = 1100 > 1000: it can never fit.  The eviction happens
# while its entry is still unclassified (class None), so the base — which
# decides before evicting — evicts all four in-git entries and then refuses.
head -c 500 /dev/urandom > mnt/new.dat
cp -a trash trash.before
out=$(rm mnt/new.dat 2>&1) && fail "refused_keeps_trash: rm of new.dat succeeded although 600+500 > trash_max=1000 even after evicting all in-git entries"
case "$out" in *"No space left"*) ;; *) fail "refused_keeps_trash: expected ENOSPC, got: $out";; esac
[ -f mnt/new.dat ] || fail "refused_keeps_trash: new.dat was removed by the refused rm"
[ "$(stat -c %s mnt/new.dat)" = 500 ] || fail "refused_keeps_trash: new.dat changed by the refused rm"
# Nothing was evicted: every trash entry is byte-identical.
trash_snapshot trash.before > snap.before
trash_snapshot trash > snap.after
cmp -s snap.before snap.after || { fail "refused_keeps_trash: the refused removal evicted trash entries:"; diff snap.before snap.after; }
[ "$(ls trash | wc -l)" = 5 ] || fail "refused_keeps_trash: trash holds $(ls trash | wc -l) entries after the refusal, expected 5"
grep -q '"evicted"' trash.log && fail "refused_keeps_trash: an eviction was logged for a removal that was refused: $(grep '"evicted"' trash.log | head -2)"
grep -q '"refused": "new.dat"' trash.log || fail "refused_keeps_trash: the refusal is not recorded in trash.log"
grep -q '"short_by": 100' trash.log || fail "refused_keeps_trash: trash.log does not record short_by=100 (600 precious + 500 new - 1000 max)"
grep -q 'trash: full: keeping new.dat (500 bytes) needs 100 bytes more than trash_max=1000' daemon.log \
    || fail "refused_keeps_trash: the daemon log does not name what is full and by how much"
ok refused_keeps_every_trash_entry
umnt
echo "$pass passed"
