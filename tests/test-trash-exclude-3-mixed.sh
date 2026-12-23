#!/bin/bash
# trash_exclude: one batch removing files inside and outside the excluded
# prefixes with the trash nearly full: the excluded ones go without a trace,
# the small outside one is kept, the large outside one is refused and stays.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash,trash_max=1048576,trash_exclude=target:./dist/"
head -c 900000 /dev/urandom > mnt/keep.bin; rm mnt/keep.bin || fail "setup: rm keep.bin"
mkdir -p mnt/target/debug mnt/dist mnt/src
for f in target/debug/app dist/pkg.tar; do head -c 1500000 /dev/urandom > mnt/$f; done
echo small > mnt/src/notes.txt
head -c 300000 /dev/urandom > mnt/src/big.c
rm -f mnt/target/debug/app mnt/src/notes.txt mnt/dist/pkg.tar mnt/src/big.c 2>/dev/null \
    && fail "mixed: the batch succeeded although src/big.c cannot be kept"
[ -e mnt/target/debug/app ] && fail "mixed: target/debug/app not removed"
[ -e mnt/dist/pkg.tar ] && fail "mixed: dist/pkg.tar not removed"
[ -e mnt/src/notes.txt ] && fail "mixed: src/notes.txt not removed"
[ -f mnt/src/big.c ] || fail "mixed: src/big.c removed without a copy"
[ -n "$(find trash -name notes.txt -type f)" ] || fail "mixed: src/notes.txt not kept"
[ -z "$(find trash -name app -o -name pkg.tar)" ] || fail "mixed: an excluded file is in the trash"
[ "$(find trash -type f | wc -l)" = 2 ] || fail "mixed: trash holds $(find trash -type f | wc -l) files, expected 2"
ok mixed_batch
umnt
echo "$pass passed"
