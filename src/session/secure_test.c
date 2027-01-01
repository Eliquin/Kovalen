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
#include "lib/panic.h"
#include "fs/vfs.h"
#include "proc/accounts.h"
#include "security/security.h"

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

/* Waits up to 5 s for at least one event: the desktop is told to draw
 * only after the secure screen has been stopped, which comes after the
 * lock is cleared, so under load it can arrive a little later. */
static long take_within(struct input_client *c, struct input_event *out, size_t max)
{
    uint64_t end = timer_uptime_ms() + 5000;
    long n;
    while ((n = take(c, out, max)) == 0 && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    return n;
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
    bool paused;                        /* session_secure_test_pause(true) */
};

static bool clients_make(struct clients *c)
{
    memset(c, 0, sizeof *c);
    attentions = 0;
    saved_handler = input_set_attention_handler(count_attention);
    c->desktop = kzalloc(sizeof *c->desktop);
    c->secure = kzalloc(sizeof *c->secure);
    c->ev = kmalloc(32 * sizeof *c->ev);
    if (c->desktop == NULL || c->secure == NULL || c->ev == NULL)
        return false;
    input_reset_state();
    input_client_init(c->desktop, "ktest desktop");
    input_client_init(c->secure, "ktest secure screen");
    return true;
}

/* Everything a test may have left behind - also when a check failed
 * half-way (KCHECK returns at once): a grab or a hold left here would
 * fail every later input test with -EBUSY instead of telling its own. */
static void clients_free(struct clients *c)
{
    if (c->paused)
        session_secure_test_pause(false);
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

typedef void clients_body(struct ktest_context *ktest_ctx, struct clients *c);

/* Run `body` with fresh clients; clean up whatever way it ends. */
static void with_clients(struct ktest_context *ktest_ctx, clients_body *body)
{
    struct clients c;
    if (clients_make(&c))
        body(ktest_ctx, &c);
    else
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "no memory for the test's clients");
    clients_free(&c);
}

static void secure_attention_key_reaches_no_program_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    KCHECK(key_is_secure_attention(KEY_DELETE, true, MOD_LEFT_CTRL | MOD_LEFT_ALT));
    KCHECK(key_is_secure_attention(KEY_DELETE, true, MOD_RIGHT_CTRL | MOD_LEFT_ALT |
                                                     MOD_LEFT_SHIFT));
    KCHECK(!key_is_secure_attention(KEY_DELETE, false, MOD_LEFT_CTRL | MOD_LEFT_ALT));
    KCHECK(!key_is_secure_attention(KEY_DELETE, true, MOD_LEFT_CTRL));
    KCHECK(!key_is_secure_attention(KEY_BACKSPACE, true, MOD_LEFT_CTRL | MOD_LEFT_ALT));

    KCHECK_EQ(input_grab(c->desktop), 0);
    ctrl_alt(KEY_DELETE);
    /* Ctrl and Alt, down and up: never Delete, pressed or released. */
    long n = take(c->desktop, c->ev, 32);
    KCHECK_EQ(n, 4);
    for (long i = 0; i < n; i++)
        KCHECK(c->ev[i].key != KEY_DELETE);
    KCHECK_EQ(attentions, 1);
    /* Delete alone is an ordinary key. */
    press(KEY_DELETE);
    release(KEY_DELETE);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
    KCHECK_EQ(c->ev[0].key, KEY_DELETE);
    KCHECK_EQ(attentions, 1);
}

KTEST(secure_attention_key_reaches_no_program)
{
    with_clients(ktest_ctx, secure_attention_key_reaches_no_program_body);
}

