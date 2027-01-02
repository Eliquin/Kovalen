/*
 * json.c - `taskmgr --json`: what the Task Manager sees, for programs and
 * agents (docs/AI.md 3.1: honest machine-readable state).
 *
 * Two samples a second apart (a rate needs two, as on the pages), then
 * one JSON object on standard output:
 *
 *   { "format": "kovalen.taskmgr/1", "uptime_ms": N,
 *     "cpu":     { "count": N, "percent": P, "per_cpu": [P, ...],
 *                  "brand": "...", "mhz": N },
 *     "memory":  { "managed_bytes": N, "used_bytes": N, "available_bytes": N,
 *                  "percent": P },
 *     "processes": [ { "pid": N, "parent": N, "name": "...", "user": "..."|"",
 *                      "uid": N, "group": "yours|kovalen|others",
 *                      "state": "running|suspended|ended",
 *                      "cpu_percent": P, "memory_bytes": N, "threads": N,
 *                      "handles": N, "cpu_time_ms": N, "priority": "...",
 *                      "kind": "program|service|init",
 *                      "disk_bytes_per_s": N|null, "network_bits_per_s": N|null,
 *                      "memory_band": "system|front|apps|background"|null },
 *                    ... ],
 *     "disks":   [ { "name": "...", "read_bytes_per_s": N,
 *                    "write_bytes_per_s": N }, ... ],
 *     "network": [ { "name": "...", "link": true, "received_bits_per_s": N,
 *                    "sent_bits_per_s": N }, ... ] }
 *
 * Percentages have one decimal, as the pages show them; sizes are bytes,
 * a network's speed bits per second (as the pages show it). Only what the
 * kernel tells this account: other accounts' programs are listed as the
 * Processes page lists them, and their traffic is null - not 0 - because
 * the kernel does not tell it (K14's rule; the page shows "-"). The memory
 * band (K835, abi/process.h) is the order programs are ended in when RAM
 * runs out; null when the kernel did not say (the program ended between
 * two calls). "user" is "" for an account the accounts list doesn't name
 * (read again when a uid is new; the "uid" says whose). The format's name
 * carries its version: a field is only ever
 * added, never renamed or given another meaning, without a new version.
 *
 * Strings are the kernel's and the accounts' names - outside data - so
 * every one is escaped (json_string.c, fuzzed: tools/fuzz/taskmgr). Nothing is
 * allocated: the writer fills a fixed buffer, and a document that
 * wouldn't fit is refused whole, never cut.
 */
#include "taskmgr.h"

/* ------------------------------------------------------------ the writer -- */

/* Appends to a fixed buffer; a piece that doesn't fit marks the whole
 * output failed (never a cut, invalid document). */
struct writer {
    char  *out;
    size_t size, n;
    bool   full;
};

static void put_raw(struct writer *w, const char *text, size_t length)
{
    if (w->full || length >= w->size - w->n) {
        w->full = true;
        return;
    }
    memcpy(w->out + w->n, text, length);
    w->n += length;
    w->out[w->n] = '\0';
}

