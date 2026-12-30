/*
 * device_access.c - who may use a privacy device (the microphone, the
 * camera): the person's answers, the questions waiting for them, and the
 * device's file in the security store. device_access.h says what and
 * why; docs/AUDIO.md "Who may record" and docs/CAMERA.md "Who may use
 * the camera" are the whole picture (the question window, Settings >
 * Privacy). Written for the microphone (mic_access.c, December 2026) and
 * made one piece of code for both devices when the camera came: every
 * rule below holds for each instance on its own.
 *
 * THE RULES (devaccess_check), in this order:
 *   uid 0 (root)           allowed: root can read every recording and
 *                          picture anyway (the indicator still shows it)
 *   uid 1..999             refused: a service account has no person
 *   a subject too long     refused: it couldn't be remembered
 *   an answer remembered   allowed or denied, as the person said
 *   a question waiting     asking
 *   asked lately, no answer  quiet for 30 s, doubling to 32 minutes
 *   the account's budget   DEVACCESS_ASK_BUDGET unanswered questions in a
 *     spent                row, any subjects: every subject of the account
 *                          is quiet for 30 s, doubling to 32 minutes (a
 *                          program copied to many paths is many subjects,
 *                          one budget); an answer starts it over
 *   else                   not asked: the program asks the person
 *
 * FAIRNESS between accounts: an account keeps at most
 * DEVACCESS_APPS_PER_ACCOUNT answers and has at most
 * DEVACCESS_QUESTIONS_PER_ACCOUNT questions waiting, so it can't fill the
 * tables another account's person needs. Its quiet times are kept per
 * account too (QUIET_PER_ACCOUNT): a program cycling through subjects
 * pushes out only its own account's oldest, and the account's budget
 * (an `asker`, one per account) is never pushed out by subjects at all.
 *
 * WHO ANSWERS: the kernel's syscall layer checks the caller is the
 * desktop's own portalk (proc/syscall_audio.c, syscall_camera.c); here,
 * the question also has to be the one the desktop showed in that portalk
 * (devaccess_show), named by the desktop of now - as the root dialog
 * (session/rootrun.c).
 *
 * THE FILE: the instance's header ("kovalen microphone v1"), one line
 * per answer ("allow 1000 app:recorder", "deny 1000 bin:sometool"), and
 * "end". A file that does not parse whole is kept aside
 * (security_store_set_aside: never written over, so nothing is lost
 * silently) and the table starts empty: every app is asked again - the
 * safe side, since nothing records or sees without a new yes. A missing
 * file is an empty table. Without a store (no system disk) answers last
 * until the machine restarts, said once in the log. WHEN IT IS WRITTEN
 * (K669, the owner's choice of 25 December 2026):
 *   - the person's own changes - an answer to the question window
 *     (devaccess_answer) and a change in Settings (devaccess_set with
 *     by_person) - are written AT ONCE, in the call, before it returns
 *     (save_now): a power cut after the window closes keeps the answer.
 *     A person answers at the speed of clicks, so this costs nothing.
 *   - a program denying ITSELF (the only change a program may make, and
 *     one it can repeat as fast as it likes) is PACED: the change marks
 *     the table to be saved, and a kernel thread writes it at most once
 *     every SAVE_GAP_MS, the latest table each time (save). It reaches
 *     the disk within SAVE_GAP_MS; a power cut sooner loses only that
 *     change, which the program can make again.
 *   - a change that changes nothing (denying what is denied already) is
 *     never written, either way.
 * Every write replaces the file whole (security_store_replace, a safe
 * save: docs/SAFE_SAVING.md), so the table before it stays until then.
 */
#include "security/device_access.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "security/security.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"

#define QUIET_MAX_MS     (32u * 60 * 1000)
#define QUIET_PER_ACCOUNT 8
#define SAVE_GAP_MS      1000           /* the store's writes, at most every */
#define END_LINE         "end\n"

typedef struct devaccess_row_question question_t;
typedef struct devaccess_row_quiet quiet_t;
typedef struct devaccess_row_asker asker_t;

/* ------------------------------------------------------- subjects -- */

