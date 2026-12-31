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
# -fstack-protector-strong (audit 14, R4-M2): stated, not left to the build
# machine's gcc default. musl's own Makefile builds its start code
# (__libc_start_main, __init_tls, __stack_chk_fail, ...) without it, and
# crt_arch.h gives the main thread a temporary thread pointer until
# __init_tls, so the canary at %fs:0x28 can be read from the first call.
MUSL_CFLAGS   := -O2 -g -fstack-protector-strong -idirafter $(abspath src)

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
# settings, safe saving, program_log), and the transfer client and batch
# library (user/transfer client.c, batch.c and fileops' path.c and
# free_name.c under it: TR4, an app's copies through transferk) -
# compiled a second time, with the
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
                                          user/look/*.c user/kui/*.c)) user/kui/run/kovalen.c \
                        user/transfer/client.c user/transfer/batch.c user/fileops/path.c \
                        user/fileops/free_name.c \
                        $(addprefix user/lib/,audio.c clipboard.c util.c settings.c \
                                              settings_format.c system_prefs.c safesave.c sockets.c golden.c \
                                              dns_client.c)
# From the kernel's own library, shared with native programs: the DNS
# message code under dns_client.c, SHA-256 (fetch --sha256), and the
# calendar and formatting system_prefs.c needs (kui's system look: K481).
KOVALEN_MUSL_SRCLIB  := $(addprefix src/lib/,dns.c sha256.c time.c format.c)
KOVALEN_MUSL_OBJECTS := $(patsubst user/%.c,$(KOVALEN_MUSL_DIR)/%.o,$(KOVALEN_MUSL_SOURCES)) \
                        $(patsubst src/lib/%.c,$(KOVALEN_MUSL_DIR)/srclib/%.o,$(KOVALEN_MUSL_SRCLIB))
.PHONY: kovalen-musl
kovalen-musl: $(KOVALEN_MUSL_LIB)
# -MD, not -MMD (K529): KOVALEN_MUSL_CFLAGS finds Kovalen's own headers
# (kui/kui.h, gfx/gfx.h, ...) through -idirafter, which makes them system
# headers to gcc, and -MMD leaves system headers out of the .d file. With
# -MMD a header change rebuilt nothing in the bridge, so kui-lua and every
# .kapp were linked from objects built against the old header (a wrong
# picture, or a crash when a struct's layout had moved). -MD lists every
# header, musl's included (those change only with libc.a, which every
# object already depends on).
$(KOVALEN_MUSL_DIR)/%.o: user/%.c $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/musl/musl.mk
	@echo "  MUSLCC $< (bridge)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror -MD -MP $(KOVALEN_MUSL_CFLAGS) -c $< -o $@
$(KOVALEN_MUSL_DIR)/srclib/%.o: src/lib/%.c $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/musl/musl.mk
	@echo "  MUSLCC $< (bridge)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror -MD -MP $(KOVALEN_MUSL_CFLAGS) -c $< -o $@
# The library is made only when kui's core lists its headers: the guard
# against K529 coming back (a flag or a search path changed so that the
# .d files lose Kovalen's headers again).
$(KOVALEN_MUSL_LIB): $(KOVALEN_MUSL_OBJECTS)
	@grep -q '$(abspath user/kui/kui.h)\|user/kui/kui.h' $(KOVALEN_MUSL_DIR)/kui/core.d || \
	    { echo "musl.mk: $(KOVALEN_MUSL_DIR)/kui/core.d doesn't list kui/kui.h:" \
	           "the bridge would not be rebuilt when a header changes (K529)"; exit 1; }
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
# K235), muslnet (name lookups: localhost, the hosts file), musltls (TLS
# too big for musl's built-in block: audit 14), muslstack (below); and
# libctest, below.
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

# Lua's library: the same build makes liblua.a beside the lua program.
$(LUA_DIR)/src/liblua.a: $(MUSL_DIR)/bin/lua

# kui-lua, the runner of apps written in Lua (TK6; user/musl/kuilua,
# docs/APPS-SDK.md "Apps in Lua"): Kovalen UI through the bridge, with
# Lua's library. Shipped as /bin/kui-lua (a developer runs a script with
# it); every Lua app's .kapp carries a copy as its own program
# (tools/make_kapp.py --runner).
$(MUSL_DIR)/bin/kui-lua: $(wildcard user/musl/kuilua/*.c user/musl/kuilua/*.h) \
                         $(LUA_DIR)/src/liblua.a $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (with the bridge and Lua $(LUA_VERSION))"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -Wl,--strip-debug -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -idirafter $(abspath $(LUA_DIR)/src) \
	    -o $@ user/musl/kuilua/main.c user/musl/kuilua/binding.c \
	    $(abspath $(LUA_DIR)/src/liblua.a) $(KOVALEN_MUSL_LIBS)

# KCalculator (user/musl/kcalc, docs/KCALCULATOR.md): the scientific
# calculator beside the Calculator, through the bridge, with LibBF
# (Fabrice Bellard, MIT) for its numbers. LibBF's release tarball is
# fetched by tools/fetch_libbf.sh (SHA-256 checked, never committed) and
# unpacked into build/musl/libbf with our fixes (tools/libbf/*.patch: two
# memory leaks our fuzzer found, offered upstream; PLAN.md K940). libbf.c
# and cutils.c are built without -Werror (third-party code: its own
# warnings are its own), everything of ours with it. The Basic view is
# the Calculator's own engine, compiled from user/programs/calc. Linked
# without debug sections (--strip-debug): boot files stay in RAM, and the
# debug sections took 3.3 MB of the program's 4.7; its symbols stay, for
# crash reports.
LIBBF_VERSION := 2025-06-03
LIBBF_TARBALL := external/libbf-$(LIBBF_VERSION).tar.gz
LIBBF_DIR     := $(MUSL_DIR)/libbf
$(LIBBF_TARBALL): tools/fetch_libbf.sh
	tools/fetch_libbf.sh
	@touch $@
LIBBF_PATCHES := $(sort $(wildcard tools/libbf/*.patch))
$(LIBBF_DIR)/.unpacked: $(LIBBF_TARBALL) $(LIBBF_PATCHES)
	@echo "  LIBBF unpack $(LIBBF_VERSION), with $(words $(LIBBF_PATCHES)) fix(es) of ours"
	@mkdir -p $(LIBBF_DIR)
	@tar -xzf $(LIBBF_TARBALL) -C $(LIBBF_DIR) --strip-components=1
	@for f in $(LIBBF_PATCHES); do patch -s -p1 -d $(LIBBF_DIR) < $$f || exit 1; done
	@touch $@
$(LIBBF_DIR)/%.o: $(LIBBF_DIR)/.unpacked $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $(LIBBF_DIR)/$*.c (LibBF $(LIBBF_VERSION))"
	@$(MUSL_CC) -O2 -std=gnu11 -w -c $(LIBBF_DIR)/$*.c -o $@
KCALC_SOURCES := $(filter-out user/musl/kcalc/kcalc_font.c,$(wildcard user/musl/kcalc/*.c)) \
                 user/programs/calc/engine.c user/programs/calc/number.c \
                 user/programs/calc/display_font.c
$(MUSL_DIR)/kcalc/kcalc_font.o: user/musl/kcalc/kcalc_font.c user/musl/kcalc/kcalc_font.h \
                                $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $< (KCalculator's fonts)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O1 -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -c $< -o $@
$(MUSL_DIR)/bin/kcalc: $(KCALC_SOURCES) $(wildcard user/musl/kcalc/*.h user/programs/calc/*.h) \
                       $(MUSL_DIR)/kcalc/kcalc_font.o $(LIBBF_DIR)/libbf.o $(LIBBF_DIR)/cutils.o \
                       $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (with the bridge and LibBF $(LIBBF_VERSION))"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -Wl,--strip-debug -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -idirafter $(abspath $(LIBBF_DIR)) \
	    -o $@ $(KCALC_SOURCES) $(MUSL_DIR)/kcalc/kcalc_font.o \
	    $(LIBBF_DIR)/libbf.o $(LIBBF_DIR)/cutils.o $(KOVALEN_MUSL_LIBS)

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

# tcc, TinyCC, the C compiler that runs on Kovalen, is an app of
# Kovalen-apps (tcc/ there: built with this SDK's musl). The KTEST
# tcc_installed_as_an_app_compiles_c_on_kovalen runs when its tcc.kapp is
# put on the test disk (TEST_KAPPS), as Kovalen-apps' `make test-tcc` does.

# On the test ISO (GNUmakefile: MUSL_PROGRAMS; lua, muslbench, minigzip,
# sqlite3 and avtest on kovalen.iso too, the rest test-only), stripped and
# hashed like every program: build/user/bin/ is where the shipping rules
# take programs from.
$(addprefix build/user/bin/,$(MUSL_PROGRAMS)): build/user/bin/%: $(MUSL_DIR)/bin/%
	@mkdir -p $(dir $@)
	@cp $< $@

# FFmpeg's libraries and dav1d, and avtest (docs/MUSL.md section 8.5).
include user/musl/ffmpeg.mk

# Mbed TLS, kv_tls, fetch and the root certificates (docs/TLS.md).
include user/musl/mbedtls.mk
