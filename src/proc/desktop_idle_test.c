/*
 * desktop_idle_test.c - an idle desktop sleeps (audit 15, r4 X8 / r3
 * F10): its wake-ups per second, measured by the kernel's own counters
 * (the power kit's, docs/POWER.md: every time one of its threads was
 * made ready after a wait), over IDLE_MS with nobody touching anything.
 *
 * Root's desktop is started on the real screen and left alone to settle
 * (the wallpaper, the first frames, the startup checks); then its
 * wake-ups are counted. compose.c promises no frames when nothing
 * changes; the polls that remain (finished programs, the agents' list,
 * the microphone and camera lists, the settings file, the battery, the
 * network status, transferk's state) share one beat (desktop/main.c
 * DESK_BEAT_MS), so they cost one wake-up a beat, not one each.
 *
 * Before audit 15 an idle desktop woke 2.4 times a second on QEMU (several
 * polls each on their own 1 s and 2 s clocks, out of step); the limit
 * here, IDLE_WAKEUPS_PER_S_X10 (1.5 a second), is what one beat a second allows with room
 * for the clock's minute and a busy test machine (after: 10 in 10 s).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "proc/accounts.h"
#include "session/homes.h"
#include "session/session.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "abi/hwinfo.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

#define SETTLE_MS            4000   /* start-up done, first frames shown */
#define IDLE_MS              10000  /* counted over this                 */
#define IDLE_WAKEUPS_PER_S_X10 15   /* at most 1.5 a second              */

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    struct cred root = CRED_ROOT;
    if (process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &root, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    return p;
}

static void stop_desktop(struct process *desktop)
{
    if (desktop == NULL)
        return;
    process_kill(desktop);
    int code = -1;
    process_wait(desktop, &code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}

/* The desktop's wake-ups so far (all its threads, ended ones too); false
 * if it isn't listed. */
static bool wakeups_of(int64_t pid, uint64_t *wakeups, uint64_t *timer_wakeups)
{
    struct hwinfo_app_energy *e = kzalloc(sizeof *e);
    if (e == NULL)
        return false;
    process_energy_snapshot(e, 0, true);
    bool found = false;
    for (uint32_t i = 0; i < e->count; i++)
        if (e->apps[i].pid == pid) {
            *wakeups = e->apps[i].wakeups;
            *timer_wakeups = e->apps[i].timer_wakeups;
            found = true;
        }
    kfree(e);
    return found;
}

KTEST(desktop_left_alone_wakes_at_most_once_a_second)
{
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("root", UID_ROOT, home), 0);
    session_test_login("root", CRED_ROOT);
    account_session_set(UID_ROOT);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    if (desktop != NULL) {
        session_test_desktop_pid(process_pid(desktop));
        thread_sleep_ms(SETTLE_MS);
        uint64_t w0 = 0, t0 = 0, w1 = 0, t1 = 0;
        KCHECK(wakeups_of(process_pid(desktop), &w0, &t0));
        uint64_t start = timer_uptime_ms();
        thread_sleep_ms(IDLE_MS);
        uint64_t elapsed = timer_uptime_ms() - start;
        KCHECK(wakeups_of(process_pid(desktop), &w1, &t1));
        uint64_t woke = w1 - w0, timed = t1 - t0;
        kprintf("    idle desktop: %llu wake-ups (%llu by its time-outs) in %llu ms\n",
                (unsigned long long)woke, (unsigned long long)timed,
                (unsigned long long)elapsed);
        KCHECK(woke * 1000 * 10 <= (uint64_t)IDLE_WAKEUPS_PER_S_X10 * elapsed);
        stop_desktop(desktop);
        session_test_desktop_pid(0);
    }
    session_test_forget();
}
