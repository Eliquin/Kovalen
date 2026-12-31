/*
 * iwl_test.c - the Intel Wi-Fi driver, tested without the card (QEMU
 * can't emulate one):
 *   - the firmware file parser on the real linux-firmware files when they
 *     are on the boot medium (skipped, and said so, when they aren't),
 *     and on made-up and damaged files always;
 *   - the firmware name chosen from the card's ids;
 *   - the pieces of the transport: TFDs, byte counts, walking an RX
 *     buffer, the scan request;
 *   - the start-up on registers that are plain RAM: it must fail within
 *     its time limits and give back every page of DMA memory.
 */
#include "mm/leakcheck.h"
#include "test/ktest.h"
#include "drivers/net/iwl/iwl.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "proc/programs.h"
#include "net/wifi/ieee80211.h"
#include "net/wifi/wifi_log.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"


/* ------------------------------------------------- the real firmware -- */

static void check_real(struct ktest_context *ktest_ctx, const char *name, bool *ran)
{
    const void *data;
    size_t size;
    if (!boot_file_find("firmware", name, &data, &size)) {
        klog_info("  (%s is not on the boot medium: skipped)", name);
        return;
    }
    *ran = true;
    struct iwl_fw fw;
    char why[96];
    KCHECK_EQ(iwl_fw_parse(data, size, &fw, why, sizeof why), 0);
    KCHECK_EQ(fw.version, 77);
    KCHECK_EQ(fw.lmac_count, 14);
    KCHECK_EQ(fw.umac_count, 15);
    KCHECK_EQ(fw.paging_count, 20);
    KCHECK_EQ(fw.num_cpus, 2);
    KCHECK_EQ((fw.phy_sku >> 16) & 0xF, 0x3);      /* TX antennas A+B */
    KCHECK_EQ((fw.phy_sku >> 20) & 0xF, 0x3);      /* RX antennas A+B */
    KCHECK(strncmp(fw.human, "release/", 8) == 0);
    KCHECK(iwl_fw_has_capa(&fw, IWL_CAPA_MLD_API));
    KCHECK(iwl_fw_has_capa(&fw, IWL_CAPA_UMAC_SCAN));
    KCHECK(iwl_fw_has_capa(&fw, IWL_CAPA_MCC_11AX));
    KCHECK(fw.cmd_version_count > 50);
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x1, 0x0d, 0), 15);      /* SCAN_REQ_UMAC */
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x1, 0x0c, 0), 5);       /* SCAN_CFG */
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x1, 0x08, 0), 4);       /* PHY_CONTEXT */
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x5, 0x17, 0), 3);       /* SCD_QUEUE_CONFIG */
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x5, 0x08, 0), 2);       /* RLC_CONFIG */
    KCHECK_EQ(iwl_fw_notif_version(&fw, 0x0, 0xc1, 0), 4);     /* RX_MPDU */
    KCHECK_EQ(iwl_fw_notif_version(&fw, 0xc, 0x02, 0), 4);     /* NVM_GET_INFO */
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x3, 0x08, 0), 1);       /* MAC_CONFIG */
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0x3, 0x09, 7), 7);       /* not listed: fallback */
    size_t total = 0;
    for (unsigned i = 0; i < fw.lmac_count; i++) {
        KCHECK(fw.lmac[i].size > 0 && fw.lmac[i].size <= 0x40000);
        KCHECK(fw.lmac[i].data > (const uint8_t *)data);
        KCHECK(fw.lmac[i].data + fw.lmac[i].size <= (const uint8_t *)data + size);
        total += fw.lmac[i].size;
    }
    for (unsigned i = 0; i < fw.umac_count; i++)
        total += fw.umac[i].size;
    for (unsigned i = 0; i < fw.paging_count; i++)
        total += fw.paging[i].size;
    KCHECK_EQ(total, fw.image_bytes);
    KCHECK(total > 1000000 && total < size);
}

/* Free pages, made comparable (mm/leakcheck.h): the heap's cached empty
 * slabs, kernel page tables and its block register don't count as lost.
 * A raw free-page count is one page off whenever a cache happens to keep
 * a slab - first seen when struct iwl grew into a size class of its own. */
static uint64_t comparable_pages_now(const struct mem_snapshot *before)
{
    struct mem_snapshot now;
    mem_settle_like(before, 2000, &now);
    return now.comparable_pages;
}

KTEST(iwl_firmware_files_parse)
{
    bool ran = false;
    static const char *const names[] = { "iwlwifi-QuZ-a0-hr-b0-77.ucode",
                                         "iwlwifi-Qu-b0-hr-b0-77.ucode",
                                         "iwlwifi-Qu-c0-hr-b0-77.ucode" };
    for (size_t i = 0; i < 3; i++) {
        check_real(ktest_ctx, names[i], &ran);
        if (ktest_ctx->failed)
            return;
    }
    if (!ran)
        klog_info("  (no Intel firmware on the boot medium: tools/fetch_firmware.sh)");
}

/* ----------------------------------------------- made-up firmware files -- */

static size_t put_tlv(uint8_t *f, size_t at, uint32_t type, const void *value, uint32_t length)
{
    le32_put(f + at, type);
    le32_put(f + at + 4, length);
    memcpy(f + at + 8, value, length);
    size_t n = 8 + ((length + 3) & ~3u);
    memset(f + at + 8 + length, 0, n - 8 - length);
    return at + n;
}

static size_t put_section(uint8_t *f, size_t at, uint32_t address, size_t bytes, uint8_t fill)
{
    uint8_t v[4 + 64];
    le32_put(v, address);
    memset(v + 4, fill, sizeof v - 4);
    return put_tlv(f, at, IWL_TLV_SEC_RT, v, (uint32_t)(4 + bytes));
}

/* A small but complete firmware file: 2 LMAC, 1 UMAC, 1 paging section,
 * capabilities, command versions. */
static size_t make_firmware(uint8_t *f)
{
    memset(f, 0, IWL_FW_HEADER_SIZE);
    le32_put(f + 4, IWL_FW_MAGIC);
    memcpy(f + 8, "test/firmware", 13);
    le32_put(f + 72, 77);
    size_t at = IWL_FW_HEADER_SIZE;
    uint8_t v[16];
    le32_put(v, 0x00330018);
    at = put_tlv(f, at, IWL_TLV_PHY_SKU, v, 4);
    le32_put(v, 3);
    le32_put(v + 4, (1u << (IWL_CAPA_MLD_API - 96)));
    at = put_tlv(f, at, IWL_TLV_CAPABILITIES, v, 8);
    uint8_t versions[8] = { 0x0d, 0x01, 15, 0, 0xc1, 0x00, 99, 4 };
    at = put_tlv(f, at, IWL_TLV_CMD_VERSIONS, versions, 8);
    at = put_section(f, at, 0x00404000, 64, 0x11);
    at = put_section(f, at, 0x00800000, 33, 0x22);    /* odd length: padded */
    le32_put(v, IWL_SEC_SEPARATOR_CPU);
    at = put_tlv(f, at, IWL_TLV_SEC_RT, v, 4);
    at = put_section(f, at, 0x00C00000, 64, 0x33);
    le32_put(v, IWL_SEC_SEPARATOR_PAGING);
    at = put_tlv(f, at, IWL_TLV_SEC_RT, v, 4);
    at = put_section(f, at, 0x01000000, 16, 0x44);
    le32_put(v, 0x12345678);
    at = put_tlv(f, at, 0x1000005, v, 3);             /* unknown: skipped */
    return at;
}

KTEST(iwl_firmware_parser_checks_every_length)
{
    static uint8_t f[1024];
    size_t n = make_firmware(f);
    struct iwl_fw fw;
    char why[96];
    KCHECK_EQ(iwl_fw_parse(f, n, &fw, why, sizeof why), 0);
    KCHECK_STR_EQ(fw.human, "test/firmware");
    KCHECK_EQ(fw.lmac_count, 2);
    KCHECK_EQ(fw.umac_count, 1);
    KCHECK_EQ(fw.paging_count, 1);
    KCHECK_EQ(fw.lmac[1].size, 33);
    KCHECK_EQ(fw.lmac[1].address, 0x00800000);
    KCHECK_EQ(fw.lmac[1].data[32], 0x22);
    KCHECK_EQ(fw.umac[0].data[0], 0x33);
    KCHECK_EQ(fw.paging[0].size, 16);
    KCHECK_EQ(fw.image_bytes, 64 + 33 + 64 + 16);
    KCHECK(iwl_fw_has_capa(&fw, IWL_CAPA_MLD_API));
    KCHECK(!iwl_fw_has_capa(&fw, IWL_CAPA_LAR_SUPPORT));
    KCHECK(!iwl_fw_has_capa(&fw, 1000));
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 1, 0x0d, 0), 15);
    KCHECK_EQ(iwl_fw_cmd_version(&fw, 0, 0xc1, 3), 3);         /* 99 = unknown */
    KCHECK_EQ(iwl_fw_notif_version(&fw, 0, 0xc1, 0), 4);

    /* Every shorter file: refused or parsed, never read past the end
     * (the sections must lie inside what was given). */
    for (size_t cut = 0; cut < n; cut++) {
        int r = iwl_fw_parse(f, cut, &fw, why, sizeof why);
        if (r == 0) {
            for (unsigned i = 0; i < fw.lmac_count; i++)
                KCHECK(fw.lmac[i].data + fw.lmac[i].size <= f + cut);
        } else {
            KCHECK(why[0] != '\0');
        }
    }
    KCHECK(iwl_fw_parse(f, IWL_FW_HEADER_SIZE + 4, &fw, why, sizeof why) < 0);

    /* Damaged: wrong magic, a length running off the end, no UMAC. */
    f[4] ^= 1;
    KCHECK(iwl_fw_parse(f, n, &fw, why, sizeof why) < 0);
    KCHECK(strstr(why, "magic") != NULL);
    f[4] ^= 1;
    le32_put(f + IWL_FW_HEADER_SIZE + 4, 0xFFFFFFF0u);
    KCHECK(iwl_fw_parse(f, n, &fw, why, sizeof why) < 0);
    KCHECK(strstr(why, "past the end") != NULL);
    KCHECK(iwl_fw_parse(NULL, 0, &fw, why, sizeof why) < 0);

    /* Random damage: whatever happens, nothing outside the buffer. */
    uint32_t seed = 12345;
    for (int round = 0; round < 300; round++) {
        n = make_firmware(f);
        for (int k = 0; k < 4; k++) {
            seed = seed * 1103515245u + 12345u;
            f[(seed >> 8) % n] = (uint8_t)(seed >> 20);
        }
        if (iwl_fw_parse(f, n, &fw, why, sizeof why) == 0) {
            for (unsigned i = 0; i < fw.umac_count; i++)
                KCHECK(fw.umac[i].data >= f && fw.umac[i].data + fw.umac[i].size <= f + n);
            for (unsigned i = 0; i < fw.paging_count; i++)
                KCHECK(fw.paging[i].data >= f &&
                       fw.paging[i].data + fw.paging[i].size <= f + n);
        }
    }
}

