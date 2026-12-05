/*
 * bss.c - reading beacons and probe responses: what a network is called,
 * where it is, how loud, and how it is secured. See wifi.h.
 *
 * A beacon (or probe response) body is 12 fixed bytes - the AP's clock
 * (TSF, 8), the beacon interval (2), the capabilities (2) - and then the
 * information elements. Everything comes from the air, from anyone: every
 * length is checked before it is used, and a frame that doesn't add up is
 * ignored as a whole.
 *
 * SECURITY, from the elements:
 *   RSN element (48)       WPA2/WPA3: lists the group cipher, the pairwise
 *                          ciphers, the key management ("AKM") suites and
 *                          capabilities. LearnOS does AKM 2 (PSK) with
 *                          CCMP, without required management frame
 *                          protection (802.11w).
 *   WPA element (221, 00-50-F2 type 1)   the old WPA (TKIP): not supported
 *   only the Privacy bit   WEP: not supported (and broken)
 *   nothing                an open network
 */
#include "net/wifi/wifi.h"
#include "net/wifi/ieee80211.h"
#include "lib/string.h"

const uint8_t *wifi_find_ie(const uint8_t *ies, size_t length, uint8_t id)
{
    size_t at = 0;
    while (at + 2 <= length) {
        size_t n = ies[at + 1];
        if (at + 2 + n > length)
            return NULL;                /* runs off the end */
        if (ies[at] == id)
            return ies + at;
        at += 2 + n;
    }
    return NULL;
}

