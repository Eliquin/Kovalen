/*
 * selftest.c - `netk --selftest`: DHCP and the WPA2 handshakes against
 * what a hostile network would send, with no kernel in the loop. The
 * kernel is replaced by a recorder (struct netk_io): every message netk
 * sends, every address and every key it hands over is written down and
 * checked.
 *
 * The other side is played here: a DHCP server, and an access point
 * that runs the handshake with the same arithmetic (wpa_keys.c) and the
 * standard's known answers to prove that arithmetic first. Then random
 * and mutated frames, thousands of them: netk may ignore them, never
 * crash, and never give away an address or a key because of one.
 *
 * Exit 0 when everything passed; each failure is one line.
 */
#include "netk.h"
#include "eapol.h"
#include "wpa_keys.h"
#include "lib/aes.h"
#include "lib/sha256.h"

static int failures, checks;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

/* ------------------------------------------------------------ recorder -- */

#define RECORD_MAX 16
enum record_kind { R_DHCP = 1, R_ADDRESS, R_EAPOL, R_KEYS, R_FAILED };
struct record {
    enum record_kind kind;
    uint32_t adapter, from, handshake, reason;
    size_t   size;
    uint8_t  data[600];
    struct net_svc_address address;
    struct net_svc_keys keys;
    char     message[NET_SVC_MESSAGE_MAX];
};
static struct record records[RECORD_MAX];
static size_t record_count;
static int address_answer;              /* what the "kernel" says to an address */
static uint8_t last_xid[4];             /* of the last DHCP message sent        */
static uint64_t random_state = 0x9E3779B97F4A7C15ull;

static struct record *new_record(enum record_kind kind)
{
    if (record_count == RECORD_MAX) {
        memmove(records, records + 1, (RECORD_MAX - 1) * sizeof records[0]);
        record_count--;
    }
    struct record *r = &records[record_count++];
    memset(r, 0, sizeof *r);
    r->kind = kind;
    return r;
}

static void clear(void)
{
    record_count = 0;
}

static size_t count(enum record_kind kind)
{
    size_t n = 0;
    for (size_t i = 0; i < record_count; i++)
        n += records[i].kind == kind;
    return n;
}

static struct record *last(enum record_kind kind)
{
    for (size_t i = record_count; i-- > 0;)
        if (records[i].kind == kind)
            return &records[i];
    return NULL;
}

static int r_dhcp(uint32_t adapter, const void *m, size_t size, uint32_t from)
{
    struct record *r = new_record(R_DHCP);
    r->adapter = adapter;
    r->from = from;
    r->size = size < sizeof r->data ? size : sizeof r->data;
    memcpy(r->data, m, r->size);
    memcpy(last_xid, (const uint8_t *)m + 4, 4);
    return 0;
}

static int r_address(const struct net_svc_address *a)
{
    new_record(R_ADDRESS)->address = *a;
    return address_answer;
}

static int r_eapol(uint32_t handshake, const void *frame, size_t size)
{
    struct record *r = new_record(R_EAPOL);
    r->handshake = handshake;
    r->size = size < sizeof r->data ? size : sizeof r->data;
    memcpy(r->data, frame, r->size);
    return 0;
}

static int r_keys(const struct net_svc_keys *k)
{
    new_record(R_KEYS)->keys = *k;
    return 0;
}

static int r_failed(uint32_t handshake, uint32_t reason, const char *message)
{
    struct record *r = new_record(R_FAILED);
    r->handshake = handshake;
    r->reason = reason;
    strlcpy(r->message, message, sizeof r->message);
    return 0;
}

/* xorshift: repeatable, so a failure can be found again. */
static uint64_t next_random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static void r_random(void *out, size_t size)
{
    uint8_t *p = out;
    for (size_t i = 0; i < size; i++)
        p[i] = (uint8_t)next_random();
}

static const struct netk_io recorder = {
    .dhcp_send = r_dhcp, .address = r_address, .eapol_send = r_eapol,
    .keys = r_keys, .failed = r_failed, .random = r_random,
};
/* ---------------------------------------------------------- helpers -- */

