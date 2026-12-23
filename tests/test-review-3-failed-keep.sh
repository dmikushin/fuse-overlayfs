#!/bin/bash
# Review defect 3: a failed keep (here EXDEV: the trash is on another
# filesystem than the upper, so the hard link fails) evicted every evictable
# trash entry and retried, then refused the rm anyway.  A failed keep must
# leave the existing entries alone and refuse only that removal, with the
# errno of the failure.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
mount -t tmpfs none trash || fail "mount tmpfs on trash"
mkdir trash/01700000000000000000-0; echo "older kept work" > trash/01700000000000000000-0/old.txt
mnt "trash=$T/trash,trash_max=100000000"
echo unsaved > mnt/w.txt
out=$(rm mnt/w.txt 2>&1) && fail "exdev: rm succeeded although nothing could be kept"
case "$out" in *"cross-device"*) ;; *) fail "exdev: expected EXDEV, got: $out";; esac
[ -f trash/01700000000000000000-0/old.txt ] || fail "exdev: the existing trash entry was evicted"
[ "$(cat mnt/w.txt)" = unsaved ] || fail "exdev: w.txt changed"
ok exdev_keeps_trash
umnt; umount trash
echo "$pass passed"
