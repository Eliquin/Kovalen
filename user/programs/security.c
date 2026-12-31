/*
 * security - execution control and the security log, for people.
 *
 *   security                          what is trusted, and the service
 *   security allow PATH [--removable] root: programs may run from PATH
 *                                     (a folder or one program); a USB
 *                                     stick needs --removable
 *   security disallow PATH            root: not any more
 *   security check PATH               would a program there run?
 *   security log [COUNT]              root: the newest security events
 *   security report TEXT...           add a line to the security log
 *   security verify [--report]        root: check the store's logs' chains
 *                                     (lib/log_chain.h): the first broken
 *                                     link of each, cut lines, restarts,
 *                                     and the kernel's record of this
 *                                     start (K439);
 *                                     --report: versioned key=value lines
 *
 * Programs run only from /bin (the boot image) and the places root
 * allowed; the kernel refuses everything else (src/security/policy.c).
 * Run it as root with `sudo security allow /disk/tools`.
 */
#include "kovalen.h"
#include "security.h"
#include "lib/time.h"
#include "lib/log_chain.h"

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

static int show_status(void)
{
    struct security_status s;
    int err = security_status(&s);
    if (err < 0) {
        printf("security: %s\n", error_name(err));
        return 1;
    }
    if (s.flags & SECURITY_STATUS_SERVICE_RUNNING)
        printf("Security service: running (process %ld, protected)", (long)s.service_pid);
    else if (s.flags & SECURITY_STATUS_SERVICE_FAILED)
        printf("Security service: NOT RUNNING - the kernel does its work");
    else
        printf("Security service: not running yet");
    printf(s.service_restarts ? ", restarted %u time(s)\n" : "\n", s.service_restarts);
    printf("Security store:   %s\n", (s.flags & SECURITY_STATUS_STORE) ? s.store
                                     : "none (no system disk: kept in memory)");
    if (s.flags & SECURITY_STATUS_DEFAULT_ROOT)
        printf("root still has the built-in password: change it with 'passwd'\n");
    if (s.flags & SECURITY_STATUS_EXEC_OPEN) {
        printf("Execution control: OFF for this boot (execpolicy=off)\n");
        return 0;
    }
    printf("Programs may run from:\n  /bin              (the boot image, always)\n");
    struct security_place places[SECURITY_PLACES_MAX];
    long n = security_places(places, SECURITY_PLACES_MAX);
    for (long i = 0; i < n && i < SECURITY_PLACES_MAX; i++)
    {
        char volume[24] = "";
        if (places[i].volume != 0)      /* the volume's serial, as Windows shows it */
            snprintf(volume, sizeof volume, ", volume %04X-%04X", places[i].volume >> 16,
                     places[i].volume & 0xFFFF);
        printf("  %-17s (on %s%s%s)\n", places[i].path,
               places[i].device[0] ? places[i].device : "memory", volume,
               (places[i].flags & SECURITY_ALLOW_REMOVABLE) ? ", a removable disk" : "");
    }
    printf("Refused since boot: %u program start(s). 'security log' (root) shows them.\n",
           s.exec_refused);
    return 0;
}

static int show_log(long count)
{
    static struct security_event events[128];
    struct security_status s;
    if (security_status(&s) < 0)
        return 1;
    uint64_t after = s.last_event > (uint64_t)count ? s.last_event - (uint64_t)count : 0;
    long n = security_events(events, 128, after);
    if (n == -EPERM) {
        printf("security log: only root may read it ('sudo security log')\n");
        return 1;
    }
    if (n < 0) {
        printf("security log: %s\n", error_name((int)n));
        return 1;
    }
    for (long i = 0; i < n; i++) {
        const struct security_event *e = &events[i];
        char when[TIME_STRING_SIZE] = "(no clock)";
        if (e->time != 0) {
            struct date_time dt;
            time_from_unix(e->time, &dt);
            time_format(&dt, when);
        }
        printf("%s %-13s uid=%u %s%s%s\n", when, kind_name(e->kind), e->uid, e->subject,
               e->subject[0] ? ": " : "", e->detail);
    }
    if (n == 0)
        printf("(no security events since boot)\n");
    if (s.flags & SECURITY_STATUS_STORE)
        printf("Older events: %s/security.log\n", s.store);
    return 0;
}

