/*
 * syscall_input.c - keyboard and mouse events for programs.
 *
 * A program that wants raw input - a game, and in Stage 8 the window
 * manager - opens it with SYS_INPUT_OPEN. The handle is a kernel object
 * wrapping an input client (input/input.h) that has GRABBED the input:
 * from then on every key press and release and every mouse movement goes
 * to this program alone, the console gets nothing.
 *
 * WHO MAY
 * Only the foreground program, the one the user is looking at: a program
 * running in the background must not be able to steal - or spy on - the
 * keyboard. And only one at a time (-EBUSY).
 *
 * GIVING IT BACK
 * The grab ends when the handle is closed, which also happens when the
 * program exits or crashes. If a program hangs while holding it, the user
 * presses Ctrl+Alt+Backspace; the program's reads then fail with -EPIPE,
 * and it is BARRED (G8b H1): it and every program it started get -EPERM
 * from SYS_INPUT_OPEN until the person hands the foreground to something
 * else (the shell takes it back when the program ends, or starts the
 * next one; a new session starts its desktop). Before, a program could
 * simply open the input again a moment later - the desktop's own apps
 * too, once the desktop's grab was gone. The barred pid is in
 * owner record (INPUT_CONFIG_GET_OWNER: barred_pid), so a program can say why.
 * "Every program it started" is its INPUT FAMILY (K437, proc/process.h):
 * SYS_INPUT_OPEN marks the program and all it started before it grabs,
 * and children inherit the mark at spawn. Parent links alone are not
 * enough: a barred program could hand the foreground to its child and
 * end, and the child, re-parented to process 1, would no longer descend
 * from it while still in front. A program that left the family before
 * the grab can't be in front while the grab is held (the foreground only
 * moves on to the front program's own descendants, or back to whoever
 * handed it over), so the mark misses nothing that matters.
 * Pids are never reused (process.c: next_pid only grows), so a pid
 * names one program for the life of the boot.
 *
 * THE POINTER'S CONFIGURATION (SYS_INPUT_CONFIG)
 * Speed, left-handed buttons, scroll direction, key repeat and layout
 * belong to the person at the computer: root, and the FOREGROUND
 * program of the person logged in, may change them; with nobody logged
 * in, root only - except that the session's own login screen may switch
 * the LAYOUT then (K770: input_may_set_layout); nobody while the secure
 * screen or a lock holds the keyboard (input_may_configure; abi/input.h).
 * Anyone may read them.
 * The values are checked by the hub (input_config_valid), which also
 * limits how often the key repeat changes (-EAGAIN).
 *
 * WHY (K436)
 * The calls return only an error number; INPUT_CONFIG_EXPLAIN answers
 * which rule refused, as a stable number (INPUT_REASON_*) and in words,
 * from the same two checks the calls make (input_open_check,
 * input_may_configure), so the explanation can't drift from the rule.
 */
#include "proc/syscall_input.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "session/session.h"
#include "session/secure.h"
#include "abi/syscall.h"
#include "input/input.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Events moved per system call, through a buffer on the kernel stack. */
#define READ_CHUNK 16

struct input_handle {
    struct kobject      object;         /* first: see proc/object.h */
    struct input_client client;
    char                name[PROGRAM_NAME_MAX];
};

static void input_handle_destroy(struct kobject *object)
{
    struct input_handle *handle = (struct input_handle *)object;
    input_release(&handle->client);     /* in case it still holds it */
    kfree(handle);
}

/* The program closed its handle (or exited): give the input back now,
 * not only when the last reference goes - a thread blocked in a read
 * holds one, and must be woken up. */
static void input_handle_closed(struct kobject *object, uint32_t rights)
{
    (void)rights;
    input_release(&((struct input_handle *)object)->client);
}

static uint32_t input_handle_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    return input_poll(&((struct input_handle *)object)->client);
}

/* input.c announces changes under the client, which it knows; not under
 * this wrapper, which it doesn't. */
