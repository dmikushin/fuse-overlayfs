#!/bin/bash
# Fix review F-4 (fix-review 49d6407): max_upper_bytes counted the trash,
# so with trash= deleting a file freed nothing and an agent at the cap could
# not help itself.  Now the trash has its own bound (trash_max) and deleting
# a file gives its bytes back to max_upper_bytes at once.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash,trash_max=104857600,max_upper_bytes=4194304"
dd if=/dev/zero of=mnt/a bs=1M count=3 conv=fsync status=none || fail "write a"
rm mnt/a || fail "rm a"
[ -n "$(find trash -name a)" ] || fail "a not kept"
dd if=/dev/zero of=mnt/b bs=1M count=3 conv=fsync status=none 2>err || fail "rm_frees_cap: write after rm refused: $(cat err)"
ok rm_frees_cap
# The cap still holds for the upper itself.
r=$(dd if=/dev/zero of=mnt/c bs=1M count=3 conv=fsync status=none 2>&1 || true)
case "$r" in *"No space left"*) ;; *) fail "cap: expected ENOSPC, got: $r";; esac
ok cap_holds_upper
umnt
echo "$pass passed"
