/*
 * simap.h - the simulated access point of the Wi-Fi tests (simap_test.c),
 * used by the benchmarks too (wifi_bench.c, suite net.wifi).
 *
 * The tests reach the AP's state directly (they live in the same file);
 * the benchmarks need only a connection to it and a way to push data
 * frames through the station each way, which is what these do. The
 * station is the real one (net/wifi/wifi.c): CCMP, the rings, the wifi
 * thread, the handshake with netk. Only the air and the AP are pretend.
 *
 * Every call is from a kernel thread, one benchmark at a time; nothing
 * here is for normal operation. The AP is "Kovalen-Test" (WPA2-Personal,
 * CCMP), its router at 192.168.77.1.
 */
#ifndef NET_WIFI_SIMAP_H
#define NET_WIFI_SIMAP_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Attach the simulated card, connect to the WPA2 network (the network
 * service netk must be attached: net_service_test_begin) and wait for the
 * keys and the DHCP address, so no handshake or DHCP traffic is left to
 * disturb what is measured. 0, or -EBUSY (a real Wi-Fi card is there),
 * -ENODEV, -ETIMEDOUT. The saved-networks file is a scratch one. */
int simap_bench_begin(void);

/* Prepare `count` data frames from the AP to the station, each carrying
 * `payload` bytes (8..1500) of an EtherType nobody reads, encrypted with
 * the pairwise key under rising packet numbers. 0 or -ENOMEM/-EINVAL. */
int simap_bench_rx_prepare(size_t count, size_t payload);
/* Hand the next `n` prepared frames to the station (all at the card's
 * next poll) and wait until the network stack has received every one.
 * Returns the time that took in ns, 0 when the frames are used up or
 * they did not all arrive within a second. */
uint64_t simap_bench_rx_batch(size_t n);

/* Send `n` Ethernet frames of `length` bytes (header included) from the
 * station's network device and wait until the AP has received every one,
 * encrypted (the AP counts them without decrypting: its own work is not
 * the station's). Returns the time in ns, 0 on a failure or a time-out
 * of a second. */
uint64_t simap_bench_tx_batch(size_t n, size_t length);

/* Disconnect, detach the card, free what the benchmarks used, and put
 * the real saved-networks file back. */
void simap_bench_end(void);

#endif
