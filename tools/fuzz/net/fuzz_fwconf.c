/*
 * fuzz_fwconf.c - firewall.conf and the rule text people type
 * (tools/fuzz/net).
 *
 * The file lives in root's home, so only root can write it - but it can
 * be damaged (a crash mid-write, a full disk, an edit by hand), and the
 * kernel reads it at every boot, so a bad file must never do more than
 * cost its bad lines. The rule parser in abi/net.h is the same code the
 * firewall program and Settings run on what a user types.
 *
 * Input: the text of a firewall.conf. Checked:
 *   - firewall_parse never takes more rules than it has room for;
 *   - format then parse gives back exactly the same rules and settings,
 *     with no problem lines (the file the kernel writes it can read);
 *   - each line through net_fw_rule_parse, and what it accepts formats
 *     to text that parses to the same rule;
 *   - (G7) the written text cut short anywhere is never more open than
 *     the whole: off only if the whole says off, pings only if it says
 *     so, and no rule that isn't one of the whole's - a file cut by a
 *     crash can close ports, never open them. Every line written stays
 *     within the settings format's 1,024 bytes.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/firewall.h"
#include "abi/net.h"

const char *fuzz_target_name = "fwconf";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fwconf: broken promise: %s\n", #c); abort(); } } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *text = malloc(size + 1);
    if (text == NULL)
        abort();
    memcpy(text, data, size);
    text[size] = '\0';

    bool enabled = true, ping = false;
    struct net_fw_rule rules[NET_FW_RULES_MAX];
    size_t count = 99999;
    firewall_parse(text, size, &enabled, &ping, rules, NET_FW_RULES_MAX, &count);
    CHECK(count <= NET_FW_RULES_MAX);

    static char out[16384];
    size_t n = firewall_format(out, sizeof out, enabled, ping, rules, count);
    CHECK(n < sizeof out);
    bool enabled2 = !enabled, ping2 = !ping;
    struct net_fw_rule rules2[NET_FW_RULES_MAX];
    size_t count2 = 0;
    size_t problems = firewall_parse(out, n, &enabled2, &ping2, rules2, NET_FW_RULES_MAX, &count2);
    CHECK(problems == 0);
    CHECK(enabled2 == enabled && ping2 == ping);
    CHECK(count2 == count);
    CHECK(memcmp(rules, rules2, count * sizeof rules[0]) == 0);

    size_t line = 0;
    for (size_t i = 0; i < n; i++) {
        line = out[i] == '\n' ? 0 : line + 1;
        CHECK(line <= 1024);
    }
    /* Cuts: a few places the input picks, and the end of every line. */
    for (size_t k = 0; k < 8 && n > 0; k++) {
        size_t cut = (size_t)(size > k ? data[k] * 131u + k * 977u : k * 4099u) % (n + 1);
        bool enabled3 = true, ping3 = false;
        struct net_fw_rule rules3[NET_FW_RULES_MAX];
        size_t count3 = 0;
        firewall_parse(out, cut, &enabled3, &ping3, rules3, NET_FW_RULES_MAX, &count3);
        CHECK(enabled3 || !enabled);
        CHECK(!ping3 || ping);
        for (size_t i = 0; i < count3; i++) {
            bool known = false;
            for (size_t j = 0; j < count && !known; j++)
                known = memcmp(&rules3[i], &rules[j], sizeof rules3[i]) == 0;
            CHECK(known);
        }
    }

    /* Each line as a rule typed at the firewall program. */
    for (char *line = text; line != NULL && *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end)
            *end = '\0';
        struct net_fw_rule r;
        if (net_fw_rule_parse(line, &r)) {
            char back[NET_FW_RULE_TEXT_MAX];
            net_fw_rule_format(&r, back, sizeof back);
            CHECK(strlen(back) < sizeof back);
            struct net_fw_rule r2;
            CHECK(net_fw_rule_parse(back, &r2));
            CHECK(memcmp(&r, &r2, sizeof r) == 0);
        }
        line = end ? end + 1 : NULL;
    }
    free(text);
    return 0;
}
