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
#   make rust          build every Rust program
# =============================================================================
RUST_DIR      := build/rust
RUST_TOOLS    := tools/kovalen-rustc tools/kovalen-cargo tools/kovalen-rust-env.sh \
                 tools/rust_check_program.sh
RUST_DEPS     := $(RUST_TOOLS) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/rust/rust.mk \
                 $(RUST_DIR)/toolchain.txt
RUST_CRATE_PROGRAMS  := $(patsubst user/rust/%/Cargo.toml,%,$(wildcard user/rust/*/Cargo.toml))
RUST_SINGLE_PROGRAMS := $(filter-out $(RUST_CRATE_PROGRAMS),\
                          $(patsubst user/rust/%/main.rs,%,$(wildcard user/rust/*/main.rs)))

# The GNUmakefile names the programs (RUST_PROGRAMS, which it needs
# before this file is read); the folders must say the same.
ifneq ($(sort $(RUST_PROGRAMS)),$(sort $(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)))
$(error rust.mk: RUST_PROGRAMS ($(RUST_PROGRAMS)) and the folders of user/rust ($(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)) differ)
endif

# The tool chain (rustc -vV), rewritten only when it changes: a new
# rustc rebuilds every Rust program. (No rustc: an empty record, and the
# wrappers then say what is missing.)
$(RUST_DIR)/toolchain.txt: FORCE
	@mkdir -p $(dir $@)
	@rustc -vV > $@.new 2> /dev/null || : > $@.new
	@if cmp -s $@.new $@; then rm -f $@.new; else mv -f $@.new $@; fi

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

# Into build/user/bin/, where the shipping rules take programs from.
$(addprefix build/user/bin/,$(RUST_CRATE_PROGRAMS) $(RUST_SINGLE_PROGRAMS)): build/user/bin/%: $(RUST_DIR)/bin/%
	@mkdir -p $(dir $@)
	@cp $< $@

# The check refuses what it must (docs/RUST.md section 3.3): a program
# whose own code makes a raw system call (named in the refusal), and the
# same program built for Linux by plain rustc (no Kovalen mark). Part of
# `make test`, which needs Rust anyway (the test images do).
.PHONY: rust-check-test
rust-check-test: tests/rust/raw_syscall.rs tests/rust/mangle_elf.py $(RUST_DIR)/bin/rusthello \
                 $(RUST_DEPS)
	@mkdir -p $(RUST_DIR)/check
	+@tools/kovalen-rustc --edition 2021 -O -o $(RUST_DIR)/check/raw_syscall $<
	@if tools/rust_check_program.sh $(RUST_DIR)/check/raw_syscall $(MUSL_LIBC) \
	        2> $(RUST_DIR)/check/raw_syscall.err; then \
	    echo "rust-check-test: a raw system call was NOT refused"; exit 1; fi
	@for f in _syscall4main via_int80 via_sysenter; do \
	    grep -q "$$f" $(RUST_DIR)/check/raw_syscall.err || \
	    { cat $(RUST_DIR)/check/raw_syscall.err; \
	      echo "rust-check-test: the refusal did not name $$f"; exit 1; }; done
	+@rustc --edition 2021 -O --target x86_64-unknown-linux-musl -o $(RUST_DIR)/check/linux_hello \
	    user/rust/rusthello/src/main.rs
	@if tools/rust_check_program.sh $(RUST_DIR)/check/linux_hello $(MUSL_LIBC) \
	        2> $(RUST_DIR)/check/linux_hello.err; then \
	    echo "rust-check-test: a program built for Linux was NOT refused"; exit 1; fi
	@grep -q 'no Kovalen note' $(RUST_DIR)/check/linux_hello.err || \
	    { cat $(RUST_DIR)/check/linux_hello.err; echo "rust-check-test: wrong refusal"; exit 1; }
	@# rusthello with one thing wrong each: no symbols (so no
	@# __kv_dispatch to see), a PIE's type, PT_INTERP, a W+X segment.
	@objcopy --strip-all $(RUST_DIR)/bin/rusthello $(RUST_DIR)/check/stripped
	@for kind in dyn interp wx; do \
	    python3 tests/rust/mangle_elf.py $(RUST_DIR)/bin/rusthello $(RUST_DIR)/check/$$kind $$kind \
	        || exit 1; done
	@for t in "stripped|no __kv_dispatch" "dyn|not a fixed-address executable" \
	          "interp|has PT_INTERP" "wx|writable and executable"; do \
	    kind=`echo "$$t" | cut -d'|' -f1`; want=`echo "$$t" | cut -d'|' -f2`; \
	    if tools/rust_check_program.sh $(RUST_DIR)/check/$$kind $(MUSL_LIBC) \
	            2> $(RUST_DIR)/check/$$kind.err; then \
	        echo "rust-check-test: $$kind was NOT refused"; exit 1; fi; \
	    grep -q "$$want" $(RUST_DIR)/check/$$kind.err || \
	        { cat $(RUST_DIR)/check/$$kind.err; echo "rust-check-test: $$kind: wrong refusal"; exit 1; }; \
	done
	@echo "==> rust check: raw system calls (syscall, int 0x80, sysenter), a Linux program, no Kovalen musl, a PIE, PT_INTERP and W+X are refused"
