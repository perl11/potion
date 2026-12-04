/** \file load.c
 loading of external code, bytecode and shared libs

 (c) 2008 why the lucky stiff, the freelance professor
 (c) 2013 by perl11 org */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include "potion.h"
#include "internal.h"
#include "table.h"

static PN potion_load_code(Potion *P, const char *filename) {
  PN buf, code;
  struct stat stats;
  int fd = -1;
  PN result = PN_NIL;
  // TOCTTOU http://cwe.mitre.org/data/definitions/367.html
  fd = open(filename, O_RDONLY | O_BINARY);
  if (fd == -1) {
    if (stat(filename, &stats) == -1) {
      fprintf(stderr, "** %s does not exist.", filename);
    } else {
      fprintf(stderr, "** could not open %s. check permissions.", filename);
    }
    return PN_NIL;
  }
  if (stat(filename, &stats) == -1) {
    fprintf(stderr, "** %s vanished!", filename);
    close(fd);
    return PN_NIL;
  }
  buf = potion_bytes(P, stats.st_size);
  if (read(fd, PN_STR_PTR(buf), stats.st_size) == stats.st_size) {
    PN_STR_PTR(buf)[stats.st_size] = '\0';
    code = potion_source_load(P, PN_NIL, buf);
    if (!PN_IS_PROTO(code)) {
      result = potion_run(P, potion_send(
	  potion_parse(P, buf, (char *)filename),
          PN_compile, potion_str(P, filename), PN_NIL),
        POTION_JIT);
    }
  } else {
    fprintf(stderr, "** could not read entire file: %s.", filename);
  }
  close(fd);
  return result;
}

static char *potion_initializer_name(Potion *P, const char *filename, PN_SIZE len) {
  const char *base = strrchr(filename, '/');
  base = base ? base + 1 : filename;
  const char *dot = strrchr(base, '.');
  size_t n = dot ? (size_t)(dot - base) : strlen(base);
  int leading = !n || (base[0] >= '0' && base[0] <= '9');
  char *name = malloc(sizeof("Potion_Init_") + n + leading);
  if (!name) potion_allocation_error();
  strcpy(name, "Potion_Init_");
  size_t pos = strlen(name);
  if (leading) name[pos++] = '_';
  for (size_t i = 0; i < n; i++) {
    unsigned char c = base[i];
    name[pos++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                   || (c >= '0' && c <= '9') || c == '_') ? c : '_';
  }
  name[pos] = '\0';
  return name;
}

/// \return true, or nil when the library cannot be loaded.
/// The handle stays open: the natives of the library are in use.
static PN potion_load_dylib(Potion *P, const char *filename) {
  void *handle = dlopen(filename, RTLD_LAZY);
  void (*func)(Potion *);
  char *err, *init_func_name;
  if (handle == NULL) {
    // TODO: error
    fprintf(stderr, "** error loading %s: %s\n", filename, dlerror());
    return PN_NIL;
  }
  init_func_name = potion_initializer_name(P, filename, strlen(filename));
  func = (void (*)(Potion *))dlsym(handle, init_func_name);
  err = (char *)dlerror();
  if (err != NULL) {
    fprintf(stderr, "** error loading %s in %s: %s\n", init_func_name, filename, err);
    free(init_func_name);
    dlclose(handle);
    return PN_NIL;
  }
  free(init_func_name);
  func(P);
  return PN_TRUE;
}

static PN pn_loader_path;
static const char *pn_loader_extensions[] = {
  ".pnb"
  , ".pn"
  , POTION_LOADEXT
};

static const char *find_extension(char *str) {
  int i;
  PN_SIZE str_len = strlen(str);
  struct stat st;
  for (i = 0;
       i < sizeof(pn_loader_extensions) / sizeof(void *);
       i++) {
    PN_SIZE len = strlen(pn_loader_extensions[i]);
    char buf[str_len + len + 1];
    strcpy(buf, str);
    strcpy(buf + str_len, pn_loader_extensions[i]);
    buf[str_len + len] = '\0';
    if (stat(buf, &st) == 0 && S_ISREG(st.st_mode))
      return pn_loader_extensions[i];
  }
  return NULL;
}

