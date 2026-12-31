/*
 * net/service.h - the kernel's end of the channel to the network service,
 * netk (abi/netservice.h, docs/SERVICES.md section 12).
 *
 * The kernel tells netk what changed and what arrived for it; netk asks
 * the kernel to send, to set addresses and to install keys. Everything
 * netk sends is checked here as it would be from any program.
 *
 * Lock order: net_lock, then the service lock; the Wi-Fi station's lock,
 * then the service lock. Nothing here calls out while holding it.
 */
#ifndef NET_SERVICE_H
#define NET_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/netservice.h"

struct process;

struct netdev_ipv4;

/* NET_SVC_ADDRESS's checks (service_check.c): does the address make
 * sense - a host address, a contiguous netmask of /8 or longer, not the
 * network or broadcast address, the gateway on the network, host
 * addresses for DNS, a clean domain name, a lease of at least a second?
 * Fills `out` (all zero for a release, address 0). */
bool net_service_check_address(const struct net_svc_address *a, uint64_t now_ms,
                               struct netdev_ipv4 *out);

/* Is a network service attached right now? */
bool net_service_attached(void);

/* A number that changes whenever a network service attaches or ends:
 * the same number twice means the same netk was there all along (the
 * Wi-Fi station uses it so a netk that crashed mid-handshake is not
 * taken for a wrong password). */
uint32_t net_service_generation(void);

/* Something about the adapters changed (netdev_changed): each one's state
 * is reported again. */
void net_service_adapters_changed(void);

/* A DHCP message for adapter `index` (UDP 67 -> 68). Dropped when no
 * service is attached: DHCP sends again. */
void net_service_dhcp_received(uint32_t index, const uint8_t *message, size_t size);

/* The Wi-Fi station: a handshake begins (returns its number, never 0),
 * an EAPOL frame for it, and its end (connection over). The state given
 * is copied; its keys are wiped by the caller. */
uint32_t net_service_handshake_begin(uint32_t adapter, const struct net_svc_handshake *state);
/* The keys are in: remembered (not reported) so that a restarted netk
 * resumes with them (NET_SVC_HANDSHAKE_RESUMED). */
void net_service_handshake_update(uint32_t number, const struct net_svc_handshake *state);
void net_service_eapol_received(uint32_t number, const uint8_t *frame, size_t size);
void net_service_handshake_end(uint32_t number);

/* The process is ending (proc/process.c). */
void net_service_process_ended(struct process *p);

/* The kernel tests run before process 1, so nobody starts netk for them.
 * A test that needs it (an address from DHCP, a Wi-Fi handshake) calls
 * begin: /bin/netk is started as the network service, as initk does in a
 * normal boot, unless one is attached, and begin waits (up to 3 s) until
 * it is. end stops what begin started, so the next test finds no process
 * left over. net_service_process: the attached one, held (process_put
 * it), or NULL. */
/* K1071, the frame queue's shares: with no netk attached, queue one
 * frame of `type` (NET_SVC_EVENT_DHCP or _EAPOL) whose one byte is
 * `mark` (-EBUSY while a netk is attached); then read what is queued,
 * oldest first (type and mark, at most `capacity`), and the drop count,
 * emptying the queue. */
int    net_service_test_queue(uint32_t type, uint32_t number, uint8_t mark);
size_t net_service_test_queued(uint32_t *types, uint8_t *marks, size_t capacity,
                               uint64_t *dropped_out);

int  net_service_test_begin(void);
void net_service_test_end(void);
struct process *net_service_process(void);

/* SYS_NET's NET_SVC_* operations (net.c dispatches them). */
int64_t net_service_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

/* What the Wi-Fi station does for netk (wifi.c; from netk's thread: each
 * is queued for the station's own thread). */
int wifi_service_eapol_send(uint32_t handshake, const uint8_t *frame, size_t size);
int wifi_service_keys(const struct net_svc_keys *keys);
int wifi_service_failed(uint32_t handshake, uint32_t reason, const char *message);

#endif
