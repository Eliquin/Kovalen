# tools/fuzz/kui/fuzz.mk - host-side fuzzing of Kovalen UI's readers of
# outside input (included by the GNUmakefile after the storage fuzzers,
# whose FUZZ_* settings and tools/fuzz/driver.c it uses).
#
#   make fuzz-kui-quick   a few seconds; part of `make test`
#   make fuzz-kui         FUZZ_TIME seconds (default 300)
#
# theme: a theme file (user/kui/theme.c), read whole and over the built-in
#        theme. Seeds are the shipped themes (res/themes) and a few damaged
#        copies, made into build/fuzz/seeds-kui; crashes land in
#        build/fuzz/crashes/kui-theme.
# tree:  the core (user/kui): random frames, events and actions; painting
#        only the damage must equal painting everything (fuzz_kui_tree.c).
#        Runs from the repository's top folder (it reads res/fonts).
# layout: a layout file (user/kui/xml.c, layoutfile.c): refused cleanly,
#        or saved to a fixed point and described and drawn without fault
#        (fuzz_kui_layout.c). Seeds: the counter's file, the host test's
#        file with every element, and every built-in template saved
#        (kui_layout_test --seeds). Runs from the top folder too.
# choose: the file chooser's message checks (user/wm/choose.c, TK5a):
#        path pieces, whole paths and WM_CHOOSE fields, against a second
#        reading of the rules (fuzz_kui_choose.c).
# element: kui_element and kui_element_close, what a binding (the Lua
#        runner, TK6) calls with a script's names and values: random calls,
#        opens and closes, each described or refused cleanly
#        (fuzz_kui_element.c). Runs from the top folder too.
# contacts: the Contacts sample app's file (apps/contacts/model.c, TK8b):
#        refused whole, or taken, written and read back to the same list
#        and the same bytes (fuzz_contacts.c).

FUZZ_KUI_SRC  := tools/fuzz/kui
FUZZ_KUI_CODE := user/kui/theme.c
FUZZ_KUI_DEPS := user/kui/theme.h user/kui/tokens.h user/kui/sys.h $(FUZZ_KUI_SRC)/fuzz.mk
FUZZ_KUI_CORE := user/kui/core.c user/kui/layout.c user/kui/paint.c user/kui/meaning.c \
                 user/kui/style.c user/kui/templates.c user/kui/edit.c user/kui/date.c user/kui/app.c \
                 user/kui/catalog.c user/kui/xml.c user/kui/layoutfile.c user/kui/shortcut.c \
                 user/kui/theme.c tests/host/kui_host_fonts.c \
                 user/gfx/surface.c user/gfx/draw.c user/gfx/shapes.c user/gfx/blit.c \
                 user/gfx/font.c user/gfx/fontpack.c user/gfx/damage.c
FUZZ_KUI_CORE_DEPS := $(FUZZ_KUI_DEPS) user/kui/kui.h user/kui/internal.h

