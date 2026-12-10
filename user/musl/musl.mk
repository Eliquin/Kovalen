# =============================================================================
# musl.mk - Kovalen's musl: the C library for ported programs (docs/MUSL.md).
# Included by the GNUmakefile.
#
#   make musl           build/musl/sysroot: lib/libc.a, crt1.o, crti.o,
#                       crtn.o, include/, and the compiler wrapper's specs
#   make musl-hello     build/musl/bin/muslhello, the first ported program
#
# HOW IT IS BUILT
# musl 1.2.5's release tarball (tools/fetch_musl.sh, SHA-256 checked) is
# unpacked into build/musl/src; the files in user/musl/remove.list are
# taken out and Kovalen's overlay (user/musl/overlay/, the same paths as in
# musl's tree) is copied over it; then musl's own configure and Makefile
# build it, out of tree in build/musl/obj. Nothing of musl's source is in
# the repository. Incremental: an overlay .c file that changes rebuilds
# its object only; an overlay header or a Kovalen ABI header that changes
# rebuilds the library (musl's Makefile does not track headers).
#
# Programs are built with tools/kovalen-musl-gcc, a gcc wrapper (like
# musl's own musl-gcc) that compiles against these headers and links
# statically with this libc and Kovalen's crt1.o - which carries the
# Kovalen mark (src/abi/program.h) the kernel's loader insists on.
# =============================================================================