bool devaccess_subject_valid(const char *subject)
{
    size_t prefix;
    if (strncmp(subject, "app:", 4) == 0 || strncmp(subject, "bin:", 4) == 0)
        prefix = 4;
    else if (strncmp(subject, "path:", 5) == 0)
        prefix = 5;
    else
        return false;
    size_t len = strnlen(subject, DEVACCESS_SUBJECT_MAX);
    if (len <= prefix || len >= DEVACCESS_SUBJECT_MAX)
        return false;
    if (prefix == 5 && subject[5] != '/')
        return false;                           /* a path is absolute */
    for (size_t i = prefix; i < len; i++) {
        if ((unsigned char)subject[i] < 0x20 || subject[i] == 0x7F)
            return false;                       /* no line breaks in the file */
        if (prefix == 4 && subject[i] == '/')
            return false;                       /* an app's or a program's name */
    }
    return true;
}

int devaccess_subject_of(const struct process *p, char *out)
{
    out[0] = '\0';
    char text[DEVACCESS_SUBJECT_MAX + FILE_PATH_MAX];
    /* An app's own image only: a program an app started (a tool in the
     * person's home, say) inherits net_app for the network log, but it is
     * not the app the person allowed - it counts as itself. */
    if (p->net_app[0] != '\0' && p->net_app_own) {
        ksnprintf(text, sizeof text, "app:%s", p->net_app);
    } else if (p->system_program) {
        const char *base = strrchr(p->path, '/');
        ksnprintf(text, sizeof text, "bin:%s", base != NULL ? base + 1 : p->path);
    } else {
        ksnprintf(text, sizeof text, "path:%s", p->path);
    }
    if (strlen(text) >= DEVACCESS_SUBJECT_MAX)
        return -ENAMETOOLONG;
    if (!devaccess_subject_valid(text))
        return -EINVAL;
    strlcpy(out, text, DEVACCESS_SUBJECT_MAX);
    return 0;
}

/* --------------------------------------------------- the file text -- */

size_t devaccess_format(const char *header, const struct devaccess_entry *entries, size_t count,
                        char *out, size_t size)
{
    size_t len = 0;
    if (size == 0)
        return 0;
    out[0] = '\0';
    len += ksnprintf(out + len, size - len, "%s", header);
    for (size_t i = 0; i < count && len < size; i++) {
        if (!entries[i].used)
            continue;
        len += ksnprintf(out + len, size - len, "%s %u %s\n",
                         entries[i].allowed ? "allow" : "deny", entries[i].uid,
                         entries[i].subject);
    }
    if (len < size)
        len += ksnprintf(out + len, size - len, "%s", END_LINE);
    return len < size ? len : size - 1;
}

/* One decimal uid of 1..10 digits, no sign, no leading zero but "0". */
static bool parse_uid(const char *s, size_t n, uint32_t *out)
{
    if (n == 0 || n > 10 || (n > 1 && s[0] == '0'))
        return false;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > UINT32_MAX)
        return false;
    *out = (uint32_t)v;
    return true;
}

int devaccess_parse(const char *header_line, const char *text, size_t length,
                    struct devaccess_entry *out, size_t max, size_t *count)
{
    *count = 0;
    size_t header = strlen(header_line);
    if (length < header || memcmp(text, header_line, header) != 0)
        return -EINVAL;
    /* A 0 byte would cut a subject short where it is copied ("app:a\0b"
     * read as "app:a"): no file of ours has one. */
    if (memchr(text, '\0', length) != NULL)
        return -EINVAL;
    size_t at = header;
    while (at < length) {
        const char *line = text + at;
        const char *nl = memchr(line, '\n', length - at);
        if (nl == NULL)
            return -EINVAL;                     /* cut in a line */
        size_t n = (size_t)(nl - line);
        at += n + 1;
        if (n == 3 && memcmp(line, "end", 3) == 0)
            return at == length ? 0 : -EINVAL;  /* nothing after the end */
        bool allowed;
        size_t word;
        if (n > 6 && memcmp(line, "allow ", 6) == 0) {
            allowed = true;
            word = 6;
        } else if (n > 5 && memcmp(line, "deny ", 5) == 0) {
            allowed = false;
            word = 5;
        } else {
            return -EINVAL;
        }
        const char *uid_text = line + word;
        const char *space = memchr(uid_text, ' ', n - word);
        if (space == NULL)
            return -EINVAL;
        struct devaccess_entry e = { .used = true, .allowed = allowed };
        if (!parse_uid(uid_text, (size_t)(space - uid_text), &e.uid))
            return -EINVAL;
        size_t subject_len = n - (size_t)(space + 1 - line);
        if (subject_len == 0 || subject_len >= DEVACCESS_SUBJECT_MAX)
            return -EINVAL;
        memcpy(e.subject, space + 1, subject_len);
        e.subject[subject_len] = '\0';
        if (!devaccess_subject_valid(e.subject))
            return -EINVAL;
        for (size_t i = 0; i < *count; i++)
            if (out[i].uid == e.uid && strcmp(out[i].subject, e.subject) == 0)
                return -EINVAL;                 /* the same twice: not ours */
        if (*count >= max)
            return -EINVAL;
        out[(*count)++] = e;
    }
    return -EINVAL;                             /* no end line: cut short */
}

