#!/bin/bash
# Whiteouts on an upper layer whose filesystem refuses
# renameat2(RENAME_WHITEOUT): delete, rmdir and rename through the mount.
#
# The defect this pins down: hide_node() (src/overlay/dir.cpp) first renames
# the file into the workdir with RENAME_NOREPLACE|RENAME_WHITEOUT, the atomic
# form.  When that is refused (an overlayfs upper answers EINVAL for every
# RENAME_WHITEOUT combination; measured 2026-12-12 in a user namespace, for a
# file and for a directory source, with and without RENAME_NOREPLACE), the
# fallback created the whiteout BEFORE freeing the name -- and a char-device
# whiteout lives at the file's own name, so mknodat answered EEXIST and the
# deletion failed with EEXIST through the mount.  The Rust original has the
# same order, so this test also fails on the oracle; the fix keeps the
# whiteout first and uses the .wh.<name> form, which occupies another name.
#
# The upper and work directories must live on a filesystem that answers EINVAL
# for RENAME_WHITEOUT, and mounting an overlayfs needs CAP_SYS_ADMIN: this test
# builds a user and mount namespace of its own ("unshare -rm", one id: nothing
# here needs a subordinate id range, so it also works nested in the --ns
# namespace of run-parity.sh, measured 2026-12-12) and runs unprivileged in
# both parity modes and as root in CI.

set -xeuo pipefail

if [ -z "${IN_NS:-}" ]; then
    IN_NS=1 exec unshare -rm bash "$0"
fi

BIN=$(command -v fuse-overlayfs)
T=$(mktemp -d "${TMPDIR:-/dev/shm}/test-whiteout.XXXXXX")
DPID=

cleanup() {
    cd /
    umount "$T/mnt" 2>/dev/null || true
    if [ -n "$DPID" ]; then
        kill "$DPID" 2>/dev/null || true
        wait "$DPID" 2>/dev/null || true
        DPID=
    fi
    umount "$T/ovl/root" 2>/dev/null || true
    rm -rf "$T"
}
trap cleanup EXIT
cd "$T"

fail() {
    echo "FAIL $*"
    [ -f "$T/daemon.log" ] && tail -20 "$T/daemon.log"
    exit 1
}

# The filesystem the daemon's upper and work directories will sit on: an
# overlayfs, which refuses RENAME_WHITEOUT.  Its own upper is a plain
# directory of $T (a tmpfs under the parity harness).
mkdir -p "$T/ovl/lower" "$T/ovl/up" "$T/ovl/wd" "$T/ovl/root" "$T/lower" "$T/mnt"
mount -t overlay overlay -o "lowerdir=$T/ovl/lower,upperdir=$T/ovl/up,workdir=$T/ovl/wd" \
    "$T/ovl/root"
fstype=$(findmnt -n -o FSTYPE -T "$T/ovl/root")
[ "$fstype" = overlay ] || fail "upper filesystem is $fstype, the test needs overlayfs"

# The premise: this filesystem refuses RENAME_WHITEOUT (EINVAL).  Without it the
# daemon takes its atomic path and none of the assertions below can fail, so
# the test would pass without testing anything.
mkdir "$T/ovl/root/probe"
python3 - "$T/ovl/root/probe" <<'PY' || fail "the upper filesystem accepts RENAME_WHITEOUT: nothing to test"
import ctypes, errno, os, sys
libc = ctypes.CDLL(None, use_errno=True)
d = sys.argv[1]
src, dst = os.path.join(d, "src"), os.path.join(d, "dst")
open(src, "w").close()
ctypes.set_errno(0)
r = libc.renameat2(-100, src.encode(), -100, dst.encode(), 4)  # 4 = RENAME_WHITEOUT
e = ctypes.get_errno()
print("premise: renameat2(RENAME_WHITEOUT) in an upper directory ->", r, os.strerror(e) if r else "ok")
sys.exit(0 if r < 0 and e == errno.EINVAL else 1)
PY
rm -rf "$T/ovl/root/probe"

