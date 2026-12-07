/*
 * secure_test.c - the secure screen's kernel side (session/secure.c,
 * input/input.c; docs/SERVICES.md section 14):
 *   - Ctrl+Alt+Del reaches no program, only the session's handler;
 *   - the secure screen's input goes over the desktop's grab, which gets
 *     nothing until it ends - and then INPUT_EVENT_EXPOSE;
 *   - a locked session's hold gives the input to nobody between two
 *     secure screens; Ctrl+Alt+Backspace does nothing then;
 *   - the rescue console takes everything back;
 *   - only the secure screen may unlock or ask why it runs; only the
 *     desktop or it may lock (and, in syscalltest, only it may open the
 *     screen and the input with the secure flags).
 * The secure screen drawn over a real desktop, the lock and the respawn
 * after a crash run end to end in tests/secure-screen-test.sh.
 */
#include "test/ktest.h"
#include "session/secure.h"
#include "session/session.h"
#include "input/input.h"
#include "input/tty.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "abi/syscall.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "proc/process.h"

static int attentions;
static input_attention_fn saved_handler;

static void count_attention(void)
{
    attentions++;
}

static long take(struct input_client *c, struct input_event *out, size_t max)
{
    return input_read(c, out, max, 0, false);
}

static void press(uint16_t key)
{
    input_report_key(key, true);
}

static void release(uint16_t key)
{
    input_report_key(key, false);
}

static void ctrl_alt(uint16_t key)
{
    press(KEY_LEFT_CTRL);
    press(KEY_LEFT_ALT);
    press(key);
    release(key);
    release(KEY_LEFT_ALT);
    release(KEY_LEFT_CTRL);
}

struct clients {
    struct input_client *desktop, *secure;
    struct input_event *ev;
};

static bool clients_make(struct clients *c)
{
    c->desktop = kzalloc(sizeof *c->desktop);
    c->secure = kzalloc(sizeof *c->secure);
    c->ev = kmalloc(32 * sizeof *c->ev);
    if (c->desktop == NULL || c->secure == NULL || c->ev == NULL)
        return false;
    input_reset_state();
    input_client_init(c->desktop, "ktest desktop");
    input_client_init(c->secure, "ktest secure screen");
    attentions = 0;
    saved_handler = input_set_attention_handler(count_attention);
    return true;
}

static void clients_free(struct clients *c)
{
    input_secure_hold(false);
    if (c->secure != NULL)
        input_release(c->secure);
    if (c->desktop != NULL)
        input_release(c->desktop);
    input_set_attention_handler(saved_handler);
    input_reset_state();
    tty_discard_input();
    kfree(c->desktop);
    kfree(c->secure);
    kfree(c->ev);
}

KTEST(secure_attention_key_reaches_no_program)
{
    struct clients c;
    bool ok = clients_make(&c);
    KCHECK(ok);
    if (!ok)
        goto out;
    KCHECK(key_is_secure_attention(KEY_DELETE, true, MOD_LEFT_CTRL | MOD_LEFT_ALT));
    KCHECK(key_is_secure_attention(KEY_DELETE, true, MOD_RIGHT_CTRL | MOD_LEFT_ALT |
                                                     MOD_LEFT_SHIFT));
    KCHECK(!key_is_secure_attention(KEY_DELETE, false, MOD_LEFT_CTRL | MOD_LEFT_ALT));
    KCHECK(!key_is_secure_attention(KEY_DELETE, true, MOD_LEFT_CTRL));
    KCHECK(!key_is_secure_attention(KEY_BACKSPACE, true, MOD_LEFT_CTRL | MOD_LEFT_ALT));

    KCHECK_EQ(input_grab(c.desktop), 0);
    ctrl_alt(KEY_DELETE);
    /* Ctrl and Alt, down and up: never Delete, pressed or released. */
    long n = take(c.desktop, c.ev, 32);
    KCHECK_EQ(n, 4);
    for (long i = 0; i < n; i++)
        KCHECK(c.ev[i].key != KEY_DELETE);
    KCHECK_EQ(attentions, 1);
    /* Delete alone is an ordinary key. */
    press(KEY_DELETE);
    release(KEY_DELETE);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 2);
    KCHECK_EQ(c.ev[0].key, KEY_DELETE);
    KCHECK_EQ(attentions, 1);
