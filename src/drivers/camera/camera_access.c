/*
 * camera_access.c - who may use the camera: the camera's instance of the
 * privacy rules (security/device_access.c does the work, the same as for
 * the microphone; camera_access.h says what and why). This file turns
 * the instance's rows into the structures of abi/camera.h.
 */
#include "drivers/camera/camera_access.h"
#include "lib/string.h"
#include "lib/errno.h"

#define HEADER_LINE      "kovalen camera v1\n"

/* The ABI repeats the limits for programs: they must be the same. */
_Static_assert(CAMERA_SUBJECT_MAX == DEVACCESS_SUBJECT_MAX, "subject size");
_Static_assert(CAMERA_APPS_MAX == DEVACCESS_APPS_MAX, "answers kept");
_Static_assert(CAMERA_QUESTIONS_MAX == DEVACCESS_QUESTIONS_MAX, "questions");
_Static_assert(CAMERA_APPS_PER_ACCOUNT == DEVACCESS_APPS_PER_ACCOUNT, "answers per account");
_Static_assert(CAMERA_QUESTIONS_PER_ACCOUNT == DEVACCESS_QUESTIONS_PER_ACCOUNT,
               "questions per account");
_Static_assert(CAMERA_ASK_BUDGET == DEVACCESS_ASK_BUDGET, "budget");
_Static_assert(CAMERA_ASK_WAIT_MS == DEVACCESS_ASK_WAIT_MS, "question time");
_Static_assert(CAMERA_ASK_QUIET_MS == DEVACCESS_ASK_QUIET_MS, "quiet time");
_Static_assert(CAMERA_DENY == DEVACCESS_DENY && CAMERA_ALLOW == DEVACCESS_ALLOW &&
               CAMERA_NOT_NOW == DEVACCESS_NOT_NOW, "answers");
_Static_assert((int)CAMERA_ACCESS_ALLOWED == (int)DEVACCESS_ALLOWED &&
               (int)CAMERA_ACCESS_DENIED == (int)DEVACCESS_DENIED &&
               (int)CAMERA_ACCESS_NOT_ASKED == (int)DEVACCESS_NOT_ASKED &&
               (int)CAMERA_ACCESS_ASKING == (int)DEVACCESS_ASKING &&
               (int)CAMERA_ACCESS_QUIET == (int)DEVACCESS_QUIET &&
               (int)CAMERA_ACCESS_REFUSED == (int)DEVACCESS_REFUSED, "access");

static const struct devaccess_config cam_config = {
    .store_name = CAMERA_STORE_NAME,
    .header_line = HEADER_LINE,
    .log_name = "Camera",
    .use_words = "use the camera",
    .place = "Settings > Privacy > Camera",
    .saver_name = "camera store",
};

static struct devaccess cam = DEVACCESS_INIT(cam, &cam_config);

int cam_subject_of(const struct process *p, char *out)
{
    return devaccess_subject_of(p, out);
}

bool cam_subject_valid(const char *subject)
{
    return devaccess_subject_valid(subject);
}

enum camera_access cam_access(uint32_t uid, const char *subject, uint32_t *quiet_ms,
                              char *rule, size_t rule_size)
{
    return (enum camera_access)devaccess_check(&cam, uid, subject, quiet_ms, rule, rule_size);
}

bool cam_allowed_now(uint32_t uid, const char *subject)
{
    return devaccess_allowed_now(&cam, uid, subject);
}

int cam_ask(uint32_t uid, const char *subject, int64_t pid, const char *program)
{
    return devaccess_ask(&cam, uid, subject, pid, program);
}

size_t cam_questions(uint32_t viewer, struct camera_question *out, size_t max)
{
    struct devaccess_question rows[DEVACCESS_QUESTIONS_MAX];
    size_t want = max < DEVACCESS_QUESTIONS_MAX ? max : DEVACCESS_QUESTIONS_MAX;
    size_t count = devaccess_questions(&cam, viewer, rows, want);
    for (size_t i = 0; i < count && i < want; i++) {
        struct camera_question *e = &out[i];
        memset(e, 0, sizeof *e);
        e->id = rows[i].id;
        e->uid = rows[i].uid;
        e->pid = rows[i].pid;
        e->asked_ns = rows[i].asked_ms * 1000000ull;
        e->state = CAMERA_QUESTION_WAITING;
        strlcpy(e->subject, rows[i].subject, sizeof e->subject);
        strlcpy(e->program, rows[i].program, sizeof e->program);
    }
    return count;
}

int cam_show(uint32_t id, int64_t portalk_pid, int64_t desktop_pid, uint32_t person_uid)
{
    return devaccess_show(&cam, id, portalk_pid, desktop_pid, person_uid);
}

int cam_answer(uint32_t id, unsigned answer, uint32_t answerer,
               const struct devaccess_window *window)
{
    return devaccess_answer(&cam, id, answer, answerer, window);
}

size_t cam_apps(uint32_t viewer, struct camera_app *out, size_t max,
                bool (*in_use)(uint32_t uid, const char *subject))
{
    static struct devaccess_entry rows[DEVACCESS_APPS_MAX];     /* rows_mutex */
    static struct mutex rows_mutex = MUTEX_INIT(rows_mutex, "camera apps");
    size_t want = max < DEVACCESS_APPS_MAX ? max : DEVACCESS_APPS_MAX;
    mutex_lock(&rows_mutex);
    size_t count = devaccess_apps(&cam, viewer, rows, want);
    for (size_t i = 0; i < count && i < want; i++) {
        struct camera_app *a = &out[i];
        memset(a, 0, sizeof *a);
        a->uid = rows[i].uid;
        a->flags = (rows[i].allowed ? CAMERA_APP_ALLOWED : 0) |
                   (in_use != NULL && in_use(rows[i].uid, rows[i].subject) ?
                    CAMERA_APP_IN_USE : 0);
        strlcpy(a->subject, rows[i].subject, sizeof a->subject);
    }
    mutex_unlock(&rows_mutex);
    return count;
}

int cam_set(uint32_t uid, const char *subject, bool deny, bool by_person)
{
    return devaccess_set(&cam, uid, subject, deny, by_person);
}

size_t cam_format(const struct devaccess_entry *entries, size_t count, char *out, size_t size)
{
    return devaccess_format(HEADER_LINE, entries, count, out, size);
}

int cam_parse(const char *text, size_t length, struct devaccess_entry *out, size_t max,
              size_t *count)
{
    return devaccess_parse(HEADER_LINE, text, length, out, max, count);
}

void cam_test_reset(bool keep)
{
    devaccess_test_reset(&cam, keep);
}

uint64_t cam_test_writes(void)
{
    return devaccess_test_writes(&cam);
}

bool cam_test_save_pending(void)
{
    return devaccess_test_save_pending(&cam);
}
