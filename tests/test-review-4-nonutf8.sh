#!/bin/bash
# Review defect 4: trash paths went through from_utf8_lossy, so unlinking
# b"a\xff" kept the file named "a\u{FFFD}" (another file) or failed and wiped
# the trash.  The trash entry keeps the original name bytes.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh; mnt "trash=$T/trash"
python3 - "$T/mnt" <<'PY' || fail "nonutf8_twin: unlink failed"
import os, sys
d = sys.argv[1].encode()
open(d + b'/a\xef\xbf\xbd', 'w').write('OTHER FILE')
open(d + b'/a\xff', 'w').write('UNSAVED WORK')
os.unlink(d + b'/a\xff')
PY
python3 - "$T/trash" <<'PY' || fail "nonutf8_twin: trash does not keep a\\xff with its content"
import os, sys
t = sys.argv[1].encode()
found = [os.path.join(t, s, n) for s in os.listdir(t) for n in os.listdir(os.path.join(t, s))]
assert [os.path.basename(f) for f in found] == [b'a\xff'], found
assert open(found[0], 'rb').read() == b'UNSAVED WORK'
PY
ok nonutf8_twin
python3 - "$T/mnt" <<'PY' || fail "nonutf8_alone: unlink failed"
import os, sys
d = sys.argv[1].encode()
os.mkdir(d + b'/d\xfe')
open(d + b'/d\xfe/b\xff', 'w').write('MORE WORK')
os.unlink(d + b'/d\xfe/b\xff')
PY
python3 - "$T/trash" <<'PY' || fail "nonutf8_alone: trash lost an entry or the content"
import os, sys
t = sys.argv[1].encode()
assert len(os.listdir(t)) == 2, os.listdir(t)
assert any(os.path.exists(os.path.join(t, s, b'd\xfe', b'b\xff')) and open(os.path.join(t, s, b'd\xfe', b'b\xff'), 'rb').read() == b'MORE WORK' for s in os.listdir(t))
PY
ok nonutf8_alone
umnt
echo "$pass passed"
