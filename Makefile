# posix (linux, bsd, osx, solaris) + mingw with gcc/clang only
.SUFFIXES: .y .c .i .o .opic .md .html
.PHONY: all default bins libs pn static usage config clean doc rebuild check test bench tarball dist \
        examples release deploy install grammar doxygen website testable \
        distcheck
.NOTPARALLEL: test

SRC = core/asm.c core/ast.c core/compile.c core/compile-c.c core/contrib.c core/gc.c core/internal.c core/lick.c core/mt19937ar.c core/number.c core/objmodel.c core/primitive.c core/string.c core/syntax.c core/syntaxobj.c core/table.c core/vm.c
PLIBS = readline buffile aio database pcre
PLIBS_SRC = lib/aio.c lib/buffile.c lib/database.c lib/pcre.c lib/readline/readline.c lib/readline/linenoise.c
GREGCFLAGS = -O3 -DNDEBUG

# bootstrap config.inc with make -f config.mak
include config.inc
# the library search paths relative to the object ($ORIGIN), right in the build tree and after the install, which
# share one layout: bin/ (RPATH_BIN), lib/ (RPATH_LIB), lib/potion/ (RPATH_SUB), test/api/ (RPATH_TEST).
# Not for PE (Windows, Cygwin) and Mach-O (macOS uses its install_name).
ifeq (${WIN32}${APPLE}${CYGWIN},000)
RPATH_BIN  = -Wl,-z,origin -Wl,-rpath,'$$ORIGIN/../lib'
RPATH_LIB  = -Wl,-z,origin -Wl,-rpath,'$$ORIGIN'
RPATH_SUB  = -Wl,-z,origin -Wl,-rpath,'$$ORIGIN/..'
RPATH_TEST = -Wl,-z,origin -Wl,-rpath,'$$ORIGIN/../../lib'
endif

ifneq (${DISABLE_CALLCC},1)
SRC += core/callcc.c
endif
ifneq (${SANDBOX},1)
SRC += core/file.c core/load.c
else
PLIBS = readline aio database pcre
PLIBS_SRC = lib/aio.c lib/database.c lib/pcre.c lib/readline/readline.c lib/readline/linenoise.c
ifeq ($(WIN32),1)
PLIBS_SRC += lib/readline/win32fixes.c
endif
endif

ifeq (${JIT_X86},1)
SRC += core/vm-x86.c
else
ifeq (${JIT_PPC},1)
SRC += core/vm-ppc.c
endif
ifeq (${JIT_ARM},1)
SRC += core/vm-arm.c
endif
endif

FPIC =
OPIC = o
ifneq (${WIN32},1)
  ifneq (${CYGWIN},1)
    FPIC = -fPIC
    OPIC = opic
  else
    ifneq (${SANDBOX},1)
      PLIBS = readline buffile database pcre
    else
      PLIBS = readline database pcre
    endif
  endif
endif
OBJ = ${SRC:.c=.o}
PIC_OBJ = ${SRC:.c=.${OPIC}}
PIC_OBJ_POTION = core/potion.${OPIC}
OBJ_TEST = test/api/potion-test.o test/api/CuTest.o
OBJ_GC_TEST = test/api/gc-test.o test/api/CuTest.o
OBJ_GC_BENCH = test/api/gc-bench.o
PNLIB = lib/libpotion${DLL}
EXTLIBS = -Llib -luv -lpthread
ifeq (${WIN32},1)
LIBUV = lib/libuv-2.dll lib/libuv.dll.a
EXTLIBS += -lws2_32
else
LIBUV = lib/libuv${DLL}
endif
EXTLIBDEPS = ${LIBUV}
# the database module needs sqlite3 (none for the cross targets of the CI)
ifneq ($(shell tools/config.sh "${CC}" lib -lsqlite3 sqlite3.h),1)
PLIBS := $(filter-out database,${PLIBS})
PLIBS_SRC := $(filter-out lib/database.c,${PLIBS_SRC})
SQLITE_LIBS =
else
SQLITE_LIBS = -lsqlite3
endif
DYNLIBS = $(foreach m,${PLIBS},lib/potion/$m${LOADEXT})
# the sql syntax (MODE_SQL, --sql) runs its statements with sqlite3 when it is found, else (and with
# .backend btree / --sql-backend=btree) with its own B-tree engine, lib/sqlbt.c
SQL_SYNTAX = lib/potion/libsyntax-sql${LOADEXT}
DYNLIBS += ${SQL_SYNTAX}
ifneq (${SQLITE_LIBS},)
SQLITE_DEFS = -DHAVE_SQLITE
endif
PLIBS_OBJ = ${PLIBS_SRC:.c=.${OPIC}}
PLIBS_OBJS = ${PLIBS_SRC:.c=.o}
OBJS = o
ifneq (${FPIC},)
  OBJS += ${OPIC}
