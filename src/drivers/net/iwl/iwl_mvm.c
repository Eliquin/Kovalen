/*
 * iwl_mvm.c - what Kovalen says to the Intel Wi-Fi firmware once it runs:
 * the start-up conversation, scanning, joining a network, frames. These
 * are the struct wifi_hw_ops the station layer (net/wifi/wifi.c) calls,
 * all on the "wifi" thread.
 *
 * THE FIRMWARE'S LANGUAGE
 * Host commands go down the command queue with an 8-byte header
 * (command, group, sequence, length, version); the firmware answers each
 * one, and sends notifications of its own (a frame arrived, a scan ended,
 * beacons were missed). The groups: 0/1 "legacy/long", 2 system, 3 MAC
 * configuration, 5 data path, 0xC regulatory and NVM. The versions come
 * from the firmware file's CMD_VERSIONS list; Kovalen checks the ones its
 * layouts are written for and says in the log when the file disagrees.
 *
 * START-UP (after ALIVE, iwl_mvm_init)
 *   INIT_EXTENDED_CFG "read your NVM"  -> NVM_ACCESS_COMPLETE -> wait for
 *   INIT_COMPLETE  -> NVM_GET_INFO (bands, antennas, channel list; the
 *   MAC address is in CSR registers)  -> TX_ANT_CONFIGURATION ->
 *   BT_CONFIG (coexistence with the Bluetooth half of the card) ->
 *   DEVICE_POWER (awake: power saving starts once connected, see
 *   POWER SAVING below) -> MCC_UPDATE (the
 *   regulatory domain: which channels may be used, which only listened
 *   on) -> SCAN_CFG -> MAC_CONFIG + LINK_CONFIG: our "interface" in the
 *   firmware (this firmware speaks the newer "MLD" API).
 *
 * SCANNING: one UMAC scan request (version 15) lists the allowed
 *   channels; the firmware visits each, sends probe requests where that
 *   is allowed (passive listening elsewhere: DFS/radar channels), and
 *   passes every beacon and probe response up as an ordinary received
 *   frame. SCAN_COMPLETE ends it.
 *
 * JOINING: PHY_CONTEXT (tune the radio to the AP's channel) + RLC_CONFIG
 *   (receive chains), LINK_CONFIG (the link uses that PHY, is active,
 *   with the AP's beacon interval and rates), STA_CONFIG (the AP as a
 *   station of ours), SCD_QUEUE_CONFIG (a TX queue towards it) and
 *   SESSION_PROTECTION (stay on the channel while we authenticate and
 *   associate). After association MAC_CONFIG says "associated, AID n".
 *
 * FRAMES go out as TX_CMD on that queue, marked "don't encrypt": the
 * station layer encrypts in software (CCMP), the firmware has no keys.
 * Management frames and EAPOL go at a fixed low rate every AP takes;
 * data frames at the rate the firmware's own rate scaling picks (TLC,
 * set up after association, K399), or at a fixed 12 Mb/s when the
 * firmware has none Kovalen can set up. Received frames (REPLY_RX_MPDU)
 * are passed up as they are; protected ones are decrypted by the
 * station layer.
 *
 * POWER SAVING (K399), as Linux's iwlwifi does it (mld/power.c and
 * mvm/power.c, read to learn the commands; nothing copied): once the
 * station layer says the connection is up (op_power_save), DEVICE_POWER
 * allows the device to save power and MAC_PM_POWER_TABLE turns on power
 * management for our MAC: the firmware tells the AP we doze (the PM bit),
 * wakes for the beacons (DTIM) that say frames wait for us, and stays
 * awake IWL_PS_DATA_TIMEOUT_US after any traffic. Off again before
 * leaving, and whenever the setting says so.
 */
#include "drivers/net/iwl/iwl.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "net/wifi/wifi_log.h"
#include "net/wifi/ieee80211.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "drivers/power/power_activity.h"

/* Command groups and ids. */
#define GRP_LEGACY      0x0
#define GRP_LONG        0x1
#define GRP_SYSTEM      0x2
#define GRP_MAC_CONF    0x3
#define GRP_DATA_PATH   0x5
#define GRP_NVM         0xC

#define CMD_ALIVE               0x01
#define CMD_ERROR               0x02
#define CMD_INIT_COMPLETE       0x04
#define CMD_INIT_EXTENDED_CFG   0x03    /* system group     */
#define CMD_PHY_CONTEXT         0x08
#define CMD_SCAN_CFG            0x0c
#define CMD_SCAN_REQ_UMAC       0x0d
#define CMD_SCAN_ABORT_UMAC     0x0e
#define CMD_SCAN_COMPLETE_UMAC  0x0f
#define CMD_TX                  0x1c
#define CMD_TXPATH_FLUSH        0x1e
#define CMD_POWER_TABLE         0x77
#define CMD_MAC_PM_POWER_TABLE  0xa9
#define CMD_TX_ANT_CONFIG       0x98
#define CMD_BT_CONFIG           0x9b
#define CMD_MISSED_BEACONS      0xa2
#define CMD_RX_MPDU             0xc1
#define CMD_MCC_UPDATE          0xc8
#define CMD_NVM_ACCESS_COMPLETE 0x00    /* NVM group        */
#define CMD_NVM_GET_INFO        0x02
#define CMD_SESSION_PROTECTION  0x05    /* MAC_CONF group   */
#define CMD_MAC_CONFIG          0x08
#define CMD_LINK_CONFIG         0x09
#define CMD_STA_CONFIG          0x0a
#define CMD_STA_REMOVE          0x0c
#define CMD_SESSION_PROT_NOTIF  0xfb
#define CMD_RLC_CONFIG          0x08    /* DATA_PATH group  */
#define CMD_SCD_QUEUE_CONFIG    0x17
#define CMD_TLC_MNG_CONFIG      0x0f
#define CMD_TLC_MNG_UPDATE      0xf7    /* notification     */

#define ACTION_ADD      1
#define ACTION_MODIFY   2
#define ACTION_REMOVE   3
#define FW_INVALID      0xFFFFFFFFu

#define MGMT_TID        15
#define STA_ID          0
#define MAC_ID          0
#define LINK_ID         0
#define PHY_ID          0

#define CMD_TIMEOUT_MS  2000

/* Channel flags in NVM_GET_INFO and MCC_UPDATE. */
#define CH_VALID        (1u << 0)
#define CH_ACTIVE       (1u << 3)       /* we may send (probe requests ...) */
#define CH_RADAR        (1u << 4)

/* TX: rates in the firmware's format, flags. */
#define RATE_ANT_A      (1u << 14)
#define RATE_ANT_B      (2u << 14)
#define RATE_OFDM       (1u << 8)
#define TX_FLAG_CMD_RATE    (1u << 0)
#define TX_FLAG_ENCRYPT_DIS (1u << 1)
#define TX_FLAG_HIGH_PRI    (1u << 2)

/*
 * Missed beacons (MISSED_BEACONS_NOTIFICATION): the firmware counts the
 * beacons missed in a row, and those missed since it last received
 * anything from the AP. As Linux (mvm, 6.12, for this "new TX API"
 * firmware): the connection is lost only after 19 in a row AND 4 with
 * nothing at all heard from the AP; 19 in a row while frames still come
 * is not a loss. Kovalen first left at 16 in a row (K170).
 */
#define MISSED_BEACONS_LOST         19
#define MISSED_BEACONS_SINCE_RX     4
#define MISSED_BEACONS_WARN         8

const uint8_t iwl_channels[] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92, 96,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165, 169, 173, 177, 181,
};
const unsigned iwl_channel_count = sizeof iwl_channels;

static struct iwl *dev_of(struct wifi_hw *hw)
{
    return hw->priv;
}

static bool is_cmd(const uint8_t *pkt, uint8_t group, uint8_t id)
{
    /* Legacy commands may come back in group 0 or 1. */
    if (pkt[4] != id)
        return false;
    if (group <= GRP_LONG)
        return pkt[5] <= GRP_LONG;
    return pkt[5] == group;
}

/* ---------------------------------------------------------- receiving -- */

static void rx_mpdu(struct iwl *d, const uint8_t *p, size_t n)
{
    static uint8_t frame[IWL_RX_BUFFER_SIZE];
    if (n < 48)
        return;
    size_t len = le16_get(p);
    uint8_t flags2 = p[3];
    uint32_t status = le32_get(p + 12);
    uint8_t ea = p[32], eb = p[33], channel = p[34];
    if (len > n - 48 || len < 10)
        return;
    if ((status & 3) != 3)              /* CRC_OK and OVERRUN_OK */
        return;
    const uint8_t *f = p + 48;
    size_t hdr = wlan_header_length(f);
    if ((flags2 & 0x20) && len > hdr + 2 && hdr <= len) {
        /* The firmware put 2 bytes after the header: take them out. */
        memcpy(frame, f, hdr);
        memcpy(frame + hdr, f + hdr + 2, len - hdr - 2);
        len -= 2;
        f = frame;
    }
    int energy = ea && eb ? (ea < eb ? ea : eb) : (ea ? ea : eb);
    int signal = energy ? -energy : -100;
    d->rx_frames++;
    power_activity(HWINFO_ACT_WIFI_RX, 1);
    wifi_hw_rx(&d->hw, f, len, signal, channel);
}

/* A TX response or flush answer for slots already given back (iwl.h,
 * iwl_txq_reclaim): counted, traced the first times, nothing else. */
