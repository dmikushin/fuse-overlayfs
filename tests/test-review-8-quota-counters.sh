#!/bin/bash
# Review defect 8: every max_upper_bytes refusal re-measured the whole upper
# and trash (a directory walk: 0.9 s per refusal at 300k inodes), and the
# mount walked them before mounting.  Now the counters stay in memory: a
# refusal and the mount take no walk.
#
# The timings are relative to baselines this test measures itself (an empty
# upper's mount, one in-cap write), never absolute: an absolute bound broke
# once when 32 fork tests ran in parallel (a 2000 ms mount bound failed at
# 3244 ms).  What is asserted is the property: with 200k upper inodes the
# mount is no slower than the empty-upper mount and a refused write is no
# slower than an in-cap write (a walk would be tens of times slower).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
# Baseline 1: mount of an empty upper under the same cap.
t0=$(date +%s%3N); mnt "max_upper_bytes=300000000"; t1=$(date +%s%3N)
t_empty=$((t1 - t0))
umnt
python3 - up <<'PY'
import os, sys
for d in range(200):
    p = os.path.join(sys.argv[1], 'd%d' % d); os.mkdir(p)
    for f in range(1000): open(os.path.join(p, 'f%d' % f), 'w').close()
PY
export RUST_LOG=fuse_overlayfs::quota=info
t0=$(date +%s%3N); mnt "max_upper_bytes=300000000"; t1=$(date +%s%3N)
t_data=$((t1 - t0))
[ $t_data -lt $((4 * t_empty + 200)) ] || fail "mount: took $t_data ms with 200k upper inodes vs ${t_empty} ms on the empty upper"
ok mount_fast
# The first measurement runs in the background; wait for it (the daemon
# logs it) so the counts below are exact.
for _ in $(seq 250); do grep -q "max_upper_bytes: measured" daemon.log && break; sleep 0.02; done
grep -q "max_upper_bytes: measured" daemon.log || fail "the background measurement did not finish within 5 s"
# Baseline 2: one in-cap write of the same size the refusals will try.
a=$(date +%s%3N); dd if=/dev/zero of=mnt/ok bs=1M count=4 conv=fsync status=none || fail "in-cap write failed"
b=$(date +%s%3N); t_ok=$((b - a))
rm -f mnt/ok
# Fill to the cap, then: free a little (marks the old counter stale), and
# time one refused write; repeated five times.
dd if=/dev/zero of=mnt/fill bs=1M count=400 conv=fsync status=none 2>/dev/null
worst=0
for i in 1 2 3 4 5; do
    rm -f mnt/d0/f$i
    a=$(date +%s%3N)
    dd if=/dev/zero of=mnt/more$i bs=1M count=4 conv=fsync status=none 2>/dev/null && fail "refusal: write beyond the cap succeeded"
    b=$(date +%s%3N); [ $((b - a)) -gt $worst ] && worst=$((b - a))
done
[ $worst -lt $((8 * t_ok + 100)) ] || fail "refusal: worst refused write took $worst ms vs ${t_ok} ms for an in-cap write (a walk would be tens of times slower)"
ok refusal_fast
# Deleting makes room again.
rm mnt/fill
dd if=/dev/zero of=mnt/after bs=1M count=4 conv=fsync status=none || fail "after rm: write refused"
ok freed_counts
umnt
echo "$pass passed"
