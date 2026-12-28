/*
 * desktop_front_test.c - the desktop tells the kernel which program is in
 * front (K835; abi/process.h MEMORY BANDS, PROCESS_SET_FRONT).
 *
 * The real desktop runs; a program shows a window (wmtest victim), and
 * the kernel's front program must become it - so it is the last one
 * ended when RAM runs out - and go back to none when that window closes.
 * The call's refusal for any program that does not own the screen is
 * checked from user space (syscalltest test_memory_bands).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "session/homes.h"
#include "session/session.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "abi/process.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    struct cred who = CRED_USER;
    if (process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &who, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(1000);
    return p;
}

static void stop(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code = -1;
    process_wait(p, &code, false, timer_deadline_ms(5000));
    process_release(p);
}

/* Wait (at most `ms`) until the kernel's front program is `pid`. */
static bool front_becomes(int64_t pid, uint64_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    while (process_front() != pid && timer_ticks() < deadline)
        thread_sleep_ms(20);
    return process_front() == pid;
}

KTEST(the_desktop_names_the_program_whose_window_is_in_front)
{
    if (screen_width() < 640 || screen_height() < 480) {
        kprintf("    (skipped: the screen is %lux%lu)\n", (unsigned long)screen_width(),
                (unsigned long)screen_height());
        return;
    }
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    struct process *desktop = start_desktop();
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);

    const char *argv[] = { "wmtest", "victim" };
    struct cred who = CRED_USER;
    struct process *app = NULL;
    int spawned = process_spawn_as("wmtest", argv, 2, NULL, "/", 0, &who, &app);
    int64_t pid = spawned == 0 && app != NULL ? process_pid(app) : -1;
    bool named = pid > 0 && front_becomes(pid, 10000);
    unsigned band = named ? process_memory_band(app) : 99;
    stop(app);
    bool cleared = front_becomes(0, 10000);    /* its window went with it */

    stop(desktop);
    process_set_foreground(0);
    process_set_front(0);
    input_reset_state();
    session_test_desktop_pid(0);
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);

    KCHECK(desktop != NULL);
    KCHECK_EQ(spawned, 0);
    KCHECK(named);
    KCHECK_EQ(band, MEMORY_BAND_FRONT);
    KCHECK(cleared);
}
