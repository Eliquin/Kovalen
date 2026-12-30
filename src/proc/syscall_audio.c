/*
 * syscall_audio.c - SYS_AUDIO: sound for programs (abi/audio.h has the
 * operations, drivers/audio/audio.c does the work).
 *
 * As with every system call, each argument is checked before anything is
 * done: the op must exist, arguments an op doesn't use must be 0, the
 * volume 0..100, mute 0 or 1, a sample buffer whole frames and entirely in
 * the program's memory, a stream handle a handle of a stream (-EBADF).
 * The samples go straight from the program into the stream's buffer with
 * copy_from_user (a bad page there is -EFAULT, and nothing is queued).
 * Nothing waits but AUDIO_STREAM_DRAIN and a write with AUDIO_WRITE_WAIT,
 * and those can be interrupted (-EINTR) when the program is ended.
 *
 * Stream handles have RIGHT_WRITE only: they cannot be sent to another
 * program, because a stream counts as its program's (the per-program
 * volume, the list of programs that play).
 *
 * WHO MAY CHANGE THE VOLUME (audio_may_change_volume)
 * The volume belongs to the person at the computer, so: root, and every
 * program running as the logged-in account - the desktop's panel, a
 * terminal's `volume` command, a media player alike. A program of another
 * account cannot (-EPERM). With nobody logged in (before a login, after
 * a logout, a text console before its login) only root and the session's
 * login screen may (K976: it used to be anyone - the services, and a
 * program of the last person that ignored the logout's end, could turn
 * the sound, the backlight and the power policy as they liked). The same
 * rule decides the power policy (SYS_POWER_POLICY), the one legacy sound
 * (AUDIO_PLAY, STOP, FADE_OUT), stopping another program's microphone or
 * camera stream, whose recordings a program sees in the list, the exact
 * randomness figures (HWINFO_RANDOM) and SECURITY_RANDOM_FOLD. Unlike
 * SYS_POWER this is not tied to the foreground: the panel is a background
 * part of the desktop, and turning the sound down must work whatever
 * window is in front.
 *
 * THE MICROPHONE (abi/audio.h; drivers/audio/capture.c, mic_access.c):
 *   - CAPTURE_OPEN is decided by the person's answer for the caller's
 *     subject (mic_access); its handle has RIGHT_READ only (not sent on).
 *   - MIC_ANSWER only from the system's question window: /bin/portalk of
 *     the boot image, whose parent is the session's desktop, running as
 *     the person logged in, not an agent (rootrun_caller_allowed: the same
 *     facts as the root dialog's). Anyone else: -EPERM, before the
 *     question is even looked up.
 *     And only the portalk the desktop named for that question
 *     (MIC_SHOW, the desktop's alone; mic_answer checks the pair).
 *   - THE PERSON'S OWN (mic_person_program): un-muting (MIC_MUTE 0),
 *     forgetting an answer (MIC_SET b = 0) and denying another subject
 *     than the caller's own are taken only from Settings or portalk of
 *     the boot image, started by the session's desktop, as the person
 *     logged in, not an agent - the same facts as the root dialog's, for
 *     the two programs that speak for the person. A program of the
 *     person's own account is not the person: if it could un-mute or
 *     forget a "no", it could undo what the person chose. Every un-mute,
 *     forget and deny is in the security log (SECURITY_EVENT_MICROPHONE).
 *   - Anyone may make things safer: mute (MIC_MUTE 1), deny itself (its
 *     own subject and account), and CAPTURE_STOP (the volume rule above).
 *   - MIC_SET never allows: only the window allows.
 *   - REPORT: root only, as the other diagnostics.
 * Agents never get here: SYS_AUDIO is not in an agent's lot
 * (security/agents.c), so an agent never records, asks or answers; the
 * microphone's ops check it again (-EACCES).
 */
#include "proc/syscall_audio.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/object.h"
#include "session/session.h"
#include "drivers/audio/audio.h"
#include "drivers/audio/capture.h"
#include "drivers/audio/mic_access.h"
#include "session/rootrun.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "abi/audio.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "security/security.h"
#include "security/device_access.h"
#include "lib/kprintf.h"

