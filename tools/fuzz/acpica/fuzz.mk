# tools/fuzz/acpica/fuzz.mk - host-side fuzzing of ACPICA's AML interpreter
# (src/drivers/acpica, the files the kernel runs), included by the
# GNUmakefile after the storage fuzzers, whose FUZZ_* settings and
# tools/fuzz/driver.c it uses.
#
#   make fuzz-aml-quick   the seed replayed; part of `make test`
#   make fuzz-aml         FUZZ_TIME seconds (default 300)
#
# fuzz_aml.c stands in for Kovalen's OS layer (fake memory, ports, PCI
# and time) and loads each input as an SSDT, evaluates everything it
# defines and unloads it. ACPICA is compiled once into build/fuzz/obj/acpica
# (with coverage), against this folder's platform header (include/), not
# the kernel's. The seed is the KTEST SSDT (tests/acpi/ktest-ssdt.aml,
# kept in git with its source); crashes land in build/fuzz/crashes/aml.

FUZZ_AML_SRC   := tools/fuzz/acpica
FUZZ_AML_C     := $(wildcard src/drivers/acpica/source/components/*/*.c)
FUZZ_AML_OBJS  := $(patsubst src/drivers/acpica/source/components/%.c,$(FUZZ_DIR)/obj/acpica/%.o,$(FUZZ_AML_C))
FUZZ_AML_FLAGS := -I$(FUZZ_AML_SRC)/include -Isrc/drivers/acpica/source/include \
                  -Wno-unused-parameter -Wno-implicit-fallthrough -Wno-sign-compare \
                  -Wno-missing-field-initializers -Wno-format-truncation -Wno-unused-but-set-variable \
                  -fno-sanitize=alignment
# (ACPICA reads unaligned fields on purpose where the CPU allows it, as x86
# does: ACPI_MISALIGNMENT_NOT_SUPPORTED is not defined for the kernel either.)
FUZZ_AML_HDRS  := $(wildcard src/drivers/acpica/source/include/*.h src/drivers/acpica/source/include/platform/*.h) \
                  $(FUZZ_AML_SRC)/include/aclinux.h $(FUZZ_AML_SRC)/fuzz.mk

$(FUZZ_DIR)/obj/acpica/%.o: src/drivers/acpica/source/components/%.c $(FUZZ_AML_HDRS)
	@mkdir -p $(dir $@)
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_AML_FLAGS) -c $< -o $@

$(FUZZ_DIR)/fuzz-aml: $(FUZZ_AML_SRC)/fuzz_aml.c $(FUZZ_AML_OBJS) $(FUZZ_DIR)/obj/driver.o
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_AML_FLAGS) $(FUZZ_AML_SRC)/fuzz_aml.c \
	    $(FUZZ_AML_OBJS) $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/seeds-aml/.done: tests/acpi/ktest-ssdt.aml
	@mkdir -p $(dir $@)
	@cp tests/acpi/ktest-ssdt.aml $(FUZZ_DIR)/seeds-aml/ktest-ssdt.aml
	@touch $@

.PHONY: fuzz-aml fuzz-aml-quick
fuzz-aml: $(FUZZ_DIR)/fuzz-aml $(FUZZ_DIR)/seeds-aml/.done
	@mkdir -p $(FUZZ_DIR)/corpus/aml $(FUZZ_DIR)/crashes/aml
	$(FUZZ_DIR)/fuzz-aml -corpus $(FUZZ_DIR)/seeds-aml -corpus $(FUZZ_DIR)/corpus/aml \
	    -save $(FUZZ_DIR)/corpus/aml -crashes $(FUZZ_DIR)/crashes/aml \
	    -max_len 65536 -timeout 20 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-aml

# The check in `make test` only replays the seed (the KTEST SSDT: load,
# every method, Notify, unload) under the sanitizers: mutating finds
# ACPICA's own null-pointer reads on malformed AML within seconds (debt
# K181), which would fail every run until upstream fixes them. The long
# run (make fuzz-aml) is for looking at those and for finding new ones.
ifeq ($(FUZZ_HAVE),yes)
fuzz-aml-quick: $(FUZZ_DIR)/fuzz-aml $(FUZZ_DIR)/seeds-aml/.done
	@printf '  FUZZ aml      '
	@$(FUZZ_DIR)/fuzz-aml $(FUZZ_DIR)/seeds-aml/ktest-ssdt.aml
else
fuzz-aml-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-aml-quick
