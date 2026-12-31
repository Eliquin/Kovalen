/*
 * input_owner_test.c - who has the keyboard, and what changing hands
 * does (G8b): the barrier after Ctrl+Alt+Backspace, a new owner starting
 * clean (dead keys, held keys), wake-ups, the owner record, the stop key
 * for agents, the rate limit on the key repeat, the console under
 * pressure, and the hub under several CPUs at once.
 *
 *   input_ctrl_alt_backspace_bars_the_program_until_a_hand_over
 *                                      the game case and the desktop case
 *   input_barrier_holds_for_a_child_that_outlived_the_barred_program
 *                                      the family, past re-parenting (K437)
 *   input_explain_names_the_rule_that_refuses    INPUT_CONFIG_EXPLAIN (K436)
 *   input_new_owner_starts_clean       dead keys forgotten, held keys hidden
 *   input_readers_woken_once_per_burst_never_asleep_with_events
 *   input_owner_record_says_who_has_the_keyboard
 *   input_ctrl_alt_pause_reaches_no_program
 *   input_chord_during_auto_repeat_keeps_the_release   (K1072)
 *   input_key_repeat_changes_are_rate_limited
 *   tty_counts_whole_sequences_dropped_under_pressure
 *   input_state_for_never_shows_another_owners_keys     several CPUs
 *   input_smp_stress_keeps_one_owner_and_consistent_queues   several CPUs
 *
 * Every test puts the hub back as it found it (input_reset_state), even
 * when a check fails: the checks run in a body function, the clean-up in
 * the test itself.
 */
#include "test/ktest.h"
#include "input/input.h"
#include "input/tty.h"
#include "proc/process.h"
#include "proc/syscall_input.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "input/keymap.h"
#include "session/session.h"
#include "sched/poll.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "abi/syscall.h"

#define EVENTS 16

static long take_all(struct input_client *c, struct input_event *ev)
{
    return input_read(c, ev, EVENTS, 0, false);
}

static void tap(uint16_t key)
{
    input_report_key(key, true);
    input_report_key(key, false);
}

/* Read the console's buffer empty, without waiting; how many bytes. */
static long console_bytes(char *out, size_t size)
{
    return tty_read_until(out, size, false, 0);
}

/* ------------------------------------------------------- the barrier -- */

struct barrier_fixture {
    struct process     *a, *b;          /* a program, and a child of it   */
    struct input_client *client, *other;
    struct input_event *ev;
};

/* INPUT_CONFIG_EXPLAIN's answer for program `p` (K436): the result, and
 * the rule; the text is the rule's own. */
static int explain(struct process *p, uint32_t question, uint32_t *reason)
{
    struct input_explain io = { .question = question };
    int err = input_explain_for(p, &io);
    if (err < 0)
        return err;
    *reason = io.reason;
    if (io.version != INPUT_EXPLAIN_VERSION || io.size != sizeof io ||
        strcmp(io.text, input_reason_text(io.reason)) != 0)
        return -EPROTO;                 /* a malformed answer fails the test */
    return io.result;
}

static void barrier_body(struct ktest_context *ktest_ctx, struct barrier_fixture *f)
{
    uint32_t why;
    uint64_t seen;
    int64_t a = process_pid(f->a), b = process_pid(f->b);

    /* `a` is the foreground (a game the shell started, or the desktop);
     * `b` is its child (an app the desktop started): both may ask. */
    KCHECK_EQ(input_open_check(f->a, false, &seen, &why), 0);
    KCHECK_EQ(input_open_check(f->b, false, &seen, &why), 0);
    f->client->owner_pid = a;
    KCHECK_EQ(input_grab_unbarred(f->client, seen), 0);

    /* The person presses Ctrl+Alt+Backspace. */
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_BACKSPACE, true);
    KCHECK_EQ(take_all(f->client, f->ev), 2);           /* Ctrl, Alt */
    KCHECK_EQ(take_all(f->client, f->ev), -EPIPE);
    KCHECK_EQ(input_barrier(NULL), a);

    /* Neither it nor its child can take the input straight back. */
    KCHECK_EQ(input_open_check(f->a, false, &seen, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_BARRED);
    KCHECK(strstr(input_reason_text(why), "Ctrl+Alt+Backspace") != NULL);
    KCHECK_EQ(input_open_check(f->b, false, &seen, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_BARRED);
    /* ... and INPUT_CONFIG_EXPLAIN says so, for each (K436). */
    KCHECK_EQ(explain(f->a, INPUT_EXPLAIN_OPEN, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_BARRED);
    KCHECK_EQ(explain(f->b, INPUT_EXPLAIN_OPEN, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_BARRED);

    /* Backspace still held: its repeats are nobody's (L2), so the
     * console gets no Alt+Backspace. */
    char text[16];
    console_bytes(text, sizeof text);
    input_report_key(KEY_BACKSPACE, true);
    input_report_key(KEY_BACKSPACE, true);
    KCHECK_EQ(console_bytes(text, sizeof text), 0);
    input_report_key(KEY_BACKSPACE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);

    /* While barred, Ctrl+C is the shell's interrupt even in the raw mode
     * the program chose (else its third press could never end it). */
    tty_set_modes(0);
    uint64_t presses = tty_interrupt_count();
    input_report_key(KEY_LEFT_CTRL, true);
    tap(KEY_C);
    input_report_key(KEY_LEFT_CTRL, false);
    KCHECK_EQ(tty_interrupt_count(), presses + 1);
    KCHECK_EQ(console_bytes(text, sizeof text), 0);

    /* The barred program's own child getting the foreground is not the
     * person's hand-over. */
    process_set_foreground(b);
    KCHECK_EQ(input_barrier(NULL), a);
    /* A late check of an earlier hand-over to someone else (two racing)
     * doesn't lift it while the barred family holds the foreground: the
     * check reads the holder now (audit 7, K974). */
    input_foreground_handed_over(INT64_MAX);
    KCHECK_EQ(input_barrier(NULL), a);
    /* The shell taking it back is. */
    process_set_foreground(0);
    KCHECK_EQ(input_barrier(NULL), 0);
    /* Raw mode is raw again: Ctrl+C is the byte 3. */
    input_report_key(KEY_LEFT_CTRL, true);
    tap(KEY_C);
    input_report_key(KEY_LEFT_CTRL, false);
    KCHECK_EQ(tty_interrupt_count(), presses + 1);
    KCHECK_EQ(console_bytes(text, sizeof text), 1);
    KCHECK_EQ(text[0], 3);
    tty_set_modes(CONSOLE_MODE_DEFAULT);

    /* Handed over again: it may take the input. */
    process_set_foreground(a);
    KCHECK_EQ(explain(f->a, INPUT_EXPLAIN_OPEN, &why), 0);
    KCHECK_EQ(why, INPUT_REASON_ALLOWED);
    KCHECK_EQ(input_open_check(f->a, false, &seen, &why), 0);
    KCHECK_EQ(input_grab_unbarred(f->client, seen), 0);
    /* Held now: a second open would get -EBUSY, and the answer says why. */
    KCHECK_EQ(explain(f->b, INPUT_EXPLAIN_OPEN, &why), -EBUSY);
    KCHECK_EQ(why, INPUT_REASON_TAKEN);
    input_release(f->client);

    /* A barrier that moved between the check and the grab: checked
     * again (-EAGAIN), never granted on a stale answer. */
    KCHECK_EQ(input_open_check(f->a, false, &seen, &why), 0);
    f->other->owner_pid = 999999999;            /* no such program */
    KCHECK_EQ(input_grab(f->other), 0);
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_BACKSPACE, true);
    input_report_key(KEY_BACKSPACE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    KCHECK_EQ(input_barrier(NULL), 999999999);
    KCHECK_EQ(input_grab_unbarred(f->client, seen), -EAGAIN);
    input_release(f->other);
}

KTEST(input_ctrl_alt_backspace_bars_the_program_until_a_hand_over)
{
    struct barrier_fixture f = { 0 };
    struct cred user = CRED_USER;
    const char *argv[] = { "spin", "sleep" };
    f.client = kzalloc(sizeof *f.client);
    f.other = kzalloc(sizeof *f.other);
    f.ev = kmalloc(EVENTS * sizeof *f.ev);
    KCHECK(f.client != NULL && f.other != NULL && f.ev != NULL);
    if (f.client == NULL || f.other == NULL || f.ev == NULL)
        goto out;
    input_reset_state();
    tty_discard_input();
    input_client_init(f.client, "ktest game");
    input_client_init(f.other, "ktest other");
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND | SPAWN_HOLD, &user,
                               &f.a), 0);
    if (f.a == NULL)
        goto out;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, f.a, "/", SPAWN_HOLD, &user, &f.b), 0);
    if (f.b == NULL)
        goto out;
    barrier_body(ktest_ctx, &f);