# The daemon's upper and work directories, created on that overlayfs.
mkdir -p "$T/ovl/root/upper" "$T/ovl/root/work"

# mnt [VAR=VALUE...]: mount the daemon, its log appended to $T/daemon.log.
mnt() {
    env "$@" "$BIN" -f -o "lowerdir=$T/lower,upperdir=$T/ovl/root/upper,workdir=$T/ovl/root/work" \
        "$T/mnt" >>"$T/daemon.log" 2>&1 &
    DPID=$!
    for _ in $(seq 200); do
        mountpoint -q "$T/mnt" && return 0
        kill -0 "$DPID" 2>/dev/null || fail "the daemon exited before mounting"
        sleep 0.02
    done
    fail "the mount did not appear"
}

umnt() {
    umount "$T/mnt" || fail "unmount refused"
    wait "$DPID" || true
    DPID=
}

# entries DIR: the names in DIR, one per line, sorted.
entries() { find "$1" -mindepth 1 -maxdepth 1 -printf '%f\n' | sort; }

# whiteout_at UPPER NAME: NAME is whiteed out in the daemon's upper directory
# in one of the two forms this daemon writes -- a 0,0 char device at the name,
# or a .wh.<name> file beside it.
whiteout_at() {
    local upper=$1 name=$2
    if [ -c "$upper/$name" ]; then
        [ "$(stat -c '%t:%T' "$upper/$name")" = "0:0" ] ||
            fail "upper/$name is a char device that is not 0:0"
        return 0
    fi
    [ ! -e "$upper/$name" ] || fail "upper/$name is still a plain entry"
    [ -f "$upper/.wh.$name" ] || fail "no whiteout for $name in the upper layer"
}

# ---------------------------------------------------------------- lower content
# Written before the first mount: the daemon caches merged directories and
# never sees entries put into the lower layer behind its back.
echo lower-only > "$T/lower/del-lower"
echo to-be-renamed > "$T/lower/ren-src"
echo to-be-replaced > "$T/lower/ren-dst"
echo lower-side > "$T/lower/exch-lower"
echo still readable > "$T/lower/open-target"
mkdir -p "$T/lower/d"
echo inner > "$T/lower/d/inner"
echo sibling > "$T/lower/d/sibling"
mkdir -p "$T/lower/opq"
echo from-lower > "$T/lower/opq/from-lower"

# ========================================
# 1. The defect: delete through the mount
# ========================================
echo "=== 1. delete a lower-only file, an upper file, a file in a lower dir ==="
mnt
rm "$T/mnt/del-lower" || fail "rm of a lower-only file"
[ ! -e "$T/mnt/del-lower" ] || fail "del-lower is still visible after rm"
whiteout_at "$T/ovl/root/upper" del-lower

echo new > "$T/mnt/del-upper"
rm "$T/mnt/del-upper" || fail "rm of an upper file"
[ ! -e "$T/mnt/del-upper" ] || fail "del-upper is still visible after rm"
whiteout_at "$T/ovl/root/upper" del-upper

rm "$T/mnt/d/inner" || fail "rm of a file inside a lower directory"
[ ! -e "$T/mnt/d/inner" ] || fail "d/inner is still visible after rm"
rm "$T/mnt/d/sibling" || fail "rm of the second file inside a lower directory"

# A deleted file that is still open keeps its data and its name disappears:
# hide_node moves it into the workdir instead of unlinking it, and OvlNode's
# destructor removes it there once the last reference is gone.
python3 - "$T/mnt/open-target" <<'PY' || fail "a deleted but open file lost its data"
import os, sys
p = sys.argv[1]
fd = os.open(p, os.O_RDONLY)
os.unlink(p)
data = os.pread(fd, 64, 0)
os.close(fd)
assert data == b"still readable\n", data
assert not os.path.exists(p), "the name survived the unlink"
PY