endif
DOC = doc/start.md doc/glossary.md
DOCHTML = ${DOC:.md=.html}
LIBPNA_AWAY = if [ -f lib/libpotion.a ]; then mv lib/libpotion.a lib/libpotion.a.tmp; fi
LIBPNA_BACK = if [ -f lib/libpotion.a.tmp ]; then mv lib/libpotion.a.tmp lib/libpotion.a; fi

CAT  = /bin/cat
ECHO ?= /bin/echo
MV   = /bin/mv
SED  = sed
EXPR = expr
GREG = bin/greg${EXE}
AR     ?= ar
RANLIB ?= ranlib
ifeq (${CROSS},1)
  GREGCROSS = bin/greg
else
  GREGCROSS = ${GREG}
endif

# perl11.org only
WEBSITE = ../perl11.org

default: pn libs
	+$(MAKE) -s usage

all: default libs static docall test
ifneq (${SANDBOX},1)
pn: bin/potion${EXE} ${PNLIB}
bins: bin/potion${EXE}
else
pn: static
bins: bin/potion-s${EXE}
endif
libs: ${PNLIB} ${DYNLIBS}
static: lib/libpotion.a bin/potion-s${EXE}
rebuild: clean default test

usage:
	@${ECHO} " "
	@${ECHO} " ~ using potion ~"
	@${ECHO} " "
	@${ECHO} " Running a script or code."
	@${ECHO} " "
	@${ECHO} "   $$ bin/potion example/fib.pn"
	@${ECHO} "   $$ bin/potion -e \"code\""
	@${ECHO} " "
	@${ECHO} " Dump the AST and bytecode inspection for a script. "
	@${ECHO} " "
	@${ECHO} "   $$ bin/potion -V example/fib.pn"
	@${ECHO} " "
	@${ECHO} " Compiling to bytecode."
	@${ECHO} " "
	@${ECHO} "   $$ bin/potion -c example/fib.pn"
	@${ECHO} "   $$ bin/potion example/fib.pnb"
	@${ECHO} " "
	@${ECHO} " Potion builds its JIT compiler by default, but"
	@${ECHO} " you can use the bytecode VM by running scripts"
	@${ECHO} " with the -B flag."
	@${ECHO} " If you built with JIT=0, then the bytecode VM"
	@${ECHO} " will run by default."
	@${ECHO} " "
	@${ECHO} " To verify your build,"
	@${ECHO} " "
	@${ECHO} "   $$ make test"
	@${ECHO} " "
	@${ECHO} " Originally written by _why the lucky stiff"
	@${ECHO} " Maintained at https://github.com/perl11/potion"

config:
	@${ECHO} MAKE -f config.mak $@
	@${MAKE} -s -f config.mak config.inc core/config.h

# bootstrap config.inc
config.inc: tools/config.sh config.mak
	@${MAKE} -s -f config.mak $@

core/config.h: config.inc core/version.h tools/config.sh config.mak
	@${MAKE} -s -f config.mak $@

core/version.h: config.mak $(wildcard .git/HEAD $(addprefix .git/,$(shell git symbolic-ref -q HEAD 2>/dev/null)))
	@${MAKE} -s -f config.mak $@

grammar: tools/greg.y
	touch tools/greg.y
	${MAKE} tools/greg.c

# bootstrap tools/greg.c, tools/compile.c not yet
tools/greg.c: tools/greg.y tools/greg.h tools/compile.c tools/tree.c
	@${ECHO} GREG $<
	@if test -f ${GREG}; then ${GREG} tools/greg.y > tools/greg-new.c && \
	  ${CC} ${GREGCFLAGS} -o tools/greg-new tools/greg-new.c tools/compile.c tools/tree.c -Itools && \
	  ${MV} tools/greg-new.c tools/greg.c && \
	  ${MV} tools/greg-new ${GREG}; \
	fi

core/callcc.o: core/callcc.c core/potion.h core/config.h core/internal.h
	@${ECHO} CC $@ -O0 +frame-pointer
	@${CC} -c ${CFLAGS} -O0 -U_FORTIFY_SOURCE -fno-omit-frame-pointer ${INCS} -o $@ $<
core/potion.o: core/potion.c core/potion.h core/config.h core/internal.h \
 core/opcodes.h core/khash.h core/table.h
	@${ECHO} CC $@ -O0
	@${CC} -c ${CFLAGS} -O0 -U_FORTIFY_SOURCE ${INCS} -o $@ $<
ifneq (${FPIC},)
core/callcc.${OPIC}: core/callcc.c core/potion.h core/config.h core/internal.h
	@${ECHO} CC $@ -O0 +frame-pointer
	@${CC} -c ${CFLAGS} -O0 -U_FORTIFY_SOURCE ${FPIC} -fno-omit-frame-pointer ${INCS} -o $@ $<
