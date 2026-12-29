/*
 * firewall_conf.c - firewall.conf: the rules, the options, the Home
 * networks, each app's network cap and the guard's settings as text, and
 * the file on the disk (G7; version 2 in G7b; version 3, the caps, K412;
 * version 4, the checksum, K404; version 5, the guard's switch and
 * allow-list, K413).
 * firewall.c keeps the rules in memory and decides; this file only turns
 * them into text and back and reads and writes the file. No locks here.
 *
 * THE FILE (the settings format, user/include/settings.h; only the
 * [firewall] section counts, other sections and unknown keys are ignored):
 *
 *   [firewall]
 *   version = 5
 *   enabled = true
 *   ping = false
 *   strict = false
 *   guard = true
 *   guard_allow = ["192.168.1.50/32"]
 *   caps = 1
 *   rules = 2
 *   rule = ["allow in tcp 22 from 192.168.1.0/24 profile home", ...]
 *   network = ["home 525400123456 4b6f76616c656e"]
 *   cap = ["mail 50000000"]
 *   arp_pins = 1
 *   arp_pin = ["wired 192.168.1.1 192.168.1.1 525400123456"]
 *   checksum = sha256 3f1c...(64 hex digits)
 *
 * `rule` entries are the rule text of abi/net.h (net_fw_rule2_parse); a
 * `network` entry is "home", the gateway's MAC as 12 hex digits and, on
 * Wi-Fi, the network's name as hex (a name may hold any byte, quotes and
 * newlines included). `rules` is how many rules follow: a check that none
 * was lost (FAILING SAFE). A `cap` entry is an app's name (or "(system)",
 * NET_APP_SYSTEM_NAME) and its cap in bytes per hour (netlog.h; names are
 * only what the installer gives: no blank, quote or comma in them), and
 * `caps` how many there are. `caps` comes before `rules` on purpose: a
 * file cut before it has lost its rule lines too, so the cut shows; one
 * cut after it shows by the count. `checksum` is the last line: the
 * SHA-256 of every byte before it (K404), so that bit rot which still
 * reads as a valid rule - "allow in tcp 22" turned "allow in tcp 23" - is
 * told from what the kernel wrote. `guard` is the scan and flood guard's
 * switch and `guard_allow` its allow-list, networks as ADDRESS/BITS
 * (fwguard.h ROOT'S SETTINGS; K413). An `arp_pin` entry (version 6,
 * K807; net/arppin.h) is a pinned ARP entry: "wired" or "wifi" and the
 * network's name as hex, the network's gateway, the pinned address (both
 * dotted, exactly as written) and its MAC as 12 hex digits; `arp_pins`
 * how many there are. Several `rule` and `network` lines add up: the
 * kernel writes at most FIREWALL_RULES_PER_LINE rules and
 * FIREWALL_NETWORKS_PER_LINE networks on each, so that every line stays
 * within the settings format's SETTINGS_LINE_MAX (1,024 bytes; a G7 build
 * once wrote longer lines and could not read them back). Reading takes
 * lines up to the file's own limit.
 *
 * A G7 FILE (no version line, `allow = ["tcp 80", ...]`) is read too: each
 * of its rules becomes "allow in ... profile home" - Home only, because
 * an unknown network gets nothing in (G7b), and a rule written before
 * there were profiles was meant for the network the machine was on. A
 * VERSION 2 FILE (G7b) is today's without the caps and the checksum, a
 * VERSION 3 FILE (K412) without the checksum: both are read as they are
 * (a checksum is never asked of a file written before there was one),
 * and the caller saves any of them again in today's version. A VERSION 4
 * FILE (K404) has no guard lines: the guard on, no allow-list.
 *
 * FAILING SAFE (G7, extended in G7b). Whatever happens to the file, the
 * firewall that comes out of reading it is never more open than its valid
 * content says (firewall_store_read):
 *   - a file that can't be read (an I/O error, too big) is an error: the
 *     firewall stays as it is (at boot: on, no rules);
 *   - a file with ANY line or entry that doesn't make sense (cut short,
 *     damaged, a key twice, a version from the future) keeps its valid
 *     rules and networks, but the firewall is on and pings are off
 *     whatever it says;
 *   - if a damaged entry was a RULE, it may have been an app's outgoing
 *     allow rule - and an app that loses its last one would be let out
 *     everywhere. So then STRICT is on too: every app needs an outgoing
 *     allow rule, until root looks and switches it off;
 *   - a rule is taken only from a whole, quoted entry: a list cut short
 *     loses the rule it was cut in, never widens it. Timed rules are
 *     never written, so one in the file is damage;
 *   - a file that is neither G7's (it always has an `allow` line) nor
 *     version 2 (a version line, `rules`) was cut before its shape shows,
 *     or damaged: a rule problem (an empty file too);
 *   - a version 2 or 3 file holds only the keys firewall_format writes,
 *     and says how many rules it holds: an unknown key (a `rule` key with
 *     a damaged letter would be one) or a count that doesn't match is
 *     damage to the rules. A G7 file keeps G7's leniency (unknown keys
 *     ignored): it has only allow-in rules, whose loss closes ports;
 *   - a version 3 file says how many caps it holds: a damaged `cap`
 *     entry, or a count that doesn't match, is a problem (the firewall
 *     forced on, no pings) but not a rule's: an app that lost its cap
 *     only uses more of the network, it reaches nothing new;
 *   - a version 4 file ends with its checksum. One that is missing (a cut
 *     file), wrong (bit rot, or a hand edit), damaged, there twice or
 *     followed by more text is damage that may have cost a rule - failing
 *     safe exactly as a damaged rule entry does: the valid-looking rules
 *     kept, on, no pings, strict. A checksum line in an older file is
 *     checked too. What it cannot do is say WHICH line rotted: a rule
 *     changed into another valid one is kept with the rest, and the log
 *     and NET_FW_FORCED say the file is not what the kernel wrote; root's
 *     next change with the `firewall` program writes it whole again;
 *   - the guard (version 5): a damaged file keeps it ON whatever it says
 *     (off is more open), and its allow-list's valid entries - an entry
 *     lost only makes the guard count more. A version 5 file without a
 *     `guard` line, or with a damaged `guard_allow` entry, is a problem
 *     (failing safe as above), not a rule's;
 *   - the pinned ARP entries (version 6, K807): a damaged `arp_pin` entry,
 *     or an `arp_pins` count that doesn't match, is a problem (failing
 *     safe as above) - the pin is lost, and with it the protection it
 *     gave, so the last good copy gives pins back as it gives block rules
 *     (below): a pin only ever closes (a MAC not believed).
 * What failing safe cannot do alone: give back a BLOCK rule that was in
 * a damaged entry. So (K419) the firewall thread keeps a LAST GOOD COPY,
 * firewall.conf.last-good (FIREWALL_GOOD_PATH): the same text, written
 * with vfs_save_atomic after every save of the file, and only ever from
 * the rules in memory - never from a damaged file. When the file is
 * damaged, the copy is read too; if it is whole, every block rule of it
 * the damaged file lost is given back (firewall_restore_blocks) - and
 * the firewall still stays in the safe mode above (forced, strict), says
 * how many it restored, and waits for root. Only block rules: an allow
 * rule, an option or a Home network from an older copy could open what
 * root closed since. A hand edit counts as damage (the owner, K404), so
 * a block rule removed by hand comes back until root removes it with
 * `firewall remove`. If the copy can't be READ then (an error, not "there
 * is none"), it is kept: no save writes over it, and (K511) a mark,
 * firewall.conf.keep-good (FIREWALL_KEEP_PATH), goes on the disk before
 * the file is next written whole, so a later boot still knows; the first
 * load that reads the copy gives back its block rules - the file whole
 * or not - and the next save writes the copy again and takes the mark
 * off. A missing file is not damage: no rules, and the
 * copy is replaced at the next save. vfs_save_atomic makes damage a
 * matter of a broken disk or a hand edit, never of a power cut
 * (firewall_test.c proves the latter on FAT32, exFAT and ext4).
 */
