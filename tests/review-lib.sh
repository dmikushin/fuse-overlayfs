# Shared harness of the test-review-*.sh regression tests (one per defect of
# the independent review of the trash, max_upper_bytes and lockfile options).
#
# Each test re-executes itself in a new user and mount namespace
# (unshare -rm), so it runs unprivileged and its FUSE mounts, and any tmpfs it
# mounts, vanish with it.  The daemon runs in the foreground (-f) with
# lockfile=$T/lk; umnt unmounts, reaps the daemon and then waits for
# $T/lk.alive to be released, so the next mount never races the exit of the
# previous daemon.
#
# A test that probes for a frozen mount never waits for the freeze to end: it
# polls the probed command for a deadline, reports FAIL when it is still
# running, and then recovers by killing its own daemon (by PID).

set -u

if [ -z "${REVIEW_IN_NS:-}" ]; then
    REVIEW_IN_NS=1 exec unshare -rm "$0" "$@"
fi

BIN=${FUSE_OVERLAYFS:-fuse-overlayfs}
BIN=$(command -v "$BIN" || echo "$BIN")
T=$(mktemp -d "${TMPDIR:-/dev/shm}/test-review.XXXXXX")
DPID=
pass=0

cleanup() {
    cd /
    if [ -n "$DPID" ] && kill -0 "$DPID" 2>/dev/null; then
        fusermount3 -u "$T/mnt" 2>/dev/null || umount -l "$T/mnt" 2>/dev/null
        kill "$DPID" 2>/dev/null
        wait "$DPID" 2>/dev/null
    fi
    umount -l "$T/mnt" 2>/dev/null
    umount -l "$T/trash" 2>/dev/null
    rm -rf "$T"
}
trap cleanup EXIT
cd "$T"

fresh() {
    [ -n "$DPID" ] && umnt
    rm -rf l1 up wd mnt trash trash.log
    mkdir -p l1 up wd mnt trash
}

# mnt OPTS: mount l1 (lower) + up (upper) on mnt, daemon log in daemon.log.
mnt() {
    "$BIN" -f -o "lowerdir=$T/l1,upperdir=$T/up,workdir=$T/wd,lockfile=$T/lk${1:+,$1}" "$T/mnt" 2>>"$T/daemon.log" &
    DPID=$!
    for _ in $(seq 200); do
        grep -q " $T/mnt " /proc/mounts && return 0
        kill -0 "$DPID" 2>/dev/null || { wait "$DPID"; DPID=; echo "FAIL mount: daemon exited"; cat "$T/daemon.log"; exit 1; }
        sleep 0.02
    done
    echo "FAIL mount did not appear"; exit 1
}

umnt() {
    fusermount3 -u "$T/mnt" 2>/dev/null || umount "$T/mnt"
    wait "$DPID"
    DPID=
    flock -x "$T/lk.alive" true
}

# Kill this test's own daemon (a frozen mount cannot be unmounted cleanly).
kill_daemon() {
    kill -9 "$DPID" 2>/dev/null
    wait "$DPID" 2>/dev/null
    umount -l "$T/mnt" 2>/dev/null
    DPID=
}

# finishes_within MS PID: 0 when PID exits within MS milliseconds.
finishes_within() {
    local deadline=$(( $(date +%s%3N) + $1 ))
    while kill -0 "$2" 2>/dev/null; do
        [ "$(date +%s%3N)" -ge "$deadline" ] && return 1
        sleep 0.02
    done
    return 0
}

fail() { echo "FAIL $*"; [ -f "$T/daemon.log" ] && tail -5 "$T/daemon.log"; exit 1; }
ok() { echo "PASS $1"; pass=$((pass + 1)); }

# busy_state PATH: "busy" when a process holds an OFD/POSIX write lock on
# PATH (queried with F_OFD_GETLK, which never takes the lock), else "free".
busy_state() {
    python3 - "$1" <<'PY'
import fcntl, struct, sys, os
fd = os.open(sys.argv[1], os.O_RDWR)
F_OFD_GETLK = getattr(fcntl, "F_OFD_GETLK", 36)
r = fcntl.fcntl(fd, F_OFD_GETLK, struct.pack("hhxxxxqqi4x", fcntl.F_WRLCK, 0, 0, 0, 0))
print("free" if struct.unpack("hhxxxxqqi4x", r)[0] == fcntl.F_UNLCK else "busy")
PY
}
