#!/bin/bash
# Ownership of a newly created object under squash_to_uid=/squash_to_gid=:
# create, mkdir, mknod, symlink and link replied with the raw upper-layer
# stat (the daemon's uid), so the kernel (default_permissions) refused chmod
# right after creation with EPERM until a remount (one-folder feasibility
# experiment: git config and sed -i failed inside the folder).
#
# The daemon runs as namespace root without CAP_CHOWN/CAP_FOWNER, as the
# real unprivileged service daemon cannot chown either; the caller is another
# uid (1000) of a subordinate-id mapped namespace, and squash names it.
# Asked before review-lib.sh, which goes on inside that namespace: there a
# second one cannot be mapped, and the check would always skip. A user without
# a subordinate range -- root on a host whose /etc/subuid has no entry for
# root -- cannot map it: say so and skip, instead of failing in newuidmap.
if [ -z "${REVIEW_IN_NS:-}" ] && ! why=$(unshare --map-auto -rm true 2>&1); then
    echo "SKIP unshare --map-auto is not available to uid $(id -u): $why"
    exit 0
fi
REVIEW_UNSHARE="unshare --map-auto -rm"
REVIEW_WRAP="setpriv --bounding-set=-chown,-fowner,-dac_override,-dac_read_search --"
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

U=1000; G=1000
as_user() { setpriv --reuid=$U --regid=$G --clear-groups -- "$@"; }

chmod 755 "$T"
fresh
chmod 777 up wd mnt
mnt "squash_to_uid=$U,squash_to_gid=$G,allow_other"
as_user test -x "$T" || fail "uid $U cannot search $T (TMPDIR must be searchable by others)"
as_user sh -c "cd $T/mnt && echo x > f && mkdir d && ln -s f s && mkfifo p && ln f h" 2>err \
    || fail "create as uid $U: $(cat err)"
for o in f d s p h; do
    own=$(stat -c %u:%g "mnt/$o")
    [ "$own" = "$U:$G" ] || fail "$o reported as $own right after creation, expected $U:$G"
done
as_user chmod 600 "$T/mnt/f" 2>err || fail "chmod file right after creation: $(cat err)"
as_user chmod 700 "$T/mnt/d" 2>err || fail "chmod dir right after creation: $(cat err)"
as_user chmod 600 "$T/mnt/p" 2>err || fail "chmod fifo right after creation: $(cat err)"
# rename replies carry no attributes; the renamed object is looked up fresh.
as_user sh -c "cd $T/mnt && echo r > r0 && mv r0 r1 && mkdir rd0 && mv rd0 rd1" 2>err || fail "rename as uid $U: $(cat err)"
for o in r1 rd1; do
    own=$(stat -c %u:%g "mnt/$o")
    [ "$own" = "$U:$G" ] || fail "$o reported as $own right after rename, expected $U:$G"
done
as_user chmod 600 "$T/mnt/r1" 2>err || fail "chmod right after rename: $(cat err)"
# O_TMPFILE: an unnamed file is a fresh inode too; when the mount supports it
# its owner must be the squashed one and fchmod must work.
tmpf=$(as_user python3 - "$T/mnt" <<'PY'
import os, sys
try:
    fd = os.open(sys.argv[1], os.O_TMPFILE | os.O_RDWR, 0o644)
except OSError as e:
    print("unsupported", e.errno); sys.exit(0)
st = os.fstat(fd); os.fchmod(fd, 0o600)
print("owner %d:%d" % (st.st_uid, st.st_gid))
PY
) || fail "O_TMPFILE as uid $U: $tmpf"
case "$tmpf" in
    "owner $U:$G"|"unsupported 95") echo "O_TMPFILE: $tmpf";;
    *) fail "O_TMPFILE: $tmpf, expected owner $U:$G or unsupported (EOPNOTSUPP)";;
esac
[ "$(stat -c %a mnt/f)" = 600 ] || fail "file mode $(stat -c %a mnt/f) after chmod 600"
[ "$(stat -c %a mnt/d)" = 700 ] || fail "dir mode $(stat -c %a mnt/d) after chmod 700"
# A fresh lookup (as after a remount) must agree with the creation reply.
umnt
mnt "squash_to_uid=$U,squash_to_gid=$G,allow_other"
for o in f d s p h r1 rd1; do
    own=$(stat -c %u:%g "mnt/$o")
    [ "$own" = "$U:$G" ] || fail "$o reported as $own after remount, expected $U:$G"
done
umnt
ok squash_owner_on_create
echo "$pass passed"
