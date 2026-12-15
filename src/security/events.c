/*
 * events.c - the security log. See security.h.
 *
 * WHERE AN EVENT GOES
 *   1. a ring of EVENT_RING entries in kernel memory - what root reads
 *      with SECURITY_EVENTS (`security log`), even with no disk at all;
 *   2. the kernel log (`log`), as a warning when it is a refusal;
 *   3. Kovalen/System/security.log on the system disk, appended by the
 *      security service (service.c asks for the lines not yet written).
 * The ring is bounded: when it is full the oldest event goes. If the
 * service could not keep up (or is not running), the lines it never got
 * are counted, and the next line written says how many were lost - a gap
 * in the log is visible, never silent.
 *
 * WHY APPEND-ONLY
 * Nobody - root included - can change or delete what is in the log: the
 * file is in the security store (store.c refuses every change but the
 * service's), and the service only ever appends. (Today the VFS does not
 * yet ask store.c, PLAN.md debt K50: until it does, root's programs can
 * still change the file, and only file permissions keep others out.)
 * Programs may ADD a line
 * (SECURITY_REPORT), but the kernel writes who they are in front of it,
 * and limits how many per second, so a program can neither pass for the
 * kernel nor flood real events out of the ring.
 */
#include "security/security.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "lib/time.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"

#define EVENT_RING  128

static struct spinlock events_lock = SPINLOCK_INIT("security events");
static struct security_event ring[EVENT_RING];
static uint64_t next_seq = 1;           /* the seq the next event gets       */
static uint64_t written_seq;            /* the service wrote up to here      */
/* SECURITY_REPORT rate limit: reports in the current second. */
static uint64_t report_second;
static uint32_t report_count;

static const char *kind_name(uint32_t kind)
{
    switch (kind) {
    case SECURITY_EVENT_LOGIN_OK:         return "login";
    case SECURITY_EVENT_LOGIN_FAILED:     return "login-failed";
    case SECURITY_EVENT_LOGIN_DELAYED:    return "login-delayed";
    case SECURITY_EVENT_PASSWORD_CHANGED: return "password";
    case SECURITY_EVENT_EXEC_REFUSED:     return "exec-refused";
    case SECURITY_EVENT_POLICY_CHANGED:   return "policy";
    case SECURITY_EVENT_STORE_REFUSED:    return "store-refused";
    case SECURITY_EVENT_SERVICE:          return "service";
    case SECURITY_EVENT_RECOVERY:         return "recovery";
    case SECURITY_EVENT_REPORTED:         return "reported";
    case SECURITY_EVENT_ACCOUNT:          return "account";
    case SECURITY_EVENT_NETWORK_REFUSED:  return "network refused";
    case SECURITY_EVENT_NETWORK_BLOCKED:  return "network blocked";
    case SECURITY_EVENT_NETWORK_CAPPED:   return "network cap";
    case SECURITY_EVENT_FIREWALL:         return "firewall";
    case SECURITY_EVENT_FIREWALL_REFUSED: return "firewall refused";
    default:                              return "event";
    }
}

/* Refusals and failures are warnings in the kernel log; the rest info. */
static bool is_problem(uint32_t kind)
{
    return kind == SECURITY_EVENT_LOGIN_FAILED || kind == SECURITY_EVENT_EXEC_REFUSED ||
           kind == SECURITY_EVENT_STORE_REFUSED || kind == SECURITY_EVENT_RECOVERY ||
           kind == SECURITY_EVENT_LOGIN_DELAYED || kind == SECURITY_EVENT_NETWORK_BLOCKED ||
           kind == SECURITY_EVENT_FIREWALL_REFUSED;
}

static void add(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                const char *detail)
{
    struct security_event e;
    memset(&e, 0, sizeof e);
    int64_t now;
    e.time = time_now(&now) ? now : 0;
    e.kind = kind;
    e.uid = uid;
    e.pid = pid;
    if (subject != NULL)
        strlcpy(e.subject, subject, sizeof e.subject);
    strlcpy(e.detail, detail, sizeof e.detail);
    /* Names and paths come from people and programs: a newline in a file
     * name would write a second, made-up line into the log (audit 2). */
    for (char *c = e.subject; *c != '\0'; c++)
        if ((unsigned char)*c < 0x20 || (unsigned char)*c == 0x7F)
            *c = '?';
    for (char *c = e.detail; *c != '\0'; c++)
        if ((unsigned char)*c < 0x20 || (unsigned char)*c == 0x7F)
            *c = '?';
    uint64_t flags = spin_lock_irqsave(&events_lock);
    e.seq = next_seq++;
    ring[e.seq % EVENT_RING] = e;
    spin_unlock_irqrestore(&events_lock, flags);

    if (is_problem(kind))
        klog_warn("Security: %s: %s%s%s", kind_name(kind), e.subject, e.subject[0] ? ": " : "",
                  e.detail);
    else
        klog_info("Security: %s: %s%s%s", kind_name(kind), e.subject, e.subject[0] ? ": " : "",
                  e.detail);
    security_service_kick();
}

