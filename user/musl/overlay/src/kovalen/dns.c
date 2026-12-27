/*
 * dns.c - where musl's resolver asks for names on Kovalen (K720).
 *
 * musl reads its name servers from /etc/resolv.conf, which Kovalen does
 * not have: without this, musl asked 127.0.0.1, where nobody listens, and
 * every real name failed after about 5 seconds. Kovalen keeps the answer
 * in two places, and this reads them in the order Kovalen's own resolver
 * does (user/lib/dns_client.c servers_to_ask), so a musl program asks the
 * same servers as every other program of the person:
 *
 *   1. the person's own servers: [dns] mode = "custom" and
 *      servers = ["1.1.1.1", ...] in /config/network.conf (Settings >
 *      Network; settings.h's format, which writes a list on one line).
 *      A custom list with no usable address counts as automatic, as in
 *      dns_custom_servers();
 *   2. else the servers DHCP gave (SYS_NET NET_DNS), and its domain as
 *      musl's search domain.
 *
 * Nothing known (no network yet): no server at all, and patch 0011
 * makes the lookup fail at once with EAI_AGAIN instead of asking
 * 127.0.0.1 and waiting 2 x 5 s.
 *
 * The query IDs are not chosen here: res_mkquery takes them from the
 * kernel's random generator (patch 0011), and the kernel picks a random
 * source port for each socket (net/socket.c sock_ephemeral_port), so a
 * blind attacker must guess both, as with Kovalen's own resolver.
 *
 * Every byte of the settings file is the person's own, but read as
 * untrusted all the same: lines over the buffer are skipped whole, and a
 * server must parse as a dotted IPv4 address.
 */
#include "../network/lookup.h"
#include "stdio_impl.h"
#include <string.h>
#include <netinet/in.h>
#include "kovalen_impl.h"
#include "abi/net.h"

#define NETWORK_SETTINGS "/config/network.conf"

/* Is `p` (after blanks) "key" followed by blanks and '='? Returns what
 * comes after the '=' and its blanks, or 0. */
static const char *value_of(const char *p, const char *key)
{
	size_t n = strlen(key);
	while (*p == ' ' || *p == '\t') p++;
	if (strncmp(p, key, n)) return 0;
	p += n;
	while (*p == ' ' || *p == '\t') p++;
	if (*p != '=') return 0;
	for (p++; *p == ' ' || *p == '\t'; p++);
	return p;
}

/* The next quoted (or bare) item of a one-line list, into out (at most
 * size-1 bytes; a longer one is skipped). Returns where the scan goes on,
 * or 0 at the list's end. */
static const char *list_item(const char *p, char *out, size_t size)
{
	while (*p == ' ' || *p == '\t' || *p == ',') p++;
	if (*p == ']' || *p == 0 || *p == '\n' || *p == '#' || *p == ';') return 0;
	char end = *p == '"' ? '"' : 0;
	if (end) p++;
	size_t n = 0;
	int fits = 1;
	for (; *p && *p != '\n' && (end ? *p != end : (*p != ',' && *p != ']' && *p != ' ')); p++) {
		if (n + 1 < size) out[n++] = *p;
		else fits = 0;
	}
	if (end && *p == end) p++;
	out[fits ? n : 0] = 0;
	return p;
}

/* The person's own servers, if they chose them: how many went into ns. */
static int custom_servers(struct address *ns, int max)
{
	char line[256];
	unsigned char buf[256];
	FILE _f, *f = __fopen_rb_ca(NETWORK_SETTINGS, &_f, buf, sizeof buf);
	if (!f) return 0;
	int in_dns = 0, custom = 0, count = 0;
	struct address found[MAXNS];
	while (fgets(line, sizeof line, f)) {
		if (!strchr(line, '\n') && !feof(f)) {
			int c;                  /* too long: skip it whole */
			do c = getc(f);
			while (c != '\n' && c != EOF);
			continue;
		}
		const char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '[') {
			in_dns = !strncmp(p, "[dns]", 5);
			continue;
		}
		if (!in_dns) continue;
		const char *v;
		if ((v = value_of(p, "mode"))) {
			custom = !strncmp(v, "\"custom\"", 8) ||
			         (!strncmp(v, "custom", 6) && (v[6] == 0 || v[6] == '\n' ||
			                                       v[6] == ' ' || v[6] == '\t'));
		} else if ((v = value_of(p, "servers")) && *v == '[') {
			char item[64];
			count = 0;
			for (v++; v && count < MAXNS && count < max; ) {
				v = list_item(v, item, sizeof item);
				if (!v) break;
				struct address a;
				if (item[0] && __lookup_ipliteral(&a, item, AF_INET) > 0 &&
				    memcmp(a.addr, "\0\0\0\0", 4))
					found[count++] = a;
			}
		}
	}
	__fclose_ca(f);
	if (!custom) return 0;
	memcpy(ns, found, count * sizeof *ns);
	return count;
}

hidden int __kv_dns_conf(struct resolvconf *conf, char *search, size_t search_sz)
{
	int nns = custom_servers(conf->ns, MAXNS);
	struct net_dns_info info;
	memset(&info, 0, sizeof info);
	long r = KV2(SYS_NET, NET_DNS, &info);
	if (nns == 0 && r == 0) {
		unsigned count = info.count < NET_DNS_SERVERS_MAX ? info.count : NET_DNS_SERVERS_MAX;
		for (unsigned i = 0; i < count && nns < MAXNS; i++) {
			uint32_t s = info.servers[i];       /* host order */
			if (s == 0) continue;
			struct address *a = conf->ns + nns++;
			memset(a, 0, sizeof *a);
			a->family = AF_INET;
			a->addr[0] = s >> 24;
			a->addr[1] = s >> 16;
			a->addr[2] = s >> 8;
			a->addr[3] = s;
		}
	}
	/* DHCP's domain as the search domain (a name without a dot is tried
	 * with it, as dns_client does), when it is a plain name. */
	if (search && r == 0) {
		info.domain[sizeof info.domain - 1] = 0;
		size_t l = strlen(info.domain);
		int plain = l > 0 && l < search_sz;
		for (size_t i = 0; plain && i < l; i++) {
			char c = info.domain[i];
			plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			        (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_';
		}
		if (plain) memcpy(search, info.domain, l + 1);
	}
	/* nns 0: no server known; the lookup fails at once (patch 0011). */
	return nns;
}
