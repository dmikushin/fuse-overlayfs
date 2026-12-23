# Shared harness of the test-review-*.sh regression tests (one per defect of
# the independent review of the trash, max_upper_bytes and lockfile options).
#
# Each test re-executes itself in a new user and mount namespace
# (unshare -rm), so it runs unprivileged and its FUSE mounts, and any tmpfs it
# mounts, vanish with it.  It runs twice: with the daemon in the foreground
# (-f, its log on stderr) and daemonized (no -f, as every real caller mounts;
# the log goes to FUSE_OVERLAYFS_DEBUG_LOG, the same daemon.log).  A daemon
# thread started before the daemonizing fork was lost in the child with any
# lock it held, and only the daemonized run sees that (d6c5c7f).  The mount
# uses lockfile=$T/lk; umnt unmounts, waits for the daemon to exit and for
# $T/lk.alive to be released, so the next mount never races the exit of the
# previous daemon.
#
# A test may set, before sourcing: REVIEW_UNSHARE (the namespace command,
# default "unshare -rm") and REVIEW_WRAP (a command prefix the daemon runs
# under, e.g. setpriv dropping capabilities).
#
# A test that probes for a frozen mount never waits for the freeze to end: it
# polls the probed command for a deadline, reports FAIL when it is still
# running, and then recovers by killing its own daemon (by PID).

set -u

# skip REASON: this test (or this mode of it) cannot run its checks in this
# environment, and says so.  Usable from the outer shell too, before the
# namespace re-exec: a test that probes the host for what it needs (a
# subordinate id range, a tool) calls it there.  Never a PASS, and the "ran no
# check" guard at the end of an inner run accepts it as a reason.
skips=0
skip() { echo "SKIP $*"; skips=$((skips + 1)); exit 0; }

if [ -z "${REVIEW_IN_NS:-}" ]; then
    rc=0
    for mode in ${REVIEW_MODES:-foreground daemonized}; do
        echo "== mode $mode"
        # "$0", not an absolute path: on a CI runner the tests run as root, and
        # `unshare -r` maps only uid 0, so inside the new namespace the
        # workspace is owned by an unmapped uid.  The inherited cwd stays
        # usable (its directory is pinned and its own entries are searchable),
        # but traversing to it from / is not, and getcwd() fails.  Starting the
        # script by a relative path is therefore the only form that works
        # there; every file this harness opens is opened relative to $0 or to
        # $T, which is absolute.
        REVIEW_IN_NS=1 REVIEW_MODE=$mode ${REVIEW_UNSHARE:-unshare -rm} "$0" "$@" || rc=1
    done
    exit $rc
fi
REVIEW_MODE=${REVIEW_MODE:-foreground}

# The re-exec runs as namespace root.  On a CI runner that namespace maps only
# uid 0, the workspace belongs to an unmapped uid, and getcwd() fails there:
# nothing in this harness may canonicalize a path with readlink -f (it printed
# nothing, review-lib.sh was not found, and every test passed vacuously with
# " passed" -- measured 2026-12-12, GitHub run 49032857355).  Say so once, when
# it is the case, so a harness running in that environment is visible in the
# log instead of silently doing nothing.
inner_pwd=$(pwd 2>/dev/null) ||
    { echo "review: uid=$(id -u): the cwd is not resolvable in this namespace; using relative paths only"; inner_pwd=; }

BIN=${FUSE_OVERLAYFS:-fuse-overlayfs}
BIN=$(command -v "$BIN" || echo "$BIN")
T=$(mktemp -d "${TMPDIR:-/dev/shm}/test-review.XXXXXX")
DPID=
pass=0

cleanup() {
    rc=$?
    cd /
    if [ -n "$DPID" ] && kill -0 "$DPID" 2>/dev/null; then
        fusermount3 -u "$T/mnt" 2>/dev/null || umount -l "$T/mnt" 2>/dev/null
        kill "$DPID" 2>/dev/null
        wait "$DPID" 2>/dev/null
        if ! finishes_within 5000 "$DPID"; then
            echo "FAIL $(basename -- "$0"): daemon $DPID still present 5 s after cleanup sent it SIGTERM"
            kill -9 "$DPID" 2>/dev/null
            finishes_within 2000 "$DPID" || true
        fi
    fi
    umount -l "$T/mnt" 2>/dev/null
    umount -l "$T/trash" 2>/dev/null
    rm -rf "$T"
    # A run that made no check did nothing, whatever its exit status says: it
    # must never be counted as a PASS (measured 2026-12-12: every review-lib
    # test on the CI runner printed " passed" and exited 0 without running a
    # single assertion).
    if [ "${pass:-0}" -eq 0 ] && [ "${skips:-0}" -eq 0 ]; then
        echo "FAIL $(basename -- "$0"): the test ran no check (pass=0, skips=0)"
        exit 1
    fi
    exit "$rc"
}
trap cleanup EXIT
cd "$T"
# Git reads $HOME/.config/git/{ignore,attributes} in every command.  On a CI
# runner HOME is /home/runner, owned by the unprivileged runner user; the
# re-exec above runs as root of a user namespace that maps only uid 0, so the
# directory is unreadable and git writes `warning: unable to access
# '/home/runner/.config/git/ignore': Permission denied` to stderr (measured
# 2026-12-15, CI run 49530918419: 6 tests, 80 warnings; test-fix-branch-switch
# checks that checkout's stderr is empty and failed on it).  Keep git's HOME
# inside the test's own directory.
# The same goes for XDG_CONFIG_HOME and friends: on GitHub's ubuntu runner
# /etc/environment sets XDG_CONFIG_HOME=/home/runner/.config for every user
# (runner-images issues 2954, 11409), so changing HOME alone is not enough -
# git reads $XDG_CONFIG_HOME/git/{ignore,attributes} as well, and under
# sudo/root the path stays /home/runner/.config, unreadable in the namespace
# (reproduced 2026-12-15 with XDG_CONFIG_HOME=<0700 dir of an unmapped uid>:
# same warnings and the same test-fix-branch-switch failure).
mkdir -p "$T/home/.config" "$T/home/.cache" "$T/home/.local/share" "$T/home/.local/state"
export HOME="$T/home"
export XDG_CONFIG_HOME="$T/home/.config" XDG_CACHE_HOME="$T/home/.cache" \
       XDG_DATA_HOME="$T/home/.local/share" XDG_STATE_HOME="$T/home/.local/state"

