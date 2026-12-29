/*
 * klog.c - status messages with tags, colours, wrapping and a history.
 * See klog.h for what it is for.
 */
#include <stdarg.h>
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "lib/panic.h"
#include "test/ktest.h"

/* --------------------------------------------------------- the look -- */

/* Every tag is 8 characters plus a space, so the messages line up. */
#define TAG_WIDTH 9
/* Details hang under the message text: 9 spaces, a dot, a space. */
#define DETAIL_INDENT 11

struct level_style {
    const char *tag;            /* exactly 8 visible characters         */
    const char *tag_color;      /* escape code for the tag              */
    const char *text_color;     /* ... and for the message ("" = normal) */
};

/* ANSI colour codes: 92 green, 96 cyan, 93 yellow, 91 red, 37 grey. */
static const struct level_style styles[] = {
    [KLOG_OK]     = { "[  OK  ]", "\x1b[92m", "" },
    [KLOG_INFO]   = { "[ INFO ]", "\x1b[96m", "" },
    [KLOG_WARN]   = { "[ WARN ]", "\x1b[93m", "\x1b[93m" },
    [KLOG_FAIL]   = { "[FAILED]", "\x1b[91m", "\x1b[91m" },
    [KLOG_DETAIL] = { "",         "",         "\x1b[37m" },
};
#define COLOR_RESET "\x1b[0m"

/* ------------------------------------------------------- rendering -- */

/* A bounded string builder: appends never overflow, `length` keeps
 * counting so a cut-off can be detected. */
struct builder {
    char  *out;
    size_t size, length;
};

static void add(struct builder *b, const char *text, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (b->length + 1 < b->size)
            b->out[b->length] = text[i];
        b->length++;
    }
    if (b->size > 0)
        b->out[b->length < b->size ? b->length : b->size - 1] = '\0';
}

static void add_str(struct builder *b, const char *text)
{
    add(b, text, strlen(text));
}

static void add_spaces(struct builder *b, unsigned n)
{
    while (n-- > 0)
        add(b, " ", 1);
}

/* Characters on screen of n bytes of UTF-8 (continuation bytes don't count). */
static unsigned visible_length(const char *text, size_t n)
{
    unsigned count = 0;
    for (size_t i = 0; i < n; i++)
        if (((uint8_t)text[i] & 0xC0) != 0x80)
            count++;
    return count;
}

/* Bytes of the first `chars` characters of a UTF-8 string of n bytes. */
static size_t bytes_for_chars(const char *text, size_t n, unsigned chars)
{
    size_t i = 0;
    while (i < n && chars > 0) {
        i++;
        while (i < n && ((uint8_t)text[i] & 0xC0) == 0x80)
            i++;
        chars--;
    }
    return i;
}

size_t klog_render(enum klog_level level, const char *text, unsigned width,
                   bool colors, char *out, size_t size)
{
    struct builder b = { out, size, 0 };
    if (size > 0)
        out[0] = '\0';
    if ((unsigned)level > KLOG_DETAIL)
        level = KLOG_INFO;
    const struct level_style *style = &styles[level];
    unsigned indent;

    if (level == KLOG_DETAIL) {
        add_spaces(&b, TAG_WIDTH);
        if (colors)
            add_str(&b, style->text_color);
        add_str(&b, "\xC2\xB7 ");       /* a middle dot (U+00B7) */
        indent = DETAIL_INDENT;
    } else {
        if (colors)
            add_str(&b, style->tag_color);
        add_str(&b, style->tag);
        if (colors) {
            add_str(&b, COLOR_RESET);
            add_str(&b, style->text_color);
        }
        add(&b, " ", 1);
        indent = TAG_WIDTH;
    }
    /* Too narrow to wrap sensibly: don't. */
    if (width <= indent + 8)
        width = 0;

    /* Word wrap: words go on the line while they fit; a word longer than
     * a whole line is cut into line-sized pieces. */
    unsigned column = indent;
    const char *p = text;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\n')
            p++;
        if (*p == '\0')
            break;
        const char *word = p;
        while (*p != '\0' && *p != ' ' && *p != '\n')
            p++;
        size_t word_bytes = (size_t)(p - word);
        unsigned word_chars = visible_length(word, word_bytes);

        bool first = column == indent;
        if (width != 0 && !first && column + 1 + word_chars > width) {
            add(&b, "\n", 1);
            add_spaces(&b, indent);
            column = indent;
            first = true;
        }
        if (!first) {
            add(&b, " ", 1);
            column++;
        }
        while (width != 0 && column + word_chars > width) {
            /* Only for words longer than a line: cut. */
            unsigned fit = width - column;
            size_t n = bytes_for_chars(word, word_bytes, fit);
            add(&b, word, n);
            add(&b, "\n", 1);
            add_spaces(&b, indent);
            column = indent;
            word += n;
            word_bytes -= n;
            word_chars -= fit;
        }
        add(&b, word, word_bytes);
        column += word_chars;
    }
    if (colors && (style->text_color[0] != '\0'))
        add_str(&b, COLOR_RESET);
    return b.length < size ? b.length : (size > 0 ? size - 1 : 0);
}

