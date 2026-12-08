#!/bin/bash
# Review defect 7: the daemon took <lockfile>.busy with a blocking flock
# inside opendir/open while holding the global inode lock, so any process of
# the same uid holding that lock froze the whole mount.  Now the daemon only
# tries the lock: an open that cannot take it fails with EBUSY at once, and
# unrelated operations never wait.
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

fresh; mkdir l1/d; echo x > l1/f
mnt ""
python3 -c 'import fcntl, sys, time; f = open(sys.argv[1], "a"); fcntl.flock(f, fcntl.LOCK_EX); time.sleep(4)' lk.busy & H=$!
sleep 0.3
ls mnt/d >/dev/null 2>ls.err & L=$!
sleep 0.1
stat mnt/f >/dev/null & S=$!
finishes_within 1000 $S || { kill $H; wait $H; kill_daemon; fail "busy: unrelated stat waited for the client's flock"; }
finishes_within 1000 $L || { kill $H; wait $H; kill_daemon; fail "busy: opendir waited for the client's flock"; }
wait $L && fail "busy: opendir succeeded although the busy lock is held by another process"
grep -q "busy" ls.err || fail "busy: expected EBUSY, got: $(cat ls.err)"
kill $H; wait $H
ls mnt/d >/dev/null || fail "busy: opendir fails after the client released the lock"
ok busy_trylock
# While the daemon holds the lock (a handle open), a client probe fails.
exec 9<mnt/f
flock -xn lk.busy true && fail "busy: probe succeeded while a handle is open"
exec 9<&-
flock -xn lk.busy true || fail "busy: probe failed after the last handle closed"
ok busy_probe
umnt
echo "$pass passed"
