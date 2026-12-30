# tools/fuzz/net/fuzz.mk - host fuzzers for the network stack.
#
# The kernel's own network code (src/net, src/lib/dns.c, the Wi-Fi
# parsers and CCMP) and the network service's protocol code (user/
# programs/netk: DHCP and the WPA2 handshake), compiled for the build machine with AddressSanitizer
# and UndefinedBehaviorSanitizer, fed made-up input by tools/fuzz/net/
# driver.c. A memory error, undefined behaviour, a lock taken twice or a
# kernel panic stops it and saves the input (crash-TARGET.bin).
#
#   make fuzz-net-quick   every target for a few seconds (part of make test)
#   make fuzz-net         every target for FUZZ_NET_SECONDS (default 300)
#   build/fuzz-net/netfuzz-dns crash-dns.bin     replay one input
#
# The harnesses keep the stack's state between inputs (K37), so a crash
# may need the inputs before it: if its file runs cleanly alone, replay
# the whole sequence with the line the crash message gives (-seed=N
# -runs=M, the same seeds), or run the target with -fork=1 (each input in
# a fresh child process) to find one that crashes alone. driver.c says
# more; tests/host/fuzz-driver-test.sh checks both.
#
# The targets and what they feed:
#   frames  Ethernet, ARP, IPv4 with fragments, ICMP, UDP (fuzz_frames.c)
#   tcp     sequences of segments and socket calls into TCP (fuzz_tcp.c)
#   dhcp    DHCP server messages to netk's client, through the kernel (fuzz_dhcp.c)
#   dns     DNS answers, names, the cache (fuzz_dns.c)
#   wifi    802.11 beacons / probe responses and their elements (fuzz_wifi.c)
#   eapol   EAPOL-Key frames, key data, AES key unwrap and netk's
#           handshake state machine (fuzz_eapol.c)
#   ccmp    protected Wi-Fi data frames for the kernel's CCMP (fuzz_ccmp.c)
#   netsvc  address requests from a hostile netk to the kernel (fuzz_netsvc.c)
#   fwconf  firewall.conf and rule text (fuzz_fwconf.c)
#   accounts the accounts file and requests to the account service,
#           accountk (fuzz_accounts.c)
#   searchidx Search's saved index file, ~/.search/index (fuzz_searchidx.c)
#   fonts   the font file, /res/fonts/fonts.kfp, and drawing with what it
#           holds (fuzz_fonts.c; seeds cut from the real file)
#   applist the list of installed apps in the security store, which
#           decides what may run (fuzz_applist.c)
#   appconf app.conf, from an app package, and the kernel's reader of its
#           network line against it (fuzz_appconf.c)
#   agentgrant an agent's grants as text and as the struct a program
#           passes, and firewall rules naming an agent (fuzz_agentgrant.c;
#           G8, abi/agent.h)
#   logchain the security store's logs as a SHA-256 chain: the checker
#           (`security verify`) and the writers' end-of-file reader on
#           hostile files, and the two agreeing (fuzz_logchain.c; G8c,
#           lib/log_chain.h)
#   musl    the musl translation layer's conversions both ways: paths,
#           stat, dirent, socket addresses, signal frames, wait statuses,
#           statfs, links (fuzz_musl.c; docs/MUSL.md section 8.4)

FUZZ_NET_DIR     := tools/fuzz/net
FUZZ_NET_OUT     := build/fuzz-net
FUZZ_NET_CC      ?= gcc
FUZZ_NET_SECONDS ?= 300
FUZZ_NET_QUICK   ?= 4
FUZZ_NET_TARGETS := frames tcp dhcp dns wifi eapol ccmp netsvc fwconf accounts searchidx fonts \
                    applist appconf musl agentgrant logchain

