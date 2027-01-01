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

# --- Secure Boot (docs/SECURE_BOOT.md, PLAN.md S9) ---------------------------
# shim and MokManager, Microsoft-signed, from Debian's packages: downloaded
# with checked hashes the first time (tools/fetch_shim.sh) into SHIM_DIR,
# which git ignores. shim starts Limine, signed with the OWNER'S key:
#   KOVALEN_SIGNING_KEY   the private key (PEM)     - from the environment
#   KOVALEN_SIGNING_CERT  its certificate (PEM)       or the make command line
# tools/secureboot/make_signing_key.sh makes a pair in keys/ (ignored by
# git), where make also looks by itself. Without a key the ISO has the same
# files, with Limine unsigned: it boots with Secure Boot off, and make says
# so. Either way limine.conf lists every file's BLAKE2B hash and its own
# hash is enrolled in Limine, so a changed file is refused.
SHIM_DIR := shim
SHIM_FILES := $(SHIM_DIR)/shimx64.efi $(SHIM_DIR)/mmx64.efi $(SHIM_DIR)/copyright
KOVALEN_SIGNING_KEY  ?= $(wildcard keys/kovalen-mok.key)
KOVALEN_SIGNING_CERT ?= $(wildcard keys/kovalen-mok.crt)
# Only a RELEASE stick is signed with the owner's key (PLAN.md K131): with
# Secure Boot on, the laptop then starts release sticks only - a development
# stick, whose menu can be edited and whose kernel takes the recovery
# options, is refused by shim, wherever it came from. `make
# SIGN_DEVELOPMENT=1` signs kovalen.iso too, for a deliberate test.
SIGN_DEVELOPMENT ?= 0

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
#   - stack canaries (-fstack-protector-strong, one guard for all threads
#     as in the kernel: -mstack-protector-guard=global), set by crt0 from
#     the kernel's random start bytes before any C code runs
#     (user/lib/start_random.c; audit 14). Still missing: a random image
#     base (static-PIE, needs the loader: K1233) and CET (K1234).
# They share a few files with the kernel: the ABI headers (src/abi/), the
# string functions and the printf formatter (src/lib/), compiled again with
# these flags.
# -----------------------------------------------------------------------------
USER_CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror \
               -ffreestanding -fstack-protector-strong -mstack-protector-guard=global \
               -fno-stack-check \
               -fno-PIC -fno-PIE -fno-omit-frame-pointer -m64 -march=x86-64 \
               -fno-tree-loop-distribute-patterns \
               -fcf-protection=none -fno-stack-clash-protection \
               -Isrc -Iuser/include -Iuser -MMD -MP
USER_LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -T user/user.ld

