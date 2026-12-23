#!/bin/bash
# Run the shell test suite (tests/test-*.sh) against one fuse-overlayfs binary
# and print one result line per test:  PASS|FAIL|NEEDS-ROOT <test> <seconds>.
#
# The tests take the daemon from PATH (they call `fuse-overlayfs` directly) and
# the review-lib.sh tests also from FUSE_OVERLAYFS; the harness puts a symlink
# to the binary under test in front of PATH for every test, so the binary of
# the caller's choice is the one that runs.
#
# NEEDS-ROOT marks a test that failed while it cannot be judged in this
# environment: tests/parity/needs-root.txt lists the tests that fail on the
# oracle for want of a privilege (each line carries the evidence). A test in
# that list that fails here is reported NEEDS-ROOT, a test outside it that
# fails is reported FAIL. With --ns every test runs inside its own user,
# mount and PID namespace as namespace root (`unshare -rmp --fork`), which is
# how tests that need root can be judged at all, and which also isolates the
# tests from each other's daemons.
#
# tests/parity/serial.txt lists tests that cannot run next to another test even
# unprivileged: they find their own daemon in /proc with a pattern that also
# matches another test's daemon. Those run alone.
#
# tests/parity/known-oracle-defects.txt lists defects of the Rust oracle that
# the C++ binary has fixed (measured on its own tests): a test that fails on
# the oracle and passes on the candidate there is "fixed", not a parity defect,
# and the C++ side must not be changed back to the oracle's behaviour.
#
# Logs: <scratch>/logs/parity/<label>/<test>.log, one TMPDIR per test under
# <scratch>/parity-tmp/<label>/<test>/tmp. The tests store user.* xattrs of
# 60 KB, which the filesystem of <scratch> here (bcachefs) refuses with ERANGE
# (measured: 100 bytes stored, 4000 and 60000 bytes errno 34), and they were
# written for a tmpfs TMPDIR (their default is /dev/shm). So that TMPDIR is a
# real tmpfs: in --ns mode a tmpfs is mounted over it inside the namespace,
# otherwise it is a symlink to /dev/shm/parity-tmp/<label>/<test> (TMPDIR is
# then the /dev/shm path, because review-lib.sh compares $T against the
# resolved paths in /proc/mounts).
#
# exit status: 0 no test FAILed and none timed out, 1 at least one did, 2 the
# run could not be made (bad usage, or no usable binary: missing, not
# executable, a shared library missing, or a binary that hangs on --version). A
# missing binary is never reported as failing tests.
#
# A test that runs past --timeout seconds is reported TIMEOUT, not FAIL: its
# session is killed, the daemons it left (found by its own directory in their
# command line) are killed, its mounts are unmounted, and the log is kept. A
# deadlock in the daemon therefore costs one TIMEOUT line, not the run.
#
# usage: tests/run-parity.sh [options] <binary>
#   -j N            parallel tests, 1..16 (default 8)
#   --timeout N     seconds per test before it is killed (default 240, 0 = no
#                   timeout); the slowest legitimate test takes ~90 s
#   --skip PATTERN  do not run tests whose name matches the glob PATTERN
#                   (repeatable); they are printed as SKIP and not judged
#   --label NAME    name of this binary's log directory (default: the binary's
#                   parent directory name, e.g. "oracle", "build")
#   --ns            run each test in its own user, mount and PID namespace,
#                   as namespace root (skipped when uid is 0)
#   -t PATTERN      only tests whose name matches the shell glob PATTERN
#   --list          print the test names and exit
#   -h, --help      this text
#   PARITY_SCRATCH  root for logs/ and parity-tmp/ (default
#                   ~/scratch/fuse-overlayfs/cpp-port)

set -uo pipefail

