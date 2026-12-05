#!/bin/sh
# usage: test/runtests.sh [-q] [testfile]
#        cmd="valgrind -q bin/potion" test/runtests.sh

cmd=${cmd:-bin/potion}
ECHO=/bin/echo
SED=sed
EXPR=expr

# make -s $cmd
count=0; failed=0; pass=0
EXT=pn;
# windows finds the dlls of the modules (and their dependencies) along PATH
case `uname -s` in MINGW*|MSYS*|CYGWIN*) export PATH="$PWD/lib:$PATH" ;; esac
cmdi="$cmd -I"; cmdx="$cmdi -X"; 
cmdc="$cmd -c"; extc=b
QUIET=
if [ "x$1" = "x-q" ]; then QUIET=1; shift; fi

verbose() {
  if [ "x$QUIET" = "x" ]; then ${ECHO} $@; else ${ECHO} -n .; fi
}

if test -z $1; then
    # make -s test/api/potion-test test/api/gc-test
    ${ECHO} running potion API tests; 
    test/api/potion-test; 
    ${ECHO} running GC tests; 
    test/api/gc-test;
fi

while [ $pass -lt 3 ]; do 
    ${ECHO}; 
    if [ $pass -eq 0 ]; then 
	t=0; 
	whattests="$cmd VM tests"
    elif [ $pass -eq 1 ]; then 
        t=1; 
	whattests="$cmd compiler tests"
    elif [ $pass -eq 2 ]; then 
        t=2; 
	whattests="$cmd JIT tests"
	jit=`$cmd -v | sed "/jit=1/!d"`; 
	if [ "$jit" = "" ]; then 
	    pass=`expr $pass + 1`
	    break
	fi;
    fi

    if test -n "$1" && test -f "$1"; then
	what=$1
	if [ ${what%.pn} = $what -a $EXT = pn -a $pass -le 3 ]; then
	    ${ECHO} skipping potion
	    break
	fi
    else
        if $(grep "SANDBOX = 1" config.inc >/dev/null); then
	    what=`ls test/**/*.$EXT|grep -Ev "test/misc/(buffile|load)\.$EXT"`
        else
	    what=test/**/*.$EXT
        fi
        # continuations (here, yield) exist only for x86, x86-64 and aarch64 (core/callcc.c)
        case `$cmd -v` in
          *platform=\'x86_64*|*platform=\'i?86*|*platform=\'amd64*|*platform=\'aarch64*|*platform=\'arm64*) ;;
          *) what=`ls $what | grep -Ev "test/flow/(callcc|except)\.$EXT"` ;;
        esac
        # an optional module that was not built: sqlite3 missing
        if [ ! -f lib/potion/database.so -a ! -f lib/potion/database.dll -a ! -f lib/potion/database.bundle ]; then
	    what=`ls $what | grep -v "test/misc/database\.$EXT"`
        fi
    fi

    ${ECHO} running $whattests

    for f in $what; do 
	look=`cat $f | sed "/\#=>/!d; s/.*\#=> //" | tr -d '\015'`
	#echo look=$look
	if [ $t -eq 0 ]; then
	    verbose $cmdi -B $f
	    for=`$cmdi -B $f | tr -d '\015'`
	elif [ $t -eq 1 ]; then
	    $cmdc $f > /dev/null
	    fb=$f$extc
	    verbose $cmdi -B $fb
	    for=`$cmdi -B $fb | tr -d '\015'`
	    rm -rf $fb
	else
	    verbose $cmdx $f
	    for=`$cmdx $f | tr -d '\015'`
	fi;
	if [ "$look" != "$for" ] && [ "$for" = "not connected" ] && grep -q "requires a TCP daemon on localhost port 80" "$f"; then
	    ${ECHO}
	    ${ECHO} "skipping $f: no TCP daemon on localhost port 80"
	elif [ "$look" != "$for" ] && { [ "$for" = "no event" ] || [ -z "$for" ]; } && grep -q "requires a working libuv" "$f"; then
	    ${ECHO}
	    ${ECHO} "skipping $f: no working libuv/aio on this platform"
	elif [ "$look" != "$for" ]; then
	    ${ECHO}
	    ${ECHO} "** $f: expected <$look>, but got <$for>"
	    failed=`expr $failed + 1`
	fi
	count=`expr $count + 1`
    done
    pass=`expr $pass + 1`
done

${ECHO}
if [ $failed -gt 0 ]; then
    ${ECHO} "$failed FAILS ($count tests)"
    exit 1
else
    ${ECHO} "OK ($count tests)"
fi
  
