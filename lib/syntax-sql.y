# -*- mode: antlr; tab-width:8 -*-
#
# syntax-sql.y
# SQL statements for the sql syntax (MODE_SQL: p2 --sql, potion --sql, or a .sql file).
# The same file is syn/syntax-sql.y in p2 (built with -DP2 there, where p5 embeds it: use sql { .. }).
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
# Embedded in p2 code (`use sql { .. }` in p5, compiled by core/compile.c through sql_embed):
# each statement becomes sqlquery(TEXT, LINE, NAMES, VALUES). Its parameters :x, @x (the
# variable x) and $x, $Pkg::x (the p5 scalar of that name) are the values of those variables
# where the block is (a local, an upvalue or a global: a node __sqlvar(NAME) that the
# compiler resolves), an unbound one is NULL. A query (a statement with result columns)
# returns an iterator (next: the next row as a list, undef at the end; all: the list of the
# rows; col: the list of the first column), any other statement the number of changed rows.
# An error dies.
#
# (c) 2026 perl11 org

%{
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "potion.h"
#include "internal.h"
#include "ast.h"
#include "sqlbt.h"

/* the backends: sqlite3 (when built with it) or p2's own B-tree engine (syn/sqlbt.c), which has the
   same calls, result codes and column types. The backend is chosen when a database is opened. */
#ifdef HAVE_SQLITE
#include <sqlite3.h>
static int sql_bt;        /* the open database is a sqlbt one */
#define DB(sq, bt) (sql_bt ? (bt) : (sq))
#else
#define sql_bt 1
#define DB(sq, bt) (bt)
#endif
static int sql_want_bt = -1;  /* the backend of the next open: -1 not chosen yet (.backend, --sql-backend) */
typedef void dbst;
static void *sql_db;
static int db_open(const char *path, void **db) { return DB(sqlite3_open(path, (sqlite3 **)db), sbt_open(path, (sbt_db **)db)); }
static void db_close(void *db) { (void)DB(sqlite3_close_v2((sqlite3 *)db), (sbt_close((sbt_db *)db), 0)); }
static const char *db_errmsg(void *db) { return DB(sqlite3_errmsg((sqlite3 *)db), sbt_errmsg((sbt_db *)db)); }
static int db_error_offset(void *db) { return DB(sqlite3_error_offset((sqlite3 *)db), sbt_error_offset((sbt_db *)db)); }
static int db_prepare_v2(void *db, const char *sql, int len, dbst **st, const char **tail) {
  return DB(sqlite3_prepare_v2((sqlite3 *)db, sql, len, (sqlite3_stmt **)st, tail),
            sbt_prepare((sbt_db *)db, sql, len, (sbt_stmt **)st, tail));
}
static int db_column_count(dbst *st) { return DB(sqlite3_column_count((sqlite3_stmt *)st), sbt_column_count((sbt_stmt *)st)); }
static int db_step(dbst *st) { return DB(sqlite3_step((sqlite3_stmt *)st), sbt_step((sbt_stmt *)st)); }
static void db_finalize(dbst *st) { (void)DB(sqlite3_finalize((sqlite3_stmt *)st), (sbt_finalize((sbt_stmt *)st), 0)); }
static const char *db_column_text(dbst *st, int i) {
  return DB((const char *)sqlite3_column_text((sqlite3_stmt *)st, i), sbt_column_text((sbt_stmt *)st, i));
}
static int db_column_bytes(dbst *st, int i) { return DB(sqlite3_column_bytes((sqlite3_stmt *)st, i), sbt_column_bytes((sbt_stmt *)st, i)); }

#ifdef P2 /* the calls of the embedding (use sql { .. }) */
static const char *db_column_blob(dbst *st, int i) {
  return DB((const char *)sqlite3_column_blob((sqlite3_stmt *)st, i), sbt_column_text((sbt_stmt *)st, i));
}
static int db_total_changes(void *db) { return DB(sqlite3_total_changes((sqlite3 *)db), sbt_total_changes((sbt_db *)db)); }
static int db_column_type(dbst *st, int i) { return DB(sqlite3_column_type((sqlite3_stmt *)st, i), sbt_column_type((sbt_stmt *)st, i)); }
static int64_t db_column_int64(dbst *st, int i) { return DB(sqlite3_column_int64((sqlite3_stmt *)st, i), sbt_column_int64((sbt_stmt *)st, i)); }
static double db_column_double(dbst *st, int i) { return DB(sqlite3_column_double((sqlite3_stmt *)st, i), sbt_column_double((sbt_stmt *)st, i)); }
static int db_bind_parameter_index(dbst *st, const char *n) {
  return DB(sqlite3_bind_parameter_index((sqlite3_stmt *)st, n), sbt_bind_parameter_index((sbt_stmt *)st, n));
}
static void db_bind_null(dbst *st, int i) { (void)DB(sqlite3_bind_null((sqlite3_stmt *)st, i), (sbt_bind_null((sbt_stmt *)st, i), 0)); }
static void db_bind_int64(dbst *st, int i, int64_t v) { (void)DB(sqlite3_bind_int64((sqlite3_stmt *)st, i, v), (sbt_bind_int64((sbt_stmt *)st, i, v), 0)); }
static void db_bind_int(dbst *st, int i, int v) { db_bind_int64(st, i, v); }
static void db_bind_double(dbst *st, int i, double v) { (void)DB(sqlite3_bind_double((sqlite3_stmt *)st, i, v), (sbt_bind_double((sbt_stmt *)st, i, v), 0)); }
static void db_bind_text(dbst *st, int i, const char *s, int n, int unused) {
  (void)unused;
  (void)DB(sqlite3_bind_text((sqlite3_stmt *)st, i, s, n, SQLITE_TRANSIENT), (sbt_bind_text((sbt_stmt *)st, i, s, n), 0));
}
#endif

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
static int sql_embedded; /* parsing for sql_embed: sqlquery calls, no sqlfinish */
static long sql_line(struct _GREG *G, long pos);
static PN sql_call(Potion *P, PN name, PN text, long line);
static PN sql_stmt(Potion *P, PN text, long line);
static PN sql_end(Potion *P, PN stmts);
%}

