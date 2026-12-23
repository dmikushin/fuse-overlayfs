#!/bin/bash
# Evict-on-fit, case 1: a removal that fits only after evicting in-git trash
# entries succeeds, and evicts them oldest first (by sequence), leaving the
# newer in-git entries and every precious/unclassified entry in place.
# Must FAIL on 6fcb11d (there the fit check runs before eviction is even
# attempted, so this case passes there too only if eviction happened; the
# refusal-side cases 2 and 3 are the ones that fail on the base).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; echo "$pass passed"; exit 0; }

R=$T/repo; rm -rf $R; mkdir -p $R; git -C $R init -q
for i in 1 2 3; do head -c 100 /dev/urandom > $R/f$i; done
git -C $R add -A; git -C $R -c user.name=x -c user.email=x commit -qm c

# Wait until the classifier recorded a class on every trash entry dir.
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

fresh
echo "gitdir: $R/.git" > l1/.git
mnt "trash=$T/trash,trash_max=400"
# Three in-git entries, 100 bytes each (300 total under max 400).  Stamps are
# <ns>-<seq>; the seq orders them oldest first.
for i in 1 2 3; do cp $R/f$i mnt/f$i; rm mnt/f$i; done
wait_classified
first=$(ls trash | sort -t- -k2 -n | head -1)
second=$(ls trash | sort -t- -k2 -n | sed -n 2p)
third=$(ls trash | sort -t- -k2 -n | sed -n 3p)
# A 250-byte uncommitted (precious) file: 300 + 250 = 550 > 400, but evicting
# the two oldest in-git entries leaves 100 + 250 = 350 <= 400: fits.
head -c 250 /dev/urandom > mnt/new.dat
rm mnt/new.dat || fail "fits_after_eviction: rm of new.dat (250 bytes, fits after evicting two in-git entries) was refused"
[ -e mnt/new.dat ] && fail "fits_after_eviction: new.dat still present after a successful rm"
# The two oldest in-git entries are evicted, the newest in-git one stays, the
# new entry itself is kept.
[ -d "trash/$first" ] && fail "fits_after_eviction: the oldest in-git entry $first was not evicted"
[ -d "trash/$second" ] && fail "fits_after_eviction: the second-oldest in-git entry $second was not evicted"
[ -d "trash/$third" ] || fail "fits_after_eviction: the newest in-git entry $third was evicted although the removal fit after evicting only the two oldest"
[ -n "$(find trash -name new.dat -type f)" ] || fail "fits_after_eviction: the removed new.dat is not kept in the trash"
# Eviction order in the log: oldest first.
grep -q "\"evicted\": \"$first\"" trash.log || fail "fits_after_eviction: the oldest entry was not logged as evicted"
grep -q "\"evicted\": \"$second\"" trash.log || fail "fits_after_eviction: the second-oldest entry was not logged as evicted"
[ "$(grep -c '"evicted"' trash.log)" = 2 ] || fail "fits_after_eviction: expected exactly 2 evictions, got: $(grep -c '"evicted"' trash.log)"
first_at=$(grep -n '"evicted"' trash.log | head -1 | cut -d: -f1)
second_at=$(grep -n '"evicted"' trash.log | sed -n 2p | cut -d: -f1)
[ "$first_at" -lt "$second_at" ] || fail "fits_after_eviction: evictions are not oldest first in trash.log"
grep -q '"refused"' trash.log && fail "fits_after_eviction: a fitting removal was logged as refused"
ok fits_after_eviction_evicts_oldest_first
umnt
echo "$pass passed"