core/potion.${OPIC}: core/potion.c core/potion.h core/config.h core/internal.h \
 core/opcodes.h core/khash.h core/table.h
	@${ECHO} CC $@ -O0
	@${CC} -c ${CFLAGS} -O0 -U_FORTIFY_SOURCE ${FPIC} ${INCS} -o $@ $<
endif

core/potion.h: core/config.h
core/table.h: core/potion.h core/internal.h core/khash.h
# for c in core/*.c; do gcc -MM -D_GNU_SOURCE  -Icore $c; done |perl -lpe's/^(.+)o:/\$(foreach o,\${OBJS},core\/$1.\${o} ):/'
$(foreach o,${OBJS},core/asm.${o} ): core/asm.c core/potion.h core/config.h core/internal.h \
 core/opcodes.h core/asm.h
$(foreach o,${OBJS},core/ast.${o} ): core/ast.c core/potion.h core/config.h core/internal.h core/ast.h
$(foreach o,${OBJS},core/compile.${o} ): core/compile.c core/potion.h core/config.h core/internal.h \
 core/ast.h core/opcodes.h core/asm.h
$(foreach o,${OBJS},core/compile-c.${o} ): core/compile-c.c core/compile-c.h core/potion.h core/config.h \
 core/internal.h core/opcodes.h core/asm.h core/table.h core/khash.h
$(foreach o,${OBJS},core/contrib.${o} ): core/contrib.c core/config.h
$(foreach o,${OBJS},core/file.${o} ): core/file.c core/potion.h core/config.h core/internal.h \
 core/table.h core/khash.h
$(foreach o,${OBJS},core/gc.${o} ): core/gc.c core/potion.h core/config.h core/internal.h core/gc.h \
 core/khash.h core/table.h
$(foreach o,${OBJS},core/internal.${o} ): core/internal.c core/potion.h core/config.h core/internal.h \
 core/table.h core/khash.h core/gc.h
$(foreach o,${OBJS},core/lick.${o} ): core/lick.c core/potion.h core/config.h core/internal.h
$(foreach o,${OBJS},core/load.${o} ): core/load.c core/potion.h core/config.h core/internal.h \
 core/table.h core/khash.h
$(foreach o,${OBJS},core/mt19937ar.${o} ): core/mt19937ar.c core/potion.h core/config.h
$(foreach o,${OBJS},core/number.${o} ): core/number.c core/potion.h core/config.h core/internal.h
$(foreach o,${OBJS},core/objmodel.${o} ): core/objmodel.c core/potion.h core/config.h core/internal.h \
 core/khash.h core/table.h core/asm.h
$(foreach o,${OBJS},core/primitive.${o} ): core/primitive.c core/potion.h core/config.h core/internal.h
$(foreach o,${OBJS},core/string.${o} ): core/string.c core/potion.h core/config.h core/internal.h \
 core/khash.h core/table.h
$(foreach o,${OBJS},core/syntaxobj.${o} ): core/syntaxobj.c core/potion.h core/config.h core/internal.h \
 core/khash.h core/table.h
$(foreach o,${OBJS},core/table.${o} ): core/table.c core/potion.h core/config.h core/internal.h \
 core/khash.h core/table.h
$(foreach o,${OBJS},core/vm.${o} ): core/vm.c core/potion.h core/config.h core/internal.h \
 core/opcodes.h core/asm.h core/khash.h core/table.h core/vm-dis.c
$(foreach o,${OBJS},core/vm-arm.${o} ): core/vm-arm.c core/compile-c.h core/potion.h core/config.h \
 core/internal.h core/opcodes.h core/asm.h core/khash.h core/table.h
$(foreach o,${OBJS},core/vm-ppc.${o} ): core/vm-ppc.c core/potion.h core/config.h core/internal.h \
 core/opcodes.h core/asm.h
$(foreach o,${OBJS},core/vm-x86.${o} ): core/vm-x86.c core/potion.h core/config.h core/internal.h \
 core/opcodes.h core/asm.h core/khash.h core/table.h

%.i: %.c core/config.h
	@${ECHO} CPP $@
	@${CC} -c ${CFLAGS} ${INCS} -o $@ -E -c $<
%.in: %.c core/config.h
	@${ECHO} CPP ASTYLE $@
	@${CC} -c ${CFLAGS} ${INCS} -E -c $< | perl -pe's,^# (\d+) ",//# \1 ",' > $@.tmp && \
	  astyle -s2 < $@.tmp > $@
%.o: %.c core/config.h
	@${ECHO} CC $@
	@${CC} -c ${CFLAGS} ${INCS} -o $@ $<
ifneq (${FPIC},)
%.${OPIC}: %.c core/config.h
	@${ECHO} CC $@
	@${CC} -c ${FPIC} ${CFLAGS} ${INCS} -o $@ $<
