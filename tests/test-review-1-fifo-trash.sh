#!/bin/bash
# Review defect 1: with trash=, removing one name of a hard-linked FIFO must
# not block (the old code copied it with std::fs::copy, which opens the FIFO
# for reading and waits for a writer, holding the global inode lock, so every
# other operation on the mount froze).  The removal finishes, the mount stays
# responsive, and the trash keeps the FIFO itself.
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

fresh; mnt "trash=$T/trash"
mkfifo mnt/p; ln mnt/p mnt/q
echo keep > mnt/other
rm mnt/p & R=$!
if ! finishes_within 3000 $R; then
    ls mnt >/dev/null & L=$!
    finishes_within 1000 $L || echo "unrelated ls of the root blocked too"
    kill_daemon
    fail "fifo_rm: rm of a FIFO with two links still running after 3 s"
fi
wait $R || fail "fifo_rm: rm failed"
[ -p mnt/q ] || fail "fifo_rm: the other link is gone"
[ ! -e mnt/p ] || fail "fifo_rm: p still exists"
kept=$(find trash -name p -type p | wc -l)
[ "$kept" = 1 ] || fail "fifo_rm: trash does not hold the FIFO p (found $kept)"
ok fifo_rm
# A hard-linked socket and a char device take the same path (device: only if
# this namespace may create one; mknod of a device needs CAP_MKNOD on the host).
python3 -c "import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])" up/sock
ln up/sock up/sock2
umnt; mnt "trash=$T/trash"
rm mnt/sock & R=$!
finishes_within 3000 $R || { kill_daemon; fail "socket_rm: still running after 3 s"; }
wait $R || fail "socket_rm: rm failed"
[ "$(find trash -name sock -type s | wc -l)" = 1 ] || fail "socket_rm: trash does not hold the socket"
ok socket_rm
umnt
echo "$pass passed"