TESTS_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
SCRATCH=${PARITY_SCRATCH:-$HOME/scratch/fuse-overlayfs/cpp-port}
LOGROOT=${PARITY_LOGS:-$SCRATCH/logs/parity}
TMPROOT=${PARITY_TMP:-$SCRATCH/parity-tmp}
SHMROOT=${PARITY_SHM:-/dev/shm/parity-tmp}
# The evidence of what cannot be judged differs per mode, so does the list:
# tests/parity/needs-root.txt (plain) and needs-root-ns.txt (--ns). It is
# resolved after the options are parsed.
NEEDS_ROOT=${PARITY_NEEDS_ROOT:-}
SERIAL_LIST=${PARITY_SERIAL:-$TESTS_DIR/parity/serial.txt}
NO_NS_LIST=${PARITY_NO_NS:-$TESTS_DIR/parity/no-ns.txt}

prog=$(basename -- "$0")

die() {
    echo "$prog: $*" >&2
    exit 2
}

usage() {
    grep '^#' "${BASH_SOURCE[0]}" | grep -v -e '^#!' | sed -e 's/^# \{0,1\}//'
}

jobs=8
label=
ns=0
filter=
binary=
list_only=0
timeout=240
declareskip=()

while [ $# -gt 0 ]; do
    case $1 in
    -j)
        [ $# -ge 2 ] || die "-j needs a number"
        jobs=$2
        shift 2
        ;;
    -j*) jobs=${1#-j}; shift ;;
    --label)
        [ $# -ge 2 ] || die "--label needs a value"
        label=$2
        shift 2
        ;;
    --label=*) label=${1#--label=}; shift ;;
    --ns) ns=1; shift ;;
    --timeout)
        [ $# -ge 2 ] || die "--timeout needs a number of seconds"
        timeout=$2
        shift 2
        ;;
    --timeout=*) timeout=${1#--timeout=}; shift ;;
    --skip)
        [ $# -ge 2 ] || die "--skip needs a pattern"
        declareskip+=("$2")
        shift 2
        ;;
    --skip=*) declareskip+=("${1#--skip=}"); shift ;;
    -t | --test)
        [ $# -ge 2 ] || die "$1 needs a pattern"
        filter=$2
        shift 2
        ;;
    -t*) filter=${1#-t}; shift ;;
    --list) list_only=1; shift ;;
    -h | --help) usage; exit 0 ;;
    --) shift; break ;;
    -*) die "unknown option $1 (see --help)" ;;
    *)
        [ -z "$binary" ] || die "one binary per run, got '$binary' and '$1'"
        binary=$1
        shift
        ;;
    esac
done

case $timeout in
'' | *[!0-9]*) die "--timeout takes a number of seconds (0 disables it), got '$timeout'" ;;
esac

if [ -z "$NEEDS_ROOT" ]; then
    NEEDS_ROOT=$TESTS_DIR/parity/needs-root.txt
    [ "$ns" = 1 ] && NEEDS_ROOT=$TESTS_DIR/parity/needs-root-ns.txt
fi

# The list of tests: every tests/test-*.sh (the helpers unpriv.sh, alpine.sh,
# fedora-installs.sh and the sourced review-lib.sh are not tests).
tests=()
skipped_tests=()
for f in "$TESTS_DIR"/test-*.sh; do
    [ -e "$f" ] || continue
    tname=$(basename -- "$f" .sh)
    if [ -n "$filter" ]; then
        # shellcheck disable=SC2053 # a glob is meant to be matched literally
        [[ $tname == $filter ]] || continue
    fi
    skipped=0
    for pat in "${declareskip[@]}"; do
        # shellcheck disable=SC2053 # a glob is meant to be matched literally
        [[ $tname == $pat ]] && skipped=1
    done
    if [ "$skipped" = 1 ]; then
        skipped_tests+=("$tname")
    else
        tests+=("$tname")
    fi