MUSL_VERSION  := 1.2.5
MUSL_TARBALL  := external/musl-$(MUSL_VERSION).tar.gz
MUSL_DIR      := build/musl
MUSL_SRC      := $(MUSL_DIR)/src
MUSL_OBJ      := $(MUSL_DIR)/obj
MUSL_SYSROOT  := $(MUSL_DIR)/sysroot
MUSL_LIBC     := $(MUSL_SYSROOT)/lib/libc.a
MUSL_SPECS    := $(MUSL_SYSROOT)/lib/kovalen-musl-gcc.specs
MUSL_CC       := tools/kovalen-musl-gcc
MUSL_OVERLAY  := $(shell find user/musl/overlay -type f | sort)
MUSL_OVERLAID := $(patsubst user/musl/overlay/%,$(MUSL_SRC)/%,$(MUSL_OVERLAY))
MUSL_PATCHES  := $(sort $(wildcard user/musl/patches/*.patch))
# What every object of the library may depend on without musl's Makefile
# knowing: the overlay's headers and Kovalen's ABI headers.
MUSL_HEADERS  := $(filter %.h,$(MUSL_OVERLAY)) $(wildcard src/abi/*.h)
# -idirafter: Kovalen's src/ comes after all of musl's include folders, so
# only "abi/..." is found there (by the translation layer, src/kovalen/).
MUSL_CFLAGS   := -O2 -g -fno-stack-protector -idirafter $(abspath src)

.PHONY: musl musl-hello
musl: $(MUSL_LIBC) $(MUSL_SPECS)

$(MUSL_TARBALL): tools/fetch_musl.sh
	tools/fetch_musl.sh
	@touch $@

# Unpack, patch, take out what the overlay replaces.
$(MUSL_DIR)/.unpacked: $(MUSL_TARBALL) $(MUSL_PATCHES) user/musl/remove.list user/musl/musl.mk
	@echo "  MUSL unpack $(MUSL_VERSION)"
	@mkdir -p $(MUSL_SRC)
	@tar -xzf $(MUSL_TARBALL) -C $(MUSL_SRC) --strip-components=1
	@for p in $(MUSL_PATCHES); do patch -s -p1 -d $(MUSL_SRC) < $$p || exit 1; done
	@grep -v '^#' user/musl/remove.list | while read -r f; do \
	    [ -z "$$f" ] || rm -f "$(MUSL_SRC)/$$f"; done
	@touch $@

$(MUSL_SRC)/%: user/musl/overlay/% $(MUSL_DIR)/.unpacked
	@mkdir -p $(dir $@)
	@cp $< $@

$(MUSL_OBJ)/config.mak: $(MUSL_DIR)/.unpacked user/musl/musl.mk
	@echo "  MUSL configure"
	@mkdir -p $(MUSL_OBJ)
	@cd $(MUSL_OBJ) && $(abspath $(MUSL_SRC))/configure --prefix=$(abspath $(MUSL_SYSROOT)) \
	    --disable-shared --enable-static CC=gcc CFLAGS="$(MUSL_CFLAGS)" > configure.log

# A header changed: the objects that may include it are made again.
$(MUSL_OBJ)/.headers: $(MUSL_HEADERS) $(MUSL_OBJ)/config.mak
	@if [ -d $(MUSL_OBJ)/obj ]; then \
	    find $(MUSL_OBJ)/obj $(MUSL_OBJ)/lib -name '*.o' -delete 2>/dev/null; \
	    find $(MUSL_OBJ)/obj -name '*.lo' -delete 2>/dev/null; true; fi
	@touch $@

# musl's own Makefile decides what to rebuild; it copies into the sysroot
# only what changed, so programs relink only then.
$(MUSL_LIBC): $(MUSL_OVERLAID) $(MUSL_OBJ)/config.mak $(MUSL_OBJ)/.headers FORCE
	@$(MAKE) -s -C $(MUSL_OBJ) install-libs install-headers > $(MUSL_OBJ)/build.log 2>&1 || \
	    { tail -30 $(MUSL_OBJ)/build.log; exit 1; }
	@tools/musl_check_syscalls.sh $(MUSL_SRC)

$(MUSL_SPECS): user/musl/musl.mk $(MUSL_OBJ)/config.mak
	@# The empty esp_* specs come before *link: gcc 13 says "specs file
	@# malformed" for most file sizes when the file ENDS with an empty spec
	@# (it worked in one checkout and not in another, by path length).
	@mkdir -p $(dir $@)
	@sysroot=$(abspath $(MUSL_SYSROOT)); { \
	  echo '%rename cpp_options old_cpp_options'; echo; \
	  echo '*cpp_options:'; \
	  echo "-nostdinc -isystem $$sysroot/include -isystem include%s %(old_cpp_options)"; echo; \
	  echo '*cc1:'; echo "%(cc1_cpu) -nostdinc -isystem $$sysroot/include -isystem include%s"; echo; \
	  echo '*link_libgcc:'; echo "-L$$sysroot/lib -L .%s"; echo; \
	  echo '*libgcc:'; echo 'libgcc.a%s %:if-exists(libgcc_eh.a%s)'; echo; \
	  echo '*startfile:'; echo "$$sysroot/lib/crt1.o $$sysroot/lib/crti.o crtbeginT.o%s"; echo; \
	  echo '*endfile:'; echo "crtend.o%s $$sysroot/lib/crtn.o"; echo; \
	  echo '*esp_link:'; echo; echo '*esp_options:'; echo; echo '*esp_cpp_options:'; echo; \
	  echo '*link:'; echo '-nostdlib -static %{rdynamic:-export-dynamic}'; echo; \
	} > $@.new && mv -f $@.new $@

# --- the bridge: Kovalen's window, drawing and sound libraries for musl ---
# (docs/MUSL.md section 3.1). The SAME sources as libkovalen.a - the
# window client (user/wm), the drawing library (user/gfx and its built-in
# fonts), the look and the one-line field (user/look), and the pieces of
# user/lib they and a media program need (sound helpers, clipboard,
# settings, safe saving, program_log) - compiled a second time, with the
# musl wrapper against musl's headers. kovalen.h then leaves the C
# library's part to musl (KOVALEN_MUSL); its system call wrappers are the
# same, so handles, ports, shared memory and sound streams behave exactly
# as in a native program. A musl program uses it with
#
#   $(MUSL_CC) $(KOVALEN_MUSL_CFLAGS) -c prog.c
#   $(MUSL_CC) -o prog prog.o $(KOVALEN_MUSL_LIBS)
#
# (-idirafter: musl's headers win for every name; Kovalen's folders come
# after them, for "kovalen.h", "wm/wm.h", "gfx/gfx.h", "abi/...".)
KOVALEN_MUSL_DIR     := $(MUSL_DIR)/kovalen
KOVALEN_MUSL_LIB     := $(KOVALEN_MUSL_DIR)/libkovalen-musl.a
KOVALEN_MUSL_CFLAGS  := -std=gnu11 -DKOVALEN_MUSL -idirafter $(abspath src) \
                        -idirafter $(abspath user/include) -idirafter $(abspath user)
KOVALEN_MUSL_LIBS    := $(abspath $(KOVALEN_MUSL_LIB)) -lm
KOVALEN_MUSL_SOURCES := $(sort $(wildcard user/wm/*.c user/gfx/*.c user/gfx/fonts/*.c \
                                          user/look/*.c)) \
                        $(addprefix user/lib/,audio.c clipboard.c util.c settings.c \
                                              settings_format.c safesave.c)
KOVALEN_MUSL_OBJECTS := $(patsubst user/%.c,$(KOVALEN_MUSL_DIR)/%.o,$(KOVALEN_MUSL_SOURCES))
.PHONY: kovalen-musl
kovalen-musl: $(KOVALEN_MUSL_LIB)
$(KOVALEN_MUSL_DIR)/%.o: user/%.c $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/musl/musl.mk
	@echo "  MUSLCC $< (bridge)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror -MMD -MP $(KOVALEN_MUSL_CFLAGS) -c $< -o $@
$(KOVALEN_MUSL_LIB): $(KOVALEN_MUSL_OBJECTS)
	@echo "  AR   $@"
	@rm -f $@
	@ar rcs $@ $(KOVALEN_MUSL_OBJECTS)
-include $(KOVALEN_MUSL_OBJECTS:.o=.d)

# Programs of user/musl/tests that use the bridge: muslwindow (a window,
# keys, the pointer, resizing, closing, a tone and the sound clock) and
# muslframes (how fast whole frames reach the screen).
KOVALEN_MUSL_TESTS := muslwindow muslframes
$(addprefix $(MUSL_DIR)/bin/,$(KOVALEN_MUSL_TESTS)): $(MUSL_DIR)/bin/%: user/musl/tests/%.c \
                         $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (with the bridge)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -o $@ $< $(KOVALEN_MUSL_LIBS)

# The test programs (user/musl/tests/): muslhello (Phase 1's start, stdio,
# malloc, clocks), muslthreads, muslsignals and muslfiles (Phase 2),
# muslevents, muslcrash, muslbench (Phase 3), muslterm (console modes,
# K235), muslstack (below); and libctest, below.
build/musl/bin/%: user/musl/tests/%.c $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror -o $@ $<
musl-hello: build/musl/bin/muslhello

# muslstack (PLAN.md K232): one source, three main stacks asked for in
# PT_GNU_STACK (-z stack-size): 8 MiB, none (256 KiB), and 128 MiB - more
# than the kernel allows, so that one is refused at load.
MUSL_STACK_FLAGS_muslstack     := -DSTACK_SIZE='(8ul << 20)' -Wl,-z,stack-size=8388608
MUSL_STACK_FLAGS_muslstack256  :=
MUSL_STACK_FLAGS_muslstackhuge := -DSTACK_SIZE='(128ul << 20)' -Wl,-z,stack-size=134217728
build/musl/bin/muslstack build/musl/bin/muslstack256 build/musl/bin/muslstackhuge: \
                         user/musl/tests/muslstack.c $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror $(MUSL_STACK_FLAGS_$(notdir $@)) -o $@ $<

# libc-test (musl's test suite) as one program, libctest: its source at a
# fixed commit, every file SHA-256 checked (tools/fetch_libc_test.sh), its
# tests linked together with renamed mains (tools/build_libc_test.sh).
LIBC_TEST_REV := $(shell sed -n 's/^REV="\(.*\)"$$/\1/p' tools/fetch_libc_test.sh)
LIBC_TEST_DIR := external/libc-test-$(LIBC_TEST_REV)
$(LIBC_TEST_DIR)/.fetched: user/musl/libc-test/SHA256SUMS tools/fetch_libc_test.sh
	tools/fetch_libc_test.sh
	@touch $@
build/musl/bin/libctest: $(LIBC_TEST_DIR)/.fetched tools/build_libc_test.sh \
                         user/musl/tests/libctest.c user/musl/libc-test/skip.txt \
                         user/musl/libc-test/expected-failures.txt \
                         $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@mkdir -p $(dir $@)
	@tools/build_libc_test.sh $(LIBC_TEST_DIR) build/musl/libc-test $@

# Lua 5.4.7, a real program built UNCHANGED (docs/MUSL.md section 8.3):
# the release tarball (tools/fetch_lua.sh, SHA-256 checked) unpacked into
# build/musl/lua and built by Lua's own Makefile, its "posix" settings,
# with the musl wrapper as the compiler. Shipped as /bin/lua on both
# ISOs; a KTEST runs a script with it.
LUA_VERSION := 5.4.7
LUA_TARBALL := external/lua-$(LUA_VERSION).tar.gz
LUA_DIR     := $(MUSL_DIR)/lua
$(LUA_TARBALL): tools/fetch_lua.sh
	tools/fetch_lua.sh
	@touch $@
$(LUA_DIR)/.unpacked: $(LUA_TARBALL)
	@echo "  LUA  unpack $(LUA_VERSION)"
	@mkdir -p $(LUA_DIR)
	@tar -xzf $(LUA_TARBALL) -C $(LUA_DIR) --strip-components=1
	@touch $@
$(MUSL_DIR)/bin/lua: $(LUA_DIR)/.unpacked $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (Lua $(LUA_VERSION), its own Makefile)"
	@mkdir -p $(dir $@)
	@rm -f $(LUA_DIR)/src/lua
	@$(MAKE) -s -C $(LUA_DIR)/src lua SYSCFLAGS="-DLUA_USE_POSIX" \
	    CC="$(abspath $(MUSL_CC))" > $(LUA_DIR)/build.log 2>&1 || \
	    { tail -30 $(LUA_DIR)/build.log; exit 1; }
	@cp $(LUA_DIR)/src/lua $@

# minigzip, zlib 1.3.1's own small gzip (docs/MUSL.md section 8): the
# release tarball (tools/fetch_zlib.sh, SHA-256 checked) unpacked into
# build/musl/zlib, configured by zlib's own configure (--static) and built
# by its own Makefile with the musl wrapper as the compiler - no file
# changed. Shipped as /bin/minigzip on both ISOs; a KTEST packs and
# unpacks with it and opens a file the build machine's gzip made.
ZLIB_VERSION := 1.3.1
ZLIB_TARBALL := external/zlib-$(ZLIB_VERSION).tar.gz
ZLIB_DIR     := $(MUSL_DIR)/zlib
$(ZLIB_TARBALL): tools/fetch_zlib.sh
	tools/fetch_zlib.sh
	@touch $@
$(ZLIB_DIR)/.unpacked: $(ZLIB_TARBALL)
	@echo "  ZLIB unpack $(ZLIB_VERSION)"
	@mkdir -p $(ZLIB_DIR)
	@tar -xzf $(ZLIB_TARBALL) -C $(ZLIB_DIR) --strip-components=1
	@touch $@
$(MUSL_DIR)/bin/minigzip: $(ZLIB_DIR)/.unpacked $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (zlib $(ZLIB_VERSION), its own configure and Makefile)"
	@mkdir -p $(dir $@)
	@rm -f $(ZLIB_DIR)/minigzip
	@cd $(ZLIB_DIR) && CC="$(abspath $(MUSL_CC))" CFLAGS="-O2" ./configure --static \
	    > build.log 2>&1 && $(MAKE) -s minigzip >> build.log 2>&1 || \
	    { tail -30 build.log; exit 1; }
	@cp $(ZLIB_DIR)/minigzip $@

# sqlite3, SQLite 3.55.0's own command-line shell (docs/MUSL.md section 8):
# the "autoconf" release tarball (tools/fetch_sqlite.sh, SHA-256 checked)
# unpacked into build/musl/sqlite, and its two files compiled as they are
# - shell.c and the amalgamation sqlite3.c - the way sqlite.org's "How To
# Compile SQLite" builds the shell, with the options its own configure
# turns on (FTS5, math functions; JSON is built in). No extension loading
# (Kovalen has no dynamic linker). Shipped as /bin/sqlite3 on both ISOs;
# a KTEST builds, reopens and checks a database in three processes.
SQLITE_VERSION := 3550000
SQLITE_TARBALL := external/sqlite-autoconf-$(SQLITE_VERSION).tar.gz
SQLITE_DIR     := $(MUSL_DIR)/sqlite
SQLITE_FLAGS   := -O2 -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 \
                  -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DQS=0
$(SQLITE_TARBALL): tools/fetch_sqlite.sh
	tools/fetch_sqlite.sh
	@touch $@
$(SQLITE_DIR)/.unpacked: $(SQLITE_TARBALL)
	@echo "  SQLITE unpack $(SQLITE_VERSION)"
	@mkdir -p $(SQLITE_DIR)
	@tar -xzf $(SQLITE_TARBALL) -C $(SQLITE_DIR) --strip-components=1
	@touch $@
$(MUSL_DIR)/bin/sqlite3: $(SQLITE_DIR)/.unpacked $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (SQLite $(SQLITE_VERSION): shell.c + sqlite3.c)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) $(SQLITE_FLAGS) -o $@ $(SQLITE_DIR)/shell.c $(SQLITE_DIR)/sqlite3.c -lm

# tcc, TinyCC: the C compiler Kovalen runs itself (docs/MUSL.md section 8).
# One fixed commit (tools/fetch_tcc.sh: commit id and SHA-256 checked),
# unpacked twice and built by TinyCC's own configure and Makefile, no file
# changed:
#   build/musl/tcc-host  for THIS machine, aimed at Kovalen's musl: it
#                        compiles TinyCC's runtime, libtcc1.a, which can't
#                        be made by the Kovalen tcc on this machine
#   build/musl/tcc       the Kovalen program, with the musl wrapper as CC,
#                        its paths where the app is installed
#                        (/InstalledApps/tcc). Its build runs one helper,
#                        c2str.exe, which must run HERE: it is compiled
#                        with this machine's gcc first, as a native build
#                        would. TinyCC's main() is renamed tcc_main in
#                        its object (objcopy), and user/musl/tcc/
#                        kovalen_tcc_start.c's main() calls it with
#                        -static first: Kovalen runs static programs only.
# Not a boot module but an app, tcc.kapp (apps/tcc/app.conf): the compiler
# needs musl's 218 headers and libc.a beside it, and an installed app's
# files are hash-checked as one (security/apps.c). The KTEST installs it,
# compiles, and runs what it compiled from an allowed place.
TCC_COMMIT   := 79ba990875c3c316f8cd06672896063e38f40887
TCC_TARBALL  := external/tinycc-$(TCC_COMMIT).tar
TCC_DIR      := $(MUSL_DIR)/tcc
TCC_HOST_DIR := $(MUSL_DIR)/tcc-host
TCC_APP      := /InstalledApps/tcc
TCC_KAPP_DIR := $(MUSL_DIR)/tcc-app
$(TCC_TARBALL): tools/fetch_tcc.sh
	tools/fetch_tcc.sh
	@touch $@
$(TCC_DIR)/.unpacked $(TCC_HOST_DIR)/.unpacked: $(TCC_TARBALL)
	@echo "  TCC  unpack $(TCC_COMMIT) in $(dir $@)"
	@mkdir -p $(dir $@)
	@tar -xf $(TCC_TARBALL) -C $(dir $@) --strip-components=1
	@touch $@
$(TCC_HOST_DIR)/libtcc1.a: $(TCC_HOST_DIR)/.unpacked $(MUSL_LIBC)
	@echo "  TCC  libtcc1.a (a tcc for this machine, aimed at musl)"
	@sysroot=$(abspath $(MUSL_SYSROOT)); cd $(TCC_HOST_DIR) && \
	    ./configure --config-musl --enable-static --sysincludepaths=$$sysroot/include:{B}/include \
	        --libpaths=$$sysroot/lib:{B} --crtprefix=$$sysroot/lib > build.log 2>&1 && \
	    $(MAKE) -s tcc libtcc1.a >> build.log 2>&1 || { tail -30 build.log; exit 1; }
$(MUSL_DIR)/bin/tcc: $(TCC_DIR)/.unpacked user/musl/tcc/kovalen_tcc_start.c $(MUSL_LIBC) \
                     $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (TinyCC, its own configure and Makefile)"
	@mkdir -p $(dir $@)
	@cd $(TCC_DIR) && ./configure --cc="$(abspath $(MUSL_CC))" --config-musl --enable-static \
	        --prefix=$(TCC_APP) --tccdir=$(TCC_APP)/lib/tcc \
	        --sysincludepaths=$(TCC_APP)/include:{B}/include --libpaths=$(TCC_APP)/lib:{B} \
	        --crtprefix=$(TCC_APP)/lib --extra-cflags=-O2 > build.log 2>&1 && \
	    gcc -DC2STR conftest.c -o c2str.exe && \
	    $(MAKE) -s tcc.o libtcc.a GITHASH=no >> build.log 2>&1 || { tail -30 build.log; exit 1; }
	@objcopy --redefine-sym main=tcc_main $(TCC_DIR)/tcc.o $(TCC_DIR)/tcc-main.o
	@$(MUSL_CC) -O2 -Wall -Wextra -Werror -c user/musl/tcc/kovalen_tcc_start.c \
	    -o $(TCC_DIR)/kovalen_tcc_start.o
	@$(MUSL_CC) -o $@ $(TCC_DIR)/kovalen_tcc_start.o $(TCC_DIR)/tcc-main.o $(TCC_DIR)/libtcc.a -lm
# The app's folder, laid out as configured above, then packed. Its
# licenses/ (PLAN.md K259): TinyCC's COPYING (LGPL 2.1), SOURCE.txt (the
# exact commit, and that it is built unchanged: apps/tcc/SOURCE.txt.in
# with the commit and SHA-256 of tools/fetch_tcc.sh filled in) and musl's
# COPYRIGHT, for the libc.a, headers and crt files the app carries.
TCC_EMPTY_LIBS := libm.a libpthread.a librt.a libdl.a libutil.a libxnet.a libresolv.a libcrypt.a
TCC_SHA256     := $(shell sed -n 's/^SHA256="\(.*\)"$$/\1/p' tools/fetch_tcc.sh)
build/kapps/tcc.kapp: $(MUSL_DIR)/bin/tcc $(TCC_HOST_DIR)/libtcc1.a $(MUSL_LIBC) apps/tcc/app.conf \
                      apps/tcc/SOURCE.txt.in tools/fetch_tcc.sh tools/make_kapp.py
	@echo "  KAPP $@"
	@[ ! -d $(TCC_KAPP_DIR) ] || find $(TCC_KAPP_DIR) -delete
	@mkdir -p $(TCC_KAPP_DIR)/lib/tcc/include $(TCC_KAPP_DIR)/licenses $(dir $@)
	@cp apps/tcc/app.conf $(TCC_KAPP_DIR)/
	@test "$(TCC_SHA256)" != "" && grep -q '^COMMIT="$(TCC_COMMIT)"' tools/fetch_tcc.sh || \
	    { echo "musl.mk: TCC_COMMIT is not tools/fetch_tcc.sh's COMMIT"; exit 1; }
	@cp $(TCC_DIR)/COPYING $(TCC_KAPP_DIR)/licenses/COPYING.txt
	@cp $(MUSL_SRC)/COPYRIGHT $(TCC_KAPP_DIR)/licenses/musl-COPYRIGHT.txt
	@sed -e 's/@TCC_COMMIT@/$(TCC_COMMIT)/' -e 's/@TCC_SHA256@/$(TCC_SHA256)/' \
	    -e 's/@MUSL_VERSION@/$(MUSL_VERSION)/' apps/tcc/SOURCE.txt.in \
	    > $(TCC_KAPP_DIR)/licenses/SOURCE.txt
	@strip --strip-debug -o $(TCC_KAPP_DIR)/tcc $(MUSL_DIR)/bin/tcc
	@cp -R $(MUSL_SYSROOT)/include $(TCC_KAPP_DIR)/include
	@# libc.a and the start files without debug data, and without gcc's
	@# .note.gnu.property (CET hints): tcc does not merge those notes but
	@# strings every object's together, a 2 KB note block in which the
	@# loader (proc/elf.c, ELF_NOTE_MAX) no longer looks for the Kovalen
	@# mark that crt1.o's .note.kovalen puts first.
	@strip --strip-debug --remove-section=.note.gnu.property \
	    -o $(TCC_KAPP_DIR)/lib/libc.a $(MUSL_SYSROOT)/lib/libc.a
	@for o in crt1.o crti.o crtn.o; do \
	    objcopy --remove-section=.note.gnu.property $(MUSL_SYSROOT)/lib/$$o \
	        $(TCC_KAPP_DIR)/lib/$$o || exit 1; done
	@cp $(addprefix $(MUSL_SYSROOT)/lib/,$(TCC_EMPTY_LIBS)) $(TCC_KAPP_DIR)/lib/
	@cp $(TCC_DIR)/include/*.h $(TCC_KAPP_DIR)/lib/tcc/include/
	@cp $(TCC_HOST_DIR)/libtcc1.a $(TCC_KAPP_DIR)/lib/tcc/
	@chmod -R u+rwX,go+rX,go-w $(TCC_KAPP_DIR)
	@python3 tools/make_kapp.py $(TCC_KAPP_DIR) $@
.PHONY: tcc-kapp
tcc-kapp: build/kapps/tcc.kapp
test-plain test-iommu test-one: build/kapps/tcc.kapp

# On the test ISO (GNUmakefile: MUSL_PROGRAMS; lua, muslbench, minigzip,
# sqlite3 and avtest on kovalen.iso too, the rest test-only), stripped and
# hashed like every program: build/user/bin/ is where the shipping rules
# take programs from.
$(addprefix build/user/bin/,$(MUSL_PROGRAMS)): build/user/bin/%: $(MUSL_DIR)/bin/%
	@mkdir -p $(dir $@)
	@cp $< $@

# FFmpeg's libraries and dav1d, and avtest (docs/MUSL.md section 8.5).
include user/musl/ffmpeg.mk