endif

.c.i:
	@${ECHO} CPP $@
	@${CC} -c ${CFLAGS} ${INCS} -o $@ -E -c $<
.c.in:
	@${ECHO} CPP ASTYLE $@
	@${CC} -c ${CFLAGS} ${INCS} -E -c $< | perl -pe's,^# (\d+) ",//# \1 ",' > $@.tmp && \
	  astyle -s2 < $@.tmp > $@
.c.o:
	@${ECHO} CC $@
	@${CC} -c ${CFLAGS} ${INCS} -o $@ $<
ifneq (${FPIC},)
.c.${OPIC}:
	@${ECHO} CC $@
	@${CC} -c ${FPIC} ${CFLAGS} ${INCS} -o $@ $<
endif

%.c: %.y ${GREGCROSS}
	@${ECHO} GREG $@
	@${GREGCROSS} $< > $@-new && ${MV} $@-new $@
.y.c:
	@${ECHO} GREG $@
	@${GREGCROSS} $< > $@-new && ${MV} $@-new $@

${GREG}: tools/greg.c tools/compile.c tools/tree.c
	@${ECHO} CC $@
	@${CC} ${GREGCFLAGS} -o $@ tools/greg.c tools/compile.c tools/tree.c -Itools

bin/potion${EXE}: ${PIC_OBJ_POTION} lib/libpotion${DLL}
	@${ECHO} LINK $@
	@${LIBPNA_AWAY}
	@${CC} ${CFLAGS} ${LDFLAGS} ${PIC_OBJ_POTION} -o $@ ${LIBPTH} ${RPATH_BIN} -lpotion  ${LIBS}
	@${LIBPNA_BACK}
	@if [ "${DEBUG}" != "1" ]; then ${ECHO} STRIP $@; ${STRIP} $@; fi

bin/potion-s${EXE}: lib/libpotion.a ${PLIBS_OBJS} ${PCRE2_LIB}
	@${ECHO} LINK $@
	@${CC} -c ${CFLAGS} ${INCS} -DSTATIC -o core/potion.os core/potion.c
	@${CC} ${CFLAGS} ${LDFLAGS} core/potion.os -o $@ ${PLIBS_OBJS} \
	  lib/libpotion.a ${PCRE2_LIB} ${LIBPTH} ${RPATH_BIN} ${EXTLIBS} ${LIBS} ${SQLITE_LIBS}
	@if [ "${DEBUG}" != "1" ]; then ${ECHO} STRIP $@; ${STRIP} $@; fi
	@if [ "${SANDBOX}" = "1" ]; then rm bin/potion${EXE}; cd bin; ln -s potion-s${EXE} potion${EXE}; cd ..; fi

lib/readline/readline.o: lib/readline/readline.c lib/readline/linenoise.c
	@${ECHO} CC $@
	@${LIBPNA_AWAY}
	@$(MAKE) -s -C lib/readline static
	@${LIBPNA_BACK}

lib/libpotion.a: ${OBJ} core/config.h core/potion.h
	@${ECHO} AR $@
	@if [ -e $@ ]; then rm -f $@; fi
	@${AR} rcs $@ ${OBJ} > /dev/null
	@${ECHO} RANLIB $@
	@-${RANLIB} $@

lib/libpotion${DLL}: ${PIC_OBJ} ${EXTLIBDEPS} core/config.h core/potion.h
	@${ECHO} LD $@
	@if [ -e $@ ]; then rm -f $@; fi
	@${CC} ${DEBUGFLAGS} -o $@ ${LDDLLFLAGS} ${RPATH_LIB} \
	  ${PIC_OBJ} ${LIBPTH} ${LIBS} > /dev/null
	@if [ x${DLL} = x.dll ]; then cp $@ bin/; fi

# 3rdparty EXTLIBS statically linked
3rd/libuv/Makefile.am: .gitmodules
	if test -d .git; then git submodule update --init; fi; touch $@

ifeq (${WIN32},1)
PATCH_PHLPAPI2 = sed -i -e"s,-lphlpapi2,-liphlpapi," 3rd/libuv/Makefile.am
CROSSHOST = --host=$(shell ${CC} -v 2>&1 | sed -n 's/^Target: //p')
else
PATCH_PHLPAPI2 = echo
# a cross compiler (e.g. CC=powerpc-linux-gnu-gcc): without --host libtool builds no
# shared libuv, and aio.so ended up with undefined libuv symbols
CCTARGET := $(shell ${CC} -dumpmachine 2>/dev/null)
ifneq ($(firstword $(subst -, ,${CCTARGET})),$(shell uname -m))
CROSSHOST = --host=${CCTARGET}
else
CROSSHOST =
endif
PWD = $(shell pwd)
endif

