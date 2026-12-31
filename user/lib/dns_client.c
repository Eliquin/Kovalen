/*
 * dns_client.c - the resolver: names to addresses (see dns.h for the
 * order things are tried in).
 *
 * Why each question gets a NEW socket and a random ID: an attacker who
 * wants to plant a false answer must send it before the real one arrives
 * and must guess both the 16-bit ID and our port (the kernel picks a
 * random one, RFC 6056) - about 30 bits of guessing instead of 16. The
 * socket is also CONNECTED to the server, so the kernel drops datagrams
 * from anyone else, and lib/dns.c checks the answer repeats our exact
 * question. Anything that fails those checks is ignored and we keep
 * waiting for the real answer.
 */
#include "dns.h"
#include "settings.h"
#ifdef KOVALEN_MUSL
#include <pthread.h>
#endif

#define DEFAULT_TIMEOUT_MS  5000
#define FIRST_WAIT_MS       1000        /* per question; doubles each round */
#define LONGEST_WAIT_MS     4000
#define ROUNDS              4
#define HOSTS_FILE          "/config/hosts"
#define HOSTS_MAX_BYTES     16384

/*
 * The cache is the process's, shared by its threads: tcp_connect and
 * kv_tls_connect (which promises that different connections may be used
 * from different threads, kv_tls.h) both come here. lib/dns.c's get and
 * put read and write an entry field by field, so a lock keeps one
 * thread from reading another's half-written answer - a name paired with
 * another name's address (audit 14, R4-M3). It is held only around the
 * cache, never while a server is asked. The musl build has musl's
 * threads, so musl's mutex; a native program the user library's.
 */
static struct dns_cache cache;
#ifdef KOVALEN_MUSL
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
#define CACHE_LOCK()   pthread_mutex_lock(&cache_lock)
#define CACHE_UNLOCK() pthread_mutex_unlock(&cache_lock)
#else
static mutex_t cache_lock = MUTEX_INIT;
#define CACHE_LOCK()   mutex_lock(&cache_lock)
#define CACHE_UNLOCK() mutex_unlock(&cache_lock)
#endif

/* ------------------------------------------------------------ helpers -- */

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool same_name(const char *a, size_t a_length, const char *b)
{
    size_t b_length = strlen(b);
    if (b_length > 0 && b[b_length - 1] == '.')
        b_length--;
    if (a_length != b_length)
        return false;
    for (size_t i = 0; i < a_length; i++)
        if (lower(a[i]) != lower(b[i]))
            return false;
    return true;
}