static void secure_screen_input_goes_over_the_desktop_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    KCHECK_EQ(input_grab(c->desktop), 0);
    KCHECK_EQ(input_grab_secure(c->desktop), -EBUSY);     /* not the grabber itself */
    KCHECK_EQ(input_grab_secure(c->secure), 0);
    KCHECK(input_secure_active());
    KCHECK_EQ(input_grab_secure(c->desktop), -EBUSY);     /* one at a time */

    press(KEY_A);
    release(KEY_A);
    KCHECK_EQ(take(c->secure, c->ev, 32), 2);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);

    /* Ctrl+Alt+Del: a note for the secure screen, still no key. */
    ctrl_alt(KEY_DELETE);
    long n = take(c->secure, c->ev, 32);
    int notes = 0;
    for (long i = 0; i < n; i++) {
        KCHECK(c->ev[i].key != KEY_DELETE);
        if (c->ev[i].type == INPUT_EVENT_ATTENTION)
            notes++;
    }
    KCHECK_EQ(notes, 1);
    KCHECK_EQ(attentions, 1);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);

    /* Ctrl+Alt+Backspace takes nothing from anyone while it is up. */
    ctrl_alt(KEY_BACKSPACE);
    KCHECK(input_secure_active());
    KCHECK(take(c->secure, c->ev, 32) > 0);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    struct input_state state;
    input_get_state(&state);
    KCHECK(state.grabbed != 0);

    /* It ends: the desktop is told to draw again, and has the keys. */
    input_release(c->secure);
    KCHECK(!input_secure_active());
    KCHECK_EQ(take(c->desktop, c->ev, 32), 1);
    KCHECK_EQ(c->ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
    KCHECK_EQ(c->ev[0].key, KEY_B);
}

KTEST(secure_screen_input_goes_over_the_desktop)
{
    with_clients(ktest_ctx, secure_screen_input_goes_over_the_desktop_body);
}

static void locked_session_gives_the_input_to_nobody_between_secure_screens_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    KCHECK_EQ(input_grab(c->desktop), 0);
    input_secure_hold(true);
    press(KEY_A);
    release(KEY_A);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    /* Not even the emergency exit: the desktop keeps its grab. */
    ctrl_alt(KEY_BACKSPACE);
    struct input_state state;
    input_get_state(&state);
    KCHECK(state.grabbed != 0);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);

    /* A secure screen comes and goes (a crash): still nothing for the
     * desktop, and no EXPOSE - it is still covered. */
    KCHECK_EQ(input_grab_secure(c->secure), 0);
    press(KEY_C);
    release(KEY_C);
    KCHECK_EQ(take(c->secure, c->ev, 32), 2);
    input_release(c->secure);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    press(KEY_D);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    release(KEY_D);

    /* Unlocked: EXPOSE, then the keys again. */
    input_secure_hold(false);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 1);
    KCHECK_EQ(c->ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_E);
    release(KEY_E);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
}

KTEST(locked_session_gives_the_input_to_nobody_between_secure_screens)
{
    with_clients(ktest_ctx, locked_session_gives_the_input_to_nobody_between_secure_screens_body);
}

static void rescue_takes_the_input_from_the_secure_screen_too_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    KCHECK_EQ(input_grab(c->desktop), 0);
    KCHECK_EQ(input_grab_secure(c->secure), 0);
    input_secure_hold(true);
    KCHECK(input_revoke_grab());
    KCHECK(!input_secure_active());
    KCHECK_EQ(take(c->secure, c->ev, 32), -EPIPE);
    KCHECK_EQ(take(c->desktop, c->ev, 32), -EPIPE);
    struct input_state state;
    input_get_state(&state);
    KCHECK_EQ(state.grabbed, 0);
    /* And the hold is gone: a new grab gets keys at once. */
    input_release(c->desktop);
    input_client_init(c->desktop, "ktest desktop again");
    KCHECK_EQ(input_grab(c->desktop), 0);
    press(KEY_A);
    release(KEY_A);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
}