out:
    if (f.client != NULL)
        input_release(f.client);
    if (f.other != NULL)
        input_release(f.other);
    tty_set_modes(CONSOLE_MODE_DEFAULT);
    process_set_foreground(0);              /* the tests own the console again */
    if (f.b != NULL) {
        process_kill(f.b);
        process_put(f.b);
    }
    if (f.a != NULL) {
        process_kill(f.a);
        process_put(f.a);
        int code;
        process_wait(f.a, &code, false, WAIT_FOREVER);
        process_release(f.a);
    }
    input_reset_state();
    tty_discard_input();
    kfree(f.client);
    kfree(f.other);
    kfree(f.ev);
}

/* ------------------------------------- the barrier's family (K437) -- */

/* The person presses Ctrl+Alt+Backspace and lets go. */
static void ctrl_alt_backspace(void)
{
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_BACKSPACE, true);
    input_report_key(KEY_BACKSPACE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
}

static void family_body(struct ktest_context *ktest_ctx, struct barrier_fixture *f,
                        struct process **later, bool *a_ended)
{
    uint32_t why;
    uint64_t seen;
    int64_t a = process_pid(f->a), b = process_pid(f->b);
    /* `a` opens the input as SYS_INPUT_OPEN does: marked, then grabbed. */
    KCHECK_EQ(input_open_check(f->a, false, &seen, &why), 0);
    process_input_family_mark(f->a);
    KCHECK(process_in_input_family(f->b, a));
    KCHECK(!process_in_input_family(f->b, 0));
    KCHECK_EQ(input_open_check(f->a, false, &seen, &why), 0);
    f->client->owner_pid = a;
    KCHECK_EQ(input_grab_unbarred(f->client, seen), 0);
    process_input_family_settle(f->a, true);
    KCHECK(process_in_input_family(f->b, a));
    /* The child tries to open the input itself while its parent holds
     * it, as SYS_INPUT_OPEN does: marked, the grab refused, the mark
     * dropped. It must stay in its parent's family (K437 review: the
     * failed open used to re-mark it as its own, and once re-parented it
     * escaped the barrier on its parent). */
    struct input_client *other = kzalloc(sizeof *other);
    KCHECK(other != NULL);
    if (other != NULL) {
        input_client_init(other, "ktest family child");
        other->owner_pid = b;
        process_set_foreground(b);
        KCHECK_EQ(input_open_check(f->b, false, &seen, &why), 0);
        process_input_family_mark(f->b);
        KCHECK_EQ(input_grab_unbarred(other, seen), -EBUSY);
        process_input_family_settle(f->b, false);
        kfree(other);
        process_set_foreground(a);
    }
    KCHECK(process_in_input_family(f->b, a));
    /* It hands the foreground to its child, and the person takes the
     * input back from it: that hand-over is the program's, not the
     * person's - the barrier stays. */
    process_hand_foreground(b, a);
    ctrl_alt_backspace();
    KCHECK_EQ(input_barrier(NULL), a);
    process_hand_foreground(b, a);
    KCHECK_EQ(input_barrier(NULL), a);
    /* Now `a` ends. Its child is re-parented: no longer `a`'s by the
     * parent links, still in front - and still barred. */
    process_kill(f->a);
    int code;
    process_wait(f->a, &code, false, WAIT_FOREVER);
    *a_ended = true;
    KCHECK(!process_descends_from(f->b, a));
    KCHECK(process_in_foreground(f->b));
    KCHECK_EQ(input_open_check(f->b, false, &seen, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_BARRED);
    KCHECK_EQ(explain(f->b, INPUT_EXPLAIN_OPEN, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_BARRED);
    /* ... and so is a program it starts after that. */
    struct cred user = CRED_USER;
    const char *argv[] = { "spin", "sleep" };
    KCHECK_EQ(process_spawn_as("spin", argv, 2, f->b, "/", SPAWN_HOLD, &user, later), 0);
    if (*later != NULL) {
        KCHECK(process_in_input_family(*later, a));
        KCHECK(process_in_foreground(*later));
        KCHECK_EQ(input_open_check(*later, false, &seen, &why), -EPERM);
        KCHECK_EQ(why, INPUT_REASON_BARRED);
    }
    /* A hand-over within the family keeps the barrier, as before. */
    if (*later != NULL) {
        process_hand_foreground(process_pid(*later), b);
        KCHECK_EQ(input_barrier(NULL), a);
    }
    /* The person handing the foreground to something else lifts it; the
     * marks stay, but mean nothing without a barrier on `a`. */
    process_set_foreground(0);
    KCHECK_EQ(input_barrier(NULL), 0);
    process_set_foreground(b);
    KCHECK_EQ(input_open_check(f->b, false, &seen, &why), 0);
    KCHECK_EQ(why, INPUT_REASON_ALLOWED);
}

/*
 * K437: the barrier follows the program's family, not only its parent
 * links. A barred program that hands the foreground to its child and
 * ends leaves that child in front, re-parented: the child must still be
 * barred (before, it no longer descended from the barred pid and could
 * grab the input straight back), and so must what it starts.
 */
KTEST(input_barrier_holds_for_a_child_that_outlived_the_barred_program)
{
    struct barrier_fixture f = { 0 };
    struct process *later = NULL;
    struct cred user = CRED_USER;
    const char *argv[] = { "spin", "sleep" };
    bool a_ended = false;
    f.client = kzalloc(sizeof *f.client);
    f.ev = kmalloc(EVENTS * sizeof *f.ev);
    KCHECK(f.client != NULL && f.ev != NULL);
    if (f.client == NULL || f.ev == NULL)
        goto out;
    input_reset_state();
    tty_discard_input();
    input_client_init(f.client, "ktest family");
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND | SPAWN_HOLD, &user,
                               &f.a), 0);
    if (f.a == NULL)
        goto out;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, f.a, "/", SPAWN_HOLD, &user, &f.b), 0);
    if (f.b == NULL)
        goto out;
    family_body(ktest_ctx, &f, &later, &a_ended);
