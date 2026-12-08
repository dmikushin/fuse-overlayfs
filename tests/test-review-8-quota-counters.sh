#!/bin/bash
# Review defect 8: every max_upper_bytes refusal re-measured the whole upper
# and trash (a directory walk: 0.9 s per refusal at 300k inodes), and the
# mount walked them before mounting.  Now the counters stay in memory: a
# refusal and the mount take no walk.
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

fresh
python3 - up <<'PY'
import os, sys
for d in range(200):
    p = os.path.join(sys.argv[1], 'd%d' % d); os.mkdir(p)
    for f in range(1000): open(os.path.join(p, 'f%d' % f), 'w').close()
PY
export RUST_LOG=fuse_overlayfs::quota=info
t0=$(date +%s%3N); mnt "max_upper_bytes=300000000"; t1=$(date +%s%3N)
[ $((t1 - t0)) -lt 2000 ] || fail "mount: took $((t1 - t0)) ms with 200k upper inodes"
ok mount_fast
# The first measurement runs in the background; wait for it (the daemon
# logs it) so the counts below are exact.
for _ in $(seq 250); do grep -q "max_upper_bytes: measured" daemon.log && break; sleep 0.02; done
grep -q "max_upper_bytes: measured" daemon.log || fail "the background measurement did not finish within 5 s"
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
[ $worst -lt 100 ] || fail "refusal: worst refused write took $worst ms with 200k upper inodes"
ok refusal_fast
# Deleting makes room again.
rm mnt/fill
dd if=/dev/zero of=mnt/after bs=1M count=4 conv=fsync status=none || fail "after rm: write refused"
ok freed_counts
umnt
echo "$pass passed"