3rd/libuv/Makefile: 3rd/libuv/Makefile.am
	@${ECHO} AUTOGEN $@
	@${PATCH_PHLPAPI2}
	cd 3rd/libuv && ./autogen.sh
	-grep "libuv 1." 3rd/libuv/configure && sed -i -e's,libuv 1.,libuv-1.,' 3rd/libuv/configure
	cd 3rd/libuv && CC="${CC}" ./configure --enable-shared --prefix="${PWD}" \
	  "${CROSSHOST}"

lib/libuv.a: config.inc 3rd/libuv/Makefile
	@${ECHO} MAKE $@
	+${MAKE} -s -C 3rd/libuv libuv.la
	cp 3rd/libuv/.libs/libuv.a lib/
	@touch $@

# default: shared
${LIBUV}: config.inc 3rd/libuv/Makefile
	@${ECHO} MAKE $@
	+${MAKE} -s -C 3rd/libuv libuv.la
	cp -a 3rd/libuv/.libs/libuv*${DLL}* lib/ 2>/dev/null || cp 3rd/libuv/.libs/libuv.a lib/
	@# macOS: libtool names the dylib by its absolute build directory, which libpotion and aio
	@# record: relative to the executable instead, as libpotion
	@if [ "${APPLE}" = 1 ]; then for f in lib/libuv.*.dylib; do \
	  if [ -f "$$f" ] && [ ! -L "$$f" ]; then \
	    install_name_tool -id "@executable_path/../lib/$$(basename $$f)" "$$f"; fi; done; fi
	@touch $@

# DYNLIBS
lib/potion/readline${LOADEXT}: core/config.h core/potion.h \
  lib/readline/Makefile lib/readline/linenoise.c \
  lib/readline/linenoise.h lib/libpotion${DLL}
	@${ECHO} MAKE $@
	@${LIBPNA_AWAY}
	+$(MAKE) -s -C lib/readline
	@${LIBPNA_BACK}
	@cp lib/readline/readline${LOADEXT} $@

lib/potion/buffile${LOADEXT}: core/config.h core/potion.h \
  lib/buffile.${OPIC} lib/buffile.c lib/libpotion${DLL}
	@${ECHO} LD $@
	@${LIBPNA_AWAY}
	@${CC} $(DEBUGFLAGS) -o $@ $(subst libpotion,potion/buffile,${LDDLLFLAGS}) ${RPATH_SUB} \
	  lib/buffile.${OPIC} ${LIBPTH} -lpotion ${LIBS} > /dev/null
	@${LIBPNA_BACK}

lib/syntax-sql.${OPIC}: lib/syntax-sql.c lib/sqlbt.h core/config.h
	@${ECHO} CC $@
	@${CC} -c ${FPIC} ${CFLAGS} ${SQLITE_DEFS} ${INCS} -o $@ $<
lib/sqlbt.${OPIC}: lib/sqlbt.c lib/sqlbt.h
	@${ECHO} CC $@
	@${CC} -c ${FPIC} ${CFLAGS} ${INCS} -o $@ $<
lib/potion/libsyntax-sql${LOADEXT}: core/config.h core/potion.h \
  lib/syntax-sql.${OPIC} lib/sqlbt.${OPIC} lib/libpotion${DLL}
	@${ECHO} LD $@
	@${LIBPNA_AWAY}
	@${CC} $(DEBUGFLAGS) -o $@ $(subst libpotion,potion/libsyntax-sql,${LDDLLFLAGS}) ${RPATH_SUB} \
	  lib/syntax-sql.${OPIC} lib/sqlbt.${OPIC} ${LIBPTH} -lpotion ${SQLITE_LIBS} ${LIBS} > /dev/null
	@${LIBPNA_BACK}
.PRECIOUS: lib/syntax-sql.c

lib/potion/database${LOADEXT}: core/config.h core/potion.h \
  lib/database.${OPIC} lib/database.c lib/libpotion${DLL}
	@${ECHO} LD $@
	@${LIBPNA_AWAY}
	@${CC} $(DEBUGFLAGS) -o $@ $(subst libpotion,potion/database,${LDDLLFLAGS}) ${RPATH_SUB} \
	  lib/database.${OPIC} ${LIBPTH} -lpotion -lsqlite3 ${LIBS} > /dev/null
	@${LIBPNA_BACK}

ifeq ($(HAVE_LIBUV),1)
AIO_DEPS =
#TODO: libtool?
AIO_DEPLIBS =
else
AIO_DEPS = ${LIBUV}
#AIO_DEPLIBS =
#ifeq ($(WIN32),1)
AIO_DEPLIBS := `perl -ane'/dependency_libs=(.*)/ && print substr($$1,2,-1)' 3rd/libuv/libuv.la`
#endif
endif