static size_t unhex(const char *text, uint8_t *out)
{
    size_t n = 0;
    while (text[0] && text[1]) {
        int v = 0;
        for (int i = 0; i < 2; i++) {
            char c = text[i];
            v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c - '0');
        }
        out[n++] = (uint8_t)v;
        text += 2;
    }
    return n;
}

static bool same_hex(const uint8_t *bytes, size_t n, const char *expected)
{
    uint8_t want[128];
    return unhex(expected, want) == n && memcmp(bytes, want, n) == 0;
}

#define IP(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))

/* ============================================================ crypto -- */

static void known_answers(void)
{
    uint8_t out[64], key[20];
    memset(key, 0x0b, sizeof key);
    wpa_prf_sha1(key, 20, "prefix", (const uint8_t *)"Hi There", 8, out, 64);
    CHECK(same_hex(out, 64, "bcd4c650b30b9684951829e0d75f9d54b862175ed9f00606e17d8da35402ffee"
                            "75df78c3d31e0f889f012120c0862beb67753e7439ae242edb8373698356cf5a"),
          "PRF-512, IEEE 802.11 annex J vector 1");
    wpa_prf_sha1((const uint8_t *)"Jefe", 4, "prefix",
                 (const uint8_t *)"what do ya want for nothing?", 28, out, 64);
    CHECK(same_hex(out, 64, "51f4de5b33f249adf81aeb713a3c20f4fe631446fabdfa58244759ae58ef9009"
                            "a99abf4eac2ca5fa87e692c440eb40023e7babb206d61de7b92f41529092b8fc"),
          "PRF-512, vector 2");
    uint8_t data[50];
    memset(key, 0xaa, sizeof key);
    memset(data, 0xdd, sizeof data);
    wpa_prf_sha1(key, 20, "prefix", data, sizeof data, out, 64);
    CHECK(same_hex(out, 64, "e1ac546ec4cb636f9976487be5c86be17a0252ca5d8d8df12cfb0473525249ce"
                            "9dd8d177ead710bc9b590547239107aef7b4abd43d87f0a68f1cbd9e2b6f7607"),
          "PRF-512, vector 3");

    /* The PTK from the PMK of "password" on "IEEE" (annex J). */
    uint8_t pmk[32], aa[6], spa[6], anonce[32], snonce[32];
    unhex("f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e", pmk);
    unhex("020000000001", aa);
    unhex("000c4182b255", spa);
    for (int i = 0; i < 32; i++) {
        anonce[i] = (uint8_t)(0x80 + i);
        snonce[i] = (uint8_t)(0x10 + i);
    }
    struct wpa_ptk ptk, other;
    wpa_derive_ptk(pmk, aa, spa, anonce, snonce, &ptk);
    CHECK(same_hex((const uint8_t *)&ptk, sizeof ptk,
                   "3c085377e6ceab84ea92bc2920e85580"
                   "6b7d25048ee670b082c523ad084a592b"
                   "9b5b8ac2fc95274bc304efb6790980cf"), "PTK = KCK | KEK | TK");
    wpa_derive_ptk(pmk, spa, aa, snonce, anonce, &other);
    CHECK(memcmp(&ptk, &other, sizeof ptk) == 0, "the AP derives the same PTK");
    uint8_t frame[100] = { 0 }, mic[WPA_MIC_LEN];
    unhex("0103005f02010a0000000000000000000100", frame);
    for (int i = 0; i < 32; i++)
        frame[18 + i] = (uint8_t)i;
    wpa_eapol_mic(ptk.kck, frame, sizeof frame, mic);
    CHECK(same_hex(mic, sizeof mic, "d30549413cd60d1969cd0bcffe515956"), "EAPOL-Key MIC");
}

/* ============================================================== DHCP -- */

