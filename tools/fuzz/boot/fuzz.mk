# tools/fuzz/boot/fuzz.mk - host-side fuzzing of the boot folder's readers
# of outside input (included by the GNUmakefile after the storage fuzzers,
# whose FUZZ_* settings and tools/fuzz/driver.c it uses).
#
#   make fuzz-boot-quick   every target for a few seconds; part of `make test`
#   make fuzz-boot         every target for FUZZ_TIME seconds (default 300)
#   make fuzz-boot-list    one target: list or path
#
# list: the list of hashes (src/boot/boot_policy.c: read, bound, looked up,
#       a boot judged by it) and the boot options' filters.
# path: the bootloader's answers (src/boot/boot_input.c: a file's path and
#       where it is, memory map entries, UEFI runtime descriptors, the
#       command line copy).
# seed: the saved random seed's file and its ledger (src/lib/
#       random_seed_file.c), as a damaged or hostile system volume holds them.
# shutrec: the record of the last shutdown (src/lib/shutdown_record.c,
#       K1105), read from the system volume at every start.
# The code is compiled for the host as it is, from src/, with nothing in
# its place: both files are pure (no kernel services). Seeds come from
# make_seeds.py into build/fuzz/seeds-boot, never kept in git; crashes
# land in build/fuzz/crashes/boot-TARGET.

FUZZ_BOOT_SRC     := tools/fuzz/boot
FUZZ_BOOT_TARGETS := list path seed shutrec
FUZZ_BOOT_KIND_list := 0
FUZZ_BOOT_KIND_path := 1
FUZZ_BOOT_KIND_seed := 2
FUZZ_BOOT_KIND_shutrec := 3
FUZZ_BOOT_CODE    := src/boot/boot_policy.c src/boot/boot_input.c src/lib/blake2b.c src/lib/format.c \
                     src/lib/random_seed_file.c src/lib/shutdown_record.c src/lib/crc32.c
FUZZ_BOOT_DEPS    := src/boot/boot_policy.h src/boot/boot_info.h src/lib/blake2b.h \
                     src/lib/random_seed_file.h src/lib/shutdown_record.h src/lib/crc32.h \
                     src/lib/format.h src/lib/string.h $(FUZZ_BOOT_SRC)/fuzz.mk

define fuzz_boot_target
$(FUZZ_DIR)/fuzz-boot-$(1): $(FUZZ_BOOT_SRC)/fuzz_boot.c $(FUZZ_BOOT_CODE) $(FUZZ_DIR)/obj/driver.o \
                            $(FUZZ_BOOT_DEPS)
	@mkdir -p $$(dir $$@)
	@echo "  CC   $$@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DFUZZ_KIND=$(FUZZ_BOOT_KIND_$(1)) \
	    $(FUZZ_BOOT_SRC)/fuzz_boot.c $(FUZZ_BOOT_CODE) $(FUZZ_DIR)/obj/driver.o -o $$@

.PHONY: fuzz-boot-$(1)
fuzz-boot-$(1): $(FUZZ_DIR)/fuzz-boot-$(1) $(FUZZ_DIR)/seeds-boot/.done
	@mkdir -p $(FUZZ_DIR)/corpus/boot-$(1) $(FUZZ_DIR)/crashes/boot-$(1)
	$(FUZZ_DIR)/fuzz-boot-$(1) -corpus $(FUZZ_DIR)/seeds-boot/$(1) \
	    -corpus $(FUZZ_DIR)/corpus/boot-$(1) -save $(FUZZ_DIR)/corpus/boot-$(1) \
	    -crashes $(FUZZ_DIR)/crashes/boot-$(1) -max_len 65536 -time $(FUZZ_TIME) -runs 0
endef
$(foreach t,$(FUZZ_BOOT_TARGETS),$(eval $(call fuzz_boot_target,$(t))))

$(FUZZ_DIR)/seeds-boot/.done: $(FUZZ_BOOT_SRC)/make_seeds.py
	@mkdir -p $(dir $@)
	@echo "  GEN  $(FUZZ_DIR)/seeds-boot"
	@python3 $(FUZZ_BOOT_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-boot
	@touch $@

.PHONY: fuzz-boot fuzz-boot-quick
fuzz-boot: $(addprefix fuzz-boot-,$(FUZZ_BOOT_TARGETS))
fuzz: fuzz-boot

ifeq ($(FUZZ_HAVE),yes)
fuzz-boot-quick: $(addprefix $(FUZZ_DIR)/fuzz-boot-,$(FUZZ_BOOT_TARGETS)) \
                 $(FUZZ_DIR)/seeds-boot/.done
	@for t in $(FUZZ_BOOT_TARGETS); do \
	    mkdir -p $(FUZZ_DIR)/crashes/boot-$$t; \
	    printf '  FUZZ boot-%-8s ' $$t; \
	    $(FUZZ_DIR)/fuzz-boot-$$t -quiet -corpus $(FUZZ_DIR)/seeds-boot/$$t -seed 1 \
	        -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 65536 \
	        -crashes $(FUZZ_DIR)/crashes/boot-$$t || exit 1; \
	done
else
fuzz-boot-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-boot-quick