static uint32_t suite(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* An RSN element (id, length, body). Fills in the security fields. */
static void parse_rsn(const uint8_t *ie, struct wifi_bss *b)
{
    size_t n = ie[1];
    const uint8_t *p = ie + 2;
    b->security = NET_WIFI_SEC_OTHER;
    b->supported = false;
    if (n < 2 || le16_get(p) != 1)
        return;                         /* version 1 is the only one */
    if (n <= sizeof b->rsn_ie - 2) {
        memcpy(b->rsn_ie, ie, n + 2);
        b->rsn_ie_len = (uint8_t)(n + 2);
    }
    /* Defaults when the element stops early (802.11 9.4.2.24). */
    uint32_t group = RSN_CIPHER_CCMP;
    bool pairwise_ccmp = true, pairwise_any = true;
    bool psk = true, sae = false, enterprise = false, other_akm = false;
    uint16_t caps = 0;
    size_t at = 2;
    if (at + 4 <= n) {
        group = suite(p + at);
        at += 4;
    }
    if (at + 2 <= n) {
        size_t count = le16_get(p + at);
        at += 2;
        if (count == 0 || at + 4 * count > n)
            return;
        pairwise_ccmp = false;
        pairwise_any = count > 0;
        for (size_t i = 0; i < count; i++, at += 4)
            if (suite(p + at) == RSN_CIPHER_CCMP)
                pairwise_ccmp = true;
    }
    if (at + 2 <= n) {
        size_t count = le16_get(p + at);
        at += 2;
        if (count == 0 || at + 4 * count > n)
            return;
        psk = false;
        for (size_t i = 0; i < count; i++, at += 4) {
            uint32_t akm = suite(p + at);
            if (akm == RSN_AKM_PSK)
                psk = true;
            else if (akm == RSN_AKM_SAE || akm == RSN_AKM_FT_SAE)
                sae = true;
            else if (akm == RSN_AKM_8021X || akm == RSN_AKM_8021X_SHA256 ||
                     akm == RSN_AKM_8021X_SUITE_B)
                enterprise = true;
            else
                other_akm = true;
        }
    }
    if (at + 2 <= n)
        caps = le16_get(p + at);
    b->group_cipher = group;
    b->pairwise_cipher = pairwise_ccmp ? RSN_CIPHER_CCMP : 0;
    b->rsn_capabilities = caps;
    if (psk)
        b->security = NET_WIFI_SEC_WPA2_PSK;
    else if (sae)
        b->security = NET_WIFI_SEC_WPA3_SAE;
    else if (enterprise)
        b->security = NET_WIFI_SEC_ENTERPRISE;
    else
        b->security = NET_WIFI_SEC_OTHER;
    (void)other_akm;
    b->supported = psk && pairwise_any && pairwise_ccmp && group == RSN_CIPHER_CCMP &&
                   !(caps & RSN_CAP_MFPR) && b->rsn_ie_len > 0;
}

static bool is_wpa1(const uint8_t *ies, size_t length)
{
    size_t at = 0;
    while (at + 2 <= length) {
        size_t n = ies[at + 1];
        if (at + 2 + n > length)
            return false;
        const uint8_t *e = ies + at;
        if (e[0] == WLAN_EID_VENDOR && n >= 4 && e[2] == 0x00 && e[3] == 0x50 &&
            e[4] == 0xF2 && e[5] == 0x01)
            return true;
        at += 2 + n;
    }
    return false;
}

bool wifi_parse_bss(const uint8_t *frame, size_t length, int signal_dbm, unsigned channel,
                    struct wifi_bss *out)
{
    if (length < WLAN_HDR_LEN + 12)
        return false;
    uint8_t subtype = frame[0] & (WLAN_FC_TYPE_MASK | WLAN_FC_SUBTYPE_MASK);
    if (subtype != WLAN_MGMT_BEACON && subtype != WLAN_MGMT_PROBE_RESP)
        return false;
    const uint8_t *body = frame + WLAN_HDR_LEN;
    const uint8_t *ies = body + 12;
    size_t ies_length = length - WLAN_HDR_LEN - 12;

    /* The elements must add up exactly (allowing a stray byte or two of
     * padding that some APs leave at the end). */
    size_t at = 0;
    while (at + 2 <= ies_length) {
        size_t n = ies[at + 1];
        if (at + 2 + n > ies_length)
            return false;
        at += 2 + n;
    }

    memset(out, 0, sizeof *out);
    memcpy(out->bssid, frame + 16, 6);
    out->tsf = le64_get(body);
    out->beacon_interval = le16_get(body + 8);
    out->capability = le16_get(body + 10);
    if (signal_dbm < -127)
        signal_dbm = -127;
    if (signal_dbm > 0)
        signal_dbm = 0;
    out->signal_dbm = (int8_t)signal_dbm;
    out->channel = (uint8_t)channel;
    if (!(out->capability & WLAN_CAP_ESS) || (out->capability & WLAN_CAP_IBSS))
        return false;                   /* ad-hoc / mesh: not for us */

    const uint8_t *e = wifi_find_ie(ies, ies_length, WLAN_EID_SSID);
    if (e != NULL) {
        if (e[1] > NET_WIFI_SSID_MAX)
            return false;
        bool hidden = true;
        for (size_t i = 0; i < e[1]; i++)
            if (e[2 + i] != 0)
                hidden = false;
        if (!hidden) {
            memcpy(out->ssid, e + 2, e[1]);
            out->ssid_len = e[1];
        }
    }
    if ((e = wifi_find_ie(ies, ies_length, WLAN_EID_DS_PARAMS)) != NULL && e[1] >= 1)
        out->channel = e[2];
    if ((e = wifi_find_ie(ies, ies_length, WLAN_EID_TIM)) != NULL && e[1] >= 2)
        out->dtim_period = e[3];
    if (out->dtim_period == 0)
        out->dtim_period = 1;
    out->ht = wifi_find_ie(ies, ies_length, WLAN_EID_HT_CAP) != NULL;
    for (uint8_t id = WLAN_EID_RATES; ; id = WLAN_EID_EXT_RATES) {
        if ((e = wifi_find_ie(ies, ies_length, id)) != NULL)
            for (size_t i = 0; i < e[1] && out->rate_count < WIFI_RATES_MAX; i++)
                out->rates[out->rate_count++] = e[2 + i];
        if (id == WLAN_EID_EXT_RATES)
            break;
    }

    if ((e = wifi_find_ie(ies, ies_length, WLAN_EID_RSN)) != NULL) {
        parse_rsn(e, out);
    } else if (is_wpa1(ies, ies_length)) {
        out->security = NET_WIFI_SEC_WPA1;
    } else if (out->capability & WLAN_CAP_PRIVACY) {
        out->security = NET_WIFI_SEC_WEP;
    } else {
        out->security = NET_WIFI_SEC_OPEN;
        out->supported = true;
    }
    return true;
}

const char *wifi_unsupported_reason(const struct wifi_bss *b)
{
    if (b->supported)
        return NULL;
    switch (b->security) {
    case NET_WIFI_SEC_WPA3_SAE:
        return "WPA3-Personal (SAE) is not supported yet";
    case NET_WIFI_SEC_ENTERPRISE:
        return "Enterprise (802.1X) is not supported";
    case NET_WIFI_SEC_WEP:
        return "WEP (old and broken) is not supported";
    case NET_WIFI_SEC_WPA1:
        return "the old WPA (TKIP) is not supported";
    case NET_WIFI_SEC_WPA2_PSK:
        if (b->rsn_capabilities & RSN_CAP_MFPR)
            return "it requires 802.11w (PMF), not supported yet";
        if (b->group_cipher == RSN_CIPHER_TKIP)
            return "WPA2 with TKIP (mixed mode) is not supported";
        return "it does not offer CCMP (AES) encryption";
    default:
        return "its security type is not supported";
    }
}

const char *wifi_security_name(uint32_t security)
{
    static const char *const names[] = { "open", "WPA2-Personal", "WPA3-Personal",
                                         "Enterprise", "WEP", "WPA (TKIP)", "unknown" };
    return security < sizeof names / sizeof names[0] ? names[security] : "unknown";
}

unsigned wifi_signal_quality(int signal_dbm)
{
    /* -90 dBm and below: 0; -40 and above: 100; a straight line between. */
    if (signal_dbm >= -40)
        return 100;
    if (signal_dbm <= -90)
        return 0;
    return (unsigned)((signal_dbm + 90) * 2);
}
