#!/bin/bash
# control= / --snapshot / restore=: a snapshot of a running mount's upper is
# whole, exact and of one instant; mounting it gives the same view, with
# max_upper_bytes counted before the first request.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

snap() { "$BIN" --snapshot "$T/ctl" "$1"; }

# tree DIR: one line per entry with everything a copy must keep. Times of
# directories and files, hard links as groups of names, holes as 512-byte
# blocks (of files with holes only: an extent's size is the filesystem's).
# Hard links by inode, not by st_nlink: after any remount the daemon reports the
# number of names it has looked up so far.
cat > tree.py <<'PY'
import hashlib, os, stat, sys
root = os.fsencode(sys.argv[1]); view = "view" in sys.argv[2:]
links = {}; out = []
def one(p):
    st = os.lstat(p); m = st.st_mode; rel = os.path.relpath(p, root)
    e = [rel, oct(m), st.st_uid, st.st_gid]
    if not view: e.append(st.st_mtime_ns)
    if stat.S_ISREG(m):
        e += [st.st_size, hashlib.sha256(open(p, "rb").read()).hexdigest(), st.st_blocks * 512 < st.st_size]
    elif stat.S_ISLNK(m): e.append(os.readlink(p))
    elif not stat.S_ISDIR(m): e.append(st.st_rdev)
    names = os.listxattr(p, follow_symlinks=False)
    e.append(sorted((n, os.getxattr(p, n, follow_symlinks=False)) for n in names))
    if not stat.S_ISDIR(m): links.setdefault((st.st_dev, st.st_ino), []).append(rel)
    out.append(e)
one(root)
for d, ds, fs in os.walk(root):
    for n in ds + fs: one(os.path.join(d, n))
for e in sorted(out): print(*map(repr, e))
for g in sorted(sorted(v) for v in links.values() if len(v) > 1): print("link", g)
PY
same() { # same NAME A B [view]
    python3 tree.py "$2" ${4:-} > a.txt; python3 tree.py "$3" ${4:-} > b.txt
    [ "$(wc -l < a.txt)" -gt 20 ] || fail "$1: the tree is too small to prove anything"
    diff a.txt b.txt > diff.txt || fail "$1: $(head -c 1500 diff.txt)"
    ok "$1"
}

fresh
rm -rf s1 s2 up2 ctl lower-in
mkdir -p l1/gone l1/opaque; echo low > l1/deleted; echo low > l1/gone/x; echo low > l1/opaque/low; echo low > l1/masked
echo low > l1/copied
mnt "control=$T/ctl,max_upper_bytes=300000000"

# Every shape an upper can hold, made through the mount.
python3 - mnt <<'PY'
import os, shutil, socket, sys
os.chdir(sys.argv[1])
os.unlink("deleted"); shutil.rmtree("gone"); shutil.rmtree("opaque"); os.mkdir("opaque")
open("opaque/new", "w").write("new")
open("copied", "a").write("up")
os.mkdir("d"); os.setxattr("d", "user.dkey", b"dir\0value")
for i in range(20): open(f"d/f{i}", "w").write("x" * i * 700)
open("big", "wb").write(os.urandom(5 << 20))
open("suid", "w").write("s"); os.chmod("suid", 0o4755); os.mkdir("sgid"); os.chmod("sgid", 0o2775)
os.setxattr("suid", "user.key", b"v" * 3000)
os.link("big", "d/hard"); os.link("d/hard", "sgid/hard3"); os.symlink("nowhere", "sym"); os.link("sym", "sym2", follow_symlinks=False)
with open("sparse", "wb") as f:
    f.seek(3 << 20); f.write(b"mid"); f.truncate(9 << 20)
os.mkfifo("fifo", 0o640)
s = socket.socket(socket.AF_UNIX); s.bind("d/sock"); os.unlink("masked"); s2 = socket.socket(socket.AF_UNIX); s2.bind("masked")
open("ro", "w").write("ro"); os.chmod("ro", 0); os.mkdir("shut"); open("shut/in", "w").write("in"); os.chmod("shut", 0)
os.mkdir("rodir"); open("rodir/f", "w").write("f"); os.chmod("rodir", 0o555)
open(b"bytes-\xff\xfe", "w").write("n"); open("new\nline", "w").write("n")
os.utime("d/f3", ns=(1111111111123456789, 1222222222987654321))
os.utime("d", ns=(1111111111123456789, 1222222222987654321))
PY
[ $? = 0 ] || fail "creating the shapes"