/* ------------------------------------------- the table (a->lock held) -- */

static struct devaccess_entry *entry_find(struct devaccess *a, uint32_t uid, const char *subject)
{
    for (size_t i = 0; i < DEVACCESS_APPS_MAX; i++)
        if (a->table[i].used && a->table[i].uid == uid &&
            strcmp(a->table[i].subject, subject) == 0)
            return &a->table[i];
    return NULL;
}

/* A free row for `uid`'s new answer: NULL when the table is full or the
 * account has its DEVACCESS_APPS_PER_ACCOUNT (FAIRNESS). */
static struct devaccess_entry *entry_new(struct devaccess *a, uint32_t uid)
{
    struct devaccess_entry *free_row = NULL;
    unsigned mine = 0;
    for (size_t i = 0; i < DEVACCESS_APPS_MAX; i++) {
        if (!a->table[i].used) {
            if (free_row == NULL)
                free_row = &a->table[i];
        } else if (a->table[i].uid == uid) {
            mine++;
        }
    }
    return mine < DEVACCESS_APPS_PER_ACCOUNT ? free_row : NULL;
}

static quiet_t *quiet_find(struct devaccess *a, uint32_t uid, const char *subject)
{
    for (size_t i = 0; i < DEVACCESS_QUIET_KEPT; i++)
        if (a->quiets[i].used && a->quiets[i].uid == uid &&
            strcmp(a->quiets[i].subject, subject) == 0)
            return &a->quiets[i];
    return NULL;
}

/* 30 s, doubled `level` times, at most QUIET_MAX_MS. */
static uint64_t quiet_wait(uint32_t level)
{
    uint64_t wait = DEVACCESS_ASK_QUIET_MS;
    for (uint32_t i = 0; i < level && wait < QUIET_MAX_MS; i++)
        wait *= 2;
    return wait > QUIET_MAX_MS ? QUIET_MAX_MS : wait;
}

/* A row for a new quiet time of `uid` (FAIRNESS): a free one, unless the
 * account has QUIET_PER_ACCOUNT already - then its own soonest to end.
 * With the table full of other accounts' rows: one that has ended, else
 * the soonest to end of the account with the most rows. Never NULL. */
static quiet_t *quiet_row(struct devaccess *a, uint32_t uid, uint64_t now)
{
    unsigned count[DEVACCESS_QUIET_KEPT];
    quiet_t *mine = NULL, *free_row = NULL, *ended = NULL;
    unsigned mine_count = 0;
    for (size_t i = 0; i < DEVACCESS_QUIET_KEPT; i++) {
        quiet_t *q = &a->quiets[i];
        count[i] = 0;
        if (!q->used) {
            if (free_row == NULL)
                free_row = q;
            continue;
        }
        if (q->uid == uid) {
            mine_count++;
            if (mine == NULL || q->until_ms < mine->until_ms)
                mine = q;
        }
        if (q->until_ms <= now && ended == NULL)
            ended = q;
        for (size_t j = 0; j < DEVACCESS_QUIET_KEPT; j++)
            if (a->quiets[j].used && a->quiets[j].uid == q->uid)
                count[i]++;
    }
    if (mine_count >= QUIET_PER_ACCOUNT)
        return mine;
    if (free_row != NULL)
        return free_row;
    if (ended != NULL)
        return ended;
    quiet_t *pick = &a->quiets[0];
    size_t pick_i = 0;
    for (size_t i = 1; i < DEVACCESS_QUIET_KEPT; i++)
        if (count[i] > count[pick_i] ||
            (count[i] == count[pick_i] && a->quiets[i].until_ms < pick->until_ms)) {
            pick = &a->quiets[i];
            pick_i = i;
        }
    return pick;
}

/* `uid`'s budget; `make`: one is made if there is none - in a free row,
 * else one with no strikes whose wait has ended, else the soonest to end
 * (only DEVACCESS_ASKERS_KEPT accounts asking at once could push one out;
 * each account has one row, so no account pushes out another by itself). */
