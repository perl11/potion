include ../../config.inc
# installed as lib/potion/readline: libpotion is one directory up (as RPATH_SUB in ../../Makefile)
ifeq (${WIN32}${APPLE}${CYGWIN},000)
RPATH = -Wl,-z,origin -Wl,-rpath,'$$ORIGIN/..'
else
RPATH =
endif
SRC   = linenoise.c
ifeq ($(WIN32),1)
  SRC  += win32fixes.c
  LIBS += -lws2_32
endif

all: readline${LOADEXT}

static: readline.o linenoise.o

%.o: %.c
	@$(CC) -c $(CFLAGS) -o $@ $(INCS) $<

%${LOADEXT}: %.c
	@$(CC) $(CFLAGS) -o $@ $(INCS) $(subst libpotion,potion/readline,$(LDDLLFLAGS)) ${RPATH} $(SRC) $< ${LIBPTH} -lpotion $(LIBS)

test:

clean:
	@rm -f readline${LOADEXT} *.o
