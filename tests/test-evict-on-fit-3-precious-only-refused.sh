#!/bin/bash
# Evict-on-fit, case 3: when the trash holds only precious entries (content
# not in git, nothing evictable), a removal that does not fit is refused with
# ENOSPC and leaves every entry intact.  Fails on 6fcb11d only in the
# eviction path (with precious-only trash the base refuses without evicting,
# so the intactness part passes there; the case pins the rule that a refusal
# never evicts, combined with case 2).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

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

trash_snapshot() { (cd "$1" && find . -type f | sort | xargs md5sum); }

fresh
mnt "trash=$T/trash,trash_max=1000"
# Two precious (uncommitted) entries: 600 + 300 = 900.
head -c 600 /dev/urandom > mnt/p1; rm mnt/p1
head -c 300 /dev/urandom > mnt/p2; rm mnt/p2
wait_classified
for d in trash/*/; do
    c=$(getfattr --only-values -n user.trash.class "$d" 2>/dev/null)
    [ "$c" = precious ] || fail "precious_only: entry $d is '$c', expected precious (no repository: nothing is in git)"
done
# A 500-byte file: 900 + 500 = 1400 > 1000 and there is nothing evictable.
head -c 500 /dev/urandom > mnt/new.dat
cp -a trash trash.before
out=$(rm mnt/new.dat 2>&1) && fail "precious_only: rm of new.dat succeeded although the trash (900 precious bytes) cannot hold 500 more under trash_max=1000"
case "$out" in *"No space left"*) ;; *) fail "precious_only: expected ENOSPC, got: $out";; esac
[ -f mnt/new.dat ] || fail "precious_only: new.dat was removed by the refused rm"
trash_snapshot trash.before > snap.before
trash_snapshot trash > snap.after
cmp -s snap.before snap.after || { fail "precious_only: the refused removal changed the trash:"; diff snap.before snap.after; }
[ "$(ls trash | wc -l)" = 2 ] || fail "precious_only: trash holds $(ls trash | wc -l) entries after the refusal, expected 2"
[ -z "$(cat trash.log 2>/dev/null | grep '"evicted"')" ] || fail "precious_only: an eviction was logged: $(grep '"evicted"' trash.log | head -1)"
grep -q '"refused": "new.dat"' trash.log || fail "precious_only: the refusal is not recorded in trash.log"
ok precious_only_refusal_keeps_everything
umnt
echo "$pass passed"
