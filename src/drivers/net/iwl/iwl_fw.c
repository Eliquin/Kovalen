/*
 * iwl_fw.c - reading Intel Wi-Fi firmware files and choosing one. See
 * iwl_fw.h for the format.
 *
 * The file comes from the boot medium and is trusted no more than any
 * other input: every length is checked before it is used, and a file
 * that doesn't add up is refused with a reason (which ends up in the
 * Wi-Fi log and the network flyout).
 */
#include "drivers/net/iwl/iwl_fw.h"
#include "net/wifi/ieee80211.h"
#include "lib/format.h"
#include "lib/string.h"

static int refuse(char *why, size_t size, const char *text, uint32_t a, uint32_t b)
{
    if (why != NULL && size > 0)
        ksnprintf(why, size, text, a, b);
    return -1;
}

int iwl_fw_parse(const uint8_t *data, size_t size, struct iwl_fw *out, char *why, size_t why_size)
{
    memset(out, 0, sizeof *out);
    if (data == NULL || size < IWL_FW_HEADER_SIZE)
        return refuse(why, why_size, "the file is too short (%u bytes)", (uint32_t)size, 0);
    if (le32_get(data) != 0 || le32_get(data + 4) != IWL_FW_MAGIC)
        return refuse(why, why_size, "not an Intel firmware file (magic %08x)",
                      le32_get(data + 4), 0);
    size_t n = 0;
    while (n < 64 && data[8 + n] != 0 && data[8 + n] >= 0x20 && data[8 + n] < 0x7F) {
        out->human[n] = (char)data[8 + n];
        n++;
    }
    out->human[n] = '\0';
    out->version = le32_get(data + 72);

    /* Which kind of section comes next: 0 lmac, 1 umac, 2 paging. */
    unsigned kind = 0;
    size_t at = IWL_FW_HEADER_SIZE;
    while (at < size) {
        if (size - at < 8)
            return refuse(why, why_size, "a broken entry at byte %u", (uint32_t)at, 0);
        uint32_t type = le32_get(data + at);
        uint32_t length = le32_get(data + at + 4);
        const uint8_t *value = data + at + 8;
        if (length > size - at - 8)
            return refuse(why, why_size, "entry type %u runs past the end (%u bytes)", type,
                          length);
        switch (type) {
        case IWL_TLV_SEC_RT: {
            if (length < 4)
                return refuse(why, why_size, "a firmware section without an address", 0, 0);
            uint32_t address = le32_get(value);
            if (address == IWL_SEC_SEPARATOR_CPU || address == IWL_SEC_SEPARATOR_PAGING) {
                if (kind >= 2)
                    return refuse(why, why_size, "too many section separators", 0, 0);
                kind++;
                break;
            }
            struct iwl_fw_section *list = kind == 0 ? out->lmac : kind == 1 ? out->umac
                                                                            : out->paging;
            unsigned *count = kind == 0 ? &out->lmac_count : kind == 1 ? &out->umac_count
                                                                       : &out->paging_count;
            if (*count >= IWL_FW_MAX_SECTIONS)
                return refuse(why, why_size, "more than %u firmware sections", IWL_FW_MAX_SECTIONS,
                              0);
            if (length == 4)
                return refuse(why, why_size, "an empty firmware section at %08x", address, 0);
            list[*count].address = address;
            list[*count].data = value + 4;
            list[*count].size = length - 4;
            (*count)++;
            out->image_bytes += length - 4;
            break;
        }
        case IWL_TLV_PHY_SKU:
            if (length >= 4)
                out->phy_sku = le32_get(value);
            break;
        case IWL_TLV_NUM_OF_CPU:
            if (length >= 4)
                out->num_cpus = le32_get(value);
            break;
        case IWL_TLV_N_SCAN_CHANNELS:
            if (length >= 4)
                out->n_scan_channels = le32_get(value);
            break;
        case IWL_TLV_FW_VERSION:
            if (length >= 12) {
                out->major = le32_get(value);
                out->minor = le32_get(value + 4);
                out->local = le32_get(value + 8);
            }
            break;
        case IWL_TLV_API_CHANGES:
        case IWL_TLV_CAPABILITIES:
            if (length >= 8) {
                uint32_t index = le32_get(value);
                uint32_t *words = type == IWL_TLV_CAPABILITIES ? out->capa : out->api;
                if (index < IWL_FW_CAPA_WORDS)
                    words[index] = le32_get(value + 4);
            }
            break;
        case IWL_TLV_CMD_VERSIONS:
            if (length % 4 != 0)
                return refuse(why, why_size, "a broken command version list (%u bytes)", length,
                              0);
            out->cmd_versions = value;
            out->cmd_version_count = length / 4;
            break;
        default:
            break;
        }
        at += 8 + (((size_t)length + 3) & ~(size_t)3);
    }
    if (out->lmac_count == 0 || out->umac_count == 0)
        return refuse(why, why_size, "no firmware code in the file (%u + %u sections)",
                      out->lmac_count, out->umac_count);
    if (kind < 1)
        return refuse(why, why_size, "the firmware has no LMAC/UMAC separator", 0, 0);
    return 0;
}