static void stale_ack(struct iwl *d, const char *what, unsigned queue, unsigned ssn,
                      const struct iwl_txq *q)
{
    d->tx_stale_acks++;
    if (d->tx_stale_acks <= 20 || d->tx_stale_acks % 100 == 0)
        wifi_trace("iwl: a late %s for queue %u names slot %u, already given back "
                   "(in flight %u..%u); ignored", what, queue, ssn, q->read, q->write);
}

static void tx_response(struct iwl *d, const uint8_t *p, size_t n)
{
    if (n < 44)
        return;
    unsigned count = p[0];
    unsigned queue = le16_get(p + 36);
    uint32_t status = le16_get(p + 40) & 0xFF;
    if (status != 1 && status != 2) {
        d->tx_failed++;
        if (d->tx_failed < 20 || d->tx_failed % 100 == 0)
            wifi_trace("iwl: a frame was not delivered (status %02x, %u tries)", status, p[3]);
    }
    size_t at = 40 + 4 * (size_t)(count ? count : 1);
    if (at + 4 > n)
        return;
    unsigned ssn = le32_get(p + at) & 0xFFF;
    struct iwl_txq *q = d->dataq.used && d->dataq.id == queue ? &d->dataq
                      : d->mgmtq.used && d->mgmtq.id == queue ? &d->mgmtq : NULL;
    enum iwl_reclaim r = q != NULL ? iwl_txq_reclaim(q, ssn, timer_uptime_ms())
                                   : IWL_RECLAIM_DONE;
    if (r == IWL_RECLAIM_STALE) {
        stale_ack(d, "TX response", queue, ssn, q);
    } else if (r == IWL_RECLAIM_BAD) {
        char what[96];
        ksnprintf(what, sizeof what, "a TX response for queue %u names slot %u, outside the "
                  "frames in flight (%u..%u)", queue, ssn, q->read, q->write);
        iwl_trans_firmware_fault(d, what);
    }
}

/* What a MISSED_BEACONS_NOTIFICATION means (iwl.h). */
enum iwl_beacon_verdict iwl_missed_beacons_verdict(uint32_t in_row, uint32_t since_rx)
{
    if (in_row >= MISSED_BEACONS_LOST)
        return since_rx >= MISSED_BEACONS_SINCE_RX ? IWL_BEACONS_LOST : IWL_BEACONS_STILL_HEARD;
    if (since_rx > MISSED_BEACONS_WARN)
        return IWL_BEACONS_WARN;
    return IWL_BEACONS_FINE;
}

static void missed_beacons(struct iwl *d, uint32_t in_row, uint32_t since_rx)
{
    if (in_row > d->missed_beacons + 4 || in_row == 0)
        wifi_trace("iwl: missed beacons: %u in a row, %u since anything was heard", in_row,
                   since_rx);
    d->missed_beacons = in_row;
    if (!d->sta_added)
        return;
    switch (iwl_missed_beacons_verdict(in_row, since_rx)) {
    case IWL_BEACONS_LOST:
        wifi_log(KLOG_WARN, "iwl: %u beacons missed, nothing heard for %u: the network is out "
                 "of reach", in_row, since_rx);
        wifi_hw_lost(&d->hw);
        break;
    case IWL_BEACONS_STILL_HEARD:
        if (!d->beacon_warned)
            wifi_log(KLOG_WARN, "iwl: %u beacons missed but the AP's frames still come (%u "
                     "since the last): staying", in_row, since_rx);
        d->beacon_warned = true;
        break;
    case IWL_BEACONS_WARN:
        if (!d->beacon_warned)
            wifi_log(KLOG_WARN, "iwl: %u beacons missed in a row, %u since anything was heard",
                     in_row, since_rx);
        d->beacon_warned = true;
        break;
    case IWL_BEACONS_FINE:
        if (in_row == 0)
            d->beacon_warned = false;
        break;
    }
}

/* The firmware's rate scaling chose a new rate for our data frames
 * (TLC_MNG_UPDATE_NOTIF: station, flags, rate, A-MSDU size and TIDs).
 * Said in the log when it changes - what the owner checks on a real AP. */
static void tlc_update(struct iwl *d, const uint8_t *p, size_t n)
{
    if (n < 12 || !(le32_get(p + 4) & 1))           /* IWL_TLC_NOTIF_FLAG_RATE */
        return;
    uint32_t rate = le32_get(p + 8);
    static uint32_t last = 0xFFFFFFFFu;
    if (rate == last)
        return;
    last = rate;
    /* Version 3 of the notification and later carry rate format 2. */
    unsigned v = iwl_fw_notif_version(&d->fw, GRP_DATA_PATH, CMD_TLC_MNG_UPDATE, 0);
    unsigned r = v >= 3 ? iwl_rate_100kbps(rate) : 0;
    if (r != 0)
        wifi_trace("iwl: the firmware's rate scaling sends data at %u.%u Mb/s (0x%08x)",
                   r / 10, r % 10, rate);
    else
        wifi_trace("iwl: the firmware's rate scaling picked rate 0x%08x (notification v%u)",
                   rate, v);
}

static bool init_complete;

void iwl_rx_packet(struct iwl *d, const uint8_t *pkt, size_t length)
{
    const uint8_t *p = pkt + 8;
    size_t n = length - 8;
    if (is_cmd(pkt, GRP_LEGACY, CMD_RX_MPDU)) {
        rx_mpdu(d, p, n);
    } else if (is_cmd(pkt, GRP_LEGACY, CMD_TX)) {
        tx_response(d, p, n);
    } else if (is_cmd(pkt, GRP_LEGACY, CMD_INIT_COMPLETE) && pkt[5] == GRP_LEGACY) {
        init_complete = true;
    } else if (is_cmd(pkt, GRP_LONG, CMD_SCAN_COMPLETE_UMAC)) {
        uint8_t status = n >= 7 ? p[6] : 0;
        wifi_log(KLOG_INFO, "iwl: scan complete (status %u, %s)", status,
                 status == 1 ? "done" : status == 2 ? "aborted" : "?");
        if (d->scanning) {
            d->scanning = false;
            wifi_hw_scan_done(&d->hw, status == 2);
        }
    } else if (is_cmd(pkt, GRP_LONG, CMD_MISSED_BEACONS)) {
        if (n >= 12)
            missed_beacons(d, le32_get(p + 8), le32_get(p + 4));
    } else if (is_cmd(pkt, GRP_DATA_PATH, CMD_TLC_MNG_UPDATE)) {
        tlc_update(d, p, n);
    } else if (is_cmd(pkt, GRP_MAC_CONF, CMD_SESSION_PROT_NOTIF)) {
        if (n >= 16)
            wifi_trace("iwl: session protection %s (status %u)",
                       le32_get(p + 8) ? "started" : "ended", le32_get(p + 4));
    } else if (is_cmd(pkt, GRP_LEGACY, CMD_ERROR) && pkt[5] == GRP_LEGACY) {
        if (n >= 8)
            wifi_log(KLOG_WARN, "iwl: the firmware refused a command: error %08x, command %02x",
                     le32_get(p), p[4]);
    } else if (is_cmd(pkt, GRP_LEGACY, CMD_ALIVE) && pkt[5] == GRP_LEGACY) {
        /* handled by the transport */
    } else {
        static unsigned unknown;
        if (unknown++ < 40)
            wifi_trace("iwl: notification %02x.%02x (%zu bytes) ignored", pkt[5], pkt[4], n);
    }
}

/* -------------------------------------------------------- helpers -- */

static int cmd(struct iwl *d, uint8_t group, uint8_t id, uint8_t version, const void *data,
               size_t length, const char *what)
{
    int err = d->test && d->test_cmd != NULL ? d->test_cmd(d, group, id, data, length)
            : iwl_send_cmd(d, group, id, version, data, length, true, CMD_TIMEOUT_MS);
    if (err < 0)
        wifi_log(KLOG_FAIL, "iwl: %s failed (%d)", what, err);
    return err;
}

static void check_version(struct iwl *d, uint8_t group, uint8_t id, unsigned expected,
                          const char *what)
{
    unsigned v = iwl_fw_cmd_version(&d->fw, group, id, expected);
    if (v != expected)
        wifi_log(KLOG_WARN, "iwl: the firmware speaks %s version %u; Kovalen writes version %u",
                 what, v, expected);
}

static bool channel_is_24(unsigned ch)
{
    return ch <= 14;
}

/* ---------------------------------------------------------- start-up -- */

static int wait_init_complete(struct iwl *d, uint32_t timeout_ms)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    while (!init_complete) {
        iwl_rx_poll(d);
        if (init_complete)
            break;
        uint32_t inta = iwl_read32(d, CSR_INT);
        if (inta == 0xFFFFFFFFu || (inta & (CSR_INT_SW_ERR | CSR_INT_HW_ERR))) {
            iwl_write32(d, CSR_INT, inta);
            iwl_trans_dump_error(d);
            return -EIO;
        }
        if (timer_uptime_ms() >= deadline)
            return -ETIMEDOUT;
        thread_sleep_ms(2);
    }
    return 0;
}