out=$(snap "$T/s1") || fail "snapshot: $out"
echo "$out"
echo "$out" | python3 -c '
import json, sys
r = json.load(sys.stdin)
assert r["ok"] and r["sockets"] == ["d/sock", "masked"], r' || fail "the answer: $out"
ok sockets_reported
[ ! -e s1.partial ] || fail "s1.partial left behind"
same copy_is_exact up s1
python3 tree.py mnt view > view1.txt

# Refusals leave nothing behind and the mount writable.
snap "$T/s1" > out.txt && fail "overwrote a snapshot"; grep -q '"errno": 17' out.txt || fail "existing: $(cat out.txt)"
snap "$T/mnt/in" > out.txt && fail "snapshot into the mount"; grep -q "inside the mount" out.txt || fail "into the mount: $(cat out.txt)"
snap "$T/up/d/in" > out.txt && fail "snapshot into the upper"; grep -q "contain itself" out.txt || fail "into the upper: $(cat out.txt)"
[ ! -e up/d/in.partial ] || fail "partial left in the upper"
snap "$T/no/such" > out.txt && fail "missing parent"; grep -q '"errno": 2' out.txt || fail "missing parent: $(cat out.txt)"
: > plainfile
snap "$T/plainfile/x" > out.txt && fail "below a file"; grep -q '"errno": 20' out.txt || fail "below a file: $(cat out.txt)"
snap "$T/$(printf 'n%.0s' $(seq 300))" > out.txt && fail "long name"; grep -q '"errno": 36' out.txt || fail "long name: $(cat out.txt)"
"$BIN" --snapshot "$T/nobody" "$T/s3" > out.txt 2> err.txt && fail "no daemon: exit 0"
[ ! -s out.txt ] && grep -q "No such file" err.txt || fail "no daemon: $(cat out.txt err.txt)"
echo after > mnt/after || fail "the mount is not writable after refusals"; rm mnt/after
ok refusals
umnt

# The other direction: a fresh upper filled from the snapshot.
rm -rf up; mkdir up
mnt "control=$T/ctl,restore=$T/s1,max_upper_bytes=300000000"
same restored_upper s1 up
python3 tree.py mnt view > view2.txt
diff view1.txt view2.txt > diff.txt || fail "view after restore: $(head -c 1500 diff.txt)"
[ ! -e mnt/deleted ] && [ ! -e mnt/gone ] && [ ! -e mnt/opaque/low ] || fail "a deleted lower entry came back"
ok restored_view
umnt
"$BIN" -f -o "lowerdir=$T/l1,upperdir=$T/up,workdir=$T/wd,restore=$T/s1" "$T/mnt" 2> err.txt && fail "restored over a full upper"
grep -q "not empty" err.txt || fail "restore over a full upper: $(cat err.txt)"
ok restore_needs_empty_upper

# max_upper_bytes after a restore: the snapshot's bytes count in the very first
# request (big 5 MiB + sparse 9 MiB + 40000 inodes of 1 KiB; cap 55 MiB, so 4 MiB
# more do not fit). The inodes make a background measurement come too late.
# control= keeps FUSE passthrough off, which a root daemon has.
python3 -c 'import os
os.mkdir("s1/many")
for i in range(40000): os.mknod(f"s1/many/{i}")'
rm -rf up; mkdir up
mnt "control=$T/ctl,restore=$T/s1,max_upper_bytes=57671680"
dd if=/dev/zero of=mnt/more bs=4M count=1 status=none 2>/dev/null && fail "the restored bytes were not counted"
rm mnt/more; rm mnt/sparse; dd if=/dev/zero of=mnt/more bs=4M count=1 status=none || fail "freed bytes were not given back"
ok restored_quota
umnt

