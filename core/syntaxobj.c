/** \file syntaxobj.c
 * Syntax objects: the built-in potion parser and greg grammars compiled at runtime
 * to shared libraries.
 *
 *   Syntax potion parse("1 + 2", "<x>")      # the AST, as potion_parse
 *   g = Syntax compile("sum", GREG_SOURCE)   # greg + cc, cached in .potion-syntax/
 *   g parse("1 + 2", "<x>")                  # whatever the grammar returns
 *   g parsefile("file")
 *
 * A compiled grammar must define `PN syntax_parse(Potion *P, PN code, char *filename)`.
 * (c) 2026 perl11.org
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef SANDBOX
#include <dlfcn.h>
#endif
#include "potion.h"
#include "internal.h"
#include "table.h"
#if POTION_WIN32
# include <direct.h>
# define PN_MKDIR(d) mkdir(d)
# define PN_QUOTE "\""
#else
# define PN_MKDIR(d) mkdir((d), 0700)
# define PN_QUOTE "'"
#endif

#define PN_SYNTAX_DIR   ".potion-syntax"
#define PN_SYNTAX_ENTRY "syntax_parse"

struct PNSyntaxPayload {
  PNSyntaxParse parser;
  void *handle;
};

static PNType syntax_type;

static PN potion_syntax_error1(Potion *P, const char *format, const char *arg) {
  return potion_error(P, potion_str_format(P, format, arg), 0, 0, PN_NIL);
}

static PN potion_syntax_new(Potion *P, PN name, PN source, PN path,
                            PN library, PN entry, PNSyntaxParse parser,
                            void *handle) {
  PN object = (PN)PN_ALLOC_N(syntax_type, struct PNObject, 6 * sizeof(PN));
  PN storage = (PN)potion_data_alloc(P, sizeof(struct PNSyntaxPayload));
  vPN(Syntax) syntax = (vPN(Syntax))potion_fwd(object);
  struct PNSyntaxPayload *data = (struct PNSyntaxPayload *)PN_DATA(storage);
  data->parser = parser;
  data->handle = handle;
  syntax->name = potion_fwd(name);
  syntax->source = potion_fwd(source);
  syntax->path = potion_fwd(path);
  syntax->library = potion_fwd(library);
  syntax->entry = potion_fwd(entry);
  syntax->data = potion_fwd(storage);
  PN_TOUCH(object);
  return object;
}

/// the named syntax: "potion" (or NULL), or "sql" (the library libsyntax-sql: sqlite3 when built with it, else lib/sqlbt.c)
PN potion_syntax(Potion *P, const char *name) {
  if (name && !strcmp(name, "sql")) {
#ifndef SANDBOX
    static void *handle;
    static PNSyntaxParse parser;
    if (!parser) {
      if (!handle) handle = potion_dlopen_find(P, "libsyntax-sql");
      if (handle) parser = (PNSyntaxParse)dlsym(handle, "sql_parse");
      if (!parser)
        return potion_syntax_error1(P, "Syntax library %s not found", "libsyntax-sql");
    }
    return potion_syntax_new(P, potion_str(P, "sql"), PN_NIL, PN_NIL,
                             potion_str(P, "libsyntax-sql"), potion_str(P, "sql_parse"),
                             parser, handle);
#else
    return potion_syntax_error1(P, "Dynamic syntax library disabled in sandbox: %s", "libsyntax-sql");
#endif
  }
  if (name && strcmp(name, "potion"))
    return potion_syntax_error1(P, "Unknown syntax: %s", name);
  return potion_syntax_new(P, potion_str(P, "potion"), PN_NIL, PN_NIL,
                           potion_str(P, "static"), potion_str(P, "potion_parse"),
                           potion_parse, NULL);
}

#ifndef SANDBOX
static unsigned long long potion_syntax_hash(PN source) {
  const unsigned char *s = (const unsigned char *)PN_STR_PTR(source);
  size_t i, len = PN_STR_LEN(source);
  unsigned long long hash = 1469598103934665603ULL;
  for (i = 0; i < len; i++) {
    hash ^= s[i];
    hash *= 1099511628211ULL;
  }
  return hash;
}

static void potion_syntax_safe_name(PN name, char *out, size_t size) {
  const char *s = PN_STR_PTR(name);
  size_t i, n = PN_STR_LEN(name), j = 0;
  for (i = 0; i < n && j + 1 < size; i++) {
    unsigned char c = (unsigned char)s[i];
    out[j++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_') ? (char)c : '_';
  }
  if (!j && size > 1) out[j++] = 'G';
  out[j] = 0;
}

static int potion_syntax_write(const char *path, PN source) {
  FILE *file = fopen(path, "wb");
  size_t len = PN_STR_LEN(source);
  int ok;
  if (!file) return 0;
  ok = fwrite(PN_STR_PTR(source), 1, len, file) == len;
  if (fclose(file) != 0) ok = 0;
  return ok;
}

static const char *potion_syntax_greg(void) {
  static char installed[1024];
  /* Windows access() rejects X_OK (mode 1); check existence only */