static void explain(const char *what, int err)
{
    if (err == -EPERM)
        printf("%s: only root may change what may run ('sudo security ...'); a USB "
               "stick needs --removable\n", what);
    else if (err == -EEXIST)
        printf("%s: that place is allowed already\n", what);
    else if (err == -ENOSPC)
        printf("%s: already %d places; disallow one first\n", what, SECURITY_PLACES_MAX);
    else if (err == -EINVAL)
        printf("%s: not a place that can be allowed (not \"/\": that would be everything)\n",
               what);
    else
        printf("%s: %s\n", what, error_name(err));
}

/* ------------------------------------------------------- security verify -- */

/*
 * Every log of the store (security.log, reports.log, agent-UID-NAME.log),
 * each from its oldest copy (NAME.old.4) to NAME itself, line by line
 * through log_chain_verify (G8c). What it finds is said in words, and
 * with --report as one versioned line per log a program can read:
 *
 *   verify v1 log=security.log files=3 lines=812 linked=812 before_chain=0
 *     cut=0 restarts=0 broken=0 started_mid_chain=1 cut_at_end=0
 *     first_broken=- first_restart=- first_cut=- result=intact anchor=match
 *
 * (one line; fields only ever added at the end). result: intact;
 * broken (a link that doesn't check, an unchained line nothing attests,
 * or the files disagree with the kernel's anchor); or restarted (the
 * chain starts again somewhere: a writer could not read the log's end -
 * or someone made it look so, so the lines before can't be vouched
 * for). Exit 1 unless every log is intact. Lines an interrupted write
 * left, attested by the next write, are reported but break nothing.
 *
 * THE KERNEL'S ANCHOR (K439; security/store.c). For each log written in
 * this boot the kernel knows where its chain ended before the boot's
 * first write and after the last one (SECURITY_LOG_ANCHORS). anchor=
 *   match     the newest linked line is the kernel's last one, and the
 *             chain still holds where this boot began (or, for a log
 *             begun in this boot, begins in its oldest copy)
 *   cut       the newest linked line is not the kernel's last: lines cut
 *             off the end, or the links recomputed (result=broken)
 *   dropped   where this boot began is gone: a copy deleted
 *             (result=broken)
 *   changed   before one of this boot's writes, the end was not where
 *             the write before had left it (result=broken; it stays so
 *             until the next start)
 *   missing   the kernel saw it written, but no copy is there
 *             (result=broken)
 *   none      not written in this boot: the chain alone speaks
 *   lost      the kernel could not read the log's end after a write: the
 *             chain alone speaks
 *   busy      it was being written while checked (three times, 50 ms
 *             apart; a write begun and not yet ended counts - the kernel
 *             says so, SECURITY_ANCHOR_BUSY): the chain alone speaks; run
 *             it again
 * What happened before this boot's first write is not covered.
 */
#define VERIFY_LOGS_MAX  128
#define VERIFY_ATTEMPTS  3
#define VERIFY_PAUSE_MS  50             /* between them: a write ends meanwhile */

static char verify_line[LOG_CHAIN_LINE_MAX + 1];
static char verify_chunk[4096];

static struct security_log_anchor anchors[SECURITY_ANCHORS_MAX];
static long anchor_count;               /* < 0: not readable */

/* The link this pass looks for (the anchor's start), and whether it was
 * seen as some line's link. */
static const uint8_t *seek_link;
static bool seek_found;

static long read_anchors(void)
{
    return anchor_count = security_log_anchors(anchors, SECURITY_ANCHORS_MAX);
}

/* The kernel's record of `log`, or NULL. */
static const struct security_log_anchor *anchor_of(const char *log)
{
    for (long i = 0; i < anchor_count; i++)
        if (anchors[i].name[0] != '\0' && strcmp(anchors[i].name, log) == 0)
            return &anchors[i];
    return NULL;
}

