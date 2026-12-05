# tools/fuzz/net/fuzz.mk - host fuzzers for the network stack.
#
# The kernel's own network code (src/net, src/lib/dns.c, the Wi-Fi
# parsers and crypto), compiled for the build machine with AddressSanitizer
# and UndefinedBehaviorSanitizer, fed made-up input by tools/fuzz/net/
# driver.c. A memory error, undefined behaviour, a lock taken twice or a
# kernel panic stops it and saves the input (crash-TARGET.bin).
#
#   make fuzz-net-quick   every target for a few seconds (part of make test)
#   make fuzz-net         every target for FUZZ_NET_SECONDS (default 300)
#   build/fuzz-net/netfuzz-dns crash-dns.bin     replay one input
#
# The targets and what they feed:
#   frames  Ethernet, ARP, IPv4 with fragments, ICMP, UDP (fuzz_frames.c)
#   tcp     sequences of segments and socket calls into TCP (fuzz_tcp.c)
#   dhcp    DHCP server messages to the client (fuzz_dhcp.c)
#   dns     DNS answers, names, the cache (fuzz_dns.c)
#   wifi    802.11 beacons / probe responses and their elements (fuzz_wifi.c)
#   eapol   EAPOL-Key frames, key data, AES key unwrap, CCMP (fuzz_eapol.c)
#   fwconf  firewall.conf and rule text (fuzz_fwconf.c)

FUZZ_NET_DIR     := tools/fuzz/net
FUZZ_NET_OUT     := build/fuzz-net
FUZZ_NET_CC      ?= gcc
FUZZ_NET_SECONDS ?= 300
FUZZ_NET_QUICK   ?= 4
FUZZ_NET_TARGETS := frames tcp dhcp dns wifi eapol fwconf

# -I shim first: its sync/spinlock.h replaces the kernel's (which needs
# interrupts and CPUs); every other header is the kernel's own.
FUZZ_NET_CFLAGS := -std=gnu11 -g -O1 -fno-omit-frame-pointer \
                   -fsanitize=address,undefined -fno-sanitize-recover=undefined \
                   -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
                   -I $(FUZZ_NET_DIR)/shim -I src -I $(FUZZ_NET_DIR)
FUZZ_NET_COVER  := -fsanitize-coverage=trace-pc

# The code under test (with coverage, so the driver can see what's new).
FUZZ_NET_STACK := src/net/net.c src/net/ip.c src/net/udp.c src/net/tcp.c \
                  src/net/tcp_out.c src/net/socket.c src/net/dhcp.c \
                  src/net/firewall.c src/lib/dns.c src/net/wifi/bss.c \
                  src/net/wifi/eapol.c src/net/wifi/wpa_crypto.c \
                  src/lib/sha256.c src/lib/sha1.c src/lib/aes.c
FUZZ_NET_STACK_OBJS := $(patsubst %.c,$(FUZZ_NET_OUT)/%.o,$(FUZZ_NET_STACK))
FUZZ_NET_SHIM_OBJ   := $(FUZZ_NET_OUT)/shim.o
FUZZ_NET_DRIVER_OBJ := $(FUZZ_NET_OUT)/driver.o
FUZZ_NET_BINS       := $(patsubst %,$(FUZZ_NET_OUT)/netfuzz-%,$(FUZZ_NET_TARGETS))
FUZZ_NET_HEADERS    := $(wildcard $(FUZZ_NET_DIR)/*.h $(FUZZ_NET_DIR)/shim/*/*.h \
                         src/net/*.h src/net/wifi/*.h src/abi/net.h src/abi/socket.h \
                         src/lib/dns.h src/drivers/net/netdev.h)

$(FUZZ_NET_OUT)/src/%.o: src/%.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) $(FUZZ_NET_COVER) -c $< -o $@

$(FUZZ_NET_OUT)/fuzz_%.o: $(FUZZ_NET_DIR)/fuzz_%.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) $(FUZZ_NET_COVER) -c $< -o $@

# The shim and the driver are not what's being tested: no coverage.
$(FUZZ_NET_SHIM_OBJ): $(FUZZ_NET_DIR)/shim.c $(FUZZ_NET_HEADERS)
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) -c $< -o $@

$(FUZZ_NET_DRIVER_OBJ): $(FUZZ_NET_DIR)/driver.c
	@mkdir -p $(dir $@)
	$(FUZZ_NET_CC) $(FUZZ_NET_CFLAGS) -c $< -o $@

$(FUZZ_NET_OUT)/netfuzz-%: $(FUZZ_NET_OUT)/fuzz_%.o $(FUZZ_NET_STACK_OBJS) $(FUZZ_NET_SHIM_OBJ) \
                           $(FUZZ_NET_DRIVER_OBJ)
	$(FUZZ_NET_CC) -fsanitize=address,undefined $^ -o $@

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
$(FUZZ_NET_OUT)/seeds.stamp: $(FUZZ_NET_DIR)/make_seeds.py
	@mkdir -p $(FUZZ_NET_OUT)
	python3 $< $(FUZZ_NET_OUT)/seeds
	@touch $@

.PHONY: fuzz-net fuzz-net-quick
fuzz-net-quick: $(FUZZ_NET_BINS) $(FUZZ_NET_OUT)/seeds.stamp
	$(call fuzz_net_run,$(FUZZ_NET_QUICK))

fuzz-net: $(FUZZ_NET_BINS) $(FUZZ_NET_OUT)/seeds.stamp
	$(call fuzz_net_run,$(FUZZ_NET_SECONDS))

# Keep the objects when this file is used on its own (make -f): the
# main makefile keeps every intermediate file already.
.SECONDARY: $(FUZZ_NET_STACK_OBJS) $(patsubst %,$(FUZZ_NET_OUT)/fuzz_%.o,$(FUZZ_NET_TARGETS))
