/*
 * secure.c - the secure screen: Ctrl+Alt+Del and the session's lock
 * (docs/SERVICES.md section 14, Boot hardening item 9).
 *
 * WHAT THE KERNEL KEEPS HERE
 *   - whether the session is LOCKED. Only a right password at the secure
 *     screen (LOGIN_UNLOCK) or the end of the session clears it;
 *   - which process is the secure screen: /bin/login --secure, started by
 *     this file's kernel thread as `nobody`. Only it may open the screen
 *     and the input on top of the desktop (session_is_secure_screen), and
 *     ask LOGIN_UNLOCK and LOGIN_SECURE_INFO;
 *   - why it was started: ATTENTION (Ctrl+Alt+Del: Lock, Sign out,
 *     Cancel), LOCKED, or ROOT (K1400: a root dialog's request - who asks,
 *     for what, root's password; session/rootprompt.c keeps the request).
 *
 * ROOT REQUESTS (audit 15 r3 F1, owner 31 December 2026)
 * Root's password is typed here, never into the desktop: the thread
 * starts the secure screen for a waiting request (after a lock and a
 * Ctrl+Alt+Del, which come first), holds the input from that moment as
 * Ctrl+Alt+Del does, and ends the screen when the request ends on its own
 * (time-out, the asking program or the dialog gone: rootprompt_tick). A
 * lock, the rescue console or a logout refuses the request; a screen that
 * ends without an answer (Cancel, a crash) refuses it too.
 *
 * FAIL CLOSED
 * While locked, the display and the input HOLD (display_hold,
 * input_secure_hold): the desktop is covered and gets no input even in
 * the moment between a secure screen that crashed and the next one. A
 * secure screen that ends while locked is started again; 3 that end
 * within a minute, or one that can't start, end the session instead
 * (a logout: the programs end, the login screen comes) - nothing of the
 * person's is ever shown without the password, and the owner is never
 * locked out of the computer.
 *
 * THE THREAD
 * Ctrl+Alt+Del comes in interrupt context (input.c): it only wakes the
 * thread. The thread also looks every POLL_MS whether the secure screen
 * still runs, and does everything else: starting it, noticing its end,
 * the hold.
 */
#include "session/session.h"
#include "session/secure.h"
#include "session/rootprompt.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/syscall_display.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "abi/exceptions.h"
#include "input/input.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/semaphore.h"
#include "sync/mutex.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/sha256.h"

/* The secure screen reads the person's password and root's, so it is the
 * boot image's own /bin/login, judged on the file opened (SPAWN_BOOT_IMAGE,
 * as rootrun.c's start): never an installed app named "login", which a
 * bare name falls back to when /bin/login is missing - left out by
 * verified boot, say (audit 16, R2-3). Without it the screen doesn't
 * start, and a locked session stays covered and ends (give_up). */
#define SECURE_PROGRAM   "/bin/login"
#define SECURE_FLAGS     (SPAWN_NEW_GROUP | SPAWN_HOLD | SPAWN_BOOT_IMAGE)
#define POLL_MS          200
#define FAILS_MAX        3          /* ended while locked, within ...      */
#define FAILS_WINDOW_MS  60000      /* ... a minute: the session ends     */

static struct spinlock secure_lock = SPINLOCK_INIT("secure screen");
/* Under secure_lock. */
static bool            locked;
static int             mode;            /* LOGIN_SECURE_* of the one running */
static uint64_t        screen_request;  /* LOGIN_SECURE_ROOT: the one root
                                         * request it was started for (K1400
                                         * review F4); 0 for any other mode */
static int64_t         screen_pid;      /* the secure screen; 0: none       */
static struct process *screen;          /* held (SPAWN_HOLD) while it runs  */
static bool            attention;       /* Ctrl+Alt+Del not yet looked at   */
static bool            unlocked_by_it;  /* it was given the right password  */
static uint64_t        fails[FAILS_MAX];/* uptimes of ends while locked     */
static bool            giving_up;       /* logout asked: hold until it's done */
static bool            attention_hold;  /* Ctrl+Alt+Del held the input      */
static uint64_t        session_round;   /* +1 at each logout (K984)         */
/* LOGIN_LOCK_LOOK (owner, 31 December 2026; K580): the locked person's
 * choices the curtain follows, as the desktop last gave them; the
 * defaults until it does, and again after a logout. */
