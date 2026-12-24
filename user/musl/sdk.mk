# =============================================================================
# sdk.mk - what an app built OUTSIDE this repository needs from Kovalen
# (docs/APPS-SDK.md), included by the GNUmakefile after ffmpeg.mk.
#
#   make app-sdk      builds Kovalen's musl (headers, libc.a, the
#                     kovalen-musl-gcc wrapper), the bridge
#                     (libkovalen-musl.a: windows, drawing, sound,
#                     settings) and FFmpeg's static libraries, then writes
#                     build/app-sdk.mk
#
# build/app-sdk.mk is a makefile of variables, every path absolute, that an
# app repository includes (Kovalen-apps: its GNUmakefile runs
# `make -C KOVALEN app-sdk` first). Nothing in it depends on where the app
# repository is. An app links statically against what it names, and goes
# out as one .kapp (tools/make_kapp.py, also named there), installed with
# `install FILE.kapp`: no new Kovalen image for a change to an app alone.
#
# The variables:
#   KOVALEN_ROOT          this checkout
#   KOVALEN_COMMIT        its commit (what an app's licence note names)
#   KOVALEN_MUSL_CC       the compiler (Kovalen's musl, static, the mark)
#   KOVALEN_MUSL_CFLAGS   for a program using the bridge's headers
#   KOVALEN_MUSL_LIBS     the bridge, to link last
#   KOVALEN_MUSL_DEPS     files whose change means relink (for rules)
#   KOVALEN_MUSL_SYSROOT  musl's include/ and lib/ (an app that ships them:
#                         Kovalen-apps' tcc)
#   KOVALEN_MAKE_KAPP     python3 tools/make_kapp.py: FOLDER OUT.kapp
#   KOVALEN_KUI_LUA       the Lua runner (kui-lua) an app written in Lua
#                         carries as its program (TK6): pack one with
#                         $(KOVALEN_MAKE_KAPP) FOLDER OUT.kapp --runner
#                         $(KOVALEN_KUI_LUA) --notices $(KOVALEN_KUI_LUA_NOTICES)
#   KOVALEN_KUI_LUA_NOTICES  the runner's licence notices (Lua's, musl's)
#   KOVALEN_RUSTC, KOVALEN_CARGO  rustc and cargo for Kovalen programs
#                         (docs/RUST.md): Rust's stock
#                         x86_64-unknown-linux-musl std on Kovalen's musl;
#                         they need rustup's tool chain only when used
#   KOVALEN_RUST_CHECK    tools/rust_check_program.sh PROGRAM LIBC.A [BRIDGE.A]
#   KOVALEN_RUST_NOTICES  tools/rust_notices.sh: OUT gets the notices a
#                         package with a Rust program carries
#   KOVALEN_RUST_LICENCES tools/rust_licence_check.py: every crate a Rust
#                         program links, its licence checked, the list and
#                         the crates' licence texts for the package
#   KOVALEN_MUSL_LIBC     musl's libc.a (the check's LIBC.A)
#   KOVALEN_MUSL_BRIDGE_LIB  the bridge, libkovalen-musl.a (the check's
#                         BRIDGE.A for a program with windows)
#   KOVALEN_MUSL_BRIDGE   its folder: the kovalen-window crate links it
#                         from there (its build.rs reads this variable)
#   KOVALEN_RUST_CRATES   the patched winit, softbuffer, raw-window-handle
#                         (build/rust/crates; `make rust-sdk` makes them)
#   KOVALEN_RUST_WINDOW_CRATE  the kovalen-window crate (user/rust/lib)
#   MUSL_VERSION, MUSL_COPYRIGHT          musl and its licence file
#   FFMPEG_VERSION, FFMPEG_SHA256, FFMPEG_CFLAGS, FFMPEG_LIBS,
#   FFMPEG_LICENSE (LICENSE.md), FFMPEG_LGPL (COPYING.LGPLv2.1)
#   DAV1D_VERSION, DAV1D_SHA256, DAV1D_COPYING
#   KV_TLS_LIBS           TLS (kv_tls.h, docs/TLS.md): libkvtls.a (kv_tls
#                         and Mbed TLS) and the bridge, to link last
#   KV_TLS_DEPS           files whose change means relink
#   MBEDTLS_VERSION, MBEDTLS_LICENSE      Mbed TLS and its licence file
#                         (an app that links it carries the notice)
# =============================================================================
APP_SDK := build/app-sdk.mk
FFMPEG_SHA256_PIN := $(shell sed -n 's/^SHA256="\(.*\)"$$/\1/p' tools/fetch_ffmpeg.sh)
DAV1D_SHA256_PIN  := $(shell sed -n 's/^SHA256="\(.*\)"$$/\1/p' tools/fetch_dav1d.sh)

