/*
 * mic_access.c - who may record: the person's answers, the questions
 * waiting for them, and the `microphone` file in the security store.
 * mic_access.h says what and why; docs/AUDIO.md "Who may record" is the
 * whole picture (the question window, Settings > Privacy > Microphone).
 *
 * THE RULES (mic_access), in this order:
 *   uid 0 (root)           allowed: root can read every recording anyway
 *                          (the panel's indicator still shows it)
 *   uid 1..999             refused: a service account has no person
 *   a subject too long     refused: it couldn't be remembered
 *   an answer remembered   allowed or denied, as the person said
 *   a question waiting     asking
 *   asked lately, no answer  quiet for 30 s, doubling to 32 minutes
 *   else                   not asked: AUDIO_MIC_ASK asks the person
 *
 * THE FILE: "kovalen microphone v1", one line per answer ("allow 1000
 * app:recorder", "deny 1000 bin:sometool"), and "end". A file that does
 * not parse whole is kept aside (security_store_set_aside: never written
 * over, so nothing is lost silently) and the table starts empty: every
 * app is asked again - the safe side, since nothing records without a
 * new yes. A missing file is an empty table. Without a store (no system
 * disk) answers last until the machine restarts, said once in the log.
 */
#include "drivers/audio/mic_access.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "security/security.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"

#define QUIET_MAX_MS     (32u * 60 * 1000)
#define QUIET_KEPT       16
#define HEADER_LINE      "kovalen microphone v1\n"
#define END_LINE         "end\n"

struct question {
    bool     used;
    uint32_t id;
    uint32_t uid;
    int64_t  pid;
    uint64_t asked_ms;
    char     subject[AUDIO_MIC_SUBJECT_MAX];
    char     program[40];
};

struct quiet {
    bool     used;
    uint32_t uid;
    uint32_t level;                     /* unanswered questions in a row  */
    uint64_t until_ms;
    char     subject[AUDIO_MIC_SUBJECT_MAX];
};

static struct spinlock mic_lock = SPINLOCK_INIT("microphone access");
static struct mic_entry table[AUDIO_MIC_APPS_MAX];
static struct question questions[AUDIO_MIC_QUESTIONS_MAX];
static struct quiet quiets[QUIET_KEPT];
static uint32_t next_question = 1;

static struct mutex save_mutex = MUTEX_INIT(save_mutex, "microphone store");
static bool loaded;                     /* under save_mutex               */
static bool persist = true;             /* tests switch it off            */
static bool no_store_logged;

/* ------------------------------------------------------- subjects -- */

