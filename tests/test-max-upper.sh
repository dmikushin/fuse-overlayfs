#!/bin/bash
# -o max_upper_bytes=N: growth of the upper beyond N fails with ENOSPC; the
# mount stays usable (deleting files makes writes work again); copy-up,
# sparse files, hard links, rename, truncate, trash= and protect= keep
# working; an upper already above N is mounted and left intact; no option
# means no limit.  Runs unprivileged (fusermount3).

set -euo pipefail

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
    rm -rf lower upper workdir merged trash
    mkdir -p lower upper workdir merged trash
}
# Foreground daemon, waited for at unmount: a remount right after a
# daemonized mount's fusermount3 -u was observed to vanish (the old daemon
# still exiting), so each mount's own process is reaped before the next one.
DPID=
mnt() {
    "$BIN" -f -o "lowerdir=lower,upperdir=upper,workdir=workdir${1:+,$1}" merged & DPID=$!
    for _ in $(seq 100); do
        grep -q " $TESTDIR/merged " /proc/mounts && return 0
        kill -0 "$DPID" 2>/dev/null || { wait "$DPID"; return 1; }
        sleep 0.05
    done
    echo "FAIL mount did not appear"; exit 1
}
umnt() { fusermount3 -u merged; wait "$DPID"; }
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

# 4. sparse file: size beyond cap without allocation is fine; filling it is not
fresh; mnt "max_upper_bytes=$((2 * MiB))"
truncate -s $((100 * MiB)) merged/sparse
r=$(dd if=/dev/zero of=merged/sparse bs=1M count=1 seek=50 conv=notrunc status=none 2>&1 && echo ok); expect_ok "$r" "write 1 MiB in hole"
r=$( (dd if=/dev/zero of=merged/sparse bs=1M count=2 seek=10 conv=notrunc,fsync status=none) 2>&1 || true); expect_enospc "$r" "fill hole beyond cap"
truncate -s 0 merged/sparse
expect_ok "$(wr after 1)" "write after truncate"
ok sparse_and_truncate
umnt

# 5. hard links, rename, in-place overwrite at the cap
fresh; mnt "max_upper_bytes=$((2 * MiB))"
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
mnt "max_upper_bytes=$((1 * MiB))"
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

echo "ALL $pass PASSED"