static struct login_lock_look lock_look;
static bool            lock_look_given;

static struct semaphore wake = SEMAPHORE_INIT(wake, 0, "secure screen");
static bool started;
/* Held by the thread around each tick(); a test holds it to keep the
 * thread from looking while it types (session_secure_test_pause). */
static struct mutex tick_mutex = MUTEX_INIT(tick_mutex, "secure screen tick");

/* Tests: what to start instead of /bin/login --secure. */
static const char *const *test_argv;
static size_t test_argc;
static int test_starts;                 /* secure screens started */

/* ---------------------------------------------------------- helpers -- */

static void set_hold(bool on)
{
    display_hold(on);
    input_secure_hold(on);
}

/* Interrupt context (input.c): only note it, hold the input and wake the
 * thread. The hold closes the gap until the secure screen has the input:
 * keys typed right after Ctrl+Alt+Del (a password, say) must not reach
 * the program under it (audit 2). release_attention_hold lifts it. */
static void on_attention(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    __atomic_store_n(&attention, true, __ATOMIC_RELEASE);
    attention_hold = true;
    input_secure_hold(true);
    spin_unlock_irqrestore(&secure_lock, f);
    /* A root request on the secure screen takes root's password only
     * after this key (K1400 review F1): noted there, from here only. */
    rootprompt_attention();
    semaphore_up(&wake);
}

/* Lift the hold Ctrl+Alt+Del put on the input - unless the session is
 * locked (or ending), whose own hold it then is. The thread. */
static void release_attention_hold(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    /* A newer Ctrl+Alt+Del not yet looked at keeps it: the next tick
     * starts its screen. */
    if (attention_hold && !__atomic_load_n(&attention, __ATOMIC_ACQUIRE)) {
        attention_hold = false;
        if (!locked && !giving_up)
            input_secure_hold(false);
    }
    spin_unlock_irqrestore(&secure_lock, f);
}

/* Is the desktop of a logged-in session running? */
static bool desktop_session(void)
{
    char name[ACCOUNT_NAME_MAX];
    if (!session_user(name, sizeof name, NULL))
        return false;
    return session_desktop_pid() != 0;
}

/* Start the secure screen for `why` (secure_lock NOT held). */
static int start_screen(int why, uint64_t request)
{
    static const char *const secure_argv[] = { SECURE_PROGRAM, "--secure" };
    const char *const *argv = test_argv != NULL ? test_argv : secure_argv;
    size_t argc = test_argv != NULL ? test_argc : 2;
    struct cred nobody = CRED_NOBODY;
    struct process *p = NULL;
    uint64_t f = spin_lock_irqsave(&secure_lock);
    mode = why;                         /* before it can ask */
    screen_request = why == LOGIN_SECURE_ROOT ? request : 0;
    unlocked_by_it = false;
    spin_unlock_irqrestore(&secure_lock, f);
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", SECURE_FLAGS, &nobody, &p);
    if (err < 0) {
        klog_fail("Session: can't start the secure screen: %s", error_name(err));
        return err;
    }
    f = spin_lock_irqsave(&secure_lock);
    test_starts++;
    screen = p;
    __atomic_store_n(&screen_pid, process_pid(p), __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&secure_lock, f);
    klog_info("Session: the secure screen started (process %ld, %s)", process_pid(p),
              why == LOGIN_SECURE_LOCKED ? "locked"
              : why == LOGIN_SECURE_ROOT ? "root's password"
                                         : "Ctrl+Alt+Del");
    return 0;
}

static void (*stop_test_hook)(void);    /* tests: between the read and the kill */

/* End the secure screen if one runs (secure_lock NOT held). Called from
 * logout (another thread than the secure screen's), so the screen is held
 * while it is looked at (audit 8, K983): the thread's tick, seeing it
 * ended, drops both its references after clearing `screen`, and a pointer
 * read without one could be freed (or reused by another program) before
 * the kill. */
static void stop_screen(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    struct process *p = screen;
    if (p != NULL)
        process_get(p);
    spin_unlock_irqrestore(&secure_lock, f);
    void (*hook)(void) = __atomic_exchange_n(&stop_test_hook, NULL, __ATOMIC_ACQ_REL);
    if (hook != NULL)
        hook();
    if (p == NULL)
        return;
    if (!process_has_ended(p))
        process_kill(p);
    process_put(p);
}

