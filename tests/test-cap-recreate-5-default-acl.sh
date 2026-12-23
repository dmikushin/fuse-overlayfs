#!/bin/bash
# A directory with a default ACL: POSIX ignores the umask there and the new
# object's mode and ACL derive from the default ACL. Every object created
# through the mount (file, file over a removed name, dir, dir over a removed
# name, fifo) must get the same mode and ACL as the same operation on the
# backing filesystem directly (the reference directory ref/), with the cap.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v setfacl > /dev/null || fail "setfacl not installed"

fresh
rm -rf ref; mkdir ref
mnt "max_upper_bytes=8388608"
setfacl -d -m u::rwx,g::r-x,o::---,u:0:rwx,m::rwx ref mnt 2>err || fail "setfacl -d: $(cat err)"
ops() { (umask 077; cd "$1" && echo a > f && echo a > r && rm r && echo b > r \
    && mkdir d && mkdir e && rmdir e && mkdir e && mkfifo p) 2>err || fail "operations in $1: $(cat err)"; }
ops ref; ops mnt
for o in f r d e p; do
    want="$(stat -c %a ref/$o) $(getfacl -cp ref/$o 2>/dev/null | sort | tr '\n' ' ')"
    got="$(stat -c %a mnt/$o) $(getfacl -cp mnt/$o 2>/dev/null | sort | tr '\n' ' ')"
    [ "$got" = "$want" ] || fail "$o: mount gives '$got', backing filesystem gives '$want'"
done
umnt
ok default_acl_like_backing_fs
echo "$pass passed"
