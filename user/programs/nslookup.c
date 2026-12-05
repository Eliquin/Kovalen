/*
 * nslookup - ask DNS what address a name has (also the shell's `host`).
 *
 *   nslookup NAME                  using the DNS servers DHCP gave
 *   nslookup NAME SERVER           asking that server (a number)
 *   options:  -6        the IPv6 addresses (AAAA) instead
 *             -p PORT   the server's port (default 53)
 *             -t MS     give up after MS milliseconds (default 5000)
 *             --expect ADDRESS   exit 0 only if ADDRESS is among the
 *                                answers (for scripts and tests)
 *
 * Exit code: 0 found, 1 no such name / no address, 2 wrong command line,
 * 3 no answer or another error. The work is the user library's resolver
 * (user/lib/dns_client.c, lib/dns.c), like every program's lookups.
 */
#include "kovalen.h"
#include "dns.h"

static void usage(void)
{
    printf("usage: nslookup [-6] [-p PORT] [-t MS] [--expect ADDRESS] NAME [SERVER]\n"
           "  e.g. nslookup example.org, nslookup example.org 10.0.2.3\n");
}

struct command {
    const char *name;
    struct dns_options options;
    bool has_expect;
    uint32_t expect;
};

static bool parse_arguments(int argc, char **argv, struct command *c)
{
    memset(c, 0, sizeof *c);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int64_t n;
        if (strcmp(a, "-6") == 0) {
            c->options.type = DNS_TYPE_AAAA;
        } else if (strcmp(a, "-p") == 0 && i + 1 < argc) {
            if (!parse_int(argv[++i], &n) || n < 1 || n > 65535)
                return false;
            c->options.port = (uint16_t)n;
        } else if (strcmp(a, "-t") == 0 && i + 1 < argc) {
            if (!parse_int(argv[++i], &n) || n < 1 || n > 600000)
                return false;
            c->options.timeout_ms = (uint64_t)n;
        } else if (strcmp(a, "--expect") == 0 && i + 1 < argc) {
            if (!net_parse_ipv4(argv[++i], &c->expect))
                return false;
            c->has_expect = true;
        } else if (a[0] == '-') {
            return false;
        } else if (c->name == NULL) {
            c->name = a;
        } else if (c->options.server == 0) {
            if (!net_parse_ipv4(a, &c->options.server))
                return false;
        } else {
            return false;
        }
    }
    return c->name != NULL;
}

static void print_server(const struct command *c)
{
    char text[16];
    if (c->options.server != 0) {
        dns_format_ipv4(c->options.server, text);
        printf("Server:   %s (port %u)\n", text, c->options.port ? c->options.port : DNS_PORT);
        return;
    }
    struct net_dns_info info;
    if (net_dns(&info) == 0 && info.count > 0) {
        printf("Servers: ");
        for (uint32_t i = 0; i < info.count; i++) {
            dns_format_ipv4(info.servers[i], text);
            printf(" %s", text);
        }
        printf("%s%s\n", info.domain[0] ? "   domain " : "", info.domain);
    }
}

static void print_answer(const struct command *c, const struct dns_lookup_result *r)
{
    const struct dns_answer *a = &r->answer;
    char text[40];
    if (r->server != 0) {
        dns_format_ipv4(r->server, text);
        printf("Answered by %s%s in %lu ms\n", text, r->over_tcp ? " (over TCP)" : "",
               (unsigned long)r->elapsed_ms);
    } else {
        printf("Answered from %s\n", r->from_cache ? "the cache"
                                     : r->from_hosts ? "/config/hosts" : "the name itself");
    }
    printf("Name:     %s\n", c->name);
    if (strcmp(a->canonical, c->name) != 0)
        printf("Alias of: %s\n", a->canonical);
    for (uint32_t i = 0; i < a->count; i++) {
        dns_format_ipv4(a->addresses[i], text);
        printf("Address:  %s\n", text);
    }
    for (uint32_t i = 0; i < a->ipv6_count; i++) {
        dns_format_ipv6(a->ipv6[i], text);
        printf("Address:  %s\n", text);
    }
    if (r->server != 0 || r->from_cache)
        printf("TTL:      %u s\n", a->ttl);
}

int main(int argc, char **argv)
{
    struct command c;
    if (!parse_arguments(argc, argv, &c)) {
        usage();
        return 2;
    }
    print_server(&c);
    struct dns_lookup_result r;
    int err = dns_lookup(c.name, &c.options, &r);
    if (err < 0) {
        printf("nslookup: %s: %s\n", c.name, dns_error_text(err));
        return err == -ENOENT || err == -ENODATA ? 1 : err == -EINVAL ? 2 : 3;
    }
    print_answer(&c, &r);
    if (!c.has_expect)
        return 0;
    for (uint32_t i = 0; i < r.answer.count; i++)
        if (r.answer.addresses[i] == c.expect)
            return 0;
    printf("nslookup: the expected address is not among the answers\n");
    return 1;
}