# The user library is an ARCHIVE (libkovalen.a): a bundle of object files
# from which the linker takes only those a program needs. A program that
# never draws doesn't carry the graphics code (nor its two built-in fonts,
# ~40 KB: the others are in the font file, res/fonts/, read at run time).
# crt0 (the program's entry point) is linked separately: every program
# needs it, and nothing in a program calls it by name.
USER_CRT0        := build/user/lib/crt0.asm.o
USER_LIB_OBJECTS := $(patsubst user/lib/%.c,build/user/lib/%.o,$(wildcard user/lib/*.c)) \
                    build/user/lib/string.o build/user/lib/format.o \
                    build/user/lib/line_edit.o build/user/lib/key_names.o \
                    build/user/lib/keymap.o \
                    build/user/lib/time.o build/user/lib/dns.o build/user/lib/sha256.o \
                    build/user/lib/sha1.o build/user/lib/aes.o build/user/lib/crc32.o \
                    build/user/lib/blake2b.o build/user/lib/program_note.o \
                    build/user/lib/version_text.o build/user/lib/log_chain.o \
                    build/user/lib/safe_name.o \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/lib/kondensar/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/gfx/*.c user/gfx/fonts/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/wm/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/kui/*.c)) \
                    build/user/kui/run/kovalen.o \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/fileops/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/transfer/*.c)) \
                    $(patsubst user/%.c,build/user/%.o,$(wildcard user/look/*.c))
USER_LIB         := build/user/libkovalen.a
# A program is either one file (user/programs/hello.c) or, when it is big,
# a folder of files (user/programs/desktop/*.c) linked together.
SINGLE_PROGRAMS := $(basename $(notdir $(wildcard user/programs/*.c)))
FOLDER_PROGRAMS := $(patsubst user/programs/%/,%,$(sort $(dir $(wildcard user/programs/*/*.c))))
# The shell's commands (G8d stage 3): one small program each, from
# user/commands/NAME.c, sharing user/lib/command.c (--help, --json,
# --preview, --selftest and failures said with their reason).
COMMAND_PROGRAMS := $(basename $(notdir $(wildcard user/commands/*.c)))
# Programs built with Kovalen's musl (user/musl/musl.mk, docs/MUSL.md):
# their own build rules, but shipped and hashed like the rest.
MUSL_PROGRAMS := muslhello muslthreads muslsignals muslfiles muslnet muslevents muslcrash muslterm muslbench \
                 libctest lua \
                 muslstack muslstack256 muslstackhuge musltls \
                 minigzip sqlite3 muslwindow muslframes avtest fetch tlstest tlsselftest kui-lua \
                 kcalc
# The ones the user's stick carries too: real programs to try on the
# hardware (Lua, zlib's minigzip, SQLite's shell), the benchmarks to
# measure there (K248; muslframes: how fast whole frames reach the screen,
# for video), muslwindow, the window-and-sound demo of the bridge, and
# kui-lua, the runner of apps written in Lua (TK6), and KCalculator, the
# scientific calculator (docs/KCALCULATOR.md; LibBF inside).
# The Video Player is not here: it is an app of its own repository,
# Kovalen-apps, built against `make app-sdk` (user/musl/sdk.mk) and
# installed as video.kapp, with FFmpeg's and dav1d's notices inside. So
# avtest (FFmpeg's checks, 15 MB) stays on the test ISO only (K332): the
# stick carries no FFmpeg, and video --bench measures decoding there.
MUSL_SHIPPED  := lua muslbench minigzip sqlite3 muslwindow muslframes fetch kui-lua kcalc
# Rust programs (docs/RUST.md, Rust step 1; user/rust/rust.mk): Rust's
# stock x86_64-unknown-linux-musl standard library linked against
# Kovalen's musl. Test programs, and the only programs NOT in PROGRAMS:
# they go on the test images alone (TEST_IMAGE_PROGRAMS, build/test/
# hashes.b2, make_iso's sixth argument), so kovalen.iso and the release -
# whose list of hashes names every program in PROGRAMS - never need Rust
# installed. The test image needs it (rustup, and `rustup target add
# x86_64-unknown-linux-musl`); tools/kovalen-rust-env.sh says so if not.
# Rust programs that ship (glowmoth, wordcraft-cli) are apps in
# Kovalen-apps, installed as .kapp files (docs/RUST.md section 10): no
# image of this repository carries them.
RUST_PROGRAMS := rusthello rusttests rustwindow
# C# programs (docs/CSHARP.md, TK10; user/csharp/csharp.mk): compiled ahead
# of time by .NET NativeAOT on the PC (the pinned SDK, tools/fetch_dotnet.sh)
# and linked against Kovalen's musl. Test programs, never on kovalen.iso or
# the release (they never need the SDK), and not on the usual test images
# either: 10.7 MB of boot files stay in RAM, which left the 256 MiB test
# machine short for Notepad's 50 MB self-test (K652, owner's decision).
# They go on an image of their own, build/kovalen-csharp.iso: `make
# test-csharp`, part of `make test`. The usual images leave the C# tests
# out by name (tests/limine-test.conf: ktest.not=csharp; src/test/ktest.c).
CSHARP_PROGRAMS := cshello cstests cscounter
# The old-binary check (G4b; docs/APPS-SDK.md section 1): version 1
# programs built from pinned sources that include nothing of today's tree
# (tests/abi-v1/), at test time, never committed. Test ISO only.
ABI_V1_PROGRAMS := abiv1basic abiv1threads abiv1more
# K463: abiprobe built from the last commit whose interface was v1 alone,
# by that tree's own rules (tests/abi-v1/era.sh) - when this repository's
# history holds it, or KOVALEN_ABI_V1_FETCH=1 lets the script fetch that
# one commit. Else it is left out with a note, and its kernel test says so.
KOVALEN_ABI_V1_FETCH ?= 0
ABI_V1_ERA_PROGRAMS := $(if $(filter yes,$(shell KOVALEN_ABI_V1_FETCH=$(KOVALEN_ABI_V1_FETCH) \
                         tests/abi-v1/era.sh --can-build)),abiv1era)
PROGRAMS     := $(sort $(SINGLE_PROGRAMS) $(FOLDER_PROGRAMS) $(COMMAND_PROGRAMS) \
                       $(MUSL_PROGRAMS) $(ABI_V1_PROGRAMS) $(ABI_V1_ERA_PROGRAMS))
FOLDER_PROGRAM_OBJECTS := $(patsubst user/programs/%.c,build/user/programs/%.o,\
                            $(wildcard user/programs/*/*.c))
# Pictures for the graphical programs (icons as BMP, wallpapers as PNG),
# shown as /res. Made by tools/make_resources.py; the files are committed.
RESOURCES    := $(sort $(wildcard res/*.bmp res/*.png))
# Default settings, shown as /res/defaults (see user/include/settings.h).
DEFAULTS     := $(sort $(wildcard res/defaults/*.conf))
# The font file, shown as /res/fonts: every font and size the programs
# draw text with, mapped by the user library at run time (user/gfx/
# fontpack.h). Made by tools/make_font.py; committed. Hash checked like
# every boot file: a font file changed on the stick is left out, and the
# programs fall back to their built-in fonts (user/gfx/fonts.c).
FONTS        := $(sort $(wildcard res/fonts/*.kfp))
# Kovalen UI's themes, shown as /res/themes (user/kui/theme.h; the format
# is at the top of dark.theme). Hash checked like every boot file; a theme
# that is missing or refused leaves programs on the built-in dark theme.
THEMES       := $(sort $(wildcard res/themes/*.theme))
# Service files, shown as /res/services: what initk (process 1) starts
# (docs/SERVICES.md section 4). They come from the boot image, so they are
# hash checked like every boot file: a service file changed on the stick
# is not used.
SERVICES     := $(sort $(wildcard res/services/*.conf))
# The root certificates TLS trusts, shown as /res/certs (docs/TLS.md):
# Mozilla's list, fetched by tools/fetch_cacerts.sh (SHA-256 checked, not
# in git) and hash checked at boot like every boot file. TEST_CERTS, the
# test servers' own authority (tools/make_tls_test_certs.sh, made at build
# time, never committed), goes only on the images that carry the test
# programs: make_conf, make_files_list and make_iso add it when the
# program list holds tlstest (a test-only program).
CERTS        := build/certs/roots.pem
TEST_CERTS   := build/tls-test/test-roots.pem
# Wi-Fi firmware (Intel AX201), shown as /boot/firmware. It is NOT in git:
# tools/fetch_firmware.sh downloads it, with checked hashes, into
# firmware/ (git-ignored). Without it the development ISO still builds,
# and the Wi-Fi driver says "firmware missing"; the release refuses
# (RELEASE_FIRMWARE, below). Intel's licence goes along with it, as
# /res/licenses/iwlwifi-firmware.txt (LICENSES, below).
FIRMWARE     := $(sort $(wildcard firmware/*.ucode))
# The licence notices of the third-party parts (PLAN.md K259), shown as
# /res/licenses: each part's licence text and INDEX.txt, the list of them
# (name, version, licence, where on the stick, where the source comes
# from) that Settings -> About shows. Made at build time by
# tools/make_licenses.sh from the fetched tarballs' own licence files and
# the ones kept in the tree (the rule is after musl.mk's include, which
# names the tarballs); never committed. Hash checked like every boot file.
LICENSE_NAMES := INDEX acpica lz4 font8x8 inter jetbrains-mono limine lua miniz musl shim \
                 sqlite zlib mbedtls mozilla-roots libbf \
                 $(if $(FIRMWARE),iwlwifi-firmware)
LICENSES     := $(addprefix build/licenses/,$(addsuffix .txt,$(sort $(LICENSE_NAMES))))
PROGRAM_ELFS := $(addprefix build/user/bin/,$(PROGRAMS))
TEST_IMAGE_PROGRAMS := $(PROGRAMS) $(RUST_PROGRAMS)
# The C# test image's programs (build/kovalen-csharp.iso).
CSHARP_IMAGE_PROGRAMS := $(TEST_IMAGE_PROGRAMS) $(CSHARP_PROGRAMS)
# Programs that only the kernel's tests run: they go on the test ISO and
# stay off kovalen.iso, so the user's stick carries only real programs
# (the programs to try - hello, greet, crashme, spin, inputtest, gfxdemo -
# stay). They are still listed in hashes.b2; the kernel looks up only the
# files it was given, so an entry with no file costs nothing.
TEST_ONLY_PROGRAMS := abiprobe agenttest audiotest mictest avxtest cliptest filetest fputest fuzz gfxtest ipcchild ipctest jsoncheck kuitest locktest runastest \
                      maptest malloctest nettest permtest pipetest sectest settingstest \
                      signaltest sockettest syscalltest termtest threadtest transfertest wmtest \
                      $(ABI_V1_PROGRAMS) $(ABI_V1_ERA_PROGRAMS) \
                      $(filter-out $(MUSL_SHIPPED),$(MUSL_PROGRAMS))
USER_PROGRAMS := $(filter-out $(TEST_ONLY_PROGRAMS),$(PROGRAMS))

.PHONY: all release test test-plain test-iommu test-secureboot test-secureboot-if-possible hw-matrix run clean distclean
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
# The kernel's name (PLAN.md section 6, "Versioning"): the first line of
# kernel-version.txt in the repository's root, an element of the periodic
# table and a number ("Helium-830"). Every commit into Development raises
# the number by 1; a new element (generation) is the owner's decision
# only, and the old generation's line moves down. tools/kernel_version.sh
# checks the whole file and stops the build when it is missing or
# damaged. build/kernel_name.txt is rewritten only when the name changes,
# so a new version rebuilds build_info.o and nothing else.
build/kernel_name.txt: FORCE
	@mkdir -p build
	@name=$$(tools/kernel_version.sh kernel-version.txt) || exit 1; \
	 echo "$$name" | cmp -s - $@ || echo "$$name" > $@
#
# The commit it was built from (src/boot/build_info.h): the short hash,
# with "+" after it if tracked files had changes not yet committed (so a
# build of uncommitted work never passes for the commit). Empty without
# git. Shown on the login screen, in the boot log, `info` and Settings >
# About, so which build a machine runs is one look away. Rewritten only
# when it changes, like the name.
KERNEL_COMMIT = $(shell tools/build_commit.sh)
build/kernel_commit.txt: FORCE
	@mkdir -p build
	@echo "$(KERNEL_COMMIT)" | cmp -s - $@ || echo "$(KERNEL_COMMIT)" > $@

build/obj/boot/build_info.o: src/boot/build_info.c build/kernel_name.txt build/kernel_commit.txt \
                             $(filter-out build/obj/boot/build_info.o,$(OBJECTS)) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< ($(shell cat build/kernel_name.txt), $(shell cat build/kernel_commit.txt), $(BUILD_DATE))"
	@gcc $(CFLAGS) -DKOVALEN_BUILD_DATE='"$(BUILD_DATE)"' \
	    -DKOVALEN_KERNEL_NAME='"$(shell cat build/kernel_name.txt)"' \
	    -DKOVALEN_BUILD_COMMIT='"$(shell cat build/kernel_commit.txt)"' -c $< -o $@

# ACPICA, the AML interpreter (src/drivers/acpica, vendored unchanged from
# Intel's release; tools/fetch_acpica.sh checks it), and Kovalen's glue
# around it (src/drivers/acpi/): both see ACPICA's headers and our host
# configuration (src/drivers/acpi/include/ackovalen.h). ACPICA itself is
# built with the kernel's flags, less the warnings its own style trips
# (unused parameters in its OS-independent code, its "may fall through"
# switches); our glue keeps every warning.
# (Our glue sees ACPICA's headers as system headers: their inline
# stubs' unused parameters are ACPICA's style, not our warnings.)
ACPICA_INCLUDES := -Isrc/drivers/acpi/include -Isrc/drivers/acpica/source/include
build/obj/drivers/acpi/%.o: CFLAGS += -Isrc/drivers/acpi/include -isystem src/drivers/acpica/source/include
# The platform drivers' benchmarks (G6) evaluate AML through ACPICA too.
build/obj/drivers/platform_bench.o: CFLAGS += -Isrc/drivers/acpi/include -isystem src/drivers/acpica/source/include
# LZ4 (src/lib/lz4, vendored unchanged; tools/fetch_lz4.sh --check): the
# block format for compressed memory (K851), built freestanding on the
# kernel's own memcpy/memmove/memset. mm/compressed.c includes its header
# with the same definitions (LZ4_KERNEL_FLAGS).
LZ4_KERNEL_FLAGS := -DLZ4_FREESTANDING=1 -DLZ4_memcpy=__builtin_memcpy \
    -DLZ4_memmove=__builtin_memmove -DLZ4_memset=__builtin_memset
build/obj/lib/lz4/%.o: CFLAGS += $(LZ4_KERNEL_FLAGS)
build/obj/mm/compressed.o build/obj/mm/compressed_test.o: CFLAGS += $(LZ4_KERNEL_FLAGS)
build/obj/drivers/acpica/%.o: CFLAGS += $(ACPICA_INCLUDES) -Wno-unused-parameter \
    -Wno-implicit-fallthrough -Wno-sign-compare -Wno-missing-field-initializers

# --- step 2: assembly file -> object file -----------------------------------
build/obj/%.asm.o: src/%.asm GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  ASM  $<"
	@nasm -f elf64 -g $< -o $@

# --- step 3: link everything into the kernel program ------------------------
KERNEL_OBJECT_LIST := $(call object_list,build/lists/kernel,$(OBJECTS))

# The app interface (docs/APPS-SDK.md section 1): every frozen version
# (src/abi/interface/vN.lock) must still be what the headers say, or apps
# built for it would break. Checked before every kernel is linked.
APP_INTERFACE_CHECKED := build/app-interface.checked
$(APP_INTERFACE_CHECKED): $(wildcard src/abi/*.h src/abi/interface/*.lock) user/wm/protocol.h \
                          tools/app_interface.py
	@echo "  CHECK the app interface (src/abi/interface)"
	@python3 tools/app_interface.py check
	@mkdir -p $(dir $@) && touch $@
# A release kernel ships only a frozen interface: an addition no lock holds
# fails here (tools/app_interface.py freeze-additions writes vN.M.lock).
APP_INTERFACE_RELEASE := build/app-interface.release-checked
$(APP_INTERFACE_RELEASE): $(wildcard src/abi/*.h src/abi/interface/*.lock) user/wm/protocol.h \
                          tools/app_interface.py
	@echo "  CHECK the app interface is frozen (release)"
	@python3 tools/app_interface.py check --release
	@mkdir -p $(dir $@) && touch $@

# The system call contract (tools/syscall_contract.py, K1713): every call's
# documented arguments (abi/syscall.h, the headers' signature lines) against
# what its handler reads. About 4 s, so only before a release kernel and in
# `make host-tests` (syscall-contract-host-test), not before every build.
SYSCALL_CONTRACT_CHECKED := build/syscall-contract.checked
$(SYSCALL_CONTRACT_CHECKED): $(wildcard src/abi/*.h) $(C_SOURCES) tools/syscall_contract.py
	@echo "  CHECK the system call contract (K1713)"
	@python3 tools/syscall_contract.py check
	@mkdir -p $(dir $@) && touch $@

build/kernel.elf: $(OBJECTS) linker.ld $(KERNEL_OBJECT_LIST) $(APP_INTERFACE_CHECKED)
	@echo "  LD   $@"
	@ld $(LDFLAGS) $(OBJECTS) -o $@

# The RELEASE kernel (src/boot/boot_policy.h): the same objects, except
#   - boot_policy_built.c is compiled with KOVALEN_RELEASE=1 - critical
#     boot files that fail their check then stop the boot at the rescue
#     console;
#   - no test code (audit 13, security finding 11): the kernel tests
#     (*_test.c), the benchmarks (*_bench.c) and the test harness (src/test:
#     the runner, the power-cut disk that writes around the write gates,
#     the app installer for tests) are left out of the link, and
#     src/boot/release_without_tests.c stands in for the runner's few entry
#     points the rest of the kernel calls (never running: the release
#     kernel refuses `selftest`);
#   - the files in RELEASE_VARIANT_SOURCES are compiled again with
#     KOVALEN_RELEASE=1: the kernel shell without `crash` (a panic on
#     purpose) and without `battery simulate` (the test SSDT's battery);
#     the root prompt, the root dialog's checks and the secure screen
#     without their test doors (K1400 review F9: forged requests, grants,
#     a program posing as the secure screen), the PS/2 driver
#     without its key injection and test doors (review 2 N7), and the
#     system calls without the user-space fault switch (K1448), and the
#     spinlock's slow path without its test hook (SYNC-01).
# Only `make release` builds it.
RELEASE_POLICY_OBJECT := build/obj-release/boot/boot_policy_built.o
RELEASE_VARIANT_SOURCES := src/shell/shell.c src/shell/battery_cmds.c \
                           src/boot/release_without_tests.c \
                           src/session/rootprompt.c src/session/rootrun.c \
                           src/session/secure.c src/drivers/ps2.c src/proc/syscall.c \
                           src/sync/spinlock.c
RELEASE_TEST_OBJECTS := $(filter build/obj/test/% %_test.o %_bench.o,$(OBJECTS))
RELEASE_VARIANT_OBJECTS := build/obj/boot/boot_policy_built.o \
                           $(patsubst src/%.c,build/obj/%.o,$(RELEASE_VARIANT_SOURCES))
# In the same places in the link as the development kernel's objects.
RELEASE_OBJECTS := $(foreach o,$(filter-out $(RELEASE_TEST_OBJECTS),$(OBJECTS)),\
                     $(if $(filter $(o),$(RELEASE_VARIANT_OBJECTS)),\
                          $(patsubst build/obj/%,build/obj-release/%,$(o)),$(o)))
RELEASE_OBJECT_LIST := $(call object_list,build/lists/release-kernel,$(RELEASE_OBJECTS))

build/obj-release/%.o: src/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (release)"
	@gcc $(CFLAGS) -DKOVALEN_RELEASE=1 -c $< -o $@

# It also carries the hash of its list of hashes, without the kernel's own
# line (build/release/files.b2, below): a list rewritten on the stick is
# refused (boot_policy_built_list).
$(RELEASE_POLICY_OBJECT): src/boot/boot_policy_built.c src/boot/boot_policy.h GNUmakefile \
                          build/release/files.b2
	@mkdir -p $(dir $@)
	@echo "  CC   $< (release)"
	@gcc $(CFLAGS) -DKOVALEN_RELEASE=1 \
	    -DKOVALEN_RELEASE_LIST='"'"$$(b2sum < build/release/files.b2 | cut -d' ' -f1)"'"' \
	    -c $< -o $@

# Checked, not assumed: the release kernel must hold the release object's
# list hash (if the patsubst above ever stopped matching, it wouldn't).
# And it must hold no test code: no kernel test in its list, no symbol of
# the harness or of a test file (tools/check_release_kernel.sh).
build/release/kernel.elf: $(RELEASE_OBJECTS) linker.ld $(RELEASE_OBJECT_LIST) $(APP_INTERFACE_CHECKED) \
                          $(APP_INTERFACE_RELEASE) $(SYSCALL_CONTRACT_CHECKED) \
                          tools/check_release_kernel.sh
	@mkdir -p $(dir $@)
	@echo "  LD   $@ (release)"
	@ld $(LDFLAGS) $(RELEASE_OBJECTS) -o $@.new
	@grep -qF "$$(b2sum < build/release/files.b2 | cut -d' ' -f1)" $@.new || \
	    { echo "error: $@ is not a release kernel (no release policy object)"; \
	      rm -f $@.new; exit 1; }
	@sh tools/check_release_kernel.sh $@.new || { rm -f $@.new; exit 1; }
	@mv -f $@.new $@

# The TEST kernel for the end-to-end battery scripts (tests/battery-test.sh,
# classic-shots.sh, sysmon-shots.sh): the same objects, except that
# drivers/acpi/ec_sim_serial.c is compiled with KOVALEN_TEST_SIM=1 - a
# thread reading `battery simulate ...` lines from COM2, since Terminals
# run kosh and the kernel console is behind the desktop. Every other
# kernel compiles that file empty. Only build/kovalen-sim.iso carries this
# kernel, and it is never signed (signs_iso).
SIM_HOOK_OBJECT := build/obj-sim/drivers/acpi/ec_sim_serial.o
SIM_OBJECTS := $(patsubst build/obj/drivers/acpi/ec_sim_serial.o,$(SIM_HOOK_OBJECT),$(OBJECTS))
$(SIM_HOOK_OBJECT): src/drivers/acpi/ec_sim_serial.c src/drivers/acpi/ec_sim_serial.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (test kernel)"
	@gcc $(CFLAGS) -DKOVALEN_TEST_SIM=1 -c $< -o $@
build/sim/kernel.elf: $(SIM_OBJECTS) linker.ld $(KERNEL_OBJECT_LIST) $(APP_INTERFACE_CHECKED)
	@mkdir -p $(dir $@)
	@echo "  LD   $@ (test kernel)"
	@ld $(LDFLAGS) $(SIM_OBJECTS) -o $@.new
	@grep -qF "Test serial input: listening on COM2" $@.new || \
	    { echo "error: $@ has no test serial input (the patsubst did not match)"; \
	      rm -f $@.new; exit 1; }
	@mv -f $@.new $@

# Checked, not assumed: the hook is in the test kernel and in no other.
check-sim-hook: build/sim/kernel.elf build/kernel.elf $(if $(wildcard build/release/kernel.elf),build/release/kernel.elf)
	@grep -qF "Test serial input" build/sim/kernel.elf
	@for k in build/kernel.elf $(wildcard build/release/kernel.elf); do \
	    if grep -qF "Test serial input" $$k; then \
	        echo "error: $$k carries the test serial input"; exit 1; fi; done
	@echo "  CHECK the test serial input is only in build/sim/kernel.elf"
.PHONY: check-sim-hook

# --- step 4: user programs -------------------------------------------------
build/user/lib/%.o: user/lib/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

# Kondensar's archive library: miniz (vendored, user/lib/kondensar/miniz)
# is compiled inside kz_miniz.c, against small stand-ins for the C
# headers it includes.
build/user/lib/kondensar/%.o: USER_CFLAGS += -Iuser/lib/kondensar -Iuser/lib/kondensar/miniz/compat

build/user/lib/%.o: src/lib/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

# The kernel's keyboard layouts (src/input/keymap.c), compiled again for
# programs: the desktop types the on-screen keyboard's keys with the very
# tables the hardware keyboard's keys go through (wm/protocol.h, THE
# ON-SCREEN KEYBOARD), and the Virtual Keyboard labels its keys with
# them. Both come from the same boot image as the kernel, so they never
# disagree with it.
build/user/lib/keymap.o: src/input/keymap.c src/input/keymap.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

build/user/wm/%.o: user/wm/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

# Kovalen UI, the toolkit (user/kui; docs/TOOLKIT.md). Static in the user
# library until API 1.0 (TK8).
build/user/kui/%.o: user/kui/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

# Files' core (paths, listings, copying, the Trash, drag and drop rules),
# shared with the desktop: user/fileops/fileops.h.
build/user/fileops/%.o: user/fileops/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (user)"
	@gcc $(USER_CFLAGS) -c $< -o $@

# The transfer engine (docs/TRANSFERS.md): jobs, the journal, the rules.
build/user/transfer/%.o: user/transfer/%.c GNUmakefile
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

build/user/commands/%.o: user/commands/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $<"
	@gcc $(USER_CFLAGS) -c $< -o $@

$(addprefix build/user/bin/,$(COMMAND_PROGRAMS)): build/user/bin/%: build/user/commands/%.o \
                                                 $(USER_CRT0) $(USER_LIB) user/user.ld
	@mkdir -p $(dir $@)
	@echo "  LD   $@"
	@ld $(USER_LDFLAGS) $(USER_CRT0) $< $(USER_LIB) -o $@

# The old v1 programs (tests/abi-v1/build.sh checks the pin, then builds
# them with their own start code and linker script).
build/abi-v1/.made: $(wildcard tests/abi-v1/*)
	@echo "  V1   tests/abi-v1 (old version 1 programs, pinned sources)"
	@tests/abi-v1/build.sh build/abi-v1
	@touch $@
$(addprefix build/user/bin/,$(ABI_V1_PROGRAMS)): build/user/bin/%: build/abi-v1/.made
	@mkdir -p $(dir $@)
	@cp build/abi-v1/$* $@
# K463: the v1-era abiprobe (its sources are a fixed commit: built once).
build/abi-v1-era/abiv1era: tests/abi-v1/era.sh
	@KOVALEN_ABI_V1_FETCH=$(KOVALEN_ABI_V1_FETCH) tests/abi-v1/era.sh build/abi-v1-era
	@test -f $@ || { cat build/abi-v1-era/abiv1era.skipped; exit 1; }
build/user/bin/abiv1era: build/abi-v1-era/abiv1era
	@mkdir -p $(dir $@)
	@cp $< $@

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

# avxtest's AVX2 half (PLAN.md K215): only this file may contain AVX
# instructions - main.c checks CPUID and XCR0 before calling into it, and
# must run (and report) on processors without AVX too.
build/user/programs/avxtest/avx.o: USER_CFLAGS += -mavx2

# kosh's index of the commands and their groups (K1786): made from each
# command's own `.group` line (tools/command_index.sh refuses a command
# without one), so `help` and Tab completion read a table, not /bin.
COMMAND_INDEX := build/user/gen/command_index.h
$(COMMAND_INDEX): $(wildcard user/commands/*.c) tools/command_index.sh \
                  user/include/help_group.h GNUmakefile
	@mkdir -p $(dir $@)
	@tools/command_index.sh $@ $(sort $(wildcard user/commands/*.c))
build/user/programs/kosh/builtins.o: $(COMMAND_INDEX)
build/user/programs/kosh/builtins.o: USER_CFLAGS += -Ibuild/user/gen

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
	@echo "    module_path: boot():/boot/limine/hashes.b2" >> $(2).modules
	@for program in $(3); do \
	    echo "    module_path: boot():/boot/bin/$$program" >> $(2).modules; \
	done
	@for resource in $(notdir $(RESOURCES)); do \
	    echo "    module_path: boot():/boot/res/$$resource" >> $(2).modules; \
	done
	@for defaults in $(notdir $(DEFAULTS)); do \
	    echo "    module_path: boot():/boot/res/defaults/$$defaults" >> $(2).modules; \
	done
	@for font in $(notdir $(FONTS)); do \
	    echo "    module_path: boot():/boot/res/fonts/$$font" >> $(2).modules; \
	done
	@for theme in $(notdir $(THEMES)); do \
	    echo "    module_path: boot():/boot/res/themes/$$theme" >> $(2).modules; \
	done
	@for service in $(notdir $(SERVICES)); do \
	    echo "    module_path: boot():/boot/res/services/$$service" >> $(2).modules; \
	done
	@for cert in $(notdir $(CERTS) $(if $(filter tlstest,$(3)),$(TEST_CERTS))); do \
	    echo "    module_path: boot():/boot/res/certs/$$cert" >> $(2).modules; \
	done
	@for license in $(notdir $(LICENSES)); do \
	    echo "    module_path: boot():/boot/res/licenses/$$license" >> $(2).modules; \
	done
	@for firmware in $(notdir $(FIRMWARE)); do \
	    echo "    module_path: boot():/boot/firmware/$$firmware" >> $(2).modules; \
	done
	@max=$$(sed -n 's/^#define BOOT_MAX_MODULES *\([0-9]*\).*/\1/p' src/boot/boot_info.h); \
	    test $$(wc -l < $(2).modules) -le $$max || \
	    { echo "error: $(2): more than $$max modules (BOOT_MAX_MODULES)"; exit 1; }
	@awk -v modules=$(2).modules \
	    '{ print } /^[ \t]*path:[ \t]*boot\(\):\/boot\/kernel\.elf/ \
	       { while ((getline line < modules) > 0) print line; close(modules) }' \
	    $(1) > $(2).plain
	@tools/secureboot/add_hashes.sh $(2).plain $(if $(4),$(4),build/hashes.b2) > $(2).new
	@mv -f $(2).new $(2)
	@rm -f $(2).modules $(2).plain
endef

# What goes on the stick: the kernel and programs WITHOUT their debugging
# information (-g's DWARF sections, about 31 MB of the 56 MB ISO). Nothing
# on Kovalen reads DWARF: crash reports name functions from the symbol
# table, which `strip --strip-debug` keeps. The full files stay in build/
# (build/kernel.elf, build/user/bin/) for decoding a crash in detail.
SHIP_KERNEL   := build/ship/kernel.elf
SHIP_PROGRAMS := $(addprefix build/ship/bin/,$(PROGRAMS))
SHIP_RUST_PROGRAMS := $(addprefix build/ship/bin/,$(RUST_PROGRAMS))
SHIP_CSHARP_PROGRAMS := $(addprefix build/ship/bin/,$(CSHARP_PROGRAMS))

$(SHIP_KERNEL): build/kernel.elf
	@mkdir -p $(dir $@)
	@strip --strip-debug -o $@ $<

SHIP_RELEASE_KERNEL := build/ship-release/kernel.elf
$(SHIP_RELEASE_KERNEL): build/release/kernel.elf
	@mkdir -p $(dir $@)
	@strip --strip-debug -o $@ $<

SHIP_SIM_KERNEL := build/ship-sim/kernel.elf
$(SHIP_SIM_KERNEL): build/sim/kernel.elf
	@mkdir -p $(dir $@)
	@strip --strip-debug -o $@ $<

build/ship/bin/%: build/user/bin/%
	@mkdir -p $(dir $@)
	@strip --strip-debug -o $@ $<

# The BLAKE2B hash of every boot file, under its path on the stick (b2sum's
# format). make_conf appends each hash to its line in limine.conf, and the
# list itself goes onto the stick as /boot/limine/hashes.b2, so the kernel
# can check every file once more (src/boot/verified_boot.c).
# make_files_list(programs): every file but the kernel; make_hashes(kernel,
# files list): the kernel's line, then those.
define make_files_list
	@mkdir -p $(dir $@)
	@{ for f in $(1); do \
	       printf '%s  /boot/bin/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(RESOURCES); do \
	       printf '%s  /boot/res/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(DEFAULTS); do \
	       printf '%s  /boot/res/defaults/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(FONTS); do \
	       printf '%s  /boot/res/fonts/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(THEMES); do \
	       printf '%s  /boot/res/themes/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(SERVICES); do \
	       printf '%s  /boot/res/services/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(CERTS) $(if $(filter %/tlstest,$(1)),$(TEST_CERTS)); do \
	       printf '%s  /boot/res/certs/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(LICENSES); do \
	       printf '%s  /boot/res/licenses/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	   for f in $(FIRMWARE); do \
	       printf '%s  /boot/firmware/%s\n' "$$(b2sum < $$f | cut -d' ' -f1)" "$${f##*/}"; done; \
	} > $@.new && mv -f $@.new $@
endef
define make_hashes
	@{ printf '%s  /boot/kernel.elf\n' "$$(b2sum < $(1) | cut -d' ' -f1)"; cat $(2); } > $@.new
	@mv -f $@.new $@
endef
HASHED_FILES := $(SHIP_PROGRAMS) $(RESOURCES) $(DEFAULTS) $(FONTS) $(THEMES) $(SERVICES) $(CERTS) $(TEST_CERTS) \
                $(LICENSES) $(FIRMWARE) \
                build/firmware.list GNUmakefile

build/files.b2: $(HASHED_FILES)
	$(call make_files_list,$(SHIP_PROGRAMS))

build/hashes.b2: $(SHIP_KERNEL) build/files.b2
	$(call make_hashes,$(SHIP_KERNEL),build/files.b2)

# The test images' list (build/limine-test.conf and the images made from
# it): every program and the Rust test programs, which only they carry.
build/test/files.b2: $(HASHED_FILES) $(SHIP_RUST_PROGRAMS)
	$(call make_files_list,$(SHIP_PROGRAMS) $(SHIP_RUST_PROGRAMS))

build/test/hashes.b2: $(SHIP_KERNEL) build/test/files.b2
	$(call make_hashes,$(SHIP_KERNEL),build/test/files.b2)

# The C# test image's list (build/limine-csharp.conf): the test images'
# files and the C# test programs.
build/csharp-test/files.b2: $(HASHED_FILES) $(SHIP_RUST_PROGRAMS) $(SHIP_CSHARP_PROGRAMS)
	$(call make_files_list,$(SHIP_PROGRAMS) $(SHIP_RUST_PROGRAMS) $(SHIP_CSHARP_PROGRAMS))

build/csharp-test/hashes.b2: $(SHIP_KERNEL) build/csharp-test/files.b2
	$(call make_hashes,$(SHIP_KERNEL),build/csharp-test/files.b2)

# A release stick's list names only what is on it: no test programs.
build/release/files.b2: $(HASHED_FILES)
	$(call make_files_list,$(addprefix build/ship/bin/,$(USER_PROGRAMS)))

build/release/hashes.b2: $(SHIP_RELEASE_KERNEL) build/release/files.b2
	$(call make_hashes,$(SHIP_RELEASE_KERNEL),build/release/files.b2)

build/sim/hashes.b2: $(SHIP_SIM_KERNEL) build/files.b2
	$(call make_hashes,$(SHIP_SIM_KERNEL),build/files.b2)

# Which firmware files there are: rewritten only when the list changes, so
# deleting firmware/ also rebuilds the ISOs (without it).
build/firmware.list: FORCE
	@mkdir -p build
	@echo "$(notdir $(FIRMWARE))" | cmp -s - $@ || echo "$(notdir $(FIRMWARE))" > $@
.PHONY: FORCE
FORCE:

build/limine.conf: limine.conf GNUmakefile build/hashes.b2 tools/secureboot/add_hashes.sh
	$(call make_conf,limine.conf,$@,$(USER_PROGRAMS))

# The battery scripts' stick: the same menu, with the test kernel's hash.
build/sim/limine.conf: limine.conf GNUmakefile build/sim/hashes.b2 tools/secureboot/add_hashes.sh
	$(call make_conf,limine.conf,$@,$(USER_PROGRAMS),build/sim/hashes.b2)

build/limine-test.conf: tests/limine-test.conf GNUmakefile build/test/hashes.b2 tools/secureboot/add_hashes.sh
	$(call make_conf,tests/limine-test.conf,$@,$(TEST_IMAGE_PROGRAMS),build/test/hashes.b2)

# The C# test image's menu: the test menu with the C# programs, and
# without the ktest.not=csharp that leaves their tests out elsewhere.
build/limine-csharp.conf: tests/limine-test.conf GNUmakefile build/csharp-test/hashes.b2 \
                          tools/secureboot/add_hashes.sh
	$(call make_conf,tests/limine-test.conf,$@.base,$(CSHARP_IMAGE_PROGRAMS),build/csharp-test/hashes.b2)
	@grep -q '^ *cmdline: selftest.* ktest.not=csharp' $@.base || \
	    { echo "error: tests/limine-test.conf: no ktest.not=csharp on the selftest line"; exit 1; }
	@sed 's| ktest.not=csharp||' $@.base > $@.new && rm -f $@.base && mv -f $@.new $@

# A release stick's menu can't be edited (K131): no `e` on an entry, no
# blank entry - at the keyboard, the menu's entries are all there is. The
# development stick keeps the editor for the recovery options.
build/release/limine.src.conf: limine.conf GNUmakefile
	@mkdir -p $(dir $@)
	@grep -q '^editor_enabled: yes$$' $< || \
	    { echo "error: limine.conf: no 'editor_enabled: yes' line to turn off"; exit 1; }
	@sed 's/^editor_enabled: yes$$/editor_enabled: no/' $< > $@.new && mv -f $@.new $@

build/release/limine.conf: build/release/limine.src.conf GNUmakefile build/release/hashes.b2 \
                           tools/secureboot/add_hashes.sh
	$(call make_conf,build/release/limine.src.conf,$@,$(USER_PROGRAMS),build/release/hashes.b2)

# --- download Limine (the bootloader) once ----------------------------------
# We use a prebuilt "binary" release (LIMINE_VERSION), so nothing has to be compiled except
# the small `limine` helper tool that makes the ISO bootable from a hard disk.
$(LIMINE_DIR):
	git clone https://github.com/limine-bootloader/limine.git \
	    --branch=$(LIMINE_VERSION) --depth=1 $(LIMINE_DIR)
	$(MAKE) -C $(LIMINE_DIR)

# --- download shim and MokManager (Secure Boot) once ---------------------------
# Debian's signed packages, every file checked against its SHA-256.
$(SHIM_FILES) &: tools/fetch_shim.sh
	SHIM_DIR=$(SHIM_DIR) tools/fetch_shim.sh
	@touch $(SHIM_FILES)

# Which key signs (rewritten only when that changes, so a new key, or none,
# rebuilds the ISO).
SIGNING_ID = $(SIGN_DEVELOPMENT) $(KOVALEN_SIGNING_KEY) $(KOVALEN_SIGNING_CERT) $(if $(KOVALEN_SIGNING_CERT),$(shell \
             sha256sum $(KOVALEN_SIGNING_CERT) 2>/dev/null | cut -d' ' -f1))
build/signing.list: FORCE
	@mkdir -p build
	@echo "$(SIGNING_ID)" | cmp -s - $@ || echo "$(SIGNING_ID)" > $@

# --- step 5: build a bootable ISO -------------------------------------------
# Every stick is checked before it is packed (tools/secureboot/
# check_required.sh): each file in src/boot/boot_policy.c's
# boot_policy_required[] and each res/services/*.conf must be on it, in its
# list of hashes and loaded by every boot entry - else the build stops,
# naming the file (a release kernel would stop at the rescue console
# without it; initk never starts a service whose file is missing).
# make_iso(config file, output iso): the normal ISO and the test ISO contain
# the SAME kernel; only limine.conf differs. Each ISO is staged in its OWN
# folder (build/iso_root-<name>), so `make -j` can build several at once
# without one rule deleting the files another is packing (the test one passes "selftest"
# on the kernel command line).
# The ISO works on both old-style BIOS and modern UEFI firmware, so it does
# not matter which firmware type you pick for your VMware virtual machine.
# tools/secureboot/pack_iso.sh adds the UEFI boot loaders (shim, Limine
# with an SBAT section, its config's hash enrolled and - with a key - its
# signature, MokManager) and makes the image. make_iso's third argument,
# when given, marks a test image: no note about signing. Its fourth and
# fifth give the release kernel and hash list; only that release stick is
# signed (signs_iso), unless SIGN_DEVELOPMENT=1. Its sixth, when given,
# marks an image made from build/limine-test.conf: the Rust test programs
# go on it too, with build/test/hashes.b2 (TEST_ISO_INPUTS); "csharp"
# there adds the C# test programs (build/limine-csharp.conf; its list of
# hashes is the fifth argument, CSHARP_ISO_INPUTS).
iso_root_of = build/iso_root-$(basename $(notdir $(1)))
signs_iso = $(if $(filter build/kovalen-sim.iso,$(2)),,$(if $(or $(4),$(filter 1,$(SIGN_DEVELOPMENT))),yes))

define make_iso
	@echo "  ISO  $(2)"
	@rm -rf $(call iso_root_of,$(2))
	@mkdir -p $(call iso_root_of,$(2))/boot/limine $(call iso_root_of,$(2))/boot/bin $(call iso_root_of,$(2))/boot/res
	@cp $(if $(4),$(4),$(SHIP_KERNEL)) $(call iso_root_of,$(2))/boot/kernel.elf
	@cp $(if $(3),$(SHIP_PROGRAMS),$(addprefix build/ship/bin/,$(USER_PROGRAMS))) \
	    $(if $(6),$(SHIP_RUST_PROGRAMS)) $(if $(filter csharp,$(6)),$(SHIP_CSHARP_PROGRAMS)) \
	    $(call iso_root_of,$(2))/boot/bin/
	$(if $(RESOURCES),@cp $(RESOURCES) $(call iso_root_of,$(2))/boot/res/)
	$(if $(DEFAULTS),@mkdir -p $(call iso_root_of,$(2))/boot/res/defaults && \
	    cp $(DEFAULTS) $(call iso_root_of,$(2))/boot/res/defaults/)
	$(if $(FONTS),@mkdir -p $(call iso_root_of,$(2))/boot/res/fonts && \
	    cp $(FONTS) $(call iso_root_of,$(2))/boot/res/fonts/)
	$(if $(THEMES),@mkdir -p $(call iso_root_of,$(2))/boot/res/themes && \
	    cp $(THEMES) $(call iso_root_of,$(2))/boot/res/themes/)
	$(if $(SERVICES),@mkdir -p $(call iso_root_of,$(2))/boot/res/services && \
	    cp $(SERVICES) $(call iso_root_of,$(2))/boot/res/services/)
	@mkdir -p $(call iso_root_of,$(2))/boot/res/certs && \
	    cp $(CERTS) $(if $(3),$(TEST_CERTS)) $(call iso_root_of,$(2))/boot/res/certs/
	@mkdir -p $(call iso_root_of,$(2))/boot/res/licenses && \
	    cp $(LICENSES) $(call iso_root_of,$(2))/boot/res/licenses/
	$(if $(FIRMWARE),@mkdir -p $(call iso_root_of,$(2))/boot/firmware && \
	    cp $(FIRMWARE) $(call iso_root_of,$(2))/boot/firmware/)
	@cp $(1) $(call iso_root_of,$(2))/boot/limine/limine.conf
	@cp $(if $(5),$(5),$(if $(6),build/test/hashes.b2,build/hashes.b2)) \
	    $(call iso_root_of,$(2))/boot/limine/hashes.b2
	@cp $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin \
	   $(call iso_root_of,$(2))/boot/limine/
	@tools/secureboot/check_required.sh $(call iso_root_of,$(2)) src/boot/boot_policy.c res/services
	@LIMINE_DIR=$(LIMINE_DIR) SHIM_DIR=$(SHIM_DIR) PACK_QUIET=$(if $(3),1,0) \
	    KOVALEN_SIGNING_KEY=$(if $(call signs_iso,$(1),$(2),$(3),$(4)),$(KOVALEN_SIGNING_KEY)) \
	    KOVALEN_SIGNING_CERT=$(if $(call signs_iso,$(1),$(2),$(3),$(4)),$(KOVALEN_SIGNING_CERT)) \
	    PACK_UNSIGNED_WHY="$(if $(call signs_iso,$(1),$(2),$(3),$(4)),,$(if $(KOVALEN_SIGNING_KEY),development))" \
	    tools/secureboot/pack_iso.sh $(call iso_root_of,$(2)) $(2)
endef

ISO_INPUTS := $(SHIP_KERNEL) build/hashes.b2 $(SHIP_PROGRAMS) $(RESOURCES) $(DEFAULTS) $(FONTS) $(THEMES) $(SERVICES) $(LICENSES) \
              $(CERTS) $(TEST_CERTS) \
              $(FIRMWARE) \
              build/firmware.list $(SHIM_FILES) build/signing.list tools/secureboot/pack_iso.sh \
              tools/secureboot/check_required.sh src/boot/boot_policy.c \
              $(KOVALEN_SIGNING_KEY) $(KOVALEN_SIGNING_CERT)
# The images made from build/limine-test.conf (make_iso's sixth argument).
TEST_ISO_INPUTS := $(ISO_INPUTS) build/test/hashes.b2 $(SHIP_RUST_PROGRAMS)
# The images made from build/limine-csharp.conf (make_iso's sixth argument
# "csharp").
CSHARP_ISO_INPUTS := $(ISO_INPUTS) build/csharp-test/hashes.b2 $(SHIP_RUST_PROGRAMS) \
                     $(SHIP_CSHARP_PROGRAMS)

kovalen.iso: build/limine.conf $(ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine.conf,$@)

# The development stick with the test kernel (build/sim/kernel.elf, above):
# for the end-to-end battery scripts only. Never signed.
build/kovalen-sim.iso: build/sim/limine.conf $(SHIP_SIM_KERNEL) build/sim/hashes.b2 $(ISO_INPUTS) \
                       | $(LIMINE_DIR) check-sim-hook
	$(call make_iso,build/sim/limine.conf,$@,,$(SHIP_SIM_KERNEL),build/sim/hashes.b2)

# `make release`: the same stick with the release kernel and its own list
# of hashes (src/boot/boot_policy.h, docs/SECURE_BOOT.md "The boot
# policy"). Signed like kovalen.iso when a key is given.
#
# A release stick must carry the Wi-Fi firmware: without it the ISO would
# build quietly and the Wi-Fi would say "firmware missing" on the machine
# (December 2026: a release made in a worktree with no firmware/). So the
# release refuses to finish unless each file tools/fetch_firmware.sh
# fetches, and Intel's licence, is in firmware/. To make a release without
# Wi-Fi on purpose: make release RELEASE_WITHOUT_WIFI=1.
RELEASE_FIRMWARE := iwlwifi-QuZ-a0-hr-b0-77.ucode iwlwifi-Qu-b0-hr-b0-77.ucode \
                    iwlwifi-Qu-c0-hr-b0-77.ucode LICENCE.iwlwifi_firmware
RELEASE_FIRMWARE_MISSING := $(filter-out $(wildcard $(addprefix firmware/,$(RELEASE_FIRMWARE))), \
                                         $(addprefix firmware/,$(RELEASE_FIRMWARE)))
release: kovalen-release.iso
kovalen-release.iso: build/release/limine.conf $(SHIP_RELEASE_KERNEL) build/release/hashes.b2 \
                     $(ISO_INPUTS) | $(LIMINE_DIR)
ifneq ($(RELEASE_FIRMWARE_MISSING),)
ifneq ($(RELEASE_WITHOUT_WIFI),1)
	@echo "error: the release needs the Wi-Fi firmware, and firmware/ lacks:" >&2
	@for f in $(RELEASE_FIRMWARE_MISSING); do echo "    $$f" >&2; done
	@echo "  Run tools/fetch_firmware.sh (or, in a worktree, link firmware/ to the" >&2
	@echo "  main checkout's), then make release again. A release without Wi-Fi on" >&2
	@echo "  purpose: make release RELEASE_WITHOUT_WIFI=1" >&2
	@exit 1
else
	@echo "  NOTE kovalen-release.iso: no Wi-Fi firmware (RELEASE_WITHOUT_WIFI=1)"
endif
endif
	$(call make_iso,build/release/limine.conf,$@,,$(SHIP_RELEASE_KERNEL),build/release/hashes.b2)

build/kovalen-test.iso: build/limine-test.conf $(TEST_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-test.conf,$@,test,,,rust)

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

# Behind the IOMMU only the tests of the code that reaches devices run
# (ktest.dirs: drivers, disks, file systems on real disks, the network):
# the others - processes, sessions, the shell, memory, the libraries - do
# nothing a device could see, and the plain run already has them.
IOMMU_TEST_DIRS := src/drivers/,src/block/,src/fs/,src/net/
build/limine-iommu.conf: build/limine-test.conf GNUmakefile
	@sed 's#^\( *cmdline: selftest\)#\1 ktest.dirs=$(IOMMU_TEST_DIRS)#' $< > $@
build/kovalen-iommu.iso: build/limine-iommu.conf $(TEST_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-iommu.conf,$@,test,,,rust)

# (After test-plain when both run: they share the disk images in build/.)
test-iommu: build/kovalen-iommu.iso | $(if $(filter test,$(MAKECMDGOALS)),test-plain)
	TEST_IOMMU=1 tests/run-tests.sh build/kovalen-iommu.iso

# The Secure Boot chain, end to end (tests/secureboot-test.sh): kovalen.iso's
# files signed with a throwaway key, booted in QEMU on OVMF with Secure
# Boot on and Microsoft's keys; the throwaway certificate is put into
# shim's MokList, as MokManager would after the owner enrolled it. A
# signed chain must boot and report itself verified; a changed kernel,
# module or limine.conf and an unsigned Limine must each be refused; with
# Secure Boot off it must boot as before. Needs the ovmf package,
# sbsigntool, and virt-fw-vars (python3-virt-firmware; else fetched into
# build/ with pip).
test-secureboot: kovalen.iso
	tests/secureboot-test.sh build/iso_root-kovalen

# make test runs it too (about 35 s), after the QEMU tests, but only says
# SKIPPED when a tool it needs is not installed.
test-secureboot-if-possible: kovalen.iso | $(if $(filter test,$(MAKECMDGOALS)),test-plain test-iommu)
	SB_SKIP_MISSING=1 tests/secureboot-test.sh build/iso_root-kovalen
test: test-secureboot-if-possible

# The boot policy end to end (tests/boot-policy-test.sh): changed copies of
# the release and the development stick, booted in QEMU - a changed
# kernel, critical file or service file, a missing critical file, no list
# or a damaged one each stop a release boot at the rescue console; a
# changed optional file is left out and the boot goes on; a development
# build boots on and says a release build would have stopped.
test-boot-policy: kovalen-release.iso kovalen.iso \
                  | $(if $(filter test,$(MAKECMDGOALS)),test-plain test-iommu test-secureboot-if-possible)
	tests/boot-policy-test.sh
test: test-boot-policy
.PHONY: test-boot-policy

# The kernel's boot stages, each made to fail or to stall (tests/boot-stage-test.sh).
test-boot-stages: kovalen-release.iso kovalen.iso \
                  | $(if $(filter test,$(MAKECMDGOALS)),test-boot-policy)
	tests/boot-stage-test.sh
test: test-boot-stages
.PHONY: test-boot-stages

# The boot menu's rescue console: bootcheck, fsck and passwd typed at it
# (tests/recovery-test.sh).
test-recovery: kovalen-release.iso kovalen.iso \
               | $(if $(filter test,$(MAKECMDGOALS)),test-boot-stages)
	tests/recovery-test.sh
test: test-recovery
.PHONY: test-recovery

# The boot menu at the keyboard: a release stick's can't be edited, under
# BIOS and UEFI (tests/boot-menu-test.sh, PLAN.md K131).
test-boot-menu: kovalen-release.iso kovalen.iso \
                | $(if $(filter test,$(MAKECMDGOALS)),test-recovery)
	tests/boot-menu-test.sh
test: test-boot-menu
.PHONY: test-boot-menu

# A stick written from the ISO (dd) gets a partition after its boot
# partitions, which stay untouched, and still starts by UEFI and by a BIOS
# (tests/gpt-stick-test.sh; PLAN.md "After Stage F", item 1). Then root's
# first login offers to keep the files there: Not now, Don't ask again,
# Set up, and a file kept across restarts (step 2). PARTS=step1 or
# PARTS=keep runs one half.
test-gpt-stick: kovalen.iso | $(if $(filter test,$(MAKECMDGOALS)),test-boot-menu)
	tests/gpt-stick-test.sh
test: test-gpt-stick
.PHONY: test-gpt-stick

# The secure screen and the lock, end to end (tests/secure-screen-test.sh,
# boot hardening item 9): log in, Ctrl+Alt+Del, lock, unlock, sign out.
test-secure-screen: kovalen.iso | $(if $(filter test,$(MAKECMDGOALS)),test-gpt-stick)
	tests/secure-screen-test.sh
test: test-secure-screen
.PHONY: test-secure-screen

# The development stick with SATA disks writable: its first entry with
# "sata=rw" (G6: SATA disks are read-only without it, like NVMe and USB
# disks). For the end-to-end tests whose SATA disk is the system disk.
build/limine-satarw.conf: build/limine.conf
	@awk '{ print } !done && /^    protocol: limine$$/ { print "    cmdline: sata=rw"; done = 1 }' $< > $@
build/kovalen-satarw.iso: build/limine-satarw.conf $(ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-satarw.conf,$@)

# Hardware that fails while Kovalen runs (tests/hw-fault-test.sh, boot
# hardening item 10): unreadable disks, a disk that dies, pulled devices.
test-hw-faults: build/kovalen-satarw.iso | $(if $(filter test,$(MAKECMDGOALS)),test-secure-screen)
	ISO=build/kovalen-satarw.iso tests/hw-fault-test.sh
test: test-hw-faults

# Foundation 2's exit check (tests/service-kill-test.sh): services killed
# from a Terminal on the desktop are started again by initk, and the
# desktop keeps working.
test-service-kill: build/kovalen-satarw.iso | $(if $(filter test,$(MAKECMDGOALS)),test-hw-faults)
	ISO=build/kovalen-satarw.iso tests/service-kill-test.sh
test: test-service-kill
.PHONY: test-service-kill

# The console's scrollback at the keyboard (tests/scrollback-test.sh): the
# boot menu's console only entry (build/limine-matrix-console.conf), root
# types `help`, then Shift+Page Up/Down; the screendumps are read back
# with the console's font.
build/kovalen-console.iso: build/limine-matrix-console.conf $(ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-matrix-console.conf,$@,test)
test-scrollback: build/kovalen-console.iso | $(if $(filter test,$(MAKECMDGOALS)),test-service-kill)
	tests/scrollback-test.sh build/kovalen-console.iso
test: test-scrollback
.PHONY: test-scrollback

# K step B's end-to-end check (tests/battery-test.sh): with the KTEST SSDT
# the battery is run down from a Terminal (`battery simulate`): the tray
# icon, the warnings, and at 2 % a clean shutdown by the kernel itself.
test-battery: build/kovalen-sim.iso | $(if $(filter test,$(MAKECMDGOALS)),test-scrollback)
	ISO=build/kovalen-sim.iso tests/battery-test.sh
test: test-battery
.PHONY: test-battery
.PHONY: test-hw-faults

# Host-side fuzzing of the disk, partition, USB and ELF parsers; adds
# fuzz-check-storage to `make test` and the `make fuzz` target.
include tools/fuzz/storage/fuzz.mk
# ... and of what the network, sound, input and console drivers read
# (G6); adds fuzz-check-drivers to `make test` and fuzz-drivers to `make fuzz`.
include tools/fuzz/drivers/fuzz.mk
# ... and of Kondensar's zip, tar, gzip and inflate readers; adds
# fuzz-archive-quick to `make test`.
include tools/fuzz/archive/fuzz.mk
# ... and of ACPICA's AML interpreter; adds fuzz-aml-quick to `make test`.
include tools/fuzz/acpica/fuzz.mk
# ... and of the boot folder's readers (the list of hashes, the bootloader's
# answers); adds fuzz-boot-quick to `make test`.
include tools/fuzz/boot/fuzz.mk
# ... and of Kovalen UI's theme reader; adds fuzz-kui-quick to `make test`.
include tools/fuzz/kui/fuzz.mk
# ... and of kosh's command-line parser (G8d); adds fuzz-kosh-quick to `make test`.
include tools/fuzz/kosh/fuzz.mk
# ... and of the Task Manager's JSON string writer (TK7); adds
# fuzz-taskmgr-quick to `make test`.
include tools/fuzz/taskmgr/fuzz.mk
# find's name patterns and command line (K1787): fuzz-find-quick in `make test`.
include tools/fuzz/find/fuzz.mk
# ... and of the Recorder's WAV reader; adds fuzz-wav-quick to `make test`.
include tools/fuzz/wav/fuzz.mk
# ... and of Notepad's text encodings (K559); adds fuzz-notepad-quick.
include tools/fuzz/notepad/fuzz.mk
# ... and of the Terminal's grid, paste and tab label (audit 17 L5).
include tools/fuzz/terminal/fuzz.mk
# ... and of a shortcut file's text; adds fuzz-shortcut-quick.
include tools/fuzz/shortcut/fuzz.mk
# ... and of the transfer engine's journal, read and resumed (TR1); adds
# fuzz-transfer-quick.
include tools/fuzz/transfer/fuzz.mk
# ... and of the picture decoders (audit 15); adds fuzz-images-quick.
include tools/fuzz/images/fuzz.mk

# --- host tests: kernel library code checked on the build machine ---------
# tests/host/string_test.c checks memcpy/memmove/memset (src/lib/string.c)
# against byte loops, for both of string.c's paths: with SSE2 (as user
# programs get it) and without (as the kernel does). Every symbol of the
# library copy gets an lo_ prefix, so it can't clash with the host's libc.
#
# G8c: the -asan variants build the same two paths with AddressSanitizer
# and UndefinedBehaviorSanitizer. objcopy can't rename their symbols (the
# sanitizer's own would get the prefix too), so there string.c's functions
# are renamed by -D instead; the test then runs random cases on blocks
# allocated to exactly the bytes a call may touch.
HOST_STRING_VARIANTS := sse2 nosse sse2-asan nosse-asan
HOST_STRING_RENAMES := $(foreach f,memcpy memmove memset memcmp memchr strlen strnlen strcmp \
                         strncmp strlcpy strchr strstr strrchr,-D$(f)=lo_$(f))
HOST_SANITIZE := -fsanitize=address,undefined -fno-sanitize-recover=all
build/host/string-%.o: src/lib/string.c src/lib/string.h GNUmakefile
	@mkdir -p $(dir $@)
	@gcc -std=gnu11 -O2 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
	    -fno-stack-protector -fno-PIC -Isrc \
	    $(if $(filter nosse%,$*),-mno-sse -mno-sse2,-msse2) \
	    $(if $(filter %-asan,$*),$(HOST_STRING_RENAMES) $(HOST_SANITIZE) -c $< -o $@,-c $< -o $@.tmp)
	@$(if $(filter %-asan,$*),true,objcopy --prefix-symbols=lo_ $@.tmp $@ && rm -f $@.tmp)
build/host/string_test-%: tests/host/string_test.c build/host/string-%.o
	@gcc -std=gnu11 -O2 -Wall -Wextra -Werror -no-pie \
	    $(if $(filter %-asan,$*),$(HOST_SANITIZE)) $^ -o $@

.PHONY: host-tests
host-tests: $(addprefix build/host/string_test-,$(HOST_STRING_VARIANTS))
	@for v in $(HOST_STRING_VARIANTS); do \
	    printf '==> host check (%s): ' $$v; build/host/string_test-$$v || exit 1; done

# src/lib's pure code with the sanitizers (G8c): unicode, format, time,
# dns, the log chain, the error explanations, the entropy judge and the
# saved random seed's files and crc32's constant tables (tests/host/lib_test.c).
# The error codes' list is made from abi/errno.h itself, so a code added
# there without a name and an explanation fails here.
LIB_HOST_SOURCES := src/lib/unicode.c src/lib/format.c src/lib/time.c src/lib/dns.c \
                    src/lib/log_chain.c src/lib/sha256.c src/lib/entropy_health.c \
                    src/lib/random_seed_file.c src/lib/blake2b.c src/lib/crc32.c \
                    src/lib/safe_name.c src/lib/shutdown_record.c user/lib/json_text.c
build/host/errno_codes.h: src/abi/errno.h GNUmakefile
	@mkdir -p $(dir $@)
	@sed -n 's/^#define \(E[A-Z0-9]*\) .*/X(\1)/p' $< > $@.new && mv $@.new $@
build/host/lib_test: tests/host/lib_test.c $(LIB_HOST_SOURCES) build/host/errno_codes.h \
                     user/include/json_text.h \
                     $(wildcard src/lib/*.h) src/abi/errno.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -Ibuild/host -iquote user/include -Wall -Wextra -Werror \
	    $(HOST_SANITIZE) tests/host/lib_test.c $(LIB_HOST_SOURCES) -o $@
.PHONY: lib-host-test
lib-host-test: build/host/lib_test
	@printf '==> host check: '; build/host/lib_test
host-tests: lib-host-test

# The /bin commands' JSON writer and strict reader (user/lib/json_write.c,
# K1790, docs/JSON_OUTPUT.md) with the sanitizers: exact output, escapes,
# integer edges, every misuse refused, the reader on good and bad input.
build/host/json_write_test: tests/host/json_write_test.c user/lib/json_write.c \
                            user/lib/json_text.c user/include/json_write.h \
                            user/include/json_text.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -iquote user/include -Wall -Wextra -Werror $(HOST_SANITIZE) \
	    tests/host/json_write_test.c user/lib/json_write.c user/lib/json_text.c -o $@
.PHONY: json-write-host-test
json-write-host-test: build/host/json_write_test
	@printf '==> host check: '; build/host/json_write_test
host-tests: json-write-host-test

# kosh's command-line parser (user/programs/kosh/parse.c; G8d) with the
# sanitizers: every part of the syntax, each refusal and each limit.
build/host/kosh_test: tests/host/kosh_test.c user/programs/kosh/parse.c \
                      user/programs/kosh/parse.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Iuser/programs/kosh -Wall -Wextra -Werror $(HOST_SANITIZE) \
	    tests/host/kosh_test.c user/programs/kosh/parse.c -o $@
.PHONY: kosh-host-test
kosh-host-test: build/host/kosh_test
	@printf '==> host check: '; build/host/kosh_test
host-tests: kosh-host-test

# find's name patterns and command line (user/lib/find_rules.c, K1787)
# and help's group words (user/include/help_group.h, K1786), with the
# sanitizers; and help's index of the commands (tools/command_index.sh):
# every command in exactly one known group, the script's refusals.
build/host/find_test: tests/host/find_test.c user/lib/find_rules.c user/include/find_rules.h \
                      user/include/help_group.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -iquote user/include -Wall -Wextra -Werror $(HOST_SANITIZE) \
	    tests/host/find_test.c user/lib/find_rules.c -o $@
.PHONY: find-host-test command-index-host-test
find-host-test: build/host/find_test
	@printf '==> host check: '; build/host/find_test
host-tests: find-host-test
command-index-host-test:
	@printf '==> host check: '; tests/host/command-index-test.sh build/host/command-index
host-tests: command-index-host-test

# The fuzz drivers themselves (K37): a crash that needs the inputs before
# it, replayed from the seed and run number the crash message gives, and
# -fork's fresh process per input (tests/host/fuzz-driver-test.sh).
.PHONY: fuzz-driver-host-test
fuzz-driver-host-test:
	@mkdir -p build/host
	@printf '==> host check: '; tests/host/fuzz-driver-test.sh build/host/fuzz-driver \
	    > build/host/fuzz-driver.log 2>&1 && tail -n 1 build/host/fuzz-driver.log || \
	    { cat build/host/fuzz-driver.log; exit 1; }
host-tests: fuzz-driver-host-test

# A shortcut file's text (user/fileops/shortcut_text.c) with the
# sanitizers: the format, every refusal of hostile bytes, and writing
# then reading back.
build/host/shortcut_test: tests/host/shortcut_test.c user/fileops/shortcut_text.c \
                          user/fileops/shortcut_text.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -iquote user -Wall -Wextra -Werror -DSHORTCUT_HOST \
	    $(HOST_SANITIZE) tests/host/shortcut_test.c user/fileops/shortcut_text.c -o $@
.PHONY: shortcut-host-test
shortcut-host-test: build/host/shortcut_test
	@printf '==> host check: '; build/host/shortcut_test
host-tests: shortcut-host-test

# The transfer engine's pure parts (user/transfer/journal.c, policy.c)
# with the sanitizers: the job and its paths, records written and read
# back, journals cut by a power cut or made hostile, every rule.
build/host/transfer_test: tests/host/transfer_test.c user/transfer/journal.c \
                          user/transfer/policy.c user/transfer/sumlist.c user/transfer/sumlist.h \
                          user/transfer/journal.h \
                          user/transfer/policy.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -iquote user -Wall -Wextra -Werror -DTRANSFER_HOST \
	    $(HOST_SANITIZE) tests/host/transfer_test.c user/transfer/journal.c \
	    user/transfer/policy.c user/transfer/sumlist.c -o $@
.PHONY: transfer-host-test
transfer-host-test: build/host/transfer_test
	@printf '==> host check: '; build/host/transfer_test
host-tests: transfer-host-test

# transferk's seal on its journals (user/transfer/seal.c, K814): sealed
# piece by piece, opened, planted or changed ones refused, tails dropped.
build/host/transfer_seal_test: tests/host/transfer_seal_test.c user/transfer/seal.c \
                               user/transfer/seal.h src/lib/sha256.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -iquote user -Wall -Wextra -Werror -DTRANSFER_HOST \
	    $(HOST_SANITIZE) tests/host/transfer_seal_test.c user/transfer/seal.c src/lib/sha256.c -o $@
.PHONY: transfer-seal-host-test
transfer-seal-host-test: build/host/transfer_seal_test
	@printf '==> host check: '; build/host/transfer_seal_test
host-tests: transfer-seal-host-test

# The transfer engine itself (engine.c, pipeline.c) on an in-memory disk
# that fails on demand: every rule of docs/TRANSFERS.md sections 3, 4 and
# 10, with and without the reader thread, and a crash at every journal
# write followed by a resume.
TRANSFER_ENGINE_SOURCES := user/transfer/engine.c user/transfer/pipeline.c \
                           user/transfer/journal.c user/transfer/policy.c user/transfer/undo.c \
                           user/transfer/sumlist.c \
                           src/lib/blake2b.c
build/host/transfer_engine_test: tests/host/transfer_engine_test.c $(TRANSFER_ENGINE_SOURCES) \
                                 user/transfer/engine.h user/transfer/journal.h \
                                 user/transfer/policy.h user/transfer/undo.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -iquote user -Wall -Wextra -Werror -DTRANSFER_HOST \
	    $(HOST_SANITIZE) -pthread tests/host/transfer_engine_test.c $(TRANSFER_ENGINE_SOURCES) -o $@
.PHONY: transfer-engine-host-test
transfer-engine-host-test: build/host/transfer_engine_test
	@printf '==> host check: '; build/host/transfer_engine_test
host-tests: transfer-engine-host-test
# transferk's queue and rules (user/transfer/service.c) on the engine
# test's in-memory disk with fake ports: once with ASan/UBSan, once with
# ThreadSanitizer (the jobs run on threads of their own, docs/TRANSFERS.md
# section 11), which must report nothing.
TRANSFER_SERVICE_SOURCES := tests/host/transfer_service_test.c user/transfer/service.c \
                            $(TRANSFER_ENGINE_SOURCES)
TRANSFER_SERVICE_CFLAGS := -std=gnu11 -O1 -g -Isrc -iquote user -iquote tests/host -Wall -Wextra \
                           -Werror -Wno-unused-function -Wno-unused-variable -DTRANSFER_HOST -pthread
build/host/transfer_service_test: $(TRANSFER_SERVICE_SOURCES) tests/host/transfer_engine_test.c \
                                  user/transfer/service.h user/transfer/protocol.h \
                                  user/transfer/engine.h user/transfer/journal.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc $(TRANSFER_SERVICE_CFLAGS) $(HOST_SANITIZE) $(TRANSFER_SERVICE_SOURCES) -o $@
build/host/transfer_service_tsan: $(TRANSFER_SERVICE_SOURCES) tests/host/transfer_engine_test.c \
                                  user/transfer/service.h user/transfer/protocol.h \
                                  user/transfer/engine.h user/transfer/journal.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host, ThreadSanitizer)"
	@gcc $(TRANSFER_SERVICE_CFLAGS) -fsanitize=thread $(TRANSFER_SERVICE_SOURCES) -o $@
.PHONY: transfer-service-host-test
transfer-service-host-test: build/host/transfer_service_test build/host/transfer_service_tsan
	@printf '==> host check: '; build/host/transfer_service_test
	@printf '==> host check (ThreadSanitizer): '; TSAN_OPTIONS=halt_on_error=1 build/host/transfer_service_tsan
host-tests: transfer-service-host-test

# app.conf (user/lib/appconf.c) with the sanitizers: the keys, their
# defaults and refusals, and the `category` line the Open > menu reads.
build/host/appconf_test: tests/host/appconf_test.c user/lib/appconf.c user/include/appconf.h \
                         GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -I tools/fuzz/net/shim -I src -I user/include -Wall -Wextra -Werror \
	    $(HOST_SANITIZE) tests/host/appconf_test.c user/lib/appconf.c -o $@
.PHONY: appconf-host-test
appconf-host-test: build/host/appconf_test
	@printf '==> host check: '; build/host/appconf_test
host-tests: appconf-host-test

# The Virtual Keyboard's pure part (user/programs/vkeyboard/vk_board.c,
# with the kernel's keyboard layouts) with the sanitizers: the boards and
# their geometry, hit-testing, the labels per layout, and what clicks send.
build/host/vkeyboard_test: tests/host/vkeyboard_test.c user/programs/vkeyboard/vk_board.c \
                           user/programs/vkeyboard/vk_board.h src/input/keymap.c \
                           src/input/keymap.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -iquote user/programs/vkeyboard -Wall -Wextra -Werror \
	    $(HOST_SANITIZE) tests/host/vkeyboard_test.c user/programs/vkeyboard/vk_board.c \
	    src/input/keymap.c -o $@
.PHONY: vkeyboard-host-test
vkeyboard-host-test: build/host/vkeyboard_test
	@printf '==> host check: '; build/host/vkeyboard_test
host-tests: vkeyboard-host-test

# The panel's list of transferk's jobs (user/programs/desktop/
# transfer_jobs.c: a full list, a watch's answer with lost messages).
build/host/transfer_jobs_test: tests/host/transfer_jobs_test.c \
                               user/programs/desktop/transfer_jobs.c \
                               user/programs/desktop/transfer_jobs.h \
                               user/transfer/protocol.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DTRANSFER_JOBS_HOST -iquote user -iquote user/programs/desktop \
	    -Wall -Wextra -Werror $(HOST_SANITIZE) tests/host/transfer_jobs_test.c \
	    user/programs/desktop/transfer_jobs.c -o $@
.PHONY: transfer-jobs-host-test
transfer-jobs-host-test: build/host/transfer_jobs_test
	@printf '==> host check: '; build/host/transfer_jobs_test
host-tests: transfer-jobs-host-test

# The Magnifier's lens (user/programs/desktop/lens.c: where it goes, the
# magnified picture, its outline and label) with the sanitizers.
build/host/lens_test: tests/host/lens_test.c user/programs/desktop/lens.c \
                      user/programs/desktop/lens.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -Iuser -Iuser/include -iquote user/programs/desktop \
	    -Wall -Wextra -Werror $(HOST_SANITIZE) tests/host/lens_test.c \
	    user/programs/desktop/lens.c user/gfx/surface.c user/gfx/draw.c user/gfx/shapes.c \
	    user/gfx/font.c user/gfx/fontpack.c -lm -o $@
.PHONY: lens-host-test
lens-host-test: build/host/lens_test
	@printf '==> host check: '; build/host/lens_test
host-tests: lens-host-test

# The desktop's trust rules at its message boundary (user/programs/
# desktop/gates.c, audit 15: agents per request, the kept client places,
# the lock, the tray, the question places, text cleaning, the root
# dialog's wording and back-off, the backlog's tiers) and the wm
# library's full-queue choice (user/wm/evqueue.c), with the sanitizers.
build/host/desk_gates_test: tests/host/desk_gates_test.c user/programs/desktop/gates.c \
                            user/programs/desktop/gates.h user/wm/evqueue.c user/wm/evqueue.h \
                            user/wm/protocol.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -Iuser -Iuser/include -iquote user/programs/desktop \
	    -Wall -Wextra -Werror $(HOST_SANITIZE) tests/host/desk_gates_test.c \
	    user/programs/desktop/gates.c user/wm/evqueue.c user/gfx/font.c user/gfx/fontpack.c \
	    user/gfx/surface.c user/gfx/draw.c user/gfx/shapes.c -lm -o $@
.PHONY: desk-gates-host-test
desk-gates-host-test: build/host/desk_gates_test
	@printf '==> host check: '; build/host/desk_gates_test
host-tests: desk-gates-host-test

# The system's WAV reader and writer (user/lib/wav.c: the Recorder's and
# Music's) with the sanitizers: each kind of file, each refusal, the
# conversions, the rate halving's filter, and random damage.
build/host/wav_test: tests/host/wav_test.c user/lib/wav.c user/include/wav.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DWAV_HOST -Iuser/include -Wall -Wextra -Werror \
	    $(HOST_SANITIZE) tests/host/wav_test.c user/lib/wav.c -lm -o $@
.PHONY: wav-host-test
wav-host-test: build/host/wav_test
	@printf '==> host check: '; build/host/wav_test
host-tests: wav-host-test

# Notepad's text encodings (user/programs/notepad/encoding.c, K559) with
# the sanitizers: detection, every Windows-1252 byte and UTF-16 unit
# written back unchanged, refusals at the right place, pieces cut anywhere.
build/host/notepad_encoding_test: tests/host/notepad_encoding_test.c \
                                  user/programs/notepad/encoding.c \
                                  user/programs/notepad/encoding.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DNOTEPAD_HOST -Iuser/programs/notepad -Wall -Wextra -Werror \
	    $(HOST_SANITIZE) tests/host/notepad_encoding_test.c user/programs/notepad/encoding.c -o $@
.PHONY: notepad-encoding-host-test
notepad-encoding-host-test: build/host/notepad_encoding_test
	@printf '==> host check: '; build/host/notepad_encoding_test
host-tests: notepad-encoding-host-test

# Kondensar (user/lib/kondensar) on the build machine, with the sanitizers:
# tests/host/kondensar_test.c over the archives tests/make-kondensar-archives.py
# makes (the host's zip, tar and gzip, and hostile ones made byte by byte),
# then tests/host/kondensar-check.sh has unzip, tar and gzip judge the
# archives Kondensar made. `make kondensar-host-test KZ_BIG=1` adds a file
# of 4 GiB + 1 MiB through zip and tar (about three minutes; 4 GiB of disk
# for a moment).
KZ_LIB_SOURCES := $(filter-out %/kz_platform.c,$(wildcard user/lib/kondensar/*.c))
KZ_LIB_HEADERS := $(wildcard user/lib/kondensar/*.h user/lib/kondensar/miniz/*.h \
                    user/lib/kondensar/miniz/*.c) user/include/kondensar.h
KZ_HOST_CFLAGS := -std=gnu11 -O1 -g -DKZ_HOST -Isrc -Iuser/include -Iuser/lib/kondensar \
                  -Wall -Wextra -Werror -Wno-format-truncation \
                  -fsanitize=address,undefined -fno-sanitize-recover=undefined
build/kondensar-archives/.made: tests/make-kondensar-archives.py
	@mkdir -p $(dir $@)
	@echo "  GEN  $(dir $@) (the host's zip, tar, gzip; hostile archives)"
	@python3 tests/make-kondensar-archives.py $(dir $@)
	@touch $@
build/host/kondensar_test: tests/host/kondensar_test.c tests/host/kondensar_platform.c \
                           $(KZ_LIB_SOURCES) src/lib/crc32.c $(KZ_LIB_HEADERS) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc $(KZ_HOST_CFLAGS) $(filter %.c,$(filter-out user/lib/kondensar/miniz/%,$^)) -o $@

.PHONY: kondensar-host-test
kondensar-host-test: build/host/kondensar_test build/kondensar-archives/.made
	@ASAN_OPTIONS=detect_leaks=1 build/host/kondensar_test build/kondensar-archives \
	    build/host/kondensar-work $(if $(KZ_BIG),big)
	@tests/host/kondensar-check.sh build/host/kondensar-work build/kondensar-archives/src
	@rm -f build/host/kondensar-work/big.zip build/host/kondensar-work/big.tar
host-tests: kondensar-host-test

# The SYS_NET operation numbers (K410): pinned, unique, each in its part's
# band of net.c's net_syscall. build/host/net_ops.h lists every operation
# the headers' operation blocks define, so a new one must be pinned in
# tests/host/net_ops_test.c, where it is judged.
build/host/net_ops.h: src/abi/net.h src/abi/netservice.h GNUmakefile
	@mkdir -p $(dir $@)
	@{ awk '/SYS_NET operations\./,/define NET_CONN_LOG /' src/abi/net.h; \
	   awk '/define NET_GUARD_LIST /,/define NET_APP_LAST /' src/abi/net.h; \
	   awk '/define NET_SVC_ATTACH /,/define NET_SVC_LAST /' src/abi/netservice.h; } | \
	  sed -n 's/^#define \(NET_[A-Z0-9_]*\) .*/X(\1)/p' | grep -v '_FIRST)\|_LAST)' > $@.new
	@mv $@.new $@
build/host/net_ops_test: tests/host/net_ops_test.c build/host/net_ops.h src/abi/net.h \
                         src/abi/netservice.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -Ibuild/host -Wall -Wextra -Werror $(HOST_SANITIZE) \
	    tests/host/net_ops_test.c -o $@
.PHONY: net-ops-host-test
net-ops-host-test: build/host/net_ops_test
	@printf '==> host check: '; build/host/net_ops_test
host-tests: net-ops-host-test

# The build's check of a stick's required files (tools/secureboot/
# check_required.sh, run by make_iso): made-up sticks that lack a required
# file or a service file in each way must fail, naming it.
.PHONY: required-files-host-test
required-files-host-test:
	@echo "==> host check: the required files of a stick"
	@tests/host/check-required-test.sh build/host/required-files
host-tests: required-files-host-test

# The frozen app interface's check (tools/app_interface.py) on copies of
# the headers broken on purpose: each break must fail, naming it (G4).
.PHONY: app-interface-host-test
app-interface-host-test:
	@echo "==> host check: the frozen app interface catches breaks"
	@tests/host/app-interface-test.sh build/host/app-interface
host-tests: app-interface-host-test

# The system call contract (tools/syscall_contract.py, K1713): the tree's
# calls and handlers agree, and copies with drift on purpose (K1710's
# four-argument SYS_SECURITY and more) each fail, naming the call.
.PHONY: syscall-contract-host-test
syscall-contract-host-test:
	@printf '==> host check: '; python3 tools/syscall_contract.py check
	@echo "==> host check: the system call contract catches drift"
	@tests/host/syscall-contract-test.sh build/host/syscall-contract
host-tests: syscall-contract-host-test

# The kernel version file's reader (tools/kernel_version.sh): the real
# kernel-version.txt reads cleanly; each kind of damaged file is refused.
.PHONY: kernel-version-host-test
kernel-version-host-test:
	@echo "==> host check: the kernel version file"
	@tests/host/kernel-version-test.sh build/host/kernel-version
host-tests: kernel-version-host-test

# Settings' pure rules (tests/host/settings_rules_test.c): the default
# apps' types and stored choices (user/fileops/default_apps_rules.c) and
# the per-app notification switches and record (user/lib/notify_rules.c),
# with hostile and random input.
build/host/settings_rules_test: tests/host/settings_rules_test.c \
                                user/fileops/default_apps_rules.c user/lib/notify_rules.c \
                                user/fileops/default_apps_rules.h user/include/notify_rules.h \
                                GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DDEFAULT_APPS_HOST -DNOTIFY_RULES_HOST -iquote user -Iuser/include -Wall -Wextra \
	    -Werror $(HOST_SANITIZE) tests/host/settings_rules_test.c \
	    user/fileops/default_apps_rules.c user/lib/notify_rules.c -o $@
.PHONY: settings-rules-host-test
settings-rules-host-test: build/host/settings_rules_test
	@printf '==> host check: '; build/host/settings_rules_test
host-tests: settings-rules-host-test

# The Pantheon panel's item list (user/lib/panel_items.c, shell stage 2):
# the defaults, hand-edited values, moving and hiding, random values.
build/host/panel_items_test: tests/host/panel_items_test.c user/lib/panel_items.c \
                             user/include/panel_items.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DPANEL_ITEMS_HOST -Iuser/include -Wall -Wextra -Werror \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    tests/host/panel_items_test.c user/lib/panel_items.c -o $@
.PHONY: panel-items-host-test
panel-items-host-test: build/host/panel_items_test
	@printf '==> host check: '; build/host/panel_items_test
host-tests: panel-items-host-test

# The desktop icons' layout (user/lib/desk_icons.c, K1023): the defaults
# are the old grid, hostile values, the uniform grid from each corner with
# the panel at each edge, the scale, free placement over random layouts.
build/host/desk_icons_test: tests/host/desk_icons_test.c user/lib/desk_icons.c \
                            user/include/desk_icons.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DDESK_ICONS_HOST -Iuser/include -Wall -Wextra -Werror \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    tests/host/desk_icons_test.c user/lib/desk_icons.c -o $@
.PHONY: desk-icons-host-test
desk-icons-host-test: build/host/desk_icons_test
	@printf '==> host check: '; build/host/desk_icons_test
host-tests: desk-icons-host-test
# The notification islands' places and moves (user/lib/islands.c, K1310)
# and the pop-up settings in desktop_prefs.h: every position with the
# panel at each edge, the distance, the stack, the slide, random areas.
# K1310 step 2: also the live islands' message check (user/wm/island.c),
# with a million random and mutated messages, and the progress line;
# notify --live's line reader (user/include/line_feed.h).
build/host/islands_test: tests/host/islands_test.c user/lib/islands.c user/include/islands.h \
                         user/include/desktop_prefs.h user/include/line_feed.h user/wm/island.c user/wm/protocol.h \
                         GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Iuser/include -Iuser -Isrc -Wall -Wextra -Werror \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    tests/host/islands_test.c user/lib/islands.c user/wm/island.c -o $@
.PHONY: islands-host-test
islands-host-test: build/host/islands_test
	@printf '==> host check: '; build/host/islands_test
host-tests: islands-host-test
# fetch's download island (K1322; user/musl/programs/fetch_island.c): who
# may show one (never an agent, never -q), when, its words and ring, and
# every island - random names and sizes included - built by the library's
# wm_island_build (user/wm/island_build.c) and passing the desktop's check.
build/host/fetch_island_test: tests/host/fetch_island_test.c user/musl/programs/fetch_island.c                               user/musl/programs/fetch_island.h user/wm/island_build.c                               user/wm/island.c user/wm/protocol.h user/wm/wm.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -DISLAND_BUILD_HOST -Iuser/include -Iuser -Isrc \
	    -Iuser/musl/programs -Wall -Wextra -Werror \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    tests/host/fetch_island_test.c user/musl/programs/fetch_island.c \
	    user/wm/island_build.c user/wm/island.c -o $@
.PHONY: fetch-island-host-test
fetch-island-host-test: build/host/fetch_island_test
	@printf '==> host check: '; build/host/fetch_island_test
host-tests: fetch-island-host-test
# The Applications launcher's settings and snug size (user/lib/
# launcher_prefs.c, K1030-K1033): defaults, hostile values, the safe
# minimum of Lock and Power, sizes for few and many apps, random rooms.
build/host/launcher_prefs_test: tests/host/launcher_prefs_test.c user/lib/launcher_prefs.c \
                                user/include/launcher_prefs.h GNUmakefile
	@gcc -std=gnu11 -O1 -g -DLAUNCHER_PREFS_HOST -Iuser/include -Wall -Wextra -Werror \
	    tests/host/launcher_prefs_test.c user/lib/launcher_prefs.c -o $@
.PHONY: launcher-prefs-host-test
launcher-prefs-host-test: build/host/launcher_prefs_test
	@printf '==> host check: '; build/host/launcher_prefs_test
host-tests: launcher-prefs-host-test

# The power kit's model (src/drivers/power/power_model.c): known answers
# and a million random inputs through the fuzzer's checks, strict warnings
# and the sanitizers (G6).
build/host/power_model_test: tests/host/power_model_test.c tools/fuzz/storage/fuzz_power.c \
                             src/drivers/power/power_model.c src/drivers/power/power_model.h \
                             src/abi/hwinfo.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all tests/host/power_model_test.c \
	    tools/fuzz/storage/fuzz_power.c src/drivers/power/power_model.c -o $@
.PHONY: power-model-host-test
power-model-host-test: build/host/power_model_test
	@printf '==> host check: '; build/host/power_model_test
host-tests: power-model-host-test

# The exFAT formatter (src/fs/exfat_format.c; K492) with the sanitizers:
# volumes from 1 MiB to 300 GiB (sparse images) checked against the
# specification and by the host's fsck.exfat (exfatprogs; skipped with a
# note without it), cut-off formats, the refusals.
build/host/exfat_format_test: tests/host/exfat_format_test.c src/fs/exfat_format.c \
                              src/fs/exfat_format.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Isrc -Wall -Wextra -Werror $(HOST_SANITIZE) \
	    tests/host/exfat_format_test.c src/fs/exfat_format.c -o $@
.PHONY: exfat-format-host-test
exfat-format-host-test: build/host/exfat_format_test
	@printf '==> host check: '; build/host/exfat_format_test build/host
host-tests: exfat-format-host-test

# The font file and its reader (tests/host/font_test.c): every font the
# same, pixel for pixel, as when the fonts were compiled into the
# programs; each kind of damage refused; random damage never read past.
FONT_HOST_SOURCES := tests/host/font_test.c user/gfx/fontpack.c user/gfx/font.c \
                     user/gfx/surface.c user/gfx/fonts/sans_13.c user/gfx/fonts/mono_14.c
build/host/font_test: $(FONT_HOST_SOURCES) user/gfx/fontpack.h user/gfx/font.h user/gfx/gfx.h \
                      user/programs/gfxtest_fonts.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=undefined -Isrc -Iuser/include -Iuser $(FONT_HOST_SOURCES) -o $@
.PHONY: font-host-test
font-host-test: build/host/font_test $(FONTS)
	@echo '==> host check (fonts):'
	@build/host/font_test res/fonts/fonts.kfp
	@build/host/font_test res/fonts/display.kfp --display
host-tests: font-host-test

# The picture decoders' resource limits (tests/host/image_limits_test.c;
# audit 15): the JPEG decompression bomb, every decoder within its
# max_memory, a PNG with too little data, the JPEG DC prediction's
# overflow, a GIF's disposal-3 frames, a thumbnail cancelled.
IMAGE_HOST_SOURCES := $(addprefix user/gfx/,image.c inflate.c png.c jpeg.c gif.c exif.c bmp.c \
                        surface.c blit.c)
build/host/image_limits_test: tests/host/image_limits_test.c $(IMAGE_HOST_SOURCES) \
                              $(wildcard user/gfx/*.h) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc -Iuser/include -Iuser \
	    tests/host/image_limits_test.c $(IMAGE_HOST_SOURCES) -lm -o $@
.PHONY: image-limits-host-test
image-limits-host-test: build/host/image_limits_test
	@printf '==> host check: '; build/host/image_limits_test > build/host/image_limits.log 2>&1 && \
	    tail -n 1 build/host/image_limits.log || { cat build/host/image_limits.log; exit 1; }
host-tests: image-limits-host-test

# The login and lock screens' shared drawing (tests/host/login_test.c;
# user/programs/login/backdrop.c, face.c): the first stage's and the
# curtain's golden images (the same numbers `login --selftest` checks in
# Kovalen), the face's layout at every screen and text size, and the lock
# screen's blur. The Display faces come from res/fonts/display.kfp. `make
# login-shots` also writes the first stage and the curtain on the real
# wallpaper as PNGs (build/golden): normal and high contrast, 100 % and
# 150 % text, 12-hour, each corner menu open, several screen sizes.
LOGIN_HOST_SOURCES := tests/host/login_test.c tests/host/kui_host_fonts.c \
                      user/programs/login/backdrop.c user/programs/login/welcome.c \
                      user/programs/login/rootprompt.c user/programs/login/face.c \
                      user/programs/login/securedraw.c user/programs/login/randomness.c \
                      user/programs/login/keys.c src/input/keymap.c \
                      user/lib/caldate.c src/lib/time.c src/lib/format.c \
                      user/look/glyphs.c user/kui/theme.c \
                      user/gfx/surface.c user/gfx/draw.c user/gfx/shapes.c user/gfx/blit.c \
                      user/gfx/font.c user/gfx/fontpack.c user/gfx/bmp.c user/gfx/image.c \
                      user/gfx/png.c user/gfx/inflate.c user/gfx/jpeg.c user/gfx/gif.c \
                      user/gfx/exif.c
build/host/login_test: $(LOGIN_HOST_SOURCES) user/programs/login/login.h user/look/glyphs.h \
                       src/input/keymap.h src/abi/input.h \
                       user/include/keyboard_layouts.h user/include/calendar.h \
                       user/include/system_prefs.h user/include/desktop_prefs.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    $(LOGIN_HOST_SOURCES) -lm -o $@
.PHONY: login-host-test login-shots
login-host-test: build/host/login_test $(FONTS)
	@printf '==> host check: '; build/host/login_test res/fonts/fonts.kfp res/fonts/display.kfp res/wallpaper.png
login-shots: build/host/login_test $(FONTS)
	@mkdir -p build/golden
	@build/host/login_test res/fonts/fonts.kfp res/fonts/display.kfp res/wallpaper.png --out build/golden
	@python3 tools/golden_png.py build/golden >/dev/null
	@echo "login-shots: build/golden/login-*.png"
host-tests: login-host-test

# Kovalen UI's themes (tests/host/kui_test.c): dark.theme gives exactly the
# built-in values, light.theme is complete and readable (WCAG AA), and each
# kind of bad file is refused with its line.
KUI_HOST_SOURCES := tests/host/kui_test.c user/kui/theme.c
build/host/kui_test: $(KUI_HOST_SOURCES) user/kui/theme.h user/kui/tokens.h user/kui/sys.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Iuser $(KUI_HOST_SOURCES) -lm -o $@
# ... and its core (tests/host/kui_core_test.c): layout to the pixel, ids,
# the diff (painting only the damage equals painting everything), input,
# actions, limits, the meaning tree, and the sample window's golden images
# in both themes at 100% and 150% (written to build/golden as PNGs).
KUI_CORE_HOST_SOURCES := tests/host/kui_core_test.c tests/host/kui_host_fonts.c \
                         $(wildcard user/kui/*.c) \
                         user/gfx/surface.c user/gfx/draw.c user/gfx/shapes.c user/gfx/blit.c \
                         user/gfx/font.c user/gfx/fontpack.c user/gfx/damage.c user/gfx/bmp.c
build/host/kui_core_test: $(KUI_CORE_HOST_SOURCES) $(wildcard user/kui/*.h) user/programs/kuitest_sample.h \
                          user/programs/kui_examples.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    $(KUI_CORE_HOST_SOURCES) -lm -pthread -o $@
# ... and its catalogue and layout files (tests/host/kui_layout_test.c):
# docs/KUI_CATALOG.md is what the catalogue generates, files round-trip,
# the counter's file draws the C view's pixels, bad files are refused.
build/host/kui_layout_test: tests/host/kui_layout_test.c $(KUI_CORE_HOST_SOURCES) \
                            $(wildcard user/kui/*.h) user/programs/kui_examples.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    tests/host/kui_layout_test.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
	    -lm -pthread -o $@
# ... and when memory runs out (tests/host/kui_alloc_test.c; TK8s): every
# allocation kui makes refused in turn, malloc/calloc/realloc wrapped at
# link time; no crash, no leak, errors reported, the ui usable after.
build/host/kui_alloc_test: tests/host/kui_alloc_test.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
                           $(wildcard user/kui/*.h) user/programs/kui_examples.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    tests/host/kui_alloc_test.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
	    -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc -lm -pthread -o $@
# ... and its benchmarks (tests/host/kui_bench.c, the scenes in
# user/programs/kui_bench.h; docs/BENCHMARKS.md "kui"): -O2, no
# sanitizers. `make kui-bench` writes build/bench/kui-NAME/boot-N.txt
# (BENCH_BOOTS runs, default 3) for tools/bench_compare.py; the host
# checks run it once with --selftest (tiny rounds, every result there).
KUI_BENCH_SOURCES := tests/host/kui_bench.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES))
build/host/kui_bench: $(KUI_BENCH_SOURCES) $(wildcard user/kui/*.h) user/programs/kui_bench.h \
                      user/programs/kuitest_sample.h GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    $(KUI_BENCH_SOURCES) -lm -pthread -o $@
KUI_BENCH_NAME = kui-$(if $(BENCH_NAME),$(BENCH_NAME),$(shell git rev-parse --short HEAD))
.PHONY: kui-bench
kui-bench: build/host/kui_bench $(FONTS)
	@mkdir -p build/bench/$(KUI_BENCH_NAME)
	@for n in $(shell seq 1 $(if $(BENCH_BOOTS),$(BENCH_BOOTS),3)); do \
	    build/host/kui_bench res/fonts/fonts.kfp > build/bench/$(KUI_BENCH_NAME)/boot-$$n.txt || exit 1; \
	done
	@echo "kui-bench: build/bench/$(KUI_BENCH_NAME)"
# The catalogue's documentation, written again from user/kui/catalog.c.
.PHONY: kui-catalog-doc
kui-catalog-doc: build/host/kui_layout_test
	@build/host/kui_layout_test --catalog-doc docs/KUI_CATALOG.md
	@echo "  GEN  docs/KUI_CATALOG.md"
.PHONY: kui-host-test
kui-host-test: build/host/kui_test build/host/kui_core_test build/host/kui_layout_test \
               build/host/kui_alloc_test build/host/kui_bench $(FONTS)
	@printf '==> host check: '; build/host/kui_test res/themes/dark.theme res/themes/light.theme \
	    res/themes/high-contrast.theme
	@printf '==> host check: '; build/host/kui_layout_test res/fonts/fonts.kfp \
	    res/themes/dark.theme docs/KUI_CATALOG.md
	@mkdir -p build/golden
	@printf '==> host check: '; build/host/kui_core_test res/fonts/fonts.kfp \
	    res/themes/dark.theme res/themes/light.theme --out build/golden
	@python3 tools/golden_png.py build/golden >/dev/null
	@printf '==> host check: '; build/host/kui_alloc_test res/fonts/fonts.kfp res/themes/dark.theme
	@printf '==> host check: '; build/host/kui_bench res/fonts/fonts.kfp --selftest
	@mkdir -p build/host
	@printf '==> host check: '; sh tests/host/kui_api_check.sh build/host
host-tests: kui-host-test

# The QEMU runs put the same archives on their host-made disk
# (tests/run-tests.sh; src/proc/kondensar_test.c).
test-plain test-iommu test-one: build/kondensar-archives/.made

# --- sample apps ---------------------------------------------------------------
# Apps are not system programs: they are never boot modules (the boot
# entry is full, K216) and never in /bin. The sample app (apps/hello-
# window) is built like a program and packed with hostile packages into
# build/kapps (tests/make-kapps.py); the QEMU runs put them on their
# host-made disk (Kovalen/kapp), where `install` is tested
# (src/proc/kondensar_test.c, tests/gpt-stick-test.sh).
SAMPLE_APPS := hello-window
build/apps/%.o: apps/%.c GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $< (app)"
	@gcc $(USER_CFLAGS) -c $< -o $@
build/apps/hello-window/hello-window: $(patsubst apps/%.c,build/apps/%.o,$(wildcard apps/hello-window/*.c)) \
                                      $(USER_CRT0) $(USER_LIB) user/user.ld
	@echo "  LD   $@ (app)"
	@ld $(USER_LDFLAGS) $(USER_CRT0) $(filter build/apps/%.o,$^) $(USER_LIB) -o $@.full
	@strip --strip-debug -o $@ $@.full
build/kapps/.made: tests/make-kapps.py build/apps/hello-window/hello-window \
                   $(wildcard apps/hello-window/*) res/shapes.bmp
	@echo "  KAPP build/kapps"
	@python3 tests/make-kapps.py build/kapps build/apps/hello-window/hello-window \
	    apps/hello-window res/shapes.bmp
	@touch $@
# The Lua samples (TK6; docs/APPS-SDK.md "Apps in Lua"): app.conf and
# main.lua, packed with the runner (kui-lua, without its debug sections)
# as each app's program.
LUA_SAMPLE_APPS := lua-counter lua-todo lua-template
build/kapps/kui-lua: build/musl/bin/kui-lua
	@mkdir -p $(dir $@)
	@strip --strip-debug -o $@ $<
# The runner's notices, put in each package as licenses/: Lua's (the
# notice at the end of lua.h, as tools/make_licenses.sh takes it) and
# musl's COPYRIGHT.
build/kapps/kui-lua-notices.made: tools/kui_lua_notices.sh tools/fetch_lua.sh tools/fetch_musl.sh \
                                   $(LUA_TARBALL)
	@tools/kui_lua_notices.sh build/kapps/kui-lua-notices
	@touch $@
build/kapps/lua-%.kapp: tools/make_kapp.py build/kapps/kui-lua build/kapps/kui-lua-notices.made \
                        apps/lua-%/main.lua apps/lua-%/app.conf
	@echo "  KAPP $@ (Lua)"
	@python3 tools/make_kapp.py apps/lua-$* $@ --runner build/kapps/kui-lua \
	    --notices build/kapps/kui-lua-notices
# The C samples on Kovalen UI (TK8b): Contacts and the C template, each
# built by its own Makefile with only the app SDK, as an app outside this
# repository would be.
C_SAMPLE_APPS := contacts c-template
define c_sample_app
build/kapps/$(1).kapp: build/app-sdk.mk $$(wildcard apps/$(1)/*.c apps/$(1)/*.h) \
                       apps/$(1)/app.conf apps/$(1)/Makefile
	@$$(MAKE) --no-print-directory -C apps/$(1) SDK=$$(abspath build/app-sdk.mk) \
	    OUT=$$(abspath build/kapps)
endef
$(foreach a,$(C_SAMPLE_APPS),$(eval $(call c_sample_app,$(a))))
.PHONY: kapps
kapps: build/kapps/.made $(patsubst %,build/kapps/%.kapp,$(LUA_SAMPLE_APPS) $(C_SAMPLE_APPS))
test-plain test-iommu test-one: build/kapps/.made \
                                $(patsubst %,build/kapps/%.kapp,$(LUA_SAMPLE_APPS) $(C_SAMPLE_APPS))

# --- host fuzzers for the network stack --------------------------------------
# tools/fuzz/net/fuzz.mk: the kernel's network code built for this machine
# with the sanitizers. make test runs each target for a few seconds;
# make fuzz (or make fuzz-net) for minutes.
include tools/fuzz/net/fuzz.mk
# --- Kovalen's musl: the C library for ported programs (docs/MUSL.md) -------
include user/musl/musl.mk
# KCalculator's engine fuzzer needs LibBF's rules from musl.mk; adds
# fuzz-kcalc-quick.
include tools/fuzz/kcalc/fuzz.mk
# --- Rust programs on Kovalen's musl (docs/RUST.md) -------------------------
include user/rust/rust.mk
test: rust-check-test
# --- C# programs on Kovalen's musl (docs/CSHARP.md) -------------------------
include user/csharp/csharp.mk
test: csharp-check-test

# Kovalen UI's Lua binding (tests/host/kuilua_test.c; TK6): Lua 5.4.7 from
# the same SHA-256-checked tarball the musl build uses, compiled here for
# the build machine with the sanitizers, with kui and the binding. The
# sample apps' self-tests, the Lua counter against the C one pixel for
# pixel, and hostile scripts.
KUILUA_HOST_LUA_DIR := build/host/lua
KUILUA_HOST_LUA_SRC := $(filter-out %/lua.c %/luac.c,$(wildcard $(LUA_DIR)/src/*.c))
$(KUILUA_HOST_LUA_DIR)/liblua.a: $(LUA_DIR)/.unpacked
	@mkdir -p $(KUILUA_HOST_LUA_DIR)
	@echo "  CC   Lua $(LUA_VERSION) (host, sanitizers)"
	@cd $(KUILUA_HOST_LUA_DIR) && for f in $(filter-out %/lua.c %/luac.c,$(wildcard $(abspath $(LUA_DIR))/src/*.c)); do \
	    gcc -std=gnu99 -O1 -g -DLUA_USE_POSIX -fsanitize=address,undefined \
	        -fno-sanitize-recover=all -c $$f || exit 1; done
	@rm -f $@ && ar rcs $@ $(KUILUA_HOST_LUA_DIR)/*.o
KUILUA_SOURCES := $(wildcard user/musl/kuilua/*.c)
build/host/kuilua_test: tests/host/kuilua_test.c user/musl/kuilua/binding.c user/musl/kuilua/kuilua.h \
                        $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
                        $(wildcard user/kui/*.h) user/programs/kui_examples.h \
                        $(KUILUA_HOST_LUA_DIR)/liblua.a GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser -I$(LUA_DIR)/src \
	    tests/host/kuilua_test.c user/musl/kuilua/binding.c \
	    $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
	    $(KUILUA_HOST_LUA_DIR)/liblua.a -lm -pthread -o $@
# The designer's preview (TK8c; tools/kui_preview.c): a layout file drawn
# without its app into a BMP, `build/host/kui-preview FILE OUT.bmp ...`
# from the top folder. The host check draws the counter's file with it.
build/host/kui-preview: tools/kui_preview.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
                        $(wildcard user/kui/*.h) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    tools/kui_preview.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
	    -lm -pthread -o $@
.PHONY: kui-preview
kui-preview: build/host/kui-preview
kui-host-test: build/host/kui-preview

# The Contacts sample app (apps/contacts, TK8b): its own self-test on the
# build machine with the sanitizers (tests/host/contacts_test.c), the
# pictures' hashes the same as on Kovalen.
CONTACTS_SOURCES := $(filter-out apps/contacts/main.c,$(wildcard apps/contacts/*.c))
build/host/contacts_test: tests/host/contacts_test.c $(CONTACTS_SOURCES) $(wildcard apps/contacts/*.h) \
                          $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
                          $(wildcard user/kui/*.h) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -DCONTACTS_HOST -Isrc -Iuser/include -Iuser \
	    tests/host/contacts_test.c $(CONTACTS_SOURCES) \
	    $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) -lm -pthread -o $@
.PHONY: contacts-host-test
contacts-host-test: build/host/contacts_test $(FONTS)
	@mkdir -p build/golden build/host/contacts-tmp
	@printf '==> host check: '; build/host/contacts_test res/fonts/fonts.kfp \
	    res/themes/light.theme build/host/contacts-tmp --out build/golden
host-tests: contacts-host-test

# KCalculator (user/musl/kcalc, docs/KCALCULATOR.md) on the build machine
# with the sanitizers: its engine's own checks (tests/host/
# kcalc_engine_test.c: known values, precedence, domains, complex
# branches, formats, CODATA constants) and its self-test with the window
# headless (tests/host/kcalc_test.c), the pictures' hashes the same as on
# Kovalen. LibBF is built with AddressSanitizer only: its own code is not
# ours to change, and UBSan stops at its memcpy of zero bytes from NULL.
KCALC_HOST_ENGINE := $(addprefix user/musl/kcalc/,kcmath.c expr.c eval.c calculus.c numfmt.c consts.c sci.c stat.c table.c history.c)
KCALC_HOST_UI     := $(addprefix user/musl/kcalc/,look.c basic.c sciview.c app.c keep.c selftest.c) \
                     user/programs/calc/engine.c user/programs/calc/number.c \
                     user/programs/calc/display_font.c
build/host/kcalc-libbf.o build/host/kcalc-cutils.o: build/host/kcalc-%.o: $(LIBBF_DIR)/.unpacked
	@mkdir -p $(dir $@)
	@gcc -std=gnu11 -O1 -g -w -fsanitize=address -c $(LIBBF_DIR)/$*.c -o $@
build/host/kcalc-font.o: user/musl/kcalc/kcalc_font.c user/musl/kcalc/kcalc_font.h
	@mkdir -p $(dir $@)
	@gcc -std=gnu11 -O1 -Wall -Wextra -Werror -Isrc -Iuser/include -Iuser -c $< -o $@
build/host/kcalc_engine_test: tests/host/kcalc_engine_test.c $(KCALC_HOST_ENGINE) \
                              $(wildcard user/musl/kcalc/*.h) build/host/kcalc-libbf.o \
                              build/host/kcalc-cutils.o GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -I$(LIBBF_DIR) -Iuser/musl/kcalc \
	    tests/host/kcalc_engine_test.c $(KCALC_HOST_ENGINE) build/host/kcalc-libbf.o \
	    build/host/kcalc-cutils.o -lm -o $@
build/host/kcalc_test: tests/host/kcalc_test.c tests/host/kcalc_host_shim.c $(KCALC_HOST_ENGINE) \
                       $(KCALC_HOST_UI) $(wildcard user/musl/kcalc/*.h user/programs/calc/*.h) \
                       build/host/kcalc-libbf.o build/host/kcalc-cutils.o build/host/kcalc-font.o \
                       $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
                       $(wildcard user/kui/*.h) GNUmakefile
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -DKOVALEN_MUSL -Isrc -Iuser/include -Iuser \
	    -I$(LIBBF_DIR) tests/host/kcalc_test.c tests/host/kcalc_host_shim.c \
	    $(KCALC_HOST_ENGINE) $(KCALC_HOST_UI) build/host/kcalc-font.o \
	    build/host/kcalc-libbf.o build/host/kcalc-cutils.o \
	    $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) -lm -pthread -o $@
.PHONY: kcalc-host-test
kcalc-host-test: build/host/kcalc_engine_test build/host/kcalc_test $(FONTS)
	@printf '==> host check: '; build/host/kcalc_engine_test
	@mkdir -p build/golden
	@printf '==> host check: '; build/host/kcalc_test res/fonts/fonts.kfp \
	    res/themes/light.theme --out build/golden
host-tests: kcalc-host-test

.PHONY: kuilua-host-test
kuilua-host-test: build/host/kuilua_test $(FONTS)
	@mkdir -p build/golden
	@printf '==> host check: '; build/host/kuilua_test res/fonts/fonts.kfp \
	    res/themes/dark.theme res/themes/light.theme apps/lua-counter apps/lua-todo apps/lua-template \
	    --out build/golden
	@python3 tools/golden_png.py build/golden >/dev/null
	@# make_kapp keeps the developer's runner's name apart (an app named
	@# kui-lua would look like /bin/kui-lua)
	@mkdir -p build/host/kapp-kui-lua && printf 'name = x\nprogram = kui-lua\n' \
	    > build/host/kapp-kui-lua/app.conf && : > build/host/kapp-kui-lua/main.lua
	@if python3 tools/make_kapp.py build/host/kapp-kui-lua build/host/kapp-kui-lua.kapp \
	    --runner build/host/kapp-kui-lua/main.lua 2>/dev/null; then \
	    echo "make_kapp: a program named kui-lua was NOT refused"; exit 1; fi
	@echo "==> host check: make_kapp refuses an app program named kui-lua"
host-tests: kuilua-host-test
# --- the app SDK: what apps of other repositories build with ------------------
include user/musl/sdk.mk
test: fuzz-net-quick
# --- host fuzzers for TLS (G7c): Mbed TLS with our configuration, and kv_tls -
# tools/fuzz/tls/fuzz.mk (after musl.mk, which names Mbed TLS's sources).
include tools/fuzz/tls/fuzz.mk
test: fuzz-tls-quick

# --- the licence notices, /res/licenses (LICENSES, above; PLAN.md K259) ------
# One run of tools/make_licenses.sh makes them all, from the release
# tarballs (fetched like the programs they are in), Limine's and shim's
# downloads and the licence files kept in the tree. Never committed.
LICENSE_INPUTS := tools/make_licenses.sh $(wildcard tools/fetch_*.sh) GNUmakefile \
                  $(MUSL_TARBALL) $(LUA_TARBALL) $(ZLIB_TARBALL) $(SQLITE_TARBALL) \
                  $(MBEDTLS_TARBALL) $(CACERTS_FILE) $(LIBBF_TARBALL) \
                  $(SHIM_DIR)/copyright src/drivers/acpica/LICENSE.BSD-3-Clause src/lib/lz4/LICENSE.BSD-2-Clause \
                  user/lib/kondensar/miniz/LICENSE fonts/LICENSE-Inter.txt \
                  fonts/LICENSE-JetBrainsMono.txt build/firmware.list \
                  $(if $(FIRMWARE),$(wildcard firmware/LICENCE.iwlwifi_firmware))
$(LICENSES) &: $(LICENSE_INPUTS) | $(LIMINE_DIR)
	@echo "  GEN  build/licenses (the third-party licence notices)"
	@LIMINE_DIR=$(LIMINE_DIR) SHIM_DIR=$(SHIM_DIR) LIMINE_VERSION=$(LIMINE_VERSION) \
	    MUSL_SHIPPED="$(MUSL_SHIPPED)" tools/make_licenses.sh build/licenses \
	    $(if $(FIRMWARE),--firmware)
	@touch $(LICENSES)
.PHONY: licenses
licenses: $(LICENSES)
# The host check: the index lists every part with all its fields, every
# text it names is there (tests/host/licenses_check.py).
.PHONY: licenses-host-test
licenses-host-test: $(LICENSES) tests/host/licenses_check.py
	@echo '==> host check (licence notices):'
	@python3 tests/host/licenses_check.py build/licenses $(if $(FIRMWARE),--firmware)
host-tests: licenses-host-test

# A fault before the kernel's interrupt table is reported (K139): the test
# ISO's entry with "early_fault_test" added, which faults on purpose where
# the Legion's black screen came from. tests/early-fault-test.sh.
build/limine-early-fault.conf: build/limine-test.conf
	@sed 's/^\( *cmdline: selftest\)/\1 early_fault_test/' $< > $@
build/kovalen-early-fault.iso: build/limine-early-fault.conf $(TEST_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-early-fault.conf,$@,test,,,rust)
# And a crash inside a crash (K887): "nested_crash_test" panics with a
# report that faults on purpose; the end marker and the test exit must come.
build/limine-nested-crash.conf: build/limine-test.conf
	@sed 's/^\( *cmdline: selftest\)/\1 nested_crash_test/' $< > $@
build/kovalen-nested-crash.iso: build/limine-nested-crash.conf $(TEST_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-nested-crash.conf,$@,test,,,rust)
test-early-fault: build/kovalen-early-fault.iso build/kovalen-nested-crash.iso
	tests/early-fault-test.sh build/kovalen-early-fault.iso build/kovalen-nested-crash.iso
test: test-early-fault

# The boot option acpi=noaml (the menu's "ACPI's AML interpreter off"):
# the driver tests with the AML interpreter left off must pass as before,
# and the AML tests (src/drivers/acpi/aml_test.c) check it is really off
# and the old power-off is ready. Only the kernel tests count (ONE_TEST,
# as in test-one): the user-space checks (the network end to end, the
# disks) don't run with ktest.dirs.
build/limine-noaml.conf: build/limine-test.conf
	@sed 's#^\( *cmdline: selftest\)#\1 acpi=noaml ktest.dirs=src/drivers/#' $< > $@
build/kovalen-noaml.iso: build/limine-noaml.conf $(TEST_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-noaml.conf,$@,test,,,rust)
test-noaml: build/kovalen-noaml.iso build/kondensar-archives/.made \
            | $(if $(filter test,$(MAKECMDGOALS)),test-plain test-iommu)
	ONE_TEST=1 tests/run-tests.sh build/kovalen-noaml.iso
.PHONY: test-noaml
test: test-noaml

# C# on Kovalen (TK10; src/proc/csharp_test.c, docs/CSHARP.md section 6):
# the test image with the C# test programs added, running only the C#
# tests and the runner's two checks of where they run (ktest_test.c;
# ONE_TEST, as test-one). An image of its own because its 10.7 MB
# of boot files stay in RAM (K652, owner's decision). REPEAT=N runs them N
# times over in one boot; TEST_SMP=4 on 4 CPUs.
build/limine-csharp-test.conf: build/limine-csharp.conf FORCE
	@sed 's|^\( *cmdline: selftest\)|\1 ktest=csharp,c_sharp ktest.repeat=$(REPEAT)|' $< > $@.new
	@cmp -s $@.new $@ && rm -f $@.new || mv $@.new $@
build/kovalen-csharp.iso: build/limine-csharp-test.conf $(CSHARP_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-csharp-test.conf,$@,test,,build/csharp-test/hashes.b2,csharp)
test-csharp: build/kovalen-csharp.iso \
             | $(if $(filter test,$(MAKECMDGOALS)),test-plain test-iommu test-noaml)
	ONE_TEST=1 tests/run-tests.sh build/kovalen-csharp.iso
.PHONY: test-csharp
test: test-csharp

# The parts of `make test` that cover what changed since the last full
# test that passed (tests/quick-test.sh): for work in progress and merges.
# A release ISO still needs the full `make test`, which records the commit
# it passed on in build/last-full-test (the recipe runs only after every
# part passed). QUICK_LIST=1 only shows what would run.
test-quick:
	tests/quick-test.sh
.PHONY: test-quick
test:
	@mkdir -p build && git rev-parse HEAD > build/last-full-test && \
	  echo "==> make test passed on $$(git rev-parse --short HEAD); recorded for make test-quick"

# The Foundation's exit check with a file bigger than RAM: the stress
# test (src/proc/stress_test.c) with a 1200 MiB disk labelled STRESS for
# its 1 GB file. Slow on an emulated processor; not part of `make test`,
# which runs the same test with a small file.
test-stress:
	$(MAKE) test-one KTEST=foundation_stress STRESS_DISK_MB=1200 TEST_TIMEOUT=3600
.PHONY: test-stress

# src/lib together for a long time (K469, src/lib/lib_soak_test.c):
# formatting, the log, strings, crypto, random and the heap from three
# threads, checked for rounds getting slower and the heap growing. `make
# test` runs it for 4 s; this runs it SOAK_SECONDS (default an hour).
SOAK_SECONDS ?= 3600
test-soak:
	$(MAKE) test-one KTEST=lib_soak KTEST_CMDLINE=ktest.soak=$(SOAK_SECONDS) \
	  TEST_TIMEOUT=$$(( $(SOAK_SECONDS) + 900 ))
.PHONY: test-soak

# Memory pressure (K851, src/mm/mm_soak_test.c): programs wanting 1.2
# times the free RAM, compressed while they write, restarted each minute.
# `make test` runs it 20 s; this runs it SOAK_SECONDS.
test-mm-soak:
	$(MAKE) test-one KTEST=mm_pressure_soak KTEST_CMDLINE=mm.soak=$(SOAK_SECONDS) \
	  TEST_TIMEOUT=$$(( $(SOAK_SECONDS) + 900 ))
.PHONY: test-mm-soak

# One kernel test (or every test whose name contains KTEST; KTEST=a,b: a or b), REPEAT times
# over, to chase a failure that comes once in many runs:
#   make test-one KTEST=futex_in_shared_memory REPEAT=50
# KTEST_CMDLINE adds boot options, e.g. KTEST=tickless KTEST_CMDLINE=nohz=off.
# Every test up to one, in the full run's order, with a memory line after
# each (src/test/ktest.c; tools/ktest_mem.py sums them up):
#   make test-one KTEST_CMDLINE="ktest.until=notepad_editing ktest.mem=1"
KTEST ?=
REPEAT ?= 1
KTEST_CMDLINE ?=
# A KTEST naming the C# tests runs on the C# test image (the usual one
# leaves them out with ktest.not=csharp; docs/CSHARP.md section 6).
KTEST_CSHARP := $(findstring csharp,$(KTEST))
KTEST_BASE_CONF := $(if $(KTEST_CSHARP),build/limine-csharp.conf,build/limine-test.conf)
build/limine-ktest.conf: $(KTEST_BASE_CONF) FORCE
	@test -n "$(KTEST)$(findstring ktest.until=,$(KTEST_CMDLINE))" || { echo "make test-one: say which test, KTEST=part-of-its-name (or KTEST_CMDLINE=ktest.until=NAME: every test up to that one)"; exit 1; }
	@# The kernel keeps 255 characters of its command line and drops a word
	@# cut at the end (boot_cmdline_copy). A long line loses its last words
	@# first - the test image's options (sata=rw, usbdisk=rw ...), so tests
	@# would run without them - and a ktest= word reaching past character
	@# 255 is dropped whole, so the run would be every test, for an hour.
	@# Refuse any line that long instead.
	@kt='$(KTEST)'; test $${#kt} -le 159 || { echo "make test-one: KTEST is $${#kt} characters; the test runner keeps 159 (K740) and stops rather than run a different set. Split KTEST into shorter runs."; exit 1; }
	@line="$$(sed -n 's|^ *cmdline: selftest\(.*\)|selftest$(if $(KTEST), ktest=$(KTEST)) ktest.repeat=$(REPEAT)$(if $(KTEST_CMDLINE), $(KTEST_CMDLINE))\1|p' $<)"; \
	 test $${#line} -le 255 || { echo "make test-one: the test command line is $${#line} characters; the kernel keeps 255 (BOOT_CMDLINE_MAX) and would drop the options at its end (or the ktest= word, running every test). Split KTEST into shorter runs."; exit 1; }
	@sed 's|^\( *cmdline: selftest\)|\1$(if $(KTEST), ktest=$(KTEST)) ktest.repeat=$(REPEAT)$(if $(KTEST_CMDLINE), $(KTEST_CMDLINE))|' $< > $@.new
	@cmp -s $@.new $@ && rm -f $@.new || mv $@.new $@
build/kovalen-ktest.iso: build/limine-ktest.conf \
                         $(if $(KTEST_CSHARP),$(CSHARP_ISO_INPUTS),$(TEST_ISO_INPUTS)) | $(LIMINE_DIR)
	$(call make_iso,build/limine-ktest.conf,$@,test,,$(if $(KTEST_CSHARP),build/csharp-test/hashes.b2),$(if $(KTEST_CSHARP),csharp,rust))
test-one: build/kovalen-ktest.iso
	ONE_TEST=1 tests/run-tests.sh build/kovalen-ktest.iso

# The test runner's own checks that need runs of their own
# (tests/ktest-harness-test.sh; audit 13): a choice that matches no test
# and a bad number option are refused, and a test that never ends is
# named by the watchdog, with where it waits, and fails the run.
test-harness: | $(if $(filter test,$(MAKECMDGOALS)),test-plain test-iommu)
	tests/ktest-harness-test.sh
test: test-harness
.PHONY: test-harness

# The normal image with the random generator not counting the CPU or the
# boot's timing jitter, so it starts NOT READY: tests/randomness-shots.sh
# takes the login screen's randomness line and Settings' training from it.
build/limine-random.conf: build/limine.conf
	@awk '{ print } /path: boot\(\):\/boot\/kernel.elf/ && !done { \
	    print "    cmdline: random.trust_cpu=off random.trust_jitter=off"; done = 1 }' $< > $@
build/kovalen-random.iso: build/limine-random.conf $(ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-random.conf,$@,)
fuzz: fuzz-net fuzz-tls

# --- benchmarks --------------------------------------------------------------
# The kernel's benchmarks (src/test/kbench.h): booted in QEMU like the
# tests, with "selftest kbench"; results in build/bench/NAME.txt.
#   make bench KBENCH=mm BENCH_NAME=before
#   make bench KBENCH=mm BENCH_NAME=after
#   tools/bench_compare.py build/bench/before build/bench/after
# KBENCH picks suites by name (as KTEST does tests; empty: all),
# BENCH_REPEAT runs them N times over in one boot, BENCH_BOOTS boots the
# machine N times (default 3: the noise between boots is the larger),
# BENCH_SMP / BENCH_MEM change the machine (default 4 processors, 1 GiB).
# Results: build/bench/NAME/boot-N.txt. BENCH_NAME defaults to the
# commit and the suites.
KBENCH ?=
BENCH_REPEAT ?= 1
BENCH_NAME ?= $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)$(if $(shell git status --porcelain --untracked-files=no 2>/dev/null),-dirty)$(if $(KBENCH),-$(subst $(COMMA),+,$(KBENCH)))
COMMA := ,
# On the C# test image: the bench machine has 1 GiB, and csharp_bench
# starts cshello.
build/limine-bench.conf: build/limine-csharp.conf FORCE
	@sed 's|^\( *cmdline: selftest\)|\1 kbench$(if $(KBENCH), kbench.only=$(KBENCH)) kbench.repeat=$(BENCH_REPEAT)|' $< > $@.new
	@cmp -s $@.new $@ && rm -f $@.new || mv $@.new $@
build/kovalen-bench.iso: build/limine-bench.conf $(CSHARP_ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-bench.conf,$@,test,,build/csharp-test/hashes.b2,csharp)
bench: build/kovalen-bench.iso
	flock /tmp/kovalen-qemu.lock tests/run-bench.sh build/kovalen-bench.iso $(BENCH_NAME)
.PHONY: bench

# --- the hardware matrix -----------------------------------------------------
# Boots the NORMAL kernel (desktop session and all) on many virtual machines
# - little and lots of RAM, BIOS and UEFI, no ACPI, no PS/2, no screen, odd
# disks, ... - and checks each boots and ends up in the desktop, or in the
# console for the right reason. See tests/hw-matrix.sh.
# Its ISOs differ from kovalen.iso only in limine.conf: no menu timeout,
# and a choice of entry, a missing desktop program, or initk=off.
build/limine-matrix.conf: build/limine.conf
	@sed 's/^timeout:.*/timeout: 0/' $< > $@
build/limine-matrix-console.conf: build/limine-matrix.conf
	@{ echo "default_entry: 2"; cat $<; } > $@
build/limine-matrix-nodesktop.conf: build/limine-matrix.conf
	@grep -Ev 'boot/bin/desktop(#[0-9a-f]+)?$$' $< > $@
# The first entry with initk=off: no services, the rescue console.
build/limine-matrix-rescue.conf: build/limine-matrix.conf
	@awk '{ print } !done && /^    protocol: limine$$/ { print "    cmdline: initk=off"; done = 1 }' $< > $@

# One rule for all four ISOs (they always change together).
build/kovalen-matrix.stamp: build/limine-matrix.conf build/limine-matrix-console.conf \
                            build/limine-matrix-nodesktop.conf build/limine-matrix-rescue.conf \
                            $(ISO_INPUTS) | $(LIMINE_DIR)
	$(call make_iso,build/limine-matrix.conf,build/kovalen-matrix.iso,test)
	$(call make_iso,build/limine-matrix-console.conf,build/kovalen-matrix-console.iso,test)
	$(call make_iso,build/limine-matrix-nodesktop.conf,build/kovalen-matrix-nodesktop.iso,test)
	$(call make_iso,build/limine-matrix-rescue.conf,build/kovalen-matrix-rescue.iso,test)
	@touch $@

hw-matrix: build/kovalen-matrix.stamp
	tests/hw-matrix.sh

# --- optional: try it in QEMU instead of VMware -----------------------------
# -serial stdio shows the serial port output in your terminal.
run: kovalen.iso
	qemu-system-x86_64 -M pc -m 256M -cdrom kovalen.iso -serial stdio

clean:
	rm -rf build kovalen.iso kovalen-release.iso

distclean: clean
	rm -rf $(LIMINE_DIR) $(SHIM_DIR)

# Header dependencies written by gcc -MMD (ignored if they don't exist yet).
# The release kernel's own copies (build/obj-release) too: without them a
# header change left a stale release object linked into the signed kernel.
-include $(patsubst build/obj/%.o,build/obj-release/%.d,$(RELEASE_VARIANT_OBJECTS))
-include $(OBJECTS:.o=.d) $(USER_LIB_OBJECTS:.o=.d) \
         $(patsubst %,build/user/programs/%.d,$(SINGLE_PROGRAMS)) \
         $(FOLDER_PROGRAM_OBJECTS:.o=.d) \
         $(patsubst %,build/user/commands/%.d,$(COMMAND_PROGRAMS))
