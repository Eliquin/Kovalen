/*
 * fetch - download a file over HTTP or HTTPS (also the shell's `wget`).
 *
 *   fetch URL [FILE]           e.g. fetch https://example.org/notes.txt
 *   options:  -q               no progress line (and no island)
 *             -v               also say how the connection is secured
 *             -O FILE          the same as giving FILE ("-": the screen)
 *             --sha256 HEX     check the download's SHA-256; exit 5 if it differs
 *
 * HTTP/1.1, plain (http://) or over TLS (https://, kv_tls.h: TLS 1.2 or
 * 1.3, the server's certificate always checked against /res/certs/
 * roots.pem and the host name - there is no option to skip that). Without
 * FILE the name comes from the address as typed ("notes.txt"; "index.html"
 * for "/") - never from where a redirect led, so a server can't choose the
 * name (K480). Follows up to five redirects, but never from https:// down
 * to http://.
 *
 * SAVING (K480). The download goes to FILE.part; only once it is whole -
 * and its SHA-256 is the expected one, with --sha256 - is it synced and
 * put in FILE's place in one step (file_replace: a power cut leaves the
 * old FILE or the new one). A transfer that fails, or a wrong SHA-256,
 * deletes FILE.part and leaves an existing FILE as it was.
 * Understands Content-Length, chunked transfer encoding and "read until
 * the server closes" (over TLS that end must be TLS's own close message:
 * a connection merely cut is an error, so nobody can shorten a download
 * into looking complete). Every byte from the server is checked: header
 * lines and sizes are bounded, numbers parsed strictly, and a transfer
 * that stops early is reported, not saved as if complete.
 *
 * THE ISLAND (K1322). The person's own download, once it has run a second,
 * also shows as a live progress island on the desktop - the one Transfers
 * uses (fetch_island.c has the words): "Downloading NAME", the ring, how
 * much of how much at what rate, the time left, and Stop. Stop ends the
 * download as a failure would (FILE.part deleted, an existing FILE as it
 * was; exit code 7). X only hides it. No island for an agent's fetch (the
 * kernel says whether the caller is one: AGENT_SELF), with -q, or without
 * a desktop. While it shows, a read waits at most FETCH_ISLAND_SLICE_MS
 * before fetch looks for Stop again; the 30 s idle limit still counts
 * from the last byte. It goes when the download ends.
 *
 * A musl program since G7c (it links Mbed TLS through libkvtls.a;
 * user/musl/mbedtls.mk); the network itself is Kovalen's sockets, the
 * same as before.
 *
 * Exit code: 0 saved, 1 network error, 2 wrong command line, 3 the server
 * said no (status 400 or more), 4 the file couldn't be written, 5 wrong
 * SHA-256, 6 the secure connection was refused (the certificate, the
 * clock, the random generator: the message names which), 7 the person
 * pressed Stop on its island.
 */
#include "kovalen.h"
#include "sockets.h"
#include "dns.h"
#include "kv_tls.h"
#include "lib/sha256.h"
#include "security.h"
#include "wm/wm.h"
#include "fetch_island.h"

#include <stdio.h>
#include <stdlib.h>

#define CONNECT_TIMEOUT_MS  10000
#define IDLE_TIMEOUT_MS     30000
#define HEADER_MAX          16384
#define LINE_MAX            4096
#define REDIRECTS_MAX       5
#define BUFFER_SIZE         32768

struct url {
    bool secure;                    /* https:// */
    char host[DNS_NAME_MAX + 1];
    uint16_t port;
    char path[1024];
};

/* The connection: a plain TCP socket, or TLS over one. */
struct conn {
    int s;                          /* plain: the socket; -1 with TLS */
    struct kv_tls *tls;
};

static long conn_recv(struct conn *c, void *buffer, size_t size)
{
    return c->tls ? kv_tls_read(c->tls, buffer, size) : socket_recv(c->s, buffer, size);
}

static long conn_send_all(struct conn *c, const void *data, size_t size)
{
    return c->tls ? kv_tls_write_all(c->tls, data, size) : socket_send_all(c->s, data, size);
}

static void conn_close(struct conn *c)
{
    if (c->tls)
        kv_tls_close(c->tls);
    else if (c->s >= 0)
        handle_close(c->s);
    c->tls = NULL;
    c->s = -1;
}

