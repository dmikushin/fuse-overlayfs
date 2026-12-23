#!/bin/bash
# Review defect 2: trash classification ran git under the global inode lock;
# with the worktree's gitdir inside the mount (`gitdir: inner.git`) git issued
# FUSE requests that waited for that lock: rm and any unrelated stat
# deadlocked.  Now git never runs under the lock and a gitdir inside the
# mount is never handed to git (its entries count as tracked, never evicted).
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }

fresh; mnt "trash=$T/trash,trash_max=100000"
git init -q --bare mnt/inner.git; echo "gitdir: inner.git" > mnt/.git
head -c 60000 /dev/urandom > mnt/a; head -c 60000 /dev/urandom > mnt/b
rm mnt/a || fail "rm a"
rm mnt/b 2>rm_b.err & R=$!
if ! finishes_within 5000 $R; then
    stat mnt/inner.git >/dev/null & S=$!
    finishes_within 1000 $S || echo "unrelated stat blocked too: whole mount frozen"
    kill_daemon
    fail "gitdir_inside: rm b still running after 5 s"
fi
# a is kept as tracked (its git directory is inside the mount: never asked,
# never evicted), so b (60000 more bytes) does not fit in trash_max=100000.
wait $R && fail "gitdir_inside: rm b succeeded although a tracked entry fills the trash"
grep -q "No space left" rm_b.err || fail "gitdir_inside: expected ENOSPC, got: $(cat rm_b.err)"
stat mnt/inner.git >/dev/null & S=$!
finishes_within 1000 $S || { kill_daemon; fail "gitdir_inside: stat blocked"; }
for _ in $(seq 50); do grep -q "inside the mount" daemon.log && break; sleep 0.1; done
grep -q "inside the mount" daemon.log || fail "gitdir_inside: no log line refusing the gitdir inside the mount"
ok gitdir_inside
umnt
echo "$pass passed"