KTEST(iwl_firmware_name_comes_from_the_card)
{
    char name[64];
    KCHECK(iwl_fw_name_prefix(0x00000354, 0x0010A100, name, sizeof name));     /* QuZ + HR2 */
    KCHECK_STR_EQ(name, "iwlwifi-QuZ-a0-hr-b0");
    KCHECK(iwl_fw_name_prefix(0x00000351, 0x0010A100, name, sizeof name));     /* QuZ B-step */
    KCHECK_STR_EQ(name, "iwlwifi-QuZ-a0-hr-b0");
    KCHECK(iwl_fw_name_prefix(0x00000331, 0x0010A000, name, sizeof name));     /* Qu B0 */
    KCHECK_STR_EQ(name, "iwlwifi-Qu-b0-hr-b0");
    KCHECK(iwl_fw_name_prefix(0x00000332, 0x0010C100, name, sizeof name));     /* Qu C0 + HR1 */
    KCHECK_STR_EQ(name, "iwlwifi-Qu-c0-hr-b0");
    KCHECK(iwl_fw_name_prefix(0x00000332, 0x00105100, name, sizeof name));     /* Qu C0 + JF */
    KCHECK_STR_EQ(name, "iwlwifi-Qu-c0-jf-b0");
    KCHECK(iwl_fw_name_prefix(0x00000354, 0x1010A100, name, sizeof name));     /* CDB */
    KCHECK_STR_EQ(name, "iwlwifi-QuZ-a0-hr4-b0");
    KCHECK(!iwl_fw_name_prefix(0x00000420, 0x0010A100, name, sizeof name));    /* AX210 */
    KCHECK(strstr(name, "MAC type") != NULL);
    KCHECK(!iwl_fw_name_prefix(0x00000354, 0, name, sizeof name));              /* blank OTP */
    KCHECK(strstr(name, "radio") != NULL);
    KCHECK_STR_EQ(iwl_mac_type_name(0x354), "QuZ");
    KCHECK(strncmp(iwl_rf_type_name(0x0010A100), "HR2", 3) == 0);
}

/* ------------------------------------------------- transport pieces -- */

KTEST(iwl_tfd_and_byte_count_layout)
{
    static uint8_t tfd[IWL_TFD_SIZE];
    memset(tfd, 0xAA, sizeof tfd);
    phys_addr_t addr[3] = { 0x123456789000ull, 0x123456789014ull, 0xFEDCBA000ull };
    uint16_t len[3] = { 20, 28, 1500 };
    iwl_build_tfd(tfd, addr, len, 3);
    KCHECK_EQ(le16_get(tfd), 3);
    KCHECK_EQ(le16_get(tfd + 2), 20);
    KCHECK_EQ(le64_get(tfd + 4), 0x123456789000ull);
    KCHECK_EQ(le16_get(tfd + 12), 28);
    KCHECK_EQ(le64_get(tfd + 14), 0x123456789014ull);
    KCHECK_EQ(le16_get(tfd + 22), 1500);
    KCHECK_EQ(le64_get(tfd + 24), 0xFEDCBA000ull);
    KCHECK_EQ(tfd[32], 0);                          /* the rest cleared */
    KCHECK_EQ(tfd[255], 0);
    /* 3 TBs fill 32 bytes of the TFD: one 64-byte chunk (0). */
    KCHECK_EQ(iwl_bc_entry(1548, 3), (1548 + 3) / 4);
    /* 7 TBs: 72 bytes, two chunks (1). */
    KCHECK_EQ(iwl_bc_entry(100, 7), 25 | (1u << 12));
    KCHECK_EQ(iwl_bc_entry(1, 1), 1);
    KCHECK_EQ(iwl_bc_entry(0, 25), 3u << 12);
}

struct walk_seen {
    unsigned count;
    size_t offsets[8];
    size_t lengths[8];
    const uint8_t *base;
};

static void walk_cb(void *ctx, const uint8_t *pkt, size_t length)
{
    struct walk_seen *s = ctx;
    if (s->count < 8) {
        s->offsets[s->count] = (size_t)(pkt - s->base);
        s->lengths[s->count] = length;
    }
    s->count++;
}

KTEST(iwl_rx_buffer_walk)
{
    static uint8_t buf[IWL_RX_BUFFER_SIZE];
    memset(buf, 0, sizeof buf);
    /* Packet 1: 4-byte header + 12 bytes of data = 16 -> 20 with the
     * length word, next at 64. Packet 2: 100 bytes -> next at 64+128. */
    le32_put(buf, 16);
    buf[4] = 0xc1;
    le32_put(buf + 64, 100);
    buf[68] = 0x1c;
    le32_put(buf + 192, 0x55550000u);              /* end marker */
    struct walk_seen s = { .base = buf };
    KCHECK_EQ(iwl_rx_walk(buf, sizeof buf, walk_cb, &s), 2);
    KCHECK_EQ(s.offsets[0], 0);
    KCHECK_EQ(s.lengths[0], 20);
    KCHECK_EQ(s.offsets[1], 64);
    KCHECK_EQ(s.lengths[1], 104);

    /* A length running past the buffer stops the walk. */
    le32_put(buf + 192, 0x3FFF);
    memset(&s, 0, sizeof s);
    s.base = buf;
    KCHECK_EQ(iwl_rx_walk(buf, 256, walk_cb, &s), 2);
    /* Too short to be a packet. */
    le32_put(buf, 2);
    memset(&s, 0, sizeof s);
    s.base = buf;
    KCHECK_EQ(iwl_rx_walk(buf, sizeof buf, walk_cb, &s), 0);
    /* A packet filling the whole buffer exactly. */
    le32_put(buf, IWL_RX_BUFFER_SIZE - 4);
    memset(&s, 0, sizeof s);
    s.base = buf;
    KCHECK_EQ(iwl_rx_walk(buf, sizeof buf, walk_cb, &s), 1);
    KCHECK_EQ(s.lengths[0], IWL_RX_BUFFER_SIZE);
}

KTEST(iwl_scan_request_layout)
{
    static uint8_t c[2048];
    static uint32_t flags[64];
    memset(flags, 0, sizeof flags);
    for (unsigned i = 0; i < iwl_channel_count; i++)
        if (iwl_channels[i] <= 13 || (iwl_channels[i] >= 36 && iwl_channels[i] <= 64))
            flags[i] = 1u | (iwl_channels[i] >= 52 ? (1u << 4) : (1u << 3));
    KCHECK_EQ(iwl_channel_count, 51);
    KCHECK_EQ(iwl_channels[14], 36);
    KCHECK_EQ(iwl_channels[50], 181);
    const uint8_t mac[6] = { 0x02, 1, 2, 3, 4, 5 };
    unsigned channels;
    size_t n = iwl_build_scan(c, mac, flags, NULL, 0, false, false, &channels);
    KCHECK_EQ(n, 1940);
    KCHECK_EQ(channels, 13 + 8);
    KCHECK_EQ(c[44 + 1], 21);                      /* channel count */
    KCHECK_EQ(c[44 + 4 + 4], 1);                   /* first: channel 1 */
    KCHECK_EQ(c[44 + 4 + 5], 1);                   /* 2.4 GHz band */
    KCHECK_EQ(c[44 + 4 + 8 * 13 + 4], 36);
    KCHECK_EQ(c[44 + 4 + 8 * 13 + 5], 0);          /* 5 GHz band */
    KCHECK_EQ(le16_get(c + 8) & (1u << 11), 0);    /* not forced passive */
    KCHECK_EQ(c[596 + 20], WLAN_MGMT_PROBE_REQ);   /* the template */
    KCHECK(memcmp(c + 596 + 20 + 10, mac, 6) == 0);
    KCHECK_EQ(le16_get(c + 596 + 2), 26);          /* header + empty SSID */
    KCHECK_EQ(c[596 + 20 + 26], WLAN_EID_RATES);   /* 2.4 GHz rates */
    KCHECK_EQ(c[1132], 0);                         /* no SSID asked for */

    n = iwl_build_scan(c, mac, flags, (const uint8_t *)"Home", 4, false, false, &channels);
    KCHECK_EQ(c[1132], WLAN_EID_SSID);
    KCHECK_EQ(c[1133], 4);
    KCHECK(memcmp(c + 1134, "Home", 4) == 0);
    KCHECK_EQ(le32_get(c + 44 + 4), 1);            /* channel asks for SSID 0 */
    KCHECK(le16_get(c + 8) & (1u << 6));

    n = iwl_build_scan(c, mac, flags, NULL, 0, true, false, &channels);
    KCHECK(le16_get(c + 8) & (1u << 11));          /* forced passive */
    memset(flags, 0, sizeof flags);
    iwl_build_scan(c, mac, flags, NULL, 0, false, false, &channels);
    KCHECK_EQ(channels, 0);
}

/* LINK_CONFIG: the layout Linux's struct iwl_link_config_cmd (version 1)
 * gives, and a join that names the PHY on an inactive link before it
 * activates it (doing both in one command made the AX201 assert). */
KTEST(iwl_link_config_layout_and_join_order)
{
    static uint8_t c[IWL_LINK_CONFIG_SIZE];
    const uint8_t mac[6] = { 0x70, 0x1a, 0xb8, 0x81, 0x2a, 0x3b };
    struct wifi_bss bss;
    memset(&bss, 0, sizeof bss);
    bss.channel = 11;
    bss.beacon_interval = 100;
    bss.dtim_period = 2;
    bss.capability = 0x0431;                       /* ESS, privacy, short preamble, slot */
    KCHECK_EQ(iwl_build_link_config(c, 2, IWL_LINK_MODIFY_QOS, true, 0, mac, &bss), 208);
    KCHECK_EQ(le32_get(c + 0), 2);                 /* action */
    KCHECK_EQ(le32_get(c + 12), 0);                /* phy_id */
    KCHECK(memcmp(c + 16, mac, 6) == 0);
    KCHECK_EQ(le32_get(c + 24), IWL_LINK_MODIFY_QOS);
    KCHECK_EQ(le32_get(c + 28), 1);                /* active */
    KCHECK_EQ(le32_get(c + 36), 0x3);              /* CCK basic rates on 2.4 GHz */
    KCHECK_EQ(le32_get(c + 44), 1);
    KCHECK_EQ(le32_get(c + 48), 1);
    KCHECK_EQ(le32_get(c + 56), 0);                /* qos_flags */
    for (int i = 0; i < 4; i++)
        KCHECK_EQ(c[60 + 8 * i + 5], 1u << i);     /* fifos_mask: EDCA FIFO BK..VO */
    KCHECK_EQ(le16_get(c + 60 + 8 * 2 + 6), 94 * 32);
    for (int i = 92; i < 100; i++)
        KCHECK_EQ(c[i], 0);                        /* entry 4: AP multicast only */
    KCHECK_EQ(le32_get(c + 136), 100);             /* beacon interval */
    KCHECK_EQ(le32_get(c + 140), 200);             /* DTIM interval */
    KCHECK_EQ(le32_get(c + 148), 1);               /* BSS colour disabled */

    iwl_build_link_config(c, 3, 0, false, 0xFFFFFFFFu, mac, NULL);
    KCHECK_EQ(le32_get(c + 12), 0xFFFFFFFFu);
    KCHECK_EQ(le32_get(c + 40), 0);                /* no rates without a network */

    /* The first step names the PHY on an inactive link and changes
     * nothing else; activation comes after it, alone with the rates. */
    KCHECK_EQ(iwl_join_link_steps[0].modify, 0);
    KCHECK(!iwl_join_link_steps[0].active);
    KCHECK_EQ(iwl_join_link_steps[1].modify, IWL_LINK_MODIFY_ACTIVE | IWL_LINK_MODIFY_RATES);
    KCHECK(iwl_join_link_steps[1].active);
    for (int i = 2; i < IWL_JOIN_LINK_STEPS; i++) {
        KCHECK_EQ(iwl_join_link_steps[i].modify & IWL_LINK_MODIFY_ACTIVE, 0);
        KCHECK(iwl_join_link_steps[i].active);
    }
}