static asker_t *asker_of(struct devaccess *a, uint32_t uid, bool make, uint64_t now)
{
    for (size_t i = 0; i < DEVACCESS_ASKERS_KEPT; i++)
        if (a->askers[i].used && a->askers[i].uid == uid)
            return &a->askers[i];
    if (!make)
        return NULL;
    asker_t *spare = NULL;
    for (size_t i = 0; i < DEVACCESS_ASKERS_KEPT && spare == NULL; i++)
        if (!a->askers[i].used)
            spare = &a->askers[i];
    for (size_t i = 0; i < DEVACCESS_ASKERS_KEPT && spare == NULL; i++)
        if (a->askers[i].strikes == 0 && a->askers[i].until_ms <= now)
            spare = &a->askers[i];
    if (spare == NULL) {
        spare = &a->askers[0];
        for (size_t i = 1; i < DEVACCESS_ASKERS_KEPT; i++)
            if (a->askers[i].until_ms < spare->until_ms)
                spare = &a->askers[i];
    }
    memset(spare, 0, sizeof *spare);
    spare->used = true;
    spare->uid = uid;
    return spare;
}

/* How long `uid`'s budget keeps every subject quiet (0: not). */
static uint64_t asker_quiet(struct devaccess *a, uint32_t uid, uint64_t now)
{
    const asker_t *k = asker_of(a, uid, false, now);
    return k != NULL && k->until_ms > now ? k->until_ms - now : 0;
}

/* A question ran out unanswered (or its window closed): the subject's
 * quiet time, and a strike against the account's budget. */
static void quiet_after(struct devaccess *a, uint32_t uid, const char *subject, uint64_t now)
{
    quiet_t *q = quiet_find(a, uid, subject);
    if (q == NULL) {
        q = quiet_row(a, uid, now);
        memset(q, 0, sizeof *q);
        q->used = true;
        q->uid = uid;
        strlcpy(q->subject, subject, sizeof q->subject);
    }
    q->until_ms = now + quiet_wait(q->level);
    q->level++;
    asker_t *k = asker_of(a, uid, true, now);
    if (++k->strikes >= DEVACCESS_ASK_BUDGET) {
        k->strikes = 0;
        k->until_ms = now + quiet_wait(k->level);
        k->level++;
    }
}

/* The person answered one of `uid`'s questions: its budget starts over. */
static void answered(struct devaccess *a, uint32_t uid, uint64_t now)
{
    asker_t *k = asker_of(a, uid, false, now);
    if (k != NULL)
        memset(k, 0, sizeof *k);
}

static unsigned questions_of(struct devaccess *a, uint32_t uid)
{
    unsigned n = 0;
    for (size_t i = 0; i < DEVACCESS_QUESTIONS_MAX; i++)
        n += a->questions[i].used && a->questions[i].uid == uid;
    return n;
}

/* Questions that ran out go, each starting its quiet time. */
static void expire(struct devaccess *a, uint64_t now)
{
    for (size_t i = 0; i < DEVACCESS_QUESTIONS_MAX; i++) {
        question_t *q = &a->questions[i];
        if (q->used && now - q->asked_ms >= DEVACCESS_ASK_WAIT_MS) {
            quiet_after(a, q->uid, q->subject, now);
            q->used = false;
        }
    }
}

static question_t *question_of(struct devaccess *a, uint32_t uid, const char *subject)
{
    for (size_t i = 0; i < DEVACCESS_QUESTIONS_MAX; i++)
        if (a->questions[i].used && a->questions[i].uid == uid &&
            strcmp(a->questions[i].subject, subject) == 0)
            return &a->questions[i];
    return NULL;
}

/* ------------------------------------------------------- the store -- */

/* Read the file once, when there is a store (save_mutex held). */
static void load_locked(struct devaccess *a)
{
    const struct devaccess_config *c = a->config;
    if (a->loaded || !a->persist)
        return;
    char path[FILE_PATH_MAX];
    if (!security_store_path(path))
        return;                                 /* not yet: asked again later */
    void *data = NULL;
    size_t size = 0;
    int err = security_store_read(c->store_name, DEVACCESS_STORE_MAX, &data, &size);
    size_t count = 0;
    if (err == 0) {
        int parsed = devaccess_parse(c->header_line, data, size, a->scratch,
                                     DEVACCESS_APPS_MAX, &count);
        unsigned settled;
        (void)security_store_settle(c->store_name, parsed == 0, &settled);
        if (parsed < 0) {
            unsigned number = 0;
            int aside = security_store_set_aside(c->store_name, &number);
            klog_warn("%s: the store's answers are damaged; %s, and every app will be "
                      "asked again", c->log_name, aside == 0 ? "kept aside" : "left where they are");
            count = 0;
        }
    } else if (err != -ENOENT) {
        /* Can't read it now: try again at the next look (nothing is
         * allowed meanwhile that the person didn't allow in this boot). */
        klog_warn("%s: the store's answers can't be read (%s); asked again later",
                  c->log_name, error_name(err));
        kfree(data);
        return;
    }
    kfree(data);
    uint64_t flags = spin_lock_irqsave(&a->lock);
    for (size_t i = 0; i < count; i++) {
        if (entry_find(a, a->scratch[i].uid, a->scratch[i].subject) != NULL)
            continue;                           /* this boot's answer wins */
        struct devaccess_entry *e = entry_new(a, a->scratch[i].uid);
        if (e != NULL)
            *e = a->scratch[i];
    }
    spin_unlock_irqrestore(&a->lock, flags);
    a->loaded = true;
}