/* An end while locked: one more failure; true if that is too many.
 * secure_lock held. */
static bool count_failure(uint64_t now)
{
    int recent = 0;
    for (int i = 0; i < FAILS_MAX; i++)
        if (fails[i] != 0 && now - fails[i] < FAILS_WINDOW_MS)
            recent++;
    int oldest = 0;
    for (int i = 1; i < FAILS_MAX; i++)
        if (fails[i] < fails[oldest])
            oldest = i;
    fails[oldest] = now;
    return recent + 1 >= FAILS_MAX;
}

/* Lock or the screen's failure gave up: end the session, holding the
 * screen covered until it has ended. */
static void give_up(const char *why)
{
    klog_fail("Session: %s - the session is ended so that nothing is shown unlocked", why);
    uint64_t f = spin_lock_irqsave(&secure_lock);
    giving_up = true;
    spin_unlock_irqrestore(&secure_lock, f);
    session_request_logout();
}

static void start_root_screen(uint64_t request);

/* One look at everything (the thread). */
static void tick(void)
{
    if (session_rescue_active()) {
        /* The rescue console has the computer; nothing of ours runs. */
        __atomic_store_n(&attention, false, __ATOMIC_RELEASE);
        rootprompt_refuse(-ECANCELED, "the rescue console took the computer");
        stop_screen();
        release_attention_hold();
        return;
    }
    bool asked = __atomic_exchange_n(&attention, false, __ATOMIC_ACQ_REL);
    char name[ACCOUNT_NAME_MAX];
    bool someone = session_user(name, sizeof name, NULL);

    /* Did the secure screen end? */
    uint64_t f = spin_lock_irqsave(&secure_lock);
    struct process *p = screen;
    spin_unlock_irqrestore(&secure_lock, f);
    if (p != NULL && process_has_ended(p)) {
        int code = 0;
        process_wait(p, &code, false, 0);
        f = spin_lock_irqsave(&secure_lock);
        screen = NULL;
        __atomic_store_n(&screen_pid, 0, __ATOMIC_RELEASE);
        bool still_locked = locked;
        bool unlocked = unlocked_by_it;
        spin_unlock_irqrestore(&secure_lock, f);
        /* Two references to drop: the creator's (it has no parent, so we
         * are the one who collects it - without this every secure screen
         * stayed listed as a zombie) and SPAWN_HOLD's. */
        process_release(p);
        process_put(p);
        /* A root request it showed and nobody answered: refused. */
        rootprompt_screen_ended();
        if (EXIT_IS_CRASH(code))
            klog_warn("Session: the secure screen crashed (%s)%s",
                      exception_name_of(EXIT_CRASH_VECTOR(code)),
                      still_locked ? " - the screen stays locked" : "");
        else
            klog_info("Session: the secure screen ended%s",
                      unlocked ? " - unlocked" : still_locked ? " - still locked" : "");
        bool too_many = false;
        if (still_locked && someone) {
            f = spin_lock_irqsave(&secure_lock);    /* fails[]: unlock and logout clear it */
            too_many = count_failure(timer_uptime_ms());
            spin_unlock_irqrestore(&secure_lock, f);
        }
        if (too_many) {
            give_up("the secure screen ended 3 times within a minute while locked");
            return;
        }
        if (!still_locked)
            release_attention_hold();  /* Cancel: the desktop has it again */
    }

    if (!someone) {
        /* Nobody (or nobody any more): no lock, no hold, no screen. */
        f = spin_lock_irqsave(&secure_lock);
        bool was = locked || giving_up;
        locked = false;
        giving_up = false;
        memset(fails, 0, sizeof fails);
        spin_unlock_irqrestore(&secure_lock, f);
        rootprompt_logged_out();
        stop_screen();
        if (was)
            set_hold(false);
        release_attention_hold();
        return;
    }

    /* A root request's deadlines and its programs (rootprompt.c). */
    rootprompt_tick();
    f = spin_lock_irqsave(&secure_lock);
    bool running = screen != NULL;
    bool root_screen = running && mode == LOGIN_SECURE_ROOT;
    uint64_t root_request = screen_request;
    bool want_locked = locked && !giving_up;
    bool waiting_logout = giving_up;
    spin_unlock_irqrestore(&secure_lock, f);
    if (root_screen && !rootprompt_showing(root_request)) {
        /* Its request ended (time-out, the asker or the dialog gone), or
         * the one on is not the one it was started for: the screen goes;
         * the next tick sees it ended and lifts the hold. It never takes
         * another request (K1400 review F4). */
        stop_screen();
        return;
    }
    if (running || waiting_logout)
        return;                         /* the one that runs got the key */
    uint64_t waiting = 0;
    if (want_locked) {
        if (start_screen(LOGIN_SECURE_LOCKED, 0) < 0)
            give_up("the secure screen can't start while the session is locked");
    } else if (asked && desktop_session() && start_screen(LOGIN_SECURE_ATTENTION, 0) == 0) {
        /* The secure screen has the input; its end lifts the hold. */
    } else if (rootprompt_wanted(&waiting)) {
        start_root_screen(waiting);
    } else {
        release_attention_hold();       /* no screen to take the keys */
    }
}