static void feed(struct log_chain_verify *v, const char *name, uint64_t number, const char *line,
                 size_t length, bool terminated)
{
    if (seek_link != NULL && !seek_found) {
        uint8_t link[LOG_CHAIN_HASH];
        size_t body;
        if (log_chain_parse(line, length, link, &body) &&
            memcmp(link, seek_link, LOG_CHAIN_HASH) == 0)
            seek_found = true;
    }
    log_chain_verify_line(v, name, number, line, length, terminated);
}

/* One file's lines into v; false (with a message) if it can't be read. */
static bool verify_file(struct log_chain_verify *v, const char *path, const char *name,
                        bool *exists)
{
    int h = file_open(path, FILE_READ);
    *exists = h != -ENOENT;
    if (h == -ENOENT)
        return true;
    if (h < 0) {
        printf("security verify: can't read %s: %s\n", path, error_name(h));
        return false;
    }
    size_t used = 0;
    bool overlong = false;
    uint64_t number = 0;
    long n;
    while ((n = file_read(h, verify_chunk, sizeof verify_chunk)) > 0) {
        for (long i = 0; i < n; i++) {
            char c = verify_chunk[i];
            if (c != '\n') {
                if (used < sizeof verify_line - 1)
                    verify_line[used++] = c;
                else
                    overlong = true;    /* longer than any line of ours */
                continue;
            }
            number++;
            /* An overlong line is fed as itself cut short: no link. */
            feed(v, name, number, verify_line, overlong ? 0 : used, true);
            used = 0;
            overlong = false;
        }
    }
    handle_close(h);
    if (n < 0) {
        printf("security verify: reading %s failed: %s\n", path, error_name((int)n));
        return false;
    }
    if (used > 0 || overlong)
        feed(v, name, ++number, verify_line, overlong ? 0 : used, false);
    return true;
}

static void place_text(const struct log_chain_place *p, uint64_t count, char *out, size_t size)
{
    if (count == 0)
        snprintf(out, size, "-");
    else
        snprintf(out, size, "%s:%lu", p->file, (unsigned long)p->line);
}

/* All of a log's copies through `v`, oldest first; the number of files
 * in *files. False if one could not be read. */
static bool chain_pass(const char *store, const char *log, struct log_chain_verify *v,
                       unsigned *files)
{
    log_chain_verify_begin(v);
    *files = 0;
    for (unsigned copy = SECURITY_LOG_KEEP + 1; copy-- > 0;) {
        char name[FILE_NAME_MAX], path[FILE_PATH_MAX];
        if (copy == 0)
            snprintf(name, sizeof name, "%s", log);
        else if (copy == 1)
            snprintf(name, sizeof name, "%s.old", log);
        else
            snprintf(name, sizeof name, "%s.old.%u", log, copy);
        if ((size_t)snprintf(path, sizeof path, "%s/%s", store, name) >= sizeof path)
            return false;
        bool exists;
        if (!verify_file(v, path, name, &exists))
            return false;
        *files += exists ? 1 : 0;
    }
    log_chain_verify_end(v);
    return true;
}

/* What the files say against the kernel's record `a` (NULL: none). */
static const char *anchor_verdict(const struct security_log_anchor *a,
                                  const struct log_chain_verify *v, unsigned files)
{
    if (a == NULL)
        return "none";
    if (a->flags & SECURITY_ANCHOR_LOST)
        return "lost";
    if (files == 0)
        return "missing";
    if (a->flags & SECURITY_ANCHOR_CHANGED)
        return "changed";
    bool end_known = (a->flags & SECURITY_ANCHOR_END_KNOWN) != 0;
    if (end_known != v->chain.known ||
        (end_known && memcmp(a->end, v->chain.head, LOG_CHAIN_HASH) != 0))
        return "cut";
    /* Not rotated away yet: where this boot began is still here. A start
     * read from the newest old copy (the log itself missing or empty at
     * the boot's first write) is one copy further on: gone one rotation
     * sooner. */
    uint32_t keeps = (a->flags & SECURITY_ANCHOR_START_OLD) ? SECURITY_LOG_KEEP - 1
                                                             : SECURITY_LOG_KEEP;
    if (a->rotations <= keeps) {
        if ((a->flags & SECURITY_ANCHOR_START_KNOWN) ? !seek_found : v->started_mid_chain)
            return "dropped";
    }
    return "match";
}

