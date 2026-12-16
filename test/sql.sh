#!/bin/sh
# test/sql/*.sql run with the sql syntax (MODE_SQL, lib/syntax-sql.y):
# stdout must be NAME.expected, stderr NAME.err (empty when missing) and the exit status NAME.rc, under
# the bytecode VM and the JIT (when built), with each backend: its own B-tree engine, and sqlite3 when
# potion is built with it. A first line `-- backend: NAME` (or `# backend: NAME`) restricts a file to one.
# The .sql files are what the sqlite3 shell 3.54 prints for the same script (`sqlite3 < NAME.sql`); when
# a shell is installed its stdout and exit status are checked too (the wording of its error messages
# differs between versions). Carriage returns are ignored: Windows writes and checks out CRLF.
# $1: non-empty when potion is built with sqlite3
cd "$(dirname "$0")/.." || exit 1
p2=${POTION:-bin/potion}
backends=btree
[ -n "$1" ] && backends="sqlite btree"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/potion-sql.XXXXXX") || exit 1
trap 'rm -rf "$tmp"' EXIT
modes=-B
"$p2" -v | grep -q "jit=1" && modes="-B -X"
rc=0
check() { # what file got expected-file
    tr -d '\r' < "$3" > "$tmp/got"; tr -d '\r' < "$4" > "$tmp/want"
    if ! cmp -s "$tmp/got" "$tmp/want"; then
        echo "not ok - $1 ($2)"; diff "$tmp/want" "$tmp/got" | head -10; rc=1; return 1
    fi
}
clean() { rm -f test/sql/sqltest-*.db test/sql/sqltest-*.idx; }
for f in test/sql/*.sql; do
    b=${f%.*}
    only=$(sed -n -e '1s/^-- backend: *\([a-z]*\).*/\1/p' -e '1s/^# backend: *\([a-z]*\).*/\1/p' "$f")  # no \| alternation: BSD sed
    case $f in *.sql) sw=--sql ;; *) sw= ;; esac
    [ -f "$b.err" ] && err="$b.err" || { err="$tmp/empty"; : > "$err"; }
    for be in $backends; do
        [ -n "$only" ] && [ "$only" != "$be" ] && continue
        for m in $modes; do
            (cd test/sql && "../../$p2" $m $sw --sql-backend=$be "${f##*/}" > "$tmp/out" 2> "$tmp/err"; echo $? > "$tmp/rc"); clean
            check "$f" "$be $m stdout" "$tmp/out" "$b.expected" && check "$f" "$be $m stderr" "$tmp/err" "$err" &&
            check "$f" "$be $m exit status" "$tmp/rc" "$b.rc" && echo "ok - $f ($be $m)"
        done
    done
    case $f in *.sql) ;; *) continue ;; esac
    [ -n "$only" ] && [ "$only" != sqlite ] && continue
    if command -v sqlite3 >/dev/null 2>&1; then
        (cd test/sql && sqlite3 < "${f##*/}" > "$tmp/out" 2> /dev/null; echo $? > "$tmp/rc"); clean
        check "$f" "sqlite3 shell stdout" "$tmp/out" "$b.expected" &&
        check "$f" "sqlite3 shell exit status" "$tmp/rc" "$b.rc" && echo "ok - $f (sqlite3 shell)"
    fi
done
exit $rc
