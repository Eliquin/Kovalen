# tools/fuzz/drivers/fuzz.mk - host fuzzing of what the network, sound,
# input and console drivers read from devices and programs (G6; included
# by the GNUmakefile after tools/fuzz/storage/fuzz.mk, whose compiler,
# flags and coverage driver it shares).
#
# Targets, each the kernel's own source compiled for the host with
# AddressSanitizer and UndefinedBehaviorSanitizer (shim.c: the few kernel
# services they call):
#   iwl_fw     the Intel Wi-Fi firmware file (drivers/net/iwl/iwl_fw.c),
#              seeded with the real .ucode files from firmware/ when there
#   iwl_rx     what the Wi-Fi card writes into RAM: RX buffers and every
#              packet handler, NVM and MCC answers, the RX queue itself
#              (iwl_trans.c, iwl_mvm.c)
#   mouse      the PS/2 mouse's packet parser and reset watch
#              (drivers/mouse_parser.c)
#   scancode   the PS/2 scancode decoder (input/scancode.c)
#   screen     the console's text: UTF-8, escape sequences, windows,
#              scrolling, scrollback, pictures (drivers/screen.c)
#   hda_codec  an HD Audio codec's answers: the widget walk, the paths,
#              set-up, volume, jacks (drivers/audio/hda_codec.c)
#   uvc        a USB camera's configuration descriptor and its payloads
#              (drivers/usb/uvc_parse.c)
#
#   make fuzz-check-drivers   every target for a few seconds; part of `make test`
#   make fuzz-drivers         every target for FUZZ_TIME seconds (default 300)
#   make fuzz-drivers-TARGET  one target, e.g. make fuzz-drivers-iwl_rx FUZZ_TIME=600
# Crashing inputs land in build/fuzz/crashes/drv-TARGET; replay one with
#   build/fuzz/fuzz-drv-iwl_rx build/fuzz/crashes/drv-iwl_rx/crash-...

FUZZ_DRV_SRC     := tools/fuzz/drivers
FUZZ_DRV_TARGETS := iwl_fw iwl_rx mouse scancode screen hda_codec uvc

FUZZ_DRV_SRCS_iwl_fw    := drivers/net/iwl/iwl_fw.c lib/format.c
FUZZ_DRV_SRCS_iwl_rx    := drivers/net/iwl/iwl_trans.c drivers/net/iwl/iwl_mvm.c drivers/power/power_activity.c \
                           drivers/net/iwl/iwl_fw.c lib/format.c
FUZZ_DRV_SRCS_mouse     := drivers/mouse_parser.c
FUZZ_DRV_SRCS_scancode  := input/scancode.c
FUZZ_DRV_SRCS_screen    := drivers/screen.c drivers/scrollback.c lib/font.c lib/format.c
FUZZ_DRV_SRCS_hda_codec := drivers/audio/hda_codec.c lib/format.c
FUZZ_DRV_SRCS_uvc       := drivers/usb/uvc_parse.c
# The shim only where its symbols are wanted (the others define their own).
FUZZ_DRV_SHIM_iwl_rx    := yes
FUZZ_DRV_SHIM_hda_codec := yes
FUZZ_DRV_MAXLEN_iwl_fw    := 2097152
FUZZ_DRV_MAXLEN_iwl_rx    := 8192
FUZZ_DRV_MAXLEN_mouse     := 4096
FUZZ_DRV_MAXLEN_scancode  := 4096
FUZZ_DRV_MAXLEN_screen    := 8192
FUZZ_DRV_MAXLEN_hda_codec := 16384
FUZZ_DRV_MAXLEN_uvc       := 16384

FUZZ_DRV_DEPS := $(wildcard src/*/*.h src/*/*/*.h src/*/*/*/*.h) $(FUZZ_DRV_SRC)/fuzz.mk

$(FUZZ_DIR)/obj/drv-shim.o: $(FUZZ_DRV_SRC)/shim.c $(FUZZ_DRV_DEPS)
	@mkdir -p $(dir $@)
	@echo "  CC   $< (fuzz)"
	@$(FUZZ_CC) $(FUZZ_BASE) -c $< -o $@

define fuzz_drv_target
$(FUZZ_DIR)/fuzz-drv-$(1): $(FUZZ_DRV_SRC)/fuzz_$(1).c $(addprefix src/,$(FUZZ_DRV_SRCS_$(1))) \
                           $(FUZZ_DIR)/obj/driver.o $(FUZZ_DIR)/obj/drv-shim.o $(FUZZ_DRV_DEPS)
	@mkdir -p $$(dir $$@)
	@echo "  CC   $$@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) $(FUZZ_DRV_SRC)/fuzz_$(1).c \
	    $(addprefix src/,$(FUZZ_DRV_SRCS_$(1))) $(FUZZ_DIR)/obj/driver.o \
	    $(if $(FUZZ_DRV_SHIM_$(1)),$(FUZZ_DIR)/obj/drv-shim.o) -o $$@

.PHONY: fuzz-drivers-$(1)
fuzz-drivers-$(1): $(FUZZ_DIR)/fuzz-drv-$(1) $(FUZZ_DIR)/drv-seeds/.done
	@mkdir -p $(FUZZ_DIR)/corpus/drv-$(1) $(FUZZ_DIR)/crashes/drv-$(1)
	$(FUZZ_DIR)/fuzz-drv-$(1) -corpus $(FUZZ_DIR)/drv-seeds/$(1) -corpus $(FUZZ_DIR)/corpus/drv-$(1) \
	    -save $(FUZZ_DIR)/corpus/drv-$(1) -crashes $(FUZZ_DIR)/crashes/drv-$(1) \
	    -max_len $(FUZZ_DRV_MAXLEN_$(1)) -time $(FUZZ_TIME) -runs 0
endef
$(foreach t,$(FUZZ_DRV_TARGETS),$(eval $(call fuzz_drv_target,$(t))))

# Seeds: made, never kept in git; the real firmware files copied in when
# firmware/ has them.
$(FUZZ_DIR)/drv-seeds/.done: $(FUZZ_DRV_SRC)/make_seeds.py $(wildcard firmware/iwlwifi-*.ucode)
	@find $(FUZZ_DIR)/drv-seeds -mindepth 1 -delete 2>/dev/null || true
	@echo "  GEN  $(FUZZ_DIR)/drv-seeds"
	@python3 $(FUZZ_DRV_SRC)/make_seeds.py $(FUZZ_DIR)/drv-seeds firmware
	@touch $@

.PHONY: fuzz-drivers fuzz-check-drivers
fuzz-drivers: $(addprefix fuzz-drivers-,$(FUZZ_DRV_TARGETS))
fuzz: fuzz-drivers

# The short run in `make test`: the seeds, a fixed random seed (a failure
# repeats), a few seconds a target.
ifeq ($(FUZZ_HAVE),yes)
fuzz-check-drivers: $(addprefix $(FUZZ_DIR)/fuzz-drv-,$(FUZZ_DRV_TARGETS)) $(FUZZ_DIR)/drv-seeds/.done
	@for t in $(FUZZ_DRV_TARGETS); do \
	    mkdir -p $(FUZZ_DIR)/crashes/drv-$$t; \
	    printf '  FUZZ drv-%-10s ' $$t; \
	    $(FUZZ_DIR)/fuzz-drv-$$t -quiet -corpus $(FUZZ_DIR)/drv-seeds/$$t -seed 1 \
	        -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 2097152 \
	        -crashes $(FUZZ_DIR)/crashes/drv-$$t || exit 1; \
	done
else
fuzz-check-drivers:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-check-drivers