/* One log, all its copies. 1 if broken, 0 if not, -1 if unreadable. */
static int verify_log(const char *store, const char *log, bool report)
{
    struct log_chain_verify v;
    unsigned files = 0;
    const char *anchor = "none";
    for (unsigned attempt = 1;; attempt++) {
        struct security_log_anchor a;
        memset(&a, 0, sizeof a);
        const struct security_log_anchor *found = anchor_of(log);
        if (found != NULL)
            a = *found;
        seek_link = found != NULL && (a.flags & SECURITY_ANCHOR_START_KNOWN) ? a.start : NULL;
        seek_found = false;
        if (!chain_pass(store, log, &v, &files))
            return -1;
        anchor = anchor_verdict(found != NULL ? &a : NULL, &v, files);
        /* A write meanwhile moves the record, and one begun but not
         * ended (BUSY) may have put lines past its `end`: read both again,
         * a moment later. */
        if (read_anchors() < 0)
            break;
        const struct security_log_anchor *now = anchor_of(log);
        bool moved = (now == NULL) != (found == NULL) ||
                     (found != NULL && (a.flags & SECURITY_ANCHOR_BUSY)) ||
                     (now != NULL && (now->writes != a.writes ||
                                      (now->flags & SECURITY_ANCHOR_BUSY)));
        if (!moved)
            break;
        if (attempt == VERIFY_ATTEMPTS) {
            anchor = "busy";
            break;
        }
        sleep_ms(VERIFY_PAUSE_MS);
    }
    seek_link = NULL;
    bool anchor_broken = strcmp(anchor, "cut") == 0 || strcmp(anchor, "dropped") == 0 ||
                         strcmp(anchor, "missing") == 0 || strcmp(anchor, "changed") == 0;
    bool broken = v.broken > 0 || anchor_broken;
    const char *result = broken ? "broken" : v.restarts > 0 ? "restarted" : "intact";
    char where_broken[LOG_CHAIN_PLACE + 24], where_restart[LOG_CHAIN_PLACE + 24];
    char where_cut[LOG_CHAIN_PLACE + 24];
    place_text(&v.first_broken, v.broken, where_broken, sizeof where_broken);
    place_text(&v.first_restart, v.restarts, where_restart, sizeof where_restart);
    place_text(&v.first_cut, v.cut, where_cut, sizeof where_cut);
    if (report) {
        printf("verify v1 log=%s files=%u lines=%lu linked=%lu before_chain=%lu cut=%lu "
               "restarts=%lu broken=%lu started_mid_chain=%d cut_at_end=%d first_broken=%s "
               "first_restart=%s first_cut=%s result=%s anchor=%s\n", log, files,
               (unsigned long)v.lines, (unsigned long)v.linked, (unsigned long)v.before_chain,
               (unsigned long)v.cut, (unsigned long)v.restarts, (unsigned long)v.broken,
               v.started_mid_chain ? 1 : 0, v.cut_at_end ? 1 : 0, where_broken, where_restart,
               where_cut, result, anchor);
        return broken || v.restarts > 0 ? 1 : 0;
    }
    if (strcmp(anchor, "missing") == 0)
        printf("%s: MISSING - the kernel saw it written in this start, but no copy of it is "
               "in the store\n", log);
    else if (v.broken > 0)
        printf("%s: BROKEN - the first broken link is at %s: a line there was edited, "
               "removed or put in (%lu broken link(s) in all)\n", log, where_broken,
               (unsigned long)v.broken);
    else if (anchor_broken)
        printf("%s: BROKEN - its links check, but not against the kernel's record of this "
               "start\n", log);
    else if (v.restarts > 0)
        printf("%s: restarted - %lu linked line(s) in %u file(s), but see below\n", log,
               (unsigned long)v.linked, files);
    else if (v.linked == 0)
        printf("%s: no linked lines yet (%lu line(s) from before the chain began)\n", log,
               (unsigned long)v.before_chain);
    else
        printf("%s: intact, %lu linked line(s) in %u file(s)%s\n", log,
               (unsigned long)v.linked, files,
               v.started_mid_chain ? " (its start was rotated away)" : "");
    if (strcmp(anchor, "cut") == 0)
        printf("  its newest linked line is not the last one written in this start: lines "
               "were cut off the end, or the links recomputed\n");
    else if (strcmp(anchor, "changed") == 0)
        printf("  before a write in this start, its end was not where the write before "
               "had left it: lines were cut off or the links recomputed in between\n");
    else if (strcmp(anchor, "dropped") == 0)
        printf("  the lines this start began after are gone: a copy was deleted\n");
    else if (strcmp(anchor, "match") == 0)
        printf("  agrees with the kernel's record of this start (what was there before "
               "it can't be checked that way)\n");
    else if (strcmp(anchor, "lost") == 0)
        printf("  the kernel could not read where it ended after a write: checked by "
               "its links alone\n");
    else if (strcmp(anchor, "busy") == 0)
        printf("  it was being written while checked: checked by its links alone (run "
               "it again)\n");
    if (v.before_chain > 0 && v.linked > 0)
        printf("  %lu line(s) from before the chain began (written before it existed)\n",
               (unsigned long)v.before_chain);
    if (v.restarts > 0)
        printf("  NOT PROVEN: the chain starts again at %s (%lu time(s)): a writer could "
               "not read where the log ended - or someone made it look so; the lines before "
               "can't be vouched for\n", where_restart, (unsigned long)v.restarts);
    if (v.cut > 0)
        printf("  %lu cut line(s), the first at %s: a power cut while writing%s\n",
               (unsigned long)v.cut, where_cut,
               v.cut_at_end ? " (the last line)" : ", or a line added by hand");
    return broken || v.restarts > 0 ? 1 : 0;
}