static void read_mac(struct iwl *d)
{
    uint32_t regs[2][2] = {
        { iwl_read32(d, CSR_MAC_ADDR0_STRAP), iwl_read32(d, CSR_MAC_ADDR1_STRAP) },
        { iwl_read32(d, CSR_MAC_ADDR0_OTP), iwl_read32(d, CSR_MAC_ADDR1_OTP) },
    };
    for (int i = 0; i < 2; i++) {
        uint8_t m[6] = { (uint8_t)(regs[i][0] >> 24), (uint8_t)(regs[i][0] >> 16),
                         (uint8_t)(regs[i][0] >> 8), (uint8_t)regs[i][0],
                         (uint8_t)(regs[i][1] >> 8), (uint8_t)regs[i][1] };
        bool zero = !(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]);
        bool ones = (m[0] & m[1] & m[2] & m[3] & m[4] & m[5]) == 0xFF;
        if (!zero && !ones && !(m[0] & 1)) {
            memcpy(d->mac, m, 6);
            wifi_trace("iwl: MAC address from the %s registers", i == 0 ? "strap" : "OTP");
            return;
        }
    }
    /* No address fused in: make up a stable, locally administered one. */
    uint8_t m[6] = { 0x02, 0x4c, 0x4f, (uint8_t)(d->hw_rev >> 4), (uint8_t)d->rf_id,
                     (uint8_t)d->cnv_id };
    memcpy(d->mac, m, 6);
    wifi_log(KLOG_WARN, "iwl: no MAC address in the card; using a made-up one");
}

/* NVM_GET_INFO, answer version 4: general (8), MAC SKU (4), PHY SKU (8),
 * regulatory: lar_enabled, n_channels, le32 flags per channel. */
int iwl_parse_nvm(struct iwl *d, const uint8_t *p, size_t n)
{
    if (n < 28)
        return -EINVAL;
    uint32_t sku = le32_get(p + 8);
    d->band_2ghz = sku & 1;
    d->band_5ghz = (sku >> 1) & 1;
    uint32_t tx = le32_get(p + 12), rx = le32_get(p + 16);
    if (tx & 0xF)
        d->tx_ant &= tx;
    if (rx & 0xF)
        d->rx_ant &= rx;
    if (d->tx_ant == 0)
        d->tx_ant = 1;
    if (d->rx_ant == 0)
        d->rx_ant = 1;
    uint32_t lar = le32_get(p + 20);
    uint32_t count = le32_get(p + 24);
    if (count > (n - 28) / 4)
        count = (uint32_t)((n - 28) / 4);
    unsigned valid = 0;
    for (unsigned i = 0; i < iwl_channel_count && i < count; i++) {
        d->channel_flags[i] = le32_get(p + 28 + 4 * i);
        valid += d->channel_flags[i] & CH_VALID;
    }
    d->channel_count = iwl_channel_count;
    wifi_log(KLOG_INFO, "iwl: NVM v%u: bands %s%s%s, antennas TX %x RX %x, %u of %u channels "
             "usable, LAR %s", le16_get(p + 4), d->band_2ghz ? "2.4 GHz" : "",
             d->band_2ghz && d->band_5ghz ? " + " : "", d->band_5ghz ? "5 GHz" : "",
             d->tx_ant, d->rx_ant, valid, count, lar ? "on" : "off");
    return 0;
}

/* MCC_UPDATE answer: the regulatory domain the firmware chose and the
 * channel flags under it. Version 4 (the 11ax capability) or 3. */
void iwl_parse_mcc(struct iwl *d, const uint8_t *p, size_t n)
{
    bool v4 = iwl_fw_has_capa(&d->fw, IWL_CAPA_MCC_11AX);
    size_t head = v4 ? 20 : 16;
    if (n < head)
        return;
    uint32_t status = le32_get(p);
    uint16_t mcc = le16_get(p + 4);
    uint32_t count = le32_get(p + head - 4);
    d->country[0] = (char)(mcc >> 8);
    d->country[1] = (char)mcc;
    d->country[2] = '\0';
    if (d->country[0] < 'A' || d->country[0] > 'Z')
        strlcpy(d->country, "??", sizeof d->country);
    if (count > (n - head) / 4)
        count = (uint32_t)((n - head) / 4);
    unsigned valid = 0, active = 0;
    if (count >= 14) {
        for (unsigned i = 0; i < iwl_channel_count && i < count; i++) {
            d->channel_flags[i] = le32_get(p + head + 4 * i);
            valid += d->channel_flags[i] & CH_VALID;
            active += (d->channel_flags[i] & (CH_VALID | CH_ACTIVE)) == (CH_VALID | CH_ACTIVE);
        }
    }
    wifi_log(KLOG_INFO, "iwl: regulatory domain %s (status %u): %u channels, %u may send",
             d->country, status, valid, active);
}

static int add_mac_and_link(struct iwl *d);

int iwl_mvm_init(struct iwl *d, char *why, size_t why_size)
{
    uint8_t buf[64];
    init_complete = false;

    /* INIT_EXTENDED_CFG: "load your NVM" (bit 1). */
    memset(buf, 0, sizeof buf);
    le32_put(buf, 1u << 1);
    if (cmd(d, GRP_SYSTEM, CMD_INIT_EXTENDED_CFG, 0, buf, 4, "INIT_EXTENDED_CFG") < 0)
        goto fail;
    memset(buf, 0, 4);
    if (cmd(d, GRP_NVM, CMD_NVM_ACCESS_COMPLETE, 0, buf, 4, "NVM_ACCESS_COMPLETE") < 0)
        goto fail;
    if (wait_init_complete(d, 2000) < 0) {
        ksnprintf(why, why_size, "the firmware did not finish its calibration");
        wifi_log(KLOG_FAIL, "iwl: no INIT_COMPLETE");
        return -ETIMEDOUT;
    }
    wifi_log(KLOG_OK, "iwl: firmware initialised (calibration done)");

    d->tx_ant = (d->fw.phy_sku >> 16) & 0xF;   /* PHY_SKU: TX chains bits 16-19 */
    d->rx_ant = (d->fw.phy_sku >> 20) & 0xF;   /* RX chains bits 20-23 */
    if (d->tx_ant == 0)
        d->tx_ant = 0x3;
    if (d->rx_ant == 0)
        d->rx_ant = 0x3;
    memset(buf, 0, 4);
    if (cmd(d, GRP_NVM, CMD_NVM_GET_INFO, 0, buf, 4, "NVM_GET_INFO") < 0 ||
        iwl_parse_nvm(d, d->answer, d->answer_len) < 0) {
        ksnprintf(why, why_size, "could not read the card's NVM");
        return -EIO;
    }
    read_mac(d);
    wifi_log(KLOG_INFO, "iwl: MAC address %02x:%02x:%02x:%02x:%02x:%02x", d->mac[0], d->mac[1],
             d->mac[2], d->mac[3], d->mac[4], d->mac[5]);
    wifi_hw_set_mac(&d->hw, d->mac);

    le32_put(buf, d->tx_ant);
    if (cmd(d, GRP_LONG, CMD_TX_ANT_CONFIG, 0, buf, 4, "TX_ANT_CONFIGURATION") < 0)
        goto fail;
    le32_put(buf, 1);                           /* BT_COEX_NW */
    le32_put(buf + 4, (1u << 0) | (1u << 4));   /* MPLUT, high band retention */
    if (cmd(d, GRP_LONG, CMD_BT_CONFIG, 0, buf, 8, "BT_CONFIG") < 0)
        goto fail;
    memset(buf, 0, 4);                          /* CAM: no power saving */
    if (cmd(d, GRP_LONG, CMD_POWER_TABLE, 0, buf, 4, "DEVICE_POWER") < 0)
        goto fail;
    power_note_wifi_power_save(HWINFO_WIFI_PS_OFF);     /* the power kit shows it */

    /* The regulatory domain: ask the firmware what it uses ("ZZ" = world). */
    memset(buf, 0, 28);
    le16_put(buf, (uint16_t)('Z' << 8 | 'Z'));
    buf[2] = 0x10;                              /* MCC_SOURCE_GET_CURRENT */
    if (cmd(d, GRP_LONG, CMD_MCC_UPDATE, 0, buf, 28, "MCC_UPDATE") == 0)
        iwl_parse_mcc(d, d->answer, d->answer_len);
    else
        wifi_log(KLOG_WARN, "iwl: no regulatory answer; using the NVM's channel list");

    memset(buf, 0, 12);
    buf[2] = 0;                                 /* bcast_sta_id: unused (v5) */
    le32_put(buf + 4, d->tx_ant);
    le32_put(buf + 8, d->rx_ant);
    check_version(d, GRP_LONG, CMD_SCAN_CFG, 5, "SCAN_CFG");
    if (cmd(d, GRP_LONG, CMD_SCAN_CFG, 0, buf, 12, "SCAN_CFG") < 0)
        goto fail;

    check_version(d, GRP_MAC_CONF, CMD_MAC_CONFIG, 1, "MAC_CONFIG");
    check_version(d, GRP_MAC_CONF, CMD_LINK_CONFIG, 1, "LINK_CONFIG");
    check_version(d, GRP_MAC_CONF, CMD_STA_CONFIG, 1, "STA_CONFIG");
    check_version(d, GRP_LONG, CMD_SCAN_REQ_UMAC, 15, "SCAN_REQ_UMAC");
    check_version(d, GRP_LONG, CMD_PHY_CONTEXT, 4, "PHY_CONTEXT");
    check_version(d, GRP_DATA_PATH, CMD_SCD_QUEUE_CONFIG, 3, "SCD_QUEUE_CONFIG");
    if (!iwl_fw_has_capa(&d->fw, IWL_CAPA_MLD_API))
        wifi_log(KLOG_WARN, "iwl: this firmware lacks the MLD API Kovalen speaks");
    if (add_mac_and_link(d) < 0)
        goto fail;
    return 0;

fail:
    ksnprintf(why, why_size, "the firmware refused a start-up command (see `wifi log`)");
    return -EIO;
}

