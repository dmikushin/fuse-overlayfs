#!/bin/bash
# Review defect 8: every max_upper_bytes refusal re-measured the whole upper
# and trash (a directory walk: 0.9 s per refusal at 300k inodes), and the
# mount walked them before mounting.  Now the counters stay in memory: a
# refusal and the mount take no walk.
#
# The timings are relative to baselines this test measures itself (an empty
# upper's mount, the daemon's own walk of the 200k-inode upper, one in-cap
# write), never absolute: an absolute bound broke once when 32 fork tests ran
# in parallel (a 2000 ms mount bound failed at 3244 ms).  What is asserted is
# the property: with 200k upper inodes the mount is no slower than the
# empty-upper mount, and five refused writes together take less than ONE walk
# of the tree (a refusal that walked would take about a walk each, five in
# total).  The clock is CLOCK_MONOTONIC from python3: `date +%s%3N` is wall
# time, and on the CI runner (run 49577102878, ovl-whiteouts, daemonized) the
# wall clock stepped back between the two readings: "took 375 ms with 200k
# upper inodes vs -255 ms on the empty upper".
#
# Measured: CI runner (2 cores, run 49577102878, before the wait fix below):
# the in-cap 4 MiB write took 14 ms and the worst refused write 228 ms (> the
# old 8*14+100 = 212 ms bound) while the background walk of the 200k-inode
# upper was still running.  On the 88-core host this was developed on: in-cap
# write 9-14 ms (48 ms once under load), worst refused write 3-8 ms, five
# refused writes 14-15 ms in total, the daemon's walk of the same upper
# 517-629 ms.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

# Monotonic milliseconds: one python3 child answers on a pipe; tick sets
# now_ms.  $EPOCHREALTIME and date +%s%N are wall time.
coproc CLOCK {
    python3 -u -c 'import sys, time
for _ in sys.stdin:
    print(time.monotonic_ns())'
}
tick() {
    echo >&"${CLOCK[1]}"
    local ns
    read -r ns <&"${CLOCK[0]}"
    now_ms=$((ns / 1000000))
}

fresh
# Baseline 1: mount of an empty upper under the same cap.
tick; a=$now_ms; mnt "max_upper_bytes=300000000"; tick; b=$now_ms
t_empty=$((b - a))
umnt
python3 - up <<'PY'
import os, sys
for d in range(200):
    p = os.path.join(sys.argv[1], 'd%d' % d); os.mkdir(p)
    for f in range(1000): open(os.path.join(p, 'f%d' % f), 'w').close()
PY
export RUST_LOG=fuse_overlayfs::quota=info
# daemon.log still carries the empty upper's "measured 0 bytes" line; drop it
# so that the wait below waits for THIS mount's walk.  CI run 49577102878
# (no-ovl-whiteouts, daemonized) matched the old line: the 200k walk was
# still running while the refusals and `rm mnt/fill` ran, and its result
# overwrote the release (used 509099039 over the 300000000 cap).
: > daemon.log
tick; a=$now_ms; mnt "max_upper_bytes=300000000"; tick; b=$now_ms
t_data=$((b - a))
[ $t_data -lt $((4 * t_empty + 200)) ] || fail "mount: took $t_data ms with 200k upper inodes vs ${t_empty} ms on the empty upper"
ok mount_fast
# The first measurement runs in the background; wait for it (the daemon
# logs it) so the counts below are exact.
for _ in $(seq 500); do grep -q "max_upper_bytes: measured" daemon.log && break; sleep 0.02; done
grep -q "max_upper_bytes: measured" daemon.log || fail "the background measurement did not finish within 10 s"
# The daemon's own walk of this tree, from its log line
# ("max_upper_bytes: measured N bytes over [...] in M ms (...)"): the cost of
# one walk on this machine, the yardstick the refusals must stay well under.
scan_ms=$(grep "max_upper_bytes: measured" daemon.log | tail -n 1 | sed -n 's/.* in \([0-9][0-9]*\) ms .*/\1/p')
[ -n "$scan_ms" ] && [ "$scan_ms" -gt 0 ] || fail "no walk time in the daemon's measured line: $(grep 'max_upper_bytes: measured' daemon.log | tail -n 1)"
# Baseline 2: one in-cap write of the same size the refusals will try.
tick; a=$now_ms; dd if=/dev/zero of=mnt/ok bs=1M count=4 conv=fsync status=none || fail "in-cap write failed"
tick; b=$now_ms; t_ok=$((b - a))
rm -f mnt/ok
# Fill to the cap, then: free a little (marks the old counter stale), and
# time one refused write; repeated five times.
dd if=/dev/zero of=mnt/fill bs=1M count=400 conv=fsync status=none 2>/dev/null
worst=0; rsum=0
for i in 1 2 3 4 5; do
    rm -f mnt/d0/f$i
    tick; a=$now_ms
    dd if=/dev/zero of=mnt/more$i bs=1M count=4 conv=fsync status=none 2>/dev/null && fail "refusal: write beyond the cap succeeded"
    tick; b=$now_ms; d=$((b - a)); rsum=$((rsum + d)); [ $d -gt $worst ] && worst=$d
done
[ $rsum -lt $scan_ms ] || fail "refusal: 5 refused writes took ${rsum} ms in total (worst ${worst} ms), not under one walk of the upper (${scan_ms} ms; in-cap write ${t_ok} ms) - a refusal that walked would take about ${scan_ms} ms each"
ok refusal_fast
# Deleting makes room again.
rm mnt/fill
dd if=/dev/zero of=mnt/after bs=1M count=4 conv=fsync status=none || fail "after rm: write refused"
ok freed_counts
umnt
kill "$CLOCK_PID" 2>/dev/null
echo "$pass passed"