/* ------------------------------------------------- fake registers -- */

#define FAKE_SIZE 0x6000

KTEST(iwl_start_gives_up_on_a_card_that_doesnt_answer)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    KCHECK(regs != NULL);
    struct mem_snapshot pages;
    mem_snapshot_now(&pages);
    for (int fill = 0; fill < 2; fill++) {
        memset(regs, fill ? 0xFF : 0x00, FAKE_SIZE);
        uint64_t start = timer_uptime_ms();
        const char *problem = iwl_test_start(regs);
        KCHECK(problem != NULL);
        KCHECK(strstr(problem, fill ? "does not answer" : "clock") != NULL);
        KCHECK(timer_uptime_ms() - start < 1000);
    }
    KCHECK_EQ(comparable_pages_now(&pages), pages.comparable_pages);
    kfree(regs);
}

/* K1050: a card the IOMMU stopped is refused at its next start at once -
 * marked dead, no DMA memory taken, bus mastering left off. */
KTEST(iwl_card_stopped_by_the_iommu_is_not_started_again)
{
    uint8_t *regs = kzalloc(FAKE_SIZE);
    KCHECK(regs != NULL);
    const char *problem = iwl_test_iommu_stop(regs);
    if (problem != NULL)
        kprintf("    %s\n", problem);
    KCHECK(problem == NULL);
    kfree(regs);
}

KTEST(iwl_firmware_load_without_alive_frees_everything)
{
    static uint8_t f[1024];
    size_t n = make_firmware(f);
    struct iwl_fw fw;
    char why[96];
    KCHECK_EQ(iwl_fw_parse(f, n, &fw, why, sizeof why), 0);
    const void *real;
    size_t real_size;
    if (boot_file_find("firmware", "iwlwifi-QuZ-a0-hr-b0-77.ucode", &real, &real_size))
        KCHECK_EQ(iwl_fw_parse(real, real_size, &fw, why, sizeof why), 0);

    uint8_t *regs = kmalloc(FAKE_SIZE);
    KCHECK(regs != NULL);
    struct mem_snapshot pages;
    mem_snapshot_now(&pages);
    /* Owned (RAM keeps NIC_READY), radio allowed, MAC clock "ready". */
    memset(regs, 0, FAKE_SIZE);
    le32_put(regs + CSR_GP_CNTRL, GP_CNTRL_HW_RF_KILL_SW | GP_CNTRL_MAC_CLOCK_READY);
    size_t used = 0;
    bool built = false;
    uint64_t start = timer_uptime_ms();
    const char *problem = iwl_test_boot(regs, &fw, &used, &built);
    KCHECK(problem != NULL);
    KCHECK(timer_uptime_ms() - start < 1500);
    KCHECK(used > IWL_RX_BUFFERS);                  /* the queues were made ... */
    KCHECK_EQ(comparable_pages_now(&pages), pages.comparable_pages);                 /* ... and all given back */

    /* Radio switched off: refused before any memory is taken. */
    memset(regs, 0, FAKE_SIZE);
    le32_put(regs + CSR_GP_CNTRL, GP_CNTRL_MAC_CLOCK_READY);
    problem = iwl_test_boot(regs, &fw, &used, &built);
    KCHECK(problem != NULL && strstr(problem, "switched off") != NULL);
    KCHECK_EQ(used, 0);
    KCHECK_EQ(comparable_pages_now(&pages), pages.comparable_pages);
    kfree(regs);
}

/* ------------------------------------------------- firmware restarts -- */

/* K86: at most three restarts within five minutes; the fourth error in
 * the window leaves the card off for good (until switched off and on). */
KTEST(iwl_restart_limit_is_three_in_five_minutes)
{
    struct iwl_restart_log log;
    iwl_restart_log_clear(&log);
    const uint64_t t = 10u * 60u * 1000u;
    KCHECK(iwl_restart_allowed(&log, t));
    KCHECK(iwl_restart_allowed(&log, t + 1000));
    KCHECK(iwl_restart_allowed(&log, t + 2000));
    KCHECK_EQ(log.count, 3u);
    KCHECK(!log.given_up);
    KCHECK(!iwl_restart_allowed(&log, t + 3000));
    KCHECK(log.given_up);
    KCHECK(!iwl_restart_allowed(&log, t + 10 * IWL_RESTART_WINDOW_MS));     /* sticky */
    iwl_restart_log_clear(&log);                    /* switched off and on */
    KCHECK(iwl_restart_allowed(&log, t + 10 * IWL_RESTART_WINDOW_MS));

    /* The window slides: a restart exactly five minutes old no longer
     * counts, one a millisecond younger still does. */
    iwl_restart_log_clear(&log);
    KCHECK(iwl_restart_allowed(&log, t));
    KCHECK(iwl_restart_allowed(&log, t + 60000));
    KCHECK(iwl_restart_allowed(&log, t + 120000));
    KCHECK(iwl_restart_allowed(&log, t + IWL_RESTART_WINDOW_MS));
    KCHECK_EQ(log.count, 3u);
    KCHECK_EQ(log.at[0], t + 60000);                /* oldest first */
    KCHECK_EQ(log.at[2], t + IWL_RESTART_WINDOW_MS);
    KCHECK(!iwl_restart_allowed(&log, t + 60000 + IWL_RESTART_WINDOW_MS - 1));
    KCHECK(log.given_up);

    /* Spread out (one every two minutes and a half) it never gives up. */
    iwl_restart_log_clear(&log);
    for (unsigned i = 0; i < 20; i++)
        KCHECK(iwl_restart_allowed(&log, t + i * (IWL_RESTART_WINDOW_MS / 2)));
    KCHECK(!log.given_up);
}

/*
 * K86 on RAM "registers": a firmware error during a command only marks
 * the device; leaving the network meanwhile frees no ring the card may
 * still use; the next poll does the restart - stop (every page back),
 * every firmware context forgotten, start again (which fails here: RAM
 * has no MAC clock) - and the fourth error within five minutes is not
 * restarted at all: the card is not even woken.
 */
KTEST(iwl_firmware_restart_stops_cleanly_and_forgets_state)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = kzalloc(sizeof *d);
    KCHECK(regs != NULL && d != NULL);
    if (regs == NULL || d == NULL) {
        kfree(regs);
        kfree(d);
        return;
    }
    memset(regs, 0, FAKE_SIZE);
    struct mem_snapshot pages;
    mem_snapshot_now(&pages);
    d->regs = regs;
    d->regs_size = FAKE_SIZE;
    d->test = true;
    d->hw.priv = d;
    d->hw.ops = &iwl_wifi_ops;
    KCHECK_EQ(iwl_txq_alloc(d, &d->cmdq, IWL_CMD_SLOTS, "test command queue"), 0);
    KCHECK_EQ(iwl_txq_alloc(d, &d->mgmtq, IWL_DATA_SLOTS, "test TX queue"), 0);
    size_t held = d->dma_pages;
    KCHECK(held > 0);
    d->alive = true;
    d->mac_added = d->link_added = d->phy_added = d->sta_added = d->link_active = true;
    d->scanning = true;
    d->phy_channel = 6;
    d->bss.channel = 6;
    d->missed_beacons = 7;

    /* The error, as iwl_send_cmd sees it: marked, nothing freed. */
    le32_put(regs + CSR_INT, CSR_INT_SW_ERR);
    iwl_trans_fw_error(d, CSR_INT_SW_ERR, "during command 00.00 (test)");
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(iwl_send_cmd(d, 0, 0, 0, NULL, 0, true, 10), -EIO);   /* refused at once */
    KCHECK_EQ(d->dma_pages, held);

    /* The station layer leaves the network meanwhile: no commands to a
     * dead firmware, and the TX ring stays until the card is stopped. */
    iwl_wifi_ops.leave(&d->hw);
    KCHECK(!d->sta_added && !d->phy_added && !d->link_active);
    KCHECK(d->mgmtq.used);
    KCHECK_EQ(d->dma_pages, held);

    /* The next poll restarts. */
    uint64_t start = timer_uptime_ms();
    iwl_wifi_ops.poll(&d->hw);
    KCHECK(timer_uptime_ms() - start < 2000);
    KCHECK_EQ(d->restarts.count, 1u);
    KCHECK_EQ(d->restarts_total, 1u);
    KCHECK(!d->fw_error);
    KCHECK(!d->alive);                              /* no clock: the start failed */
    KCHECK_EQ(d->dma_pages, 0);
    KCHECK(!d->cmdq.used && !d->mgmtq.used);
    KCHECK(!d->mac_added && !d->link_added && !d->scanning);
    KCHECK_EQ(d->phy_channel, 0u);
    KCHECK_EQ(d->bss.channel, 0);
    KCHECK_EQ(d->missed_beacons, 0u);
    KCHECK_EQ(comparable_pages_now(&pages), pages.comparable_pages);
    iwl_wifi_ops.poll(&d->hw);                      /* nothing more to do */
    KCHECK_EQ(d->restarts.count, 1u);

    /* Two more errors are restarted; the fourth is not. */
    for (unsigned i = 2; i <= IWL_RESTART_MAX; i++) {
        d->fw_error = true;
        KCHECK(iwl_restart_device(d) < 0);
        KCHECK_EQ(d->restarts.count, i);
    }
    memset(regs, 0, FAKE_SIZE);
    d->fw_error = true;
    KCHECK_EQ(iwl_restart_device(d), -EBUSY);
    KCHECK(d->restarts.given_up);
    KCHECK_EQ(d->restarts_total, (unsigned)IWL_RESTART_MAX);
    KCHECK_EQ(le32_get(regs + CSR_HW_IF_CONFIG) & HW_IF_CONFIG_NIC_READY, 0u);  /* not woken */
    KCHECK(!d->fw_error && !d->alive);
    KCHECK_EQ(d->dma_pages, 0);
    KCHECK_EQ(comparable_pages_now(&pages), pages.comparable_pages);
    kfree(d);
    kfree(regs);
}

/* ------------------------------------------------------- leaving (K170) -- */

/* The commands a leave sends, recorded by the test's stand-in firmware. */
#define LEAVE_LOG 16
static struct {
    unsigned count;
    uint8_t group[LEAVE_LOG], id[LEAVE_LOG];
    uint8_t data[LEAVE_LOG][16];
    size_t length[LEAVE_LOG];
    int flush_mode;             /* 0 report the queue flushed, 1 report nothing, 2 die */
} leave_log;

