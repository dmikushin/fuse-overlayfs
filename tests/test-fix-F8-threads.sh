#!/bin/bash
# Fix review F-8 (fix-review 49d6407): without -o threads the daemon ran one
# FUSE worker per CPU (88 here: ~13k threads for 150 mounts).  The default
# is 8; -o threads=N still raises it.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt ""
n=$(ls /proc/$DPID/task | wc -l)
[ "$n" -le 16 ] || fail "default: the daemon runs $n threads"
umnt
mnt "threads=32"
n=$(ls /proc/$DPID/task | wc -l)
[ "$n" -ge 32 ] || fail "threads=32: the daemon runs $n threads"
umnt
ok thread_default
echo "$pass passed"
