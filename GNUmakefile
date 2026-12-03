# =============================================================================
# GNUmakefile - how to turn our source code into a bootable ISO file.
#
#   make        -> build learnos.iso  (boot this in VMware)
#   make run    -> build and start it in QEMU (if you have QEMU installed)
#   make clean  -> delete everything that was built
#
# The steps are:
#   1. compile every .c file into a .o (object) file with gcc
#   2. assemble every .asm file into a .o file with nasm
#   3. link all .o files together into ONE program: build/kernel.elf
#   4. put kernel.elf + the Limine bootloader + limine.conf into an ISO image
# =============================================================================

# Where the Limine bootloader files live. They are downloaded automatically
# the first time you run `make` (see the rule for $(LIMINE_DIR) below).
LIMINE_DIR := limine

# -----------------------------------------------------------------------------
# Compiler flags. A kernel is NOT a normal program, so we must switch off
# many things the compiler normally assumes are available.
# -----------------------------------------------------------------------------
#
#   -ffreestanding        no C standard library exists - we ARE the OS!
#   -fno-stack-protector  the stack protector needs library support we lack
#   -fno-PIC -fno-PIE     our code lives at one fixed address
#   -mno-80387 ... -mno-sse2
#                         no floating point / SIMD instructions. Otherwise
#                         the interrupt code would have to save those
#                         registers too. Keeps things simple.
#   -mno-red-zone         an interrupt would overwrite the "red zone" (a
#                         scratch area below the stack pointer), so the
#                         compiler must not use it
#   -mcmodel=kernel       code is placed in the top 2 GiB of address space
#   -fno-tree-loop-distribute-patterns
#                         stop gcc from "optimising" our memset loop into a
#                         call to memset itself (endless recursion!)
# -----------------------------------------------------------------------------
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-protector -fno-stack-check \
          -fno-PIC -fno-PIE -m64 -march=x86-64 \
          -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -mno-red-zone -mcmodel=kernel \
          -fno-tree-loop-distribute-patterns

# Linker flags: no standard library, and use OUR memory layout (linker.ld).
LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -T linker.ld

# Every .c and .asm file in src/ is part of the kernel.
C_SOURCES   := $(wildcard src/*.c)
ASM_SOURCES := $(wildcard src/*.asm)
OBJECTS     := $(patsubst src/%.c,build/%.o,$(C_SOURCES)) \
               $(patsubst src/%.asm,build/%.asm.o,$(ASM_SOURCES))

.PHONY: all run run-uefi clean distclean

all: learnos.iso

# --- step 1: C file -> object file ------------------------------------------
build/%.o: src/%.c src/*.h
	@mkdir -p build
	gcc $(CFLAGS) -c $< -o $@

# --- step 2: assembly file -> object file -----------------------------------
build/%.asm.o: src/%.asm
	@mkdir -p build
	nasm -f elf64 -g $< -o $@

# --- step 3: link everything into the kernel program ------------------------
build/kernel.elf: $(OBJECTS) linker.ld
	ld $(LDFLAGS) $(OBJECTS) -o $@

# --- download Limine (the bootloader) once ----------------------------------
# We use the prebuilt "binary" branch, so nothing has to be compiled except
# the small `limine` helper tool that makes the ISO bootable from a hard disk.
$(LIMINE_DIR):
	git clone https://github.com/limine-bootloader/limine.git \
	    --branch=v9.x-binary --depth=1 $(LIMINE_DIR)
	$(MAKE) -C $(LIMINE_DIR)

# --- step 4: build the bootable ISO -----------------------------------------
# The ISO works on both old-style BIOS and modern UEFI firmware, so it does
# not matter which firmware type you pick for your VMware virtual machine.
learnos.iso: build/kernel.elf limine.conf | $(LIMINE_DIR)
	rm -rf build/iso_root
	mkdir -p build/iso_root/boot/limine build/iso_root/EFI/BOOT
	cp build/kernel.elf build/iso_root/boot/kernel.elf
	cp limine.conf build/iso_root/boot/limine/
	cp $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin \
	   $(LIMINE_DIR)/limine-uefi-cd.bin build/iso_root/boot/limine/
	cp $(LIMINE_DIR)/BOOTX64.EFI build/iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J \
	    -b boot/limine/limine-bios-cd.bin \
	    -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
	    -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
	    -efi-boot-part --efi-boot-image --protective-msdos-label \
	    build/iso_root -o $@
	./$(LIMINE_DIR)/limine bios-install $@

# --- optional: test in QEMU instead of VMware -------------------------------
# -serial stdio shows the serial port output in your terminal.
run: learnos.iso
	qemu-system-x86_64 -M pc -m 256M -cdrom learnos.iso -serial stdio

clean:
	rm -rf build learnos.iso

distclean: clean
	rm -rf $(LIMINE_DIR)
