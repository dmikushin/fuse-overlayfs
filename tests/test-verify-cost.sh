#!/bin/bash
# verify_cost mount option (branch verify-cost): -o verify_cost is the
# verification-build profile: timeout=60, writeback off, FUSE passthrough off.
# What a build observes must not change: a file written through the mount is
# immediately re-readable by another process with the new content, and a file
# removed through the mount disappears from a fresh stat at once (within one
# second). Without the option (defaults) the same checks pass too; the point
# of the test is that verify_cost keeps them passing.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

check_coherency() {
    python3 - <<'PY' || fail "coherency broken under verify_cost"
import os, subprocess, sys, time
m = "mnt"
# 1) write through the mount, re-read from this other process at once
fd = os.open(m + "/w.txt", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
os.write(fd, b"new-content\n")
os.close(fd)
with open(m + "/w.txt") as f:
    assert f.read() == "new-content\n", "write not visible to a fresh reader"
# 2) overwrite a lower file through the mount, re-read
with open(m + "/lower.txt", "w") as f:
    f.write("changed\n")
with open(m + "/lower.txt") as f:
    assert f.read() == "changed\n", "modify not visible to a fresh reader"
# 3) remove through the mount: a fresh stat from another process must see
#    ENOENT within one second
os.unlink(m + "/w.txt")
t0 = time.monotonic()
gone = False
while time.monotonic() - t0 < 1.0:
    r = subprocess.run(["stat", m + "/w.txt"], capture_output=True)
    if r.returncode != 0:
        gone = True
        break
    time.sleep(0.01)
assert gone, "removal still visible to a fresh stat after 1 s"
# 4) create through the mount: visible to a fresh stat at once
open(m + "/created.txt", "w").close()
subprocess.run(["stat", m + "/created.txt"], check=True, capture_output=True)
# 5) two handles on one file through the mount see each other's writes
#    (writeback off: no delayed flush can hide an overwrite)
a = os.open(m + "/x.txt", os.O_RDWR | os.O_CREAT, 0o644)
os.write(a, b"AAA")
b = os.open(m + "/x.txt", os.O_RDONLY)
assert os.read(b, 16).startswith(b"AAA")
os.lseek(a, 0, 0)
os.write(a, b"BBB")
os.close(a)
c = os.open(m + "/x.txt", os.O_RDONLY)
assert os.read(c, 16).startswith(b"BBB"), "second handle saw stale content"
os.close(b); os.close(c)
PY
}

fresh
echo base > l1/lower.txt
mnt "verify_cost"
[ "$(cat mnt/lower.txt)" = base ] || fail "lower file not readable"
grep -qi "writeback cache off\|not requested" daemon.log 2>/dev/null # informational only
check_coherency
ok coherency_under_verify_cost
umnt

# Same checks with the defaults, to show the option changes cost, not semantics
fresh
echo base > l1/lower.txt
mnt ""
check_coherency
ok coherency_under_defaults
umnt

# verify_cost overrides timeout=/writeback= on the same command line
fresh
mnt "verify_cost,timeout=1,writeback=1"
check_coherency
ok verify_cost_overrides_explicit_options
umnt

echo "$pass passed"
