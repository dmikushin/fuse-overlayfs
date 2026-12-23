#!/bin/bash
# Fix review F-6 (branch fix-review 49d6407): opens failed with EBUSY while
# any process held <lockfile>.busy (the documented probe itself was a
# LOCK_EX), so probing raced the mount and an agent could make its own
# worktree unusable.  Now the daemon holds an OFD write lock on its own open
# file description while a handle is open; clients query with F_OFD_GETLK.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; echo x > l1/f
mnt ""
[ "$(busy_state lk.busy)" = free ] || fail "probe: busy with no handle open"
exec 9<mnt/f
[ "$(busy_state lk.busy)" = busy ] || fail "probe: free while a handle is open"
exec 9<&-
[ "$(busy_state lk.busy)" = free ] || fail "probe: busy after the last close"
ok getlk_probe
# Probing in a tight loop while files are opened: no open fails.
( for _ in $(seq 2000); do busy_state lk.busy >/dev/null; done ) & P=$!
fails=0; for _ in $(seq 2000); do cat mnt/f >/dev/null 2>>cat.err || fails=$((fails + 1)); done
wait $P
[ $fails = 0 ] || fail "probe_race: $fails of 2000 opens failed: $(sort -u cat.err | head -2)"
ok probe_never_fails_opens
# An agent holding every kind of lock on the busy file: opens still work.
python3 -c 'import fcntl, sys, time; f = open(sys.argv[1], "r+"); fcntl.flock(f, fcntl.LOCK_EX); fcntl.lockf(f, fcntl.LOCK_EX); time.sleep(3)' lk.busy & H=$!
sleep 0.3
fails=0; for _ in $(seq 50); do cat mnt/f >/dev/null 2>>cat2.err || fails=$((fails + 1)); done
kill $H; wait $H
[ $fails = 0 ] || fail "agent_lock: $fails of 50 opens failed while an agent holds the busy file: $(sort -u cat2.err | head -1)"
ok agent_lock_harmless
umnt
echo "$pass passed"
