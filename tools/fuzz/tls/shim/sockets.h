/* shim/sockets.h - tcp_connect for the host's TLS fuzzer (never called:
 * the harness starts kv_tls on its fake socket with kv_tls_start). */
#ifndef FUZZ_TLS_SHIM_SOCKETS_H
#define FUZZ_TLS_SHIM_SOCKETS_H
#include "kovalen.h"
int tcp_connect(const char *host, uint16_t port, uint64_t timeout_ms);
#endif
