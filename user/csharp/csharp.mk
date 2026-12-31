# =============================================================================
# csharp.mk - C# programs for Kovalen (docs/CSHARP.md, PLAN.md TK10),
# included by the GNUmakefile after musl.mk and rust.mk.
#
# .NET NativeAOT compiles a C# program ahead of time on the PC, for
# linux-musl-x64, into one static program linked against KOVALEN's musl
# (tools/kovalen-dotnet with user/csharp/Kovalen.props; the linker is
# tools/kovalen-dotnet-link). Nothing compiles code while the program runs.
# A program is a folder of user/csharp/ holding NAME.csproj:
#
#   user/csharp/NAME/NAME.csproj   -> build/csharp/prog/NAME
#
# then checked by tools/csharp_check_program.sh (the Kovalen mark, static
# at a fixed address, W^X, no system call instruction outside Kovalen's
# musl, NativeAOT's code and the GC's settings for Kovalen in it) and
# copied to build/user/bin/, where the image rules strip it as every
# program. Kovalen.Kui (user/csharp/Kovalen.Kui) is not a program: a
# program with a window imports its Kovalen.Kui.props, which compiles the
# binding into it and links kui from the musl bridge (libkovalen-musl.a).
#
# The SDK and the packages: tools/fetch_dotnet.sh fetches them (SHA-256 and
# SHA-512 pinned) into external/ and unpacks them into build/csharp/sdk;
# the builds restore offline from that folder alone. Like the Rust
# programs these are test programs (CSHARP_PROGRAMS in the GNUmakefile), on
# the C# test image only (`make test-csharp`, K652): `make` and `make
# release` never need the SDK.
#
#   make csharp              build every C# program
#   make csharp-check-test   the check refuses what it must (part of make test)
#   make kui-cs-binding      write the generated binding again (after a
#                            catalogue change; the host test fails until then)
# =============================================================================
CSHARP_DIR      := build/csharp
DOTNET_SDK_DIR  := $(CSHARP_DIR)/sdk
DOTNET_PINNED   := $(DOTNET_SDK_DIR)/kovalen-pinned.txt
CSHARP_TOOLS    := tools/kovalen-dotnet tools/kovalen-dotnet-link tools/kovalen_dotnet_cookie.c tools/kovalen_dotnet_gc.c tools/kovalen_dotnet_random.c \
                   tools/csharp_check_program.sh \
                   tools/rust_check_program.sh user/csharp/Kovalen.props user/csharp/csharp.mk
CSHARP_DEPS     := $(CSHARP_TOOLS) $(DOTNET_PINNED) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
CSHARP_FOLDERS  := $(patsubst user/csharp/%/,%,$(dir $(wildcard user/csharp/*/*.csproj)))
CSHARP_LIBRARIES := Kovalen.Kui
CSHARP_FOUND    := $(filter-out $(CSHARP_LIBRARIES),$(CSHARP_FOLDERS))
# The binding's files: a program that imports Kovalen.Kui.props depends on
# them and on the musl bridge (kui itself).
KUI_CS_FILES    := $(shell find user/csharp/Kovalen.Kui -type f 2> /dev/null)
KUI_CS_USERS    := $(patsubst user/csharp/%/,%,$(dir $(shell grep -l 'Kovalen.Kui.props' \
                     $(wildcard user/csharp/*/*.csproj) /dev/null)))

ifneq ($(sort $(CSHARP_PROGRAMS)),$(sort $(CSHARP_FOUND)))
$(error csharp.mk: CSHARP_PROGRAMS ($(CSHARP_PROGRAMS)) and the folders of user/csharp ($(CSHARP_FOUND)) differ)
endif

# The pinned SDK, unpacked again whenever the script (its pins) changes.
$(DOTNET_PINNED): tools/fetch_dotnet.sh
	@echo "  FETCH .NET SDK and NativeAOT packages (pinned)"
	@tools/fetch_dotnet.sh
	@tools/fetch_dotnet.sh --unpack $(DOTNET_SDK_DIR)

.PHONY: csharp csharp-sdk
csharp: $(addprefix $(CSHARP_DIR)/prog/,$(CSHARP_PROGRAMS))
csharp-sdk: $(DOTNET_PINNED)

