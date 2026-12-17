/* sqlbt.c - p2's own SQL engine with a disk B-tree, the sql syntax backend without sqlite3
 *
 * Files: a database NAME.db (or any name) is two files. NAME.db is an append-only log of
 * records: the catalog (create/drop table and index) and the rows (a row record per insert or
 * update, a delete record per delete), so it alone can rebuild everything. NAME.idx holds the
 * B+trees in 4 KiB pages: one per table, keyed by rowid, pointing at the row record's offset in
 * the .db file, and one per index, keyed by (value, rowid). Page 0 of the .idx file records the
 * size of the .db file it reflects and the root page of each tree; when it does not match (the
 * .idx file is missing, or a crash came between the two writes) it is rebuilt from the log.
 * Every statement writes through to both files; there are no transactions. ":memory:" (and "")
 * keep both in memory.
 *
 * SQL: CREATE TABLE [IF NOT EXISTS] t (col [type] [PRIMARY KEY] [constraints..], ..),
 * DROP TABLE [IF EXISTS] t, CREATE [UNIQUE] INDEX [IF NOT EXISTS] i ON t (col),
 * DROP INDEX [IF EXISTS] i, INSERT INTO t [(cols)] VALUES (..), (..),
 * SELECT [DISTINCT] *|expr [AS name], .. [FROM t] [WHERE e] [GROUP BY e, ..] [HAVING e]
 * [ORDER BY e [ASC|DESC], ..] [LIMIT n [OFFSET m]], UPDATE t SET col = e, .. [WHERE e],
 * DELETE FROM t [WHERE e]. Expressions: literals, columns (also t.col and rowid), parameters
 * (?, ?N, :x, @x, $x), - + ~ NOT, || * / % + - << >> & | < <= > >= = == != <> IS [NOT]
 * [NOT] IN (..) [NOT] BETWEEN [NOT] LIKE ISNULL NOTNULL IS [NOT] NULL AND OR, CASE, CAST and
 * the functions count sum total avg min max abs length lower upper coalesce ifnull nullif
 * typeof substr round trim ltrim rtrim replace instr. Values are INTEGER, REAL, TEXT and NULL
 * with sqlite's type affinity of columns, its comparison order and its number formatting, so
 * a script in this subset prints the same as with sqlite3. A WHERE conjunct col = / < / <= /
 * > / >= / BETWEEN constant on the rowid (INTEGER PRIMARY KEY) or an indexed column is a range
 * of that tree; anything else scans the table in rowid order.
 *
 * (c) 2026 perl11 org
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#define ftruncate _chsize
#define open _open
#define close _close
#define read _read
#define write _write
#define lseek _lseeki64
#ifndef O_BINARY
#define O_BINARY _O_BINARY
#endif
#else
#include <unistd.h>
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif
#include "sqlbt.h"

#define PAGE 4096
#define MAXNAME 63
#define TXTKEY 52     /* text bytes of an index key; a longer text is compared by its prefix */

/* ------------------------------------------------------------------ values */

typedef struct { int t; int64_t i; double r; char *s; int n; } V;  /* t: SBT_INTEGER, FLOAT, TEXT, NULL */

static V v_null(void) { V v; memset(&v, 0, sizeof v); v.t = SBT_NULL; return v; }
static V v_int(int64_t i) { V v = v_null(); v.t = SBT_INTEGER; v.i = i; return v; }
static V v_real(double r) { V v = v_null(); v.t = SBT_FLOAT; v.r = r; return v; }
static V v_text(const char *s, int n) {
  V v = v_null();
  v.t = SBT_TEXT;
  v.s = (char *)malloc(n + 1);
  if (n) memcpy(v.s, s, n);
  v.s[n] = 0;
  v.n = n;
  return v;
}
static V v_take(char *s, int n) { V v = v_null(); v.t = SBT_TEXT; v.s = s; v.n = n; return v; }
static void v_free(V *v) { if (v->t == SBT_TEXT) free(v->s); v->t = SBT_NULL; v->s = NULL; }
static V v_copy(V v) { return v.t == SBT_TEXT ? v_text(v.s, v.n) : v; }

/* sqlite's number text: 15 significant digits when they read back as the same double, else 17 (trailing
   zeros dropped); an integral value keeps ".0". sqlite rounds its 17 digits with its own decimal
   conversion, which can differ from this correctly rounded one in the last digit. */
static void fmt_real(double r, char *buf, int size) {
  char *e;
  if (isnan(r)) { snprintf(buf, size, "%s", ""); return; }
  if (isinf(r)) { snprintf(buf, size, "%s", r < 0 ? "-Inf" : "Inf"); return; }
  if (r == 0) r = 0; /* -0.0 prints as 0.0 */
  snprintf(buf, size, "%.15g", r);
  if (strtod(buf, NULL) != r) {
    char *m, *z;
    snprintf(buf, size, "%.17g", r);
    m = strchr(buf, 'e');
    if (strchr(buf, '.')) {   /* drop the zeros at the end of the digits */
      z = m ? m : buf + strlen(buf);
      e = z;
      while (z > buf && z[-1] == '0') z--;
      if (z > buf && z[-1] == '.') z++;
      memmove(z, e, strlen(e) + 1);
    }
  }
  if (strchr(buf, '.') || strchr(buf, 'n') || strchr(buf, 'N')) return;
  e = strchr(buf, 'e');
  if (e) {
    char tail[32];
    snprintf(tail, sizeof tail, "%s", e);
    snprintf(e, size - (e - buf), ".0%s", tail);
  } else {
    size_t l = strlen(buf);
    snprintf(buf + l, size - l, ".0");
  }
}

/* the text of a value (numbers formatted); the caller frees */
static char *v_str(V v, int *len) {
  char buf[64];
  switch (v.t) {
    case SBT_INTEGER: snprintf(buf, sizeof buf, "%lld", (long long)v.i); break;
    case SBT_FLOAT: fmt_real(v.r, buf, sizeof buf); break;
    case SBT_TEXT: {
      char *s = (char *)malloc(v.n + 1);
      memcpy(s, v.s, v.n + 1);
      if (len) *len = v.n;
      return s;
    }
    default: buf[0] = 0;
  }
  if (len) *len = strlen(buf);
  return strdup(buf);
}

/* text as a number: the whole text (blanks around allowed) is an integer or real: 1/2, else 0 */
static int text_num(const char *s, int n, int64_t *ip, double *rp) {
  char buf[64], *end;
  int i = 0, j = n, isreal = 0, k;
  while (i < j && isspace((unsigned char)s[i])) i++;
  while (j > i && isspace((unsigned char)s[j - 1])) j--;
  if (i == j || j - i >= (int)sizeof buf) return 0;
  memcpy(buf, s + i, j - i);
  buf[j - i] = 0;
  for (k = 0; buf[k]; k++) if (buf[k] == '.' || buf[k] == 'e' || buf[k] == 'E') isreal = 1;
  if (!isreal) {
    long long v;
    errno = 0;
    v = strtoll(buf, &end, 10);
    if (*end == 0 && errno == 0 && end != buf && (isdigit((unsigned char)buf[0]) || buf[1])) { *ip = v; return 1; }
  }
  errno = 0;
  *rp = strtod(buf, &end);
  if (*end == 0 && end != buf && !(buf[0] == 'i' || buf[0] == 'I' || buf[0] == 'n' || buf[0] == 'N' ||
                                   ((buf[0] == '-' || buf[0] == '+') && !isdigit((unsigned char)buf[1]) && buf[1] != '.')))
    return 2;
  return 0;
}

/* the numeric value of a value in arithmetic: the longest numeric prefix of a text, NULL stays */
static V v_numeric(V v) {
  if (v.t == SBT_TEXT) {
    char buf[64], *end;
    int n = v.n < 63 ? v.n : 63, isreal = 0, i;
    long long iv;
    double rv;
    memcpy(buf, v.s, n);
    buf[n] = 0;
    rv = strtod(buf, &end);
    if (end == buf) return v_int(0);
    for (i = 0; buf + i < end; i++) if (buf[i] == '.' || buf[i] == 'e' || buf[i] == 'E') isreal = 1;
    if (isreal) return v_real(rv);
    iv = strtoll(buf, NULL, 10);
    return v_int(iv);
  }
  return v;
}

static int is_true(V v) {
  V n = v_numeric(v);
  if (n.t == SBT_NULL) return 0;
  return n.t == SBT_INTEGER ? n.i != 0 : n.r != 0;
}

/* sqlite's order of values: NULL < numbers < text */
static int v_cmp(V a, V b) {
  int ca = a.t == SBT_NULL ? 0 : a.t == SBT_TEXT ? 2 : 1;
  int cb = b.t == SBT_NULL ? 0 : b.t == SBT_TEXT ? 2 : 1;
  if (ca != cb) return ca < cb ? -1 : 1;
  if (ca == 0) return 0;
  if (ca == 1) {
    if (a.t == SBT_INTEGER && b.t == SBT_INTEGER) return a.i < b.i ? -1 : a.i > b.i;
    {
      double x = a.t == SBT_INTEGER ? (double)a.i : a.r, y = b.t == SBT_INTEGER ? (double)b.i : b.r;
      return x < y ? -1 : x > y;
    }
  }
  {
    int n = a.n < b.n ? a.n : b.n, c = memcmp(a.s, b.s, n);
    if (c) return c < 0 ? -1 : 1;
    return a.n < b.n ? -1 : a.n > b.n;
  }
}

/* column affinity, from the declared type (sqlite's rules) */
enum { AFF_NONE, AFF_TEXT, AFF_NUMERIC, AFF_INTEGER, AFF_REAL };
static int has_word(const char *t, const char *w) {
  size_t n = strlen(w);
  for (; *t; t++) if (strncasecmp(t, w, n) == 0) return 1;
  return 0;
}
static int type_affinity(const char *type) {
  if (!type || !*type) return AFF_NONE;
  if (has_word(type, "INT")) return AFF_INTEGER;
  if (has_word(type, "CHAR") || has_word(type, "CLOB") || has_word(type, "TEXT")) return AFF_TEXT;
  if (has_word(type, "BLOB")) return AFF_NONE;
  if (has_word(type, "REAL") || has_word(type, "FLOA") || has_word(type, "DOUB")) return AFF_REAL;
  return AFF_NUMERIC;
}
static V apply_affinity(V v, int aff) {
  if (aff == AFF_TEXT && (v.t == SBT_INTEGER || v.t == SBT_FLOAT)) {
    int n;
    char *s = v_str(v, &n);
    return v_take(s, n);
  }
  if ((aff == AFF_NUMERIC || aff == AFF_INTEGER || aff == AFF_REAL) && v.t == SBT_TEXT) {
    int64_t i;
    double r;
    int k = text_num(v.s, v.n, &i, &r);
    if (k == 1) { v_free(&v); v = v_int(i); }
    else if (k == 2) {
      v_free(&v);
      if (aff != AFF_REAL && r == (double)(int64_t)r && fabs(r) < 9.2e18) v = v_int((int64_t)r);
      else v = v_real(r);
    }
  }
  if (aff == AFF_REAL && v.t == SBT_INTEGER) v = v_real((double)v.i);
  if ((aff == AFF_INTEGER || aff == AFF_NUMERIC) && v.t == SBT_FLOAT && v.r == (double)(int64_t)v.r && fabs(v.r) < 9.2e18)
    v = v_int((int64_t)v.r);
  return v;
}

/* ------------------------------------------------------------------ growable buffers */

