/*
 * net_ops_test.c - the SYS_NET operation numbers stay unique and stable
 * (K410; `make host-tests`).
 *
 * SYS_NET is one system call shared by several parts of the kernel: the
 * IP stack (abi/net.h's first operations), Wi-Fi, the firewall, the
 * network service's channel (abi/netservice.h), the network's access
 * switch and connection log, the guard, and each app's use. net.c's
 * net_syscall hands each BAND of numbers to its part. Two operations with
 * one number, or one outside its part's band, would send a program's
 * call to the wrong code - and G7 had a near miss. The numbers are also
 * the frozen app interface: a number that moves breaks every program
 * built before.
 *
 * So this check:
 *   1. pins every operation's number (PINNED below): a changed number
 *      fails, naming it;
 *   2. finds every operation the headers define (build/host/net_ops.h,
 *      made by the GNUmakefile from the headers' operation blocks): one
 *      that isn't pinned fails, so a new operation must be added here,
 *      where 3 and 4 judge it;
 *   3. no two operations share a number;
 *   4. each operation lies in its part's band (net_syscall's), the bands
 *      do not overlap, and the headers' FIRST / LAST names agree with the
 *      bands.
 * A new band in net_syscall needs a line in BANDS too.
 */
#include <stdio.h>
#include <string.h>
#include "abi/net.h"
#include "abi/netservice.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); \
                                       failures++; } } while (0)

struct op { const char *name; unsigned value; };

/* What the headers say (each operation's macro, so its value now). */
static const struct op HEADERS[] = {
#define X(name) { #name, name },
#include "net_ops.h"
#undef X
};

/* What the numbers must stay: written out, never taken from the headers. */
static const struct op PINNED[] = {
    { "NET_STATUS", 0 }, { "NET_INFO", 1 }, { "NET_PING", 2 }, { "NET_DNS", 16 },
    { "NET_WIFI_STATUS", 32 }, { "NET_WIFI_SCAN", 33 }, { "NET_WIFI_RESULTS", 34 },
    { "NET_WIFI_CONNECT", 35 }, { "NET_WIFI_DISCONNECT", 36 }, { "NET_WIFI_FORGET", 37 },
    { "NET_WIFI_KNOWN", 38 }, { "NET_WIFI_ENABLE", 39 }, { "NET_WIFI_LOG", 40 },
    { "NET_WIFI_KNOWN_SET", 41 }, { "NET_WIFI_POWER_SAVE", 42 },
    { "NET_FW_STATUS", 48 }, { "NET_FW_RULES", 49 }, { "NET_FW_ADD", 50 },
    { "NET_FW_REMOVE", 51 }, { "NET_FW_SET", 52 }, { "NET_FW_DROPS", 53 },
    { "NET_FW_CHECK", 54 }, { "NET_FW_CLEAR", 55 }, { "NET_FW_RULE_ADD", 56 },
    { "NET_FW_RULE_REMOVE", 57 }, { "NET_FW_REPORT", 58 }, { "NET_FW_EXPLAIN", 59 },
    { "NET_FW_NETWORK_SET", 60 }, { "NET_FW_NETWORKS", 61 }, { "NET_FW_ARP_PIN_SET", 62 },
    { "NET_FW_ARP_PINS", 63 },
    { "NET_SVC_ATTACH", 64 }, { "NET_SVC_WAIT", 65 }, { "NET_SVC_DHCP_SEND", 66 },
    { "NET_SVC_ADDRESS", 67 }, { "NET_SVC_EAPOL_SEND", 68 }, { "NET_SVC_KEYS", 69 },
    { "NET_SVC_HANDSHAKE_FAILED", 70 },
    { "NET_REPORT", 80 }, { "NET_OFF", 81 }, { "NET_CONN_LOG", 82 },
    { "NET_GUARD_LIST", 96 }, { "NET_GUARD_STATUS", 97 }, { "NET_GUARD_UNBLOCK", 98 },
    { "NET_GUARD_SET", 99 },
    { "NET_APP_USAGE", 100 }, { "NET_APP_CAP", 101 },
};