static void ensure_loaded(struct devaccess *a)
{
    if (__atomic_load_n(&a->loaded, __ATOMIC_ACQUIRE))
        return;
    mutex_lock(&a->save_mutex);
    load_locked(a);
    mutex_unlock(&a->save_mutex);
}

/* Write the table as it is now (save_mutex held). */
static void write_table(struct devaccess *a)
{
    const struct devaccess_config *c = a->config;
    load_locked(a);
    uint64_t flags = spin_lock_irqsave(&a->lock);
    memcpy(a->scratch, a->table, sizeof a->scratch);
    spin_unlock_irqrestore(&a->lock, flags);
    char *text = kmalloc(DEVACCESS_STORE_MAX);
    int err = -ENOMEM;
    if (text != NULL) {
        size_t len = devaccess_format(c->header_line, a->scratch, DEVACCESS_APPS_MAX, text,
                                      DEVACCESS_STORE_MAX);
        err = security_store_replace(c->store_name, text, len);
        kfree(text);
    }
    a->last_write_ms = timer_uptime_ms();
    a->writes++;
    if (err == -ENOENT && !a->no_store_logged) {
        a->no_store_logged = true;
        klog_info("%s: no security store; the answers are kept until the machine restarts",
                  c->log_name);
    } else if (err < 0 && err != -ENOENT) {
        klog_warn("%s: the answers could not be saved (%s); they are kept until the "
                  "machine restarts", c->log_name, error_name(err));
    }
}

/* Take the wish to save (saver_lock): true if there was one. */
static bool take_save_wish(struct devaccess *a)
{
    uint64_t flags = spin_lock_irqsave(&a->saver_lock);
    bool wanted = a->save_wanted;
    a->save_wanted = false;
    spin_unlock_irqrestore(&a->saver_lock, flags);
    return wanted;
}

/* The saver thread: waits for a wish, keeps SAVE_GAP_MS after the last
 * write, then writes the table of that moment (every wish made before
 * is in it). */
static int saver(void *argument)
{
    struct devaccess *a = argument;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&a->saver_lock);
        while (!a->save_wanted)
            (void)wait_queue_wait(&a->saver_wait, &a->saver_lock, WAIT_FOREVER);
        spin_unlock_irqrestore(&a->saver_lock, flags);
        mutex_lock(&a->save_mutex);
        uint64_t last = a->last_write_ms;
        mutex_unlock(&a->save_mutex);
        uint64_t since = timer_uptime_ms() - last;
        if (last != 0 && since < SAVE_GAP_MS)
            thread_sleep_ms(SAVE_GAP_MS - since);
        mutex_lock(&a->save_mutex);
        if (take_save_wish(a))
            write_table(a);
        mutex_unlock(&a->save_mutex);
    }
    return 0;
}

/* After a program's change to itself: have the table written, paced (WHEN
 * IT IS WRITTEN). */
static void save(struct devaccess *a)
{
    if (!a->persist)
        return;
    uint64_t flags = spin_lock_irqsave(&a->saver_lock);
    a->save_wanted = true;
    bool start = !a->saver_running;
    a->saver_running = true;
    wait_queue_wake_all(&a->saver_wait);
    spin_unlock_irqrestore(&a->saver_lock, flags);
    if (!start)
        return;
    struct thread *t = thread_create_at(a->config->saver_name, saver, a, SCHED_PRIORITY_LOW);
    if (t != NULL) {
        thread_detach(t);
        return;
    }
    /* No thread (out of memory): write it here, now, rather than lose it;
     * the next change tries the thread again. */
    klog_warn("%s: no thread to save the answers; written at once", a->config->log_name);
    flags = spin_lock_irqsave(&a->saver_lock);
    a->saver_running = false;
    spin_unlock_irqrestore(&a->saver_lock, flags);
    mutex_lock(&a->save_mutex);
    if (take_save_wish(a))
        write_table(a);
    mutex_unlock(&a->save_mutex);
}

