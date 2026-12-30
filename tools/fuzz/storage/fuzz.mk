# tools/fuzz/storage/fuzz.mk - host-side fuzzing of everything that reads
# disks and devices (included by the GNUmakefile).
#
# The real kernel sources (file systems, partition tables, encrypted
# volume headers, USB descriptor, HID and SCSI parsers, NVMe and SATA
# disks' Identify answers and SMART page, the ELF loader,
# the ACPI table walkers, the SMBIOS parser, the shell's line editor and
# the power kit's model: PCI configuration space, battery readings)
# are compiled for the host with
# AddressSanitizer and UndefinedBehaviorSanitizer, and linked with
# shim.c (the few kernel services they call) and tools/fuzz/driver.c (a
# small coverage-guided mutation fuzzer; libFuzzer is not needed).
#
#   make fuzz-check-storage   every target for a few seconds; part of `make test`
#   make fuzz                 every target for FUZZ_TIME seconds (default 300)
#   make fuzz-storage-TARGET  one target, e.g. make fuzz-storage-fat FUZZ_TIME=600
#
# Seeds are generated (make_seeds.py), never kept in git. Inputs a long
# run found new coverage with stay in build/fuzz/corpus/TARGET (between
# runs); crashing inputs land in build/fuzz/crashes/TARGET, and running a
# fuzzer with a file argument replays it:
#   build/fuzz/fuzz-fat build/fuzz/crashes/fat/crash-...
# A target that keeps state between inputs may need the inputs before a
# crash (K37): the crash message gives the line that replays the whole
# run (-seed N -runs M, same corpus), and -fork runs each input in a
# fresh child process, so what crashes there crashes from its file alone
# (tools/fuzz/driver.c, "STATE BETWEEN INPUTS"; checked by
# tests/host/fuzz-driver-test.sh in `make host-tests`).
#
# The compiler is gcc by default (the kernel's compiler, whose sanitizer
# runtime ships with it); FUZZ_CC=clang works too where clang's runtime
# is installed. Without a working sanitizer runtime the check is skipped
# with a note, so a machine without one can still run `make test`.

FUZZ_CC      ?= gcc
FUZZ_TIME    ?= 300
FUZZ_CHECK_TIME ?= 3
FUZZ_DIR     := build/fuzz
FUZZ_SRC     := tools/fuzz/storage
FUZZ_SAN     := -fsanitize=address,undefined -fno-sanitize-recover=all
FUZZ_BASE    := -g -O1 -std=gnu11 -fno-omit-frame-pointer -Isrc -I$(FUZZ_SRC) \
                -D_GNU_SOURCE -DKOVALEN_HOST_FUZZ $(FUZZ_SAN) -Wall -Wno-unused-function
# Code under test is instrumented for coverage; the driver and shim are not
# (their edges would only be noise for the coverage guidance). gcc knows
# trace-pc, clang the finer trace-pc-guard; driver.c takes either.
FUZZ_COV     := $(if $(findstring clang,$(shell $(FUZZ_CC) --version 2>/dev/null | head -n 1)),\
                  -fsanitize-coverage=trace-pc-guard,-fsanitize-coverage=trace-pc)
FUZZ_HAVE    := $(shell printf 'int main(void){return 0;}' | \
                  $(FUZZ_CC) $(FUZZ_SAN) -x c - -o /dev/null 2>/dev/null && echo yes)

FUZZ_TARGETS := fat exfat ntfs ext4 ptable crypt hid usb elf acpi line_edit smbios nvme ahci
# G6 power kit: configuration space, battery readings, RAPL registers.
FUZZ_TARGETS += power
FUZZ_SRCS_power := drivers/power/power_model.c
FUZZ_HARNESS_power := fuzz_power.c
FUZZ_MAXLEN_power := 4096

FUZZ_SRCS_fat    := fs/fat.c lib/unicode.c lib/time.c lib/format.c lib/crc32.c
FUZZ_SRCS_exfat  := fs/exfat.c lib/unicode.c lib/time.c lib/format.c
FUZZ_SRCS_ntfs   := fs/ntfs.c lib/unicode.c lib/time.c lib/format.c
FUZZ_SRCS_ext4   := fs/ext4.c fs/ext4_journal.c fs/ext4_alloc.c fs/ext4_write.c fs/ext4_htree.c fs/ext4_grow.c \
                    fs/ext4_mkfs.c fs/ext4_fsck.c lib/crc32.c lib/format.c
