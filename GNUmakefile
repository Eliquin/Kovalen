# =============================================================================
# GNUmakefile - how to turn our source code into a bootable ISO file.
#
#   make        -> build kovalen.iso  (boot this in VMware)
#   make test   -> build a test ISO, boot it in QEMU without a window, run
#                  every kernel test, and report PASS or FAIL (twice: without
#                  and with an IOMMU)
#   make run    -> build and start it in QEMU (if you have QEMU installed)
#   make clean  -> delete everything that was built
#
# The steps are:
#   1. compile every .c file into a .o (object) file with gcc
#   2. assemble every .asm file into a .o file with nasm
#   3. link all .o files together into ONE program: build/kernel.elf
#   4. compile the user programs (user/) into separate ELF files
#   5. put kernel.elf + the programs + the Limine bootloader + limine.conf
#      into an ISO image. Limine loads the programs into memory as "modules"
#      for us, so the kernel can start them without a disk driver.
# =============================================================================

# Where the Limine bootloader files live. They are downloaded automatically
# the first time you run `make` (see the rule for $(LIMINE_DIR) below).
LIMINE_DIR := limine
# A fixed release (not the moving v9.x-binary branch): every clone builds
# the same ISO. Change it deliberately, then test.
LIMINE_VERSION := v9.6.7-binary

# -----------------------------------------------------------------------------
# Compiler flags. A kernel is NOT a normal program, so we must switch off
# many things the compiler normally assumes are available.
#
#   -Werror               every warning is an error: warnings are often bugs
#   -ffreestanding        no C standard library exists - we ARE the OS!
#   -fstack-protector-strong -mstack-protector-guard=global
#                         a secret "canary" before the return address of
#                         every function with an array: an overflow is
#                         caught before it returns (lib/stack_protector.c)
#   -fno-PIC -fno-PIE     our code lives at one fixed address
#   -fno-omit-frame-pointer
#                         keep the "frame pointer" (rbp) chain, so panic()
#                         can print a stack trace (which functions called
#                         which). Costs about 1% speed; worth it.
#   -mno-80387 ... -mno-sse2
#                         no floating point / SIMD instructions. Otherwise
#                         the interrupt code would have to save those
#                         registers too. Keeps things simple.
#   -mno-red-zone         an interrupt would overwrite the "red zone" (a
#                         scratch area below the stack pointer), so the
#                         compiler must not use it
#   -mcmodel=kernel       code is placed in the top 2 GiB of address space
#   -fcf-protection=none -fno-stack-clash-protection
#                         switch off two hardening features some distributions'
#                         gcc enables by default (endbr64 markers, stack probes):
#                         same code on every build machine, and nothing the
#                         kernel uses (no CET, no stack clash: guard pages)
#   -fno-tree-loop-distribute-patterns
#                         stop gcc from "optimising" our memset loop into a
#                         call to memset itself (endless recursion!)
#   -Isrc                 #include "mm/pmm.h" means src/mm/pmm.h
#   -MMD -MP              let gcc write down which headers each file uses,
#                         so changing a header rebuilds exactly the right files
# -----------------------------------------------------------------------------
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror \
          -ffreestanding -fstack-protector-strong -mstack-protector-guard=global \
          -fno-stack-check \
          -fno-PIC -fno-PIE -fno-omit-frame-pointer -m64 -march=x86-64 \
          -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -mno-red-zone -mcmodel=kernel \
          -fno-tree-loop-distribute-patterns \
          -fcf-protection=none -fno-stack-clash-protection \
          -Isrc -MMD -MP

# Linker flags: no standard library, and use OUR memory layout (linker.ld).
LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -T linker.ld

# REMEMBERING WHAT WENT INTO A LINK
# Make relinks a program when one of its prerequisites is NEWER than it.
# Deleting a source file makes nothing newer, so without help the old code
# would stay in kernel.elf (or libkovalen.a, or a folder program) forever.
# So each link also depends on a small "list file" naming its objects,
# rewritten - and so made newer - only when that list actually changes.
# Usage: $(call object_list,<list file>,<objects>) - returns the file name.
object_list = $(shell mkdir -p $(dir $(1)) && \
                printf '%s\n' $(sort $(2)) > $(1).new && \
                { cmp -s $(1).new $(1) && rm -f $(1).new || mv -f $(1).new $(1); })$(1)

