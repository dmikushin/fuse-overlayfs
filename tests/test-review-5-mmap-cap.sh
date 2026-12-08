#!/bin/bash
# Review defect 5: with max_upper_bytes and the writeback cache, shared-mmap
# stores into a sparse file were accepted and later dropped at writeback (3
# of 8 MiB survived a remount, no error reached the writer).  Growth must be
# refused with ENOSPC when it is asked for (ftruncate, write), and whatever
# the writer was told succeeded must survive a remount.
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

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
ok mmap_no_silent_loss
rm -f mnt/m
# A buffered write() with no fsync must be refused by write() itself.
r=$(dd if=/dev/zero of=mnt/big bs=1M count=8 status=none 2>&1 && echo ok)
case "$r" in *"No space left"*) ;; *) fail "write_nofsync: expected ENOSPC from write(), got: $r";; esac
ok write_nofsync
umnt
echo "$pass passed"
