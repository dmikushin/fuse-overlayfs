#!/bin/bash
# A daemon that can chown but lacks CAP_FOWNER: it gives a
# new object to the caller (uid 1000) and must still give it the caller's
# mode minus the caller's umask; creating must not fail because the daemon no
# longer owns the object when it sets the mode. File, file over a removed
# name, dir, dir over a removed name, fifo; with the cap.
REVIEW_UNSHARE="unshare --map-auto -rm"
REVIEW_WRAP="setpriv --bounding-set=-fowner --"
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

U=1000; G=1000
as_user() { setpriv --reuid=$U --regid=$G --clear-groups -- "$@"; }
chmod 755 "$T"
fresh
chmod 777 up wd mnt
mnt "max_upper_bytes=8388608,allow_other"
as_user sh -c "umask 027; cd $T/mnt && echo a > f && echo a > r && rm r && echo b > r && mkdir d && mkdir e && rmdir e && mkdir e && mkfifo p" 2>err \
    || fail "create as uid $U: $(cat err)"
for o in f:640 r:640 d:750 e:750 p:640; do
    n=${o%:*}; got="$(stat -c '%a %u:%g' mnt/$n) upper $(stat -c '%a %u:%g' up/$n)"
    [ "$got" = "${o#*:} $U:$G upper ${o#*:} $U:$G" ] || fail "$n: $got, want ${o#*:} $U:$G"
done
as_user sh -c "echo more >> $T/mnt/r" 2>err || fail "write as uid $U: $(cat err)"
umnt
ok chown_without_fowner_mode_and_owner
echo "$pass passed"