out:
    if (f.client != NULL)
        input_release(f.client);
    process_set_foreground(0);              /* the tests own the console again */
    /* The child's child first, then the child (as the barrier test). */
    struct process *kids[] = { later, f.b };
    for (int i = 0; i < 2; i++) {
        if (kids[i] == NULL)
            continue;
        process_kill(kids[i]);
        process_put(kids[i]);
    }
    if (f.a != NULL) {
        int code;
        if (!a_ended) {
            process_kill(f.a);
            process_wait(f.a, &code, false, WAIT_FOREVER);
        }
        process_put(f.a);
        process_release(f.a);
    }
    input_reset_state();
    tty_discard_input();
    kfree(f.client);
    kfree(f.ev);
}

/* --------------------------------------------------- explain (K436) -- */

static void explain_body(struct ktest_context *ktest_ctx, struct process *fg,
                         struct process *bg)
{
    uint32_t why;
    /* Not the foreground: the rule's number and words. */
    KCHECK_EQ(explain(bg, INPUT_EXPLAIN_OPEN, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_NOT_FOREGROUND);
    KCHECK_EQ(explain(fg, INPUT_EXPLAIN_OPEN, &why), 0);
    KCHECK_EQ(why, INPUT_REASON_ALLOWED);
    /* On top: the secure screen's only. */
    KCHECK_EQ(explain(fg, INPUT_EXPLAIN_OPEN_SECURE, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_NOT_SECURE_SCREEN);
    /* Changing the keyboard: the same rule as INPUT_CONFIG_SET. */
    struct cred user = CRED_USER;
    uint32_t direct;
    int expected = input_may_configure(&user, true, &direct);
    KCHECK_EQ(explain(fg, INPUT_EXPLAIN_CONFIGURE, &why), expected);
    KCHECK_EQ(why, direct);
    if (!session_user(NULL, 0, NULL)) {
        KCHECK_EQ(why, INPUT_REASON_NOBODY_LOGGED_IN);
        KCHECK_EQ(expected, -EPERM);
    }
    input_secure_hold(true);
    KCHECK_EQ(explain(fg, INPUT_EXPLAIN_CONFIGURE, &why), -EBUSY);
    KCHECK_EQ(why, INPUT_REASON_SECURE_OR_LOCKED);
    input_secure_hold(false);
    /* Bad questions are refused, and the record is left as it was. */
    struct input_explain io = { .question = 99 };
    KCHECK_EQ(input_explain_for(fg, &io), -EINVAL);
    KCHECK_EQ(io.question, 99u);
    KCHECK_EQ(io.version, 0u);
    io = (struct input_explain){ .question = INPUT_EXPLAIN_OPEN, .reserved = 1 };
    KCHECK_EQ(input_explain_for(fg, &io), -EINVAL);
    io = (struct input_explain){ .question = 0 };
    KCHECK_EQ(input_explain_for(fg, &io), -EINVAL);
    /* Every reason has words that fit the record; past the last, a
     * clear "unknown", never NULL. */
    for (uint32_t r = 0; r <= INPUT_REASON_OTHER_ACCOUNT; r++) {
        const char *text = input_reason_text(r);
        KCHECK(text != NULL && text[0] != '\0' && strlen(text) < INPUT_EXPLAIN_TEXT_MAX);
    }
    KCHECK_STR_EQ(input_reason_text(INPUT_REASON_OTHER_ACCOUNT + 1), "unknown reason");
}

KTEST(input_explain_names_the_rule_that_refuses)
{
    struct cred user = CRED_USER;
    const char *argv[] = { "spin", "sleep" };
    struct process *fg = NULL, *bg = NULL;
    input_reset_state();
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND | SPAWN_HOLD, &user,
                               &fg), 0);
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &user, &bg), 0);
    if (fg != NULL && bg != NULL)
        explain_body(ktest_ctx, fg, bg);
    input_secure_hold(false);
    process_set_foreground(0);              /* the tests own the console again */
    struct process *both[] = { bg, fg };
    for (int i = 0; i < 2; i++) {
        if (both[i] == NULL)
            continue;
        process_kill(both[i]);
        process_put(both[i]);
        int code;
        process_wait(both[i], &code, false, WAIT_FOREVER);
        process_release(both[i]);
    }
    input_reset_state();
}

/* ------------------------------ the login screen's layout (K770) -- */

/* The rule itself, without processes: only `nobody`, only the login
 * screen, only in the foreground, only while nobody is logged in, never
 * under the secure screen; and only the layout. */
