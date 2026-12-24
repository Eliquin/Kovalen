# tools/fuzz/wav/fuzz.mk - host-side fuzzing of the Recorder's WAV reader
# (user/programs/recorder/wav.c: a file the person opens is outside data).
# Included by the GNUmakefile after the storage fuzzers, whose FUZZ_*
# settings and tools/fuzz/driver.c it uses.
#
#   make fuzz-wav-quick   a few seconds; part of `make test`
#   make fuzz-wav         FUZZ_TIME seconds (default 300)
#
# Seeds: good files of each kind and near misses of each rule
# (make_seeds.py), made into build/fuzz/seeds-wav; crashes land in
# build/fuzz/crashes/wav.

FUZZ_WAV_SRC := tools/fuzz/wav

$(FUZZ_DIR)/fuzz-wav: $(FUZZ_WAV_SRC)/fuzz_wav.c user/programs/recorder/wav.c \
                      user/programs/recorder/wav.h $(FUZZ_DIR)/obj/driver.o $(FUZZ_WAV_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DWAV_HOST -Iuser/programs/recorder \
	    $(FUZZ_WAV_SRC)/fuzz_wav.c user/programs/recorder/wav.c $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-wav/.done: $(FUZZ_WAV_SRC)/make_seeds.py $(FUZZ_WAV_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-wav"
	@python3 $(FUZZ_WAV_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-wav
	@touch $@

.PHONY: fuzz-wav fuzz-wav-quick
fuzz-wav: $(FUZZ_DIR)/fuzz-wav $(FUZZ_DIR)/seeds-wav/.done
	@mkdir -p $(FUZZ_DIR)/corpus/wav $(FUZZ_DIR)/crashes/wav
	$(FUZZ_DIR)/fuzz-wav -corpus $(FUZZ_DIR)/seeds-wav -corpus $(FUZZ_DIR)/corpus/wav \
	    -save $(FUZZ_DIR)/corpus/wav -crashes $(FUZZ_DIR)/crashes/wav -max_len 8192 \
	    -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-wav

ifeq ($(FUZZ_HAVE),yes)
fuzz-wav-quick: $(FUZZ_DIR)/fuzz-wav $(FUZZ_DIR)/seeds-wav/.done
	@mkdir -p $(FUZZ_DIR)/crashes/wav
	@printf '  FUZZ wav            '
	@$(FUZZ_DIR)/fuzz-wav -quiet -corpus $(FUZZ_DIR)/seeds-wav -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 8192 -crashes $(FUZZ_DIR)/crashes/wav
else
fuzz-wav-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-wav-quick
