# -*- mode: antlr; tab-width:8 -*-
#
# syntax-sql.y
# SQL statements for the sql syntax (MODE_SQL: p2 --sql, potion --sql, or a .sql file).
# The same file is lib/syntax-sql.y in potion (libsyntax-sql there, built without -DP2).
#
# A program is a script as the sqlite3 shell reads it: SQL statements ended by ';' and
# the shell command .open FILE. Each statement is compiled to a call of the native
# sqlexec(TEXT, LINE), which runs it with sqlite3 on the current database (":memory:"
# until a .open) and prints its rows like the shell's list mode (columns joined by '|',
# NULL as ""). Errors are reported like the shell ("Parse error near line N: ..",
# "Error near line N: ..") and the program goes on; the final sqlfinish() exits with 1
# when there was one. sqlite parses the SQL itself: the grammar only splits the script
# into statements, so the quotes ('..', "..", [..], `..`) and comments (-- .., /* .. */)
# do not end one at a ';' inside them, and CREATE TRIGGER .. END; is one statement.
#
# (c) 2026 perl11 org

%{
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sqlite3.h>
#include "potion.h"
#include "internal.h"
#include "ast.h"

#undef PN_AST
#undef PN_AST2
#define PN_AST(T, A)        potion_source(P, AST_##T, A, PN_NIL, PN_NIL, G->lineno, P->line)
#define PN_AST2(T, A, B)    potion_source(P, AST_##T, A, B, PN_NIL, G->lineno, P->line)

#define YYSTYPE PN
#define YY_XTYPE Potion *
#define YY_XVAR P
#define YY_NAME(N) sql_code_##N

#define YY_INPUT(buf, result, max) { \
  YY_XTYPE P = G->data; \
  if (P->yypos < PN_STR_LEN(P->input)) { \
    result = max; \
    if (P->yypos + max > PN_STR_LEN(P->input)) \
      result = (PN_STR_LEN(P->input) - P->yypos); \
    PN_MEMCPY_N(buf, PN_STR_PTR(P->input) + P->yypos, char, result); \
    if (result < max) ((char *)buf)[result] = 0; \
    P->yypos += max; \
  } else { \
    result = 0; \
  } \
}

#define YY_ERROR(msg) fprintf(stderr, "%s near line %d of %s\n", msg, G->lineno + 1, G->filename)

/* the actions run after the parse, in source order: the line of a statement is counted
   from the buffer offset of its text (incrementally, from the previous statement) */
static long sql_line_pos, sql_line_no;
static long sql_line(struct _GREG *G, long pos);
static PN sql_call(Potion *P, PN name, PN text, long line);
%}

sql      = - s:stmts - end-of-input  { P->source = PN_AST(CODE, PN_PUSH(s, sql_call(P, PN_STR("sqlfinish"), PN_NIL, 0))) }
         | - end-of-input            { P->source = PN_AST(CODE, PN_TUP(sql_call(P, PN_STR("sqlfinish"), PN_NIL, 0))) }

stmts    = s1:stmt                   { $$ = s1 = PN_TUP(s1) }
           ( - s2:stmt               { $$ = s1 = PN_PUSH(s1, s2) } )*

stmt     = open | statement

# the sqlite3 shell command: .open FILE (the rest of the line, trailing blanks dropped)
open     = '.open' [ \t]+ < ( !eol . )* >   { $$ = sql_call(P, PN_STR("sqlopen"), potion_str2(P, yytext, yyleng), sql_line(G, thunk->begin)) }

# the text through its ';' (the shell passes that to sqlite, and an error shows it)
statement = < ( trigger | body ) ( ';' | end-of-input ) >
                                     { $$ = sql_call(P, PN_STR("sqlexec"), potion_str2(P, yytext, yyleng), sql_line(G, thunk->begin)) }

body     = ( quoted | comment | !';' . )+

