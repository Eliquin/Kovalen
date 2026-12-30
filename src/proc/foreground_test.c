/*
 * foreground_test.c - who may read the console (K1066).
 *
 * Only the console's foreground program, and the programs it starts, may
 * read the keys typed at it (proc/process.h, THE FOREGROUND). Two holes
 * found by audit 10 are closed here, and these tests would have caught
 * both:
 *
 *   1. A shell's background job (kosh's `prog &`) is a child of the shell
 *      that holds the foreground, and the foreground walk up the tree
 *      counted it: it could read the shell's next line and grab the
 *      keyboard. Now a job started with SPAWN_BACKGROUND, and what it
 *      starts, are not in front (in_job_locked stops at it).
 *   2. A reader already asleep waiting for keys was never asked again:
 *      when the foreground moved on (to sudo's password prompt, say) it
 *      still took the next keys. Now every change moves the reading gate's
 *      number on and wakes the readers (input/tty.h, terminal_read_gated),
 *      and a reader no longer in front goes back to waiting.
 *
 * Each case on the screen's console (input/tty.c) and in a terminal
 * window (proc/terminal.c). `spin read` is the reader: it reads the
 * console forever and shows nothing, so the test sees what it took by
 * what is left to read here.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/terminal.h"
#include "proc/syscall_input.h"
#include "input/tty.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "abi/input.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

/* `spin MODE` as a child of `parent` (NULL: none), with SPAWN_* `flags`;
 * NULL when it could not be started. */
static struct process *start(const char *mode, struct process *parent, unsigned flags)
{
    const char *argv[] = { "spin", mode };
    struct process *p = NULL;
    if (process_spawn_flags("spin", argv, 2, parent, "/", flags, &p) < 0)
        return NULL;
    return p;
}

static void end_it(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    process_wait(p, NULL, false, timer_deadline_ms(5000));
    process_release(p);
}

/* What is left of the screen console's typed bytes (waiting a moment). */
static long left_on_screen(char *out, size_t max)
{
    return tty_read_until(out, max, false, timer_deadline_ms(300));
}

static long left_in_terminal(struct terminal *t, char *out, size_t max)
{
    return terminal_read_until(t, out, max, false, timer_deadline_ms(300));
}

/* A spin of `mode` in terminal `t` (the calling thread's terminal is what
 * a parentless spawn inherits). */
static struct process *start_in(struct terminal *t, const char *mode, struct process *parent,
                                unsigned flags)
{
    struct thread *self = thread_current();
    struct terminal *before = self->terminal;
    self->terminal = t;
    struct process *p = start(mode, parent, flags);
    self->terminal = before;
    return p;
}

/* 1, the screen: the shell holds the foreground; its background job reads
 * nothing and can't grab the keyboard, its ordinary child is in front. */
KTEST(a_background_job_does_not_read_the_shells_keys)
{
    tty_discard_input();
    struct process *shell = start("sleep", NULL, 0);
    KCHECK(shell != NULL);
    if (shell == NULL)
        return;
    process_set_foreground(process_pid(shell));
    struct process *job = start("read", shell, SPAWN_BACKGROUND);
    struct process *child = start("sleep", shell, 0);
    KCHECK(job != NULL);
    KCHECK(child != NULL);
    if (job != NULL && child != NULL) {
        KCHECK(!process_in_foreground(job));
        KCHECK(process_in_foreground(child));
        KCHECK(process_in_foreground(shell));
        uint32_t reason = INPUT_REASON_ALLOWED;
        KCHECK_EQ(input_open_check(job, false, NULL, &reason), -EPERM);
        KCHECK_EQ(reason, INPUT_REASON_NOT_FOREGROUND);
        thread_sleep_ms(50);            /* the job sits down to read */
        KCHECK(tty_push("secret\n", 7));
        thread_sleep_ms(100);
        char got[16] = { 0 };
        long n = left_on_screen(got, sizeof got);
        KCHECK_EQ(n, 7);
        KCHECK(n == 7 && memcmp(got, "secret\n", 7) == 0);
    }
    process_set_foreground(0);
    end_it(job);
    end_it(child);
    end_it(shell);
    tty_discard_input();
}

/* A background job's own children are out of the foreground too, and a
 * spawn can't be both in front and in the background. */
KTEST(a_background_jobs_children_are_not_in_the_foreground)
{
    struct process *shell = start("sleep", NULL, 0);
    KCHECK(shell != NULL);
    if (shell == NULL)
        return;
    process_set_foreground(process_pid(shell));
    struct process *job = start("sleep", shell, SPAWN_BACKGROUND);
    struct process *grandchild = job != NULL ? start("sleep", job, 0) : NULL;
    KCHECK(job != NULL);
    KCHECK(grandchild != NULL);
    if (grandchild != NULL)
        KCHECK(!process_in_foreground(grandchild));
    /* Brought forward (a future `fg`): the job and its children count. */
    if (job != NULL && grandchild != NULL) {
        process_hand_foreground(process_pid(job), process_pid(shell));
        KCHECK(process_in_foreground(job));
        KCHECK(process_in_foreground(grandchild));
        KCHECK(!process_in_foreground(shell));
    }
    struct process *both = NULL;
    KCHECK_EQ(process_spawn_flags("spin", (const char *const[]){ "spin", "sleep" }, 2, NULL,
                                  "/", SPAWN_FOREGROUND | SPAWN_BACKGROUND, &both),
              -EINVAL);
    process_set_foreground(0);
    end_it(grandchild);
    end_it(job);
    end_it(shell);
}

