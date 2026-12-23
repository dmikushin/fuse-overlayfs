#!/bin/bash
# -o max_upper_bytes=N: growth of the upper beyond N fails with ENOSPC; the
# mount stays usable (deleting files makes writes work again); copy-up,
# sparse files, hard links, rename, truncate, trash= and protect= keep
# working; an upper already above N is mounted and left intact; no option
# means no limit.  Runs unprivileged (fusermount3).

set -euo pipefail

# Twice: with the daemon in the foreground (-f) and daemonized (no -f, as
# every real caller mounts; the log then goes to FUSE_OVERLAYFS_DEBUG_LOG).
if [ -z "${MAXUP_MODE:-}" ]; then
    for m in ${MAXUP_MODES:-foreground daemonized}; do
        echo "== mode $m"
        MAXUP_MODE=$m bash "$0" "$@" || exit 1
    done
    exit 0
fi

BIN=${FUSE_OVERLAYFS:-fuse-overlayfs}
TESTDIR=$(mktemp -d "${TMPDIR:-/tmp}/test-max-upper.XXXXXX")
cleanup() {
    cd /
    fusermount3 -u "$TESTDIR/merged" 2>/dev/null || true
    rm -rf "$TESTDIR"
}
trap cleanup EXIT
cd "$TESTDIR"

MiB=$((1024 * 1024))
fresh() {
    rm -rf lower upper workdir merged trash upper.quota upper.quota.tmp
    mkdir -p lower upper workdir merged trash
}
# The daemon's own process is waited for at unmount: a remount right after
# fusermount3 -u was observed to vanish (the old daemon still exiting), so
# each mount's daemon has exited before the next one.
DPID=
# The daemon is identified by the option string naming this run's own
# directory ($TESTDIR is a fresh mktemp): the daemonized daemon chdirs to /,
# so the cwd cannot tell two test-max-upper runs apart, and the old match on
# the relative " merged " + "lowerdir=lower" found ANY such daemon on the
# machine (two agents in parallel: one test then polled the other's pid until
# TIMEOUT 240 s, task #12).  mnt passes the paths absolute for that reason.
daemon_pid() {
    local p a
    for p in /proc/[0-9]*; do
        a=$(tr '\0' ' ' 2>/dev/null < "$p/cmdline") || continue
        case "$a" in *fuse-overlayfs*"lowerdir=$TESTDIR/lower,"*"$TESTDIR/merged"*)
            case "${a%% *}" in *fuse-overlayfs) echo "${p#/proc/}"; return;; esac;;
        esac
    done
}
mnt() {
    if [ "$MAXUP_MODE" = daemonized ]; then
        FUSE_OVERLAYFS_DEBUG_LOG=$TESTDIR/daemon.err "$BIN" -o "lowerdir=$TESTDIR/lower,upperdir=$TESTDIR/upper,workdir=$TESTDIR/workdir${1:+,$1}" "$TESTDIR/merged" || return 1
        for _ in $(seq 100); do grep -q " $TESTDIR/merged " /proc/mounts && break; sleep 0.05; done
        grep -q " $TESTDIR/merged " /proc/mounts || { echo "FAIL mount did not appear"; exit 1; }
        DPID=$(daemon_pid); [ -n "$DPID" ] || { echo "FAIL no daemon process"; exit 1; }
        return 0
    fi
    "$BIN" -f -o "lowerdir=$TESTDIR/lower,upperdir=$TESTDIR/upper,workdir=$TESTDIR/workdir${1:+,$1}" "$TESTDIR/merged" & DPID=$!
    for _ in $(seq 100); do
        grep -q " $TESTDIR/merged " /proc/mounts && return 0
        kill -0 "$DPID" 2>/dev/null || { wait "$DPID"; return 1; }
        sleep 0.05
    done
    echo "FAIL mount did not appear"; exit 1
}
umnt() {
    fusermount3 -u merged
    if [ "$MAXUP_MODE" = daemonized ]; then
        while kill -0 "$DPID" 2>/dev/null; do sleep 0.02; done
    else
        wait "$DPID"
    fi
}
# write N MiB to merged/$1; prints ok or the error
wr() { if dd if=/dev/zero of="merged/$1" bs=1M count="$2" conv=fsync status=none 2>err; then echo ok; else cat err; fi; }
expect_enospc() { case "$1" in *"No space left"*) ;; *) echo "FAIL $2: expected ENOSPC, got: $1"; exit 1;; esac; }
expect_ok() { [ "$1" = ok ] || { echo "FAIL $2: $1"; exit 1; }; }
pass=0
ok() { echo "PASS $1"; pass=$((pass + 1)); }

