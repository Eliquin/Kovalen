# tools/fuzz/kcalc/fuzz.mk - host-side fuzzing of KCalculator's engine
# (user/musl/kcalc): expressions pasted from the clipboard, typed by an
# agent or put together by the keys are hostile input, and so are the
# history file, TABLE's fields and STAT's data. Included by the
# GNUmakefile after the storage fuzzers, whose FUZZ_* settings and
# tools/fuzz/driver.c it uses, and after user/musl/musl.mk (LibBF's
# unpacked source).
#
#   make fuzz-kcalc-quick   a few seconds; part of `make test`
#   make fuzz-kcalc         FUZZ_TIME seconds (default 300)
#
# LibBF itself is built with AddressSanitizer only and no coverage: it is
# not ours to change, and UBSan stops at its memcpy of zero bytes from
# NULL. Seeds: make_seeds.py, into build/fuzz/seeds-kcalc; crashes land in
# build/fuzz/crashes/kcalc.

FUZZ_KCALC_SRC    := tools/fuzz/kcalc
FUZZ_KCALC_ENGINE := $(addprefix user/musl/kcalc/,kcmath.c expr.c eval.c calculus.c numfmt.c consts.c \
                       sci.c stat.c table.c history.c)

$(FUZZ_DIR)/obj/kcalc-libbf.o $(FUZZ_DIR)/obj/kcalc-cutils.o: $(FUZZ_DIR)/obj/kcalc-%.o: $(LIBBF_DIR)/.unpacked
	@mkdir -p $(dir $@)
	@$(FUZZ_CC) -g -O1 -std=gnu11 -w -fno-omit-frame-pointer -fsanitize=address -c $(LIBBF_DIR)/$*.c -o $@

$(FUZZ_DIR)/fuzz-kcalc: $(FUZZ_KCALC_SRC)/fuzz_kcalc.c $(FUZZ_KCALC_ENGINE) \
                       $(wildcard user/musl/kcalc/*.h) $(FUZZ_DIR)/obj/kcalc-libbf.o \
                       $(FUZZ_DIR)/obj/kcalc-cutils.o $(FUZZ_DIR)/obj/driver.o $(FUZZ_KCALC_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -I$(LIBBF_DIR) -Iuser/musl/kcalc \
	    $(FUZZ_KCALC_SRC)/fuzz_kcalc.c $(FUZZ_KCALC_ENGINE) $(FUZZ_DIR)/obj/kcalc-libbf.o \
	    $(FUZZ_DIR)/obj/kcalc-cutils.o $(FUZZ_DIR)/obj/driver.o -lm -o $@

$(FUZZ_DIR)/seeds-kcalc/.done: $(FUZZ_KCALC_SRC)/make_seeds.py $(FUZZ_KCALC_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-kcalc"
	@python3 $(FUZZ_KCALC_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-kcalc
	@touch $@

.PHONY: fuzz-kcalc fuzz-kcalc-quick
fuzz-kcalc: $(FUZZ_DIR)/fuzz-kcalc $(FUZZ_DIR)/seeds-kcalc/.done
	@mkdir -p $(FUZZ_DIR)/corpus/kcalc $(FUZZ_DIR)/crashes/kcalc
	$(FUZZ_DIR)/fuzz-kcalc -corpus $(FUZZ_DIR)/seeds-kcalc \
	    -corpus $(FUZZ_DIR)/corpus/kcalc -save $(FUZZ_DIR)/corpus/kcalc \
	    -crashes $(FUZZ_DIR)/crashes/kcalc -max_len 1100 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-kcalc

ifeq ($(FUZZ_HAVE),yes)
fuzz-kcalc-quick: $(FUZZ_DIR)/fuzz-kcalc $(FUZZ_DIR)/seeds-kcalc/.done
	@mkdir -p $(FUZZ_DIR)/crashes/kcalc
	@printf '  FUZZ kcalc          '
	@$(FUZZ_DIR)/fuzz-kcalc -quiet -corpus $(FUZZ_DIR)/seeds-kcalc -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 1100 -crashes $(FUZZ_DIR)/crashes/kcalc
else
fuzz-kcalc-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-kcalc-quick