FUZZ_SRCS_ptable := block/ptable.c block/partition.c block/bootdisk.c lib/unicode.c lib/format.c lib/crc32.c
FUZZ_SRCS_crypt  := block/crypt.c lib/sha256.c
FUZZ_SRCS_hid    := drivers/usb/hid.c
FUZZ_SRCS_usb    := lib/format.c lib/crc32.c drivers/power/power_activity.c
FUZZ_SRCS_elf    := proc/elf.c lib/program_note.c
FUZZ_SRCS_acpi   := drivers/acpi.c lib/format.c
FUZZ_SRCS_line_edit := lib/line_edit.c lib/format.c
FUZZ_SRCS_smbios := drivers/sensors/smbios.c
FUZZ_SRCS_nvme   := drivers/nvme_identify.c
FUZZ_SRCS_ahci   := drivers/ahci_identify.c
FUZZ_HARNESS_fat    := fuzz_fs.c
FUZZ_HARNESS_exfat  := fuzz_fs.c
FUZZ_HARNESS_ntfs   := fuzz_fs.c
FUZZ_HARNESS_ext4   := fuzz_fs.c
FUZZ_HARNESS_ptable := fuzz_ptable.c
FUZZ_HARNESS_crypt  := fuzz_crypt.c
FUZZ_HARNESS_hid    := fuzz_hid.c
FUZZ_HARNESS_usb    := fuzz_usb.c
FUZZ_HARNESS_elf    := fuzz_elf.c
FUZZ_HARNESS_acpi   := fuzz_acpi.c
FUZZ_HARNESS_line_edit := fuzz_line_edit.c
FUZZ_HARNESS_smbios := fuzz_smbios.c
FUZZ_HARNESS_nvme   := fuzz_nvme.c
FUZZ_HARNESS_ahci   := fuzz_ahci.c
FUZZ_DEFS_fat    := -DFS_KIND=0
FUZZ_DEFS_exfat  := -DFS_KIND=1
FUZZ_DEFS_ntfs   := -DFS_KIND=2
FUZZ_DEFS_ext4   := -DFS_KIND=3
# The largest input each target takes: the sparse images are capped by
# shim.c, the rest are small by nature.
FUZZ_MAXLEN_fat    := 262144
FUZZ_MAXLEN_exfat  := 262144
FUZZ_MAXLEN_ntfs   := 262144
FUZZ_MAXLEN_ext4   := 262144
FUZZ_MAXLEN_ptable := 131072
FUZZ_MAXLEN_crypt  := 8193
FUZZ_MAXLEN_hid    := 4096
FUZZ_MAXLEN_usb    := 65536
FUZZ_MAXLEN_elf    := 65536
FUZZ_MAXLEN_acpi   := 65536
FUZZ_MAXLEN_line_edit := 8192
FUZZ_MAXLEN_smbios := 65536
FUZZ_MAXLEN_nvme   := 4101
FUZZ_MAXLEN_ahci   := 512

