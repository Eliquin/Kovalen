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
 * account cannot (-EPERM). With nobody logged in (the console before a
 * login, the kernel's tests) there is nobody to protect, and any program
 * may. Unlike SYS_POWER this is not tied to the foreground: the panel is
 * a background part of the desktop, and turning the sound down must work
 * whatever window is in front.
 *
 * THE MICROPHONE (abi/audio.h; drivers/audio/capture.c, mic_access.c):
 *   - CAPTURE_OPEN is decided by the person's answer for the caller's
 *     subject (mic_access); its handle has RIGHT_READ only (not sent on).
 *   - MIC_ANSWER only from the system's question window: /bin/portalk of
 *     the boot image, whose parent is the session's desktop, running as
 *     the person logged in, not an agent (rootrun_caller_allowed: the same
 *     facts as the root dialog's). Anyone else: -EPERM, before the
 *     question is even looked up.
 *   - MIC_SET (forget or deny) for the caller's own account (root: any),
 *     never "allow": only the window allows.
 *   - MIC_MUTE and CAPTURE_STOP follow the volume rule above: the person
 *     at the computer decides.
 *   - REPORT: root only, as the other diagnostics.
 * Agents never get here: SYS_AUDIO is not in an agent's lot
 * (security/agents.c), so an agent never records, asks or answers.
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

bool audio_may_change_volume(const struct cred *who)
{
    if (cred_is_root(who))
        return true;
    struct cred session;
    if (!session_user(NULL, 0, &session))
        return true;                            /* nobody is logged in */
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

static size_t fill_captures(void *list, size_t max)
{
    return capture_list(list, max);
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

static int64_t mic_info_call(uint64_t out)
{
    if (!user_range_ok(out, sizeof(struct audio_mic_info)))
        return -EFAULT;
    struct audio_mic_info info;
    memset(&info, 0, sizeof info);
    capture_mic_state(&info.flags, &info.streams, info.source, sizeof info.source);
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
    return mic_ask(who.uid, who.subject, who.pid, who.name);
}

/* The question window, and only it (THE MICROPHONE at the top). */
static int64_t mic_answer_call(uint64_t id, uint64_t allow)
{
    struct process *me = process_current();
    if (me == NULL)
        return -EPERM;
    struct cred caller = process_cred(me);
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    int err = rootrun_caller_allowed(me->system_program, me->path, process_parent_pid(me),
                                     session_desktop_pid(), &caller, logged_in,
                                     person_cred.uid);
    if (err < 0)
        return err;
    return mic_answer((uint32_t)id, (unsigned)allow, caller.uid);
}

static int64_t mic_set_call(uint64_t subject_user, uint64_t deny, uint64_t uid)
{
    struct cred me = process_cred(process_current());
    if (uid > UINT32_MAX || (!cred_is_root(&me) && uid != me.uid))
        return -EPERM;
    char subject[AUDIO_MIC_SUBJECT_MAX];
    long got = copy_string_from_user(subject, (const char *)subject_user, sizeof subject);
    if (got < 0)
        return got == -ENAMETOOLONG ? -EINVAL : got;
    int err = mic_set((uint32_t)uid, subject, deny == 1);
    if (err < 0)
        return err;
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
        return give_list(a, b, sizeof(struct audio_capture_entry), AUDIO_CAPTURE_STREAMS_MAX,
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
        if (!audio_may_change_volume(me))
            return -EPERM;
        return capture_set_mute(a == 1);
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
    default:
        return -EINVAL;
    }
}

int64_t sys_audio(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (op >= AUDIO_STREAM_WRITE && op <= AUDIO_STREAM_STATUS)
        return stream_op(op, a, b, c, d);
    struct cred me = process_cred(process_current());
    if (op >= AUDIO_CAPTURE_OPEN)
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
        return audio_play((const void *)a, (size_t)b, true);
    case AUDIO_STOP:
        if (a != 0 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return audio_stop();
    case AUDIO_FADE_OUT:
        if (b != 0 || c != 0 || d != 0 || a > AUDIO_FADE_MAX_MS)
            return -EINVAL;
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
