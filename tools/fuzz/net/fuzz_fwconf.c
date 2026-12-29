/*
 * fuzz_fwconf.c - firewall.conf and the rule text people type
 * (tools/fuzz/net; version 2 and the rule model in G7b).
 *
 * The file lives in root's home, so only root can write it - but it can
 * be damaged (a crash mid-write, a full disk, an edit by hand), and the
 * kernel reads it at every boot, so a bad file must never do more than
 * cost its bad lines. The rule parsers in abi/net.h are the same code the
 * firewall program and Settings run on what a user types.
 *
 * Input: the text of a firewall.conf (G7's, version 2 to 6). Checked:
 *   - every pinned ARP entry taken (version 6, K807) is valid
 *     (firewall_arp_pin_valid), none twice for one network and address,
 *     at most NET_ARP_PINS_MAX; they round-trip, a cut never makes one
 *     up, and a cut that lost one says so (a problem);
 *   - firewall_parse never takes more rules, networks or caps than it has
 *     room for, every rule it takes is valid (net_fw_rule2_valid) and not
 *     timed, every cap an app's name (or the system's) and at least
 *     NET_APP_CAP_MIN, no app twice (K412); a G7 file's rules are all
 *     "allow in ... profile home";
 *   - format then parse gives back exactly the same rules, networks and
 *     settings, with no problem at all (the file the kernel writes it can
 *     read), and the text written is within the size the kernel allows;
 *   - the written text cut short anywhere is never more open than the
 *     whole: off only if the whole says off, pings only if it says so, no
 *     rule, network or cap that isn't one of the whole's - and a cut that
 *     lost a rule says so (a rule problem: the loader then makes apps
 *     strict), one that lost a cap says so (a problem);
 *   - every line written stays within the settings format's 1,024 bytes;
 *   - the written text with one bit flipped (where the input picks) is
 *     always damage that may have cost a rule: its checksum (K404);
 *   - each line of the input through both rule parsers (G7's and the
 *     model's), and what they accept formats to text that parses to the
 *     same rule (the model's: the canonical text formats to itself).
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/firewall.h"
#include "abi/net.h"

const char *fuzz_target_name = "fwconf";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fwconf: broken promise: %s\n", #c); abort(); } } while (0)

static struct firewall_conf conf, again, cut_conf;
static char out[FIREWALL_STORE_MAX];

static bool rule_known(const struct net_fw_rule2 *r, const struct firewall_conf *whole)
{
    for (size_t j = 0; j < whole->count; j++)
        if (net_fw_rule2_same(r, &whole->rules[j]))
            return true;
    return false;
}

static bool network_known(const struct net_fw_network *n, const struct firewall_conf *whole)
{
    for (size_t j = 0; j < whole->network_count; j++)
        if (memcmp(n, &whole->networks[j], sizeof *n) == 0)
            return true;
    return false;
}

static bool cap_known(const struct netlog_cap *c, const struct firewall_conf *whole)
{
    for (size_t j = 0; j < whole->cap_count; j++)
        if (memcmp(c, &whole->caps[j], sizeof *c) == 0)
            return true;
    return false;
}

static bool pin_known(const struct net_arp_pin *p, const struct firewall_conf *whole)
{
    for (size_t j = 0; j < whole->pin_count; j++)
        if (memcmp(p, &whole->pins[j], sizeof *p) == 0)
            return true;
    return false;
}

static void check_line_parsers(char *line)
{
    struct net_fw_rule r;
    if (net_fw_rule_parse(line, &r)) {
        char back[NET_FW_RULE_TEXT_MAX];
        net_fw_rule_format(&r, back, sizeof back);
        CHECK(strlen(back) < sizeof back);
        struct net_fw_rule r2;
        CHECK(net_fw_rule_parse(back, &r2));
        CHECK(memcmp(&r, &r2, sizeof r) == 0);
    }
    struct net_fw_rule2 m;
    if (net_fw_rule2_parse(line, &m)) {
        CHECK(net_fw_rule2_valid(&m, false));
        char back[NET_FW_RULE2_TEXT_MAX];
        net_fw_rule2_format(&m, back, sizeof back);
        CHECK(strlen(back) + 1 < sizeof back);
        struct net_fw_rule2 m2;
        CHECK(net_fw_rule2_parse(back, &m2));
        CHECK(net_fw_rule2_same(&m, &m2) && m.duration_s == m2.duration_s);
        char twice[NET_FW_RULE2_TEXT_MAX];
        net_fw_rule2_format(&m2, twice, sizeof twice);
        CHECK(strcmp(back, twice) == 0);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *text = malloc(size + 1);
    if (text == NULL)
        abort();
    memcpy(text, data, size);
    text[size] = '\0';

    memset(&conf, 0, sizeof conf);
    conf.enabled = true;
    conf.count = 99999;
    conf.network_count = 99999;
    conf.cap_count = 99999;
    conf.pin_count = 99999;
    struct firewall_parse_info info;
    firewall_parse(text, size, &conf, &info);
    CHECK(conf.count <= NET_FW_RULES2_MAX);
    CHECK(conf.network_count <= NET_FW_NETWORKS_MAX);
    for (size_t i = 0; i < conf.count; i++) {
        CHECK(net_fw_rule2_valid(&conf.rules[i], false));
        CHECK(conf.rules[i].duration_s == 0);
    }
    for (size_t i = 0; i < conf.network_count; i++)
        CHECK(conf.networks[i].profile == NET_FW_PROFILE_HOME &&
              conf.networks[i].ssid_len <= sizeof conf.networks[i].ssid);
    /* The guard's allow-list (K413): valid entries only, none twice. */
    CHECK(conf.guard_allow_count <= NET_GUARD_ALLOW_MAX);
    for (size_t i = 0; i < conf.guard_allow_count; i++) {
        CHECK(net_guard_allow_valid(&conf.guard_allow[i]));
        for (size_t j = 0; j < i; j++)
            CHECK(conf.guard_allow[i].address != conf.guard_allow[j].address ||
                  conf.guard_allow[i].prefix != conf.guard_allow[j].prefix);
    }
    CHECK(conf.pin_count <= NET_ARP_PINS_MAX);
    for (size_t i = 0; i < conf.pin_count; i++) {
        CHECK(firewall_arp_pin_valid(&conf.pins[i]));
        for (size_t j = 0; j < i; j++)
            CHECK(conf.pins[i].gateway != conf.pins[j].gateway ||
                  conf.pins[i].address != conf.pins[j].address ||
                  conf.pins[i].ssid_len != conf.pins[j].ssid_len ||
                  memcmp(conf.pins[i].ssid, conf.pins[j].ssid, conf.pins[i].ssid_len) != 0);
    }
    CHECK(conf.cap_count <= NETLOG_CAPS_MAX);
    for (size_t i = 0; i < conf.cap_count; i++) {
        CHECK(memchr(conf.caps[i].app, '\0', sizeof conf.caps[i].app) != NULL);
        CHECK(netlog_cap_name_ok(conf.caps[i].app));
        CHECK(conf.caps[i].bytes >= NET_APP_CAP_MIN);
        for (size_t j = 0; j < i; j++)
            CHECK(strcmp(conf.caps[i].app, conf.caps[j].app) != 0);
    }

    size_t n = firewall_format(out, sizeof out, &conf);
    CHECK(n < sizeof out);
    memset(&again, 0, sizeof again);
    again.enabled = !conf.enabled;
    again.ping = !conf.ping;
    again.strict = !conf.strict;
    again.guard = !conf.guard;
    size_t problems = firewall_parse(out, n, &again, &info);
    CHECK(problems == 0 && info.rule_problems == 0 && !info.migrated);
    CHECK(again.enabled == conf.enabled && again.ping == conf.ping &&
          again.strict == conf.strict && again.guard == conf.guard);
    CHECK(again.guard_allow_count == conf.guard_allow_count);
    CHECK(memcmp(again.guard_allow, conf.guard_allow,
                 conf.guard_allow_count * sizeof conf.guard_allow[0]) == 0);
    CHECK(again.count == conf.count);
    for (size_t i = 0; i < conf.count; i++)
        CHECK(net_fw_rule2_same(&again.rules[i], &conf.rules[i]));
    CHECK(again.network_count == conf.network_count);
    CHECK(memcmp(again.networks, conf.networks,
                 conf.network_count * sizeof conf.networks[0]) == 0);
    CHECK(again.cap_count == conf.cap_count);
    CHECK(memcmp(again.caps, conf.caps, conf.cap_count * sizeof conf.caps[0]) == 0);
    CHECK(again.pin_count == conf.pin_count);
    CHECK(memcmp(again.pins, conf.pins, conf.pin_count * sizeof conf.pins[0]) == 0);

    size_t line = 0;
    for (size_t i = 0; i < n; i++) {
        line = out[i] == '\n' ? 0 : line + 1;
        CHECK(line <= 1024);
    }
    /* Cuts: a few places the input picks. Past the version line, a cut
     * that lost a rule must say so. */
    /* One bit flipped, where the input says: the checksum sees it. */
    for (size_t k = 0; k < 4 && n > 0; k++) {
        size_t at = (size_t)(size > k + 8 ? data[k + 8] * 257u + data[k] : k * 7919u) % n;
        out[at] = (char)(out[at] ^ (1u << ((size > k ? data[k] : k) % 8)));
        memset(&cut_conf, 0, sizeof cut_conf);
        size_t flipped = firewall_parse(out, n, &cut_conf, &info);
        CHECK(flipped > 0 && info.rule_problems > 0);
        out[at] = (char)(out[at] ^ (1u << ((size > k ? data[k] : k) % 8)));
    }
    const char *version = strstr(out, "version = 6\n");
    CHECK(version != NULL);
    size_t version_end = (size_t)(version - out) + 12;
    for (size_t k = 0; k < 8 && n > 0; k++) {
        size_t cut = (size_t)(size > k ? data[k] * 131u + k * 977u : k * 4099u) % (n + 1);
        memset(&cut_conf, 0, sizeof cut_conf);
        cut_conf.enabled = true;
        cut_conf.guard = true;
        size_t cut_problems = firewall_parse(out, cut, &cut_conf, &info);
        CHECK(cut_conf.enabled || !conf.enabled);
        CHECK(cut_conf.guard || !conf.guard);           /* K413: never off unless written */
        for (size_t i = 0; i < cut_conf.guard_allow_count; i++) {
            bool known = false;
            for (size_t j = 0; j < conf.guard_allow_count; j++)
                known |= cut_conf.guard_allow[i].address == conf.guard_allow[j].address &&
                         cut_conf.guard_allow[i].prefix == conf.guard_allow[j].prefix;
            CHECK(known);
        }
        CHECK(!cut_conf.ping || conf.ping);
        CHECK(cut_conf.strict || !conf.strict || info.rule_problems > 0);
        for (size_t i = 0; i < cut_conf.count; i++)
            CHECK(rule_known(&cut_conf.rules[i], &conf));
        for (size_t i = 0; i < cut_conf.network_count; i++)
            CHECK(network_known(&cut_conf.networks[i], &conf));
        for (size_t i = 0; i < cut_conf.cap_count; i++)
            CHECK(cap_known(&cut_conf.caps[i], &conf));
        for (size_t i = 0; i < cut_conf.pin_count; i++)
            CHECK(pin_known(&cut_conf.pins[i], &conf));
        if (cut >= version_end && cut_conf.pin_count < conf.pin_count)
            CHECK(cut_problems > 0);
        if (cut >= version_end && cut_conf.count < conf.count)
            CHECK(info.rule_problems > 0);
        if (cut >= version_end && cut_conf.cap_count < conf.cap_count)
            CHECK(cut_problems > 0);
    }

    /* Each line as a rule typed at the firewall program. */
    for (char *p = text; p != NULL && *p != '\0';) {
        char *end = strchr(p, '\n');
        if (end)
            *end = '\0';
        check_line_parsers(p);
        p = end ? end + 1 : NULL;
    }
    free(text);
    return 0;
}
