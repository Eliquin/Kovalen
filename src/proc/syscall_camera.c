/*
 * syscall_camera.c - SYS_CAMERA: the camera for programs (abi/camera.h
 * has the operations and the rules; drivers/camera/camera.c does the
 * work, camera_access.c keeps the person's answers).
 *
 * As with every system call, each argument is checked before anything is
 * done: the op must exist, arguments an op doesn't use must be 0, buffers
 * entirely in the program's memory, a stream handle a handle of a camera
 * stream (-EBADF). Nothing waits but CAMERA_FRAME (at most
 * CAMERA_FRAME_WAIT_MAX_MS, and it can be interrupted when the program is
 * ended).
 *
 * WHO MAY DO WHAT (the microphone's rules, syscall_audio.c THE
 * MICROPHONE, with the camera's own answers):
 *   - AN AGENT NEVER GETS HERE: SYS_CAMERA is not in an agent's lot
 *     (security/agents.c); every op checks it again (-EACCES), INFO too -
 *     an agent learns nothing about the camera, and never its picture.
 *   - OPEN: the person's answer for the caller's subject (cam_access).
 *     Its handle and the buffer's have RIGHT_READ only: not sent on, and
 *     the pictures mapped read-only.
 *   - ANSWER: only from the system's question window (portalk of the
 *     boot image started by the session's desktop, as the person), and
 *     only the one the desktop named for that question (SHOW).
 *   - THE PERSON'S OWN (mic_person_program: Settings or portalk of the
 *     boot image, started by the session's desktop, as the person logged
 *     in, not an agent): turning the switch ON, forgetting an answer and
 *     denying another subject than the caller's own. Each is in the
 *     security log (SECURITY_EVENT_CAMERA).
 *   - Anyone may make things safer: turn the switch off, deny itself, and
 *     STOP (the volume rule: root or the person logged in).
 *   - REPORT: root only, as the other diagnostics.
 */
#include "proc/syscall_camera.h"
#include "proc/syscall_audio.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/object.h"
#include "session/session.h"
#include "session/rootrun.h"
#include "drivers/camera/camera.h"
#include "drivers/camera/camera_access.h"
#include "security/security.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "abi/camera.h"

static int get_stream(uint64_t handle, struct kobject **out)
{
    uint32_t rights;
    return handle_get(&process_current()->handles, handle_from_user(handle), KOBJECT_CAMERA,
                      RIGHT_READ, out, &rights);
}

static int64_t open_call(uint64_t config_user)
{
    struct camera_config config;
    if (!user_range_ok(config_user, sizeof config) ||
        copy_from_user(&config, (const void *)config_user, sizeof config) < 0)
        return -EFAULT;
    struct camera_who who;
    camera_who_of(process_current(), &who);
    struct kobject *stream;
    int err = camera_open(&who, &config, &stream);
    if (err < 0)
        return err;
    /* Not RIGHT_TRANSFER: the person allowed THIS program. */
    int handle = handle_install(&process_current()->handles, stream, RIGHT_READ);
    kobject_put(stream);
    return handle;
}

static int64_t buffer_call(uint64_t handle)
{
    struct kobject *stream;
    int err = get_stream(handle, &stream);
    if (err < 0)
        return err;
    struct kobject *shm;
    err = camera_buffer(stream, &shm);
    kobject_put(stream);
    if (err < 0)
        return err;
    /* RIGHT_READ alone: SYS_SHM_MAP maps it read-only, never writable. */
    int h = handle_install(&process_current()->handles, shm, RIGHT_READ);
    kobject_put(shm);
    return h;
}

static int64_t frame_call(uint64_t handle, uint64_t out, uint64_t timeout_ms)
{
    if (timeout_ms > CAMERA_FRAME_WAIT_MAX_MS)
        return -EINVAL;
    if (!user_range_ok(out, sizeof(struct camera_frame)))
        return -EFAULT;
    struct kobject *stream;
    int err = get_stream(handle, &stream);
    if (err < 0)
        return err;
    struct camera_frame frame;
    err = camera_frame(stream, (uint32_t)timeout_ms, &frame);
    kobject_put(stream);
    if (err < 0)
        return err;
    return copy_to_user((void *)out, &frame, sizeof frame) < 0 ? -EFAULT : 0;
}

