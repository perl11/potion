#!/bin/sh
# test/sql/*.sql run with the sql syntax (MODE_SQL, lib/syntax-sql.y): stdout must be NAME.expected, stderr NAME.err
# (empty when missing) and the exit status NAME.rc, under the JIT and the bytecode VM. The files
# are what the sqlite3 shell prints for the same script (`sqlite3 < NAME.sql`); when the shell is
# installed the expectations are checked against it too.
# $1: the syntax library the Makefile built, empty when sqlite3 was not found
cd "$(dirname "$0")/.." || exit 1
p2=${POTION:-bin/potion}
if [ -z "$1" ]; then
    echo "skip: test/sql.sh: no sqlite3 library, syntax-sql not built"
    exit 0
fi
tmp=$(mktemp -d "${TMPDIR:-/tmp}/potion-sql.XXXXXX") || exit 1
trap 'rm -rf "$tmp"' EXIT
rc=0; n=0
check() { # what file got expected-file
    if ! cmp -s "$3" "$4"; then
        echo "not ok - $1 ($2)"; diff "$4" "$3" | head -10; rc=1; return 1
    fi
}
for f in test/sql/*.sql; do
    b=${f%.sql}
    [ -f "$b.err" ] && err="$b.err" || { err="$tmp/empty"; : > "$err"; }
    for m in -X -B; do
        n=$((n + 1))
        (cd test/sql && "../../$p2" $m "${f##*/}" > "$tmp/out" 2> "$tmp/err"; echo $? > "$tmp/rc"); rm -f test/sql/sqltest-*.db
        check "$f" "$m stdout" "$tmp/out" "$b.expected" && check "$f" "$m stderr" "$tmp/err" "$err" &&
        check "$f" "$m exit status" "$tmp/rc" "$b.rc" && echo "ok - $f ($m)"
    done
    if command -v sqlite3 >/dev/null 2>&1; then
        (cd test/sql && sqlite3 < "${f##*/}" > "$tmp/out" 2> "$tmp/err"; echo $? > "$tmp/rc"); rm -f test/sql/sqltest-*.db
        check "$f" "sqlite3 shell stdout" "$tmp/out" "$b.expected" && check "$f" "sqlite3 shell stderr" "$tmp/err" "$err" &&
        check "$f" "sqlite3 shell exit status" "$tmp/rc" "$b.rc" && echo "ok - $f (sqlite3 shell)"
    fi
done
exit $rc
