# -*- makefile -*-
include config.inc

# sudo only for a prefix we cannot write to (make install PREFIX=/tmp/x needs none)
SUDO ?= $(shell mkdir -p "${PREFIX}" 2>/dev/null; test -w "${PREFIX}" || echo sudo)
GREG = bin/greg${EXE}

ifeq (${PREFIX},)
	$(error need to make config first)
endif
ifeq (${DLL},)
	$(error need to make config first)
endif

VERSION   = $(shell ./tools/config.sh "${CC}" version)
PLATFORM  = $(shell ./tools/config.sh "${CC}" target)
REVISION  = $(shell sed -n 's/.*POTION_REV *"\(.*\)".*/\1/p' core/version.h)
RELEASE  ?= ${VERSION}.${REVISION}
PKG       = potion-${RELEASE}
PKGBIN    = ${PKG}-${PLATFORM}
PKG_DESC  = "potion language"
ifeq (${WIN32},1)
BINDIST   = pkg/${PKGBIN}.zip
else
BINDIST   = pkg/${PKGBIN}.tar.gz pkg/${PKGBIN}-devel.tar.gz
endif

dist: bin-dist src-dist

release: dist

# sudo gem install fpm
# pkgin is for BSD, with pkg_create
# TODO: need a simple one-line windows cmd-line installer from the zip

define EXPAND_DEPLOY
ifneq ($$(WIN32),1)
deploy: release
	rm -rf dist
	mkdir dist
	tar xfz pkg/${PKGBIN}.tar.gz       -C dist/
	tar xfz pkg/${PKGBIN}-devel.tar.gz -C dist/
ifeq ($$(DLL),.so)
	fpm  -s dir -t deb -C dist -p pkg --name potion --version $(VERSION) --description $(PKG_DESC)
	fpm  -s dir -t rpm -C dist -p pkg --name potion --version $(VERSION) --description $(PKG_DESC)
	-fpm -s dir -t pkgin -C dist -p pkg --name potion --version $(VERSION) --description $(PKG_DESC)
endif
ifeq ($$(DLL),.dylib)
	fpm -s dir -t osxpkg -C dist -p pkg --name potion --version $(VERSION) --description $(PKG_DESC)
endif
	rm -rf dist
endif
endef

$(eval $(call EXPAND_DEPLOY))

# the binary package only: the devel package needs doxygen and gtags
ifeq (${WIN32},1)
install: pkg/${PKGBIN}.zip
	mkdir -p "$(PREFIX)"
	cd "$(PREFIX)" && unzip -oq "$(CURDIR)/pkg/${PKGBIN}.zip"
else
install: pkg/${PKGBIN}.tar.gz
	${SUDO} mkdir -p "$(PREFIX)"
	${SUDO} tar xfz pkg/${PKGBIN}.tar.gz -C "$(PREFIX)/"
endif

bin-dist: ${BINDIST}

