# tools/fuzz/find/fuzz.mk - host-side fuzzing of find's name patterns and
# command line (user/lib/find_rules.c, K1787: a pattern from the person or
# an agent, a name from any disk). Included by the GNUmakefile after the
# storage fuzzers, whose FUZZ_* settings and tools/fuzz/driver.c it uses.
#
#   make fuzz-find-quick   a few seconds; part of `make test`
#   make fuzz-find         FUZZ_TIME seconds (default 300)
#
# Seeds: patterns, names and command lines (make_seeds.py), made into
# build/fuzz/seeds-find; crashes land in build/fuzz/crashes/find.

FUZZ_FIND_SRC := tools/fuzz/find

$(FUZZ_DIR)/fuzz-find: $(FUZZ_FIND_SRC)/fuzz_find.c user/lib/find_rules.c \
                       user/include/find_rules.h $(FUZZ_DIR)/obj/driver.o $(FUZZ_FIND_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -iquote user/include \
	    $(FUZZ_FIND_SRC)/fuzz_find.c user/lib/find_rules.c $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-find/.done: $(FUZZ_FIND_SRC)/make_seeds.py $(FUZZ_FIND_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-find"
	@python3 $(FUZZ_FIND_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-find
	@touch $@

.PHONY: fuzz-find fuzz-find-quick
fuzz-find: $(FUZZ_DIR)/fuzz-find $(FUZZ_DIR)/seeds-find/.done
	@mkdir -p $(FUZZ_DIR)/corpus/find $(FUZZ_DIR)/crashes/find
	$(FUZZ_DIR)/fuzz-find -corpus $(FUZZ_DIR)/seeds-find \
	    -corpus $(FUZZ_DIR)/corpus/find -save $(FUZZ_DIR)/corpus/find \
	    -crashes $(FUZZ_DIR)/crashes/find -max_len 2100 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-find

ifeq ($(FUZZ_HAVE),yes)
fuzz-find-quick: $(FUZZ_DIR)/fuzz-find $(FUZZ_DIR)/seeds-find/.done
	@mkdir -p $(FUZZ_DIR)/crashes/find
	@printf '  FUZZ find           '
	@$(FUZZ_DIR)/fuzz-find -quiet -corpus $(FUZZ_DIR)/seeds-find -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 2100 -crashes $(FUZZ_DIR)/crashes/find
else
fuzz-find-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-find-quick