static int64_t status_call(uint64_t handle, uint64_t out)
{
    if (!user_range_ok(out, sizeof(struct camera_status)))
        return -EFAULT;
    struct kobject *stream;
    int err = get_stream(handle, &stream);
    if (err < 0)
        return err;
    struct camera_status status;
    err = camera_status(stream, &status);
    kobject_put(stream);
    if (err < 0)
        return err;
    return copy_to_user((void *)out, &status, sizeof status) < 0 ? -EFAULT : 0;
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

static size_t fill_list(void *list, size_t max)
{
    return camera_list(list, max);
}

static size_t fill_questions(void *list, size_t max)
{
    struct cred me = process_cred(process_current());
    return cam_questions(cred_is_root(&me) ? 0 : me.uid, list, max);
}

static size_t fill_apps(void *list, size_t max)
{
    struct cred me = process_cred(process_current());
    return cam_apps(cred_is_root(&me) ? 0 : me.uid, list, max, camera_in_use);
}

static int64_t info_call(uint64_t out)
{
    if (!user_range_ok(out, sizeof(struct camera_info)))
        return -EFAULT;
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    struct camera_who who;
    camera_who_of(process_current(), &who);
    if (info.flags & CAMERA_OFF) {
        /* The switch decides before any answer (abi/camera.h). */
        info.access = CAMERA_ACCESS_REFUSED;
        strlcpy(info.rule, (info.flags & CAMERA_SWITCH_UNREAD) ?
                "refused: the camera switch can't be read yet, so the camera stays off" :
                "the camera is turned off (Settings > Privacy > Camera)", sizeof info.rule);
    } else if (who.kernel) {
        info.access = CAMERA_ACCESS_ALLOWED;
        strlcpy(info.rule, "the kernel itself", sizeof info.rule);
    } else if (who.subject_error < 0) {
        info.access = CAMERA_ACCESS_REFUSED;
        strlcpy(info.rule, "refused: this program's path is too long to be remembered",
                sizeof info.rule);
    } else {
        info.access = cam_access(who.uid, who.subject, &info.quiet_ms, info.rule,
                                 sizeof info.rule);
        if (info.access == CAMERA_ACCESS_NOT_ASKED)
            privacy_not_asked_rule(who.uid, info.rule, sizeof info.rule);
    }
    strlcpy(info.subject, who.subject, sizeof info.subject);
    return copy_to_user((void *)out, &info, sizeof info) < 0 ? -EFAULT : 0;
}

static int64_t ask_call(void)
{
    struct camera_who who;
    camera_who_of(process_current(), &who);
    if (who.kernel || who.subject_error < 0)
        return -EPERM;
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    if (!(info.flags & CAMERA_PRESENT))
        return -ENODEV;
    /* Nobody could see the question (K699, as the microphone's K663):
     * refused now, not after CAMERA_ASK_WAIT_MS of waiting. */
    int reach = privacy_question_can_ask(who.uid, NULL, 0);
    if (reach < 0)
        return reach;
    return cam_ask(who.uid, who.subject, who.pid, who.name);
}

/* mic_person_program (syscall_audio.c) for the calling process. */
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

static int64_t answer_call(uint64_t id, uint64_t answer)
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
    struct devaccess_window window = { process_pid(me), desktop };
    return cam_answer((uint32_t)id, (unsigned)answer, caller.uid, &window);
}

static int64_t show_call(uint64_t id, uint64_t pid)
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
    return cam_show((uint32_t)id, (int64_t)pid, desktop, person_cred.uid);
}

static int64_t switch_call(bool off)
{
    struct process *me = process_current();
    if (!off) {
        int err = person_caller(me);
        if (err < 0)
            return err;                 /* THE PERSON'S OWN */
    }
    int err = camera_set_off(off);
    if (err == 0 && !off && me != NULL) {
        struct cred c = process_cred(me);
        security_event(SECURITY_EVENT_CAMERA, c.uid, process_pid(me), me->name,
                       "the camera was turned on (by %s)", me->path);
    }
    return err;
}

