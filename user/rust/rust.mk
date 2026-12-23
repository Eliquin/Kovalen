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
#   make rust          build every Rust program (wordcraft-cli: wordcraft.mk)
# =============================================================================
RUST_DIR      := build/rust
RUST_TOOLS    := tools/kovalen-rustc tools/kovalen-cargo tools/kovalen-rust-env.sh \
                 tools/rust_check_program.sh
RUST_DEPS     := $(RUST_TOOLS) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/rust/rust.mk
RUST_CRATE_PROGRAMS  := $(patsubst user/rust/%/Cargo.toml,%,$(wildcard user/rust/*/Cargo.toml))
RUST_SINGLE_PROGRAMS := $(filter-out $(RUST_CRATE_PROGRAMS),\
                          $(patsubst user/rust/%/main.rs,%,$(wildcard user/rust/*/main.rs)))

# Programs built from fetched sources, each by a file of its own here:
# wordcraft-cli (wordcraft.mk, Rust step 3; on an image of its own,
# WORDCRAFT_PROGRAMS in the GNUmakefile).
RUST_FETCHED_PROGRAMS := wordcraft-cli

# The GNUmakefile names the programs (RUST_PROGRAMS and WORDCRAFT_PROGRAMS,
# which it needs before this file is read); the folders and the fetched
# list must say the same.
ifneq ($(sort $(RUST_PROGRAMS) $(WORDCRAFT_PROGRAMS)),$(sort $(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS) $(RUST_FETCHED_PROGRAMS)))
$(error rust.mk: RUST_PROGRAMS and WORDCRAFT_PROGRAMS ($(RUST_PROGRAMS) $(WORDCRAFT_PROGRAMS)) and the folders of user/rust ($(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)) with $(RUST_FETCHED_PROGRAMS) differ)
endif

.PHONY: rust
rust: $(addprefix $(RUST_DIR)/bin/,$(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS) $(RUST_FETCHED_PROGRAMS))

# One file: rustc alone, edition 2021, optimised, warnings are errors.
$(addprefix $(RUST_DIR)/bin/,$(RUST_SINGLE_PROGRAMS)): $(RUST_DIR)/bin/%: user/rust/%/main.rs $(RUST_DEPS)
	@echo "  RUSTC $@"
	@mkdir -p $(dir $@)
	+@tools/kovalen-rustc --edition 2021 -C opt-level=2 -g -D warnings --crate-name $* \
	    -o $@.new $<
	@tools/rust_check_program.sh $@.new $(MUSL_LIBC)
	@mv -f $@.new $@

# A crate: cargo, with its own Cargo.lock (--locked: a build never changes
# it; --offline: nothing is fetched here, these crates have no
# dependencies). Every file of the crate but its target/ is a dependency.
define rust_crate
$(RUST_DIR)/bin/$(1): $(shell find user/rust/$(1) -path user/rust/$(1)/target -prune -o -type f -print) \
                      $(RUST_DEPS)
	@echo "  CARGO $$@"
	@mkdir -p $$(dir $$@)
	+@tools/kovalen-cargo build --quiet --release --locked --offline \
	    --manifest-path user/rust/$(1)/Cargo.toml --target-dir $(abspath $(RUST_DIR))/cargo
	@cp $(RUST_DIR)/cargo/x86_64-unknown-linux-musl/release/$(1) $$@.new
	@tools/rust_check_program.sh $$@.new $(MUSL_LIBC)
	@mv -f $$@.new $$@
endef
$(foreach p,$(RUST_CRATE_PROGRAMS),$(eval $(call rust_crate,$(p))))

include user/rust/wordcraft.mk

# Into build/user/bin/, where the shipping rules take programs from.
$(addprefix build/user/bin/,$(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS) $(RUST_FETCHED_PROGRAMS)): build/user/bin/%: $(RUST_DIR)/bin/%
	@mkdir -p $(dir $@)
	@cp $< $@

# The check refuses what it must (docs/RUST.md section 3.3): a program
# whose own code makes a raw system call (named in the refusal), and the
# same program built for Linux by plain rustc (no Kovalen mark). Part of
# `make test`, which needs Rust anyway (the test images do).
.PHONY: rust-check-test
rust-check-test: tests/rust/raw_syscall.rs $(RUST_DEPS)
	@mkdir -p $(RUST_DIR)/check
	+@tools/kovalen-rustc --edition 2021 -O -o $(RUST_DIR)/check/raw_syscall $<
	@if tools/rust_check_program.sh $(RUST_DIR)/check/raw_syscall $(MUSL_LIBC) \
	        2> $(RUST_DIR)/check/raw_syscall.err; then \
	    echo "rust-check-test: a raw system call was NOT refused"; exit 1; fi
	@grep -q '_syscall4main' $(RUST_DIR)/check/raw_syscall.err || \
	    { cat $(RUST_DIR)/check/raw_syscall.err; echo "rust-check-test: the refusal did not name main"; exit 1; }
	+@rustc --edition 2021 -O --target x86_64-unknown-linux-musl -o $(RUST_DIR)/check/linux_hello \
	    user/rust/rusthello/src/main.rs
	@if tools/rust_check_program.sh $(RUST_DIR)/check/linux_hello $(MUSL_LIBC) \
	        2> $(RUST_DIR)/check/linux_hello.err; then \
	    echo "rust-check-test: a program built for Linux was NOT refused"; exit 1; fi
	@grep -q 'no Kovalen note' $(RUST_DIR)/check/linux_hello.err || \
	    { cat $(RUST_DIR)/check/linux_hello.err; echo "rust-check-test: wrong refusal"; exit 1; }
	@echo "==> rust check: a raw system call and a Linux program are refused"