sql      = - s:stmts - end-of-input  { P->source = sql_end(P, s) }
         | - end-of-input            { P->source = sql_end(P, PN_TUP0()) }

stmts    = s1:stmt                   { $$ = s1 = PN_TUP(s1) }
           ( - s2:stmt               { $$ = s1 = PN_PUSH(s1, s2) } )*

stmt     = open | backend | statement

# the sqlite3 shell command: .open FILE (the rest of the line, trailing blanks dropped)
open     = '.open' [ \t]+ < ( !eol . )* >   { $$ = sql_call(P, PN_STR("sqlopen"), potion_str2(P, yytext, yyleng), sql_line(G, thunk->begin)) }

# .backend btree|sqlite: the engine of the next database (p2's own B-tree one, or sqlite3 when built in)
backend  = '.backend' [ \t]+ < ( !eol . )* >   { $$ = sql_call(P, PN_STR("sqlsetbackend"), potion_str2(P, yytext, yyleng), sql_line(G, thunk->begin)) }

# the text through its ';' (the shell passes that to sqlite, and an error shows it)
statement = < ( trigger | body ) ( ';' | end-of-input ) >
                                     { $$ = sql_stmt(P, potion_str2(P, yytext, yyleng), sql_line(G, thunk->begin)) }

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

/* the program: a script ends with sqlfinish(), an embedded block is the statements */
static PN sql_end(Potion *P, PN stmts) {
  if (sql_embedded) return potion_source(P, AST_BLOCK, stmts, PN_NIL, PN_NIL, 0, P->line);
  return potion_source(P, AST_CODE, PN_PUSH(stmts, sql_call(P, PN_STR("sqlfinish"), PN_NIL, 0)),
                       PN_NIL, PN_NIL, 0, P->line);
}

static PN sql_value(Potion *P, PN v, long line) {
  return potion_source(P, AST_VALUE, v, PN_NIL, PN_NIL, line, P->line);
}

/* the parameter names of the statement TEXT, as written (":x", "@x", "$x", "$Pkg::x"), each once;
   the quotes and comments of the statement are skipped */