/* 2, the screen: a reader asleep waiting for keys when the foreground
 * moves on (to its child, as kosh hands it to sudo) takes none of the
 * keys typed then; brought back, it reads again. */
KTEST(a_waiting_reader_gets_no_keys_after_the_foreground_moved)
{
    tty_discard_input();
    struct process *reader = start("read", NULL, 0);
    KCHECK(reader != NULL);
    if (reader == NULL)
        return;
    process_set_foreground(process_pid(reader));
    thread_sleep_ms(100);               /* asleep in its read */
    struct process *prompt = start("sleep", reader, 0);
    KCHECK(prompt != NULL);
    if (prompt != NULL) {
        process_hand_foreground(process_pid(prompt), process_pid(reader));
        KCHECK(tty_push("secret\n", 7));
        thread_sleep_ms(100);
        char got[16] = { 0 };
        long n = left_on_screen(got, sizeof got);
        KCHECK_EQ(n, 7);
        KCHECK(n == 7 && memcmp(got, "secret\n", 7) == 0);
        /* The prompt ends: the keyboard is the reader's again, and it
         * reads on (it waited at the gate, not gone). */
        end_it(prompt);
        prompt = NULL;
        thread_sleep_ms(50);
        KCHECK(tty_push("after\n", 6));
        thread_sleep_ms(100);
        KCHECK_EQ(left_on_screen(got, sizeof got), 0);
    }
    process_set_foreground(0);
    end_it(prompt);
    end_it(reader);
    tty_discard_input();
}

/* 1 and 2 in a terminal window. */
KTEST(a_terminals_background_job_and_stale_reader_get_no_keys)
{
    struct terminal *t = terminal_test_make();
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    struct process *shell = start_in(t, "sleep", NULL, 0);
    KCHECK(shell != NULL);
    struct process *job = NULL, *reader = NULL, *prompt = NULL;
    char got[16] = { 0 };
    if (shell != NULL) {
        terminal_set_foreground(t, process_pid(shell));
        job = start_in(t, "read", shell, SPAWN_BACKGROUND);
        KCHECK(job != NULL);
        if (job != NULL) {
            KCHECK(!process_in_job(job, process_pid(shell)));
            thread_sleep_ms(50);
            KCHECK(terminal_test_type(t, "secret\n", 7));
            thread_sleep_ms(100);
            long n = left_in_terminal(t, got, sizeof got);
            KCHECK_EQ(n, 7);
            KCHECK(n == 7 && memcmp(got, "secret\n", 7) == 0);
        }
        /* A reader in front, then the keyboard handed to its child. */
        reader = start_in(t, "read", shell, 0);
        KCHECK(reader != NULL);
        if (reader != NULL) {
            KCHECK(process_in_job(reader, process_pid(shell)));
            thread_sleep_ms(100);       /* asleep in its read */
            prompt = start_in(t, "sleep", reader, 0);
            KCHECK(prompt != NULL);
        }
        if (prompt != NULL) {
            terminal_hand_foreground(t, process_pid(prompt), process_pid(reader));
            KCHECK(terminal_test_type(t, "pass\n", 5));
            thread_sleep_ms(100);
            long n = left_in_terminal(t, got, sizeof got);
            KCHECK_EQ(n, 5);
            KCHECK(n == 5 && memcmp(got, "pass\n", 5) == 0);
        }
    }
    end_it(prompt);
    end_it(reader);
    end_it(job);
    end_it(shell);
    terminal_put(t);
}

/* A reference of our own on a child (its creator's handle is its
 * parent's, given up when the parent ends). */
static struct process *hold(struct process *child)
{
    return child != NULL ? process_find(process_pid(child)) : NULL;
}

/* End a child held by hold() whose parent has ended. */
static void end_held(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    uint64_t end = timer_uptime_ms() + 5000;
    while (!process_has_ended(p) && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    process_put(p);
}

/* Fresh review (30 December 2026), K1066: a parent that ends moves the
 * screen's reading gate only when who may read changes - its children
 * were in front through it. Any other exit left every waiting screen
 * reader with a spurious -ESTALE. */
KTEST(a_foreground_gate_moves_only_when_an_exit_changes_who_may_read)
{
    struct process *shell = start("sleep", NULL, 0);
    KCHECK(shell != NULL);
    if (shell == NULL)
        return;
    process_set_foreground(process_pid(shell));
    /* Out of the foreground: a parent and its child. */
    struct process *other = start("sleep", NULL, 0);
    struct process *other_child = hold(other != NULL ? start("sleep", other, 0) : NULL);
    /* In front: the shell's child, and its child (in front through it). */
    struct process *middle = start("sleep", shell, 0);
    struct process *leaf = hold(middle != NULL ? start("sleep", middle, 0) : NULL);
    KCHECK(other_child != NULL);
    KCHECK(leaf != NULL);
    if (other_child != NULL && leaf != NULL) {
        KCHECK(process_in_foreground(leaf));
        KCHECK(!process_in_foreground(other_child));
        uint64_t before = tty_gate_generation();
        end_it(other);                  /* had a child, never in front */
        other = NULL;
        KCHECK_EQ(tty_gate_generation(), before);
        end_it(middle);                 /* the leaf leaves the foreground */
        middle = NULL;
        KCHECK(tty_gate_generation() != before);
        KCHECK(!process_in_foreground(leaf));
    }
    process_set_foreground(0);
    end_held(leaf);
    end_held(other_child);
    end_it(middle);
    end_it(other);
    end_it(shell);
}
