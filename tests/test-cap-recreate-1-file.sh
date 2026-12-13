#!/bin/bash
# max_upper_bytes: creating a file name, removing it and creating the same
# name again must give a writable file; then write, truncate, rename over and
# unlink the new file.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
mnt "max_upper_bytes=8388608"
cd mnt
echo a > q 2>../err || fail "first create: $(cat ../err)"
rm q
echo b > q 2>../err || fail "write after re-create: $(cat ../err)"
[ "$(cat q)" = b ] || fail "content after re-create: $(cat q)"
ok write_after_recreate
truncate -s 3 q 2>../err || fail "truncate after re-create: $(cat ../err)"
[ "$(stat -c %s q)" = 3 ] || fail "truncate size"
ok truncate_after_recreate
echo c > r; mv r q 2>../err || fail "rename over re-created: $(cat ../err)"
[ "$(cat q)" = c ] || fail "content after rename over"
echo d >> q 2>../err || fail "append after rename over: $(cat ../err)"
ok rename_over_recreated
rm q 2>../err || fail "unlink re-created: $(cat ../err)"
[ ! -e q ] || fail "q still there"
echo e > q 2>../err || fail "third create: $(cat ../err)"
ok unlink_recreated
cd ..
umnt
echo "$pass passed"