KTEST(rescue_takes_the_input_from_the_secure_screen_too)
{
    with_clients(ktest_ctx, rescue_takes_the_input_from_the_secure_screen_too_body);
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

static void crashing_secure_screen_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    static const char *const crash[] = { "crashme", "ud2" };
    session_test_forget();
    session_test_login("ktuser", (struct cred){ UID_USER, UID_USER, 0 });
    session_secure_test_program(crash, 2);
    /* The secure screen's thread (the test kernel doesn't start it); it
     * takes Ctrl+Alt+Del - kept for after this test. */
    session_secure_start();
    saved_handler = input_set_attention_handler(count_attention);
    KCHECK_EQ(input_grab(c->desktop), 0);
    int before = session_secure_test_starts();
    session_secure_test_lock();
    KCHECK(session_locked());

    uint64_t end = timer_uptime_ms() + 20000;
    while (!session_secure_test_gave_up() && timer_uptime_ms() < end) {
        press(KEY_A);                   /* nobody may see these */
        release(KEY_A);
        KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
        thread_sleep_ms(50);
    }
    KCHECK(session_secure_test_gave_up());
    KCHECK_EQ(session_secure_test_starts() - before, 3);
    KCHECK(session_locked());
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);

    /* The session ends (here: forgotten): no lock, no hold - the next
     * session's desktop is told to draw, and has the keys. */
    session_test_forget();
    end = timer_uptime_ms() + 5000;
    while (session_locked() && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    KCHECK(!session_locked());
    KCHECK_EQ(take_within(c->desktop, c->ev, 32), 1);
    KCHECK_EQ(c->ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
}

/* Audit 16, R2-3: the secure screen is the boot image's own program,
 * judged on the file opened (SPAWN_BOOT_IMAGE) - not one of the same bytes
 * somewhere a program may otherwise run from (an installed app's folder,
 * a disk). Here: a copy of /bin/spin under /tmp, with the policy open so
 * an ordinary start would run it. Locking can't start it: the session
 * stays covered and ends (give_up), nothing was started. */
#define SECURE_COPY_DIR "/tmp/ktsecure"
#define SECURE_COPY     SECURE_COPY_DIR "/spin"

static int copy_spin_for_secure(void)
{
    void *image;
    size_t size;
    int err = vfs_read_whole("/bin/spin", 4u << 20, &image, &size);
    if (err < 0)
        return err;
    struct vfs_file *f;
    err = vfs_open(SECURE_COPY, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, image, size);
        vfs_close(f);
        err = n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
    }
    kfree(image);
    return err == 0 ? vfs_chmod(SECURE_COPY, 0755) : err;
}

static void secure_screen_from_elsewhere_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    static const char *const elsewhere[] = { SECURE_COPY, "sleep" };
    session_test_forget();
    session_test_login("ktuser", (struct cred){ UID_USER, UID_USER, 0 });
    /* It would run as an ordinary program. */
    struct cred nobody = CRED_NOBODY;
    struct process *plain = NULL;
    KCHECK_EQ(process_spawn_as(SECURE_COPY, elsewhere, 2, NULL, "/", 0, &nobody, &plain), 0);
    if (plain != NULL) {
        process_kill(plain);
        int code;
        process_wait(plain, &code, false, WAIT_FOREVER);
        process_release(plain);
    }
    session_secure_test_program(elsewhere, 2);
    session_secure_start();
    saved_handler = input_set_attention_handler(count_attention);
    KCHECK_EQ(input_grab(c->desktop), 0);
    int before = session_secure_test_starts();
    session_secure_test_lock();
    KCHECK(session_locked());
    uint64_t end = timer_uptime_ms() + 5000;
    while (!session_secure_test_gave_up() && timer_uptime_ms() < end) {
        press(KEY_A);                   /* nobody may see these */
        release(KEY_A);
        thread_sleep_ms(50);
    }
    KCHECK(session_secure_test_gave_up());
    KCHECK_EQ(session_secure_test_starts(), before);
    KCHECK_EQ(session_secure_test_screen_pid(), 0);
    KCHECK(session_locked());
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    session_test_forget();
    end = timer_uptime_ms() + 5000;
    while (session_locked() && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    KCHECK(!session_locked());
}

KTEST(secure_screen_is_only_the_boot_images_login)
{
    exec_policy_test_open(true);
    vfs_mkdir(SECURE_COPY_DIR);
    KCHECK_EQ(copy_spin_for_secure(), 0);
    with_clients(ktest_ctx, secure_screen_from_elsewhere_body);
    session_secure_test_program(NULL, 0);
    session_test_forget();
    vfs_unlink(SECURE_COPY);
    vfs_rmdir(SECURE_COPY_DIR);
    exec_policy_test_open(false);
}

/* How many processes named `name` are listed (zombies included). */
static size_t listed_named(const char *name)
{
    enum { MAX = 256 };
    struct process_info *info = kcalloc(MAX, sizeof *info);   /* too big for the stack */
    KASSERT(info != NULL);
    size_t n = process_snapshot(info, MAX);
    size_t found = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(info[i].name, name) == 0)
            found++;
    kfree(info);
    return found;
}