# 1. cap reached -> ENOSPC; delete -> writes work again
fresh; mnt "max_upper_bytes=$((4 * MiB))"
expect_ok "$(wr a 3)" "write below cap"
expect_enospc "$(wr b 2)" "write beyond cap"
grep -q '"refused_bytes": [1-9][0-9]*, .*"cap_bytes": 4194304}' upper.quota || { echo "FAIL upper.quota: $(cat upper.quota 2>&1)"; exit 1; }
rm merged/a
expect_ok "$(wr c 3)" "write after delete"
ok cap_enospc_then_usable
umnt

# 1b. reopening an upper file: its writes are metered too (a FUSE passthrough
# fd would write the upper without reaching the daemon)
fresh; mnt "max_upper_bytes=$((4 * MiB))"
echo x > merged/p
r=$( (dd if=/dev/zero of=merged/p bs=1M count=6 oflag=append conv=notrunc,fsync status=none) 2>&1 || true); expect_enospc "$r" "append to reopened upper file"
ok reopened_upper_file_metered
umnt

# 2. no option (and =0) -> no limit
for opt in "" "max_upper_bytes=0"; do
    fresh; mnt "$opt"
    expect_ok "$(wr big 16)" "unbounded '$opt'"
    umnt
done
ok no_option_unbounded

# 3. copy-up of a lower file is charged; refused copy-up leaves lower intact
fresh; dd if=/dev/urandom of=lower/l bs=1M count=3 status=none
sum=$(md5sum < lower/l)
mnt "max_upper_bytes=$((2 * MiB))"
r=$( (echo x >> merged/l) 2>&1 || true); expect_enospc "$r" "copy-up beyond cap"
[ "$(md5sum < merged/l)" = "$sum" ] || { echo "FAIL copy-up changed content"; exit 1; }
[ ! -e upper/l ] || { echo "FAIL refused copy-up left upper/l"; exit 1; }
ls workdir/work 2>/dev/null | grep -q . && { echo "FAIL refused copy-up left workdir file"; exit 1; }
umnt
mnt "max_upper_bytes=$((8 * MiB))"
echo x >> merged/l
[ "$(stat -c %s merged/l)" = $((3 * MiB + 2)) ]
ok copyup_charged
umnt

# 4. sparse file: holes are charged as data (a shared-mmap store into a hole
# reaches the daemon only at writeback, where a refusal would lose it with
# no error), so the size is refused at ftruncate; inside the size nothing
# more is charged.
fresh; mnt "max_upper_bytes=$((2 * MiB))"
r=$(truncate -s $((100 * MiB)) merged/sparse 2>&1 && echo ok || true); expect_enospc "$r" "truncate beyond cap"
truncate -s $((1 * MiB)) merged/sparse
r=$(dd if=/dev/zero of=merged/sparse bs=64K count=1 seek=8 conv=notrunc,fsync status=none 2>&1 && echo ok); expect_ok "$r" "write in hole"
r=$( (dd if=/dev/zero of=merged/sparse bs=1M count=2 seek=1 conv=notrunc,fsync status=none) 2>&1 || true); expect_enospc "$r" "extend beyond cap"
truncate -s 0 merged/sparse
expect_ok "$(wr after 1)" "write after truncate"
ok sparse_and_truncate
umnt