#if POTION_WIN32
# define PN_GREG_OK(p) (access((p), 0) == 0)
#else
# define PN_GREG_OK(p) (access((p), X_OK) == 0)
#endif
  if (PN_GREG_OK("bin/greg" POTION_EXE)) return "bin/greg" POTION_EXE;
  snprintf(installed, sizeof(installed), "%s/bin/greg%s", POTION_PREFIX, POTION_EXE);
  return PN_GREG_OK(installed) ? installed : NULL;
}

#if POTION_WIN32
/* the directory of the import library the generated DLL links against */
static const char *potion_syntax_libdir(void) {
  static char installed[1024];
  if (access("lib", 0) == 0) return "lib";
  snprintf(installed, sizeof(installed), "%s/lib", POTION_PREFIX);
  return installed;
}
#endif

static const char *potion_syntax_include(void) {
  static char installed[1024];
  if (access("core/potion.h", R_OK) == 0) return "core";
  snprintf(installed, sizeof(installed), "%s/include/potion", POTION_PREFIX);
  return access(installed, R_OK) == 0 ? installed : NULL;
}

/* system() runs "cmd.exe /c <command>" on Windows, which strips the first and last quote of a
   command that starts with a quote: wrap the whole command in one more pair of quotes. */
static int potion_syntax_system(const char *command) {
#if POTION_WIN32
  char wrapped[4200];
  snprintf(wrapped, sizeof(wrapped), "\"%s\"", command);
  return system(wrapped);
#else
  return system(command);
#endif
}
#endif

