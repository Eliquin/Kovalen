# tools/fuzz/archive/fuzz.mk - host-side fuzzing of Kondensar's readers
# (user/lib/kondensar; included by the GNUmakefile after the storage
# fuzzers, whose FUZZ_* settings and tools/fuzz/driver.c it uses).
#
#   make fuzz-archive-quick   every target for a few seconds; part of `make test`
#   make fuzz-archive         every target for FUZZ_TIME seconds (default 300)
#   make fuzz-archive-zip     one target: zip, tar, gzip or inflate
#
# The library is built with tests/host/kondensar_platform.c (POSIX) under
# it. Seeds come from make_seeds.py (the host's zip, tar and gzip, and
# Python's writers) into build/fuzz/seeds-archive, never kept in git;
# crashes land in build/fuzz/crashes/archive-TARGET.

FUZZ_ARCHIVE_SRC     := tools/fuzz/archive
FUZZ_ARCHIVE_TARGETS := zip tar gzip inflate
FUZZ_ARCHIVE_KIND_zip     := 0
FUZZ_ARCHIVE_KIND_tar     := 1
FUZZ_ARCHIVE_KIND_gzip    := 2
FUZZ_ARCHIVE_KIND_inflate := 3
FUZZ_ARCHIVE_LIB  := $(filter-out %/kz_platform.c,$(wildcard user/lib/kondensar/*.c)) \
                     tests/host/kondensar_platform.c src/lib/crc32.c \
                     user/programs/kondensar-app/tree.c
FUZZ_ARCHIVE_DEPS := $(wildcard user/lib/kondensar/*.h user/lib/kondensar/miniz/*) \
                     user/include/kondensar.h user/programs/kondensar-app/tree.h \
                     $(FUZZ_ARCHIVE_SRC)/fuzz.mk
FUZZ_ARCHIVE_FLAGS := -DKZ_HOST -Iuser/include -Iuser/lib/kondensar -Iuser/programs/kondensar-app \
                      -Wno-format-truncation

define fuzz_archive_target
$(FUZZ_DIR)/fuzz-archive-$(1): $(FUZZ_ARCHIVE_SRC)/fuzz_archive.c $(FUZZ_ARCHIVE_LIB) \
                               $(FUZZ_DIR)/obj/driver.o $(FUZZ_ARCHIVE_DEPS)
	@mkdir -p $$(dir $$@)
	@echo "  CC   $$@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_ARCHIVE_FLAGS) \
	    -DFUZZ_KIND=$(FUZZ_ARCHIVE_KIND_$(1)) $(FUZZ_ARCHIVE_SRC)/fuzz_archive.c \
	    $(FUZZ_ARCHIVE_LIB) $(FUZZ_DIR)/obj/driver.o -o $$@

.PHONY: fuzz-archive-$(1)
fuzz-archive-$(1): $(FUZZ_DIR)/fuzz-archive-$(1) $(FUZZ_DIR)/seeds-archive/.done
	@mkdir -p $(FUZZ_DIR)/corpus/archive-$(1) $(FUZZ_DIR)/crashes/archive-$(1)
	$(FUZZ_DIR)/fuzz-archive-$(1) -corpus $(FUZZ_DIR)/seeds-archive/$(1) \
	    -corpus $(FUZZ_DIR)/corpus/archive-$(1) -save $(FUZZ_DIR)/corpus/archive-$(1) \
	    -crashes $(FUZZ_DIR)/crashes/archive-$(1) -max_len 65536 -time $(FUZZ_TIME) -runs 0
endef
$(foreach t,$(FUZZ_ARCHIVE_TARGETS),$(eval $(call fuzz_archive_target,$(t))))

$(FUZZ_DIR)/seeds-archive/.done: $(FUZZ_ARCHIVE_SRC)/make_seeds.py
	@mkdir -p $(dir $@)
	@echo "  GEN  $(FUZZ_DIR)/seeds-archive"
	@python3 $(FUZZ_ARCHIVE_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-archive
	@touch $@

.PHONY: fuzz-archive fuzz-archive-quick
fuzz-archive: $(addprefix fuzz-archive-,$(FUZZ_ARCHIVE_TARGETS))
fuzz: fuzz-archive

ifeq ($(FUZZ_HAVE),yes)
fuzz-archive-quick: $(addprefix $(FUZZ_DIR)/fuzz-archive-,$(FUZZ_ARCHIVE_TARGETS)) \
                    $(FUZZ_DIR)/seeds-archive/.done
	@for t in $(FUZZ_ARCHIVE_TARGETS); do \
	    mkdir -p $(FUZZ_DIR)/crashes/archive-$$t; \
	    printf '  FUZZ archive-%-8s ' $$t; \
	    $(FUZZ_DIR)/fuzz-archive-$$t -quiet -corpus $(FUZZ_DIR)/seeds-archive/$$t -seed 1 \
	        -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 65536 \
	        -crashes $(FUZZ_DIR)/crashes/archive-$$t || exit 1; \
	done
else
fuzz-archive-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-archive-quick