static void put(struct writer *w, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
static void put(struct writer *w, const char *format, ...)
{
    char piece[160];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(piece, sizeof piece, format, args);
    va_end(args);
    if (length < 0 || (size_t)length >= sizeof piece) {
        w->full = true;                 /* never: the pieces are short */
        return;
    }
    put_raw(w, piece, (size_t)length);
}

static void put_string(struct writer *w, const char *text, size_t max)
{
    /* Each byte becomes at most 6 ("\u00XX"); the texts are at most
     * PROCESS_DETAIL_TEXT_MAX long. */
    static char quoted[PROCESS_DETAIL_TEXT_MAX * 6 + 8];
    size_t n = json_string(quoted, sizeof quoted, text != NULL ? text : "", max);
    put_raw(w, quoted, n);
}

/* A permille as a percentage with one decimal. */
static void put_percent(struct writer *w, uint32_t permille)
{
    put(w, "%u.%u", permille / 10, permille % 10);
}

static void put_rate(struct writer *w, bool known, uint64_t value)
{
    if (known)
        put(w, "%llu", (unsigned long long)value);
    else
        put_raw(w, "null", 4);
}

static const char *state_word(const struct proc_row *r)
{
    if (r->finished)
        return "ended";
    return (r->flags & PROCESS_ENTRY_SUSPENDED) ? "suspended" : "running";
}

static const char *kind_word(const struct proc_row *r)
{
    if (r->flags & PROCESS_ENTRY_INIT)
        return "init";
    if (r->flags & PROCESS_ENTRY_SERVICE)
        return "service";
    return "program";
}

static uint64_t bits(uint64_t bytes)
{
    return bytes > UINT64_MAX / 8 ? UINT64_MAX : bytes * 8;
}

size_t taskmgr_json(const struct monitor *m, uint32_t our_uid, char *out, size_t size)
{
    struct writer w = { .out = out, .size = size };
    if (size == 0)
        return 0;
    out[0] = '\0';
    put(&w, "{\"format\":\"kovalen.taskmgr/1\",\"uptime_ms\":%llu,",
        (unsigned long long)m->system.uptime_ms);
    put(&w, "\"cpu\":{\"count\":%zu,\"percent\":", m->cpu_count);
    put_percent(&w, m->total_permille);
    put_raw(&w, ",\"per_cpu\":[", 12);
    for (size_t c = 0; c < m->cpu_count && c < CPU_STATS_MAX; c++) {
        if (c > 0)
            put_raw(&w, ",", 1);
        put_percent(&w, m->cpu_permille[c]);
    }
    put_raw(&w, "],\"brand\":", 10);
    put_string(&w, m->cpu_brand, sizeof m->cpu_brand);
    put(&w, ",\"mhz\":%u},", m->cpu_mhz);

    put(&w, "\"memory\":{\"managed_bytes\":%llu,\"used_bytes\":%llu,",
        (unsigned long long)m->system.ram_managed, (unsigned long long)m->memory_used);
    put(&w, "\"available_bytes\":%llu,\"percent\":",
        (unsigned long long)m->system.ram_available);
    put_percent(&w, m->memory_permille);
    put_raw(&w, "},\"processes\":[", 15);
    for (size_t i = 0; i < m->row_count && i < PROCESS_LIST_MAX; i++) {
        const struct proc_row *r = &m->rows[i];
        if (i > 0)
            put_raw(&w, ",", 1);
        put(&w, "{\"pid\":%lld,\"parent\":%lld,\"name\":", (long long)r->pid,
            (long long)r->parent_pid);
        put_string(&w, r->name, sizeof r->name);
        put_raw(&w, ",\"user\":", 8);
        put_string(&w, r->user, PROCESS_DETAIL_TEXT_MAX);
        put(&w, ",\"uid\":%u,\"group\":\"%s\",\"state\":\"%s\",\"cpu_percent\":", r->uid,
            group_key(process_group(r, our_uid)), state_word(r));
        put_percent(&w, r->finished ? 0 : r->cpu_permille);
        put(&w, ",\"memory_bytes\":%llu,\"threads\":%u,\"handles\":%u,",
            (unsigned long long)r->memory_bytes, r->threads, r->handles);
        put(&w, "\"cpu_time_ms\":%llu,\"priority\":", (unsigned long long)r->cpu_time_ms);
        put_string(&w, r->finished ? "" : priority_name(PROCESS_ENTRY_PRIORITY(r->flags)),
                   SIZE_MAX);
        put(&w, ",\"kind\":\"%s\",\"disk_bytes_per_s\":", kind_word(r));
        put_rate(&w, r->io_rated, r->disk_rate);
        put_raw(&w, ",\"network_bits_per_s\":", 22);
        put_rate(&w, r->io_rated, bits(r->net_rate));
        put_raw(&w, ",\"memory_band\":", 15);
        if (r->band_known && band_key(r->band)[0] != '\0')
            put(&w, "\"%s\"", band_key(r->band));
        else
            put_raw(&w, "null", 4);
        put_raw(&w, "}", 1);
    }
    put_raw(&w, "],\"disks\":[", 11);
    for (size_t i = 0; i < m->disk_count && i < DISK_MAX; i++) {
        const struct disk_row *d = &m->disks[i];
        if (i > 0)
            put_raw(&w, ",", 1);
        put_raw(&w, "{\"name\":", 8);
        put_string(&w, d->name, sizeof d->name);
        put_raw(&w, ",\"read_bytes_per_s\":", 20);
        put_rate(&w, d->have_rate, d->read_rate);
        put_raw(&w, ",\"write_bytes_per_s\":", 21);
        put_rate(&w, d->have_rate, d->write_rate);
        put_raw(&w, "}", 1);
    }
    put_raw(&w, "],\"network\":[", 13);
    for (size_t i = 0; i < m->adapter_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_row *a = &m->adapters[i];
        if (i > 0)
            put_raw(&w, ",", 1);
        put_raw(&w, "{\"name\":", 8);
        put_string(&w, a->info.ifname, sizeof a->info.ifname);
        put(&w, ",\"link\":%s,\"received_bits_per_s\":",
            (a->info.flags & NET_ADAPTER_LINK_UP) ? "true" : "false");
        put_rate(&w, a->have_rate, a->rx_rate);
        put_raw(&w, ",\"sent_bits_per_s\":", 19);
        put_rate(&w, a->have_rate, a->tx_rate);
        put_raw(&w, "}", 1);
    }
    put_raw(&w, "]}", 2);
    if (w.full) {
        out[0] = '\0';
        return 0;
    }
    return w.n;
}

int taskmgr_json_cli(void)
{
    struct account_entry me;
    if (identity(&me) == 0) {
        app.our_uid = me.uid;
        app.our_uid_known = true;
    } else {
        app.our_uid = UINT32_MAX;       /* nothing is "yours" */
    }
    struct monitor *m = &app.monitor;
    monitor_identify_cpu(m);
    monitor_load_accounts();
    m->want_io = true;
    m->want_band = true;
    monitor_sample(m);
    sleep_ms(1000);                     /* a rate needs two samples */
    monitor_sample(m);
    if (m->list_error != 0) {
        printf("taskmgr: the process list could not be read: %s\n",
               error_name(m->list_error));
        return 1;
    }
    /* 256 programs at well under 1 KiB each, and the rest. */
    static char document[384 * 1024];
    size_t n = taskmgr_json(m, app.our_uid, document, sizeof document);
    if (n == 0) {
        printf("taskmgr: the state is too large to write\n");
        return 1;
    }
    /* In pieces: printf writes each call in one piece, never past its
     * buffer. */
    for (size_t at = 0; at < n; at += 1024)
        printf("%.*s", (int)(n - at < 1024 ? n - at : 1024), document + at);
    printf("\n");
    return 0;
}
