/*
 * netk.h - the network service (docs/SERVICES.md section 12).
 *
 * netk does the two network protocols that read what strangers send, so
 * that a malformed answer crashes a service initk starts again, not the
 * kernel:
 *   - DHCP (dhcp.c): asking for an address, judging the answers, renewing
 *     the lease;
 *   - the WPA2 key handshakes (wpa.c, eapol.c, wpa_keys.c): the 4-way
 *     handshake that proves both sides know the password and makes the
 *     keys, and the group key handshake.
 * The kernel keeps the drivers, the 802.11 station, CCMP, the addresses
 * and the keys in use; netk talks to it through SYS_NET's NET_SVC_*
 * operations (abi/netservice.h), which only it may use.
 *
 *   netk              the service: initk starts it (res/services/netk.conf)
 *   netk --selftest   DHCP and the handshake against what an attacker
 *                     would send, without the kernel (exit 0: all passed)
 *
 * Every decision is one line on its standard output, which initk puts in
 * the kernel log as "netk: ...".
 */
#ifndef NETK_H
#define NETK_H

#include "kovalen.h"
#include "abi/netservice.h"

/* What netk does to the world: the kernel (main.c), or the self-test's
 * recorder (selftest.c). Each returns 0 or an error. */
struct netk_io {
    int  (*dhcp_send)(uint32_t adapter, const void *message, size_t size, uint32_t from);
    int  (*address)(const struct net_svc_address *address);
    int  (*eapol_send)(uint32_t handshake, const void *frame, size_t size);
    int  (*keys)(const struct net_svc_keys *keys);
    int  (*failed)(uint32_t handshake, uint32_t reason, const char *message);
    void (*random)(void *out, size_t size);
};
extern const struct netk_io *netk_io;

/* One line in the log ("netk: " is added by initk). */
void netk_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
extern bool netk_quiet;                 /* the self-test: no lines        */

/* dhcp.c */
void     dhcp_adapter(uint32_t index, const struct net_svc_adapter *state, uint64_t now_ms);
void     dhcp_receive(uint32_t index, const uint8_t *message, size_t size, uint64_t now_ms);
uint64_t dhcp_tick(uint64_t now_ms);    /* the next time it wants a tick  */
void     dhcp_reset(void);

/* wpa.c */
void wpa_handshake(uint32_t number, const struct net_svc_handshake *state);
void wpa_receive(uint32_t number, const uint8_t *frame, size_t size);
void wpa_reset(void);

/* selftest.c */
int netk_selftest(void);

/* Helpers for big-endian fields. */
static inline uint16_t netk_be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t netk_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void netk_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static inline void netk_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

#define NETK_BROADCAST 0xFFFFFFFFu

#endif