bool audio_may_change_volume(const struct cred *who)
{
    if (cred_is_root(who))
        return true;
    struct cred session;
    if (!session_user(NULL, 0, &session)) {
        /* Nobody logged in (K976): the login screen alone, besides root.
         * `who` is the calling program's (every caller passes its own). */
        struct process *me = process_current();
        return me != NULL && session_is_login_screen(me->pid);
    }
    return session.uid == who->uid;
}

/* The stream behind `handle` (a new reference), or -EBADF. */
static int get_stream(uint64_t handle, struct kobject **out)
{
    uint32_t rights;
    return handle_get(&process_current()->handles, handle_from_user(handle),
                      KOBJECT_AUDIO_STREAM, RIGHT_WRITE, out, &rights);
}

static int64_t stream_open(uint64_t config_user)
{
    struct audio_stream_config config;
    if (!user_range_ok(config_user, sizeof config) ||
        copy_from_user(&config, (const void *)config_user, sizeof config) < 0)
        return -EFAULT;
    struct kobject *stream;
    int err = audio_stream_open(&config, &stream);
    if (err < 0)
        return err;
    /* Not RIGHT_TRANSFER: a stream is its program's (its volume, its
     * place in the list of programs that play). */
    int handle = handle_install(&process_current()->handles, stream, RIGHT_WRITE);
    kobject_put(stream);                    /* the handle holds its own */
    return handle;
}

