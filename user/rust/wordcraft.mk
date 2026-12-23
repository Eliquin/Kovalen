# =============================================================================
# wordcraft.mk - WordCraft's command line, wordcraft-cli, built for Kovalen
# (docs/RUST.md section 9, PLAN.md "Rust step 3"). Included by rust.mk.
#
# WordCraft (github.com/storytold/wordcraft, MIT OR Apache-2.0) is a word
# processor written in Rust; its command line converts .docx to PDF, PNG
# and text and inspects documents with the pure-Rust document engine. It
# is built from its own sources, unchanged, with tools/kovalen-cargo:
#
#   external/wordcraft-COMMIT.tar.gz   the source archive, SHA-256 checked
#                                      (tools/fetch_wordcraft.sh)
#   build/wordcraft/src-COMMIT/        unpacked
#   build/wordcraft/cargo-home/        the crates its Cargo.lock names,
#                                      fetched once by cargo (checked by the
#                                      lock file's SHA-256s); CARGO_HOME
#   build/wordcraft/target/            cargo's build folder (about 1.6 GB)
#
# then tools/rust_licence_check.py (every linked crate's licence, listed in
# build/wordcraft/licences.txt; anything not permissive stops the build),
# then `cargo rustc --release --locked --offline -p wordcraft-cli`: nothing
# of the lock file changes and nothing more is fetched. The one flag of our
# own goes to the program's final link only (after `--`, so no crate is
# rebuilt for it): an 8 MiB main stack, as Linux gives one (Kovalen's
# default is 256 KiB, docs/MUSL.md section 4.6): a program written for
# Linux may count on it, and a document's nesting is the input's to
# choose. wordcraft-cli is a test program, on an image of its own
# (WORDCRAFT_PROGRAMS, `make test-wordcraft`): no stick carries it.
#
# The first build fetches about 100 MB of crates (crates.io and github.com)
# and takes about 17 minutes on 4 processors.
# =============================================================================
WORDCRAFT_COMMIT     := c2505f8a8c3a44487e91463ef76d77134bc4fff4
WORDCRAFT_TARBALL    := external/wordcraft-$(WORDCRAFT_COMMIT).tar.gz
WORDCRAFT_DIR        := build/wordcraft
WORDCRAFT_SRC        := $(WORDCRAFT_DIR)/src-$(WORDCRAFT_COMMIT)
WORDCRAFT_CARGO_HOME := $(abspath $(WORDCRAFT_DIR))/cargo-home
WORDCRAFT_STACK      := 8388608

$(WORDCRAFT_TARBALL): tools/fetch_wordcraft.sh
	tools/fetch_wordcraft.sh

# Unpacked into a fresh folder named after the commit; the stamp is
# written last, so a half-unpacked tree is never taken for a whole one.
$(WORDCRAFT_SRC)/.unpacked: $(WORDCRAFT_TARBALL)
	@tools/fetch_wordcraft.sh --check     # the bytes, again: make only looks at times
	@echo "  UNPACK wordcraft $(WORDCRAFT_COMMIT)"
	@rm -rf $(WORDCRAFT_SRC)
	@mkdir -p $(WORDCRAFT_SRC)
	@tar xzf $(WORDCRAFT_TARBALL) -C $(WORDCRAFT_SRC) --strip-components=1
	@touch $@

$(WORDCRAFT_DIR)/crates-$(WORDCRAFT_COMMIT).fetched: $(WORDCRAFT_SRC)/.unpacked tools/fetch_wordcraft.sh
	@tools/fetch_wordcraft.sh --crates $(WORDCRAFT_SRC) $(WORDCRAFT_CARGO_HOME)
	@touch $@

# Every crate the program links, with its licence; the build stops on one
# that is not permissive (PLAN.md section 7, docs/RUST.md section 9.4).
$(WORDCRAFT_DIR)/licences.txt: $(WORDCRAFT_DIR)/crates-$(WORDCRAFT_COMMIT).fetched tools/rust_licence_check.py
	@CARGO_HOME=$(WORDCRAFT_CARGO_HOME) python3 -I tools/rust_licence_check.py \
	    $(WORDCRAFT_SRC)/Cargo.toml wordcraft-cli --list $@.new
	@mv -f $@.new $@

$(RUST_DIR)/bin/wordcraft-cli: $(WORDCRAFT_DIR)/crates-$(WORDCRAFT_COMMIT).fetched $(RUST_DEPS) \
                               $(WORDCRAFT_DIR)/licences.txt user/rust/wordcraft.mk
	@echo "  CARGO $@ (WordCraft $(WORDCRAFT_COMMIT))"
	@mkdir -p $(dir $@)
	+@CARGO_HOME=$(WORDCRAFT_CARGO_HOME) tools/kovalen-cargo rustc --quiet --release --locked --offline \
	    --manifest-path $(WORDCRAFT_SRC)/Cargo.toml --target-dir $(abspath $(WORDCRAFT_DIR))/target \
	    -p wordcraft-cli --bin wordcraft-cli -- -C link-arg=-Wl,-z,stack-size=$(WORDCRAFT_STACK)
	@cp $(WORDCRAFT_DIR)/target/x86_64-unknown-linux-musl/release/wordcraft-cli $@.new
	@tools/rust_check_program.sh $@.new $(MUSL_LIBC)
	@mv -f $@.new $@
