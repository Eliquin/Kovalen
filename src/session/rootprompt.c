/*
 * session/rootprompt.c - root's password on the kernel's secure screen
 * (K1400; rootprompt.h says what and why).
 *
 * THE WAY OF A REQUEST
 *   1. The root dialog (/bin/portalk, named by the desktop) calls
 *      LOGIN_ROOT_RUN with an empty password and its struct
 *      login_root_ask. rootrun.c checks the caller and the request as it
 *      always did, then rootprompt_gate: the ask is checked, the asking
 *      program looked up (the kernel's own name for it, never the
 *      dialog's words), the request's SHA-256 kept, and the request
 *      WAITS. The secure screen's thread is woken. -EINPROGRESS.
 *   2. The thread (secure.c) starts /bin/login --secure for it, as for
 *      Ctrl+Alt+Del: the desktop's frames are dropped and all input goes
 *      to it. SHOWN.
 *   3. login --secure reads LOGIN_SECURE_ROOT_INFO and shows who asks and
 *      for what; the person types root's password; LOGIN_SECURE_ROOT_ANSWER
 *      checks it as the login screen does (the waits after wrong tries
 *      are the account service's, per account). Right: GRANTED, and the
 *      secure screen exits. Wrong: said there, try again. Cancel or Esc
 *      (a NULL answer), or the screen ending any other way: REFUSED.
 *   4. The dialog, calling again every 100 ms with the same bytes, gets 0
 *      from the gate and rootrun.c starts the job exactly as before (the
 *      caller its parent, its pipes): the asking program hears the answer
 *      the way it always did. The dialog never sees the password.
 *
 * WHAT ENDS A REQUEST ON ITS OWN (rootprompt_tick, every 200 ms from the
 * secure screen's thread): LOGIN_ROOT_ASK_WAIT_MS without an answer
 * (-ETIMEDOUT), the asking program ending (-ECANCELED), the desktop that
 * named the dialog gone (-EPIPE), the dialog itself ending (nothing to
 * tell), a lock or the rescue console (secure.c: -ECANCELED). The thread
 * then ends a secure screen that still shows it.
 *
 * Locks: `prompt_lock` (a spinlock) guards the state only. Process
 * lookups, the password check and the security log are done outside it;
 * what they decided is applied only if the request is still the same one
 * (`seq`, bumped for every new request and every end).
 */
#include "session/rootprompt.h"
#include "session/secure.h"
#include "session/session.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/uaccess.h"
#include "security/security.h"
#include "security/agents.h"
#include "abi/security.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "lib/sha256.h"
#include "mm/kheap.h"

static struct spinlock prompt_lock = SPINLOCK_INIT("root prompt");
/* Under prompt_lock. */
static struct {
    enum rootprompt_phase phase;
    uint64_t seq;                       /* this request (or its end)        */
    int64_t  dialog, desktop, asker;    /* bound to these                   */
    int64_t  screen;                    /* the secure screen showing it     */
    uint8_t  hash[SHA256_SIZE];         /* the request's bytes              */
    uint64_t deadline;                  /* uptime: runs out / dropped       */
    int      refusal;                   /* REFUSED: the dialog's answer     */
    uint32_t uid;                       /* the person, for the log          */
} st;
/* What the secure screen shows: written while WAITING is set up (before
 * the phase says so), read under prompt_lock. ~3 KiB: not on a stack. */
static struct login_secure_root shown;
static uint64_t next_seq = 1;

static void reset_locked(void)
{
    st.phase = ROOTPROMPT_NONE;
    st.seq = next_seq++;
    st.dialog = st.desktop = st.asker = st.screen = 0;
    memset(st.hash, 0, sizeof st.hash);
    st.deadline = 0;
    st.refusal = 0;
    st.uid = 0;
    memset(&shown, 0, sizeof shown);
}

static const char *phase_name(enum rootprompt_phase p)
{
    switch (p) {
    case ROOTPROMPT_WAITING: return "waiting";
    case ROOTPROMPT_SHOWN:   return "shown";
    case ROOTPROMPT_GRANTED: return "granted";
    case ROOTPROMPT_REFUSED: return "refused";
    default:                 return "none";
    }
}

/* End a waiting or shown request `seq` with `err` (prompt_lock NOT held).
 * True if it was ended here (then the log says why, once). */