# Every .c and .asm file anywhere under src/ is part of the kernel.
C_SOURCES   := $(shell find src -name '*.c')
ASM_SOURCES := $(shell find src -name '*.asm')
OBJECTS     := $(patsubst src/%.c,build/obj/%.o,$(C_SOURCES)) \
               $(patsubst src/%.asm,build/obj/%.asm.o,$(ASM_SOURCES))

# -----------------------------------------------------------------------------
# User programs. They are ordinary (if small) C programs, compiled for ring 3:
#   - no -mcmodel=kernel: they live at 0x400000, in the lower half
#   - floating point and SSE are allowed: the kernel saves those registers
#     for each program
#   - -Iuser/include for kovalen.h, the user library; -Iuser for the
#     graphics library's headers ("gfx/gfx.h", "look/look.h", ...)
# They share a few files with the kernel: the ABI headers (src/abi/), the
# string functions and the printf formatter (src/lib/), compiled again with
# these flags.
# -----------------------------------------------------------------------------
USER_CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror \
               -ffreestanding -fno-stack-protector -fno-stack-check \
               -fno-PIC -fno-PIE -fno-omit-frame-pointer -m64 -march=x86-64 \
               -fno-tree-loop-distribute-patterns \
               -fcf-protection=none -fno-stack-clash-protection \
               -Isrc -Iuser/include -Iuser -MMD -MP
USER_LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -T user/user.ld