# 5. hard links, rename, in-place overwrite at the cap
fresh; mnt "max_upper_bytes=$((2 * MiB + 64 * 1024))"
expect_ok "$(wr f 2)" "fill"
expect_enospc "$(wr g 1)" "full"
ln merged/f merged/f2; mv merged/f2 merged/f3; mv merged/f3 merged/f4
r=$(dd if=/dev/urandom of=merged/f bs=4k count=1 conv=notrunc,fsync status=none 2>&1 && echo ok); expect_ok "$r" "overwrite in place at cap"
cmp merged/f merged/f4
rm merged/f; expect_enospc "$(wr g 1)" "hard link keeps space"
rm merged/f4; expect_ok "$(wr g 1)" "last link freed"
ok links_rename_overwrite
umnt

# 6. trash= and protect= with the cap
fresh; mkdir lower/.git; echo ref > lower/.git/HEAD
mnt "max_upper_bytes=$((2 * MiB)),trash=$TESTDIR/trash,protect=.git"
expect_ok "$(wr t 1)" "write"
rm merged/t
ls -R trash | grep -q '^t$' || { echo "FAIL trash entry missing"; ls -R trash; exit 1; }
r=$( (rm -rf merged/.git) 2>&1 || true); case "$r" in *"not permitted"*) ;; *) echo "FAIL protect: $r"; exit 1;; esac
ok trash_and_protect
umnt

# 7. an upper already above the cap is mounted and left intact
fresh; dd if=/dev/zero of=upper/old bs=1M count=3 status=none
mnt "max_upper_bytes=$((1 * MiB + 64 * 1024))"
[ "$(stat -c %s merged/old)" = $((3 * MiB)) ]
expect_enospc "$(wr new 1)" "oversize upper"
[ -f upper/old ]
rm merged/old
expect_ok "$(wr new 1)" "write after shrink"
ok oversize_upper_kept
umnt

# 8. option parsing: invalid value and unknown option fail the mount
fresh
if mnt "max_upper_bytes=abc" 2>/dev/null; then echo "FAIL invalid value accepted"; exit 1; fi
if mnt "max_upper_byte=5" 2>/dev/null; then echo "FAIL unknown option accepted"; exit 1; fi
ok option_parsing

alloc() { du -s --block-size=1 "$@" 2>/dev/null | awk '{s+=$1} END{print s+0}'; }

# 9. parallel fallocate: each call reserves before it runs, so concurrent
# calls cannot all pass the same check (review U-1: 16 x 200 MiB at a 256 MiB
# cap left 800 MiB)
fresh; mnt "max_upper_bytes=$((64 * MiB))"
pids=; for i in $(seq 16); do fallocate -l $((16 * MiB)) merged/c$i 2>/dev/null & pids+=" $!"; done
for p in $pids; do wait $p || true; done
a=$(alloc upper); [ "$a" -le $((64 * MiB)) ] || { echo "FAIL parallel fallocate: upper $a > cap"; exit 1; }
ok parallel_fallocate_bounded
umnt

# 10. the trash is not counted (it has its own bound, trash_max): a removed
# file is kept in the trash and its bytes are free for new writes at once
fresh; mnt "max_upper_bytes=$((8 * MiB)),trash=$TESTDIR/trash,trash_max=$((1024 * MiB))" 2>daemon.err
expect_ok "$(wr f1 6)" "write below cap"
rm merged/f1
ls -R trash | grep -q '^f1$' || { echo "FAIL trash entry missing"; exit 1; }
expect_ok "$(wr f2 6)" "write after rm with the trash holding f1"
expect_enospc "$(wr f3 6)" "the cap still holds for the upper"
grep -q 'max_upper_bytes: refused .* cap 8388608' daemon.err || { echo "FAIL ENOSPC does not name the numbers"; cat daemon.err; exit 1; }
a=$(alloc upper); [ "$a" -le $((8 * MiB)) ] || { echo "FAIL upper $a > cap"; exit 1; }
ok trash_not_counted
umnt