# CREATE [TEMP|TEMPORARY] TRIGGER .. BEGIN stmt; .. END: the ';' of the inner statements
# (whole words are consumed at once, so `legend;` is no END, and CASE .. END nests)
trigger  = CREATE w ( TEMPORARY w | TEMP w )? TRIGGER
           ( quoted | comment | case | !( END ws* ( ';' | end-of-input ) ) ( idrest+ | . ) )* END ws*
case     = CASE ( quoted | comment | case | !END ( idrest+ | . ) )* END

quoted   = "'" ( "''" | !"'" . )* "'"
         | '"' ( '"' '"' | !'"' . )* '"'   # not '""': greg emits it as the C string "" "" (empty)
         | '[' ( !']' . )* ']'
         | '`' ( '``' | !'`' . )* '`'
comment  = '--' ( !eol . )*
         | '/*' ( !'*/' . )* '*/'?

# keywords are case insensitive and not the start of a longer identifier
CREATE    = [Cc][Rr][Ee][Aa][Tt][Ee] !idrest
TEMP      = [Tt][Ee][Mm][Pp] !idrest
TEMPORARY = [Tt][Ee][Mm][Pp][Oo][Rr][Aa][Rr][Yy] !idrest
TRIGGER   = [Tt][Rr][Ii][Gg][Gg][Ee][Rr] !idrest
CASE      = [Cc][Aa][Ss][Ee] !idrest
END       = [Ee][Nn][Dd] !idrest
idrest    = [A-Za-z0-9_$]
w         = ws+

# between statements: blanks, comments and empty statements
-        = ( ws | comment | ';' )*
ws       = [ \t\f\v] | eol
eol      = '\r\n' | '\n' | '\r'
end-of-input = !.

%%

/* ---- the runtime: sqlexec, sqlopen, sqlfinish (lobby methods, defined by sql_parse) ---- */

static sqlite3 *sql_db;
static int sql_errors;

static long sql_line(struct _GREG *G, long pos) {
  long i;
  if (pos < sql_line_pos) sql_line_pos = 0, sql_line_no = 1;
  for (i = sql_line_pos; i < pos; i++)
    if (G->buf[i] == '\n' || (G->buf[i] == '\r' && G->buf[i + 1] != '\n')) sql_line_no++;
  sql_line_pos = pos;
  return sql_line_no;
}

/* NAME(TEXT, LINE) as an expression statement; sqlfinish() has no arguments */
static PN sql_call(Potion *P, PN name, PN text, long line) {
  PN args = PN_TUP0(), msg;
  if (text != PN_NIL) {
    PN_PUSH(args, potion_source(P, AST_VALUE, text, PN_NIL, PN_NIL, line, P->line));
    PN_PUSH(args, potion_source(P, AST_VALUE, PN_NUM(line), PN_NIL, PN_NIL, line, P->line));
  }
  msg = potion_source(P, AST_MSG, name, potion_source(P, AST_LIST, args, PN_NIL, PN_NIL, line, P->line),
                      PN_NIL, line, P->line);
  return potion_source(P, AST_EXPR, PN_TUP(msg), PN_NIL, PN_NIL, line, P->line);
}

static int sql_open(const char *path) {
  if (sql_db) sqlite3_close(sql_db);
  sql_db = NULL;
  if (sqlite3_open(path, &sql_db) != SQLITE_OK) {
    fprintf(stderr, "Error: unable to open database \"%s\": %s\n", path,
            sql_db ? sqlite3_errmsg(sql_db) : "out of memory");
    if (sql_db) sqlite3_close(sql_db);
    sql_db = NULL;
    sql_errors++;
    return 0;
  }
  return 1;
}

/* the shell's context of a syntax error: the statement (whitespace as blanks) with a marker */
static void sql_error_context(const char *sql) {
  int off = sqlite3_error_offset(sql_db), len, i;
  if (off < 0) return;
  while (off > 50) {
    off--; sql++;
    while ((sql[0] & 0xc0) == 0x80) { sql++; off--; }
  }
  len = strlen(sql);
  if (len > 78) {
    len = 78;
    while (len > 0 && (sql[len] & 0xc0) == 0x80) len--;
  }
  fputs("\n  ", stderr);
  for (i = 0; i < len; i++) fputc(sql[i] == ' ' || (sql[i] >= '\t' && sql[i] <= '\r') ? ' ' : sql[i], stderr);
  if (off < 25) fprintf(stderr, "\n  %*s^--- error here", off, "");
  else fprintf(stderr, "\n  %*serror here ---^", off - 14, "");
}

