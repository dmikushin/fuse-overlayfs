#!/bin/bash
# trash_exclude: an empty prefix or one naming the mount root would exclude
# everything; the mount is refused and says why. A valid value mounts.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
for v in "" "build::out" "build:" "/" "." "./"; do
    o="lowerdir=$T/l1,upperdir=$T/up,workdir=$T/wd,trash=$T/trash,trash_exclude=$v"
    if [ "$REVIEW_MODE" = daemonized ]; then
        "$BIN" -o "$o" "$T/mnt" 2>err && fail "empty: trash_exclude='$v' mounted"
    else
        "$BIN" -f -o "$o" "$T/mnt" 2>err && fail "empty: trash_exclude='$v' mounted"
    fi
    grep -q 'invalid trash_exclude value' err || fail "empty: trash_exclude='$v' refused without naming it: $(cat err)"
    grep -q " $T/mnt " /proc/mounts && fail "empty: trash_exclude='$v' left a mount"
done
ok empty_or_root_refused
mnt "trash=$T/trash,trash_exclude=build"
umnt
ok valid_mounts
echo "$pass passed"