static int leave_fw(struct iwl *d, uint8_t group, uint8_t id, const void *data, size_t length)
{
    unsigned n = leave_log.count;
    if (n < LEAVE_LOG) {
        leave_log.group[n] = group;
        leave_log.id[n] = id;
        leave_log.length[n] = length;
        memcpy(leave_log.data[n], data, length < 16 ? length : 16);
        leave_log.count++;
    }
    d->answer_len = 0;
    if (group == 0x1 && id == 0x1e) {                   /* TXPATH_FLUSH */
        if (leave_log.flush_mode == 2) {
            d->dead = d->fw_error = true;               /* as iwl_trans_fw_error */
            return -EIO;
        }
        uint8_t *a = d->answer;
        memset(a, 0, 4 + 8 * 16);
        le16_put(a, 0);                                 /* station 0 */
        if (leave_log.flush_mode == 0) {
            le16_put(a + 2, 1);
            le16_put(a + 4, 15);                        /* TID 15 */
            le16_put(a + 6, (uint16_t)d->mgmtq.id);
            le16_put(a + 8, (uint16_t)d->mgmtq.read);
            le16_put(a + 10, (uint16_t)d->mgmtq.write); /* all done with */
        }
        d->answer_len = 4 + 8 * 16;
    }
    return 0;
}

static bool leave_setup(struct iwl *d, uint8_t *regs, unsigned pending)
{
    memset(regs, 0, FAKE_SIZE);
    memset(d, 0, sizeof *d);
    memset(&leave_log, 0, sizeof leave_log);
    d->regs = regs;
    d->regs_size = FAKE_SIZE;
    d->test = true;
    d->test_cmd = leave_fw;
    d->hw.priv = d;
    d->hw.ops = &iwl_wifi_ops;
    if (iwl_txq_alloc(d, &d->mgmtq, IWL_DATA_SLOTS, "test TX queue") < 0)
        return false;
    d->mgmtq.id = 3;
    d->mgmtq.read = 60;
    d->mgmtq.write = (60 + pending) & (IWL_TFD_QUEUE_MAX - 1);     /* wraps too */
    d->alive = true;
    d->mac_added = d->link_added = d->phy_added = d->sta_added = d->link_active = true;
    d->phy_channel = 6;
    d->bss.channel = 6;
    return true;
}

static int find_cmd(uint8_t group, uint8_t id)
{
    for (unsigned i = 0; i < leave_log.count; i++)
        if (leave_log.group[i] == group && leave_log.id[i] == id)
            return (int)i;
    return -1;
}

/*
 * The leave order Linux uses (mld-sta.c): the station's frames flushed
 * (TXPATH_FLUSH, all TIDs) and the queue empty before SCD_QUEUE_CONFIG
 * removes it, the station after its queue, then MAC, link, PHY. A queue
 * that won't empty is never removed (the command the AX201 asserted on,
 * seen on the Legion): the firmware is restarted instead. A firmware that
 * dies during the flush gets nothing more, and keeps its ring.
 */
KTEST(iwl_leave_flushes_then_removes_queue_then_station)
{
    uint8_t c[16];
    KCHECK_EQ(iwl_build_flush(c, 0, 0xFFFF), 8);
    KCHECK_EQ(le32_get(c), 0);
    KCHECK_EQ(le16_get(c + 4), 0xFFFF);
    KCHECK_EQ(le16_get(c + 6), 0);
    KCHECK_EQ(iwl_build_queue_remove(c, 0, 15), 12);
    KCHECK_EQ(le32_get(c), 1);                  /* IWL_SCD_QUEUE_REMOVE */
    KCHECK_EQ(le32_get(c + 4), 1);              /* station mask: station 0 */
    KCHECK_EQ(le32_get(c + 8), 15);             /* the management TID */

    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = kzalloc(sizeof *d);
    KCHECK(regs != NULL && d != NULL);
    if (regs == NULL || d == NULL) {
        kfree(regs);
        kfree(d);
        return;
    }
    struct mem_snapshot pages;
    mem_snapshot_now(&pages);

    /* 1. Frames in the queue (a deauthentication and data nobody acked). */
    KCHECK(leave_setup(d, regs, 6));
    iwl_wifi_ops.leave(&d->hw);
    int session = find_cmd(0x3, 0x05), flush = find_cmd(0x1, 0x1e), remove = find_cmd(0x5, 0x17);
    int sta = find_cmd(0x3, 0x0c), mac = find_cmd(0x3, 0x08), link = find_cmd(0x3, 0x09);
    int phy = find_cmd(0x1, 0x08);
    KCHECK(session >= 0 && flush > session && remove > flush && sta > remove && mac > sta &&
           link > mac && phy > link);
    KCHECK_EQ(leave_log.length[flush], 8);
    KCHECK_EQ(le16_get(leave_log.data[flush] + 4), 0xFFFF);
    KCHECK_EQ(leave_log.length[remove], 12);
    KCHECK_EQ(le32_get(leave_log.data[remove]), 1);
    KCHECK_EQ(le32_get(leave_log.data[remove] + 8), 15);
    KCHECK(!d->mgmtq.used && !d->sta_added && !d->dead);
    KCHECK_EQ(d->dma_pages, 0);

    /* 2. An empty queue: no flush, the rest as before. */
    KCHECK(leave_setup(d, regs, 0));
    iwl_wifi_ops.leave(&d->hw);
    KCHECK(find_cmd(0x1, 0x1e) < 0);
    KCHECK(find_cmd(0x5, 0x17) >= 0 && find_cmd(0x3, 0x0c) > find_cmd(0x5, 0x17));
    KCHECK_EQ(d->dma_pages, 0);

    /* 3. The queue won't empty: no remove, no STA_REMOVE - a restart. */
    KCHECK(leave_setup(d, regs, 6));
    leave_log.flush_mode = 1;
    uint64_t start = timer_uptime_ms();
    iwl_wifi_ops.leave(&d->hw);
    KCHECK(timer_uptime_ms() - start < 2000);       /* bounded */
    KCHECK(find_cmd(0x1, 0x1e) >= 0);
    KCHECK(find_cmd(0x5, 0x17) < 0);
    KCHECK(find_cmd(0x3, 0x0c) < 0);
    KCHECK(d->dead && d->fw_error);
    KCHECK(d->mgmtq.used);                          /* the card may still use it */
    KCHECK(!d->sta_added && !d->phy_added && !d->link_active);
    iwl_txq_free(d, &d->mgmtq);                     /* as the restart's stop would */

    /* 4. The firmware dies on the flush: nothing more is sent. */
    KCHECK(leave_setup(d, regs, 6));
    leave_log.flush_mode = 2;
    iwl_wifi_ops.leave(&d->hw);
    KCHECK_EQ(leave_log.count, (unsigned)find_cmd(0x1, 0x1e) + 1);
    KCHECK(d->mgmtq.used);
    iwl_txq_free(d, &d->mgmtq);

    KCHECK_EQ(d->dma_pages, 0);
    KCHECK_EQ(comparable_pages_now(&pages), pages.comparable_pages);
    kfree(d);
    kfree(regs);
}

/* Missed beacons judged as Linux does (mvm/mac-ctxt.c): lost only after
 * 19 in a row with 4 of them with nothing heard from the AP. */
KTEST(iwl_missed_beacons_thresholds_match_linux)
{
    KCHECK_EQ(iwl_missed_beacons_verdict(0, 0), IWL_BEACONS_FINE);
    KCHECK_EQ(iwl_missed_beacons_verdict(16, 2), IWL_BEACONS_FINE);    /* left here before */
    KCHECK_EQ(iwl_missed_beacons_verdict(16, 16), IWL_BEACONS_WARN);
    KCHECK_EQ(iwl_missed_beacons_verdict(8, 8), IWL_BEACONS_FINE);
    KCHECK_EQ(iwl_missed_beacons_verdict(9, 9), IWL_BEACONS_WARN);
    KCHECK_EQ(iwl_missed_beacons_verdict(18, 18), IWL_BEACONS_WARN);
    KCHECK_EQ(iwl_missed_beacons_verdict(19, 3), IWL_BEACONS_STILL_HEARD);
    KCHECK_EQ(iwl_missed_beacons_verdict(19, 4), IWL_BEACONS_LOST);
    KCHECK_EQ(iwl_missed_beacons_verdict(40, 40), IWL_BEACONS_LOST);
}

/* A scan while connected comes back to the AP's channel (Linux's "wild"
 * timing: 120 TU away at most, 30 TU home); unconnected it need not. */
KTEST(iwl_scan_while_connected_returns_to_the_channel)
{
    static uint8_t c[2048];
    static uint32_t flags[64];
    for (unsigned i = 0; i < iwl_channel_count; i++)
        flags[i] = 1u | (1u << 3);
    const uint8_t mac[6] = { 0x02, 1, 2, 3, 4, 5 };
    unsigned channels;
    iwl_build_scan(c, mac, flags, NULL, 0, false, false, &channels);
    KCHECK_EQ(le32_get(c + 8 + 12), 0);
    KCHECK_EQ(le32_get(c + 8 + 20), 0);
    iwl_build_scan(c, mac, flags, NULL, 0, false, true, &channels);
    KCHECK_EQ(le32_get(c + 8 + 12), 120);           /* max out of channel, LMAC 0 */
    KCHECK_EQ(le32_get(c + 8 + 20), 30);            /* suspend time, LMAC 0 */
    KCHECK_EQ(le32_get(c + 8 + 16), 0);             /* LMAC 1: none (no CDB) */
    KCHECK_EQ(le32_get(c + 8 + 28), 6);             /* priority still where it was */
}

/* ------------------------------- what the firmware writes is not trusted -- */

/* One packet into an RX buffer at `at` (64-byte aligned): the length word,
 * command, group, sequence, then `payload` zero bytes. Returns the next. */
static size_t put_packet(uint8_t *buf, size_t at, uint8_t group, uint8_t cmd, uint16_t seq,
                         size_t payload)
{
    memset(buf + at, 0, 8 + payload);
    le32_put(buf + at, (uint32_t)(4 + payload));
    buf[at + 4] = cmd;
    buf[at + 5] = group;
    le16_put(buf + at + 6, seq);
    return at + ((8 + payload + 63) & ~(size_t)63);
}

static struct iwl *fault_setup(uint8_t *regs)
{
    struct iwl *d = kzalloc(sizeof *d);
    if (d == NULL)
        return NULL;
    memset(regs, 0, FAKE_SIZE);
    d->regs = regs;
    d->regs_size = FAKE_SIZE;
    d->test = true;
    d->hw.priv = d;
    d->hw.ops = &iwl_wifi_ops;
    d->alive = true;
    return d;
}

/*
 * The command queue's read pointer moves only for an answer naming a slot
 * in flight - between read and write, across the wrap at 256 too. An
 * answer for any other slot (one already answered, one never sent) is a
 * firmware error: the device is marked for the restart, the pointer
 * stays, and nothing more of that buffer is believed.
 */