static PN sql_params(Potion *P, PN text) {
  PN names = PN_TUP0();
  long n = PN_STR_LEN(text), i = 0, j, k;
  while (i < n) {
    const char *s = PN_STR_PTR(text); /* re-read: PN_PUSH allocates and the string may move */
    char c = s[i], q;
    if (c == '\'' || c == '"' || c == '`' || c == '[') {
      q = c == '[' ? ']' : c;
      for (i++; i < n && s[i] != q; i++) ;
      i++;
    } else if (c == '-' && i + 1 < n && s[i + 1] == '-') {
      while (i < n && s[i] != '\n') i++;
    } else if (c == '/' && i + 1 < n && s[i + 1] == '*') {
      for (i += 2; i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'); i++) ;
      i += 2;
    } else if ((c == ':' || c == '@' || c == '$') && i + 1 < n &&
               (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
      PN name;
      for (j = i + 1; j < n; j++) {
        if (isalnum((unsigned char)s[j]) || s[j] == '_') continue;
        if (c == '$' && s[j] == ':' && j + 2 < n && s[j + 1] == ':' &&
            (isalpha((unsigned char)s[j + 2]) || s[j + 2] == '_')) { j++; continue; }
        break;
      }
      name = potion_str2(P, (char *)PN_STR_PTR(text) + i, j - i);
      for (k = 0; k < (long)PN_TUPLE_LEN(names); k++) {
        PN o = PN_TUPLE_AT(names, k);
        if (PN_STR_LEN(o) == PN_STR_LEN(name) && !memcmp(PN_STR_PTR(o), PN_STR_PTR(name), PN_STR_LEN(name))) break;
      }
      if (k == (long)PN_TUPLE_LEN(names)) names = PN_PUSH(names, name);
      i = j;
    } else if (isalnum((unsigned char)c) || c == '_') {
      while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '$')) i++; /* x$y is one name */
    } else i++;
  }
  return names;
}

/* a statement: sqlexec(TEXT, LINE) in a script; sqlquery(TEXT, LINE, NAMES, (VALUES..)) embedded,
   where a value is __sqlvar(VAR) for the compiler: VAR is the name without ':' / '@', with the '$' */
static PN sql_stmt(Potion *P, PN text, long line) {
  PN names, vals, args, msg;
  PN_SIZE i;
  if (!sql_embedded) return sql_call(P, PN_STR("sqlexec"), text, line);
  names = sql_params(P, text);
  vals = PN_TUP0();
  for (i = 0; i < PN_TUPLE_LEN(names); i++) {
    PN nm = PN_TUPLE_AT(names, i), var;
    var = PN_STR_PTR(nm)[0] == '$' ? nm : potion_str2(P, (char *)PN_STR_PTR(nm) + 1, PN_STR_LEN(nm) - 1);
    vals = PN_PUSH(vals, potion_source(P, AST_MSG, PN_STR("__sqlvar"), sql_value(P, var, line), PN_NIL, line, P->line));
  }
  args = PN_TUP(sql_value(P, text, line));
  args = PN_PUSH(args, sql_value(P, PN_NUM(line), line));
  args = PN_PUSH(args, sql_value(P, names, line));
  args = PN_PUSH(args, potion_source(P, AST_LIST, vals, PN_NIL, PN_NIL, line, P->line));
  msg = potion_source(P, AST_MSG, PN_STR("sqlquery"), potion_source(P, AST_LIST, args, PN_NIL, PN_NIL, line, P->line),
                      PN_NIL, line, P->line);
  return potion_source(P, AST_EXPR, PN_TUP(msg), PN_NIL, PN_NIL, line, P->line);
}

static int sql_open(const char *path) {
  if (sql_db) db_close(sql_db); /* a live iterator keeps it until it is finalized */
  sql_db = NULL;
#ifdef HAVE_SQLITE
  sql_bt = sql_want_bt == 1;
#endif
  if (db_open(path, &sql_db) != SBT_OK) {
    fprintf(stderr, "Error: unable to open database \"%s\": %s\n", path,
            sql_db ? db_errmsg(sql_db) : "out of memory");
    if (sql_db) db_close(sql_db);
    sql_db = NULL;
    sql_errors++;
    return 0;
  }
  return 1;
}

