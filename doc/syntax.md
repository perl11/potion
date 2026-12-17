---
root: ..
layout: default
title: "Syntax objects"
---
{% raw %}
# Syntax objects

A `Syntax` is a parser: the built-in potion parser, or a greg grammar
compiled at runtime into a shared library.

## Class methods

| Method | Returns |
|---|---|
| `Syntax potion` | the potion parser |
| `Syntax get(name)` | the built-in syntax `name`: `"potion"` or `"sql"` (see below); else the error `Unknown syntax: NAME` |
| `Syntax compile(name, source)` | a grammar compiled from the greg source, see below |

## Instance methods

| Method | Returns |
|---|---|
| `parse(source, filename)` | the parser's result for a String or Bytes `source`; `filename` names it in error messages |
| `parsefile(path)` | `parse` of the file's contents; `Cannot open PATH` if it cannot be read |
| `name` | the name |
| `source` | the greg source (`nil` for the built-in parser) |
| `path` | the generated `.y` file (`nil` for the built-in parser) |
| `library` | the shared library path (`static` for the built-in parser) |
| `entry` | the parse entry point (`potion_parse`, or `syntax_parse`) |

The potion parser returns the AST (a `Source`), which compiles with
`compile(nil, nil)`:

    f = Syntax potion parse("3 * 4", "<x>") compile(nil, nil)
    f call                                #=> 12

## The sql syntax

`potion --sql` (or any `.sql` script) runs SQL statements the way the
sqlite3 shell does: statements end with `;`, rows print in list mode
(columns joined by `|`, NULL as empty), errors are reported like the
shell's (`Parse error near line N: ..`) and the script goes on; the exit
code is 1 after an error. The shell commands `.open FILE` and
`.backend btree|sqlite` work; the database is `:memory:` until an
`.open`. The parser is the library `libsyntax-sql`
(`lib/syntax-sql.y`), also as `Syntax get("sql")`.

    $ potion --sql
    CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT);
    INSERT INTO t (name) VALUES ('ann'), ('bob');
    SELECT * FROM t;
    1|ann
    2|bob

There are two engines. With sqlite3 (found at build time) it is the
default. The other one is potion's own B-tree engine (`lib/sqlbt.c`):
`NAME.db` is an append-only log of the tables and rows, `NAME.idx` holds
the B-trees (the rowids and every index) in 4 KiB pages; a missing or
stale `.idx` is rebuilt from the log. It is the default without sqlite3,
otherwise selected with `--sql-backend=btree` or `.backend btree`. It
covers CREATE/DROP TABLE and INDEX (also UNIQUE), INSERT, UPDATE,
DELETE, SELECT with WHERE, GROUP BY, HAVING, DISTINCT, ORDER BY,
LIMIT/OFFSET, DEFAULT values, the usual operators, functions and
aggregates, and prints the same as sqlite for that subset. Not done:
joins, subqueries, multi-column indexes, triggers, views, transactions.
Tests: `make test.sql`.

The B-tree engine is faster than sqlite on small databases and on many
small statements, and slower on range queries and scans of bigger
tables, because it copies every row out of its log. CPU seconds, best
of 3 (measured with p2, which has the same engine), sqlite 3.54 with
`synchronous=OFF` and `journal_mode=OFF` so neither engine syncs to
disk; the queries are 5000 point lookups by rowid, 5000 index lookups,
500 ranges, 20 scans with GROUP BY and 5000 updates:

| phase        | 1000 rows: sqlite | btree | 20000 rows: sqlite | btree | 80000 rows: sqlite | btree |
|--------------|------------------:|------:|-------------------:|------:|-------------------:|------:|
| insert       | 0.066 | 0.030 | 1.230 | 0.576 | 5.774 | 2.236 |
| point lookup | 0.177 | 0.090 | 0.202 | 0.106 | 0.196 | 0.127 |
| index lookup | 0.194 | 0.085 | 0.228 | 0.113 | 0.204 | 0.128 |
| range        | 0.032 | 0.024 | 0.068 | 0.133 | 0.171 | 0.493 |
| scan         | 0.011 | 0.015 | 0.079 | 0.145 | 0.313 | 0.547 |
| update       | 0.289 | 0.162 | 0.306 | 0.182 | 0.291 | 0.197 |

Inserts scale linearly; ranges and scans grow with the table, because
the B-tree engine copies every row out of its log.

## Compiling a grammar

`Syntax compile(name, source)` writes `source` to
`.potion-syntax/NAME-HASH.y` in the current directory, runs `bin/greg` (or
the installed `greg`) and `POTION_CC` with `POTION_CFLAGS` to build
`.potion-syntax/NAME-HASH.so`, and loads it. The result is cached by the hash
of the source: compiling the same grammar again only loads the library.
It needs `core/potion.h` (in the build tree) or the installed headers.

The grammar must define the entry point

    PN syntax_parse(Potion *P, PN code, char *filename)

which returns the parse result (any value). A minimal grammar that sums
integers, as in `test/misc/syntax.pn`:

    %{
    #include <string.h>
    #include "potion.h"
    #define YYSTYPE PN
    #define YY_XTYPE Potion *
    #define YY_XVAR P
    #define YY_NAME(N) sum_##N
    #define YY_INPUT(buf, result, max) { Potion *P = G->data; \
      if (P->yypos < PN_STR_LEN(P->input)) { \
        result = max; \
        if (P->yypos + max > PN_STR_LEN(P->input)) result = PN_STR_LEN(P->input) - P->yypos; \
        memcpy(buf, PN_STR_PTR(P->input) + P->yypos, result); \
        P->yypos += max; \
      } else result = 0; }
    %}
    start = - s:sum !. { $$ = P->source = s; }
    sum   = a:num '+' - b:sum { $$ = PN_NUM(PN_INT(a) + PN_INT(b)); }
          | num
    num   = < [0-9]+ > - { $$ = PN_NUM(atoi(yytext)); }
    -     = [ \t]*
    %%
    PN syntax_parse(Potion *P, PN code, char *filename) {
      GREG *G = sum_parse_new(P);
      int oldpos = P->yypos; PN oldin = P->input, oldsrc = P->source, out;
      P->yypos = 0; P->input = code; P->source = PN_NIL;
      out = sum_parse(G) ? P->source : PN_FALSE;
      sum_parse_free(G);
      P->source = oldsrc; P->yypos = oldpos; P->input = oldin;
      return out;
    }

    sum = Syntax compile("sum", GRAMMAR)
    sum parse("1 + 20 + 300", "<sum>")    #=> 321
    sum parse("1 +", "<sum>")             #=> false

On macOS the library is linked with `-undefined dynamic_lookup`, on Windows
against `libpotion.dll`. Grammar compilation is disabled in a `SANDBOX` build.
{% endraw %}
