#!/bin/bash
# max_upper_bytes: after create/remove/create of a name, writes to the new
# file are still refused beyond the cap, and freeing the name returns its
# charge (a name re-created many times does not leak the cap).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
echo lower > l1/lf
mnt "max_upper_bytes=4194304"
cd mnt
for n in q lf; do
    echo a > $n; rm $n
    echo b > $n 2>../err || fail "$n: write after re-create: $(cat ../err)"
    dd if=/dev/zero of=$n bs=1M count=8 conv=fsync status=none 2>../err && fail "$n: 8 MiB write past a 4 MiB cap succeeded"
    grep -q "No space left\|Disk quota" ../err || fail "$n: refusal was not ENOSPC/EDQUOT: $(cat ../err)"
    rm $n
    ok cap_enforced_after_recreate_$n
done
for i in $(seq 20); do
    rm -f q; dd if=/dev/zero of=q bs=1M count=2 conv=fsync status=none 2>../err \
        || fail "round $i: 2 MiB write under a 4 MiB cap refused: $(cat ../err)"
done
ok no_charge_leak_over_20_recreates
cd ..
umnt
echo "$pass passed"