pkg/${PKGBIN}.tar.gz: core/config.h core/version.h bin/potion${EXE} \
                      lib/libpotion${DLL} lib/potion/readline${LOADEXT}
	rm -rf dist
	mkdir -p dist dist/bin dist/include/potion dist/lib/potion \
                 dist/share/potion/doc dist/share/potion/example
	cp bin/potion${EXE}            dist/bin/
	cp lib/libpotion${DLL}         dist/lib/
	cp -r lib/potion               dist/lib/
	if [ ${WIN32} = 1 ]; then mv dist/lib/*.dll dist/bin/; fi
	-cp -a lib/libuv*${DLL}* dist/lib/ 2>/dev/null # the bundled libuv, of aio
	cp core/potion.h               dist/include/potion/
	cp core/config.h               dist/include/potion/
	-cp doc/*.html doc/*.png       dist/share/potion/doc/
	-cp doc/core-files.md         dist/share/potion/doc/
	-cp README.md COPYING LICENSE ChangeLog  dist/share/potion/doc/
	cp example/*                   dist/share/potion/example/
	-mkdir -p pkg
	(cd dist && tar czf ../pkg/${PKGBIN}.tar.gz * && cd ..)
	rm -rf dist

pkg/${PKGBIN}.zip: core/config.h core/version.h core/syntax.c bin/potion${EXE} \
                   lib/libpotion${DLL} lib/libuv.dll.a lib/potion/readline${LOADEXT}
	rm -rf dist
	mkdir -p dist dist/lib dist/include/potion dist/lib/potion dist/doc dist/example dist/test/
	cp bin/potion${EXE}            dist/
	cp ${GREG}                     dist/
	cp lib/libpotion${DLL}         dist/
	cp lib/libuv-*.dll             dist/
	cp lib/libuv.dll.a             dist/lib
	cp -r lib/potion/*             dist/lib/potion/
	cp core/potion.h               dist/include/potion/
	cp core/config.h               dist/include/potion/
	-cp doc/*.html doc/*.png       dist/doc/
	if [ -f doc/html/potion.chm ]; then \
               cp doc/html/potion.chm  dist/doc/potion.chm; \
	  elif [ -d doc/html ]; then cp -r doc/html dist/doc/; \
          fi # the doxygen docs are optional
	-cp -r doc/ref                 dist/doc/
	-cp doc/core-files.md         dist/doc/
	-cp README.md COPYING LICENSE ChangeLog dist/doc/
	cp example/*                   dist/example/
	cp -r test/*                   dist/test/
	-mkdir -p pkg
	(cd dist && zip -q ../pkg/${PKGBIN}.zip -rm * && cd ..)
	rm -rf dist

pkg/${PKGBIN}-devel.tar.gz: ${GREG} bin/potion-s${EXE} lib/libpotion.a
	-${MAKE} doxygen GTAGS
	rm -rf dist
	mkdir -p dist dist/bin dist/include/potion dist/lib/potion \
                 dist/share/potion/doc/ref dist/share/potion/test
	cp ${GREG}			dist/bin/
	cp bin/potion-s${EXE}		dist/bin/
	cp lib/libpotion.a	        dist/lib/
	cp core/*.h			dist/include/potion/
	rm dist/include/potion/potion.h dist/include/potion/config.h
	-cp -r doc/html	dist/share/potion/doc/
	-cp -r doc/latex I*.md doc/*.md dist/share/potion/doc/
	-cp -r doc/ref/*			dist/share/potion/doc/ref/
	cp -r test/*			dist/share/potion/test/
	-mkdir -p pkg
	(cd dist && tar czf ../pkg/${PKGBIN}-devel.tar.gz * && cd ..)
	rm -rf dist

src-dist: pkg/${PKG}-src.tar.gz

pkg/${PKG}-src.tar.gz: tarball

#TODO: you should be able to build without git
tarball: core/version.h core/syntax.c
	-mkdir -p pkg
	rm -rf ${PKG}
	git checkout-index --prefix=${PKG}/ -a
	git submodule foreach --quiet 'git checkout-index --prefix="$$toplevel/${PKG}/$$sm_path/" -a'
	rm -f ${PKG}/.gitignore
	+${MAKE} MANIFEST
	cp MANIFEST ${PKG}/
	cp core/version.h ${PKG}/core/
	cp core/syntax.c ${PKG}/core/
	tar czf pkg/${PKG}-src.tar.gz ${PKG}
	rm -rf ${PKG}

GTAGS: ${SRC} core/*.h
	rm -rf ${PKG} doc/ref
	git checkout-index --prefix=${PKG}/ -a
	-cp core/version.h ${PKG}/core/
	cd ${PKG} && \
	  mv tools/greg.c tools/greg-c.tmp && \
	  gtags && htags && \
	  sed -e's,background-color: #f5f5dc,background-color: #ffffff,' < HTML/style.css > HTML/style.new && \
	  mv HTML/style.new HTML/style.css && \
	  mv tools/greg-c.tmp tools/greg.c && \
	  cd ..  && \
	  mv ${PKG}/HTML ${PKG}/ref && \
	  mv ${PKG}/ref doc/
	rm -rf ${PKG}

# build, test and install the source tarball in a scratch directory, then use the installed
# potion from another directory (tools/distcheck.sh): the release dependency
DISTCHECK_DIR = $(CURDIR)/distcheck-${PKG}
distcheck: tarball
	rm -rf "${DISTCHECK_DIR}"
	mkdir -p "${DISTCHECK_DIR}"
	tar xzf pkg/${PKG}-src.tar.gz -C "${DISTCHECK_DIR}"
	+cd "${DISTCHECK_DIR}/${PKG}" && $(MAKE) CC="${CC}" PREFIX="${DISTCHECK_DIR}/inst"
	+cd "${DISTCHECK_DIR}/${PKG}" && $(MAKE) test PREFIX="${DISTCHECK_DIR}/inst"
	+cd "${DISTCHECK_DIR}/${PKG}" && $(MAKE) install PREFIX="${DISTCHECK_DIR}/inst" SUDO=
	tools/distcheck.sh "${DISTCHECK_DIR}/inst" "${DISTCHECK_DIR}/${PKG}" "${CC}" "${DLL}" "${LOADEXT}" "${EXE}"
	rm -rf "${DISTCHECK_DIR}"
	@echo "distcheck: pkg/${PKG}-src.tar.gz builds, tests and installs"

.PHONY: dist release deploy install tarball src-dist bin-dist distcheck