/* A root request waits (rootprompt.c): its secure screen. The input is
 * held from now, as after Ctrl+Alt+Del, so nothing typed reaches the
 * program under it until the screen has the keys; the screen's end lifts
 * the hold (tick). No desktop session, or no screen: refused. */
static void start_root_screen(uint64_t request)
{
    if (!desktop_session()) {
        rootprompt_refuse(-EPIPE, "no desktop session");
        release_attention_hold();
        return;
    }
    uint64_t f = spin_lock_irqsave(&secure_lock);
    attention_hold = true;
    input_secure_hold(true);
    spin_unlock_irqrestore(&secure_lock, f);
    if (start_screen(LOGIN_SECURE_ROOT, request) < 0) {
        rootprompt_refuse(-EIO, "the secure screen can't start");
        release_attention_hold();
        return;
    }
    rootprompt_screen_started(__atomic_load_n(&screen_pid, __ATOMIC_ACQUIRE), request);
}

static int secure_thread(void *unused)
{
    (void)unused;
    for (;;) {
        semaphore_down_timeout(&wake, POLL_MS);
        mutex_lock(&tick_mutex);
        tick();
        mutex_unlock(&tick_mutex);
    }
    return 0;
}

/* ------------------------------------------------------------- API -- */

void session_secure_start(void)
{
    if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL))
        return;
    struct thread *t = thread_create("secure screen", secure_thread, NULL);
    if (t == NULL) {
        klog_fail("Session: can't start the secure screen's thread: Ctrl+Alt+Del and the "
                  "lock won't work");
        __atomic_store_n(&started, false, __ATOMIC_RELEASE);
        return;
    }
    thread_detach(t);
    input_set_attention_handler(on_attention);
}

void session_secure_wake(void)
{
    semaphore_up(&wake);
}

bool session_is_secure_screen(int64_t pid)
{
    return pid != 0 && pid == __atomic_load_n(&screen_pid, __ATOMIC_ACQUIRE);
}

uint64_t session_secure_root_request(int64_t pid)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    bool yes = pid != 0 && screen != NULL && pid == __atomic_load_n(&screen_pid, __ATOMIC_ACQUIRE) &&
               mode == LOGIN_SECURE_ROOT;
    uint64_t request = yes ? screen_request : 0;
    spin_unlock_irqrestore(&secure_lock, f);
    return request;
}

bool session_locked(void)
{
    return __atomic_load_n(&locked, __ATOMIC_ACQUIRE);
}

static int lock_now(void);

int session_lock(int64_t caller_pid)
{
    if (caller_pid == 0 || (caller_pid != session_desktop_pid() &&
                            !session_is_secure_screen(caller_pid)))
        return -EPERM;
    return lock_now();
}

int session_lock_for(const struct cred *who)
{
    struct cred session;
    if (!session_user(NULL, 0, &session))
        return -ENOENT;
    if (!cred_is_root(who) && who->uid != session.uid)
        return -EPERM;
    return lock_now();
}