KTEST(locked_session_stays_covered_while_its_secure_screen_crashes)
{
    /* A secure screen that crashes at once, again and again: each time
     * the kernel starts another, the desktop's input stays held, and the
     * third crash within a minute ends the session rather than show it. */
    size_t crashme_before = listed_named("crashme");
    with_clients(ktest_ctx, crashing_secure_screen_body);
    session_secure_test_program(NULL, 0);
    session_test_forget();
    /* Each ended secure screen is collected, not left listed as a zombie
     * (it once was: the creator's reference was never dropped). The
     * thread collects the last one within a look or two. */
    uint64_t end = timer_uptime_ms() + 5000;
    while (listed_named("crashme") > crashme_before && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    KCHECK_EQ(listed_named("crashme"), crashme_before);
}

/* ktuser logged in with no desktop, the thread started and kept from
 * looking (session_secure_test_pause), `c->desktop` grabbing: what
 * Ctrl+Alt+Del does in the interrupt alone - whenever the scheduler
 * would have let the thread run. */
static void attention_paused(struct ktest_context *ktest_ctx, struct clients *c)
{
    session_test_forget();
    session_test_login("ktuser", (struct cred){ UID_USER, UID_USER, 0 });
    session_secure_start();             /* the thread (kept from before) */
    session_secure_test_pause(true);
    c->paused = true;
    KCHECK_EQ(input_grab(c->desktop), 0);
    session_secure_test_attention();
}

/* Let the thread look; with no desktop to cover it lifts the hold. The
 * first events the desktop gets after that. */
static long attention_resumed(struct clients *c)
{
    session_secure_test_pause(false);
    c->paused = false;
    uint64_t end = timer_uptime_ms() + 5000;
    long got = 0;
    while (got == 0 && timer_uptime_ms() < end) {
        thread_sleep_ms(20);
        got = take(c->desktop, c->ev, 32);
    }
    return got;
}

static void keys_after_attention_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    attention_paused(ktest_ctx, c);
    if (ktest_ctx->failed)
        return;
    press(KEY_A);                       /* nobody may see this */
    release(KEY_A);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    struct input_state state;
    input_get_state(&state);
    KCHECK(state.grabbed != 0);         /* still the desktop's, held */

    long got = attention_resumed(c);
    KCHECK_EQ(got, 1);                  /* the hold is lifted: draw */
    KCHECK_EQ(c->ev[0].type, INPUT_EVENT_EXPOSE);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
    KCHECK_EQ(c->ev[0].key, KEY_B);
}

KTEST(keys_after_ctrl_alt_del_wait_for_the_secure_screen)
{
    /* Ctrl+Alt+Del holds the input at once, in the interrupt: a key typed
     * right after it reaches neither the desktop nor the console before
     * the secure screen has it. With no desktop to cover (here), the
     * thread lifts the hold again, and the keys come back. The thread is
     * kept from looking until the keys are typed: before, the scheduler
     * sometimes ran it first, and the desktop saw the EXPOSE of a hold
     * already lifted - right, but not what this test is about. */
    with_clients(ktest_ctx, keys_after_attention_body);
    session_test_forget();
}

static void key_across_the_hold_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    attention_paused(ktest_ctx, c);
    if (ktest_ctx->failed)
        return;
    press(KEY_A);                       /* down while held ... */
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    long got = attention_resumed(c);    /* ... the thread lifts the hold ... */
    KCHECK_EQ(got, 1);
    KCHECK_EQ(c->ev[0].type, INPUT_EVENT_EXPOSE);
    release(KEY_A);                     /* ... and up: it never saw it go down */
    KCHECK_EQ(take(c->desktop, c->ev, 32), 0);
    press(KEY_B);
    release(KEY_B);
    KCHECK_EQ(take(c->desktop, c->ev, 32), 2);
    KCHECK_EQ(c->ev[0].key, KEY_B);
}

KTEST(secure_attention_hold_hides_the_release_of_a_key_pressed_under_it)
{
    /* The order the flaky run of the test above had: Ctrl+Alt+Del, a key
     * pressed, the thread lifting the hold (no desktop session), then the
     * key's release. The desktop gets the EXPOSE only - no half key. */
    with_clients(ktest_ctx, key_across_the_hold_body);
    session_test_forget();
}