static int verify(bool report)
{
    struct security_status s;
    int err = security_status(&s);
    if (err < 0) {
        printf("security verify: %s\n", error_name(err));
        return 2;
    }
    if (!(s.flags & SECURITY_STATUS_STORE)) {
        printf("security verify: there is no security store (no system disk): the logs "
               "are only in memory ('security log')\n");
        return 2;
    }
    int h = file_open(s.store, FILE_READ | FILE_DIRECTORY);
    if (h == -EACCES || h == -EPERM) {
        printf("security verify: only root may read the security store "
               "('sudo security verify')\n");
        return 2;
    }
    if (h < 0) {
        printf("security verify: can't list %s: %s\n", s.store, error_name(h));
        return 2;
    }
    /* The kernel's record first: a log it saw written but whose files
     * are all gone is checked too (as missing). */
    if (read_anchors() < 0)
        printf("security verify: the kernel's record of the logs can't be read (%s): "
               "checked by their links alone\n", error_name((int)anchor_count));
    /* The logs: every NAME.log (its copies are NAME.log.old...). */
    static char logs[VERIFY_LOGS_MAX][FILE_NAME_MAX];
    unsigned count = 0;
    bool too_many = false;
    struct file_entry e;
    int r;
    while ((r = dir_read(h, &e)) > 0) {
        size_t len = strnlen(e.name, sizeof e.name);
        if (e.type != FILE_TYPE_FILE || len < 5 || strcmp(e.name + len - 4, ".log") != 0)
            continue;
        if (count == VERIFY_LOGS_MAX) {
            too_many = true;
            continue;
        }
        memcpy(logs[count], e.name, len + 1);
        count++;
    }
    handle_close(h);
    if (r < 0) {
        printf("security verify: listing %s failed: %s\n", s.store, error_name(r));
        return 2;
    }
    bool overflow = false;
    for (long i = 0; i < anchor_count; i++) {
        if (anchors[i].flags & SECURITY_ANCHOR_OVERFLOW) {
            overflow = true;
            continue;
        }
        size_t len = strnlen(anchors[i].name, sizeof anchors[i].name);
        if (len == 0 || len >= FILE_NAME_MAX)
            continue;
        bool listed = false;
        for (unsigned j = 0; j < count && !listed; j++)
            listed = strcmp(logs[j], anchors[i].name) == 0;
        if (listed)
            continue;
        if (count == VERIFY_LOGS_MAX) {
            too_many = true;
            continue;
        }
        memcpy(logs[count], anchors[i].name, len + 1);
        count++;
    }
    int status = 0;
    for (unsigned i = 0; i < count; i++) {
        int result = verify_log(s.store, logs[i], report);
        if (result < 0)
            status = 2;
        else if (result > 0 && status == 0)
            status = 1;
    }
    if (overflow)
        printf("security verify: more logs were written in this start than the kernel keeps "
               "a record of; the others are checked by their links alone\n");
    if (count == 0)
        printf("security verify: no logs in %s yet\n", s.store);
    if (too_many)
        printf("security verify: more than %d logs; the first %d were checked\n",
               VERIFY_LOGS_MAX, VERIFY_LOGS_MAX);
    return status;
}

