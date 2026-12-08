#!/bin/bash
# A workdir entry is never replaced: every operation that puts an entry into
# the workdir (removal via hide_node, mkdir, mknod, symlink, create over a
# whiteout, copy-up of a file, a directory and a symlink) claims its name with
# renameat2(RENAME_NOREPLACE), mkdirat, mknodat, symlinkat or O_EXCL and takes
# the next number on EEXIST. Entries are planted after the mount, on exactly
# the numbers the daemon is about to use, and must come out untouched.
. "$(dirname "$(readlink -f "$0")")/review-lib.sh"

fresh
mkdir -p l1/rmd/sub l1/cpd; echo x > l1/rmd/sub/f; echo lower > l1/rmf; echo c > l1/cpf
ln -s cpf l1/cpl; echo w > l1/wh; echo k > l1/cpd/k
mnt
for n in $(seq 1 40); do
    if [ $((n % 2)) = 0 ]; then mkdir wd/$n; echo "planted $n" > wd/$n/inside; else echo "planted $n" > wd/$n; fi
done
snap() { (cd wd && for n in $(seq 1 40); do find $n -exec stat -c '%n %i %s %Y' {} + ; cat $n $n/inside 2>/dev/null; done) | sha256sum; }
before=$(snap)
rm -rf mnt/rmd 2>err || fail "rm -rf rmd: $(cat err)"
rm -f mnt/rmf 2>err || fail "rm rmf: $(cat err)"
mkdir mnt/nd 2>err || fail "mkdir: $(cat err)"
mkfifo mnt/np 2>err || fail "mkfifo: $(cat err)"
ln -s nd mnt/ns 2>err || fail "symlink: $(cat err)"
rm -f mnt/wh && echo new > mnt/wh 2>err || fail "create over whiteout: $(cat err)"
chmod 600 mnt/cpf 2>err || fail "copy-up file: $(cat err)"
touch mnt/cpd/k2 2>err || fail "copy-up dir: $(cat err)"
chown -h 0:0 mnt/cpl 2>err || fail "copy-up symlink: $(cat err)"
[ "$(cat mnt/wh)" = new ] && [ "$(cat mnt/cpf)" = c ] && [ -d mnt/nd ] && [ -p mnt/np ] \
    && [ ! -e mnt/rmd ] && [ ! -e mnt/rmf ] || fail "operations did not take effect"
umnt
[ "$(snap)" = "$before" ] || fail "a planted workdir entry was replaced, moved or modified"
ok workdir_entries_never_replaced
echo "$pass passed"