KTEST(iwl_command_answers_only_free_slots_in_flight)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    static uint8_t buf[IWL_RX_BUFFER_SIZE];
    struct iwl *d = regs != NULL ? fault_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    KCHECK_EQ(iwl_txq_alloc(d, &d->cmdq, IWL_CMD_SLOTS, "test command queue"), 0);
    d->cmdq.id = IWL_CMD_QUEUE;

    /* In flight: [read, write), wrapping. */
    d->cmdq.read = 5;
    d->cmdq.write = 8;
    KCHECK(!iwl_txq_in_flight(&d->cmdq, 4));
    KCHECK(iwl_txq_in_flight(&d->cmdq, 5));
    KCHECK(iwl_txq_in_flight(&d->cmdq, 7));
    KCHECK(!iwl_txq_in_flight(&d->cmdq, 8));
    d->cmdq.read = 254;
    d->cmdq.write = 2;
    KCHECK(iwl_txq_in_flight(&d->cmdq, 255));
    KCHECK(iwl_txq_in_flight(&d->cmdq, 0));
    KCHECK(!iwl_txq_in_flight(&d->cmdq, 2));
    KCHECK(!iwl_txq_in_flight(&d->cmdq, 253));

    /* An answer for slot 0 (in flight across the wrap): read moves to 1. */
    memset(buf, 0, sizeof buf);
    put_packet(buf, 0, 0, 0x88, (uint16_t)(IWL_CMD_QUEUE << 8 | 0), 8);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK_EQ(d->cmdq.read, 1u);
    KCHECK(!d->dead && !d->fw_error);

    /* Slot 0 again: already answered. A firmware error; read stays, and
     * the good-looking answer after it in the same buffer is not taken. */
    memset(buf, 0, sizeof buf);
    size_t at = put_packet(buf, 0, 0, 0x88, (uint16_t)(IWL_CMD_QUEUE << 8 | 0), 8);
    put_packet(buf, at, 0, 0x88, (uint16_t)(IWL_CMD_QUEUE << 8 | 1), 8);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(d->cmdq.read, 1u);
    KCHECK_EQ(iwl_send_cmd(d, 0, 0x88, 0, NULL, 0, true, 10), -EIO);   /* refused at once */

    /* A slot never sent (past write) is the same. */
    d->dead = d->fw_error = false;
    memset(buf, 0, sizeof buf);
    put_packet(buf, 0, 0, 0x88, (uint16_t)(IWL_CMD_QUEUE << 8 | 40), 8);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(d->cmdq.read, 1u);

    /* The next poll restarts the device (here: the start fails, the
     * registers being RAM, and everything is given back). */
    iwl_wifi_ops.poll(&d->hw);
    KCHECK(!d->fw_error);
    KCHECK_EQ(d->restarts.count, 1u);
    KCHECK_EQ(d->dma_pages, 0);
    kfree(d);
    kfree(regs);
}

/* A TX response (TX_CMD 0x1c, notification v6 layout as tx_response
 * reads it) for queue `queue`: one frame, status `status`, next slot
 * `ssn`. */
static void put_tx_response(uint8_t *buf, unsigned queue, unsigned ssn, uint8_t status)
{
    memset(buf, 0, IWL_RX_BUFFER_SIZE);
    put_packet(buf, 0, 0, 0x1c, (uint16_t)(queue << 8), 48);
    uint8_t *p = buf + 8;
    p[0] = 1;                                   /* one frame */
    le16_put(p + 36, (uint16_t)queue);
    le16_put(p + 40, status);
    le32_put(p + 44, ssn);
}

/* A probe request: a management frame with only its 24-byte header. */
static void probe_frame(uint8_t frame[32])
{
    memset(frame, 0, 32);
    frame[0] = 0x40;
}

/*
 * K1058: a firmware that stops answering TX without crashing. The queue
 * fills (op_tx: -EAGAIN at slots - 2) and nothing reclaims it. Before
 * K1058 nothing noticed: -EAGAIN for ever, Wi-Fi "connected" and silent.
 * Now a queue with frames waiting that has not moved on for
 * IWL_TX_STALL_MS is a firmware error - logged with the queue - and the
 * next poll restarts the device through the usual restart (and its
 * limits). A TX response that moves the queue on resets the clock.
 */
KTEST(iwl_tx_watchdog_restarts_a_firmware_that_stops_answering)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    static uint8_t buf[IWL_RX_BUFFER_SIZE];
    struct iwl *d = regs != NULL ? fault_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    KCHECK_EQ(iwl_txq_alloc(d, &d->mgmtq, IWL_DATA_SLOTS, "test TX queue"), 0);
    d->mgmtq.id = 3;
    d->phy_channel = 6;
    uint8_t frame[32];
    probe_frame(frame);

    /* An empty queue is never stalled, however long it has been. */
    KCHECK(!iwl_tx_watchdog(d, timer_uptime_ms() + 100000));

    unsigned sent = 0;
    int err = 0;
    for (unsigned i = 0; i < IWL_DATA_SLOTS && err == 0; i++) {
        err = iwl_wifi_ops.tx(&d->hw, frame, 24);
        sent += err == 0;
    }
    KCHECK_EQ(err, -EAGAIN);
    KCHECK_EQ(sent, IWL_DATA_SLOTS - 2u);
    uint64_t t0 = d->mgmtq.progress_ms;
    KCHECK(t0 != 0);

    /* Not yet: just under the limit. */
    KCHECK(!iwl_tx_watchdog(d, t0 + IWL_TX_STALL_MS - 1));
    KCHECK(!d->dead);
    /* Progress (10 frames answered) at t0 + 2000 moves the clock on. */
    put_tx_response(buf, 3, 10, 1);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK_EQ(d->mgmtq.read, 10u);
    KCHECK(!d->dead);
    d->mgmtq.progress_ms = t0 + 2000;           /* (as if it came then) */
    KCHECK(!iwl_tx_watchdog(d, t0 + 2000 + IWL_TX_STALL_MS - 1));
    KCHECK(!d->dead);
    /* Then silence: a firmware error, logged, the restart asked for. */
    KCHECK(iwl_tx_watchdog(d, t0 + 2000 + IWL_TX_STALL_MS));
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(d->tx_stalls, 1u);
    KCHECK_EQ(iwl_wifi_ops.tx(&d->hw, frame, 24), -EIO);    /* no more -EAGAIN */

    /* The poll does it by itself too: a fresh stalled queue, then one
     * poll marks it, the next restarts (the start fails on RAM registers
     * and gives everything back - the restart test's path). */
    d->dead = d->fw_error = false;
    while (timer_uptime_ms() <= IWL_TX_STALL_MS + 1)
        thread_sleep_ms(10);                    /* (early in the boot) */
    d->mgmtq.progress_ms = timer_uptime_ms() - IWL_TX_STALL_MS - 1;
    iwl_wifi_ops.poll(&d->hw);
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(d->tx_stalls, 2u);
    iwl_wifi_ops.poll(&d->hw);
    KCHECK(!d->fw_error);
    KCHECK_EQ(d->restarts.count, 1u);
    KCHECK_EQ(d->dma_pages, 0);
    kfree(d);
    kfree(regs);
}

/*
 * K1058b: a TX response (or a flush's answer) is believed only for a slot
 * in [read, write]. Before, any other ssn ran `read` up to `write`,
 * handing out slots the card might still be fetching; now it is a
 * firmware error and `read` stays.
 */
KTEST(iwl_tx_reclaim_believes_only_slots_in_flight)
{
    struct iwl_txq q;
    memset(&q, 0, sizeof q);
    q.slots = IWL_DATA_SLOTS;
    q.read = 60;
    q.write = 70;                               /* 60..69 in flight */
    KCHECK_EQ(iwl_txq_reclaim(&q, 60, 5), IWL_RECLAIM_DONE);     /* nothing new: fine */
    KCHECK_EQ(q.read, 60u);
    KCHECK_EQ(q.progress_ms, 0u);
    KCHECK_EQ(iwl_txq_reclaim(&q, 59, 5), IWL_RECLAIM_BAD);      /* nothing given back yet */
    KCHECK_EQ(iwl_txq_reclaim(&q, 65, 7), IWL_RECLAIM_DONE);
    KCHECK_EQ(q.read, 65u);
    KCHECK_EQ(q.progress_ms, 7u);
    /* Fresh review: behind read, in the slots just given back - a late
     * answer, ignored (before: a firmware error and a restart). */
    KCHECK_EQ(iwl_txq_reclaim(&q, 64, 9), IWL_RECLAIM_STALE);
    KCHECK_EQ(iwl_txq_reclaim(&q, 60, 9), IWL_RECLAIM_STALE);
    KCHECK_EQ(iwl_txq_reclaim(&q, 59, 9), IWL_RECLAIM_BAD);      /* never sent */
    KCHECK_EQ(iwl_txq_reclaim(&q, 71, 9), IWL_RECLAIM_BAD);      /* past write */
    KCHECK_EQ(q.read, 65u);
    KCHECK_EQ(q.progress_ms, 7u);
    KCHECK_EQ(iwl_txq_reclaim(&q, 70, 11), IWL_RECLAIM_DONE);    /* all of them */
    KCHECK_EQ(q.read, 70u);
    /* Across the wrap at 256 (slot numbers mod 64). */
    q.read = 250;
    q.write = 4;
    KCHECK_EQ(iwl_txq_reclaim(&q, 5, 1), IWL_RECLAIM_BAD);
    KCHECK_EQ(iwl_txq_reclaim(&q, 2, 1), IWL_RECLAIM_DONE);
    KCHECK_EQ(q.read, 2u);
    KCHECK_EQ(iwl_txq_reclaim(&q, 63, 1), IWL_RECLAIM_STALE);    /* given back: 58..63, 0, 1 */
    /* Gone round: every slot outside [read, write] has been given back. */
    q.freed = q.slots;
    KCHECK_EQ(iwl_txq_reclaim(&q, 5, 1), IWL_RECLAIM_STALE);
    KCHECK_EQ(q.read, 2u);

    /* Through the driver: a TX response outside the window. */
    uint8_t *regs = kmalloc(FAKE_SIZE);
    static uint8_t buf[IWL_RX_BUFFER_SIZE];
    struct iwl *d = regs != NULL ? fault_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    KCHECK_EQ(iwl_txq_alloc(d, &d->mgmtq, IWL_DATA_SLOTS, "test TX queue"), 0);
    d->mgmtq.id = 3;
    d->mgmtq.read = 20;
    d->mgmtq.write = 25;
    /* A late answer after a flush moved read on: ignored, counted. */
    put_tx_response(buf, 3, 22, 1);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK_EQ(d->mgmtq.read, 22u);
    put_tx_response(buf, 3, 21, 1);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK(!d->dead && !d->fw_error);
    KCHECK_EQ(d->tx_stale_acks, 1u);
    KCHECK_EQ(d->mgmtq.read, 22u);
    d->mgmtq.read = 20;                         /* as before the two answers */
    put_tx_response(buf, 3, 40, 1);
    iwl_rx_buffer(d, buf, sizeof buf);
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(d->mgmtq.read, 20u);
    iwl_wifi_ops.poll(&d->hw);                  /* the restart gives it all back */
    KCHECK_EQ(d->restarts.count, 1u);
    KCHECK_EQ(d->dma_pages, 0);
    kfree(d);
    kfree(regs);
}

/* Give buffer ids out of the used list: `count` descriptors, then the
 * status index the card would write. */