/// Compile the greg grammar SOURCE to a shared library and load it. The result is
/// cached by the hash of the source in .potion-syntax/NAME-HASH.{y,c,so}.
PN potion_syntax_compile(Potion *P, PN name, PN source) {
  PN_CHECK_STR(name);
  PN_CHECK_STR(source);
#ifdef SANDBOX
  return potion_syntax_error1(P, "Grammar compilation disabled in sandbox: %s", PN_STR_PTR(name));
#else
  char safe[65], base[160], ypath[192], cpath[192], sopath[192];
  char command[4096];
  const char *greg = potion_syntax_greg();
  const char *include = potion_syntax_include();
  unsigned long long hash = potion_syntax_hash(source);
  void *handle;
  PNSyntaxParse parser;
  const char *error;

  if (!greg)
    return potion_syntax_error1(P, "greg executable not found for grammar %s", PN_STR_PTR(name));
  if (!include)
    return potion_syntax_error1(P, "Potion headers not found for grammar %s", PN_STR_PTR(name));
  if (PN_MKDIR(PN_SYNTAX_DIR) != 0 && errno != EEXIST)
    return potion_syntax_error1(P, "Cannot create " PN_SYNTAX_DIR " for grammar %s", PN_STR_PTR(name));

  potion_syntax_safe_name(name, safe, sizeof(safe));
  snprintf(base, sizeof(base), PN_SYNTAX_DIR "/%s-%016llx", safe, hash);
  snprintf(ypath, sizeof(ypath), "%s.y", base);
  snprintf(cpath, sizeof(cpath), "%s.c", base);
  snprintf(sopath, sizeof(sopath), "%s%s", base, POTION_LOADEXT);

  if (access(sopath, R_OK) != 0) {
    if (!potion_syntax_write(ypath, source))
      return potion_syntax_error1(P, "Cannot write generated grammar: %s", ypath);
    snprintf(command, sizeof(command), PN_QUOTE "%s" PN_QUOTE " -o " PN_QUOTE "%s" PN_QUOTE " " PN_QUOTE "%s" PN_QUOTE,
             greg, cpath, ypath);
    if (potion_syntax_system(command) != 0)
      return potion_syntax_error1(P, "greg failed for generated grammar: %s", ypath);
#if defined(__APPLE__)
    snprintf(command, sizeof(command),
      "%s %s -w -fPIC -dynamiclib -undefined dynamic_lookup -I" PN_QUOTE "%s" PN_QUOTE " -o " PN_QUOTE "%s" PN_QUOTE " " PN_QUOTE "%s" PN_QUOTE,
      POTION_CC, POTION_CFLAGS, include, sopath, cpath);
#elif POTION_WIN32
    /* a Windows DLL cannot leave symbols undefined: link libpotion.dll itself, the grammar
     * must share its state */
    snprintf(command, sizeof(command),
      "%s %s -w -shared -I" PN_QUOTE "%s" PN_QUOTE " -o " PN_QUOTE "%s" PN_QUOTE " " PN_QUOTE "%s" PN_QUOTE
      " -L" PN_QUOTE "%s" PN_QUOTE " -lpotion",
      POTION_CC, POTION_CFLAGS, include, sopath, cpath, potion_syntax_libdir());
#else
    snprintf(command, sizeof(command),
      "%s %s -w -fPIC -shared -I" PN_QUOTE "%s" PN_QUOTE " -o " PN_QUOTE "%s" PN_QUOTE " " PN_QUOTE "%s" PN_QUOTE,
      POTION_CC, POTION_CFLAGS, include, sopath, cpath);
#endif
    if (potion_syntax_system(command) != 0)
      return potion_syntax_error1(P, "C compilation failed for generated grammar: %s", cpath);
  }

  handle = dlopen(sopath, RTLD_NOW | RTLD_LOCAL);
  if (!handle)
    return potion_syntax_error1(P, "Cannot load generated grammar: %s", dlerror());
  dlerror();
  parser = (PNSyntaxParse)dlsym(handle, PN_SYNTAX_ENTRY);
  error = dlerror();
  if (error || !parser) {
    dlclose(handle);
    return potion_syntax_error1(P, "Generated grammar entry point missing: %s", error ? error : sopath);
  }
  return potion_syntax_new(P, name, source, potion_str(P, ypath),
                           potion_str(P, sopath), potion_str(P, PN_SYNTAX_ENTRY),
                           parser, handle);
#endif
}

///\memberof Syntax
/// Syntax get(name): the built-in syntax NAME
static PN potion_syntax_get(Potion *P, PN cl, PN self, PN name) {
  return potion_syntax(P, PN_STR_PTR(name));
}
///\memberof Syntax
/// Syntax compile(name, source): a greg grammar compiled to a shared library
static PN potion_syntax_compile_method(Potion *P, PN cl, PN self, PN name, PN source) {
  return potion_syntax_compile(P, name, source);
}
///\memberof Syntax
/// Syntax potion: the potion parser
static PN potion_syntax_potion(Potion *P, PN cl, PN self) { return potion_syntax(P, "potion"); }
static PN potion_syntax_name(Potion *P, PN cl, PN self) { return ((vPN(Syntax))self)->name; }
static PN potion_syntax_source(Potion *P, PN cl, PN self) { return ((vPN(Syntax))self)->source; }
static PN potion_syntax_path(Potion *P, PN cl, PN self) { return ((vPN(Syntax))self)->path; }
static PN potion_syntax_library(Potion *P, PN cl, PN self) { return ((vPN(Syntax))self)->library; }
static PN potion_syntax_entry(Potion *P, PN cl, PN self) { return ((vPN(Syntax))self)->entry; }

