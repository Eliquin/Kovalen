/*
 * program_log.c - SYS_LOG (87): any program's lines in the kernel log
 * (K144; abi/log.h is the contract).
 *
 * WHO WROTE IT
 * The tag in front of every line - "files[12] uid 1000: " - is made here
 * from the calling process: its name (the last part of the path it was
 * started from), its pid and its account. Nothing the program passes
 * goes into it, and the program's text is cleaned (program_log_clean) so
 * that it stays on its one line behind the tag: no newline to start a
 * line of its own, no escape sequence, no bidirectional override that
 * would show the text before the tag.
 *
 * HOW MUCH
 * A token bucket per process (struct program_log_bucket in struct
 * process): LOG_BURST lines at once, one more each LOG_REFILL_MS. Lines
 * over it are dropped and counted, and the count is said once - in front
 * of the next line that gets through, or when the program ends. One lock
 * for every process's bucket and the record ring: a line takes it for a
 * few instructions, never while it touches the program's memory or
 * writes the log.
 *
 * THE RECORDS
 * The last LOG_RECORDS_KEPT lines are also kept with who wrote them, for
 * LOG_READ (root): initk gives each service the lines of its group's
 * processes (INIT_MSG_LOG).
 */
#include "proc/program_log.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "fs/logkeep.h"
#include "abi/log.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

static struct spinlock log_lock = SPINLOCK_INIT("program log");
static struct log_record records[LOG_RECORDS_KEPT];
static uint64_t next_sequence = 1;      /* under log_lock */

/* ------------------------------------------------------------ the bucket -- */

bool program_log_take(struct program_log_bucket *b, uint64_t now_ms)
{
    if (b->debt > 0 && now_ms > b->paid_ms) {
        uint64_t paid = (now_ms - b->paid_ms) / LOG_REFILL_MS;
        if (paid >= b->debt) {
            b->debt = 0;
        } else {
            b->debt -= (uint32_t)paid;
            b->paid_ms += paid * LOG_REFILL_MS;
        }
    }
    if (b->debt >= LOG_BURST) {
        if (b->dropped < UINT32_MAX)
            b->dropped++;
        return false;
    }
    if (b->debt == 0)
        b->paid_ms = now_ms;            /* the refill starts with the first token */
    b->debt++;
    return true;
}

/* ------------------------------------------------------------- the text -- */

/* Code points that must not be shown as they are: they change how the
 * rest of the line reads (the C1 controls, the separators, the
 * bidirectional marks and overrides), or they show as nothing at all, so
 * two names that look the same could differ (a thread name, a log line
 * spoofed): the soft hyphen U+00AD, the Mongolian vowel separator
 * U+180E, the zero-width space, non-joiner and joiner U+200B-U+200D, the
 * word joiner and invisible operators U+2060-U+2064, and the zero-width
 * no-break space U+FEFF. (An emoji built with the joiner shows as its
 * parts and "???": readable, and never mistaken for something else.) */
static bool unsafe_code_point(uint32_t cp)
{
    return (cp >= 0x80 && cp <= 0x9f) || cp == 0xad || cp == 0x061c || cp == 0x180e ||
           (cp >= 0x200b && cp <= 0x200f) ||
           cp == 0x2028 || cp == 0x2029 || (cp >= 0x202a && cp <= 0x202e) ||
           (cp >= 0x2060 && cp <= 0x2064) || (cp >= 0x2066 && cp <= 0x2069) ||
           cp == 0xfeff;
}

size_t program_log_clean(char *text, size_t length)
{
    size_t i = 0;
    while (i < length) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\0')
            return i;
        if (c < 0x20 || c == 0x7f) {
            text[i++] = '?';
            continue;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        /* UTF-8: a lead byte, then its continuation bytes. */
        size_t n;
        uint32_t cp, min;
        if (c >= 0xc2 && c <= 0xdf) {
            n = 2; cp = c & 0x1fu; min = 0x80;
        } else if (c >= 0xe0 && c <= 0xef) {
            n = 3; cp = c & 0x0fu; min = 0x800;
        } else if (c >= 0xf0 && c <= 0xf4) {
            n = 4; cp = c & 0x07u; min = 0x10000;
        } else {
            text[i++] = '?';
            continue;
        }
        bool ok = i + n <= length;
        for (size_t k = 1; ok && k < n; k++) {
            unsigned char d = (unsigned char)text[i + k];
            if ((d & 0xc0) != 0x80)
                ok = false;
            else
                cp = (cp << 6) | (d & 0x3fu);
        }
        if (ok && (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)))
            ok = false;
        if (!ok) {
            text[i++] = '?';            /* the rest is looked at on its own */
            continue;
        }
        if (unsafe_code_point(cp))
            for (size_t k = 0; k < n; k++)
                text[i + k] = '?';
        i += n;
    }
    return i;
}

/* The tag: "files[12] uid 1000". The name is cleaned too: it is a file
 * name, which may hold anything but '/'. */
static void make_tag(struct process *p, char *name, size_t name_size, char *tag,
                     size_t tag_size)
{
    strlcpy(name, p->name, name_size);
    size_t n = program_log_clean(name, strlen(name));
    name[n] = '\0';
    struct cred cred = process_cred(p);
    if (cred.agent != 0)                /* K889: an agent's line says so */
        ksnprintf(tag, tag_size, "%s[%ld] uid %u agent %u", name, (long)p->pid, cred.uid,
                  cred.agent);
    else
        ksnprintf(tag, tag_size, "%s[%ld] uid %u", name, (long)p->pid, cred.uid);
}