static int64_t set_call(uint64_t subject_user, uint64_t deny, uint64_t uid)
{
    struct process *p = process_current();
    if (p == NULL)
        return -EPERM;
    struct cred me = process_cred(p);
    if (uid > UINT32_MAX)
        return -EINVAL;
    char subject[CAMERA_SUBJECT_MAX];
    long got = copy_string_from_user(subject, (const char *)subject_user, sizeof subject);
    if (got < 0)
        return got == -ENAMETOOLONG ? -EINVAL : got;
    if (!cam_subject_valid(subject))
        return -EINVAL;
    char mine[CAMERA_SUBJECT_MAX];
    bool own = deny == 1 && uid == me.uid && cam_subject_of(p, mine) == 0 &&
               strcmp(mine, subject) == 0;
    if (!own) {
        int err = person_caller(p);
        if (err < 0)
            return err;
        if (uid != me.uid && !cred_is_root(&me))
            return -EPERM;              /* the person's own account only */
    }
    int err = cam_set((uint32_t)uid, subject, deny == 1, !own);    /* own: paced (K669) */
    if (err < 0)
        return err;
    if (!own)
        security_event(SECURITY_EVENT_CAMERA, me.uid, process_pid(p), p->name,
                       "%s %s's camera answer for account %lu", deny == 1 ? "denied" : "forgot",
                       subject, (unsigned long)uid);
    if (camera_stop_subject((uint32_t)uid, subject) > 0)
        klog_info("Camera: %s's permission was taken back; its picture stopped", subject);
    return 0;
}

static int64_t report_call(uint64_t out, uint64_t size, const struct cred *me)
{
    if (!cred_is_root(me))
        return -EPERM;
    if (size == 0 || size > CAMERA_REPORT_MAX)
        return -EINVAL;
    if (!user_range_ok(out, size))
        return -EFAULT;
    char *text;
    size_t length;
    int err = camera_report(&text, &length);
    if (err < 0)
        return err;
    size_t fits = length < size ? length : (size_t)size - 1;
    text[fits] = '\0';
    int64_t result = copy_to_user((void *)out, text, fits + 1) < 0 ? -EFAULT
                   : fits < length ? -ERANGE : (int64_t)length;
    kfree(text);
    return result;
}

int64_t sys_camera(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    struct cred me = process_cred(process_current());
    if (me.agent != 0)
        return -EACCES;                 /* agents never get the camera */
    switch (op) {
    case CAMERA_INFO:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return info_call(a);
    case CAMERA_OPEN:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return open_call(a);
    case CAMERA_BUFFER:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return buffer_call(a);
    case CAMERA_FRAME:
        if (d != 0)
            return -EINVAL;
        return frame_call(a, b, c);
    case CAMERA_STATUS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return status_call(a, b);
    case CAMERA_LIST:
        if (c != 0 || d != 0)
            return -EINVAL;
        return give_list(a, b, sizeof(struct camera_entry), CAMERA_LIST_MAX, fill_list);
    case CAMERA_STOP:
        if (b != 0 || c != 0 || d != 0 || (int64_t)a <= 0)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return camera_stop_pid((int64_t)a);
    case CAMERA_SWITCH:
        if (a > 1 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return switch_call(a == 1);
    case CAMERA_ASK:
        if (a != 0 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return ask_call();
    case CAMERA_QUESTIONS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return give_list(a, b, sizeof(struct camera_question), CAMERA_QUESTIONS_MAX,
                         fill_questions);
    case CAMERA_ANSWER:
        if (a == 0 || a > UINT32_MAX || b > CAMERA_NOT_NOW || c != 0 || d != 0)
            return -EINVAL;
        return answer_call(a, b);
    case CAMERA_APPS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return give_list(a, b, sizeof(struct camera_app), CAMERA_APPS_MAX, fill_apps);
    case CAMERA_SET:
        if (b > 1 || d != 0)
            return -EINVAL;
        return set_call(a, b, c);
    case CAMERA_SHOW:
        if (a == 0 || a > UINT32_MAX || b == 0 || (int64_t)b < 0 || c != 0 || d != 0)
            return -EINVAL;
        return show_call(a, b);
    case CAMERA_REPORT:
        if (c != 0 || d != 0)
            return -EINVAL;
        return report_call(a, b, &me);
    default:
        return -EINVAL;
    }
}