typedef struct { unsigned char *p; size_t n, cap; } Buf;
static void buf_need(Buf *b, size_t more) {
  if (b->n + more > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 4096;
    while (cap < b->n + more) cap *= 2;
    b->p = (unsigned char *)realloc(b->p, cap);
    if (!b->p) { fputs("sqlbt: out of memory\n", stderr); exit(1); }
    b->cap = cap;
  }
}
static void buf_put(Buf *b, const void *d, size_t n) { buf_need(b, n); memcpy(b->p + b->n, d, n); b->n += n; }
static void buf_u8(Buf *b, int c) { unsigned char x = (unsigned char)c; buf_put(b, &x, 1); }
static void buf_u32(Buf *b, uint32_t v) { unsigned char x[4] = { v, v >> 8, v >> 16, v >> 24 }; buf_put(b, x, 4); }
static void buf_i64(Buf *b, int64_t v) { int k; for (k = 0; k < 8; k++) buf_u8(b, (int)((uint64_t)v >> (8 * k))); }
static void buf_str(Buf *b, const char *s) { buf_put(b, s, strlen(s) + 1); }
static uint32_t get_u32(const unsigned char *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static int64_t get_i64(const unsigned char *p) { uint64_t v = 0; int k; for (k = 7; k >= 0; k--) v = (v << 8) | p[k]; return (int64_t)v; }
static void put_u32(unsigned char *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put_i64(unsigned char *p, int64_t v) { int k; for (k = 0; k < 8; k++) p[k] = (unsigned char)((uint64_t)v >> (8 * k)); }

/* ------------------------------------------------------------------ the database */

typedef struct Col { char name[MAXNAME + 1]; char type[64]; int aff, ipk, uniq; V def; } Col;  /* def: DEFAULT */
typedef struct Index { char name[MAXNAME + 1]; int col, unique; uint32_t root; struct Table *tab; } Index;
typedef struct Table {
  char name[MAXNAME + 1];
  int ncols, ipk;          /* ipk: the INTEGER PRIMARY KEY column (the rowid), or -1 */
  Col *cols;
  uint32_t root;
  Index **idx; int nidx;
} Table;

struct sbt_db {
  int dbfd, idxfd;         /* -1: in memory */
  Buf log;                 /* the .db file */
  unsigned char *pages;    /* the .idx file */
  uint32_t npages, cap;     /* pages in use, allocated */
  Table **tabs; int ntabs;
  char err[512]; int erroff;
  int changes, total;
  int refs;                /* the open handle and the live statements */
  int closed;
};

static void db_err(sbt_db *db, int off, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void db_err(sbt_db *db, int off, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(db->err, sizeof db->err, fmt, ap);
  va_end(ap);
  db->erroff = off;
}

static int write_at(int fd, int64_t off, const void *p, size_t n) {
  if (fd < 0) return 1;
  if (lseek(fd, off, SEEK_SET) < 0) return 0;
  while (n) {
    long w = write(fd, p, n);
    if (w <= 0) return 0;
    p = (const char *)p + w; n -= w;
  }
  return 1;
}

static unsigned char *pg(sbt_db *db, uint32_t no) { return db->pages + (size_t)no * PAGE; }
static void pg_write(sbt_db *db, uint32_t no) { write_at(db->idxfd, (int64_t)no * PAGE, pg(db, no), PAGE); }
static uint32_t pg_new(sbt_db *db) {
  if (db->npages >= db->cap) { /* doubling: growing by one page copied the whole index at every new page */
    uint32_t cap = db->cap ? db->cap * 2 : 64;
    unsigned char *np = (unsigned char *)realloc(db->pages, (size_t)cap * PAGE);
    if (!np) { fputs("sqlbt: out of memory\n", stderr); exit(1); }
    db->pages = np; db->cap = cap;
  }
  memset(pg(db, db->npages), 0, PAGE);
  return db->npages++;
}

/* page 0: "P2SQLIX1", npages u32, size of the .db it reflects i64, ntrees u32, then (name[64], root u32) */
static void hdr_write(sbt_db *db) {
  unsigned char *p = pg(db, 0);
  int t, n = 0, k;
  memset(p, 0, PAGE);
  memcpy(p, "P2SQLIX1", 8);
  put_u32(p + 8, db->npages);
  put_i64(p + 12, (int64_t)db->log.n);
  for (t = 0; t < db->ntabs; t++) {
    Table *tb = db->tabs[t];
    unsigned char *e = p + 24 + 68 * n++;
    snprintf((char *)e, 64, "%s", tb->name);
    put_u32(e + 64, tb->root);
    for (k = 0; k < tb->nidx; k++) {
      e = p + 24 + 68 * n++;
      snprintf((char *)e, 64, "%s", tb->idx[k]->name);
      put_u32(e + 64, tb->idx[k]->root);
    }
  }
  put_u32(p + 20, n);
  pg_write(db, 0);
}

/* ------------------------------------------------------------------ B+trees */
/* page: [0] leaf flag, [2..3] cell count, [4..7] next leaf (leaf) / leftmost child (internal),
   cells from byte 8. A table tree: key = rowid (8), leaf value = row offset (8). An index tree:
   key = 72 bytes value encoding + rowid (8), no leaf value. Internal cell: key, child (4): the
   child holds the keys >= that key. Deleting leaves pages underfull (no merge). */

typedef struct { int ksz, vsz; } Tree;
static const Tree TTAB = { 8, 8 }, TIDX = { 80, 0 };
#define HDR 8

static int pg_n(const unsigned char *p) { return p[2] | (p[3] << 8); }
static void pg_setn(unsigned char *p, int n) { p[2] = n; p[3] = n >> 8; }
static int cellsz(const Tree *t, int leaf) { return t->ksz + (leaf ? t->vsz : 4); }
static int maxcells(const Tree *t, int leaf) { return (PAGE - HDR) / cellsz(t, leaf); }
static unsigned char *cell(const Tree *t, unsigned char *p, int i) { return p + HDR + i * cellsz(t, p[0]); }

/* index key: [type][isint][len u16][int i64][double][text 52][rowid i64] */
static void idx_key(V v, int64_t rowid, unsigned char *k) {
  memset(k, 0, 80);
  if (v.t == SBT_NULL) k[0] = 0;
  else if (v.t == SBT_TEXT) {
    int n = v.n < TXTKEY ? v.n : TXTKEY;
    k[0] = 2;
    k[2] = v.n > 0xffff ? 0xff : v.n & 0xff; k[3] = v.n > 0xffff ? 0xff : v.n >> 8;
    memcpy(k + 20, v.s, n);
  } else {
    double d = v.t == SBT_INTEGER ? (double)v.i : v.r;
    k[0] = 1;
    k[1] = v.t == SBT_INTEGER;
    put_i64(k + 4, v.t == SBT_INTEGER ? v.i : 0);
    memcpy(k + 12, &d, 8);
  }
  put_i64(k + 72, rowid);
}

/* compare index keys; withrow: the rowids decide a tie */
static int idx_cmp(const unsigned char *a, const unsigned char *b, int withrow) {
  if (a[0] != b[0]) return a[0] < b[0] ? -1 : 1;
  if (a[0] == 1) {
    if (a[1] && b[1]) {
      int64_t x = get_i64(a + 4), y = get_i64(b + 4);
      if (x != y) return x < y ? -1 : 1;
    } else {
      double x, y;
      memcpy(&x, a + 12, 8); memcpy(&y, b + 12, 8);
      if (x != y) return x < y ? -1 : 1;
    }
  } else if (a[0] == 2) {
    int la = a[2] | (a[3] << 8), lb = b[2] | (b[3] << 8);
    int na = la < TXTKEY ? la : TXTKEY, nb = lb < TXTKEY ? lb : TXTKEY, n = na < nb ? na : nb;
    int c = memcmp(a + 20, b + 20, n);
    if (c) return c < 0 ? -1 : 1;
    if (na != nb) return na < nb ? -1 : 1;
    /* both cut at TXTKEY bytes, or equal: the same prefix */
  }
  if (!withrow) return 0;
  {
    int64_t x = get_i64(a + 72), y = get_i64(b + 72);
    return x < y ? -1 : x > y;
  }
}

static int key_cmp(const Tree *t, const unsigned char *a, const unsigned char *b) {
  if (t->ksz == 8) {
    int64_t x = get_i64(a), y = get_i64(b);
    return x < y ? -1 : x > y;
  }
  return idx_cmp(a, b, 1);
}

/* first cell index with key >= k in a page */
static int lower(const Tree *t, unsigned char *p, const unsigned char *k) {
  int lo = 0, hi = pg_n(p);
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (key_cmp(t, cell(t, p, mid), k) < 0) lo = mid + 1; else hi = mid;
  }
  return lo;
}

/* the child of an internal page for key k: the last cell with key <= k, else the leftmost */
static uint32_t child_for(const Tree *t, unsigned char *p, const unsigned char *k) {
  int lo = 0, hi = pg_n(p);
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (key_cmp(t, cell(t, p, mid), k) <= 0) lo = mid + 1; else hi = mid;
  }
  return lo == 0 ? get_u32(p + 4) : get_u32(cell(t, p, lo - 1) + t->ksz);
}

/* insert cell (key k, payload pl) into page no; on a split, sep and right get the separator and the new right page */
static int bt_ins(sbt_db *db, const Tree *t, uint32_t no, const unsigned char *k, const unsigned char *pl,
                  unsigned char *sep, uint32_t *right) {
  unsigned char *p = pg(db, no), csep[80], tmp[96];
  int leaf = p[0], n, i, cs = cellsz(t, leaf), half;
  uint32_t r;
  if (leaf) {
    memcpy(tmp, k, t->ksz);
    memcpy(tmp + t->ksz, pl, t->vsz);
  } else {
    uint32_t ch = child_for(t, p, k), cright;
    if (!bt_ins(db, t, ch, k, pl, csep, &cright)) return 0;
    p = pg(db, no); /* pages may have moved */
    memcpy(tmp, csep, t->ksz);
    put_u32(tmp + t->ksz, cright);
    k = csep;
  }
  n = pg_n(p);
  i = lower(t, p, tmp);
  if (n < maxcells(t, leaf)) {
    memmove(cell(t, p, i + 1), cell(t, p, i), (size_t)(n - i) * cs);
    memcpy(cell(t, p, i), tmp, cs);
    pg_setn(p, n + 1);
    pg_write(db, no);
    return 0;
  }
  /* split: the upper half goes to a new page */
  r = pg_new(db);
  p = pg(db, no);
  {
    unsigned char *rp = pg(db, r), *all = (unsigned char *)malloc((size_t)(n + 1) * cs);
    memcpy(all, cell(t, p, 0), (size_t)i * cs);
    memcpy(all + (size_t)i * cs, tmp, cs);
    memcpy(all + (size_t)(i + 1) * cs, cell(t, p, i), (size_t)(n - i) * cs);
    half = (n + 1) / 2;
    rp[0] = (unsigned char)leaf;
    if (leaf) {
      memcpy(cell(t, p, 0), all, (size_t)half * cs);
      pg_setn(p, half);
      memcpy(cell(t, rp, 0), all + (size_t)half * cs, (size_t)(n + 1 - half) * cs);
      pg_setn(rp, n + 1 - half);
      memcpy(sep, cell(t, rp, 0), t->ksz);
      memcpy(rp + 4, p + 4, 4);      /* the leaf chain */
      put_u32(p + 4, r);
    } else {
      /* the middle cell moves up: its child becomes the right page's leftmost */
      memcpy(cell(t, p, 0), all, (size_t)half * cs);
      pg_setn(p, half);
      memcpy(sep, all + (size_t)half * cs, t->ksz);
      memcpy(rp + 4, all + (size_t)half * cs + t->ksz, 4);
      memcpy(cell(t, rp, 0), all + (size_t)(half + 1) * cs, (size_t)(n - half) * cs);
      pg_setn(rp, n - half);
    }
    free(all);
  }
  pg_write(db, no);
  pg_write(db, r);
  *right = r;
  return 1;
}

/* insert into the tree at root (the root page number stays: a split root moves its cells down) */
static void bt_insert(sbt_db *db, const Tree *t, uint32_t root, const unsigned char *k, const unsigned char *pl) {
  unsigned char sep[80];
  uint32_t right;
  if (bt_ins(db, t, root, k, pl, sep, &right)) {
    uint32_t left = pg_new(db);
    unsigned char *rp = pg(db, root), *lp = pg(db, left);
    memcpy(lp, rp, PAGE);
    memset(rp, 0, PAGE);
    rp[0] = 0;
    put_u32(rp + 4, left);
    memcpy(cell(t, rp, 0), sep, t->ksz);
    put_u32(cell(t, rp, 0) + t->ksz, right);
    pg_setn(rp, 1);
    pg_write(db, left);
    pg_write(db, root);
  }
}

/* a position in a tree: leaf page and cell */
typedef struct { uint32_t pg; int i; } Cur;

/* the first cell with key >= k (k NULL: the first cell); pg 0 when there is none */
static Cur bt_seek(sbt_db *db, const Tree *t, uint32_t root, const unsigned char *k) {
  Cur c;
  unsigned char *p = pg(db, root);
  uint32_t no = root;
  while (!p[0]) {
    no = k ? child_for(t, p, k) : get_u32(p + 4);
    p = pg(db, no);
  }
  c.pg = no;
  c.i = k ? lower(t, p, k) : 0;
  while (c.pg && c.i >= pg_n(pg(db, c.pg))) { c.pg = get_u32(pg(db, c.pg) + 4); c.i = 0; }
  return c;
}
static void bt_next(sbt_db *db, Cur *c) {
  c->i++;
  while (c->pg && c->i >= pg_n(pg(db, c->pg))) { c->pg = get_u32(pg(db, c->pg) + 4); c->i = 0; }
}
static unsigned char *bt_cell(sbt_db *db, const Tree *t, Cur c) { return cell(t, pg(db, c.pg), c.i); }

/* remove the cell with exactly key k; 1 if it was there */
static int bt_delete(sbt_db *db, const Tree *t, uint32_t root, const unsigned char *k) {
  Cur c = bt_seek(db, t, root, k);
  unsigned char *p;
  int n;
  if (!c.pg || key_cmp(t, bt_cell(db, t, c), k) != 0) return 0;
  p = pg(db, c.pg);
  n = pg_n(p);
  memmove(cell(t, p, c.i), cell(t, p, c.i + 1), (size_t)(n - c.i - 1) * cellsz(t, 1));
  pg_setn(p, n - 1);
  pg_write(db, c.pg);
  return 1;
}

/* the row offset of rowid, or -1 */
static int64_t tab_find(sbt_db *db, Table *tb, int64_t rowid) {
  unsigned char k[8];
  Cur c;
  put_i64(k, rowid);
  c = bt_seek(db, &TTAB, tb->root, k);
  if (!c.pg || get_i64(bt_cell(db, &TTAB, c)) != rowid) return -1;
  return get_i64(bt_cell(db, &TTAB, c) + 8);
}

static int64_t tab_maxrowid(sbt_db *db, Table *tb) {
  unsigned char *p = pg(db, tb->root);
  while (!p[0]) {
    int n = pg_n(p);
    p = pg(db, n ? get_u32(cell(&TTAB, p, n - 1) + 8) : get_u32(p + 4));
  }
  /* the rightmost leaf may be empty after deletes: scan the chain from the leftmost then */
  if (pg_n(p)) return get_i64(cell(&TTAB, p, pg_n(p) - 1));
  {
    Cur c = bt_seek(db, &TTAB, tb->root, NULL);
    int64_t m = 0;
    for (; c.pg; bt_next(db, &c)) m = get_i64(bt_cell(db, &TTAB, c));
    return m;
  }
}

/* ------------------------------------------------------------------ the log (.db) */

static void log_append(sbt_db *db, int kind, Buf *payload) {
  size_t at = db->log.n;
  buf_u8(&db->log, kind);
  buf_u32(&db->log, (uint32_t)payload->n);
  buf_put(&db->log, payload->p, payload->n);
  write_at(db->dbfd, (int64_t)at, db->log.p + at, db->log.n - at);
}

static void enc_value(Buf *b, V v) {
  buf_u8(b, v.t);
  if (v.t == SBT_INTEGER) buf_i64(b, v.i);
  else if (v.t == SBT_FLOAT) { unsigned char x[8]; memcpy(x, &v.r, 8); buf_put(b, x, 8); }
  else if (v.t == SBT_TEXT) { buf_u32(b, (uint32_t)v.n); buf_put(b, v.s, v.n); }
}

/* the row at offset: rowid and the column values (copied) */
static int64_t row_read(sbt_db *db, int64_t off, int ncols, V *vals) {
  const unsigned char *p = db->log.p + off + 5;
  int64_t rowid;
  int n, i;
  p += strlen((const char *)p) + 1;   /* the table name */
  rowid = get_i64(p); p += 8;
  n = p[0] | (p[1] << 8); p += 2;
  for (i = 0; i < ncols; i++) {
    if (i >= n) { vals[i] = v_null(); continue; }
    switch (*p++) {
      case SBT_INTEGER: vals[i] = v_int(get_i64(p)); p += 8; break;
      case SBT_FLOAT: { double r; memcpy(&r, p, 8); vals[i] = v_real(r); p += 8; break; }
      case SBT_TEXT: { uint32_t l = get_u32(p); vals[i] = v_text((const char *)p + 4, (int)l); p += 4 + l; break; }
      default: vals[i] = v_null();
    }
  }
  return rowid;
}

/* ------------------------------------------------------------------ the catalog */

static Table *find_table(sbt_db *db, const char *name) {
  int i;
  for (i = 0; i < db->ntabs; i++) if (!strcasecmp(db->tabs[i]->name, name)) return db->tabs[i];
  return NULL;
}
static Index *find_index(sbt_db *db, const char *name) {
  int i, k;
  for (i = 0; i < db->ntabs; i++)
    for (k = 0; k < db->tabs[i]->nidx; k++) if (!strcasecmp(db->tabs[i]->idx[k]->name, name)) return db->tabs[i]->idx[k];
  return NULL;
}
static int find_col(Table *tb, const char *name) {
  int i;
  for (i = 0; i < tb->ncols; i++) if (!strcasecmp(tb->cols[i].name, name)) return i;
  if (!strcasecmp(name, "rowid") || !strcasecmp(name, "oid") || !strcasecmp(name, "_rowid_")) return tb->ipk >= 0 ? tb->ipk : -1;
  return -2;
}
static void table_free(Table *tb) {
  int k;
  for (k = 0; k < tb->ncols; k++) v_free(&tb->cols[k].def);
  for (k = 0; k < tb->nidx; k++) free(tb->idx[k]);
  free(tb->idx);
  free(tb->cols);
  free(tb);
}
static void drop_table_mem(sbt_db *db, Table *tb) {
  int i;
  for (i = 0; i < db->ntabs; i++) if (db->tabs[i] == tb) break;
  memmove(db->tabs + i, db->tabs + i + 1, (db->ntabs - i - 1) * sizeof *db->tabs);
  db->ntabs--;
  table_free(tb);
}
static void drop_index_mem(Index *ix) {
  Table *tb = ix->tab;
  int i;
  for (i = 0; i < tb->nidx; i++) if (tb->idx[i] == ix) break;
  memmove(tb->idx + i, tb->idx + i + 1, (tb->nidx - i - 1) * sizeof *tb->idx);
  tb->nidx--;
  free(ix);
}

/* the catalog records: 'T' name, ncols, (name, type, ipk).. ; 'D' name; 'I' name, table, col, unique;
   'E' name; rows: 'R' table, rowid, ncols, values; 'X' table, rowid */
static Table *apply_create_table(sbt_db *db, const unsigned char *p) {
  Table *tb = (Table *)calloc(1, sizeof *tb);
  int i;
  snprintf(tb->name, sizeof tb->name, "%s", (const char *)p); p += strlen((const char *)p) + 1;
  tb->ncols = p[0] | (p[1] << 8); p += 2;
  tb->cols = (Col *)calloc(tb->ncols ? tb->ncols : 1, sizeof(Col));
  tb->ipk = -1;
  for (i = 0; i < tb->ncols; i++) {
    snprintf(tb->cols[i].name, sizeof tb->cols[i].name, "%s", (const char *)p); p += strlen((const char *)p) + 1;
    snprintf(tb->cols[i].type, sizeof tb->cols[i].type, "%s", (const char *)p); p += strlen((const char *)p) + 1;
    tb->cols[i].ipk = *p++;
    tb->cols[i].def = v_null();
    switch (*p++) {   /* the DEFAULT value */
      case SBT_INTEGER: tb->cols[i].def = v_int(get_i64(p)); p += 8; break;
      case SBT_FLOAT: { double r; memcpy(&r, p, 8); tb->cols[i].def = v_real(r); p += 8; break; }
      case SBT_TEXT: { uint32_t l = get_u32(p); tb->cols[i].def = v_text((const char *)p + 4, (int)l); p += 4 + l; break; }
    }
    tb->cols[i].aff = type_affinity(tb->cols[i].type);
    if (tb->cols[i].ipk) tb->ipk = i;
  }
  db->tabs = (Table **)realloc(db->tabs, (db->ntabs + 1) * sizeof *db->tabs);
  db->tabs[db->ntabs++] = tb;
  return tb;
}
static Index *apply_create_index(sbt_db *db, const unsigned char *p) {
  Index *ix = (Index *)calloc(1, sizeof *ix);
  Table *tb;
  snprintf(ix->name, sizeof ix->name, "%s", (const char *)p); p += strlen((const char *)p) + 1;
  tb = find_table(db, (const char *)p); p += strlen((const char *)p) + 1;
  if (!tb) { free(ix); return NULL; }
  ix->col = find_col(tb, (const char *)p); p += strlen((const char *)p) + 1;
  ix->unique = *p;
  ix->tab = tb;
  tb->idx = (Index **)realloc(tb->idx, (tb->nidx + 1) * sizeof *tb->idx);
  tb->idx[tb->nidx++] = ix;
  return ix;
}

static uint32_t new_tree(sbt_db *db) {
  uint32_t r = pg_new(db);
  pg(db, r)[0] = 1;
  pg_write(db, r);
  return r;
}

static void index_add(sbt_db *db, Index *ix, V v, int64_t rowid) {
  unsigned char k[80];
  idx_key(v, rowid, k);
  bt_insert(db, &TIDX, ix->root, k, NULL);
}
static void index_del(sbt_db *db, Index *ix, V v, int64_t rowid) {
  unsigned char k[80];
  idx_key(v, rowid, k);
  bt_delete(db, &TIDX, ix->root, k);
}
static V col_value(Table *tb, V *vals, int64_t rowid, int col) {
  return col < 0 || col == tb->ipk ? v_int(rowid) : vals[col];
}

/* replay the log into fresh trees (the .idx is missing or stale) */
static void rebuild(sbt_db *db) {
  size_t off = 8;
  int i;
  for (i = db->ntabs - 1; i >= 0; i--) table_free(db->tabs[i]);
  db->ntabs = 0;
  free(db->pages);
  db->pages = NULL;
  db->npages = db->cap = 0;
  pg_new(db);
  while (off + 5 <= db->log.n) {
    int kind = db->log.p[off];
    uint32_t len = get_u32(db->log.p + off + 1);
    const unsigned char *p = db->log.p + off + 5;
    if (off + 5 + len > db->log.n) break;
    if (kind == 'T') {
      Table *tb = apply_create_table(db, p);
      tb->root = new_tree(db);
    } else if (kind == 'D') {
      Table *tb = find_table(db, (const char *)p);
      if (tb) drop_table_mem(db, tb);
    } else if (kind == 'I') {
      Index *ix = apply_create_index(db, p);
      if (ix) {
        Cur c;
        int nc = ix->tab->ncols;
        V *vals = (V *)calloc(nc ? nc : 1, sizeof(V));
        ix->root = new_tree(db);
        for (c = bt_seek(db, &TTAB, ix->tab->root, NULL); c.pg; bt_next(db, &c)) {
          int64_t rowid = row_read(db, get_i64(bt_cell(db, &TTAB, c) + 8), nc, vals);
          int j;
          index_add(db, ix, col_value(ix->tab, vals, rowid, ix->col), rowid);
          for (j = 0; j < nc; j++) v_free(&vals[j]);
        }
        free(vals);
      }
    } else if (kind == 'E') {
      Index *ix = find_index(db, (const char *)p);
      if (ix) drop_index_mem(ix);
    } else if (kind == 'R' || kind == 'X') {
      Table *tb = find_table(db, (const char *)p);
      const unsigned char *q = p + strlen((const char *)p) + 1;
      int64_t rowid = get_i64(q), old;
      if (tb) {
        int nc = tb->ncols, j, k;
        V *vals = (V *)calloc(nc ? nc : 1, sizeof(V));
        unsigned char key[16];
        if ((old = tab_find(db, tb, rowid)) >= 0) {  /* the earlier version leaves the indexes */
          row_read(db, old, nc, vals);
          for (k = 0; k < tb->nidx; k++) index_del(db, tb->idx[k], col_value(tb, vals, rowid, tb->idx[k]->col), rowid);
          for (j = 0; j < nc; j++) v_free(&vals[j]);
          put_i64(key, rowid);
          bt_delete(db, &TTAB, tb->root, key);
        }
        if (kind == 'R') {
          put_i64(key, rowid);
          put_i64(key + 8, (int64_t)off);
          bt_insert(db, &TTAB, tb->root, key, key + 8);
          row_read(db, (int64_t)off, nc, vals);
          for (k = 0; k < tb->nidx; k++) index_add(db, tb->idx[k], col_value(tb, vals, rowid, tb->idx[k]->col), rowid);
          for (j = 0; j < nc; j++) v_free(&vals[j]);
        }
        free(vals);
      }
    }
    off += 5 + len;
  }
  db->log.n = off; /* a torn last record is dropped */
}

/* the catalog of a current .idx: replay only the catalog records, the roots come from page 0 */
static int load_catalog(sbt_db *db) {
  size_t off = 8;
  const unsigned char *h = pg(db, 0);
  uint32_t ntrees = get_u32(h + 20), j;
  int i, k;
  while (off + 5 <= db->log.n) {
    int kind = db->log.p[off];
    uint32_t len = get_u32(db->log.p + off + 1);
    const unsigned char *p = db->log.p + off + 5;
    if (kind == 'T') apply_create_table(db, p);
    else if (kind == 'D') { Table *tb = find_table(db, (const char *)p); if (tb) drop_table_mem(db, tb); }
    else if (kind == 'I') apply_create_index(db, p);
    else if (kind == 'E') { Index *ix = find_index(db, (const char *)p); if (ix) drop_index_mem(ix); }
    off += 5 + len;
  }
  for (i = 0; i < db->ntabs; i++) {
    Table *tb = db->tabs[i];
    tb->root = 0;
    for (j = 0; j < ntrees; j++) if (!strcmp((const char *)h + 24 + 68 * j, tb->name)) tb->root = get_u32(h + 24 + 68 * j + 64);
    for (k = 0; k < tb->nidx; k++) {
      tb->idx[k]->root = 0;
      for (j = 0; j < ntrees; j++)
        if (!strcmp((const char *)h + 24 + 68 * j, tb->idx[k]->name)) tb->idx[k]->root = get_u32(h + 24 + 68 * j + 64);
      if (!tb->idx[k]->root || tb->idx[k]->root >= db->npages) return 0;
    }
    if (!tb->root || tb->root >= db->npages) return 0;
  }
  return 1;
}

static int read_all(int fd, Buf *b) {
  char tmp[65536];
  long r;
  while ((r = read(fd, tmp, sizeof tmp)) > 0) buf_put(b, tmp, (size_t)r);
  return r == 0;
}

int sbt_open(const char *path, sbt_db **out) {
  sbt_db *db = (sbt_db *)calloc(1, sizeof *db);
  *out = db;
  db->dbfd = db->idxfd = -1;
  db->refs = 1;
  db->erroff = -1;
  if (path && *path && strcmp(path, ":memory:")) {
    char ipath[4096];
    const char *dot = strrchr(path, '.'), *slash = strrchr(path, '/');
    Buf ib = { 0, 0, 0 };
    if (dot && (!slash || dot > slash) && !strcmp(dot, ".db")) snprintf(ipath, sizeof ipath, "%.*s.idx", (int)(dot - path), path);
    else snprintf(ipath, sizeof ipath, "%s.idx", path);
    db->dbfd = open(path, O_RDWR | O_CREAT | O_BINARY, 0644);
    if (db->dbfd < 0) { db_err(db, -1, "unable to open database file"); return SBT_ERROR; }
    if (!read_all(db->dbfd, &db->log)) { db_err(db, -1, "disk I/O error"); return SBT_ERROR; }
    if (db->log.n == 0) {
      buf_put(&db->log, "P2SQLDB1", 8);
      write_at(db->dbfd, 0, db->log.p, 8);
    } else if (db->log.n < 8 || memcmp(db->log.p, "P2SQLDB1", 8)) {
      db_err(db, -1, "file is not a database");
      return SBT_ERROR;
    }
    db->idxfd = open(ipath, O_RDWR | O_CREAT | O_BINARY, 0644);
    if (db->idxfd < 0) { db_err(db, -1, "unable to open index file %s", ipath); return SBT_ERROR; }
    read_all(db->idxfd, &ib);
    if (ib.n >= PAGE && ib.n % PAGE == 0 && !memcmp(ib.p, "P2SQLIX1", 8) &&
        get_u32(ib.p + 8) == ib.n / PAGE && get_i64(ib.p + 12) == (int64_t)db->log.n) {
      db->pages = ib.p;
      db->npages = db->cap = (uint32_t)(ib.n / PAGE);
      if (load_catalog(db)) return SBT_OK;
      while (db->ntabs) drop_table_mem(db, db->tabs[db->ntabs - 1]);
    }
    free(ib.p);
    db->pages = NULL;
    db->cap = 0;
    rebuild(db);
    if (ftruncate(db->idxfd, 0) != 0) { /* ignore: the pages are rewritten */ }
    {
      uint32_t i;
      for (i = 0; i < db->npages; i++) pg_write(db, i);
    }
    hdr_write(db);
    return SBT_OK;
  }
  buf_put(&db->log, "P2SQLDB1", 8);
  pg_new(db);
  return SBT_OK;
}

static void db_unref(sbt_db *db) {
  int i;
  if (--db->refs > 0) return;
  if (db->dbfd >= 0) close(db->dbfd);
  if (db->idxfd >= 0) close(db->idxfd);
  for (i = 0; i < db->ntabs; i++) table_free(db->tabs[i]);
  free(db->tabs);
  free(db->log.p);
  free(db->pages);
  free(db);
}
void sbt_close(sbt_db *db) { if (db && !db->closed) { db->closed = 1; db_unref(db); } }
const char *sbt_errmsg(sbt_db *db) { return db ? db->err : "out of memory"; }
int sbt_error_offset(sbt_db *db) { return db ? db->erroff : -1; }
int sbt_changes(sbt_db *db) { return db->changes; }
int sbt_total_changes(sbt_db *db) { return db->total; }

/* ------------------------------------------------------------------ tokens */

enum { T_END, T_ID, T_NUM, T_STR, T_PARAM, T_OP, T_BLOB };
typedef struct { int k; const char *p; int n; int off; } Tok;

typedef struct {
  sbt_db *db;
  const char *src; int len, pos;
  Tok t;               /* the current token */
  int err;
  int nparams; char **pnames;
  int lastq;           /* the last name taken was quoted ("x", [x], `x`) */
} Ps;

static int is_idstart(int c) { return isalpha(c) || c == '_' || c >= 0x80; }
static int is_idchar(int c) { return isalnum(c) || c == '_' || c == '$' || c >= 0x80; }

static void next(Ps *ps) {
  const char *s = ps->src;
  int i = ps->pos, n = ps->len, j;
  for (;;) {
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') { while (i < n && s[i] != '\n') i++; continue; }
    if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
      for (i += 2; i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'); i++) ;
      i = i + 2 > n ? n : i + 2;
      continue;
    }
    break;
  }
  ps->t.off = i;
  ps->t.p = s + i;
  if (i >= n) { ps->t.k = T_END; ps->t.n = 0; ps->pos = i; return; }
  j = i;
  if ((s[i] == 'x' || s[i] == 'X') && i + 1 < n && s[i + 1] == '\'') {   /* x'hex': a blob, kept as text bytes */
    for (j = i + 2; j < n && s[j] != '\''; j++) ;
    j = j < n ? j + 1 : n;
    ps->t.k = T_BLOB;
  } else if (is_idstart((unsigned char)s[i])) {
    while (j < n && is_idchar((unsigned char)s[j])) j++;
    ps->t.k = T_ID;
  } else if (isdigit((unsigned char)s[i]) || (s[i] == '.' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) {
    if (s[i] == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
      j += 2;
      while (j < n && isxdigit((unsigned char)s[j])) j++;
    } else {
      while (j < n && isdigit((unsigned char)s[j])) j++;
      if (j < n && s[j] == '.') { j++; while (j < n && isdigit((unsigned char)s[j])) j++; }
      if (j < n && (s[j] == 'e' || s[j] == 'E')) {
        int k = j + 1;
        if (k < n && (s[k] == '+' || s[k] == '-')) k++;
        if (k < n && isdigit((unsigned char)s[k])) { j = k; while (j < n && isdigit((unsigned char)s[j])) j++; }
      }
    }
    ps->t.k = T_NUM;
  } else if (s[i] == '\'') {
    for (j = i + 1; j < n; j++) {
      if (s[j] == '\'') { if (j + 1 < n && s[j + 1] == '\'') j++; else break; }
    }
    j = j < n ? j + 1 : n;
    ps->t.k = T_STR;
  } else if (s[i] == '"' || s[i] == '`' || s[i] == '[') {
    char q = s[i] == '[' ? ']' : s[i];
    for (j = i + 1; j < n && s[j] != q; j++) ;
    j = j < n ? j + 1 : n;
    ps->t.k = T_ID;
  } else if (s[i] == '?' ) {
    j++;
    while (j < n && isdigit((unsigned char)s[j])) j++;
    ps->t.k = T_PARAM;
  } else if ((s[i] == ':' || s[i] == '@' || s[i] == '$') && i + 1 < n && is_idstart((unsigned char)s[i + 1])) {
    j++;
    for (;;) {
      while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
      if (s[i] == '$' && j + 2 < n && s[j] == ':' && s[j + 1] == ':') { j += 2; continue; }
      break;
    }
    ps->t.k = T_PARAM;
  } else {
    static const char *ops2[] = { "||", "<=", ">=", "==", "!=", "<>", "<<", ">>", NULL };
    int k;
    ps->t.k = T_OP;
    j = i + 1;
    for (k = 0; ops2[k]; k++) if (i + 1 < n && s[i] == ops2[k][0] && s[i + 1] == ops2[k][1]) { j = i + 2; break; }
  }
  ps->t.n = j - i;
  ps->pos = j;
}

static int is_kw(Tok *t, const char *kw) {
  return t->k == T_ID && (int)strlen(kw) == t->n && !strncasecmp(t->p, kw, t->n);
}
static int is_op(Tok *t, const char *op) { return t->k == T_OP && (int)strlen(op) == t->n && !strncmp(t->p, op, t->n); }

static void syntax_err(Ps *ps) {
  if (ps->err) return;
  ps->err = 1;
  if (ps->t.k == T_END) db_err(ps->db, -1, "incomplete input");
  else db_err(ps->db, ps->t.off, "near \"%.*s\": syntax error", ps->t.n, ps->t.p);
}
static int accept_kw(Ps *ps, const char *kw) { if (is_kw(&ps->t, kw)) { next(ps); return 1; } return 0; }
static int accept_op(Ps *ps, const char *op) { if (is_op(&ps->t, op)) { next(ps); return 1; } return 0; }
static void expect_kw(Ps *ps, const char *kw) { if (!accept_kw(ps, kw)) syntax_err(ps); }
static void expect_op(Ps *ps, const char *op) { if (!accept_op(ps, op)) syntax_err(ps); }

static const char *reserved[] = {
  "SELECT", "FROM", "WHERE", "GROUP", "BY", "HAVING", "ORDER", "LIMIT", "OFFSET", "INSERT", "INTO", "VALUES",
  "UPDATE", "SET", "DELETE", "CREATE", "TABLE", "DROP", "INDEX", "ON", "AND", "OR", "NOT", "NULL", "IS", "IN",
  "BETWEEN", "LIKE", "CASE", "WHEN", "THEN", "ELSE", "END", "AS", "DISTINCT", "ASC", "DESC", "UNIQUE", "PRIMARY",
  "KEY", "CAST", "EXISTS", "IF", "ALL", NULL };
static int is_reserved(Tok *t) {
  int k;
  for (k = 0; reserved[k]; k++) if (is_kw(t, reserved[k])) return 1;
  return 0;
}

/* an identifier token as a name (quotes removed); 0 if it is none */
static int take_name(Ps *ps, char *buf, int size) {
  Tok t = ps->t;
  int n;
  if (t.k != T_ID || is_reserved(&t)) { syntax_err(ps); return 0; }
  ps->lastq = t.p[0] == '"' || t.p[0] == '`' || t.p[0] == '[';
  if (ps->lastq) { t.p++; t.n -= 2; }
  n = t.n < size - 1 ? t.n : size - 1;
  memcpy(buf, t.p, n);
  buf[n] = 0;
  next(ps);
  return 1;
}

/* ------------------------------------------------------------------ expressions */

enum {
  E_LIT, E_COL, E_PARAM, E_NEG, E_POS, E_NOT, E_BITNOT, E_BIN, E_AND, E_OR, E_ISNULL, E_NOTNULL,
  E_IS, E_ISNOT, E_IN, E_BETWEEN, E_LIKE, E_CASE, E_FUNC, E_CAST, E_AGG
};
typedef struct E {
  int op, bop, neg;     /* bop: the operator of E_BIN; neg: NOT IN / NOT BETWEEN / NOT LIKE */
  struct E *a, *b, *c;
  struct E **list; int nlist;
  V v;                  /* E_LIT */
  int col, param;       /* E_COL (-1: the rowid), E_PARAM */
  char name[MAXNAME + 1];
  int star, distinct, agg;   /* E_FUNC: count(*); agg: the slot of an aggregate */
  int dquoted;               /* E_COL written "x": a string when there is no such column (sqlite) */
  int off;
} E;

enum { B_CAT, B_MUL, B_DIV, B_MOD, B_ADD, B_SUB, B_SHL, B_SHR, B_BAND, B_BOR, B_LT, B_LE, B_GT, B_GE, B_EQ, B_NE };

static E *e_new(int op, int off) { E *e = (E *)calloc(1, sizeof *e); e->op = op; e->off = off; e->v = v_null(); return e; }
static void e_free(E *e) {
  int i;
  if (!e) return;
  e_free(e->a); e_free(e->b); e_free(e->c);
  for (i = 0; i < e->nlist; i++) e_free(e->list[i]);
  free(e->list);
  v_free(&e->v);
  free(e);
}
static void e_push(E *e, E *x) {
  e->list = (E **)realloc(e->list, (e->nlist + 1) * sizeof *e->list);
  e->list[e->nlist++] = x;
}

static E *p_expr(Ps *ps);

static int param_index(Ps *ps, const char *name, int n) {
  int i;
  char *s;
  if (n == 1 && name[0] == '?') {   /* ? is the next number */
    char buf[16];
    snprintf(buf, sizeof buf, "?%d", ps->nparams + 1);
    s = strdup(buf);
  } else {
    for (i = 0; i < ps->nparams; i++)
      if ((int)strlen(ps->pnames[i]) == n && !strncmp(ps->pnames[i], name, n)) return i;
    s = (char *)malloc(n + 1);
    memcpy(s, name, n);
    s[n] = 0;
    if (name[0] == '?') {   /* ?N: slot N-1 */
      int k = atoi(name + 1);
      while (ps->nparams < k) {
        char buf[16];
        snprintf(buf, sizeof buf, "?%d", ps->nparams + 1);
        ps->pnames = (char **)realloc(ps->pnames, (ps->nparams + 1) * sizeof(char *));
        ps->pnames[ps->nparams++] = strdup(buf);
      }
      free(s);
      return k - 1;
    }
  }
  ps->pnames = (char **)realloc(ps->pnames, (ps->nparams + 1) * sizeof(char *));
  ps->pnames[ps->nparams++] = s;
  return ps->nparams - 1;
}

static E *p_primary(Ps *ps) {
  Tok t = ps->t;
  E *e;
  if (ps->err) return e_new(E_LIT, t.off);
  if (t.k == T_NUM) {
    char buf[64];
    int n = t.n < 63 ? t.n : 63;
    e = e_new(E_LIT, t.off);
    memcpy(buf, t.p, n); buf[n] = 0;
    if (buf[0] == '0' && (buf[1] == 'x' || buf[1] == 'X')) e->v = v_int((int64_t)strtoull(buf + 2, NULL, 16));
    else if (strpbrk(buf, ".eE")) e->v = v_real(strtod(buf, NULL));
    else {
      char *end;
      errno = 0;
      e->v = v_int(strtoll(buf, &end, 10));
      if (errno == ERANGE) e->v = v_real(strtod(buf, NULL));
    }
    next(ps);
    return e;
  }
  if (t.k == T_STR) {
    char *s = (char *)malloc(t.n);
    int i, n = 0;
    for (i = 1; i < t.n - 1; i++) { s[n++] = t.p[i]; if (t.p[i] == '\'') i++; }
    e = e_new(E_LIT, t.off);
    e->v = v_take(s, n);
    s[n] = 0;
    next(ps);
    return e;
  }
  if (t.k == T_BLOB) {
    int nh = t.n - 3, k;
    char *b;
    if (nh < 0 || nh % 2 || t.p[t.n - 1] != '\'') { db_err(ps->db, t.off, "malformed blob literal"); ps->err = 1; return e_new(E_LIT, t.off); }
    for (k = 0; k < nh; k++) if (!isxdigit((unsigned char)t.p[2 + k])) { db_err(ps->db, t.off, "malformed blob literal"); ps->err = 1; return e_new(E_LIT, t.off); }
    b = (char *)malloc(nh / 2 + 1);
    for (k = 0; k < nh / 2; k++) {
      char hx[3] = { t.p[2 + 2 * k], t.p[3 + 2 * k], 0 };
      b[k] = (char)strtol(hx, NULL, 16);
    }
    b[nh / 2] = 0;
    e = e_new(E_LIT, t.off);
    e->v = v_take(b, nh / 2);
    next(ps);
    return e;
  }
  if (t.k == T_PARAM) {
    e = e_new(E_PARAM, t.off);
    e->param = param_index(ps, t.p, t.n);
    next(ps);
    return e;
  }
  if (accept_op(ps, "(")) {
    e = p_expr(ps);
    expect_op(ps, ")");
    return e;
  }
  if (accept_kw(ps, "NULL")) return e_new(E_LIT, t.off);
  if (is_kw(&t, "CASE")) {
    next(ps);
    e = e_new(E_CASE, t.off);
    if (!is_kw(&ps->t, "WHEN")) e->a = p_expr(ps);
    while (accept_kw(ps, "WHEN")) {
      e_push(e, p_expr(ps));
      expect_kw(ps, "THEN");
      e_push(e, p_expr(ps));
      if (ps->err) break;
    }
    if (!e->nlist) syntax_err(ps);
    if (accept_kw(ps, "ELSE")) e->b = p_expr(ps);
    expect_kw(ps, "END");
    return e;
  }
  if (is_kw(&t, "CAST")) {
    char type[64];
    int n = 0;
    next(ps);
    expect_op(ps, "(");
    e = e_new(E_CAST, t.off);
    e->a = p_expr(ps);
    expect_kw(ps, "AS");
    type[0] = 0;
    while (ps->t.k == T_ID && !ps->err) {
      n += snprintf(type + n, sizeof type - n, "%s%.*s", n ? " " : "", ps->t.n, ps->t.p);
      if (n >= (int)sizeof type) n = sizeof type - 1;
      next(ps);
    }
    if (accept_op(ps, "(")) { while (!ps->err && !is_op(&ps->t, ")") && ps->t.k != T_END) next(ps); expect_op(ps, ")"); }
    e->col = type_affinity(type);
    expect_op(ps, ")");
    return e;
  }
  if (t.k == T_ID && !is_reserved(&t)) {
    char name[MAXNAME + 1];
    take_name(ps, name, sizeof name);
    if (accept_op(ps, "(")) {
      e = e_new(E_FUNC, t.off);
      snprintf(e->name, sizeof e->name, "%s", name);
      if (accept_op(ps, "*")) e->star = 1;
      else if (!is_op(&ps->t, ")")) {
        if (accept_kw(ps, "DISTINCT")) e->distinct = 1;
        do e_push(e, p_expr(ps)); while (!ps->err && accept_op(ps, ","));
      }
      expect_op(ps, ")");
      return e;
    }
    e = e_new(E_COL, t.off);
    if (accept_op(ps, ".")) {   /* t.col: the table name is checked against the FROM table */
      snprintf(e->v.s ? e->name : e->name, sizeof e->name, "%s", name);
      e->col = -3;              /* marks a qualified name, resolved later */
      e->a = e_new(E_LIT, t.off);
      e->a->v = v_text(name, strlen(name));
      take_name(ps, e->name, sizeof e->name);
      return e;
    }
    snprintf(e->name, sizeof e->name, "%s", name);
    e->dquoted = t.p[0] == '"';
    return e;
  }
  syntax_err(ps);
  return e_new(E_LIT, t.off);
}

static E *p_unary(Ps *ps) {
  int off = ps->t.off;
  E *e;
  if (accept_op(ps, "-")) { e = e_new(E_NEG, off); e->a = p_unary(ps); return e; }
  if (accept_op(ps, "+")) { e = e_new(E_POS, off); e->a = p_unary(ps); return e; }
  if (accept_op(ps, "~")) { e = e_new(E_BITNOT, off); e->a = p_unary(ps); return e; }
  return p_primary(ps);
}

static E *bin(int bop, E *a, E *b) { E *e = e_new(E_BIN, a->off); e->bop = bop; e->a = a; e->b = b; return e; }

static E *p_concat(Ps *ps) {
  E *e = p_unary(ps);
  while (!ps->err && accept_op(ps, "||")) e = bin(B_CAT, e, p_unary(ps));
  return e;
}
static E *p_mul(Ps *ps) {
  E *e = p_concat(ps);
  for (;;) {
    if (accept_op(ps, "*")) e = bin(B_MUL, e, p_concat(ps));
    else if (accept_op(ps, "/")) e = bin(B_DIV, e, p_concat(ps));
    else if (accept_op(ps, "%")) e = bin(B_MOD, e, p_concat(ps));
    else return e;
  }
}
static E *p_add(Ps *ps) {
  E *e = p_mul(ps);
  for (;;) {
    if (accept_op(ps, "+")) e = bin(B_ADD, e, p_mul(ps));
    else if (accept_op(ps, "-")) e = bin(B_SUB, e, p_mul(ps));
    else return e;
  }
}
static E *p_bits(Ps *ps) {
  E *e = p_add(ps);
  for (;;) {
    if (accept_op(ps, "<<")) e = bin(B_SHL, e, p_add(ps));
    else if (accept_op(ps, ">>")) e = bin(B_SHR, e, p_add(ps));
    else if (accept_op(ps, "&")) e = bin(B_BAND, e, p_add(ps));
    else if (accept_op(ps, "|")) e = bin(B_BOR, e, p_add(ps));
    else return e;
  }
}
static E *p_rel(Ps *ps) {
  E *e = p_bits(ps);
  for (;;) {
    if (accept_op(ps, "<")) e = bin(B_LT, e, p_bits(ps));
    else if (accept_op(ps, "<=")) e = bin(B_LE, e, p_bits(ps));
    else if (accept_op(ps, ">")) e = bin(B_GT, e, p_bits(ps));
    else if (accept_op(ps, ">=")) e = bin(B_GE, e, p_bits(ps));
    else return e;
  }
}
static E *p_eq(Ps *ps) {
  E *e = p_rel(ps);
  for (;;) {
    int neg = 0, off = ps->t.off;
    if (ps->err) return e;
    if (accept_op(ps, "=") || accept_op(ps, "==")) { e = bin(B_EQ, e, p_rel(ps)); continue; }
    if (accept_op(ps, "!=") || accept_op(ps, "<>")) { e = bin(B_NE, e, p_rel(ps)); continue; }
    if (accept_kw(ps, "ISNULL")) { E *x = e_new(E_ISNULL, off); x->a = e; e = x; continue; }
    if (accept_kw(ps, "NOTNULL")) { E *x = e_new(E_NOTNULL, off); x->a = e; e = x; continue; }
    if (accept_kw(ps, "IS")) {
      int not = accept_kw(ps, "NOT");
      E *x;
      if (accept_kw(ps, "NULL")) { x = e_new(not ? E_NOTNULL : E_ISNULL, off); x->a = e; e = x; continue; }
      x = e_new(not ? E_ISNOT : E_IS, off);
      x->a = e; x->b = p_rel(ps);
      e = x;
      continue;
    }
    if (is_kw(&ps->t, "NOT")) {
      /* NOT IN / NOT BETWEEN / NOT LIKE / NOT NULL; else the NOT belongs to the caller */
      int save = ps->pos;
      Tok st = ps->t;
      next(ps);
      if (is_kw(&ps->t, "IN") || is_kw(&ps->t, "BETWEEN") || is_kw(&ps->t, "LIKE")) neg = 1;
      else if (accept_kw(ps, "NULL")) { E *x = e_new(E_NOTNULL, off); x->a = e; e = x; continue; }
      else { ps->pos = save; ps->t = st; return e; }
    }
    if (accept_kw(ps, "IN")) {
      E *x = e_new(E_IN, off);
      x->neg = neg; x->a = e;
      expect_op(ps, "(");
      if (!is_op(&ps->t, ")")) do e_push(x, p_expr(ps)); while (!ps->err && accept_op(ps, ","));
      expect_op(ps, ")");
      e = x;
      continue;
    }
    if (accept_kw(ps, "BETWEEN")) {
      E *x = e_new(E_BETWEEN, off);
      x->neg = neg; x->a = e;
      x->b = p_rel(ps);
      expect_kw(ps, "AND");
      x->c = p_rel(ps);
      e = x;
      continue;
    }
    if (accept_kw(ps, "LIKE")) {
      E *x = e_new(E_LIKE, off);
      x->neg = neg; x->a = e; x->b = p_rel(ps);
      e = x;
      continue;
    }
    return e;
  }
}
static E *p_not(Ps *ps) {
  int off = ps->t.off;
  if (accept_kw(ps, "NOT")) { E *e = e_new(E_NOT, off); e->a = p_not(ps); return e; }
  return p_eq(ps);
}
static E *p_and(Ps *ps) {
  E *e = p_not(ps);
  while (!ps->err && accept_kw(ps, "AND")) { E *x = e_new(E_AND, e->off); x->a = e; x->b = p_not(ps); e = x; }
  return e;
}
static E *p_expr(Ps *ps) {
  E *e = p_and(ps);
  while (!ps->err && accept_kw(ps, "OR")) { E *x = e_new(E_OR, e->off); x->a = e; x->b = p_and(ps); e = x; }
  return e;
}

/* ------------------------------------------------------------------ statements */

enum { S_SELECT, S_INSERT, S_UPDATE, S_DELETE, S_CREATE_TABLE, S_DROP_TABLE, S_CREATE_INDEX, S_DROP_INDEX };

typedef struct { E *e; char alias[MAXNAME + 1]; int star; } RCol;
typedef struct { E *e; int desc; } OrderBy;

typedef struct Stmt {
  int kind;
  char tname[MAXNAME + 1]; int toff;
  Table *tab;
  /* SELECT */
  RCol *cols; int ncols; int distinct;
  E *where, *having, *limit, *offset;
  E **group; int ngroup;
  OrderBy *order; int norder;
  int naggs; E **aggs;
  /* INSERT */
  int *icols; int nicols; E ***rows; int nrows;
  /* UPDATE */
  int *ucols; E **uvals; int nu;
  /* CREATE TABLE */
  Col *defs; int ndefs; int ifnot;
  /* CREATE INDEX */
  char iname[MAXNAME + 1], icol[MAXNAME + 1]; int unique;
} Stmt;

struct sbt_stmt {
  sbt_db *db;
  Stmt *s;
  V *params; int nparams; char **pnames;
  int done;                /* the statement ran */
  V *res; int nres, rescols, cur;   /* the result rows, row-major */
  char **texts;            /* column_text buffers of the current row */
};

static void stmt_free(Stmt *s) {
  int i, j;
  if (!s) return;
  for (i = 0; i < s->ncols; i++) e_free(s->cols[i].e);
  free(s->cols);
  e_free(s->where); e_free(s->having); e_free(s->limit); e_free(s->offset);
  for (i = 0; i < s->ngroup; i++) e_free(s->group[i]);
  free(s->group);
  for (i = 0; i < s->norder; i++) e_free(s->order[i].e);
  free(s->order);
  free(s->aggs);
  for (i = 0; i < s->nrows; i++) {
    for (j = 0; j < s->nicols; j++) e_free(s->rows[i][j]);
    free(s->rows[i]);
  }
  free(s->rows);
  free(s->icols);
  for (i = 0; i < s->nu; i++) e_free(s->uvals[i]);
  free(s->uvals); free(s->ucols);
  for (i = 0; i < s->ndefs; i++) v_free(&s->defs[i].def);
  free(s->defs);
  free(s);
}

/* resolve the column names of e against table tb (NULL: no FROM); aggregates get slots; 0 on error */
static int resolve(Ps *ps, Stmt *s, E *e, int aggok, int inagg) {
  int i;
  if (!e || ps->err) return !ps->err;
  if (e->op == E_COL) {
    if (e->col == -3) {   /* table.col */
      if (!s->tab || strcasecmp(e->a->v.s, s->tab->name)) {
        db_err(ps->db, e->off, "no such column: %s.%s", e->a->v.s, e->name);
        ps->err = 1;
        return 0;
      }
    }
    e->col = s->tab ? find_col(s->tab, e->name) : -2;
    if (e->col == -2 && e->dquoted && !e->a) {   /* "x" with no column x: the string 'x' */
      e->op = E_LIT;
      e->v = v_text(e->name, strlen(e->name));
      return 1;
    }
    if (e->col == -2) {
      if (e->col == -2 && e->a) db_err(ps->db, e->off, "no such column: %s.%s", e->a->v.s, e->name);
      else db_err(ps->db, e->off, "no such column: %s", e->name);
      ps->err = 1;
      return 0;
    }
    return 1;
  }
  if (e->op == E_FUNC) {
    static const char *aggs[] = { "count", "sum", "total", "avg", "min", "max", NULL };
    static const char *funcs[] = { "abs", "length", "lower", "upper", "coalesce", "ifnull", "nullif", "typeof",
                                   "substr", "substring", "round", "trim", "ltrim", "rtrim", "replace", "instr", NULL };
    int k, isagg = 0, known = 0;
    for (k = 0; aggs[k]; k++) if (!strcasecmp(e->name, aggs[k])) { known = 1; isagg = 1; }
    for (k = 0; funcs[k]; k++) if (!strcasecmp(e->name, funcs[k])) known = 1;
    if ((!strcasecmp(e->name, "min") || !strcasecmp(e->name, "max")) && e->nlist > 1) isagg = 0;
    if (!known) { db_err(ps->db, e->off, "no such function: %s", e->name); ps->err = 1; return 0; }
    if (isagg) {
      int want = !strcasecmp(e->name, "count") ? (e->star ? 0 : 1) : 1;
      if (e->nlist != want || (e->star && strcasecmp(e->name, "count"))) {
        db_err(ps->db, e->off, "wrong number of arguments to function %s()", e->name);
        ps->err = 1;
        return 0;
      }
      if (!aggok || inagg) { db_err(ps->db, e->off, "misuse of aggregate: %s()", e->name); ps->err = 1; return 0; }
      e->op = E_AGG;
      e->agg = s->naggs;
      s->aggs = (E **)realloc(s->aggs, (s->naggs + 1) * sizeof(E *));
      s->aggs[s->naggs++] = e;
      for (i = 0; i < e->nlist; i++) if (!resolve(ps, s, e->list[i], aggok, 1)) return 0;
      return 1;
    }
    if (e->star) { db_err(ps->db, e->off, "wrong number of arguments to function %s()", e->name); ps->err = 1; return 0; }
  }
  if (!resolve(ps, s, e->a, aggok, inagg) || !resolve(ps, s, e->b, aggok, inagg) || !resolve(ps, s, e->c, aggok, inagg)) return 0;
  for (i = 0; i < e->nlist; i++) if (!resolve(ps, s, e->list[i], aggok, inagg)) return 0;
  return 1;
}

static int no_table(Ps *ps, Stmt *s) {
  s->tab = find_table(ps->db, s->tname);
  if (!s->tab) { db_err(ps->db, -1, "no such table: %s", s->tname); ps->err = 1; return 1; }   /* sqlite: no position */
  return 0;
}

static Stmt *p_select(Ps *ps) {
  Stmt *s = (Stmt *)calloc(1, sizeof *s);
  int i;
  s->kind = S_SELECT;
  if (accept_kw(ps, "DISTINCT")) s->distinct = 1;
  else accept_kw(ps, "ALL");
  do {
    RCol rc;
    memset(&rc, 0, sizeof rc);
    if (accept_op(ps, "*")) rc.star = 1;
    else {
      rc.e = p_expr(ps);
      if (accept_kw(ps, "AS")) take_name(ps, rc.alias, sizeof rc.alias);
      else if (ps->t.k == T_ID && !is_reserved(&ps->t)) take_name(ps, rc.alias, sizeof rc.alias);
    }
    s->cols = (RCol *)realloc(s->cols, (s->ncols + 1) * sizeof(RCol));
    s->cols[s->ncols++] = rc;
  } while (!ps->err && accept_op(ps, ","));
  if (accept_kw(ps, "FROM")) {
    s->toff = ps->t.off;
    take_name(ps, s->tname, sizeof s->tname);
    if (ps->t.k == T_ID && !is_reserved(&ps->t)) next(ps);   /* an alias: ignored */
    else if (accept_kw(ps, "AS")) next(ps);
  }
  if (accept_kw(ps, "WHERE")) s->where = p_expr(ps);
  if (accept_kw(ps, "GROUP")) {
    expect_kw(ps, "BY");
    do {
      s->group = (E **)realloc(s->group, (s->ngroup + 1) * sizeof(E *));
      s->group[s->ngroup++] = p_expr(ps);
    } while (!ps->err && accept_op(ps, ","));
    if (accept_kw(ps, "HAVING")) s->having = p_expr(ps);
  }
  if (accept_kw(ps, "ORDER")) {
    expect_kw(ps, "BY");
    do {
      OrderBy o;
      o.e = p_expr(ps);
      o.desc = 0;
      if (accept_kw(ps, "DESC")) o.desc = 1; else accept_kw(ps, "ASC");
      s->order = (OrderBy *)realloc(s->order, (s->norder + 1) * sizeof(OrderBy));
      s->order[s->norder++] = o;
    } while (!ps->err && accept_op(ps, ","));
  }
  if (accept_kw(ps, "LIMIT")) {
    s->limit = p_expr(ps);
    if (accept_kw(ps, "OFFSET")) s->offset = p_expr(ps);
    else if (accept_op(ps, ",")) { s->offset = s->limit; s->limit = p_expr(ps); }
  }
  if (ps->err) return s;
  /* names */
  if (s->tname[0] && no_table(ps, s)) return s;
  for (i = 0; i < s->ncols; i++) {
    if (s->cols[i].star && !s->tab) { db_err(ps->db, -1, "no tables specified"); ps->err = 1; return s; }
    if (!resolve(ps, s, s->cols[i].e, 1, 0)) return s;
  }
  if (!resolve(ps, s, s->where, 0, 0)) {
    if (!strncmp(ps->db->err, "misuse", 6)) snprintf(ps->db->err, sizeof ps->db->err, "misuse of aggregate function");
    return s;
  }
  for (i = 0; i < s->ngroup; i++) if (!resolve(ps, s, s->group[i], 0, 0)) return s;
  if (!resolve(ps, s, s->having, 1, 0)) return s;
  for (i = 0; i < s->norder; i++) {
    E *o = s->order[i].e;
    if (o->op == E_LIT && o->v.t == SBT_INTEGER) {   /* ORDER BY N: the result column */
      int n = s->ncols;
      if (o->v.i < 1 || o->v.i > n) { db_err(ps->db, o->off, "%d%s ORDER BY term out of range - should be between 1 and %d",
                                              (int)o->v.i, o->v.i == 1 ? "st" : o->v.i == 2 ? "nd" : o->v.i == 3 ? "rd" : "th", n); ps->err = 1; return s; }
      continue;
    }
    if (o->op == E_COL && o->col != -3) {   /* an alias of a result column */
      int k, found = 0;
      for (k = 0; k < s->ncols; k++)
        if (s->cols[k].alias[0] && !strcasecmp(s->cols[k].alias, o->name)) { o->op = E_LIT; o->v = v_int(k + 1); found = 1; break; }
      if (found) continue;
    }
    if (!resolve(ps, s, o, 1, 0)) return s;
  }
  return s;
}

static int const_value(E *e, V *out);
static Stmt *p_stmt(Ps *ps) {
  Stmt *s = NULL;
  if (accept_kw(ps, "SELECT")) return p_select(ps);
  if (accept_kw(ps, "INSERT")) {
    int i;
    s = (Stmt *)calloc(1, sizeof *s);
    s->kind = S_INSERT;
    expect_kw(ps, "INTO");
    s->toff = ps->t.off;
    take_name(ps, s->tname, sizeof s->tname);
    if (ps->err || no_table(ps, s)) return s;
    if (accept_op(ps, "(")) {
      do {
        char cn[MAXNAME + 1];
        int off = ps->t.off, c;
        if (!take_name(ps, cn, sizeof cn)) return s;
        c = find_col(s->tab, cn);
        if (c == -2) { db_err(ps->db, off, "table %s has no column named %s", s->tab->name, cn); ps->err = 1; return s; }
        s->icols = (int *)realloc(s->icols, (s->nicols + 1) * sizeof(int));
        s->icols[s->nicols++] = c;
      } while (accept_op(ps, ","));
      expect_op(ps, ")");
    } else {
      s->nicols = s->tab->ncols;
      s->icols = (int *)malloc((s->nicols ? s->nicols : 1) * sizeof(int));
      for (i = 0; i < s->nicols; i++) s->icols[i] = i;
    }
    expect_kw(ps, "VALUES");
    do {
      E **row = (E **)calloc(s->nicols ? s->nicols : 1, sizeof(E *));
      int n = 0, off = ps->t.off;
      expect_op(ps, "(");
      s->rows = (E ***)realloc(s->rows, (s->nrows + 1) * sizeof(E **));
      s->rows[s->nrows++] = row;
      if (ps->err) return s;
      do {
        E *e = p_expr(ps);
        if (n < s->nicols) row[n] = e; else e_free(e);
        n++;
      } while (!ps->err && accept_op(ps, ","));
      expect_op(ps, ")");
      if (ps->err) return s;
      if (n != s->nicols) {
        if (s->nrows > 1) db_err(ps->db, off, "all VALUES must have the same number of terms");
        else db_err(ps->db, -1, "table %s has %d columns but %d values were supplied", s->tab->name, s->tab->ncols, n);
        ps->err = 1;
        return s;
      }
      for (i = 0; i < n; i++) if (!resolve(ps, s, row[i], 0, 0)) return s;
    } while (accept_op(ps, ","));
    return s;
  }
  if (accept_kw(ps, "UPDATE")) {
    s = (Stmt *)calloc(1, sizeof *s);
    s->kind = S_UPDATE;
    s->toff = ps->t.off;
    take_name(ps, s->tname, sizeof s->tname);
    if (ps->err || no_table(ps, s)) return s;
    expect_kw(ps, "SET");
    do {
      char cn[MAXNAME + 1];
      int off = ps->t.off, c;
      if (!take_name(ps, cn, sizeof cn)) return s;
      c = find_col(s->tab, cn);
      expect_op(ps, "=");
      if (ps->err) return s;
      if (c == -2) { db_err(ps->db, off, "no such column: %s", cn); ps->err = 1; return s; }
      s->ucols = (int *)realloc(s->ucols, (s->nu + 1) * sizeof(int));
      s->uvals = (E **)realloc(s->uvals, (s->nu + 1) * sizeof(E *));
      s->ucols[s->nu] = c;
      s->uvals[s->nu++] = p_expr(ps);
      if (!resolve(ps, s, s->uvals[s->nu - 1], 0, 0)) return s;
    } while (accept_op(ps, ","));
    if (accept_kw(ps, "WHERE")) { s->where = p_expr(ps); resolve(ps, s, s->where, 0, 0); }
    return s;
  }
  if (accept_kw(ps, "DELETE")) {
    s = (Stmt *)calloc(1, sizeof *s);
    s->kind = S_DELETE;
    expect_kw(ps, "FROM");
    s->toff = ps->t.off;
    take_name(ps, s->tname, sizeof s->tname);
    if (ps->err || no_table(ps, s)) return s;
    if (accept_kw(ps, "WHERE")) { s->where = p_expr(ps); resolve(ps, s, s->where, 0, 0); }
    return s;
  }
  if (accept_kw(ps, "CREATE")) {
    s = (Stmt *)calloc(1, sizeof *s);
    if (accept_kw(ps, "UNIQUE")) {
      s->unique = 1;
      if (!is_kw(&ps->t, "INDEX")) { syntax_err(ps); return s; }
    }
    if (accept_kw(ps, "TABLE")) {
      s->kind = S_CREATE_TABLE;
      if (accept_kw(ps, "IF")) { expect_kw(ps, "NOT"); expect_kw(ps, "EXISTS"); s->ifnot = 1; }
      s->toff = ps->t.off;
      take_name(ps, s->tname, sizeof s->tname);
      expect_op(ps, "(");
      do {
        Col c;
        int depth = 0, n = 0;
        memset(&c, 0, sizeof c);
        c.def = v_null();
        if (ps->err) return s;
        if (is_kw(&ps->t, "PRIMARY") || is_kw(&ps->t, "UNIQUE") || is_kw(&ps->t, "CHECK") ||
            is_kw(&ps->t, "FOREIGN") || is_kw(&ps->t, "CONSTRAINT")) {   /* a table constraint: skipped */
          while (!ps->err && ps->t.k != T_END && !(depth == 0 && (is_op(&ps->t, ",") || is_op(&ps->t, ")")))) {
            if (is_op(&ps->t, "(")) depth++;
            if (is_op(&ps->t, ")")) depth--;
            next(ps);
          }
          continue;
        }
        if (!take_name(ps, c.name, sizeof c.name)) return s;
        /* the type: words up to a constraint keyword, with a (N[, M]) */
        while (ps->t.k == T_ID && !is_reserved(&ps->t) && !is_kw(&ps->t, "CHECK") && !is_kw(&ps->t, "DEFAULT") &&
               !is_kw(&ps->t, "COLLATE") && !is_kw(&ps->t, "REFERENCES") && !is_kw(&ps->t, "CONSTRAINT") &&
               !is_kw(&ps->t, "GENERATED")) {
          n += snprintf(c.type + n, sizeof c.type - n, "%s%.*s", n ? " " : "", ps->t.n, ps->t.p);
          if (n >= (int)sizeof c.type) n = sizeof c.type - 1;
          next(ps);
        }
        if (accept_op(ps, "(")) { while (!ps->err && !is_op(&ps->t, ")") && ps->t.k != T_END) next(ps); expect_op(ps, ")"); }
        /* constraints: PRIMARY KEY on an INTEGER column makes it the rowid; the others are skipped */
        while (!ps->err && ps->t.k != T_END && !(depth == 0 && (is_op(&ps->t, ",") || is_op(&ps->t, ")")))) {
          if (depth == 0 && is_kw(&ps->t, "PRIMARY")) {
            next(ps);
            if (is_kw(&ps->t, "KEY") && !strcasecmp(c.type, "INTEGER")) c.ipk = 1;
            else if (is_kw(&ps->t, "KEY")) c.uniq = 1;   /* another PRIMARY KEY is a unique index */
          }
          if (depth == 0 && is_kw(&ps->t, "UNIQUE")) c.uniq = 1;
          if (depth == 0 && is_kw(&ps->t, "DEFAULT")) {   /* a constant: a literal, -N, +N or (expr) */
            E *d;
            next(ps);
            d = p_unary(ps);
            if (ps->err) return s;
            if (!const_value(d, &c.def)) { db_err(ps->db, -1, "default value of column [%s] is not constant", c.name); ps->err = 1; e_free(d); return s; }
            e_free(d);
            continue;
          }
          if (is_op(&ps->t, "(")) depth++;
          if (is_op(&ps->t, ")")) depth--;
          next(ps);
        }
        s->defs = (Col *)realloc(s->defs, (s->ndefs + 1) * sizeof(Col));
        s->defs[s->ndefs++] = c;
      } while (!ps->err && accept_op(ps, ","));
      expect_op(ps, ")");
      if (!ps->err && find_table(ps->db, s->tname) && !s->ifnot) {
        db_err(ps->db, s->toff, "table %s already exists", s->tname);
        ps->err = 1;
      }
      return s;
    }
    if (accept_kw(ps, "INDEX")) {
      s->kind = S_CREATE_INDEX;
      if (accept_kw(ps, "IF")) { expect_kw(ps, "NOT"); expect_kw(ps, "EXISTS"); s->ifnot = 1; }
      take_name(ps, s->iname, sizeof s->iname);
      expect_kw(ps, "ON");
      s->toff = ps->t.off;
      take_name(ps, s->tname, sizeof s->tname);
      expect_op(ps, "(");
      {
        int off = ps->t.off;
        take_name(ps, s->icol, sizeof s->icol);
        accept_kw(ps, "ASC") || accept_kw(ps, "DESC");
        if (!ps->err && accept_op(ps, ",")) { db_err(ps->db, off, "an index has one column here"); ps->err = 1; return s; }
        expect_op(ps, ")");
        if (ps->err || no_table(ps, s)) return s;
        if (find_col(s->tab, s->icol) == -2) { db_err(ps->db, off, "no such column: %s", s->icol); ps->err = 1; return s; }
      }
      if (find_index(ps->db, s->iname) && !s->ifnot) { db_err(ps->db, -1, "index %s already exists", s->iname); ps->err = 1; }
      return s;
    }
    syntax_err(ps);
    return s;
  }
  if (accept_kw(ps, "DROP")) {
    s = (Stmt *)calloc(1, sizeof *s);
    if (accept_kw(ps, "TABLE")) s->kind = S_DROP_TABLE;
    else if (accept_kw(ps, "INDEX")) s->kind = S_DROP_INDEX;
    else { syntax_err(ps); return s; }
    if (accept_kw(ps, "IF")) { expect_kw(ps, "EXISTS"); s->ifnot = 1; }
    s->toff = ps->t.off;
    take_name(ps, s->tname, sizeof s->tname);
    if (ps->err) return s;
    if (s->kind == S_DROP_TABLE && !find_table(ps->db, s->tname) && !s->ifnot) {
      db_err(ps->db, s->toff, "no such table: %s", s->tname); ps->err = 1;
    }
    if (s->kind == S_DROP_INDEX && !find_index(ps->db, s->tname) && !s->ifnot) {
      db_err(ps->db, s->toff, "no such index: %s", s->tname); ps->err = 1;
    }
    return s;
  }
  syntax_err(ps);
  return s;
}

int sbt_prepare(sbt_db *db, const char *sql, int len, sbt_stmt **out, const char **tail) {
  Ps ps;
  Stmt *s;
  sbt_stmt *st;
  memset(&ps, 0, sizeof ps);
  ps.db = db; ps.src = sql; ps.len = len < 0 ? (int)strlen(sql) : len;
  *out = NULL;
  db->err[0] = 0;
  db->erroff = -1;
  next(&ps);
  while (is_op(&ps.t, ";")) next(&ps);
  if (ps.t.k == T_END) { if (tail) *tail = sql + ps.len; return SBT_OK; }
  s = p_stmt(&ps);
  if (!ps.err && !(is_op(&ps.t, ";") || ps.t.k == T_END)) syntax_err(&ps);
  if (ps.err) {
    int i;
    stmt_free(s);
    for (i = 0; i < ps.nparams; i++) free(ps.pnames[i]);
    free(ps.pnames);
    if (tail) *tail = sql + ps.len;
    return SBT_ERROR;
  }
  if (is_op(&ps.t, ";")) next(&ps);
  if (tail) *tail = sql + (ps.t.k == T_END ? ps.len : ps.t.off);
  st = (sbt_stmt *)calloc(1, sizeof *st);
  st->db = db;
  db->refs++;
  st->s = s;
  st->nparams = ps.nparams;
  st->pnames = ps.pnames;
  st->params = (V *)calloc(ps.nparams ? ps.nparams : 1, sizeof(V));
  {
    int i;
    for (i = 0; i < ps.nparams; i++) st->params[i] = v_null();
  }
  st->cur = -1;
  *out = st;
  return SBT_OK;
}

int sbt_column_count(sbt_stmt *st) {
  Stmt *s = st->s;
  int i, n = 0;
  if (s->kind != S_SELECT) return 0;
  for (i = 0; i < s->ncols; i++) n += s->cols[i].star ? s->tab->ncols : 1;
  return n;
}

int sbt_bind_parameter_index(sbt_stmt *st, const char *name) {
  int i;
  for (i = 0; i < st->nparams; i++) if (!strcmp(st->pnames[i], name)) return i + 1;
  return 0;
}
static V *param_slot(sbt_stmt *st, int idx) { return idx >= 1 && idx <= st->nparams ? &st->params[idx - 1] : NULL; }
void sbt_bind_null(sbt_stmt *st, int idx) { V *p = param_slot(st, idx); if (p) v_free(p); }
void sbt_bind_int64(sbt_stmt *st, int idx, int64_t v) { V *p = param_slot(st, idx); if (p) { v_free(p); *p = v_int(v); } }
void sbt_bind_double(sbt_stmt *st, int idx, double v) { V *p = param_slot(st, idx); if (p) { v_free(p); *p = v_real(v); } }
void sbt_bind_text(sbt_stmt *st, int idx, const char *s, int n) { V *p = param_slot(st, idx); if (p) { v_free(p); *p = v_text(s, n); } }

/* ------------------------------------------------------------------ evaluation */

typedef struct {
  sbt_stmt *st;
  Table *tab;
  V *row; int64_t rowid;   /* the current row (NULL: none) */
  V *aggv;                 /* the aggregate results of the current group */
  int err;
} Ctx;

static V eval(Ctx *cx, E *e);

static V arith(int bop, V a, V b) {
  a = v_numeric(a); b = v_numeric(b);
  if (a.t == SBT_NULL || b.t == SBT_NULL) return v_null();
  if (a.t == SBT_INTEGER && b.t == SBT_INTEGER) {
    int64_t x = a.i, y = b.i, r;
    switch (bop) {
      case B_ADD: if (!__builtin_add_overflow(x, y, &r)) return v_int(r); return v_real((double)x + (double)y);
      case B_SUB: if (!__builtin_sub_overflow(x, y, &r)) return v_int(r); return v_real((double)x - (double)y);
      case B_MUL: if (!__builtin_mul_overflow(x, y, &r)) return v_int(r); return v_real((double)x * (double)y);
      case B_DIV: if (y == 0) return v_null(); if (x == INT64_MIN && y == -1) return v_real(9223372036854775808.0); return v_int(x / y);
      case B_MOD: if (y == 0) return v_null(); if (y == -1) return v_int(0); return v_int(x % y);
    }
  }
  {
    double x = a.t == SBT_INTEGER ? (double)a.i : a.r, y = b.t == SBT_INTEGER ? (double)b.i : b.r;
    switch (bop) {
      case B_ADD: return v_real(x + y);
      case B_SUB: return v_real(x - y);
      case B_MUL: return v_real(x * y);
      case B_DIV: if (y == 0) return v_null(); return v_real(x / y);
      case B_MOD: {
        int64_t xi = (int64_t)x, yi = (int64_t)y;
        if (yi == 0) return v_null();
        return v_real((double)(xi % yi));
      }
    }
  }
  return v_null();
}

static int64_t v_toint(V v) {
  v = v_numeric(v);
  return v.t == SBT_INTEGER ? v.i : v.t == SBT_FLOAT ? (int64_t)v.r : 0;
}

/* the affinity of an expression that is a plain column, else -1 */
static int e_aff(Ctx *cx, E *e) {
  if (e->op == E_COL && cx->tab) return e->col < 0 || e->col == cx->tab->ipk ? AFF_INTEGER : cx->tab->cols[e->col].aff;
  return -1;
}

/* comparison with sqlite's affinity rules: a numeric column makes a text operand a number, a text
   column makes a number text */
static int cmp_aff(Ctx *cx, E *ea, E *eb, V *a, V *b) {
  int fa = e_aff(cx, ea), fb = e_aff(cx, eb);
  if ((fa == AFF_INTEGER || fa == AFF_REAL || fa == AFF_NUMERIC) && fb != AFF_INTEGER && fb != AFF_REAL && fb != AFF_NUMERIC)
    *b = apply_affinity(*b, AFF_NUMERIC);
  else if ((fb == AFF_INTEGER || fb == AFF_REAL || fb == AFF_NUMERIC) && fa != AFF_INTEGER && fa != AFF_REAL && fa != AFF_NUMERIC)
    *a = apply_affinity(*a, AFF_NUMERIC);
  else if (fa == AFF_TEXT && (fb < 0 || fb == AFF_NONE)) *b = apply_affinity(*b, AFF_TEXT);
  else if (fb == AFF_TEXT && (fa < 0 || fa == AFF_NONE)) *a = apply_affinity(*a, AFF_TEXT);
  return v_cmp(*a, *b);
}

static int like(const char *p, const char *s) {
  for (; *p; p++, s++) {
    if (*p == '%') {
      while (*p == '%') p++;
      if (!*p) return 1;
      for (; *s; s++) if (like(p, s)) return 1;
      return 0;
    }
    if (!*s) return 0;
    if (*p == '_') { if ((*s & 0xc0) == 0xc0) while ((s[1] & 0xc0) == 0x80) s++; continue; }
    if (tolower((unsigned char)*p) != tolower((unsigned char)*s)) return 0;
  }
  return !*s;
}

static int utf8_len(const char *s, int n) {
  int i, c = 0;
  for (i = 0; i < n; i++) if ((s[i] & 0xc0) != 0x80) c++;
  return c;
}
/* byte offset of character k (0-based) */
static int utf8_off(const char *s, int n, int k) {
  int i = 0;
  while (k > 0 && i < n) { i++; while (i < n && (s[i] & 0xc0) == 0x80) i++; k--; }
  return i;
}

/* round |v| < 2^52 to d (1..30) decimals as sqlite's round(): the exact decimal value of the double
   decides, a tie goes away from zero. glibc's "%.*f" alone rounds a tie to even (round(0.125, 2)
   is 0.13 in sqlite, "%.2f" gives 0.12), and scaling by 10^d first moves values across the half
   (797.68499999999995, the double of 797.685, became 797.69). 340 decimals show every digit of a
   double above 1e-87; anything smaller rounds to 0 at 30 decimals anyway. */
static double round_dec(double v, int d) {
  char buf[400], *dot, *p;
  int up, neg = v < 0;
  snprintf(buf, sizeof buf, "%.340f", neg ? -v : v);
  dot = strchr(buf, '.');
  p = dot + 1 + d;                         /* the first dropped digit */
  up = *p >= '5';                          /* exact digits: a '5' is a tie or above it, both round away */
  *p = '\0';
  if (up) {                                /* add one unit in the last kept digit */
    char *q = p - 1;
    for (;; q--) {
      if (q == dot) continue;
      if (q < buf) { memmove(buf + 1, buf, strlen(buf) + 1); buf[0] = '1'; break; }
      if (*q == '9') *q = '0';
      else { (*q)++; break; }
    }
  }
  v = strtod(buf, NULL);
  return neg ? -v : v;
}

static V func(Ctx *cx, E *e) {
  const char *f = e->name;
  V a[3];
  int n = e->nlist, i;
  V r = v_null();
  if (!strcasecmp(f, "coalesce") || !strcasecmp(f, "ifnull")) {
    if ((!strcasecmp(f, "ifnull") && n != 2) || n < 2) goto badargs;
    for (i = 0; i < n; i++) { V v = eval(cx, e->list[i]); if (v.t != SBT_NULL) return v; }
    return v_null();
  }
  if (!strcasecmp(f, "min") || !strcasecmp(f, "max")) {   /* the scalar forms, 2+ arguments */
    int mx = !strcasecmp(f, "max");
    for (i = 0; i < n; i++) {
      V v = eval(cx, e->list[i]);
      if (v.t == SBT_NULL) { v_free(&r); return v; }
      if (i == 0 || (mx ? v_cmp(v, r) > 0 : v_cmp(v, r) < 0)) { v_free(&r); r = v; } else v_free(&v);
    }
    return r;
  }
  if (n > 3) goto badargs;
  for (i = 0; i < n; i++) a[i] = eval(cx, e->list[i]);
  if (!strcasecmp(f, "abs") && n == 1) {
    V x = v_numeric(a[0]);
    if (x.t == SBT_INTEGER) r = v_int(x.i < 0 ? -x.i : x.i);
    else if (x.t == SBT_FLOAT) r = v_real(fabs(x.r));
  } else if (!strcasecmp(f, "length") && n == 1) {
    if (a[0].t == SBT_TEXT) r = v_int(utf8_len(a[0].s, a[0].n));
    else if (a[0].t != SBT_NULL) { int l; char *s = v_str(a[0], &l); r = v_int(l); free(s); }
  } else if ((!strcasecmp(f, "lower") || !strcasecmp(f, "upper")) && n == 1) {
    if (a[0].t != SBT_NULL) {
      int l, k, up = !strcasecmp(f, "upper");
      char *s = v_str(a[0], &l);
      for (k = 0; k < l; k++) if (!(s[k] & 0x80)) s[k] = up ? toupper((unsigned char)s[k]) : tolower((unsigned char)s[k]);
      r = v_take(s, l);
    }
  } else if (!strcasecmp(f, "nullif") && n == 2) {
    r = v_cmp(a[0], a[1]) == 0 ? v_null() : v_copy(a[0]);
  } else if (!strcasecmp(f, "typeof") && n == 1) {
    const char *t = a[0].t == SBT_INTEGER ? "integer" : a[0].t == SBT_FLOAT ? "real" : a[0].t == SBT_TEXT ? "text" : "null";
    r = v_text(t, strlen(t));
  } else if ((!strcasecmp(f, "substr") || !strcasecmp(f, "substring")) && (n == 2 || n == 3)) {
    if (a[0].t != SBT_NULL && a[1].t != SBT_NULL && (n == 2 || a[2].t != SBT_NULL)) {
      int l, chars;
      char *s = v_str(a[0], &l);
      int64_t start = v_toint(a[1]), len;
      chars = utf8_len(s, l);
      len = n == 3 ? v_toint(a[2]) : chars + 1;
      if (start < 0) start = chars + start + 1;
      else if (start == 0) { start = 1; len--; }
      if (len < 0) { start += len; len = -len; if (start < 1) { len += start - 1; start = 1; } }
      if (start < 1) { len += start - 1; start = 1; }
      if (len < 0) len = 0;
      {
        int b = utf8_off(s, l, (int)(start - 1)), en = utf8_off(s, l, (int)(start - 1 + (len > chars ? chars : len)));
        if (start - 1 > chars) b = en = l;
        r = v_text(s + b, en - b);
      }
      free(s);
    }
  } else if (!strcasecmp(f, "round") && (n == 1 || n == 2)) {
    if (a[0].t != SBT_NULL) {
      V x = v_numeric(a[0]);
      int64_t d = n == 2 ? v_toint(a[1]) : 0;
      double v = x.t == SBT_INTEGER ? (double)x.i : x.r;
      if (d < 0) d = 0;
      if (d > 30) d = 30;
      /* as sqlite's roundFunc: no fraction above 2^52; 0 digits round half away from zero; else the
         exact decimal of the double is rounded by printing it (scaling by 10^d first rounded
         797.68499999999995, the double of 797.685, up to 797.69; sqlite gives 797.68) */
      if (v < -4503599627370496.0 || v > 4503599627370496.0) ;
      else if (d == 0) v = (double)(int64_t)(v + (v < 0 ? -0.5 : 0.5));
      else v = round_dec(v, (int)d);
      r = v_real(v);
    }
  } else if ((!strcasecmp(f, "trim") || !strcasecmp(f, "ltrim") || !strcasecmp(f, "rtrim")) && (n == 1 || n == 2)) {
    if (a[0].t != SBT_NULL && (n == 1 || a[1].t != SBT_NULL)) {
      int l, cl = 1, b = 0, en;
      char *s = v_str(a[0], &l), *cs = n == 2 ? v_str(a[1], &cl) : strdup(" ");
      en = l;
      if (strcasecmp(f, "rtrim")) while (b < en && memchr(cs, s[b], cl)) b++;
      if (strcasecmp(f, "ltrim")) while (en > b && memchr(cs, s[en - 1], cl)) en--;
      r = v_text(s + b, en - b);
      free(s); free(cs);
    }
  } else if (!strcasecmp(f, "replace") && n == 3) {
    if (a[0].t != SBT_NULL && a[1].t != SBT_NULL && a[2].t != SBT_NULL) {
      int l, pl, rl, k;
      char *s = v_str(a[0], &l), *p = v_str(a[1], &pl), *rp = v_str(a[2], &rl);
      Buf b = { 0, 0, 0 };
      if (pl == 0) buf_put(&b, s, l);
      else for (k = 0; k < l;) {
        if (k + pl <= l && !memcmp(s + k, p, pl)) { buf_put(&b, rp, rl); k += pl; }
        else buf_u8(&b, s[k++]);
      }
      r = v_text(b.n ? (char *)b.p : "", (int)b.n);
      free(b.p); free(s); free(p); free(rp);
    }
  } else if (!strcasecmp(f, "instr") && n == 2) {
    if (a[0].t != SBT_NULL && a[1].t != SBT_NULL) {
      int l, pl, k;
      char *s = v_str(a[0], &l), *p = v_str(a[1], &pl);
      r = v_int(0);
      for (k = 0; k + pl <= l; k++) if (!memcmp(s + k, p, pl)) { r = v_int(utf8_len(s, k) + 1); break; }
      free(s); free(p);
    }
  } else {
    for (i = 0; i < n; i++) v_free(&a[i]);
    goto badargs;
  }
  for (i = 0; i < n; i++) v_free(&a[i]);
  return r;
badargs:
  if (!cx->err) {
    db_err(cx->st->db, e->off, "wrong number of arguments to function %s()", e->name);
    cx->err = 1;
  }
  return v_null();
}

static V eval(Ctx *cx, E *e) {
  V a, b, r;
  if (cx->err) return v_null();
  switch (e->op) {
    case E_LIT: return v_copy(e->v);
    case E_PARAM: return v_copy(cx->st->params[e->param]);
    case E_COL:
      if (!cx->row) return v_null();
      return v_copy(col_value(cx->tab, cx->row, cx->rowid, e->col));
    case E_AGG: return cx->aggv ? v_copy(cx->aggv[e->agg]) : v_null();
    case E_NEG:
      a = v_numeric(eval(cx, e->a));
      if (a.t == SBT_INTEGER) return a.i == INT64_MIN ? v_real(9223372036854775808.0) : v_int(-a.i);
      if (a.t == SBT_FLOAT) return v_real(-a.r);
      return a;
    case E_POS: return eval(cx, e->a);
    case E_BITNOT:
      a = eval(cx, e->a);
      if (a.t == SBT_NULL) return a;
      r = v_int(~v_toint(a)); v_free(&a); return r;
    case E_NOT:
      a = eval(cx, e->a);
      if (a.t == SBT_NULL) return a;
      r = v_int(!is_true(a)); v_free(&a); return r;
    case E_AND: case E_OR: {
      int x, y, nx, ny;
      a = eval(cx, e->a); nx = a.t == SBT_NULL; x = !nx && is_true(a); v_free(&a);
      if (e->op == E_AND && !nx && !x) return v_int(0);
      if (e->op == E_OR && x) return v_int(1);
      b = eval(cx, e->b); ny = b.t == SBT_NULL; y = !ny && is_true(b); v_free(&b);
      if (e->op == E_AND) { if (!ny && !y) return v_int(0); if (nx || ny) return v_null(); return v_int(1); }
      if (y) return v_int(1);
      if (nx || ny) return v_null();
      return v_int(0);
    }
    case E_ISNULL: case E_NOTNULL:
      a = eval(cx, e->a); r = v_int((a.t == SBT_NULL) == (e->op == E_ISNULL)); v_free(&a); return r;
    case E_IS: case E_ISNOT: {
      int eq;
      a = eval(cx, e->a); b = eval(cx, e->b);
      eq = (a.t == SBT_NULL || b.t == SBT_NULL) ? (a.t == b.t) : cmp_aff(cx, e->a, e->b, &a, &b) == 0;
      v_free(&a); v_free(&b);
      return v_int(e->op == E_IS ? eq : !eq);
    }
    case E_BIN:
      a = eval(cx, e->a); b = eval(cx, e->b);
      if (a.t == SBT_NULL || b.t == SBT_NULL) { v_free(&a); v_free(&b); return v_null(); }
      switch (e->bop) {
        case B_CAT: {
          int la, lb;
          char *sa = v_str(a, &la), *sb = v_str(b, &lb), *s = (char *)malloc(la + lb + 1);
          memcpy(s, sa, la); memcpy(s + la, sb, lb); s[la + lb] = 0;
          free(sa); free(sb);
          r = v_take(s, la + lb);
          break;
        }
        case B_ADD: case B_SUB: case B_MUL: case B_DIV: case B_MOD: r = arith(e->bop, a, b); break;
        case B_SHL: case B_SHR: case B_BAND: case B_BOR: {
          int64_t x = v_toint(a), y = v_toint(b);
          if (e->bop == B_BAND) r = v_int(x & y);
          else if (e->bop == B_BOR) r = v_int(x | y);
          else {
            if (e->bop == B_SHR) y = -y;
            r = v_int(y >= 64 ? 0 : y <= -64 ? (x < 0 ? -1 : 0) : y >= 0 ? (int64_t)((uint64_t)x << y) : x >> -y);
          }
          break;
        }
        default: {
          int c = cmp_aff(cx, e->a, e->b, &a, &b);
          int t = e->bop == B_LT ? c < 0 : e->bop == B_LE ? c <= 0 : e->bop == B_GT ? c > 0 :
                  e->bop == B_GE ? c >= 0 : e->bop == B_EQ ? c == 0 : c != 0;
          r = v_int(t);
        }
      }
      v_free(&a); v_free(&b);
      return r;
    case E_IN: {
      int i, found = 0, sawnull = 0;
      a = eval(cx, e->a);
      if (a.t == SBT_NULL) return a;
      for (i = 0; i < e->nlist && !found; i++) {
        V x = eval(cx, e->list[i]), aa = v_copy(a);
        if (x.t == SBT_NULL) sawnull = 1;
        else if (cmp_aff(cx, e->a, e->list[i], &aa, &x) == 0) found = 1;
        v_free(&x); v_free(&aa);
      }
      v_free(&a);
      if (found) return v_int(!e->neg);
      if (sawnull) return v_null();
      return v_int(e->neg);
    }
    case E_BETWEEN: {
      V lo = eval(cx, e->b), hi = eval(cx, e->c), a2;
      int x = 1, y = 1;
      a = eval(cx, e->a);
      a2 = v_copy(a);
      if (a.t == SBT_NULL || lo.t == SBT_NULL || hi.t == SBT_NULL) {
        int definite_false = (a.t != SBT_NULL && lo.t != SBT_NULL && cmp_aff(cx, e->a, e->b, &a, &lo) < 0) ||
                             (a2.t != SBT_NULL && hi.t != SBT_NULL && cmp_aff(cx, e->a, e->c, &a2, &hi) > 0);
        v_free(&a); v_free(&a2); v_free(&lo); v_free(&hi);
        return definite_false ? v_int(e->neg) : v_null();
      }
      x = cmp_aff(cx, e->a, e->b, &a, &lo) >= 0;
      y = cmp_aff(cx, e->a, e->c, &a2, &hi) <= 0;
      v_free(&a); v_free(&a2); v_free(&lo); v_free(&hi);
      return v_int((x && y) != e->neg);
    }
    case E_LIKE: {
      int la, lb, m;
      char *sa, *sb;
      a = eval(cx, e->a); b = eval(cx, e->b);
      if (a.t == SBT_NULL || b.t == SBT_NULL) { v_free(&a); v_free(&b); return v_null(); }
      sa = v_str(a, &la); sb = v_str(b, &lb);
      m = like(sb, sa);
      free(sa); free(sb); v_free(&a); v_free(&b);
      return v_int(m != e->neg);
    }
    case E_CASE: {
      int i;
      V base = e->a ? eval(cx, e->a) : v_null();
      for (i = 0; i + 1 < e->nlist; i += 2) {
        V w = eval(cx, e->list[i]);
        int hit;
        if (e->a) {
          V bb = v_copy(base);
          hit = base.t != SBT_NULL && w.t != SBT_NULL && cmp_aff(cx, e->a, e->list[i], &bb, &w) == 0;
          v_free(&bb);
        } else hit = is_true(w);
        v_free(&w);
        if (hit) { v_free(&base); return eval(cx, e->list[i + 1]); }
      }
      v_free(&base);
      return e->b ? eval(cx, e->b) : v_null();
    }
    case E_CAST:
      a = eval(cx, e->a);
      if (a.t == SBT_NULL) return a;
      if (e->col == AFF_INTEGER) { r = v_int(v_toint(a)); v_free(&a); return r; }
      if (e->col == AFF_REAL) { V x = v_numeric(a); r = v_real(x.t == SBT_INTEGER ? (double)x.i : x.r); v_free(&a); return r; }
      if (e->col == AFF_NUMERIC) { r = v_numeric(a); if (r.t != SBT_TEXT) v_free(&a); return r; }
      return apply_affinity(a, e->col);
    case E_FUNC: return func(cx, e);
  }
  return v_null();
}

/* ------------------------------------------------------------------ scans and plans */

/* the rows to visit: a range of the rowid tree or of an index, else all rows */
typedef struct {
  int kind;            /* 0 all, 1 rowid range, 2 index range */
  Index *ix;
  V lo, hi; int loinc, hiinc, haslo, hashi;
} Plan;

static int const_expr(E *e) {
  int i;
  if (!e) return 1;
  if (e->op == E_COL || e->op == E_AGG) return 0;
  if (!const_expr(e->a) || !const_expr(e->b) || !const_expr(e->c)) return 0;
  for (i = 0; i < e->nlist; i++) if (!const_expr(e->list[i])) return 0;
  return 1;
}

/* a bound for column col from the conjunct e (col OP const, const OP col, col BETWEEN a AND b) */
static void plan_bound(Ctx *cx, E *e, int col, Plan *pl) {
  E *c = NULL, *k = NULL;
  int bop;
  if (e->op == E_AND) { plan_bound(cx, e->a, col, pl); plan_bound(cx, e->b, col, pl); return; }
  if (e->op == E_BETWEEN && !e->neg && e->a->op == E_COL && e->a->col == col && const_expr(e->b) && const_expr(e->c)) {
    V lo = eval(cx, e->b), hi = eval(cx, e->c);
    if (lo.t != SBT_NULL && !pl->haslo) { pl->lo = lo; pl->haslo = 1; pl->loinc = 1; } else v_free(&lo);
    if (hi.t != SBT_NULL && !pl->hashi) { pl->hi = hi; pl->hashi = 1; pl->hiinc = 1; } else v_free(&hi);
    return;
  }
  if (e->op != E_BIN || e->bop < B_LT || e->bop == B_NE) return;
  bop = e->bop;
  if (e->a->op == E_COL && e->a->col == col && const_expr(e->b)) { c = e->a; k = e->b; }
  else if (e->b->op == E_COL && e->b->col == col && const_expr(e->a)) {
    c = e->b; k = e->a;
    bop = bop == B_LT ? B_GT : bop == B_GT ? B_LT : bop == B_LE ? B_GE : bop == B_GE ? B_LE : bop;
  }
  if (!c) return;
  {
    V v = eval(cx, k);
    int aff = e_aff(cx, c);
    if (v.t == SBT_NULL) { v_free(&v); return; }
    v = apply_affinity(v, aff == AFF_TEXT ? AFF_TEXT : aff == AFF_NONE ? AFF_NONE : AFF_NUMERIC);
    if ((bop == B_EQ || bop == B_GT || bop == B_GE) && !pl->haslo) { pl->lo = v_copy(v); pl->haslo = 1; pl->loinc = bop != B_GT; }
    if ((bop == B_EQ || bop == B_LT || bop == B_LE) && !pl->hashi) { pl->hi = v_copy(v); pl->hashi = 1; pl->hiinc = bop != B_LT; }
    v_free(&v);
  }
}

static Plan make_plan(Ctx *cx, E *where) {
  Plan pl;
  int k;
  memset(&pl, 0, sizeof pl);
  pl.lo = pl.hi = v_null();
  if (!where || !cx->tab) return pl;
  /* the rowid first, then an index; equality is the tightest */
  plan_bound(cx, where, cx->tab->ipk >= 0 ? cx->tab->ipk : -1, &pl);
  if (cx->tab->ipk >= 0 && !pl.haslo && !pl.hashi) plan_bound(cx, where, -1, &pl);
  if (pl.haslo || pl.hashi) {
    /* a rowid bound must be a number */
    if ((pl.haslo && pl.lo.t == SBT_TEXT) || (pl.hashi && pl.hi.t == SBT_TEXT)) {
      v_free(&pl.lo); v_free(&pl.hi);
      pl.haslo = pl.hashi = 0;
    } else { pl.kind = 1; return pl; }
  }
  for (k = 0; k < cx->tab->nidx; k++) {
    Index *ix = cx->tab->idx[k];
    plan_bound(cx, where, ix->col, &pl);
    if (pl.haslo || pl.hashi) { pl.kind = 2; pl.ix = ix; return pl; }
  }
  return pl;
}

/* visit the rowids of a plan in order: calls fn(cx, rowid, off, arg) with the row loaded in cx */
typedef int (*RowFn)(Ctx *cx, void *arg);

static int run_plan(Ctx *cx, Plan *pl, RowFn fn, void *arg) {
  sbt_db *db = cx->st->db;
  Table *tb = cx->tab;
  int nc = tb->ncols, i, rc = 0;
  V *vals = (V *)calloc(nc ? nc : 1, sizeof(V));
  int64_t *ids = NULL; size_t nids = 0, cap = 0, j;
  Cur c;
  /* collect the rowids first: fn may change the trees */
  if (pl->kind == 2) {
    unsigned char k[80];
    if (pl->haslo) idx_key(pl->lo, INT64_MIN, k);
    c = bt_seek(db, &TIDX, pl->ix->root, pl->haslo ? k : NULL);
    for (; c.pg; bt_next(db, &c)) {
      unsigned char *cl = bt_cell(db, &TIDX, c);
      if (pl->hashi) {
        unsigned char hk[80];
        idx_key(pl->hi, INT64_MAX, hk);
        if (idx_cmp(cl, hk, 0) > 0) break;
      }
      if (nids == cap) { cap = cap ? cap * 2 : 64; ids = (int64_t *)realloc(ids, cap * sizeof *ids); }
      ids[nids++] = get_i64(cl + 72);
    }
  } else {
    unsigned char k[8];
    int64_t lo = INT64_MIN, hi = INT64_MAX;
    int empty = 0;
    if (pl->kind == 1) {
      if (pl->haslo) {
        V v = v_numeric(pl->lo);
        if (v.t == SBT_INTEGER) lo = pl->loinc ? v.i : (v.i == INT64_MAX ? (empty = 1, v.i) : v.i + 1);
        else { double d = ceil(v.r); lo = d > 9.2e18 ? (empty = 1, INT64_MAX) : d < -9.2e18 ? INT64_MIN : (int64_t)d; if (!pl->loinc && d == v.r) lo++; }
      }
      if (pl->hashi) {
        V v = v_numeric(pl->hi);
        if (v.t == SBT_INTEGER) hi = pl->hiinc ? v.i : (v.i == INT64_MIN ? (empty = 1, v.i) : v.i - 1);
        else { double d = floor(v.r); hi = d < -9.2e18 ? (empty = 1, INT64_MIN) : d > 9.2e18 ? INT64_MAX : (int64_t)d; if (!pl->hiinc && d == v.r) hi--; }
      }
    }
    put_i64(k, lo);
    if (!empty)
      for (c = bt_seek(db, &TTAB, tb->root, pl->kind == 1 ? k : NULL); c.pg; bt_next(db, &c)) {
        int64_t id = get_i64(bt_cell(db, &TTAB, c));
        if (id > hi) break;
        if (nids == cap) { cap = cap ? cap * 2 : 64; ids = (int64_t *)realloc(ids, cap * sizeof *ids); }
        ids[nids++] = id;
      }
  }
  for (j = 0; j < nids && !cx->err; j++) {
    int64_t off = tab_find(db, tb, ids[j]);
    if (off < 0) continue;
    cx->rowid = row_read(db, off, nc, vals);
    cx->row = vals;
    rc = fn(cx, arg);
    for (i = 0; i < nc; i++) v_free(&vals[i]);
    cx->row = NULL;
    if (rc) break;
  }
  free(ids);
  free(vals);
  return rc;
}

static int where_ok(Ctx *cx, E *where) {
  V w;
  int t;
  if (!where) return 1;
  w = eval(cx, where);
  t = is_true(w);
  v_free(&w);
  return t;
}

/* the value of a constant expression (no columns, no parameters): 0 if it is none */
static int has_param(E *e) {
  int i;
  if (!e) return 0;
  if (e->op == E_PARAM) return 1;
  if (has_param(e->a) || has_param(e->b) || has_param(e->c)) return 1;
  for (i = 0; i < e->nlist; i++) if (has_param(e->list[i])) return 1;
  return 0;
}
static int const_value(E *e, V *out) {
  Ctx cx;
  sbt_stmt st;
  if (!const_expr(e) || has_param(e) || e->op == E_FUNC) return 0;
  memset(&cx, 0, sizeof cx);
  memset(&st, 0, sizeof st);
  cx.st = &st;
  v_free(out);
  *out = eval(&cx, e);
  return !cx.err;
}

/* ------------------------------------------------------------------ SELECT */

typedef struct { V *key; V *aggs; V *last; int64_t lastid; int haslast; int64_t *cnt; double *sum, *err; int *isint; int64_t *isum; int *sumover; } Group;

/* sqlite's Kahan-Babuska-Neumaier summation of a sum/total/avg */
static void kbn_add(double *sum, double *err, double r) {
  volatile double s = *sum, t = s + r;
  if (fabs(s) > fabs(r)) *err += (s - t) + r; else *err += (r - t) + s;
  *sum = t;
}

typedef struct {
  Stmt *s;
  int nout, nkeys;     /* result columns, sort keys */
  V *out; int nrows, cap;   /* rows of nout + nkeys values */
  Group *groups; int ngroups, gcap;
  int aggq;
} Sel;

static void sel_push(Sel *q, V *vals) {
  int w = q->nout + q->nkeys, i;
  if (q->nrows == q->cap) { q->cap = q->cap ? q->cap * 2 : 64; q->out = (V *)realloc(q->out, (size_t)q->cap * w * sizeof(V)); }
  for (i = 0; i < w; i++) q->out[(size_t)q->nrows * w + i] = vals[i];
  q->nrows++;
}

/* the result values of the current row (or group) plus its ORDER BY keys */
static void sel_row(Ctx *cx, Sel *q) {
  Stmt *s = q->s;
  int w = q->nout + q->nkeys, i, k, n = 0;
  V *vals = (V *)calloc(w ? w : 1, sizeof(V));
  for (i = 0; i < s->ncols; i++) {
    if (s->cols[i].star) {
      for (k = 0; k < s->tab->ncols; k++) vals[n++] = cx->row ? v_copy(col_value(s->tab, cx->row, cx->rowid, k)) : v_null();
    } else vals[n++] = eval(cx, s->cols[i].e);
  }
  for (i = 0; i < s->norder; i++) {
    E *o = s->order[i].e;
    if (o->op == E_LIT && o->v.t == SBT_INTEGER) vals[n++] = v_null();   /* filled below */
    else vals[n++] = eval(cx, o);
  }
  /* ORDER BY N / alias: the result column (with * the column counts) */
  for (i = 0; i < s->norder; i++) {
    E *o = s->order[i].e;
    if (o->op == E_LIT && o->v.t == SBT_INTEGER) {
      int col = (int)o->v.i - 1, pos = 0;
      for (k = 0; k < col && k < s->ncols; k++) pos += s->cols[k].star ? s->tab->ncols : 1;
      vals[q->nout + i] = v_copy(vals[pos]);
    }
  }
  sel_push(q, vals);
  free(vals);
}

static int sel_visit(Ctx *cx, void *arg) {
  Sel *q = (Sel *)arg;
  Stmt *s = q->s;
  int i, g;
  if (!where_ok(cx, s->where)) return 0;
  if (!q->aggq) { sel_row(cx, q); return 0; }
  {
    V *key = (V *)calloc(s->ngroup ? s->ngroup : 1, sizeof(V));
    Group *gr = NULL;
    for (i = 0; i < s->ngroup; i++) key[i] = eval(cx, s->group[i]);
    for (g = 0; g < q->ngroups; g++) {
      int same = 1;
      for (i = 0; i < s->ngroup && same; i++) same = v_cmp(q->groups[g].key[i], key[i]) == 0;
      if (same) { gr = &q->groups[g]; break; }
    }
    if (!gr) {
      int na = s->naggs ? s->naggs : 1;
      if (q->ngroups == q->gcap) { q->gcap = q->gcap ? q->gcap * 2 : 16; q->groups = (Group *)realloc(q->groups, q->gcap * sizeof(Group)); }
      gr = &q->groups[q->ngroups++];
      memset(gr, 0, sizeof *gr);
      gr->key = key; key = NULL;
      gr->aggs = (V *)calloc(na, sizeof(V));
      for (i = 0; i < s->naggs; i++) gr->aggs[i] = v_null();
      gr->cnt = (int64_t *)calloc(na, sizeof(int64_t));
      gr->sum = (double *)calloc(na, sizeof(double));
      gr->err = (double *)calloc(na, sizeof(double));
      gr->isint = (int *)calloc(na, sizeof(int));
      gr->isum = (int64_t *)calloc(na, sizeof(int64_t));
      gr->sumover = (int *)calloc(na, sizeof(int));
      for (i = 0; i < s->naggs; i++) gr->isint[i] = 1;
    }
    if (key) { for (i = 0; i < s->ngroup; i++) v_free(&key[i]); free(key); }
    for (i = 0; i < s->naggs; i++) {
      E *a = s->aggs[i];
      const char *f = a->name;
      V v;
      if (!strcasecmp(f, "count") && a->star) { gr->cnt[i]++; continue; }
      v = eval(cx, a->list[0]);
      if (v.t == SBT_NULL) continue;
      gr->cnt[i]++;
      if (!strcasecmp(f, "min") || !strcasecmp(f, "max")) {
        int mx = !strcasecmp(f, "max");
        if (gr->cnt[i] == 1 || (mx ? v_cmp(v, gr->aggs[i]) > 0 : v_cmp(v, gr->aggs[i]) < 0)) {
          v_free(&gr->aggs[i]); gr->aggs[i] = v;
          /* sqlite: the other columns of a min/max query come from that row */
          if (s->naggs == 1) {
            int k, nc = s->tab ? s->tab->ncols : 0;
            if (gr->haslast) for (k = 0; k < nc; k++) v_free(&gr->last[k]);
            else gr->last = (V *)calloc(nc ? nc : 1, sizeof(V));
            for (k = 0; k < nc; k++) gr->last[k] = v_copy(cx->row[k]);
            gr->lastid = cx->rowid; gr->haslast = 2;
          }
        } else v_free(&v);
        continue;
      }
      if (strcasecmp(f, "count")) {
        V n = v_numeric(v);
        if (n.t == SBT_INTEGER && gr->isint[i] && !gr->sumover[i]) {
          int64_t r;
          if (__builtin_add_overflow(gr->isum[i], n.i, &r)) gr->sumover[i] = 1; else gr->isum[i] = r;
        } else if (n.t != SBT_INTEGER) gr->isint[i] = 0;
        kbn_add(&gr->sum[i], &gr->err[i], n.t == SBT_INTEGER ? (double)n.i : n.r);
      }
      v_free(&v);
    }
    /* the bare columns of an aggregate query: the first row of the group, as sqlite 3.54 (unless
       min/max chose one) */
    if (cx->row && !gr->haslast) {
      int k, nc = s->tab ? s->tab->ncols : 0;
      gr->last = (V *)calloc(nc ? nc : 1, sizeof(V));
      for (k = 0; k < nc; k++) gr->last[k] = v_copy(cx->row[k]);
      gr->lastid = cx->rowid; gr->haslast = 1;
    }
  }
  return 0;
}

static Sel *sel_q;   /* the query being sorted (qsort has no context argument) */
static int sel_cmp(const V *a, const V *b) {
  Stmt *s = sel_q->s;
  int i, c;
  for (i = 0; i < s->norder; i++) {
    c = v_cmp(a[sel_q->nout + i], b[sel_q->nout + i]);
    if (c) return s->order[i].desc ? -c : c;
  }
  return 0;
}
/* a stable merge sort of the rows (w values each): equal keys keep the scan order, as sqlite */
static void sel_sort(V *rows, int n, int w) {
  V *tmp;
  int width, i;
  if (n < 2) return;
  tmp = (V *)malloc((size_t)n * w * sizeof(V));
  for (width = 1; width < n; width *= 2) {
    for (i = 0; i < n; i += 2 * width) {
      int lo = i, mid = i + width < n ? i + width : n, hi = i + 2 * width < n ? i + 2 * width : n;
      int a = lo, b = mid, k = lo;
      while (a < mid && b < hi) {
        if (sel_cmp(rows + (size_t)b * w, rows + (size_t)a * w) < 0) memcpy(tmp + (size_t)k++ * w, rows + (size_t)b++ * w, w * sizeof(V));
        else memcpy(tmp + (size_t)k++ * w, rows + (size_t)a++ * w, w * sizeof(V));
      }
      while (a < mid) memcpy(tmp + (size_t)k++ * w, rows + (size_t)a++ * w, w * sizeof(V));
      while (b < hi) memcpy(tmp + (size_t)k++ * w, rows + (size_t)b++ * w, w * sizeof(V));
    }
    memcpy(rows, tmp, (size_t)n * w * sizeof(V));
  }
  free(tmp);
}
static int grp_cmp(const void *x, const void *y) {
  const Group *a = (const Group *)x, *b = (const Group *)y;
  int i, c;
  for (i = 0; i < sel_q->s->ngroup; i++) if ((c = v_cmp(a->key[i], b->key[i]))) return c;
  return 0;
}

static void exec_select(sbt_stmt *st) {
  Stmt *s = st->s;
  Ctx cx;
  Sel q;
  int i, k, w;
  int64_t limit = -1, offset = 0;
  memset(&cx, 0, sizeof cx);
  memset(&q, 0, sizeof q);
  cx.st = st; cx.tab = s->tab;
  q.s = s;
  q.nout = sbt_column_count(st);
  q.nkeys = s->norder;
  q.aggq = s->naggs > 0 || s->ngroup > 0;
  w = q.nout + q.nkeys;
  if (s->tab) {
    Plan pl = make_plan(&cx, s->where);
    run_plan(&cx, &pl, sel_visit, &q);
    v_free(&pl.lo); v_free(&pl.hi);
  } else if (!cx.err) {
    sel_visit(&cx, &q);
  }
  if (q.aggq && !cx.err) {
    if (q.ngroups == 0 && s->ngroup == 0) {   /* an aggregate over no rows: one row */
      Ctx c2 = cx;
      V *aggv = (V *)calloc(s->naggs ? s->naggs : 1, sizeof(V));
      for (i = 0; i < s->naggs; i++) {
        const char *f = s->aggs[i]->name;
        aggv[i] = !strcasecmp(f, "count") ? v_int(0) : !strcasecmp(f, "total") ? v_real(0) : v_null();
      }
      c2.row = NULL; c2.aggv = aggv;
      if (!s->having || where_ok(&c2, s->having)) sel_row(&c2, &q);
      for (i = 0; i < s->naggs; i++) v_free(&aggv[i]);
      free(aggv);
    } else {
      sel_q = &q;
      if (s->ngroup) qsort(q.groups, q.ngroups, sizeof(Group), grp_cmp);
      for (k = 0; k < q.ngroups && !cx.err; k++) {
        Group *gr = &q.groups[k];
        V *aggv = (V *)calloc(s->naggs ? s->naggs : 1, sizeof(V));
        Ctx c2 = cx;
        for (i = 0; i < s->naggs; i++) {
          const char *f = s->aggs[i]->name;
          if (!strcasecmp(f, "count")) aggv[i] = v_int(gr->cnt[i]);
          else if (!strcasecmp(f, "min") || !strcasecmp(f, "max")) aggv[i] = v_copy(gr->aggs[i]);
          else if (!strcasecmp(f, "total")) aggv[i] = v_real(gr->sum[i] + gr->err[i]);
          else if (!strcasecmp(f, "avg")) aggv[i] = gr->cnt[i] ? v_real((gr->sum[i] + gr->err[i]) / gr->cnt[i]) : v_null();
          else if (gr->cnt[i] == 0) aggv[i] = v_null();
          else if (gr->isint[i] && gr->sumover[i]) { db_err(st->db, -1, "integer overflow"); cx.err = 1; aggv[i] = v_null(); }
          else aggv[i] = gr->isint[i] ? v_int(gr->isum[i]) : v_real(gr->sum[i] + gr->err[i]);
        }
        c2.aggv = aggv;
        c2.row = gr->haslast ? gr->last : NULL;
        c2.rowid = gr->lastid;
        if (!cx.err && (!s->having || where_ok(&c2, s->having))) sel_row(&c2, &q);
        if (c2.err) cx.err = 1;
        for (i = 0; i < s->naggs; i++) v_free(&aggv[i]);
        free(aggv);
      }
    }
    for (k = 0; k < q.ngroups; k++) {
      Group *gr = &q.groups[k];
      int nc = s->tab ? s->tab->ncols : 0;
      for (i = 0; i < s->ngroup; i++) v_free(&gr->key[i]);
      free(gr->key);
      for (i = 0; i < s->naggs; i++) v_free(&gr->aggs[i]);
      free(gr->aggs);
      if (gr->haslast) { for (i = 0; i < nc; i++) v_free(&gr->last[i]); free(gr->last); }
      free(gr->cnt); free(gr->sum); free(gr->err); free(gr->isint); free(gr->isum); free(gr->sumover);
    }
    free(q.groups);
  }
  if (cx.err) {
    for (i = 0; i < q.nrows * w; i++) v_free(&q.out[i]);
    free(q.out);
    st->res = NULL; st->nres = 0; st->rescols = q.nout;
    st->done = -1;
    return;
  }
  if (s->distinct) {
    int n = 0, j;
    for (i = 0; i < q.nrows; i++) {
      int dup = 0;
      for (j = 0; j < n && !dup; j++) {
        int same = 1;
        for (k = 0; k < q.nout && same; k++) same = v_cmp(q.out[(size_t)i * w + k], q.out[(size_t)j * w + k]) == 0;
        dup = same;
      }
      if (dup) { for (k = 0; k < w; k++) v_free(&q.out[(size_t)i * w + k]); continue; }
      if (n != i) memmove(&q.out[(size_t)n * w], &q.out[(size_t)i * w], w * sizeof(V));
      n++;
    }
    q.nrows = n;
  }
  if (s->norder) { sel_q = &q; sel_sort(q.out, q.nrows, w); }
  if (s->limit) {
    Ctx c2 = cx;
    V l = eval(&c2, s->limit), o = s->offset ? eval(&c2, s->offset) : v_int(0);
    limit = v_toint(l); offset = v_toint(o);
    v_free(&l); v_free(&o);
    if (offset < 0) offset = 0;
  }
  /* keep the output columns of the rows in range */
  {
    int n = 0;
    st->res = (V *)calloc((size_t)(q.nrows ? q.nrows : 1) * (q.nout ? q.nout : 1), sizeof(V));
    for (i = 0; i < q.nrows; i++) {
      int keep = i >= offset && (limit < 0 || i < offset + limit);
      for (k = 0; k < w; k++) {
        if (keep && k < q.nout) st->res[(size_t)n * q.nout + k] = q.out[(size_t)i * w + k];
        else v_free(&q.out[(size_t)i * w + k]);
      }
      if (keep) n++;
    }
    st->nres = n;
  }
  st->rescols = q.nout;
  free(q.out);
}

/* ------------------------------------------------------------------ writes */

static int unique_check(Ctx *cx, Table *tb, V *vals, int64_t rowid, int64_t skip) {
  int k;
  for (k = 0; k < tb->nidx; k++) {
    Index *ix = tb->idx[k];
    V v = col_value(tb, vals, rowid, ix->col);
    unsigned char key[80];
    Cur c;
    if (!ix->unique || v.t == SBT_NULL) continue;
    idx_key(v, INT64_MIN, key);
    for (c = bt_seek(cx->st->db, &TIDX, ix->root, key); c.pg; bt_next(cx->st->db, &c)) {
      unsigned char *cl = bt_cell(cx->st->db, &TIDX, c);
      int64_t id = get_i64(cl + 72);
      V other[1];
      int64_t off;
      int same;
      if (idx_cmp(cl, key, 0) != 0) break;
      if (id == skip) continue;
      /* the key may be a text prefix: compare the stored value */
      off = tab_find(cx->st->db, tb, id);
      if (off < 0) continue;
      {
        V *ov = (V *)calloc(tb->ncols ? tb->ncols : 1, sizeof(V));
        int j;
        row_read(cx->st->db, off, tb->ncols, ov);
        other[0] = col_value(tb, ov, id, ix->col);
        same = v_cmp(other[0], v) == 0;
        for (j = 0; j < tb->ncols; j++) v_free(&ov[j]);
        free(ov);
      }
      if (same) {
        db_err(cx->st->db, -1, "UNIQUE constraint failed: %s.%s", tb->name, ix->col < 0 ? "rowid" : tb->cols[ix->col].name);
        return 0;
      }
    }
  }
  return 1;
}

/* write the row: a log record, the rowid tree, the indexes (old: the previous values or NULL) */
static void row_write(sbt_db *db, Table *tb, int64_t rowid, V *vals, V *old, int64_t oldrowid) {
  Buf b = { 0, 0, 0 };
  unsigned char key[16];
  int i, k;
  if (old) {
    Buf x = { 0, 0, 0 };
    for (k = 0; k < tb->nidx; k++) index_del(db, tb->idx[k], col_value(tb, old, oldrowid, tb->idx[k]->col), oldrowid);
    if (oldrowid != rowid) {   /* the rowid changed: the old one is deleted */
      buf_str(&x, tb->name); buf_i64(&x, oldrowid);
      log_append(db, 'X', &x);
      free(x.p);
      put_i64(key, oldrowid);
      bt_delete(db, &TTAB, tb->root, key);
    }
  }
  buf_str(&b, tb->name);
  buf_i64(&b, rowid);
  buf_u8(&b, tb->ncols & 0xff); buf_u8(&b, tb->ncols >> 8);
  for (i = 0; i < tb->ncols; i++) enc_value(&b, i == tb->ipk ? v_null() : vals[i]);
  put_i64(key, rowid);
  put_i64(key + 8, (int64_t)db->log.n);
  log_append(db, 'R', &b);
  free(b.p);
  if (old && oldrowid == rowid) bt_delete(db, &TTAB, tb->root, key);
  bt_insert(db, &TTAB, tb->root, key, key + 8);
  for (k = 0; k < tb->nidx; k++) index_add(db, tb->idx[k], col_value(tb, vals, rowid, tb->idx[k]->col), rowid);
}

static void exec_insert(sbt_stmt *st) {
  Stmt *s = st->s;
  Table *tb = s->tab;
  Ctx cx;
  int r, i;
  memset(&cx, 0, sizeof cx);
  cx.st = st; cx.tab = NULL;
  st->db->changes = 0;
  for (r = 0; r < s->nrows && !cx.err; r++) {
    V *vals = (V *)calloc(tb->ncols ? tb->ncols : 1, sizeof(V));
    int64_t rowid = 0;
    int hasid = 0;
    for (i = 0; i < tb->ncols; i++) vals[i] = apply_affinity(v_copy(tb->cols[i].def), tb->cols[i].aff);
    for (i = 0; i < s->nicols && !cx.err; i++) {
      int c = s->icols[i];
      V v = eval(&cx, s->rows[r][i]);
      if (c < 0) c = tb->ipk;   /* rowid = .. without an INTEGER PRIMARY KEY column */
      if (c < 0) {
        V n = apply_affinity(v, AFF_INTEGER);
        if (n.t == SBT_INTEGER) { rowid = n.i; hasid = 1; }
        else if (n.t != SBT_NULL) { db_err(st->db, -1, "datatype mismatch"); cx.err = 1; }
        v_free(&n);
        continue;
      }
      v_free(&vals[c]);
      vals[c] = apply_affinity(v, tb->cols[c].aff);
    }
    if (!cx.err && tb->ipk >= 0 && vals[tb->ipk].t != SBT_NULL) {
      if (vals[tb->ipk].t != SBT_INTEGER) { db_err(st->db, -1, "datatype mismatch"); cx.err = 1; }
      else { rowid = vals[tb->ipk].i; hasid = 1; }
    }
    if (!cx.err && !hasid) {
      int64_t m = tab_maxrowid(st->db, tb);
      if (m == INT64_MAX) { db_err(st->db, -1, "database or disk is full"); cx.err = 1; }
      rowid = m + 1;
    }
    if (!cx.err && hasid && tab_find(st->db, tb, rowid) >= 0) {
      db_err(st->db, -1, "UNIQUE constraint failed: %s.%s", tb->name, tb->ipk >= 0 ? tb->cols[tb->ipk].name : "rowid");
      cx.err = 1;
    }
    if (!cx.err && !unique_check(&cx, tb, vals, rowid, INT64_MIN)) cx.err = 1;
    if (!cx.err) {
      if (tb->ipk >= 0) { v_free(&vals[tb->ipk]); vals[tb->ipk] = v_int(rowid); }
      row_write(st->db, tb, rowid, vals, NULL, 0);
      st->db->changes++;
      st->db->total++;
    }
    for (i = 0; i < tb->ncols; i++) v_free(&vals[i]);
    free(vals);
  }
  if (cx.err) st->done = -1;
  hdr_write(st->db);
}

typedef struct { int64_t *ids; size_t n, cap; } Ids;
static int collect(Ctx *cx, void *arg) {
  Ids *l = (Ids *)arg;
  if (!where_ok(cx, cx->st->s->where)) return 0;
  if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 64; l->ids = (int64_t *)realloc(l->ids, l->cap * sizeof(int64_t)); }
  l->ids[l->n++] = cx->rowid;
  return 0;
}

static void exec_update_delete(sbt_stmt *st) {
  Stmt *s = st->s;
  Table *tb = s->tab;
  Ctx cx;
  Ids l = { 0, 0, 0 };
  Plan pl;
  size_t j;
  int nc = tb->ncols, i;
  memset(&cx, 0, sizeof cx);
  cx.st = st; cx.tab = tb;
  st->db->changes = 0;
  pl = make_plan(&cx, s->where);
  run_plan(&cx, &pl, collect, &l);   /* the rows first, then the changes */
  v_free(&pl.lo); v_free(&pl.hi);
  for (j = 0; j < l.n && !cx.err; j++) {
    int64_t off = tab_find(st->db, tb, l.ids[j]), rowid;
    V *old = (V *)calloc(nc ? nc : 1, sizeof(V));
    if (off < 0) { free(old); continue; }
    rowid = row_read(st->db, off, nc, old);
    if (tb->ipk >= 0) { v_free(&old[tb->ipk]); old[tb->ipk] = v_int(rowid); }
    if (s->kind == S_DELETE) {
      Buf x = { 0, 0, 0 };
      unsigned char key[8];
      int k;
      for (k = 0; k < tb->nidx; k++) index_del(st->db, tb->idx[k], col_value(tb, old, rowid, tb->idx[k]->col), rowid);
      buf_str(&x, tb->name); buf_i64(&x, rowid);
      log_append(st->db, 'X', &x);
      free(x.p);
      put_i64(key, rowid);
      bt_delete(st->db, &TTAB, tb->root, key);
      st->db->changes++;
      st->db->total++;
    } else {
      V *nv = (V *)calloc(nc ? nc : 1, sizeof(V));
      int64_t newid = rowid;
      cx.row = old; cx.rowid = rowid;
      for (i = 0; i < nc; i++) nv[i] = v_copy(old[i]);
      for (i = 0; i < s->nu && !cx.err; i++) {
        V v = eval(&cx, s->uvals[i]);
        int c = s->ucols[i];
        if (c < 0 || c == tb->ipk) {
          V n = apply_affinity(v, AFF_INTEGER);
          if (n.t != SBT_INTEGER) { db_err(st->db, -1, "datatype mismatch"); cx.err = 1; v_free(&n); break; }
          newid = n.i;
          if (tb->ipk >= 0) { v_free(&nv[tb->ipk]); nv[tb->ipk] = n; }
          continue;
        }
        v_free(&nv[c]);
        nv[c] = apply_affinity(v, tb->cols[c].aff);
      }
      cx.row = NULL;
      if (!cx.err && newid != rowid && tab_find(st->db, tb, newid) >= 0) {
        db_err(st->db, -1, "UNIQUE constraint failed: %s.%s", tb->name, tb->ipk >= 0 ? tb->cols[tb->ipk].name : "rowid");
        cx.err = 1;
      }
      if (!cx.err && !unique_check(&cx, tb, nv, newid, rowid)) cx.err = 1;
      if (!cx.err) { row_write(st->db, tb, newid, nv, old, rowid); st->db->changes++; st->db->total++; }
      for (i = 0; i < nc; i++) v_free(&nv[i]);
      free(nv);
    }
    for (i = 0; i < nc; i++) v_free(&old[i]);
    free(old);
  }
  free(l.ids);
  if (cx.err) st->done = -1;
  hdr_write(st->db);
}

static void exec_ddl(sbt_stmt *st) {
  Stmt *s = st->s;
  sbt_db *db = st->db;
  Buf b = { 0, 0, 0 };
  int i;
  switch (s->kind) {
    case S_CREATE_TABLE: {
      Table *tb;
      int nu = 0;
      if (find_table(db, s->tname)) return;   /* IF NOT EXISTS */
      buf_str(&b, s->tname);
      buf_u8(&b, s->ndefs & 0xff); buf_u8(&b, s->ndefs >> 8);
      for (i = 0; i < s->ndefs; i++) {
        buf_str(&b, s->defs[i].name); buf_str(&b, s->defs[i].type); buf_u8(&b, s->defs[i].ipk);
        enc_value(&b, s->defs[i].def);
      }
      log_append(db, 'T', &b);
      tb = apply_create_table(db, b.p);
      tb->root = new_tree(db);
      /* a UNIQUE (or non-rowid PRIMARY KEY) column: an index, named like sqlite's */
      for (i = 0; i < s->ndefs; i++) {
        if (!s->defs[i].uniq) continue;
        {
          Buf x = { 0, 0, 0 };
          char nm[MAXNAME + 1];
          Index *ix;
          snprintf(nm, sizeof nm, "sqlite_autoindex_%s_%d", tb->name, ++nu);
          buf_str(&x, nm); buf_str(&x, tb->name); buf_str(&x, s->defs[i].name); buf_u8(&x, 1);
          log_append(db, 'I', &x);
          ix = apply_create_index(db, x.p);
          ix->root = new_tree(db);
          free(x.p);
        }
      }
      break;
    }
    case S_DROP_TABLE: {
      Table *tb = find_table(db, s->tname);
      if (!tb) return;
      buf_str(&b, tb->name);
      log_append(db, 'D', &b);
      drop_table_mem(db, tb);   /* its pages are not reused */
      break;
    }
    case S_CREATE_INDEX: {
      Table *tb = s->tab;
      Index *ix;
      Cur c;
      Ctx cx;
      int nc = tb->ncols;
      V *vals;
      if (find_index(db, s->iname)) return;
      /* a unique index on duplicates fails */
      memset(&cx, 0, sizeof cx);
      cx.st = st;
      buf_str(&b, s->iname); buf_str(&b, tb->name); buf_str(&b, s->icol); buf_u8(&b, s->unique);
      ix = (Index *)calloc(1, sizeof *ix);
      snprintf(ix->name, sizeof ix->name, "%s", s->iname);
      ix->col = find_col(tb, s->icol); ix->unique = s->unique; ix->tab = tb;
      ix->root = new_tree(db);
      vals = (V *)calloc(nc ? nc : 1, sizeof(V));
      tb->idx = (Index **)realloc(tb->idx, (tb->nidx + 1) * sizeof *tb->idx);
      tb->idx[tb->nidx++] = ix;
      for (c = bt_seek(db, &TTAB, tb->root, NULL); c.pg && !cx.err; bt_next(db, &c)) {
        int64_t rowid = row_read(db, get_i64(bt_cell(db, &TTAB, c) + 8), nc, vals);
        if (ix->unique) {
          /* only this index: the others are not checked again */
          Index **save = tb->idx; int ns = tb->nidx;
          tb->idx = &ix; tb->nidx = 1;
          if (!unique_check(&cx, tb, vals, rowid, rowid)) cx.err = 1;
          tb->idx = save; tb->nidx = ns;
        }
        if (!cx.err) index_add(db, ix, col_value(tb, vals, rowid, ix->col), rowid);
        for (i = 0; i < nc; i++) v_free(&vals[i]);
      }
      free(vals);
      if (cx.err) { drop_index_mem(ix); st->done = -1; free(b.p); hdr_write(db); return; }
      log_append(db, 'I', &b);
      break;
    }
    case S_DROP_INDEX: {
      Index *ix = find_index(db, s->tname);
      if (!ix) return;
      buf_str(&b, ix->name);
      log_append(db, 'E', &b);
      drop_index_mem(ix);
      break;
    }
  }
  free(b.p);
  hdr_write(db);
}

/* ------------------------------------------------------------------ stepping */

static void clear_texts(sbt_stmt *st) {
  int i;
  if (!st->texts) return;
  for (i = 0; i < st->rescols; i++) free(st->texts[i]);
  free(st->texts);
  st->texts = NULL;
}

int sbt_step(sbt_stmt *st) {
  if (!st->done) {
    st->done = 1;
    st->db->err[0] = 0;
    st->db->erroff = -1;
    switch (st->s->kind) {
      case S_SELECT: exec_select(st); break;
      case S_INSERT: exec_insert(st); break;
      case S_UPDATE: case S_DELETE: exec_update_delete(st); break;
      default: exec_ddl(st);
    }
    if (st->done < 0) return SBT_ERROR;
    st->cur = -1;
  }
  if (st->done < 0) return SBT_ERROR;
  clear_texts(st);
  if (st->s->kind != S_SELECT) return SBT_DONE;
  if (st->cur + 1 >= st->nres) { st->cur = st->nres; return SBT_DONE; }
  st->cur++;
  return SBT_ROW;
}

static V *colv(sbt_stmt *st, int i) {
  static V null = { SBT_NULL, 0, 0, NULL, 0 };
  if (st->cur < 0 || st->cur >= st->nres || i < 0 || i >= st->rescols) return &null;
  return &st->res[(size_t)st->cur * st->rescols + i];
}
int sbt_column_type(sbt_stmt *st, int i) { return colv(st, i)->t; }
int64_t sbt_column_int64(sbt_stmt *st, int i) { return v_toint(*colv(st, i)); }
double sbt_column_double(sbt_stmt *st, int i) { V v = v_numeric(*colv(st, i)); return v.t == SBT_INTEGER ? (double)v.i : v.t == SBT_FLOAT ? v.r : 0; }
const char *sbt_column_text(sbt_stmt *st, int i) {
  V *v = colv(st, i);
  if (v->t == SBT_NULL) return NULL;
  if (v->t == SBT_TEXT) return v->s;
  if (!st->texts) st->texts = (char **)calloc(st->rescols ? st->rescols : 1, sizeof(char *));
  if (!st->texts[i]) st->texts[i] = v_str(*v, NULL);
  return st->texts[i];
}
int sbt_column_bytes(sbt_stmt *st, int i) {
  V *v = colv(st, i);
  const char *t;
  if (v->t == SBT_NULL) return 0;
  if (v->t == SBT_TEXT) return v->n;
  t = sbt_column_text(st, i);
  return t ? (int)strlen(t) : 0;
}

void sbt_finalize(sbt_stmt *st) {
  int i;
  if (!st) return;
  clear_texts(st);
  for (i = 0; i < st->nres * st->rescols; i++) v_free(&st->res[i]);
  free(st->res);
  for (i = 0; i < st->nparams; i++) { v_free(&st->params[i]); free(st->pnames[i]); }
  free(st->params);
  free(st->pnames);
  stmt_free(st->s);
  db_unref(st->db);
  free(st);
}