void security_event(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                    const char *format, ...)
{
    char detail[sizeof ((struct security_event *)0)->detail];
    va_list args;
    va_start(args, format);
    kvsnprintf(detail, sizeof detail, format, args);
    va_end(args);
    add(kind, uid, pid, subject, detail);
}

uint64_t security_events_last(void)
{
    uint64_t flags = spin_lock_irqsave(&events_lock);
    uint64_t last = next_seq - 1;
    spin_unlock_irqrestore(&events_lock, flags);
    return last;
}

/* Lock held: the oldest seq still in the ring. */
static uint64_t oldest_locked(void)
{
    return next_seq > EVENT_RING ? next_seq - EVENT_RING : 1;
}

size_t security_events_copy(struct security_event *out, size_t max, uint64_t after)
{
    size_t n = 0;
    if (after == UINT64_MAX)
        return 0;                       /* (after + 1 would wrap to the oldest) */
    uint64_t flags = spin_lock_irqsave(&events_lock);
    uint64_t seq = after + 1;
    if (seq < oldest_locked())
        seq = oldest_locked();
    for (; seq < next_seq && n < max; seq++)
        out[n++] = ring[seq % EVENT_RING];
    spin_unlock_irqrestore(&events_lock, flags);
    return n;
}

/* One event as a line of the log file:
 *   2026-12-05 10:41:07 exec-refused uid=1000 pid=12 alice: /tmp/x (...) */
static size_t format_line(const struct security_event *e, char *out, size_t size)
{
    char when[TIME_STRING_SIZE] = "(clock unknown)";
    if (e->time != 0) {
        struct date_time dt;
        time_from_unix(e->time, &dt);
        time_format(&dt, when);
    }
    size_t n = ksnprintf(out, size, "%s %s uid=%u pid=%ld %s%s%s\n", when, kind_name(e->kind),
                         e->uid, e->pid, e->subject, e->subject[0] ? ": " : "", e->detail);
    return n;
}

size_t security_events_pending_text(char *out, size_t size, uint64_t *last_out)
{
    size_t used = 0;
    char line[320];
    uint64_t flags = spin_lock_irqsave(&events_lock);
    uint64_t seq = written_seq + 1;
    uint64_t lost = 0;
    if (seq < oldest_locked()) {
        lost = oldest_locked() - seq;
        seq = oldest_locked();
    }
    uint64_t last = written_seq;
    if (lost > 0 && size > 80) {
        used += (size_t)ksnprintf(out, size, "(%lu event(s) were lost before they could be "
                                  "written: the ring was full)\n", lost);
        last = seq - 1;
    }
    for (; seq < next_seq; seq++) {
        size_t n = format_line(&ring[seq % EVENT_RING], line, sizeof line);
        if (n >= sizeof line)
            n = sizeof line - 1;
        if (used + n > size)
            break;
        memcpy(out + used, line, n);
        used += n;
        last = seq;
    }
    spin_unlock_irqrestore(&events_lock, flags);
    *last_out = last;
    return used;
}

void security_events_written(uint64_t last)
{
    uint64_t flags = spin_lock_irqsave(&events_lock);
    if (last > written_seq && last < next_seq)
        written_seq = last;
    spin_unlock_irqrestore(&events_lock, flags);
}

int security_events_report(uint32_t uid, int64_t pid, const char *program, const char *text)
{
    uint64_t second = timer_uptime_ms() / 1000;
    uint64_t flags = spin_lock_irqsave(&events_lock);
    if (second != report_second) {
        report_second = second;
        report_count = 0;
    }
    bool allowed = report_count < SECURITY_REPORTS_PER_SECOND;
    if (allowed)
        report_count++;
    spin_unlock_irqrestore(&events_lock, flags);
    if (!allowed)
        return -EAGAIN;
    /* Control characters would let a report fake extra lines in the
     * file: they become '?'. */
    char clean[SECURITY_REPORT_MAX];
    size_t i = 0;
    for (; text[i] != '\0' && i + 1 < sizeof clean; i++)
        clean[i] = (unsigned char)text[i] < 0x20 || text[i] == 0x7f ? '?' : text[i];
    clean[i] = '\0';
    add(SECURITY_EVENT_REPORTED, uid, pid, program, clean);
    return 0;
}