/* the shell's context of a syntax error: the statement (whitespace as blanks) with a marker */
static void sql_error_context(const char *sql) {
  int off = db_error_offset(sql_db), len, i;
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
  dbst *st;
  int rc, i, n;
  if (!sql_db && !sql_open(":memory:")) return PN_NIL;
  while (*sql) {
    st = NULL;
    rc = db_prepare_v2(sql_db, sql, -1, &st, &tail);
    if (rc != SBT_OK) {
      fprintf(stderr, "Parse error near line %ld: %s", ln, db_errmsg(sql_db));
      sql_error_context(sql);
      fputc('\n', stderr);
      sql_errors++;
      return PN_NIL;
    }
    if (!st) { sql = tail; continue; }  /* blanks or a comment */
    n = db_column_count(st);
    while ((rc = db_step(st)) == SBT_ROW) {
      for (i = 0; i < n; i++) {
        const char *v = db_column_text(st, i);
        if (i) fputc('|', stdout);
        if (v) fwrite(v, 1, db_column_bytes(st, i), stdout);
      }
      fputc('\n', stdout);
    }
    if (rc != SBT_DONE) {
      fprintf(stderr, "Error near line %ld: %s\n", ln, db_errmsg(sql_db));
      sql_errors++;
    }
    db_finalize(st);
    sql = tail;
  }
  return PN_NIL;
}

/* the backend of the next database: the global sqlbackend (--sql-backend=NAME) once, else sqlite3
   when it is built in, else btree */
static void sql_backend_init(Potion *P) {
  PN name;
  if (sql_want_bt >= 0) return;
#ifdef HAVE_SQLITE
  sql_want_bt = 0;
#else
  sql_want_bt = 1;
#endif
  if (potion_bind(P, P->lobby, PN_STR("sqlbackend")) == PN_NIL) return;
  name = potion_send(P->lobby, PN_STR("sqlbackend"));
  if (PN_IS_STR(name) && !strcmp(PN_STR_PTR(name), "btree")) sql_want_bt = 1;
}

