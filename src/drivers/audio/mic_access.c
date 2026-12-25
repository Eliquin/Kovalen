/*
 * mic_access.c - who may record: the microphone's instance of the
 * privacy rules (security/device_access.c does the work; mic_access.h
 * says what and why; docs/AUDIO.md "Who may record" is the whole picture:
 * the question window, Settings > Privacy > Microphone).
 *
 * The rules, the fairness between accounts, who answers and the paced
 * writes of the `microphone` file are described at the top of
 * device_access.c; they were written here first (December 2026) and
 * moved there when the camera came, which follows the same rules with
 * answers of its own. This file turns the instance's rows into the
 * structures of abi/audio.h.
 */
#include "drivers/audio/mic_access.h"
#include "lib/string.h"
#include "lib/errno.h"

#define HEADER_LINE      "kovalen microphone v1\n"

/* The ABI repeats the limits for programs: they must be the same. */
_Static_assert(AUDIO_MIC_SUBJECT_MAX == DEVACCESS_SUBJECT_MAX, "subject size");
_Static_assert(AUDIO_MIC_APPS_MAX == DEVACCESS_APPS_MAX, "answers kept");
_Static_assert(AUDIO_MIC_QUESTIONS_MAX == DEVACCESS_QUESTIONS_MAX, "questions");
_Static_assert(AUDIO_MIC_APPS_PER_ACCOUNT == DEVACCESS_APPS_PER_ACCOUNT, "answers per account");
_Static_assert(AUDIO_MIC_QUESTIONS_PER_ACCOUNT == DEVACCESS_QUESTIONS_PER_ACCOUNT,
               "questions per account");
_Static_assert(AUDIO_MIC_ASK_BUDGET == DEVACCESS_ASK_BUDGET, "budget");
_Static_assert(AUDIO_MIC_ASK_WAIT_MS == DEVACCESS_ASK_WAIT_MS, "question time");
_Static_assert(AUDIO_MIC_ASK_QUIET_MS == DEVACCESS_ASK_QUIET_MS, "quiet time");
_Static_assert(AUDIO_MIC_DENY == DEVACCESS_DENY && AUDIO_MIC_ALLOW == DEVACCESS_ALLOW &&
               AUDIO_MIC_NOT_NOW == DEVACCESS_NOT_NOW, "answers");
_Static_assert((int)AUDIO_MIC_ACCESS_ALLOWED == (int)DEVACCESS_ALLOWED &&
               (int)AUDIO_MIC_ACCESS_DENIED == (int)DEVACCESS_DENIED &&
               (int)AUDIO_MIC_ACCESS_NOT_ASKED == (int)DEVACCESS_NOT_ASKED &&
               (int)AUDIO_MIC_ACCESS_ASKING == (int)DEVACCESS_ASKING &&
               (int)AUDIO_MIC_ACCESS_QUIET == (int)DEVACCESS_QUIET &&
               (int)AUDIO_MIC_ACCESS_REFUSED == (int)DEVACCESS_REFUSED, "access");
_Static_assert(MIC_STORE_MAX == DEVACCESS_STORE_MAX, "store size");

static const struct devaccess_config mic_config = {
    .store_name = MIC_STORE_NAME,
    .header_line = HEADER_LINE,
    .log_name = "Microphone",
    .use_words = "record",
    .place = "Settings > Privacy > Microphone",
    .saver_name = "microphone store",
};

static struct devaccess mic = DEVACCESS_INIT(mic, &mic_config);

bool mic_subject_valid(const char *subject)
{
    return devaccess_subject_valid(subject);
}

int mic_subject_of(const struct process *p, char *out)
{
    return devaccess_subject_of(p, out);
}

size_t mic_format(const struct devaccess_entry *entries, size_t count, char *out, size_t size)
{
    return devaccess_format(HEADER_LINE, entries, count, out, size);
}