KTEST(input_layout_rule_lets_only_the_login_screen_switch_before_login)
{
    if (session_user(NULL, 0, NULL))
        return;                         /* skipped: someone is logged in */
    struct cred nobody = CRED_NOBODY, user = CRED_USER, root = CRED_ROOT;
    struct cred agent = CRED_NOBODY;
    agent.agent = 1;
    uint32_t why;
    KCHECK_EQ(input_may_set_layout(&nobody, true, true, &why), 0);
    KCHECK_EQ(why, INPUT_REASON_ALLOWED);
    /* Not the login screen, not in front, not nobody, an agent: refused
     * by the old rule, with its reason. */
    KCHECK_EQ(input_may_set_layout(&nobody, true, false, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_NOBODY_LOGGED_IN);
    KCHECK_EQ(input_may_set_layout(&nobody, false, true, &why), -EPERM);
    KCHECK_EQ(input_may_set_layout(&user, true, true, &why), -EPERM);
    KCHECK_EQ(input_may_set_layout(&agent, true, true, &why), -EPERM);
    KCHECK_EQ(input_may_set_layout(&root, false, false, &why), 0);
    /* The pointer and the key repeat stay root's: input_may_configure
     * knows nothing of the login screen. */
    KCHECK_EQ(input_may_configure(&nobody, true, &why), -EPERM);
    /* Never under the secure screen or a lock. */
    input_secure_hold(true);
    KCHECK_EQ(input_may_set_layout(&nobody, true, true, &why), -EBUSY);
    KCHECK_EQ(why, INPUT_REASON_SECURE_OR_LOCKED);
    input_secure_hold(false);
}

/* The same through the kernel's own check of a real process (the one
 * SET_LAYOUT and INPUT_EXPLAIN_SET_LAYOUT share): the session's login
 * screen may; another `nobody` program in front may not; the login
 * screen may not once someone is logged in. And a login - also at the
 * console - puts the layout back as it was when the login screen started. */
KTEST(only_the_login_screen_may_switch_the_layout_while_nobody_is_logged_in)
{
    if (session_user(NULL, 0, NULL))
        return;                         /* skipped: someone is logged in */
    struct cred nobody = CRED_NOBODY;
    const char *argv[] = { "spin", "sleep" };
    struct process *login = NULL, *other = NULL;
    uint32_t why;
    char before[INPUT_LAYOUT_NAME_MAX];
    strlcpy(before, keymap_name(input_layout()), sizeof before);
    input_reset_state();
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND | SPAWN_HOLD,
                               &nobody, &login), 0);
    if (login == NULL)
        goto out;
    session_test_login_pid(process_pid(login));
    KCHECK(session_is_login_screen(process_pid(login)));
    KCHECK_EQ(explain(login, INPUT_EXPLAIN_SET_LAYOUT, &why), 0);
    KCHECK_EQ(why, INPUT_REASON_ALLOWED);
    /* Only the layout: the pointer's rule still refuses it. */
    KCHECK_EQ(explain(login, INPUT_EXPLAIN_CONFIGURE, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_NOBODY_LOGGED_IN);
    /* Not in front: refused. */
    process_set_foreground(0);
    KCHECK_EQ(explain(login, INPUT_EXPLAIN_SET_LAYOUT, &why), -EPERM);
    process_set_foreground(process_pid(login));

    /* Another program of `nobody`, even in front: refused. */
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND | SPAWN_HOLD,
                               &nobody, &other), 0);
    if (other == NULL)
        goto out;
    KCHECK(!session_is_login_screen(process_pid(other)));
    KCHECK_EQ(explain(other, INPUT_EXPLAIN_SET_LAYOUT, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_NOBODY_LOGGED_IN);
    KCHECK(strstr(input_reason_text(why), "login screen") != NULL);
    process_set_foreground(process_pid(login));

    /* Someone logs in: the login screen may not any more. */
    session_test_login("ktuser", CRED_USER);
    KCHECK(!session_is_login_screen(process_pid(login)));
    KCHECK_EQ(explain(login, INPUT_EXPLAIN_SET_LAYOUT, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_OTHER_ACCOUNT);
    session_test_forget();
    session_test_login_pid(process_pid(login));

    /* The round: the login screen switched the layout and died; the
     * person logs in at the console instead (login_commit, the one place
     * every login commits: K775). The layout comes back as it was when
     * the round began, and the record is closed: a later login changes
     * nothing. */
    const char *other_layout = strcmp(before, "de") == 0 ? "fr" : "de";
    session_test_login_pid(0);              /* the login screen is gone */
    session_test_login_round(true);
    KCHECK_EQ(input_set_layout(other_layout), 0);
    KCHECK(session_test_login_commit("root", CRED_ROOT));
    KCHECK_STR_EQ(keymap_name(input_layout()), before);
    session_test_forget();
    KCHECK_EQ(input_set_layout(other_layout), 0);   /* the person's own, say */
    KCHECK(session_test_login_commit("root", CRED_ROOT));
    KCHECK_STR_EQ(keymap_name(input_layout()), other_layout);
    session_test_forget();
out:
    session_test_login_round(false);
    session_test_forget();
    input_set_layout(before);
    process_set_foreground(0);              /* the tests own the console again */
    struct process *both[] = { other, login };
    for (int i = 0; i < 2; i++) {
        if (both[i] == NULL)
            continue;
        process_kill(both[i]);
        process_put(both[i]);
        int code;
        process_wait(both[i], &code, false, WAIT_FOREVER);
        process_release(both[i]);
    }
    input_reset_state();
}

/* --------------------------------------------- a new owner, clean -- */

static void clean_body(struct ktest_context *ktest_ctx, struct input_client *c,
                       struct input_client *top, struct input_event *ev)
{
    char text[16];
    KCHECK_EQ(input_set_layout("de"), 0);

    /* A dead key typed into a program, then the program lets go: the
     * console's next letter is a plain one (L1). */
    KCHECK_EQ(input_grab(c), 0);
    tap(KEY_GRAVE);                             /* ^ on a German keyboard */
    KCHECK(input_dead_key_pending());
    input_release(c);
    KCHECK(!input_dead_key_pending());
    console_bytes(text, sizeof text);
    tap(KEY_E);
    KCHECK_EQ(console_bytes(text, sizeof text), 1);
    KCHECK_EQ(text[0], 'e');

    /* The other way: pending at the console, a program grabs. */
    tap(KEY_GRAVE);
    KCHECK(input_dead_key_pending());
    KCHECK_EQ(input_grab(c), 0);
    KCHECK(!input_dead_key_pending());
    tap(KEY_E);
    KCHECK_EQ(take_all(c, ev), 2);
    KCHECK_EQ(ev[0].codepoint, 'e');
    /* ... the secure screen coming up, and a lock, forget it too. */
    tap(KEY_GRAVE);
    KCHECK_EQ(input_grab_secure(top), 0);
    KCHECK(!input_dead_key_pending());
    tap(KEY_GRAVE);
    input_release(top);
    KCHECK(!input_dead_key_pending());
    tap(KEY_GRAVE);
    input_secure_hold(true);
    KCHECK(!input_dead_key_pending());
    input_secure_hold(false);
    take_all(c, ev);
    /* A key that types nothing ends the composition. */
    tap(KEY_GRAVE);
    tap(KEY_UP);
    tap(KEY_E);
    KCHECK_EQ(take_all(c, ev), 6);
    KCHECK_EQ(ev[4].codepoint, 'e');
    KCHECK_EQ(ev[4].accent, 0);
    input_release(c);
    KCHECK_EQ(input_set_layout("us"), 0);

    /* A key held when the program grabs: no repeat and no release of it
     * reaches the program (it never saw it go down, L2); its next real
     * press does. */
    input_report_key(KEY_W, true);
    console_bytes(text, sizeof text);
    KCHECK_EQ(input_grab(c), 0);
    input_report_key(KEY_W, true);              /* the keyboard repeats it */
    input_report_key(KEY_W, true);
    input_report_key(KEY_W, false);
    KCHECK_EQ(take_all(c, ev), 0);
    input_report_key(KEY_W, true);
    input_report_key(KEY_W, true);
    input_report_key(KEY_W, false);
    KCHECK_EQ(take_all(c, ev), 3);
    KCHECK_EQ(ev[0].action, KEY_ACTION_PRESS);
    KCHECK_EQ(ev[1].action, KEY_ACTION_REPEAT);
    KCHECK_EQ(ev[2].action, KEY_ACTION_RELEASE);
    /* The same when the secure screen ends: the key the person still
     * holds from the password field doesn't repeat into the desktop. */
    KCHECK_EQ(input_grab_secure(top), 0);
    input_report_key(KEY_ENTER, true);
    input_release(top);
    input_report_key(KEY_ENTER, true);
    input_report_key(KEY_ENTER, false);
    KCHECK_EQ(take_all(c, ev), 1);
    KCHECK_EQ(ev[0].type, INPUT_EVENT_EXPOSE);
    input_release(c);
}

KTEST(input_new_owner_starts_clean)
{
    struct input_client *c = kzalloc(sizeof *c);
    struct input_client *top = kzalloc(sizeof *top);
    struct input_event *ev = kmalloc(EVENTS * sizeof *ev);
    KCHECK(c != NULL && top != NULL && ev != NULL);
    if (c != NULL && top != NULL && ev != NULL) {
        input_reset_state();
        tty_discard_input();
        input_client_init(c, "ktest program");
        input_client_init(top, "ktest secure screen");
        clean_body(ktest_ctx, c, top, ev);
        input_secure_hold(false);
        input_release(top);
        input_release(c);
    }
    input_set_layout("us");
    input_reset_state();
    tty_discard_input();
    kfree(c);
    kfree(top);
    kfree(ev);
}

/* ------------------------------------------------------- wake-ups -- */

#define WAKE_ROUNDS 300

struct reader_state {
    struct input_client *client;
    bool     poll;                      /* poll_wait, else input_read     */
    uint64_t got;                       /* atomic: key events taken       */
    bool     stop;                      /* atomic                         */
};

static int reader_thread(void *argument)
{
    struct reader_state *r = argument;
    struct input_event ev[8];
    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        long n;
        if (r->poll) {
            uint64_t seen = poll_generation();
            if ((input_poll(r->client) & HANDLE_READABLE) == 0) {
                poll_wait(seen, poll_mask(r->client), timer_deadline_ms(50));
                continue;
            }
            n = input_read(r->client, ev, 8, 0, false);
        } else {
            n = input_read(r->client, ev, 8, timer_deadline_ms(50), false);
        }
        if (n < 0)
            return (int)n;
        for (long i = 0; i < n; i++)
            if (ev[i].type == INPUT_EVENT_KEY)
                __atomic_add_fetch(&r->got, 1, __ATOMIC_ACQ_REL);
    }
    return 0;
}

