# =============================================================================
# mbedtls.mk - TLS for Kovalen's programs (PLAN.md G7c, docs/TLS.md).
# Included by user/musl/musl.mk.
#
#   Mbed TLS 3.6.8   tools/fetch_mbedtls.sh fetches the release tarball
#                    (SHA-256 checked) into external/; it is unpacked into
#                    build/musl/mbedtls and its library/*.c compiled as they
#                    are, with Kovalen's musl and our configuration
#                    (user/musl/tls/kovalen_mbedtls_config.h).
#   libkvtls.a       kv_tls (user/include/kv_tls.h) and all of Mbed TLS in
#                    one archive: a program links only this.
#   fetch            `fetch http://` and `fetch https://` (user/musl/programs).
#   tlsselftest      Mbed TLS's own self-test (programs/test/selftest.c),
#                    test ISO only.
#   tlstest          kv_tls's own checks on Kovalen (user/musl/tests).
#   roots.pem        Mozilla's root certificates (tools/fetch_cacerts.sh),
#                    shipped unchanged as /boot/res/certs/roots.pem.
# =============================================================================

MBEDTLS_VERSION := 3.6.8
MBEDTLS_TARBALL := external/mbedtls-$(MBEDTLS_VERSION).tar.bz2
MBEDTLS_DIR     := $(MUSL_DIR)/mbedtls
MBEDTLS_SRC     := $(MBEDTLS_DIR)/src
MBEDTLS_OBJ     := $(MBEDTLS_DIR)/obj
KV_TLS_LIB      := $(MBEDTLS_DIR)/libkvtls.a

CACERTS_DATE    := $(shell sed -n 's/^DATE="\(.*\)"$$/\1/p' tools/fetch_cacerts.sh)
CACERTS_FILE    := external/cacert-$(CACERTS_DATE).pem
CERTS_DIR       := build/certs
CERTS_ROOTS     := $(CERTS_DIR)/roots.pem
# The day the root list was made, in seconds since 1970: kv_tls calls a
# clock before it wrong (kv_tls_internal.h).
KV_TLS_ROOTS_EPOCH := $(shell date -u -d '$(CACERTS_DATE)' +%s)

# Mbed TLS's library compiled as it is: warnings are its maintainers', so
# not -Werror here; ours (kv_tls) are built with -Werror below.
MBEDTLS_CFLAGS  := -O2 -g -std=c99 -I$(MBEDTLS_SRC)/include -I$(MBEDTLS_SRC)/library \
                   -Iuser/musl/tls '-DMBEDTLS_CONFIG_FILE="kovalen_mbedtls_config.h"'
KV_TLS_CFLAGS   := -O2 -g -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) \
                   -I$(MBEDTLS_SRC)/include -Iuser/musl/tls \
                   '-DMBEDTLS_CONFIG_FILE="kovalen_mbedtls_config.h"' \
                   -DKV_TLS_ROOTS_EPOCH=$(KV_TLS_ROOTS_EPOCH)

$(MBEDTLS_TARBALL): tools/fetch_mbedtls.sh
	tools/fetch_mbedtls.sh

$(CACERTS_FILE): tools/fetch_cacerts.sh
	tools/fetch_cacerts.sh

$(MBEDTLS_SRC)/.unpacked: $(MBEDTLS_TARBALL)
	@echo "  MBEDTLS unpack $(MBEDTLS_VERSION)"
	@tools/fetch_mbedtls.sh --check     # the bytes, again: make only looks at times
	@mkdir -p $(MBEDTLS_SRC)
	@find $(MBEDTLS_SRC) -mindepth 1 -delete
	@tar -xjf $(MBEDTLS_TARBALL) -C $(MBEDTLS_SRC) --strip-components=1
	@touch $@

# The list of library sources is only known once the tarball is unpacked,
# so the archive is made by one rule that compiles them all (in parallel
# through a sub-make would gain little: ~100 files, about 20 s).
MBEDTLS_STAMP := $(MBEDTLS_OBJ)/.built
$(MBEDTLS_STAMP): $(MBEDTLS_SRC)/.unpacked user/musl/tls/kovalen_mbedtls_config.h \
                  $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) user/musl/mbedtls.mk
	@echo "  MUSLCC Mbed TLS $(MBEDTLS_VERSION) library"
	@mkdir -p $(MBEDTLS_OBJ)
	@find $(MBEDTLS_OBJ) -name '*.o' -delete
	@for f in $(MBEDTLS_SRC)/library/*.c; do \
	    o=$(MBEDTLS_OBJ)/$$(basename $$f .c).o; \
	    $(MUSL_CC) $(MBEDTLS_CFLAGS) -c $$f -o $$o || exit 1; \
	done
	@touch $@

KV_TLS_SOURCES := user/musl/tls/kv_tls.c user/musl/tls/kv_tls_random.c
KV_TLS_OBJECTS := $(patsubst user/musl/tls/%.c,$(MBEDTLS_DIR)/kv/%.o,$(KV_TLS_SOURCES))
$(MBEDTLS_DIR)/kv/%.o: user/musl/tls/%.c user/include/kv_tls.h user/musl/tls/kv_tls_internal.h \
                       $(MBEDTLS_SRC)/.unpacked $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC) \
                       tools/fetch_cacerts.sh user/musl/mbedtls.mk
	@echo "  MUSLCC $<"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) $(KV_TLS_CFLAGS) -c $< -o $@

$(KV_TLS_LIB): $(MBEDTLS_STAMP) $(KV_TLS_OBJECTS)
	@echo "  AR   $@"
	@rm -f $@
	@ar rcs $@ $(KV_TLS_OBJECTS) $(MBEDTLS_OBJ)/*.o

.PHONY: kv-tls
kv-tls: $(KV_TLS_LIB)

# A program that uses TLS: the bridge (sockets, DNS) and libkvtls.a.
KV_TLS_LIBS := $(abspath $(KV_TLS_LIB)) $(KOVALEN_MUSL_LIBS)

# fetch_island.c: its download island's words and decisions (K1322).
$(MUSL_DIR)/bin/fetch: user/musl/programs/fetch.c user/musl/programs/fetch_island.c \
                       user/musl/programs/fetch_island.h user/include/kv_tls.h $(KV_TLS_LIB) \
                       $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (with TLS)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -o $@ $< \
	    user/musl/programs/fetch_island.c $(KV_TLS_LIBS)

$(MUSL_DIR)/bin/tlstest: user/musl/tests/tlstest.c user/include/kv_tls.h \
                         user/musl/tls/kv_tls_internal.h $(KV_TLS_LIB) \
                         $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (with TLS)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) $(KV_TLS_CFLAGS) -o $@ $< $(KV_TLS_LIBS)

# Mbed TLS's self-test, unchanged: every algorithm we build against its
# known answers, on Kovalen.
$(MUSL_DIR)/bin/tlsselftest: $(KV_TLS_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (Mbed TLS's programs/test/selftest.c)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) $(MBEDTLS_CFLAGS) -o $@ $(MBEDTLS_SRC)/programs/test/selftest.c $(abspath $(KV_TLS_LIB))

# The root certificates, unchanged.
$(CERTS_ROOTS): $(CACERTS_FILE)
	@tools/fetch_cacerts.sh --check     # the trust anchors: checked every time they are copied
	@mkdir -p $(dir $@)
	@cp $< $@

# The TLS tests' own authority and server certificates (test images and
# tests/net-host.py only; made fresh, never committed).
$(TEST_CERTS): tools/make_tls_test_certs.sh
	@echo "  GEN  $(dir $@) (the TLS tests' certificates)"
	@tools/make_tls_test_certs.sh $(dir $@)
