# tools/fuzz/tls/fuzz.mk - host fuzzers for TLS (PLAN.md G7c, docs/TLS.md).
#
# Mbed TLS 3.6.8, compiled for the build machine with OUR configuration
# (user/musl/tls/kovalen_mbedtls_config.h: only what Kovalen ships),
# AddressSanitizer, UndefinedBehaviorSanitizer and coverage, fed by the
# same mutation driver as the network fuzzers (tools/fuzz/net/driver.c).
# The randomness is a fixed sequence (hwpoll.c), so a crash replays.
#
#   make fuzz-tls-quick   every target for a few seconds (part of make test)
#   make fuzz-tls         every target for FUZZ_TLS_SECONDS (default 300)
#   build/fuzz-tls/tlsfuzz-client crash-client.bin     replay one input
#
# The targets:
#   client   Mbed TLS's own programs/fuzz/fuzz_client.c: a TLS client
#            handshake and reads, the server's side made up (seeds: its
#            corpus of a real server's flight)
#   x509crt  Mbed TLS's fuzz_x509crt.c: certificates, parsed and printed
#   pubkey   Mbed TLS's fuzz_pubkey.c: public keys as certificates hold them
#   kvtls    ours (fuzz_kvtls.c): kv_tls.c unchanged, with our suites,
#            groups, VERIFY_REQUIRED and roots, over a fake socket whose
#            reads are the input in pieces of any size

FUZZ_TLS_DIR     := tools/fuzz/tls
FUZZ_TLS_OUT     := build/fuzz-tls
FUZZ_TLS_CC      ?= gcc
FUZZ_TLS_SECONDS ?= 300
FUZZ_TLS_QUICK   ?= 4
FUZZ_TLS_TARGETS := client x509crt pubkey kvtls
FUZZ_TLS_BINS    := $(addprefix $(FUZZ_TLS_OUT)/tlsfuzz-,$(FUZZ_TLS_TARGETS))

FUZZ_TLS_SAN    := -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined \
                   -fno-sanitize-recover=undefined
FUZZ_TLS_CFLAGS := -std=gnu11 $(FUZZ_TLS_SAN) -I$(MBEDTLS_SRC)/include -I$(MBEDTLS_SRC)/library \
                   -I$(MBEDTLS_SRC)/tests/include -Iuser/musl/tls \
                   '-DMBEDTLS_CONFIG_FILE="kovalen_mbedtls_config.h"'
FUZZ_TLS_COVER  := -fsanitize-coverage=trace-pc