done
ntests=${#tests[@]}
nskipped=${#skipped_tests[@]}
if [ "$list_only" = 1 ]; then
    printf '%s\n' "${tests[@]}"
    exit 0
fi
[ "$ntests" -gt 0 ] || die "no test left to run ($nskipped skipped, filter '$filter')"

[ -n "$binary" ] || die "no binary given (see --help)"
bin=$(readlink -f -- "$binary" 2>/dev/null || true)
[ -n "$bin" ] && [ -x "$bin" ] || die "no usable binary, not an executable file: $binary"

# A binary that cannot even load makes every test fail for the same reason,
# which is not a parity result: say so and exit 2 instead of reporting 54
# failures. Three checks, each with its own message.
magic=$(head -c 4 -- "$bin" 2>/dev/null | od -An -c | tr -d ' \n')
case $magic in
'#!'*|\177ELF) ;;
*) die "no usable binary, $bin is neither an ELF executable nor a script" ;;
esac
missing=$(ldd "$bin" 2>/dev/null | awk '/not found/ { printf "%s ", $1 }')
[ -z "$missing" ] || die "no usable binary, shared libraries not found: $missing"
# fuse-overlayfs answers --version (the oracle prints "fuse-overlayfs: version
# 2.0.0"), so a binary that hangs on it cannot run the tests either. Its exit
# status is not judged -- the port may not have reached main.rs yet -- only
# whether it returns at all, and a hang is reported with the pid that was killed.
"$bin" --version >/dev/null 2>&1 &
probe=$!
for _ in $(seq 40); do
    kill -0 "$probe" 2>/dev/null || break
    sleep 0.05
done
if kill -0 "$probe" 2>/dev/null; then
    kill "$probe" 2>/dev/null
    wait "$probe" 2>/dev/null
    die "no usable binary, '$bin --version' (pid $probe, killed) did not return within 2 s"
fi
wait "$probe" 2>/dev/null || true

if [ -z "$label" ]; then
    label=$(basename -- "$(dirname -- "$bin")")
    [ "$label" = / ] && label=fuse-overlayfs
fi
label=$(printf '%s' "$label" | tr -c 'A-Za-z0-9._-' '_')
[ -n "$label" ] || die "empty label"

# 88 threads are shared by the whole port; a test is mostly I/O and mount
# latency, so 16 is a ceiling and 8 the default.
case $jobs in
'' | *[!0-9]*) die "-j takes a positive integer, got '$jobs'" ;;
esac
[ "$jobs" -ge 1 ] || die "-j takes a positive integer, got '$jobs'"
[ "$jobs" -le 16 ] || jobs=16
maxjobs=$(nproc)
[ "$jobs" -le "$maxjobs" ] || jobs=$maxjobs

# One run per label: two runs with the same label share (and wipe) the same log
# directory and the same results file, which silently mixes their results --
# measured 2026-12-11, an old and a new run of label "build" interleaved result
# lines. The lock lives beside the log directory, not in it (the directory is
# wiped below), and is held by this shell until it exits.
#
# The descriptor is not close-on-exec, and bash cannot make it so: a redirection
# opened by `exec {fd}>file` keeps FD_CLOEXEC clear (measured in bash 5.3.15:
# /proc/self/fd/$fd/info shows flags 0o100002 = O_RDWR|O_LARGEFILE, and `sh -c
# 'ls -l /proc/self/fd'` lists the lock file inside the child), and util-linux
# flock does not close it either (`flock file sh -c ...` leaves it visible in
# the child), so a wrapper does not help. Instead the descriptor is closed in
# the child that starts a test (run_test below) before anything is exec'd from
# it; that is what stops a daemon from inheriting the lock. Measured
# 2026-12-11: a killed run left daemons holding the lock and the next run of
# the same label refused to start with "another run with label ... is in
# progress".
mkdir -p -- "$LOGROOT" || die "cannot create $LOGROOT"
LOCKFILE=$LOGROOT/.$label.lock
exec {lockfd}>"$LOCKFILE" || die "cannot create lock $LOCKFILE"
echo $$ >"$LOCKFILE"
if ! flock -n "$lockfd"; then
    die "another run with label '$label' is in progress ($LOCKFILE holds pid $(cat "$LOCKFILE" 2>/dev/null)); wait for it or pick another --label"
fi