static bool end_request(uint64_t seq, int err, const char *why)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool ours = st.seq == seq &&
                (st.phase == ROOTPROMPT_WAITING || st.phase == ROOTPROMPT_SHOWN);
    uint32_t uid = st.uid;
    int64_t dialog = st.dialog;
    if (ours) {
        st.phase = ROOTPROMPT_REFUSED;
        st.refusal = err;
        st.seq = next_seq++;            /* a late answer to it changes nothing */
        st.deadline = timer_uptime_ms() + ROOTPROMPT_COLLECT_MS;
    }
    spin_unlock_irqrestore(&prompt_lock, f);
    if (ours)
        security_event(SECURITY_EVENT_ROOT_DIALOG, uid, dialog, "root",
                       "root's password not given on the secure screen: %s", why);
    return ours;
}

/* ------------------------------------------------------- the ask ---- */

int rootprompt_ask_ok(const struct login_root_ask *ask)
{
    if (ask == NULL || ask->version != LOGIN_ROOT_ASK_VERSION || ask->reserved != 0 ||
        (ask->look & ~LOGIN_ROOT_LOOK_ALL) != 0)
        return -EINVAL;
    if (ask->text_size != 100 && ask->text_size != 125 && ask->text_size != 150)
        return -EINVAL;
    if (memchr(ask->title, '\0', sizeof ask->title) == NULL)
        return -EINVAL;
    if (ask->asker <= 0)
        return -EINVAL;
    return 0;
}

void rootprompt_title_shown(const char *title, char out[LOGIN_ROOT_TITLE_MAX])
{
    out[0] = '\0';
    if (title == NULL || memchr(title, '\0', LOGIN_ROOT_TITLE_MAX) == NULL)
        return;
    /* The kernel's own rule for text a root prompt shows: valid UTF-8, no
     * control character, nothing invisible or that turns text around - a
     * title can't hide part of itself or pose as two lines. */
    if (!login_root_text_shown_ok(title))
        return;
    strlcpy(out, title, LOGIN_ROOT_TITLE_MAX);
}

/* Who asks, as the kernel knows it: a live program of the person. The
 * identity on the secure screen comes from here, never from the dialog:
 * a system program (the boot image's /bin) by its name, any other by its
 * whole path, an agent's program marked with the agent's name. */
static int describe_asker(int64_t pid, uint32_t person_uid, struct login_secure_root *out)
{
    struct process *p = process_find(pid);
    if (p == NULL)
        return -ESRCH;
    int err = 0;
    struct cred c = process_cred(p);
    if (process_has_ended(p) || c.uid != person_uid) {
        err = -ESRCH;
    } else {
        out->asker = pid;
        if (p->system_program) {
            out->flags |= LOGIN_SECURE_ROOT_SYSTEM;
            strlcpy(out->program, p->name, sizeof out->program);
        } else {
            strlcpy(out->program, p->path[0] != '\0' ? p->path : p->name,
                    sizeof out->program);
        }
        if (c.agent != 0) {
            out->flags |= LOGIN_SECURE_ROOT_AGENT;
            char name[AGENT_NAME_MAX];
            if (agent_name_of(c.agent, name))
                strlcpy(out->agent, name, sizeof out->agent);
            else
                ksnprintf(out->agent, sizeof out->agent, "agent %u", (unsigned)c.agent);
        }
    }
    process_put(p);
    return err;
}

static struct mutex begin_mutex = MUTEX_INIT(begin_mutex, "root prompt begin");
static int64_t begin_locked(struct process *me, const struct login_root_ask *ask,
                            const struct rootprompt_job *job, const uint8_t hash[SHA256_SIZE],
                            const char *person, uint32_t uid, struct login_secure_root *d);

/* Begin a request for the dialog `me` (none is on). */
static int64_t begin(struct process *me, const struct login_root_ask *ask,
                     const struct rootprompt_job *job, const uint8_t hash[SHA256_SIZE])
{
    if (ask == NULL || rootprompt_ask_ok(ask) < 0)
        return -EINVAL;
    char person[ACCOUNT_NAME_MAX];
    struct cred person_cred;
    if (!session_user(person, sizeof person, &person_cred))
        return -EPERM;
    /* Root has only its built-in password: it opens nothing (as before),
     * so no secure screen is shown for a password that can't work. */
    if (account_must_change_password("root"))
        return -ENOKEY;
    /* Built in a private copy, then copied in under prompt_lock:
     * describe_asker looks processes up (process_lock), which must not
     * happen under a spinlock of ours. The copy is static (~3 KiB, not on
     * a kernel stack) and so one at a time: begin_mutex. */
    static struct login_secure_root fresh;
    mutex_lock(&begin_mutex);
    int64_t result = begin_locked(me, ask, job, hash, person, person_cred.uid, &fresh);
    mutex_unlock(&begin_mutex);
    return result;
}