static const void *input_handle_poll_key(struct kobject *object)
{
    return &((struct input_handle *)object)->client;
}

static const struct kobject_ops input_handle_ops = {
    .destroy = input_handle_destroy,
    .handle_closed = input_handle_closed,
    .poll = input_handle_poll,
    .poll_key = input_handle_poll_key,
};

/* The words for each INPUT_REASON_* (abi/input.h). One table, so the
 * number a program switches on and the text a person reads can never
 * disagree (K436). Each fits INPUT_EXPLAIN_TEXT_MAX with its '\0'. */
static const char *const reason_texts[] = {
    [INPUT_REASON_ALLOWED] =
        "allowed: no rule refuses it now",
    [INPUT_REASON_NOT_FOREGROUND] =
        "not the foreground program: only the program the person is looking at "
        "(or one it started) may take or change the keyboard and mouse",
    [INPUT_REASON_BARRED] =
        "the person took the keyboard back from this program (Ctrl+Alt+Backspace); "
        "it may take it again once the foreground has been handed over",
    [INPUT_REASON_NOT_SECURE_SCREEN] =
        "only the kernel's secure screen may open the input on top",
    [INPUT_REASON_TAKEN] =
        "another program has the input already: one at a time",
    [INPUT_REASON_SECURE_OR_LOCKED] =
        "the secure screen or a locked session has the keyboard",
    [INPUT_REASON_NOBODY_LOGGED_IN] =
        "nobody is logged in: only root may change the keyboard and mouse "
        "(and the login screen the keyboard layout)",
    [INPUT_REASON_OTHER_ACCOUNT] =
        "only the person logged in, or root, may change the keyboard and mouse",
};
_Static_assert(sizeof reason_texts / sizeof reason_texts[0] == INPUT_REASON_OTHER_ACCOUNT + 1,
               "a text for every INPUT_REASON_*");

const char *input_reason_text(uint32_t reason)
{
    if (reason >= sizeof reason_texts / sizeof reason_texts[0])
        return "unknown reason";
    return reason_texts[reason];
}

int input_open_check(struct process *p, bool secure_screen, uint64_t *seen, uint32_t *reason)
{
    uint32_t unused;
    if (reason == NULL)
        reason = &unused;
    *reason = INPUT_REASON_ALLOWED;
    int64_t pid = process_pid(p);
    int64_t barred = input_barrier(seen);
    /* The secure screen is not in the foreground (the desktop is, under
     * it): it is let in because the kernel started it as that. */
    if (secure_screen) {
        if (!session_is_secure_screen(pid)) {
            *reason = INPUT_REASON_NOT_SECURE_SCREEN;
            return -EPERM;
        }
        return 0;
    }
    if (!process_in_foreground(p)) {
        *reason = INPUT_REASON_NOT_FOREGROUND;
        return -EPERM;
    }
    if (barred != 0 && process_in_input_family(p, barred)) {
        *reason = INPUT_REASON_BARRED;
        return -EPERM;
    }
    return 0;
}

static struct mutex handover_check_mutex = MUTEX_INIT(handover_check_mutex, "input hand-over check");

void input_foreground_handed_over(int64_t pid)
{
    int64_t barred = input_barrier(NULL);
    if (barred == 0)
        return;
    /* Decided by who holds the foreground NOW, not by `pid`, whom this
     * caller handed it to: this runs after the hand-over's lock, so two
     * hand-overs racing could check in the other order - one to the
     * barred program's own child, then a late check of an earlier one
     * to an outsider lifting the barrier while the barred family holds
     * the foreground (audit 7, K974). The last check reads the last
     * holder. */
    (void)pid;
    /* And the read, the decision and the unbar are one step against
     * other checks (fresh review of audit 7): otherwise a check could
     * read an old holder, a later hand-over's check keep the barrier,
     * and the first one lift it after. Checks run outside every
     * spinlock (after the hand-over's process_lock), so a mutex. */
    mutex_lock(&handover_check_mutex);
    pid = process_foreground(NULL);
    if (pid != 0) {
        struct process *p = process_find(pid);
        bool keep = p != NULL && process_in_input_family(p, barred);
        if (p != NULL)
            process_put(p);
        if (keep) {
            mutex_unlock(&handover_check_mutex);
            return;                     /* still the barred program's own */
        }
    }
    input_unbar(barred);
    mutex_unlock(&handover_check_mutex);
}

