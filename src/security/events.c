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
 * so a program can't pass for the kernel.
 *
 * REPORTS ARE KEPT APART (G8, PLAN.md G8 item 3). Before, any program
 * could file 10 reports a second into the same ring and the same file:
 * real events were pushed out of memory and the 256 KiB file rotated
 * away in about five minutes, the one old copy with it. Now:
 *   - reports have their own ring (REPORT_RING) and their own file,
 *     reports.log, rotated on its own: they can't push a real event out
 *     of either. SECURITY_EVENTS still shows both, in seq order;
 *   - each ACCOUNT has a budget (SECURITY_REPORT_BURST at once, then one
 *     per SECURITY_REPORT_REFILL_MS), besides the old limit over all of
 *     them: one account flooding uses up its own budget only, and its
 *     next accepted report says how many were refused;
 *   - every log of the store keeps SECURITY_LOG_KEEP old copies, not one
 *     (abi/security.h, APPEND).
 * An agent's action records have a ring and a file of their own too
 * (security/agents.c): security_logs_pending hands the writers (the
 * service, the kernel's fallback) the next lines of whichever log has
 * some.
 */
#include "security/security.h"
#include "security/agents.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "lib/time.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/sha256.h"
#include "lib/safe_name.h"
#include "proc/accounts.h"

#define EVENT_RING   128
#define REPORT_RING  64
#define REPORT_ACCOUNTS 64          /* accounts with a report budget at once */

/*
 * A ring of events, indexed by how many were ever made: ring[n % size]
 * is the n-th. `written` counts those the log file has (all before it).
 * The real events and the programs' reports have a ring each (G8: a
 * flood of reports must not push real events out), and share one seq
 * counter, so SECURITY_EVENTS still shows them in the order they came.
 */
struct event_ring {
    struct security_event *e;
    uint32_t size;
    uint64_t made, written;
};

static struct spinlock events_lock = SPINLOCK_INIT("security events");
static struct security_event event_slots[EVENT_RING], report_slots[REPORT_RING];
static struct event_ring events = { event_slots, EVENT_RING, 0, 0 };
static struct event_ring reports = { report_slots, REPORT_RING, 0, 0 };
static uint64_t next_seq = 1;           /* the seq the next event gets       */
/* SECURITY_REPORT: all accounts together at most
 * SECURITY_REPORTS_PER_SECOND in the current second; and each account a
 * bucket of SECURITY_REPORT_BURST, one back per SECURITY_REPORT_REFILL_MS
 * (so one account at its limit can't use up everyone's second). */
static uint64_t report_second;
static uint32_t report_count;
struct report_budget {
    uint32_t uid;
    bool     used;
    uint32_t tokens;
    uint64_t refilled_ms;           /* uptime the bucket was last topped up */
    uint32_t refused;               /* since its last accepted report       */
};
static struct report_budget budgets[REPORT_ACCOUNTS];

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
    case SECURITY_EVENT_AGENT:            return "agent";
    case SECURITY_EVENT_ROOT_DIALOG:      return "root dialog";
    case SECURITY_EVENT_RUN_AS:           return "run as";
    case SECURITY_EVENT_MICROPHONE:       return "microphone";
    case SECURITY_EVENT_CAMERA:           return "camera";
    case SECURITY_EVENT_ADMIN:            return "admin";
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
    /* Where an agent acted (K889): the thread making the event is its
     * program's (a refusal, a report). Work done FOR an agent by someone
     * else - root granting, the person answering - says 0: they acted. */
    e.agent = agent_current();
    if (subject != NULL)
        strlcpy(e.subject, subject, sizeof e.subject);
    strlcpy(e.detail, detail, sizeof e.detail);
    /* Names and paths come from people and programs: a newline in a file
     * name would write a second, made-up line into the log (audit 2), and
     * a C1 control (UTF-8 C2 80-9F, or a raw 0x80-0x9F that an 8-bit
     * terminal reads as one) would be a terminal command on whatever
     * shows the serial log or security.log (review r3, finding 11). The
     * rule is lib/safe_name.h's, in place: each such byte becomes '?'.
     * (strlcpy may have cut a UTF-8 sequence at the end: it becomes '?'.) */
    safe_text_in_place(e.subject);
    safe_text_in_place(e.detail);
    struct event_ring *r = kind == SECURITY_EVENT_REPORTED ? &reports : &events;
    uint64_t flags = spin_lock_irqsave(&events_lock);
    e.seq = next_seq++;
    r->e[r->made % r->size] = e;
    r->made++;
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

/* One piece of a command line, in parts of SECURITY_LOG_PART bytes:
 * "TAG LABEL (part P of Q): ...". The longest tag and label (about 55
 * bytes) and a part fit an event's 92-byte detail. At most *budget parts
 * are written (each one used is taken off it); false if the piece didn't
 * fit whole. A NULL budget: no limit (the rule - a kernel or dialog text
 * of known, short length). */
static bool log_piece(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                      const char *tag, const char *label, const char *text, size_t *budget)
{
    size_t length = strlen(text);
    size_t parts = length == 0 ? 1 : (length + SECURITY_LOG_PART - 1) / SECURITY_LOG_PART;
    for (size_t part = 0; part < parts; part++) {
        if (budget != NULL) {
            if (*budget == 0)
                return false;
            (*budget)--;
        }
        char tail[24] = "";
        if (parts > 1)
            ksnprintf(tail, sizeof tail, " (part %u of %u)", (unsigned)part + 1,
                      (unsigned)parts);
        security_event(kind, uid, pid, subject, "%.24s %s%s: %.40s", tag, label, tail,
                       text + part * SECURITY_LOG_PART);
    }
    return true;
}

/*
 * SECRETS ON A COMMAND LINE (review r3, finding 1). A few commands take a
 * secret as an argument - `wifi connect NAME PASSWORD`, and lines that
 * are refused but still carry one (`users create NAME PASSWORD`, `passwd
 * PASSWORD` typed by mistake). Run as root (the console's sudo, kosh's
 * sudo through PROCESS_SPAWN_AS, the root dialog), every argument used to
 * go into the log - the ring, the kernel log, the serial port and
 * security.log on disk. Such an argument is logged as SECURITY_SECRET_TEXT
 * instead, and the line's SHA-256 is taken over that text too: a hash of
 * a password and the rest of a known line could be tried against guesses.
 */
static const char *program_base(const char *program)
{
    const char *slash = strrchr(program, '/');
    return slash != NULL ? slash + 1 : program;
}

bool security_argument_is_secret(const char *program, const char *const *args, size_t count,
                                 size_t index)
{
    if (program == NULL || args == NULL || index >= count)
        return false;
    const char *base = program_base(program);
    /* The console's `run PROGRAM ...` and `sudo COMMAND ...` run the rest
     * as a command line of its own: judged as that line. */
    while ((strcmp(base, "run") == 0 || strcmp(base, "sudo") == 0) && count > 0) {
        if (index == 0)
            return false;               /* the program run: a name */
        base = program_base(args[0] != NULL ? args[0] : "");
        args++;
        count--;
        index--;
    }
    const char *first = args[0] != NULL ? args[0] : "";
    if (strcmp(base, "users") == 0)     /* users create NAME [PASSWORD...] */
        return strcmp(first, "create") == 0 && index >= 2;
    if (strcmp(base, "passwd") == 0 || strcmp(base, "su") == 0) {
        /* passwd [NAME], su [NAME]: an account's name is kept; anything
         * else there may be the password typed in the wrong place. */
        struct account_entry a;
        return !(index == 0 && args[0] != NULL && account_by_name(args[0], &a));
    }
    if (strcmp(base, "wifi") == 0 && strcmp(first, "connect") == 0) {
        /* wifi connect NAME [PASSWORD] [--once] (user/programs/wifi.c):
         * the second word that isn't --once is the password. */
        if (index == 0 || (args[index] != NULL && strcmp(args[index], "--once") == 0))
            return false;
        for (size_t i = 1; i < index; i++)
            if (args[i] == NULL || strcmp(args[i], "--once") != 0)
                return true;            /* the name came before it */
        return false;
    }
    return false;
}

/* What the log holds for argument `i`. */
static const char *shown_argument(const char *program, const char *const *args, size_t count,
                                  size_t i)
{
    if (security_argument_is_secret(program, args, count, i))
        return SECURITY_SECRET_TEXT;
    return args[i] != NULL ? args[i] : "";
}

void security_command_hash(const char *program, const char *const *args, size_t count,
                           uint8_t out[SHA256_SIZE], size_t *bytes)
{
    struct sha256 h;
    sha256_init(&h);
    size_t total = strlen(program) + 1;
    sha256_update(&h, program, total);              /* with its '\0' */
    for (size_t i = 0; i < count; i++) {
        const char *a = shown_argument(program, args, count, i);
        size_t n = strlen(a) + 1;
        sha256_update(&h, a, n);
        total += n;
    }
    sha256_final(&h, out);
    *bytes = total;
}

void security_log_command(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                          const char *header, const char *tag, const char *rule,
                          const char *program, const char *const *args, size_t count)
{
    security_event(kind, uid, pid, subject, "%s", header);
    if (rule != NULL)
        log_piece(kind, uid, pid, subject, tag, "rule", rule, NULL);
    /* The command line: its first SECURITY_LOG_COMMAND_PARTS parts (about
     * 400 bytes), so one long refusal can't flood the ring; past that,
     * its whole length and its SHA-256 (security_command_hash), so the
     * record stays honest about what was cut and still names the line. */
    size_t budget = SECURITY_LOG_COMMAND_PARTS;
    bool whole = log_piece(kind, uid, pid, subject, tag, "program", program, &budget);
    for (size_t i = 0; whole && i < count; i++) {
        char label[24];
        ksnprintf(label, sizeof label, "argument %u", (unsigned)i + 1);
        whole = log_piece(kind, uid, pid, subject, tag, label,
                          shown_argument(program, args, count, i), &budget);
    }
    if (whole)
        return;
    uint8_t digest[SHA256_SIZE];
    size_t bytes;
    security_command_hash(program, args, count, digest, &bytes);
    char hex[SHA256_SIZE * 2 + 1];
    for (size_t i = 0; i < SHA256_SIZE; i++)
        ksnprintf(hex + i * 2, 3, "%02x", digest[i]);
    security_event(kind, uid, pid, subject, "%.24s cut here: the line is %lu bytes, %u "
                   "argument(s)", tag, (unsigned long)bytes, (unsigned)count);
    security_event(kind, uid, pid, subject, "%.24s sha256 %s", tag, hex);
}

uint64_t security_events_last(void)
{
    uint64_t flags = spin_lock_irqsave(&events_lock);
    uint64_t last = next_seq - 1;
    spin_unlock_irqrestore(&events_lock, flags);
    return last;
}

/* Lock held: the index of the oldest event still in `r`. */
static uint64_t oldest_locked(const struct event_ring *r)
{
    return r->made > r->size ? r->made - r->size : 0;
}

/* Lock held: the index of the first event in `r` with seq > after. */
static uint64_t first_after_locked(const struct event_ring *r, uint64_t after)
{
    uint64_t i = oldest_locked(r);
    while (i < r->made && r->e[i % r->size].seq <= after)
        i++;
    return i;
}

size_t security_events_copy(struct security_event *out, size_t max, uint64_t after)
{
    size_t n = 0;
    if (after == UINT64_MAX)
        return 0;
    uint64_t flags = spin_lock_irqsave(&events_lock);
    /* The two rings merged by seq (each is in seq order already). */
    uint64_t i = first_after_locked(&events, after), j = first_after_locked(&reports, after);
    while (n < max && (i < events.made || j < reports.made)) {
        bool take_event = j >= reports.made ||
                          (i < events.made &&
                           events.e[i % events.size].seq < reports.e[j % reports.size].seq);
        out[n++] = take_event ? events.e[i++ % events.size] : reports.e[j++ % reports.size];
    }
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
    char agent[24] = "";
    if (e->agent != 0)
        ksnprintf(agent, sizeof agent, " agent=%u", e->agent);   /* K889 */
    size_t n = ksnprintf(out, size, "%s %s uid=%u pid=%ld%s %s%s%s\n", when, kind_name(e->kind),
                         e->uid, e->pid, agent, e->subject, e->subject[0] ? ": " : "",
                         e->detail);
    return n;
}

/* The lines of `r` not yet in its file (whole lines, at most `size`
 * bytes); *last_out = the seq of the last one in it. */
/* The "lost" line at the start of `out` (`size` > 1); its length. Held
 * to what was written (audit 8, K989): ksnprintf answers the length it
 * wanted, which passes the 80 bytes the caller checks for. */
static size_t lost_notice(char *out, size_t size, uint64_t lost, const char *what)
{
    size_t want = (size_t)ksnprintf(out, size, "(%lu %s were lost before they could be "
                                    "written: the ring was full)\n", (unsigned long)lost, what);
    size_t used = want < size ? want : size - 1;
    out[used - 1] = '\n';
    return used;
}

size_t security_events_test_lost_notice(char *out, size_t size, uint64_t lost, const char *what)
{
    return lost_notice(out, size, lost, what);
}

static size_t pending_text(struct event_ring *r, const char *what, char *out, size_t size,
                           uint64_t *last_out)
{
    size_t used = 0;
    char line[320];
    uint64_t flags = spin_lock_irqsave(&events_lock);
    uint64_t i = r->written;
    uint64_t last = i > 0 && i - 1 >= oldest_locked(r) ? r->e[(i - 1) % r->size].seq : 0;
    if (i < oldest_locked(r)) {
        uint64_t lost = oldest_locked(r) - i;
        i = oldest_locked(r);
        if (size > 80) {
            used = lost_notice(out, size, lost, what);
            /* (written up to just before the oldest kept one) */
            last = r->e[i % r->size].seq - 1;
        }
    }
    for (; i < r->made; i++) {
        size_t n = format_line(&r->e[i % r->size], line, sizeof line);
        if (n >= sizeof line)
            n = sizeof line - 1;
        if (used + n > size)
            break;
        memcpy(out + used, line, n);
        used += n;
        last = r->e[i % r->size].seq;
    }
    spin_unlock_irqrestore(&events_lock, flags);
    *last_out = last;
    return used;
}

/* Everything in `r` up to seq `last` is in the file. */
static void ring_written(struct event_ring *r, uint64_t last)
{
    uint64_t flags = spin_lock_irqsave(&events_lock);
    if (last < next_seq) {
        uint64_t i = r->written < oldest_locked(r) ? oldest_locked(r) : r->written;
        while (i < r->made && r->e[i % r->size].seq <= last)
            i++;
        if (i > r->written)
            r->written = i;
    }
    spin_unlock_irqrestore(&events_lock, flags);
}

size_t security_events_pending_text(char *out, size_t size, uint64_t *last_out)
{
    return pending_text(&events, "event(s)", out, size, last_out);
}

void security_events_written(uint64_t last)
{
    ring_written(&events, last);
}

size_t security_logs_pending(char *out, size_t size, struct security_log_batch *b)
{
    memset(b, 0, sizeof *b);
    size_t n = pending_text(&events, "event(s)", out, size, &b->last);
    if (n > 0) {
        b->source = SECURITY_LOG_EVENTS;
        strlcpy(b->name, SECURITY_LOG_FILE, sizeof b->name);
        return n;
    }
    n = pending_text(&reports, "report(s)", out, size, &b->last);
    if (n > 0) {
        b->source = SECURITY_LOG_REPORTS;
        strlcpy(b->name, SECURITY_REPORTS_FILE, sizeof b->name);
        return n;
    }
    n = agents_records_pending(out, size, b->name, sizeof b->name, &b->agent, &b->last);
    if (n > 0)
        b->source = SECURITY_LOG_AGENT;
    return n;
}

void security_logs_written(const struct security_log_batch *b)
{
    if (b->source == SECURITY_LOG_EVENTS)
        ring_written(&events, b->last);
    else if (b->source == SECURITY_LOG_REPORTS)
        ring_written(&reports, b->last);
    else if (b->source == SECURITY_LOG_AGENT)
        agents_records_written(b->agent, b->last);
}

/* Lock held: account `uid`'s budget, topped up for the time passed; NULL
 * when every entry is busy with an account that used its budget lately
 * (REPORT_ACCOUNTS of them: then the report waits like any over budget). */
static struct report_budget *budget_locked(uint32_t uid, uint64_t now)
{
    struct report_budget *b = NULL, *idle = NULL;
    for (size_t i = 0; i < REPORT_ACCOUNTS && b == NULL; i++) {
        struct report_budget *x = &budgets[i];
        if (x->used && x->uid == uid)
            b = x;
        else if (!x->used && idle == NULL)
            idle = x;
    }
    if (b == NULL) {
        /* A new account: a free entry, or one whose bucket is full again
         * (nothing to remember about it). */
        for (size_t i = 0; i < REPORT_ACCOUNTS && idle == NULL; i++) {
            struct report_budget *x = &budgets[i];
            uint64_t back = (now - x->refilled_ms) / SECURITY_REPORT_REFILL_MS;
            if (x->tokens + back >= SECURITY_REPORT_BURST && x->refused == 0)
                idle = x;
        }
        if (idle == NULL)
            return NULL;
        b = idle;
        b->used = true;
        b->uid = uid;
        b->tokens = SECURITY_REPORT_BURST;
        b->refilled_ms = now;
        b->refused = 0;
        return b;
    }
    uint64_t back = (now - b->refilled_ms) / SECURITY_REPORT_REFILL_MS;
    if (back > 0 && b->tokens + back >= SECURITY_REPORT_BURST) {
        /* Full: the clock starts again now. (G8c: it moved on by whole
         * periods only, so after a long pause the part of a period left
         * over gave a full bucket one token more within the next
         * period - a burst of BURST + 1. Found by agents_test's second
         * repeat.) */
        b->tokens = SECURITY_REPORT_BURST;
        b->refilled_ms = now;
    } else if (back > 0) {
        b->tokens += (uint32_t)back;
        b->refilled_ms += back * SECURITY_REPORT_REFILL_MS;
    }
    return b;
}

int security_events_report(uint32_t uid, int64_t pid, const char *program, const char *text)
{
    uint64_t now = timer_uptime_ms();
    uint64_t second = now / 1000;
    uint32_t refused_before = 0;
    uint64_t flags = spin_lock_irqsave(&events_lock);
    if (second != report_second) {
        report_second = second;
        report_count = 0;
    }
    struct report_budget *b = budget_locked(uid, now);
    bool allowed = report_count < SECURITY_REPORTS_PER_SECOND && b != NULL && b->tokens > 0;
    if (allowed) {
        report_count++;
        b->tokens--;
        refused_before = b->refused;
        b->refused = 0;
    } else if (b != NULL && b->refused < UINT32_MAX) {
        b->refused++;
    }
    spin_unlock_irqrestore(&events_lock, flags);
    if (!allowed)
        return -EAGAIN;
    /* Control characters would let a report fake extra lines in the
     * file: they become '?'. */
    char clean[SECURITY_REPORT_MAX + 48];
    size_t i = 0;
    for (; text[i] != '\0' && i + 1 < SECURITY_REPORT_MAX; i++)
        clean[i] = (unsigned char)text[i] < 0x20 || text[i] == 0x7f ? '?' : text[i];
    clean[i] = '\0';
    if (refused_before > 0)
        ksnprintf(clean + i, sizeof clean - i, " (%u refused before: over budget)",
                  refused_before);
    add(SECURITY_EVENT_REPORTED, uid, pid, program, clean);
    return 0;
}
