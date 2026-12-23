#!/bin/bash
# A snapshot of a mount squashed to a client the daemon is not: the root is the
# client's, mode 0700, and so are the files, so the daemon can open none of them
# through the mount. The snapshot is taken all the same, and has every store the
# client made into a shared mapping before the request.
#
# The uids are those of test-folder-1-squash-owner.sh: the daemon is namespace
# root without the capabilities a real service daemon lacks, the client uid 1000
# of a subordinate-id mapped namespace.
# Asked before review-lib.sh, which goes on inside that namespace: there a
# second one cannot be mapped, and the test would always skip.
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

U=1000
chmod 755 "$T"
cat > check.py <<'PY'
import ctypes, json, mmap, os, shutil, socket, sys
PAGES = 256
def snapshot():
    # Not by a child process: closing a descriptor flushes its file.
    c = socket.socket(socket.AF_UNIX); c.connect("ctl")
    c.sendall(b"snapshot\0" + os.path.abspath("snap").encode()); c.shutdown(socket.SHUT_WR)
    r = json.loads(b"".join(iter(lambda: c.recv(65536), b"")))
    assert r["ok"], r
    assert r["mapped_flushed"], r
def pages():
    b = open("snap/map", "rb").read()
    shutil.rmtree("snap")
    return [int.from_bytes(b[p << 12:(p << 12) + 8], "little") for p in range(PAGES)]
def client(ask, tell):
    os.setgroups([]); os.setresgid(U, U, U); os.setresuid(U, U, U); os.umask(0o077)
    fd = os.open("mnt/map", os.O_RDWR | os.O_CREAT, 0o600)
    os.ftruncate(fd, PAGES << 12); m = mmap.mmap(fd, PAGES << 12)
    libc = ctypes.CDLL(None, use_errno=True); g = 0
    def fill():
        for p in range(PAGES): m[p << 12:(p << 12) + 8] = g.to_bytes(8, "little")
    while True:
        cmd = os.read(ask, 1)
        if cmd in (b"q", b""): os._exit(0)
        if cmd == b"r": # run until the next command
            os.set_blocking(ask, False)
            while True:
                g += 1; fill(); os.write(tell, g.to_bytes(8, "little"))
                try: cmd = os.read(ask, 1); break
                except BlockingIOError: pass
            os.set_blocking(ask, True); os.write(tell, bytes(8)); continue
        g += 1; fill()
        # "b": the write-back has begun and nobody waited for it.
        if cmd == b"b" and libc.sync_file_range(fd, ctypes.c_long(0), ctypes.c_long(0), 2): os._exit(3)
        os.write(tell, g.to_bytes(8, "little"))
U = int(sys.argv[1])
ask_r, ask_w = os.pipe(); tell_r, tell_w = os.pipe()
if os.fork() == 0:
    os.close(ask_w); os.close(tell_r) # so that it ends with this process
    client(ask_r, tell_w)
os.close(ask_r); os.close(tell_w)
def told():
    b = os.read(tell_r, 8); assert len(b) == 8, "the client died"
    return int.from_bytes(b, "little")
for kind in (b"d", b"b"):
    for i in range(100):
        os.write(ask_w, kind); g = told(); snapshot(); got = pages()
        assert set(got) == {g}, f"{kind} round {i}: {sum(x != g for x in got)} of {PAGES} pages are not of generation {g}"
# While the client keeps storing: no page older than the last pass it finished.
os.write(ask_w, b"r")
for i in range(20):
    g = told(); snapshot(); got = pages()
    assert min(got) >= g, f"live round {i}: a page of generation {min(got)}, {g} was finished"
os.write(ask_w, b"s")
while told(): pass
os.write(ask_w, b"q"); assert os.wait()[1] == 0
PY

for mode in 0700 0711 0755; do
    fresh; rm -f ctl; chmod 777 wd; chmod $mode up
    mnt "squash_to_uid=$U,squash_to_gid=$U,allow_other,control=$T/ctl"
    [ "$(stat -c %u:%a mnt)" = "$U:${mode#0}" ] || fail "the root is $(stat -c %u:%a mnt)"
    if [ $mode = 0700 ]; then # the fixture must deny the daemon what it is about
        ${REVIEW_WRAP} ls mnt >/dev/null 2>&1 && fail "the daemon's uid can read the root"
    fi
    python3 check.py $U || fail "root mode $mode"
    [ "$(stat -c %a up/map)" = 600 ] || fail "the file's mode"
    umnt
    ok "root_$mode"
done
echo "$pass passed"
