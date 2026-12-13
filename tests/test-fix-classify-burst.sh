#!/bin/bash
# A burst of removals of committed files at a trash_max that needs eviction:
# each removal waits for the background classifier (classify_wait=, default
# 10 s) instead of failing while entries are still unclassified (the trash
# slice saw ENOSPC once with the earlier 3 s wait and six entries pending).
# 20 rounds of 8 parallel removals must all succeed.  With classify_wait=0
# and a git that hangs, the refusal names the pending entries.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }

R=$T/repo; mkdir -p $R; git -C $R init -q
for i in $(seq 1 8); do head -c 1048576 /dev/urandom > $R/f$i; done
git -C $R add -A; git -C $R -c user.name=x -c user.email=x commit -qm c
for round in $(seq 1 20); do
    fresh; cp $R/f* l1/; echo "gitdir: $R/.git" > l1/.git
    mnt "trash=$T/trash,trash_max=3500000"
    # The worktree's own copies of committed content (each rewrite keeps
    # the committed version, in git), then a burst of removals.
    for i in $(seq 1 8); do cp $R/f$i mnt/f$i; done
    pids=; for i in $(seq 1 8); do rm mnt/f$i 2>>rm.err & pids="$pids $!"; done
    failed=0; for p in $pids; do wait $p || failed=$((failed + 1)); done
    [ $failed = 0 ] || fail "round $round: $failed of 8 removals failed: $(sort -u rm.err | head -1); $(grep 'trash: full' daemon.log | tail -1)"
    [ -z "$(ls mnt | grep '^f')" ] || fail "round $round: files left"
    umnt
done
ok burst_20_rounds

mkdir -p hangbin; printf '#!/bin/sh\nsleep 30\n' > hangbin/git; chmod +x hangbin/git
fresh; cp $R/f1 $R/f2 l1/; echo "gitdir: $R/.git" > l1/.git
PATH=$T/hangbin:$PATH mnt "trash=$T/trash,trash_max=1500000,classify_wait=0"
cp $R/f1 mnt/f1; cp $R/f2 mnt/f2
rm mnt/f1 2>/dev/null && rm mnt/f2 2>/dev/null && fail "pending: both removals kept although nothing could be classified"
for _ in $(seq 50); do grep -q 'pending classification' daemon.log && break; sleep 0.1; done
grep -q 'trash entries pending classification after waiting up to 0 s (classify_wait); retry' daemon.log \
    || fail "pending: the refusal does not name the pending entries: $(grep 'trash: full' daemon.log | tail -1)"
ok refusal_names_pending
kill_daemon
echo "$pass passed"