/* Words for an error of either kind (kv_tls_error_text knows errno too). */
static const char *error_text(int error)
{
    return kv_tls_error_text(error);
}

struct transfer;

/* A buffered reader over the connection. */
struct reader {
    struct conn *c;
    struct transfer *t;             /* the body's (its island), else NULL */
    uint8_t data[BUFFER_SIZE];
    size_t start, end;
    bool closed;
    int error;
};

struct options {
    bool quiet;
    bool island;                    /* may show one (fetch_island_allowed) */
    bool verbose;
    const char *output;
    char name[FILE_PATH_MAX];       /* where it is saved: FILE, or from the typed URL */
    bool check_sha;
    uint8_t sha[SHA256_SIZE];
};

struct response {
    int status;
    bool chunked;
    bool has_length;
    uint64_t length;
    char location[1024];
};

/* What a transfer did, for the summary. */
struct transfer {
    uint64_t bytes;
    uint64_t started_ms, last_report_ms;
    uint64_t expected;              /* 0: unknown */
    struct sha256 sha;
    int file;                       /* -1: the screen */
    bool quiet;
    /* The island (K1322). */
    bool island_ok;                 /* may still show one               */
    bool island_up;                 /* set, not closed or ended         */
    bool stopped;                   /* the person pressed Stop          */
    uint64_t island_sent_ms;
    const char *name;
};

static void island_tick(struct transfer *t);

/* ---------------------------------------------------------------- URLs -- */

static bool parse_url(const char *text, struct url *u)
{
    u->secure = false;
    if (strncmp(text, "https://", 8) == 0) {
        u->secure = true;
        text += 8;
    } else if (strncmp(text, "http://", 7) == 0) {
        text += 7;
    } else if (strstr(text, "://") != NULL) {
        printf("fetch: only http:// and https:// addresses are supported\n");
        return false;
    }
    size_t host_length = 0;
    while (text[host_length] && text[host_length] != '/' && text[host_length] != ':')
        host_length++;
    if (host_length == 0 || host_length > DNS_NAME_MAX)
        return false;
    memcpy(u->host, text, host_length);
    u->host[host_length] = '\0';
    text += host_length;
    u->port = u->secure ? 443 : 80;
    if (*text == ':') {
        char digits[8];
        size_t n = 0;
        text++;
        while (*text >= '0' && *text <= '9' && n < 6)
            digits[n++] = *text++;
        digits[n] = '\0';
        int64_t port;
        if (n == 0 || !parse_int(digits, &port) || port < 1 || port > 65535)
            return false;
        u->port = (uint16_t)port;
    }
    if (*text != '\0' && *text != '/')
        return false;
    const char *path = *text ? text : "/";
    if (strlen(path) >= sizeof u->path)
        return false;
    for (const char *p = path; *p; p++)
        if (*p <= ' ' || *p == 0x7F)
            return false;                       /* no spaces or control bytes */
    strlcpy(u->path, path, sizeof u->path);
    return true;
}