/* Feed bursts of 1..8 key pairs; after each, the reader must have taken
 * them all within a second - a reader asleep with events queued would
 * not (its 50 ms deadline is no help: it returns 0 and sleeps again only
 * if it found the queue empty). */
static void feed_bursts(struct ktest_context *ktest_ctx, struct reader_state *r)
{
    uint64_t sent = 0;
    for (unsigned round = 0; round < WAKE_ROUNDS; round++) {
        unsigned pairs = 1 + round % 8;
        for (unsigned i = 0; i < pairs; i++)
            tap(KEY_F9);
        sent += 2 * pairs;
        uint64_t until = timer_uptime_ms() + 1000;
        while (__atomic_load_n(&r->got, __ATOMIC_ACQUIRE) < sent && timer_uptime_ms() < until)
            thread_yield();
        KCHECK_EQ(__atomic_load_n(&r->got, __ATOMIC_ACQUIRE), sent);
        if (round % 3 == 0)
            thread_yield();             /* let the reader go back to sleep */
    }
}

static void wake_body(struct ktest_context *ktest_ctx, struct input_client *c,
                      struct input_event *ev)
{
    KCHECK_EQ(input_grab(c), 0);
    /* One wake-up for a burst into an empty queue, not one per event. */
    uint64_t w = c->wakeups;
    for (int i = 0; i < 10; i++)
        tap(KEY_F9);
    KCHECK_EQ(c->wakeups, w + 1);
    while (take_all(c, ev) > 0)
        ;
    tap(KEY_F9);
    KCHECK_EQ(c->wakeups, w + 2);
    while (take_all(c, ev) > 0)
        ;
    /* Lost events wake (the reader must learn of the gap). */
    for (int i = 0; i < INPUT_QUEUE_SIZE / 2 + 4; i++)
        tap(KEY_F9);
    KCHECK(c->wakeups >= w + 4);
    while (take_all(c, ev) > 0)
        ;

    /* A real reader thread, then a poller, on whatever CPU they land. */
    for (int mode = 0; mode < 2; mode++) {
        struct reader_state r = { .client = c, .poll = mode == 1 };
        struct thread *t = thread_create("ktest input reader", reader_thread, &r);
        KCHECK(t != NULL);
        feed_bursts(ktest_ctx, &r);
        __atomic_store_n(&r.stop, true, __ATOMIC_RELEASE);
        KCHECK_EQ(thread_join(t), 0);
        if (ktest_ctx->failed)
            return;
    }
    input_release(c);
}

KTEST(input_readers_woken_once_per_burst_never_asleep_with_events)
{
    struct input_client *c = kzalloc(sizeof *c);
    struct input_event *ev = kmalloc(EVENTS * sizeof *ev);
    KCHECK(c != NULL && ev != NULL);
    if (c != NULL && ev != NULL) {
        input_reset_state();
        input_client_init(c, "ktest reader");
        wake_body(ktest_ctx, c, ev);
        input_release(c);
    }
    input_reset_state();
    kfree(c);
    kfree(ev);
}

/* ------------------------------------------------ the owner record -- */

static void owner_body(struct ktest_context *ktest_ctx, struct input_client *c,
                       struct input_client *top)
{
    struct input_owner o;
    input_get_owner(&o, true);
    KCHECK_EQ(o.version, INPUT_OWNER_VERSION);
    KCHECK_EQ(o.size, sizeof o);
    KCHECK_EQ(o.flags, 0);                      /* the console has it */
    KCHECK_EQ(o.pid, 0);

    c->owner_pid = 4242;
    c->owner_agent = 7;
    KCHECK_EQ(input_grab(c), 0);
    input_get_owner(&o, true);
    KCHECK_EQ(o.flags, INPUT_OWNER_GRAB);
    KCHECK_EQ(o.pid, 4242);
    KCHECK_EQ(o.agent, 7);
    KCHECK_STR_EQ(o.name, "ktest owner");
    input_get_owner(&o, false);                 /* not the person: no name */
    KCHECK_EQ(o.pid, 4242);
    KCHECK_EQ(o.name[0], '\0');

    top->owner_pid = 4343;
    KCHECK_EQ(input_grab_secure(top), 0);
    input_get_owner(&o, true);
    KCHECK_EQ(o.flags, INPUT_OWNER_GRAB | INPUT_OWNER_SECURE);
    KCHECK_EQ(o.pid, 4343);
    KCHECK_EQ(o.agent, 0);
    input_release(top);
    input_secure_hold(true);
    input_get_owner(&o, true);
    KCHECK_EQ(o.flags, INPUT_OWNER_GRAB | INPUT_OWNER_HOLD);
    KCHECK_EQ(o.pid, 0);                        /* nobody */
    input_secure_hold(false);