static const uint8_t MAC[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
#define SERVER  IP(10, 0, 2, 2)
#define OFFERED IP(10, 0, 2, 15)

static uint64_t now;

static void adapter(uint32_t flags, uint32_t address)
{
    struct net_svc_adapter a;
    memset(&a, 0, sizeof a);
    memcpy(a.mac, MAC, 6);
    a.flags = flags;
    a.address = address;
    dhcp_adapter(0, &a, now);
}

/* A server's answer to the last message netk sent. Options are given as
 * raw bytes (type, length, value ...) after the message type. */
static size_t answer(uint8_t *m, uint8_t type, uint32_t yours, uint32_t server,
                     const uint8_t *options, size_t options_size)
{
    memset(m, 0, 576);
    m[0] = 2;
    m[1] = 1;
    m[2] = 6;
    memcpy(m + 4, last_xid, 4);
    netk_put_be32(m + 16, yours);
    memcpy(m + 28, MAC, 6);
    netk_put_be32(m + 236, 0x63825363u);
    size_t n = 240;
    m[n++] = 53; m[n++] = 1; m[n++] = type;
    if (server != 0) {
        m[n++] = 54; m[n++] = 4;
        netk_put_be32(m + n, server);
        n += 4;
    }
    memcpy(m + n, options, options_size);
    n += options_size;
    m[n++] = 255;
    return n;
}

static uint8_t option_type(const struct record *r)
{
    for (size_t i = 240; i + 2 < r->size;) {
        uint8_t o = r->data[i];
        if (o == 255)
            break;
        if (o == 0) {
            i++;
            continue;
        }
        if (o == 53)
            return r->data[i + 2];
        i += 2 + r->data[i + 1];
    }
    return 0;
}

/* Bring adapter 0 to BOUND with `options` in the ACK. */
static void bind_with(const uint8_t *options, size_t size)
{
    dhcp_reset();
    clear();
    address_answer = 0;
    adapter(NET_SVC_ADAPTER_LINK, 0);
    uint8_t m[576];
    size_t n = answer(m, 2, OFFERED, SERVER, NULL, 0);
    dhcp_receive(0, m, n, now);
    n = answer(m, 5, OFFERED, SERVER, options, size);
    dhcp_receive(0, m, n, now);
}

static void dhcp_tests(void)
{
    uint8_t m[576];
    size_t n;
    now = 1000000;

    /* Link up: a DISCOVER, from 0.0.0.0, with our MAC. */
    dhcp_reset();
    clear();
    adapter(NET_SVC_ADAPTER_LINK, 0);
    struct record *r = last(R_DHCP);
    CHECK(r != NULL && option_type(r) == 1 && r->from == 0 && r->size >= 300 &&
          memcmp(r->data + 28, MAC, 6) == 0, "link up sends a DISCOVER from 0.0.0.0");

    /* An OFFER: a REQUEST naming the address and the server. */
    n = answer(m, 2, OFFERED, SERVER, NULL, 0);
    dhcp_receive(0, m, n, now);
    r = last(R_DHCP);
    CHECK(r != NULL && option_type(r) == 3, "an OFFER is answered with a REQUEST");

    /* Another server's ACK and NAK: ignored (only the chosen one counts). */
    clear();
    n = answer(m, 5, OFFERED, IP(10, 0, 2, 66), NULL, 0);
    dhcp_receive(0, m, n, now);
    n = answer(m, 6, 0, IP(10, 0, 2, 66), NULL, 0);
    dhcp_receive(0, m, n, now);
    CHECK(count(R_ADDRESS) == 0 && count(R_DHCP) == 0, "ACK/NAK from another server ignored");

    /* A wrong transaction id: ignored. */
    n = answer(m, 5, OFFERED, SERVER, NULL, 0);
    m[4] ^= 0xFF;
    dhcp_receive(0, m, n, now);
    CHECK(count(R_ADDRESS) == 0, "an answer with another xid is ignored");

    /* The ACK, with nonsense in it: a netmask with a hole (-> /24), a
     * gateway off the network (-> none), name servers 0, 127.0.0.1 and
     * one good one, a domain with a space (-> none), a 10 s lease
     * (-> 60 s). */
    const uint8_t bad[] = {
        1, 4, 0xFF, 0x00, 0xFF, 0x00,                       /* netmask */
        3, 4, 192, 168, 7, 1,                               /* router  */
        6, 12, 0, 0, 0, 0, 127, 0, 0, 1, 10, 0, 2, 3,       /* DNS     */
        15, 7, 'e', 'v', 'i', 'l', ' ', 'x', 'y',           /* domain  */
        51, 4, 0, 0, 0, 10,                                 /* lease   */
    };
    n = answer(m, 5, OFFERED, SERVER, bad, sizeof bad);
    dhcp_receive(0, m, n, now);
    struct record *a = last(R_ADDRESS);
    CHECK(a != NULL && a->address.address == OFFERED && a->address.netmask == IP(255, 255, 255, 0),
          "the ACK gives the address, with a /24 for a broken netmask");
    CHECK(a != NULL && a->address.gateway == 0, "a gateway off the network is not used");
    CHECK(a != NULL && a->address.dns_count == 1 && a->address.dns[0] == IP(10, 0, 2, 3),
          "only real name servers are passed on (%u)", a ? a->address.dns_count : 0);
    CHECK(a != NULL && a->address.domain[0] == '\0', "a domain with a space is dropped");
    CHECK(a != NULL && a->address.lease_s == 60, "a 10 s lease is taken as 60 s");

    /* Half the lease later: a REQUEST from the address (renewing). */
    clear();
    dhcp_tick(now + 29000);
    CHECK(count(R_DHCP) == 0, "no renewal before half the lease");
    dhcp_tick(now + 30000);
    r = last(R_DHCP);
    CHECK(r != NULL && option_type(r) == 3 && r->from == OFFERED &&
          netk_be32(r->data + 12) == OFFERED, "renewing: a REQUEST from our address");

    /* A NAK from the server while renewing: give the address back, start over. */
    clear();
    n = answer(m, 6, 0, SERVER, NULL, 0);
    dhcp_receive(0, m, n, now + 30000);
    a = last(R_ADDRESS);
    r = last(R_DHCP);
    CHECK(a != NULL && a->address.address == 0, "a NAK releases the address");
    CHECK(r != NULL && option_type(r) == 1, "... and a new DISCOVER goes out");

    /* A good ACK: everything passed on. */
    const uint8_t good[] = {
        1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 2, 2, 6, 4, 10, 0, 2, 3,
        15, 8, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0, 51, 4, 0, 1, 0x51, 0x80,
    };
    bind_with(good, sizeof good);
    a = last(R_ADDRESS);
    CHECK(a != NULL && a->address.gateway == SERVER && strcmp(a->address.domain, "example") == 0 &&
          a->address.lease_s == 86400, "a good ACK is passed on whole");

    /* A renewal time (T1, option 58) of 1 s in an hour's lease: taken as
     * no sooner than 30 s, not a REQUEST every second (audit 16, L15). */
    const uint8_t eager[] = { 1, 4, 255, 255, 255, 0, 51, 4, 0, 0, 0x0E, 0x10,
                              58, 4, 0, 0, 0, 1 };
    bind_with(eager, sizeof eager);
    a = last(R_ADDRESS);
    CHECK(a != NULL && a->address.lease_s == 3600, "an hour's lease");
    clear();
    for (uint64_t t = 1000; t < 30000; t += 1000)
        dhcp_tick(now + t);
    CHECK(count(R_DHCP) == 0, "a T1 of 1 s: no REQUEST before 30 s");
    dhcp_tick(now + 30000);
    r = last(R_DHCP);
    CHECK(r != NULL && option_type(r) == 3, "... and the renewal at 30 s");

    /* The kernel refuses the address: ask again. */
    dhcp_reset();
    clear();
    adapter(NET_SVC_ADAPTER_LINK, 0);
    n = answer(m, 2, OFFERED, SERVER, NULL, 0);
    dhcp_receive(0, m, n, now);
    address_answer = -EINVAL;
    n = answer(m, 5, OFFERED, SERVER, good, sizeof good);
    clear();
    dhcp_receive(0, m, n, now);
    r = last(R_DHCP);
    CHECK(r != NULL && option_type(r) == 1, "an address the kernel refuses: a new DISCOVER");
    address_answer = 0;

    /* The kernel dropped the address (its lease ran out): start over. */
    bind_with(good, sizeof good);
    clear();
    adapter(NET_SVC_ADAPTER_LINK | NET_SVC_ADAPTER_FROM_DHCP, OFFERED);
    CHECK(count(R_DHCP) == 0, "our own address reported back changes nothing");
    adapter(NET_SVC_ADAPTER_LINK, 0);
    r = last(R_DHCP);
    CHECK(r != NULL && option_type(r) == 1, "the address gone: a new DISCOVER");

    /* Link down, then up: nothing while down, a DISCOVER when up. */
    clear();
    adapter(0, 0);
    dhcp_tick(now + 100000);
    CHECK(count(R_DHCP) == 0, "nothing is sent while the link is down");
    adapter(NET_SVC_ADAPTER_LINK, 0);
    CHECK(last(R_DHCP) != NULL && option_type(last(R_DHCP)) == 1, "link back: a DISCOVER");

    /* Malformed answers: an option that runs off the end, a short
     * message, a wrong cookie. None gives an address. */
    dhcp_reset();
    clear();
    adapter(NET_SVC_ADAPTER_LINK, 0);
    n = answer(m, 2, OFFERED, SERVER, NULL, 0);
    m[n - 1] = 1;                       /* END becomes an option ... */
    m[n] = 200;                         /* ... 200 bytes long        */
    dhcp_receive(0, m, n + 1, now);
    n = answer(m, 2, OFFERED, SERVER, NULL, 0);
    dhcp_receive(0, m, 239, now);
    n = answer(m, 2, OFFERED, SERVER, NULL, 0);
    m[236] ^= 1;
    dhcp_receive(0, m, n, now);
    CHECK(count(R_DHCP) == 1, "malformed OFFERs are ignored (%zu sent)", count(R_DHCP));

    /* An OFFER of nonsense addresses: ignored. */
    static const uint32_t nonsense[] = { 0, IP(127, 0, 0, 1), IP(224, 0, 0, 1), 0xFFFFFFFFu };
    for (size_t i = 0; i < 4; i++) {
        n = answer(m, 2, nonsense[i], SERVER, NULL, 0);
        dhcp_receive(0, m, n, now);
    }
    CHECK(count(R_DHCP) == 1, "OFFERs of impossible addresses are ignored");

    /* Thousands of mutated answers: no crash, and any address given is
     * a host address with a sane netmask. */
    bool sane = true;
    for (int round = 0; round < 3000; round++) {
        dhcp_reset();
        clear();
        adapter(NET_SVC_ADAPTER_LINK, 0);
        n = answer(m, (uint8_t)(round & 1 ? 2 : 5), OFFERED, SERVER, good, sizeof good);
        if (round & 1) {
            dhcp_receive(0, m, n, now);
            n = answer(m, 5, OFFERED, SERVER, good, sizeof good);
        }
        size_t flips = 1 + next_random() % 8;
        for (size_t f = 0; f < flips; f++)
            m[240 + next_random() % (n - 240)] = (uint8_t)next_random();
        size_t length = round % 7 == 0 ? 240 + next_random() % (n - 240) : n;
        dhcp_receive(0, m, length, now);
        for (size_t i = 0; i < record_count; i++) {
            const struct net_svc_address *x = &records[i].address;
            if (records[i].kind != R_ADDRESS || x->address == 0)
                continue;
            uint32_t mask = x->netmask;
            if ((x->address >> 24) == 0 || (x->address >> 24) == 127 || (x->address >> 28) >= 0xE ||
                (mask >> 24) != 0xFF || (~mask & (~mask + 1)) != 0 || x->dns_count > 3)
                sane = false;
        }
    }
    CHECK(sane, "3000 mutated answers: every address given makes sense");
}

/* ======================================================== handshake -- */

static const uint8_t AA[6]  = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
static const uint8_t SPA[6] = { 0x00, 0x0c, 0x41, 0x82, 0xb2, 0x55 };
static const uint8_t AP_RSN[22] = {
    48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
    1, 0, 0x00, 0x0F, 0xAC, 2, 0x0c, 0,
};
static const uint8_t OWN_RSN[22] = {
    48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
    1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0,
};
static uint8_t pmk[32];

/* The access point's side. */
static struct {
    uint64_t replay;
    uint8_t  anonce[32];
    struct wpa_ptk ptk;
    uint8_t  gtk[16];
} ap;

static void begin(uint32_t number, bool resumed, const struct wpa_ptk *keys, uint64_t replay)
{
    struct net_svc_handshake h;
    memset(&h, 0, sizeof h);
    h.flags = NET_SVC_HANDSHAKE_ACTIVE | (resumed ? NET_SVC_HANDSHAKE_RESUMED : 0);
    memcpy(h.pmk, pmk, 32);
    memcpy(h.aa, AA, 6);
    memcpy(h.spa, SPA, 6);
    memcpy(h.own_rsn, OWN_RSN, sizeof OWN_RSN);
    h.own_rsn_len = sizeof OWN_RSN;
    memcpy(h.ap_rsn, AP_RSN, sizeof AP_RSN);
    h.ap_rsn_len = sizeof AP_RSN;
    if (resumed) {
        memcpy(h.kck, keys->kck, 16);
        memcpy(h.kek, keys->kek, 16);
        h.replay = replay;
    }
    wpa_handshake(number, &h);
}

static void end(uint32_t number)
{
    struct net_svc_handshake h;
    memset(&h, 0, sizeof h);
    wpa_handshake(number, &h);
}

static void send_message_1(uint32_t number, const uint8_t anonce[32])
{
    uint8_t f[EAPOL_FRAME_MAX];
    size_t n = eapol_build_key(f, EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_PAIRWISE |
                                  EAPOL_KEY_INFO_ACK, 16, ++ap.replay, anonce, NULL, 0, NULL);
    wpa_receive(number, f, n);
}

/* The keys the station's message 2 (the last EAPOL sent) proves. */
static bool learn_from_message_2(const uint8_t anonce[32], struct wpa_ptk *out)
{
    struct record *r = last(R_EAPOL);
    struct eapol_key k;
    if (r == NULL || !eapol_parse_key(r->data, r->size, &k))
        return false;
    wpa_derive_ptk(pmk, AA, SPA, anonce, k.nonce, out);
    return eapol_check_mic(r->data, r->size, out->kck) &&
           k.data_length == sizeof OWN_RSN && memcmp(k.data, OWN_RSN, sizeof OWN_RSN) == 0;
}

/* Message 3 (or a group message 1) with the given RSN element and GTK,
 * protected with `keys`; `info` adds or removes flags. */
static size_t build_keyed(uint8_t *f, uint16_t info, const struct wpa_ptk *keys,
                          const uint8_t *rsn, size_t rsn_len, const uint8_t anonce[32])
{
    uint8_t plain[128], wrapped[136];
    size_t n = 0;
    if (rsn != NULL) {
        memcpy(plain, rsn, rsn_len);
        n = rsn_len;
    }
    const uint8_t kde[8] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 1, 0 };
    memcpy(plain + n, kde, 8);
    memcpy(plain + n + 8, ap.gtk, 16);
    n += 24;
    if (n % 8 != 0) {                   /* the key wrap's padding: DD 00 ... */
        plain[n++] = 0xDD;
        while (n % 8 != 0)
            plain[n++] = 0;
    }
    if (!aes_key_wrap(keys->kek, plain, n, wrapped))
        return 0;                       /* can't happen: n is padded above */
    size_t len = eapol_build_key(f, info, 16, ++ap.replay, anonce, wrapped, n + 8, NULL);
    f[EAPOL_OFF_RSC] = 5;               /* the AP's group packet number */
    wpa_eapol_mic(keys->kck, f, len, f + EAPOL_OFF_MIC);
    return len;
}