/* ----------------------------------------------------- MAC and link -- */

static int send_mac_config(struct iwl *d, uint32_t action, bool assoc, uint16_t aid)
{
    uint8_t c[52];
    memset(c, 0, sizeof c);
    le32_put(c + 0, MAC_ID);
    le32_put(c + 4, action);
    le32_put(c + 8, 5);                         /* BSS station */
    memcpy(c + 12, d->mac, 6);
    le32_put(c + 20, (1u << 2) | (1u << 3));    /* accept group frames, beacons */
    /* wifi_gen (8 bytes) zero: no HE - Kovalen speaks 802.11a/b/g only */
    le32_put(c + 32, 0);                        /* nic_not_ack_enabled */
    c[36] = assoc ? 1 : 0;                      /* client: is_assoc */
    le16_put(c + 40, aid);
    return cmd(d, GRP_MAC_CONF, CMD_MAC_CONFIG, 0, c, sizeof c, "MAC_CONFIG");
}

/*
 * LINK_CONFIG (version 1, 208 bytes). A pure builder, tested in
 * iwl_test.c. bss NULL: only the ids and the address (adding, removing,
 * or a step that changes nothing else). Each access class's entry names
 * the transmit FIFO it uses (fifos_mask): the firmware's EDCA FIFOs are
 * numbered BK 0, BE 1, VI 2, VO 3, the same order as the entries. Entry
 * 4 is for an access point's multicast queue and stays zero for a
 * station, as in Linux.
 */
size_t iwl_build_link_config(uint8_t *c, uint32_t action, uint32_t modify, bool active,
                             uint32_t phy_id, const uint8_t mac[6], const struct wifi_bss *bss)
{
    memset(c, 0, IWL_LINK_CONFIG_SIZE);
    le32_put(c + 0, action);
    le32_put(c + 4, LINK_ID);
    le32_put(c + 8, MAC_ID);
    le32_put(c + 12, phy_id);
    memcpy(c + 16, mac, 6);
    le32_put(c + 24, modify);
    le32_put(c + 28, active ? 1 : 0);
    if (bss != NULL && bss->channel != 0) {
        bool b24 = channel_is_24(bss->channel);
        le32_put(c + 36, b24 ? 0x3 : 0);        /* ACK rates: CCK 1, 2 */
        le32_put(c + 40, 0x15);                 /* OFDM 6, 12, 24 */
        le32_put(c + 44, (bss->capability & 0x20) ? 1 : 0);      /* short preamble */
        le32_put(c + 48, (bss->capability & 0x400) ? 1 : 0);     /* short slot */
        /* EDCA defaults per access class (BK, BE, VI, VO); qos_flags
         * (offset 56) stay 0: no WMM, no HT. */
        static const uint16_t cwmin[4] = { 15, 15, 7, 3 }, cwmax[4] = { 1023, 1023, 15, 7 };
        static const uint8_t aifs[4] = { 7, 3, 2, 2 };
        static const uint16_t txop[4] = { 0, 0, 94 * 32, 47 * 32 };
        for (int i = 0; i < 4; i++) {
            uint8_t *ac = c + 60 + 8 * i;
            le16_put(ac, cwmin[i]);
            le16_put(ac + 2, cwmax[i]);
            ac[4] = aifs[i];
            ac[5] = (uint8_t)(1u << i);         /* fifos_mask */
            le16_put(ac + 6, txop[i]);
        }
        uint32_t bi = bss->beacon_interval ? bss->beacon_interval : 100;
        le32_put(c + 136, bi);
        le32_put(c + 140, bi * (bss->dtim_period ? bss->dtim_period : 1));
        le32_put(c + 148, 1u << 0);             /* flags: BSS color disabled */
        le32_put(c + 152, 1u << 0);             /* flags_mask */
    }
    return IWL_LINK_CONFIG_SIZE;
}

/*
 * Joining changes the link in three LINK_CONFIG steps, the order Linux
 * uses (mld-mac80211.c, "send it first with phy context ID ... then
 * activate"). The firmware takes a link's PHY only while the link is
 * inactive: giving the PHY and "active" in one command made the AX201's
 * firmware assert (seen on the Legion: UMAC error 0x2010330F during
 * LINK_CONFIG).
 */
const struct iwl_link_step iwl_join_link_steps[IWL_JOIN_LINK_STEPS] = {
    { 0,                                                   false },  /* the PHY */
    { IWL_LINK_MODIFY_ACTIVE | IWL_LINK_MODIFY_RATES,      true  },  /* activate */
    { IWL_LINK_MODIFY_PROTECT | IWL_LINK_MODIFY_QOS |
      IWL_LINK_MODIFY_BEACON,                              true  },  /* the rest */
};

static int send_link_config(struct iwl *d, uint32_t action, uint32_t modify, bool active,
                            bool phy)
{
    uint8_t c[IWL_LINK_CONFIG_SIZE];
    iwl_build_link_config(c, action, modify, active, phy ? PHY_ID : FW_INVALID, d->mac,
                          action == ACTION_REMOVE ? NULL : &d->bss);
    return cmd(d, GRP_MAC_CONF, CMD_LINK_CONFIG, 0, c, sizeof c, "LINK_CONFIG");
}

static int add_mac_and_link(struct iwl *d)
{
    if (send_mac_config(d, ACTION_ADD, false, 0) < 0)
        return -EIO;
    d->mac_added = true;
    if (send_link_config(d, ACTION_ADD, 0, false, false) < 0)
        return -EIO;
    d->link_added = true;
    wifi_trace("iwl: interface added (MAC context %u, link %u)", MAC_ID, LINK_ID);
    return 0;
}

/* ------------------------------------------------------------ scanning -- */

/* Scan request v15 layout (1940 bytes). */
#define SC_GENERAL      8
#define SC_CHANNELS     44
#define SC_PERIODIC     584
#define SC_PROBE        596
#define SC_PREQ_BUF     (SC_PROBE + 20)
#define SC_DIRECT       (SC_PROBE + 536)
#define SC_SIZE         1940
#define SC_MAX_CHANNELS 67

/*
 * Build the scan request. `ssid` (may be empty) is asked for by name in
 * the probe requests; ssid == NULL means a passive scan (listen only).
 * `associated`: we are connected, so the firmware must come back to the
 * AP's channel between pieces of the scan - at most 120 TU away, then 30
 * TU at home, Linux's "wild" scan for a lightly loaded connection. With
 * zeros (an unassociated scan) it stays away for the whole scan, seconds
 * long, and misses every beacon meanwhile (K170).
 * Returns its length.
 */
size_t iwl_build_scan(uint8_t *c, const uint8_t mac[6], const uint32_t *channel_flags,
                      const uint8_t *ssid, size_t ssid_len, bool passive, bool associated,
                      unsigned *channels_out)
{
    memset(c, 0, SC_SIZE);
    le32_put(c + 0, 0);                         /* uid */
    le32_put(c + 4, 6);                         /* priority */
    uint8_t *g = c + SC_GENERAL;
    uint16_t flags = (1u << 1) | (1u << 7);     /* pass all, adaptive dwell */
    if (passive)
        flags |= 1u << 11;                      /* force passive */
    else if (ssid_len > 0)
        flags |= 1u << 6;                       /* all RX chains */
    le16_put(g + 0, flags);
    g[3] = MAC_ID;
    g[4] = g[5] = 10;                           /* active dwell, ms */
    g[6] = 2;                                   /* adaptive dwell: APs per 2.4 GHz channel */
    g[7] = 8;                                   /* ... 5 GHz */
    g[8] = 10;                                  /* ... social channels */
    le16_put(g + 10, ssid_len ? 100 : 300);     /* adaptive dwell budget */
    if (associated) {
        le32_put(g + 12, IWL_SCAN_MAX_OUT_TU);  /* max out of channel, LMAC 0 */
        le32_put(g + 20, IWL_SCAN_SUSPEND_TU);  /* suspend (at home), LMAC 0 */
    }
    le32_put(g + 28, 6);                        /* scan priority */
    g[32] = g[33] = 110;                        /* passive dwell, ms */

    uint8_t *cp = c + SC_CHANNELS;
    cp[0] = 1u << 5;                            /* channel order as given */
    cp[2] = 10;
    cp[3] = 2;
    unsigned count = 0;
    for (unsigned i = 0; i < iwl_channel_count && count < SC_MAX_CHANNELS; i++) {
        if (!(channel_flags[i] & CH_VALID))
            continue;
        uint8_t *cfg = cp + 4 + 8 * count;
        le32_put(cfg, ssid_len && !passive ? 1u : 0);   /* which SSIDs: bit 0 */
        cfg[4] = iwl_channels[i];
        cfg[5] = channel_is_24(iwl_channels[i]) ? 1 : 0;   /* band: 1 = 2.4, 0 = 5 */
        cfg[6] = 1;                             /* once */
        cfg[7] = 0;
        count++;
    }
    cp[1] = (uint8_t)count;

    uint8_t *per = c + SC_PERIODIC;
    le16_put(per, 0);
    per[2] = 1;                                 /* one iteration */

    /* The probe request template: header + empty SSID element, then the
     * rates for 2.4 GHz and for 5 GHz. The firmware adds the SSID asked for. */
    uint8_t *pr = c + SC_PROBE;
    uint8_t *b = c + SC_PREQ_BUF;
    size_t at = 0;
    b[at++] = WLAN_MGMT_PROBE_REQ;
    b[at++] = 0;
    at += 2;                                    /* duration */
    memset(b + at, 0xFF, 6);                    /* to everyone */
    at += 6;
    memcpy(b + at, mac, 6);
    at += 6;
    memset(b + at, 0xFF, 6);                    /* any BSSID */
    at += 6;
    at += 2;                                    /* sequence: the firmware's */
    b[at++] = WLAN_EID_SSID;
    b[at++] = 0;
    le16_put(pr + 0, 0);
    le16_put(pr + 2, (uint16_t)at);             /* mac header segment */
    static const uint8_t rates24[] = { WLAN_EID_RATES, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
                                       0x18, 0x24, WLAN_EID_EXT_RATES, 4, 0x30, 0x48, 0x60,
                                       0x6c };
    static const uint8_t rates5[] = { WLAN_EID_RATES, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48,
                                      0x60, 0x6c };
    le16_put(pr + 4, (uint16_t)at);
    le16_put(pr + 6, sizeof rates24);
    memcpy(b + at, rates24, sizeof rates24);
    at += sizeof rates24;
    le16_put(pr + 8, (uint16_t)at);
    le16_put(pr + 10, sizeof rates5);
    memcpy(b + at, rates5, sizeof rates5);
    at += sizeof rates5;
    le16_put(pr + 12, (uint16_t)at);            /* 6 GHz: none */
    le16_put(pr + 16, (uint16_t)at);            /* common data: none */

    if (ssid_len > 0 && !passive) {
        uint8_t *ds = c + SC_DIRECT;
        ds[0] = WLAN_EID_SSID;
        ds[1] = (uint8_t)(ssid_len > 32 ? 32 : ssid_len);
        memcpy(ds + 2, ssid, ds[1]);
    }
    if (channels_out != NULL)
        *channels_out = count;
    return SC_SIZE;
}