# -I shim first: its sync/spinlock.h replaces the kernel's (which needs
# interrupts and CPUs) and its kovalen.h the user library's (netk's code
# needs only the C types and string functions); every other header is
# the kernel's own, or netk's.
FUZZ_NET_CFLAGS := -std=gnu11 -g -O1 -fno-omit-frame-pointer \
                   -fsanitize=address,undefined -fno-sanitize-recover=undefined \
                   -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
                   -I $(FUZZ_NET_DIR)/shim -I src -I $(FUZZ_NET_DIR) -I user/programs/netk \
                   -I user/programs/accountk
FUZZ_NET_COVER  := -fsanitize-coverage=trace-pc

# The code under test (with coverage, so the driver can see what's new).
FUZZ_NET_STACK := src/net/net.c src/net/ip.c src/net/udp.c src/net/tcp.c \
                  src/net/tcp_out.c src/net/tcp_timewait.c src/net/socket.c \
                  src/net/service_check.c \
                  src/net/firewall.c src/net/firewall_conf.c src/net/arppin.c src/lib/dns.c \
                  src/net/wifi/bss.c \
                  src/security/apps_list.c \
                  src/net/wifi/wpa_crypto.c \
                  src/lib/sha256.c src/lib/sha1.c src/lib/aes.c \
                  user/programs/netk/dhcp.c user/programs/netk/wpa.c \
                  user/programs/netk/eapol.c user/programs/netk/wpa_keys.c
FUZZ_NET_STACK_OBJS := $(patsubst %.c,$(FUZZ_NET_OUT)/%.o,$(FUZZ_NET_STACK))
# accountk's code: only its own target links it (it needs accountk_io).
FUZZ_NET_ACCOUNTK   := user/programs/accountk/accounts.c user/programs/accountk/throttle.c
FUZZ_NET_ACCOUNTK_OBJS := $(patsubst %.c,$(FUZZ_NET_OUT)/%.o,$(FUZZ_NET_ACCOUNTK))
# Search's index code (the file format, the index, the searches): only
# its own target links it.
FUZZ_NET_SEARCH     := user/programs/search/store.c user/programs/search/index.c \
                       user/programs/search/query.c src/lib/crc32.c