    /* Taken back: barred, and the console has it. */
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    tap(KEY_BACKSPACE);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    input_get_owner(&o, true);
    KCHECK_EQ(o.flags, INPUT_OWNER_BARRED);
    KCHECK_EQ(o.barred_pid, 4242);
    KCHECK_EQ(o.pid, 0);
    input_unbar(4242);
    input_get_owner(&o, true);
    KCHECK_EQ(o.flags, 0);
    KCHECK_EQ(o.barred_pid, 0);
}

KTEST(input_owner_record_says_who_has_the_keyboard)
{
    struct input_client *c = kzalloc(sizeof *c);
    struct input_client *top = kzalloc(sizeof *top);
    KCHECK(c != NULL && top != NULL);
    if (c != NULL && top != NULL) {
        input_reset_state();
        input_client_init(c, "ktest owner");
        input_client_init(top, "ktest secure screen");
        owner_body(ktest_ctx, c, top);
        input_secure_hold(false);
        input_release(top);
        input_release(c);
    }
    input_reset_state();
    tty_discard_input();
    kfree(c);
    kfree(top);
}

/* ------------------------------------------- the agents' stop key -- */

static int stop_presses;                        /* atomic */

static void count_stop(void)
{
    __atomic_add_fetch(&stop_presses, 1, __ATOMIC_ACQ_REL);
}

static void ctrl_alt_pause(void)
{
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_PAUSE, true);          /* PS/2: press and release */
    input_report_key(KEY_PAUSE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
}

/* No Pause key event among what `c` has queued. */
static bool no_pause_queued(struct input_client *c, struct input_event *ev)
{
    long n;
    while ((n = take_all(c, ev)) > 0)
        for (long i = 0; i < n; i++)
            if (ev[i].type == INPUT_EVENT_KEY && ev[i].key == KEY_PAUSE)
                return false;
    return true;
}

static void pause_body(struct ktest_context *ktest_ctx, struct input_client *c,
                       struct input_client *top, struct input_event *ev)
{
    /* A grabbing program sees Ctrl and Alt go down and up, never the
     * Pause; the agents' handler runs once. */
    KCHECK_EQ(input_grab(c), 0);
    ctrl_alt_pause();
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 1);
    KCHECK(no_pause_queued(c, ev));
    /* Held (the keyboard repeating it): still one. */
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_PAUSE, true);
    input_report_key(KEY_PAUSE, true);
    input_report_key(KEY_PAUSE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 2);
    KCHECK(no_pause_queued(c, ev));

    /* A program can't block it: with its queue full (and lost events
     * waiting to be told), the chord still works. */
    for (int i = 0; i < INPUT_QUEUE_SIZE; i++)
        tap(KEY_F9);
    ctrl_alt_pause();
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 3);
    KCHECK(no_pause_queued(c, ev));

    /* Not the secure screen's either, and not the console's. */
    KCHECK_EQ(input_grab_secure(top), 0);
    ctrl_alt_pause();
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 4);
    KCHECK(no_pause_queued(top, ev));
    input_release(top);
    input_release(c);
    char text[16];
    tty_discard_input();
    ctrl_alt_pause();
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 5);
    KCHECK_EQ(console_bytes(text, sizeof text), 0);
    /* Pause without both Ctrl and Alt is an ordinary key. */
    KCHECK_EQ(input_grab(c), 0);
    input_report_key(KEY_LEFT_CTRL, true);
    tap(KEY_PAUSE);
    input_report_key(KEY_LEFT_CTRL, false);
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 5);
    KCHECK(!no_pause_queued(c, ev));
    input_release(c);
}

KTEST(input_ctrl_alt_pause_reaches_no_program)
{
    struct input_client *c = kzalloc(sizeof *c);
    struct input_client *top = kzalloc(sizeof *top);
    struct input_event *ev = kmalloc(EVENTS * sizeof *ev);
    KCHECK(c != NULL && top != NULL && ev != NULL);
    if (c != NULL && top != NULL && ev != NULL) {
        input_reset_state();
        tty_discard_input();
        input_client_init(c, "ktest grabber");
        input_client_init(top, "ktest secure screen");
        __atomic_store_n(&stop_presses, 0, __ATOMIC_RELEASE);
        input_agent_pause_fn saved = input_set_agent_pause_handler(count_stop);
        pause_body(ktest_ctx, c, top, ev);
        input_set_agent_pause_handler(saved);
        input_release(top);
        input_release(c);
    }
    input_reset_state();
    tty_discard_input();
    kfree(c);
    kfree(top);
    kfree(ev);
}

/* ------------------------------------- a chord during auto-repeat -- */

static int attention_presses;                   /* atomic */

static void count_attention(void)
{
    __atomic_add_fetch(&attention_presses, 1, __ATOMIC_ACQ_REL);
}

/* The actions of every `key` event `c` has queued, in order, into
 * `actions` (at most `max`); how many. */
static int key_actions(struct input_client *c, struct input_event *ev, uint16_t key,
                       uint16_t *actions, int max)
{
    int found = 0;
    long n;
    while ((n = take_all(c, ev)) > 0)
        for (long i = 0; i < n; i++)
            if (ev[i].type == INPUT_EVENT_KEY && ev[i].key == key && found < max)
                actions[found++] = ev[i].action;
    return found;
}

/* `key` held and repeating, then Ctrl+Alt pressed on top of it (the
 * chord made by a REPEAT, not by a press), then let go in the order a
 * person does: the program must see press, repeat, the repeats after
 * Alt went up, and the release - and the chord's handler never runs
 * (no press of the chord ever happened). */
static void chord_on_repeat(struct ktest_context *ktest_ctx, struct input_client *c,
                            struct input_event *ev, uint16_t key)
{
    uint16_t actions[8];
    input_report_key(key, true);                /* press: the program's */
    input_report_key(key, true);                /* repeat */
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(key, true);                /* repeats that are "the chord" */
    input_report_key(key, true);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(key, true);                /* repeat again, Ctrl alone */
    input_report_key(key, false);               /* the release */
    input_report_key(KEY_LEFT_CTRL, false);
    int n = key_actions(c, ev, key, actions, 8);
    KCHECK_EQ(n, 4);
    if (n == 4) {
        KCHECK_EQ(actions[0], KEY_ACTION_PRESS);
        KCHECK_EQ(actions[1], KEY_ACTION_REPEAT);
        KCHECK_EQ(actions[2], KEY_ACTION_REPEAT);
        KCHECK_EQ(actions[3], KEY_ACTION_RELEASE);
    }
    /* Nothing is left held in the hub, and the next press is the
     * program's again, whole. */
    struct input_state st;
    input_get_state(&st);
    KCHECK_EQ((st.keys_down[key / 64] >> (key % 64)) & 1, 0);
    tap(key);
    n = key_actions(c, ev, key, actions, 8);
    KCHECK_EQ(n, 2);
}