/* The stream operations: a = the handle. */
static int64_t stream_op(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    /* Arguments first, the handle after: a bad argument is -EINVAL
     * whatever the handle. */
    switch (op) {
    case AUDIO_STREAM_WRITE:
        if (d & ~(uint64_t)AUDIO_WRITE_WAIT)
            return -EINVAL;
        if (c > 0 && !user_range_ok(b, c))
            return -EFAULT;
        break;
    case AUDIO_STREAM_PAUSE:
        if (b > 1 || c != 0 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_FLUSH:
        if (b > AUDIO_FADE_MAX_MS || c != 0 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_DRAIN:
        if (b > AUDIO_DRAIN_MAX_MS || c != 0 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_VOLUME:
        if (b > AUDIO_VOLUME_MAX || c > 1 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_STATUS:
        if (c != 0 || d != 0)
            return -EINVAL;
        if (!user_range_ok(b, sizeof(struct audio_stream_status)))
            return -EFAULT;
        break;
    default:
        return -EINVAL;
    }
    struct kobject *stream;
    int err = get_stream(a, &stream);
    if (err < 0)
        return err;
    int64_t result;
    switch (op) {
    case AUDIO_STREAM_WRITE:
        result = audio_stream_write(stream, (const void *)b, (size_t)c, (uint32_t)d, true);
        break;
    case AUDIO_STREAM_PAUSE:
        result = audio_stream_pause(stream, b == 1);
        break;
    case AUDIO_STREAM_FLUSH:
        result = audio_stream_flush(stream, (unsigned)b);
        break;
    case AUDIO_STREAM_DRAIN:
        result = audio_stream_drain(stream, b);
        break;
    case AUDIO_STREAM_VOLUME:
        result = audio_stream_set_volume(stream, (unsigned)b, c == 1);
        break;
    default: {                              /* AUDIO_STREAM_STATUS */
        struct audio_stream_status status;
        result = audio_stream_status(stream, &status);
        if (result == 0 && copy_to_user((void *)b, &status, sizeof status) < 0)
            result = -EFAULT;
        break;
    }
    }
    kobject_put(stream);
    return result;
}

static int64_t list_programs(uint64_t out, uint64_t max)
{
    if (max > AUDIO_PROGRAMS_MAX)
        max = AUDIO_PROGRAMS_MAX;           /* (there are never more) */
    if (max > 0 && !user_range_ok(out, max * sizeof(struct audio_program)))
        return -EFAULT;
    struct audio_program list[AUDIO_PROGRAMS_MAX];
    size_t count = audio_list_programs(list, (size_t)max);
    size_t filled = count < max ? count : (size_t)max;
    if (filled > 0 && copy_to_user((void *)out, list, filled * sizeof list[0]) < 0)
        return -EFAULT;
    return (int64_t)count;
}

/* --------------------------------------------------- the microphone -- */

static int get_capture(uint64_t handle, struct kobject **out)
{
    uint32_t rights;
    return handle_get(&process_current()->handles, handle_from_user(handle),
                      KOBJECT_AUDIO_CAPTURE, RIGHT_READ, out, &rights);
}

static int64_t capture_open_call(uint64_t config_user)
{
    struct audio_capture_config config;
    if (!user_range_ok(config_user, sizeof config) ||
        copy_from_user(&config, (const void *)config_user, sizeof config) < 0)
        return -EFAULT;
    struct capture_who who;
    capture_who_of(process_current(), &who);
    struct kobject *stream;
    int err = capture_open(&who, &config, &stream);
    if (err < 0)
        return err;
    /* Not RIGHT_TRANSFER: the person allowed THIS program. */
    int handle = handle_install(&process_current()->handles, stream, RIGHT_READ);
    kobject_put(stream);
    return handle;
}

static int64_t capture_op(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (op == AUDIO_CAPTURE_READ) {
        if (d & ~(uint64_t)AUDIO_READ_WAIT)
            return -EINVAL;
        if (c > 0 && !user_range_ok(b, c))
            return -EFAULT;
    } else {                                    /* AUDIO_CAPTURE_STATUS */
        if (c != 0 || d != 0)
            return -EINVAL;
        if (!user_range_ok(b, sizeof(struct audio_capture_status)))
            return -EFAULT;
    }
    struct kobject *stream;
    int err = get_capture(a, &stream);
    if (err < 0)
        return err;
    int64_t result;
    if (op == AUDIO_CAPTURE_READ) {
        result = capture_read(stream, (void *)b, (size_t)c, (uint32_t)d, true);
    } else {
        struct audio_capture_status status;
        result = capture_status(stream, &status);
        if (result == 0 && copy_to_user((void *)b, &status, sizeof status) < 0)
            result = -EFAULT;
    }
    kobject_put(stream);
    return result;
}

/* A list call: up to `max` entries of `size` bytes to `out`. */
static int64_t give_list(uint64_t out, uint64_t max, size_t size, size_t limit,
                         size_t (*fill)(void *list, size_t max))
{
    if (max > limit)
        max = limit;
    if (max > 0 && !user_range_ok(out, max * size))
        return -EFAULT;
    void *list = kzalloc(limit * size);
    if (list == NULL)
        return -ENOMEM;
    size_t count = fill(list, (size_t)max);
    size_t filled = count < max ? count : (size_t)max;
    int64_t result = (int64_t)count;
    if (filled > 0 && copy_to_user((void *)out, list, filled * size) < 0)
        result = -EFAULT;
    kfree(list);
    return result;
}

/* Who records: everything for root and the logged-in person (the
 * indicator must show every recording, whoever's); another account's
 * program sees only its own account's - which programs of the person's
 * record is none of its business (audit 7, K969). */
static size_t fill_captures(void *list, size_t max)
{
    (void)max;                          /* give_list cuts to it */
    struct cred me = process_cred(process_current());
    size_t count = capture_list(list, AUDIO_CAPTURE_LIST_MAX);
    if (audio_may_change_volume(&me))
        return count;
    struct audio_capture_entry *e = list;
    size_t seen = count < AUDIO_CAPTURE_LIST_MAX ? count : AUDIO_CAPTURE_LIST_MAX, kept = 0;
    for (size_t i = 0; i < seen; i++)
        if (e[i].uid == me.uid)
            e[kept++] = e[i];
    memset(&e[kept], 0, (seen - kept) * sizeof *e);
    return kept;
}

static size_t fill_questions(void *list, size_t max)
{
    struct cred me = process_cred(process_current());
    return mic_questions(cred_is_root(&me) ? 0 : me.uid, list, max);
}

static size_t fill_apps(void *list, size_t max)
{
    struct cred me = process_cred(process_current());
    return mic_apps(cred_is_root(&me) ? 0 : me.uid, list, max, capture_in_use);
}

int privacy_question_can_ask(uint32_t uid, char *why, size_t why_size)
{
    struct cred person;
    bool logged_in = session_user(NULL, 0, &person);
    return devaccess_can_ask(uid, logged_in, logged_in ? person.uid : 0,
                             session_desktop_pid(), why, why_size);
}

void privacy_not_asked_rule(uint32_t uid, char *rule, size_t size)
{
    char why[96];
    if (privacy_question_can_ask(uid, why, sizeof why) < 0)
        ksnprintf(rule, size, "not asked, and can't be: %s", why);
}

static int64_t mic_info_call(uint64_t out)
{
    if (!user_range_ok(out, sizeof(struct audio_mic_info)))
        return -EFAULT;
    struct audio_mic_info info;
    memset(&info, 0, sizeof info);
    capture_mic_state(&info.flags, &info.streams, info.source, sizeof info.source);
    capture_mic_seen(&info.opened, &info.last_ns);
    struct capture_who who;
    capture_who_of(process_current(), &who);
    if (who.kernel) {
        info.access = AUDIO_MIC_ACCESS_ALLOWED;
        strlcpy(info.rule, "the kernel itself", sizeof info.rule);
    } else if (who.subject_error < 0) {
        info.access = AUDIO_MIC_ACCESS_REFUSED;
        strlcpy(info.rule, "refused: this program's path is too long to be remembered",
                sizeof info.rule);
    } else {
        info.access = mic_access(who.uid, who.subject, &info.quiet_ms, info.rule,
                                 sizeof info.rule);
        if (info.access == AUDIO_MIC_ACCESS_NOT_ASKED)
            privacy_not_asked_rule(who.uid, info.rule, sizeof info.rule);
    }
    strlcpy(info.subject, who.subject, sizeof info.subject);
    return copy_to_user((void *)out, &info, sizeof info) < 0 ? -EFAULT : 0;
}

static int64_t mic_ask_call(void)
{
    struct capture_who who;
    capture_who_of(process_current(), &who);
    if (who.kernel || who.subject_error < 0)
        return -EPERM;
    uint32_t flags, streams;
    char source[32];
    capture_mic_state(&flags, &streams, source, sizeof source);
    if (!(flags & AUDIO_MIC_PRESENT))
        return -ENODEV;
    /* Nobody could see the question (K663): refused now, not after
     * AUDIO_MIC_ASK_WAIT_MS of waiting and a quiet time on top. */
    int reach = privacy_question_can_ask(who.uid, NULL, 0);
    if (reach < 0)
        return reach;
    return mic_ask(who.uid, who.subject, who.pid, who.name);
}

int mic_person_program(bool system_program, const char *path, int64_t parent_pid,
                       int64_t desktop_pid, const struct cred *cred, bool logged_in,
                       uint32_t person_uid)
{
    if (!system_program || (strcmp(path, "/bin/settings") != 0 && strcmp(path, "/bin/portalk") != 0))
        return -EPERM;                  /* not one of the person's two programs */
    if (desktop_pid == 0 || parent_pid != desktop_pid)
        return -EPERM;                  /* not started by the session's desktop */
    if (cred->agent != 0)
        return -EPERM;
    if (!logged_in || cred->uid != person_uid)
        return -EPERM;                  /* nobody logged in, or not the person */
    return 0;
}

/* mic_person_program for the calling process. */
static int person_caller(struct process *me)
{
    if (me == NULL)
        return -EPERM;
    struct cred caller = process_cred(me);
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    return mic_person_program(me->system_program, me->path, process_parent_pid(me),
                              session_desktop_pid(), &caller, logged_in, person_cred.uid);
}

/* The question window, and only the one shown for this question (THE
 * MICROPHONE at the top). */
static int64_t mic_answer_call(uint64_t id, uint64_t allow)
{
    struct process *me = process_current();
    if (me == NULL)
        return -EPERM;
    struct cred caller = process_cred(me);
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    int64_t desktop = session_desktop_pid();
    int err = rootrun_caller_allowed(me->system_program, me->path, process_parent_pid(me),
                                     desktop, &caller, logged_in, person_cred.uid);
    if (err < 0)
        return err;
    struct mic_window window = { process_pid(me), desktop };
    return mic_answer((uint32_t)id, (unsigned)allow, caller.uid, &window);
}

/* The desktop names the portalk it started for question `id`. */
static int64_t mic_show_call(uint64_t id, uint64_t pid)
{
    struct process *me = process_current();
    int64_t desktop = session_desktop_pid();
    if (me == NULL || desktop == 0 || process_pid(me) != desktop)
        return -EPERM;                  /* the session's desktop only */
    struct process *child = process_find((int64_t)pid);
    if (child == NULL)
        return -ESRCH;
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    struct cred c = process_cred(child);
    int err = rootrun_caller_allowed(child->system_program, child->path,
                                     process_parent_pid(child), desktop, &c, logged_in,
                                     person_cred.uid);
    process_put(child);
    if (err < 0)
        return -EINVAL;                 /* not the desktop's own portalk */
    return mic_show((uint32_t)id, (int64_t)pid, desktop, person_cred.uid);
}

static int64_t mic_mute_call(bool muted)
{
    struct process *me = process_current();
    if (!muted) {
        int err = person_caller(me);
        if (err < 0)
            return err;                 /* THE PERSON'S OWN */
    }
    int err = capture_set_mute(muted);
    if (err == 0 && !muted && me != NULL) {
        struct cred c = process_cred(me);
        security_event(SECURITY_EVENT_MICROPHONE, c.uid, process_pid(me), me->name,
                       "the microphone was un-muted (by %s)", me->path);
    }
    return err;
}

static int64_t mic_set_call(uint64_t subject_user, uint64_t deny, uint64_t uid)
{
    struct process *p = process_current();
    if (p == NULL)
        return -EPERM;
    struct cred me = process_cred(p);
    if (uid > UINT32_MAX)
        return -EINVAL;
    char subject[AUDIO_MIC_SUBJECT_MAX];
    long got = copy_string_from_user(subject, (const char *)subject_user, sizeof subject);
    if (got < 0)
        return got == -ENAMETOOLONG ? -EINVAL : got;
    if (!mic_subject_valid(subject))
        return -EINVAL;                 /* the argument first, as every call */
    /* Denying itself: any program. Everything else: the person's own. */
    char mine[AUDIO_MIC_SUBJECT_MAX];
    bool own = deny == 1 && uid == me.uid && mic_subject_of(p, mine) == 0 &&
               strcmp(mine, subject) == 0;
    if (!own) {
        int err = person_caller(p);
        if (err < 0)
            return err;
        if (uid != me.uid && !cred_is_root(&me))
            return -EPERM;              /* the person's own account only */
    }
    int err = mic_set((uint32_t)uid, subject, deny == 1, !own);    /* own: paced (K669) */
    if (err < 0)
        return err;
    if (!own)
        security_event(SECURITY_EVENT_MICROPHONE, me.uid, process_pid(p), p->name,
                       "%s %s's microphone answer for account %lu", deny == 1 ? "denied" : "forgot",
                       subject, (unsigned long)uid);
    int stopped = capture_stop_subject((uint32_t)uid, subject);
    if (stopped > 0)
        klog_info("Microphone: %s's permission was taken back; %d recording%s stopped",
                  subject, stopped, stopped == 1 ? "" : "s");
    return 0;
}

static int64_t report_call(uint64_t out, uint64_t size)
{
    struct cred me = process_cred(process_current());
    if (me.agent != 0)
        return -EACCES;
    if (!cred_is_root(&me))
        return -EPERM;
    if (size == 0 || size > AUDIO_REPORT_MAX)
        return -EINVAL;
    if (!user_range_ok(out, size))
        return -EFAULT;
    char *text;
    size_t length;
    int err = capture_report(&text, &length);
    if (err < 0)
        return err;
    size_t fits = length < size ? length : (size_t)size - 1;
    text[fits] = '\0';
    int64_t result = copy_to_user((void *)out, text, fits + 1) < 0 ? -EFAULT
                   : fits < length ? -ERANGE : (int64_t)length;
    kfree(text);
    return result;
}

/* The microphone's ops (op >= AUDIO_CAPTURE_OPEN). */
static int64_t mic_op(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                      const struct cred *me)
{
    if (me->agent != 0)
        return -EACCES;                 /* agents never record (security/agents.c) */
    switch (op) {
    case AUDIO_CAPTURE_OPEN:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return capture_open_call(a);
    case AUDIO_CAPTURE_READ:
    case AUDIO_CAPTURE_STATUS:
        return capture_op(op, a, b, c, d);
    case AUDIO_CAPTURE_LIST:
        if (c != 0 || d != 0)
            return -EINVAL;
        return give_list(a, b, sizeof(struct audio_capture_entry), AUDIO_CAPTURE_LIST_MAX,
                         fill_captures);
    case AUDIO_CAPTURE_STOP:
        if (b != 0 || c != 0 || d != 0 || (int64_t)a < 0)
            return -EINVAL;
        if (!audio_may_change_volume(me))
            return -EPERM;
        return capture_stop_pid((int64_t)a);
    case AUDIO_MIC_INFO:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return mic_info_call(a);
    case AUDIO_MIC_MUTE:
        if (a > 1 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return mic_mute_call(a == 1);
    case AUDIO_MIC_ASK:
        if (a != 0 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return mic_ask_call();
    case AUDIO_MIC_QUESTIONS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return give_list(a, b, sizeof(struct audio_mic_question), AUDIO_MIC_QUESTIONS_MAX,
                         fill_questions);
    case AUDIO_MIC_ANSWER:
        if (a == 0 || a > UINT32_MAX || b > AUDIO_MIC_NOT_NOW || c != 0 || d != 0)
            return -EINVAL;
        return mic_answer_call(a, b);
    case AUDIO_MIC_APPS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return give_list(a, b, sizeof(struct audio_mic_app), AUDIO_MIC_APPS_MAX, fill_apps);
    case AUDIO_MIC_SET:
        if (b > 1 || d != 0)
            return -EINVAL;
        return mic_set_call(a, b, c);
    case AUDIO_REPORT:
        if (c != 0 || d != 0)
            return -EINVAL;
        return report_call(a, b);
    case AUDIO_MIC_SHOW:
        if (a == 0 || a > UINT32_MAX || b == 0 || (int64_t)b < 0 || c != 0 || d != 0)
            return -EINVAL;
        return mic_show_call(a, b);
    default:
        return -EINVAL;
    }
}

int64_t sys_audio(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (op >= AUDIO_STREAM_WRITE && op <= AUDIO_STREAM_STATUS)
        return stream_op(op, a, b, c, d);
    struct cred me = process_cred(process_current());
    if (op >= AUDIO_CAPTURE_OPEN && op < AUDIO_OP_END)
        return mic_op(op, a, b, c, d, &me);
    switch (op) {
    case AUDIO_INFO: {
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        if (!user_range_ok(a, sizeof(struct audio_info)))
            return -EFAULT;
        /* Filled in even without a device (all zeros), so a bad pointer is
         * -EFAULT either way. */
        struct audio_info info;
        int err = audio_get_info(&info);
        if (copy_to_user((void *)a, &info, sizeof info) < 0)
            return -EFAULT;
        return err;
    }
    case AUDIO_SET_VOLUME:
        if (b != 0 || c != 0 || d != 0 || a > AUDIO_VOLUME_MAX)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_volume((unsigned)a);
    case AUDIO_SET_MUTE:
        if (b != 0 || c != 0 || d != 0 || a > 1)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_mute(a == 1);
    case AUDIO_PLAY:
        if (c != 0 || d != 0 || b % AUDIO_FRAME_BYTES != 0)
            return -EINVAL;
        if (b > 0 && !user_range_ok(a, b))
            return -EFAULT;
        /* The one shared legacy sound: the person's (or root's), as the
         * volume - another account's program can't cut it or play over
         * it (audit 7, K969). */
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_play((const void *)a, (size_t)b, true);
    case AUDIO_STOP:
        if (a != 0 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_stop();
    case AUDIO_FADE_OUT:
        if (b != 0 || c != 0 || d != 0 || a > AUDIO_FADE_MAX_MS)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_fade_out((unsigned)a);
    case AUDIO_STREAM_OPEN:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return stream_open(a);
    case AUDIO_PROGRAMS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return list_programs(a, b);
    case AUDIO_PROGRAM_VOLUME:
        if (b > AUDIO_VOLUME_MAX || c > 1 || d != 0 || (int64_t)a < 0)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_program_volume((int64_t)a, (unsigned)b, c == 1);
    default:
        return -EINVAL;
    }
}
