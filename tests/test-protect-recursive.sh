#!/bin/bash
# protect= covers paths and everything below them (independent review of
# overlayfs-pipeline folder-all2, F3): with protect=config:hooks a git
# directory mounted for a client still let it write hooks/pre-commit,
# modules/sub/config, commondir and objects/info/alternates, and engine-side
# git then ran the client's command.  Now a pattern is a path ('*' one name,
# '**' one or more), protected with everything below it; a place on the way
# to a protected path cannot become a symlink, and no directory or symlink
# can be renamed there, so nothing prepared elsewhere appears under a
# protected name.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

P='config:commondir:hooks:objects/info/alternates:modules/**/config:modules/**/commondir'
fresh
mkdir -p up/hooks up/objects/info up/modules/sub up/modules/a/b up/refs/heads
echo cfg > up/config; echo alt > up/objects/info/alternates; echo m > up/modules/sub/config
echo m > up/modules/a/b/config; echo h > up/hooks/old
mnt "protect=$P"
refused() { "$@" 2>/dev/null && fail "not refused: $*"; return 0; }
refused sh -c 'echo x >> mnt/config'
refused sh -c 'echo x > mnt/commondir'                 # absent: cannot be created
refused sh -c 'echo x > mnt/hooks/pre-commit'          # below a protected directory
refused sh -c 'echo x >> mnt/hooks/old'
refused rm mnt/hooks/old
refused sh -c 'echo x >> mnt/objects/info/alternates'
refused sh -c 'echo x >> mnt/modules/sub/config'
refused sh -c 'echo x >> mnt/modules/a/b/config'        # ** spans names
refused rm mnt/modules/sub/config
refused mv mnt/modules/sub/config mnt/x
refused sh -c 'mkdir -p mnt/modules/new && echo x > mnt/modules/new/config'
refused sh -c 'echo x > mnt/modules/sub/commondir'
refused chmod 777 mnt/objects/info/alternates
refused setfattr -n user.x -v 1 mnt/modules/sub/config
refused ln mnt/modules/sub/config mnt/hl
refused ln -s /etc mnt/modules/evil                     # a symlink on the way
refused ln -s /etc mnt/hooks/x
ok protected_paths_refused
# Nothing prepared elsewhere moves under a protected name.
mkdir -p mnt/prep && echo evil > mnt/prep/config || fail "prep dir"
refused mv mnt/prep mnt/modules/prep
ln -s /etc mnt/lnk || fail "symlink outside protected places"
refused mv mnt/lnk mnt/modules/lnk
refused mv -T mnt/prep mnt/modules/sub
python3 - "$T/mnt" <<'PY' || fail "RENAME_EXCHANGE was not refused"
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
m = sys.argv[1]
r = libc.renameat2(-100, (m + "/prep").encode(), -100, (m + "/modules/sub").encode(), 2)
sys.exit(0 if r != 0 else 1)
PY
[ "$(cat up/modules/sub/config)" = m ] || fail "modules/sub/config changed"
ok prepared_not_moved_in
# What git needs stays possible: files on the way, refs, objects, index.
echo r > mnt/modules/sub/HEAD || fail "write modules/sub/HEAD"
echo i > mnt/modules/sub/index.lock && mv mnt/modules/sub/index.lock mnt/modules/sub/index || fail "rename a file into modules/sub"
mkdir -p mnt/modules/sub/objects/ab && echo o > mnt/modules/sub/objects/ab/cd || fail "objects of a module"
rm mnt/modules/sub/objects/ab/cd && rmdir mnt/modules/sub/objects/ab || fail "remove a module's object"
echo x > mnt/refs/heads/main || fail "write a ref"
echo x > mnt/HEAD && echo y > mnt/config.lock && rm mnt/config.lock || fail "other names"
mkdir mnt/objects/info/packs-dir || fail "mkdir beside alternates"
ok git_operations_allowed
umnt
[ "$(cat up/config)" = cfg ] && [ "$(cat up/objects/info/alternates)" = alt ] || fail "protected files changed"
[ ! -e up/commondir ] && [ ! -e up/hooks/pre-commit ] && [ ! -e up/modules/new/config ] || fail "protected names created"
ok upper_unchanged
# Validation: '.' and '..' and empty components are refused.
"$BIN" -o "lowerdir=$T/l1,upperdir=$T/up,workdir=$T/wd,protect=a/../b" "$T/mnt" 2>/dev/null && { umnt; fail "protect=a/../b accepted"; }
ok invalid_pattern_refused
echo "$pass passed"
