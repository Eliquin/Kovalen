# tools/fuzz/terminal/fuzz.mk - host-side fuzzing of the Terminal's models
# (audit 17 L5): the text grid's escape-code and UTF-8 decoder, resizes,
# history changes, clears and find (grid.c, find.c), the tab label from
# programs' titles (tabs.c) and pasted text made safe (paste.c). What any
# program in the shell prints is outside data. Included by the GNUmakefile
# after the storage fuzzers, whose FUZZ_* settings and tools/fuzz/driver.c
# it uses; shim/kovalen.h stands in for Kovalen's C library header.
#
#   make fuzz-terminal-quick   a few seconds; part of `make test`
#   make fuzz-terminal         FUZZ_TIME seconds (default 300)
#
# Seeds: make_seeds.py, into build/fuzz/seeds-terminal; crashes land in
# build/fuzz/crashes/terminal.

FUZZ_TERMINAL_SRC := tools/fuzz/terminal
FUZZ_TERMINAL_CODE := user/programs/terminal/grid.c user/programs/terminal/find.c \
                      user/programs/terminal/tabs.c user/programs/terminal/paste.c

$(FUZZ_DIR)/fuzz-terminal: $(FUZZ_TERMINAL_SRC)/fuzz_terminal.c $(FUZZ_TERMINAL_CODE) \
                           user/programs/terminal/terminal.h $(FUZZ_TERMINAL_SRC)/shim/kovalen.h \
                           $(FUZZ_DIR)/obj/driver.o $(FUZZ_TERMINAL_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -I$(FUZZ_TERMINAL_SRC)/shim -Iuser \
	    -Iuser/programs/terminal $(FUZZ_TERMINAL_SRC)/fuzz_terminal.c $(FUZZ_TERMINAL_CODE) \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-terminal/.done: $(FUZZ_TERMINAL_SRC)/make_seeds.py $(FUZZ_TERMINAL_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-terminal"
	@python3 $(FUZZ_TERMINAL_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-terminal
	@touch $@

.PHONY: fuzz-terminal fuzz-terminal-quick
fuzz-terminal: $(FUZZ_DIR)/fuzz-terminal $(FUZZ_DIR)/seeds-terminal/.done
	@mkdir -p $(FUZZ_DIR)/corpus/terminal $(FUZZ_DIR)/crashes/terminal
	$(FUZZ_DIR)/fuzz-terminal -corpus $(FUZZ_DIR)/seeds-terminal \
	    -corpus $(FUZZ_DIR)/corpus/terminal -save $(FUZZ_DIR)/corpus/terminal \
	    -crashes $(FUZZ_DIR)/crashes/terminal -max_len 4096 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-terminal

ifeq ($(FUZZ_HAVE),yes)
fuzz-terminal-quick: $(FUZZ_DIR)/fuzz-terminal $(FUZZ_DIR)/seeds-terminal/.done
	@mkdir -p $(FUZZ_DIR)/crashes/terminal
	@printf '  FUZZ terminal       '
	@$(FUZZ_DIR)/fuzz-terminal -quiet -corpus $(FUZZ_DIR)/seeds-terminal -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 4096 -crashes $(FUZZ_DIR)/crashes/terminal
else
fuzz-terminal-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-terminal-quick