/* Serialises SYS_INPUT_OPEN's family mark ... settle (K437 review). */
static struct mutex family_open_mutex = MUTEX_INIT(family_open_mutex, "input family open");

INPUT_SYSCALL(sys_input_open)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if ((a1 & ~(uint64_t)(INPUT_OPEN_SECURE | INPUT_OPEN_MEDIA_KEYS)) != 0)
        return -EINVAL;
    bool on_top = (a1 & INPUT_OPEN_SECURE) != 0;
    struct process *self = process_current();
    uint64_t seen;
    int err = input_open_check(self, on_top, &seen, NULL);
    if (err < 0)
        return err;
    struct input_handle *handle = kzalloc(sizeof *handle);
    if (handle == NULL)
        return -ENOMEM;
    kobject_init(&handle->object, KOBJECT_INPUT, &input_handle_ops);
    strlcpy(handle->name, self->name, sizeof handle->name);
    input_client_init(&handle->client, handle->name);
    handle->client.owner_pid = process_pid(self);
    handle->client.owner_agent = process_cred(self).agent;
    handle->client.media_keys = (a1 & INPUT_OPEN_MEDIA_KEYS) != 0;

    if (on_top) {
        err = input_grab_secure(&handle->client);
    } else {
        /* Mark the program's family (K437, process.h) before the grab,
         * then check again: whatever left the family between the first
         * check and the mark (a child that ended, its own children
         * re-parented) could not have been in front then, and anything
         * that leaves it from now on carries the mark. The mark is only
         * pending until the grab's outcome is known: a failed open (the
         * input held by the program's parent, say) drops it, so it never
         * takes anything out of the family it was in (K437 review). One
         * open at a time does this, so one mark is out at once. */
        mutex_lock(&family_open_mutex);
        process_input_family_mark(self);
        err = input_open_check(self, false, &seen, NULL);
        /* The check and the grab are two steps: if Ctrl+Alt+Backspace
         * barred someone in between, check again (a few times at most:
         * each round needs a person pressing the keys). */
        if (err == 0)
            err = input_grab_unbarred(&handle->client, seen);
        for (int round = 0; err == -EAGAIN && round < 4; round++) {
            err = input_open_check(self, false, &seen, NULL);
            if (err == 0)
                err = input_grab_unbarred(&handle->client, seen);
        }
        if (err == -EAGAIN)
            err = -EBUSY;
        process_input_family_settle(self, err == 0);
        mutex_unlock(&family_open_mutex);
    }
    int result = err;
    if (err == 0) {
        result = handle_install(&self->handles, &handle->object, RIGHT_READ);
        if (result < 0)
            input_release(&handle->client);
    }
    kobject_put(&handle->object);       /* the handle has its own reference */
    return result;
}

INPUT_SYSCALL(sys_input_read)
{
    (void)a5;
    size_t max = (size_t)a3;
    if (max == 0)
        return 0;
    if (a3 > (1u << 20) || !user_range_ok(a2, max * sizeof(struct input_event)))
        return -EFAULT;
    if (max > READ_CHUNK)
        max = READ_CHUNK;

    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(a1), KOBJECT_INPUT,
                         RIGHT_READ, &object, NULL);
    if (err < 0)
        return err;
    struct input_handle *handle = (struct input_handle *)object;

    uint64_t deadline = a4 == 0 ? 0
                      : a4 == TIMEOUT_FOREVER ? WAIT_FOREVER
                      : timer_deadline_ms(a4);
    struct input_event events[READ_CHUNK];
    long count = input_read(&handle->client, events, max, deadline, true);
    if (count > 0 &&
        copy_to_user((void *)a2, events, (size_t)count * sizeof events[0]) < 0)
        count = -EFAULT;
    kobject_put(object);
    return count;
}