static int usage(void)
{
    printf("Usage: security [allow PATH [--removable] | disallow PATH | check PATH |\n"
           "                log [COUNT] | report TEXT | verify [--report]]\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return show_status();
    const char *what = argv[1];
    if (strcmp(what, "allow") == 0 && (argc == 3 || argc == 4)) {
        uint32_t flags = 0;
        if (argc == 4) {
            if (strcmp(argv[3], "--removable") != 0)
                return usage();
            flags = SECURITY_ALLOW_REMOVABLE;
        }
        int err = security_allow(argv[2], flags);
        if (err < 0) {
            explain("security allow", err);
            return 1;
        }
        printf("Programs may run from %s now.\n", argv[2]);
        return 0;
    }
    if (strcmp(what, "disallow") == 0 && argc == 3) {
        int err = security_disallow(argv[2]);
        if (err == -ENOENT) {
            printf("security disallow: %s is not an allowed place ('security' lists them)\n",
                   argv[2]);
            return 1;
        }
        if (err < 0) {
            explain("security disallow", err);
            return 1;
        }
        printf("Programs may not run from %s any more.\n", argv[2]);
        return 0;
    }
    if (strcmp(what, "check") == 0 && argc == 3) {
        int err = security_check_exec(argv[2]);
        if (err == 0)
            printf("%s: a program there may run\n", argv[2]);
        else
            printf("%s: %s\n", argv[2], error_name(err));
        return err == 0 ? 0 : 1;
    }
    if (strcmp(what, "log") == 0 && argc <= 3) {
        long count = 30;
        if (argc == 3) {
            count = 0;
            for (const char *p = argv[2]; *p; p++) {
                if (*p < '0' || *p > '9' || count > 100000)
                    return usage();
                count = count * 10 + (*p - '0');
            }
        }
        return show_log(count > 128 ? 128 : count);
    }
    if (strcmp(what, "verify") == 0 && argc <= 3) {
        if (argc == 3 && strcmp(argv[2], "--report") != 0)
            return usage();
        return verify(argc == 3);
    }
    if (strcmp(what, "report") == 0 && argc >= 3) {
        char text[SECURITY_REPORT_MAX];
        size_t used = 0;
        for (int i = 2; i < argc && used < sizeof text; i++)
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%s",
                                     i > 2 ? " " : "", argv[i]);
        if (used >= sizeof text)
            text[sizeof text - 1] = '\0';
        int err = security_report(text);
        if (err < 0) {
            printf("security report: %s\n", error_name(err));
            return 1;
        }
        printf("Added to the security log.\n");
        return 0;
    }
    return usage();
}