static int op_scan(struct wifi_hw *hw, const uint8_t *ssid, size_t ssid_len)
{
    static uint8_t c[SC_SIZE];
    struct iwl *d = dev_of(hw);
    if (d->dead || !d->alive)
        return -EIO;
    if (d->scanning)
        return -EBUSY;
    unsigned channels;
    size_t n = iwl_build_scan(c, d->mac, d->channel_flags, ssid, ssid_len, false,
                              d->sta_added && d->link_active, &channels);
    if (channels == 0) {
        wifi_log(KLOG_FAIL, "iwl: no channel may be used here; nothing to scan");
        return -ENODEV;
    }
    wifi_log(KLOG_INFO, "iwl: scanning %u channels (%s)", channels,
             ssid_len ? "asking for one network by name" : "active where allowed");
    d->scanning = true;
    int err = cmd(d, GRP_LONG, CMD_SCAN_REQ_UMAC, 0, c, n, "SCAN_REQ_UMAC");
    if (err < 0) {
        d->scanning = false;
        return err;
    }
    if (d->answer_len >= 4 && le32_get(d->answer) != 0)
        wifi_trace("iwl: scan request status %u", le32_get(d->answer));
    return 0;
}

static void op_scan_abort(struct wifi_hw *hw)
{
    struct iwl *d = dev_of(hw);
    if (!d->scanning || d->dead)
        return;
    uint8_t c[8] = { 0 };
    if (cmd(d, GRP_LONG, CMD_SCAN_ABORT_UMAC, 0, c, sizeof c, "SCAN_ABORT_UMAC") == 0) {
        uint64_t deadline = timer_uptime_ms() + 1000;
        while (d->scanning && timer_uptime_ms() < deadline) {
            iwl_rx_poll(d);
            thread_sleep_ms(2);
        }
    }
    if (d->scanning) {
        d->scanning = false;
        wifi_hw_scan_done(hw, true);
    }
}

/* ------------------------------------------- power saving and rates -- */

size_t iwl_build_device_power(uint8_t *c, bool ps)
{
    memset(c, 0, IWL_DEVICE_POWER_SIZE);
    le16_put(c, ps ? IWL_POWER_FLAGS_SAVE_ENA : 0);    /* DEVICE_POWER_FLAGS_POWER_SAVE_ENA */
    return IWL_DEVICE_POWER_SIZE;
}

/*
 * MAC_PM_POWER_TABLE. The keep-alive period is set whatever the mode
 * (the firmware sends its keep-alive frames by it even when awake): at
 * least three DTIM intervals and at least 25 s, as Linux. With `ps`:
 * power management on, SMPS allowed (Linux sets it; it matters only to
 * 802.11n, which Kovalen doesn't speak yet), awake 100 ms after the last
 * frame either way (Linux's default for a normal connection). No U-APSD
 * (Kovalen doesn't negotiate it with the AP), no low-power receive (that
 * needs the AP's beacon rate, not known here), no DTIM skipping (that is
 * for suspend).
 */
size_t iwl_build_mac_power(uint8_t *c, unsigned version, unsigned mac_id, bool ps,
                           const struct wifi_bss *bss)
{
    size_t size = version >= 3 ? IWL_MAC_POWER_SIZE_V3 : IWL_MAC_POWER_SIZE_V2;
    memset(c, 0, size);
    unsigned dtim = bss != NULL && bss->dtim_period ? bss->dtim_period : 1;
    unsigned bi = bss != NULL && bss->beacon_interval ? bss->beacon_interval : 100;
    /* 3 DTIM intervals in TU (1024 us), rounded up to seconds. */
    uint64_t keep_alive = ((uint64_t)3 * dtim * bi * 1024 + 999999) / 1000000;
    if (keep_alive < IWL_PS_KEEP_ALIVE_MIN_S)
        keep_alive = IWL_PS_KEEP_ALIVE_MIN_S;
    if (keep_alive > 0xFFFF)
        keep_alive = 0xFFFF;
    uint16_t flags = ps ? IWL_POWER_FLAGS_SAVE_ENA | IWL_POWER_FLAGS_PM_ENA |
                          IWL_POWER_FLAGS_SMPS_ENA : 0;
    le32_put(c + 0, mac_id);                    /* id_and_color: the MLD API's MAC id */
    le16_put(c + 4, flags);
    le16_put(c + 6, (uint16_t)keep_alive);
    if (ps) {
        le32_put(c + 8, IWL_PS_DATA_TIMEOUT_US);        /* after receiving */
        le32_put(c + 12, IWL_PS_DATA_TIMEOUT_US);       /* after sending   */
        if (size == IWL_MAC_POWER_SIZE_V2) {
            /* The U-APSD timeouts that version carries (unused here). */
            le32_put(c + 16, 50000);
            le32_put(c + 20, 50000);
        }
    }
    return size;
}

/* The AP's rates (500 kb/s units, bit 7 "basic") as the firmware's
 * legacy rate indices. */
uint16_t iwl_legacy_rates(const struct wifi_bss *bss)
{
    static const uint8_t rate_500k[12] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
    bool five_ghz = bss->channel > 14;
    uint16_t bits = 0;
    for (size_t i = 0; i < bss->rate_count && i < WIFI_RATES_MAX; i++)
        for (unsigned r = five_ghz ? 4 : 0; r < 12; r++)
            if ((bss->rates[i] & 0x7F) == rate_500k[r])
                bits |= (uint16_t)(1u << r);
    return bits;
}

/*
 * TLC_MNG_CONFIG for a legacy (non-HT) station on 20 MHz: no HT rates,
 * no A-MSDU (max_mpdu_len 0, as Linux sends when it offers none), no
 * TXOP limit. The layouts by version (Linux: mvm/rs-fw.c for 3 and 4,
 * mld/tlc.c for 6; read to learn them):
 *   0-2  sta_id, 3 reserved, width, mode, chains, amsdu, flags (16),
 *        non_ht_rates (16), ht_rates[2][2] (16 each), max_mpdu_len (16),
 *        sgi, reserved - 24 bytes; 3 adds max_tx_op (32) - 28
 *   4    sta_id, 3 reserved, width, mode, chains, sgi, flags, non_ht,
 *        ht_rates[2][3] (16 each), max_mpdu_len, max_tx_op (16) - 28
 *   6    sta_mask (32), phy_id (32), width, mode, chains, sgi, flags,
 *        non_ht, ht_rates[2][3] (32 each), max_mpdu_len, max_tx_op - 44
 * Mode 0 is "non-HT", width 0 is 20 MHz; chains: bit 0 A, bit 1 B.
 */