FUZZ_NET_SEARCH_OBJS := $(patsubst %.c,$(FUZZ_NET_OUT)/%.o,$(FUZZ_NET_SEARCH))
# The font file's reader and the drawing code: only its own target.
FUZZ_NET_FONTS      := user/gfx/fontpack.c user/gfx/font.c user/gfx/surface.c
FUZZ_NET_FONTS_OBJS := $(patsubst %.c,$(FUZZ_NET_OUT)/%.o,$(FUZZ_NET_FONTS))
# app.conf: only its own target. (The installed apps' list, apps_list.c,
# is in the stack: firewall.conf's reader checks app names with it, K412.)
FUZZ_NET_APPCONF    := user/lib/appconf.c
FUZZ_NET_APPCONF_OBJS := $(patsubst %.c,$(FUZZ_NET_OUT)/%.o,$(FUZZ_NET_APPCONF))
# The musl translation layer (user/musl/overlay/src/kovalen), unchanged
# but for KOVALEN_HOST_FUZZ (kovalen_syscall.h): its kernel calls go to
# fuzz_musl.c's made-up kernel. Only its own target links it.
FUZZ_NET_MUSL_DIR   := user/musl/overlay/src/kovalen
# dns.c (K720) is left out: it is glue for musl's own resolver and
# includes musl's private headers (network/lookup.h), which this build
# does not have; fuzz_musl.c never reaches it.
FUZZ_NET_MUSL       := $(filter-out $(FUZZ_NET_MUSL_DIR)/dns.c,$(wildcard $(FUZZ_NET_MUSL_DIR)/*.c))
FUZZ_NET_MUSL_OBJS  := $(patsubst user/%.c,$(FUZZ_NET_OUT)/user/%.o,$(FUZZ_NET_MUSL))
FUZZ_NET_MUSL_FLAGS := -DKOVALEN_HOST_FUZZ -I $(FUZZ_NET_MUSL_DIR) -I user/musl/overlay/src/internal
FUZZ_NET_SHIM_OBJ   := $(FUZZ_NET_OUT)/shim.o
FUZZ_NET_DRIVER_OBJ := $(FUZZ_NET_OUT)/driver.o
FUZZ_NET_GLUE_OBJ   := $(FUZZ_NET_OUT)/netk_glue.o
FUZZ_NET_BINS       := $(patsubst %,$(FUZZ_NET_OUT)/netfuzz-%,$(FUZZ_NET_TARGETS))
FUZZ_NET_HEADERS    := $(wildcard $(FUZZ_NET_DIR)/*.h $(FUZZ_NET_DIR)/shim/*.h $(FUZZ_NET_DIR)/shim/*/*.h \
                         src/net/*.h src/net/wifi/*.h src/abi/net.h src/abi/socket.h \
                         src/lib/dns.h src/drivers/net/netdev.h src/abi/netservice.h \
                         user/programs/netk/*.h user/programs/accountk/*.h \
                         src/abi/accountservice.h user/programs/search/search.h \
                         user/gfx/fontpack.h user/gfx/font.h user/gfx/gfx.h user/gfx/pixel.h \
                         src/security/apps.h user/include/appconf.h src/abi/agent.h \
                         src/lib/log_chain.h src/lib/sha256.h)

$(FUZZ_NET_OUT)/src/%.o: src/%.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) $(FUZZ_NET_COVER) -c $< -o $@

$(FUZZ_NET_OUT)/user/%.o: user/%.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) $(FUZZ_NET_COVER) -c $< -o $@

$(FUZZ_NET_OUT)/fuzz_%.o: $(FUZZ_NET_DIR)/fuzz_%.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) $(FUZZ_NET_COVER) -c $< -o $@

# The shim, the driver and netk's glue are not what's being tested: no
# coverage.
$(FUZZ_NET_GLUE_OBJ): $(FUZZ_NET_DIR)/netk_glue.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) -c $< -o $@

$(FUZZ_NET_SHIM_OBJ): $(FUZZ_NET_DIR)/shim.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) -c $< -o $@

$(FUZZ_NET_DRIVER_OBJ): $(FUZZ_NET_DIR)/driver.c
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) -c $< -o $@

$(FUZZ_NET_OUT)/netfuzz-%: $(FUZZ_NET_OUT)/fuzz_%.o $(FUZZ_NET_STACK_OBJS) $(FUZZ_NET_SHIM_OBJ) \
                           $(FUZZ_NET_DRIVER_OBJ) $(FUZZ_NET_GLUE_OBJ)
	$(FUZZ_NET_CC) -fsanitize=address,undefined $^ -o $@

# The grants' and rules' text is header-only code (abi/agent.h, abi/net.h):
# nothing of the stack to link.
$(FUZZ_NET_OUT)/netfuzz-agentgrant: $(FUZZ_NET_OUT)/fuzz_agentgrant.o $(FUZZ_NET_DRIVER_OBJ)
	$(FUZZ_NET_CC) -fsanitize=address,undefined $^ -o $@

# The log chain: lib/log_chain.c and SHA-256 only.
$(FUZZ_NET_OUT)/netfuzz-logchain: $(FUZZ_NET_OUT)/fuzz_logchain.o \
                                  $(FUZZ_NET_OUT)/src/lib/log_chain.o $(FUZZ_NET_OUT)/src/lib/sha256.o \
                                  $(FUZZ_NET_DRIVER_OBJ)
	$(FUZZ_NET_CC) -fsanitize=address,undefined $^ -o $@

$(FUZZ_NET_OUT)/netfuzz-accounts: $(FUZZ_NET_ACCOUNTK_OBJS)
$(FUZZ_NET_OUT)/netfuzz-searchidx: $(FUZZ_NET_SEARCH_OBJS)
$(FUZZ_NET_OUT)/netfuzz-fonts: $(FUZZ_NET_FONTS_OBJS)
$(FUZZ_NET_OUT)/netfuzz-appconf: $(FUZZ_NET_APPCONF_OBJS)
$(FUZZ_NET_OUT)/netfuzz-musl: $(FUZZ_NET_MUSL_OBJS)
# The layer's files: its own headers (not the shim's, not the kernel's
# sync/), Kovalen's ABI headers after everything else, as in musl's build.
$(FUZZ_NET_MUSL_OBJS): $(FUZZ_NET_OUT)/user/%.o: user/%.c $(wildcard $(FUZZ_NET_MUSL_DIR)/*.h) \
                       user/musl/overlay/src/internal/kovalen_syscall.h $(wildcard src/abi/*.h)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) -std=gnu11 -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined \
	    -fno-sanitize-recover=undefined -Wall -Wextra -Wno-unused-parameter \
	    $(FUZZ_NET_MUSL_FLAGS) -idirafter src $(FUZZ_NET_COVER) -c $< -o $@
$(FUZZ_NET_OUT)/fuzz_musl.o: FUZZ_NET_CFLAGS += $(FUZZ_NET_MUSL_FLAGS)
$(FUZZ_NET_OUT)/fuzz_musl.o: $(wildcard $(FUZZ_NET_MUSL_DIR)/*.h) \
                             user/musl/overlay/src/internal/kovalen_syscall.h
# appconf.h is with the user library's headers: searched after the shim's
# (whose kovalen.h stands in for the library's).
$(FUZZ_NET_APPCONF_OBJS) $(FUZZ_NET_OUT)/fuzz_appconf.o: FUZZ_NET_CFLAGS += -idirafter user/include
# The graphics headers are found as gfx/... from user/.
$(FUZZ_NET_FONTS_OBJS) $(FUZZ_NET_OUT)/fuzz_fonts.o: FUZZ_NET_CFLAGS += -I user
# search.h is found in Search's own folder (only for these: its other
# headers' names are not to shadow anyone's).
$(FUZZ_NET_SEARCH_OBJS) $(FUZZ_NET_OUT)/fuzz_searchidx.o: FUZZ_NET_CFLAGS += -I user/programs/search

# Each target starts from its seeds and runs for the time given; leak
# checking is off because the stack is meant to keep its state (ARP,
# sockets) from one input to the next. A crash ends the run (and make)
# with the input saved; the harnesses clean up after each input, but a
# crash that needs earlier inputs' state may not replay from the file
# alone - run the same -seed and time again then.
FUZZ_NET_ENV := ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1

define fuzz_net_run
	@for t in $(FUZZ_NET_TARGETS); do \
	    echo "fuzz-net: $$t for $(1) s"; \
	    $(FUZZ_NET_ENV) $(FUZZ_NET_OUT)/netfuzz-$$t -max_total_time=$(1) \
	        -crash=$(FUZZ_NET_OUT)/crash-$$t.bin $(FUZZ_NET_OUT)/seeds/$$t || exit 1; \
	done
endef

# The seeds: a few valid inputs per target (make_seeds.py says why).
$(FUZZ_NET_OUT)/seeds.stamp: $(FUZZ_NET_DIR)/make_seeds.py tools/make_font.py res/fonts/fonts.kfp
	@mkdir -p $(FUZZ_NET_OUT)
	python3 $< $(FUZZ_NET_OUT)/seeds
	@touch $@

.PHONY: fuzz-net fuzz-net-quick
fuzz-net-quick: $(FUZZ_NET_BINS) $(FUZZ_NET_OUT)/seeds.stamp
	$(call fuzz_net_run,$(FUZZ_NET_QUICK))

fuzz-net: $(FUZZ_NET_BINS) $(FUZZ_NET_OUT)/seeds.stamp
	$(call fuzz_net_run,$(FUZZ_NET_SECONDS))

# Keep the intermediate objects. This must be a bare .SECONDARY: with no
# list. GNU make merges every .SECONDARY line into one target: when any of
# them names files, only the files named are kept and the GNUmakefile's
# bare ".SECONDARY:" (keep every intermediate file) is lost, so make
# deleted build/user/bin/* and other intermediates at the end of every
# build and relinked them the next time (K369). A bare line here keeps
# everything, whether this file is included or used on its own (make -f).
.SECONDARY:
