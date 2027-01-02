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
 * then ends a secure screen that still shows it. A lock or the rescue
 * console also drops a grant not yet collected, and the gate looks once
 * more before a granted job starts: the asking program still lives, the
 * desktop is the same, nothing is locked (K1400 review F7). No request
 * begins while the session is locked or the rescue console runs (F6).
 *
 * CTRL+ALT+DEL FIRST (owner, 31 December 2026: "Require Ctrl Alt Del";
 * K1400 review F1). A screen a program draws can look exactly like this
 * one, so the password field opens only after the person presses
 * Ctrl+Alt+Del on the real screen - the key no program ever receives
 * (input.c calls the kernel's handler; secure.c passes it here). On a
 * copy, the same press brings up the real secure screen instead. A press
 * counts LOGIN_SECURE_ROOT_ARM_MS after the screen took the request, not
 * before; every request needs its own (reset_locked).
 *
 * ONE SCREEN, ONE REQUEST (K1400 review F4): the thread starts a secure
 * screen for the request waiting then (its `seq`), and that screen may
 * read and answer that request only: INFO gives its number, ANSWER must
 * pass it back. A screen whose request ended never takes the next one;
 * the thread ends it.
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
    int64_t  screen;                    /* the secure screen showing it (0:
                                         * none yet): bound once, never moved */
    uint8_t  hash[SHA256_SIZE];         /* the request's bytes              */
    uint64_t deadline;                  /* uptime: runs out / dropped       */
    int      refusal;                   /* REFUSED: the dialog's answer     */
    uint32_t uid;                       /* the person, for the log          */
    uint64_t shown_at;                  /* uptime of the screen's first frame
                                         * on the display with it (0: none
                                         * yet; review 2 N2)                */
    bool     new_account;               /* it creates an account (K1401)    */
    char     fresh[LOGIN_ROOT_NEW_PASSWORD_MAX + 1]; /* GRANTED: that account's
                                         * password, typed on the screen, for
                                         * the job's input; wiped on reset  */
    bool     attended;                  /* Ctrl+Alt+Del on it, armed (F1)   */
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
    st.shown_at = 0;
    st.attended = false;                /* each request needs its own press */
    st.new_account = false;
    secure_zero(st.fresh, sizeof st.fresh);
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
        secure_zero(st.fresh, sizeof st.fresh);     /* nothing kept (N4) */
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

/* `in` as the secure screen may show it (K1400 review F2): as it is when
 * the kernel's rule for shown text passes and it holds no backslash; else
 * every byte outside printable ASCII written as \xNN and a backslash as
 * \\ - so a name can never add a line, hide part of itself or turn text
 * around, and what is shown still tells every byte. False if that does
 * not fit in `size` (never shown cut). */
bool rootprompt_shown_or_escaped(const char *in, char *out, size_t size)
{
    if (in == NULL || out == NULL || size == 0)
        return false;
    if (login_root_text_shown_ok(in) && strchr(in, '\\') == NULL) {
        if (strlen(in) >= size)
            return false;
        strlcpy(out, in, size);
        return true;
    }
    size_t o = 0;
    for (const unsigned char *c = (const unsigned char *)in; *c != '\0'; c++) {
        char one[5];
        size_t n;
        if (*c == '\\') {
            one[0] = '\\';
            one[1] = '\\';
            n = 2;
        } else if (*c < 0x20 || *c >= 0x7F) {
            ksnprintf(one, sizeof one, "\\x%02x", *c);
            n = 4;
        } else {
            one[0] = (char)*c;
            n = 1;
        }
        if (o + n >= size)
            return false;
        memcpy(out + o, one, n);
        o += n;
    }
    out[o] = '\0';
    return true;
}

/* Does the job show whole on the secure screen (K1400 review F8)? Its
 * lines, each one row per LOGIN_SECURE_ROOT_ROW_BYTES bytes (rounded up;
 * an empty line a row), at most LOGIN_SECURE_ROOT_WHAT_ROWS rows - the
 * root dialog's own rule. The card then fits a real screen at every text
 * size (tests/host/login_test.c), and login --secure refuses to offer the
 * password field for a card that still doesn't fit. */
bool rootprompt_job_shows_whole(const char *what)
{
    if (what == NULL)
        return false;
    uint32_t rows = 0;
    const char *line = what;
    for (;;) {
        const char *end = strchr(line, '\n');
        size_t length = end != NULL ? (size_t)(end - line) : strlen(line);
        rows += length == 0 ? 1u
                            : (uint32_t)((length + LOGIN_SECURE_ROOT_ROW_BYTES - 1) /
                                         LOGIN_SECURE_ROOT_ROW_BYTES);
        if (rows > LOGIN_SECURE_ROOT_WHAT_ROWS)
            return false;
        if (end == NULL)
            return true;
        line = end + 1;
    }
}

/* Who asks, as the kernel knows it: a live program of the person. The
 * identity on the secure screen comes from here, never from the dialog:
 * a system program (the boot image's /bin) by its name, any other by its
 * whole path, an agent's program marked with the agent's name. */
int rootprompt_describe_asker(int64_t pid, uint32_t person_uid, struct login_secure_root *out)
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
        /* A system program by its name; any other by its whole path.
         * Either through the shown-text rule (F2): a file may be named
         * with any byte but '/' and NUL. */
        const char *name = p->system_program ? p->name
                         : p->path[0] != '\0' ? p->path
                                              : p->name;
        if (p->system_program)
            out->flags |= LOGIN_SECURE_ROOT_SYSTEM;
        if (!rootprompt_shown_or_escaped(name, out->program, sizeof out->program))
            err = -E2BIG;
        if (c.agent != 0) {
            out->flags |= LOGIN_SECURE_ROOT_AGENT;
            char agent[AGENT_NAME_MAX];
            if (agent_name_of(c.agent, agent) && login_root_text_shown_ok(agent))
                strlcpy(out->agent, agent, sizeof out->agent);
            else
                ksnprintf(out->agent, sizeof out->agent, "agent %u", (unsigned)c.agent);
        }
    }
    process_put(p);
    return err;
}

#ifndef KOVALEN_RELEASE
static uint64_t root_checks;            /* rootprompt_test_root_checks() */
#endif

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
    /* Not while the session is locked or the rescue console has the
     * computer (F6): a request would only wait behind the lock, then a
     * second secure screen would ask right after the unlock - training
     * people to type passwords into back-to-back prompts. */
    if (session_locked() || session_rescue_active())
        return -ECANCELED;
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
    int err = rootprompt_describe_asker(ask->asker, uid, d);
    if (err < 0)
        return err;
    if (!rootprompt_job_shows_whole(job->what))
        return -E2BIG;                  /* never shown cut, never off-screen */
    d->look = ask->look;
    d->text_size = ask->text_size;
    rootprompt_title_shown(ask->title, d->title);
    strlcpy(d->person, person, sizeof d->person);
    strlcpy(d->action, job->action, sizeof d->action);
    if (job->new_account)
        d->flags |= LOGIN_SECURE_ROOT_NEW_ACCOUNT;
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
    st.new_account = job->new_account;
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
static int64_t collect_locked(int64_t dialog, const uint8_t hash[SHA256_SIZE], bool *done,
                              int64_t *asker, int64_t *desktop, char *fresh, size_t fresh_size,
                              bool *changed, uint32_t *uid)
{
    *done = false;
    *changed = false;
    *asker = st.asker;
    *desktop = st.desktop;
    *uid = st.uid;                      /* before any reset: the log's who */
    if (st.phase == ROOTPROMPT_NONE || st.dialog != dialog)
        return -ENOENT;                 /* not this dialog's: the caller decides */
    if (memcmp(st.hash, hash, SHA256_SIZE) != 0) {
        /* The bytes changed between two calls: what the person saw (or
         * would see) is not what would run. Ended, never started - and
         * logged by the caller (changed_logged), as only a bug or
         * tampering gets here (audit 16, R2-7). */
        reset_locked();
        *done = true;
        *changed = true;
        return -EINVAL;
    }
    switch (st.phase) {
    case ROOTPROMPT_WAITING:
    case ROOTPROMPT_SHOWN:
        return -EINPROGRESS;
    case ROOTPROMPT_GRANTED:
        /* A new account's password goes to the caller's kernel buffer
         * (rootrun.c gives it to the job), then is wiped here. */
        if (fresh != NULL && fresh_size > 0)
            strlcpy(fresh, st.fresh, fresh_size);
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

static bool alive(int64_t pid);

/* A grant just collected (used up): is it still wanted (F7)? The person
 * allowed it for a program and a desktop that may have gone since, or
 * the session may have been locked; then it is dropped and nothing runs.
 * 0: start the job. */
/* THE COMMIT POINT (outside review of src/session, SESSION-01, 1 January
 * 2027): the person's yes is final once this check passes. A lock that
 * comes a moment later, on another CPU, does not take back a job the
 * person already confirmed on the secure screen, any more than it stops a
 * program they started just before locking: the job starts, and its
 * windows wait behind the lock screen. What a lock before this point
 * does - the job refused and logged - is what the check is for. */
static int64_t still_wanted(int64_t dialog, uint32_t uid, int64_t asker, int64_t desktop)
{
    const char *why = NULL;
    int64_t err = 0;
    if (session_locked() || session_rescue_active()) {
        err = -ECANCELED;
        why = "the session was locked";
    } else if (!alive(asker)) {
        err = -ECANCELED;
        why = "the program that asked has ended";
    } else if (session_desktop_pid() != desktop) {
        err = -EPIPE;
        why = "the desktop that started the dialog has ended";
    }
    if (why != NULL)
        security_event(SECURITY_EVENT_ROOT_DIALOG, uid, dialog, "root",
                       "root's password was given, but the job was not started: %s", why);
    return err;
}

/* The request's bytes changed while it was asked (collect_locked): the
 * security log says so, with the rule (prompt_lock NOT held). */
static void changed_logged(uint32_t uid, int64_t dialog)
{
    security_event(SECURITY_EVENT_ROOT_DIALOG, uid, dialog, "root",
                   "root's request was ended, nothing started: the request changed while it "
                   "was asked (its SHA-256 is not the one shown on the secure screen)");
}

int64_t rootprompt_gate(struct process *me, const struct login_root_ask *ask,
                        const struct rootprompt_job *job)
{
    if (me == NULL || job == NULL || job->request == NULL || job->what == NULL ||
        job->action == NULL)
        return -EINVAL;
    uint8_t hash[SHA256_SIZE];
    sha256(job->request, job->size, hash);
    bool done, changed;
    int64_t asker, desktop;
    uint32_t uid;
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    int64_t result = collect_locked(process_pid(me), hash, &done, &asker, &desktop,
                                    job->new_password, job->new_password_size, &changed, &uid);
    bool other = result == -ENOENT && st.phase != ROOTPROMPT_NONE;
    spin_unlock_irqrestore(&prompt_lock, f);
    if (changed)
        changed_logged(uid, process_pid(me));
    if (result == 0) {
        int64_t err = still_wanted(process_pid(me), uid, asker, desktop);
        if (err < 0 && job->new_password != NULL)
            secure_zero(job->new_password, job->new_password_size);
        return err;
    }
    if (result != -ENOENT)
        return result;
    if (other)
        return -EBUSY;                  /* another dialog's request is on */
    return begin(me, ask, job, hash);
}

/* ---------------------------------------------- the screen's thread -- */

bool rootprompt_wanted(uint64_t *request)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool w = st.phase == ROOTPROMPT_WAITING;
    if (request != NULL)
        *request = w ? st.seq : 0;
    spin_unlock_irqrestore(&prompt_lock, f);
    return w;
}

bool rootprompt_showing(uint64_t request)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    /* WAITING counts while it is the screen's own request: the screen
     * may not have read it yet. */
    bool s = request != 0 && st.seq == request &&
             (st.phase == ROOTPROMPT_SHOWN || st.phase == ROOTPROMPT_WAITING);
    spin_unlock_irqrestore(&prompt_lock, f);
    return s;
}

/* The request `request` is shown by the screen `pid` (prompt_lock held):
 * only the request that screen was started for, and only once. */
static bool bind_locked(int64_t pid, uint64_t request)
{
    if (pid == 0 || request == 0 || st.seq != request)
        return false;
    if (st.phase == ROOTPROMPT_WAITING && st.screen == 0) {
        st.phase = ROOTPROMPT_SHOWN;
        st.screen = pid;
        st.shown_at = 0;                /* armed from its first frame (N2) */
    }
    return st.phase == ROOTPROMPT_SHOWN && st.screen == pid;
}

void rootprompt_screen_started(int64_t pid, uint64_t request)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    (void)bind_locked(pid, request);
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

/* Ctrl+Alt+Del, from the kernel's keyboard path (secure.c's handler,
 * called by input.c; maybe in interrupt context: only the spinlock). It
 * counts for the request on the screen if that screen has had it for
 * LOGIN_SECURE_ROOT_ARM_MS - a press from before it showed, or in its
 * first moment, does not (owner, 31 December 2026, K1400 review F1). */
void rootprompt_presented(int64_t pid)
{
    /* The screen showing the request has put a frame on the display: from
     * now on the person can see it, and only from now does the 0.7 s
     * before a Ctrl+Alt+Del counts (second review N2: a press on a
     * program's copy while the real screen was still starting must not
     * open the real field). Only the first frame for this request. */
    uint64_t now = timer_uptime_ms();
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    if (pid != 0 && st.phase == ROOTPROMPT_SHOWN && st.screen == pid && st.shown_at == 0)
        st.shown_at = now != 0 ? now : 1;
    spin_unlock_irqrestore(&prompt_lock, f);
}

void rootprompt_attention(void)
{
    uint64_t now = timer_uptime_ms();
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    if (st.phase == ROOTPROMPT_SHOWN && st.screen != 0 && session_is_secure_screen(st.screen) &&
        st.shown_at != 0 && now >= st.shown_at + LOGIN_SECURE_ROOT_ARM_MS)
        st.attended = true;
    spin_unlock_irqrestore(&prompt_lock, f);
}

void rootprompt_refuse(int err, const char *why)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    uint64_t seq = st.seq;
    /* A grant not yet collected goes too (F7): the job must not start
     * after a lock, or with the rescue console up. */
    bool granted = st.phase == ROOTPROMPT_GRANTED;
    uint32_t uid = st.uid;
    int64_t dialog = st.dialog;
    if (granted) {
        st.phase = ROOTPROMPT_REFUSED;
        st.refusal = err;
        st.seq = next_seq++;
        st.deadline = timer_uptime_ms() + ROOTPROMPT_COLLECT_MS;
        /* A new account's password goes with the grant at once (second
         * review N4), not when the dialog collects the refusal. */
        secure_zero(st.fresh, sizeof st.fresh);
    }
    spin_unlock_irqrestore(&prompt_lock, f);
    if (granted)
        security_event(SECURITY_EVENT_ROOT_DIALOG, uid, dialog, "root",
                       "root's password was given, but the job was not started: %s", why);
    else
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
        /* A lock (or the rescue console) that came while the request was
         * being begun - after begin's check, before WAITING - found
         * nothing to refuse (second review N5): refused here, so no second
         * secure screen asks for root's password right after an unlock. */
        if (session_locked() || session_rescue_active())
            end_request(seq, -ECANCELED, "the session was locked");
        else if (now >= deadline)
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

/* May `pid` speak as the secure screen? It must be the one the kernel
 * started, and never an agent's program - checked here too, not only by
 * the login call's agent gate (the screen runs as `nobody`, no agent: a
 * program that is both is a bug, refused). */
static bool screen_caller_ok(int64_t pid)
{
    if (!session_is_secure_screen(pid))
        return false;
    struct process *p = process_find(pid);
    if (p == NULL)
        return false;
    bool ok = process_cred(p).agent == 0;
    process_put(p);
    return ok;
}

