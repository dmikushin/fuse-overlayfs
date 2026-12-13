#!/bin/bash
# max_upper_bytes: a directory name created, removed and created again (an
# upper-only name and a name hiding a lower directory) must hold writable
# files; a file created where the directory was must be writable; the new
# directory can be renamed over and removed.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
mkdir -p l1/low/sub; echo lower > l1/low/f
mnt "max_upper_bytes=8388608"
cd mnt
for d in up low; do
    if [ $d = up ]; then mkdir up; echo a > up/f; fi
    rm -rf $d || fail "$d: first removal"
    mkdir $d 2>../err || fail "$d: mkdir after removal: $(cat ../err)"
    [ -z "$(ls -A $d)" ] || fail "$d: re-created directory is not empty: $(ls -A $d)"
    echo b > $d/f 2>../err || fail "$d: write into re-created directory: $(cat ../err)"
    rm $d/f; echo c > $d/f 2>../err || fail "$d: write after re-create inside: $(cat ../err)"
    truncate -s 1 $d/f 2>../err || fail "$d: truncate: $(cat ../err)"
    [ "$(cat $d/f)" = c ] || fail "$d: content $(cat $d/f)"
    mkdir other; echo o > other/g
    rm -rf $d; mv other $d 2>../err || fail "$d: rename over re-created directory: $(cat ../err)"
    [ "$(cat $d/g)" = o ] || fail "$d: content after rename over"
    rm -rf $d 2>../err || fail "$d: removal of re-created directory: $(cat ../err)"
    [ ! -e $d ] || fail "$d: still there"
    echo file > $d 2>../err || fail "$d: write to a file created over the removed directory: $(cat ../err)"
    [ "$(cat $d)" = file ] || fail "$d: file content"
    rm $d
    ok dir_recreate_$d
done
cd ..
umnt
echo "$pass passed"