lib/potion/aio${LOADEXT}: core/config.h core/potion.h \
  lib/aio.c $(AIO_DEPS) lib/libpotion${DLL}
	@${ECHO} CC lib/aio.${OPIC}
	@${CC} -c ${FPIC} ${CFLAGS} ${INCS} -o lib/aio.${OPIC} lib/aio.c > /dev/null
	@${ECHO} LD $@
	@${LIBPNA_AWAY}
	@${CC} $(DEBUGFLAGS) -o $@ $(subst libpotion,potion/aio,${LDDLLFLAGS}) ${RPATH_SUB} \
	  lib/aio.${OPIC} ${LIBPTH} -lpotion ${EXTLIBS} ${LIBS} ${AIO_DEPLIBS} > /dev/null
	@${LIBPNA_BACK}

# lib/pcre: the bundled PCRE2 (3rd/pcre submodule), built from its portable C sources
# (no autotools, no PCRE2 JIT) into a static PIC archive linked into pcre${LOADEXT}
PCRE2_DIR = 3rd/pcre/src
PCRE2_CONFIG = ${PCRE2_DIR}/pcre2.h
PCRE2_INTERNAL_CONFIG = ${PCRE2_DIR}/config.h
PCRE2_CHARTABLES = ${PCRE2_DIR}/pcre2_chartables.c
PCRE2_LIB = 3rd/pcre/.libs/libpcre2-8.a
PCRE2_MODULES = auto_possess chkdint chartables compile compile_cgroup \
	compile_class config context convert dfa_match error extuni find_bracket \
	jit_compile maketables match match_data match_next newline ord2utf \
	pattern_info script_run serialize string_utils study substitute substring \
	tables ucd valid_utf xclass
PCRE2_SRC = $(addprefix ${PCRE2_DIR}/pcre2_,$(addsuffix .c,${PCRE2_MODULES}))
PCRE2_OBJ = ${PCRE2_SRC:.c=.pn.o}

# the generated headers are git-ignored by pcre2, a configure/cmake run may have left
# others behind: always overwrite them with the generic ones
PCRE2_STAMP = 3rd/pcre/.libs/config.stamp
${PCRE2_DIR}/pcre2.h.generic:
	git submodule update --init 3rd/pcre
${PCRE2_STAMP}: ${PCRE2_DIR}/pcre2.h.generic ${PCRE2_DIR}/config.h.generic
	@${ECHO} GEN ${PCRE2_CONFIG}
	@mkdir -p 3rd/pcre/.libs
	@cp -f ${PCRE2_DIR}/pcre2.h.generic ${PCRE2_CONFIG}
	@cp -f ${PCRE2_DIR}/config.h.generic ${PCRE2_INTERNAL_CONFIG}
	@cp -f ${PCRE2_DIR}/pcre2_chartables.c.dist ${PCRE2_CHARTABLES}
	@touch $@
${PCRE2_CHARTABLES}: ${PCRE2_STAMP}
${PCRE2_DIR}/%.pn.o: ${PCRE2_DIR}/%.c ${PCRE2_STAMP}
	@${ECHO} CC $@
	@${CC} -c -O2 -w ${FPIC} -DHAVE_CONFIG_H \
	  -DPCRE2_CODE_UNIT_WIDTH=8 -DPCRE2_STATIC -DSUPPORT_PCRE2_8 \
	  -DSUPPORT_UNICODE -I${PCRE2_DIR} -o $@ $<
${PCRE2_LIB}: ${PCRE2_OBJ}
	@${ECHO} AR $@
	@mkdir -p 3rd/pcre/.libs
	@rm -f $@
	@${AR} rcs $@ ${PCRE2_OBJ}

lib/pcre.o lib/pcre.${OPIC}: INCS += -I${PCRE2_DIR}
lib/pcre.o lib/pcre.${OPIC}: ${PCRE2_STAMP}

lib/potion/pcre${LOADEXT}: core/config.h core/potion.h \
  lib/pcre.${OPIC} lib/pcre.c ${PCRE2_LIB} lib/libpotion${DLL}
	@${ECHO} LD $@
	@${LIBPNA_AWAY}
	@${CC} $(DEBUGFLAGS) -o $@ $(subst libpotion,potion/pcre,${LDDLLFLAGS}) ${RPATH_SUB} \
	  lib/pcre.${OPIC} ${PCRE2_LIB} ${LIBPTH} -lpotion ${LIBS} > /dev/null
	@${LIBPNA_BACK}

bench: test/api/gc-bench${EXE} pn
	@${ECHO}; \
	  ${ECHO} running GC benchmark; \
	  time test/api/gc-bench
	+$(MAKE) -s examples

check: test
test: pn libs test/api/potion-test${EXE} test/api/gc-test${EXE}
	test/runtests.sh -q
	+$(MAKE) -s test.compile-c
	+$(MAKE) -s test.sql

