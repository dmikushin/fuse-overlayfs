#!/bin/bash
# Review defect 5: with max_upper_bytes and the writeback cache, shared-mmap
# stores into a sparse file were accepted and later dropped at writeback (3
# of 8 MiB survived a remount, no error reached the writer).  Growth must be
# refused with ENOSPC when it is asked for (ftruncate, write), and whatever
# the writer was told succeeded must survive a remount.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

# Twice: with FUSE passthrough negotiated (the kernel then never offers the
# writeback cache) and without it (FUSE_OVERLAYFS_NO_PASSTHROUGH: the
# writeback cache would be negotiated, and buffered writes would reach the
# daemon only at close or writeback).
for nopt in "" 1; do
if [ -n "$nopt" ]; then export FUSE_OVERLAYFS_NO_PASSTHROUGH=1; sfx=_nopassthrough; else unset FUSE_OVERLAYFS_NO_PASSTHROUGH; sfx=; fi
fresh; mnt "max_upper_bytes=4194304"
python3 - "$T/mnt/m" > mmap.out <<'PY'
import os, sys, mmap
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o644)
try:
    os.ftruncate(fd, 8 << 20)
except OSError as e:
    print("refused", e.errno); sys.exit(0)
m = mmap.mmap(fd, 8 << 20)
for i in range(8):
    m[i << 20:(i + 1) << 20] = bytes([65 + i]) * (1 << 20)
m.close(); os.close(fd)
print("accepted")
PY
umnt; mnt "max_upper_bytes=4194304"
r=$(cat mmap.out)
case "$r" in
    "refused 28") ;;
    accepted)
        n=$(python3 -c "d=open('$T/mnt/m','rb').read(); print(sum(len(d)>(i<<20) and d[i<<20]==65+i for i in range(8)))")
        [ "$n" = 8 ] || fail "mmap: writer was told it succeeded, $n of 8 chunks survived a remount";;
    *) fail "mmap: unexpected: $r";;
esac
ok mmap_no_silent_loss$sfx
rm -f mnt/m
# A hole that fits stays reserved: other files cannot take its bytes, so
# filling it through a mapping later cannot exceed the cap at writeback.
python3 - "$T/mnt" > mmap2.out <<'PY'
import os, sys, mmap
d = sys.argv[1]
fd = os.open(d + "/h", os.O_RDWR | os.O_CREAT, 0o644)
os.ftruncate(fd, 3 << 20)
try:
    o = os.open(d + "/other", os.O_WRONLY | os.O_CREAT, 0o644)
    for i in range(3):
        os.write(o, b"o" * (1 << 20))
    os.close(o)
    print("other accepted")
except OSError as e:
    print("other refused", e.errno)
m = mmap.mmap(fd, 3 << 20)
for i in range(3):
    m[i << 20:(i + 1) << 20] = bytes([75 + i]) * (1 << 20)
m.close(); os.close(fd)
PY
umnt; mnt "max_upper_bytes=4194304"
n=$(python3 -c "d=open('$T/mnt/h','rb').read(); print(sum(d[i<<20]==75+i for i in range(3)))")
[ "$(cat mmap2.out)" = "other refused 28" ] && [ "$n" = 3 ] || fail "hole_reserved: $(cat mmap2.out), $n of 3 mapped chunks survived a remount"
ok hole_reserved$sfx
rm -f mnt/h mnt/other
# A buffered write() with no fsync must be refused by write() itself, not
# later at close() (which many programs never check) or at writeback.
r=$(python3 - "$T/mnt/big" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT, 0o644)
try:
    for i in range(8):
        os.write(fd, b"x" * (1 << 20))
    print("write accepted 8 MiB")
except OSError as e:
    print("write refused", e.errno)
try:
    os.close(fd)
except OSError as e:
    print("close failed", e.errno)
PY
)
[ "$r" = "write refused 28" ] || fail "write_nofsync: expected write() to fail with ENOSPC, got: $r"
ok write_nofsync$sfx
umnt
done
echo "$pass passed"