#define M3_INFO (EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_PAIRWISE | EAPOL_KEY_INFO_INSTALL | \
                 EAPOL_KEY_INFO_ACK | EAPOL_KEY_INFO_MIC | EAPOL_KEY_INFO_SECURE |            \
                 EAPOL_KEY_INFO_ENCRYPTED)
#define G1_INFO (EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_ACK | EAPOL_KEY_INFO_MIC |       \
                 EAPOL_KEY_INFO_SECURE | EAPOL_KEY_INFO_ENCRYPTED)

static void handshake_tests(void)
{
    uint8_t f[EAPOL_FRAME_MAX];
    size_t n;
    struct wpa_ptk ptk, forged;
    unhex("f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e", pmk);
    memset(&ap, 0, sizeof ap);
    for (int i = 0; i < 16; i++)
        ap.gtk[i] = (uint8_t)(0xA0 + i);

    /* The whole 4-way handshake. */
    wpa_reset();
    clear();
    begin(7, false, NULL, 0);
    r_random(ap.anonce, 32);
    send_message_1(7, ap.anonce);
    CHECK(count(R_EAPOL) == 1 && last(R_EAPOL)->handshake == 7, "message 1 is answered");
    CHECK(learn_from_message_2(ap.anonce, &ptk), "message 2 carries our RSN element and a "
          "MIC the AP can check");
    n = build_keyed(f, M3_INFO, &ptk, AP_RSN, sizeof AP_RSN, ap.anonce);
    clear();
    wpa_receive(7, f, n);
    CHECK(record_count == 2 && records[0].kind == R_EAPOL && records[1].kind == R_KEYS,
          "message 3: message 4 goes out first, then the keys");
    struct record *k = last(R_KEYS);
    CHECK(k != NULL && k->keys.what == (NET_SVC_KEYS_PAIRWISE | NET_SVC_KEYS_GROUP) &&
          memcmp(k->keys.tk, ptk.tk, 16) == 0 && memcmp(k->keys.gtk, ap.gtk, 16) == 0 &&
          k->keys.gtk_len == 16 && k->keys.gtk_id == 1 && k->keys.rsc[0] == 5 &&
          k->keys.replay == ap.replay, "the keys handed over are the AP's");

    /* Message 3 again (our message 4 got lost): answered, keys NOT
     * installed again (KRACK). */
    n = build_keyed(f, M3_INFO, &ptk, AP_RSN, sizeof AP_RSN, ap.anonce);
    clear();
    wpa_receive(7, f, n);
    k = last(R_KEYS);
    CHECK(count(R_EAPOL) == 1 && k != NULL && k->keys.what == NET_SVC_KEYS_GROUP,
          "a repeated message 3 is answered without installing the pairwise keys again");

    /* An old replay counter: ignored. */
    ap.replay -= 2;
    n = build_keyed(f, M3_INFO, &ptk, AP_RSN, sizeof AP_RSN, ap.anonce);
    clear();
    wpa_receive(7, f, n);
    CHECK(record_count == 0, "a replayed message 3 is ignored");
    ap.replay += 2;

    /* The group key handshake: a new GTK. */
    for (int i = 0; i < 16; i++)
        ap.gtk[i] = (uint8_t)(0x50 + i);
    n = build_keyed(f, G1_INFO, &ptk, NULL, 0, NULL);
    clear();
    wpa_receive(7, f, n);
    k = last(R_KEYS);
    CHECK(k != NULL && k->keys.what == NET_SVC_KEYS_GROUP && memcmp(k->keys.gtk, ap.gtk, 16) == 0
          && count(R_EAPOL) == 1, "the group key handshake installs the new group key");

    /* A frame for another handshake number, and after the end: ignored. */
    clear();
    n = build_keyed(f, G1_INFO, &ptk, NULL, 0, NULL);
    wpa_receive(8, f, n);
    end(7);
    wpa_receive(7, f, n);
    CHECK(record_count == 0, "frames for another or an ended handshake are ignored");

    /* A forged message 1 between the real 1 and 3 (K35). */
    wpa_reset();
    clear();
    memset(&ap, 0, sizeof ap);
    for (int i = 0; i < 16; i++)
        ap.gtk[i] = (uint8_t)(0xA0 + i);
    begin(9, false, NULL, 0);
    r_random(ap.anonce, 32);
    send_message_1(9, ap.anonce);
    CHECK(learn_from_message_2(ap.anonce, &ptk), "real message 1 answered");
    uint8_t forged_anonce[32];
    r_random(forged_anonce, 32);
    send_message_1(9, forged_anonce);
    CHECK(learn_from_message_2(forged_anonce, &forged), "forged message 1 answered too");
    n = build_keyed(f, M3_INFO, &ptk, AP_RSN, sizeof AP_RSN, ap.anonce);
    clear();
    wpa_receive(9, f, n);
    k = last(R_KEYS);
    CHECK(k != NULL && memcmp(k->keys.tk, ptk.tk, 16) == 0,
          "the real message 3 still gets the real keys after a forged message 1");

    /* A wrong MIC: ignored, nothing given away, no failure. */
    wpa_reset();
    clear();
    begin(10, false, NULL, 0);
    send_message_1(10, ap.anonce);
    CHECK(learn_from_message_2(ap.anonce, &ptk), "message 1 answered");
    n = build_keyed(f, M3_INFO, &ptk, AP_RSN, sizeof AP_RSN, ap.anonce);
    f[EAPOL_OFF_MIC] ^= 1;
    clear();
    wpa_receive(10, f, n);
    CHECK(record_count == 0, "a message 3 with a wrong MIC is ignored");

    /* A changed RSN element (a downgrade): the handshake fails. */
    uint8_t changed[sizeof AP_RSN];
    memcpy(changed, AP_RSN, sizeof changed);
    changed[13] = 2;                    /* pairwise TKIP */
    n = build_keyed(f, M3_INFO, &ptk, changed, sizeof changed, ap.anonce);
    clear();
    wpa_receive(10, f, n);
    struct record *x = last(R_FAILED);
    CHECK(x != NULL && x->reason == NET_WIFI_FAIL_AUTH && count(R_KEYS) == 0 &&
          strstr(x->message, "security settings changed") != NULL,
          "a changed RSN element in message 3 fails the handshake, no keys");

    /* Message 3 without the encrypted flag: fails. */
    wpa_reset();
    begin(11, false, NULL, 0);
    send_message_1(11, ap.anonce);
    CHECK(learn_from_message_2(ap.anonce, &ptk), "message 1 answered");
    n = build_keyed(f, M3_INFO & ~EAPOL_KEY_INFO_ENCRYPTED, &ptk, AP_RSN, sizeof AP_RSN,
                    ap.anonce);
    clear();
    wpa_receive(11, f, n);
    CHECK(last(R_FAILED) != NULL && count(R_KEYS) == 0, "message 3 with no wrapped key fails");

    /* A restarted netk, resumed while connected: the group key handshake works. */
    wpa_reset();
    begin(12, true, &ptk, ap.replay);
    n = build_keyed(f, G1_INFO, &ptk, NULL, 0, NULL);
    clear();
    wpa_receive(12, f, n);
    CHECK(last(R_KEYS) != NULL && last(R_KEYS)->keys.what == NET_SVC_KEYS_GROUP,
          "a resumed handshake takes a group key message");

    /* Random and mutated frames: no crash, and no keys from any of them. */
    bool none = true;
    for (int round = 0; round < 4000; round++) {
        wpa_reset();
        begin(20, false, NULL, 0);
        send_message_1(20, ap.anonce);
        learn_from_message_2(ap.anonce, &ptk);
        n = build_keyed(f, (uint16_t)(round & 1 ? M3_INFO : G1_INFO), &ptk, AP_RSN,
                        sizeof AP_RSN, ap.anonce);
        size_t flips = 1 + next_random() % 6;
        for (size_t i = 0; i < flips; i++)
            f[next_random() % n] = (uint8_t)next_random();
        size_t length = round % 5 == 0 ? next_random() % (n + 1) : n;
        clear();
        wpa_receive(20, f, length);
        /* A flip outside what the MIC covers could still leave a valid
         * frame; keys are then fine only if they are the AP's. */
        struct record *got = last(R_KEYS);
        if (got != NULL && (got->keys.what & NET_SVC_KEYS_PAIRWISE) &&
            memcmp(got->keys.tk, ptk.tk, 16) != 0)
            none = false;
    }
    CHECK(none, "4000 mutated frames: no wrong keys handed over");
}

int netk_selftest(void)
{
    netk_io = &recorder;
    netk_quiet = true;
    known_answers();
    dhcp_tests();
    handshake_tests();
    netk_quiet = false;
    if (failures == 0)
        printf("netk self-test: all %d checks passed\n", checks);
    else
        printf("netk self-test: %d of %d checks FAILED\n", failures, checks);
    return failures == 0 ? 0 : 1;
}