fresh() {
    [ -n "$DPID" ] && umnt
    rm -rf l1 up wd mnt trash trash.log
    mkdir -p l1 up wd mnt trash
}

# daemon_pid: the PID of this test's daemon (argv[0] fuse-overlayfs, its
# options naming this test's directory): identification only.
daemon_pid() {
    local p a
    for p in /proc/[0-9]*; do
        a=$(tr '\0' ' ' 2>/dev/null < "$p/cmdline") || continue
        case "$a" in *fuse-overlayfs*"lowerdir=$T/l1,"*"$T/mnt"*)
            case "${a%% *}" in *fuse-overlayfs) echo "${p#/proc/}"; return;; esac;;
        esac
    done
}

# mnt OPTS: mount l1 (lower) + up (upper) on mnt, daemon log in daemon.log.
mnt() {
    local o="lowerdir=$T/l1,upperdir=$T/up,workdir=$T/wd,lockfile=$T/lk${1:+,$1}"
    if [ "$REVIEW_MODE" = daemonized ]; then
        FUSE_OVERLAYFS_DEBUG_LOG=$T/daemon.log ${REVIEW_WRAP:-} "$BIN" -o "$o" "$T/mnt" 2>>"$T/daemon.log" \
            || { echo "FAIL mount: daemonized mount failed"; cat "$T/daemon.log"; exit 1; }
        for _ in $(seq 200); do grep -q " $T/mnt " /proc/mounts && break; sleep 0.02; done
        grep -q " $T/mnt " /proc/mounts || { echo "FAIL mount did not appear"; exit 1; }
        DPID=$(daemon_pid)
        [ -n "$DPID" ] || { echo "FAIL mount: no daemon process found"; exit 1; }
        return 0
    fi
    ${REVIEW_WRAP:-} "$BIN" -f -o "$o" "$T/mnt" 2>>"$T/daemon.log" &
    DPID=$!
    for _ in $(seq 200); do
        grep -q " $T/mnt " /proc/mounts && return 0
        kill -0 "$DPID" 2>/dev/null || { wait "$DPID"; DPID=; echo "FAIL mount: daemon exited"; cat "$T/daemon.log"; exit 1; }
        sleep 0.02
    done
    echo "FAIL mount did not appear"; exit 1
}

# umnt: unmount, wait for the daemon to exit (reaped when it is a child)
# and for lk.alive to be free. A refused unmount (EBUSY: a process still has
# its cwd or a file under the mount, e.g. git's detached `maintenance run
# --auto --detach` after a commit inside it) FAILs at once naming the
# holders: before, the test went on to wait for a daemon that never exits.
umnt() {
    if ! fusermount3 -u "$T/mnt" 2>"$T/umnt.err" && ! umount "$T/mnt" 2>>"$T/umnt.err"; then
        fail "umnt: unmount refused: $(tr '\n' ' ' < "$T/umnt.err") holders: $(find /proc/[0-9]*/cwd /proc/[0-9]*/fd -maxdepth 1 -lname "$T/mnt*" -printf '%p ' 2>/dev/null)"
    fi
    if [ "$REVIEW_MODE" = daemonized ]; then
        if ! finishes_within 10000 "$DPID"; then
            local gone=$DPID
            DPID=
            kill -9 "$gone" 2>/dev/null
            fail "umnt: daemon $gone still present 10 s after the unmount of $T/mnt"
        fi
    else
        wait "$DPID"
    fi
    DPID=
    flock -x "$T/lk.alive" true
}

# Kill this test's own daemon (a frozen mount cannot be unmounted cleanly).
kill_daemon() {
    kill -9 "$DPID" 2>/dev/null
    wait "$DPID" 2>/dev/null
    if ! finishes_within 5000 "$DPID"; then
        echo "FAIL $(basename -- "$0"): daemon $DPID did not disappear within 5 s of SIGKILL"
    fi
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