out:
    clients_free(&c);
}

KTEST(secure_screen_input_goes_over_the_desktop)
{
    struct clients c;
    bool ok = clients_make(&c);
    KCHECK(ok);
    if (!ok)
        goto out;
    KCHECK_EQ(input_grab(c.desktop), 0);
    KCHECK_EQ(input_grab_secure(c.desktop), -EBUSY);     /* not the grabber itself */
    KCHECK_EQ(input_grab_secure(c.secure), 0);
    KCHECK(input_secure_active());
    KCHECK_EQ(input_grab_secure(c.desktop), -EBUSY);     /* one at a time */

    press(KEY_A);
    release(KEY_A);
    KCHECK_EQ(take(c.secure, c.ev, 32), 2);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);

    /* Ctrl+Alt+Del: a note for the secure screen, still no key. */
    ctrl_alt(KEY_DELETE);
    long n = take(c.secure, c.ev, 32);
    int notes = 0;
    for (long i = 0; i < n; i++) {
        KCHECK(c.ev[i].key != KEY_DELETE);
        if (c.ev[i].type == INPUT_EVENT_ATTENTION)
            notes++;
    }
    KCHECK_EQ(notes, 1);
    KCHECK_EQ(attentions, 1);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);

    /* Ctrl+Alt+Backspace takes nothing from anyone while it is up. */
    ctrl_alt(KEY_BACKSPACE);
    KCHECK(input_secure_active());
    KCHECK(take(c.secure, c.ev, 32) > 0);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);
    struct input_state state;
    input_get_state(&state);
    KCHECK(state.grabbed != 0);

    /* It ends: the desktop is told to draw again, and has the keys. */
    input_release(c.secure);
    KCHECK(!input_secure_active());
    KCHECK_EQ(take(c.desktop, c.ev, 32), 1);
    KCHECK_EQ(c.ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 2);
    KCHECK_EQ(c.ev[0].key, KEY_B);
out:
    clients_free(&c);
}

KTEST(locked_session_gives_the_input_to_nobody_between_secure_screens)
{
    struct clients c;
    bool ok = clients_make(&c);
    KCHECK(ok);
    if (!ok)
        goto out;
    KCHECK_EQ(input_grab(c.desktop), 0);
    input_secure_hold(true);
    press(KEY_A);
    release(KEY_A);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);
    /* Not even the emergency exit: the desktop keeps its grab. */
    ctrl_alt(KEY_BACKSPACE);
    struct input_state state;
    input_get_state(&state);
    KCHECK(state.grabbed != 0);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);

    /* A secure screen comes and goes (a crash): still nothing for the
     * desktop, and no EXPOSE - it is still covered. */
    KCHECK_EQ(input_grab_secure(c.secure), 0);
    press(KEY_C);
    release(KEY_C);
    KCHECK_EQ(take(c.secure, c.ev, 32), 2);
    input_release(c.secure);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);
    press(KEY_D);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);
    release(KEY_D);

    /* Unlocked: EXPOSE, then the keys again. */
    input_secure_hold(false);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 1);
    KCHECK_EQ(c.ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_E);
    release(KEY_E);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 2);
out:
    clients_free(&c);
}

KTEST(rescue_takes_the_input_from_the_secure_screen_too)
{
    struct clients c;
    bool ok = clients_make(&c);
    KCHECK(ok);
    if (!ok)
        goto out;
    KCHECK_EQ(input_grab(c.desktop), 0);
    KCHECK_EQ(input_grab_secure(c.secure), 0);
    input_secure_hold(true);
    KCHECK(input_revoke_grab());
    KCHECK(!input_secure_active());
    KCHECK_EQ(take(c.secure, c.ev, 32), -EPIPE);
    KCHECK_EQ(take(c.desktop, c.ev, 32), -EPIPE);
    struct input_state state;
    input_get_state(&state);
    KCHECK_EQ(state.grabbed, 0);
    /* And the hold is gone: a new grab gets keys at once. */
    input_release(c.desktop);
    input_client_init(c.desktop, "ktest desktop again");
    KCHECK_EQ(input_grab(c.desktop), 0);
    press(KEY_A);
    release(KEY_A);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 2);
