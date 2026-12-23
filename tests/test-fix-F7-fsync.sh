#!/bin/bash
# Fix review F-7 (fix-review 49d6407): trash copies were not fsynced before
# the original was removed or truncated, so after an unclean reset a kept
# version could be empty.  Checked with strace: the copy and its directory
# are fsynced before the original is unlinked or truncated.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v strace >/dev/null || { echo "SKIP strace not installed"; exit 0; }

REAL=$BIN
# Daemonized, strace follows the daemon and lives as long as it: the
# wrapper then returns at once (mnt waits for the mount to appear).
cat > straced <<SH
#!/bin/sh
case " \$* " in
*" -f "*) exec strace -f -y -qq -e trace=fsync,fdatasync,unlinkat,renameat,renameat2,ftruncate,truncate,openat -o $T/strace.log $REAL "\$@" ;;
esac
strace -f -y -qq -e trace=fsync,fdatasync,unlinkat,renameat,renameat2,ftruncate,truncate,openat -o $T/strace.log $REAL "\$@" </dev/null >/dev/null 2>&1 &
SH
chmod +x straced; BIN=$T/straced
fresh; echo data > up/multi; ln up/multi up/multi2; head -c 4096 /dev/urandom > up/big
mnt "trash=$T/trash"
rm mnt/multi
: > mnt/big
umnt
sleep 0.2 # strace writes its last lines as the daemon exits
# The copy of multi (two links) is synced, then its directories, before the
# upper's unlink of multi.
python3 - strace.log "$T" <<'PY' || fail "fsync order: see strace.log"
import re, sys
log = open(sys.argv[1]).read().splitlines()
T = sys.argv[2]
def first(pred):
    for i, l in enumerate(log):
        if pred(l):
            return i
    return None
up = re.escape(T) + r"/up"
for name, op in (("multi", r"(unlinkat|renameat2?)\(\d+<" + up + r">, \"multi\""), ("big", r"ftruncate\(\d+<" + up + r"/big>|truncate\(.*up/big|openat\(.*up/big.*O_TRUNC")):
    copy = first(lambda l: re.search(r"fsync\(\d+<" + re.escape(T) + r"/trash/[^>]*/" + name + r">", l))
    dirs = first(lambda l: re.search(r"fsync\(\d+<" + re.escape(T) + r"/trash/[0-9]+-[0-9]+>", l))
    orig = first(lambda l: re.search(op, l) and "/trash/" not in l)
    print(name, "copy fsync line", copy, "dir fsync line", dirs, "original op line", orig)
    assert copy is not None and dirs is not None and orig is not None and copy < orig and dirs < orig
PY
ok copies_synced_before_removal
echo "$pass passed"
