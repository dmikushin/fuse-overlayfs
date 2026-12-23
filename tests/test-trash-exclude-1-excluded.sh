#!/bin/bash
# trash_exclude: a removal, rename-over or truncation under an excluded
# prefix makes no trash entry and succeeds although the bounded trash is
# full of precious entries (the sixth rebuild of a project hit ENOSPC with
# trash_max=1 MiB because every rebuild moved its build outputs there).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash,trash_max=1048576,trash_exclude=build:out/obj"
# A precious entry (no repository) of 900000 bytes nearly fills the trash.
head -c 900000 /dev/urandom > mnt/keep.bin; rm mnt/keep.bin || fail "setup: rm keep.bin"
before=$(find trash -type f | sort)
mkdir -p mnt/build/sub mnt/out/obj
head -c 2097152 /dev/urandom > mnt/build/sub/a.o
rm mnt/build/sub/a.o || fail "excluded_rm: rm of a 2 MiB file under build/ refused at the trash bound"
head -c 2097152 /dev/urandom > mnt/out/obj/b.o
head -c 2097152 /dev/urandom > mnt/out/obj/.b.tmp
mv mnt/out/obj/.b.tmp mnt/out/obj/b.o || fail "excluded_rename: rename over out/obj/b.o refused"
: > mnt/out/obj/b.o || fail "excluded_truncate: truncation of out/obj/b.o refused"
head -c 2097152 /dev/urandom > mnt/build/c.o
truncate -s 10 mnt/build/c.o || fail "excluded_truncate: truncate(2) of build/c.o refused"
[ "$(find trash -type f | sort)" = "$before" ] || fail "excluded: the trash changed: $(find trash -type f)"
grep -q 'a\.o\|b\.o\|c\.o' trash.log 2>/dev/null && fail "excluded: trash.log mentions an excluded path"
ok excluded_never_trashed
umnt
echo "$pass passed"