/* After the person's own change (WHEN IT IS WRITTEN): the table is written
 * now, before the call returns. A paced wish waiting is taken with it -
 * the table of this moment holds that change too. */
static void save_now(struct devaccess *a)
{
    if (!a->persist)
        return;
    mutex_lock(&a->save_mutex);
    (void)take_save_wish(a);
    write_table(a);
    mutex_unlock(&a->save_mutex);
}

/* ---------------------------------------------------------- the calls -- */

/* Root and service accounts, and a subject that can't be held. */
static int fixed_rule(struct devaccess *a, uint32_t uid, const char *subject, char *rule,
                      size_t size)
{
    if (uid == 0) {
        ksnprintf(rule, size, "root's programs may %s (the indicator shows them)",
                  a->config->use_words);
        return DEVACCESS_ALLOWED;
    }
    if (uid < UID_USER) {
        ksnprintf(rule, size, "refused: a service account has no person to allow it");
        return DEVACCESS_REFUSED;
    }
    if (!devaccess_subject_valid(subject)) {
        ksnprintf(rule, size, "refused: this program's path is too long to be remembered");
        return DEVACCESS_REFUSED;
    }
    return 0;
}

enum devaccess_access devaccess_check(struct devaccess *a, uint32_t uid, const char *subject,
                                      uint32_t *quiet_ms, char *rule, size_t rule_size)
{
    *quiet_ms = 0;
    int fixed = fixed_rule(a, uid, subject, rule, rule_size);
    if (fixed != 0)
        return (enum devaccess_access)fixed;
    ensure_loaded(a);
    uint64_t now = timer_uptime_ms();
    enum devaccess_access access;
    uint64_t flags = spin_lock_irqsave(&a->lock);
    expire(a, now);
    const struct devaccess_entry *e = entry_find(a, uid, subject);
    const quiet_t *q = quiet_find(a, uid, subject);
    uint64_t wait = q != NULL && q->until_ms > now ? q->until_ms - now : 0;
    uint64_t budget = asker_quiet(a, uid, now);
    if (budget > wait)
        wait = budget;
    if (e != NULL) {
        access = e->allowed ? DEVACCESS_ALLOWED : DEVACCESS_DENIED;
    } else if (question_of(a, uid, subject) != NULL) {
        access = DEVACCESS_ASKING;
    } else if (wait > 0) {
        access = DEVACCESS_QUIET;
        *quiet_ms = (uint32_t)wait;
    } else {
        access = DEVACCESS_NOT_ASKED;
    }
    spin_unlock_irqrestore(&a->lock, flags);
    const char *place = a->config->place;
    switch (access) {
    case DEVACCESS_ALLOWED:
        ksnprintf(rule, rule_size, "you allowed it (%s)", place);
        break;
    case DEVACCESS_DENIED:
        ksnprintf(rule, rule_size, "refused: you said no (%s)", place);
        break;
    case DEVACCESS_ASKING:
        ksnprintf(rule, rule_size, "waiting: you are being asked");
        break;
    case DEVACCESS_QUIET:
        ksnprintf(rule, rule_size, "refused: asked lately with no answer; it may ask again "
                  "in %u s", (*quiet_ms + 999) / 1000);
        break;
    default:
        ksnprintf(rule, rule_size, "not asked yet: the program asks you first");
        break;
    }
    return access;
}

bool devaccess_allowed_now(struct devaccess *a, uint32_t uid, const char *subject)
{
    if (uid == 0)
        return true;
    if (uid < UID_USER)
        return false;
    uint64_t flags = spin_lock_irqsave(&a->lock);
    const struct devaccess_entry *e = entry_find(a, uid, subject);
    bool allowed = e != NULL && e->allowed;
    spin_unlock_irqrestore(&a->lock, flags);
    return allowed;
}

int devaccess_can_ask(uint32_t uid, bool logged_in, uint32_t person_uid, int64_t desktop_pid,
                      char *why, size_t why_size)
{
    const char *rule = NULL;
    if (uid < UID_USER)
        return 0;                       /* root, a service account: fixed_rule decides */
    if (!logged_in)
        rule = "nobody is logged in at the desktop to answer the question";
    else if (desktop_pid <= 0)
        rule = "a text console session has no desktop to show the question";
    else if (person_uid != uid)
        rule = "the question would go to the desktop of another account";
    if (rule == NULL)
        return 0;
    if (why != NULL && why_size > 0)
        strlcpy(why, rule, why_size);
    return -EHOSTDOWN;
}

