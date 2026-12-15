/*
 * fuzz_iwl_rx.c - fuzz what the Intel Wi-Fi card writes into RAM and the
 * driver reads (drivers/net/iwl/iwl_trans.c, iwl_mvm.c): the packets in a
 * received buffer and their handlers - answers to commands (the slot in
 * the sequence number), RX_MPDU (802.11 frames), TX responses (the queue
 * and the sequence they free), scan complete, missed beacons, errors -
 * the NVM and MCC (regulatory) answers, and the RX queue itself (which
 * buffers the card says it filled).
 *
 * The card is DMA-capable hardware running closed firmware: whatever it
 * writes is checked before it is believed (iwl_trans.c, THE FIRMWARE IS
 * NOT TRUSTED). Input byte 0 picks the target:
 *   0  a received buffer (4 KiB from the input) through iwl_rx_buffer,
 *      with the command and TX queues' pointers and the waits set from
 *      the input's first bytes
 *   1  an NVM_GET_INFO answer      2  an MCC_UPDATE answer (v3 or v4)
 *   3  the RX queue: used descriptors and a status index from the input,
 *      buffers filled from it, iwl_rx_poll twice
 * Checked: the command queue's read pointer only ever moves to just past
 * a slot that was in flight; answers stay inside their buffers; the
 * card's buffer ownership stays consistent (no buffer both free and the
 * card's); and AddressSanitizer for every byte read.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/net/iwl/iwl.h"

#define REGS_SIZE 0x4000
static uint8_t regs[REGS_SIZE];

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static struct iwl *new_device(void)
{
    struct iwl *d = calloc(1, sizeof *d);
    if (d == NULL)
        return NULL;
    memset(regs, 0, sizeof regs);
    d->regs = regs;
    d->regs_size = REGS_SIZE;
    d->test = true;
    d->alive = true;
    d->hw.priv = d;
    return d;
}

static void rx_buffer_case(struct iwl *d, const uint8_t *in, size_t n)
{
    uint8_t head[24] = { 0 };
    memcpy(head, in, n < sizeof head ? n : sizeof head);
    if (iwl_txq_alloc(d, &d->cmdq, IWL_CMD_SLOTS, "fuzz cmd") < 0 ||
        iwl_txq_alloc(d, &d->mgmtq, IWL_DATA_SLOTS, "fuzz mgmt") < 0)
        return;
    d->cmdq.id = IWL_CMD_QUEUE;
    d->cmdq.read = head[0];
    d->cmdq.write = head[1];
    d->mgmtq.id = head[2] & 0x1F;
    d->mgmtq.read = head[3];
    d->mgmtq.write = head[4];
    d->waiting = head[5] & 1;
    d->wait_seq = get16(head + 6);
    d->wait_notif = get16(head + 8);
    d->sta_added = head[10] & 1;
    d->scanning = head[10] & 2;
    d->fw.capa[2] = head[11];                   /* (bit 89: MCC v4) */
    unsigned read = d->cmdq.read, write = d->cmdq.write;

    static uint8_t buf[IWL_RX_BUFFER_SIZE];
    memset(buf, 0, sizeof buf);
    if (n > sizeof head)
        memcpy(buf, in + sizeof head, n - sizeof head < sizeof buf ? n - sizeof head : sizeof buf);
    iwl_rx_buffer(d, buf, sizeof buf);

    if (d->cmdq.read != read) {
        /* Moved: to just past a slot that was in flight before. */
        unsigned slot = (d->cmdq.read - 1) & (IWL_TFD_QUEUE_MAX - 1);
        if (((slot - read) & 0xFF) >= ((write - read) & 0xFF))
            abort();
    }
    if (d->answer_len > IWL_RESP_MAX || d->notif_len > IWL_RESP_MAX)
        abort();
}

static void rx_queue_case(struct iwl *d, const uint8_t *in, size_t n)
{
    if (!iwl_dma_alloc(d, &d->rx_free, IWL_RX_BUFFERS * 8, "fuzz free") ||
        !iwl_dma_alloc(d, &d->rx_used, IWL_RX_BUFFERS * 4, "fuzz used") ||
        !iwl_dma_alloc(d, &d->rx_status, 16, "fuzz status") ||
        !iwl_dma_alloc(d, &d->rx_buffers, (size_t)IWL_RX_BUFFERS * IWL_RX_BUFFER_SIZE,
                       "fuzz buffers") ||
        iwl_txq_alloc(d, &d->cmdq, IWL_CMD_SLOTS, "fuzz cmd") < 0)
        return;
    d->cmdq.id = IWL_CMD_QUEUE;
    iwl_rx_init_state(d);
    for (int round = 0; round < 2 && n >= 2; round++) {
        unsigned count = in[0] % 40;
        unsigned status = in[1];
        in += 2;
        n -= 2;
        uint32_t *used = d->rx_used.virt;
        for (unsigned i = 0; i < count && n >= 2; i++, in += 2, n -= 2)
            used[(d->rx_read + i) % IWL_RX_BUFFERS] = get16(in) & 0xFFF;
        *(volatile uint16_t *)d->rx_status.virt = (uint16_t)((d->rx_read + status) & 0xFFF);
        /* Some packets into the first buffer named. */
        unsigned vid = used[d->rx_read % IWL_RX_BUFFERS] & 0xFFF;
        if (vid >= 1 && vid <= IWL_RX_BUFFERS && n > 0) {
            size_t take = n < 512 ? n : 512;
            memcpy((uint8_t *)d->rx_buffers.virt + (size_t)(vid - 1) * IWL_RX_BUFFER_SIZE, in,
                   take);
            in += take;
            n -= take;
        }
        iwl_rx_poll(d);
        /* Ownership: no free descriptor not yet announced names a buffer
         * the card owns. */
        for (unsigned i = d->rx_visible; i != d->rx_write; i = (i + 1) % IWL_RX_BUFFERS) {
            unsigned b = d->rx_free_id[i] - 1u;
            if (b >= IWL_RX_BUFFERS || (d->rx_owned[b / 64] >> (b % 64) & 1))
                abort();
        }
        if (d->dead)
            break;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    struct iwl *d = new_device();
    if (d == NULL)
        return 0;
    const uint8_t *in = data + 1;
    size_t n = size - 1;
    uint8_t *copy = malloc(n ? n : 1);
    if (copy == NULL) {
        free(d);
        return 0;
    }
    memcpy(copy, in, n);
    switch (data[0] % 4) {
    case 0:
        rx_buffer_case(d, copy, n);
        break;
    case 1:
        d->tx_ant = d->rx_ant = 3;
        if (iwl_parse_nvm(d, copy, n) == 0 && (d->tx_ant == 0 || d->rx_ant == 0 ||
                                              d->channel_count > 64))
            abort();
        break;
    case 2:
        d->fw.capa[2] = n > 0 ? copy[0] : 0;
        iwl_parse_mcc(d, copy, n);
        if (memchr(d->country, '\0', sizeof d->country) == NULL)
            abort();
        break;
    case 3:
        rx_queue_case(d, copy, n);
        break;
    }
    (void)iwl_frame_is_eapol(copy, n);
    iwl_trans_free(d);
    if (d->dma_pages != 0)
        abort();                            /* every block given back */
    free(copy);
    free(d);
    return 0;
}
