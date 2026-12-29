# tools/fuzz/transfer/fuzz.mk - host-side fuzzing of the transfer engine
# (TR1, docs/TRANSFERS.md sections 7 and 8): a job's journal is read back
# after a crash, and its file sits in the person's own folder, so its
# bytes are hostile. Two targets:
#   fuzz-transfer-journal  the journal reader (user/transfer/journal.c):
#                          what it accepts obeys the engine's rules, and
#                          writes out and reads back the same; its undo
#                          (undo.c, TR5) builds only such jobs;
#   fuzz-transfer-resume   the engine resuming such a journal on the host
#                          test's in-memory disk, with a fault: it never
#                          acts outside the job (tools/fuzz/transfer/
#                          fuzz_resume.c says exactly what is checked);
#   fuzz-transfer-service  transferk's request handling (TR2) fed hostile
#                          messages from the person, another account and
#                          an agent, on fake ports (fuzz_service.c);
#   fuzz-transfer-sumlist  a checksum list (sumlist.c, TR5 step 4): each
#                          line parsed, and the whole a check job's list
#                          on the in-memory disk (fuzz_sumlist.c);
#   fuzz-transfer-seal     transferk's journal seal (seal.c, K814): what
#                          opens is what was sealed (fuzz_seal.c).
# Included by the GNUmakefile after the storage fuzzers, whose FUZZ_*
# settings and tools/fuzz/driver.c it uses.
#
#   make fuzz-transfer-quick   a few seconds each; part of `make test`
#   make fuzz-transfer         FUZZ_TIME seconds each (default 300)
#
# Seeds: real journals the engine writes, cut after every line
# (make_seeds.c), in build/fuzz/seeds-transfer-*; crashes land in
# build/fuzz/crashes/transfer-*.

FUZZ_TRANSFER_SRC  := tools/fuzz/transfer
FUZZ_TRANSFER_LIB  := user/transfer/engine.c user/transfer/pipeline.c \
                      user/transfer/journal.c user/transfer/policy.c user/transfer/undo.c \
                      user/transfer/sumlist.c \
                      src/lib/blake2b.c