# ========================================
# 2. rmdir of a lower directory
# ========================================
echo "=== 2. rmdir a lower directory ==="
rmdir "$T/mnt/d" || fail "rmdir of a lower directory"
[ ! -e "$T/mnt/d" ] || fail "d is still visible after rmdir"
whiteout_at "$T/ovl/root/upper" d

# ========================================
# 2b. The other marker of this class: mkdir over a whiteed-out lower directory
#     must make the new directory opaque (set_fd_opaque), or the lower
#     directory's entries show through it.
# ========================================
echo "=== 2b. mkdir over a whiteed-out lower directory is opaque ==="
rm "$T/mnt/opq/from-lower" || fail "rm of the file inside the lower directory opq"
rmdir "$T/mnt/opq" || fail "rmdir of the lower directory opq"
mkdir "$T/mnt/opq" || fail "mkdir over the whiteout of opq"
[ -z "$(entries "$T/mnt/opq")" ] || fail "the new opq shows $(entries "$T/mnt/opq") from the lower layer"
[ -f "$T/ovl/root/upper/opq/.wh..wh..opq" ] ||
    [ -n "$(getfattr -n user.overlay.opaque "$T/ovl/root/upper/opq" 2>/dev/null)" ] ||
    [ -n "$(getfattr -n trusted.overlay.opaque "$T/ovl/root/upper/opq" 2>/dev/null)" ] ||
    fail "the new opq carries no opaque marker"
rmdir "$T/mnt/opq" || fail "rmdir of the re-created opq"

# ========================================
# 3. rename away from a lower name, and rename over a lower name
# ========================================
echo "=== 3. rename away and rename over ==="
mv "$T/mnt/ren-src" "$T/mnt/ren-src-new" || fail "rename of a lower file"
[ ! -e "$T/mnt/ren-src" ] || fail "the rename source is still visible"
grep -q to-be-renamed "$T/mnt/ren-src-new" || fail "the renamed file lost its content"
whiteout_at "$T/ovl/root/upper" ren-src

mv "$T/mnt/ren-src-new" "$T/mnt/ren-dst" || fail "rename over a lower file"
[ ! -e "$T/mnt/ren-src-new" ] || fail "the second rename source is still visible"
grep -q to-be-renamed "$T/mnt/ren-dst" || fail "the destination does not hold the source content"
# ren-src-new never existed in the lower layer: it is the upper name the
# first rename produced.  A whiteout is not needed to hide anything there.
# The daemon writes one while the in-memory node still remembers its lower
# origin (last_layer_idx > 0, the src_last_layer rule shared with the Rust
# oracle); a directory reload between the two renames resets last_layer_idx
# to 0 and then it writes none (measured: Debian 13 kernel 6.12 reloads,
# host 7.2 did not, same binary).  Either form is accepted; what must hold is
# that the name is gone and stays gone across the remount (step 5).
[ ! -e "$T/mnt/ren-src-new" ] || fail "ren-src-new is visible through the mount"
if [ -e "$T/ovl/root/upper/ren-src-new" ] || [ -e "$T/ovl/root/upper/.wh.ren-src-new" ]; then
    whiteout_at "$T/ovl/root/upper" ren-src-new
fi

# ========================================
# 4. RENAME_EXCHANGE: nothing is hidden, no whiteout may appear
# ========================================
echo "=== 4. RENAME_EXCHANGE ==="
echo upper-side > "$T/mnt/exch-upper"
python3 - "$T/mnt/exch-lower" "$T/mnt/exch-upper" <<'PY' || fail "RENAME_EXCHANGE through the mount"
import ctypes, errno, os, sys
libc = ctypes.CDLL(None, use_errno=True)
r = libc.renameat2(-100, sys.argv[1].encode(), -100, sys.argv[2].encode(), 2)  # 2 = RENAME_EXCHANGE
if r < 0:
    e = ctypes.get_errno()
    print("renameat2(RENAME_EXCHANGE):", os.strerror(e))
    sys.exit(1)
