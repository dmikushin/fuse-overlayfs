#!/bin/bash
# Run a command in the same namespace run-parity.sh --ns gives a test: a user
# namespace that maps uid 0 to us AND the whole subordinate range, a private
# mount namespace, a private PID namespace with a fresh /proc, and a tmpfs
# TMPDIR.
#
# usage: tests/parity/ns-shell.sh <command> [args...]
#   tests/parity/ns-shell.sh id
#   tests/parity/ns-shell.sh bash -c 'setpriv --reuid=1001 --regid=1001 --clear-groups id'
# env:   PARITY_NS_TMPDIR   the tmpfs TMPDIR (default /dev/shm/parity-ns.$$)
#
# Why the mapping: a plain `unshare -r` maps only our uid, so `chown 500` or
# `setpriv --reuid=1001` fails with EINVAL. Here inner 0 is our uid and inner
# 1..N are our subordinate ids (from /etc/subuid and /etc/subgid, via
# newuidmap/newgidmap which unshare calls), so uid 1001 is a valid id inside.
#
# Why the mount helper accepts the options: inside the namespace we are uid 0,
# so fusermount3 does not take the unprivileged path -- the one that would read
# this host's malformed /etc/fuse.conf ("unknown parameter in /etc/fuse.conf at
# line 3") and refuse. Nothing is done about that file here; the daemon mounts
# as namespace root and the tests are unchanged.

set -uo pipefail

die() {
    echo "ns-shell: $*" >&2
    exit 2
}

[ $# -gt 0 ] || die "usage: ns-shell.sh <command> [args...]"
[ "$(id -u)" = 0 ] && die "already root: just run the command"

su=$(awk -F: -v u="$(id -un)" '$1 == u { print $2 ":" $3; exit }' /etc/subuid 2>/dev/null) ||
    die "cannot read /etc/subuid"
sg=$(awk -F: -v u="$(id -un)" '$1 == u { print $2 ":" $3; exit }' /etc/subgid 2>/dev/null) ||
    die "cannot read /etc/subgid"
[ -n "$su" ] || die "no subordinate uid range for $(id -un) in /etc/subuid"
[ -n "$sg" ] || die "no subordinate gid range for $(id -un) in /etc/subgid"

us=${su%%:*}
uc=${su##*:}
gs=${sg%%:*}
gc=${sg##*:}
cnt=$((uc < gc ? uc : gc))
[ "$cnt" -ge 2 ] || die "subordinate range too small: uids $uc, gids $gc"

tmp=${PARITY_NS_TMPDIR:-/dev/shm/parity-ns.$$}
mkdir -p -- "$tmp" || die "cannot create $tmp"

exec unshare \
    --map-users="0:$(id -u):1" --map-users="1:$us:$((cnt - 1))" \
    --map-groups="0:$(id -g):1" --map-groups="1:$gs:$((cnt - 1))" \
    -mp --fork --propagation private \
    bash -c '
        mount -t proc proc /proc || exit 111
        mount -t tmpfs -o mode=0755 tmpfs "$1" || exit 111
        export TMPDIR="$1"
        shift
        exec "$@"
    ' _ "$tmp" "$@"
