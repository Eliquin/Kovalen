/* shim/dns.h - the two DNS helpers kv_tls.c uses, for the host's fuzzer. */
#ifndef FUZZ_TLS_SHIM_DNS_H
#define FUZZ_TLS_SHIM_DNS_H
#include <stdbool.h>
bool dns_name_valid(const char *name);
const char *dns_error_text(int error);
#endif