LOGDIR=$LOGROOT/$label
[ -d "$LOGDIR" ] && rm -rf -- "$LOGDIR"
mkdir -p -- "$LOGDIR" || die "cannot create $LOGDIR"
mkdir -p -- "$TMPROOT/$label" || die "cannot create $TMPROOT/$label"
RESULTS=$LOGDIR/.results
: >"$RESULTS" || die "cannot write $RESULTS"

# The tests call `fuse-overlayfs` from PATH, so prove that a PATH lookup now
# resolves to the binary under test (this machine also has the distribution
# binary in /usr/sbin) and record it; the per-test PATH below is built the same
# way.
probe_dir=$TMPROOT/$label/_path
mkdir -p -- "$probe_dir" || die "cannot create $probe_dir"
ln -sfn -- "$bin" "$probe_dir/fuse-overlayfs"
path_resolves=$(PATH="$probe_dir:$PATH" command -v fuse-overlayfs)
rm -rf -- "$probe_dir"
[ "$path_resolves" = "$probe_dir/fuse-overlayfs" ] ||
    die "PATH does not resolve fuse-overlayfs to the binary under test: '$path_resolves'"

# subid_range FILE: "<start>:<count>" of our subordinate id range, empty when
# the file has no line for us.
subid_range() {
    awk -F: -v u="$(id -un)" '$1 == u { print $2 ":" $3; exit }' "$1" 2>/dev/null
}