#include "net/firewall.h"
#include "fs/vfs.h"
#include "lib/sha256.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Rules per `rule` line: 6 of the longest (127 bytes, quoted and a ", "
 * each: 131) and the key make 795 bytes, within SETTINGS_LINE_MAX. */
#define FIREWALL_RULES_PER_LINE     6
/* Networks per line: "home" + 12 + 64 hex digits and two blanks (82),
 * quoted: 86 each, 8 make 698. */
#define FIREWALL_NETWORKS_PER_LINE  8
/* Caps per line: a name of 32 and 20 digits, a blank, quoted and a ", "
 * (57); 16 make 912 bytes with the key. */
#define FIREWALL_CAPS_PER_LINE      16
/* Pins per line: "wifi " + 64 hex digits + two addresses of 15 + 12 hex
 * digits and three blanks (113), quoted: 117 each; 6 make 714 bytes. */
#define FIREWALL_PINS_PER_LINE      6
#define PIN_TEXT_MAX                128
#define FIREWALL_CONF_VERSION       6
/* "checksum = sha256 " and 64 hex digits (K404). */
#define CHECKSUM_KEY                "checksum = sha256 "
#define NETWORK_TEXT_MAX            96
#define CAP_TEXT_MAX                (NET_APP_NAME_MAX + 24)

/* Append to out[*n..size), always '\0'-terminated; *n counts what was
 * wanted, so *n >= size means it was cut off. */
static void put(char *out, size_t size, size_t *n, const char *text)
{
    for (; *text; text++, (*n)++)
        if (*n + 1 < size)
            out[*n] = *text;
    if (size > 0)
        out[*n < size ? *n : size - 1] = '\0';
}

static const char hex_digits[] = "0123456789abcdef";

static void network_format(const struct net_fw_network *nw, char *out)
{
    char *p = out;
    memcpy(p, "home ", 5);
    p += 5;
    for (int i = 0; i < 6; i++) {
        *p++ = hex_digits[nw->gateway_mac[i] >> 4];
        *p++ = hex_digits[nw->gateway_mac[i] & 15];
    }
    size_t len = nw->ssid_len <= sizeof nw->ssid ? nw->ssid_len : sizeof nw->ssid;
    if (len > 0)
        *p++ = ' ';
    for (size_t i = 0; i < len; i++) {
        *p++ = hex_digits[nw->ssid[i] >> 4];
        *p++ = hex_digits[nw->ssid[i] & 15];
    }
    *p = '\0';
}

/* An address as written in the file: four decimal numbers, no zeros in
 * front - exactly what pin_format writes, so a parse checks by writing it
 * again. */
