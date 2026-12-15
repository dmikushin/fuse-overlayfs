#!/bin/bash

set -e

BIN=$(command -v fuse-overlayfs || echo ../fuse-overlayfs)

cleanup()
{
  umount mnt || true
  umount ext1 ext2 || true
  rm -fr mnt img1 img2 ext1 ext2 mupper mlower a.out test.c

  echo
  echo "FAILED"
  echo
}

trap cleanup EXIT

rm -fr mnt img1 img2 ext1 ext2

# override any other settings.
export LC_ALL=C

echo
echo "Testing mmap where files have the same inodes across layers."

rm -f img1
truncate -s 10M img1
/sbin/mke2fs -t ext2 img1 >& /dev/null
rm -f img2
truncate -s 10M img2
/sbin/mke2fs -t ext2 img2 >& /dev/null
mkdir -p ext1
mkdir -p ext2
fuse2fs -o fakeroot,uid=$(id -u),gid=$(id -g) img1 ext1
fuse2fs -o fakeroot,uid=$(id -u),gid=$(id -g) img2 ext2

# We assume that the files will get the same inode number on both layers, this is checked in test-passthrough.sh for a single file.
dst=ext1
for i in $( ldd $( gcc -print-prog-name=cc1 ) | awk '{print $3}' ); do
  cp $i $dst
  if [[ $dst == ext1 ]]; then
    dst=ext2
  else
    dst=ext1
  fi
done

mkdir mnt
$BIN -o lowerdir=ext2:ext1 mnt

echo "int main(void) { return 0; }" >test.c

LD_LIBRARY_PATH=mnt/ gcc test.c

echo "PASSED"

umount mnt

# The daemonized daemon exits after the unmount and until it has, it still
# holds files of the lower layers (ext1, ext2); unmounting the fuse2fs mounts
# right after `umount mnt` therefore races the daemon's exit ("umount: ext1:
# target is busy" on GitHub's runner, run 49574909851).  Retry for a few
# seconds, and if it stays busy name the holders.
umount_wait() {
  local mp=$1 deadline=$(( $(date +%s) + 10 ))
  while ! umount "$mp" 2>/dev/null; do
    if [ "$(date +%s)" -ge "$deadline" ]; then
      echo "FAIL umount $mp: still busy: $(find /proc/[0-9]*/cwd /proc/[0-9]*/fd -maxdepth 1 -lname "$mp*" -printf '%p ' 2>/dev/null)" >&2
      return 1
    fi
    sleep 0.1
  done
}

umount_wait ext1
umount_wait ext2

rm -fr mnt img1 img2 ext1 ext2 a.out test.c

trap - EXIT
echo
echo "FINISHED"
echo
