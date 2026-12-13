#!/bin/bash
# A daemonized mount (no -f, as every real caller mounts) with trash: the
# classifying thread was started in OverlayFs::new, before the daemonizing
# fork, which copies only the forking thread; a lock it held at that instant
# stayed held in the daemon, and the first removal into the trash hung
# forever (rm -rf through a worktree, overlayfs-pipeline worktree_lifecycle,
# 2026-12-08). Every other test runs the daemon with -f and never saw it.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }

for round in 1 2 3 4 5; do
    fresh; R=$T/repo; rm -rf $R; mkdir -p $R; git -C $R init -q
    echo "gitdir: $R/.git" > l1/.git; echo s > l1/s
    "$BIN" -o "lowerdir=$T/l1,upperdir=$T/up,workdir=$T/wd,lockfile=$T/lk,trash=$T/trash,trash_max=10000000" "$T/mnt" 2>>"$T/daemon.log" \
        || fail "daemonized mount failed"
    DPID=$(pgrep -f -- "-o lowerdir=$T/l1,")
    [ -n "$DPID" ] || fail "no daemon process found"
    for i in 1 2 3; do echo "$i" > mnt/u$i; done
    rm -f mnt/u1 mnt/u2 mnt/u3 & r=$!
    finishes_within 5000 $r || { kill $r; kill_daemon; fail "round $round: rm into the trash of a daemonized mount still running after 5 s"; }
    [ "$(ls trash | wc -l)" -eq 3 ] || fail "round $round: $(ls trash | wc -l) trash entries, expected 3"
    fusermount3 -u "$T/mnt"; while kill -0 "$DPID" 2>/dev/null; do sleep 0.02; done; DPID=
    flock -x "$T/lk.alive" true
done
ok daemonized_trash_removal
echo "$pass passed"