# One program: published by NativeAOT into its own folder (the build's
# files under build/csharp/obj and bin), checked, then moved into place.
# Every file of the folder is a dependency.
#
# C files in a program's folder (only a kui program may have them: they
# are linked before the bridge, to call kui) are compiled with Kovalen's
# musl and linked into it - cscounter's reference.c, the C counter it
# compares itself with. MSBuild takes a list with %3B between.
csharp_c_objects = $(patsubst user/csharp/$(1)/%.c,$(CSHARP_DIR)/native/$(1)/%.o,\
                     $(wildcard user/csharp/$(1)/*.c))
csharp_empty :=
csharp_space := $(csharp_empty) $(csharp_empty)
$(CSHARP_DIR)/native/%.o: user/csharp/%.c $(wildcard user/kui/*.h) $(wildcard user/programs/*.h) \
                          $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  CC   $@ (musl)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) $(KOVALEN_MUSL_CFLAGS) -O2 -Wall -Wextra -Werror -c $< -o $@

define csharp_program
$(CSHARP_DIR)/prog/$(1): $(shell find user/csharp/$(1) -type f) $(CSHARP_DEPS) \
                         $(if $(filter $(1),$(KUI_CS_USERS)),$(KUI_CS_FILES) $(KOVALEN_MUSL_LIB)) \
                         $(call csharp_c_objects,$(1))
	@echo "  DOTNET $$@"
	@mkdir -p $$(dir $$@)
	$$(if $$(and $$(call csharp_c_objects,$(1)),$$(filter-out $(1),$$(KUI_CS_USERS))),\
	    $$(error csharp.mk: $(1) has C files but doesn't use Kovalen.Kui))
	+@tools/kovalen-dotnet publish user/csharp/$(1)/$(1).csproj --nologo -v quiet \
	    -p:KovalenOutputRoot=$(abspath $(CSHARP_DIR))/ \
	    -p:KovalenMuslBridge=$(abspath $(KOVALEN_MUSL_LIB)) \
	    -p:KovalenNativeObjects="$(subst $(csharp_space),%3B,$(abspath $(call csharp_c_objects,$(1))))" \
	    -o $(abspath $(CSHARP_DIR))/publish/$(1)
	@cp $(CSHARP_DIR)/publish/$(1)/$(1) $$@.new
	@tools/csharp_check_program.sh $$@.new $(MUSL_LIBC) \
	    $(if $(filter $(1),$(KUI_CS_USERS)),$(KOVALEN_MUSL_LIB))
	@mv -f $$@.new $$@
endef
$(foreach p,$(CSHARP_PROGRAMS),$(eval $(call csharp_program,$(p))))

# Into build/user/bin/, where the shipping rules take programs from.
$(addprefix build/user/bin/,$(CSHARP_PROGRAMS)): build/user/bin/%: $(CSHARP_DIR)/prog/%
	@mkdir -p $(dir $@)
	@cp $< $@

# The generated half of the binding (Kovalen.Kui/Kui.g.cs) comes from kui's
# catalogue and headers through tools/kui_cs_binding.c, built for the build
# machine with kui itself. `make kui-cs-binding` writes it into the tree;
# the host check writes it to build/ and fails when the committed file
# differs (part of make host-tests), as docs/KUI_CATALOG.md's check does.
KUI_CS_GENERATED := user/csharp/Kovalen.Kui/Kui.g.cs
build/host/kui_cs_binding: tools/kui_cs_binding.c $(filter-out tests/host/kui_core_test.c,\
                           $(KUI_CORE_HOST_SOURCES)) $(wildcard user/kui/*.h) user/gfx/gfx.h \
                           user/csharp/csharp.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@ (host)"
	@gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -DKUI_HOST -Isrc -Iuser/include -Iuser \
	    tools/kui_cs_binding.c $(filter-out tests/host/kui_core_test.c,$(KUI_CORE_HOST_SOURCES)) \
	    -lm -pthread -o $@

.PHONY: kui-cs-binding kui-cs-binding-test
kui-cs-binding: build/host/kui_cs_binding
	@build/host/kui_cs_binding $(KUI_CS_GENERATED)
	@echo "  GEN  $(KUI_CS_GENERATED)"
kui-cs-binding-test: build/host/kui_cs_binding
	@mkdir -p $(CSHARP_DIR)
	@build/host/kui_cs_binding $(CSHARP_DIR)/Kui.g.cs
	@if ! cmp -s $(CSHARP_DIR)/Kui.g.cs $(KUI_CS_GENERATED); then \
	    echo "kui-cs-binding-test: $(KUI_CS_GENERATED) is not what kui's catalogue makes;" \
	         "run 'make kui-cs-binding' and commit it"; \
	    diff -u $(KUI_CS_GENERATED) $(CSHARP_DIR)/Kui.g.cs | head -40; exit 1; fi
	@echo "kui-cs-binding-test: the C# binding matches kui's catalogue"
host-tests: kui-cs-binding-test

# The check refuses what it must (docs/CSHARP.md section 3.2): a C# program
# whose linked C code makes a raw system call (named in the refusal), a
# plain musl program (no NativeAOT code), cshello without its Kovalen.props
# mark, and cshello made a PIE, given PT_INTERP or a W+X segment; and the
# linker wrapper refuses a PIE, a shared object, another target and another
# linker. Part of `make test` (the C# test image needs the SDK anyway).
CSHARP_CHECK := $(CSHARP_DIR)/check
.PHONY: csharp-check-test
csharp-check-test: $(CSHARP_DIR)/prog/cshello $(CSHARP_DEPS) tests/rust/mangle_elf.py \
                   $(wildcard tests/csharp/*.c tests/csharp/rawsyscall/*)
	@mkdir -p $(CSHARP_CHECK)
	@$(MUSL_CC) -O2 -c tests/csharp/rawsyscall/raw.c -o $(CSHARP_CHECK)/raw.o
	+@tools/kovalen-dotnet publish tests/csharp/rawsyscall/rawsyscall.csproj --nologo -v quiet \
	    -p:KovalenOutputRoot=$(abspath $(CSHARP_CHECK))/ \
	    -p:KovalenNativeObjects=$(abspath $(CSHARP_CHECK))/raw.o \
	    -o $(abspath $(CSHARP_CHECK))/publish
	@if tools/csharp_check_program.sh $(CSHARP_CHECK)/publish/rawsyscall $(MUSL_LIBC) \
	        2> $(CSHARP_CHECK)/rawsyscall.err; then \
	    echo "csharp-check-test: a raw system call was NOT refused"; exit 1; fi
	@grep -q 'raw_linux_getpid' $(CSHARP_CHECK)/rawsyscall.err || \
	    { cat $(CSHARP_CHECK)/rawsyscall.err; \
	      echo "csharp-check-test: the refusal did not name raw_linux_getpid"; exit 1; }
	@$(MUSL_CC) -O2 tests/csharp/plain.c -o $(CSHARP_CHECK)/plain
	@tools/rust_check_program.sh $(CSHARP_CHECK)/plain $(MUSL_LIBC) || \
	    { echo "csharp-check-test: the plain musl program should pass the musl checks"; exit 1; }
	@cp $(CSHARP_DIR)/prog/cshello $(CSHARP_CHECK)/unmarked
	@python3 -c 'import sys; p = sys.argv[1]; b = open(p, "rb").read(); \
	    k = b"\0Kovalen.Props.Version\0"; assert b.count(k) == 1, "the mark is not there once"; \
	    open(p, "wb").write(b.replace(k, b"\0Kovalen.Props.Versiom\0"))' $(CSHARP_CHECK)/unmarked
	@for kind in dyn interp wx xstack nostack; do \
	    python3 tests/rust/mangle_elf.py $(CSHARP_DIR)/prog/cshello $(CSHARP_CHECK)/$$kind $$kind \
	        || exit 1; done
	@for t in "plain|no __managedcode section" "unmarked|no Kovalen.Props.Version" \
	          "dyn|not a fixed-address executable" "interp|has PT_INTERP" \
	          "wx|writable and executable" "xstack|asks for an executable stack" \
	          "nostack|no PT_GNU_STACK"; do \
	    kind=`echo "$$t" | cut -d'|' -f1`; want=`echo "$$t" | cut -d'|' -f2`; \
	    if tools/csharp_check_program.sh $(CSHARP_CHECK)/$$kind $(MUSL_LIBC) \
	            2> $(CSHARP_CHECK)/$$kind.err; then \
	        echo "csharp-check-test: $$kind was NOT refused"; exit 1; fi; \
	    grep -q "$$want" $(CSHARP_CHECK)/$$kind.err || \
	        { cat $(CSHARP_CHECK)/$$kind.err; echo "csharp-check-test: $$kind: wrong refusal"; exit 1; }; \
	done
	@for a in -pie -static-pie -shared -Wl,-pie --target=aarch64-linux-musl -fuse-ld=lld; do \
	    if tools/kovalen-dotnet-link $$a -o $(CSHARP_CHECK)/never tests/csharp/plain.c \
	            2> $(CSHARP_CHECK)/link.err; then \
	        echo "csharp-check-test: the linker wrapper took $$a"; exit 1; fi; \
	    grep -q "refusing $$a" $(CSHARP_CHECK)/link.err || \
	        { cat $(CSHARP_CHECK)/link.err; echo "csharp-check-test: $$a: wrong refusal"; exit 1; }; \
	done
	@mkdir -p $(CSHARP_CHECK)/runtime
	@$(MUSL_CC) -O2 -c tests/csharp/notthecookie.c -o $(CSHARP_CHECK)/runtime/startup.cpp.o
	@find $(CSHARP_CHECK)/runtime -name libRuntime.WorkstationGC.a -delete
	@cd $(CSHARP_CHECK)/runtime && ar rcs libRuntime.WorkstationGC.a startup.cpp.o
	@if tools/kovalen-dotnet-link -o $(CSHARP_CHECK)/never tests/csharp/plain.c \
	        $(CSHARP_CHECK)/runtime/libRuntime.WorkstationGC.a 2> $(CSHARP_CHECK)/link.err; then \
	    echo "csharp-check-test: the linker wrapper took an unknown runtime startup object"; exit 1; fi
	@grep -q "startup.cpp.o is not the one this wrapper knows" $(CSHARP_CHECK)/link.err || \
	    { cat $(CSHARP_CHECK)/link.err; echo "csharp-check-test: unknown runtime: wrong refusal"; exit 1; }
	@$(MUSL_CC) -O2 -c tests/csharp/nottherandom.c -o $(CSHARP_CHECK)/runtime/random.c.o
	@find $(CSHARP_CHECK)/runtime -name libaotminipal.a -delete
	@cd $(CSHARP_CHECK)/runtime && ar rcs libaotminipal.a random.c.o
	@if tools/kovalen-dotnet-link -o $(CSHARP_CHECK)/never tests/csharp/plain.c \
	        $(CSHARP_CHECK)/runtime/libaotminipal.a 2> $(CSHARP_CHECK)/link.err; then \
	    echo "csharp-check-test: the linker wrapper took an unknown minipal random.c.o"; exit 1; fi
	@grep -q "random.c.o is not the one this wrapper knows" $(CSHARP_CHECK)/link.err || \
	    { cat $(CSHARP_CHECK)/link.err; echo "csharp-check-test: unknown minipal: wrong refusal"; exit 1; }
	@if tools/kovalen-dotnet-link -o $(CSHARP_CHECK)/never tests/csharp/plain.c \
	        2> $(CSHARP_CHECK)/link.err; then \
	    echo "csharp-check-test: the linker wrapper linked without the runtime's archives"; exit 1; fi
	@grep -q "did not pass libRuntime.\*GC.a libaotminipal.a by path" $(CSHARP_CHECK)/link.err || \
	    { cat $(CSHARP_CHECK)/link.err; echo "csharp-check-test: no archives: wrong refusal"; exit 1; }
	@for a in -laotminipal -lRuntime.WorkstationGC @$(CSHARP_CHECK)/link.rsp; do \
	    if tools/kovalen-dotnet-link $$a -o $(CSHARP_CHECK)/never tests/csharp/plain.c \
	            2> $(CSHARP_CHECK)/link.err; then \
	        echo "csharp-check-test: the linker wrapper took $$a"; exit 1; fi; \
	    grep -q "refusing $$a" $(CSHARP_CHECK)/link.err || \
	        { cat $(CSHARP_CHECK)/link.err; echo "csharp-check-test: $$a: wrong refusal"; exit 1; }; \
	done
	@echo "==> csharp check: a raw system call in linked C code, a program without NativeAOT code or Kovalen.props, a PIE, PT_INTERP and W+X are refused; the linker wrapper refuses PIE, shared, other targets and linkers, a runtime whose cookie or random bytes it doesn't know, a link without the runtime's archives, -l forms and response files; an executable stack or none stated"