void dns_format_ipv4(uint32_t a, char *out)
{
    snprintf(out, 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

/* RFC 5952: lower-case hex, the longest run of two or more zero groups
 * written as "::". */
void dns_format_ipv6(const uint8_t a[16], char *out)
{
    uint16_t g[8];
    for (int i = 0; i < 8; i++)
        g[i] = (uint16_t)(a[2 * i] << 8 | a[2 * i + 1]);
    int best = -1, best_length = 1;
    for (int i = 0; i < 8;) {
        int j = i;
        while (j < 8 && g[j] == 0)
            j++;
        if (j - i > best_length) {
            best = i;
            best_length = j - i;
        }
        i = j > i ? j : i + 1;
    }
    size_t n = 0;
    out[0] = '\0';
    for (int i = 0; i < 8; i++) {
        if (i == best) {
            n += snprintf(out + n, 40 - n, "::");
            i += best_length - 1;
            continue;
        }
        bool after_gap = best >= 0 && i == best + best_length;
        n += snprintf(out + n, 40 - n, "%s%x", (i == 0 || after_gap) ? "" : ":", g[i]);
    }
}

const char *dns_error_text(int error)
{
    switch (-error) {
    case ENOENT:    return "no such name";
    case ENODATA:   return "the name has no address of that kind";
    case ETIMEDOUT: return "no DNS server answered";
    case ENETDOWN:  return "no DNS server known (no network address yet?)";
    case EINVAL:    return "that is not a valid host name";
    case EIO:       return "the DNS servers failed to answer properly";
    case EAGAIN:    return "no secure random numbers yet to ask with (try again)";
    default:        return error_name(-error);
    }
}

/* What a final answer means for the caller. */
static int answer_result(const struct dns_answer *a)
{
    if (a->status == DNS_NO_SUCH_NAME)
        return -ENOENT;
    if (a->status != DNS_OK)
        return -EIO;
    return a->count == 0 && a->ipv6_count == 0 ? -ENODATA : 0;
}

/* -------------------------------------------------- localhost, hosts -- */

/* One line "ADDRESS NAME NAME ... # comment": does it name `host`? */
static bool hosts_line(const char *line, size_t length, const char *host, uint32_t *out)
{
    size_t i = 0;
    while (i < length && (line[i] == ' ' || line[i] == '\t'))
        i++;
    char number[16];
    size_t n = 0;
    while (i < length && line[i] != ' ' && line[i] != '\t' && line[i] != '#' && n < 15)
        number[n++] = line[i++];
    number[n] = '\0';
    /* The address must end within its 15 characters: a longer token
     * ("192.168.100.1000") is refused, never cut into another address
     * with its rest read as a name (audit 14, L7). */
    if (i < length && line[i] != ' ' && line[i] != '\t' && line[i] != '#')
        return false;
    uint32_t address;
    if (!net_parse_ipv4(number, &address))
        return false;
    while (i < length && line[i] != '#') {
        while (i < length && (line[i] == ' ' || line[i] == '\t'))
            i++;
        size_t start = i;
        while (i < length && line[i] != ' ' && line[i] != '\t' && line[i] != '#')
            i++;
        if (i > start && same_name(line + start, i - start, host)) {
            *out = address;
            return true;
        }
    }
    return false;
}

static bool hosts_lookup(const char *host, uint32_t *out)
{
    int f = file_open(HOSTS_FILE, FILE_READ);
    if (f < 0)
        return false;
    /* Read to the end or one byte past the limit, however many reads it
     * takes (one read may return less than asked). */
    char *text = malloc(HOSTS_MAX_BYTES + 1);
    long size = 0;
    while (text != NULL && size <= HOSTS_MAX_BYTES) {
        long n = file_read(f, text + size, (size_t)(HOSTS_MAX_BYTES + 1 - size));
        if (n < 0)
            size = 0;                   /* unreadable: no hosts lines */
        if (n <= 0)
            break;
        size += n;
    }
    handle_close(f);
    if (size > HOSTS_MAX_BYTES) {
        /* Too long: only the lines wholly within the limit count - a line
         * cut at it could name a shorter host ("10.0.0.1 example.org" cut
         * to "10.0.0.1 exam") - and the person hears of it once. */
        static bool reported;
        if (!reported) {
            reported = true;
            static const char message[] = HOSTS_FILE " is longer than 16 KiB: the lines "
                                                     "past that are not read";
            log_write(LOG_PROBLEM, message, sizeof message - 1);
        }
        size = HOSTS_MAX_BYTES;
        while (size > 0 && text[size - 1] != '\n')
            size--;
    }
    bool found = false;
    for (long i = 0; i < size && !found;) {
        long end = i;
        while (end < size && text[end] != '\n')
            end++;
        found = hosts_line(text + i, (size_t)(end - i), host, out);
        i = end + 1;
    }
    free(text);
    return found;
}

/* ------------------------------------------------------ asking servers -- */

/* A question's ID: from the kernel's secure generator, or an error. The
 * old code fell back to a number made from the uptime when the generator
 * wasn't ready - an ID an attacker can guess, which is the one thing the
 * ID is there to prevent (G7). SOCKET_RANDOM waits up to a second for
 * the generator (on the Legion it is ready at once: RDSEED); after that
 * the lookup fails with -EAGAIN rather than ask a guessable question. */
static int random_id(uint16_t *id)
{
    int err = socket_random(id, sizeof *id);
    return err < 0 ? err : 0;
}

/* Ask `server` over UDP; 0 with *answer filled in when an answer to
 * our question came. Forged or mangled datagrams are skipped. */
static int ask_udp(uint32_t server, uint16_t port, const char *name, uint16_t type,
                   uint64_t wait_ms, struct dns_answer *answer)
{
    uint8_t query[DNS_UDP_MAX];
    uint16_t id;
    int id_err = random_id(&id);
    if (id_err < 0)
        return id_err;
    size_t length = dns_build_query(query, sizeof query, id, name, type);
    if (length == 0)
        return -EINVAL;
    int s = socket_create(SOCKET_DATAGRAM, 0);
    if (s < 0)
        return s;
    int err = socket_connect(s, server, port);
    if (err == 0) {
        long sent = socket_send(s, query, length);
        err = sent < 0 ? (int)sent : 0;
    }
    uint8_t *reply = err == 0 ? malloc(DNS_MESSAGE_MAX) : NULL;
    if (err == 0 && reply == NULL)
        err = -ENOMEM;
    uint64_t deadline = uptime_ms() + wait_ms;
    while (err == 0) {
        uint64_t now = uptime_ms();
        if (now >= deadline) {
            err = -ETIMEDOUT;
            break;
        }
        socket_setopt(s, SOCKET_OPT_RECV_TIMEOUT, deadline - now);
        long got = socket_recv(s, reply, DNS_MESSAGE_MAX);
        if (got < 0) {
            err = got == -EAGAIN ? -ETIMEDOUT : (int)got;
            break;
        }
        dns_parse_answer(reply, (size_t)got, id, name, type, answer);
        if (answer->status != DNS_MALFORMED)
            break;                              /* else: not our answer; wait on */
    }
    free(reply);
    handle_close(s);
    return err;
}

/* Exactly `size` bytes from a stream, before `deadline`. */
static int read_full(int s, uint8_t *out, size_t size, uint64_t deadline)
{
    size_t have = 0;
    while (have < size) {
        uint64_t now = uptime_ms();
        if (now >= deadline)
            return -ETIMEDOUT;
        socket_setopt(s, SOCKET_OPT_RECV_TIMEOUT, deadline - now);
        long got = socket_recv(s, out + have, size - have);
        if (got == 0)
            return -EIO;                        /* closed early */
        if (got < 0)
            return got == -EAGAIN ? -ETIMEDOUT : (int)got;
        have += (size_t)got;
    }
    return 0;
}

/* The same question over TCP (RFC 7766): each message has a 2-byte
 * length in front. Used when the UDP answer was cut off. */
static int ask_tcp(uint32_t server, uint16_t port, const char *name, uint16_t type,
                   uint64_t wait_ms, struct dns_answer *answer)
{
    uint8_t query[2 + DNS_UDP_MAX];
    uint16_t id;
    int id_err = random_id(&id);
    if (id_err < 0)
        return id_err;
    size_t length = dns_build_query(query + 2, sizeof query - 2, id, name, type);
    if (length == 0)
        return -EINVAL;
    query[0] = (uint8_t)(length >> 8);
    query[1] = (uint8_t)length;
    uint64_t deadline = uptime_ms() + wait_ms;
    int s = socket_create(SOCKET_STREAM, 0);
    if (s < 0)
        return s;
    socket_setopt(s, SOCKET_OPT_SEND_TIMEOUT, wait_ms);
    int err = socket_connect(s, server, port);
    if (err == 0 && socket_send(s, query, length + 2) != (long)(length + 2))
        err = -EIO;
    uint8_t size[2];
    uint8_t *reply = NULL;
    if (err == 0)
        err = read_full(s, size, 2, deadline);
    size_t reply_length = (size_t)(size[0] << 8 | size[1]);
    if (err == 0 && (reply_length < 12 || reply_length > DNS_MESSAGE_MAX))
        err = -EIO;
    if (err == 0 && (reply = malloc(reply_length)) == NULL)
        err = -ENOMEM;
    if (err == 0)
        err = read_full(s, reply, reply_length, deadline);
    if (err == 0) {
        dns_parse_answer(reply, reply_length, id, name, type, answer);
        if (answer->status == DNS_MALFORMED || answer->status == DNS_TRUNCATED)
            err = -EIO;
    }
    free(reply);
    handle_close(s);
    return err;
}

size_t dns_custom_servers(uint32_t *out, size_t max)
{
    struct settings *s = settings_open(DNS_SETTINGS_DOMAIN);
    size_t count = 0;
    if (strcmp(settings_get_string(s, "dns", "mode", "automatic"), "custom") == 0) {
        const char *items[SETTINGS_LIST_MAX];
        size_t n = settings_get_list(s, "dns", "servers", items, SETTINGS_LIST_MAX);
        for (size_t i = 0; i < n && count < max; i++) {
            uint32_t address;
            if (net_parse_ipv4(items[i], &address) && address != 0)
                out[count++] = address;
        }
    }
    settings_close(s);
    return count;
}

/* The servers to ask, in order. */
static size_t servers_to_ask(const struct dns_options *o, uint32_t *out)
{
    if (o->server != 0) {
        out[0] = o->server;
        return 1;
    }
    size_t own = dns_custom_servers(out, NET_DNS_SERVERS_MAX);
    if (own > 0)
        return own;
    struct net_dns_info info;
    if (net_dns(&info) < 0)
        return 0;
    size_t count = info.count < NET_DNS_SERVERS_MAX ? info.count : NET_DNS_SERVERS_MAX;
    for (size_t i = 0; i < count; i++)
        out[i] = info.servers[i];
    return count;
}

/* One question to one server, over UDP and if need be TCP: 0 when it
 * gave a usable answer (any status but "server failed"). */
static int ask_server(uint32_t server, const struct dns_options *o, const char *name,
                      uint64_t wait_ms, struct dns_lookup_result *out)
{
    out->attempts++;
    int err = ask_udp(server, o->port, name, o->type, wait_ms, &out->answer);
    if (err == 0 && out->answer.status == DNS_TRUNCATED) {
        out->over_tcp = true;
        err = ask_tcp(server, o->port, name, o->type, wait_ms, &out->answer);
    }
    if (err == 0 && out->answer.status == DNS_SERVER_FAILED)
        err = -EIO;
    if (err == 0)
        out->server = server;
    return err;
}

/* Ask the servers in turn, each round waiting longer, until one answers
 * or the time is up. */
static int ask_servers(const char *name, const struct dns_options *o, uint64_t deadline,
                       struct dns_lookup_result *out)
{
    uint32_t servers[NET_DNS_SERVERS_MAX];
    size_t count = servers_to_ask(o, servers);
    if (count == 0)
        return -ENETDOWN;
    int last = -ETIMEDOUT;
    for (int round = 0; round < ROUNDS; round++) {
        uint64_t wait = (uint64_t)FIRST_WAIT_MS << round;
        if (wait > LONGEST_WAIT_MS)
            wait = LONGEST_WAIT_MS;
        for (size_t i = 0; i < count; i++) {
            uint64_t now = uptime_ms();
            if (now >= deadline)
                return last;
            uint64_t left = deadline - now;
            int err = ask_server(servers[i], o, name, wait < left ? wait : left, out);
            if (err == 0)
                return 0;
            if (last == -ETIMEDOUT || err != -ETIMEDOUT)
                last = err;                     /* a real error says more */
        }
    }
    return last;
}

/* One name, from the cache or the servers. */
static int lookup_name(const char *name, const struct dns_options *o, uint64_t deadline,
                       struct dns_lookup_result *out)
{
    if (!o->no_cache) {
        CACHE_LOCK();
        bool found = dns_cache_get(&cache, name, o->type, uptime_ms(), &out->answer);
        CACHE_UNLOCK();
        if (found) {
            out->from_cache = true;
            return answer_result(&out->answer);
        }
    }
    int err = ask_servers(name, o, deadline, out);
    if (err < 0)
        return err;
    CACHE_LOCK();
    dns_cache_put(&cache, name, o->type, &out->answer, uptime_ms());
    CACHE_UNLOCK();
    return answer_result(&out->answer);
}

/* ------------------------------------------------------------- public -- */

static void fill_options(const struct dns_options *given, struct dns_options *o)
{
    if (given != NULL)
        *o = *given;
    else
        memset(o, 0, sizeof *o);
    if (o->port == 0)
        o->port = DNS_PORT;
    if (o->type == 0)
        o->type = DNS_TYPE_A;
    if (o->timeout_ms == 0)
        o->timeout_ms = DEFAULT_TIMEOUT_MS;
}

/*
 * Answers that need no server: a number, a localhost name, /config/hosts.
 *
 * LOCALHOST NAMES (RFC 6761 section 6.3): "localhost", "localhost." and
 * every name under it ("app.localhost") are this machine, always: the
 * answer is 127.0.0.1, and no server is ever asked - not even one the
 * caller names, nor with no_hosts - since a server's answer could send
 * "local" traffic elsewhere. Kovalen has no IPv6 (a socket for it is
 * refused), so an AAAA question about them has no address (-ENODATA),
 * again without asking. (Before: only "localhost" itself and only for A;
 * "app.localhost" and AAAA went to the servers.)
 */
static int localhost_answer(const char *host, const struct dns_options *o,
                            struct dns_lookup_result *out)
{
    if (o->type != DNS_TYPE_A)
        return -ENODATA;
    out->answer.status = DNS_OK;
    out->answer.count = 1;
    out->answer.addresses[0] = NET_IPV4(127, 0, 0, 1);
    strlcpy(out->answer.canonical, host, sizeof out->answer.canonical);
    out->from_hosts = true;
    return 0;
}

static bool local_answer(const char *host, const struct dns_options *o,
                         struct dns_lookup_result *out)
{
    uint32_t address;
    if (o->type != DNS_TYPE_A)
        return false;
    bool number = net_parse_ipv4(host, &address);
    if (!number && (o->no_hosts || !hosts_lookup(host, &address)))
        return false;
    out->answer.status = DNS_OK;
    out->answer.count = 1;
    out->answer.addresses[0] = address;
    strlcpy(out->answer.canonical, host, sizeof out->answer.canonical);
    out->from_hosts = !number;
    return true;
}

int dns_lookup(const char *host, const struct dns_options *options,
               struct dns_lookup_result *out)
{
    memset(out, 0, sizeof *out);
    struct dns_options o;
    fill_options(options, &o);
    if (host == NULL || (o.type != DNS_TYPE_A && o.type != DNS_TYPE_AAAA))
        return -EINVAL;
    uint64_t start = uptime_ms();
    /* The deadline saturates: TIMEOUT_FOREVER (tcp_connect accepts it) or
     * any huge timeout means "no deadline", not one that wrapped round to
     * the past and failed every lookup at once (audit 14, L5). */
    uint64_t deadline = o.timeout_ms > UINT64_MAX - start ? UINT64_MAX : start + o.timeout_ms;
    if (dns_is_localhost_name(host))
        return localhost_answer(host, &o, out);
    if (local_answer(host, &o, out))
        return 0;
    if (!dns_name_valid(host))
        return -EINVAL;
    /* "printer" -> "printer.lan" first, if DHCP named a domain. */
    char qualified[DNS_NAME_MAX + 1];
    struct net_dns_info info;
    bool qualify = false;
    if (strchr(host, '.') == NULL && net_dns(&info) == 0 && info.domain[0]) {
        /* Kovalen's snprintf returns a size_t, musl's an int (negative on an
         * error): this file is built with both (fetch is a musl program). */
        long n = (long)snprintf(qualified, sizeof qualified, "%s.%s", host, info.domain);
        qualify = n >= 0 && (size_t)n < sizeof qualified;
    }
    int err = -ENOENT;
    if (qualify) {
        err = lookup_name(qualified, &o, deadline, out);
        if (err == -ENOENT || err == -ENODATA) {
            memset(out, 0, sizeof *out);
            err = lookup_name(host, &o, deadline, out);
        }
    } else {
        err = lookup_name(host, &o, deadline, out);
    }
    out->elapsed_ms = uptime_ms() - start;
    return err;
}

int dns_resolve(const char *host, uint32_t *address, uint64_t timeout_ms)
{
    struct dns_options o = { .timeout_ms = timeout_ms };
    struct dns_lookup_result r;
    int err = dns_lookup(host, &o, &r);
    if (err < 0)
        return err;
    *address = r.answer.addresses[0];
    return 0;
}