size_t iwl_build_tlc_config(uint8_t *c, unsigned version, unsigned sta_id, unsigned phy_id,
                            uint32_t tx_ant, uint16_t rates)
{
    memset(c, 0, IWL_TLC_SIZE_MAX);
    uint8_t chains = (uint8_t)(tx_ant & 0x3);
    switch (version) {
    case 0: case 1: case 2: case 3:
        c[0] = (uint8_t)sta_id;
        c[4] = 0;                               /* 20 MHz */
        c[5] = 0;                               /* non-HT */
        c[6] = chains;
        c[7] = 0;                               /* no A-MSDU */
        le16_put(c + 10, rates);
        return version == 3 ? 28 : 24;
    case 4:
        c[0] = (uint8_t)sta_id;
        c[6] = chains;
        le16_put(c + 10, rates);
        return 28;
    case 6:
        le32_put(c + 0, sta_id < 32 ? 1u << sta_id : 0);   /* station mask */
        le32_put(c + 4, phy_id);
        c[10] = chains;
        le16_put(c + 14, rates);
        return 44;
    default:
        return 0;
    }
}

unsigned iwl_rate_100kbps(uint32_t rate_n_flags)
{
    static const uint16_t cck[4] = { 10, 20, 55, 110 };
    static const uint16_t ofdm[8] = { 60, 90, 120, 180, 240, 360, 480, 540 };
    switch ((rate_n_flags >> 8) & 0x7) {        /* modulation type */
    case 0:
        return cck[rate_n_flags & 0x3];
    case 1:
        return ofdm[rate_n_flags & 0x7];
    default:
        return 0;                               /* HT and later: not legacy */
    }
}

/* After association: let the firmware choose the data rate. False (and
 * the fixed 12 Mb/s stays) when it can't: no rate scaling in this
 * firmware, a command version Kovalen has no layout for, no rate of the
 * AP's it knows, or the firmware refused. */
static bool start_rate_scaling(struct iwl *d)
{
    if (!iwl_fw_has_capa(&d->fw, IWL_CAPA_TLC_OFFLOAD)) {
        wifi_log(KLOG_INFO, "iwl: this firmware has no rate scaling: data at 12 Mb/s");
        return false;
    }
    uint16_t rates = iwl_legacy_rates(&d->bss);
    unsigned version = iwl_fw_cmd_version(&d->fw, GRP_DATA_PATH, CMD_TLC_MNG_CONFIG, 0);
    uint8_t c[IWL_TLC_SIZE_MAX];
    size_t size = iwl_build_tlc_config(c, version, STA_ID, PHY_ID, d->tx_ant, rates);
    if (size == 0 || rates == 0) {
        wifi_log(KLOG_WARN, "iwl: rate scaling not set up (%s): data at 12 Mb/s",
                 size == 0 ? "a TLC_MNG_CONFIG version Kovalen can't write" : "no known rates");
        return false;
    }
    if (cmd(d, GRP_DATA_PATH, CMD_TLC_MNG_CONFIG, 0, c, size, "TLC_MNG_CONFIG") < 0) {
        wifi_log(KLOG_WARN, "iwl: rate scaling refused: data at 12 Mb/s");
        return false;
    }
    wifi_log(KLOG_INFO, "iwl: the firmware chooses the data rate (rates 0x%03x, TLC v%u)",
             rates, version);
    return true;
}

/*
 * The station layer's power_save op (POWER SAVING at the top). On: the
 * device first, then our MAC; off: the MAC first, then the device - the
 * order Linux keeps (device power is set before any MAC's). A failure
 * part way puts back "awake" and is reported.
 */
static int send_power(struct iwl *d, bool on)
{
    uint8_t dev[IWL_DEVICE_POWER_SIZE], mac[IWL_MAC_POWER_SIZE_V2];
    iwl_build_device_power(dev, on);
    unsigned version = iwl_fw_cmd_version(&d->fw, GRP_LONG, CMD_MAC_PM_POWER_TABLE, 0);
    size_t mac_size = iwl_build_mac_power(mac, version, MAC_ID, on, &d->bss);
    if (on)
        return cmd(d, GRP_LONG, CMD_POWER_TABLE, 0, dev, sizeof dev, "DEVICE_POWER") < 0 ||
               cmd(d, GRP_LONG, CMD_MAC_PM_POWER_TABLE, 0, mac, mac_size,
                   "MAC_PM_POWER_TABLE") < 0 ? -EIO : 0;
    int a = cmd(d, GRP_LONG, CMD_MAC_PM_POWER_TABLE, 0, mac, mac_size, "MAC_PM_POWER_TABLE");
    int b = cmd(d, GRP_LONG, CMD_POWER_TABLE, 0, dev, sizeof dev, "DEVICE_POWER");
    return a < 0 || b < 0 ? -EIO : 0;
}

static int op_power_save(struct wifi_hw *hw, bool on)
{
    struct iwl *d = dev_of(hw);
    if (d->dead || !d->alive)
        return -EIO;
    if (on && !d->sta_added)
        return -ENOTCONN;
    int err = send_power(d, on);
    if (err < 0 && on && !d->dead)
        (void)send_power(d, false);             /* back to awake, both of them */
    d->ps_on = on && err == 0;
    power_note_wifi_power_save(d->ps_on ? HWINFO_WIFI_PS_ON : HWINFO_WIFI_PS_OFF);
    return err;
}

/* ---------------------------------------------------------- joining -- */

static int send_phy_context(struct iwl *d, uint32_t action, unsigned channel)
{
    uint8_t c[32];
    memset(c, 0, sizeof c);
    le32_put(c + 0, PHY_ID);
    le32_put(c + 4, action);
    le32_put(c + 8, channel);
    c[12] = channel_is_24(channel) ? 1 : 0;     /* band */
    c[13] = 0;                                  /* 20 MHz */
    c[14] = 0;
    le32_put(c + 16, 0);                        /* LMAC 0 (no CDB) */
    return cmd(d, GRP_LONG, CMD_PHY_CONTEXT, 0, c, sizeof c, "PHY_CONTEXT");
}

static int send_rlc(struct iwl *d)
{
    uint8_t c[32];
    memset(c, 0, sizeof c);
    le32_put(c + 0, PHY_ID);
    unsigned chains = (d->rx_ant & 1) + ((d->rx_ant >> 1) & 1);
    le32_put(c + 4, (d->rx_ant << 1) | (chains << 10) | (chains << 12));
    return cmd(d, GRP_DATA_PATH, CMD_RLC_CONFIG, 0, c, sizeof c, "RLC_CONFIG");
}

static int send_sta_config(struct iwl *d, uint16_t aid)
{
    uint8_t c[96];
    memset(c, 0, sizeof c);
    le32_put(c + 0, STA_ID);
    le32_put(c + 4, LINK_ID);
    memcpy(c + 8, d->bss.bssid, 6);             /* peer MLD address */
    memcpy(c + 16, d->bss.bssid, 6);            /* peer link address */
    le32_put(c + 24, 0);                        /* type: peer */
    le32_put(c + 28, aid);
    return cmd(d, GRP_MAC_CONF, CMD_STA_CONFIG, 0, c, sizeof c, "STA_CONFIG");
}

static int add_queue(struct iwl *d, struct iwl_txq *q, unsigned tid)
{
    if (iwl_txq_alloc(d, q, IWL_DATA_SLOTS, "a TX queue") < 0)
        return -ENOMEM;
    uint8_t c[36];
    memset(c, 0, sizeof c);
    le32_put(c + 0, 0);                         /* add */
    le32_put(c + 4, 1u << STA_ID);
    c[8] = (uint8_t)tid;
    le32_put(c + 12, 0);
    unsigned cb = 0;
    for (unsigned s = IWL_DATA_SLOTS; s > 1; s >>= 1)
        cb++;
    le32_put(c + 16, cb - 3);
    if (!iwl_dma_check(d, q->bc.phys, 640) ||
        !iwl_dma_check(d, q->tfds.phys, IWL_DATA_SLOTS * IWL_TFD_SIZE)) {
        iwl_txq_free(d, q);
        return -EFAULT;
    }
    le64_put(c + 20, q->bc.phys);
    le64_put(c + 28, q->tfds.phys);
    if (cmd(d, GRP_DATA_PATH, CMD_SCD_QUEUE_CONFIG, 0, c, sizeof c, "SCD_QUEUE_CONFIG") < 0 ||
        d->answer_len < 6) {
        iwl_txq_free(d, q);
        return -EIO;
    }
    q->id = le16_get(d->answer) & 0x1F;
    q->write = q->read = le16_get(d->answer + 4) & (IWL_TFD_QUEUE_MAX - 1);
    wifi_trace("iwl: TX queue %u (TID %u), write pointer %u", q->id, tid, q->write);
    return 0;
}

/*
 * LEAVING (K170). The firmware asserts (seen on the Legion: UMAC error
 * 0x201002FD, LMAC 0x71 "NMI_INTERRUPT_UMAC_FATAL" in Linux's names,
 * during SCD_QUEUE_CONFIG) when a station's TX queue is removed while
 * frames are still in it - and after a lost connection there are: the
 * deauthentication just queued, and data frames retried to an AP that no
 * longer answers. Linux (mvm/mld-sta.c, iwl_mvm_mld_rm_sta) never does
 * that: mac80211 first waits for the queues to drain, then the driver
 * sends TXPATH_FLUSH for every TID of the station, waits until the
 * queues are empty, removes them (SCD_QUEUE_CONFIG "remove"), and only
 * then the station (STA_REMOVE), then the MAC's association, the link
 * and the PHY. Kovalen now does the same, each wait bounded.
 */
#define LEAVE_DRAIN_MS  200     /* frames already queued (the deauth) may go */
#define LEAVE_FLUSH_MS  500     /* after TXPATH_FLUSH                        */
#define FLUSH_ALL_TIDS  0xFFFF