# The user library is an ARCHIVE (libkovalen.a): a bundle of object files
# from which the linker takes only those a program needs. A program that
# never draws doesn't carry the graphics code and its ~250 KB of fonts.
# crt0 (the program's entry point) is linked separately: every program
# needs it, and nothing in a program calls it by name.
USER_CRT0        := build/user/lib/crt0.asm.o
USER_LIB_OBJECTS := $(patsubst user/lib/%.c,build/user/lib/%.o,$(wildcard user/lib/*.c)) \
                    build/user/lib/string.o build/user/lib/format.o \
                    build/user/lib/line_edit.o build/user/lib/key_names.o \
                    build/user/lib/time.o build/user/lib/dns.o build/user/lib/sha256.o \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/gfx/*.c user/gfx/fonts/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/wm/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/look/*.c))
USER_LIB         := build/user/libkovalen.a
# A program is either one file (user/programs/hello.c) or, when it is big,
# a folder of files (user/programs/desktop/*.c) linked together.
SINGLE_PROGRAMS := $(basename $(notdir $(wildcard user/programs/*.c)))
FOLDER_PROGRAMS := $(patsubst user/programs/%/,%,$(sort $(dir $(wildcard user/programs/*/*.c))))
PROGRAMS     := $(sort $(SINGLE_PROGRAMS) $(FOLDER_PROGRAMS))
FOLDER_PROGRAM_OBJECTS := $(patsubst user/programs/%.c,build/user/programs/%.o,\
                            $(wildcard user/programs/*/*.c))
# Pictures for the graphical programs (icons, wallpaper), shown as /res.
# Made by tools/make_resources.py; the BMP files are committed.
RESOURCES    := $(sort $(wildcard res/*.bmp))
# Default settings, shown as /res/defaults (see user/include/settings.h).
DEFAULTS     := $(sort $(wildcard res/defaults/*.conf))
# Wi-Fi firmware (Intel AX201), shown as /boot/firmware. It is NOT in git:
# tools/fetch_firmware.sh downloads it, with checked hashes, into
# firmware/ (git-ignored). Without it the ISO still builds, and the Wi-Fi
# driver says "firmware missing". Intel's licence goes along with it.
FIRMWARE     := $(sort $(wildcard firmware/*.ucode))
ifneq ($(FIRMWARE),)
FIRMWARE     += $(wildcard firmware/LICENCE.iwlwifi_firmware)
endif
PROGRAM_ELFS := $(addprefix build/user/bin/,$(PROGRAMS))

.PHONY: all test test-plain test-iommu hw-matrix run clean distclean
# Keep the intermediate object files (make would delete them otherwise).
.SECONDARY:

all: kovalen.iso

# --- step 1: C file -> object file ------------------------------------------
build/obj/%.o: src/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $<"
	@gcc $(CFLAGS) -c $< -o $@

# The build date shown on the boot screen (src/boot/build_info.c). That one
# file is compiled with the date, and again whenever any other part of the
# kernel was recompiled - so the date is that of the last real change, and
# running `make` on an unchanged tree still does nothing.
# SOURCE_DATE_EPOCH (if set) makes the date reproducible, as for any other
# reproducible build; otherwise it is the time of building.
BUILD_DATE = $(shell date -u $(if $(SOURCE_DATE_EPOCH),-d @$(SOURCE_DATE_EPOCH)) '+%Y-%m-%d %H:%M UTC')
#
# The kernel's name (PLAN.md section 6, "Versioning"): an element of the
# periodic table, then how many commits the repository has. The element
# changes only when the owner decides (edit KERNEL_ELEMENT; American
# spelling); the number rises by itself with every commit. Without git
# (a copied tree) the number is 0. build/kernel_name.txt is rewritten only
# when the name changes, so a new commit rebuilds build_info.o and nothing
# else.
KERNEL_ELEMENT := Helium
KERNEL_COMMITS = $(shell git rev-list --count HEAD 2>/dev/null || echo 0)
KERNEL_NAME = $(KERNEL_ELEMENT)-$(KERNEL_COMMITS)
build/kernel_name.txt: FORCE
	@mkdir -p build
	@echo "$(KERNEL_NAME)" | cmp -s - $@ || echo "$(KERNEL_NAME)" > $@

build/obj/boot/build_info.o: src/boot/build_info.c build/kernel_name.txt \
                             $(filter-out build/obj/boot/build_info.o,$(OBJECTS)) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< ($(shell cat build/kernel_name.txt), $(BUILD_DATE))"
	@gcc $(CFLAGS) -DKOVALEN_BUILD_DATE='"$(BUILD_DATE)"' \
	    -DKOVALEN_KERNEL_NAME='"$(shell cat build/kernel_name.txt)"' -c $< -o $@

# --- step 2: assembly file -> object file -----------------------------------
build/obj/%.asm.o: src/%.asm GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  ASM  $<"
	@nasm -f elf64 -g $< -o $@

# --- step 3: link everything into the kernel program ------------------------
KERNEL_OBJECT_LIST := $(call object_list,build/lists/kernel,$(OBJECTS))

build/kernel.elf: $(OBJECTS) linker.ld $(KERNEL_OBJECT_LIST)
	@echo "  LD   $@"
	@ld $(LDFLAGS) $(OBJECTS) -o $@

# --- step 4: user programs -------------------------------------------------
build/user/lib/%.o: user/lib/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

build/user/lib/%.o: src/lib/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

build/user/wm/%.o: user/wm/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

build/user/look/%.o: user/look/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

build/user/gfx/%.o: user/gfx/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

USER_LIB_OBJECT_LIST := $(call object_list,build/lists/libkovalen,$(USER_LIB_OBJECTS))

$(USER_LIB): $(USER_LIB_OBJECTS) $(USER_LIB_OBJECT_LIST)
	@echo "  AR   $@"
	@rm -f $@
	@ar rcs $@ $(USER_LIB_OBJECTS)

build/user/lib/crt0.asm.o: user/lib/crt0.asm GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  ASM  $<"
	@nasm -f elf64 -g $< -o $@

build/user/programs/%.o: user/programs/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $<"
	@gcc $(USER_CFLAGS) -c $< -o $@

build/user/bin/%: build/user/programs/%.o $(USER_CRT0) $(USER_LIB) user/user.ld
	@mkdir -p $(dir $@)
	@echo "  LD   $@"
	@ld $(USER_LDFLAGS) $(USER_CRT0) $< $(USER_LIB) -o $@

# A folder program: every .c file in its folder, linked together.
define folder_program
build/user/bin/$(1): $(patsubst user/programs/%.c,build/user/programs/%.o,\
                       $(wildcard user/programs/$(1)/*.c)) $(USER_CRT0) $(USER_LIB) user/user.ld \
                     $(call object_list,build/lists/program-$(1),\
                       $(patsubst user/programs/%.c,build/user/programs/%.o,\
                         $(wildcard user/programs/$(1)/*.c)))
	@mkdir -p $$(dir $$@)
	@echo "  LD   $$@"
	@ld $(USER_LDFLAGS) $(USER_CRT0) $$(filter build/user/programs/%.o,$$^) $(USER_LIB) -o $$@
endef
$(foreach program,$(FOLDER_PROGRAMS),$(eval $(call folder_program,$(program))))

# Music's self-test embeds sound files with .incbin (testdata.c): rebuild
# it when one of them changes.
build/user/programs/music/testdata.o: $(wildcard user/programs/music/testdata/*)

# The Limine configuration with one "module_path" line per program and per
# resource, so the bootloader loads them all (see src/proc/programs.h).
# limine.conf may have several entries (normal, console only); every one
# gets the full list, right after its kernel "path:" line.
define make_conf
	@mkdir -p build
	@rm -f $(2).modules
	@for program in $(PROGRAMS); do \
	    echo "    module_path: boot():/boot/bin/$$program" >> $(2).modules; \
	done
	@for resource in $(notdir $(RESOURCES)); do \
	    echo "    module_path: boot():/boot/res/$$resource" >> $(2).modules; \
	done
	@for defaults in $(notdir $(DEFAULTS)); do \
	    echo "    module_path: boot():/boot/res/defaults/$$defaults" >> $(2).modules; \
	done
	@for firmware in $(notdir $(FIRMWARE)); do \
	    echo "    module_path: boot():/boot/firmware/$$firmware" >> $(2).modules; \
	done
	@touch $(2).modules
	@awk -v modules=$(2).modules \
	    '{ print } /^[ \t]*path:[ \t]*boot\(\):\/boot\/kernel\.elf/ \
	       { while ((getline line < modules) > 0) print line; close(modules) }' \
	    $(1) > $(2)
	@rm -f $(2).modules
endef

# Which firmware files there are: rewritten only when the list changes, so
# deleting firmware/ also rebuilds the ISOs (without it).
build/firmware.list: FORCE
	@mkdir -p build
	@echo "$(notdir $(FIRMWARE))" | cmp -s - $@ || echo "$(notdir $(FIRMWARE))" > $@
.PHONY: FORCE
FORCE:

build/limine.conf: limine.conf GNUmakefile $(PROGRAM_ELFS) $(RESOURCES) $(DEFAULTS) $(FIRMWARE) build/firmware.list
	$(call make_conf,limine.conf,$@)

build/limine-test.conf: tests/limine-test.conf GNUmakefile $(PROGRAM_ELFS) $(RESOURCES) $(DEFAULTS) $(FIRMWARE) build/firmware.list
	$(call make_conf,tests/limine-test.conf,$@)

# --- download Limine (the bootloader) once ----------------------------------
# We use a prebuilt "binary" release (LIMINE_VERSION), so nothing has to be compiled except
# the small `limine` helper tool that makes the ISO bootable from a hard disk.
$(LIMINE_DIR):
	git clone https://github.com/limine-bootloader/limine.git \
	    --branch=$(LIMINE_VERSION) --depth=1 $(LIMINE_DIR)
	$(MAKE) -C $(LIMINE_DIR)

# --- step 5: build a bootable ISO -------------------------------------------
# make_iso(config file, output iso): the normal ISO and the test ISO contain
# the SAME kernel; only limine.conf differs. Each ISO is staged in its OWN
# folder (build/iso_root-<name>), so `make -j` can build several at once
# without one rule deleting the files another is packing (the test one passes "selftest"
# on the kernel command line).
# The ISO works on both old-style BIOS and modern UEFI firmware, so it does
# not matter which firmware type you pick for your VMware virtual machine.
iso_root_of = build/iso_root-$(basename $(notdir $(1)))

define make_iso
	@echo "  ISO  $(2)"
	@rm -rf $(call iso_root_of,$(2))
	@mkdir -p $(call iso_root_of,$(2))/boot/limine $(call iso_root_of,$(2))/boot/bin $(call iso_root_of,$(2))/boot/res \
	          $(call iso_root_of,$(2))/EFI/BOOT
	@cp build/kernel.elf $(call iso_root_of,$(2))/boot/kernel.elf
	@cp $(PROGRAM_ELFS) $(call iso_root_of,$(2))/boot/bin/
	$(if $(RESOURCES),@cp $(RESOURCES) $(call iso_root_of,$(2))/boot/res/)
	$(if $(DEFAULTS),@mkdir -p $(call iso_root_of,$(2))/boot/res/defaults && \
	    cp $(DEFAULTS) $(call iso_root_of,$(2))/boot/res/defaults/)
	$(if $(FIRMWARE),@mkdir -p $(call iso_root_of,$(2))/boot/firmware && \
	    cp $(FIRMWARE) $(call iso_root_of,$(2))/boot/firmware/)
	@cp $(1) $(call iso_root_of,$(2))/boot/limine/limine.conf
	@cp $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin \
	   $(LIMINE_DIR)/limine-uefi-cd.bin $(call iso_root_of,$(2))/boot/limine/
	@cp $(LIMINE_DIR)/BOOTX64.EFI $(call iso_root_of,$(2))/EFI/BOOT/
	@xorriso -as mkisofs -R -r -J \
	    -b boot/limine/limine-bios-cd.bin \
	    -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
	    -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
	    -efi-boot-part --efi-boot-image --protective-msdos-label \
	    $(call iso_root_of,$(2)) -o $(2) 2>/dev/null
	@./$(LIMINE_DIR)/limine bios-install $(2) >/dev/null 2>&1
endef

kovalen.iso: build/kernel.elf build/limine.conf $(PROGRAM_ELFS) $(RESOURCES) $(DEFAULTS) $(FIRMWARE) build/firmware.list | $(LIMINE_DIR)
	$(call make_iso,build/limine.conf,$@)

build/kovalen-test.iso: build/kernel.elf build/limine-test.conf $(PROGRAM_ELFS) $(RESOURCES) $(DEFAULTS) $(FIRMWARE) build/firmware.list | $(LIMINE_DIR)
	$(call make_iso,build/limine-test.conf,$@)

# --- automated tests ---------------------------------------------------------
# Boots the test ISO in QEMU with no window. The kernel runs all its tests,
# writes the results to the serial port, then tells QEMU to quit through the
# "isa-debug-exit" device. See tests/run-tests.sh for the details.
# Twice: on a plain PC with no IOMMU (as VMware and most virtual machines),
# then on a q35 machine behind an Intel VT-d IOMMU (TEST_IOMMU=1), where
# every driver must work with DMA isolation on. `make test-plain` and
# `make test-iommu` run one of them.
test: test-plain test-iommu host-tests

test-plain: build/kovalen-test.iso
	tests/run-tests.sh build/kovalen-test.iso

# (After test-plain when both run: they share the disk images in build/.)
test-iommu: build/kovalen-test.iso | $(if $(filter test,$(MAKECMDGOALS)),test-plain)
	TEST_IOMMU=1 tests/run-tests.sh build/kovalen-test.iso

# Host-side fuzzing of the disk, partition, USB and ELF parsers; adds
# fuzz-check-storage to `make test` and the `make fuzz` target.
include tools/fuzz/storage/fuzz.mk

# --- host tests: kernel library code checked on the build machine ---------
# tests/host/string_test.c checks memcpy/memmove/memset (src/lib/string.c)
# against byte loops, for both of string.c's paths: with SSE2 (as user
# programs get it) and without (as the kernel does). Every symbol of the
# library copy gets an lo_ prefix, so it can't clash with the host's libc.
HOST_STRING_VARIANTS := sse2 nosse
build/host/string-%.o: src/lib/string.c src/lib/string.h GNUmakefile
	@mkdir -p $(dir $@)
	@gcc -std=gnu11 -O2 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
	    -fno-stack-protector -fno-PIC -Isrc \
	    $(if $(filter nosse,$*),-mno-sse -mno-sse2,-msse2) -c $< -o $@.tmp
	@objcopy --prefix-symbols=lo_ $@.tmp $@ && rm -f $@.tmp
build/host/string_test-%: tests/host/string_test.c build/host/string-%.o
	@gcc -std=gnu11 -O2 -Wall -Wextra -Werror -no-pie $^ -o $@

.PHONY: host-tests
host-tests: $(addprefix build/host/string_test-,$(HOST_STRING_VARIANTS))
	@for v in $(HOST_STRING_VARIANTS); do \
	    printf '==> host check (%s): ' $$v; build/host/string_test-$$v || exit 1; done

# --- host fuzzers for the network stack --------------------------------------
# tools/fuzz/net/fuzz.mk: the kernel's network code built for this machine
# with the sanitizers. make test runs each target for a few seconds;
# make fuzz (or make fuzz-net) for minutes.
include tools/fuzz/net/fuzz.mk
test: fuzz-net-quick
fuzz: fuzz-net

# --- the hardware matrix -----------------------------------------------------
# Boots the NORMAL kernel (desktop session and all) on many virtual machines
# - little and lots of RAM, BIOS and UEFI, no ACPI, no PS/2, no screen, odd
# disks, ... - and checks each boots and ends up in the desktop, or in the
# console for the right reason. See tests/hw-matrix.sh.
# Its ISOs differ from kovalen.iso only in limine.conf: no menu timeout,
# and a choice of entry or a missing desktop program.
build/limine-matrix.conf: build/limine.conf
	@sed 's/^timeout:.*/timeout: 0/' $< > $@
build/limine-matrix-console.conf: build/limine-matrix.conf
	@{ echo "default_entry: 2"; cat $<; } > $@
build/limine-matrix-nodesktop.conf: build/limine-matrix.conf
	@grep -v 'boot/bin/desktop$$' $< > $@

# One rule for all three ISOs (they always change together).
build/kovalen-matrix.stamp: build/limine-matrix.conf build/limine-matrix-console.conf \
                            build/limine-matrix-nodesktop.conf build/kernel.elf \
                            $(PROGRAM_ELFS) $(RESOURCES) $(DEFAULTS) $(FIRMWARE) build/firmware.list | $(LIMINE_DIR)
	$(call make_iso,build/limine-matrix.conf,build/kovalen-matrix.iso)
	$(call make_iso,build/limine-matrix-console.conf,build/kovalen-matrix-console.iso)
	$(call make_iso,build/limine-matrix-nodesktop.conf,build/kovalen-matrix-nodesktop.iso)
	@touch $@

hw-matrix: build/kovalen-matrix.stamp
	tests/hw-matrix.sh

# --- optional: try it in QEMU instead of VMware -----------------------------
# -serial stdio shows the serial port output in your terminal.
run: kovalen.iso
	qemu-system-x86_64 -M pc -m 256M -cdrom kovalen.iso -serial stdio

clean:
	rm -rf build kovalen.iso

distclean: clean
	rm -rf $(LIMINE_DIR)

# Header dependencies written by gcc -MMD (ignored if they don't exist yet).
-include $(OBJECTS:.o=.d) $(USER_LIB_OBJECTS:.o=.d) \
         $(patsubst %,build/user/programs/%.d,$(SINGLE_PROGRAMS)) \
         $(FOLDER_PROGRAM_OBJECTS:.o=.d)
