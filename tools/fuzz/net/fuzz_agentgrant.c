/*
 * fuzz_agentgrant.c - an agent's grants as text, and firewall rules that
 * name an agent (tools/fuzz/net; G8, abi/agent.h, docs/AGENTS.md).
 *
 * The `agents` program turns what a person types into a struct
 * agent_grant with agent_grant_parse, and the kernel takes the struct
 * only if agent_grant_valid says so: a grant is a right given to an
 * agent, so a text that means something other than what it says, or a
 * struct the parser makes that the kernel then reads another way, would
 * be a hole. Firewall rules about an agent ("agent NAME") are parsed by
 * the same kind of code (abi/net.h).
 *
 * Input: text (cut at the first '\0'). Checked:
 *   - agent_grant_parse never reads past the text, and what it accepts
 *     is valid (agent_grant_valid), with a folder path absolute and
 *     NUL-terminated, the kernel's fields left 0;
 *   - format then parse gives the same grant (one meaning per text), and
 *     the formatted text fits AGENT_GRANT_TEXT_MAX;
 *   - a network grant fits what it names and, for TCP/UDP, nothing on a
 *     port outside its range;
 *   - every byte of a struct agent_grant (the input's first bytes as one)
 *     is judged by agent_grant_valid without a crash, and one it accepts
 *     formats and parses back to an equal grant;
 *   - net_fw_rule2_parse of the text (rules may now say "agent NAME"):
 *     what it accepts is valid, an agent rule only goes out, and format
 *     then parse is the same rule.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "abi/agent.h"

const char *fuzz_target_name = "agentgrant";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "agentgrant: broken promise: %s\n", #c); abort(); } } while (0)

static bool same(const struct agent_grant *a, const struct agent_grant *b)
{
    return a->kind == b->kind && a->rights == b->rights && a->duration_s == b->duration_s &&
           a->protocol == b->protocol && a->prefix == b->prefix && a->peer == b->peer &&
           a->port_first == b->port_first && a->port_last == b->port_last &&
           strcmp(a->path, b->path) == 0;
}

static void round_trip(const struct agent_grant *g)
{
    char text[AGENT_GRANT_TEXT_MAX];
    agent_grant_format(g, text, sizeof text);
    CHECK(memchr(text, '\0', sizeof text) != NULL);
    CHECK(strlen(text) + 1 < sizeof text);          /* never cut off */
    struct agent_grant back;
    CHECK(agent_grant_parse(text, &back));
    CHECK(same(g, &back));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *text = malloc(size + 1);
    if (text == NULL)
        abort();
    memcpy(text, data, size);
    text[size] = '\0';

    struct agent_grant g;
    memset(&g, 0x5a, sizeof g);
    if (agent_grant_parse(text, &g)) {
        CHECK(agent_grant_valid(&g));
        CHECK(g.id == 0 && g.version == 0 && g.uses == 0 && g.expires_ms == 0);
        CHECK(memchr(g.path, '\0', sizeof g.path) != NULL);
        if (g.kind == AGENT_GRANT_FOLDER)
            CHECK(g.path[0] == '/');
        round_trip(&g);
        if (g.kind == AGENT_GRANT_NET) {
            uint8_t protocol = g.protocol == NET_FW_PROTO_ANY ? NET_FW_PROTO_TCP : g.protocol;
            CHECK(agent_grant_net_fits(&g, protocol, g.peer, g.port_first));
            if (g.protocol != NET_FW_PROTO_ANY && g.port_last < 65535)
                CHECK(!agent_grant_net_fits(&g, g.protocol, g.peer, (uint16_t)(g.port_last + 1)));
            if (g.protocol != NET_FW_PROTO_ANY && g.port_first > 1)
                CHECK(!agent_grant_net_fits(&g, g.protocol, g.peer, (uint16_t)(g.port_first - 1)));
        }
    }

    /* The input's bytes as a struct, as a hostile program would pass it. */
    if (size >= sizeof g) {
        memcpy(&g, data, sizeof g);
        if (agent_grant_valid(&g)) {
            struct agent_grant clean = g;
            clean.id = clean.version = clean.granted_by = 0;
            clean.created_ms = clean.expires_ms = clean.uses = clean.last_used_ms = 0;
            round_trip(&clean);
        }
    }

    struct net_fw_rule2 r;
    if (net_fw_rule2_parse(text, &r)) {
        CHECK(net_fw_rule2_valid(&r, false));
        if (r.subject_kind == NET_FW_SUBJECT_AGENT)
            CHECK(r.direction == NET_FW_OUT);
        char line[NET_FW_RULE2_TEXT_MAX];
        net_fw_rule2_format(&r, line, sizeof line);
        struct net_fw_rule2 back;
        CHECK(net_fw_rule2_parse(line, &back));
        CHECK(net_fw_rule2_same(&r, &back));
    }
    free(text);
    return 0;
}