static int lock_now(void)
{
    char name[ACCOUNT_NAME_MAX];
    if (!session_user(name, sizeof name, NULL))
        return -ENOENT;
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return -ENODEV;                 /* no thread to keep the lock */
    /* The rescue console starts no secure screen: a lock there would
     * cover the screen with nothing able to lift it (audit 2). */
    if (session_rescue_active())
        return -EBUSY;
    uint64_t f = spin_lock_irqsave(&secure_lock);
    bool was = locked;
    locked = true;
    if (screen != NULL) {
        mode = LOGIN_SECURE_LOCKED;     /* the one that runs asks again */
        screen_request = 0;             /* and answers no root request */
    }
    spin_unlock_irqrestore(&secure_lock, f);
    /* A root request waiting or on the screen is refused: the screen that
     * showed it now asks for the person's own password (K1400). */
    rootprompt_refuse(-ECANCELED, "the session was locked");
    /* Covered at once - before the secure screen even starts. */
    set_hold(true);
    if (!was)
        klog_info("Session: '%s' locked the screen", name);
    semaphore_up(&wake);
    return 0;
}

int64_t session_secure_info(int64_t caller_pid, struct login_info *user_info)
{
    if (!session_is_secure_screen(caller_pid))
        return -EPERM;
    struct login_info out;
    memset(&out, 0, sizeof out);
    if (!session_user(out.last_name, sizeof out.last_name, NULL))
        return -ENOENT;
    uint64_t f = spin_lock_irqsave(&secure_lock);
    int why = locked ? LOGIN_SECURE_LOCKED : mode;
    spin_unlock_irqrestore(&secure_lock, f);
    if (copy_to_user(user_info, &out, sizeof out) < 0)
        return -EFAULT;
    return why;
}

/* ---------------------------------------------------- the curtain's look -- */

static void lock_look_default(struct login_lock_look *out)
{
    memset(out, 0, sizeof *out);
    out->version = LOGIN_LOCK_LOOK_VERSION;
    out->flags = LOGIN_LOCK_LOOK_24H;   /* desktop_prefs.h: format_24h's default */
    out->week_start = 1;                /* Monday                                */
    out->date_format = 0;               /* dmy                                   */
}

bool session_lock_look_valid(const struct login_lock_look *look)
{
    return look->version == LOGIN_LOCK_LOOK_VERSION &&
           (look->flags & ~LOGIN_LOCK_LOOK_ALL) == 0 &&
           (look->week_start == 1 || look->week_start == 6 || look->week_start == 7) &&
           look->date_format <= 2 && look->reserved == 0;
}

int session_lock_look_store(const struct login_lock_look *look)
{
    if (!session_lock_look_valid(look))
        return -EINVAL;
    uint64_t f = spin_lock_irqsave(&secure_lock);
    lock_look = *look;
    lock_look_given = true;
    spin_unlock_irqrestore(&secure_lock, f);
    return 0;
}

void session_lock_look_current(struct login_lock_look *out)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    if (lock_look_given)
        *out = lock_look;
    else
        lock_look_default(out);
    spin_unlock_irqrestore(&secure_lock, f);
}

int session_lock_look_set(int64_t caller_pid, const struct login_lock_look *look_user)
{
    if (caller_pid == 0 || caller_pid != session_desktop_pid())
        return -EPERM;
    if (!session_user(NULL, 0, NULL))
        return -ENOENT;
    struct login_lock_look look;
    if (copy_from_user(&look, look_user, sizeof look) < 0)
        return -EFAULT;
    return session_lock_look_store(&look);
}

int session_secure_look(int64_t caller_pid, struct login_lock_look *look_user)
{
    if (!session_is_secure_screen(caller_pid))
        return -EPERM;
    if (!session_user(NULL, 0, NULL))
        return -ENOENT;
    struct login_lock_look out;
    session_lock_look_current(&out);
    if (copy_to_user(look_user, &out, sizeof out) < 0)
        return -EFAULT;
    return 0;
}

