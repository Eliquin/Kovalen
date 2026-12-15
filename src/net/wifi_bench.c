/*
 * wifi_bench.c - benchmarks of Wi-Fi's own work in the kernel: CCMP and
 * the station (net/wifi/). Step one of G7's Wi-Fi part (PLAN.md,
 * docs/BENCHMARKS.md): the "before" of every change to net/wifi.
 *
 *   net.wifi   ccmp_encrypt and ccmp_decrypt of one frame of 64, 576 and
 *              1500 bytes (a TCP ACK, a small datagram, a full packet):
 *              the per-frame price of WPA2 on the processor - with AES-NI
 *              where the processor has it (QEMU's default processor does
 *              not: the `aes_ni` value says which was measured); a
 *              decryption that fails its check (a forged frame: the same
 *              work, then the plaintext wiped);
 *              the station's whole path through the simulated access
 *              point of the tests (net/wifi/simap.h): 1500-byte frames
 *              received (from the driver's hand-off, through the RX ring,
 *              the wifi thread's CCMP and replay check, to the network
 *              stack's receive) and sent (from netdev_transmit, through
 *              the TX ring, CCMP, to the driver's tx), in batches of 16 -
 *              one round of the wifi thread (FRAMES_PER_ROUND) - reported
 *              per frame as a latency distribution of 48 batches.
 *
 * The path numbers include waking the wifi thread and the "net" thread:
 * they are what a frame really costs end to end on this machine, not the
 * AES alone; the CCMP lines say how much of it is the AES.
 *
 * The suite needs netk (the WPA2 handshake is netk's) and the simulated
 * card; on a machine with a real Wi-Fi card attached the path part is
 * skipped (a value `path_skipped` 1), as the tests do.
 */
#include "test/kbench.h"
#include "net/service.h"
#include "net/wifi/wifi.h"
#include "net/wifi/simap.h"
#include "net/wifi/wpa_crypto.h"
#include "net/wifi/ieee80211.h"
#include "drivers/net/netdev.h"        /* ETH_HEADER */
#include "lib/aes_xts.h"                /* aes_hardware */
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define BATCH           16              /* one round of the wifi thread       */
#define BATCHES         48              /* per direction, each one recorded    */
#define PATH_PAYLOAD    1500            /* bytes of data in each frame        */
#define PLAIN_CAPACITY  1600
#define FRAME_CAPACITY  (PLAIN_CAPACITY + CCMP_HDR_LEN + CCMP_MIC_LEN)

struct ccmp_case {
    uint8_t tk[WPA_TK_LEN];
    uint8_t header[WLAN_HDR_LEN];
    uint8_t *plain, *frame;
    size_t size;                        /* plaintext bytes                    */
};

static void encrypt_n(void *arg, uint64_t n)
{
    struct ccmp_case *c = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)ccmp_encrypt(c->tk, i + 1, 0, c->header, WLAN_HDR_LEN, c->plain, c->size,
                           c->frame, FRAME_CAPACITY);
}

static void decrypt_n(void *arg, uint64_t n)
{
    struct ccmp_case *c = arg;
    uint64_t pn;
    for (uint64_t i = 0; i < n; i++)
        (void)ccmp_decrypt(c->tk, c->header, WLAN_HDR_LEN, c->frame,
                           c->size + CCMP_HDR_LEN + CCMP_MIC_LEN, c->plain, PLAIN_CAPACITY, &pn);
}