/* Audit 8 (K983): logout's stop_screen read the secure screen without a
 * reference while the thread's tick, seeing it ended, dropped both of its
 * own: the kill then looked at a freed descriptor (a poisoned one panics
 * on its magic). Here the tick frees it exactly inside that window. */
static void let_the_tick_collect(void)
{
    session_secure_test_pause(false);
    uint64_t end = timer_uptime_ms() + 5000;
    while (session_secure_test_screen_pid() != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(10);
}

static void stop_screen_holds_body(struct ktest_context *ktest_ctx, struct clients *c)
{
    static const char *const quick[] = { "spin", "50" };     /* ends by itself */
    session_test_forget();
    session_test_login("ktuser", (struct cred){ UID_USER, UID_USER, 0 });
    session_secure_test_program(quick, 2);
    session_secure_start();
    saved_handler = input_set_attention_handler(count_attention);
    KCHECK_EQ(input_grab(c->desktop), 0);
    session_secure_test_lock();
    uint64_t end = timer_uptime_ms() + 5000;
    while (session_secure_test_screen_pid() == 0 && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    int64_t pid = session_secure_test_screen_pid();
    KCHECK(pid != 0);
    session_secure_test_pause(true);    /* the tick may not collect it yet */
    c->paused = true;
    struct process *p = process_find(pid);
    if (p != NULL) {
        end = timer_uptime_ms() + 5000;
        while (!process_has_ended(p) && timer_uptime_ms() < end)
            thread_sleep_ms(10);
        bool ended = process_has_ended(p);
        process_put(p);
        KCHECK(ended);
    }
    session_secure_test_stop_hook(let_the_tick_collect);
    c->paused = false;                  /* the hook lets it go */
    session_secure_logged_out();        /* logout's half: no panic */
    session_secure_test_stop_hook(NULL);
    KCHECK_EQ(session_secure_test_screen_pid(), 0);
    KCHECK(!session_locked());
}

KTEST(logout_holds_the_secure_screen_it_stops)
{
    with_clients(ktest_ctx, stop_screen_holds_body);
    session_secure_test_program(NULL, 0);
    session_test_forget();
}

/* THE CURTAIN'S LOOK (LOGIN_LOCK_LOOK, LOGIN_SECURE_LOOK; 31 December
 * 2026): the desktop gives the locked person's clock form, week start,
 * date order and high contrast; the kernel keeps only values it checked,
 * gives them only to the secure screen (which runs as nobody and could
 * not read the person's settings), and forgets them at logout. */
static struct process *spin(void)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    struct cred who = { 1000, 1000, 0 };
    if (process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &who, &p) < 0)
        return NULL;
    return p;
}

static void spin_end(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code = 0;
    process_wait(p, &code, false, timer_deadline_ms(5000));
    process_release(p);
    process_put(p);
}

static bool same_look(const struct login_lock_look *a, const struct login_lock_look *b)
{
    return a->version == b->version && a->flags == b->flags && a->week_start == b->week_start &&
           a->date_format == b->date_format && a->reserved == b->reserved;
}

