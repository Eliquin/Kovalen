/*
 * ieee80211.h - the bits of IEEE 802.11 (Wi-Fi) frames Kovalen reads and
 * writes. Hardware independent: the station layer (station.c), the scan
 * parser (bss.c) and the simulated access point of the tests use it.
 *
 * WHAT A WI-FI FRAME LOOKS LIKE
 * Every frame starts with a MAC header:
 *
 *   frame control (2)   type (management / control / data), subtype,
 *                       flags: to/from the "distribution system" (the AP's
 *                       wired side), retry, power save, protected ...
 *   duration (2)        how long the medium is reserved (the radio sets it)
 *   address 1 (6)       the receiver
 *   address 2 (6)       the transmitter
 *   address 3 (6)       the third party: for a station talking to its AP,
 *                       the far end (the real destination / source)
 *   sequence (2)        4-bit fragment number, 12-bit sequence number
 *   [address 4 (6)]     only between two APs (to-DS and from-DS both set)
 *   [QoS control (2)]   only in QoS data frames: the traffic class (TID)
 *
 * A station sending to the AP sets "to DS": A1 = the AP (BSSID), A2 = us,
 * A3 = the destination MAC. From the AP: "from DS", A1 = us, A2 = BSSID,
 * A3 = the source MAC. The radio adds the checksum (FCS) at the end.
 *
 * MANAGEMENT FRAMES carry fixed fields and then "information elements"
 * (IEs): [id][length][data], one after the other - the network name
 * (SSID), the supported rates, the channel, the security (RSN) ...
 *
 * DATA FRAMES carry an LLC/SNAP header (AA AA 03 00 00 00) and the
 * Ethernet type, then the IP packet: so 802.11 <-> Ethernet is mostly
 * moving addresses around (station.c).
 *
 * Multi-byte fields in 802.11 are LITTLE endian, unlike IP.
 */
#ifndef NET_WIFI_IEEE80211_H
#define NET_WIFI_IEEE80211_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Frame control, first byte: type and subtype. */
#define WLAN_FC_TYPE_MGMT       0x00
#define WLAN_FC_TYPE_CTRL       0x04
#define WLAN_FC_TYPE_DATA       0x08
#define WLAN_FC_TYPE_MASK       0x0c
#define WLAN_FC_SUBTYPE_MASK    0xf0

#define WLAN_MGMT_ASSOC_REQ     0x00
#define WLAN_MGMT_ASSOC_RESP    0x10
#define WLAN_MGMT_REASSOC_REQ   0x20
#define WLAN_MGMT_REASSOC_RESP  0x30
#define WLAN_MGMT_PROBE_REQ     0x40
#define WLAN_MGMT_PROBE_RESP    0x50
#define WLAN_MGMT_BEACON        0x80
#define WLAN_MGMT_DISASSOC      0xa0
#define WLAN_MGMT_AUTH          0xb0
#define WLAN_MGMT_DEAUTH        0xc0
#define WLAN_MGMT_ACTION        0xd0

#define WLAN_DATA               0x08    /* type data, subtype data      */
#define WLAN_DATA_NULL          0x48    /* "null function" (no data)    */
#define WLAN_QOS_DATA           0x88
#define WLAN_QOS_NULL           0xc8
#define WLAN_SUBTYPE_QOS        0x80    /* in a data frame: QoS present  */
#define WLAN_SUBTYPE_NODATA     0x40    /* in a data frame: no body      */

/* Frame control, second byte: flags. */
#define WLAN_FC1_TO_DS          0x01
#define WLAN_FC1_FROM_DS        0x02
#define WLAN_FC1_MORE_FRAG      0x04
#define WLAN_FC1_RETRY          0x08
#define WLAN_FC1_PWR_MGT        0x10
#define WLAN_FC1_MORE_DATA      0x20
#define WLAN_FC1_PROTECTED      0x40
#define WLAN_FC1_ORDER          0x80

#define WLAN_HDR_LEN            24
#define WLAN_QOS_HDR_LEN        26
#define WLAN_FRAME_MAX          2352    /* the largest body 802.11 allows + header */

/* Capability information (beacons, association). */
#define WLAN_CAP_ESS            0x0001
#define WLAN_CAP_IBSS           0x0002
#define WLAN_CAP_PRIVACY        0x0010
#define WLAN_CAP_SHORT_PREAMBLE 0x0020
#define WLAN_CAP_SHORT_SLOT     0x0400