static int64_t begin_locked(struct process *me, const struct login_root_ask *ask,
                            const struct rootprompt_job *job, const uint8_t hash[SHA256_SIZE],
                            const char *person, uint32_t uid, struct login_secure_root *d)
{
    memset(d, 0, sizeof *d);
    int err = describe_asker(ask->asker, uid, d);
    if (err < 0)
        return err;
    d->look = ask->look;
    d->text_size = ask->text_size;
    rootprompt_title_shown(ask->title, d->title);
    strlcpy(d->person, person, sizeof d->person);
    strlcpy(d->action, job->action, sizeof d->action);
    if (strlen(job->what) >= sizeof d->what)
        return -EINVAL;                 /* never shown cut */
    strlcpy(d->what, job->what, sizeof d->what);

    uint64_t f = spin_lock_irqsave(&prompt_lock);
    if (st.phase != ROOTPROMPT_NONE) {
        spin_unlock_irqrestore(&prompt_lock, f);
        return -EBUSY;
    }
    reset_locked();
    st.phase = ROOTPROMPT_WAITING;
    st.dialog = process_pid(me);
    st.desktop = session_desktop_pid();
    st.asker = ask->asker;
    memcpy(st.hash, hash, SHA256_SIZE);
    st.deadline = timer_uptime_ms() + LOGIN_ROOT_ASK_WAIT_MS;
    st.uid = uid;
    shown = *d;
    spin_unlock_irqrestore(&prompt_lock, f);
    security_event(SECURITY_EVENT_ROOT_DIALOG, uid, process_pid(me), "root",
                   "root's password asked on the secure screen for %s (asked by %s): %.80s",
                   d->action, d->program, d->what);
    session_secure_wake();
    return -EINPROGRESS;
}

/* ------------------------------------------------------- the gate --- */

/* What the dialog `dialog` gets for a request with `hash` while one is
 * on (prompt_lock held). *done: the state was used up or ended. */
static int64_t collect_locked(int64_t dialog, const uint8_t hash[SHA256_SIZE], bool *done)
{
    *done = false;
    if (st.phase == ROOTPROMPT_NONE || st.dialog != dialog)
        return -ENOENT;                 /* not this dialog's: the caller decides */
    if (memcmp(st.hash, hash, SHA256_SIZE) != 0) {
        /* The bytes changed between two calls: what the person saw (or
         * would see) is not what would run. Ended, never started. */
        reset_locked();
        *done = true;
        return -EINVAL;
    }
    switch (st.phase) {
    case ROOTPROMPT_WAITING:
    case ROOTPROMPT_SHOWN:
        return -EINPROGRESS;
    case ROOTPROMPT_GRANTED:
        reset_locked();                 /* one job per password */
        *done = true;
        return 0;
    default: {
        int err = st.refusal != 0 ? st.refusal : -ECANCELED;
        reset_locked();
        *done = true;
        return err;
    }
    }
}

int64_t rootprompt_gate(struct process *me, const struct login_root_ask *ask,
                        const struct rootprompt_job *job)
{
    if (me == NULL || job == NULL || job->request == NULL || job->what == NULL ||
        job->action == NULL)
        return -EINVAL;
    uint8_t hash[SHA256_SIZE];
    sha256(job->request, job->size, hash);
    bool done;
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    int64_t result = collect_locked(process_pid(me), hash, &done);
    bool other = result == -ENOENT && st.phase != ROOTPROMPT_NONE;
    spin_unlock_irqrestore(&prompt_lock, f);
    if (result != -ENOENT)
        return result;
    if (other)
        return -EBUSY;                  /* another dialog's request is on */
    return begin(me, ask, job, hash);
}

/* ---------------------------------------------- the screen's thread -- */

bool rootprompt_wanted(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool w = st.phase == ROOTPROMPT_WAITING;
    spin_unlock_irqrestore(&prompt_lock, f);
    return w;
}

bool rootprompt_showing(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool s = st.phase == ROOTPROMPT_SHOWN;
    spin_unlock_irqrestore(&prompt_lock, f);
    return s;
}

