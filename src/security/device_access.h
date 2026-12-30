/*
 * device_access.h - who may use a privacy device (the microphone, the
 * camera): the person's answers, app by app, the questions waiting for
 * them, and the device's file in the security store.
 *
 * The microphone came first (docs/AUDIO.md "Who may record"); the camera
 * (docs/CAMERA.md "Who may use the camera") follows exactly the same
 * rules, so both are one piece of code with two instances: a struct
 * devaccess per device, made with DEVACCESS_INIT, each with its own
 * table, questions, quiet times, budgets, file and saver thread. Nothing
 * is shared between them: allowing an app the microphone says nothing
 * about the camera.
 *
 * A program counts as a SUBJECT the kernel can tell and the program
 * can't choose: its installed app ("app:NAME", the identity the hash rule
 * checked at its start - security/apps.h, process->net_app, and only
 * for the app's own image: a program an app started counts as itself),
 * else a program of the boot image ("bin:NAME"), else its path
 * ("path:/home/x/tool"). The person's answer is kept per account and
 * subject: allowed or denied. The table lives in memory and in the
 * security store's file for that device (store.c: only the security
 * service and the kernel may write there - root's programs included - so
 * no program can allow itself by editing a file).
 *
 * LOCKS: each instance's `lock` (a spinlock, a leaf) guards its table,
 * questions and quiet times; a driver may take it under its own lock to
 * check a stream again as it attaches (devaccess_allowed_now). Saving
 * and loading the file take `save_mutex`, never with `lock` held.
 */
#ifndef SECURITY_DEVICE_ACCESS_H
#define SECURITY_DEVICE_ACCESS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "sched/wait.h"

struct process;

/* The limits, the same for every device (abi/audio.h AUDIO_MIC_* and
 * abi/camera.h CAMERA_* repeat them for programs, checked below). */
#define DEVACCESS_SUBJECT_MAX           48      /* with its 0                */
#define DEVACCESS_APPS_MAX              64      /* remembered answers        */
#define DEVACCESS_QUESTIONS_MAX         8
#define DEVACCESS_APPS_PER_ACCOUNT      16      /* answers one account keeps */
#define DEVACCESS_QUESTIONS_PER_ACCOUNT 2       /* waiting at once           */
#define DEVACCESS_ASK_BUDGET            3       /* unanswered, then all wait */
#define DEVACCESS_ASK_WAIT_MS           120000u /* a question runs out       */
#define DEVACCESS_ASK_QUIET_MS          30000u  /* then: wait before asking  */
#define DEVACCESS_STORE_MAX             (8u * 1024)  /* 64 lines of ~70 bytes */

#define DEVACCESS_QUIET_KEPT            32
#define DEVACCESS_ASKERS_KEPT           16

/* The answers the question window gives (AUDIO_MIC_* and CAMERA_* use
 * the same numbers). */
#define DEVACCESS_DENY                  0u
#define DEVACCESS_ALLOW                 1u
#define DEVACCESS_NOT_NOW               2u

/* What decides for a program (AUDIO_MIC_ACCESS_* and CAMERA_ACCESS_*
 * use the same numbers). */
enum devaccess_access {
    DEVACCESS_ALLOWED = 1,
    DEVACCESS_DENIED,
    DEVACCESS_NOT_ASKED,
    DEVACCESS_ASKING,
    DEVACCESS_QUIET,
    DEVACCESS_REFUSED,
};

/* One remembered answer (also the store's line). */
struct devaccess_entry {
    bool     used;
    bool     allowed;
    uint32_t uid;
    char     subject[DEVACCESS_SUBJECT_MAX];
};

/* A waiting question, as devaccess_questions gives it. */
struct devaccess_question {
    uint32_t id;
    uint32_t uid;
    int64_t  pid;
    uint64_t asked_ms;
    char     subject[DEVACCESS_SUBJECT_MAX];
    char     program[40];
};