# One instant, under writers that never stop. Each keeps an invariant that
# every instant satisfies and a file-by-file copy breaks:
#   pair:   write N to a, then N to z: a == z or a == z + 1
#   rename: whole files of one byte value renamed into place: never torn, short
#   move:   a file moves between two directories: always in exactly one
cat > writers.py <<'PY'
import os, sys, threading, time
os.chdir(sys.argv[1]); stop = "../stop"
os.mkdir("A"); os.mkdir("Z")
for i in range(3000): open(f"A/pad{i}", "w").write("p")
for i in range(3000): open(f"Z/pad{i}", "w").write("p")
def pair():
    a = os.open("A/a", os.O_RDWR | os.O_CREAT); z = os.open("Z/z", os.O_RDWR | os.O_CREAT); n = 0
    os.pwrite(a, b"%012d" % 0, 0); os.pwrite(z, b"%012d" % 0, 0)
    while not os.path.exists(stop):
        n += 1; os.pwrite(a, b"%012d" % n, 0); os.pwrite(z, b"%012d" % n, 0)
def rename():
    n = 0
    while not os.path.exists(stop):
        n += 1
        with open("tmp", "wb") as f: f.write(bytes([n % 251 + 1]) * (4 << 20))
        os.rename("tmp", "whole")
def move():
    open("A/mover", "w").write("m")
    while not os.path.exists(stop):
        os.rename("A/mover", "Z/mover"); os.rename("Z/mover", "A/mover")
def trunc():
    # Opens that truncate race the writes to the same file: the notifier's
    # path that must not hold the gate.
    while not os.path.exists(stop):
        with open("t", "w") as f: f.write("t" * 9000)
ts = [threading.Thread(target=t) for t in (pair, rename, move, trunc, trunc, trunc)]
for t in ts: t.start()
while not (os.path.exists("whole") and os.path.exists("Z/z")): time.sleep(0.01)
open("../ready", "w").close()
for t in ts: t.join()
PY
cat > check.py <<'PY'
import os, sys
os.chdir(sys.argv[1])
a, z = int(open("A/a").read()), int(open("Z/z").read())
assert a in (z, z + 1), f"pair: a={a} z={z}"
b = open("whole", "rb").read(); assert len(b) == 4 << 20 and len(set(b)) == 1, f"rename: {len(b)} {set(b)}"
at = [d for d in "AZ" if os.path.exists(d + "/mover")]; assert len(at) == 1, f"move: {at}"
print("instant", a, z)
PY
rm -rf up stop ready; mkdir up
mnt "control=$T/ctl"
python3 writers.py mnt & W=$!
while [ ! -e ready ]; do kill -0 $W || fail "writers died"; sleep 0.02; done
for i in 1 2 3 4 5 6 7 8; do
    out=$(snap "$T/s2") || { touch stop; fail "live snapshot: $out"; }
    python3 check.py s2 || { touch stop; fail "live snapshot $i is not one instant"; }
    echo "$out"; rm -rf s2
done
touch stop; wait $W || fail "a writer failed"
ok live_snapshots_are_one_instant

# Stores into a shared mapping, never msync'ed, are in the next snapshot, by the
# file's new name and with its descriptor closed.
python3 - "$BIN" <<'PY' || fail "mapped_stores"
import mmap, os, subprocess, sys
N = 32 << 20
fd = os.open("mnt/mapped", os.O_RDWR | os.O_CREAT); os.ftruncate(fd, N)
m = mmap.mmap(fd, N); os.close(fd)
os.rename("mnt/mapped", "mnt/renamed")
for gen in range(1, 6):
    m[:] = bytes([gen]) * N
    subprocess.run([sys.argv[1], "--snapshot", "ctl", "s2"], check=True, stdout=subprocess.DEVNULL)
    got = open("s2/renamed", "rb").read()
    assert got.count(gen) == N, f"generation {gen}: {N - got.count(gen)} bytes of {N} missing"
    subprocess.run(["rm", "-rf", "s2"], check=True)
PY
ok mapped_stores

# A daemon killed in the middle leaves no snapshot under the final name, and
# the next request removes what it left.
mkdir -p s2.partial/junk; echo x > s2.partial/junk/f
out=$(snap "$T/s2") || fail "with a leftover: $out"
[ ! -e s2/junk ] && [ ! -e s2.partial ] || fail "the leftover got into the snapshot"
ok leftover_replaced
umnt
echo "$pass passed"