KTEST(the_curtains_look_is_checked_and_given_only_to_the_secure_screen)
{
    session_secure_logged_out();        /* a clean start: the defaults */
    struct login_lock_look now, good, bad;
    session_lock_look_current(&now);
    KCHECK_EQ(now.version, LOGIN_LOCK_LOOK_VERSION);
    KCHECK_EQ(now.flags, LOGIN_LOCK_LOOK_24H);
    KCHECK_EQ(now.week_start, 1);
    KCHECK_EQ(now.date_format, 0);

    /* A person's choices: a 12-hour clock, weeks from Sunday, month
     * first, high contrast - kept and given back as they were. */
    memset(&good, 0, sizeof good);
    good.version = LOGIN_LOCK_LOOK_VERSION;
    good.flags = LOGIN_LOCK_LOOK_HIGH_CONTRAST;
    good.week_start = 7;
    good.date_format = 1;
    KCHECK_EQ(session_lock_look_store(&good), 0);
    session_lock_look_current(&now);
    KCHECK(same_look(&now, &good));
    /* Saturday and every flag are allowed too. */
    struct login_lock_look sat = good;
    sat.week_start = 6;
    sat.flags = LOGIN_LOCK_LOOK_ALL;
    sat.date_format = 2;
    KCHECK(session_lock_look_valid(&sat));

    /* Anything else is refused and changes nothing. */
    static const uint32_t versions[] = { 0, 2, 0xFFFFFFFFu };
    for (size_t i = 0; i < sizeof versions / sizeof versions[0]; i++) {
        bad = good;
        bad.version = versions[i];
        KCHECK_EQ(session_lock_look_store(&bad), -EINVAL);
    }
    static const uint32_t flags[] = { 4, 8, 0x80000000u, LOGIN_LOCK_LOOK_ALL + 1 };
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        bad = good;
        bad.flags = flags[i];
        KCHECK_EQ(session_lock_look_store(&bad), -EINVAL);
    }
    static const uint8_t starts[] = { 0, 2, 3, 4, 5, 8, 255 };
    for (size_t i = 0; i < sizeof starts / sizeof starts[0]; i++) {
        bad = good;
        bad.week_start = starts[i];
        KCHECK_EQ(session_lock_look_store(&bad), -EINVAL);
    }
    bad = good;
    bad.date_format = 3;
    KCHECK_EQ(session_lock_look_store(&bad), -EINVAL);
    bad.date_format = 255;
    KCHECK_EQ(session_lock_look_store(&bad), -EINVAL);
    bad = good;
    bad.reserved = 1;
    KCHECK_EQ(session_lock_look_store(&bad), -EINVAL);
    session_lock_look_current(&now);
    KCHECK(same_look(&now, &good));

    /* Who may: no process, and nothing through the system call from a
     * kernel thread. */
    KCHECK_EQ(session_lock_look_set(0, NULL), -EPERM);
    KCHECK_EQ(session_secure_look(0, NULL), -EPERM);
    KCHECK_EQ(session_sys_login(LOGIN_LOCK_LOOK, NULL, NULL, (struct login_info *)(void *)&good), -EPERM);
    KCHECK_EQ(session_sys_login(LOGIN_SECURE_LOOK, NULL, NULL, (struct login_info *)(void *)&now), -EPERM);

    /* With programs: only the desktop gives (its NULL buffer then
     * faults: the gate let it through), only the secure screen reads;
     * nobody logged in: nothing to give or read. */
    struct process *desktop = spin(), *screen = spin(), *other = spin();
    int64_t d_nobody = 1, d_ok = 1, other_set = 1, screen_set = 1, s_ok = 1, other_read = 1,
            desktop_read = 1;
    bool posed = false;
    if (desktop != NULL && screen != NULL && other != NULL) {
        int64_t d = process_pid(desktop), sp = process_pid(screen), o = process_pid(other);
        session_secure_test_pause(true);
        session_test_desktop_pid(d);
        d_nobody = session_lock_look_set(d, NULL);
        session_test_login("ktuser", (struct cred){ 1000, 1000, 0 });
        d_ok = session_lock_look_set(d, NULL);
        other_set = session_lock_look_set(o, NULL);
        posed = session_secure_test_pose(screen, 1);
        screen_set = session_lock_look_set(sp, NULL);
        s_ok = session_secure_look(sp, NULL);
        other_read = session_secure_look(o, NULL);
        desktop_read = session_secure_look(d, NULL);
        session_secure_test_pose(NULL, 0);
        session_test_forget();
        session_test_desktop_pid(0);
        session_secure_test_pause(false);
    }
    spin_end(desktop);
    spin_end(screen);
    spin_end(other);
    KCHECK(desktop != NULL && screen != NULL && other != NULL);
    KCHECK(posed);
    KCHECK_EQ(d_nobody, -ENOENT);
    KCHECK_EQ(d_ok, -EFAULT);
    KCHECK_EQ(other_set, -EPERM);
    KCHECK_EQ(screen_set, -EPERM);
    KCHECK_EQ(s_ok, -EFAULT);
    KCHECK_EQ(other_read, -EPERM);
    KCHECK_EQ(desktop_read, -EPERM);

    /* A logout forgets the person's look: the next one's, or the
     * defaults. */
    session_secure_logged_out();
    session_lock_look_current(&now);
    KCHECK_EQ(now.flags, LOGIN_LOCK_LOOK_24H);
    KCHECK_EQ(now.week_start, 1);
    KCHECK_EQ(now.date_format, 0);
}