/* --------------------------------------------------------- history -- */

/*
 * A fixed table: no memory allocation, so klog works before the heap
 * exists and in interrupt handlers. The boot's messages fill it from the
 * start and stay; after the boot, new messages cycle through the slots
 * that are left. Messages longer than a slot are kept cut short (the
 * screen showed them whole).
 */
#define HISTORY_SLOTS     384
#define HISTORY_TEXT_MAX  160
#define RUNTIME_MIN_SLOTS 64            /* always room for later messages */

_Static_assert(HISTORY_TEXT_MAX == KLOG_TEXT_MAX, "a kept text is what klog_entries gives");

struct history_entry {
    uint64_t sequence;                  /* 1, 2, ... (klog.h, RECORDS)    */
    uint64_t time_ms;                   /* since the timer started        */
    uint8_t  level;
    uint8_t  flags;                     /* KLOG_ENTRY_*                    */
    uint16_t skip;                      /* text bytes that are the source's
                                           "source: " (K444); 0 none       */
    char     source[KLOG_SOURCE_MAX];   /* its own, or its message's      */
    char     text[HISTORY_TEXT_MAX];
};

/*
 * The counters below are changed under history_lock. klog_print_recent
 * (a crash report) reads them WITHOUT it - the crash may have come while
 * it was held - so they are stored and loaded atomically (relaxed: a
 * report needs whole values, not an order), never as torn halves.
 */
static struct history_entry history[HISTORY_SLOTS];
static size_t history_boot_count;      /* entries [0, this) are the boot's   */
static size_t history_runtime_next;    /* next slot for a later message      */
static size_t history_runtime_count;   /* later messages stored (<= slots)  */
static bool   history_booting = true;
static uint64_t history_lost;          /* boot messages that didn't fit     */
static uint64_t history_sequence;      /* the last sequence given           */
static char   last_source[KLOG_SOURCE_MAX]; /* of the last non-detail message */
static struct klog_counts counts;
static struct spinlock history_lock = SPINLOCK_INIT("klog");

/* A character a source name may hold: what subsystems and programs are
 * called ("Wi-Fi", "PS/2 mouse", "files[12] uid 1000"). */
static bool source_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == ' ' || c == '-' || c == '_' || c == '.' || c == '/' || c == '[' || c == ']';
}

size_t klog_source_length(const char *text)
{
    char first = text[0];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') ||
          (first >= '0' && first <= '9')))
        return 0;
    for (size_t i = 1; i < KLOG_SOURCE_MAX; i++) {
        if (text[i] == ':')
            return text[i + 1] == ' ' && text[i - 1] != ' ' ? i : 0;
        if (!source_char(text[i]))
            return 0;
    }
    return 0;                           /* too long to be a name */
}

/* `text` as shown; `given`: klog_from's source (NULL: klog's rule),
 * which `text` starts with, followed by ": ". */