int devaccess_ask(struct devaccess *a, uint32_t uid, const char *subject, int64_t pid,
                  const char *program)
{
    char rule[96];
    int fixed = fixed_rule(a, uid, subject, rule, sizeof rule);
    if (fixed != 0)
        return -EPERM;                  /* root needs none; nobody else can */
    ensure_loaded(a);
    uint64_t now = timer_uptime_ms();
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&a->lock);
    expire(a, now);
    const quiet_t *q = quiet_find(a, uid, subject);
    if (entry_find(a, uid, subject) != NULL) {
        err = -EALREADY;
    } else if (question_of(a, uid, subject) != NULL) {
        err = 0;                        /* the same question, still waiting */
    } else if ((q != NULL && q->until_ms > now) || asker_quiet(a, uid, now) > 0) {
        err = -EAGAIN;                  /* this subject's, or the account's */
    } else if (questions_of(a, uid) >= DEVACCESS_QUESTIONS_PER_ACCOUNT) {
        err = -EBUSY;                   /* its share of the slots (FAIRNESS) */
    } else {
        question_t *slot = NULL;
        for (size_t i = 0; i < DEVACCESS_QUESTIONS_MAX && slot == NULL; i++)
            if (!a->questions[i].used)
                slot = &a->questions[i];
        if (slot == NULL) {
            err = -EBUSY;
        } else {
            memset(slot, 0, sizeof *slot);
            slot->used = true;
            slot->id = a->next_question++;
            if (a->next_question == 0)
                a->next_question = 1;
            slot->uid = uid;
            slot->pid = pid;
            slot->asked_ms = now;
            strlcpy(slot->subject, subject, sizeof slot->subject);
            strlcpy(slot->program, program, sizeof slot->program);
        }
    }
    spin_unlock_irqrestore(&a->lock, flags);
    return err;
}

size_t devaccess_questions(struct devaccess *a, uint32_t viewer,
                           struct devaccess_question *out, size_t max)
{
    size_t count = 0;
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&a->lock);
    expire(a, now);
    for (size_t i = 0; i < DEVACCESS_QUESTIONS_MAX; i++) {
        const question_t *q = &a->questions[i];
        if (!q->used || (viewer != 0 && q->uid != viewer))
            continue;
        if (count < max) {
            struct devaccess_question *e = &out[count];
            memset(e, 0, sizeof *e);
            e->id = q->id;
            e->uid = q->uid;
            e->pid = q->pid;
            e->asked_ms = q->asked_ms;
            strlcpy(e->subject, q->subject, sizeof e->subject);
            strlcpy(e->program, q->program, sizeof e->program);
        }
        count++;
    }
    spin_unlock_irqrestore(&a->lock, flags);
    return count;
}

static question_t *question_by_id(struct devaccess *a, uint32_t id)
{
    for (size_t i = 0; i < DEVACCESS_QUESTIONS_MAX; i++)
        if (a->questions[i].used && a->questions[i].id == id)
            return &a->questions[i];
    return NULL;
}

int devaccess_show(struct devaccess *a, uint32_t id, int64_t portalk_pid, int64_t desktop_pid,
                   uint32_t person_uid)
{
    if (portalk_pid <= 0 || desktop_pid <= 0)
        return -EINVAL;
    int err = 0;
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&a->lock);
    expire(a, now);
    question_t *q = question_by_id(a, id);
    if (q == NULL) {
        err = -ENOENT;
    } else if (q->uid != person_uid) {
        err = -EPERM;                   /* another account's question */
    } else {
        q->shown_pid = portalk_pid;
        q->shown_by = desktop_pid;
    }
    spin_unlock_irqrestore(&a->lock, flags);
    return err;
}