$(FUZZ_DIR)/fuzz-kui-tree: $(FUZZ_KUI_SRC)/fuzz_kui_tree.c $(FUZZ_KUI_CORE) $(FUZZ_DIR)/obj/driver.o \
                           $(FUZZ_KUI_CORE_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DKUI_HOST -Iuser -Iuser/include \
	    $(FUZZ_KUI_SRC)/fuzz_kui_tree.c $(FUZZ_KUI_CORE) $(FUZZ_DIR)/obj/driver.o -lm -o $@

$(FUZZ_DIR)/fuzz-kui-layout: $(FUZZ_KUI_SRC)/fuzz_kui_layout.c $(FUZZ_KUI_CORE) $(FUZZ_DIR)/obj/driver.o \
                             $(FUZZ_KUI_CORE_DEPS) user/kui/xml.h
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DKUI_HOST -Iuser -Iuser/include \
	    $(FUZZ_KUI_SRC)/fuzz_kui_layout.c $(FUZZ_KUI_CORE) $(FUZZ_DIR)/obj/driver.o -lm -o $@

$(FUZZ_DIR)/fuzz-kui-element: $(FUZZ_KUI_SRC)/fuzz_kui_element.c $(FUZZ_KUI_CORE) $(FUZZ_DIR)/obj/driver.o \
                              $(FUZZ_KUI_CORE_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DKUI_HOST -Iuser -Iuser/include \
	    $(FUZZ_KUI_SRC)/fuzz_kui_element.c $(FUZZ_KUI_CORE) $(FUZZ_DIR)/obj/driver.o -lm -o $@

$(FUZZ_DIR)/fuzz-kui-theme: $(FUZZ_KUI_SRC)/fuzz_kui.c $(FUZZ_KUI_CODE) $(FUZZ_DIR)/obj/driver.o \
                            $(FUZZ_KUI_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DKUI_HOST -Iuser \
	    $(FUZZ_KUI_SRC)/fuzz_kui.c $(FUZZ_KUI_CODE) $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-kui-choose: $(FUZZ_KUI_SRC)/fuzz_kui_choose.c user/wm/choose.c user/wm/choose.h \
                             user/wm/protocol.h $(FUZZ_DIR)/obj/driver.o $(FUZZ_KUI_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -DWM_HOST -Iuser -Isrc \
	    $(FUZZ_KUI_SRC)/fuzz_kui_choose.c user/wm/choose.c $(FUZZ_DIR)/obj/driver.o -o $@

$(FUZZ_DIR)/fuzz-kui-contacts: $(FUZZ_KUI_SRC)/fuzz_contacts.c apps/contacts/model.c \
                               apps/contacts/contacts.h $(FUZZ_DIR)/obj/driver.o $(FUZZ_KUI_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror \
	    $(FUZZ_KUI_SRC)/fuzz_contacts.c apps/contacts/model.c $(FUZZ_DIR)/obj/driver.o -o $@

# The seeds: both shipped themes, then each cut in half and with one line
# doubled (a "given twice" refusal), so the fuzzer starts deep in the file.
$(FUZZ_DIR)/seeds-kui/.done: res/themes/dark.theme res/themes/light.theme $(FUZZ_KUI_SRC)/fuzz.mk \
                              $(FUZZ_KUI_SRC)/make_choose_seeds.py build/host/kui_layout_test
	@mkdir -p $(FUZZ_DIR)/seeds-kui/theme
	@echo "  GEN  $(FUZZ_DIR)/seeds-kui"
	@for t in dark light; do \
	    cp res/themes/$$t.theme $(FUZZ_DIR)/seeds-kui/theme/$$t; \
	    head -c 2000 res/themes/$$t.theme > $(FUZZ_DIR)/seeds-kui/theme/$$t-cut; \
	    { cat res/themes/$$t.theme; grep -m1 '^color' res/themes/$$t.theme; } \
	        > $(FUZZ_DIR)/seeds-kui/theme/$$t-twice; \
	done
	@printf 'kui-theme 1\ncolor.accent = #FF000080\nfont.body = mono 14\n' \
	    > $(FUZZ_DIR)/seeds-kui/theme/partial
	@mkdir -p $(FUZZ_DIR)/seeds-kui/tree
	@printf '\000\377\000\002\001\012\003\377\005\003Add\002\000\005Hello\001\005\006\002\040\040\001\001\005' \
	    > $(FUZZ_DIR)/seeds-kui/tree/frame
	@# TK4c's find: a share bar squeezed to nothing whose share still
	@# painted its top band (incremental and full paints differed)
	@printf '\012\000\000\000\005\006\276\267\351\220\003\000\000\000\000\000\000\000\001\177\377\377\000\000\321\206\012\344\077\226\001' \
	    > $(FUZZ_DIR)/seeds-kui/tree/squeezed-share
	@mkdir -p $(FUZZ_DIR)/seeds-kui/choose
	@python3 $(FUZZ_KUI_SRC)/make_choose_seeds.py $(FUZZ_DIR)/seeds-kui/choose
	@mkdir -p $(FUZZ_DIR)/seeds-kui/layout
	@build/host/kui_layout_test --seeds $(FUZZ_DIR)/seeds-kui/layout
	@mkdir -p $(FUZZ_DIR)/seeds-kui/element
	@# a column holding a button and a list with two items, closed
	@printf '\051\002\003\240\003\000\240\001\000\000\051\004\002\240\000\000\240\011\000\200\000\051\006\002\240\000\000\240\014\000\000\051\025\000\000\051\025\000\000\000\000\000' \
	    > $(FUZZ_DIR)/seeds-kui/element/column-button-list
	@printf '\050\005button\001\240\000\000\377\000\020\020\021\051\003\000\000\023' \
	    > $(FUZZ_DIR)/seeds-kui/element/named
	@mkdir -p $(FUZZ_DIR)/seeds-kui/contacts
	@printf 'kovalen-contacts 1\nAda Lovelace\t+44 20 7946 0000\tada@example.org\nb\\tc\t\t\n' \
	    > $(FUZZ_DIR)/seeds-kui/contacts/two
	@printf 'kovalen-contacts 1\nZed\t\t\nAda\t\t\n' > $(FUZZ_DIR)/seeds-kui/contacts/out-of-order
	@touch $@

FUZZ_KUI_TARGETS := theme tree layout choose element contacts
FUZZ_KUI_LEN_theme := 70000
FUZZ_KUI_LEN_tree  := 8192
FUZZ_KUI_LEN_layout := 16384
FUZZ_KUI_LEN_choose := 4096
FUZZ_KUI_LEN_element := 8192
FUZZ_KUI_LEN_contacts := 16384

.PHONY: fuzz-kui fuzz-kui-quick $(addprefix fuzz-kui-,$(FUZZ_KUI_TARGETS))
define fuzz_kui_target
fuzz-kui-$(1): $(FUZZ_DIR)/fuzz-kui-$(1) $(FUZZ_DIR)/seeds-kui/.done
	@mkdir -p $(FUZZ_DIR)/corpus/kui-$(1) $(FUZZ_DIR)/crashes/kui-$(1)
	$(FUZZ_DIR)/fuzz-kui-$(1) -corpus $(FUZZ_DIR)/seeds-kui/$(1) \
	    -corpus $(FUZZ_DIR)/corpus/kui-$(1) -save $(FUZZ_DIR)/corpus/kui-$(1) \
	    -crashes $(FUZZ_DIR)/crashes/kui-$(1) -max_len $(FUZZ_KUI_LEN_$(1)) -time $(FUZZ_TIME) -runs 0
endef
$(foreach t,$(FUZZ_KUI_TARGETS),$(eval $(call fuzz_kui_target,$(t))))
fuzz-kui: $(addprefix fuzz-kui-,$(FUZZ_KUI_TARGETS))
fuzz: fuzz-kui

ifeq ($(FUZZ_HAVE),yes)
fuzz-kui-quick: $(addprefix $(FUZZ_DIR)/fuzz-kui-,$(FUZZ_KUI_TARGETS)) $(FUZZ_DIR)/seeds-kui/.done
	@for t in $(FUZZ_KUI_TARGETS); do \
	    mkdir -p $(FUZZ_DIR)/crashes/kui-$$t; \
	    printf '  FUZZ kui-%-8s ' $$t; \
	    $(FUZZ_DIR)/fuzz-kui-$$t -quiet -corpus $(FUZZ_DIR)/seeds-kui/$$t -seed 1 \
	        -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 70000 \
	        -crashes $(FUZZ_DIR)/crashes/kui-$$t || exit 1; \
	done
else
fuzz-kui-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-kui-quick
