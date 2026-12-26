# tools/fuzz/notepad/fuzz.mk - host-side fuzzing of Notepad's text
# encodings (user/programs/notepad/encoding.c, K559: a file the person
# opens is outside data, and what they type must never be lost when it
# is saved in another encoding). Included by the GNUmakefile after the
# storage fuzzers, whose FUZZ_* settings and tools/fuzz/driver.c it uses.
#
#   make fuzz-notepad-quick   a few seconds; part of `make test`
#   make fuzz-notepad         FUZZ_TIME seconds (default 300)
#
# Seeds: files in each encoding and near misses (make_seeds.py), made
# into build/fuzz/seeds-notepad; crashes land in build/fuzz/crashes/notepad.

FUZZ_NOTEPAD_SRC := tools/fuzz/notepad

$(FUZZ_DIR)/fuzz-notepad: $(FUZZ_NOTEPAD_SRC)/fuzz_notepad_encoding.c \
                          user/programs/notepad/encoding.c user/programs/notepad/encoding.h \
                          $(FUZZ_DIR)/obj/driver.o $(FUZZ_NOTEPAD_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DNOTEPAD_HOST \
	    -Iuser/programs/notepad $(FUZZ_NOTEPAD_SRC)/fuzz_notepad_encoding.c \
	    user/programs/notepad/encoding.c $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-notepad/.done: $(FUZZ_NOTEPAD_SRC)/make_seeds.py $(FUZZ_NOTEPAD_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-notepad"
	@python3 $(FUZZ_NOTEPAD_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-notepad
	@touch $@

.PHONY: fuzz-notepad fuzz-notepad-quick
fuzz-notepad: $(FUZZ_DIR)/fuzz-notepad $(FUZZ_DIR)/seeds-notepad/.done
	@mkdir -p $(FUZZ_DIR)/corpus/notepad $(FUZZ_DIR)/crashes/notepad
	$(FUZZ_DIR)/fuzz-notepad -corpus $(FUZZ_DIR)/seeds-notepad \
	    -corpus $(FUZZ_DIR)/corpus/notepad -save $(FUZZ_DIR)/corpus/notepad \
	    -crashes $(FUZZ_DIR)/crashes/notepad -max_len 4096 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-notepad

ifeq ($(FUZZ_HAVE),yes)
fuzz-notepad-quick: $(FUZZ_DIR)/fuzz-notepad $(FUZZ_DIR)/seeds-notepad/.done
	@mkdir -p $(FUZZ_DIR)/crashes/notepad
	@printf '  FUZZ notepad        '
	@$(FUZZ_DIR)/fuzz-notepad -quiet -corpus $(FUZZ_DIR)/seeds-notepad -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 4096 -crashes $(FUZZ_DIR)/crashes/notepad
else
fuzz-notepad-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-notepad-quick