void rootprompt_screen_started(int64_t pid)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    if (st.phase == ROOTPROMPT_WAITING) {
        st.phase = ROOTPROMPT_SHOWN;
        st.screen = pid;
    }
    spin_unlock_irqrestore(&prompt_lock, f);
}

void rootprompt_screen_ended(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool shown_one = st.phase == ROOTPROMPT_SHOWN;
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    if (shown_one)
        end_request(seq, -ECANCELED, "the secure screen ended without an answer");
}

void rootprompt_refuse(int err, const char *why)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    end_request(seq, err, why);
}

/* Is `pid` a live process? */
static bool alive(int64_t pid)
{
    if (pid == 0)
        return false;
    struct process *p = process_find(pid);
    if (p == NULL)
        return false;
    bool live = !process_has_ended(p);
    process_put(p);
    return live;
}

void rootprompt_tick(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    enum rootprompt_phase phase = st.phase;
    uint64_t seq = st.seq, deadline = st.deadline;
    int64_t dialog = st.dialog, asker = st.asker, desktop = st.desktop;
    spin_unlock_irqrestore(&prompt_lock, f);
    if (phase == ROOTPROMPT_NONE)
        return;
    uint64_t now = timer_uptime_ms();
    bool open = phase == ROOTPROMPT_WAITING || phase == ROOTPROMPT_SHOWN;
    if (!alive(dialog)) {
        /* Nobody to answer: dropped (its job can never start now). */
        f = spin_lock_irqsave(&prompt_lock);
        if (st.seq == seq)
            reset_locked();
        spin_unlock_irqrestore(&prompt_lock, f);
        if (open)
            klog_info("Root prompt: the root dialog (process %ld) ended while %s",
                      (long)dialog, phase_name(phase));
        return;
    }
    if (open) {
        if (now >= deadline)
            end_request(seq, -ETIMEDOUT, "no answer in time");
        else if (!alive(asker))
            end_request(seq, -ECANCELED, "the program that asked has ended");
        else if (session_desktop_pid() != desktop)
            end_request(seq, -EPIPE, "the desktop that started the dialog has ended");
        return;
    }
    if (now >= deadline) {              /* a grant or refusal never collected */
        f = spin_lock_irqsave(&prompt_lock);
        if ((st.phase == ROOTPROMPT_GRANTED || st.phase == ROOTPROMPT_REFUSED) &&
            st.dialog == dialog && st.deadline == deadline)
            reset_locked();
        spin_unlock_irqrestore(&prompt_lock, f);
    }
}

void rootprompt_logged_out(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    reset_locked();
    spin_unlock_irqrestore(&prompt_lock, f);
}

/* ------------------------------------------------ the secure screen -- */

/* Is `pid` the secure screen showing the request? (prompt_lock held) */
static bool screen_of_locked(int64_t pid)
{
    return pid != 0 && st.phase == ROOTPROMPT_SHOWN && st.screen == pid &&
           session_is_secure_screen(pid);
}

int64_t rootprompt_info(int64_t pid, struct login_secure_root *user_out)
{
    if (!session_is_secure_screen(pid))
        return -EPERM;
    /* A copy taken under the lock (~3 KiB: on the heap, not the stack),
     * then copied out without it - copy_to_user may fault and sleep. */
    struct login_secure_root *copy = kmalloc(sizeof *copy);
    if (copy == NULL)
        return -ENOMEM;
    /* The screen may ask before the thread that started it has said so
     * (rootprompt_screen_started runs after the spawn returns, and the
     * new program can be quicker): the secure screen started for a root
     * request (its mode, read before our lock) takes the waiting one. */
    bool root_screen = session_secure_is_root_screen(pid);
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    if (root_screen && st.phase == ROOTPROMPT_WAITING) {
        st.phase = ROOTPROMPT_SHOWN;
        st.screen = pid;
    }
    bool ok = screen_of_locked(pid);
    if (ok) {
        *copy = shown;
        uint64_t now = timer_uptime_ms();
        copy->seconds_left = st.deadline > now ? (uint32_t)((st.deadline - now + 999) / 1000) : 0;
    }
    spin_unlock_irqrestore(&prompt_lock, f);
    int64_t result = !ok ? -ENOENT
                   : copy_to_user(user_out, copy, sizeof *copy) < 0 ? -EFAULT
                                                                    : 0;
    kfree(copy);
    return result;
}