int64_t rootprompt_info(int64_t pid, struct login_secure_root *user_out)
{
    if (!screen_caller_ok(pid))
        return -EPERM;
    /* A copy taken under the lock (~3 KiB: on the heap, not the stack),
     * then copied out without it - copy_to_user may fault and sleep. */
    struct login_secure_root *copy = kmalloc(sizeof *copy);
    if (copy == NULL)
        return -ENOMEM;
    /* The screen may ask before the thread that started it has said so
     * (rootprompt_screen_started runs after the spawn returns, and the
     * new program can be quicker): the screen takes the request it was
     * started for (secure.c, read before our lock) - that one only, and
     * only if no screen has it yet (F4). */
    uint64_t bound = session_secure_root_request(pid);
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool ok = bind_locked(pid, bound) && screen_of_locked(pid);
    if (ok) {
        *copy = shown;
        copy->request = st.seq;
        if (st.attended)
            copy->flags |= LOGIN_SECURE_ROOT_ATTENDED;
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
static int64_t decide(int64_t pid, uint64_t seq, int verdict, const char *fresh)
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
        if (fresh != NULL)
            strlcpy(st.fresh, fresh, sizeof st.fresh);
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

int64_t rootprompt_answer(int64_t pid, const char *user_password, uint64_t request)
{
    return rootprompt_answer_new(pid, NULL, user_password, request);
}

/* A new account's password as typed twice on the screen (K1401): the
 * kernel's rules, before root's password is looked at. 0, -EINVAL (not
 * ended inside its field, or not the same twice), -ERANGE (fewer than
 * PASSWORD_MIN_CHARACTERS characters, a most common one, a control byte,
 * or root's built-in password: account_new_password_acceptable). */
int rootprompt_new_password_ok(const struct login_root_new_password *n)
{
    if (memchr(n->password, '\0', sizeof n->password) == NULL ||
        memchr(n->again, '\0', sizeof n->again) == NULL)
        return -EINVAL;
    if (strcmp(n->password, n->again) != 0)
        return -EINVAL;
    /* The accounts' own rule (no control byte - a newline would cut the
     * line `settings --create-account` reads - not root's built-in
     * password, and the rule for new passwords: the minimum in
     * characters, not bytes (second review N6), and not a most common
     * one, K1435): refused here, before root's grant is spent on a job
     * that would fail. */
    if (!account_new_password_acceptable(n->password))
        return -ERANGE;
    return 0;
}

/* The answer, its two strings in the caller's memory - or, for the
 * kernel tests only (`kernel`), in the kernel's: the same checks either
 * way, only the copying differs. */
static int64_t answer_from(int64_t pid, const struct login_root_new_password *user_new,
                           const char *user_password, uint64_t request, bool kernel)
{
    if (!screen_caller_ok(pid))
        return -EPERM;
    /* The request it drew, by number (F4): an answer is never applied to
     * another request than the one the person read. */
    uint64_t bound = session_secure_root_request(pid);
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool ok = request != 0 && request == bound && st.seq == request && screen_of_locked(pid);
    bool attended = st.attended;
    bool new_account = st.new_account;
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    if (!ok)
        return -ENOENT;
    /* Root's password only after Ctrl+Alt+Del on this screen (F1): not
     * checked, not counted against root, before it. Refusing needs no
     * press. */
    if (user_password != NULL && !attended)
        return -ENOTREADY;
    if (user_password == NULL) {
        end_request(seq, -ECANCELED, "the person refused");
        return 0;
    }
    /* A request that creates an account takes that account's password
     * here too, twice (owner, 31 December 2026, K1401): checked first, so
     * a slip there never counts against root; any other request takes
     * none. */
    struct login_root_new_password fresh;
    memset(&fresh, 0, sizeof fresh);
    if (new_account != (user_new != NULL))
        return -EINVAL;
    if (new_account) {
        int copied = 0;
        if (kernel)
            memcpy(&fresh, user_new, sizeof fresh);
        else
            copied = copy_from_user(&fresh, user_new, sizeof fresh);
        int bad = copied < 0 ? -EFAULT : rootprompt_new_password_ok(&fresh);
        if (bad < 0) {
            secure_zero(&fresh, sizeof fresh);
            return bad;
        }
    }
    char secret[ACCOUNT_PASSWORD_MAX + 1];
    long got = !kernel ? copy_string_from_user(secret, user_password, sizeof secret)
             : strlen(user_password) < sizeof secret
                 ? (long)strlcpy(secret, user_password, sizeof secret)
                 : -ENAMETOOLONG;
    if (got < 0) {
        secure_zero(secret, sizeof secret);
        secure_zero(&fresh, sizeof fresh);
        return got == -ENAMETOOLONG ? -EACCES : (int)got;
    }
#ifndef KOVALEN_RELEASE
    /* Every time root's password reaches accountk from here (tests: the
     * gates before it - Ctrl+Alt+Del, the new account's rules - must
     * keep a refused answer from ever counting; second review N1). */
    __atomic_add_fetch(&root_checks, 1, __ATOMIC_RELAXED);
#endif
    int verdict = account_must_change_password("root") ? -ENOKEY
                : account_check_password("root", secret, NULL);
    secure_zero(secret, sizeof secret);
    if (verdict != 0 && verdict != -ENOKEY && verdict != -EAGAIN && verdict != -EHOSTDOWN &&
        verdict != -ETIMEDOUT)
        verdict = -EACCES;              /* any other refusal is a wrong password */
    int64_t result = decide(pid, seq, verdict, new_account ? fresh.password : NULL);
    secure_zero(&fresh, sizeof fresh);
    return result;
}

int64_t rootprompt_answer_new(int64_t pid, const struct login_root_new_password *user_new,
                              const char *user_password, uint64_t request)
{
    return answer_from(pid, user_new, user_password, request, false);
}

/* ------------------------------------------------------------ tests -- */

/* Not in a release kernel (K1400 review F9; GNUmakefile's
 * RELEASE_VARIANT_SOURCES): these forge a request's state - shown,
 * granted - with no screen and no password. Only the kernel tests call
 * them; a release kernel links without them. */
#ifndef KOVALEN_RELEASE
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
    st.new_account = job->new_account;
    strlcpy(shown.what, job->what, sizeof shown.what);
    strlcpy(shown.action, job->action, sizeof shown.action);
    shown.flags = (shown.flags & ~LOGIN_SECURE_ROOT_NEW_ACCOUNT) |
                  (job->new_account ? LOGIN_SECURE_ROOT_NEW_ACCOUNT : 0);
    spin_unlock_irqrestore(&prompt_lock, f);
}

int64_t rootprompt_test_answer_new(int64_t pid, const struct login_root_new_password *fresh,
                                   const char *password, uint64_t request)
{
    return answer_from(pid, fresh, password, request, true);
}

int64_t rootprompt_test_collect(int64_t dialog, const struct rootprompt_job *job)
{
    uint8_t hash[SHA256_SIZE];
    sha256(job->request, job->size, hash);
    bool done, changed;
    int64_t asker, desktop;
    uint32_t uid;
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    int64_t r = collect_locked(dialog, hash, &done, &asker, &desktop, job->new_password,
                               job->new_password_size, &changed, &uid);
    spin_unlock_irqrestore(&prompt_lock, f);
    if (changed)
        changed_logged(uid, dialog);
    return r == 0 ? still_wanted(dialog, uid, asker, desktop) : r;
}

bool rootprompt_test_fresh_empty(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool empty = true;
    for (size_t i = 0; i < sizeof st.fresh; i++)
        if (st.fresh[i] != 0)
            empty = false;
    spin_unlock_irqrestore(&prompt_lock, f);
    return empty;
}

uint64_t rootprompt_test_root_checks(void)
{
    return __atomic_load_n(&root_checks, __ATOMIC_RELAXED);
}

bool rootprompt_test_attended(void)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    bool a = st.attended;
    spin_unlock_irqrestore(&prompt_lock, f);
    return a;
}

uint64_t rootprompt_test_wait(int64_t dialog, int64_t desktop, int64_t asker,
                              const struct rootprompt_job *job)
{
    rootprompt_test_begin(dialog, desktop, asker, job);
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    st.phase = ROOTPROMPT_WAITING;      /* for a screen to start */
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    return seq;
}

int64_t rootprompt_test_verdict(int verdict)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    return decide(0, seq, verdict, NULL);
}

int64_t rootprompt_test_verdict_new(int verdict, const char *fresh)
{
    uint64_t f = spin_lock_irqsave(&prompt_lock);
    uint64_t seq = st.seq;
    spin_unlock_irqrestore(&prompt_lock, f);
    return decide(0, seq, verdict, fresh);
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
#endif /* KOVALEN_RELEASE */