int mic_parse(const char *text, size_t length, struct devaccess_entry *out, size_t max,
              size_t *count)
{
    return devaccess_parse(HEADER_LINE, text, length, out, max, count);
}

enum audio_mic_access mic_access(uint32_t uid, const char *subject, uint32_t *quiet_ms,
                                 char *rule, size_t rule_size)
{
    return (enum audio_mic_access)devaccess_check(&mic, uid, subject, quiet_ms, rule, rule_size);
}

bool mic_allowed_now(uint32_t uid, const char *subject)
{
    return devaccess_allowed_now(&mic, uid, subject);
}

int mic_ask(uint32_t uid, const char *subject, int64_t pid, const char *program)
{
    return devaccess_ask(&mic, uid, subject, pid, program);
}

size_t mic_questions(uint32_t viewer, struct audio_mic_question *out, size_t max)
{
    struct devaccess_question rows[DEVACCESS_QUESTIONS_MAX];
    size_t want = max < DEVACCESS_QUESTIONS_MAX ? max : DEVACCESS_QUESTIONS_MAX;
    size_t count = devaccess_questions(&mic, viewer, rows, want);
    for (size_t i = 0; i < count && i < want; i++) {
        struct audio_mic_question *e = &out[i];
        memset(e, 0, sizeof *e);
        e->id = rows[i].id;
        e->uid = rows[i].uid;
        e->pid = rows[i].pid;
        e->asked_ns = rows[i].asked_ms * 1000000ull;
        e->state = AUDIO_MIC_QUESTION_WAITING;
        strlcpy(e->subject, rows[i].subject, sizeof e->subject);
        strlcpy(e->program, rows[i].program, sizeof e->program);
    }
    return count;
}

int mic_show(uint32_t id, int64_t portalk_pid, int64_t desktop_pid, uint32_t person_uid)
{
    return devaccess_show(&mic, id, portalk_pid, desktop_pid, person_uid);
}

int mic_answer(uint32_t id, unsigned answer, uint32_t answerer, const struct mic_window *window)
{
    struct devaccess_window w = { 0, 0 };
    if (window != NULL) {
        w.pid = window->pid;
        w.desktop = window->desktop;
    }
    return devaccess_answer(&mic, id, answer, answerer, window != NULL ? &w : NULL);
}

size_t mic_apps(uint32_t viewer, struct audio_mic_app *out, size_t max,
                bool (*in_use)(uint32_t uid, const char *subject))
{
    static struct devaccess_entry rows[DEVACCESS_APPS_MAX];     /* rows_mutex */
    static struct mutex rows_mutex = MUTEX_INIT(rows_mutex, "microphone apps");
    size_t want = max < DEVACCESS_APPS_MAX ? max : DEVACCESS_APPS_MAX;
    mutex_lock(&rows_mutex);
    size_t count = devaccess_apps(&mic, viewer, rows, want);
    for (size_t i = 0; i < count && i < want; i++) {
        struct audio_mic_app *a = &out[i];
        memset(a, 0, sizeof *a);
        a->uid = rows[i].uid;
        a->flags = (rows[i].allowed ? AUDIO_MIC_APP_ALLOWED : 0) |
                   (in_use != NULL && in_use(rows[i].uid, rows[i].subject) ?
                    AUDIO_MIC_APP_IN_USE : 0);
        strlcpy(a->subject, rows[i].subject, sizeof a->subject);
    }
    mutex_unlock(&rows_mutex);
    return count;
}

int mic_set(uint32_t uid, const char *subject, bool deny, bool by_person)
{
    return devaccess_set(&mic, uid, subject, deny, by_person);
}

void mic_test_reset(bool keep)
{
    devaccess_test_reset(&mic, keep);
}

uint64_t mic_test_writes(void)
{
    return devaccess_test_writes(&mic);
}

bool mic_test_save_pending(void)
{
    return devaccess_test_save_pending(&mic);
}