static void chord_body(struct ktest_context *ktest_ctx, struct input_client *c,
                       struct input_event *ev)
{
    KCHECK_EQ(input_grab(c), 0);
    chord_on_repeat(ktest_ctx, c, ev, KEY_DELETE);
    chord_on_repeat(ktest_ctx, c, ev, KEY_PAUSE);
    KCHECK_EQ(__atomic_load_n(&attention_presses, __ATOMIC_ACQUIRE), 0);
    KCHECK_EQ(__atomic_load_n(&stop_presses, __ATOMIC_ACQUIRE), 0);
    /* A real press of the chord still hides its own release. */
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_DELETE, true);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    input_report_key(KEY_DELETE, false);
    uint16_t actions[8];
    KCHECK_EQ(key_actions(c, ev, KEY_DELETE, actions, 8), 0);
    KCHECK_EQ(__atomic_load_n(&attention_presses, __ATOMIC_ACQUIRE), 1);
    input_release(c);
}

/* K1072: a chord made while a key auto-repeats hid that key's release. */
KTEST(input_chord_during_auto_repeat_keeps_the_release)
{
    struct input_client *c = kzalloc(sizeof *c);
    struct input_event *ev = kmalloc(EVENTS * sizeof *ev);
    KCHECK(c != NULL && ev != NULL);
    if (c != NULL && ev != NULL) {
        input_reset_state();
        tty_discard_input();
        input_client_init(c, "ktest grabber");
        __atomic_store_n(&attention_presses, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&stop_presses, 0, __ATOMIC_RELEASE);
        input_attention_fn saved_attention = input_set_attention_handler(count_attention);
        input_agent_pause_fn saved_stop = input_set_agent_pause_handler(count_stop);
        chord_body(ktest_ctx, c, ev);
        input_set_agent_pause_handler(saved_stop);
        input_set_attention_handler(saved_attention);
        input_release(c);
    }
    input_reset_state();
    tty_discard_input();
    kfree(c);
    kfree(ev);
}

/* ------------------------------------------------- the key repeat -- */

KTEST(input_key_repeat_changes_are_rate_limited)
{
    input_reset_state();                        /* a full budget */
    struct input_config before, now;
    input_get_config(&before);
    /* INPUT_REPEAT_CHANGE_BURST changes at once ... */
    for (uint32_t i = 0; i < INPUT_REPEAT_CHANGE_BURST; i++) {
        struct input_config c = { .pointer_speed = 100, .repeat_delay_ms = 250,
                                  .repeat_rate = (uint16_t)(10 + i) };
        KCHECK_EQ(input_set_config(&c), 0);
    }
    /* ... then -EAGAIN, and nothing changed; */
    struct input_config c = { .pointer_speed = 120, .repeat_delay_ms = 750, .repeat_rate = 5 };
    KCHECK_EQ(input_set_config(&c), -EAGAIN);
    input_get_config(&now);
    KCHECK_EQ(now.repeat_rate, 10 + INPUT_REPEAT_CHANGE_BURST - 1);
    KCHECK_EQ(now.pointer_speed, 100);
    /* the pointer alone is not limited, nor the same repeat again; */
    c = (struct input_config){ .pointer_speed = 130 };
    KCHECK_EQ(input_set_config(&c), 0);
    c = (struct input_config){ .pointer_speed = 130, .repeat_delay_ms = now.repeat_delay_ms,
                               .repeat_rate = now.repeat_rate };
    KCHECK_EQ(input_set_config(&c), 0);
    /* one more after the refill time. */
    uint64_t until = timer_uptime_ms() + INPUT_REPEAT_CHANGE_REFILL_MS + 50;
    while (timer_uptime_ms() < until)
        thread_sleep_ms(10);
    c = (struct input_config){ .pointer_speed = 100, .repeat_delay_ms = before.repeat_delay_ms,
                               .repeat_rate = before.repeat_rate };
    KCHECK_EQ(input_set_config(&c), 0);
    input_get_config(&now);
    KCHECK_EQ(now.repeat_rate, before.repeat_rate);
    input_reset_state();
}

/* ------------------------------------------------ the console full -- */

KTEST(tty_counts_whole_sequences_dropped_under_pressure)
{
    input_reset_state();
    tty_discard_input();
    uint64_t dropped = tty_dropped_count();
    /* Up is "ESC [ A": 3 bytes. The buffer holds 255 (one slot stays
     * empty): 85 fit, the other 15 are dropped whole. */
    for (int i = 0; i < 100; i++)
        tap(KEY_UP);
    KCHECK_EQ(tty_dropped_count(), dropped + 15);
    char *text = kmalloc(512);
    KCHECK(text != NULL);
    if (text == NULL) {
        tty_discard_input();
        return;
    }
    long total = 0, n;
    while ((n = console_bytes(text + total, 512 - (size_t)total)) > 0)
        total += n;
    KCHECK_EQ(total, 85 * 3);
    bool whole = true;
    for (long i = 0; i < total; i += 3)
        whole &= text[i] == '\x1b' && text[i + 1] == '[' && text[i + 2] == 'A';
    KCHECK(whole);                              /* never half a sequence */
    /* tty_push directly: all or nothing. */
    KCHECK(tty_push("abc", 3));
    KCHECK(!tty_push(text, 300));
    KCHECK_EQ(tty_dropped_count(), dropped + 16);
    KCHECK_EQ(console_bytes(text, 512), 3);
    kfree(text);
    struct input_owner o;
    input_get_owner(&o, false);
    KCHECK_EQ(o.console_dropped, tty_dropped_count());
    tty_discard_input();
    input_reset_state();
}

/* ------------------------------------------------- several CPUs -- */

#define STRESS_MS 600

struct flipper {
    struct input_client *x, *y;
    bool     stop;                      /* atomic */
    uint64_t rounds;
};

/* Owner X (pid 100) holds KEY_X; owner Y (pid 200) holds KEY_Y; never
 * both, never one key under the other owner. */
static int flip_owners(void *argument)
{
    struct flipper *f = argument;
    while (!__atomic_load_n(&f->stop, __ATOMIC_ACQUIRE)) {
        if (input_grab(f->x) == 0) {
            input_report_key(KEY_X, true);
            input_report_key(KEY_X, false);
            input_release(f->x);
        }
        if (input_grab(f->y) == 0) {
            input_report_key(KEY_Y, true);
            input_report_key(KEY_Y, false);
            input_release(f->y);
        }
        struct input_event ev[8];
        while (input_read(f->x, ev, 8, 0, false) > 0)
            ;
        while (input_read(f->y, ev, 8, 0, false) > 0)
            ;
        f->rounds++;
    }
    return 0;
}

static void state_for_body(struct ktest_context *ktest_ctx, struct flipper *f)
{
    struct thread *t = thread_create("ktest owner flipper", flip_owners, f);
    KCHECK(t != NULL);
    uint64_t until = timer_uptime_ms() + STRESS_MS;
    uint64_t looks = 0, live = 0, leaked = 0;
    struct input_state s;
    while (timer_uptime_ms() < until) {
        input_get_state_for(&s, 100, false);
        looks++;
        if (s.key_events != 0) {                /* X's own look */
            live++;
            if (s.keys_down[KEY_Y / 64] & (1ull << (KEY_Y % 64)))
                leaked++;
        } else {
            KCHECK_EQ(s.keys_down[0] | s.keys_down[1], 0);
        }
    }
    __atomic_store_n(&f->stop, true, __ATOMIC_RELEASE);
    KCHECK_EQ(thread_join(t), 0);
    KCHECK(f->rounds > 0);
    KCHECK(looks > 0);
    KCHECK_EQ(leaked, 0);
    (void)live;
}