/* "notes.txt" from "/a/notes.txt?x=1"; "index.html" if nothing usable. */
static void name_from_path(const char *path, char *out, size_t size)
{
    const char *last = strrchr(path, '/');
    last = last ? last + 1 : path;
    size_t n = 0;
    while (last[n] && last[n] != '?' && last[n] != '#' && n + 1 < size) {
        char c = last[n];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '-' || c == '_';
        if (!ok)
            break;
        out[n] = c;
        n++;
    }
    out[n] = '\0';
    if (n == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
        strlcpy(out, "index.html", size);
}

/* -------------------------------------------------------------- reading -- */

static bool fill(struct reader *r)
{
    if (r->closed || r->error)
        return false;
    if (r->start == r->end)
        r->start = r->end = 0;
    if (r->end == sizeof r->data) {
        memmove(r->data, r->data + r->start, r->end - r->start);
        r->end -= r->start;
        r->start = 0;
    }
    long n;
    uint64_t waited_from = uptime_ms();
    for (;;) {
        n = conn_recv(r->c, r->data + r->end, sizeof r->data - r->end);
        bool timeout = n == -EAGAIN || n == KV_TLS_E_TIMEOUT;
        if (!timeout || r->t == NULL)
            break;
        /* A slice with no byte (the island's short wait): look for Stop,
         * keep the island's rate and time honest, and go on until the
         * idle limit since the last byte. */
        island_tick(r->t);
        if (r->t->stopped) {
            r->error = -ECANCELED;
            return false;
        }
        if (uptime_ms() - waited_from >= IDLE_TIMEOUT_MS)
            break;
    }
    if (n == 0) {
        r->closed = true;               /* over TLS: its close message came */
        return false;
    }
    if (n < 0) {
        r->error = n == -EAGAIN || n == KV_TLS_E_TIMEOUT ? -ETIMEDOUT : (int)n;
        return false;
    }
    r->end += (size_t)n;
    return true;
}

/* One line without its CR LF; false at the end or for a line too long. */
static bool read_line(struct reader *r, char *out, size_t size)
{
    size_t n = 0;
    for (;;) {
        while (r->start < r->end) {
            char c = (char)r->data[r->start++];
            if (c == '\n') {
                if (n > 0 && out[n - 1] == '\r')
                    n--;
                out[n] = '\0';
                return true;
            }
            if (n + 1 >= size)
                return false;
            out[n++] = c;
        }
        if (!fill(r))
            return false;
    }
}

/* ------------------------------------------------------------ the reply -- */

static bool lower_prefix(const char *line, const char *name)
{
    for (; *name; name++, line++) {
        char c = *line >= 'A' && *line <= 'Z' ? (char)(*line + 32) : *line;
        if (c != *name)
            return false;
    }
    return true;
}

static const char *header_value(const char *line, const char *name)
{
    if (!lower_prefix(line, name))
        return NULL;
    line += strlen(name);
    while (*line == ' ' || *line == '\t')
        line++;
    return line;
}

/* Strict decimal: digits only, no overflow past 2^50. */
static bool parse_length(const char *text, uint64_t *out)
{
    uint64_t v = 0;
    if (*text < '0' || *text > '9')
        return false;
    for (; *text >= '0' && *text <= '9'; text++) {
        v = v * 10 + (uint64_t)(*text - '0');
        if (v > (1ull << 50))
            return false;
    }
    while (*text == ' ' || *text == '\t')
        text++;
    if (*text != '\0')
        return false;
    *out = v;
    return true;
}

static bool read_response(struct reader *r, struct response *out)
{
    memset(out, 0, sizeof *out);
    char line[LINE_MAX];
    if (!read_line(r, line, sizeof line))
        return false;
    if (strncmp(line, "HTTP/1.", 7) != 0 || line[8] != ' ' || line[9] < '1' || line[9] > '5' ||
        line[10] < '0' || line[10] > '9' || line[11] < '0' || line[11] > '9')
        return false;
    out->status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
    size_t total = strlen(line);
    for (;;) {
        if (!read_line(r, line, sizeof line))
            return false;
        total += strlen(line) + 2;
        if (total > HEADER_MAX)
            return false;
        if (line[0] == '\0')
            return true;
        const char *v;
        if ((v = header_value(line, "content-length:")) != NULL) {
            uint64_t length;
            if (!parse_length(v, &length) || (out->has_length && length != out->length))
                return false;                   /* garbage, or two that disagree */
            out->has_length = true;
            out->length = length;
        } else if ((v = header_value(line, "transfer-encoding:")) != NULL) {
            /* The last coding must be exactly "chunked" (RFC 9112 6.1). */
            const char *last = strrchr(v, ',');
            last = last ? last + 1 : v;
            while (*last == ' ' || *last == '\t')
                last++;
            size_t n = strlen(last);
            while (n > 0 && (last[n - 1] == ' ' || last[n - 1] == '\t'))
                n--;
            out->chunked = n == 7 && strncasecmp(last, "chunked", 7) == 0;
        } else if ((v = header_value(line, "location:")) != NULL) {
            strlcpy(out->location, v, sizeof out->location);
        }
    }
}

/* ---------------------------------------------------------- the body -- */

/* The island (K1322): what the person did with it, then - when due - its
 * progress. Any failure of the desktop connection ends the island for
 * this run, never the download. */
static void island_tick(struct transfer *t)
{
    if (!t->island_ok)
        return;
    struct wm_event e;
    int got = 0;
    while (t->island_up && (got = wm_wait_event(&e, 0)) == 1) {
        if (e.type != WM_EVENT_ISLAND || e.island.id != FETCH_ISLAND_ID)
            continue;
        if (fetch_island_stop_pressed(&e.island)) {
            t->stopped = true;
        } else if (e.island.what == WM_ISLAND_EV_CLOSED || e.island.what == WM_ISLAND_EV_ENDED ||
                   e.island.what == WM_ISLAND_EV_REFUSED) {
            t->island_up = false;       /* the person's or the desktop's no: */
            t->island_ok = false;       /* not shown again this run          */
        }                               /* HIDDEN: still ours, kept up to date */
    }
    if (t->island_up && got < 0) {
        t->island_up = t->island_ok = false;
        return;
    }
    uint64_t now = uptime_ms();
    if (t->stopped || !t->island_ok || !fetch_island_due(t->started_ms, t->island_sent_ms, now))
        return;
    struct fetch_island f;
    fetch_island_make(&f, t->name, t->bytes, t->expected, now - t->started_ms);
    if (wm_island_set(FETCH_ISLAND_ID, &f.island) < 0) {
        t->island_up = t->island_ok = false;    /* no desktop, or it went */
        return;
    }
    t->island_up = true;
    t->island_sent_ms = now;
}

/* The download is over: its island goes. */
static void island_end(struct transfer *t)
{
    if (t->island_up)
        (void)wm_island_clear(FETCH_ISLAND_ID);
    t->island_up = t->island_ok = false;
}

static void report(struct transfer *t, bool last)
{
    uint64_t now = uptime_ms();
    if (!last)
        island_tick(t);
    if (t->quiet || (!last && now - t->last_report_ms < 500))
        return;
    t->last_report_ms = now;
    uint64_t ms = now - t->started_ms;
    uint64_t rate = ms ? t->bytes * 1000 / ms / 1024 : 0;
    if (t->expected)
        printf("\r  %lu of %lu KB (%lu%%), %lu KB/s   ", (unsigned long)(t->bytes / 1024),
               (unsigned long)(t->expected / 1024), (unsigned long)(t->bytes * 100 / t->expected),
               (unsigned long)rate);
    else
        printf("\r  %lu KB, %lu KB/s   ", (unsigned long)(t->bytes / 1024), (unsigned long)rate);
    if (last)
        printf("\n");
}

static int deliver(struct transfer *t, const uint8_t *data, size_t size)
{
    sha256_update(&t->sha, data, size);
    t->bytes += size;
    if (t->file >= 0) {
        if (file_write(t->file, data, size) != (long)size)
            return -EIO;
    } else if (fwrite(data, 1, size, stdout) != size) {
        return -EIO;
    }
    report(t, false);
    return t->stopped ? -ECANCELED : 0;
}

/* Exactly `size` bytes of body (size UINT64_MAX: until the server closes). */
static int copy_body(struct reader *r, struct transfer *t, uint64_t size)
{
    uint64_t left = size;
    while (left > 0) {
        if (r->start == r->end && !fill(r)) {
            if (size == UINT64_MAX && r->closed)
                return 0;
            return r->error ? r->error : -EPIPE;
        }
        size_t n = r->end - r->start;
        if (n > left)
            n = (size_t)left;
        int err = deliver(t, r->data + r->start, n);
        if (err < 0)
            return err;
        r->start += n;
        if (size != UINT64_MAX)
            left -= n;
    }
    return 0;
}

/* Chunked: "SIZE-in-hex[;extension]" CRLF, data CRLF, ... "0" CRLF,
 * trailers, CRLF. */
static int copy_chunked(struct reader *r, struct transfer *t)
{
    char line[LINE_MAX];
    for (;;) {
        if (!read_line(r, line, sizeof line))
            return r->error ? r->error : -EPROTO;
        uint64_t size = 0;
        int digits = 0;
        for (const char *p = line; *p && *p != ';' && *p != ' ' && *p != '\t'; p++, digits++) {
            int v = *p >= '0' && *p <= '9' ? *p - '0'
                  : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
                  : *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
            if (v < 0 || digits >= 12)
                return -EPROTO;
            size = size * 16 + (uint64_t)v;
        }
        if (digits == 0)
            return -EPROTO;
        if (size == 0)
            break;
        int err = copy_body(r, t, size);
        if (err < 0)
            return err;
        if (!read_line(r, line, sizeof line) || line[0] != '\0')
            return -EPROTO;
    }
    for (int i = 0; i < 64; i++) {              /* trailers, then the empty line */
        if (!read_line(r, line, sizeof line))
            return -EPROTO;
        if (line[0] == '\0')
            return 0;
    }
    return -EPROTO;
}

/* ------------------------------------------------------------ the fetch -- */

static int send_request(struct conn *c, const struct url *u)
{
    char request[1400], port[8] = "";
    if (u->port != (u->secure ? 443 : 80))
        snprintf(port, sizeof port, ":%u", u->port);
    int n = snprintf(request, sizeof request,
                     "GET %s HTTP/1.1\r\nHost: %s%s\r\nUser-Agent: Kovalen-fetch/1.1\r\n"
                     "Accept: */*\r\nConnection: close\r\n\r\n",
                     u->path, u->host, port);
    if (n < 0 || (size_t)n >= sizeof request)
        return -ENAMETOOLONG;
    long sent = conn_send_all(c, request, (size_t)n);
    return sent < 0 ? (int)sent : 0;
}

/* FILE.part, where the download is written until it is whole. */
static bool part_name(const char *name, char *out, size_t size)
{
    int n = snprintf(out, size, "%s.part", name);
    return n > 0 && (size_t)n < size;
}

/* The file to write (*file -1: the screen): FILE.part, emptied. 0 or a
 * negative error. */
static int open_output(const struct options *o, char *part, size_t size, int *file)
{
    *file = -1;
    if (o->output != NULL && strcmp(o->output, "-") == 0)
        return 0;
    if (!part_name(o->name, part, size))
        return -ENAMETOOLONG;
    int f = file_open(part, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (f < 0)
        return f;
    *file = f;
    return 0;
}

/* The new URL for a redirect (RFC 3986 section 5): absolute http:// or
 * https://, "//host/path" (the same scheme), "/path" on this host, or a
 * path relative to the current one's folder. Never from https:// down to
 * http://: what was asked for secure stays secure (the rule is fetch's;
 * the message says so). */
static bool follow(const char *location, struct url *u)
{
    char joined[sizeof u->path];
    if (location[0] == '/' && location[1] == '/') {
        char full[sizeof joined + 16];
        snprintf(full, sizeof full, "%s:%s", u->secure ? "https" : "http", location);
        struct url next;
        if (!parse_url(full, &next))
            return false;
        *u = next;
        return true;
    }
    if (location[0] != '/' && strstr(location, "://") == NULL) {
        const char *slash = strrchr(u->path, '/');
        size_t keep = slash ? (size_t)(slash - u->path) + 1 : 0;
        if (keep + strlen(location) >= sizeof joined)
            return false;
        memcpy(joined, u->path, keep);
        strlcpy(joined + keep, location, sizeof joined - keep);
        location = joined;
    }
    if (location[0] == '/') {
        if (strlen(location) >= sizeof u->path)
            return false;
        struct url next = *u;
        strlcpy(next.path, location, sizeof next.path);
        for (const char *p = next.path; *p; p++)
            if (*p <= ' ')
                return false;
        *u = next;
        return true;
    }
    struct url next;
    if (!parse_url(location, &next))
        return false;
    if (u->secure && !next.secure) {
        printf("fetch: refusing a redirect from https:// to plain http:// (%s)\n", location);
        return false;
    }
    *u = next;
    return true;
}

static void describe(const struct transfer *t, const char *name)
{
    uint64_t ms = uptime_ms() - t->started_ms;
    uint64_t rate = ms ? t->bytes * 1000 / ms : t->bytes;
    printf("fetch: %lu bytes in %lu.%03lu s (%lu.%02lu MB/s)%s%s\n", (unsigned long)t->bytes,
           (unsigned long)(ms / 1000), (unsigned long)(ms % 1000),
           (unsigned long)(rate / 1000000), (unsigned long)(rate % 1000000 / 10000),
           name ? " saved to " : "", name ? name : "");
}

static int get_body(struct reader *r, const struct response *resp, struct transfer *t)
{
    if (resp->status == 204 || resp->status == 304)
        return 0;
    if (resp->chunked)
        return copy_chunked(r, t);
    if (resp->has_length)
        return copy_body(r, t, resp->length);
    return copy_body(r, t, UINT64_MAX);
}

static int check_sha(const struct options *o, struct transfer *t)
{
    uint8_t digest[SHA256_SIZE];
    sha256_final(&t->sha, digest);
    printf("fetch: sha256 ");
    for (int i = 0; i < SHA256_SIZE; i++)
        printf("%02x", digest[i]);
    printf("\n");
    if (o->check_sha && memcmp(digest, o->sha, SHA256_SIZE) != 0) {
        printf("fetch: the SHA-256 is NOT the expected one\n");
        return 5;
    }
    return 0;
}

/* One request; *redirect set when the server sent us elsewhere. */
static int fetch_once(struct url *u, const struct options *o, bool *redirect)
{
    *redirect = false;
    if (!o->quiet)
        printf("fetch: %s://%s:%u%s\n", u->secure ? "https" : "http", u->host, u->port, u->path);
    struct conn c = { .s = -1, .tls = NULL };
    if (u->secure) {
        char why[KV_TLS_WHY_MAX];
        int err = kv_tls_connect(&c.tls, u->host, u->port, CONNECT_TIMEOUT_MS, why, sizeof why);
        if (err < 0) {
            printf("fetch: %s\n", why[0] ? why : error_text(err));
            /* A refusal of TLS itself (not the network) has its own code. */
            return err <= KV_TLS_E_BASE && err != KV_TLS_E_TIMEOUT ? 6 : 1;
        }
        kv_tls_set_timeout(c.tls, IDLE_TIMEOUT_MS);
        if (o->verbose) {
            struct kv_tls_info info;
            if (kv_tls_info(c.tls, &info) == 0)
                printf("fetch: %s, %s\n       certificate: %s\n       issued by: %s\n"
                       "       valid until: %s UTC\n", info.version, info.cipher, info.subject,
                       info.issuer, info.valid_until);
        }
    } else {
        c.s = tcp_connect(u->host, u->port, CONNECT_TIMEOUT_MS);
        if (c.s < 0) {
            printf("fetch: can't connect to %s port %u: %s\n", u->host, u->port,
                   dns_error_text(c.s));
            return 1;
        }
        socket_setopt(c.s, SOCKET_OPT_RECV_TIMEOUT, IDLE_TIMEOUT_MS);
    }
    struct reader *r = calloc(1, sizeof *r);
    struct response resp;
    int code = 1;
    if (r == NULL) {
        printf("fetch: out of memory\n");
        conn_close(&c);
        return 1;
    }
    r->c = &c;
    int sent = send_request(&c, u);
    if (sent < 0) {
        printf("fetch: can't send the request: %s\n", error_text(sent));
        goto out;
    }
    if (!read_response(r, &resp)) {
        printf("fetch: no valid HTTP answer (%s)\n",
               r->error ? error_text(r->error) : "malformed or cut off");
        goto out;
    }
    if (resp.status < 200) {
        printf("fetch: the server answered %d, which is not an answer to a download\n",
               resp.status);
        goto out;
    }
    if (resp.status >= 300 && resp.status < 400 && resp.status != 304 && !resp.location[0]) {
        printf("fetch: the server answered %d (a redirect) without saying where to\n",
               resp.status);
        code = 3;
        goto out;
    }
    if (resp.status >= 300 && resp.status < 400 && resp.status != 304 && resp.location[0]) {
        *redirect = follow(resp.location, u);
        if (!*redirect)
            printf("fetch: can't follow the redirect to '%s'\n", resp.location);
        code = *redirect ? 0 : 1;
        goto out;
    }
    if (resp.status >= 400) {
        printf("fetch: the server answered %d\n", resp.status);
        code = 3;
        goto out;
    }
    char part[FILE_PATH_MAX];
    struct transfer t = { .started_ms = uptime_ms(), .quiet = o->quiet,
                          .expected = resp.has_length ? resp.length : 0,
                          .island_ok = o->island, .name = o->name };
    sha256_init(&t.sha);
    int opened = open_output(o, part, sizeof part, &t.file);
    if (opened < 0) {
        printf("fetch: can't write '%s': %s\n", o->name, error_name(-opened));
        code = 4;
        goto out;
    }
    if (t.island_ok) {
        /* Short waits, so Stop is seen within a slice (fill counts the
         * idle limit itself). */
        if (c.tls != NULL)
            kv_tls_set_timeout(c.tls, FETCH_ISLAND_SLICE_MS);
        else
            socket_setopt(c.s, SOCKET_OPT_RECV_TIMEOUT, FETCH_ISLAND_SLICE_MS);
        r->t = &t;
    }
    int err = get_body(r, &resp, &t);
    r->t = NULL;
    island_end(&t);
    report(&t, true);
    if (t.file < 0) {
        fflush(stdout);
    } else {
        /* Whole on the disk before it takes FILE's place. */
        int synced = err < 0 ? 0 : file_sync(t.file);
        handle_close(t.file);
        if (err == 0 && synced < 0)
            err = -EIO;
    }
    if (err == -ECANCELED && t.stopped) {
        if (t.file >= 0) {
            file_delete(part);
            printf("fetch: stopped from its island after %lu bytes; nothing was saved, "
                   "'%s' is as it was\n", (unsigned long)t.bytes, o->name);
        } else {
            printf("fetch: stopped from its island after %lu bytes\n", (unsigned long)t.bytes);
        }
        code = 7;
        goto out;
    }
    if (err < 0) {
        printf("fetch: the transfer failed after %lu bytes: %s\n", (unsigned long)t.bytes,
               err == -EPIPE ? "the server closed the connection early" : error_text(err));
        if (t.file >= 0)
            file_delete(part);                  /* never leave half a file as if whole */
        code = err == -EIO ? 4 : 1;
        goto out;
    }
    code = check_sha(o, &t);
    if (t.file >= 0 && code != 0) {
        file_delete(part);                      /* a wrong file never replaces FILE */
        printf("fetch: nothing was saved; '%s' is as it was\n", o->name);
        goto out;
    }
    if (t.file >= 0) {
        int moved = file_replace(part, o->name);
        if (moved < 0) {
            printf("fetch: can't put the download in '%s''s place: %s\n", o->name,
                   error_name(-moved));
            file_delete(part);
            code = 4;
            goto out;
        }
    }
    describe(&t, t.file >= 0 ? o->name : NULL);
out:
    free(r);
    conn_close(&c);
    return code;
}

static bool parse_sha(const char *hex, uint8_t *out)
{
    if (strlen(hex) != 2 * SHA256_SIZE)
        return false;
    for (int i = 0; i < 2 * SHA256_SIZE; i++) {
        char c = hex[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0)
            return false;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return true;
}

int main(int argc, char **argv)
{
    struct options o = { 0 };
    const char *address = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0)
            o.quiet = true;
        else if (strcmp(argv[i], "-v") == 0)
            o.verbose = true;
        else if (strcmp(argv[i], "-O") == 0 && i + 1 < argc)
            o.output = argv[++i];
        else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc && parse_sha(argv[i + 1], o.sha))
            o.check_sha = true, i++;
        else if (argv[i][0] == '-' && argv[i][1] != '\0')
            address = NULL, argc = 0;           /* unknown option */
        else if (address == NULL)
            address = argv[i];
        else if (o.output == NULL)
            o.output = argv[i];
        else
            argc = 0;
    }
    /* The island: the person's own fetch only (K1322). */
    struct agent_info me;
    o.island = fetch_island_allowed(o.quiet, agent_self(&me) == 0);
    struct url u;
    if (address == NULL || argc == 0) {
        printf("usage: fetch [-q] [-v] [--sha256 HEX] URL [FILE]   e.g. fetch https://example.org/a.txt\n"
               "       (https:// checks the server's certificate; it can't be switched off)\n");
        return 2;
    }
    if (!parse_url(address, &u)) {
        printf("fetch: '%s' is not an http:// or https:// address I can use\n", address);
        return 2;
    }
    /* The name is decided now, from what was typed (K480). */
    if (o.output != NULL && strcmp(o.output, "-") != 0) {
        if (strlen(o.output) >= sizeof o.name) {
            printf("fetch: the file name '%s' is too long\n", o.output);
            return 2;
        }
        strlcpy(o.name, o.output, sizeof o.name);
    } else {
        name_from_path(u.path, o.name, sizeof o.name);
    }
    for (int hop = 0; hop <= REDIRECTS_MAX; hop++) {
        bool redirect;
        int code = fetch_once(&u, &o, &redirect);
        if (!redirect)
            return code;
    }
    printf("fetch: more than %d redirects; giving up\n", REDIRECTS_MAX);
    return 1;
}