.PHONY: test.sql
test.sql: bin/potion${EXE} libs
	@test/sql.sh "${SQLITE_LIBS}"

.PHONY: test.compile-c
test.compile-c: bin/potion${EXE} lib/libpotion${DLL} lib/libpotion.a
	POTION_CC="${CC}" POTION_CFLAGS="${CFLAGS}" POTION_LDFLAGS="${LDFLAGS}" POTION_LIBPTH="${LIBPTH}" \
	  POTION_INCS="${INCS}" POTION_LOADEXT="${LOADEXT}" test/compile-c.sh

# emacs flymake-mode
check-syntax:
	test -n "$(CHK_SOURCES)" && \
	  ${CC} -c ${CFLAGS} ${INCS} -Wextra -o /dev/null -S $(CHK_SOURCES)
.PHONY: check-syntax

testable : bin/potion${EXE} libs test/api/potion-test${EXE} test/api/gc-test${EXE} test/api/gc-bench${EXE}

# for LTO gold -O4
test/api/potion-test${EXE}: ${OBJ_TEST} lib/libpotion.a
	@${ECHO} LINK $@
	@if ${CC} ${CFLAGS} ${LDFLAGS} ${OBJ_TEST} -o $@ lib/libpotion.a ${RPATH_TEST} ${LIBPTH} ${EXTLIBS} ${LIBS}; then true; else \
	  ${CC} ${CFLAGS} ${LDFLAGS} ${OBJ_TEST} -o $@ ${OBJ} ${OBJ_SYN} ${LIBPTH} ${LIBS}; fi

test/api/gc-test${EXE}: ${OBJ_GC_TEST} lib/libpotion.a
	@${ECHO} LINK $@
	@${CC} ${CFLAGS} ${LDFLAGS} ${OBJ_GC_TEST} -o $@ lib/libpotion.a ${RPATH_TEST} ${LIBPTH} ${EXTLIBS} ${LIBS}

test/api/gc-bench${EXE}: ${OBJ_GC_BENCH} lib/libpotion.a
	@${ECHO} LINK $@
	@${CC} ${CFLAGS} ${LDFLAGS} ${OBJ_GC_BENCH} -o $@ lib/libpotion.a ${RPATH_TEST} ${LIBPTH} ${EXTLIBS} ${LIBS}