/* TXPATH_FLUSH version 2 (8 bytes): station, TID mask, reserved. */
size_t iwl_build_flush(uint8_t *c, unsigned sta_id, uint16_t tid_mask)
{
    memset(c, 0, IWL_FLUSH_SIZE);
    le32_put(c + 0, sta_id);
    le16_put(c + 4, tid_mask);
    return IWL_FLUSH_SIZE;
}

/* SCD_QUEUE_CONFIG version 3, "remove" (12 bytes): operation 1, the
 * station mask, the TID (the management queue's is 15, Linux's
 * IWL_MGMT_TID). */
size_t iwl_build_queue_remove(uint8_t *c, unsigned sta_id, unsigned tid)
{
    memset(c, 0, IWL_QUEUE_REMOVE_SIZE);
    le32_put(c + 0, 1);
    le32_put(c + 4, 1u << sta_id);
    le32_put(c + 8, tid);
    return IWL_QUEUE_REMOVE_SIZE;
}

static unsigned queued(const struct iwl_txq *q)
{
    return q->used ? (q->write - q->read) & (IWL_TFD_QUEUE_MAX - 1) : 0;
}

static void card_gone(struct iwl *d);

/* A crash or a card gone, seen while waiting on the firmware. */
static void check_errors(struct iwl *d)
{
    uint32_t inta = iwl_read32(d, CSR_INT);
    if (inta == 0xFFFFFFFFu)
        card_gone(d);
    else if (inta & (CSR_INT_SW_ERR | CSR_INT_HW_ERR))
        iwl_trans_fw_error(d, inta, "while emptying a queue");
}

/* Poll for TX responses until `q` is empty, the firmware died, or the
 * time is up. */
