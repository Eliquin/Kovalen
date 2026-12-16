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
 * Pids are never reused (process.c: next_pid only grows), so a pid
 * names one program for the life of the boot.
 *
 * THE POINTER'S CONFIGURATION (SYS_INPUT_CONFIG)
 * Speed, left-handed buttons, scroll direction, key repeat and layout
 * belong to the person at the computer: root, and the FOREGROUND
 * program of the person logged in, may change them; with nobody logged
 * in, root only; nobody while the secure screen or a lock holds the
 * keyboard (input_may_configure; abi/input.h). Anyone may read them.
 * The values are checked by the hub (input_config_valid), which also
 * limits how often the key repeat changes (-EAGAIN).
 */
#include "proc/syscall_input.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "session/session.h"
#include "session/secure.h"
#include "abi/syscall.h"
#include "input/input.h"
#include "drivers/timer.h"
#include "sched/wait.h"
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

int input_open_check(struct process *p, bool secure_screen, uint64_t *seen, const char **why)
{
    const char *unused;
    if (why == NULL)
        why = &unused;
    *why = "";
    int64_t pid = process_pid(p);
    int64_t barred = input_barrier(seen);
    /* The secure screen is not in the foreground (the desktop is, under
     * it): it is let in because the kernel started it as that. */
    if (secure_screen) {
        if (!session_is_secure_screen(pid)) {
            *why = "only the kernel's secure screen may open the input on top";
            return -EPERM;
        }
        return 0;
    }
    if (!process_in_foreground(p)) {
        *why = "not the foreground program: only the program the person is looking at "
               "may take the keyboard";
        return -EPERM;
    }
    if (barred != 0 && (pid == barred || process_descends_from(p, barred))) {
        *why = "the person took the keyboard back from this program (Ctrl+Alt+Backspace); "
               "it may take it again once the foreground has been handed over";
        return -EPERM;
    }
    return 0;
}

void input_foreground_handed_over(int64_t pid)
{
    int64_t barred = input_barrier(NULL);
    if (barred == 0)
        return;
    if (pid != 0) {
        struct process *p = process_find(pid);
        bool keep = p != NULL && (pid == barred || process_descends_from(p, barred));
        if (p != NULL)
            process_put(p);
        if (keep)
            return;                     /* still the barred program's own */
    }
    input_unbar(barred);
}

INPUT_SYSCALL(sys_input_open)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if ((a1 & ~(uint64_t)INPUT_OPEN_SECURE) != 0)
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

    if (on_top) {
        err = input_grab_secure(&handle->client);
    } else {
        /* The check and the grab are two steps: if Ctrl+Alt+Backspace
         * barred someone in between, check again (a few times at most:
         * each round needs a person pressing the keys). */
        err = input_grab_unbarred(&handle->client, seen);
        for (int round = 0; err == -EAGAIN && round < 4; round++) {
            err = input_open_check(self, false, &seen, NULL);
            if (err == 0)
                err = input_grab_unbarred(&handle->client, seen);
        }
        if (err == -EAGAIN)
            err = -EBUSY;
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

int input_may_configure(const struct cred *who, bool foreground, const char **why)
{
    const char *unused;
    if (why == NULL)
        why = &unused;
    *why = "";
    if (input_secure_or_held()) {
        *why = "the secure screen or a locked session has the keyboard";
        return -EBUSY;
    }
    if (cred_is_root(who))
        return 0;
    struct cred session;
    if (!session_user(NULL, 0, &session)) {
        *why = "nobody is logged in: only root may change the keyboard and mouse";
        return -EPERM;
    }
    if (session.uid != who->uid) {
        *why = "only the person logged in, or root, may change the keyboard and mouse";
        return -EPERM;
    }
    if (!foreground) {
        *why = "only the foreground program may change the keyboard and mouse";
        return -EPERM;
    }
    return 0;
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
        bool names = cred_is_root(&me) ||
                     (session_user(NULL, 0, &session) && session.uid == me.uid);
        input_get_owner(&owner, names);
        return copy_to_user((void *)a2, &owner, sizeof owner) < 0 ? -EFAULT : 0;
    }
    case INPUT_CONFIG_SET_LAYOUT: {
        char name[INPUT_LAYOUT_NAME_MAX];
        long n = copy_string_from_user(name, (const char *)a2, sizeof name);
        if (n == -ENAMETOOLONG)
            return -EINVAL;
        if (n < 0)
            return n;
        struct process *self = process_current();
        struct cred me = process_cred(self);
        int err = input_may_configure(&me, process_in_foreground(self), NULL);
        if (err < 0)
            return err;
        return input_set_layout(name);
    }
    default:
        return -EINVAL;
    }
}