static void card_returns(struct iwl *d, const uint16_t *ids, unsigned count)
{
    uint32_t *used = d->rx_used.virt;
    volatile uint16_t *status = d->rx_status.virt;
    unsigned at = *status & (IWL_RX_BUFFERS - 1);
    for (unsigned i = 0; i < count; i++)
        used[(at + i) & (IWL_RX_BUFFERS - 1)] = ids[i];
    *status = (uint16_t)((at + count) & 0xFFF);
}

static bool rx_setup(struct iwl *d)
{
    if (!iwl_dma_alloc(d, &d->rx_free, IWL_RX_BUFFERS * 8, "test RX free") ||
        !iwl_dma_alloc(d, &d->rx_used, IWL_RX_BUFFERS * 4, "test RX used") ||
        !iwl_dma_alloc(d, &d->rx_status, 16, "test RX status") ||
        !iwl_dma_alloc(d, &d->rx_buffers, (size_t)IWL_RX_BUFFERS * IWL_RX_BUFFER_SIZE,
                       "test RX buffers"))
        return false;
    memset(d->rx_buffers.virt, 0, (size_t)IWL_RX_BUFFERS * IWL_RX_BUFFER_SIZE);
    iwl_rx_init_state(d);
    return true;
}

/*
 * The card owns the buffers it was told of (the free index, in steps of
 * 8) until a used descriptor gives one back. A buffer it does not own -
 * returned twice before the driver handed it back, one never given (the
 * last 8 never are), id 0 or past the last - is a firmware error, and the
 * buffer is not read.
 */
KTEST(iwl_rx_buffers_the_card_does_not_own_are_a_firmware_error)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? fault_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    KCHECK(rx_setup(d));
    KCHECK_EQ(le32_get(regs + RFH_Q0_FRBDCB_WIDX_TRG), IWL_RX_BUFFERS - 8);

    /* Buffers 1..8 come back: each is read and listed again; the card is
     * told (and owns them again) once 8 are listed. */
    uint16_t first[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    card_returns(d, first, 1);
    iwl_rx_poll(d);
    KCHECK(!d->dead);
    /* Buffer 1 is listed but not announced: back again now is a fault. */
    card_returns(d, first, 1);
    iwl_rx_poll(d);
    KCHECK(d->dead && d->fw_error);
    KCHECK_EQ(d->rx_read, 1u);                      /* the bad one was not taken */

    /* Fresh state: the normal cycle, 8 at a time, wrapping many times. */
    d->dead = d->fw_error = false;
    iwl_trans_free(d);
    KCHECK(rx_setup(d));
    unsigned card_at = 0;               /* the card takes free descriptors in order */
    for (unsigned round = 0; round < 3 * IWL_RX_BUFFERS / 8; round++) {
        uint16_t ids[8];
        for (unsigned i = 0; i < 8; i++)
            ids[i] = d->rx_free_id[card_at++ & (IWL_RX_BUFFERS - 1)];
        card_returns(d, ids, 8);
        iwl_rx_poll(d);
        if (d->dead)
            break;
    }
    KCHECK(!d->dead);

    /* Never given (the last 8 ids are never listed), id 0, past the end. */
    static const uint16_t bad[3] = { IWL_RX_BUFFERS, 0, IWL_RX_BUFFERS + 1 };
    for (unsigned i = 0; i < 3; i++) {
        iwl_trans_free(d);
        d->dead = d->fw_error = false;
        KCHECK(rx_setup(d));
        card_returns(d, &bad[i], 1);
        iwl_rx_poll(d);
        KCHECK(d->dead && d->fw_error);
        KCHECK_EQ(d->rx_read, 0u);
    }
    iwl_trans_free(d);
    KCHECK_EQ(d->dma_pages, 0);
    kfree(d);
    kfree(regs);
}

/* EAPOL frames go first (TX_FLAG_HIGH_PRI) whatever the header length:
 * 24 bytes, 26 with QoS (what WPA2 on a QoS network sends), 30 with four
 * addresses. */
KTEST(iwl_eapol_found_after_any_header)
{
    static const uint8_t snap[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8E };
    uint8_t f[64];
    for (int kind = 0; kind < 3; kind++) {
        memset(f, 0, sizeof f);
        f[0] = WLAN_FC_TYPE_DATA | (kind == 1 ? WLAN_SUBTYPE_QOS : 0);
        f[1] = kind == 2 ? (WLAN_FC1_TO_DS | WLAN_FC1_FROM_DS) : WLAN_FC1_TO_DS;
        size_t hdr = kind == 0 ? 24 : kind == 1 ? 26 : 30;
        KCHECK_EQ(wlan_header_length(f), hdr);
        memcpy(f + hdr, snap, sizeof snap);
        KCHECK(iwl_frame_is_eapol(f, hdr + 8 + 4));
        KCHECK(iwl_frame_is_eapol(f, hdr + 8));
        KCHECK(!iwl_frame_is_eapol(f, hdr + 7));        /* cut short */
        f[hdr + 7] = 0x00;                              /* 0x8800: not EAPOL */
        KCHECK(!iwl_frame_is_eapol(f, hdr + 12));
        f[hdr + 6] = 0x08;                              /* IPv4 */
        KCHECK(!iwl_frame_is_eapol(f, hdr + 12));
    }
    KCHECK(!iwl_frame_is_eapol(f, 10));
}

/* The interrupt mask is armed only when messages proved themselves and
 * the firmware runs; a cause already waiting kicks the thread at once. */
KTEST(iwl_interrupt_mask_armed_only_when_proven_and_running)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? fault_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    iwl_irq_rearm(d, true, 0);                                /* no MSI: polled */
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), 0u);
    d->irq = true;
    iwl_irq_rearm(d, true, 0);                                /* not proven yet */
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), 0u);
    d->irq_proven = true;
    d->dead = true;
    iwl_irq_rearm(d, true, 0);                                /* a firmware error */
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), 0u);
    d->dead = false;
    iwl_irq_rearm(d, true, 0);
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), (uint32_t)IWL_INT_WANTED);
    /* The poll's first step reads CSR_INT; errors are left for the log. */
    le32_put(regs + CSR_INT, CSR_INT_FH_RX | CSR_INT_SW_ERR);
    KCHECK_EQ(iwl_irq_ack(d), CSR_INT_FH_RX | CSR_INT_SW_ERR);
    KCHECK_EQ(le32_get(regs + CSR_INT), CSR_INT_FH_RX);    /* what was acknowledged */
    kfree(d);
    kfree(regs);
}

/*
 * K1330: the high-priority RX cause (CSR_FH_INT_STATUS bit 30) is
 * acknowledged with the RX channels and TX - left set, it raised
 * CSR_INT_FH_RX again at once (the Legion's interrupt storm). The DMA
 * error bit stays for the firmware restart. The fake registers are plain
 * memory: after the ack they hold what was written, the bits cleared.
 */
KTEST(iwl_interrupt_ack_clears_the_high_priority_rx_cause)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? fault_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    le32_put(regs + CSR_INT, CSR_INT_FH_RX);
    /* With the DMA error beside it, so a missing write shows too. */
    le32_put(regs + CSR_FH_INT_STATUS, CSR_FH_INT_ERR | CSR_FH_INT_HI_PRIOR);
    KCHECK_EQ(iwl_irq_ack(d), CSR_INT_FH_RX);
    KCHECK_EQ(le32_get(regs + CSR_FH_INT_STATUS), CSR_FH_INT_HI_PRIOR);
    /* Every RX and TX cause at once; the error and unknown bits stay out. */
    le32_put(regs + CSR_FH_INT_STATUS, CSR_FH_INT_ERR | CSR_FH_INT_HI_PRIOR | 0x00030003u |
             0x00000100u);
    (void)iwl_irq_ack(d);
    KCHECK_EQ(le32_get(regs + CSR_FH_INT_STATUS), CSR_FH_INT_HI_PRIOR | 0x00030003u);
    KCHECK_EQ(CSR_FH_INT_RX_MASK, CSR_FH_INT_HI_PRIOR | 0x00030000u);
    kfree(d);
    kfree(regs);
}

/*
 * K1330: a cause that never clears (here CSR_INT_FH_RX, re-set after
 * every ack) trips the storm guard: after IWL_STORM_EMPTY_ROUNDS counted
 * empty rounds in a second the mask stays off, hw.interrupts goes false
 * (the wifi thread polls), the warning carries the raw registers (the
 * mask as the handler left it: 0), rounds go on polled without arming
 * the mask, and interrupts are tried again after the back-off, which
 * doubles at the next trip. Rounds with work, the slow safety polls with
 * no cause, and the empty round after each working one never count.
 */

/* One round of a storm: the poll's ack, the cause raised again at once,
 * its message (the handler clears the mask and counts, as
 * iwl_interrupt), then the re-arm. */
static void storm_round(struct iwl *d, uint8_t *regs, bool worked, uint64_t now)
{
    (void)iwl_irq_ack(d);
    le32_put(regs + CSR_INT, CSR_INT_FH_RX);
    le32_put(regs + CSR_FH_INT_STATUS, CSR_FH_INT_HI_PRIOR);
    le32_put(regs + CSR_INT_MASK, 0);
    d->irq_count++;
    iwl_irq_rearm(d, worked, now);
}

/* Storm rounds at `now` until the guard trips (true) or `limit` rounds. */
static bool storm_until_trip(struct iwl *d, uint8_t *regs, uint64_t now, unsigned limit)
{
    uint32_t trips = d->storm_trips;
    for (unsigned i = 0; i < limit && d->storm_trips == trips; i++)
        storm_round(d, regs, false, now);
    return d->storm_trips != trips;
}

static struct iwl *storm_setup(uint8_t *regs)
{
    struct iwl *d = fault_setup(regs);
    if (d != NULL) {
        d->irq = d->irq_proven = true;
        d->hw.interrupts = true;
    }
    return d;
}

