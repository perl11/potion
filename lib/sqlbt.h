/* sqlbt.h - p2's own SQL engine with a disk B-tree, the sql syntax backend without sqlite3
 *
 * The API is the part of sqlite3's that syn/syntax-sql.y uses, with the same result codes and
 * column types, so the runtime calls either. See syn/sqlbt.c for the file format and the SQL.
 *
 * (c) 2026 perl11 org
 */
#ifndef SQLBT_H
#define SQLBT_H
#include <stdint.h>

#define SBT_OK       0
#define SBT_ERROR    1
#define SBT_ROW    100
#define SBT_DONE   101

#define SBT_INTEGER  1
#define SBT_FLOAT    2
#define SBT_TEXT     3
#define SBT_NULL     5

typedef struct sbt_db sbt_db;
typedef struct sbt_stmt sbt_stmt;

int sbt_open(const char *path, sbt_db **db);   /* SBT_OK, else *db holds the error (or is NULL) */
void sbt_close(sbt_db *db);                    /* statements still alive keep working on it */
const char *sbt_errmsg(sbt_db *db);
int sbt_error_offset(sbt_db *db);              /* byte offset of the error in the statement, or -1 */
int sbt_changes(sbt_db *db);
int sbt_total_changes(sbt_db *db);              /* rows changed since the open */

/* the first statement of SQL[0..len): *st is NULL when there is only blanks and comments; *tail
   is where the next statement starts */
int sbt_prepare(sbt_db *db, const char *sql, int len, sbt_stmt **st, const char **tail);
int sbt_column_count(sbt_stmt *st);
int sbt_bind_parameter_index(sbt_stmt *st, const char *name);   /* 0 when there is none */
void sbt_bind_null(sbt_stmt *st, int idx);
void sbt_bind_int64(sbt_stmt *st, int idx, int64_t v);
void sbt_bind_double(sbt_stmt *st, int idx, double v);
void sbt_bind_text(sbt_stmt *st, int idx, const char *s, int n);
int sbt_step(sbt_stmt *st);                    /* SBT_ROW, SBT_DONE or SBT_ERROR */
int sbt_column_type(sbt_stmt *st, int i);
int64_t sbt_column_int64(sbt_stmt *st, int i);
double sbt_column_double(sbt_stmt *st, int i);
const char *sbt_column_text(sbt_stmt *st, int i);   /* numbers formatted like sqlite; NULL for NULL */
int sbt_column_bytes(sbt_stmt *st, int i);
void sbt_finalize(sbt_stmt *st);

#endif
