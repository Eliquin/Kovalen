# tools/fuzz/shortcut/fuzz.mk - host-side fuzzing of a shortcut file's
# text (user/fileops/shortcut_text.c): a shortcut can come from any USB
# stick, download or archive, so its bytes are hostile. Included by the
# GNUmakefile after the storage fuzzers, whose FUZZ_* settings and
# tools/fuzz/driver.c it uses.
#
#   make fuzz-shortcut-quick   a few seconds; part of `make test`
#   make fuzz-shortcut         FUZZ_TIME seconds (default 300)
#
# Seeds: good shortcuts and near misses (make_seeds.py), made into
# build/fuzz/seeds-shortcut; crashes land in build/fuzz/crashes/shortcut.

FUZZ_SHORTCUT_SRC := tools/fuzz/shortcut

$(FUZZ_DIR)/fuzz-shortcut: $(FUZZ_SHORTCUT_SRC)/fuzz_shortcut.c \
                          user/fileops/shortcut_text.c user/fileops/shortcut_text.h \
                          $(FUZZ_DIR)/obj/driver.o $(FUZZ_SHORTCUT_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DSHORTCUT_HOST -iquote user \
	    $(FUZZ_SHORTCUT_SRC)/fuzz_shortcut.c user/fileops/shortcut_text.c \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-shortcut/.done: $(FUZZ_SHORTCUT_SRC)/make_seeds.py $(FUZZ_SHORTCUT_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-shortcut"
	@python3 $(FUZZ_SHORTCUT_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-shortcut
	@touch $@

.PHONY: fuzz-shortcut fuzz-shortcut-quick
fuzz-shortcut: $(FUZZ_DIR)/fuzz-shortcut $(FUZZ_DIR)/seeds-shortcut/.done
	@mkdir -p $(FUZZ_DIR)/corpus/shortcut $(FUZZ_DIR)/crashes/shortcut
	$(FUZZ_DIR)/fuzz-shortcut -corpus $(FUZZ_DIR)/seeds-shortcut \
	    -corpus $(FUZZ_DIR)/corpus/shortcut -save $(FUZZ_DIR)/corpus/shortcut \
	    -crashes $(FUZZ_DIR)/crashes/shortcut -max_len 4096 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-shortcut

ifeq ($(FUZZ_HAVE),yes)
fuzz-shortcut-quick: $(FUZZ_DIR)/fuzz-shortcut $(FUZZ_DIR)/seeds-shortcut/.done
	@mkdir -p $(FUZZ_DIR)/crashes/shortcut
	@printf '  FUZZ shortcut       '
	@$(FUZZ_DIR)/fuzz-shortcut -quiet -corpus $(FUZZ_DIR)/seeds-shortcut -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 4096 -crashes $(FUZZ_DIR)/crashes/shortcut
else
fuzz-shortcut-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-shortcut-quick