KTEST(iwl_interrupt_storm_guard_falls_back_to_polling_and_retries)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? storm_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    uint64_t t = 100000;
    /* Busy but real: every round took work - never trips. */
    for (unsigned i = 0; i < 3 * IWL_STORM_EMPTY_ROUNDS; i++)
        storm_round(d, regs, true, t);
    KCHECK(d->hw.interrupts);
    KCHECK_EQ(d->storm_trips, 0u);
    /* A download's race: a working round, then an empty one (its frame's
     * cause left set), over and over - never counts. */
    for (unsigned i = 0; i < 3 * IWL_STORM_EMPTY_ROUNDS; i++)
        storm_round(d, regs, (i & 1) == 0, t);
    KCHECK_EQ(d->storm_empty, 0u);
    KCHECK_EQ(d->hw.empty_rounds_peak, 0u);
    /* The safety poll with nothing pending and no message: never counts. */
    le32_put(regs + CSR_INT, 0);
    for (unsigned i = 0; i < 3 * IWL_STORM_EMPTY_ROUNDS; i++)
        iwl_irq_rearm(d, false, t);
    KCHECK_EQ(d->storm_empty, 0u);
    /* Empty rounds spread over seconds stay under the bound (the window
     * is fixed: each second starts again); the peak is kept. */
    for (unsigned s = 0; s < 4; s++)
        for (unsigned i = 0; i < IWL_STORM_EMPTY_ROUNDS / 2; i++)
            storm_round(d, regs, false, t + 1000 * (s + 1));
    KCHECK_EQ(d->storm_trips, 0u);
    KCHECK_EQ(d->hw.empty_rounds_peak, IWL_STORM_EMPTY_ROUNDS / 2);    /* the 2nd second: all */
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), (uint32_t)IWL_INT_WANTED);

    /* The storm: a stuck cause, nothing to do, all within one second. */
    t += 10000;
    KCHECK(storm_until_trip(d, regs, t, 2 * IWL_STORM_EMPTY_ROUNDS));
    KCHECK_EQ(d->storm_trips, 1u);
    KCHECK_EQ(d->hw.empty_rounds_peak, (uint32_t)IWL_STORM_EMPTY_ROUNDS);
    KCHECK(!d->hw.interrupts);
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), 0u);
    KCHECK_EQ(d->storm_retry_ms, t + IWL_STORM_BACKOFF_MS);
    /* The warning names the registers as the round found them. */
    char *text = kmalloc(WIFI_LOG_SIZE);
    KCHECK(text != NULL);
    if (text != NULL) {
        wifi_log_text(text, WIFI_LOG_SIZE);
        KCHECK(strstr(text, "interrupt storm: 2000 rounds") != NULL);
        KCHECK(strstr(text, "CSR_INT 80000000, CSR_INT_MASK 00000000, "
                            "CSR_FH_INT_STATUS 40000000") != NULL);
        kfree(text);
    }

    /* Polled meanwhile: rounds go on, the mask is never armed, even after
     * a restart's load armed it and set hw.interrupts. A few late
     * messages leave the message interrupt on. */
    uint64_t retry = d->storm_retry_ms;
    le32_put(regs + CSR_INT_MASK, IWL_INT_WANTED);
    d->hw.interrupts = true;
    for (uint64_t now = t + 1000; now < retry; now += 500) {
        storm_round(d, regs, false, now);
        KCHECK_EQ(le32_get(regs + CSR_INT_MASK), 0u);
        KCHECK(!d->hw.interrupts);
    }
    KCHECK_EQ(d->storm_trips, 1u);
    KCHECK(!d->storm_msi_off);
    KCHECK(d->irq);

    /* The retry: interrupts on again; the cause is still stuck, so the
     * guard trips a second time, with twice the back-off. */
    iwl_irq_rearm(d, true, retry);
    KCHECK(d->hw.interrupts);
    KCHECK_EQ(d->storm_retry_ms, 0u);
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), (uint32_t)IWL_INT_WANTED);
    KCHECK(storm_until_trip(d, regs, retry + 1, 2 * IWL_STORM_EMPTY_ROUNDS));
    KCHECK_EQ(d->storm_trips, 2u);
    KCHECK_EQ(d->storm_retry_ms, retry + 1 + 2 * IWL_STORM_BACKOFF_MS);
    KCHECK(!d->hw.interrupts);

    /* The back-off stops growing at IWL_STORM_BACKOFF_MAX_MS. */
    for (unsigned n = 0; n < 12; n++) {
        uint64_t at = d->storm_retry_ms;
        iwl_irq_rearm(d, true, at);
        KCHECK(storm_until_trip(d, regs, at, 2 * IWL_STORM_EMPTY_ROUNDS));
        KCHECK(d->storm_retry_ms - at <= IWL_STORM_BACKOFF_MAX_MS);
    }
    KCHECK_EQ(d->storm_backoff_ms, (uint32_t)IWL_STORM_BACKOFF_MAX_MS);

    /* An hour after the last trip (its back-off included), the next trip
     * starts again at 10 s. */
    uint64_t last = d->storm_last_trip_ms;
    iwl_irq_rearm(d, true, last + IWL_STORM_FORGET_MS);
    KCHECK(d->hw.interrupts);
    KCHECK(storm_until_trip(d, regs, last + IWL_STORM_FORGET_MS, 2 * IWL_STORM_EMPTY_ROUNDS));
    KCHECK_EQ(d->storm_retry_ms, last + IWL_STORM_FORGET_MS + IWL_STORM_BACKOFF_MS);
    KCHECK_EQ(d->storm_backoff_ms, 2u * IWL_STORM_BACKOFF_MS);
    /* ... and not a moment before the hour. */
    last = d->storm_last_trip_ms;
    iwl_irq_rearm(d, true, d->storm_retry_ms);
    KCHECK(storm_until_trip(d, regs, last + IWL_STORM_FORGET_MS - 1,
                            2 * IWL_STORM_EMPTY_ROUNDS));
    KCHECK_EQ(d->storm_retry_ms, last + IWL_STORM_FORGET_MS - 1 + 2 * IWL_STORM_BACKOFF_MS);
    kfree(d);
    kfree(regs);
}

/* K1330: a wanted cause pending at every re-arm with no message at all
 * (an MSI that never fires, the re-arm's own kick bringing the rounds)
 * counts on its own and trips the guard. */
KTEST(iwl_interrupt_storm_guard_counts_a_pending_cause_without_messages)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? storm_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    uint64_t irqs = d->irq_count;
    for (unsigned i = 0; i < 2 * IWL_STORM_EMPTY_ROUNDS && d->storm_trips == 0; i++) {
        (void)iwl_irq_ack(d);
        le32_put(regs + CSR_INT, CSR_INT_FH_RX);
        iwl_irq_rearm(d, false, 5000);
    }
    KCHECK_EQ(d->irq_count, irqs);
    KCHECK_EQ(d->storm_trips, 1u);
    KCHECK(!d->hw.interrupts);
    /* The mask was armed (no handler ran): the log says so. */
    char *text = kmalloc(WIFI_LOG_SIZE);
    KCHECK(text != NULL);
    if (text != NULL) {
        wifi_log_text(text, WIFI_LOG_SIZE);
        KCHECK(strstr(text, "CSR_INT 80000000, CSR_INT_MASK aa000089") != NULL);
        kfree(text);
    }
    kfree(d);
    kfree(regs);
}

/* K1330: messages that go on while polled with the mask off (a storm the
 * mask does not gate) switch the message interrupt off, logged with the
 * count; the retry switches it on again with the same back-off. */
KTEST(iwl_interrupt_storm_guard_switches_off_an_ungated_message)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? storm_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    KCHECK(storm_until_trip(d, regs, 7000, 2 * IWL_STORM_EMPTY_ROUNDS));
    uint64_t retry = d->storm_retry_ms;
    /* A few late messages: not enough. */
    d->irq_count += 3;
    iwl_irq_rearm(d, false, 7100);
    KCHECK(!d->storm_msi_off);
    /* The storm goes on with the mask off. */
    d->irq_count += IWL_STORM_MASKED_MESSAGES;
    iwl_irq_rearm(d, false, 7200);
    KCHECK(d->storm_msi_off);
    KCHECK(!d->irq);
    KCHECK(!d->hw.interrupts);
    char *text = kmalloc(WIFI_LOG_SIZE);
    KCHECK(text != NULL);
    if (text != NULL) {
        wifi_log_text(text, WIFI_LOG_SIZE);
        KCHECK(strstr(text, "1003 messages came with the card's mask off") != NULL);
        kfree(text);
    }
    /* Polled until the retry: off stays off. */
    iwl_irq_rearm(d, false, retry - 1);
    KCHECK(d->storm_msi_off);
    KCHECK(!d->hw.interrupts);
    /* The retry: the message on, the mask armed, interrupts used. */
    le32_put(regs + CSR_INT, 0);
    iwl_irq_rearm(d, true, retry);
    KCHECK(!d->storm_msi_off);
    KCHECK(d->irq && d->irq_proven);
    KCHECK(d->hw.interrupts);
    KCHECK_EQ(d->storm_retry_ms, 0u);
    KCHECK_EQ(le32_get(regs + CSR_INT_MASK), (uint32_t)IWL_INT_WANTED);
    /* Still storming: tripped again, with the doubled back-off. */
    KCHECK(storm_until_trip(d, regs, retry + 1, 2 * IWL_STORM_EMPTY_ROUNDS));
    KCHECK_EQ(d->storm_retry_ms, retry + 1 + 2 * IWL_STORM_BACKOFF_MS);
    kfree(d);
    kfree(regs);
}

/* K1330: op_poll tells the guard when a round took RX buffers: a stuck
 * cause with a frame in every round never trips it; the same cause with
 * nothing in the RX queue does. */
KTEST(iwl_poll_round_with_rx_work_is_not_an_empty_round)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = regs != NULL ? storm_setup(regs) : NULL;
    KCHECK(d != NULL);
    if (d == NULL) {
        kfree(regs);
        return;
    }
    KCHECK(rx_setup(d));
    unsigned card_at = 0;
    for (unsigned i = 0; i < 4 * IWL_STORM_EMPTY_ROUNDS && !d->dead; i++) {
        le32_put(regs + CSR_INT, CSR_INT_FH_RX);
        le32_put(regs + CSR_INT_MASK, 0);
        d->irq_count++;
        uint16_t id = d->rx_free_id[card_at++ & (IWL_RX_BUFFERS - 1)];
        card_returns(d, &id, 1);
        d->hw.ops->poll(&d->hw);
    }
    KCHECK(!d->dead);
    KCHECK_EQ(d->storm_trips, 0u);
    KCHECK(d->hw.interrupts);
    /* Nothing arrives any more: empty rounds, the guard trips (within a
     * few windows of the real clock). */
    for (unsigned i = 0; i < 20 * IWL_STORM_EMPTY_ROUNDS && d->storm_trips == 0; i++) {
        le32_put(regs + CSR_INT, CSR_INT_FH_RX);
        le32_put(regs + CSR_INT_MASK, 0);
        d->irq_count++;
        d->hw.ops->poll(&d->hw);
    }
    KCHECK_EQ(d->storm_trips, 1u);
    KCHECK(!d->hw.interrupts);
    iwl_trans_free(d);
    kfree(d);
    kfree(regs);
}

/*
 * K399: the power-saving and rate-scaling commands as sent - their
 * layouts as Linux's iwlwifi writes them (fw/api/power.h, fw/api/rs.h),
 * the rates the AP offers turned into the firmware's bitmap, the rate a
 * TX command names, and the rates the firmware reports turned back.
 */
