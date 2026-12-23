#!/bin/bash
# A mount made right after another was unmounted at the same mountpoint
# vanished (overlayfs-pipeline folder-safepath: about 5 in 300 daemonized
# mount/unmount cycles exited 0 with nothing mounted). Cause: the daemon of
# the old mount, once the kernel ended its connection, unmounted its
# mountpoint BY PATH on its way out (fuser's Mount drop: is_mounted takes
# POLLERR for "mounted"), and by then the path held the new mount.  Made
# deterministic here: daemon A is stopped, its mount unmounted, daemon B
# mounts the same mountpoint, A is continued.  Now a daemon whose connection
# the kernel ended exits without unmounting anything.
#
# Every step that waits on a daemon or on a kernel unmount has a deadline
# (10 s; 5 s for the read): a hung unmount or a daemon that does not exit
# then FAILs naming the step instead of leaving the job without output
# until it is cancelled (CI run 49591847445 hung here for 9 minutes).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
[ "$REVIEW_MODE" = daemonized ] || skip "the race needs two daemonized mounts; the daemonized mode runs it"

# unmount_bounded MS MOUNTPOINT ERRLOG: unmount MOUNTPOINT (fusermount3, then
# umount), the attempt bounded by MS.  Returns 0 on success, 1 when the
# unmount was refused, 2 when it had not returned within MS (the child is
# killed, and stays only if the kernel holds it in an uninterruptible wait).
unmount_bounded() {
    local ms=$1 mnt=$2 err=$3 p rc
    # A plain umount of a FUSE mount whose daemon is stopped can wait in the
    # kernel for the connection to end; the runner's kernel 6.8 does (CI run
    # 49608936205: "unmount of A (daemon A stopped) did not return within
    # 10 s"), kernel 7.2 here does not.  fusermount3 -u also fails inside the
    # runner's user namespace ("Permission denied"), so the fallback -l
    # (MNT_DETACH) is what runs there: it detaches at once and still ends
    # daemon A's connection (measured here: umount -l 0.006 s, A exits on
    # SIGCONT, B mounts the same path).
    ( fusermount3 -u "$mnt" 2>/dev/null || umount -l "$mnt" ) 2>"$err" &
    p=$!
    if ! finishes_within "$ms" "$p"; then
        kill -9 "$p" 2>/dev/null
        return 2
    fi
    wait "$p"
    rc=$?
    [ "$rc" -eq 0 ] && return 0
    return 1
}

fresh; echo x > l1/f
mnt
A=$DPID
kill -STOP "$A"
unmount_bounded 10000 "$T/mnt" "$T/u.err"
urc=$?
if [ "$urc" -eq 2 ]; then
    kill -CONT "$A"; kill -9 "$A" 2>/dev/null
    fail "unmount of A (daemon A stopped) did not return within 10 s"
elif [ "$urc" -ne 0 ]; then
    kill -CONT "$A"
    fail "unmount of A refused: $(tr '\n' ' ' < "$T/u.err")"
fi
mkdir -p up2 wd2
FUSE_OVERLAYFS_DEBUG_LOG=$T/daemon2.log "$BIN" -o "lowerdir=$T/l1,upperdir=$T/up2,workdir=$T/wd2" "$T/mnt" 2>>"$T/daemon2.log" || { kill -CONT "$A"; fail "mount of B"; }
grep -q " $T/mnt " /proc/mounts || { kill -CONT "$A"; fail "B did not mount"; }
kill -CONT "$A"
if ! finishes_within 10000 "$A"; then
    kill -9 "$A" 2>/dev/null
    fail "daemon A still present 10 s after its connection was ended and it was continued"
fi
sleep 0.2
grep -q " $T/mnt " /proc/mounts || fail "B's mount was removed by the exiting daemon A"
rm -f "$T/f.value"
( cat mnt/f > "$T/f.value" 2>/dev/null ) &
cpid=$!
if ! finishes_within 5000 "$cpid"; then
    kill -9 "$cpid" 2>/dev/null
    fail "B's mount did not answer cat mnt/f within 5 s"
fi
wait "$cpid" 2>/dev/null || true
[ "$(cat "$T/f.value" 2>/dev/null)" = x ] || fail "B's mount reads '$(tr '\n' ' ' < "$T/f.value" 2>/dev/null)' instead of x (removed by the exiting daemon A?)"
ok new_mount_survives_old_daemon_exit
B=$(for p in /proc/[0-9]*; do [ -r $p/cmdline ] || continue; tr '\0' ' ' < $p/cmdline | grep -q -- "upperdir=$T/up2," && echo ${p#/proc/}; done | head -1)
unmount_bounded 10000 "$T/mnt" "$T/v.err"
urc=$?
if [ "$urc" -eq 2 ]; then
    [ -n "$B" ] && kill -9 "$B" 2>/dev/null
    fail "unmount of B did not return within 10 s"
elif [ "$urc" -ne 0 ]; then
    fail "unmount of B refused: $(tr '\n' ' ' < "$T/v.err")"
fi
if [ -n "$B" ] && ! finishes_within 10000 "$B"; then
    kill -9 "$B" 2>/dev/null
    fail "daemon B still present 10 s after its mount was unmounted"
fi
DPID=
echo "$pass passed"