/* What makes one device's instance its own: its file and its words. */
struct devaccess_config {
    const char *store_name;     /* the file in the security store: "camera"     */
    const char *header_line;    /* its first line: "kovalen camera v1\n"         */
    const char *log_name;       /* the log's prefix: "Camera"                    */
    const char *use_words;      /* "record", "use the camera"                    */
    const char *place;          /* "Settings > Privacy > Camera"                 */
    const char *saver_name;     /* the saver thread's name: "camera store"       */
};

/* The instance (fields private to device_access.c). */
struct devaccess_row_quiet {
    bool     used;
    uint32_t uid;
    uint32_t level;
    uint64_t until_ms;
    char     subject[DEVACCESS_SUBJECT_MAX];
};
struct devaccess_row_asker {
    bool     used;
    uint32_t uid;
    uint32_t strikes;
    uint32_t level;
    uint64_t until_ms;
};
struct devaccess_row_question {
    bool     used;
    uint32_t id;
    uint32_t uid;
    int64_t  pid;
    uint64_t asked_ms;
    int64_t  shown_pid;
    int64_t  shown_by;
    char     subject[DEVACCESS_SUBJECT_MAX];
    char     program[40];
};
struct devaccess {
    const struct devaccess_config *config;
    struct spinlock lock;
    struct devaccess_entry table[DEVACCESS_APPS_MAX];
    struct devaccess_row_question questions[DEVACCESS_QUESTIONS_MAX];
    struct devaccess_row_quiet quiets[DEVACCESS_QUIET_KEPT];
    struct devaccess_row_asker askers[DEVACCESS_ASKERS_KEPT];
    uint32_t next_question;
    struct mutex save_mutex;
    bool     loaded;                    /* save_mutex                     */
    bool     persist;                   /* tests switch it off            */
    bool     no_store_logged;
    uint64_t last_write_ms;             /* save_mutex                     */
    uint64_t writes;                    /* save_mutex                     */
    struct devaccess_entry scratch[DEVACCESS_APPS_MAX];  /* save_mutex   */
    struct mutex copy_mutex;
    struct devaccess_entry copy[DEVACCESS_APPS_MAX];     /* copy_mutex   */
    struct spinlock saver_lock;
    struct wait_queue saver_wait;
    bool     save_wanted;               /* saver_lock                     */
    bool     saver_running;             /* saver_lock                     */
};

#define DEVACCESS_INIT(var, cfg) {                                           \
        .config = (cfg),                                                     \
        .lock = SPINLOCK_INIT("device access"),                             \
        .next_question = 1,                                                  \
        .save_mutex = MUTEX_INIT((var).save_mutex, "device access store"),   \
        .persist = true,                                                     \
        .copy_mutex = MUTEX_INIT((var).copy_mutex, "device access apps"),    \
        .saver_lock = SPINLOCK_INIT("device access saver"),                  \
        .saver_wait = WAIT_QUEUE_INIT((var).saver_wait, "device access saver"), \
    }

/* p's subject into out (DEVACCESS_SUBJECT_MAX bytes): 0, or -ENAMETOOLONG
 * (its path doesn't fit: it can't be remembered, so it can't be allowed)
 * or -EINVAL (a path with a control character). */
int  devaccess_subject_of(const struct process *p, char *out);
/* Is this a subject a table may hold ("app:", "bin:" or "path:", then
 * printable text that fits)? */
bool devaccess_subject_valid(const char *subject);

/* May `uid`'s program `subject` use the device? `rule` (at least 96
 * bytes) gets the words; *quiet_ms how long until it may ask again.
 * Loads the store first if it can (may sleep: not with a lock held). */
enum devaccess_access devaccess_check(struct devaccess *a, uint32_t uid, const char *subject,
                                      uint32_t *quiet_ms, char *rule, size_t rule_size);
/* The fast check (no load, no sleep; under the leaf lock alone). */
bool devaccess_allowed_now(struct devaccess *a, uint32_t uid, const char *subject);