PY
grep -q upper-side "$T/mnt/exch-lower" || fail "the exchange did not swap the contents"
grep -q lower-side "$T/mnt/exch-upper" || fail "the exchange did not swap the contents"
[ ! -e "$T/ovl/root/upper/.wh.exch-lower" ] || fail "the exchange created a whiteout for exch-lower"
[ ! -e "$T/ovl/root/upper/.wh.exch-upper" ] || fail "the exchange created a whiteout for exch-upper"

# ========================================
# 5. The whiteouts are read back after a remount
# ========================================
echo "=== 5. everything above survives a remount ==="
umnt
mnt
for gone in del-lower del-upper d ren-src ren-src-new; do
    [ ! -e "$T/mnt/$gone" ] || fail "$gone reappeared after the remount"
done
grep -q to-be-renamed "$T/mnt/ren-dst" || fail "ren-dst lost its content across the remount"
grep -q upper-side "$T/mnt/exch-lower" || fail "exch-lower lost its content across the remount"
[ "$(entries "$T/mnt" | tr '\n' ' ')" = "exch-lower exch-upper ren-dst " ] ||
    fail "the merged directory is $(entries "$T/mnt" | tr '\n' ' '), expected exch-lower exch-upper ren-dst"

# ========================================
# 6. A deleted name can be created again (its whiteout is removed first)
# ========================================
echo "=== 6. create over a whiteout ==="
echo reborn > "$T/mnt/del-lower" || fail "create over the whiteout of del-lower"
grep -q reborn "$T/mnt/del-lower" || fail "the re-created file does not hold the new content"
umnt
mnt
grep -q reborn "$T/mnt/del-lower" || fail "the re-created file does not survive a remount"
umnt

# ========================================
# 7. Crash safety: the whiteout precedes the rename into the workdir
# ========================================
# An interrupted fallback must never uncover the lower entry, so the whiteout
# has to exist before the file leaves its name.  The syscalls are the only
# place that order is observable: the .wh. file is opened before the renameat2
# that moves the file into the workdir.
echo "=== 7. whiteout before the file leaves its name ==="
if command -v strace >/dev/null 2>&1; then
    echo order-target > "$T/lower/order-target"
    strace -f -qq -o "$T/order.log" -e trace=openat,openat2,mknodat,renameat2 \
        "$BIN" -f -o "lowerdir=$T/lower,upperdir=$T/ovl/root/upper,workdir=$T/ovl/root/work" \
        "$T/mnt" >>"$T/daemon.log" 2>&1 &
    DPID=$!
    for _ in $(seq 200); do
        mountpoint -q "$T/mnt" && break
        kill -0 "$DPID" 2>/dev/null || fail "the traced daemon exited before mounting"
        sleep 0.02
    done
    mountpoint -q "$T/mnt" || fail "the traced mount did not appear"
    rm "$T/mnt/order-target" || fail "rm under strace"
    umnt
    wh_line=$(awk '/\.wh\.order-target/ {print NR; exit}' "$T/order.log")
    mv_line=$(awk '/renameat2\(.*"order-target".*\) = 0/ {print NR; exit}' "$T/order.log")
    [ -n "$wh_line" ] || fail "no .wh.order-target in the syscall trace"
    [ -n "$mv_line" ] || fail "no successful renameat2 of order-target in the syscall trace"
    [ "$wh_line" -lt "$mv_line" ] ||
        fail "the file left its name at trace line $mv_line, before its whiteout at line $wh_line"
else
    echo "strace not found, skipping the order check"
fi

# ========================================
# 8. The unprivileged form: no char-device whiteout at all
# ========================================
# FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT=1 turns can_mknod off for the whole
# mount, the arm every caller without CAP_MKNOD takes.
echo "=== 8. FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT=1 ==="
echo nopriv > "$T/lower/nopriv"
mnt FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT=1
rm "$T/mnt/nopriv" || fail "rm with char-device whiteouts disabled"
[ ! -e "$T/mnt/nopriv" ] || fail "nopriv is still visible after rm"
whiteout_at "$T/ovl/root/upper" nopriv
umnt

echo "PASS all assertions"
