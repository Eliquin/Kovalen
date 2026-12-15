/*
 * iwl_fw.h - Intel Wi-Fi firmware files: which one a card needs, and what
 * is inside.
 *
 * THE FILE ("iwlwifi-QuZ-a0-hr-b0-77.ucode", from linux-firmware)
 * Not a program Kovalen runs: the card's own processors run it. The file
 * starts with an 88-byte header -
 *     0   le32  0
 *     4   le32  magic 0x0a4c5749 ("IWL\n")
 *     8   char  human readable version [64]
 *     72  le32  version, 76 le32 build number, 80 le64 ignored
 * and then a list of TLVs (type, length, value), each padded to 4 bytes:
 *     le32 type, le32 length, `length` bytes.
 * The TLVs Kovalen reads:
 *     19  SEC_RT         one piece of the firmware: le32 address in the
 *                        card's memory, then the bytes. In order: the LMAC
 *                        pieces, a separator (address 0xFFFFCCCC), the
 *                        UMAC pieces, a separator (0xAAAABBBB), the paging
 *                        pieces (code the UMAC swaps in from our RAM).
 *     23  PHY_SKU        which antennas exist (bits 16-19 TX, 20-23 RX)
 *     27  NUM_OF_CPU     2 for these cards (LMAC and UMAC)
 *     29  API_CHANGES    {le32 index, le32 bits}: 32 API flags at a time
 *     30  CAPABILITIES   {le32 index, le32 bits}: 32 capabilities at a time
 *     31  N_SCAN_CHANNELS how many channels one scan request can list
 *     36  FW_VERSION     le32 major, minor, local
 *     48  CMD_VERSIONS   {u8 command, u8 group, u8 cmd_ver, u8 notif_ver}...
 *                        the version of each command this firmware speaks
 * Anything else (debug settings, ...) is skipped.
 *
 * WHICH FILE
 * The name is built from two registers of the card (see iwl_regs.h):
 * CSR_HW_REV says which MAC ("Qu", "QuZ") and its stepping, CSR_HW_RF_ID
 * which radio ("hr" for the AX201's HR2) - exactly as Linux names them,
 * so the files of linux-firmware fit. The trailing number is the
 * firmware API; Kovalen speaks 77 (and tries a few older ones).
 */
#ifndef DRIVERS_NET_IWL_IWL_FW_H
#define DRIVERS_NET_IWL_IWL_FW_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define IWL_FW_MAGIC            0x0a4c5749u
#define IWL_FW_HEADER_SIZE      88
#define IWL_FW_MAX_SECTIONS     64      /* per kind (lmac / umac / paging)     */
#define IWL_FW_CAPA_WORDS       4       /* 128 capability / API bits           */

#define IWL_TLV_SEC_RT          19
#define IWL_TLV_PHY_SKU         23
#define IWL_TLV_NUM_OF_CPU      27
#define IWL_TLV_API_CHANGES     29
#define IWL_TLV_CAPABILITIES    30
#define IWL_TLV_N_SCAN_CHANNELS 31
#define IWL_TLV_FW_VERSION      36
#define IWL_TLV_CMD_VERSIONS    48

#define IWL_SEC_SEPARATOR_CPU   0xFFFFCCCCu
#define IWL_SEC_SEPARATOR_PAGING 0xAAAABBBBu

/* Capability bits Kovalen looks at (Linux's numbering). */
#define IWL_CAPA_LAR_SUPPORT    1
#define IWL_CAPA_UMAC_SCAN      2
#define IWL_CAPA_TLC_OFFLOAD    43      /* the firmware does rate scaling   */
#define IWL_CAPA_ULTRA_HB       48      /* 6 GHz channel lists              */
#define IWL_CAPA_LAR_MULTI_MCC  29
#define IWL_CAPA_MCC_11AX       89      /* MCC_UPDATE answers in version 4  */
#define IWL_CAPA_MLD_API        110     /* MAC/LINK/STA_CONFIG commands      */

struct iwl_fw_section {
    const uint8_t *data;
    uint32_t       size;
    uint32_t       address;             /* where it goes in the card        */
};

struct iwl_fw {
    char     human[65];                 /* "release/core74::3cda2a2c"       */
    uint32_t version;                   /* header: the API number (77)      */
    uint32_t major, minor, local;       /* FW_VERSION                       */
    struct iwl_fw_section lmac[IWL_FW_MAX_SECTIONS];
    struct iwl_fw_section umac[IWL_FW_MAX_SECTIONS];
    struct iwl_fw_section paging[IWL_FW_MAX_SECTIONS];
    unsigned lmac_count, umac_count, paging_count;
    size_t   image_bytes;               /* all sections together            */
    uint32_t capa[IWL_FW_CAPA_WORDS];
    uint32_t api[IWL_FW_CAPA_WORDS];
    uint32_t phy_sku;                   /* 0 if absent                      */
    uint32_t n_scan_channels;
    uint32_t num_cpus;
    const uint8_t *cmd_versions;        /* 4 bytes each, inside the file    */
    size_t   cmd_version_count;
};

/* Read a firmware file. 0, or -1 with the reason in why[size]. The
 * sections point into `data`, which must stay. */
int  iwl_fw_parse(const uint8_t *data, size_t size, struct iwl_fw *out, char *why, size_t why_size);
bool iwl_fw_has_capa(const struct iwl_fw *fw, unsigned bit);
bool iwl_fw_has_api(const struct iwl_fw *fw, unsigned bit);
/* The version of command (group, id) in CMD_VERSIONS, or `fallback`. */
unsigned iwl_fw_cmd_version(const struct iwl_fw *fw, uint8_t group, uint8_t id, unsigned fallback);
unsigned iwl_fw_notif_version(const struct iwl_fw *fw, uint8_t group, uint8_t id, unsigned fallback);

/* The start of the firmware file name for a card, from its CSR_HW_REV
 * and CSR_HW_RF_ID: "iwlwifi-QuZ-a0-hr-b0". False (and a reason in out)
 * for a MAC or radio Kovalen doesn't know. */
bool iwl_fw_name_prefix(uint32_t hw_rev, uint32_t rf_id, char *out, size_t size);
/* Words for the log: "QuZ", "HR2". */
const char *iwl_mac_type_name(uint32_t hw_rev);
const char *iwl_rf_type_name(uint32_t rf_id);

/* The firmware API versions Kovalen can drive, newest first. */
#define IWL_FW_API_MAX 77
#define IWL_FW_API_MIN 72

#endif