static void remember(enum klog_level level, const char *given, const char *text)
{
    /* The source's length in the record, and the bytes of "source: " the
     * record's text leaves out (K444). */
    size_t source, skip;
    if (given != NULL) {
        size_t whole = strlen(given);
        source = whole < KLOG_SOURCE_MAX ? whole : KLOG_SOURCE_MAX - 1;
        skip = whole + 2;
    } else {
        source = klog_source_length(text);
        skip = source > 0 ? source + 2 : 0;
    }
    size_t length = strlen(text);
    if (skip > length)
        skip = length;                  /* (cannot happen: text holds it) */
    uint64_t flags = spin_lock_irqsave(&history_lock);
    struct history_entry *e = NULL;
    uint64_t sequence = ++history_sequence;
    if (history_booting) {
        if (history_boot_count < HISTORY_SLOTS - RUNTIME_MIN_SLOTS) {
            e = &history[history_boot_count];
            __atomic_store_n(&history_boot_count, history_boot_count + 1, __ATOMIC_RELAXED);
        } else {
            history_lost++;
        }
    } else {
        size_t slots = HISTORY_SLOTS - history_boot_count;
        e = &history[history_boot_count + history_runtime_next];
        __atomic_store_n(&history_runtime_next, (history_runtime_next + 1) % slots,
                         __ATOMIC_RELAXED);
        if (history_runtime_count < slots)
            __atomic_store_n(&history_runtime_count, history_runtime_count + 1,
                             __ATOMIC_RELAXED);
    }
    /* A detail without a source of its own belongs to the message before. */
    if (level != KLOG_DETAIL || source > 0) {
        memcpy(last_source, given != NULL ? given : text, source);
        last_source[source] = '\0';
    }
    if (e != NULL) {
        e->sequence = sequence;
        e->time_ms = timer_uptime_ms();
        e->level = (uint8_t)level;
        e->flags = (uint8_t)((history_booting ? KLOG_ENTRY_BOOT : 0) |
                             (length >= sizeof e->text ? KLOG_ENTRY_CUT : 0));
        e->skip = (uint16_t)(skip < sizeof e->text ? skip : sizeof e->text - 1);
        memcpy(e->source, last_source, sizeof e->source);
        strlcpy(e->text, text, sizeof e->text);
    }
    switch (level) {
    case KLOG_OK:   counts.ok++;   break;
    case KLOG_INFO: counts.info++; break;
    case KLOG_WARN: counts.warn++; break;
    case KLOG_FAIL: counts.fail++; break;
    default:        break;
    }
    spin_unlock_irqrestore(&history_lock, flags);
}

void klog_get_counts(struct klog_counts *out)
{
    uint64_t flags = spin_lock_irqsave(&history_lock);
    *out = counts;
    spin_unlock_irqrestore(&history_lock, flags);
}

void klog_boot_finished(void)
{
    uint64_t flags = spin_lock_irqsave(&history_lock);
    history_booting = false;
    spin_unlock_irqrestore(&history_lock, flags);
}

/* ---------------------------------------------------------- stream -- */

/*
 * Every message as the serial port gets it ("[   1.234] [  OK  ] ..."),
 * in one byte ring that keeps the newest KLOG_STREAM_SIZE bytes. Unlike
 * the history it never stops taking the boot's messages, and its readers
 * (the log keeper, fs/logkeep.c) follow it by position: they learn what
 * they missed when it ran over them. Static: works before the heap.
 */
static char stream[KLOG_STREAM_SIZE];
/* Bytes ever written. Changed only under stream_lock, but read without
 * it too (klog_stream_position, which a reader polls to see whether
 * there is anything new): so every access is atomic - stored with
 * release after the bytes it counts are in the ring, loaded with acquire
 * (G8c; it was a plain variable read atomically on one side only). A
 * position seen without the lock says only "this much existed then";
 * the bytes themselves are copied under the lock. */
static uint64_t stream_written;
static struct spinlock stream_lock = SPINLOCK_INIT("klog stream");

static void stream_put(const char *text, size_t n)
{
    uint64_t flags = spin_lock_irqsave(&stream_lock);
    uint64_t written = __atomic_load_n(&stream_written, __ATOMIC_RELAXED);
    for (size_t i = 0; i < n; i++)
        stream[(written + i) % KLOG_STREAM_SIZE] = text[i];
    __atomic_store_n(&stream_written, written + n, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&stream_lock, flags);
}