/* Ask the person: 0 (a question waits, maybe one asked before),
 * -EALREADY (answered), -EAGAIN (quiet time), -EBUSY (the questions are
 * full, or the account's share), -EPERM (root needs no question, a
 * service account has no person). */
int  devaccess_ask(struct devaccess *a, uint32_t uid, const char *subject, int64_t pid,
                   const char *program);
/*
 * Can a question for account `uid` be put in front of anybody now (K663,
 * K699)? Only the session's desktop shows one (portalk), and only to the
 * person logged in there (devaccess_show): with nobody logged in, in a
 * text console session (no desktop) or for another account than the
 * person's, a question would wait DEVACCESS_ASK_WAIT_MS for nobody and
 * then make the program and its account wait the quiet times besides.
 * 0: it can (or `uid` is root or a service account, whose rules need no
 * question: devaccess_ask answers them); -EHOSTDOWN: refuse the question
 * at once, and `why` (may be NULL) gets the rule in words.
 * The syscalls ask this with the session's facts before devaccess_ask.
 */
int  devaccess_can_ask(uint32_t uid, bool logged_in, uint32_t person_uid, int64_t desktop_pid,
                       char *why, size_t why_size);
/* The questions `viewer` may see (root: all; else its own account's):
 * fills up to max, returns how many there are. Runs out old ones first. */
size_t devaccess_questions(struct devaccess *a, uint32_t viewer,
                           struct devaccess_question *out, size_t max);
/* The desktop `desktop_pid` shows question `id` in its portalk
 * `portalk_pid`: 0, -ENOENT, -EPERM (not `person_uid`'s), -EINVAL. */
int  devaccess_show(struct devaccess *a, uint32_t id, int64_t portalk_pid, int64_t desktop_pid,
                    uint32_t person_uid);
/* The window that answers: its pid and the desktop of now. */
struct devaccess_window {
    int64_t pid;
    int64_t desktop;
};
/* Question `id`'s answer (DEVACCESS_ALLOW, _DENY or _NOT_NOW), by
 * `answerer` (the question's account or root) from `window` (it must be
 * the one devaccess_show named, by that same desktop; NULL: the kernel
 * itself, for tests). 0, -ENOENT, -EPERM, -ENOSPC (nothing remembered). */
int  devaccess_answer(struct devaccess *a, uint32_t id, unsigned answer, uint32_t answerer,
                      const struct devaccess_window *window);
/* The remembered answers `viewer` may see into out (a copy of each row);
 * returns how many there are. */
size_t devaccess_apps(struct devaccess *a, uint32_t viewer, struct devaccess_entry *out,
                      size_t max);
/* Forget (deny false) or deny `uid`'s `subject`: 0, -EINVAL, -ENOENT
 * (forget: not remembered; deny: neither remembered nor asked about),
 * -ENOSPC. The caller checked who may and ends the subject's use.
 * `by_person`: the person's change (Settings), written before this
 * returns; false: a program denying itself, written paced (device_access.c,
 * WHEN IT IS WRITTEN, K669). Denying what is denied already writes
 * nothing. An answer (devaccess_answer) is always the person's: written
 * before it returns. */
int  devaccess_set(struct devaccess *a, uint32_t uid, const char *subject, bool deny,
                   bool by_person);

/* The store's text (pure; tested and fuzzed): format writes a table with
 * `header` as its first line, parse reads one - every line checked, the
 * whole refused (-EINVAL) if any line is wrong or the end is missing. */
size_t devaccess_format(const char *header, const struct devaccess_entry *entries, size_t count,
                        char *out, size_t size);
int    devaccess_parse(const char *header, const char *text, size_t length,
                       struct devaccess_entry *out, size_t max, size_t *count);

/* Tests: forget everything in memory; `persist` false keeps the store
 * file out of it until it is set back; the writes since boot; whether
 * one is still due. */
void     devaccess_test_reset(struct devaccess *a, bool persist);
uint64_t devaccess_test_writes(struct devaccess *a);
bool     devaccess_test_save_pending(struct devaccess *a);

#endif