/* One size: encrypt, decrypt (good), decrypt (forged). */
static void ccmp_size(struct kbench_context *kb, struct ccmp_case *c, size_t size)
{
    char label[48];
    c->size = size;
    for (size_t i = 0; i < size; i++)
        c->plain[i] = (uint8_t)(i * 7);
    ksnprintf(label, sizeof label, "ccmp_encrypt_%lu", (unsigned long)size);
    kbench_time(kb, label, encrypt_n, c);
    /* The frame the last encryption left is a good one. */
    uint64_t pn;
    if (ccmp_encrypt(c->tk, 1, 0, c->header, WLAN_HDR_LEN, c->plain, size, c->frame,
                     FRAME_CAPACITY) < 0 ||
        !ccmp_decrypt(c->tk, c->header, WLAN_HDR_LEN, c->frame,
                      size + CCMP_HDR_LEN + CCMP_MIC_LEN, c->plain, PLAIN_CAPACITY, &pn) ||
        pn != 1) {
        kbench_fail(kb, "a %lu-byte frame CCMP made did not decrypt", (unsigned long)size);
        return;
    }
    ksnprintf(label, sizeof label, "ccmp_decrypt_%lu", (unsigned long)size);
    kbench_time(kb, label, decrypt_n, c);
    c->frame[CCMP_HDR_LEN + size / 2] ^= 1;         /* forged */
    ksnprintf(label, sizeof label, "ccmp_decrypt_forged_%lu", (unsigned long)size);
    kbench_time(kb, label, decrypt_n, c);
}

/* The station's path, both ways, through the simulated AP. */
static void station_path(struct kbench_context *kb)
{
    int err = net_service_test_begin();
    if (err < 0) {
        kbench_fail(kb, "the network service (netk) did not start: %s", error_name(err));
        return;
    }
    err = simap_bench_begin();
    if (err == -EBUSY) {
        kbench_value(kb, "path_skipped", "flag", 1);    /* a real Wi-Fi card */
        net_service_test_end();
        return;
    }
    if (err < 0) {
        kbench_fail(kb, "could not connect to the simulated AP: %s", error_name(err));
        goto out;
    }
    err = simap_bench_rx_prepare(BATCH * BATCHES, PATH_PAYLOAD);
    if (err < 0) {
        kbench_fail(kb, "preparing the frames: %s", error_name(err));
        goto out;
    }
    kbench_latency_begin(kb);
    for (int i = 0; i < BATCHES; i++) {
        uint64_t ns = simap_bench_rx_batch(BATCH);
        if (ns == 0) {
            kbench_fail(kb, "a batch of received frames did not reach the stack in time");
            goto out;
        }
        kbench_record(kb, ns / BATCH);
    }
    kbench_latency_end(kb, "station_rx_1500_per_frame");

    kbench_latency_begin(kb);
    for (int i = 0; i < BATCHES; i++) {
        uint64_t ns = simap_bench_tx_batch(BATCH, ETH_HEADER + PATH_PAYLOAD);
        if (ns == 0) {
            kbench_fail(kb, "a batch of sent frames did not reach the AP in time");
            goto out;
        }
        kbench_record(kb, ns / BATCH);
    }
    kbench_latency_end(kb, "station_tx_1500_per_frame");
out:
    simap_bench_end();
    net_service_test_end();
}

KBENCH(net_wifi)
{
    kbench_value(kb, "aes_ni", "flag", aes_hardware() ? 1 : 0);
    struct ccmp_case c;
    memset(&c, 0, sizeof c);
    for (int i = 0; i < WPA_TK_LEN; i++)
        c.tk[i] = (uint8_t)(0x40 + i);
    /* A data frame to the AP, as the station sends: to-DS, protected. */
    c.header[0] = WLAN_DATA;
    c.header[1] = WLAN_FC1_TO_DS | WLAN_FC1_PROTECTED;
    for (int i = 4; i < WLAN_HDR_LEN - 2; i++)
        c.header[i] = (uint8_t)(0x10 + i);
    c.plain = kmalloc(PLAIN_CAPACITY);
    c.frame = kmalloc(FRAME_CAPACITY);
    if (c.plain == NULL || c.frame == NULL) {
        kbench_fail(kb, "no memory for the frames");
    } else {
        static const size_t sizes[] = { 64, 576, 1500 };
        for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
            ccmp_size(kb, &c, sizes[i]);
    }
    kfree(c.plain);
    kfree(c.frame);
    station_path(kb);
}
