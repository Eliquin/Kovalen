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
#include "test/ktest.h"
#include "drivers/net/iwl/iwl.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/programs.h"
#include "net/wifi/ieee80211.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/string.h"

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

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
    size_t n = iwl_build_scan(c, mac, flags, NULL, 0, false, &channels);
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

    n = iwl_build_scan(c, mac, flags, (const uint8_t *)"Home", 4, false, &channels);
    KCHECK_EQ(c[1132], WLAN_EID_SSID);
    KCHECK_EQ(c[1133], 4);
    KCHECK(memcmp(c + 1134, "Home", 4) == 0);
    KCHECK_EQ(le32_get(c + 44 + 4), 1);            /* channel asks for SSID 0 */
    KCHECK(le16_get(c + 8) & (1u << 6));

    n = iwl_build_scan(c, mac, flags, NULL, 0, true, &channels);
    KCHECK(le16_get(c + 8) & (1u << 11));          /* forced passive */
    memset(flags, 0, sizeof flags);
    iwl_build_scan(c, mac, flags, NULL, 0, false, &channels);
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
    uint64_t pages = free_pages();
    for (int fill = 0; fill < 2; fill++) {
        memset(regs, fill ? 0xFF : 0x00, FAKE_SIZE);
        uint64_t start = timer_uptime_ms();
        const char *problem = iwl_test_start(regs);
        KCHECK(problem != NULL);
        KCHECK(strstr(problem, fill ? "does not answer" : "clock") != NULL);
        KCHECK(timer_uptime_ms() - start < 1000);
    }
    KCHECK_EQ(free_pages(), pages);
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
    uint64_t pages = free_pages();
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
    KCHECK_EQ(free_pages(), pages);                 /* ... and all given back */

    /* Radio switched off: refused before any memory is taken. */
    memset(regs, 0, FAKE_SIZE);
    le32_put(regs + CSR_GP_CNTRL, GP_CNTRL_MAC_CLOCK_READY);
    problem = iwl_test_boot(regs, &fw, &used, &built);
    KCHECK(problem != NULL && strstr(problem, "switched off") != NULL);
    KCHECK_EQ(used, 0);
    KCHECK_EQ(free_pages(), pages);
    kfree(regs);
}