/* run the statements of TEXT, print their rows; the sqlite calls do not allocate p2 objects,
   so the text pointer stays valid */
static PN sql_exec(Potion *P, PN cl, PN self, PN text, PN line) {
  const char *sql = PN_STR_PTR(text), *tail;
  long ln = PN_INT(line);
  sqlite3_stmt *st;
  int rc, i, n;
  if (!sql_db && !sql_open(":memory:")) return PN_NIL;
  while (*sql) {
    st = NULL;
    rc = sqlite3_prepare_v2(sql_db, sql, -1, &st, &tail);
    if (rc != SQLITE_OK) {
      fprintf(stderr, "Parse error near line %ld: %s", ln, sqlite3_errmsg(sql_db));
      sql_error_context(sql);
      fputc('\n', stderr);
      sql_errors++;
      return PN_NIL;
    }
    if (!st) { sql = tail; continue; }  /* blanks or a comment */
    n = sqlite3_column_count(st);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      for (i = 0; i < n; i++) {
        const unsigned char *v = sqlite3_column_text(st, i);
        if (i) fputc('|', stdout);
        if (v) fwrite(v, 1, sqlite3_column_bytes(st, i), stdout);
      }
      fputc('\n', stdout);
    }
    if (rc != SQLITE_DONE) {
      fprintf(stderr, "Error near line %ld: %s\n", ln, sqlite3_errmsg(sql_db));
      sql_errors++;
    }
    sqlite3_finalize(st);
    sql = tail;
  }
  return PN_NIL;
}

static PN sql_open_m(Potion *P, PN cl, PN self, PN path, PN line) {
  char buf[1024];
  long n = PN_STR_LEN(path);
  while (n > 0 && (PN_STR_PTR(path)[n - 1] == ' ' || PN_STR_PTR(path)[n - 1] == '\t')) n--;
  if (n >= (long)sizeof buf) n = sizeof buf - 1;
  memcpy(buf, PN_STR_PTR(path), n);
  buf[n] = 0;
  sql_open(buf);
  return PN_NIL;
}

/* the end of the program: like the shell, exit with 1 when a statement failed */
static PN sql_finish(Potion *P, PN cl, PN self) {
  fflush(stdout);
  if (sql_errors) exit(1);
  return PN_NIL;
}

PN sql_parse(Potion *P, PN code, char *filename) {
  GREG *G = YY_NAME(parse_new)(P);
  struct PNParseRoot root;
  int oldyypos = P->yypos;
  PN oldinput = P->input;
  PN oldsource = P->source;
  potion_method(P->lobby, "sqlexec", sql_exec, "text=S,line=N");
  potion_method(P->lobby, "sqlopen", sql_open_m, "path=S,line=N");
  potion_method(P->lobby, "sqlfinish", sql_finish, 0);
  P->yypos = 0;
  P->input = code;
  P->source = PN_NIL;
  sql_line_pos = 0; sql_line_no = 1;
  G->filename = filename;
  root.ss = &G->ss; root.vals = &G->vals; root.nvals = &G->valslen;
  root.prev = P->parse_roots;
#ifdef P2 /* the p2 parse root also unwinds a die inside an action */
  root.abort = NULL; root.parse = NULL;
#endif
  P->parse_roots = &root;
  (void)yyerror; /* it reads a FILE: the input is a string here */
  if (!YY_NAME(parse)(G)) {
    YY_ERROR("** Syntax error");
    P->source = PN_NIL;
  }
  P->parse_roots = root.prev;
  YY_NAME(parse_free)(G);
  code = P->source;
  P->source = oldsource;
  P->yypos = oldyypos;
  P->input = oldinput;
  return code ? code : potion_error(P, PN_STR("sql: syntax error"), 0, 0, PN_NIL);
}