.PHONY: app-sdk
app-sdk: $(APP_SDK)
$(APP_SDK): $(FFMPEG_STAMP) $(KOVALEN_MUSL_LIB) $(KV_TLS_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) \
            build/kapps/kui-lua build/kapps/kui-lua-notices.made \
            tools/make_kapp.py tools/fetch_ffmpeg.sh tools/fetch_dav1d.sh user/musl/sdk.mk FORCE
	@root=$(abspath .); commit=$$(git -C $$root rev-parse HEAD 2>/dev/null || echo unknown); \
	if ! git -C $$root diff --quiet HEAD -- 2>/dev/null; then commit="$$commit (with local changes)"; fi; \
	{ \
	echo "# Made by Kovalen's 'make app-sdk' (user/musl/sdk.mk): do not edit."; \
	echo "KOVALEN_ROOT := $$root"; \
	echo "KOVALEN_COMMIT := $$commit"; \
	echo "KOVALEN_MUSL_CC := $$root/$(MUSL_CC)"; \
	echo "KOVALEN_MUSL_CFLAGS := $(KOVALEN_MUSL_CFLAGS)"; \
	echo "KOVALEN_MUSL_LIBS := $(KOVALEN_MUSL_LIBS)"; \
	echo "KOVALEN_MUSL_DEPS := $(abspath $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS))"; \
	echo "KOVALEN_MAKE_KAPP := python3 $$root/tools/make_kapp.py"; \
	echo "KOVALEN_KUI_LUA := $$root/build/kapps/kui-lua"; \
	echo "KOVALEN_KUI_LUA_NOTICES := $$root/build/kapps/kui-lua-notices"; \
	echo "KOVALEN_MUSL_SYSROOT := $(abspath $(MUSL_SYSROOT))"; \
	echo "KOVALEN_RUSTC := $$root/tools/kovalen-rustc"; \
	echo "KOVALEN_CARGO := $$root/tools/kovalen-cargo"; \
	echo "KOVALEN_RUST_CHECK := $$root/tools/rust_check_program.sh"; \
	echo "KOVALEN_RUST_NOTICES := $$root/tools/rust_notices.sh"; \
	echo "KOVALEN_RUST_LICENCES := python3 -I $$root/tools/rust_licence_check.py"; \
	echo "KOVALEN_MUSL_LIBC := $(abspath $(MUSL_LIBC))"; \
	echo "KOVALEN_MUSL_BRIDGE_LIB := $(abspath $(KOVALEN_MUSL_LIB))"; \
	echo "KOVALEN_MUSL_BRIDGE := $(abspath $(KOVALEN_MUSL_DIR))"; \
	echo "KOVALEN_RUST_CRATES := $$root/$(RUST_DIR)/crates"; \
	echo "KOVALEN_RUST_WINDOW_CRATE := $$root/user/rust/lib/kovalen-window"; \
	echo "MUSL_VERSION := $(MUSL_VERSION)"; \
	echo "KV_TLS_LIBS := $(KV_TLS_LIBS)"; \
	echo "KV_TLS_DEPS := $(abspath $(KV_TLS_LIB) $(KOVALEN_MUSL_LIB) $(MUSL_LIBC))"; \
	echo "MBEDTLS_VERSION := $(MBEDTLS_VERSION)"; \
	echo "MBEDTLS_LICENSE := $(abspath $(MBEDTLS_SRC))/LICENSE"; \
	echo "MUSL_COPYRIGHT := $(abspath $(MUSL_SRC))/COPYRIGHT"; \
	echo "FFMPEG_VERSION := $(FFMPEG_VERSION)"; \
	echo "FFMPEG_SHA256 := $(FFMPEG_SHA256_PIN)"; \
	echo "FFMPEG_CFLAGS := -I$(abspath $(AV_DIR))/include"; \
	echo "FFMPEG_LIBS := $(foreach l,$(AV_LIB_NAMES),$(abspath $(AV_DIR))/lib/lib$(l).a) -lm -lpthread"; \
	echo "FFMPEG_DEPS := $(abspath $(FFMPEG_STAMP))"; \
	echo "FFMPEG_LICENSE := $(abspath $(FFMPEG_SRC))/LICENSE.md"; \
	echo "FFMPEG_LGPL := $(abspath $(FFMPEG_SRC))/COPYING.LGPLv2.1"; \
	echo "DAV1D_VERSION := $(DAV1D_VERSION)"; \
	echo "DAV1D_SHA256 := $(DAV1D_SHA256_PIN)"; \
	echo "DAV1D_COPYING := $(abspath $(DAV1D_SRC))/COPYING"; \
	} > $@.new
	@cmp -s $@.new $@ && rm -f $@.new || { mv $@.new $@; echo "  GEN  $@ (the app SDK)"; }