KTEST(input_state_for_never_shows_another_owners_keys)
{
    struct flipper f = { 0 };
    f.x = kzalloc(sizeof *f.x);
    f.y = kzalloc(sizeof *f.y);
    KCHECK(f.x != NULL && f.y != NULL);
    if (f.x != NULL && f.y != NULL) {
        input_reset_state();
        input_client_init(f.x, "ktest owner x");
        input_client_init(f.y, "ktest owner y");
        f.x->owner_pid = 100;
        f.y->owner_pid = 200;
        state_for_body(ktest_ctx, &f);
        input_release(f.x);
        input_release(f.y);
    }
    input_reset_state();
    tty_discard_input();
    kfree(f.x);
    kfree(f.y);
}

#define STRESS_CLIENTS 3

struct stress {
    struct input_client *clients[STRESS_CLIENTS];
    int      holders;                   /* atomic: clients holding a grab */
    int      most;                      /* atomic: the most at once       */
    uint64_t grabs[STRESS_CLIENTS];
    uint64_t events[STRESS_CLIENTS];
    bool     stop;                      /* atomic */
    unsigned next_reporter;             /* atomic: thread numbers         */
    unsigned next_client;               /* atomic                         */
};

/* Keys (press and release pairs, never Ctrl or Alt: no chord) and motion. */
static int stress_reporter(void *argument)
{
    struct stress *st = argument;
    unsigned me = __atomic_fetch_add(&st->next_reporter, 1, __ATOMIC_ACQ_REL);
    static const uint16_t keys[] = { KEY_A, KEY_S, KEY_D, KEY_F9, KEY_UP, KEY_SPACE };
    uint64_t i = me;
    while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE)) {
        uint16_t k = keys[i % (sizeof keys / sizeof keys[0])];
        input_report_key(k, true);
        input_report_motion((int32_t)(i % 7) - 3, (int32_t)(i % 5) - 2, (int32_t)(i % 3) - 1,
                            0, (i % 11 == 0) ? BUTTON_LEFT : 0);
        input_report_key(k, false);
        if (i % 64 == 0)
            thread_yield();
        i++;
    }
    input_report_motion(0, 0, 0, 0, 0);         /* the buttons up again */
    return 0;
}

/* Grab, read and poll for a moment, release; over and over. */
static int stress_client(void *argument)
{
    struct stress *st = argument;
    unsigned me = __atomic_fetch_add(&st->next_client, 1, __ATOMIC_ACQ_REL) % STRESS_CLIENTS;
    struct input_client *c = st->clients[me];
    struct input_event ev[8];
    int bad = 0;
    while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE)) {
        if (input_grab(c) != 0) {
            thread_yield();
            continue;
        }
        int now = __atomic_add_fetch(&st->holders, 1, __ATOMIC_ACQ_REL);
        int most = __atomic_load_n(&st->most, __ATOMIC_ACQUIRE);
        while (now > most &&
               !__atomic_compare_exchange_n(&st->most, &most, now, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
            ;
        st->grabs[me]++;
        for (int round = 0; round < 4; round++) {
            uint32_t ready = input_poll(c);
            if (ready & HANDLE_HUNG_UP)
                bad++;                          /* nobody revokes here */
            long n = input_read(c, ev, 8, round == 0 ? timer_deadline_ms(1) : 0, false);
            if (n < 0)
                bad++;
            else
                st->events[me] += (uint64_t)n;
        }
        __atomic_sub_fetch(&st->holders, 1, __ATOMIC_ACQ_REL);
        input_release(c);
        while (input_read(c, ev, 8, 0, false) > 0)
            ;                                   /* what was left: then -EPIPE */
        thread_yield();                         /* the others' turn (one CPU) */
    }
    return bad;
}

static void stress_body(struct ktest_context *ktest_ctx, struct stress *st)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct thread *threads[2 + STRESS_CLIENTS];
    size_t started = 0;
    for (int i = 0; i < 2; i++) {
        threads[started] = thread_create("ktest input reporter", stress_reporter, st);
        if (threads[started] != NULL)
            started++;
    }
    for (int i = 0; i < STRESS_CLIENTS; i++) {
        threads[started] = thread_create("ktest input client", stress_client, st);
        if (threads[started] != NULL)
            started++;
    }
    uint64_t until = timer_uptime_ms() + STRESS_MS;
    while (timer_uptime_ms() < until)
        thread_sleep_ms(10);
    __atomic_store_n(&st->stop, true, __ATOMIC_RELEASE);
    int bad = 0;
    for (size_t i = 0; i < started; i++)
        bad += thread_join(threads[i]);
    KCHECK_EQ(started, 2 + STRESS_CLIENTS);
    KCHECK_EQ(bad, 0);
    /* One owner at a time, and each client had the input at least once. */
    KCHECK_EQ(__atomic_load_n(&st->most, __ATOMIC_ACQUIRE), 1);
    for (int i = 0; i < STRESS_CLIENTS; i++)
        KCHECK(st->grabs[i] > 0);
    /* Nobody holds it now; every key is up; every queue is consistent. */
    struct input_state s;
    input_get_state(&s);
    KCHECK_EQ(s.grabbed, 0);
    KCHECK_EQ(s.keys_down[0] | s.keys_down[1], 0);
    KCHECK_EQ(s.buttons, 0);
    for (int i = 0; i < STRESS_CLIENTS; i++) {
        struct input_client *c = st->clients[i];
        KCHECK(c->count <= INPUT_QUEUE_SIZE && c->head < INPUT_QUEUE_SIZE);
        KCHECK(!c->grabbing);
        KCHECK_EQ(input_poll(c), HANDLE_HUNG_UP);
    }
    /* And nothing left behind (the threads are gone). */
    KCHECK(mem_settle_like(&before, 3000, &after));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

KTEST(input_smp_stress_keeps_one_owner_and_consistent_queues)
{
    struct stress *st = kzalloc(sizeof *st);
    KCHECK(st != NULL);
    if (st == NULL)
        return;
    bool ok = true;
    for (int i = 0; i < STRESS_CLIENTS; i++) {
        st->clients[i] = kzalloc(sizeof *st->clients[i]);
        ok &= st->clients[i] != NULL;
    }
    KCHECK(ok);
    if (ok) {
        input_reset_state();
        tty_discard_input();
        for (int i = 0; i < STRESS_CLIENTS; i++)
            input_client_init(st->clients[i], "ktest stress");
        stress_body(ktest_ctx, st);
        for (int i = 0; i < STRESS_CLIENTS; i++)
            input_release(st->clients[i]);
    }
    input_reset_state();
    tty_discard_input();
    for (int i = 0; i < STRESS_CLIENTS; i++)
        kfree(st->clients[i]);
    kfree(st);
}