bool mic_subject_valid(const char *subject)
{
    size_t prefix;
    if (strncmp(subject, "app:", 4) == 0 || strncmp(subject, "bin:", 4) == 0)
        prefix = 4;
    else if (strncmp(subject, "path:", 5) == 0)
        prefix = 5;
    else
        return false;
    size_t len = strnlen(subject, AUDIO_MIC_SUBJECT_MAX);
    if (len <= prefix || len >= AUDIO_MIC_SUBJECT_MAX)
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

int mic_subject_of(const struct process *p, char *out)
{
    out[0] = '\0';
    char text[AUDIO_MIC_SUBJECT_MAX + FILE_PATH_MAX];
    if (p->net_app[0] != '\0') {
        ksnprintf(text, sizeof text, "app:%s", p->net_app);
    } else if (p->system_program) {
        const char *base = strrchr(p->path, '/');
        ksnprintf(text, sizeof text, "bin:%s", base != NULL ? base + 1 : p->path);
    } else {
        ksnprintf(text, sizeof text, "path:%s", p->path);
    }
    if (strlen(text) >= AUDIO_MIC_SUBJECT_MAX)
        return -ENAMETOOLONG;
    if (!mic_subject_valid(text))
        return -EINVAL;
    strlcpy(out, text, AUDIO_MIC_SUBJECT_MAX);
    return 0;
}

/* --------------------------------------------------- the file text -- */

size_t mic_format(const struct mic_entry *entries, size_t count, char *out, size_t size)
{
    size_t len = 0;
    if (size == 0)
        return 0;
    out[0] = '\0';
    len += ksnprintf(out + len, size - len, "%s", HEADER_LINE);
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

int mic_parse(const char *text, size_t length, struct mic_entry *out, size_t max, size_t *count)
{
    *count = 0;
    size_t header = strlen(HEADER_LINE);
    if (length < header || memcmp(text, HEADER_LINE, header) != 0)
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
        struct mic_entry e = { .used = true, .allowed = allowed };
        if (!parse_uid(uid_text, (size_t)(space - uid_text), &e.uid))
            return -EINVAL;
        size_t subject_len = n - (size_t)(space + 1 - line);
        if (subject_len == 0 || subject_len >= AUDIO_MIC_SUBJECT_MAX)
            return -EINVAL;
        memcpy(e.subject, space + 1, subject_len);
        e.subject[subject_len] = '\0';
        if (!mic_subject_valid(e.subject))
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

/* -------------------------------------------------- the table (lock) -- */

static struct mic_entry *entry_find(uint32_t uid, const char *subject)
{
    for (size_t i = 0; i < AUDIO_MIC_APPS_MAX; i++)
        if (table[i].used && table[i].uid == uid && strcmp(table[i].subject, subject) == 0)
            return &table[i];
    return NULL;
}

static struct mic_entry *entry_new(void)
{
    for (size_t i = 0; i < AUDIO_MIC_APPS_MAX; i++)
        if (!table[i].used)
            return &table[i];
    return NULL;
}

static struct quiet *quiet_find(uint32_t uid, const char *subject)
{
    for (size_t i = 0; i < QUIET_KEPT; i++)
        if (quiets[i].used && quiets[i].uid == uid && strcmp(quiets[i].subject, subject) == 0)
            return &quiets[i];
    return NULL;
}

/* A question ran out unanswered (or its window closed): the quiet time. */
static void quiet_after(uint32_t uid, const char *subject, uint64_t now)
{
    struct quiet *q = quiet_find(uid, subject);
    if (q == NULL) {
        q = &quiets[0];                         /* full: the soonest to end goes */
        for (size_t i = 0; i < QUIET_KEPT; i++) {
            if (!quiets[i].used) {
                q = &quiets[i];
                break;
            }
            if (quiets[i].until_ms < q->until_ms)
                q = &quiets[i];
        }
        memset(q, 0, sizeof *q);
        q->used = true;
        q->uid = uid;
        strlcpy(q->subject, subject, sizeof q->subject);
    }
    uint64_t wait = AUDIO_MIC_ASK_QUIET_MS;
    for (uint32_t i = 0; i < q->level && wait < QUIET_MAX_MS; i++)
        wait *= 2;
    if (wait > QUIET_MAX_MS)
        wait = QUIET_MAX_MS;
    q->until_ms = now + wait;
    q->level++;
}

/* Questions that ran out go, each starting its quiet time. */
static void expire(uint64_t now)
{
    for (size_t i = 0; i < AUDIO_MIC_QUESTIONS_MAX; i++) {
        struct question *q = &questions[i];
        if (q->used && now - q->asked_ms >= AUDIO_MIC_ASK_WAIT_MS) {
            quiet_after(q->uid, q->subject, now);
            q->used = false;
        }
    }
}

static struct question *question_of(uint32_t uid, const char *subject)
{
    for (size_t i = 0; i < AUDIO_MIC_QUESTIONS_MAX; i++)
        if (questions[i].used && questions[i].uid == uid &&
            strcmp(questions[i].subject, subject) == 0)
            return &questions[i];
    return NULL;
}

/* ------------------------------------------------------- the store -- */

/* Read the file once, when there is a store (save_mutex held). */
static void load_locked(void)
{
    if (loaded || !persist)
        return;
    char path[FILE_PATH_MAX];
    if (!security_store_path(path))
        return;                                 /* not yet: asked again later */
    void *data = NULL;
    size_t size = 0;
    int err = security_store_read(MIC_STORE_NAME, MIC_STORE_MAX, &data, &size);
    static struct mic_entry read[AUDIO_MIC_APPS_MAX];   /* save_mutex */
    size_t count = 0;
    if (err == 0) {
        int parsed = mic_parse(data, size, read, AUDIO_MIC_APPS_MAX, &count);
        unsigned settled;
        (void)security_store_settle(MIC_STORE_NAME, parsed == 0, &settled);
        if (parsed < 0) {
            unsigned number = 0;
            int aside = security_store_set_aside(MIC_STORE_NAME, &number);
            klog_warn("Microphone: the store's answers are damaged; %s, and every app will be "
                      "asked again", aside == 0 ? "kept aside" : "left where they are");
            count = 0;
        }
    } else if (err != -ENOENT) {
        /* Can't read it now: try again at the next look (nothing is
         * allowed meanwhile that the person didn't allow in this boot). */
        klog_warn("Microphone: the store's answers can't be read (%s); asked again later",
                  error_name(err));
        kfree(data);
        return;
    }
    kfree(data);
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    for (size_t i = 0; i < count; i++) {
        if (entry_find(read[i].uid, read[i].subject) != NULL)
            continue;                           /* this boot's answer wins */
        struct mic_entry *e = entry_new();
        if (e != NULL)
            *e = read[i];
    }
    spin_unlock_irqrestore(&mic_lock, flags);
    loaded = true;
}

static void ensure_loaded(void)
{
    if (__atomic_load_n(&loaded, __ATOMIC_ACQUIRE))
        return;
    mutex_lock(&save_mutex);
    load_locked();
    mutex_unlock(&save_mutex);
}

/* Write the table now (after a change). */
static void save(void)
{
    if (!persist)
        return;
    mutex_lock(&save_mutex);
    load_locked();
    static struct mic_entry copy[AUDIO_MIC_APPS_MAX];   /* save_mutex */
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    memcpy(copy, table, sizeof copy);
    spin_unlock_irqrestore(&mic_lock, flags);
    char *text = kmalloc(MIC_STORE_MAX);
    int err = -ENOMEM;
    if (text != NULL) {
        size_t len = mic_format(copy, AUDIO_MIC_APPS_MAX, text, MIC_STORE_MAX);
        err = security_store_replace(MIC_STORE_NAME, text, len);
        kfree(text);
    }
    mutex_unlock(&save_mutex);
    if (err == -ENOENT && !no_store_logged) {
        no_store_logged = true;
        klog_info("Microphone: no security store; the answers are kept until the machine "
                  "restarts");
    } else if (err < 0 && err != -ENOENT) {
        klog_warn("Microphone: the answers could not be saved (%s); they are kept until the "
                  "machine restarts", error_name(err));
    }
}

/* ---------------------------------------------------------- the calls -- */

/* Root and service accounts, and a subject that can't be held. */
static int fixed_rule(uint32_t uid, const char *subject, char *rule, size_t size)
{
    if (uid == 0) {
        ksnprintf(rule, size, "root's programs may record (the indicator shows them)");
        return AUDIO_MIC_ACCESS_ALLOWED;
    }
    if (uid < UID_USER) {
        ksnprintf(rule, size, "refused: a service account has no person to allow it");
        return AUDIO_MIC_ACCESS_REFUSED;
    }
    if (!mic_subject_valid(subject)) {
        ksnprintf(rule, size, "refused: this program's path is too long to be remembered");
        return AUDIO_MIC_ACCESS_REFUSED;
    }
    return 0;
}

enum audio_mic_access mic_access(uint32_t uid, const char *subject, uint32_t *quiet_ms,
                                 char *rule, size_t rule_size)
{
    *quiet_ms = 0;
    int fixed = fixed_rule(uid, subject, rule, rule_size);
    if (fixed != 0)
        return (enum audio_mic_access)fixed;
    ensure_loaded();
    uint64_t now = timer_uptime_ms();
    enum audio_mic_access access;
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    expire(now);
    const struct mic_entry *e = entry_find(uid, subject);
    const struct quiet *q = quiet_find(uid, subject);
    if (e != NULL) {
        access = e->allowed ? AUDIO_MIC_ACCESS_ALLOWED : AUDIO_MIC_ACCESS_DENIED;
    } else if (question_of(uid, subject) != NULL) {
        access = AUDIO_MIC_ACCESS_ASKING;
    } else if (q != NULL && q->until_ms > now) {
        access = AUDIO_MIC_ACCESS_QUIET;
        *quiet_ms = (uint32_t)(q->until_ms - now);
    } else {
        access = AUDIO_MIC_ACCESS_NOT_ASKED;
    }
    spin_unlock_irqrestore(&mic_lock, flags);
    switch (access) {
    case AUDIO_MIC_ACCESS_ALLOWED:
        ksnprintf(rule, rule_size, "you allowed it (Settings > Privacy > Microphone)");
        break;
    case AUDIO_MIC_ACCESS_DENIED:
        ksnprintf(rule, rule_size, "refused: you said no (Settings > Privacy > Microphone)");
        break;
    case AUDIO_MIC_ACCESS_ASKING:
        ksnprintf(rule, rule_size, "waiting: you are being asked");
        break;
    case AUDIO_MIC_ACCESS_QUIET:
        ksnprintf(rule, rule_size, "refused: asked lately with no answer; it may ask again "
                  "in %u s", (*quiet_ms + 999) / 1000);
        break;
    default:
        ksnprintf(rule, rule_size, "not asked yet: the program asks you first");
        break;
    }
    return access;
}

bool mic_allowed_now(uint32_t uid, const char *subject)
{
    if (uid == 0)
        return true;
    if (uid < UID_USER)
        return false;
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    const struct mic_entry *e = entry_find(uid, subject);
    bool allowed = e != NULL && e->allowed;
    spin_unlock_irqrestore(&mic_lock, flags);
    return allowed;
}

int mic_ask(uint32_t uid, const char *subject, int64_t pid, const char *program)
{
    char rule[96];
    int fixed = fixed_rule(uid, subject, rule, sizeof rule);
    if (fixed != 0)
        return -EPERM;                  /* root needs none; nobody else can */
    ensure_loaded();
    uint64_t now = timer_uptime_ms();
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    expire(now);
    const struct quiet *q = quiet_find(uid, subject);
    if (entry_find(uid, subject) != NULL) {
        err = -EALREADY;
    } else if (question_of(uid, subject) != NULL) {
        err = 0;                        /* the same question, still waiting */
    } else if (q != NULL && q->until_ms > now) {
        err = -EAGAIN;
    } else {
        struct question *slot = NULL;
        for (size_t i = 0; i < AUDIO_MIC_QUESTIONS_MAX && slot == NULL; i++)
            if (!questions[i].used)
                slot = &questions[i];
        if (slot == NULL) {
            err = -EBUSY;
        } else {
            memset(slot, 0, sizeof *slot);
            slot->used = true;
            slot->id = next_question++;
            if (next_question == 0)
                next_question = 1;
            slot->uid = uid;
            slot->pid = pid;
            slot->asked_ms = now;
            strlcpy(slot->subject, subject, sizeof slot->subject);
            strlcpy(slot->program, program, sizeof slot->program);
        }
    }
    spin_unlock_irqrestore(&mic_lock, flags);
    return err;
}

size_t mic_questions(uint32_t viewer, struct audio_mic_question *out, size_t max)
{
    size_t count = 0;
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    expire(now);
    for (size_t i = 0; i < AUDIO_MIC_QUESTIONS_MAX; i++) {
        const struct question *q = &questions[i];
        if (!q->used || (viewer != 0 && q->uid != viewer))
            continue;
        if (count < max) {
            struct audio_mic_question *e = &out[count];
            memset(e, 0, sizeof *e);
            e->id = q->id;
            e->uid = q->uid;
            e->pid = q->pid;
            e->asked_ns = q->asked_ms * 1000000ull;
            e->state = AUDIO_MIC_QUESTION_WAITING;
            strlcpy(e->subject, q->subject, sizeof e->subject);
            strlcpy(e->program, q->program, sizeof e->program);
        }
        count++;
    }
    spin_unlock_irqrestore(&mic_lock, flags);
    return count;
}

int mic_answer(uint32_t id, unsigned answer, uint32_t answerer)
{
    ensure_loaded();
    uint64_t now = timer_uptime_ms();
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    expire(now);
    struct question *q = NULL;
    for (size_t i = 0; i < AUDIO_MIC_QUESTIONS_MAX && q == NULL; i++)
        if (questions[i].used && questions[i].id == id)
            q = &questions[i];
    if (q == NULL) {
        err = -ENOENT;
    } else if (answerer != 0 && answerer != q->uid) {
        err = -EPERM;
    } else if (answer == AUDIO_MIC_NOT_NOW) {
        quiet_after(q->uid, q->subject, now);   /* as if nobody had answered */
        q->used = false;
        err = 1;                                /* nothing to save */
    } else {
        bool allow = answer == AUDIO_MIC_ALLOW;
        struct mic_entry *e = entry_find(q->uid, q->subject);
        if (e == NULL)
            e = entry_new();
        if (e == NULL) {
            err = -ENOSPC;
        } else {
            e->used = true;
            e->allowed = allow;
            e->uid = q->uid;
            strlcpy(e->subject, q->subject, sizeof e->subject);
            struct quiet *quiet = quiet_find(q->uid, q->subject);
            if (quiet != NULL)
                quiet->used = false;            /* an answer starts it over */
        }
        q->used = false;
    }
    spin_unlock_irqrestore(&mic_lock, flags);
    if (err == 0)
        save();
    return err == 1 ? 0 : err;
}

size_t mic_apps(uint32_t viewer, struct audio_mic_app *out, size_t max,
                bool (*in_use)(uint32_t uid, const char *subject))
{
    ensure_loaded();
    static struct mic_entry copy[AUDIO_MIC_APPS_MAX];
    static struct mutex copy_mutex = MUTEX_INIT(copy_mutex, "microphone apps");
    mutex_lock(&copy_mutex);
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    memcpy(copy, table, sizeof copy);
    spin_unlock_irqrestore(&mic_lock, flags);
    size_t count = 0;
    for (size_t i = 0; i < AUDIO_MIC_APPS_MAX; i++) {
        const struct mic_entry *e = &copy[i];
        if (!e->used || (viewer != 0 && e->uid != viewer))
            continue;
        if (count < max) {
            struct audio_mic_app *a = &out[count];
            memset(a, 0, sizeof *a);
            a->uid = e->uid;
            a->flags = (e->allowed ? AUDIO_MIC_APP_ALLOWED : 0) |
                       (in_use != NULL && in_use(e->uid, e->subject) ? AUDIO_MIC_APP_IN_USE : 0);
            strlcpy(a->subject, e->subject, sizeof a->subject);
        }
        count++;
    }
    mutex_unlock(&copy_mutex);
    return count;
}

int mic_set(uint32_t uid, const char *subject, bool deny)
{
    if (!mic_subject_valid(subject))
        return -EINVAL;
    ensure_loaded();
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    struct mic_entry *e = entry_find(uid, subject);
    if (!deny) {
        if (e == NULL)
            err = -ENOENT;
        else
            e->used = false;
    } else {
        if (e == NULL)
            e = entry_new();
        if (e == NULL) {
            err = -ENOSPC;
        } else {
            e->used = true;
            e->allowed = false;
            e->uid = uid;
            strlcpy(e->subject, subject, sizeof e->subject);
        }
    }
    spin_unlock_irqrestore(&mic_lock, flags);
    if (err == 0)
        save();
    return err;
}

void mic_test_reset(bool keep)
{
    mutex_lock(&save_mutex);
    uint64_t flags = spin_lock_irqsave(&mic_lock);
    memset(table, 0, sizeof table);
    memset(questions, 0, sizeof questions);
    memset(quiets, 0, sizeof quiets);
    spin_unlock_irqrestore(&mic_lock, flags);
    persist = keep;
    loaded = !keep;                     /* persisting again: read the file anew */
    mutex_unlock(&save_mutex);
}