INPUT_SYSCALL(sys_input_state)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct input_state state;
    struct cred me = cred_current();
    input_get_state_for(&state, process_pid(process_current()), cred_is_root(&me));
    return copy_to_user((void *)a1, &state, sizeof state);
}

int input_may_configure(const struct cred *who, bool foreground, uint32_t *reason)
{
    uint32_t unused;
    if (reason == NULL)
        reason = &unused;
    *reason = INPUT_REASON_ALLOWED;
    if (input_secure_or_held()) {
        *reason = INPUT_REASON_SECURE_OR_LOCKED;
        return -EBUSY;
    }
    if (cred_is_root(who))
        return 0;
    struct cred session;
    if (!session_user(NULL, 0, &session)) {
        *reason = INPUT_REASON_NOBODY_LOGGED_IN;
        return -EPERM;
    }
    if (session.uid != who->uid) {
        *reason = INPUT_REASON_OTHER_ACCOUNT;
        return -EPERM;
    }
    if (!foreground) {
        *reason = INPUT_REASON_NOT_FOREGROUND;
        return -EPERM;
    }
    return 0;
}

int input_may_set_layout(const struct cred *who, bool foreground, bool login_screen,
                         uint32_t *reason)
{
    uint32_t why;
    int err = input_may_configure(who, foreground, &why);
    /* The one addition (K770): only when the plain rule refused because
     * nobody is logged in - never a -EBUSY (secure screen, lock) - and
     * only for the session's login screen, as `nobody` (the account the
     * session starts it with: a program that somehow had another account
     * and the login screen's pid is not let in), and in the foreground. */
    if (err == -EPERM && why == INPUT_REASON_NOBODY_LOGGED_IN && login_screen &&
        who->uid == UID_NOBODY && who->agent == 0 && foreground) {
        why = INPUT_REASON_ALLOWED;
        err = 0;
    }
    if (reason != NULL)
        *reason = why;
    return err;
}

/* The layout rule for program `p` as it is now (sys_input_config's
 * SET_LAYOUT and INPUT_EXPLAIN_SET_LAYOUT: one place, so the
 * explanation can't drift from the call). */
static int layout_check(struct process *p, uint32_t *reason)
{
    struct cred who = process_cred(p);
    return input_may_set_layout(&who, process_in_foreground(p),
                                session_is_login_screen(process_pid(p)), reason);
}

int input_explain_for(struct process *p, struct input_explain *io)
{
    if (io->reserved != 0)
        return -EINVAL;
    uint32_t reason = INPUT_REASON_ALLOWED;
    int result;
    switch (io->question) {
    case INPUT_EXPLAIN_OPEN:
    case INPUT_EXPLAIN_OPEN_SECURE: {
        bool on_top = io->question == INPUT_EXPLAIN_OPEN_SECURE;
        result = input_open_check(p, on_top, NULL, &reason);
        if (result == 0) {
            /* The rules let it in; the grab can still find the place
             * taken, as sys_input_open's would (input_grab_unbarred /
             * input_grab_secure: one grabber, one secure screen). */
            struct input_owner owner;
            input_get_owner(&owner, false);
            uint32_t taken = on_top ? INPUT_OWNER_SECURE : INPUT_OWNER_GRAB;
            if (owner.flags & taken) {
                result = -EBUSY;
                reason = INPUT_REASON_TAKEN;
            }
        }
        break;
    }
    case INPUT_EXPLAIN_CONFIGURE: {
        struct cred who = process_cred(p);
        result = input_may_configure(&who, process_in_foreground(p), &reason);
        break;
    }
    case INPUT_EXPLAIN_SET_LAYOUT:
        result = layout_check(p, &reason);
        break;
    default:
        return -EINVAL;
    }
    uint32_t question = io->question;
    memset(io, 0, sizeof *io);
    io->version = INPUT_EXPLAIN_VERSION;
    io->size = sizeof *io;
    io->question = question;
    io->result = result;
    io->reason = reason;
    strlcpy(io->text, input_reason_text(reason), sizeof io->text);
    return 0;
}