/* net_syscall's bands (src/net/net.c), each with the prefix its
 * operations' names carry. The IP stack's band is what is left below 32. */
struct band { const char *part, *prefix; unsigned first, last; };
static const struct band BANDS[] = {
    { "the IP stack", "NET_", 0, 31 },
    { "Wi-Fi", "NET_WIFI_", NET_WIFI_STATUS, NET_WIFI_POWER_SAVE },
    { "the firewall", "NET_FW_", NET_FW_STATUS, 63 },
    { "the network service", "NET_SVC_", NET_SVC_FIRST, NET_SVC_LAST },
    { "access and the log", "NET_", NET_REPORT, NET_CONN_LOG },
    { "the guard", "NET_GUARD_", NET_GUARD_FIRST, NET_GUARD_LAST },
    { "each app's use", "NET_APP_", NET_APP_FIRST, NET_APP_LAST },
};

#define COUNT(a) (sizeof(a) / sizeof(a)[0])

static const struct op *find(const struct op *list, size_t n, const char *name)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, name) == 0)
            return &list[i];
    return NULL;
}

int main(void)
{
    /* 1 and 2: the headers and the pinned list name the same operations,
     * with the same numbers. */
    for (size_t i = 0; i < COUNT(HEADERS); i++) {
        const struct op *pin = find(PINNED, COUNT(PINNED), HEADERS[i].name);
        CHECK(pin != NULL, "%s (%u) is not pinned in tests/host/net_ops_test.c: add it there",
              HEADERS[i].name, HEADERS[i].value);
        CHECK(pin == NULL || pin->value == HEADERS[i].value,
              "%s moved from %u to %u: SYS_NET numbers are ABI", HEADERS[i].name,
              pin ? pin->value : 0, HEADERS[i].value);
    }
    for (size_t i = 0; i < COUNT(PINNED); i++)
        CHECK(find(HEADERS, COUNT(HEADERS), PINNED[i].name) != NULL,
              "%s is pinned but no header's operation block defines it", PINNED[i].name);

    /* 3: unique. */
    for (size_t i = 0; i < COUNT(HEADERS); i++)
        for (size_t j = i + 1; j < COUNT(HEADERS); j++)
            CHECK(HEADERS[i].value != HEADERS[j].value, "%s and %s are both %u",
                  HEADERS[i].name, HEADERS[j].name, HEADERS[i].value);

    /* 4: the bands are in order and apart, and each operation sits in the
     * one band whose part it belongs to (the most specific prefix). */
    for (size_t i = 0; i < COUNT(BANDS); i++) {
        CHECK(BANDS[i].first <= BANDS[i].last, "%s's band is empty", BANDS[i].part);
        if (i > 0)
            CHECK(BANDS[i - 1].last < BANDS[i].first, "%s's band overlaps %s's",
                  BANDS[i - 1].part, BANDS[i].part);
    }
    for (size_t i = 0; i < COUNT(HEADERS); i++) {
        const struct band *in = NULL;
        size_t best = 0;
        for (size_t b = 0; b < COUNT(BANDS); b++) {
            if (HEADERS[i].value >= BANDS[b].first && HEADERS[i].value <= BANDS[b].last)
                in = &BANDS[b];
        }
        CHECK(in != NULL, "%s (%u) is in no band of net_syscall: nothing would answer it",
              HEADERS[i].name, HEADERS[i].value);
        /* The longest prefix of the name that some band has names its part. */
        for (size_t b = 0; b < COUNT(BANDS); b++) {
            size_t n = strlen(BANDS[b].prefix);
            if (strncmp(HEADERS[i].name, BANDS[b].prefix, n) == 0 && n > best)
                best = n;
        }
        CHECK(in == NULL || strlen(in->prefix) == best,
              "%s (%u) is in %s's band, not its own part's", HEADERS[i].name,
              HEADERS[i].value, in ? in->part : "");
    }

    if (failures == 0)
        printf("the %zu SYS_NET operations are pinned, unique and in their bands\n",
               COUNT(HEADERS));
    return failures == 0 ? 0 : 1;
}