/* The verdict on root's password for the request `seq` the screen `pid`
 * shows: applied only if it is still that request on that screen. */
static int64_t decide(int64_t pid, uint64_t seq, int verdict)
{
    if (verdict == -ENOKEY) {
        end_request(seq, -ENOKEY, "root has only its built-in password");
        return -ENOKEY;
    }
    if (verdict == -EAGAIN || verdict == -EHOSTDOWN || verdict == -ETIMEDOUT)
        return verdict;                 /* said on the screen; try again there */
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool same = st.seq == seq &&
                (pid == 0 ? st.phase == ROOTPROMPT_SHOWN : screen_of_locked(pid));
    uint32_t uid = st.uid;
    int64_t dialog = st.dialog;
    if (same && verdict == 0) {
        st.phase = ROOTPROMPT_GRANTED;
        st.seq = next_seq++;
        st.deadline = timer_uptime_ms() + ROOTPROMPT_COLLECT_MS;
    }
    spin_unlock_irqrestore(&prompt_lock, f);
    if (!same)
        return -ENOENT;                 /* ended while the password was checked */
    if (verdict == 0) {
        security_event(SECURITY_EVENT_ROOT_DIALOG, uid, dialog, "root",
                       "root's password given on the secure screen");
        return 0;
    }
    /* The account service counted and logged the wrong try; this says
     * where it was typed. The request stays: the person tries again. */
    security_event(SECURITY_EVENT_ROOT_DIALOG, uid, dialog, "root",
                   "wrong root password on the secure screen");
    return -EACCES;
}

int64_t rootprompt_answer(int64_t pid, const char *user_password)
{
    if (!session_is_secure_screen(pid))
        return -EPERM;
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool ok = screen_of_locked(pid);
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    if (!ok)
        return -ENOENT;
    if (user_password == NULL) {
        end_request(seq, -ECANCELED, "the person refused");
        return 0;
    }
    char secret[ACCOUNT_PASSWORD_MAX + 1];
    long got = copy_string_from_user(secret, user_password, sizeof secret);
    if (got < 0) {
        secure_zero(secret, sizeof secret);
        return got == -ENAMETOOLONG ? -EACCES : (int)got;
    }
    int verdict = account_must_change_password("root") ? -ENOKEY
                : account_check_password("root", secret, NULL);
    secure_zero(secret, sizeof secret);
    if (verdict != 0 && verdict != -ENOKEY && verdict != -EAGAIN && verdict != -EHOSTDOWN &&
        verdict != -ETIMEDOUT)
        verdict = -EACCES;              /* any other refusal is a wrong password */
    return decide(pid, seq, verdict);
}

/* ------------------------------------------------------------ tests -- */

enum rootprompt_phase rootprompt_test_phase(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    enum rootprompt_phase p = st.phase;
    spin_unlock_irqrestore(&prompt_lock, f);
    return p;
}

void rootprompt_test_begin(int64_t dialog, int64_t desktop, int64_t asker,
                           const struct rootprompt_job *job)
{
    uint8_t hash[SHA256_SIZE];
    sha256(job->request, job->size, hash);
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    reset_locked();
    st.phase = ROOTPROMPT_SHOWN;        /* as if the screen showed it */
    st.dialog = dialog;
    st.desktop = desktop;
    st.asker = asker;
    memcpy(st.hash, hash, SHA256_SIZE);
    st.deadline = timer_uptime_ms() + LOGIN_ROOT_ASK_WAIT_MS;
    strlcpy(shown.what, job->what, sizeof shown.what);
    strlcpy(shown.action, job->action, sizeof shown.action);
    spin_unlock_irqrestore(&prompt_lock, f);
}

int64_t rootprompt_test_collect(int64_t dialog, const struct rootprompt_job *job)
{
    uint8_t hash[SHA256_SIZE];
    sha256(job->request, job->size, hash);
    bool done;
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    int64_t r = collect_locked(dialog, hash, &done);
    spin_unlock_irqrestore(&prompt_lock, f);
    return r;
}

int64_t rootprompt_test_verdict(int verdict)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    return decide(0, seq, verdict);
}

void rootprompt_test_reset(void)
{
    rootprompt_logged_out();
}

void rootprompt_test_expire(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    st.deadline = timer_uptime_ms();
    spin_unlock_irqrestore(&prompt_lock, f);
}
