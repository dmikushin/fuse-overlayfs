#!/bin/bash
# trash_exclude: outside the excluded prefixes the trash rules are unchanged:
# a removal is kept, and refused with ENOSPC when the trash cannot hold it.
# A name that only begins with a prefix (build2 against build) is outside.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash,trash_max=1048576,trash_exclude=build:nonexistent/dir"
echo small > mnt/build2; rm mnt/build2 || fail "outside: rm of small build2"
[ -n "$(find trash -name build2 -type f)" ] || fail "outside: build2 (not below build/) was not kept"
head -c 900000 /dev/urandom > mnt/keep.bin; rm mnt/keep.bin || fail "setup: rm keep.bin"
head -c 300000 /dev/urandom > mnt/src.c; cp mnt/src.c want
out=$(rm mnt/src.c 2>&1) && fail "outside: rm of src.c succeeded although the trash cannot hold it"
case "$out" in *"No space left"*) ;; *) fail "outside: expected ENOSPC, got: $out";; esac
cmp -s mnt/src.c want || fail "outside: src.c changed by the refused removal"
ok outside_kept_and_bounded
umnt
echo "$pass passed"