FUZZ_TRANSFER_DEPS := $(wildcard user/transfer/*.h) $(FUZZ_TRANSFER_LIB) \
                      tests/host/transfer_engine_test.c $(FUZZ_TRANSFER_SRC)/fuzz.mk
FUZZ_TRANSFER_CFLAGS := -Wextra -Werror -Wno-unused-variable -DTRANSFER_HOST -iquote user -pthread
# (the in-memory disk is shared with the host test: some of its parts
#  are unused here)

$(FUZZ_DIR)/fuzz-transfer-journal: $(FUZZ_TRANSFER_SRC)/fuzz_journal.c $(FUZZ_TRANSFER_DEPS) \
                                   $(FUZZ_DIR)/obj/driver.o
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_TRANSFER_CFLAGS) \
	    $(FUZZ_TRANSFER_SRC)/fuzz_journal.c user/transfer/journal.c user/transfer/undo.c \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-transfer-resume: $(FUZZ_TRANSFER_SRC)/fuzz_resume.c $(FUZZ_TRANSFER_DEPS) \
                                  $(FUZZ_DIR)/obj/driver.o
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_TRANSFER_CFLAGS) \
	    $(FUZZ_TRANSFER_SRC)/fuzz_resume.c $(FUZZ_TRANSFER_LIB) \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-transfer-service: $(FUZZ_TRANSFER_SRC)/fuzz_service.c $(FUZZ_TRANSFER_DEPS) \
                                   user/transfer/service.c tests/host/transfer_service_test.c \
                                   $(FUZZ_DIR)/obj/driver.o
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_TRANSFER_CFLAGS) -iquote tests/host \
	    $(FUZZ_TRANSFER_SRC)/fuzz_service.c user/transfer/service.c $(FUZZ_TRANSFER_LIB) \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-transfer-sumlist: $(FUZZ_TRANSFER_SRC)/fuzz_sumlist.c $(FUZZ_TRANSFER_DEPS) \
                                   $(FUZZ_DIR)/obj/driver.o
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_TRANSFER_CFLAGS) \
	    $(FUZZ_TRANSFER_SRC)/fuzz_sumlist.c $(FUZZ_TRANSFER_LIB) \
	    $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-transfer-seal: $(FUZZ_TRANSFER_SRC)/fuzz_seal.c user/transfer/seal.c \
                                user/transfer/seal.h src/lib/sha256.c $(FUZZ_DIR)/obj/driver.o
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_TRANSFER_CFLAGS) \
	    $(FUZZ_TRANSFER_SRC)/fuzz_seal.c user/transfer/seal.c src/lib/sha256.c \
	    $(FUZZ_DIR)/obj/driver.o -o $@

# The seal fuzzer's seeds: a sealed journal can't be written by hand (its
# seal is a MAC), so the seeds are records with a seal line of the right
# shape and a wrong tag, and a cut one; the fuzzer seals its own as well.
$(FUZZ_DIR)/seeds-transfer-seal/.done: $(FUZZ_TRANSFER_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-transfer-seal"
	@mkdir -p $(dir $@)
	@printf 'KTJ 1\njob 1 0 0 42 /d\nwho 1000 0\nsrc /s\nseal %s\n' $(FUZZ_SUMLIST_HEX) > $(dir $@)wrong
	@printf 'KTJ 1\nseal 00\nwalked\n' > $(dir $@)short
	@touch $@

# The list fuzzer's seeds: lists as b2sum writes them, plain and tagged,
# escaped, from Windows, and one with a line out of the folder.
FUZZ_SUMLIST_HEX := 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
$(FUZZ_DIR)/seeds-transfer-sumlist/.done: $(FUZZ_TRANSFER_SRC)/fuzz.mk
	@echo "  GEN  $(FUZZ_DIR)/seeds-transfer-sumlist"
	@mkdir -p $(dir $@)
	@printf '%s  photos/a.jpg\n%s *x.txt\n' $(FUZZ_SUMLIST_HEX) $(FUZZ_SUMLIST_HEX) > $(dir $@)plain
	@printf 'BLAKE2b (photos/sub/b.jpg) = %s\r\n' $(FUZZ_SUMLIST_HEX) > $(dir $@)tag
	@printf '\\%s  a\\nb\\\\c\n' $(FUZZ_SUMLIST_HEX) > $(dir $@)escaped
	@printf '%s  ../up\n\n%s  ./x.txt' $(FUZZ_SUMLIST_HEX) $(FUZZ_SUMLIST_HEX) > $(dir $@)hostile
	@touch $@

# The service fuzzer's seed: a hello, a job, a list, a decision for all,
# a watch (its own corpus grows from there).
$(FUZZ_DIR)/make-transfer-service-seeds: $(FUZZ_TRANSFER_SRC)/make_service_seeds.c \
                                         $(FUZZ_TRANSFER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) -g -O1 -std=gnu11 -Isrc -Wall -Wno-unused-function $(FUZZ_TRANSFER_CFLAGS) \
	    $(FUZZ_TRANSFER_SRC)/make_service_seeds.c user/transfer/journal.c user/transfer/undo.c \
	    src/lib/blake2b.c -o $@

$(FUZZ_DIR)/seeds-transfer-service/.done: $(FUZZ_DIR)/make-transfer-service-seeds
	@echo "  GEN  $(FUZZ_DIR)/seeds-transfer-service"
	@mkdir -p $(dir $@)
	@$(FUZZ_DIR)/make-transfer-service-seeds $(dir $@) > /dev/null
	@touch $@

$(FUZZ_DIR)/make-transfer-seeds: $(FUZZ_TRANSFER_SRC)/make_seeds.c $(FUZZ_TRANSFER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) -g -O1 -std=gnu11 -Isrc -Wall -Wno-unused-function $(FUZZ_TRANSFER_CFLAGS) \
	    $(FUZZ_TRANSFER_SRC)/make_seeds.c $(FUZZ_TRANSFER_LIB) -o $@

$(FUZZ_DIR)/seeds-transfer/.done: $(FUZZ_DIR)/make-transfer-seeds
	@echo "  GEN  $(FUZZ_DIR)/seeds-transfer-journal, -resume"
	@mkdir -p $(FUZZ_DIR)/seeds-transfer $(FUZZ_DIR)/seeds-transfer-journal \
	    $(FUZZ_DIR)/seeds-transfer-resume
	@$(FUZZ_DIR)/make-transfer-seeds $(FUZZ_DIR)/seeds-transfer-journal \
	    $(FUZZ_DIR)/seeds-transfer-resume > /dev/null
	@touch $@

.PHONY: fuzz-transfer fuzz-transfer-quick
fuzz-transfer: $(FUZZ_DIR)/fuzz-transfer-journal $(FUZZ_DIR)/fuzz-transfer-resume \
               $(FUZZ_DIR)/fuzz-transfer-service $(FUZZ_DIR)/fuzz-transfer-sumlist \
               $(FUZZ_DIR)/seeds-transfer/.done $(FUZZ_DIR)/seeds-transfer-service/.done \
               $(FUZZ_DIR)/seeds-transfer-sumlist/.done \
               $(FUZZ_DIR)/fuzz-transfer-seal $(FUZZ_DIR)/seeds-transfer-seal/.done
	@for t in journal resume service sumlist seal; do \
	    mkdir -p $(FUZZ_DIR)/corpus/transfer-$$t $(FUZZ_DIR)/crashes/transfer-$$t; \
	    $(FUZZ_DIR)/fuzz-transfer-$$t -corpus $(FUZZ_DIR)/seeds-transfer-$$t \
	        -corpus $(FUZZ_DIR)/corpus/transfer-$$t -save $(FUZZ_DIR)/corpus/transfer-$$t \
	        -crashes $(FUZZ_DIR)/crashes/transfer-$$t -max_len 8192 -time $(FUZZ_TIME) \
	        -runs 0 || exit 1; \
	done
fuzz: fuzz-transfer

ifeq ($(FUZZ_HAVE),yes)
fuzz-transfer-quick: $(FUZZ_DIR)/fuzz-transfer-journal $(FUZZ_DIR)/fuzz-transfer-resume \
                     $(FUZZ_DIR)/fuzz-transfer-service $(FUZZ_DIR)/fuzz-transfer-sumlist \
                     $(FUZZ_DIR)/seeds-transfer/.done $(FUZZ_DIR)/seeds-transfer-service/.done \
                     $(FUZZ_DIR)/seeds-transfer-sumlist/.done \
                     $(FUZZ_DIR)/fuzz-transfer-seal $(FUZZ_DIR)/seeds-transfer-seal/.done
	@for t in journal resume service sumlist seal; do \
	    mkdir -p $(FUZZ_DIR)/crashes/transfer-$$t; \
	    printf '  FUZZ transfer-%-8s' $$t; \
	    $(FUZZ_DIR)/fuzz-transfer-$$t -quiet -corpus $(FUZZ_DIR)/seeds-transfer-$$t -seed 1 \
	        -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 8192 \
	        -crashes $(FUZZ_DIR)/crashes/transfer-$$t || exit 1; \
	done
else
fuzz-transfer-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-transfer-quick