out:
    clients_free(&c);
}

KTEST(only_the_secure_screen_may_unlock)
{
    /* This test thread is no process: not the desktop, not the secure
     * screen. */
    struct login_info info;
    KCHECK(!session_is_secure_screen(0));
    KCHECK(!session_locked());
    KCHECK_EQ(session_lock(0), -EPERM);
    KCHECK_EQ(session_unlock(0, "toor"), -EPERM);
    KCHECK_EQ(session_secure_info(0, &info), -EPERM);
    KCHECK_EQ(session_sys_login(LOGIN_UNLOCK, NULL, "toor", NULL), -EPERM);
    KCHECK_EQ(session_sys_login(LOGIN_LOCK, NULL, NULL, NULL), -EPERM);
    KCHECK_EQ(session_sys_login(LOGIN_SECURE_INFO, NULL, NULL, &info), -EPERM);
    KCHECK(!session_locked());
}

KTEST(locked_session_stays_covered_while_its_secure_screen_crashes)
{
    /* A secure screen that crashes at once, again and again: each time
     * the kernel starts another, the desktop's input stays held, and the
     * third crash within a minute ends the session rather than show it. */
    struct clients c;
    bool ok = clients_make(&c);
    KCHECK(ok);
    if (!ok)
        goto out;
    static const char *const crash[] = { "crashme", "ud2" };
    session_test_forget();
    session_test_login("ktuser", (struct cred){ UID_USER, UID_USER });
    session_secure_test_program(crash, 2);
    /* The secure screen's thread (the test kernel doesn't start it); it
     * takes Ctrl+Alt+Del - kept for after this test. */
    session_secure_start();
    saved_handler = input_set_attention_handler(count_attention);
    KCHECK_EQ(input_grab(c.desktop), 0);
    int before = session_secure_test_starts();
    session_secure_test_lock();
    KCHECK(session_locked());

    uint64_t end = timer_uptime_ms() + 20000;
    while (!session_secure_test_gave_up() && timer_uptime_ms() < end) {
        press(KEY_A);                   /* nobody may see these */
        release(KEY_A);
        KCHECK_EQ(take(c.desktop, c.ev, 32), 0);
        thread_sleep_ms(50);
    }
    KCHECK(session_secure_test_gave_up());
    KCHECK_EQ(session_secure_test_starts() - before, 3);
    KCHECK(session_locked());
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);

    /* The session ends (here: forgotten): no lock, no hold - the next
     * session's desktop is told to draw, and has the keys. */
    session_test_forget();
    end = timer_uptime_ms() + 5000;
    while (session_locked() && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    KCHECK(!session_locked());
    KCHECK_EQ(take(c.desktop, c.ev, 32), 1);
    KCHECK_EQ(c.ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 2);
out:
    session_secure_test_program(NULL, 0);
    session_test_forget();
    clients_free(&c);
}

KTEST(keys_after_ctrl_alt_del_wait_for_the_secure_screen)
{
    /* Ctrl+Alt+Del holds the input at once, in the interrupt: a key typed
     * right after it reaches neither the desktop nor the console before
     * the secure screen has it. With no desktop to cover (here), the
     * thread lifts the hold again, and the keys come back. */
    struct clients c;
    bool ok = clients_make(&c);
    KCHECK(ok);
    if (!ok)
        goto out;
    session_test_forget();
    session_test_login("ktuser", (struct cred){ UID_USER, UID_USER });
    session_secure_start();             /* the thread (kept from before) */
    KCHECK_EQ(input_grab(c.desktop), 0);
    session_secure_test_attention();
    press(KEY_A);                       /* nobody may see this */
    release(KEY_A);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 0);

    uint64_t end = timer_uptime_ms() + 5000;
    long got = 0;
    while (got == 0 && timer_uptime_ms() < end) {
        thread_sleep_ms(20);
        got = take(c.desktop, c.ev, 32);
    }
    KCHECK_EQ(got, 1);                  /* the hold is lifted: draw */
    KCHECK_EQ(c.ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c.desktop, c.ev, 32), 2);
out:
    session_test_forget();
    clients_free(&c);
}