/* Information element ids. */
#define WLAN_EID_SSID           0
#define WLAN_EID_RATES          1
#define WLAN_EID_DS_PARAMS      3       /* the channel (2.4 GHz)          */
#define WLAN_EID_TIM            5
#define WLAN_EID_COUNTRY        7
#define WLAN_EID_HT_CAP         45
#define WLAN_EID_RSN            48
#define WLAN_EID_EXT_RATES      50
#define WLAN_EID_HT_OPERATION   61
#define WLAN_EID_VENDOR         221

/* Authentication. */
#define WLAN_AUTH_OPEN          0
#define WLAN_AUTH_SAE           3

/* Status codes (association / authentication responses). */
#define WLAN_STATUS_SUCCESS     0

/* Reason codes (deauthentication / disassociation). */
#define WLAN_REASON_UNSPECIFIED         1
#define WLAN_REASON_DEAUTH_LEAVING      3
#define WLAN_REASON_INACTIVITY          4
#define WLAN_REASON_4WAY_TIMEOUT        15
#define WLAN_REASON_IE_MISMATCH         17
#define WLAN_REASON_MIC_FAILURE         14
#define WLAN_REASON_8021X_FAILED        23      /* IEEE 802.1X authentication failed */

/* RSN: the 00-0F-AC "organization" of IEEE 802.11 and its suites. */
#define RSN_SUITE(type)         (0x000FAC00u | (type))
#define RSN_CIPHER_WEP40        RSN_SUITE(1)
#define RSN_CIPHER_TKIP         RSN_SUITE(2)
#define RSN_CIPHER_CCMP         RSN_SUITE(4)
#define RSN_CIPHER_WEP104       RSN_SUITE(5)
#define RSN_CIPHER_BIP          RSN_SUITE(6)    /* management frame protection */
#define RSN_CIPHER_GCMP         RSN_SUITE(8)
#define RSN_AKM_8021X           RSN_SUITE(1)    /* "enterprise"           */
#define RSN_AKM_PSK             RSN_SUITE(2)    /* WPA2-Personal          */
#define RSN_AKM_FT_PSK          RSN_SUITE(4)
#define RSN_AKM_PSK_SHA256      RSN_SUITE(6)
#define RSN_AKM_SAE             RSN_SUITE(8)    /* WPA3-Personal          */
#define RSN_AKM_FT_SAE          RSN_SUITE(9)
#define RSN_AKM_8021X_SHA256    RSN_SUITE(5)
#define RSN_AKM_8021X_SUITE_B   RSN_SUITE(11)
#define RSN_AKM_OWE             RSN_SUITE(18)
#define RSN_CAP_MFPR            0x0040          /* protected mgmt frames REQUIRED */
#define RSN_CAP_MFPC            0x0080          /* ... capable            */

/* EtherTypes the station layer looks at. */
#define ETHERTYPE_EAPOL         0x888e

static inline uint16_t le16_get(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t le32_get(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t le64_get(const uint8_t *p)
{
    return (uint64_t)le32_get(p) | (uint64_t)le32_get(p + 4) << 32;
}
static inline void le16_put(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void le32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void le64_put(uint8_t *p, uint64_t v)
{
    le32_put(p, (uint32_t)v);
    le32_put(p + 4, (uint32_t)(v >> 32));
}

/* How long the MAC header of this frame is (24..32 bytes). */
static inline size_t wlan_header_length(const uint8_t *frame)
{
    size_t n = WLAN_HDR_LEN;
    if ((frame[0] & WLAN_FC_TYPE_MASK) == WLAN_FC_TYPE_DATA) {
        if ((frame[1] & (WLAN_FC1_TO_DS | WLAN_FC1_FROM_DS)) ==
            (WLAN_FC1_TO_DS | WLAN_FC1_FROM_DS))
            n += 6;
        if (frame[0] & WLAN_SUBTYPE_QOS)
            n += 2;
    }
    return n;
}

/* 2.4 GHz channels 1-14 and 5 GHz channels 32-177, in MHz (0 = unknown). */
static inline uint32_t wlan_channel_mhz(unsigned channel)
{
    if (channel >= 1 && channel <= 13)
        return 2407 + 5 * channel;
    if (channel == 14)
        return 2484;
    if (channel >= 32 && channel <= 177)
        return 5000 + 5 * channel;
    return 0;
}

#endif
