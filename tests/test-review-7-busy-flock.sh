#!/bin/bash
# Review defect 7: the daemon took <lockfile>.busy with a blocking flock
# inside opendir/open while holding the global inode lock, so any process of
# the same uid holding that lock froze the whole mount.  Now the daemon
# never waits for that lock (nor fails an open because of it): a process
# holding locks on the file changes nothing for the mount.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mkdir l1/d; echo x > l1/f
mnt ""
python3 -c 'import fcntl, sys, time; f = open(sys.argv[1], "r+"); fcntl.flock(f, fcntl.LOCK_EX); fcntl.lockf(f, fcntl.LOCK_EX); time.sleep(4)' lk.busy & H=$!
sleep 0.3
ls mnt/d >/dev/null 2>ls.err & L=$!
sleep 0.1
stat mnt/f >/dev/null & S=$!
finishes_within 1000 $S || { kill $H; wait $H; kill_daemon; fail "busy: unrelated stat waited for the client's lock"; }
finishes_within 1000 $L || { kill $H; wait $H; kill_daemon; fail "busy: opendir waited for the client's lock"; }
wait $L || fail "busy: opendir failed while another process holds locks on the busy file: $(cat ls.err)"
kill $H; wait $H
ok busy_never_waits
umnt
echo "$pass passed"