FUZZ_DEPS := $(wildcard src/*/*.h src/*/*/*.h) $(FUZZ_SRC)/shim.h $(FUZZ_SRC)/fuzz.mk

$(FUZZ_DIR)/obj/driver.o: tools/fuzz/driver.c $(FUZZ_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $< (fuzz)"
	@$(FUZZ_CC) $(FUZZ_BASE) -c $< -o $@

$(FUZZ_DIR)/obj/shim.o: $(FUZZ_SRC)/shim.c $(FUZZ_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $< (fuzz)"
	@$(FUZZ_CC) $(FUZZ_BASE) -c $< -o $@

# One fuzzer: harness and code under test in one clang call, so each
# target can have its own -D flags without a forest of object files.
define fuzz_target
$(FUZZ_DIR)/fuzz-$(1): $(FUZZ_SRC)/$(FUZZ_HARNESS_$(1)) $(addprefix src/,$(FUZZ_SRCS_$(1))) \
                       $(FUZZ_DIR)/obj/driver.o $(FUZZ_DIR)/obj/shim.o $(FUZZ_DEPS) \
                       $(if $(filter usb,$(1)),src/drivers/usb/xhci.c src/drivers/usb/msc.c)
	@mkdir -p $$(dir $$@)
	@echo "  CC   $$@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_DEFS_$(1)) $(FUZZ_SRC)/$(FUZZ_HARNESS_$(1)) \
	    $(addprefix src/,$(FUZZ_SRCS_$(1))) $(FUZZ_DIR)/obj/driver.o $(FUZZ_DIR)/obj/shim.o -o $$@

.PHONY: fuzz-storage-$(1)
fuzz-storage-$(1): $(FUZZ_DIR)/fuzz-$(1) $(FUZZ_DIR)/seeds/.done
	@mkdir -p $(FUZZ_DIR)/corpus/$(1) $(FUZZ_DIR)/crashes/$(1)
	$(FUZZ_DIR)/fuzz-$(1) -corpus $(FUZZ_DIR)/seeds/$(1) -corpus $(FUZZ_DIR)/corpus/$(1) \
	    -save $(FUZZ_DIR)/corpus/$(1) -crashes $(FUZZ_DIR)/crashes/$(1) \
	    -max_len $(FUZZ_MAXLEN_$(1)) -time $(FUZZ_TIME) -runs 0
endef
$(foreach t,$(FUZZ_TARGETS),$(eval $(call fuzz_target,$(t))))

$(FUZZ_DIR)/seeds/.done: $(FUZZ_SRC)/make_seeds.py
	@rm -rf $(FUZZ_DIR)/seeds
	@echo "  GEN  $(FUZZ_DIR)/seeds"
	@python3 $(FUZZ_SRC)/make_seeds.py $(FUZZ_DIR)/seeds
	@touch $@

.PHONY: fuzz fuzz-check-storage
fuzz: $(addprefix fuzz-storage-,$(FUZZ_TARGETS))

# The short run in `make test`: generated seeds only, a fixed random seed
# (so a failure repeats), a few seconds per target. It finds regressions
# that the seeds' neighbourhood reaches; the long runs find the rest.
ifeq ($(FUZZ_HAVE),yes)
fuzz-check-storage: $(addprefix $(FUZZ_DIR)/fuzz-,$(FUZZ_TARGETS)) $(FUZZ_DIR)/seeds/.done
	@for t in $(FUZZ_TARGETS); do \
	    mkdir -p $(FUZZ_DIR)/crashes/$$t; \
	    printf '  FUZZ %-8s ' $$t; \
	    $(FUZZ_DIR)/fuzz-$$t -quiet -corpus $(FUZZ_DIR)/seeds/$$t -seed 1 \
	        -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 262144 \
	        -crashes $(FUZZ_DIR)/crashes/$$t || exit 1; \
	done
else
fuzz-check-storage:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-check-storage

# The ext4 driver's writing, checked against Linux's e2fsck on the host
# (tools/fuzz/storage/ext4_check.c): every operation on new volumes, then
# a workload cut short by "power cuts" at many places. Needs e2fsck for
# the full check (without it, only the driver's own checks run).
EXT4_CUTS ?= 200
EXT4_CHECK_E2FSCK := $(firstword $(wildcard /sbin/e2fsck /usr/sbin/e2fsck))
$(FUZZ_DIR)/ext4-check: $(FUZZ_SRC)/ext4_check.c $(addprefix src/,$(FUZZ_SRCS_ext4)) \
                        $(FUZZ_DIR)/obj/shim.o $(FUZZ_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_SRC)/ext4_check.c $(addprefix src/,$(FUZZ_SRCS_ext4)) \
	    $(FUZZ_DIR)/obj/shim.o -o $@

.PHONY: ext4-host-check
ifeq ($(FUZZ_HAVE),yes)
ext4-host-check: $(FUZZ_DIR)/ext4-check
	@mkdir -p $(FUZZ_DIR)/ext4-check.out
	@E2FSCK=$(EXT4_CHECK_E2FSCK) $(FUZZ_DIR)/ext4-check $(FUZZ_DIR)/ext4-check.out $(EXT4_CUTS)
	@if [ -s build/test-ext4-disk.img ]; then \
	    E2FSCK=$(EXT4_CHECK_E2FSCK) $(FUZZ_DIR)/ext4-check --linux build/test-ext4-disk.img \
	        $(FUZZ_DIR)/ext4-check.out; \
	else \
	    echo "  (no build/test-ext4-disk.img: Linux-made volumes skipped; make test builds it)"; \
	fi
else
ext4-host-check:
	@echo "  ext4 host check skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif
