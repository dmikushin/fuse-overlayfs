#!/bin/bash
# Compare two run-parity.sh result files (the `.results` file of a run, one
# line per test: <PASS|FAIL|NEEDS-ROOT> <test> <seconds>) and classify the
# differences. Used to judge a C++ run against the oracle baseline.
#
# usage: tests/parity/compare.sh <oracle.results> <candidate.results>
#
# Output, one line per fact:
#   parity-defect  <test>   pass on the oracle, fail on the candidate
#   fixed          <test>   fail on the oracle, pass on the candidate
#   both-fail      <test>   fail on both (environment, section 2 of the report)
#   needs-root     <test>   not judged here (tests/parity/needs-root*.txt)
#   slower         <test>   candidate more than 3x slower and more than 2 s
#   total= passed= failed= parity_defects=

set -uo pipefail

prog=$(basename -- "$0")
if [ $# -ne 2 ]; then
    echo "usage: $prog <oracle.results> <candidate.results>" >&2
    exit 2
fi
for f in "$1" "$2"; do
    [ -r "$f" ] || {
        echo "$prog: cannot read $f" >&2
        exit 2
    }
done

declare -A ost=() cst=() osec=() csec=()
while read -r st name secs; do
    [ -n "${name:-}" ] || continue
    ost[$name]=$st
    osec[$name]=$secs
done <"$1"
while read -r st name secs; do
    [ -n "${name:-}" ] || continue
    cst[$name]=$st
    csec[$name]=$secs
done <"$2"

judged=0
passed=0
failed=0
defects=0
for name in $(printf '%s\n' "${!ost[@]}" | sort); do
    o=${ost[$name]}
    c=${cst[$name]:-MISSING}
    case $o$c in
    PASSPASS) judged=$((judged + 1)); passed=$((passed + 1)) ;;
    PASSFAIL)
        echo "parity-defect  $name"
        judged=$((judged + 1))
        failed=$((failed + 1))
        defects=$((defects + 1))
        ;;
    PASSMISSING) echo "parity-defect  $name (no result in the candidate run)" ;;
    PASS"NEEDS-ROOT") echo "parity-defect  $name (candidate could not be judged, oracle passed)" ;;
    FAILPASS) echo "fixed          $name" ;;
    FAIL"NEEDS-ROOT") echo "needs-root     $name" ;;
    FAILFAIL)
        echo "both-fail      $name"
        judged=$((judged + 1))
        failed=$((failed + 1))
        ;;
    NEEDS-ROOT*)
        echo "needs-root     $name (oracle $o, candidate $c)"
        ;;
    *) echo "note           $name oracle=$o candidate=$c" ;;
    esac
    # Timing: three times slower and more than two seconds counts as a signal,
    # the shell tests are dominated by FUSE round trips in both binaries.
    if [ "${o:0:4}" = PASS ] && [ "${c:0:4}" = PASS ]; then
        awk -v o="${osec[$name]}" -v c="${csec[$name]}" -v n="$name" \
            'BEGIN { if (c > 2 && o > 0 && c > 3 * o) printf "slower         %s oracle=%s candidate=%s\n", n, o, c }'
    fi
done
# Tests the candidate ran that the oracle list does not know about.
for name in $(printf '%s\n' "${!cst[@]}" | sort); do
    [ -n "${ost[$name]:-}" ] || echo "note           $name only in the candidate run"
done

echo "total=$judged passed=$passed failed=$failed parity_defects=$defects"
[ "$defects" -eq 0 ] && exit 0
exit 1