size_t klog_stream_read(uint64_t *position, char *out, size_t size, uint64_t *lost)
{
    uint64_t flags = spin_lock_irqsave(&stream_lock);
    uint64_t written = __atomic_load_n(&stream_written, __ATOMIC_RELAXED);
    uint64_t oldest = written > KLOG_STREAM_SIZE ? written - KLOG_STREAM_SIZE : 0;
    if (*position < oldest) {
        if (lost != NULL)
            *lost += oldest - *position;
        *position = oldest;
    }
    if (*position > written)
        *position = written;
    size_t n = (size_t)(written - *position);
    if (n > size)
        n = size;
    for (size_t i = 0; i < n; i++)
        out[i] = stream[(*position + i) % KLOG_STREAM_SIZE];
    *position += n;
    spin_unlock_irqrestore(&stream_lock, flags);
    return n;
}

uint64_t klog_stream_position(void)
{
    return __atomic_load_n(&stream_written, __ATOMIC_ACQUIRE);
}

/* ---------------------------------------------------------- output -- */

/* Sizes for one message: the text, then its rendered screen version
 * (with colour codes and wrapping indents, so it can grow ~2x). Kept
 * modest: klog may run on an interrupt handler's stack. */
#define MESSAGE_MAX 320
#define SCREEN_MAX  (MESSAGE_MAX * 2 + 64)

/*
 * The width to wrap at: one less than the console's width. A line that
 * filled the very last column would make the console wrap by itself, and
 * the '\n' after it would then leave an empty line.
 */
static unsigned wrap_width(void)
{
    uint64_t columns = screen_window_columns();
    return columns > 1 ? (unsigned)(columns - 1) : 0;
}

static void klog_text(enum klog_level level, const char *given, const char *text);

void klog(enum klog_level level, const char *format, ...)
{
    char text[MESSAGE_MAX];
    va_list args;
    va_start(args, format);
    kvsnprintf(text, sizeof text, format, args);
    va_end(args);
    klog_text(level, NULL, text);
}

void klog_from(enum klog_level level, const char *source, const char *format, ...)
{
    /* Shown as "source: message", as a klog line with a source is; the
     * record takes the source as given, not by the rule (remember). */
    char text[MESSAGE_MAX];
    size_t used = ksnprintf(text, sizeof text, "%s: ", source);
    if (used >= sizeof text) {
        /* A source longer than a message: the record could not tell
         * them apart - shown cut, with no source of its own. */
        klog_text(level, NULL, text);
        return;
    }
    va_list args;
    va_start(args, format);
    kvsnprintf(text + used, sizeof text - used, format, args);
    va_end(args);
    klog_text(level, source, text);
}

static void klog_text(enum klog_level level, const char *given, const char *text)
{
    remember(level, given, text);

    /*
     * The serial copy gets the time since boot in front, "[   1.234] ":
     * the serial log is what you read when something went wrong, and
     * there the WHEN matters (which step hung, how long it took). The
     * screen copy stays clean; `log` shows the times on demand.
     */
    char screen[SCREEN_MAX], serial[MESSAGE_MAX + 40];
    size_t screen_length = klog_render(level, text, wrap_width(), true,
                                       screen, sizeof screen - 1);
    uint64_t now = timer_uptime_ms();
    size_t stamp = ksnprintf(serial, sizeof serial, "[%4lu.%03lu] ", now / 1000, now % 1000);
    size_t serial_length = stamp +
        klog_render(level, text, 0, false, serial + stamp, sizeof serial - stamp - 1);
    screen[screen_length++] = '\n';
    serial[serial_length++] = '\n';
    stream_put(serial, serial_length);
    console_write_line(screen, screen_length, serial, serial_length);
}

/* One remembered message, with the time in front: "[   0.412] [  OK  ] ...".
 * Not for interrupt handlers (the `log` command only). */