bool iwl_fw_has_capa(const struct iwl_fw *fw, unsigned bit)
{
    return bit < 32 * IWL_FW_CAPA_WORDS && (fw->capa[bit / 32] >> (bit % 32) & 1);
}

bool iwl_fw_has_api(const struct iwl_fw *fw, unsigned bit)
{
    return bit < 32 * IWL_FW_CAPA_WORDS && (fw->api[bit / 32] >> (bit % 32) & 1);
}

static const uint8_t *find_cmd(const struct iwl_fw *fw, uint8_t group, uint8_t id)
{
    for (size_t i = 0; i < fw->cmd_version_count; i++) {
        const uint8_t *e = fw->cmd_versions + 4 * i;
        if (e[0] == id && e[1] == group)
            return e;
    }
    return NULL;
}

unsigned iwl_fw_cmd_version(const struct iwl_fw *fw, uint8_t group, uint8_t id, unsigned fallback)
{
    const uint8_t *e = find_cmd(fw, group, id);
    return e != NULL && e[2] != 0 && e[2] != 99 ? e[2] : fallback;    /* 99: "unknown" */
}

unsigned iwl_fw_notif_version(const struct iwl_fw *fw, uint8_t group, uint8_t id,
                              unsigned fallback)
{
    const uint8_t *e = find_cmd(fw, group, id);
    return e != NULL && e[3] != 0 && e[3] != 99 ? e[3] : fallback;
}

/* ---------------------------------------------------------- the name -- */

/* CSR_HW_REV: bits 4-15 the MAC type, bits 0-3 the stepping (0 = A, 1 =
 * B ...). CSR_HW_RF_ID: bits 12-23 the radio type, 8-11 its stepping, bit
 * 28 "CDB" (two radios). */
#define MAC_TYPE(rev)   (((rev) >> 4) & 0xFFF)
#define MAC_STEP(rev)   ((rev) & 0xF)
#define RF_TYPE(id)     (((id) >> 12) & 0xFFF)
#define RF_CDB(id)      (((id) >> 28) & 1)

#define MAC_TYPE_QU     0x33
#define MAC_TYPE_QUZ    0x35
#define MAC_TYPE_QNJ    0x36
#define RF_TYPE_JF2     0x105
#define RF_TYPE_JF1     0x108
#define RF_TYPE_HR2     0x10A
#define RF_TYPE_HR1     0x10C

const char *iwl_mac_type_name(uint32_t hw_rev)
{
    switch (MAC_TYPE(hw_rev)) {
    case MAC_TYPE_QU:  return "Qu";
    case MAC_TYPE_QUZ: return "QuZ";
    case MAC_TYPE_QNJ: return "QnJ";
    default:           return "unknown";
    }
}

const char *iwl_rf_type_name(uint32_t rf_id)
{
    switch (RF_TYPE(rf_id)) {
    case RF_TYPE_HR2: return "HR2 (Wi-Fi 6, 2x2)";
    case RF_TYPE_HR1: return "HR1 (Wi-Fi 6, 1x1)";
    case RF_TYPE_JF1: return "JF1 (Wi-Fi 5)";
    case RF_TYPE_JF2: return "JF2 (Wi-Fi 5)";
    case 0:           return "none (blank)";
    default:          return "unknown";
    }
}

bool iwl_fw_name_prefix(uint32_t hw_rev, uint32_t rf_id, char *out, size_t size)
{
    const char *mac;
    char mac_step = (char)('a' + MAC_STEP(hw_rev));
    switch (MAC_TYPE(hw_rev)) {
    case MAC_TYPE_QU:
        mac = "Qu";
        break;
    case MAC_TYPE_QUZ:
        mac = "QuZ";
        mac_step = 'a';                 /* every QuZ uses the A0 firmware */
        break;
    default:
        ksnprintf(out, size, "MAC type 0x%x (hardware revision 0x%08x) is not one Kovalen knows",
                  MAC_TYPE(hw_rev), hw_rev);
        return false;
    }
    const char *rf;
    switch (RF_TYPE(rf_id)) {
    case RF_TYPE_HR1:
    case RF_TYPE_HR2:
        rf = "hr";
        break;
    case RF_TYPE_JF1:
    case RF_TYPE_JF2:
        rf = "jf";
        break;
    default:
        ksnprintf(out, size, "radio type 0x%x (RF id 0x%08x) is not one Kovalen knows",
                  RF_TYPE(rf_id), rf_id);
        return false;
    }
    /* Both radios use their B-step firmware, whatever their stepping. */
    ksnprintf(out, size, "iwlwifi-%s-%c0-%s%s-b0", mac, mac_step, rf, RF_CDB(rf_id) ? "4" : "");
    return true;
}