static void keep_record(struct process *p, unsigned level, const char *name, const char *text,
                        uint64_t now)
{
    struct cred cred = process_cred(p);
    uint64_t flags = spin_lock_irqsave(&log_lock);
    struct log_record *r = &records[(next_sequence - 1) % LOG_RECORDS_KEPT];
    memset(r, 0, sizeof *r);
    r->sequence = next_sequence++;
    r->time_ms = now;
    r->pid = p->pid;
    r->group = process_group(p);
    r->uid = cred.uid;
    r->level = (uint8_t)level;
    strlcpy(r->name, name, sizeof r->name);
    strlcpy(r->text, text, sizeof r->text);
    spin_unlock_irqrestore(&log_lock, flags);
}

/* "N lines dropped", into the log and the records. */
static void report_dropped(struct process *p, uint32_t dropped, const char *when)
{
    char name[PROGRAM_NAME_MAX], tag[PROGRAM_NAME_MAX + 64], text[96];
    make_tag(p, name, sizeof name, tag, sizeof tag);
    ksnprintf(text, sizeof text, "%u line%s dropped (more than %u at once)%s", dropped,
              dropped == 1 ? "" : "s", LOG_BURST, when);
    klog_from(KLOG_WARN, tag, "%s", text);
    keep_record(p, LOG_WARNING, name, text, timer_uptime_ms());
}

static int64_t write_op(uint64_t level, uint64_t user_text, uint64_t length)
{
    static const enum klog_level levels[] = {
        [LOG_INFO] = KLOG_INFO, [LOG_WARNING] = KLOG_WARN, [LOG_PROBLEM] = KLOG_FAIL,
    };
    if (level >= sizeof levels / sizeof levels[0] || length == 0)
        return -EINVAL;
    size_t n = length > LOG_LINE_MAX ? LOG_LINE_MAX : (size_t)length;
    char text[LOG_LINE_MAX + 1];
    long got = copy_text_from_user(text, (const char *)user_text, n);
    if (got < 0)
        return -EFAULT;
    n = program_log_clean(text, (size_t)got);
    text[n] = '\0';
    if (n == 0)
        return -EINVAL;                 /* "\0...": nothing to say */

    struct process *p = process_current();
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&log_lock);
    bool ok = program_log_take(&p->log_bucket, now);
    uint32_t dropped = 0;
    if (ok) {
        dropped = p->log_bucket.dropped;
        p->log_bucket.dropped = 0;
    }
    spin_unlock_irqrestore(&log_lock, flags);
    if (!ok)
        return -EAGAIN;

    if (dropped > 0)
        report_dropped(p, dropped, "");
    char name[PROGRAM_NAME_MAX], tag[PROGRAM_NAME_MAX + 64];
    make_tag(p, name, sizeof name, tag, sizeof tag);
    /* The tag is the record's source as it is (K444): a name the "Name: "
     * rule can't read (a '(' or a '+' in it, longer than a source) would
     * otherwise leave the line with none, and the program's own text
     * could start like a source. */
    klog_from(levels[level], tag, "%s", text);
    keep_record(p, (unsigned)level, name, text, now);
    return (int64_t)n;
}

static int64_t read_op(uint64_t user_cursor, uint64_t user_out, uint64_t max)
{
    struct cred cred = process_cred(process_current());
    if (!cred_is_root(&cred))
        return -EPERM;
    uint64_t cursor;
    if (copy_from_user(&cursor, (const void *)user_cursor, sizeof cursor) < 0)
        return -EFAULT;
    if (max > LOG_RECORDS_KEPT)
        max = LOG_RECORDS_KEPT;
    struct log_record *out = (struct log_record *)user_out;
    uint64_t given = 0;
    while (given < max) {
        struct log_record r;
        uint64_t flags = spin_lock_irqsave(&log_lock);
        uint64_t oldest = next_sequence > LOG_RECORDS_KEPT ? next_sequence - LOG_RECORDS_KEPT : 1;
        if (cursor < oldest)
            cursor = oldest;
        bool have = cursor < next_sequence;
        if (have)
            r = records[(cursor - 1) % LOG_RECORDS_KEPT];
        spin_unlock_irqrestore(&log_lock, flags);
        if (!have)
            break;
        if (copy_to_user(&out[given], &r, sizeof r) < 0)
            return -EFAULT;
        cursor = r.sequence + 1;
        given++;
    }
    if (copy_to_user((void *)user_cursor, &cursor, sizeof cursor) < 0)
        return -EFAULT;
    return (int64_t)given;
}

static int64_t previous_path_op(uint64_t user_out, uint64_t size)
{
    struct cred cred = process_cred(process_current());
    if (cred.agent != 0)
        return -EACCES;
    if (!cred_is_root(&cred))
        return -EPERM;
    char path[LOG_PATH_MAX];
    if (!logkeep_previous_path(path, sizeof path))
        return -ENOENT;
    size_t need = strlen(path) + 1;
    if (size < need)
        return -ERANGE;
    return copy_to_user((void *)user_out, path, need) < 0 ? -EFAULT : 0;
}

int64_t sys_log(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)d;
    switch (op) {
    case LOG_WRITE: return write_op(a, b, c);
    case LOG_READ:  return read_op(a, b, c);
    case LOG_PREVIOUS_PATH:
        return c != 0 ? -EINVAL : previous_path_op(a, b);
    default:        return -EINVAL;
    }
}

void program_log_process_ended(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&log_lock);
    uint32_t dropped = p->log_bucket.dropped;
    p->log_bucket.dropped = 0;
    spin_unlock_irqrestore(&log_lock, flags);
    if (dropped > 0)
        report_dropped(p, dropped, " before it ended");
}