///\memberof Syntax
/// parse(source, filename): run the parser over a String or Bytes
static PN potion_syntax_parse_method(Potion *P, PN cl, PN self, PN source, PN filename) {
  vPN(Syntax) syntax = (vPN(Syntax))self;
  struct PNSyntaxPayload *payload;
  char *file;
  PN result;
  if (!PN_IS_STR(source) && (!PN_IS_PTR(source) || PN_TYPE(source) != PN_TBYTES))
    return potion_type_error_want(P, "source", source, "String or Bytes");
  payload = (struct PNSyntaxPayload *)PN_DATA(syntax->data);
  /* a copy: the parser keeps the name while it allocates */
  file = strdup(PN_IS_STR(filename) && PN_STR_LEN(filename) ? PN_STR_PTR(filename)
                : PN_IS_STR(syntax->name) ? PN_STR_PTR(syntax->name) : "<syntax>");
  if (!file) potion_allocation_error();
  result = payload->parser(P, source, file);
  free(file);
  return result;
}

///\memberof Syntax
/// parsefile(path): parse the contents of a file
static PN potion_syntax_parsefile_method(Potion *P, PN cl, PN self, PN path) {
  FILE *fp;
  char *buf;
  long sz;
  PN src;
  PN_CHECK_STR(path);
  fp = fopen(PN_STR_PTR(path), "rb");
  if (!fp) return potion_syntax_error1(P, "Cannot open %s", PN_STR_PTR(path));
  fseek(fp, 0, SEEK_END); sz = ftell(fp); fseek(fp, 0, SEEK_SET);
  buf = malloc(sz + 1);
  if (!buf || fread(buf, 1, sz, fp) != (size_t)sz) {
    fclose(fp); free(buf);
    return potion_syntax_error1(P, "Cannot read %s", PN_STR_PTR(path));
  }
  fclose(fp);
  src = potion_str2(P, buf, sz);
  free(buf);
  return potion_syntax_parse_method(P, cl, self, src, path);
}

void potion_syntax_init(Potion *P) {
  PN ivars = PN_TUP0();
  PN syntax_vt;
  PN_PUSH(ivars, PN_STR("_name"));
  PN_PUSH(ivars, PN_STR("_source"));
  PN_PUSH(ivars, PN_STR("_path"));
  PN_PUSH(ivars, PN_STR("_library"));
  PN_PUSH(ivars, PN_STR("_entry"));
  PN_PUSH(ivars, PN_STR("_data"));
  syntax_vt = potion_class(P, PN_NIL, PN_VTABLE(PN_TOBJECT), ivars);
  syntax_type = potion_class_type(P, syntax_vt);
  potion_define_global(P, potion_str(P, "Syntax"), syntax_vt);
  potion_class_method(syntax_vt, "get", potion_syntax_get, "name=S");
  potion_class_method(syntax_vt, "compile", potion_syntax_compile_method, "name=S,source=S");
  potion_class_method(syntax_vt, "potion", potion_syntax_potion, 0);
  potion_method(syntax_vt, "name", potion_syntax_name, 0);
  potion_method(syntax_vt, "source", potion_syntax_source, 0);
  potion_method(syntax_vt, "path", potion_syntax_path, 0);
  potion_method(syntax_vt, "library", potion_syntax_library, 0);
  potion_method(syntax_vt, "entry", potion_syntax_entry, 0);
  potion_method(syntax_vt, "parse", potion_syntax_parse_method, "source=o,filename=S");
  potion_method(syntax_vt, "parsefile", potion_syntax_parsefile_method, "path=S");
}