/* .backend btree|sqlite: closes the database, the next statement opens :memory: with that backend */
static PN sql_backend_m(Potion *P, PN cl, PN self, PN name, PN line) {
  char buf[64];
  long n = PN_STR_LEN(name);
  while (n > 0 && (PN_STR_PTR(name)[n - 1] == ' ' || PN_STR_PTR(name)[n - 1] == '\t' || PN_STR_PTR(name)[n - 1] == '\r')) n--;
  if (n >= (long)sizeof buf) n = sizeof buf - 1;
  memcpy(buf, PN_STR_PTR(name), n);
  buf[n] = 0;
  sql_backend_init(P);
  if (!strcmp(buf, "btree")) sql_want_bt = 1;
#ifdef HAVE_SQLITE
  else if (!strcmp(buf, "sqlite") || !strcmp(buf, "sqlite3")) sql_want_bt = 0;
#endif
  else {
    fprintf(stderr, "Error: unknown backend: %s\n", buf);
    sql_errors++;
    return PN_NIL;
  }
  if (sql_db) db_close(sql_db);
  sql_db = NULL;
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

#ifdef P2 /* the embedding in p5 (use sql { .. }): p2 only */
/* ---- embedded: sqlquery, the iterator, sqlglobal ---- */

static PN sql_iter_vt;

/* rc: the result of the last step; db and bt: its database and backend (a later .open may change them) */
struct sql_iter { dbst *st; int rc; void *db; int bt; };

/* the db_ calls of an iterator go to its backend */
#ifdef HAVE_SQLITE
#define SQL_WITH(it) int sql_bt_save = sql_bt; sql_bt = (it)->bt
#define SQL_END() (sql_bt = sql_bt_save)
#else
#define SQL_WITH(it) (void)(it)
#define SQL_END() (void)0
#endif

static void sql_iter_free(Potion *P, void *data) {
  struct sql_iter *it = (struct sql_iter *)data;
  SQL_WITH(it);
  if (it->st) db_finalize(it->st);
  SQL_END();
  free(it);
}

/* die with the sqlite message: p5's die when it is there (an eval catches it), else fatal */
static void sql_die(Potion *P, const char *msg) {
  char buf[512];
  snprintf(buf, sizeof buf, "SQL error: %s", msg);
  if (potion_bind(P, P->lobby, PN_STR("die")) != PN_NIL) potion_send(P->lobby, PN_STR("die"), PN_STR(buf));
  potion_fatal(buf);
}

static PN sql_column(Potion *P, dbst *st, int i) {
  switch (db_column_type(st, i)) {
    case SBT_INTEGER: {
      int64_t v = db_column_int64(st, i);
      return (v >= -(1LL << 61) && v < (1LL << 61)) ? PN_NUM(v) : potion_double(P, (double)v);
    }
    case SBT_FLOAT: return potion_double(P, db_column_double(st, i));
    case SBT_NULL:  return PN_NIL;
    default:           return potion_str2(P, (char *)db_column_blob(st, i), db_column_bytes(st, i));
  }
}

static void sql_bind(Potion *P, dbst *st, int idx, PN v) {
#ifdef PN_P5NOARG
  if (v == PN_P5NOARG) v = PN_NIL;
#endif
  if (v == PN_NIL) db_bind_null(st, idx);
  else if (PN_IS_INT(v)) db_bind_int64(st, idx, PN_INT(v));
  else if (PN_IS_DBL(v)) db_bind_double(st, idx, PN_DBL(v));
  else if (v == PN_TRUE) db_bind_int(st, idx, 1);
  else if (v == PN_FALSE) db_bind_int(st, idx, 0);
  else {
    if (!PN_IS_STR(v)) v = potion_send(v, PN_string);
    db_bind_text(st, idx, PN_STR_PTR(v), PN_STR_LEN(v), 0);
  }
}

static struct sql_iter *sql_iter_of(Potion *P, PN self) {
  return (struct sql_iter *)(intptr_t)PN_INT(((struct PNObject *)self)->ivars[0]);
}

/* the row the last step stopped at, then the next step; nil at the end (the statement is finalized) */
static PN sql_iter_row(Potion *P, struct sql_iter *it) {
  PN row;
  int i, n, err = 0;
  char buf[256];
  SQL_WITH(it);
  if (!it->st || it->rc != SBT_ROW) { SQL_END(); return PN_NIL; }
  n = db_column_count(it->st);
  row = PN_TUP0();
  for (i = 0; i < n; i++) row = PN_PUSH(row, sql_column(P, it->st, i));
  it->rc = db_step(it->st);
  if (it->rc != SBT_ROW) {
    if (it->rc != SBT_DONE) { err = 1; snprintf(buf, sizeof buf, "%s", db_errmsg(it->db)); }
    db_finalize(it->st);
    it->st = NULL;
  }
  SQL_END();
  if (err) sql_die(P, buf);
  return row;
}

static PN sql_iter_next(Potion *P, PN cl, PN self) {
  return sql_iter_row(P, sql_iter_of(P, self));
}

static PN sql_iter_all(Potion *P, PN cl, PN self) {
  struct sql_iter *it = sql_iter_of(P, self);
  PN rows = PN_TUP0(), r;
  while ((r = sql_iter_row(P, it)) != PN_NIL) rows = PN_PUSH(rows, r);
  return rows;
}

static PN sql_iter_col(Potion *P, PN cl, PN self) {
  struct sql_iter *it = sql_iter_of(P, self);
  PN vals = PN_TUP0(), r;
  while ((r = sql_iter_row(P, it)) != PN_NIL) vals = PN_PUSH(vals, PN_TUPLE_AT(r, 0));
  return vals;
}

static PN sql_iter_finish(Potion *P, PN cl, PN self) {
  struct sql_iter *it = sql_iter_of(P, self);
  SQL_WITH(it);
  if (it->st) db_finalize(it->st);
  it->st = NULL;
  SQL_END();
  return PN_NIL;
}

/* run the statement TEXT with the parameters NAMES bound to VALS: a query gives an iterator (its first
   row is already stepped to, so an error shows here), another statement the number of changed rows */
static PN sql_query(Potion *P, PN cl, PN self, PN text, PN line, PN names, PN vals) {
  dbst *st = NULL;
  struct sql_iter *it;
  PN obj;
  PN_SIZE i;
  int rc, before;
  if (!sql_db && !sql_open(":memory:")) sql_die(P, "unable to open the database");
  before = db_total_changes(sql_db);
  if (db_prepare_v2(sql_db, PN_STR_PTR(text), PN_STR_LEN(text), &st, NULL) != SBT_OK)
    sql_die(P, db_errmsg(sql_db));
  if (!st) return PN_NIL; /* only a comment */
  for (i = 0; PN_IS_TUPLE(names) && i < PN_TUPLE_LEN(names); i++) {
    int idx = db_bind_parameter_index(st, PN_STR_PTR(PN_TUPLE_AT(names, i)));
    if (idx > 0) sql_bind(P, st, idx, PN_IS_TUPLE(vals) && i < PN_TUPLE_LEN(vals) ? PN_TUPLE_AT(vals, i) : PN_NIL);
  }
  if (db_column_count(st) == 0) {
    while ((rc = db_step(st)) == SBT_ROW) ;
    if (rc != SBT_DONE) {
      char buf[256];
      snprintf(buf, sizeof buf, "%s", db_errmsg(sql_db));
      db_finalize(st);
      sql_die(P, buf);
    }
    db_finalize(st);
    return PN_NUM(db_total_changes(sql_db) - before);
  }
  it = (struct sql_iter *)malloc(sizeof *it);
  if (!it) potion_fatal("Out of memory");
  it->st = st;
  it->rc = SBT_ROW;
  it->db = sql_db;
  it->bt = sql_bt;
  obj = potion_object_new(P, PN_NIL, sql_iter_vt);
  ((struct PNObject *)obj)->ivars[0] = PN_NUM((intptr_t)it);
  potion_gc_finalizer(P, obj, sql_iter_free, it);
  it->rc = db_step(st);
  if (it->rc != SBT_ROW && it->rc != SBT_DONE) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", db_errmsg(sql_db));
    db_finalize(st);
    it->st = NULL;
    sql_die(P, buf);
  }
  if (it->rc == SBT_DONE) { db_finalize(st); it->st = NULL; }
  return obj;
}