/* Resolve a complete candidate without modifying its caller's GC string.
 * In particular, dots in parent directories are not filename extensions. */
static char *potion_find_candidate(const char *name) {
  struct stat st;
  char *result;
  if (stat(name, &st) == 0 && S_ISREG(st.st_mode)) {
    result = strdup(name);
    if (!result) potion_allocation_error();
    return result;
  }
  const char *ext = find_extension((char *)name);
  if (!ext) return NULL;
  if (asprintf(&result, "%s%s", name, ext) == -1) potion_allocation_error();
  return result;
}

char *potion_find_file(Potion *P, char *str, PN_SIZE str_len) {
  if (!str_len) str_len = strlen(str);
  char *name = malloc((size_t)str_len + 1), *result;
  if (!name) potion_allocation_error();
  memcpy(name, str, str_len);
  name[str_len] = '\0';
  result = potion_find_candidate(name);
  if (!result && name[0] != '/') {
    PN_TUPLE_EACH(pn_loader_path, i, prefix, {
      char *candidate;
      if (asprintf(&candidate, "%s/%s", PN_STR_PTR(prefix), name) == -1)
        potion_allocation_error();
      result = potion_find_candidate(candidate);
      if (!result) {
        const char *base = strrchr(name, '/');
        char *nested;
        if (asprintf(&nested, "%s/%s", candidate, base ? base + 1 : name) == -1)
          potion_allocation_error();
        result = potion_find_candidate(nested);
        free(nested);
      }
      free(candidate);
      if (result) break;
    });
  }
  free(name);
  return result;
}

/// dlopen the library found by potion_find_file. A library that is found but
/// cannot be loaded (an unresolved symbol, ...) is reported.
void *potion_dlopen_find(Potion *P, char *str) {
  char *path = potion_find_file(P, str, 0);
  void *h = path ? dlopen(path, RTLD_LAZY) : NULL;
  if (path && !h)
    fprintf(stderr, "** error loading %s: %s\n", path, dlerror());
  free(path);
  return h;
}

PN potion_load(Potion *P, PN cl, PN self, PN file) {
  if (!file && PN_IS_STR(self))
    file = self;
  char *filename = potion_find_file(P, PN_STR_PTR(file), PN_STR_LEN(file));
  char *file_ext;
  PN result = PN_NIL;
  if (filename == NULL) {
    fprintf(stderr, "** can't find %s\n", PN_STR_PTR(file));
    return PN_NIL;
  }
  file_ext = filename + strlen(filename);
  while (*--file_ext != '.' && file_ext >= filename);
  if (file_ext++ != filename) {
    if (strcmp(file_ext, "pn") == 0)
      result = potion_load_code(P, filename);
    else if (strcmp(file_ext, "pnb") == 0)
      result = potion_load_code(P, filename);
    else if (strcmp(file_ext, &POTION_LOADEXT[1]) == 0)
      result = potion_load_dylib(P, filename);
    else
      fprintf(stderr, "** unrecognized file extension: %s\n", file_ext);
  } else {
    fprintf(stderr, "** no file extension: %s\n", filename);
  }
  free(filename);
  return result;
}

void potion_loader_add(Potion *P, PN path) {
  PN_PUSH(pn_loader_path, path);
}

void potion_loader_init(Potion *P) {
  pn_loader_path = PN_TUP0();
  // relocatable path - relative to exe in argv[0]
  //PN arg0 = potion_send(potion_str(P, "$^X")); // but too early for argv[0]
  //if (arg0) PN_PUSH(pn_loader_path, potion_strcat(P, basename(PN_STR_PTR(arg0)), "../lib/potion"));
  PN_PUSH(pn_loader_path, potion_str(P, "lib/potion"));
  PN_PUSH(pn_loader_path, potion_str(P, POTION_PREFIX"/lib/potion"));
  PN_PUSH(pn_loader_path, potion_str(P, "."));
  
  potion_define_global(P, potion_str(P, "LOADER_PATH"), pn_loader_path);
  potion_method(P->lobby, "load", potion_load, "file=S");
}
