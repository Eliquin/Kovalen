# =============================================================================
# rust.mk - Rust programs for Kovalen (docs/RUST.md, Rust step 1), included
# by the GNUmakefile after musl.mk.
#
# Rust's stock x86_64-unknown-linux-musl standard library, from the PC's
# rustup, linked against KOVALEN'S musl (tools/kovalen-rustc and
# tools/kovalen-cargo; the flags and why: tools/kovalen-rust-env.sh). A
# program is a folder of user/rust/:
#
#   user/rust/NAME/Cargo.toml    built by cargo (tools/kovalen-cargo build
#                                --release --locked --offline): a crate
#   user/rust/NAME/main.rs       built by rustc alone (tools/kovalen-rustc)
#
# into build/rust/bin/NAME (with its debugging information; the ISO rules
# strip it as every program), then checked by tools/rust_check_program.sh:
# the Kovalen mark is there, nothing outside Kovalen's musl executes a
# system call itself, no segment is writable and executable. The programs
# are test programs (RUST_PROGRAMS in the GNUmakefile): they go on the
# test images only, so `make` and `make release` never need Rust; the test
# image (and so `make test`) does, and says so clearly when it is missing.
#
# A crate may use Kovalen's windows (docs/RUST.md section 8): the
# kovalen-window crate (user/rust/lib/), and winit, softbuffer and
# raw-window-handle with Kovalen's back ends (user/rust/patches/, applied
# by tools/fetch_rust_crates.sh into build/rust/crates/). Such a crate
# links Kovalen's C window library from the musl bridge
# (libkovalen-musl.a), so every crate is built after it, and the check is
# told that its functions are Kovalen's own.
#
#   make rust          build every Rust program
# =============================================================================
RUST_DIR      := build/rust
RUST_TOOLS    := tools/kovalen-rustc tools/kovalen-cargo tools/kovalen-rust-env.sh \
                 tools/rust_check_program.sh