static void print_entry(const struct history_entry *e)
{
    enum { STAMP_WIDTH = 11 };          /* "[   0.412] " */
    char screen[SCREEN_MAX];
    unsigned width = wrap_width();
    size_t n = klog_render((enum klog_level)e->level, e->text,
                           width > STAMP_WIDTH ? width - STAMP_WIDTH : 0,
                           true, screen, sizeof screen);

    /* The time stamp, then the message; continuation lines get the
     * stamp's width as extra indent so the columns stay lined up. */
    char line[SCREEN_MAX * 2 + 32];     /* room for an indent on every line */
    struct builder b = { line, sizeof line, 0 };
    char stamp[32];
    ksnprintf(stamp, sizeof stamp, "\x1b[36m[%4lu.%03lu]\x1b[0m ",
              e->time_ms / 1000, e->time_ms % 1000);
    add_str(&b, stamp);
    for (size_t i = 0; i < n; i++) {
        add(&b, &screen[i], 1);
        if (screen[i] == '\n')
            add_spaces(&b, STAMP_WIDTH);
    }
    add(&b, "\n", 1);
    console_write(line, b.length < sizeof line ? b.length : sizeof line - 1);
}

void klog_print_history(bool problems_only)
{
    /*
     * Copy the entries out first: printing takes a while, and new messages
     * must not wait for it (or change the table under our feet).
     * One entry at a time, so no big buffer is needed.
     */
    uint64_t flags = spin_lock_irqsave(&history_lock);
    size_t boot = history_boot_count, runtime = history_runtime_count;
    size_t next = history_runtime_next;
    uint64_t lost = history_lost;
    spin_unlock_irqrestore(&history_lock, flags);

    size_t slots = HISTORY_SLOTS - boot;
    size_t total = boot + runtime;
    bool showing_details = false;       /* the last message was shown */
    size_t shown = 0;
    for (size_t i = 0; i < total; i++) {
        size_t index;
        if (i < boot)
            index = i;
        else if (runtime < slots)
            index = i;                  /* not wrapped around yet */
        else
            index = boot + (next + (i - boot)) % slots;

        struct history_entry e;
        flags = spin_lock_irqsave(&history_lock);
        e = history[index];
        spin_unlock_irqrestore(&history_lock, flags);

        if (problems_only) {
            if (e.level == KLOG_DETAIL) {
                if (!showing_details)
                    continue;
            } else {
                showing_details = e.level == KLOG_WARN || e.level == KLOG_FAIL;
                if (!showing_details)
                    continue;
            }
        }
        if (i == boot && boot > 0 && runtime > 0 && !problems_only)
            kprintf("\x1b[90m--- after the boot ---\x1b[0m\n");
        print_entry(&e);
        shown++;
    }
    if (lost > 0)
        kprintf("(%lu boot message(s) did not fit in the history)\n", lost);
    if (problems_only && shown == 0)
        kprintf("No warnings or failures since the computer started.\n");
}

void klog_print_recent(unsigned count)
{
    /*
     * For crash reports: NO lock (the crash may have happened inside
     * klog, holding it), no allocation, the unlocked print. An entry being
     * written at the moment of the crash may show half-updated text -
     * still the best evidence there is.
     */
    size_t boot = __atomic_load_n(&history_boot_count, __ATOMIC_RELAXED);
    size_t runtime = __atomic_load_n(&history_runtime_count, __ATOMIC_RELAXED);
    size_t next = __atomic_load_n(&history_runtime_next, __ATOMIC_RELAXED);
    if (boot > HISTORY_SLOTS || runtime > HISTORY_SLOTS - boot || next >= HISTORY_SLOTS - boot)
        return;                         /* the counters themselves are damaged */
    size_t slots = HISTORY_SLOTS - boot;
    size_t total = boot + runtime;
    size_t first = total > count ? total - count : 0;
    for (size_t i = first; i < total; i++) {
        size_t index;
        if (i < boot || runtime < slots)
            index = i;
        else
            index = boot + (next + (i - boot)) % slots;
        const struct history_entry *e = &history[index];
        char line[MESSAGE_MAX];
        klog_render((enum klog_level)e->level, e->text, 0, false, line, sizeof line);
        kprintf_unlocked("  [%4lu.%03lu] %s\n", e->time_ms / 1000, e->time_ms % 1000, line);
    }
}

