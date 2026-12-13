#!/bin/bash
# The mode of a created object is the caller's mode minus the CALLER's umask
# (FUSE_DONT_MASK: the kernel leaves the umask to the filesystem), never the
# daemon's process umask. The daemon inherited e.g. umask 0077 from sudo and
# every file an agent created came out 0600 (unreadable by the agent without
# squash), or umask 0022 and an agent's umask 0077 files came out 0644.
# Checked for create, create over a removed name, mkdir, mkdir over a removed
# name, mknod (fifo) and copy-up, with the cap set.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

check() { # PATH WANT WHAT
    local m u; m=$(stat -c %a "mnt/$1"); u=$(stat -c %a "up/$1")
    [ "$m" = "$2" ] && [ "$u" = "$2" ] || fail "$3: $1 mode mount=$m upper=$u, want $2"
}
run() { # DAEMON_UMASK CALLER_UMASK FILE_MODE DIR_MODE
    fresh
    echo l > l1/lf; chmod 0644 l1/lf
    (umask "$1"; mnt "max_upper_bytes=8388608"; echo "$DPID" > dpid)
    DPID=$(cat dpid)
    (
        umask "$2"; cd mnt
        echo a > f; echo a > r; rm r; echo b > r
        mkdir d; mkdir e; rmdir e; mkdir e; mkfifo p
        echo more >> lf
    ) || fail "operations under daemon umask $1, caller umask $2"
    check f "$3" "create"; check r "$3" "create over removed name"
    check d "$4" "mkdir"; check e "$4" "mkdir over removed name"; check p "$3" "mknod fifo"
    check lf 644 "copy-up"
    umnt
    ok "daemon_umask_$1_caller_umask_$2"
}
run 077 022 644 755
run 022 077 600 700
echo "$pass passed"
