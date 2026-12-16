# tools/fuzz/kui/fuzz.mk - host-side fuzzing of Kovalen UI's readers of
# outside input (included by the GNUmakefile after the storage fuzzers,
# whose FUZZ_* settings and tools/fuzz/driver.c it uses).
#
#   make fuzz-kui-quick   a few seconds; part of `make test`
#   make fuzz-kui         FUZZ_TIME seconds (default 300)
#
# theme: a theme file (user/kui/theme.c), read whole and over the built-in
#        theme. Seeds are the shipped themes (res/themes) and a few damaged
#        copies, made into build/fuzz/seeds-kui; crashes land in
#        build/fuzz/crashes/kui-theme.

FUZZ_KUI_SRC  := tools/fuzz/kui
FUZZ_KUI_CODE := user/kui/theme.c
FUZZ_KUI_DEPS := user/kui/theme.h user/kui/tokens.h user/kui/sys.h $(FUZZ_KUI_SRC)/fuzz.mk

$(FUZZ_DIR)/fuzz-kui-theme: $(FUZZ_KUI_SRC)/fuzz_kui.c $(FUZZ_KUI_CODE) $(FUZZ_DIR)/obj/driver.o \
                            $(FUZZ_KUI_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DKUI_HOST -Iuser \
	    $(FUZZ_KUI_SRC)/fuzz_kui.c $(FUZZ_KUI_CODE) $(FUZZ_DIR)/obj/driver.o -o $@

# The seeds: both shipped themes, then each cut in half and with one line
# doubled (a "given twice" refusal), so the fuzzer starts deep in the file.
$(FUZZ_DIR)/seeds-kui/.done: res/themes/dark.theme res/themes/light.theme $(FUZZ_KUI_SRC)/fuzz.mk
	@mkdir -p $(FUZZ_DIR)/seeds-kui/theme
	@echo "  GEN  $(FUZZ_DIR)/seeds-kui"
	@for t in dark light; do \
	    cp res/themes/$$t.theme $(FUZZ_DIR)/seeds-kui/theme/$$t; \
	    head -c 2000 res/themes/$$t.theme > $(FUZZ_DIR)/seeds-kui/theme/$$t-cut; \
	    { cat res/themes/$$t.theme; grep -m1 '^color' res/themes/$$t.theme; } \
	        > $(FUZZ_DIR)/seeds-kui/theme/$$t-twice; \
	done
	@printf 'kui-theme 1\ncolor.accent = #FF000080\nfont.body = mono 14\n' \
	    > $(FUZZ_DIR)/seeds-kui/theme/partial
	@touch $@

.PHONY: fuzz-kui fuzz-kui-quick
fuzz-kui: $(FUZZ_DIR)/fuzz-kui-theme $(FUZZ_DIR)/seeds-kui/.done
	@mkdir -p $(FUZZ_DIR)/corpus/kui-theme $(FUZZ_DIR)/crashes/kui-theme
	$(FUZZ_DIR)/fuzz-kui-theme -corpus $(FUZZ_DIR)/seeds-kui/theme \
	    -corpus $(FUZZ_DIR)/corpus/kui-theme -save $(FUZZ_DIR)/corpus/kui-theme \
	    -crashes $(FUZZ_DIR)/crashes/kui-theme -max_len 70000 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-kui

ifeq ($(FUZZ_HAVE),yes)
fuzz-kui-quick: $(FUZZ_DIR)/fuzz-kui-theme $(FUZZ_DIR)/seeds-kui/.done
	@mkdir -p $(FUZZ_DIR)/crashes/kui-theme
	@printf '  FUZZ kui-theme    '
	@$(FUZZ_DIR)/fuzz-kui-theme -quiet -corpus $(FUZZ_DIR)/seeds-kui/theme -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 70000 -crashes $(FUZZ_DIR)/crashes/kui-theme
else
fuzz-kui-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-kui-quick