size_t klog_history_text(char *out, size_t size)
{
    if (size == 0)
        return 0;
    out[0] = '\0';
    uint64_t flags = spin_lock_irqsave(&history_lock);
    size_t boot = history_boot_count, runtime = history_runtime_count;
    size_t next = history_runtime_next;
    spin_unlock_irqrestore(&history_lock, flags);
    size_t slots = HISTORY_SLOTS - boot;
    size_t total = boot + runtime, used = 0;
    for (size_t i = 0; i < total && used + 1 < size; i++) {
        size_t index;
        if (i < boot || runtime < slots)
            index = i;
        else
            index = boot + (next + (i - boot)) % slots;
        struct history_entry e;
        flags = spin_lock_irqsave(&history_lock);
        e = history[index];
        spin_unlock_irqrestore(&history_lock, flags);
        char line[MESSAGE_MAX];
        klog_render((enum klog_level)e.level, e.text, 0, false, line, sizeof line);
        used += ksnprintf(out + used, size - used, "[%4lu.%03lu] %s\n", e.time_ms / 1000,
                          e.time_ms % 1000, line);
        if (used >= size)
            used = size - 1;
    }
    return used;
}

/* ------------------------------------------------- the log as records -- */

static void (*between_entries)(size_t i);

void klog_test_between_entries(void (*hook)(size_t i))
{
    KASSERT(hook == NULL || ktest_is_running());
    between_entries = hook;
}

size_t klog_entries(uint64_t from, struct klog_entry *out, size_t max,
                    struct klog_entries_info *info)
{
    uint64_t flags = spin_lock_irqsave(&history_lock);
    size_t boot = history_boot_count, runtime = history_runtime_count;
    size_t next = history_runtime_next;
    size_t slots = HISTORY_SLOTS - boot, total = boot + runtime;
    info->next = history_sequence + 1;
    info->boot_lost = history_lost;
    /* The oldest kept: the boot's first, else the ring's oldest. */
    size_t oldest = boot > 0 || runtime < slots ? 0 : boot + next % slots;
    info->first_kept = total > 0 ? history[oldest].sequence : 0;
    spin_unlock_irqrestore(&history_lock, flags);

    /* In order: the boot's entries (kept for good), then the ring of the
     * later ones from its oldest. Each entry is looked at under the lock
     * on its own (printing and copying out must not hold up klog): a
     * message logged meanwhile replaces the ring's oldest, which then
     * holds a sequence logged after the snapshot (>= info->next). That
     * one is skipped WITHOUT moving `last`: the reader gets it at its next
     * call. (Moving `last` to it dropped every older entry after it - one
     * message during a read hid most of the ring; outside audit of
     * src/lib.) The order check still keeps any entry from coming twice. */
    size_t n = 0;
    uint64_t last = 0;
    for (size_t i = 0; i < total && n < max; i++) {
        size_t index = i < boot || runtime < slots ? i : boot + (next + (i - boot)) % slots;
        struct history_entry e;
        if (between_entries != NULL)
            between_entries(i);
        flags = spin_lock_irqsave(&history_lock);
        uint64_t sequence = history[index].sequence;
        bool wanted = sequence >= from && sequence > last && sequence < info->next;
        if (wanted)
            e = history[index];
        spin_unlock_irqrestore(&history_lock, flags);
        if (!wanted)
            continue;
        last = sequence;
        struct klog_entry *o = &out[n++];
        memset(o, 0, sizeof *o);
        o->sequence = e.sequence;
        o->time_ms = e.time_ms;
        o->level = e.level;
        o->flags = e.flags;
        memcpy(o->source, e.source, sizeof o->source);
        o->source[sizeof o->source - 1] = '\0';
        /* The text without "source: " - when the source is the entry's
         * own (a detail inheriting its message's has none in its text):
         * remembered when it was logged (K444). */
        size_t skip = e.skip < sizeof e.text ? e.skip : 0;
        strlcpy(o->text, e.text + skip, sizeof o->text);
    }
    return n;
}
