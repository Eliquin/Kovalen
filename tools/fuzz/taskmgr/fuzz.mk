# tools/fuzz/taskmgr/fuzz.mk - host-side fuzzing of the Task Manager's
# JSON string writer (user/programs/taskmgr/json_string.c, `taskmgr
# --json`: program and account names are outside data) and, through it,
# the escaper of every /bin command's --json (user/lib/json_text.c) and
# the strict JSON reader (user/lib/json_write.c). Included by the
# GNUmakefile after the storage fuzzers, whose FUZZ_* settings and
# tools/fuzz/driver.c it uses.
#
#   make fuzz-taskmgr-quick   a few seconds; part of `make test`
#   make fuzz-taskmgr         FUZZ_TIME seconds (default 300)
#
# Seeds: plain names, escapes, broken UTF-8 (make_seeds.py), made into
# build/fuzz/seeds-taskmgr; crashes land in build/fuzz/crashes/taskmgr-json.

FUZZ_TASKMGR_SRC := tools/fuzz/taskmgr

$(FUZZ_DIR)/fuzz-taskmgr-json: $(FUZZ_TASKMGR_SRC)/fuzz_json_string.c \
                               user/programs/taskmgr/json_string.c \
                               user/programs/taskmgr/json_string.h \
                               user/lib/json_text.c user/include/json_text.h \
                               user/lib/json_write.c user/include/json_write.h $(FUZZ_DIR)/obj/driver.o \
                               $(FUZZ_TASKMGR_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -Iuser/programs/taskmgr -Iuser/include \
	    $(FUZZ_TASKMGR_SRC)/fuzz_json_string.c user/programs/taskmgr/json_string.c \
	    user/lib/json_text.c user/lib/json_write.c \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-taskmgr/.done: $(FUZZ_TASKMGR_SRC)/make_seeds.py $(FUZZ_TASKMGR_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-taskmgr"
	@python3 $(FUZZ_TASKMGR_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-taskmgr
	@touch $@

.PHONY: fuzz-taskmgr fuzz-taskmgr-quick
fuzz-taskmgr: $(FUZZ_DIR)/fuzz-taskmgr-json $(FUZZ_DIR)/seeds-taskmgr/.done
	@mkdir -p $(FUZZ_DIR)/corpus/taskmgr-json $(FUZZ_DIR)/crashes/taskmgr-json
	$(FUZZ_DIR)/fuzz-taskmgr-json -corpus $(FUZZ_DIR)/seeds-taskmgr \
	    -corpus $(FUZZ_DIR)/corpus/taskmgr-json -save $(FUZZ_DIR)/corpus/taskmgr-json \
	    -crashes $(FUZZ_DIR)/crashes/taskmgr-json -max_len 4200 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-taskmgr

ifeq ($(FUZZ_HAVE),yes)
fuzz-taskmgr-quick: $(FUZZ_DIR)/fuzz-taskmgr-json $(FUZZ_DIR)/seeds-taskmgr/.done
	@mkdir -p $(FUZZ_DIR)/crashes/taskmgr-json
	@printf '  FUZZ taskmgr-json   '
	@$(FUZZ_DIR)/fuzz-taskmgr-json -quiet -corpus $(FUZZ_DIR)/seeds-taskmgr -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 4200 -crashes $(FUZZ_DIR)/crashes/taskmgr-json
else
fuzz-taskmgr-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-taskmgr-quick