static void ipv4_format(uint32_t a, char *out, size_t size)
{
    ksnprintf(out, size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

bool firewall_arp_pin_valid(const struct net_arp_pin *p)
{
    /* An address a machine on a network can have: not 0.x, 127.x,
     * multicast or above, nor the broadcast. */
    #define HOST_ADDRESS(a) ((a) != 0 && ((a) >> 24) != 0 && ((a) >> 24) != 127 && \
                             ((a) >> 28) < 0xE)
    static const uint8_t zero[6];
    if (!HOST_ADDRESS(p->gateway) || !HOST_ADDRESS(p->address))
        return false;
    #undef HOST_ADDRESS
    if ((p->mac[0] & 1) || memcmp(p->mac, zero, 6) == 0)
        return false;                   /* multicast, broadcast, none */
    if (p->flags & ~(uint32_t)NET_ARP_PIN_WIRELESS)
        return false;
    if (((p->flags & NET_ARP_PIN_WIRELESS) != 0) != (p->ssid_len != 0) ||
        p->ssid_len > sizeof p->ssid)
        return false;
    for (size_t i = p->ssid_len; i < sizeof p->ssid; i++)
        if (p->ssid[i] != 0)
            return false;
    if (p->reserved0 != 0 || p->adapter != 0 || p->refused != 0 || p->last_refused_ms != 0)
        return false;
    for (size_t i = 0; i < sizeof p->last_claimant; i++)
        if (p->last_claimant[i] != 0)
            return false;
    for (size_t i = 0; i < sizeof p->reserved; i++)
        if (p->reserved[i] != 0)
            return false;
    return true;
}

/* "wired GATEWAY ADDRESS MAC12" or "wifi SSIDHEX GATEWAY ADDRESS MAC12". */
static void pin_format(const struct net_arp_pin *p, char *out, size_t size)
{
    char name[2 * NET_WIFI_SSID_MAX + 1], gateway[16], address[16], mac[13];
    size_t len = p->ssid_len <= sizeof p->ssid ? p->ssid_len : sizeof p->ssid;
    for (size_t i = 0; i < len; i++) {
        name[2 * i] = hex_digits[p->ssid[i] >> 4];
        name[2 * i + 1] = hex_digits[p->ssid[i] & 15];
    }
    name[2 * len] = '\0';
    for (int i = 0; i < 6; i++) {
        mac[2 * i] = hex_digits[p->mac[i] >> 4];
        mac[2 * i + 1] = hex_digits[p->mac[i] & 15];
    }
    mac[12] = '\0';
    ipv4_format(p->gateway, gateway, sizeof gateway);
    ipv4_format(p->address, address, sizeof address);
    if (len > 0)
        ksnprintf(out, size, "wifi %s %s %s %s", name, gateway, address, mac);
    else
        ksnprintf(out, size, "wired %s %s %s", gateway, address, mac);
}

size_t firewall_format(char *out, size_t size, const struct firewall_conf *conf)
{
    size_t n = 0;
    if (size > 0)
        out[0] = '\0';
    put(out, size, &n,
        "# The firewall: what may reach this machine from the network, and\n"
        "# what its apps may reach. Written by the kernel whenever root\n"
        "# changes it with the `firewall` program (or Settings > Network);\n"
        "# read at boot. Rules: abi/net.h; this file: net/firewall_conf.c.\n"
        "[firewall]\n"
        "version = 6\n");
    put(out, size, &n, conf->enabled ? "enabled = true\n" : "enabled = false\n");
    put(out, size, &n, conf->ping ? "ping = true\n" : "ping = false\n");
    put(out, size, &n, conf->strict ? "strict = true\n" : "strict = false\n");
    put(out, size, &n, conf->guard ? "guard = true\n" : "guard = false\n");
    /* The allow-list on one line: 16 of "255.255.255.255/32" quoted with
     * ", " make 368 bytes, within SETTINGS_LINE_MAX. */
    put(out, size, &n, "guard_allow = [");
    for (size_t k = 0; k < conf->guard_allow_count && k < NET_GUARD_ALLOW_MAX; k++) {
        char text[24];
        const struct net_guard_allow *a = &conf->guard_allow[k];
        ksnprintf(text, sizeof text, "%u.%u.%u.%u/%u", a->address >> 24,
                  (a->address >> 16) & 0xFF, (a->address >> 8) & 0xFF, a->address & 0xFF,
                  a->prefix);
        put(out, size, &n, k > 0 ? ", \"" : "\"");
        put(out, size, &n, text);
        put(out, size, &n, "\"");
    }
    put(out, size, &n, "]\n");
    char count[32];
    ksnprintf(count, sizeof count, "caps = %lu\n", (unsigned long)conf->cap_count);
    put(out, size, &n, count);
    ksnprintf(count, sizeof count, "rules = %lu\n", (unsigned long)conf->count);
    put(out, size, &n, count);
    /* "rule = []" when there are none: the file says so, rather than
     * leaving the reader to guess. */
    size_t i = 0;
    do {
        put(out, size, &n, "rule = [");
        for (size_t k = 0; k < FIREWALL_RULES_PER_LINE && i < conf->count; k++, i++) {
            char text[NET_FW_RULE2_TEXT_MAX];
            net_fw_rule2_format(&conf->rules[i], text, sizeof text);
            put(out, size, &n, k > 0 ? ", \"" : "\"");
            put(out, size, &n, text);
            put(out, size, &n, "\"");
        }
        put(out, size, &n, "]\n");
    } while (i < conf->count);
    i = 0;
    do {
        put(out, size, &n, "network = [");
        for (size_t k = 0; k < FIREWALL_NETWORKS_PER_LINE && i < conf->network_count;
             k++, i++) {
            char text[NETWORK_TEXT_MAX];
            network_format(&conf->networks[i], text);
            put(out, size, &n, k > 0 ? ", \"" : "\"");
            put(out, size, &n, text);
            put(out, size, &n, "\"");
        }
        put(out, size, &n, "]\n");
    } while (i < conf->network_count);
    i = 0;
    do {
        put(out, size, &n, "cap = [");
        for (size_t k = 0; k < FIREWALL_CAPS_PER_LINE && i < conf->cap_count; k++, i++) {
            char text[CAP_TEXT_MAX];
            ksnprintf(text, sizeof text, "%s %lu", conf->caps[i].app,
                      (unsigned long)conf->caps[i].bytes);
            put(out, size, &n, k > 0 ? ", \"" : "\"");
            put(out, size, &n, text);
            put(out, size, &n, "\"");
        }
        put(out, size, &n, "]\n");
    } while (i < conf->cap_count);
    ksnprintf(count, sizeof count, "arp_pins = %lu\n", (unsigned long)conf->pin_count);
    put(out, size, &n, count);
    i = 0;
    do {
        put(out, size, &n, "arp_pin = [");
        for (size_t k = 0; k < FIREWALL_PINS_PER_LINE && i < conf->pin_count; k++, i++) {
            char text[PIN_TEXT_MAX];
            pin_format(&conf->pins[i], text, sizeof text);
            put(out, size, &n, k > 0 ? ", \"" : "\"");
            put(out, size, &n, text);
            put(out, size, &n, "\"");
        }
        put(out, size, &n, "]\n");
    } while (i < conf->pin_count);
    /* The checksum of everything above, as the last line (K404). Only of
     * a whole text: one cut off (n >= size) is never written anyway. */
    if (n < size) {
        uint8_t digest[SHA256_SIZE];
        sha256(out, n, digest);
        char line[sizeof CHECKSUM_KEY + 2 * SHA256_SIZE + 1];
        size_t k = sizeof CHECKSUM_KEY - 1;
        memcpy(line, CHECKSUM_KEY, k);
        for (size_t b = 0; b < SHA256_SIZE; b++) {
            line[k++] = hex_digits[digest[b] >> 4];
            line[k++] = hex_digits[digest[b] & 15];
        }
        line[k++] = '\n';
        line[k] = '\0';
        put(out, size, &n, line);
    } else {
        put(out, size, &n, CHECKSUM_KEY "(cut off)\n");
    }
    return n;
}

static bool blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static const char *skip_blanks(const char *p, const char *end)
{
    while (p < end && blank(*p))
        p++;
    return p;
}

/* A boolean as the settings library writes and reads it. */
static bool parse_bool(const char *p, const char *end, bool *out)
{
    size_t n = (size_t)(end - p);
    static const struct { const char *word; bool value; } words[] = {
        { "true", true }, { "yes", true }, { "on", true },
        { "false", false }, { "no", false }, { "off", false },
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        if (strlen(words[i].word) == n && memcmp(words[i].word, p, n) == 0) {
            *out = words[i].value;
            return true;
        }
    }
    return false;
}

static int hex_value(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* "home MAC12 [SSIDHEX]" (lowercase hex, exactly as network_format). */
static bool network_parse(const char *text, struct net_fw_network *out)
{
    memset(out, 0, sizeof *out);
    if (strncmp(text, "home ", 5) != 0)
        return false;
    const char *p = text + 5;
    for (int i = 0; i < 6; i++) {
        int hi = hex_value(p[0]), lo = hi < 0 ? -1 : hex_value(p[1]);
        if (lo < 0)
            return false;
        out->gateway_mac[i] = (uint8_t)(hi << 4 | lo);
        p += 2;
    }
    if (*p == ' ') {
        p++;
        size_t len = 0;
        while (p[0] != '\0') {
            int hi = hex_value(p[0]), lo = hi < 0 ? -1 : hex_value(p[1]);
            if (lo < 0 || len == sizeof out->ssid)
                return false;
            out->ssid[len++] = (uint8_t)(hi << 4 | lo);
            p += 2;
        }
        if (len == 0)
            return false;
        out->ssid_len = (uint8_t)len;
        out->flags = NET_FW_NETWORK_WIRELESS;
    }
    /* A gateway's MAC is never all zeros (that is "not known"). */
    bool any = false;
    for (int i = 0; i < 6; i++)
        any |= out->gateway_mac[i] != 0;
    out->profile = NET_FW_PROFILE_HOME;
    return *p == '\0' && any;
}

static bool same_network(const struct net_fw_network *a, const struct net_fw_network *b)
{
    return memcmp(a->gateway_mac, b->gateway_mac, 6) == 0 && a->ssid_len == b->ssid_len &&
           memcmp(a->ssid, b->ssid, a->ssid_len <= sizeof a->ssid ? a->ssid_len : 0) == 0;
}

enum list_kind { LIST_ALLOW, LIST_RULE, LIST_NETWORK, LIST_CAP, LIST_GUARD, LIST_PIN };

/* The next blank-separated word of `*p` into out (at most size - 1
 * bytes; false if longer, or none). */
static bool next_word(const char **p, char *out, size_t size)
{
    const char *start = *p;
    while (**p != '\0' && **p != ' ')
        (*p)++;
    size_t n = (size_t)(*p - start);
    if (n == 0 || n >= size)
        return false;
    memcpy(out, start, n);
    out[n] = '\0';
    if (**p == ' ')
        (*p)++;
    return true;
}

/* "A.B.C.D", exactly as ipv4_format writes it. */
static bool ipv4_parse(const char *text, uint32_t *out)
{
    uint32_t value = 0;
    const char *p = text;
    for (int part = 0; part < 4; part++) {
        if (*p < '0' || *p > '9')
            return false;
        uint32_t n = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 4) {
            n = n * 10 + (uint32_t)(*p++ - '0');
            digits++;
        }
        if (n > 255 || (part < 3 && *p++ != '.'))
            return false;
        value = value << 8 | n;
    }
    if (*p != '\0')
        return false;
    char again[16];
    ipv4_format(value, again, sizeof again);
    if (strcmp(again, text) != 0)
        return false;                   /* zeros in front: not as written */
    *out = value;
    return true;
}

/* An `arp_pin` entry (pin_format's text) - a whole, valid pin, or false. */
static bool pin_parse(const char *text, struct net_arp_pin *out)
{
    memset(out, 0, sizeof *out);
    const char *p = text;
    char word[2 * NET_WIFI_SSID_MAX + 1];
    if (!next_word(&p, word, sizeof word))
        return false;
    if (strcmp(word, "wifi") == 0) {
        if (!next_word(&p, word, sizeof word) || strlen(word) % 2 != 0)
            return false;
        size_t len = strlen(word) / 2;
        for (size_t i = 0; i < len; i++) {
            int hi = hex_value(word[2 * i]), lo = hex_value(word[2 * i + 1]);
            if (hi < 0 || lo < 0)
                return false;
            out->ssid[i] = (uint8_t)(hi << 4 | lo);
        }
        out->ssid_len = (uint8_t)len;
        out->flags = NET_ARP_PIN_WIRELESS;
    } else if (strcmp(word, "wired") != 0) {
        return false;
    }
    if (!next_word(&p, word, sizeof word) || !ipv4_parse(word, &out->gateway) ||
        !next_word(&p, word, sizeof word) || !ipv4_parse(word, &out->address) ||
        !next_word(&p, word, sizeof word) || strlen(word) != 12 || *p != '\0' ||
        p[-1] == ' ')
        return false;
    for (int i = 0; i < 6; i++) {
        int hi = hex_value(word[2 * i]), lo = hex_value(word[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out->mac[i] = (uint8_t)(hi << 4 | lo);
    }
    return firewall_arp_pin_valid(out);
}

static bool same_pin_key(const struct net_arp_pin *a, const struct net_arp_pin *b)
{
    return a->gateway == b->gateway && a->address == b->address &&
           a->ssid_len == b->ssid_len &&
           memcmp(a->ssid, b->ssid, a->ssid_len <= sizeof a->ssid ? a->ssid_len : 0) == 0;
}

/* "NAME BYTES": an app's name as NET_APP_CAP takes it and a decimal cap of
 * at least NET_APP_CAP_MIN (no sign, no leading zero, no overflow). */
static bool cap_parse(const char *text, struct netlog_cap *out)
{
    const char *blank_at = strchr(text, ' ');
    if (blank_at == NULL || (size_t)(blank_at - text) >= sizeof out->app)
        return false;
    memset(out, 0, sizeof *out);
    memcpy(out->app, text, (size_t)(blank_at - text));
    if (!netlog_cap_name_ok(out->app))
        return false;
    const char *p = blank_at + 1;
    if (*p < '1' || *p > '9')
        return false;
    uint64_t value = 0;
    for (; *p != '\0'; p++) {
        if (*p < '0' || *p > '9')
            return false;
        uint64_t digit = (uint64_t)(*p - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    out->bytes = value;
    return value >= NET_APP_CAP_MIN;
}

/* One entry of a list, as text: add it. False if it makes no sense. */
static bool take_entry(enum list_kind kind, const char *text, struct firewall_conf *conf)
{
    if (kind == LIST_GUARD) {
        /* "ADDRESS/BITS", exactly as written: no bits past the prefix
         * (net_fw_take_network would mask them: here they are damage). */
        struct net_guard_allow a;
        memset(&a, 0, sizeof a);
        const char *p = text;
        if (strchr(text, '/') == NULL || !net_fw_take_network(&p, &a.address, &a.prefix) ||
            *p != '\0' || conf->guard_allow_count >= NET_GUARD_ALLOW_MAX)
            return false;
        /* The masked value must be what was written. */
        char again[24];
        ksnprintf(again, sizeof again, "%u.%u.%u.%u/%u", a.address >> 24,
                  (a.address >> 16) & 0xFF, (a.address >> 8) & 0xFF, a.address & 0xFF,
                  a.prefix);
        if (strcmp(again, text) != 0 || !net_guard_allow_valid(&a))
            return false;
        for (size_t i = 0; i < conf->guard_allow_count; i++)
            if (conf->guard_allow[i].address == a.address &&
                conf->guard_allow[i].prefix == a.prefix)
                return false;                   /* twice: damage, the first stays */
        conf->guard_allow[conf->guard_allow_count++] = a;
        return true;
    }
    if (kind == LIST_CAP) {
        struct netlog_cap cap;
        if (!cap_parse(text, &cap) || conf->cap_count >= NETLOG_CAPS_MAX)
            return false;
        /* An app twice: which cap did root mean? A problem; the first
         * stays (the caller then fails safe). */
        for (size_t i = 0; i < conf->cap_count; i++)
            if (strcmp(conf->caps[i].app, cap.app) == 0)
                return false;
        conf->caps[conf->cap_count++] = cap;
        return true;
    }
    if (kind == LIST_PIN) {
        struct net_arp_pin pin;
        if (!pin_parse(text, &pin) || conf->pin_count >= NET_ARP_PINS_MAX)
            return false;
        /* A network's address twice: which MAC did root mean? A problem;
         * the first stays (the caller then fails safe). */
        for (size_t i = 0; i < conf->pin_count; i++)
            if (same_pin_key(&conf->pins[i], &pin))
                return false;
        conf->pins[conf->pin_count++] = pin;
        return true;
    }
    if (kind == LIST_NETWORK) {
        struct net_fw_network nw;
        if (!network_parse(text, &nw))
            return false;
        for (size_t i = 0; i < conf->network_count; i++)
            if (same_network(&conf->networks[i], &nw))
                return true;                    /* twice: once is enough */
        if (conf->network_count >= NET_FW_NETWORKS_MAX)
            return false;
        conf->networks[conf->network_count++] = nw;
        return true;
    }
    struct net_fw_rule2 r;
    if (kind == LIST_ALLOW) {
        struct net_fw_rule v1;
        if (!net_fw_rule_parse(text, &v1))
            return false;
        net_fw_rule2_from_v1(&v1, &r);
    } else if (!net_fw_rule2_parse(text, &r) || r.duration_s != 0) {
        return false;                           /* timed rules are never written */
    }
    for (size_t i = 0; i < conf->count; i++)
        if (net_fw_rule2_same(&conf->rules[i], &r))
            return true;
    if (conf->count >= NET_FW_RULES2_MAX)
        return false;                           /* more than fit */
    conf->rules[conf->count++] = r;
    return true;
}

/* A list: ["...", "..."]. Adds its entries; how many made no sense
 * (an entry, or the list's own shape: then the rest of it is lost). */
static size_t parse_list(enum list_kind kind, const char *p, const char *end,
                         struct firewall_conf *conf)
{
    size_t problems = 0;
    if (p >= end || *p != '[')
        return 1;
    p++;
    for (;;) {
        p = skip_blanks(p, end);
        if (p < end && *p == ']')
            return problems + (skip_blanks(p + 1, end) != end);
        if (p >= end || *p != '"')
            return problems + 1;
        const char *start = ++p;
        while (p < end && *p != '"' && *p != '\\')
            p++;
        if (p >= end || *p != '"')
            return problems + 1;                /* unterminated, or an escape */
        char text[NET_FW_RULE2_TEXT_MAX];
        size_t n = (size_t)(p - start);
        if (n < sizeof text) {
            memcpy(text, start, n);
            text[n] = '\0';
        }
        if (n >= sizeof text || !take_entry(kind, text, conf))
            problems++;
        p = skip_blanks(p + 1, end);
        if (p < end && *p == ',')
            p++;
        else if (p >= end || *p != ']')
            return problems + 1;
    }
}

/* A checksum's value: "sha256 " and 64 lowercase hex digits, the SHA-256
 * of text[0..covered). */
static bool checksum_matches(const char *p, const char *end, const char *text, size_t covered)
{
    static const char prefix[] = "sha256 ";
    if ((size_t)(end - p) != sizeof prefix - 1 + 2 * SHA256_SIZE ||
        memcmp(p, prefix, sizeof prefix - 1) != 0)
        return false;
    p += sizeof prefix - 1;
    uint8_t want[SHA256_SIZE];
    for (size_t b = 0; b < SHA256_SIZE; b++) {
        int hi = hex_value(p[2 * b]), lo = hex_value(p[2 * b + 1]);
        if (hi < 0 || lo < 0)
            return false;
        want[b] = (uint8_t)(hi << 4 | lo);
    }
    uint8_t got[SHA256_SIZE];
    sha256(text, covered, got);
    return memcmp(want, got, SHA256_SIZE) == 0;
}

/* A version number: 1 to FIREWALL_CONF_VERSION (a later one is a file
 * this kernel can't fully understand: damage, as far as it can tell). */
static bool parse_version(const char *p, const char *end, unsigned *out)
{
    if (end - p != 1 || *p < '1' || *p > '0' + FIREWALL_CONF_VERSION)
        return false;
    *out = (unsigned)(*p - '0');
    return true;
}

/* A count (of rules, of caps): a decimal number, at most `max` (< 1000). */
static bool parse_count(const char *p, const char *end, uint32_t max, uint32_t *out)
{
    uint32_t value = 0;
    if (p >= end || end - p > 3)
        return false;
    for (; p < end; p++) {
        if (*p < '0' || *p > '9')
            return false;
        value = value * 10 + (uint32_t)(*p - '0');
    }
    if (value > max)
        return false;
    *out = value;
    return true;
}

size_t firewall_parse(const char *text, size_t length, struct firewall_conf *conf,
                      struct firewall_parse_info *info)
{
    size_t problems = 0, rule_damage = 0, unknown = 0;
    bool in_section = false, seen_enabled = false, seen_ping = false, seen_strict = false;
    bool seen_version = false, saw_allow = false, seen_rules = false, saw_rule = false;
    bool seen_caps = false, saw_cap = false, seen_checksum = false, after_checksum = false;
    bool seen_guard = false, seen_guard_allow = false, seen_pins = false, saw_pin = false;
    unsigned version = 1;
    uint32_t rules_said = 0, caps_said = 0, pins_said = 0;
    conf->count = 0;
    conf->network_count = 0;
    conf->cap_count = 0;
    conf->guard_allow_count = 0;
    conf->pin_count = 0;
    /* Lines may be as long as the file (bounded by the caller:
     * FIREWALL_STORE_MAX on disk); a G7 build's "allow" line may be
     * longer than SETTINGS_LINE_MAX. */
    const char *p = text, *end = text + length;
    while (p < end) {
        const char *line = p;
        while (p < end && *p != '\n')
            p++;
        const char *line_end = p;
        if (p < end)
            p++;                                /* the '\n' */
        /* A comment runs from '#' or ';' outside quotes to the end. */
        bool quoted = false;
        for (const char *q = line; q < line_end; q++) {
            if (*q == '"')
                quoted = !quoted;
            else if (!quoted && (*q == '#' || *q == ';')) {
                line_end = q;
                break;
            }
        }
        const char *q = skip_blanks(line, line_end);
        while (line_end > q && blank(line_end[-1]))
            line_end--;
        if (q == line_end)
            continue;
        /* Text after the checksum is not covered by it: damage (the kernel
         * writes the checksum last). Comments and blank lines aside. */
        if (seen_checksum)
            after_checksum = true;
        if (*q == '[') {
            in_section = line_end - q == 10 && memcmp(q, "[firewall]", 10) == 0;
            continue;
        }
        if (!in_section)
            continue;
        const char *key = q;
        while (q < line_end && !blank(*q) && *q != '=')
            q++;
        size_t key_length = (size_t)(q - key);
        q = skip_blanks(q, line_end);
        if (q >= line_end || *q != '=') {
            problems++;
            continue;
        }
        q = skip_blanks(q + 1, line_end);
#define KEY(word) (key_length == sizeof word - 1 && memcmp(key, word, sizeof word - 1) == 0)
        /* A key twice: which one did root mean? A problem (the caller
         * then fails safe); the later one is not taken. */
        if (KEY("enabled")) {
            problems += seen_enabled || !parse_bool(q, line_end, &conf->enabled);
            seen_enabled = true;
        } else if (KEY("ping")) {
            problems += seen_ping || !parse_bool(q, line_end, &conf->ping);
            seen_ping = true;
        } else if (KEY("strict")) {
            problems += seen_strict || !parse_bool(q, line_end, &conf->strict);
            seen_strict = true;
        } else if (KEY("guard")) {
            problems += seen_guard || !parse_bool(q, line_end, &conf->guard);
            seen_guard = true;
        } else if (KEY("guard_allow")) {
            /* A second list: which did root mean? A problem; its entries
             * are not taken (they could only exempt more). */
            if (seen_guard_allow) {
                problems++;
            } else {
                problems += parse_list(LIST_GUARD, q, line_end, conf);
            }
            seen_guard_allow = true;
        } else if (KEY("version")) {
            bool ok = !seen_version && parse_version(q, line_end, &version);
            problems += !ok;
            rule_damage += !ok;             /* a v2 file read as v1 loses its checks */
            seen_version = true;
        } else if (KEY("rules")) {
            bool ok = !seen_rules && parse_count(q, line_end, NET_FW_RULES2_MAX, &rules_said);
            problems += !ok;
            rule_damage += !ok;
            seen_rules = true;
        } else if (KEY("checksum")) {
            /* Of every byte before this line (K404). Twice, or wrong:
             * damage that may have cost a rule. */
            bool ok = !seen_checksum &&
                      checksum_matches(q, line_end, text, (size_t)(line - text));
            problems += !ok;
            rule_damage += !ok;
            seen_checksum = true;
        } else if (KEY("caps")) {
            problems += seen_caps || !parse_count(q, line_end, NETLOG_CAPS_MAX, &caps_said);
            seen_caps = true;
        } else if (KEY("cap")) {
            saw_cap = true;
            problems += parse_list(LIST_CAP, q, line_end, conf);
        } else if (KEY("allow")) {
            saw_allow = true;
            problems += parse_list(LIST_ALLOW, q, line_end, conf);
        } else if (KEY("rule")) {
            saw_rule = true;
            size_t bad = parse_list(LIST_RULE, q, line_end, conf);
            problems += bad;
            rule_damage += bad;
        } else if (KEY("network")) {
            problems += parse_list(LIST_NETWORK, q, line_end, conf);
        } else if (KEY("arp_pins")) {
            problems += seen_pins || !parse_count(q, line_end, NET_ARP_PINS_MAX, &pins_said);
            seen_pins = true;
        } else if (KEY("arp_pin")) {
            saw_pin = true;
            problems += parse_list(LIST_PIN, q, line_end, conf);
        } else {
            unknown++;
        }
#undef KEY
    }
    /* A G7 file may hold keys of its own (kept, ignored). A version 2
     * file holds only what firewall_format writes: an unknown key there is
     * a damaged one - perhaps a `rule` line's - and the count of rules
     * must be there and right, or a rule was lost on the way. A file
     * with `rule` lines or a count is one, whatever its version line (that
     * line may be the damaged one). */
    if (version >= 2 || seen_rules || saw_rule) {
        problems += unknown;
        rule_damage += unknown;
        if (!seen_rules || rules_said != conf->count) {
            problems++;
            rule_damage++;
        }
    }
    /* Version 4 ends with its checksum: none (a cut file) is damage; so is
     * anything after it. */
    if ((version >= 4 && !seen_checksum) || after_checksum) {
        problems++;
        rule_damage++;
    }
    /* Version 5 always says whether the guard is on (K413). */
    if (version >= 5 && !seen_guard)
        problems++;
    /* Version 6 always says how many pins it holds (K807); an `arp_pin`
     * line or a count in any file must agree with it. */
    if ((version >= 6 || seen_pins || saw_pin) && (!seen_pins || pins_said != conf->pin_count))
        problems++;
    /* Version 3 always says how many caps it holds (a version 2 file has
     * none); a `cap` line or a count in any file must agree with it. */
    if ((version >= 3 || seen_caps || saw_cap) && (!seen_caps || caps_said != conf->cap_count))
        problems++;
    /* Neither a G7 file (G7 always wrote an `allow` line, "[]" when
     * empty) nor a version 2 or 3 one: cut short before either shape
     * shows, or damaged - its strict line may be the part that is gone. */
    if (version < 2 && !seen_rules && !saw_rule && !saw_allow) {
        problems++;
        rule_damage++;
    }
    if (info != NULL) {
        info->migrated = saw_allow;
        /* A whole version 2 or 3 file: written again as today's. (A damaged
         * one is not: its forced state must not replace what root wrote.) */
        info->outdated = seen_version && version >= 2 && version < FIREWALL_CONF_VERSION &&
                         problems == 0;
        info->rule_problems = rule_damage;
    }
    return problems;
}

size_t firewall_restore_blocks(struct firewall_conf *conf, const struct firewall_conf *good,
                               size_t *no_room)
{
    size_t added = 0, left = 0;
    for (size_t i = 0; i < good->count; i++) {
        const struct net_fw_rule2 *r = &good->rules[i];
        if (r->action != NET_FW_BLOCK)
            continue;
        bool there = false;
        for (size_t k = 0; k < conf->count && !there; k++)
            there = net_fw_rule2_same(&conf->rules[k], r);
        if (there)
            continue;
        if (conf->count >= NET_FW_RULES2_MAX) {
            left++;
            continue;
        }
        conf->rules[conf->count++] = *r;
        added++;
    }
    /* Pinned ARP entries (K807): one the damaged file lost comes back -
     * not one whose network and address the file pins otherwise. */
    for (size_t i = 0; i < good->pin_count; i++) {
        bool there = false;
        for (size_t k = 0; k < conf->pin_count && !there; k++)
            there = same_pin_key(&conf->pins[k], &good->pins[i]);
        if (there)
            continue;
        if (conf->pin_count >= NET_ARP_PINS_MAX) {
            left++;
            continue;
        }
        conf->pins[conf->pin_count++] = good->pins[i];
        added++;
    }
    if (no_room != NULL)
        *no_room = left;
    return added;
}

/* --------------------------------------------------- the file, on disk -- */

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* A save interrupted by a crash: finish or undo it. With vfs_save_atomic
 * only a .new can be left (deleted: the file itself is whole, old or
 * new); a .old is from an older build's swap. On a disk that takes no
 * writes nothing here succeeds, and nothing needs to: the file is read as
 * it is. */
static void store_recover(const char *conf)
{
    char fresh[FILE_PATH_MAX], old[FILE_PATH_MAX];
    if ((size_t)ksnprintf(fresh, sizeof fresh, "%s.new", conf) >= sizeof fresh ||
        (size_t)ksnprintf(old, sizeof old, "%s.old", conf) >= sizeof old)
        return;                                 /* (no such names can exist) */
    if (exists(conf)) {
        vfs_unlink(fresh);
        vfs_unlink(old);
    } else if (exists(old) && exists(fresh)) {
        if (vfs_rename(fresh, conf) == 0)
            vfs_unlink(old);
    } else if (exists(old)) {
        vfs_rename(old, conf);
    } else if (exists(fresh)) {
        vfs_unlink(fresh);
    }
}

int firewall_store_read(const char *path, struct firewall_saved *out)
{
    memset(out, 0, sizeof *out);
    out->conf.enabled = true;                   /* what no file means */
    out->conf.guard = true;
    store_recover(path);
    void *data = NULL;
    size_t size = 0;
    int err = vfs_read_whole(path, FIREWALL_STORE_MAX, &data, &size);
    if (err < 0)
        return err;
    struct firewall_parse_info info;
    out->problems = firewall_parse(data, size, &out->conf, &info);
    out->migrated = info.migrated;
    out->outdated = info.outdated;
    size_t in_rules = info.rule_problems;
    kfree(data);
    if (out->problems > 0) {
        /* Fail safe (the header): the valid rules, but on and no pings -
         * and strict if a rule may be lost. */
        bool want_strict = in_rules > 0 || out->conf.strict;
        out->forced = !out->conf.enabled || out->conf.ping || want_strict != out->conf.strict ||
                      !out->conf.guard;
        out->conf.enabled = true;
        out->conf.ping = false;
        out->conf.strict = want_strict;
        out->conf.guard = true;                 /* (K413: off is more open) */
    }
    return 0;
}

int firewall_store_write(const char *path, const struct firewall_conf *conf)
{
    char *text = kmalloc(FIREWALL_STORE_MAX);
    if (text == NULL)
        return -ENOMEM;
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, conf);
    /* path.new, synced, then in the old file's place in one step: a power
     * cut leaves the old rules or the new ones, never none. */
    int err = n >= FIREWALL_STORE_MAX ? -EFBIG  /* (256 of the longest fit) */
            : vfs_save_atomic(path, text, n, FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
    kfree(text);
    return err;
}