int session_unlock(int64_t caller_pid, const char *password_user)
{
    if (!session_is_secure_screen(caller_pid))
        return -EPERM;
    char who[ACCOUNT_NAME_MAX], secret[ACCOUNT_PASSWORD_MAX + 1];
    if (!session_user(who, sizeof who, NULL))
        return -ENOENT;
    long got = copy_string_from_user(secret, password_user, sizeof secret);
    if (got < 0) {
        secure_zero(secret, sizeof secret);
        return got == -ENAMETOOLONG ? -EACCES : (int)got;
    }
    struct cred whose;
    uint64_t f = spin_lock_irqsave(&secure_lock);
    uint64_t round = session_round;
    spin_unlock_irqrestore(&secure_lock, f);
    if (!session_user(NULL, 0, &whose)) {
        secure_zero(secret, sizeof secret);
        return -ENOENT;
    }
    /* The same check and the same wait after wrong passwords as at the
     * login screen (S10): no faster way to guess. */
    int verdict = account_check_password(who, secret, NULL);
    secure_zero(secret, sizeof secret);
    if (verdict != 0)
        return verdict;
    /* The check is slow (the key derivation, accountk's round trip):
     * decided again now (audit 8, K984). If the session ended meanwhile
     * - and another person's may have begun and locked - or this is no
     * longer the secure screen, the password unlocks nothing. */
    struct cred now;
    f = spin_lock_irqsave(&secure_lock);
    bool same = round == session_round && caller_pid == screen_pid;
    spin_unlock_irqrestore(&secure_lock, f);
    if (!same || !session_user(NULL, 0, &now) || now.uid != whose.uid)
        return -ENOENT;
    f = spin_lock_irqsave(&secure_lock);
    if (round != session_round) {       /* a logout after the look above */
        spin_unlock_irqrestore(&secure_lock, f);
        return -ENOENT;
    }
    bool was = locked;
    locked = false;
    unlocked_by_it = true;
    memset(fails, 0, sizeof fails);
    spin_unlock_irqrestore(&secure_lock, f);
    /* The hold goes now; the desktop is seen once the screen has ended. */
    set_hold(false);
    if (was)
        klog_info("Session: '%s' unlocked the screen", who);
    return 0;
}

void session_secure_logged_out(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    session_round++;
    lock_look_given = false;            /* the next person's own, or the defaults */
    bool was = locked || giving_up;
    locked = false;
    giving_up = false;
    memset(fails, 0, sizeof fails);
    spin_unlock_irqrestore(&secure_lock, f);
    rootprompt_logged_out();
    stop_screen();
    if (was)
        set_hold(false);
    semaphore_up(&wake);
}

/* ------------------------------------------------------------ tests -- */

/* Not in a release kernel (K1400 review F9; GNUmakefile's
 * RELEASE_VARIANT_SOURCES): only the kernel tests call these, and they
 * can make the kernel believe things - a lock nobody asked for, a program
 * posing as the secure screen. A release kernel links without them; a
 * caller outside the tests would fail its link. */
#ifndef KOVALEN_RELEASE
static bool posed;                      /* session_secure_test_pose's      */

bool session_secure_test_pose(struct process *p, uint64_t request)
{
    if (p != NULL)
        process_get(p);
    uint64_t f = spin_lock_irqsave(&secure_lock);
    bool ok = screen == NULL || posed;
    struct process *old = NULL;
    if (ok) {
        old = screen;
        screen = p;
        posed = p != NULL;
        __atomic_store_n(&screen_pid, p != NULL ? process_pid(p) : 0, __ATOMIC_RELEASE);
        if (p != NULL)
            mode = LOGIN_SECURE_ROOT;
        screen_request = p != NULL ? request : 0;
    }
    spin_unlock_irqrestore(&secure_lock, f);
    if (!ok) {
        if (p != NULL)
            process_put(p);
        return false;
    }
    if (old != NULL)
        process_put(old);
    return true;
}

void session_secure_test_program(const char *const *argv, size_t argc)
{
    test_argv = argv;
    test_argc = argc;
}

void session_secure_test_attention(void)
{
    on_attention();
}

void session_secure_test_lock(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    locked = true;
    spin_unlock_irqrestore(&secure_lock, f);
    set_hold(true);
    semaphore_up(&wake);
}

void session_secure_test_pause(bool pause)
{
    if (pause)
        mutex_lock(&tick_mutex);
    else
        mutex_unlock(&tick_mutex);
}

void session_secure_test_stop_hook(void (*hook)(void))
{
    __atomic_store_n(&stop_test_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool session_secure_test_stop_hook_disarm(void)
{
    return __atomic_exchange_n(&stop_test_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

int64_t session_secure_test_screen_pid(void)
{
    return __atomic_load_n(&screen_pid, __ATOMIC_ACQUIRE);
}

int session_secure_test_starts(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    int n = test_starts;
    spin_unlock_irqrestore(&secure_lock, f);
    return n;
}

bool session_secure_test_gave_up(void)
{
    uint64_t f = spin_lock_irqsave(&secure_lock);
    bool gave_up = giving_up;
    spin_unlock_irqrestore(&secure_lock, f);
    return gave_up;
}
#endif /* KOVALEN_RELEASE */