# 11. metadata: inodes (a fixed cost each), symlink targets and xattr bytes
# are reserved before they are made (review U-1: 20000 symlinks + 20000 dirs
# took 78 MiB, 2000 x 60 KB xattrs were accepted under a 1 MiB cap). Each kind
# on a fresh mount: deleting leaves whiteouts, which cost an inode each.
#
# The xattr kind cannot assume either the value size or the number of values
# per inode: those are the UPPER filesystem's limits, not the daemon's.  ext4
# without ea_inode refuses a 60000-byte value itself with ENOSPC (measured on
# a fresh mkfs.ext4 image: 60000 -> ENOSPC, 3000 -> ok) and holds only a few
# such values per inode, so the arm writes the largest value the upper accepts
# (probed, below) into a file of its own, one per iteration.
until_full() {
    python3 - "$TESTDIR/merged" "$1" "${2:-0}" <<'PY'
import os, sys, errno
m, kind, size = sys.argv[1], sys.argv[2], int(sys.argv[3])
def xattr(i):
    p = f'{m}/x{i}'
    open(p, 'w').close()
    os.setxattr(p, 'user.v', b'y' * size)
make = {'symlink': lambda i: os.symlink('x' * 4000, f'{m}/s{i}'),
        'mkdir': lambda i: os.mkdir(f'{m}/d{i}'),
        'xattr': xattr}[kind]
for i in range(100000):
    try:
        make(i)
    except OSError as e:
        assert e.errno == errno.ENOSPC, e
        print(i)
        break
PY
}
# xattr_max: the largest user.* value the UPPER filesystem itself accepts,
# measured on the upper directory before anything is mounted.  0 = none.
xattr_max() {
    python3 - "$TESTDIR/upper" <<'PY'
import os, sys
p = os.path.join(sys.argv[1], '.xattr-probe')
open(p, 'w').close()
ok = 0
for n in (65536, 60000, 16384, 8192, 4096, 3000, 1024):
    try:
        os.setxattr(p, 'user.probe', b'y' * n)
        ok = n
        break
    except OSError:
        pass
os.unlink(p)
print(ok)
PY
}

n_mkdir=
for kind in symlink:300 mkdir:1100; do
    fresh; mnt "max_upper_bytes=$((1 * MiB))"
    n=$(until_full "${kind%%:*}")
    echo "${kind%%:*} made=$n (limit ${kind#*:})"
    [ -n "$n" ] && [ "$n" -gt 0 ] && [ "$n" -lt "${kind#*:}" ] || { echo "FAIL ${kind%%:*} not metered: made=$n"; exit 1; }
    if [ "${kind%%:*}" = mkdir ]; then
        n_mkdir=$n
    fi
    umnt
done

# The per-inode cost the mkdir arm just measured; the xattr arm must fit
# noticeably fewer files than that, by the value size, or the values are not
# being charged (only the inodes are).
size=$(xattr_max)
[ -n "$size" ] && [ "$size" -ge 1024 ] ||
    { echo "FAIL xattr: the upper filesystem accepts no user xattr of at least 1024 bytes (largest $size)"; exit 1; }
fresh; mnt "max_upper_bytes=$((1 * MiB))"
n=$(until_full xattr "$size")
per_inode=$((MiB / n_mkdir))
expect=$((MiB / (per_inode + size)))
limit=$((3 * expect / 2))
echo "xattr made=$n (value $size bytes, per-inode cost ~$per_inode, expected ~$expect, limit $limit, inode-only $n_mkdir)"
[ -n "$n" ] && [ "$n" -gt 0 ] && [ "$n" -le "$limit" ] && [ "$n" -lt "$n_mkdir" ] ||
    { echo "FAIL xattr bytes not metered: made=$n, expected <= $limit (inode-only would fit $n_mkdir)"; exit 1; }
umnt
ok metadata_metered

echo "ALL $pass PASSED"