RUST_DEPS     := $(RUST_TOOLS) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/rust/rust.mk
# The patched crates: fetched (SHA-256 checked), unpacked and patched again
# whenever the script or a patch changes.
RUST_PATCHED     := $(RUST_DIR)/crates/.patched
RUST_PATCH_FILES := $(shell find user/rust/patches -type f)
# A crate folder deleted by hand while the stamp stayed: fetch again.
RUST_PATCHED_CRATES := $(patsubst user/rust/patches/%.patch,%,$(wildcard user/rust/patches/*.patch))
ifneq ($(words $(wildcard $(patsubst %,$(RUST_DIR)/crates/%/Cargo.toml,$(RUST_PATCHED_CRATES)))),$(words $(RUST_PATCHED_CRATES)))
RUST_PATCHED_FORCE := FORCE
endif
RUST_LIB_FILES   := $(shell find user/rust/lib -path '*/target' -prune -o -type f -print)
RUST_CRATE_PROGRAMS  := $(patsubst user/rust/%/Cargo.toml,%,$(wildcard user/rust/*/Cargo.toml))
RUST_SINGLE_PROGRAMS := $(filter-out $(RUST_CRATE_PROGRAMS),\
                          $(patsubst user/rust/%/main.rs,%,$(wildcard user/rust/*/main.rs)))

# The GNUmakefile names the programs (RUST_PROGRAMS, which it needs
# before this file is read); the folders must say the same.
ifneq ($(sort $(RUST_PROGRAMS)),$(sort $(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)))
$(error rust.mk: RUST_PROGRAMS ($(RUST_PROGRAMS)) and the folders of user/rust ($(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)) differ)
endif

.PHONY: rust
rust: $(addprefix $(RUST_DIR)/bin/,$(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS))

# One file: rustc alone, edition 2021, optimised, warnings are errors.
$(addprefix $(RUST_DIR)/bin/,$(RUST_SINGLE_PROGRAMS)): $(RUST_DIR)/bin/%: user/rust/%/main.rs $(RUST_DEPS)
	@echo "  RUSTC $@"
	@mkdir -p $(dir $@)
	+@tools/kovalen-rustc --edition 2021 -C opt-level=2 -g -D warnings --crate-name $* \
	    -o $@.new $<
	@tools/rust_check_program.sh $@.new $(MUSL_LIBC)
	@mv -f $@.new $@

$(RUST_PATCHED): tools/fetch_rust_crates.sh $(RUST_PATCH_FILES) $(RUST_PATCHED_FORCE)
	@echo "  FETCH Rust crates (winit, softbuffer, raw-window-handle)"
	@tools/fetch_rust_crates.sh
	@touch $@

# A crate: cargo, with its own Cargo.lock (--locked: a build never changes
# it, and every crate it names is pinned there by SHA-256). `cargo fetch`
# gets the crates.io dependencies first (nothing when cargo's cache has
# them); the build itself is --offline. Every file of the crate but its
# target/ is a dependency.
define rust_crate
$(RUST_DIR)/bin/$(1): $(shell find user/rust/$(1) -path user/rust/$(1)/target -prune -o -type f -print) \
                      $(RUST_DEPS) $(RUST_LIB_FILES) $(RUST_PATCHED) $(KOVALEN_MUSL_LIB)
	@echo "  CARGO $$@"
	@mkdir -p $$(dir $$@)
	+@tools/kovalen-cargo fetch --quiet --locked --manifest-path user/rust/$(1)/Cargo.toml
	+@KOVALEN_MUSL_BRIDGE=$(abspath $(KOVALEN_MUSL_DIR)) tools/kovalen-cargo build --quiet \
	    --release --locked --offline \
	    --manifest-path user/rust/$(1)/Cargo.toml --target-dir $(abspath $(RUST_DIR))/cargo
	@cp $(RUST_DIR)/cargo/x86_64-unknown-linux-musl/release/$(1) $$@.new
	@tools/rust_check_program.sh $$@.new $(MUSL_LIBC) $(KOVALEN_MUSL_LIB)
	@mv -f $$@.new $$@
endef
$(foreach p,$(RUST_CRATE_PROGRAMS),$(eval $(call rust_crate,$(p))))

# Into build/user/bin/, where the shipping rules take programs from.
$(addprefix build/user/bin/,$(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)): build/user/bin/%: $(RUST_DIR)/bin/%
	@mkdir -p $(dir $@)
	@cp $< $@

# The check refuses what it must (docs/RUST.md section 3.3): a program
# whose own code makes a raw system call (named in the refusal), the same
# under the name of a window library helper with that library given, and the
# same program built for Linux by plain rustc (no Kovalen mark). Part of
# `make test`, which needs Rust anyway (the test images do).
.PHONY: rust-check-test
rust-check-test: tests/rust/raw_syscall.rs tests/rust/raw_syscall_named.rs $(RUST_DEPS) $(KOVALEN_MUSL_LIB)
	@mkdir -p $(RUST_DIR)/check
	+@tools/kovalen-rustc --edition 2021 -O -o $(RUST_DIR)/check/raw_syscall $<
	@if tools/rust_check_program.sh $(RUST_DIR)/check/raw_syscall $(MUSL_LIBC) \
	        2> $(RUST_DIR)/check/raw_syscall.err; then \
	    echo "rust-check-test: a raw system call was NOT refused"; exit 1; fi
	@grep -q '_syscall4main' $(RUST_DIR)/check/raw_syscall.err || \
	    { cat $(RUST_DIR)/check/raw_syscall.err; echo "rust-check-test: the refusal did not name main"; exit 1; }
	+@tools/kovalen-rustc --edition 2021 -O -o $(RUST_DIR)/check/raw_syscall_named tests/rust/raw_syscall_named.rs
	@if tools/rust_check_program.sh $(RUST_DIR)/check/raw_syscall_named $(MUSL_LIBC) $(KOVALEN_MUSL_LIB) \
	        2> $(RUST_DIR)/check/raw_syscall_named.err; then \
	    echo "rust-check-test: a raw system call under a library helper's name was NOT refused"; exit 1; fi
	@grep -q '^    await_answer$$' $(RUST_DIR)/check/raw_syscall_named.err || \
	    { cat $(RUST_DIR)/check/raw_syscall_named.err; echo "rust-check-test: the refusal did not name await_answer"; exit 1; }
	+@rustc --edition 2021 -O --target x86_64-unknown-linux-musl -o $(RUST_DIR)/check/linux_hello \
	    user/rust/rusthello/src/main.rs
	@if tools/rust_check_program.sh $(RUST_DIR)/check/linux_hello $(MUSL_LIBC) \
	        2> $(RUST_DIR)/check/linux_hello.err; then \
	    echo "rust-check-test: a program built for Linux was NOT refused"; exit 1; fi
	@grep -q 'no Kovalen note' $(RUST_DIR)/check/linux_hello.err || \
	    { cat $(RUST_DIR)/check/linux_hello.err; echo "rust-check-test: wrong refusal"; exit 1; }
	@echo "==> rust check: raw system calls (also under a library's name) and a Linux program are refused"
