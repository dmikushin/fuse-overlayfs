#!/bin/bash
# Workdir numbering: a removed directory is moved into the workdir under a
# number (hide_node, next_wd_counter); the counter restarted at 1 at every
# mount, so after a remount on the same workdir the next removal renamed onto
# the entry the previous mount left there and rm -rf failed with EEXIST
# (one-folder feasibility experiment, overlayfs-pipeline, 2026-12).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
for d in a b; do mkdir -p l1/$d/sub; echo x > l1/$d/sub/f; echo y > l1/$d/g; done
mnt
mkdir mnt/u1; echo z > mnt/u1/f
rm -rf mnt/a 2>err || fail "first mount: rm -rf a: $(cat err)"
rm -rf mnt/u1 2>err || fail "first mount: rm -rf u1: $(cat err)"
umnt
left=$(ls wd | grep -c '^[0-9]*$')
[ "$left" -gt 0 ] || echo "note: no numbered workdir entry left by the first mount"
before=$(ls wd | sort)
mnt
mkdir mnt/u2; echo z > mnt/u2/f
rm -rf mnt/b 2>err || fail "second mount: rm -rf b: $(cat err)"
rm -rf mnt/u2 2>err || fail "second mount: rm -rf u2: $(cat err)"
[ ! -e mnt/b ] && [ ! -e mnt/u2 ] || fail "second mount: removed directories still visible"
umnt
for e in $before; do [ -e "wd/$e" ] || fail "workdir entry $e of the first mount was overwritten or removed"; done
ok workdir_numbering_survives_remount
echo "$pass passed"
