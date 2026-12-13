#!/bin/bash
# Review defect 9: removing one name of a hard-linked symlink kept a copy of
# the file it points to (std::fs::copy follows symlinks).  The trash keeps
# the symlink itself, with its target.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
echo secret-outside-the-mount > outside
ln -s "$T/outside" up/s; ln -P up/s up/s2
mnt "trash=$T/trash"
rm mnt/s || fail "symlink: rm failed"
e=$(find trash -name s)
[ -n "$e" ] || fail "symlink: nothing kept"
[ -L "$e" ] || fail "symlink: kept entry is not a symlink: $(stat -c %F "$e")"
[ "$(readlink "$e")" = "$T/outside" ] || fail "symlink: target $(readlink "$e")"
[ -L mnt/s2 ] || fail "symlink: other name lost"
ok symlink_kept_as_link
umnt
echo "$pass passed"
