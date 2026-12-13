#!/bin/bash
# Fix review F-3 (fix-review 49d6407): a rename that failed after its target
# was kept left the entry in the trash, an exchange kept one although it
# removes nothing, and a truncation refused by protect= (setattr, O_TRUNC)
# still kept a copy.  A refused or failed operation puts nothing in the trash.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

entries() { ls trash | wc -l; }

# Rename refused by max_upper_bytes during the source's copy-up.
fresh; head -c 3000000 /dev/urandom > l1/lowerbig
mnt "trash=$T/trash,max_upper_bytes=2000000"
echo target > mnt/t
for i in 1 2 3; do mv mnt/lowerbig mnt/t 2>/dev/null && fail "failed_rename: mv succeeded"; done
[ "$(cat mnt/t)" = target ] || fail "failed_rename: t changed"
[ "$(entries)" = 0 ] || fail "failed_rename: $(entries) trash entries after 3 failed renames"
ok failed_rename_keeps_nothing
umnt

# RENAME_EXCHANGE removes nothing.
fresh; mnt "trash=$T/trash"
echo a > mnt/a; echo b > mnt/b
python3 - "$T/mnt" <<'PY' || fail "exchange: renameat2 failed"
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
d = sys.argv[1].encode()
if libc.renameat2(-100, d + b"/a", -100, d + b"/b", 2) != 0:
    raise OSError(ctypes.get_errno(), "renameat2")
PY
[ "$(cat mnt/a)" = b ] && [ "$(cat mnt/b)" = a ] || fail "exchange: not exchanged"
[ "$(entries)" = 0 ] || fail "exchange: $(entries) trash entries after an exchange"
ok exchange_keeps_nothing
umnt

# Truncations refused by protect=.
fresh; head -c 50000 /dev/urandom > up/keep.me
mnt "trash=$T/trash,trash_max=200000,protect=keep.me"
for i in 1 2 3; do python3 -c 'import os, sys; os.truncate(sys.argv[1], 0)' mnt/keep.me 2>/dev/null && fail "protect: truncate succeeded"; done
for i in 1 2 3; do python3 -c 'import os, sys; os.open(sys.argv[1], os.O_WRONLY | os.O_TRUNC)' mnt/keep.me 2>/dev/null && fail "protect: O_TRUNC open succeeded"; done
cmp -s up/keep.me mnt/keep.me || fail "protect: keep.me changed"
[ "$(entries)" = 0 ] || fail "protect: $(entries) trash entries after refused truncations"
ok refused_truncation_keeps_nothing
umnt
echo "$pass passed"