/* a parameter that names no local or upvalue: the global of that name, else nil */
static PN sql_global(Potion *P, PN cl, PN self, PN name) {
  if (potion_bind(P, P->lobby, name) == PN_NIL) return PN_NIL;
  return potion_send(P->lobby, name);
}

static void sql_init_embedded(Potion *P) {
  if (sql_iter_vt) return;
  sql_iter_vt = potion_class(P, 0, 0, PN_TUP(PN_STR("it")));
  potion_define_global(P, PN_STR("SQLIterator"), sql_iter_vt);
  potion_method(sql_iter_vt, "next", sql_iter_next, 0);
  potion_method(sql_iter_vt, "all", sql_iter_all, 0);
  potion_method(sql_iter_vt, "col", sql_iter_col, 0);
  potion_method(sql_iter_vt, "finish", sql_iter_finish, 0);
  potion_method(P->lobby, "sqlquery", sql_query, "text=S,line=N,names=o,vals=o");
  potion_method(P->lobby, "sqlglobal", sql_global, "name=S");
  potion_method(P->lobby, "sqlopen", sql_open_m, "path=S,line=N");
  potion_method(P->lobby, "sqlsetbackend", sql_backend_m, "name=S,line=N");
}

#endif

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
  potion_method(P->lobby, "sqlsetbackend", sql_backend_m, "name=S,line=N");
  sql_backend_init(P);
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

#ifdef P2
/* the statements of an embedded SQL block (`use sql { .. }`) as an AST block for core/compile.c;
   nil on a syntax error */
PN sql_embed(Potion *P, PN code, char *filename) {
  PN r;
  sql_init_embedded(P);
  sql_embedded = 1;
  r = sql_parse(P, code, filename);
  sql_embedded = 0;
  return PN_IS_PTR(r) && PN_VTYPE(r) == PN_TSOURCE ? r : PN_NIL;
}
#endif
