/*
 * eapol.h - EAPOL-Key frames: the messages of the WPA2 4-way handshake
 * and of the group key handshake.
 *
 * An EAPOL frame travels in an ordinary data frame with EtherType 0x888E.
 * Its fields are BIG endian (unlike the rest of 802.11):
 *
 *   EAPOL header   version (1), type (1: 3 = Key), body length (2)
 *   key descriptor type (1)      2 = RSN
 *   key information (2)          which message this is (flags below)
 *   key length (2)               16 for CCMP
 *   replay counter (8)           grows with every message from the AP
 *   nonce (32)                   ANonce / SNonce
 *   key IV (16), key RSC (8), reserved (8)
 *   MIC (16)                     HMAC-SHA-1-128 with the KCK, over the
 *                                whole EAPOL frame with this field zero
 *   key data length (2), key data   elements: the RSN element, and the
 *                                group key (GTK) wrapped with the KEK
 *
 * THE 4-WAY HANDSHAKE (station side)
 *   1. AP -> us   ACK, pairwise              ANonce
 *   2. us -> AP   MIC, pairwise              SNonce, our RSN element
 *   3. AP -> us   ACK, MIC, INSTALL, SECURE, ENCRYPTED: the AP's RSN element
 *                 (must equal its beacon's) and the GTK
 *   4. us -> AP   MIC, SECURE, pairwise      (nothing)
 * Then both install the keys. A wrong password shows as a MIC the AP
 * rejects in message 2: it never sends message 3.
 */
#ifndef NET_WIFI_EAPOL_H
#define NET_WIFI_EAPOL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define EAPOL_KEY_INFO_VERSION_MASK 0x0007
#define EAPOL_KEY_INFO_VERSION_AES  0x0002  /* HMAC-SHA-1 MIC, AES key wrap */
#define EAPOL_KEY_INFO_PAIRWISE     0x0008
#define EAPOL_KEY_INFO_INSTALL      0x0040
#define EAPOL_KEY_INFO_ACK          0x0080
#define EAPOL_KEY_INFO_MIC          0x0100
#define EAPOL_KEY_INFO_SECURE       0x0200
#define EAPOL_KEY_INFO_ERROR        0x0400
#define EAPOL_KEY_INFO_REQUEST      0x0800
#define EAPOL_KEY_INFO_ENCRYPTED    0x1000

#define EAPOL_HEADER        4
#define EAPOL_KEY_BODY      95          /* the descriptor without key data */
#define EAPOL_OFF_INFO      5           /* offsets in the whole frame      */
#define EAPOL_OFF_KEY_LEN   7
#define EAPOL_OFF_REPLAY    9
#define EAPOL_OFF_NONCE     17
#define EAPOL_OFF_IV        49
#define EAPOL_OFF_RSC       65
#define EAPOL_OFF_MIC       81
#define EAPOL_OFF_DATA_LEN  97
#define EAPOL_OFF_DATA      99
#define EAPOL_FRAME_MAX     512

#define WPA_GTK_MAX         32

struct eapol_key {
    uint16_t info;
    uint16_t key_length;
    uint64_t replay;
    const uint8_t *nonce;               /* 32 bytes                        */
    const uint8_t *rsc;                 /* 8 bytes                         */
    const uint8_t *mic;                 /* 16 bytes                        */
    const uint8_t *data;
    size_t   data_length;
};

/* Is this (the payload after the LLC/SNAP header) a well-formed RSN
 * EAPOL-Key frame? Fills in `out` (pointing into `frame`). */
bool eapol_parse_key(const uint8_t *frame, size_t length, struct eapol_key *out);

/* Build an EAPOL-Key frame into out (EAPOL_FRAME_MAX bytes). With `kck`,
 * the MIC is computed and filled in. Returns the length, or 0 if the key
 * data doesn't fit. */
size_t eapol_build_key(uint8_t *out, uint16_t info, uint16_t key_length, uint64_t replay,
                       const uint8_t *nonce, const uint8_t *data, size_t data_length,
                       const uint8_t *kck);

/* Check the MIC of a received frame (its own copy is modified and put
 * back). */
bool eapol_check_mic(uint8_t *frame, size_t length, const uint8_t kck[16]);

/* Look through (decrypted) key data for the GTK KDE and the RSN element.
 * Either output may be NULL. False if the data is malformed. */
bool eapol_parse_key_data(const uint8_t *data, size_t length, uint8_t *gtk, size_t *gtk_length,
                          unsigned *gtk_id, const uint8_t **rsn_ie);

#endif