KTEST(iwl_power_and_rate_commands_layout)
{
    uint8_t c[64];
    KCHECK_EQ(iwl_build_device_power(c, true), 4);
    KCHECK_EQ(le16_get(c), 1);                          /* POWER_SAVE_ENA */
    KCHECK_EQ(le16_get(c + 2), 0);
    KCHECK_EQ(iwl_build_device_power(c, false), 4);
    KCHECK_EQ(le16_get(c), 0);                          /* CAM */

    struct wifi_bss bss;
    memset(&bss, 0, sizeof bss);
    bss.channel = 6;
    bss.beacon_interval = 100;
    bss.dtim_period = 3;
    /* Version 3: 20 bytes. On: save + PM + SMPS, 100 ms timeouts, the
     * keep-alive at its 25 s minimum (3 DTIMs are 0.92 s). */
    KCHECK_EQ(iwl_build_mac_power(c, 3, 0, true, &bss), 20);
    KCHECK_EQ(le32_get(c), 0);                          /* MAC id */
    KCHECK_EQ(le16_get(c + 4), 0x4003);
    KCHECK_EQ(le16_get(c + 6), 25);
    KCHECK_EQ(le32_get(c + 8), 100000);
    KCHECK_EQ(le32_get(c + 12), 100000);
    KCHECK_EQ(c[16] | c[17] | c[18] | c[19], 0);        /* no LPRX, DTIM skip, U-APSD */
    KCHECK_EQ(iwl_build_mac_power(c, 3, 0, false, &bss), 20);
    KCHECK_EQ(le16_get(c + 4), 0);                      /* off: always awake */
    KCHECK_EQ(le16_get(c + 6), 25);                     /* the keep-alive still set */
    KCHECK_EQ(le32_get(c + 8), 0);
    /* A long DTIM interval: 3 x 10 x 1000 TU = 30.72 s, rounded up. */
    bss.dtim_period = 10;
    bss.beacon_interval = 1000;
    KCHECK_EQ(iwl_build_mac_power(c, 4, 1, true, &bss), 20);
    KCHECK_EQ(le32_get(c), 1);
    KCHECK_EQ(le16_get(c + 6), 31);
    /* Versions below 3 (and none listed): the 40-byte layout. */
    KCHECK_EQ(iwl_build_mac_power(c, 2, 0, true, &bss), 40);
    KCHECK_EQ(le16_get(c + 4), 0x4003);
    KCHECK_EQ(le32_get(c + 8), 100000);
    KCHECK_EQ(le32_get(c + 16), 50000);
    KCHECK_EQ(iwl_build_mac_power(c, 0, 0, true, NULL), 40);
    KCHECK_EQ(le16_get(c + 6), 25);

    /* The AP's rates (500 kb/s, bit 7 basic) as rate indices. */
    static const uint8_t g[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24,
                                 0x30, 0x48, 0x60, 0x6c };
    memcpy(bss.rates, g, sizeof g);
    bss.rate_count = sizeof g;
    bss.channel = 6;
    KCHECK_EQ(iwl_legacy_rates(&bss), 0xFFF);
    bss.channel = 36;                                   /* 5 GHz: no CCK */
    KCHECK_EQ(iwl_legacy_rates(&bss), 0xFF0);
    static const uint8_t a[] = { 0x8c, 0x12, 0x98, 0xFF, 0xFA, 0x7F };
    memcpy(bss.rates, a, sizeof a);
    bss.rate_count = sizeof a;                          /* + selectors, nonsense */
    KCHECK_EQ(iwl_legacy_rates(&bss), 0x070);           /* 6, 9, 12 Mb/s */
    bss.rate_count = 0;
    KCHECK_EQ(iwl_legacy_rates(&bss), 0);

    /* TLC_MNG_CONFIG per version: non-HT, 20 MHz, chains A+B, rates. */
    KCHECK_EQ(iwl_build_tlc_config(c, 4, 0, 0, 0x3, 0x0FF0), 28);
    KCHECK_EQ(c[0], 0);                                 /* sta_id */
    KCHECK_EQ(c[4], 0);                                 /* 20 MHz */
    KCHECK_EQ(c[5], 0);                                 /* non-HT */
    KCHECK_EQ(c[6], 3);
    KCHECK_EQ(le16_get(c + 10), 0x0FF0);
    KCHECK_EQ(le16_get(c + 24), 0);                     /* no A-MSDU */
    KCHECK_EQ(iwl_build_tlc_config(c, 3, 2, 0, 0x2, 0x00F), 28);
    KCHECK_EQ(c[0], 2);
    KCHECK_EQ(c[6], 2);
    KCHECK_EQ(c[7], 0);                                 /* amsdu */
    KCHECK_EQ(le16_get(c + 10), 0x00F);
    KCHECK_EQ(iwl_build_tlc_config(c, 0, 0, 0, 0x1, 0x00F), 24);
    KCHECK_EQ(iwl_build_tlc_config(c, 6, 0, 5, 0x1, 0x0FF0), 44);
    KCHECK_EQ(le32_get(c), 1);                          /* station mask */
    KCHECK_EQ(le32_get(c + 4), 5);                      /* PHY */
    KCHECK_EQ(c[10], 1);
    KCHECK_EQ(le16_get(c + 14), 0x0FF0);
    KCHECK_EQ(iwl_build_tlc_config(c, 5, 0, 0, 0x3, 0xFFF), 0);     /* no layout known */
    KCHECK_EQ(iwl_build_tlc_config(c, 7, 0, 0, 0x3, 0xFFF), 0);

    /* Rates reported (format 2) back to Mb/s. */
    KCHECK_EQ(iwl_rate_100kbps(0x000), 10);
    KCHECK_EQ(iwl_rate_100kbps(0x003), 110);
    KCHECK_EQ(iwl_rate_100kbps(0x100), 60);
    KCHECK_EQ(iwl_rate_100kbps(0x4107), 540);
    KCHECK_EQ(iwl_rate_100kbps(0x200), 0);              /* HT: not a legacy rate */

    /* A TX command's rate: management fixed and lowest, EAPOL fixed 12
     * Mb/s and urgent, data fixed 12 Mb/s - or the firmware's choice. */
    uint8_t f[WLAN_HDR_LEN + 8];
    memset(f, 0, sizeof f);
    uint32_t rate, flags;
    f[0] = WLAN_MGMT_AUTH;
    iwl_tx_rate(f, sizeof f, true, 0x3, true, &rate, &flags);
    KCHECK_EQ(rate, 2u << 14);                          /* CCK 1 Mb/s, antenna B */
    KCHECK_EQ(flags, IWL_TX_FLAG_CMD_RATE | IWL_TX_FLAG_ENCRYPT_DIS);
    iwl_tx_rate(f, sizeof f, false, 0x1, true, &rate, &flags);
    KCHECK_EQ(rate, (1u << 14) | (1u << 8));            /* OFDM 6 Mb/s, antenna A */
    f[0] = WLAN_DATA;
    static const uint8_t eapol[8] = { 0xAA, 0xAA, 0x03, 0, 0, 0, 0x88, 0x8E };
    memcpy(f + WLAN_HDR_LEN, eapol, 8);
    iwl_tx_rate(f, sizeof f, true, 0x3, true, &rate, &flags);
    KCHECK_EQ(rate, (2u << 14) | (1u << 8) | 2);        /* 12 Mb/s */
    KCHECK_EQ(flags, IWL_TX_FLAG_CMD_RATE | IWL_TX_FLAG_ENCRYPT_DIS | IWL_TX_FLAG_HIGH_PRI);
    f[WLAN_HDR_LEN + 7] = 0x00;                         /* IPv4: ordinary data */
    iwl_tx_rate(f, sizeof f, true, 0x3, false, &rate, &flags);
    KCHECK_EQ(rate, (2u << 14) | (1u << 8) | 2);
    KCHECK_EQ(flags, IWL_TX_FLAG_CMD_RATE | IWL_TX_FLAG_ENCRYPT_DIS);
    iwl_tx_rate(f, sizeof f, true, 0x3, true, &rate, &flags);
    KCHECK_EQ(rate, 0u);                                /* the firmware's choice */
    KCHECK_EQ(flags, IWL_TX_FLAG_ENCRYPT_DIS);
}

/*
 * K399, the commands in order (the stand-in firmware of the leave test
 * records them): power saving on sends DEVICE_POWER then the MAC's power
 * table, off the other way round; never on without a station; leaving
 * wakes the radio before anything else. Rate scaling is set up after
 * association when the firmware has it (TLC offload), not otherwise.
 */
KTEST(iwl_power_save_and_rate_scaling_commands_in_order)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    struct iwl *d = kzalloc(sizeof *d);
    KCHECK(regs != NULL && d != NULL);
    if (regs == NULL || d == NULL) {
        kfree(regs);
        kfree(d);
        return;
    }
    KCHECK(leave_setup(d, regs, 0));
    d->bss.beacon_interval = 100;
    d->bss.dtim_period = 1;
    KCHECK_EQ(iwl_wifi_ops.power_save(&d->hw, true), 0);
    KCHECK(d->ps_on);
    int dev = find_cmd(0x1, 0x77), mac = find_cmd(0x1, 0xa9);
    KCHECK(dev >= 0 && mac > dev);
    KCHECK_EQ(leave_log.length[dev], 4);
    KCHECK_EQ(le16_get(leave_log.data[dev]), 1);
    KCHECK_EQ(leave_log.length[mac], 40);               /* no versions listed: v2 */
    KCHECK_EQ(le16_get(leave_log.data[mac] + 4), 0x4003);

    leave_log.count = 0;
    KCHECK_EQ(iwl_wifi_ops.power_save(&d->hw, false), 0);
    KCHECK(!d->ps_on);
    dev = find_cmd(0x1, 0x77);
    mac = find_cmd(0x1, 0xa9);
    KCHECK(mac >= 0 && dev > mac);
    KCHECK_EQ(le16_get(leave_log.data[mac] + 4), 0);
    KCHECK_EQ(le16_get(leave_log.data[dev]), 0);

    /* Leaving while dozing: awake first, then the leave's own steps. */
    KCHECK_EQ(iwl_wifi_ops.power_save(&d->hw, true), 0);
    leave_log.count = 0;
    iwl_wifi_ops.leave(&d->hw);
    KCHECK(!d->ps_on && !d->tlc);
    mac = find_cmd(0x1, 0xa9);
    int session = find_cmd(0x3, 0x05);
    KCHECK(mac >= 0 && session > mac);
    /* No station: power saving can't be switched on. */
    leave_log.count = 0;
    KCHECK_EQ(iwl_wifi_ops.power_save(&d->hw, true), -ENOTCONN);
    KCHECK_EQ(leave_log.count, 0u);
    KCHECK(!d->ps_on);

    /* Rate scaling after association: only with the firmware's TLC. */
    struct wifi_bss bss;
    memset(&bss, 0, sizeof bss);
    bss.channel = 6;
    static const uint8_t g[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
    memcpy(bss.rates, g, sizeof g);
    bss.rate_count = sizeof g;
    KCHECK(leave_setup(d, regs, 0));
    d->tx_ant = 0x2;
    KCHECK_EQ(iwl_wifi_ops.associated(&d->hw, &bss, 1), 0);
    KCHECK(find_cmd(0x5, 0x0f) < 0);
    KCHECK(!d->tlc);
    iwl_wifi_ops.leave(&d->hw);
    KCHECK(leave_setup(d, regs, 0));
    d->tx_ant = 0x2;
    d->fw.capa[IWL_CAPA_TLC_OFFLOAD / 32] |= 1u << (IWL_CAPA_TLC_OFFLOAD % 32);
    KCHECK_EQ(iwl_wifi_ops.associated(&d->hw, &bss, 1), 0);
    int tlc = find_cmd(0x5, 0x0f);
    KCHECK(tlc >= 0);
    KCHECK(d->tlc);
    KCHECK_EQ(leave_log.length[tlc], 24);               /* no versions listed: v0-2 */
    KCHECK_EQ(leave_log.data[tlc][6], 2);               /* chain B */
    KCHECK_EQ(le16_get(leave_log.data[tlc] + 10), 0x0FF);
    iwl_wifi_ops.leave(&d->hw);
    KCHECK(!d->tlc);
    KCHECK_EQ(d->dma_pages, 0);
    kfree(d);
    kfree(regs);
}
