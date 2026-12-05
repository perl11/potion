#!/bin/sh
# Check an installed potion, outside of any build tree (make distcheck):
#   tools/distcheck.sh PREFIX BUILDDIR CC DLL LOADEXT EXE
# the files of the install, the modules load, the loader finds them under PREFIX,
# nothing points back into BUILDDIR, and a C program embeds the installed libpotion.
set -eu
prefix=$1; builddir=$2; cc=$3; dll=$4; loadext=$5; exe=${6:-}
fail=0
err() { echo "distcheck: $*" >&2; fail=1; }

bindir=$prefix/bin; libdir=$prefix/lib
# the windows zip has potion.exe and the dlls at the top
[ -f "$prefix/potion$exe" ] && bindir=$prefix
case "$dll" in .dll) libdll=$bindir/libpotion.dll ;; *) libdll=$libdir/libpotion$dll ;; esac
for f in "$bindir/potion$exe" "$libdll" "$prefix/include/potion/potion.h" \
         "$prefix/include/potion/config.h" "$libdir/potion/readline$loadext"; do
  test -f "$f" || err "missing $f"
done

# run from a directory without lib/potion: only the installed paths can be found
tmp=$(mktemp -d "${TMPDIR:-/tmp}/potion-distcheck.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
potion=$bindir/potion$exe

"$potion" -v || err "$potion -v failed"
out=$("$potion" -I -e 'LOADER_PATH' 2>&1) || err "LOADER_PATH: $out"
want=$libdir/potion
# windows: the loader has native paths (D:\a\...\lib\potion), msys the posix ones
command -v cygpath >/dev/null 2>&1 && want=$(cygpath -w "$want")
case "$out" in *"$want"*) ;; *) err "the loader does not search $want: $out" ;; esac

for m in readline buffile pcre aio database; do
  if [ -f "$libdir/potion/$m$loadext" ]; then
    out=$("$potion" -e "load \"$m\", \"$m ok\" print" 2>&1) || true
    if [ "$out" != "$m ok" ]; then
      err "load \"$m\": $out"
      # which library is missing: the imports of the module, and what the prefix has
      if command -v objdump >/dev/null 2>&1; then
        objdump -p "$libdir/potion/$m$loadext" 2>/dev/null | grep -i 'DLL Name\|NEEDED' >&2 || true
      fi
      ls "$bindir" "$libdir" >&2 || true
    fi
  fi
done
out=$("$potion" -e "$(printf 'x = (1, 2, 3) map (i): i * 2.\nx string print')" 2>&1) || true
[ "$out" = "(2, 4, 6)" ] || err "a script: $out"

# the installed files must not use the build tree (an rpath, a module path)
if command -v readelf >/dev/null 2>&1; then
  for f in "$potion" "$libdll" "$libdir"/potion/*"$loadext"; do
    [ -f "$f" ] || continue
    if readelf -d "$f" 2>/dev/null | grep -i 'rpath\|runpath' | grep -q "$builddir"; then
      err "$f has an rpath into the build tree: $(readelf -d "$f" | grep -i 'rpath\|runpath')"
    fi
  done
fi

if command -v otool >/dev/null 2>&1; then # macOS: the install names of the linked libraries
  for f in "$potion" "$libdll" "$libdir"/libuv*.dylib "$libdir"/potion/*"$loadext"; do
    [ -f "$f" ] || continue
    if otool -L "$f" | grep -q "$builddir"; then
      err "$f links to the build tree: $(otool -L "$f" | grep "$builddir")"
    fi
  done
fi

# a C program embedding the installed libpotion with the installed headers
cat > embed.c <<'EOF'
#include <stdio.h>
#include "potion.h"
int main(void) {
  POTION_INIT_STACK(sp);
  Potion *P = potion_create(sp);
  PN r = potion_eval(P, potion_str(P, "40 + 2"));
  printf("%ld\n", (long)PN_INT(r));
  return PN_INT(r) == 42 ? 0 : 1;
}
EOF
case "$dll" in
  .dll) link="$libdll" ;;
  *)    link="-L$libdir -lpotion -Wl,-rpath,$libdir" ;;
esac
if $cc -I"$prefix/include/potion" embed.c -o embed$exe $link -lm 2>cc.log; then
  # windows finds the dlls along PATH, macOS libpotion by its install name (@executable_path)
  out=$(PATH="$bindir:$PATH" DYLD_LIBRARY_PATH="$libdir" ./embed$exe 2>&1) || true
  [ "$out" = "42" ] || err "embedding libpotion: $out"
else
  err "embedding libpotion does not compile: $(cat cc.log)"
fi

[ $fail = 0 ] && echo "distcheck: the install in $prefix works"
exit $fail