# ns_map: the id mapping of the per-test namespace. As many inner uids as the
# subordinate id ranges allow are mapped (0 -> our uid, 1..N -> our subuids),
# because tests chown to uids such as 500 and 1000 (test-readonly,
# test-special-files); under a plain `unshare -r` they fail with EINVAL on an
# unmapped id even as namespace root.
ns_map=()
ns_unmapped=0
if [ "$ns" = 1 ] && [ "$(id -u)" != 0 ]; then
    su=$(subid_range /etc/subuid)
    sg=$(subid_range /etc/subgid)
    if [ -n "$su" ] && [ -n "$sg" ]; then
        us=${su%%:*}
        uc=${su##*:}
        gs=${sg%%:*}
        gc=${sg##*:}
        cnt=$((uc < gc ? uc : gc))
        if [ "$cnt" -ge 2 ]; then
            ns_map=(--map-users="0:$(id -u):1" --map-users="1:$us:$((cnt - 1))"
                --map-groups="0:$(id -g):1" --map-groups="1:$gs:$((cnt - 1))")
            unshare "${ns_map[@]}" -mp --fork true 2>/dev/null || ns_map=()
        fi
    fi
    if [ ${#ns_map[@]} -eq 0 ]; then
        ns_unmapped=1
    fi
fi

# xattr_probe DIR: does a filesystem under DIR hold a 60 KB user xattr? The
# tests store those, and bcachefs (the filesystem of <scratch> on this machine)
# cannot: measured, user.* of 100 bytes is stored, 4000 and 60000 bytes fail
# with ERANGE. In --ns mode a tmpfs is mounted over the per-test TMPDIR, so no
# fallback is needed there; otherwise the TMPDIR moves to tmpfs (/dev/shm) and
# <scratch>/parity-tmp/<label>/<test>/tmp is a symlink to it.
xattr_probe() {
    python3 - "$1" <<'PY' 2>/dev/null
import os, shutil, sys, tempfile
d = tempfile.mkdtemp(dir=sys.argv[1])
rc = 0
try:
    p = os.path.join(d, "probe")
    open(p, "w").close()
    os.setxattr(p, "user.parity", b"y" * 60000)
except OSError:
    rc = 1
finally:
    shutil.rmtree(d, ignore_errors=True)
sys.exit(rc)
PY
}

tmpfs_ok=0
if [ "$ns" = 1 ] && [ "$(id -u)" != 0 ]; then
    tmpfs_ok=1
elif xattr_probe "$TMPROOT"; then
    tmpfs_ok=1
fi
if [ "$tmpfs_ok" = 1 ]; then
    tmpdir_base=$TMPROOT/$label
else
    mkdir -p -- "$SHMROOT/$label" || die "cannot create $SHMROOT/$label"
    tmpdir_base=$SHMROOT/$label
fi

{
    echo "binary=$bin"
    echo "label=$label"
    echo "ns=$ns"
    echo "ns_unmapped=$ns_unmapped"
    [ ${#ns_map[@]} -gt 0 ] && echo "ns_map=${ns_map[*]}"
    echo "jobs=$jobs"
    echo "tests=$ntests"
    echo "user=$(id -un) uid=$(id -u)"
    echo "host=$(uname -n)"
    echo "kernel=$(uname -r)"
    echo "started=$(date -Is)"
    echo "worktree=$TESTS_DIR"
    echo "tmpdir_base=$tmpdir_base"
    echo "path_resolves=$path_resolves"
    echo "commit=$(git -C "$TESTS_DIR" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"
} >"$LOGDIR/meta.txt"

declare -A NR=()
if [ -r "$NEEDS_ROOT" ]; then
    while IFS= read -r line; do
        line=${line%%#*}
        line=${line//[[:space:]]/}
        [ -n "$line" ] && NR[$line]=1
    done <"$NEEDS_ROOT"
fi

# Tests that cannot run next to another test: they look for their own daemon in
# the process table with a pattern that also matches another test's daemon
# (see tests/parity/serial.txt). They run alone, after the others finish.
declare -A SERIAL=()
if [ -r "$SERIAL_LIST" ]; then
    while IFS= read -r line; do
        line=${line%%#*}
        line=${line//[[:space:]]/}
        [ -n "$line" ] && SERIAL[$line]=1
    done <"$SERIAL_LIST"
fi

# Tests that must run outside the --ns namespace: they build one of their own
# with "unshare --map-auto -rm", and subordinate ids cannot be mapped a second
# time from inside (tests/parity/no-ns.txt has the evidence).
declare -A NONSN=()
if [ -r "$NO_NS_LIST" ]; then
    while IFS= read -r line; do
        line=${line%%#*}
        line=${line//[[:space:]]/}
        [ -n "$line" ] && NONSN[$line]=1
    done <"$NO_NS_LIST"
fi

# run_test NAME: run one test in its own TMPDIR and log file, append the result
# line to $RESULTS. Runs as a background job of the scheduler below.
run_test() {
    # Close this run's label lock first, before anything is exec'd from this
    # worker: run_test runs as a background subshell, so without this the whole
    # test tree -- the test script and every daemon it starts -- inherits the
    # descriptor (see the note at the lock above). Measured 2026-12-11: with the
    # inherited descriptor a killed run left the daemon holding the lock and the
    # next run of the label refused to start.
    exec {lockfd}>&-
    local name=$1
    local tdir=$TMPROOT/$label/$name
    local tmpt
    local log=$LOGDIR/$name.log
    local t0 t1 ms rc st secs
    local -a wrap=()

    rm -rf -- "$tdir" "$tmpdir_base/$name"
    mkdir -p -- "$tdir/bin" "$tdir/cwd" || {
        printf 'FAIL %s 0.000\n' "$name" >>"$RESULTS"
        return
    }
    ln -sf -- "$bin" "$tdir/bin/fuse-overlayfs"

    if [ "$ns" = 1 ] && [ "$(id -u)" != 0 ] && [ -z "${NONSN[$name]:-}" ]; then
        if [ ${#ns_map[@]} -gt 0 ]; then
            wrap=(unshare "${ns_map[@]}" -mp --fork --propagation private)
        else
            wrap=(unshare -rmp --fork --propagation private)
        fi
    fi

    if [ "$tmpdir_base" = "$TMPROOT/$label" ] && [ "${#wrap[@]}" -eq 0 ]; then
        # This test runs without the namespace that would mount a tmpfs for it
        # (plain mode, or a test of no-ns.txt under --ns): its TMPDIR is the
        # tmpfs directory itself, and the parity-tmp path only links to it.
        tmpt=$SHMROOT/$label/$name
        mkdir -p -- "$tmpt"
        ln -sfn -- "$tmpt" "$tdir/tmp"
    elif [ "$tmpdir_base" = "$TMPROOT/$label" ]; then
        # real directory; the tmpfs is mounted over it inside the namespace
        tmpt=$tdir/tmp
        mkdir -p -- "$tmpt"
    else
        # the scratch filesystem cannot hold the tests' xattrs: TMPDIR is the
        # tmpfs directory itself, and the parity-tmp path only links to it
        tmpt=$tmpdir_base/$name
        mkdir -p -- "$tmpt"
        ln -sfn -- "$tmpt" "$tdir/tmp"
    fi

    t0=$(date +%s%3N)
    (
        cd -- "$tdir/cwd" || exit 111
        export PATH="$tdir/bin:$PATH"
        export FUSE_OVERLAYFS="$bin"
        export TMPDIR="$tmpt"
        export LC_ALL=C
        # Marker of this test, inherited by every process it starts, daemons
        # included, and readable in /proc/PID/environ while they live. A test
        # may mount under /tmp (test-stress does), so its own directories do not
        # name all of its leftovers; this does.
        export FUSE_OVERLAYFS_PARITY_TEST="$label/$name"
        # test-stress gives itself one worker per CPU (tests/test-stress.sh:8,
        # NPROC=${NPROC:-$(nproc)}). This machine has 88 threads shared by 20
        # agents; measured, the suite at NPROC=88 was still in section 5 of 25+,
        # 8 minutes in. The harness runs it with the test's own knob set to 8,
        # identically on the oracle and on C++.
        case $name in
        test-stress) export NPROC=${PARITY_STRESS_NPROC:-8} ;;
        esac
        # setsid: the test becomes the leader of its own session, so the whole
        # tree it forks can be signalled at once when it overruns the timeout.
        if [ "${#wrap[@]}" -gt 0 ]; then
            # New PID namespace: the test sees only its own processes, so a
            # daemon lookup in /proc cannot pick up another test's daemon, and
            # every daemon it leaves behind dies with the namespace.
            exec setsid "${wrap[@]}" bash -c '
                mount -t proc proc /proc || exit 111
                mount -t tmpfs -o mode=0755 tmpfs "$1" || exit 111
                exec bash "$2"
            ' _ "$tmpt" "$TESTS_DIR/$name.sh"
        fi
        exec setsid bash "$TESTS_DIR/$name.sh"
    ) >"$log" 2>&1 &
    tpid=$!

    # reap_test: kill everything this test started, however it ended, then
    # unmount what is left. A leftover daemon is not untidiness: the plain-mode
    # daemon matcher is loose by design (tests/parity/serial.txt), so a daemon
    # of an aborted run makes an unrelated test hang twelve minutes later --
    # measured 2026-12-11, a test-stress daemon mounted under /tmp (its mktemp
    # is not under our TMPDIR) survived an aborted run and test-max-upper then
    # polled it until its timeout.
    #
    # Three independent identities, because no single one covers everything:
    #   1. the session (setsid) -- covers everything that stayed in the group;
    #   2. FUSE_OVERLAYFS_PARITY_TEST in /proc/PID/environ -- covers a daemon
    #      that called setsid itself, wherever it mounted;
    #   3. the test's own directory and TMPDIR in the command line -- covers a
    #      daemon started before the marker existed.
    # Then any FUSE mount that no live process references is dead and goes too.
    reap_test() {
        local pat pid
        for pat in "$tdir" "$tmpt"; do
            pid=$(pgrep -f -- "$pat" 2>/dev/null)
            [ -n "$pid" ] && kill -TERM $pid 2>/dev/null
        done
        pid=$(grep -l --binary-files=text -F "FUSE_OVERLAYFS_PARITY_TEST=$label/$name" \
            /proc/[0-9]*/environ 2>/dev/null | sed -e 's#^/proc/##' -e 's#/environ$##')
        [ -n "$pid" ] && kill -TERM $pid 2>/dev/null
        sleep 0.3
        for pat in "$tdir" "$tmpt"; do
            pid=$(pgrep -f -- "$pat" 2>/dev/null)
            [ -n "$pid" ] && kill -KILL $pid 2>/dev/null
        done
        pid=$(grep -l --binary-files=text -F "FUSE_OVERLAYFS_PARITY_TEST=$label/$name" \
            /proc/[0-9]*/environ 2>/dev/null | sed -e 's#^/proc/##' -e 's#/environ$##')
        [ -n "$pid" ] && kill -KILL $pid 2>/dev/null
        # Mounts under either path (the fuse2fs images of test-mmap live in the
        # test's cwd, the overlay under its TMPDIR), plus any FUSE mount whose
        # daemon is gone -- nobody can use it and it would fool a matcher.
        for pat in "$tdir/" "$tmpt/"; do
            while read -r mp; do
                [ -n "$mp" ] || continue
                fusermount3 -u "$mp" 2>/dev/null || umount -l "$mp" 2>/dev/null || true
            done < <(awk -v p="$pat" '$2 ~ ("^" p) { print $2 }' /proc/mounts)
        done
        while read -r mp; do
            [ -n "$mp" ] || continue
            pgrep -f -- "$mp" >/dev/null 2>&1 && continue
            fusermount3 -u "$mp" 2>/dev/null || umount -l "$mp" 2>/dev/null || true
        done < <(awk '$3 ~ /^fuse/ { print $2 }' /proc/mounts)
    }

    # A test that never finishes cannot be judged: after TIMEOUT seconds kill
    # its session and everything it left, unmount what it mounted, and report
    # TIMEOUT, which is not a test failure.
    timed_out=0
    if [ "$timeout" -gt 0 ]; then
        deadline=$(( $(date +%s) + timeout ))
        while kill -0 "$tpid" 2>/dev/null; do
            if [ "$(date +%s)" -ge "$deadline" ]; then
                timed_out=1
                break
            fi
            sleep 0.2
        done
    fi
    if [ "$timed_out" = 1 ]; then
        kill -TERM -- "-$tpid" 2>/dev/null
        for _ in $(seq 10); do
            kill -0 "$tpid" 2>/dev/null || break
            sleep 0.2
        done
        kill -KILL -- "-$tpid" 2>/dev/null
        wait "$tpid" 2>/dev/null
        reap_test
        echo "parity: $name TIMEOUT after ${timeout}s, session $tpid killed, log $log" >>"$LOGDIR/timeouts.txt"
        rc=143
    else
        wait "$tpid"
        rc=$?
        # A test that failed may have left a daemon behind even though it did
        # not time out (its own cleanup was refused). Reap only then: a passing
        # test's daemons must not be touched, and the sweep would also see its
        # siblings' daemons in a parallel run.
        if [ "$rc" -ne 0 ]; then
            reap_test
        fi
    fi
    t1=$(date +%s%3N)
    ms=$((t1 - t0))

    if [ "$timed_out" = 1 ]; then
        st=TIMEOUT
    elif [ "$rc" -eq 0 ]; then
        st=PASS
    elif [ -n "${NR[$name]:-}" ]; then
        st=NEEDS-ROOT
    else
        st=FAIL
    fi
    secs=$(printf '%d.%03d' $((ms / 1000)) $((ms % 1000)))
    printf '%s %s %s\n' "$st" "$name" "$secs" >>"$RESULTS"
}

# print_lines: print the result lines appended since the last call.
printed=0
print_lines() {
    local st name secs
    while read -r st name secs; do
        printed=$((printed + 1))
        printf '%-10s %-42s %s\n' "$st" "$name" "$secs"
    done < <(tail -n +$((printed + 1)) "$RESULTS")
}

echo "parity: binary=$bin label=$label ns=$ns jobs=$jobs tests=$ntests timeout=${timeout}s"
echo "parity: logs=$LOGDIR tmpdir=$tmpdir_base"
for t in "${skipped_tests[@]}"; do
    printf '%-10s %-42s %s\n' SKIP "$t" "-"
done
[ "$nskipped" -gt 0 ] && echo "parity: $nskipped test(s) skipped on request"
[ "$tmpdir_base" = "$TMPROOT/$label" ] ||
    echo "parity: note: $TMPROOT cannot hold 60 KB user xattrs, TMPDIR is on tmpfs $tmpdir_base"

# run_set LIMIT TEST...: run these tests with at most LIMIT at a time.
run_set() {
    local limit=$1
    shift
    local -a q=("$@")
    local name i=0 n=${#q[@]} running=0
    while [ "$i" -lt "$n" ] || [ "$running" -gt 0 ]; do
        while [ "$i" -lt "$n" ] && [ "$running" -lt "$limit" ]; do
            name=${q[i]}
            [ -n "${SERIAL[$name]:-}" ] &&
                echo "parity: $name runs alone (serial, see $SERIAL_LIST)"
            run_test "$name" &
            i=$((i + 1))
            running=$((running + 1))
        done
        if [ "$running" -gt 0 ]; then
            wait -n
            running=$((running - 1))
            print_lines
        fi
    done
    wait
}

# Serial tests run after the others, one at a time, so that they never keep
# the parallel queue waiting.
normal=()
serial_tests=()
for t in "${tests[@]}"; do
    if [ -n "${SERIAL[$t]:-}" ]; then
        serial_tests+=("$t")
    else
        normal+=("$t")
    fi
done
[ ${#normal[@]} -gt 0 ] && run_set "$jobs" "${normal[@]}"
[ ${#serial_tests[@]} -gt 0 ] && run_set 1 "${serial_tests[@]}"
# A result line may have been appended after the last print_lines call only if
# a job finished between the last wait -n and here; tail catches it.
print_lines
echo "result-lines=$printed expected=$ntests"

# A test whose own cleanup was refused (e.g. test-mmap's `umount ext1`: the
# daemon it just unmounted still held the fuse2fs mount open) leaves a mount
# behind. Unmount what this run left under its own paths only.
leftover=0
while read -r mp; do
    [ -n "$mp" ] || continue
    leftover=$((leftover + 1))
    echo "note: unmounting leftover mount $mp"
    fusermount3 -u "$mp" 2>/dev/null || umount -l "$mp" 2>/dev/null || true
done < <(awk -v p="$TMPROOT/$label/" '$2 ~ ("^" p) { print $2 }' /proc/mounts)
[ "$leftover" -gt 0 ] && echo "note: $leftover leftover mounts were unmounted (see logs)"


total=0
passed=0
failed=0
needsroot=0
timedout=0
declare -a failed_names=()
declare -a timeout_names=()
while read -r st name secs; do
    total=$((total + 1))
    case $st in
    PASS)
        passed=$((passed + 1))
        if [ -n "${NR[$name]:-}" ]; then
            echo "note: $name is listed in $NEEDS_ROOT but passed; prune the list"
        fi
        ;;
    FAIL)
        failed=$((failed + 1))
        failed_names+=("$name")
        ;;
    NEEDS-ROOT) needsroot=$((needsroot + 1)) ;;
    TIMEOUT)
        timedout=$((timedout + 1))
        timeout_names+=("$name")
        ;;
    *) echo "note: unexpected status '$st' for $name" ;;
    esac
done <"$RESULTS"

echo "total=$total passed=$passed failed=$failed needs_root=$needsroot timeout=$timedout skipped=$nskipped"
for name in "${failed_names[@]}"; do
    echo "fail: $name log=$LOGDIR/$name.log"
done
for name in "${timeout_names[@]}"; do
    echo "timeout: $name after ${timeout}s log=$LOGDIR/$name.log"
done
echo "ended=$(date -Is)" >>"$LOGDIR/meta.txt"

[ "$total" -eq "$ntests" ] || die "internal: $total result lines for $ntests tests"
[ "$failed" -eq 0 ] && [ "$timedout" -eq 0 ] && exit 0
exit 1
