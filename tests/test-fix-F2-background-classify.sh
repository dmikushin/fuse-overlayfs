#!/bin/bash
# Fix review F-2 (fix-review 49d6407): git ran inside unlink/rename (a slow
# git made each rm take 2 s and an unrelated stat 11.8 s), and an entry git
# failed on was never retried in the daemon's life.  Now classification runs
# on a background thread and failed entries are retried.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }
REALGIT=$(command -v git)

# A git that sleeps (a stalled disk).
mkdir -p slowbin; printf '#!/bin/sh\nsleep 30\n' > slowbin/git; chmod +x slowbin/git
fresh; R=$T/repo; mkdir -p $R; git -C $R init -q
echo "gitdir: $R/.git" > l1/.git; echo s > l1/s
PATH=$T/slowbin:$PATH mnt "trash=$T/trash,trash_max=10000000"
for i in $(seq 1 8); do head -c 20000 /dev/urandom > mnt/u$i; done
worst=0; for i in 1 2 3; do
    a=$(date +%s%3N); rm mnt/u$i || fail "slow_git: rm u$i failed"; b=$(date +%s%3N)
    [ $((b - a)) -gt $worst ] && worst=$((b - a))
done
[ $worst -lt 300 ] || fail "slow_git: an rm took $worst ms (git in the request path)"
pids=; for i in 4 5 6 7 8; do rm mnt/u$i & pids="$pids $!"; done
sleep 0.1; a=$(date +%s%3N); stat mnt/s >/dev/null; b=$(date +%s%3N); for p in $pids; do wait $p; done
[ $((b - a)) -lt 300 ] || fail "slow_git: unrelated stat took $((b - a)) ms"
ok slow_git_off_request_path
kill_daemon

# A git that fails until a flag is removed, then works: retried.
mkdir -p flakybin; printf '#!/bin/sh\n[ -e %s/git-broken ] && exit 1\nexec %s "$@"\n' "$T" "$REALGIT" > flakybin/git; chmod +x flakybin/git
fresh; R=$T/repo; rm -rf $R; mkdir -p $R; git -C $R init -q
echo "gitdir: $R/.git" > l1/.git
touch git-broken
PATH=$T/flakybin:$PATH mnt "trash=$T/trash,trash_max=10000000"
echo one > mnt/early; rm mnt/early
sleep 0.5
e=$(ls trash); [ -z "$(getfattr --only-values -n user.trash.class trash/$e 2>/dev/null)" ] || fail "retry: classified while git fails"
rm git-broken
for _ in $(seq 100); do c=$(getfattr --only-values -n user.trash.class trash/$e 2>/dev/null); [ -n "$c" ] && break; sleep 0.1; done
[ "$c" = precious ] || fail "retry: the entry was not classified after git recovered (class '$c')"
ok failed_git_retried
umnt
echo "$pass passed"