int devaccess_answer(struct devaccess *a, uint32_t id, unsigned answer, uint32_t answerer,
                     const struct devaccess_window *window)
{
    ensure_loaded(a);
    uint64_t now = timer_uptime_ms();
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&a->lock);
    expire(a, now);
    question_t *q = question_by_id(a, id);
    if (q == NULL) {
        err = -ENOENT;
    } else if (answerer != 0 && answerer != q->uid) {
        err = -EPERM;
    } else if (window != NULL &&
               (window->pid <= 0 || q->shown_pid != window->pid || window->desktop <= 0 ||
                q->shown_by != window->desktop)) {
        err = -EPERM;                   /* not the window shown for it (WHO ANSWERS) */
    } else if (answer == DEVACCESS_NOT_NOW) {
        quiet_after(a, q->uid, q->subject, now);    /* as if nobody had answered */
        q->used = false;
        err = 1;                                    /* nothing to save */
    } else {
        bool allow = answer == DEVACCESS_ALLOW;
        struct devaccess_entry *e = entry_find(a, q->uid, q->subject);
        if (e != NULL && e->allowed == allow)
            err = 1;                    /* the same answer is kept: nothing to write */
        if (e == NULL)
            e = entry_new(a, q->uid);
        if (e == NULL) {
            err = -ENOSPC;
        } else {
            e->used = true;
            e->allowed = allow;
            e->uid = q->uid;
            strlcpy(e->subject, q->subject, sizeof e->subject);
            quiet_t *quiet = quiet_find(a, q->uid, q->subject);
            if (quiet != NULL)
                quiet->used = false;            /* an answer starts it over */
            answered(a, q->uid, now);
        }
        q->used = false;
    }
    spin_unlock_irqrestore(&a->lock, flags);
    if (err == 0)
        save_now(a);                    /* the person's answer (WHEN IT IS WRITTEN) */
    return err == 1 ? 0 : err;
}

size_t devaccess_apps(struct devaccess *a, uint32_t viewer, struct devaccess_entry *out,
                      size_t max)
{
    ensure_loaded(a);
    mutex_lock(&a->copy_mutex);
    uint64_t flags = spin_lock_irqsave(&a->lock);
    memcpy(a->copy, a->table, sizeof a->copy);
    spin_unlock_irqrestore(&a->lock, flags);
    size_t count = 0;
    for (size_t i = 0; i < DEVACCESS_APPS_MAX; i++) {
        const struct devaccess_entry *e = &a->copy[i];
        if (!e->used || (viewer != 0 && e->uid != viewer))
            continue;
        if (count < max)
            out[count] = *e;
        count++;
    }
    mutex_unlock(&a->copy_mutex);
    return count;
}

int devaccess_set(struct devaccess *a, uint32_t uid, const char *subject, bool deny,
                  bool by_person)
{
    if (!devaccess_subject_valid(subject))
        return -EINVAL;
    ensure_loaded(a);
    int err = 0;
    bool changed = true;
    uint64_t flags = spin_lock_irqsave(&a->lock);
    expire(a, timer_uptime_ms());
    struct devaccess_entry *e = entry_find(a, uid, subject);
    if (!deny) {
        if (e == NULL)
            err = -ENOENT;
        else
            e->used = false;
    } else if (e == NULL && question_of(a, uid, subject) == NULL) {
        err = -ENOENT;                  /* never asked about: nothing to deny,
                                         * and no row spent on it (FAIRNESS) */
    } else if (e != NULL && !e->allowed) {
        changed = false;                /* denied already: nothing to write */
    } else {
        if (e == NULL)
            e = entry_new(a, uid);
        if (e == NULL) {
            err = -ENOSPC;
        } else {
            e->used = true;
            e->allowed = false;
            e->uid = uid;
            strlcpy(e->subject, subject, sizeof e->subject);
        }
    }
    spin_unlock_irqrestore(&a->lock, flags);
    if (err == 0 && changed) {
        if (by_person)
            save_now(a);
        else
            save(a);
    }
    return err;
}

void devaccess_test_reset(struct devaccess *a, bool keep)
{
    mutex_lock(&a->save_mutex);
    (void)take_save_wish(a);            /* nothing of the old table is written */
    uint64_t flags = spin_lock_irqsave(&a->lock);
    memset(a->table, 0, sizeof a->table);
    memset(a->questions, 0, sizeof a->questions);
    memset(a->quiets, 0, sizeof a->quiets);
    memset(a->askers, 0, sizeof a->askers);
    spin_unlock_irqrestore(&a->lock, flags);
    a->persist = keep;
    a->loaded = !keep;                  /* persisting again: read the file anew */
    mutex_unlock(&a->save_mutex);
}

uint64_t devaccess_test_writes(struct devaccess *a)
{
    mutex_lock(&a->save_mutex);
    uint64_t n = a->writes;
    mutex_unlock(&a->save_mutex);
    return n;
}

bool devaccess_test_save_pending(struct devaccess *a)
{
    uint64_t flags = spin_lock_irqsave(&a->saver_lock);
    bool wanted = a->save_wanted;
    spin_unlock_irqrestore(&a->saver_lock, flags);
    return wanted;
}
