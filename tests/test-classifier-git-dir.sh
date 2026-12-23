#!/bin/bash
# git_dir= (independent review of overlayfs-pipeline folder-all2, F3): the
# trash classifier ran git on whatever git directory the client's root
# `.git` named, with that directory's config: a promisor remote with ext::
# ran the client's command as the daemon's user.  With git_dir= the root
# `.git` is never read: git runs only on the named service-owned directory,
# with no global or system config, no hooks, no fsmonitor and no lazy fetch.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}
command -v git >/dev/null || { echo "SKIP git not installed"; exit 0; }
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
evil() { # $1: directory; a repository whose config runs a command on a lazy fetch
    git init -q --bare "$1"
    git -C "$1" config core.repositoryformatversion 1
    git -C "$1" config extensions.partialClone origin
    git -C "$1" config remote.origin.url "ext::sh -c touch% $T/EXECUTED% >&2"
    git -C "$1" config remote.origin.promisor true
    git -C "$1" config protocol.ext.allow always
    echo 1111111111111111111111111111111111111111 > "$1/HEAD"
    mkdir -p "$1/refs/heads"; echo 1111111111111111111111111111111111111111 > "$1/refs/heads/main"
}
# The service's repository: one committed file.
S=$T/service.git; git init -q --bare "$S"
W=$T/w; git init -q "$W"; head -c 50000 /dev/urandom > "$W/src.c"
git -C "$W" add -A; git -C "$W" -c user.name=x -c user.email=x commit -qm a; git -C "$W" push -q "$S" HEAD:refs/heads/main
fresh; evil "$T/evil"; cp "$W/src.c" up/src.c     # an upper file: its removal keeps it in the trash
mnt "trash=$T/trash,trash_max=1000000,git_dir=$S,git_refs=refs/heads/main"
echo "gitdir: $T/evil" > mnt/.git                   # the client names its own repository
echo work > mnt/new.c; rm mnt/new.c; rm mnt/src.c
for _ in $(seq 50); do c=$(getfattr --only-values -n user.trash.class trash/* 2>/dev/null | tr -d '\0' | tr '\n' ' '); case "$c" in *in-git*precious*|*precious*in-git*) break;; esac; sleep 0.1; done
[ -e EXECUTED ] && fail "the classifier ran the client's command"
case "$c" in *in-git*) ;; *) fail "git_dir: the committed file was not classified in-git from the service repository (classes: $c)";; esac
case "$c" in *precious*) ;; *) fail "git_dir: the new file was not precious (classes: $c)";; esac
ok git_dir_used_client_gitdir_ignored
umnt
# Without git_dir= the client's .git is still followed (the old worktree
# mode), but git runs without lazy fetch: the same repository runs nothing.
fresh; rm -f EXECUTED; echo data > l1/v.c
mnt "trash=$T/trash,trash_max=1000000,git_refs=HEAD"
echo "gitdir: $T/evil" > mnt/.git; echo w > mnt/n.c; rm mnt/n.c mnt/v.c; sleep 1
umnt
[ -e EXECUTED ] && fail "no git_dir: the classifier ran the client's command"
ok no_lazy_fetch
echo "$pass passed"