/*
 * The owner record as an agent sees it (K437; abi/input.h): what state
 * the input is in (the flags: grabbed, the secure screen, locked,
 * barred), but another program only as "someone": its pid, its agent
 * and the barred pid only when that program is one of this agent's own
 * (it may see its own programs anyway, SYS_PROCESS_LIST's rule), never a
 * name, and not the console's dropped count (it moves with the person's
 * typing). Enough for an agent to tell the person why it can't act on
 * the keyboard ("the screen is locked"), nothing about what else runs.
 */
static bool agent_owns_pid(int64_t pid, uint32_t agent)
{
    if (pid == 0)
        return false;
    struct process *p = process_find(pid);
    if (p == NULL)
        return false;
    bool own = process_cred(p).agent == agent;
    process_put(p);
    return own;
}

static void owner_for_agent(struct input_owner *owner, uint32_t agent)
{
    if (owner->agent != agent) {
        owner->pid = 0;
        owner->agent = 0;
    }
    if (!agent_owns_pid(owner->barred_pid, agent))
        owner->barred_pid = 0;
    memset(owner->name, 0, sizeof owner->name);
    owner->console_dropped = 0;
}

INPUT_SYSCALL(sys_input_config)
{
    if (a3 != 0 || a4 != 0 || a5 != 0)
        return -EINVAL;
    struct input_config config;
    switch (a1) {
    case INPUT_CONFIG_GET:
        input_get_config(&config);
        return copy_to_user((void *)a2, &config, sizeof config) < 0 ? -EFAULT : 0;
    case INPUT_CONFIG_SET: {
        if (copy_from_user(&config, (const void *)a2, sizeof config) < 0)
            return -EFAULT;
        if (!input_config_valid(&config))
            return -EINVAL;
        struct process *self = process_current();
        struct cred me = process_cred(self);
        int err = input_may_configure(&me, process_in_foreground(self), NULL);
        if (err < 0)
            return err;
        return input_set_config(&config);
    }
    case INPUT_CONFIG_GET_OWNER: {
        /* Who has the keyboard (G8b, abi/input.h): for anyone; the
         * program's name for root and the person logged in. */
        struct input_owner owner;
        struct cred me = cred_current();
        struct cred session;
        bool names = me.agent == 0 &&
                     (cred_is_root(&me) ||
                      (session_user(NULL, 0, &session) && session.uid == me.uid));
        input_get_owner(&owner, names);
        if (me.agent != 0)
            owner_for_agent(&owner, me.agent);
        return copy_to_user((void *)a2, &owner, sizeof owner) < 0 ? -EFAULT : 0;
    }
    case INPUT_CONFIG_EXPLAIN: {
        /* Which rule refuses this program (K436, abi/input.h): asked
         * after a refusal, answered by the same checks the calls make. */
        struct input_explain io;
        if (copy_from_user(&io, (const void *)a2, sizeof io) < 0)
            return -EFAULT;
        int err = input_explain_for(process_current(), &io);
        if (err < 0)
            return err;
        return copy_to_user((void *)a2, &io, sizeof io) < 0 ? -EFAULT : 0;
    }
    case INPUT_CONFIG_SET_LAYOUT: {
        char name[INPUT_LAYOUT_NAME_MAX];
        long n = copy_string_from_user(name, (const char *)a2, sizeof name);
        if (n == -ENAMETOOLONG)
            return -EINVAL;
        if (n < 0)
            return n;
        int err = layout_check(process_current(), NULL);
        if (err < 0)
            return err;
        return input_set_layout(name);
    }
    default:
        return -EINVAL;
    }
}