static bool txq_wait_empty(struct iwl *d, struct iwl_txq *q, uint32_t ms)
{
    uint64_t deadline = timer_uptime_ms() + ms;
    for (;;) {
        if (queued(q) == 0)
            return true;
        if (d->dead)
            return false;
        iwl_rx_poll(d);
        check_errors(d);
        if (queued(q) == 0)
            return true;
        if (d->dead || timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
}

/*
 * The flush's answer (TX_PATH_FLUSH_CMD_RSP version 1; the AX201's
 * firmware 77 lists it): le16 station, le16 count, then per queue le16
 * TID, queue, read pointer before and after the flush. The frames before
 * "after" are done with (the firmware need not send TX responses).
 */
static void flush_answer(struct iwl *d)
{
    const uint8_t *a = d->answer;
    if (d->answer_len < 4 || le16_get(a) != STA_ID)
        return;
    unsigned count = le16_get(a + 2);
    for (unsigned i = 0; i < count && i < 16 && 4 + 8 * (size_t)(i + 1) <= d->answer_len; i++) {
        const uint8_t *e = a + 4 + 8 * i;
        unsigned queue = le16_get(e + 2), after = le16_get(e + 6);
        struct iwl_txq *q = d->mgmtq.used && d->mgmtq.id == queue ? &d->mgmtq
                          : d->dataq.used && d->dataq.id == queue ? &d->dataq : NULL;
        wifi_trace("iwl: flushed queue %u (TID %u): read %u -> %u", queue, le16_get(e),
                   le16_get(e + 4), after);
        enum iwl_reclaim r = q != NULL ? iwl_txq_reclaim(q, after, timer_uptime_ms())
                                       : IWL_RECLAIM_DONE;
        if (r == IWL_RECLAIM_STALE) {
            stale_ack(d, "flush answer", queue, after, q);
        } else if (r == IWL_RECLAIM_BAD) {
            char what[96];
            ksnprintf(what, sizeof what, "a flush of queue %u names slot %u, outside the "
                      "frames in flight (%u..%u)", queue, after, q->read, q->write);
            iwl_trans_firmware_fault(d, what);
            return;
        }
    }
}

/*
 * Empty the station's TX queue before it is removed: let what is queued
 * go (bounded), then TXPATH_FLUSH and wait for the rest. True when it is
 * empty; false when the firmware died or the queue would not empty.
 */
static bool drain_station(struct iwl *d)
{
    struct iwl_txq *q = &d->mgmtq;
    if (queued(q) == 0)
        return true;
    if (txq_wait_empty(d, q, LEAVE_DRAIN_MS))
        return true;
    if (d->dead)
        return false;
    uint8_t c[IWL_FLUSH_SIZE];
    iwl_build_flush(c, STA_ID, FLUSH_ALL_TIDS);
    unsigned before = queued(q);
    if (cmd(d, GRP_LONG, CMD_TXPATH_FLUSH, 0, c, sizeof c, "TXPATH_FLUSH") < 0)
        return false;
    flush_answer(d);
    if (txq_wait_empty(d, q, LEAVE_FLUSH_MS)) {
        wifi_trace("iwl: %u frame(s) flushed before leaving", before);
        return true;
    }
    if (!d->dead)
        wifi_log(KLOG_WARN, "iwl: %u frame(s) still queued after TXPATH_FLUSH", queued(q));
    return false;
}

static void remove_queue(struct iwl *d, struct iwl_txq *q, unsigned tid)
{
    if (!q->used || d->dead) {
        /* The firmware stopped: its DMA engines were not told to let go of
         * this ring. It stays until the card is stopped (iwl_trans_stop
         * frees it, or keeps it if the card's DMA won't confirm stopping). */
        return;
    }
    uint8_t c[IWL_QUEUE_REMOVE_SIZE];
    iwl_build_queue_remove(c, STA_ID, tid);
    (void)cmd(d, GRP_DATA_PATH, CMD_SCD_QUEUE_CONFIG, 0, c, sizeof c, "SCD_QUEUE_CONFIG");
    if (d->dead)
        return;                         /* it died on the command: as above */
    iwl_txq_free(d, q);
}

static int session_protection(struct iwl *d, uint32_t action, uint32_t duration_tu)
{
    uint8_t c[24];
    memset(c, 0, sizeof c);
    le32_put(c + 0, MAC_ID);
    le32_put(c + 4, action);
    le32_put(c + 8, 0);                         /* "association" */
    le32_put(c + 12, duration_tu);
    le32_put(c + 16, 1);
    return cmd(d, GRP_MAC_CONF, CMD_SESSION_PROTECTION, 0, c, sizeof c, "SESSION_PROTECTION");
}

static void op_leave(struct wifi_hw *hw);

static int op_join(struct wifi_hw *hw, const struct wifi_bss *bss)
{
    struct iwl *d = dev_of(hw);
    if (d->dead || !d->alive)
        return -EIO;
    if (d->phy_added || d->sta_added)
        op_leave(hw);
    d->bss = *bss;
    d->missed_beacons = 0;
    wifi_log(KLOG_INFO, "iwl: joining %02x:%02x:%02x:%02x:%02x:%02x on channel %u",
             bss->bssid[0], bss->bssid[1], bss->bssid[2], bss->bssid[3], bss->bssid[4],
             bss->bssid[5], bss->channel);
    if (send_phy_context(d, ACTION_ADD, bss->channel) < 0)
        goto fail;
    d->phy_added = true;
    d->phy_channel = bss->channel;
    (void)send_rlc(d);
    for (int i = 0; i < IWL_JOIN_LINK_STEPS; i++) {
        const struct iwl_link_step *step = &iwl_join_link_steps[i];
        if (send_link_config(d, ACTION_MODIFY, step->modify, step->active, true) < 0)
            goto fail;
        if (step->active)
            d->link_active = true;
    }
    if (send_sta_config(d, 0) < 0)
        goto fail;
    d->sta_added = true;
    if (add_queue(d, &d->mgmtq, MGMT_TID) < 0)
        goto fail;
    (void)session_protection(d, ACTION_ADD, 1000);
    return 0;
fail:
    op_leave(hw);
    return -EIO;
}

static int op_associated(struct wifi_hw *hw, const struct wifi_bss *bss, uint16_t aid)
{
    struct iwl *d = dev_of(hw);
    if (d->dead || !d->sta_added)
        return -EIO;
    d->bss = *bss;
    if (send_sta_config(d, aid) < 0 || send_mac_config(d, ACTION_MODIFY, true, aid) < 0 ||
        send_link_config(d, ACTION_MODIFY, IWL_LINK_MODIFY_BEACON, true, true) < 0)
        return -EIO;
    (void)session_protection(d, ACTION_REMOVE, 0);
    d->tlc = start_rate_scaling(d);
    wifi_log(KLOG_OK, "iwl: associated (AID %u)", aid);
    return 0;
}

static void op_leave(struct wifi_hw *hw)
{
    struct iwl *d = dev_of(hw);
    if (!d->alive)
        return;
    d->tlc = false;                             /* the next station is set up anew */
    if (d->ps_on && !d->dead)
        (void)op_power_save(hw, false);         /* (the station layer does it first) */
    if (!d->dead && (d->sta_added || d->phy_added))
        (void)session_protection(d, ACTION_REMOVE, 0);
    /* The queue empty first (LEAVING above). If it won't empty, the
     * firmware is not asked to remove it or the station - the command it
     * died on: it is restarted instead (on the next poll), which forgets
     * both, and the station layer reconnects as after any restart. */
    if (d->sta_added && !d->dead && !drain_station(d) && !d->dead) {
        wifi_log(KLOG_WARN, "iwl: the TX queue would not empty; restarting the firmware "
                 "rather than removing it");
        d->dead = true;
        d->fw_error = true;
    }
    remove_queue(d, &d->mgmtq, MGMT_TID);
    if (d->sta_added && !d->dead) {
        uint8_t c[4];
        le32_put(c, STA_ID);
        (void)cmd(d, GRP_MAC_CONF, CMD_STA_REMOVE, 0, c, 4, "STA_REMOVE");
    }
    d->sta_added = false;
    if (d->mac_added && !d->dead)
        (void)send_mac_config(d, ACTION_MODIFY, false, 0);
    /* Deactivate with the PHY still named, as Linux does: the firmware
     * takes PHY changes only on an inactive link. */
    if (d->link_active && !d->dead)
        (void)send_link_config(d, ACTION_MODIFY, IWL_LINK_MODIFY_ACTIVE, false, true);
    d->link_active = false;
    if (d->phy_added && !d->dead)
        (void)send_phy_context(d, ACTION_REMOVE, d->phy_channel);
    d->phy_added = false;
    d->beacon_warned = false;
    memset(&d->bss, 0, sizeof d->bss);
}

/* ------------------------------------------------------------ frames -- */

/* An EAPOL frame: after the 802.11 header (24 bytes, 26 with QoS - what
 * a WPA2 handshake on a QoS network sends - 30/32 with four addresses),
 * the LLC/SNAP header AA AA 03 00 00 00 and the type 88 8E. */
bool iwl_frame_is_eapol(const uint8_t *frame, size_t length)
{
    if (length < WLAN_HDR_LEN)
        return false;
    size_t hdr = wlan_header_length(frame);
    static const uint8_t snap[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8E };
    return length >= hdr + sizeof snap && memcmp(frame + hdr, snap, sizeof snap) == 0;
}

/*
 * The rate and flags of one frame's TX command. Management at the lowest
 * rate (1 Mb/s on 2.4 GHz, 6 on 5 GHz); data at the rate the firmware's
 * rate scaling picks (`tlc`: no rate in the command), or at 12 Mb/s OFDM
 * without it - slow, but every AP takes it. EAPOL - the key handshake -
 * always at the fixed rate, high priority: it must get through even
 * where the chosen rate fails. Without TX_FLAG_CMD_RATE the firmware
 * takes no rate from the command: 0 there, as Linux sends.
 */
void iwl_tx_rate(const uint8_t *frame, size_t length, bool b24, uint32_t tx_ant, bool tlc,
                 uint32_t *rate_n_flags, uint32_t *tx_flags)
{
    bool data = (frame[0] & WLAN_FC_TYPE_MASK) == WLAN_FC_TYPE_DATA;
    bool eapol = data && iwl_frame_is_eapol(frame, length);
    uint32_t ant = (tx_ant & 2) ? RATE_ANT_B : RATE_ANT_A;
    uint32_t rate = data ? (RATE_OFDM | 2) : b24 ? 0 : RATE_OFDM;
    uint32_t flags = TX_FLAG_CMD_RATE | TX_FLAG_ENCRYPT_DIS;
    if (eapol)
        flags |= TX_FLAG_HIGH_PRI;
    else if (data && tlc)
        flags &= ~TX_FLAG_CMD_RATE;
    *rate_n_flags = (flags & TX_FLAG_CMD_RATE) ? rate | ant : 0;
    *tx_flags = flags;
}

static int op_tx(struct wifi_hw *hw, const uint8_t *frame, size_t length)
{
    struct iwl *d = dev_of(hw);
    if (d->dead)
        return -EIO;
    if (!d->mgmtq.used)
        return -ENETDOWN;
    if (length < WLAN_HDR_LEN)
        return -EINVAL;
    uint32_t rate_n_flags, flags;
    iwl_tx_rate(frame, length, channel_is_24(d->phy_channel), d->tx_ant, d->tlc,
                &rate_n_flags, &flags);
    int err = iwl_tx_frame(d, &d->mgmtq, frame, length, rate_n_flags, flags);
    if (err == -EAGAIN) {
        iwl_rx_poll(d);                         /* reclaim and try once more */
        err = iwl_tx_frame(d, &d->mgmtq, frame, length, rate_n_flags, flags);
    }
    if (err == 0)
        power_activity(HWINFO_ACT_WIFI_TX, 1);
    return err;
}

/* The card fell off the bus: no restart can help. */
static void card_gone(struct iwl *d)
{
    d->dead = true;
    wifi_log(KLOG_FAIL, "iwl: the card no longer answers");
    wifi_hw_status(&d->hw, true, false,
                   "The Wi-Fi card no longer answers; switch Wi-Fi off and on to try again");
    if (d->scanning) {
        d->scanning = false;
        wifi_hw_scan_done(&d->hw, true);
    }
    wifi_hw_lost(&d->hw);
}

/*
 * One look at the card, on the wifi thread: after an interrupt's kick or
 * the timed poll. The causes are read and acknowledged FIRST, then the RX
 * queue is emptied, then the interrupt mask is armed again (iwl_trans.c,
 * INTERRUPTS) - a frame that lands while the queue is read raises its
 * cause anew instead of being acknowledged unseen.
 */
static void op_poll(struct wifi_hw *hw)
{
    struct iwl *d = dev_of(hw);
    if (__atomic_load_n(&d->iommu_stop, __ATOMIC_ACQUIRE) != 0) {
        /* The IOMMU stopped the card's DMA (K1050): given up for this
         * boot - no firmware restart (it could not reach its memory). */
        if (!d->iommu_stop_seen) {
            d->iommu_stop_seen = true;
            d->fw_error = false;
            d->dead = true;
            wifi_log(KLOG_FAIL, "iwl: the card's DMA was stopped by the IOMMU; Wi-Fi is off "
                     "for this boot");
            wifi_hw_status(&d->hw, true, false,
                           "The Wi-Fi card was stopped by the IOMMU (DMA isolation) for this "
                           "boot; restart the computer to use it again");
            if (d->scanning) {
                d->scanning = false;
                wifi_hw_scan_done(&d->hw, true);
            }
            wifi_hw_lost(&d->hw);
        }
        return;
    }
    if (d->fw_error) {
        /* Here, on the wifi thread between two rounds of its loop, with
         * no command waiting and no lock held - not inside the command
         * that saw the error. */
        (void)iwl_restart_device(d);
        return;
    }
    if (!d->alive || d->dead)
        return;
    uint32_t inta = iwl_irq_ack(d);
    if (inta == 0xFFFFFFFFu) {
        card_gone(d);
        return;
    }
    if (inta & (CSR_INT_SW_ERR | CSR_INT_HW_ERR)) {
        /* The firmware crashed: restarted on the next poll. */
        iwl_trans_fw_error(d, inta, "while running");
        return;
    }
    /* Work done in this round, for the storm guard (iwl_irq_rearm). */
    bool worked = (inta & (CSR_INT_ALIVE | CSR_INT_RF_KILL)) != 0;
    if (inta & CSR_INT_RF_KILL) {
        /* K1194: the station stops the device while it is off (as Linux's
         * iwl_mvm_set_hw_rfkill_state has mac80211 stop it) and asks
         * op_radio_switch_off until it is on again. Meanwhile no command
         * goes to the firmware (iwl_send_cmd). */
        bool off = !(iwl_read32(d, CSR_GP_CNTRL) & GP_CNTRL_HW_RF_KILL_SW);
        wifi_log(KLOG_WARN, "iwl: radio switch: %s", off ? "off" : "on");
        d->rfkill = off;
        wifi_hw_radio_switch(&d->hw, off);
    }
    if (iwl_rx_poll(d) != 0)
        worked = true;
    /* A firmware that stopped serving a TX queue without crashing would
     * leave op_tx at -EAGAIN for ever: restarted on the next poll. */
    uint64_t now = timer_uptime_ms();
    if (iwl_tx_watchdog(d, now))
        return;
    iwl_irq_rearm(d, worked, now);
}

/* --------------------------------------------------------- start / stop -- */

static int op_start(struct wifi_hw *hw)
{
    /* Switched on by hand: a fresh allowance of firmware restarts. */
    struct iwl *d = dev_of(hw);
    iwl_restart_log_clear(&d->restarts);
    return iwl_start_device(d);
}

/* K1194: the radio switch, read while the device is stopped. Linux reads
 * the same bit after stopping the card (iwl_pcie_check_hw_rf_kill at the
 * end of _iwl_trans_pcie_stop_device): it is the switch's line, not the
 * firmware's. A card gone from the bus reads all ones - "on": the start
 * that follows then fails and says why. */
static bool op_radio_switch_off(struct wifi_hw *hw)
{
    struct iwl *d = dev_of(hw);
    return !(iwl_read32(d, CSR_GP_CNTRL) & GP_CNTRL_HW_RF_KILL_SW);
}

static void op_stop(struct wifi_hw *hw)
{
    struct iwl *d = dev_of(hw);
    if (d->scanning)
        op_scan_abort(hw);
    op_leave(hw);
    (void)iwl_stop_device(d);
}

const struct wifi_hw_ops iwl_wifi_ops = {
    .start = op_start,
    .stop = op_stop,
    .scan = op_scan,
    .scan_abort = op_scan_abort,
    .join = op_join,
    .associated = op_associated,
    .leave = op_leave,
    .tx = op_tx,
    .poll = op_poll,
    .power_save = op_power_save,
    .radio_switch_off = op_radio_switch_off,
};