examples: pn
	for e in example/*.pn; do echo $$e; time bin/potion $$e; done

# the RPATHs are relative to the objects (RPATH_BIN, ..), so the built files are installed as they are
dist: $(AIO_DEPS) bins libs ${GREG} static
	+$(MAKE) -f dist.mak $@ PREFIX="${PREFIX}" EXE=${EXE} DLL=${DLL} LOADEXT=${LOADEXT}

install: $(AIO_DEPS) bins libs ${GREG} bin/potion-s${EXE}
	+$(MAKE) -f dist.mak $@ PREFIX="${PREFIX}"

# build, test and install the source tarball in a scratch directory, then use the install
distcheck: core/version.h core/syntax.c
	+$(MAKE) -f dist.mak $@ PREFIX="${PREFIX}"

tarball:
	+$(MAKE) -f dist.mak $@ PREFIX="${PREFIX}"

# the packages are made by dist
release: distcheck dist

deploy: release
	+$(MAKE) -f dist.mak $@ PREFIX="${PREFIX}"

%.html: %.md
	@${ECHO} DOC $@
	@${ECHO} "<!DOCTYPE html>" > $@
	@${ECHO} "<html lang=\"en\">" >> $@
	@${ECHO} "<head><meta charset=\"utf-8\" />" >> $@
	@${ECHO} "<style type=\"text/css\">@import 'doc.css';</style>" >> $@
	@${ECHO} "<div id='potion'><img src='potion-1.png' /></div>" >> $@
	@${ECHO} "</head><body><div id='central'>" >> $@
	@pandoc -f gfm -t html $< >> $@
	@${ECHO} "</div></body></html>" >> $@

MANIFEST:
	git ls-tree -r --name-only HEAD > $@

doc: ${DOCHTML} doc/html/files.html
ifeq (${CYGWIN},1)
CHM = doc/html/potion.chm
else
CHM =
endif

docall: doc GTAGS ${CHM}
chm: ${CHM}
# doxygen skips the generated parser: it is moved aside, and back also when doxygen fails
DOXY_PRE = doc/footer.sh > doc/footer.inc; \
	if test -f core/syntax.c; then mv core/syntax.c core/syntax-c.tmp; fi
DOXY_POST = if test -f core/syntax-c.tmp; then mv core/syntax-c.tmp core/syntax.c; fi

doxygen: ${DOCHTML} doc/html/files.html
	@${ECHO} DOXYGEN -f core lib
	@${DOXY_PRE}
	@doxygen doc/Doxyfile; r=$$?; ${DOXY_POST}; exit $$r
doc/html/index.hhp: doc/html/files.html doc/Doxyfile.chm
	@${ECHO} DOXYGEN doc/html/index.hhp
	@${DOXY_PRE}
	-rm -rf doc/html/*
	@doxygen doc/Doxyfile.chm
	-@${DOXY_POST}
doc/html/potion.chm: doc/html/index.hhp
	@${ECHO} HHC $@
	-cd doc/html; PATH=/cygdrive/c/Program\ Files/HTML\ Help\ Workshop:$PATH hhc index.hhp
doc/html/files.html: ${SRC} doc/Doxyfile doc/footer.sh Makefile
	@${ECHO} DOXYGEN core
	@${DOXY_PRE}
	-rm -rf doc/html/*
	@doxygen doc/Doxyfile 2>&1 |egrep -v "  parameter 'P|self|cl'"; ${DOXY_POST}

# perl11.org admins only. requires: doxygen pandoc global
website:
	test -d ${WEBSITE} || exit
	@$(MAKE) doxygen
	cp -r doc/html/* ${WEBSITE}/potion/html/
	@$(MAKE) doc
	cp doc/*.html ${WEBSITE}/potion/
	@$(MAKE) GTAGS
	cp -r doc/ref/* ${WEBSITE}/potion/ref/
	cd ${WEBSITE}/potion/ && git add *.html html ref && git ci -m'doc: automatic update'
	@${ECHO} "need to cd ${WEBSITE}; git push"

# in seperate clean subdir. do not index work files
GTAGS: ${SRC} core/*.h
	+$(MAKE) -f dist.mak $@ PREFIX=${PREFIX}

TAGS: ${SRC} core/*.h
	@rm -f TAGS
	/usr/bin/find core lib \( -name \*.c -o -name \*.h \) -exec etags -a --language=c \{\} \;

sloc: clean
	@rm -rf dist
	@git checkout-index --prefix=dist/ -a
	@cd dist && \
	  rm tools/greg.c && \
	  sloccount core lib && \
	  cd ..  && \
	rm -rf dist

todo:
	@grep -rInso 'TODO: \(.\+\)' core tools lib

clean:
	@${ECHO} cleaning
	@rm -f core/*.o core/*.opic core/*.i test/api/*.o core/potion.os
	@rm -rf bin/potion*.dSYM
	@rm -rf lib/*/*.bundle.dSYM lib/lib*.dylib.dSYM
	@rm -f bin/* lib/libpotion.* lib/potion/*${DLL} lib/*/*${LOADEXT} lib/*/*.o lib/*.o lib/*.opic
	@rm -f lib/potion/*.pnb lib/potion/*/*.pnb
	@rm -f ${DOCHTML} doc/footer.inc
	@rm -f bin/potion${EXE} bin/potion-s${EXE} \
	  test/api/potion-test${EXE} test/api/gc-test${EXE} test/api/gc-bench${EXE}
	@rm -f tools/*.o core/config.h core/version.h
	@rm -f tools/*~ doc/*~ example/*~ core/*~ config.inc~ tools/config.c
	@rm -rf doc/latex

# also config.inc and files needed for cross-compilation
realclean: clean
	@rm -f config.inc ${GREG} ${GREGCROSS} core/syntax.c
	@rm -f GPATH GTAGS GRTAGS
	@rm -rf doc/ref doc/html
	@rm -rf lib/*${DLL} lib/*${LOADEXT} lib/*.a
	@rm -rf ${PCRE2_OBJ} 3rd/pcre/.libs ${PCRE2_CONFIG} ${PCRE2_INTERNAL_CONFIG} ${PCRE2_CHARTABLES}
	@${MAKE} -s clean -C 3rd/libuv
	@if test -f 3rd/libuv/Makefile.am; then rm 3rd/libuv/Makefile; fi
	@find . -name \*.gcov -delete

test.c: bin/potion${EXE}
	f=test/classes/creature.pn && \
	look=`${CAT} $$f | ${SED} "/\#=>/!d; s/.*\#=> //"` && \
	for=`bin/potion -I -B $$f | ${SED} "s/\n$$//"` && \
	if [ "$$look" != "$$for" ]; then \
	  ${ECHO} "$$f: expected <$$look>, but got <$$for>"; \
	fi

test.u: bin/potion${EXE}
	f=test/closures/upvals.pn && \
	look=`${CAT} $$f | ${SED} "/\#=>/!d; s/.*\#=> //"` && \
	for=`bin/potion -I -X $$f | ${SED} "s/\n$$//"` && \
	if [ "$$look" != "$$for" ]; then \
	  ${ECHO} "$$f: expected <$$look>, but got <$$for>"; \
	fi
