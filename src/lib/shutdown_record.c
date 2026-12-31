/*
 * shutdown_record.c - the record of the last shutdown as bytes (K1105).
 * See shutdown_record.h for the layout and the states.
 *
 * Every number is written and read byte by byte (little-endian), never
 * through a cast of the buffer: the reader gets bytes from a disk, of any
 * alignment and any content, and the fuzzer feeds it exactly that.
 */
#include "lib/shutdown_record.h"
#include "lib/crc32.h"
#include "lib/string.h"

static const char magic[8] = { 'K', 'V', 'S', 'H', 'U', 'T', 'R', 0 };

#define CHECKED   (SHUTDOWN_RECORD_SIZE - 4)    /* 188 */
#define AT_ASKED  48
#define AT_WAIT   (AT_ASKED + SHUTDOWN_RECORD_TEXT)
#define AT_UNWR   (AT_WAIT + SHUTDOWN_RECORD_TEXT)

_Static_assert(AT_UNWR + SHUTDOWN_RECORD_UNWRITTEN == CHECKED, "the record's layout");

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

/* A text into its field: at most size-1 characters, printable ASCII
 * ('?' for anything else), then zeros to the end. `text` need not end
 * inside its own array: it is read only up to `limit` bytes. */
static void put_text(uint8_t *field, size_t size, const char *text, size_t limit)
{
    memset(field, 0, size);
    for (size_t i = 0; i + 1 < size && i < limit && text[i] != '\0'; i++) {
        unsigned char c = (unsigned char)text[i];
        field[i] = c >= 0x20 && c < 0x7F ? c : '?';
    }
}

/* A field read back: printable ASCII, a 0 byte inside, zeros after it. */
static bool get_text(const uint8_t *field, size_t size, char *out)
{
    size_t n = 0;
    while (n < size && field[n] != 0) {
        if (field[n] < 0x20 || field[n] >= 0x7F)
            return false;
        n++;
    }
    if (n == size)
        return false;                   /* no end inside the field */
    for (size_t i = n; i < size; i++)
        if (field[i] != 0)
            return false;
    memcpy(out, field, n + 1);
    return true;
}

void shutdown_record_encode(const struct shutdown_record *r, uint8_t out[SHUTDOWN_RECORD_SIZE])
{
    memcpy(out, magic, sizeof magic);
    put32(out + 8, SHUTDOWN_RECORD_VERSION);
    put32(out + 12, r->state);
    put32(out + 16, r->action);
    put32(out + 20, r->phase);
    put32(out + 24, r->flags);
    put32(out + 28, r->busy);
    put64(out + 32, r->uptime_ms);
    put64(out + 40, r->save_ms);
    put_text(out + AT_ASKED, SHUTDOWN_RECORD_TEXT, r->asked_by, sizeof r->asked_by);
    put_text(out + AT_WAIT, SHUTDOWN_RECORD_TEXT, r->waiting_for, sizeof r->waiting_for);
    put_text(out + AT_UNWR, SHUTDOWN_RECORD_UNWRITTEN, r->unwritten, sizeof r->unwritten);
    put32(out + CHECKED, crc32(0, out, CHECKED));
}

enum shutdown_record_parse shutdown_record_parse(const void *data, size_t size,
                                                 struct shutdown_record *out)
{
    const uint8_t *in = data;
    if (in == NULL || size != SHUTDOWN_RECORD_SIZE)
        return SHUTDOWN_RECORD_BAD_SIZE;
    if (memcmp(in, magic, sizeof magic) != 0)
        return SHUTDOWN_RECORD_BAD_MAGIC;
    if (get32(in + 8) != SHUTDOWN_RECORD_VERSION)
        return SHUTDOWN_RECORD_BAD_VERSION;
    if (get32(in + CHECKED) != crc32(0, in, CHECKED))
        return SHUTDOWN_RECORD_BAD_CHECK;
    struct shutdown_record r;
    memset(&r, 0, sizeof r);
    r.state = get32(in + 12);
    r.action = get32(in + 16);
    r.phase = get32(in + 20);
    r.flags = get32(in + 24);
    r.busy = get32(in + 28);
    r.uptime_ms = get64(in + 32);
    r.save_ms = get64(in + 40);
    bool ok = r.state >= SHUTDOWN_RECORD_RUNNING && r.state <= SHUTDOWN_RECORD_DONE &&
              r.phase < SHUTDOWN_RECORD_PHASES && (r.flags & ~SHUTDOWN_RECORD_FLAGS) == 0;
    /* RUNNING is no shutdown: no action, no phase; the others are one. */
    if (r.state == SHUTDOWN_RECORD_RUNNING)
        ok = ok && r.action == 0 && r.phase == 0 && r.flags == 0 && r.save_ms == 0;
    else
        ok = ok && (r.action == 1 || r.action == 2);
    ok = ok && get_text(in + AT_ASKED, SHUTDOWN_RECORD_TEXT, r.asked_by) &&
         get_text(in + AT_WAIT, SHUTDOWN_RECORD_TEXT, r.waiting_for) &&
         get_text(in + AT_UNWR, SHUTDOWN_RECORD_UNWRITTEN, r.unwritten);
    if (!ok)
        return SHUTDOWN_RECORD_BAD_FIELD;
    *out = r;
    return SHUTDOWN_RECORD_PARSED;
}

const char *shutdown_record_parse_name(enum shutdown_record_parse p)
{
    switch (p) {
    case SHUTDOWN_RECORD_PARSED:      return "whole";
    case SHUTDOWN_RECORD_BAD_SIZE:    return "the wrong size";
    case SHUTDOWN_RECORD_BAD_MAGIC:   return "not a shutdown record";
    case SHUTDOWN_RECORD_BAD_VERSION: return "a version this kernel doesn't know";
    case SHUTDOWN_RECORD_BAD_CHECK:   return "damaged (its check doesn't match)";
    case SHUTDOWN_RECORD_BAD_FIELD:   return "a value out of range";
    }
    return "?";
}