# Mbed TLS's library and its test certificates, with coverage: the
# driver sees what each input reached. One rule, as for the musl build
# (the file list is known only once the tarball is unpacked).
FUZZ_TLS_LIB := $(FUZZ_TLS_OUT)/libmbedtls-host.a
$(FUZZ_TLS_LIB): $(MBEDTLS_SRC)/.unpacked user/musl/tls/kovalen_mbedtls_config.h $(FUZZ_TLS_DIR)/fuzz.mk
	@echo "  CC   Mbed TLS $(MBEDTLS_VERSION) for the host's fuzzers"
	@mkdir -p $(FUZZ_TLS_OUT)/lib
	@find $(FUZZ_TLS_OUT)/lib -name '*.o' -delete
	@for f in $(MBEDTLS_SRC)/library/*.c $(MBEDTLS_SRC)/tests/src/certs.c; do \
	    $(FUZZ_TLS_CC) $(FUZZ_TLS_CFLAGS) $(FUZZ_TLS_COVER) -c $$f \
	        -o $(FUZZ_TLS_OUT)/lib/$$(basename $$f .c).o || exit 1; \
	done
	@rm -f $@
	@ar rcs $@ $(FUZZ_TLS_OUT)/lib/*.o

# The driver and the fixed randomness, without coverage (not under test).
$(FUZZ_TLS_OUT)/driver.o: tools/fuzz/net/driver.c
	@mkdir -p $(dir $@)
	@$(FUZZ_TLS_CC) -std=gnu11 $(FUZZ_TLS_SAN) -c $< -o $@
$(FUZZ_TLS_OUT)/hwpoll.o: $(FUZZ_TLS_DIR)/hwpoll.c
	@mkdir -p $(dir $@)
	@$(FUZZ_TLS_CC) -std=gnu11 $(FUZZ_TLS_SAN) -c $< -o $@
FUZZ_TLS_COMMON := $(FUZZ_TLS_OUT)/driver.o $(FUZZ_TLS_OUT)/hwpoll.o

# Mbed TLS's own harnesses, with its common.c (fake sockets, fixed time).
$(FUZZ_TLS_OUT)/mbedtls-common.o: $(MBEDTLS_SRC)/.unpacked
	@mkdir -p $(dir $@)
	@$(FUZZ_TLS_CC) $(FUZZ_TLS_CFLAGS) -c $(MBEDTLS_SRC)/programs/fuzz/common.c -o $@
$(FUZZ_TLS_OUT)/tlsfuzz-client $(FUZZ_TLS_OUT)/tlsfuzz-x509crt $(FUZZ_TLS_OUT)/tlsfuzz-pubkey: \
        $(FUZZ_TLS_OUT)/tlsfuzz-%: $(FUZZ_TLS_LIB) $(FUZZ_TLS_COMMON) $(FUZZ_TLS_OUT)/mbedtls-common.o \
        $(FUZZ_TLS_DIR)/target_name.c
	@echo "  CC   $@ (Mbed TLS's fuzz_$*.c)"
	@$(FUZZ_TLS_CC) $(FUZZ_TLS_CFLAGS) $(FUZZ_TLS_COVER) -o $@ \
	    $(MBEDTLS_SRC)/programs/fuzz/fuzz_$*.c '-DFUZZ_NAME="$*"' $(FUZZ_TLS_DIR)/target_name.c \
	    $(FUZZ_TLS_OUT)/mbedtls-common.o $(FUZZ_TLS_COMMON) $(FUZZ_TLS_LIB) -lpthread

# Ours: kv_tls.c unchanged, the shims first on the include path. Its
# roots are the TLS tests' authority (a real chain could otherwise never
# be built from the input).
$(FUZZ_TLS_OUT)/tlsfuzz-kvtls: $(FUZZ_TLS_DIR)/fuzz_kvtls.c user/musl/tls/kv_tls.c \
        user/include/kv_tls.h user/musl/tls/kv_tls_internal.h $(wildcard $(FUZZ_TLS_DIR)/shim/*.h) \
        $(FUZZ_TLS_LIB) $(FUZZ_TLS_COMMON) $(TEST_CERTS)
	@echo "  CC   $@ (kv_tls.c)"
	@$(FUZZ_TLS_CC) $(FUZZ_TLS_CFLAGS) $(FUZZ_TLS_COVER) -Wall -Wextra -Werror \
	    -I$(FUZZ_TLS_DIR)/shim -Iuser/include -DKV_TLS_ROOTS_EPOCH=$(KV_TLS_ROOTS_EPOCH) \
	    '-DKV_TLS_ROOTS_FILE="$(abspath $(TEST_CERTS))"' \
	    '-DKV_TLS_TEST_ROOTS_FILE="/nonexistent/test-roots.pem"' \
	    -o $@ $(FUZZ_TLS_DIR)/fuzz_kvtls.c user/musl/tls/kv_tls.c \
	    $(FUZZ_TLS_COMMON) $(FUZZ_TLS_LIB) -lpthread

# Seeds: Mbed TLS's recorded server flight, for both client harnesses;
# the test certificates for x509crt, and their public keys for pubkey.
$(FUZZ_TLS_OUT)/seeds.stamp: $(MBEDTLS_SRC)/.unpacked $(TEST_CERTS) $(FUZZ_TLS_DIR)/fuzz.mk
	@mkdir -p $(FUZZ_TLS_OUT)/seeds/client $(FUZZ_TLS_OUT)/seeds/kvtls \
	          $(FUZZ_TLS_OUT)/seeds/x509crt $(FUZZ_TLS_OUT)/seeds/pubkey
	@cp $(MBEDTLS_SRC)/programs/fuzz/corpuses/client $(FUZZ_TLS_OUT)/seeds/client/
	@{ printf '\377'; cat $(MBEDTLS_SRC)/programs/fuzz/corpuses/client; } \
	    > $(FUZZ_TLS_OUT)/seeds/kvtls/client
	@for f in $(dir $(TEST_CERTS))*.pem; do \
	    openssl x509 -in $$f -outform DER -out $(FUZZ_TLS_OUT)/seeds/x509crt/$$(basename $$f .pem).der; \
	    openssl x509 -in $$f -noout -pubkey > $(FUZZ_TLS_OUT)/seeds/pubkey/$$(basename $$f .pem).pem; \
	done
	@touch $@

define fuzz_tls_run
	@set -e; for t in $(FUZZ_TLS_TARGETS); do \
	    echo "  FUZZ tls/$$t for $(1) s"; \
	    $(FUZZ_TLS_OUT)/tlsfuzz-$$t -max_total_time=$(1) -max_len=8192 \
	        -crash=$(FUZZ_TLS_OUT)/crash-$$t.bin $(FUZZ_TLS_OUT)/seeds/$$t; \
	done
endef

.PHONY: fuzz-tls fuzz-tls-quick
fuzz-tls-quick: $(FUZZ_TLS_BINS) $(FUZZ_TLS_OUT)/seeds.stamp
	$(call fuzz_tls_run,$(FUZZ_TLS_QUICK))

fuzz-tls: $(FUZZ_TLS_BINS) $(FUZZ_TLS_OUT)/seeds.stamp
	$(call fuzz_tls_run,$(FUZZ_TLS_SECONDS))
