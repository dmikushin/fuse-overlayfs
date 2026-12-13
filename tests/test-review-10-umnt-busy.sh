#!/bin/bash
# Harness: umnt on a busy mount (a process has its cwd in it, as git's
# detached maintenance child has right after a commit inside the mount)
# must FAIL promptly naming the holder, not wait forever for the daemon.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
mnt
(cd mnt && exec sleep 30) &
holder=$!
for _ in $(seq 100); do [ "$(readlink /proc/$holder/cwd)" = "$T/mnt" ] && break; sleep 0.02; done
(umnt) > umnt.out 2>&1 &
u=$!
finishes_within 3000 $u || { kill $u; kill $holder; fail "umnt on a busy mount still waiting after 3 s"; }
grep -q "FAIL umnt: unmount refused" umnt.out || { kill $holder; fail "umnt on a busy mount: $(cat umnt.out)"; }
grep -q "/proc/$holder/cwd" umnt.out || { kill $holder; fail "umnt did not name holder $holder: $(cat umnt.out)"; }
ok busy_umnt_fails_naming_holder
kill $holder; wait $holder 2>/dev/null
umnt
echo "$pass passed"
