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
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
[ "$REVIEW_MODE" = daemonized ] || skip "the race needs two daemonized mounts; the daemonized mode runs it"
fresh; echo x > l1/f
mnt
A=$DPID
kill -STOP "$A"
fusermount3 -u "$T/mnt" 2>/dev/null || umount "$T/mnt" || { kill -CONT "$A"; fail "unmount of A"; }
mkdir -p up2 wd2
FUSE_OVERLAYFS_DEBUG_LOG=$T/daemon2.log "$BIN" -o "lowerdir=$T/l1,upperdir=$T/up2,workdir=$T/wd2" "$T/mnt" 2>>"$T/daemon2.log" || { kill -CONT "$A"; fail "mount of B"; }
grep -q " $T/mnt " /proc/mounts || { kill -CONT "$A"; fail "B did not mount"; }
kill -CONT "$A"
while kill -0 "$A" 2>/dev/null; do sleep 0.02; done
sleep 0.2
grep -q " $T/mnt " /proc/mounts && [ "$(cat mnt/f 2>/dev/null)" = x ] || fail "B's mount was removed by the exiting daemon A"
ok new_mount_survives_old_daemon_exit
B=$(for p in /proc/[0-9]*; do [ -r $p/cmdline ] || continue; tr '\0' ' ' < $p/cmdline | grep -q -- "upperdir=$T/up2," && echo ${p#/proc/}; done | head -1)
fusermount3 -u "$T/mnt" 2>/dev/null || umount "$T/mnt"
[ -n "$B" ] && while kill -0 "$B" 2>/dev/null; do sleep 0.02; done
DPID=
echo "$pass passed"
