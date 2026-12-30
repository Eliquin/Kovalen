# tools/fuzz/kosh/fuzz.mk - host-side fuzzing of kosh's command-line
# parser (user/programs/kosh/parse.c; G8d). Included by the
# GNUmakefile after the storage fuzzers, whose FUZZ_* settings and
# tools/fuzz/driver.c it uses. Also the rescue console's line splitter
# (src/shell/split.c, K71), checked against kosh's parser.
#
#   make fuzz-kosh-quick   a few seconds each; part of `make test`
#   make fuzz-kosh         FUZZ_TIME seconds (default 300) each
#
# Seeds: lines with every part of the syntax (make_seeds.py), made into
# build/fuzz/seeds-kosh; crashes land in build/fuzz/crashes/kosh-parse
# and build/fuzz/crashes/shell-split.

FUZZ_KOSH_SRC := tools/fuzz/kosh

$(FUZZ_DIR)/fuzz-kosh-parse: $(FUZZ_KOSH_SRC)/fuzz_kosh_parse.c user/programs/kosh/parse.c \
                             user/programs/kosh/parse.h $(FUZZ_DIR)/obj/driver.o $(FUZZ_KOSH_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -Iuser/programs/kosh \
	    $(FUZZ_KOSH_SRC)/fuzz_kosh_parse.c user/programs/kosh/parse.c $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-shell-split: $(FUZZ_KOSH_SRC)/fuzz_shell_split.c src/shell/split.c src/shell/split.h \
                              user/programs/kosh/parse.c user/programs/kosh/parse.h \
                              $(FUZZ_DIR)/obj/driver.o $(FUZZ_KOSH_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -Iuser/programs/kosh \
	    $(FUZZ_KOSH_SRC)/fuzz_shell_split.c src/shell/split.c user/programs/kosh/parse.c \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-kosh/.done: $(FUZZ_KOSH_SRC)/make_seeds.py $(FUZZ_KOSH_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-kosh"
	@python3 $(FUZZ_KOSH_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-kosh
	@touch $@

.PHONY: fuzz-kosh fuzz-kosh-quick
fuzz-kosh: $(FUZZ_DIR)/fuzz-kosh-parse $(FUZZ_DIR)/fuzz-shell-split $(FUZZ_DIR)/seeds-kosh/.done
	@mkdir -p $(FUZZ_DIR)/corpus/kosh-parse $(FUZZ_DIR)/crashes/kosh-parse
	$(FUZZ_DIR)/fuzz-kosh-parse -corpus $(FUZZ_DIR)/seeds-kosh -corpus $(FUZZ_DIR)/corpus/kosh-parse \
	    -save $(FUZZ_DIR)/corpus/kosh-parse -crashes $(FUZZ_DIR)/crashes/kosh-parse \
	    -max_len 1100 -time $(FUZZ_TIME) -runs 0
	@mkdir -p $(FUZZ_DIR)/corpus/shell-split $(FUZZ_DIR)/crashes/shell-split
	$(FUZZ_DIR)/fuzz-shell-split -corpus $(FUZZ_DIR)/seeds-kosh -corpus $(FUZZ_DIR)/corpus/shell-split \
	    -save $(FUZZ_DIR)/corpus/shell-split -crashes $(FUZZ_DIR)/crashes/shell-split \
	    -max_len 1100 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-kosh

ifeq ($(FUZZ_HAVE),yes)
fuzz-kosh-quick: $(FUZZ_DIR)/fuzz-kosh-parse $(FUZZ_DIR)/fuzz-shell-split $(FUZZ_DIR)/seeds-kosh/.done
	@mkdir -p $(FUZZ_DIR)/crashes/kosh-parse $(FUZZ_DIR)/crashes/shell-split
	@printf '  FUZZ kosh-parse   '
	@$(FUZZ_DIR)/fuzz-kosh-parse -quiet -corpus $(FUZZ_DIR)/seeds-kosh -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 1100 -crashes $(FUZZ_DIR)/crashes/kosh-parse
	@printf '  FUZZ shell-split  '
	@$(FUZZ_DIR)/fuzz-shell-split -quiet -corpus $(FUZZ_DIR)/seeds-kosh -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 1100 -crashes $(FUZZ_DIR)/crashes/shell-split
else
fuzz-kosh-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-kosh-quick
