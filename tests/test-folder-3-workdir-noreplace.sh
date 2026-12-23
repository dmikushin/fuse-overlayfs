#!/bin/bash
# A workdir entry is never replaced: every operation that puts an entry into
# the workdir (removal via hide_node, mkdir, mknod, symlink, create over a
# whiteout, copy-up of a file, a directory and a symlink) claims its name with
# renameat2(RENAME_NOREPLACE), mkdirat, mknodat, symlinkat or O_EXCL and takes
# the next number on EEXIST. Entries are planted after the mount, on exactly
# the numbers the daemon is about to use, and must come out untouched.
. "${REVIEW_LIB:-$(dirname -- "$0")/review-lib.sh}" || {
    echo "FAIL $0: no review-lib.sh (REVIEW_LIB='${REVIEW_LIB:-unset}', cwd $(pwd 2>/dev/null), uid $(id -u))"
    exit 1
}

fresh
mkdir -p l1/rmd/sub l1/cpd; echo x > l1/rmd/sub/f; echo lower > l1/rmf; echo c > l1/cpf
ln -s cpf l1/cpl; echo w > l1/wh; echo k > l1/cpd/k
mnt
for n in $(seq 1 40); do
    if [ $((n % 2)) = 0 ]; then mkdir wd/$n; echo "planted $n" > wd/$n/inside; else echo "planted $n" > wd/$n; fi
done
snap() { (cd wd && for n in $(seq 1 40); do find $n -exec stat -c '%n %i %s %Y' {} + ; cat $n $n/inside 2>/dev/null; done) | sha256sum; }
before=$(snap)
errs=
op() { local what=$1; shift; "$@" 2>err || errs="$errs; $what: $(cat err)"; }
op "rm -rf rmd" rm -rf mnt/rmd
op "rm rmf" rm -f mnt/rmf
op mkdir mkdir mnt/nd
op mkfifo mkfifo mnt/np
op symlink ln -s nd mnt/ns
op "create over whiteout" sh -c "rm -f mnt/wh && echo new > mnt/wh"
op "copy-up file" chmod 600 mnt/cpf
op "copy-up dir" touch mnt/cpd/k2
op "copy-up symlink" chown -h 0:0 mnt/cpl
[ -z "$errs" ] || echo "operation errors$errs"
[ "$(cat mnt/wh)" = new ] && [ "$(cat mnt/cpf)" = c ] && [ -d mnt/nd ] && [ -p mnt/np ] \
    && [ ! -e mnt/rmd ] && [ ! -e mnt/rmf ] || errs="$errs; operations did not take effect"
umnt
[ "$(snap)" = "$before" ] || fail "a planted workdir entry was replaced, moved or modified (missing: $(cd wd; for n in $(seq 1 40); do [ -e $n ] || printf '%s ' $n; done))"
[ -z "$errs" ] || fail "operations failed on planted numbers$errs"
ok workdir_entries_never_replaced
echo "$pass passed"
