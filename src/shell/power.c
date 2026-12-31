/*
 * power.c - see power.h. One state machine for every shutdown and restart.
 *
 * WHY ONE (audit 13)
 * There used to be three entry points with three flags and timers on both
 * sides: the console's `shutdown` slept 75 s and then saved without
 * looking whether initk's shutdown was already saving, so two saves could
 * run at once (two unmount passes, one thread switching the disks off
 * under the other's writes). Now every path goes through the claims below,
 * the phases are named and timed, and the whole save has a deadline.
 *
 * THE CLAIMS (all under state_lock, with interrupts off)
 *   requested  a clean request is on its way: one thread asks initk and
 *              waits for it (the "power-clean" thread, or the console's
 *              own thread). At most one at a time.
 *   saving     the save itself: exactly one thread ever runs it - taken by
 *              power_request (initk's INIT_POWER, SYS_POWER) or by the
 *              clean request when initk did not act in time.
 *   ended      the end (power off or reset): taken by the save when it is
 *              done, or by the deadline thread when the save took too long.
 *              Whoever loses it stands still for good.
 *   stopped    the last resort, "It is now safe to turn off the computer":
 *              taken by switch_off when there is no ACPI power-off (or it
 *              returned), or by the deadline thread when the switch-off
 *              itself hung (POWER_OFF_LIMIT_MS, below). One of them halts.
 * `urgent` only ever goes from false to true; whoever waits on a budget
 * (the clean request, the WORK phase, the deadline thread) is woken by
 * `changed` and works its deadline out again.
 *
 * URGENT WINS (review r1 of audit 13): an urgent switch-off (the battery
 * empty, heat) that comes while a restart is on its way makes it a
 * switch-off (`off_wins`), also when initk asks for the restart later -
 * a machine must not restart on an empty battery. Logged.
 *
 * THE SWITCH-OFF IS WATCHED TOO (review r1): AcpiEnterSleepState runs the
 * firmware's _PTS and _S5, and an embedded-controller wait or an AML loop
 * there can block for good - and on the deadline's path the save thread
 * may still hold ACPICA or the EC on another CPU. So the deadline thread
 * keeps watching once the end began: if the machine is still on
 * POWER_OFF_LIMIT_MS after the OFF phase began, it speaks on the screen,
 * says it is safe to turn the computer off, halts the other CPUs and
 * stops. The deadline's own switch-off runs in a thread of its own, so
 * the watch is never the thread that hangs.
 *
 * Kernel work that writes to disks takes a hold (power_hold) first; a hold
 * is refused once a shutdown is on its way, and the WORK phase waits for
 * the holds taken before (bounded).
 */
#include "shell/power.h"
#include "shell/power_record.h"
#include "shell/jobs.h"
#include "fs/storage.h"
#include "fs/diskman.h"
#include "drivers/acpi.h"
#include "drivers/platform_reset.h"
#include "block/block.h"
#include "drivers/audio/audio.h"
#include "net/wifi/wifi.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "drivers/sensors/hpet_nmi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/smp.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "proc/process.h"
#include "proc/port.h"
#include "abi/syscall.h"
#include "abi/init.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/shutdown_record.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/string.h"

/* ---- the state ------------------------------------------------------------------ */

/* The phases are the ABI's (HWINFO_POWER's `shutdown`, K1101). */
_Static_assert(POWER_PHASE_NONE == HWINFO_SHUTDOWN_PHASE_NONE &&
               POWER_PHASE_ASKED == HWINFO_SHUTDOWN_PHASE_ASKED &&
               POWER_PHASE_PROGRAMS == HWINFO_SHUTDOWN_PHASE_PROGRAMS &&
               POWER_PHASE_WORK == HWINFO_SHUTDOWN_PHASE_WORK &&
               POWER_PHASE_NETWORK == HWINFO_SHUTDOWN_PHASE_NETWORK &&
               POWER_PHASE_STORAGE == HWINFO_SHUTDOWN_PHASE_STORAGE &&
               POWER_PHASE_DISKS == HWINFO_SHUTDOWN_PHASE_DISKS &&
               POWER_PHASE_HOLD == HWINFO_SHUTDOWN_PHASE_HOLD &&
               POWER_PHASE_OFF == HWINFO_SHUTDOWN_PHASE_OFF &&
               POWER_PHASE_COUNT == 9, "the phases are the ABI's");
_Static_assert(sizeof(((struct power_state *)0)->asked_by) == HWINFO_SHUTDOWN_TEXT &&
               sizeof(((struct power_state *)0)->waiting_for) == HWINFO_SHUTDOWN_TEXT,
               "the texts are the ABI's");

static struct spinlock state_lock = SPINLOCK_INIT("power state");
static struct wait_queue changed = WAIT_QUEUE_INIT(changed, "power state");

static bool             requested, saving, ended, urgent;  /* written under state_lock */
static bool             stopped;                /* the last resort claimed */
static bool             off_wins;               /* an urgent switch-off was asked */
static bool             ended_by_deadline;      /* not everything was written */
static bool             off_returned;           /* tests: the replaced end returned */
static unsigned         action;                 /* what will be done */
static enum power_phase phase;
static uint64_t         phase_since_ms, asked_ms, save_started_ms;
static char             asked_by[48];
static char             waiting_for[48];
/* power_request_clean's words for the shutdown screen (NULL: the usual). */
static const char      *screen_text;
static const char      *holds[POWER_HOLDS_MAX];  /* what holds each; NULL free */
static uint32_t         threads;                 /* power threads still running */
static uint32_t         saves;                   /* the save began (tests) */
static bool             hooked;
static struct power_test_hooks hook;
/* What the STORAGE phase found (K1104), for the record and the screen. */
static struct storage_shutdown_report storage_report;
static bool             storage_reported;
static uint64_t         unwritten_shown_ms;     /* the screen said it; 0 */

static uint64_t lock_state(void)
{
    return spin_lock_irqsave(&state_lock);
}

static void unlock_state(uint64_t flags)
{
    spin_unlock_irqrestore(&state_lock, flags);
}

/* state_lock held: a new phase, and everyone waiting told. */
static void enter_locked(enum power_phase p)
{
    phase = p;
    phase_since_ms = timer_uptime_ms();
    waiting_for[0] = '\0';
    wait_queue_wake_all(&changed);
}

static void thread_done(void)
{
    uint64_t flags = lock_state();
    threads--;
    wait_queue_wake_all(&changed);
    unlock_state(flags);
}

/* A budget: the tests' own when they set one, else the normal or urgent. */
static uint32_t budget(uint32_t test_normal, uint32_t test_urgent, uint32_t normal,
                       uint32_t when_urgent, bool is_urgent)
{
    uint32_t t = hooked ? (is_urgent ? test_urgent : test_normal) : 0;
    return t != 0 ? t : is_urgent ? when_urgent : normal;
}

static const char *action_word(unsigned a)
{
    return a == POWER_RESTART ? "restart" : "shutdown";
}

const char *power_phase_name(enum power_phase p)
{
    switch (p) {
    case POWER_PHASE_NONE:     return "nothing";
    case POWER_PHASE_ASKED:    return "initk is stopping the services";
    case POWER_PHASE_PROGRAMS: return "stopping programs";
    case POWER_PHASE_WORK:     return "waiting for disk work to end";
    case POWER_PHASE_NETWORK:  return "saying goodbye to the network";
    case POWER_PHASE_STORAGE:  return "writing and unmounting the volumes";
    case POWER_PHASE_DISKS:    return "telling the disks";
    case POWER_PHASE_HOLD:     return "showing the shutdown screen";
    case POWER_PHASE_OFF:      return "switching off or restarting";
    default:                   return "?";
    }
}

void power_state_get(struct power_state *out)
{
    uint64_t flags = lock_state();
    out->phase = phase;
    out->action = requested || saving ? action : 0;
    out->urgent = urgent;
    out->since_ms = phase_since_ms;
    out->save_since_ms = saving && saves > 0 ? save_started_ms : 0;
    strlcpy(out->asked_by, asked_by, sizeof out->asked_by);
    strlcpy(out->waiting_for, waiting_for, sizeof out->waiting_for);
    unlock_state(flags);
}

void power_shutdown_report(struct hwinfo_shutdown *out)
{
    memset(out, 0, sizeof *out);
    struct power_state st;
    power_state_get(&st);
    out->phase = st.phase;
    out->action = st.action;
    out->flags = st.urgent && st.phase != POWER_PHASE_NONE ? HWINFO_SHUTDOWN_URGENT : 0;
    out->phase_since_ms = st.phase != POWER_PHASE_NONE ? st.since_ms : 0;
    out->save_since_ms = st.save_since_ms;
    strlcpy(out->asked_by, st.phase != POWER_PHASE_NONE ? st.asked_by : "", sizeof out->asked_by);
    strlcpy(out->waiting_for, st.waiting_for, sizeof out->waiting_for);
    power_record_last(out);
}

bool power_shutting_down(void)
{
    /* Read without the lock (long work asks this between every step);
     * only power_test_install ever takes a claim back. */
    return __atomic_load_n(&requested, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&saving, __ATOMIC_ACQUIRE);
}

uint32_t power_screen_hold_for(bool is_urgent)
{
    return is_urgent ? 0 : POWER_SCREEN_MS;
}

/* Never coming back (the loser of a claim, the console after asking):
 * wait for the power to go. In the tests the caller just goes on. */
static void stand_still(void)
{
    if (hooked)
        return;
    static struct wait_queue never = WAIT_QUEUE_INIT(never, "power: the end");
    uint64_t flags = lock_state();
    for (;;)
        wait_queue_wait_idle(&never, &state_lock, WAIT_FOREVER);
    unlock_state(flags);
}

/* ---- holds ---------------------------------------------------------------------- */

int power_hold(const char *what)
{
    uint64_t flags = lock_state();
    int hold = -ESHUTTINGDOWN;          /* K1106: not an ordinary "busy" */
    if (!requested && !saving) {
        hold = -EAGAIN;
        for (int i = 0; i < POWER_HOLDS_MAX && hold < 0; i++) {
            if (holds[i] == NULL) {
                holds[i] = what != NULL ? what : "kernel disk work";
                hold = i;
            }
        }
    }
    unlock_state(flags);
    return hold;
}

void power_release(int hold)
{
    if (hold < 0 || hold >= POWER_HOLDS_MAX)
        return;
    uint64_t flags = lock_state();
    holds[hold] = NULL;
    wait_queue_wake_all(&changed);      /* the WORK phase may be waiting */
    unlock_state(flags);
}

/* ---- the save's phases ------------------------------------------------------------ */

/* A dark screen saying what is happening (the picture the desktop faded
 * to, so the hand-over is seamless). Then the screen goes quiet: the
 * serial log still gets every message. If a program has the screen,
 * this goes to the console's back buffer and appears when the screen
 * comes back. */
struct power_screen {
    const char *text;                   /* "Shutting down..."               */
    char        note[96];               /* K1104: what failed; "" none      */
};
static struct power_screen power_screen;  /* drawn by console_draw          */

static void draw_power_screen(void *context)
{
    const struct power_screen *s = context;
    if (screen_width() == 0)
        return;
    screen_use_whole_screen();
    screen_set_background(0x000000);
    screen_set_color(0xB0B0B0);
    screen_reset();
    const struct screen_text_style style = { .scale = 2, .color = 0xB0B0B0 };
    int64_t line = (int64_t)screen_cell_height() * 2;
    int64_t top = ((int64_t)screen_height() - line * (s->note[0] ? 3 : 1)) / 2;
    int64_t w = (int64_t)screen_text_width(s->text, 2);
    screen_draw_text(((int64_t)screen_width() - w) / 2, top, s->text, &style);
    /* A failed final write is said where the person looks (K1104), in
     * the same words and colour, a line below. */
    if (s->note[0] != '\0') {
        w = (int64_t)screen_text_width(s->note, 2);
        screen_draw_text(((int64_t)screen_width() - w) / 2, top + line * 2, s->note, &style);
    }
    screen_set_quiet(true);
}

/* Silence first: a short fade of whatever still plays, then the
 * hardware mute, so the speakers don't pop when the power goes. */
static void audio_silence(void)
{
    if (audio_fade_out(30) >= 0)
        thread_sleep_ms(40);
    audio_set_mute(true);
}

static bool is_urgent(void)
{
    return __atomic_load_n(&urgent, __ATOMIC_ACQUIRE);
}

/* The shutdown record (K1105, shell/power_record.h): `state` in phase
 * `p`, with what is known now - posted to the record's writer, never
 * waited for here. `final`: DONE or CUT, the last of this save. */
static void post_record(uint32_t state, enum power_phase p, bool final)
{
    struct shutdown_record r;
    memset(&r, 0, sizeof r);
    uint64_t now = timer_uptime_ms();
    uint64_t flags = lock_state();
    r.state = state;
    r.action = action;
    r.phase = p;
    r.flags = urgent ? SHUTDOWN_RECORD_FLAG_URGENT : 0;
    if (storage_reported) {
        if (storage_report.unwritten)
            r.flags |= SHUTDOWN_RECORD_FLAG_UNWRITTEN;
        if (storage_report.busy > 0)
            r.flags |= SHUTDOWN_RECORD_FLAG_IN_USE;
        r.busy = storage_report.busy > 0 ? (uint32_t)storage_report.busy : 0;
        strlcpy(r.unwritten, storage_report.disks, sizeof r.unwritten);
    }
    r.uptime_ms = now;
    r.save_ms = now - save_started_ms;
    strlcpy(r.asked_by, asked_by, sizeof r.asked_by);
    strlcpy(r.waiting_for, waiting_for, sizeof r.waiting_for);
    unlock_state(flags);
    power_record_post(&r, final);
}

/* PROGRAMS: no new program from here on, then every program asked to
 * stop (SIGTERM; they may save) and the stubborn killed. */
static void phase_programs(unsigned a)
{
    (void)a;
    uint64_t flags = lock_state();
    /* What is done now: an urgent switch-off may have replaced a restart. */
    const char *text = action == POWER_RESTART ? "Restarting..."
                     : screen_text != NULL ? screen_text : "Shutting down...";
    unlock_state(flags);
    power_screen.text = text;
    power_screen.note[0] = '\0';
    console_draw(draw_power_screen, &power_screen);
    process_spawns_close(true);
    kprintf("Stopping programs...\n");
    jobs_stop_all(is_urgent() ? POWER_URGENT_PROGRAM_MS : POWER_PROGRAM_MS);
    audio_silence();
}

/* WORK: the kernel's own disk work ends - the disk manager's job (one
 * that can stop safely is cancelled), the console's fsck repair, image
 * and recover (they see the shutdown and stop at their next step), and
 * the disks still claimed. Bounded: a job that never ends doesn't keep
 * the computer on; it is named in the log. */
static void phase_work(unsigned a)
{
    (void)a;
    diskman_shutdown();
    uint64_t started = timer_uptime_ms();
    const char *recorded = NULL;
    uint64_t flags = lock_state();
    for (;;) {
        const char *what = NULL;
        for (int i = 0; i < POWER_HOLDS_MAX && what == NULL; i++)
            what = holds[i];
        if (what == NULL)
            break;
        strlcpy(waiting_for, what, sizeof waiting_for);
        if (what != recorded) {
            /* The record names what WORK waits for (K1105): a cut or a
             * power loss now is then explained at the next start. */
            recorded = what;
            unlock_state(flags);
            post_record(SHUTDOWN_RECORD_SAVING, POWER_PHASE_WORK, false);
            flags = lock_state();
            continue;
        }
        uint64_t limit = budget(hook.work_ms, hook.urgent_work_ms, POWER_WORK_MS,
                                POWER_URGENT_WORK_MS, urgent);
        uint64_t now = timer_uptime_ms();
        if (now - started >= limit) {
            unlock_state(flags);
            klog_warn("Power: %s did not end within %lu s; the shutdown goes on without it",
                      what, (unsigned long)(limit / 1000));
            flags = lock_state();
            break;
        }
        wait_queue_wait_idle(&changed, &state_lock, timer_deadline_ms(limit - (now - started)));
    }
    bool now_urgent = urgent;
    unlock_state(flags);
    uint64_t limit = budget(hook.work_ms, hook.urgent_work_ms, POWER_WORK_MS,
                            POWER_URGENT_WORK_MS, now_urgent);
    uint64_t spent = timer_uptime_ms() - started;
    char disk[BLOCK_NAME_MAX] = "";
    if (block_wait_unclaimed(timer_deadline_ms(spent < limit ? limit - spent : 0), disk,
                             sizeof disk) < 0)
        klog_warn("Power: %s is still being changed; the shutdown goes on without waiting "
                  "longer", disk);
}

/* Say goodbye to the access point (a deauthentication), so the router
 * frees our place at once instead of timing us out minutes later. Before
 * the volumes, so what it logs reaches the kept log. */
static void phase_network(unsigned a)
{
    (void)a;
    struct net_wifi_status s;
    wifi_get_status(&s);
    if (s.state < NET_WIFI_CONNECTING || wifi_disconnect() < 0)
        return;
    uint64_t deadline = timer_deadline_ms(500);
    do {
        thread_sleep_ms(10);
        wifi_get_status(&s);
    } while (s.state >= NET_WIFI_CONNECTING && timer_ticks() < deadline);
}

/* STORAGE: every volume written and unmounted - the kept log's last, so
 * what the unmount found is in it (fs/storage.h). */
static void keep_storage_report(const struct storage_shutdown_report *r)
{
    uint64_t flags = lock_state();
    storage_report = *r;
    storage_reported = true;
    unlock_state(flags);
}

/* K1104: a failed final write on the shutdown screen too, not only in the
 * log - the person is told before the power goes (and HOLD keeps it up
 * POWER_SCREEN_MS from now, unless urgent). */
static void show_unwritten(const struct storage_shutdown_report *r)
{
    if (power_screen.text == NULL)
        power_screen.text = "Shutting down...";
    ksnprintf(power_screen.note, sizeof power_screen.note,
              "Not everything could be written to the disks%s%s%s.",
              r->disks[0] ? " (" : "", r->disks, r->disks[0] ? ")" : "");
    if (!hooked)                        /* the tests' screen is the test log */
        console_draw(draw_power_screen, &power_screen);
    __atomic_store_n(&unwritten_shown_ms, timer_uptime_ms(), __ATOMIC_RELEASE);
}

/* STORAGE: every volume written and unmounted - the kept log's last, so
 * what the unmount found is in it (fs/storage.h). What failed is said
 * honestly (K1104), and the record of this shutdown written while its
 * volume is still there (K1105). */
static void phase_storage(unsigned a)
{
    (void)a;
    kprintf("Writing data to the disks...\n");
    struct storage_shutdown_report r;
    int busy = hooked && hook.storage_begin != NULL ? hook.storage_begin(&r)
                                                    : storage_shutdown_begin(&r);
    keep_storage_report(&r);
    if (busy > 0)
        klog_warn("Power: %d volume(s) still in use (programs that did not end hold files "
                  "there); %s, they stay mounted", busy,
                  r.unwritten ? "not all of their data could be written" : "their data was written");
    if (r.unwritten) {
        klog_fail("Power: not everything could be written to the disks%s%s%s; what was not is "
                  "lost, and the volumes may need a check at the next start",
                  r.disks[0] ? " (" : "", r.disks, r.disks[0] ? ")" : "");
        show_unwritten(&r);
    }
    post_record(SHUTDOWN_RECORD_DONE, POWER_PHASE_STORAGE, true);
    if (!power_record_wait(is_urgent() ? POWER_RECORD_URGENT_MS : POWER_RECORD_MS))
        klog_warn("Power: the shutdown record was not written in time; the next start may read "
                  "an older one");
    bool was_unwritten = r.unwritten;
    int left = hooked && hook.storage_end != NULL ? hook.storage_end(&r)
                                                  : storage_shutdown_end(&r);
    keep_storage_report(&r);
    /* The serial line only, from here: the log's volume is gone. */
    if (left > busy)
        klog_warn("Power: the kept log's volume stayed in use; %s",
                  r.unwritten ? "not all of its data could be written" : "its data was written");
    if (r.unwritten && !was_unwritten) {
        klog_fail("Power: the last data could not all be written%s%s%s", r.disks[0] ? " (" : "",
                  r.disks, r.disks[0] ? ")" : "");
        show_unwritten(&r);
    }
}

static void phase_disks(unsigned a)
{
    (void)a;
    int clean = block_shutdown_all();
    if (clean > 0)
        kprintf("%d disk(s) told the power is going.\n", clean);
}

/* HOLD: "Shutting down..." stays up POWER_SCREEN_MS from the save's start
 * at least (the owner's 2 s; the saving counts towards it) - not when
 * urgent, also if it became urgent just now (audit 13: the hold used to
 * be worked out once, at the start). */
static void phase_hold(unsigned a)
{
    (void)a;
    uint64_t until = save_started_ms + power_screen_hold_for(false);
    /* A failed write said on the screen (K1104) stays up the same least
     * time from when it appeared, so it can be read. */
    uint64_t shown = __atomic_load_n(&unwritten_shown_ms, __ATOMIC_ACQUIRE);
    if (shown != 0 && shown + POWER_SCREEN_MS > until)
        until = shown + POWER_SCREEN_MS;
    while (!is_urgent() && timer_uptime_ms() < until)
        thread_sleep_ms(10);
}

static void (*const real_phase[POWER_PHASE_COUNT])(unsigned) = {
    [POWER_PHASE_PROGRAMS] = phase_programs,
    [POWER_PHASE_WORK]     = phase_work,
    [POWER_PHASE_NETWORK]  = phase_network,
    [POWER_PHASE_STORAGE]  = phase_storage,
    [POWER_PHASE_DISKS]    = phase_disks,
    [POWER_PHASE_HOLD]     = phase_hold,
};

/* ---- the end ---------------------------------------------------------------------- */

/* The last resort: nothing switched the machine off. Say it is safe to
 * turn it off, halt every CPU, stop. Claimed: of switch_off's own
 * fallback and the deadline thread's watch, one halts; the other stands
 * still. `unsaved`: the save's deadline cut it. `hung`: the watch found
 * the switch-off hung (then the other CPUs are halted before anything is
 * printed, unlocked: a CPU stuck in the firmware may hold any lock). */
static void stop_here(unsigned a, bool unsaved, bool hung)
{
    uint64_t flags = lock_state();
    bool mine = !stopped;
    stopped = true;
    wait_queue_wake_all(&changed);
    unlock_state(flags);
    if (!mine) {
        stand_still();
        return;
    }
    /* The HPET NMI watchdog (K371) would see the halted CPUs stop
     * ticking and, in a release kernel, reset the machine after
     * HPET_NMI_RESET_S - a restart nobody asked for, at "safe to turn
     * off". It is switched off first (also in the tests, which turn it
     * back on: hpet_nmi_test_resume). */
    hpet_nmi_stop();
    if (hooked) {
        if (hook.stopped != NULL)
            hook.stopped(a, hung);
        return;
    }
    if (hung) {
        /* A CPU spinning in the firmware with interrupts off never
         * pauses: smp_pause_others then panics, which also ends in every
         * CPU halted (with the report on the screen) - loud, not hung. */
        smp_halt_others();
        screen_set_quiet(false);
        kprintf_unlocked("\nThe computer did not %s within %u s. ",
                         a == POWER_RESTART ? "restart" : "switch off",
                         POWER_OFF_LIMIT_MS / 1000);
        if (unsaved)
            kprintf_unlocked("Not everything may have been written (see above). ");
        kprintf_unlocked("It is now safe to turn off the computer.\n");
    } else {
        screen_set_quiet(false);
        if (unsaved)
            kprintf("Not everything may have been written (see above). ");
        kprintf("It is now safe to turn off the computer.\n");
        /* The other CPUs halt too (audit 13: they used to go on running
         * threads at full idle power). */
        smp_halt_others();
    }
    interrupts_disable();
    for (;;)
        cpu_halt();
}

/* Switch off or reset. Never returns (but in the tests). */
static void switch_off(unsigned a, bool by_deadline)
{
    if (hooked) {
        if (hook.off != NULL)
            hook.off(a, by_deadline);
        uint64_t flags = lock_state();
        off_returned = true;            /* the watch ends: it was "switched off" */
        wait_queue_wake_all(&changed);
        unlock_state(flags);
        return;
    }
    if (a == POWER_RESTART) {
        kprintf("Restarting...\n");
        /* Every way a PC offers, in one chain shared with the NMI
         * watchdog (drivers/platform_reset.c, K1052). */
        platform_reset_now();
    }
    if (acpi_can_power_off()) {
        kprintf("Powering off.\n");
        acpi_power_off();
    }
    /* No ACPI (or it didn't work): stop here, the person flips the
     * switch. */
    stop_here(a, by_deadline, false);
}

/* The save is done: the end, unless the deadline took it already. What
 * is done is read now: an urgent switch-off may have replaced a restart
 * while the save ran. */
static void finish(void)
{
    uint64_t flags = lock_state();
    bool mine = !ended;
    unsigned a = action;
    if (mine) {
        ended = true;
        enter_locked(POWER_PHASE_OFF);
    }
    unlock_state(flags);
    if (!mine) {
        stand_still();                  /* the deadline is switching off */
        return;
    }
    /* The record's last word, if STORAGE did not give it (the tests'
     * replaced phases): a post after the final one is dropped. */
    post_record(SHUTDOWN_RECORD_DONE, POWER_PHASE_STORAGE, true);
    switch_off(a, false);
}

/* The deadline's switch-off, in a thread of its own: the deadline thread
 * goes on watching it. */
static int off_main(void *argument)
{
    switch_off((unsigned)(uintptr_t)argument, true);
    thread_done();
    return 0;
}

/* The save's deadline: a hung phase can't leave "Shutting down..." up for
 * ever. It says which phase was stuck (and what it waited for), speaks on
 * the screen again, and switches off - the person would otherwise have to
 * hold the power button, the very cut the save exists to avoid. Then, and
 * after a normal save too, it watches the switch-off itself (OFF): still
 * on POWER_OFF_LIMIT_MS later, it stops the machine where it is
 * (stop_here). */
static int deadline_main(void *argument)
{
    (void)argument;
    uint64_t flags = lock_state();
    for (;;) {
        uint64_t now = timer_uptime_ms();
        if (ended) {
            /* OFF: the switch-off is under way. Done when it returned
             * (the tests) or the last resort was taken. */
            if (off_returned || stopped)
                break;
            uint64_t limit = hooked && hook.off_limit_ms != 0 ? hook.off_limit_ms
                                                              : POWER_OFF_LIMIT_MS;
            uint64_t spent = now - phase_since_ms;
            if (spent >= limit) {
                unsigned a = action;
                bool unsaved = ended_by_deadline;
                unlock_state(flags);
                stop_here(a, unsaved, true);
                thread_done();
                return 0;
            }
            wait_queue_wait_idle(&changed, &state_lock, timer_deadline_ms(limit - spent));
            continue;
        }
        uint64_t limit = budget(hook.save_limit_ms, hook.urgent_save_limit_ms,
                                POWER_SAVE_LIMIT_MS, POWER_URGENT_SAVE_LIMIT_MS, urgent);
        if (now - save_started_ms >= limit) {
            enum power_phase stuck = phase;
            char what[48];
            strlcpy(what, waiting_for, sizeof what);
            unsigned a = action;
            ended = true;
            ended_by_deadline = true;
            enter_locked(POWER_PHASE_OFF);
            threads++;                  /* the switch-off's thread, below */
            unlock_state(flags);
            screen_set_quiet(false);
            klog_fail("Power: the %s did not finish within %lu s (stuck %s%s%s); %s without "
                      "it", action_word(a), (unsigned long)(limit / 1000),
                      power_phase_name(stuck), what[0] ? ": " : "", what,
                      a == POWER_RESTART ? "restarting" : "switching off");
            /* The record says it was cut, and where (K1105) - if its disk
             * still takes a write within POWER_RECORD_CUT_MS; if not, the
             * SAVING record of that phase stays, which says as much. A
             * cut after DONE (DISKS, HOLD) changes nothing: dropped. */
            {
                struct shutdown_record r;
                memset(&r, 0, sizeof r);
                uint64_t now2 = timer_uptime_ms();
                uint64_t f2 = lock_state();
                r.state = SHUTDOWN_RECORD_CUT;
                r.action = a;
                r.phase = stuck;
                r.flags = urgent ? SHUTDOWN_RECORD_FLAG_URGENT : 0;
                r.uptime_ms = now2;
                r.save_ms = now2 - save_started_ms;
                strlcpy(r.asked_by, asked_by, sizeof r.asked_by);
                strlcpy(r.waiting_for, what, sizeof r.waiting_for);
                unlock_state(f2);
                power_record_post(&r, true);
                power_record_wait(POWER_RECORD_CUT_MS);
            }
            struct thread *off = thread_create("power off", off_main, (void *)(uintptr_t)a);
            if (off == NULL) {
                /* No memory for it: switched off here, unwatched. */
                klog_warn("Power: no memory for the switch-off's thread; switching off "
                          "without a watch");
                thread_done();
                switch_off(a, true);
                thread_done();
                return 0;
            }
            thread_detach(off);
            flags = lock_state();
            continue;
        }
        wait_queue_wait_idle(&changed, &state_lock,
                             timer_deadline_ms(limit - (now - save_started_ms)));
    }
    unlock_state(flags);
    thread_done();
    return 0;
}

/* The save, in the thread that won `saving`. */
static void run_save(void)
{
    uint64_t flags = lock_state();
    unsigned a = action;
    saves++;
    save_started_ms = timer_uptime_ms();
    bool was_urgent = urgent;
    char who[48];
    strlcpy(who, asked_by, sizeof who);
    threads++;                          /* the deadline thread, below */
    enter_locked(POWER_PHASE_PROGRAMS);
    unlock_state(flags);
    klog_info("Power: %s%s asked for by %s: saving everything (at most %u s)",
              was_urgent ? "urgent " : "", action_word(a), who,
              budget(hook.save_limit_ms, hook.urgent_save_limit_ms, POWER_SAVE_LIMIT_MS,
                     POWER_URGENT_SAVE_LIMIT_MS, was_urgent) / 1000);

    /* The shutdown record's writer (K1105): the kept log's volume, or
     * the tests' own folder (none: no record). */
    if (!hooked || hook.record_folder != NULL)
        power_record_start(hooked ? hook.record_folder : NULL);
    post_record(SHUTDOWN_RECORD_SAVING, POWER_PHASE_PROGRAMS, false);

    struct thread *deadline = thread_create("power deadline", deadline_main, NULL);
    if (deadline != NULL) {
        thread_detach(deadline);
    } else {
        thread_done();
        klog_warn("Power: no memory for the save's deadline; saving without one");
    }

    for (enum power_phase p = POWER_PHASE_PROGRAMS; p <= POWER_PHASE_HOLD; p++) {
        flags = lock_state();
        if (ended) {
            /* The deadline switched off (or is doing it): nothing more
             * is started beside it, and the phase stays OFF. */
            unlock_state(flags);
            break;
        }
        if (p != POWER_PHASE_PROGRAMS)
            enter_locked(p);
        void (*fn)(unsigned) = hooked && hook.phase[p] != NULL ? hook.phase[p] : real_phase[p];
        unlock_state(flags);
        /* Each phase up to STORAGE in the record: a power loss or a cut
         * in it is explained at the next start (K1105). */
        if (p != POWER_PHASE_PROGRAMS && p <= POWER_PHASE_STORAGE)
            post_record(SHUTDOWN_RECORD_SAVING, p, false);
        uint64_t start = timer_uptime_ms();
        fn(a);
        /* Timed, for the baseline (and a post-mortem): every phase up to
         * STORAGE reaches the kept log, the rest the serial line. */
        klog_info("Power: %s: %lu ms", power_phase_name(p),
                  (unsigned long)(timer_uptime_ms() - start));
    }
    finish();
}

/* ---- the requests ----------------------------------------------------------------- */

static int save_thread(void *argument)
{
    (void)argument;
    run_save();
    thread_done();
    return 0;
}

int power_request(unsigned a)
{
    if (a != POWER_OFF && a != POWER_RESTART)
        return -EINVAL;
    struct process *me = process_current();
    bool from_init = me != NULL && process_is_init(me);
    uint64_t flags = lock_state();
    if (saving) {
        unlock_state(flags);
        return -EBUSY;
    }
    __atomic_store_n(&saving, true, __ATOMIC_RELEASE);
    /* initk does what it was asked first; what it asks for now is what
     * happens (the desktop may have asked it before the console did) -
     * but an urgent switch-off asked for meanwhile wins over a restart. */
    bool overruled = off_wins && a == POWER_RESTART;
    action = overruled ? POWER_OFF : a;
    if (!requested)
        strlcpy(asked_by, from_init ? "initk" : "the program in front", sizeof asked_by);
    threads++;
    wait_queue_wake_all(&changed);      /* the clean request: initk did it */
    unlock_state(flags);
    if (overruled)
        klog_warn("Power: %s asked for a restart, but an urgent switch-off was asked for "
                  "meanwhile: switching off instead", from_init ? "initk" : "a program");
    struct thread *t = thread_create("power", save_thread, NULL);
    if (t == NULL) {
        flags = lock_state();
        __atomic_store_n(&saving, false, __ATOMIC_RELEASE);
        threads--;
        wait_queue_wake_all(&changed);
        unlock_state(flags);
        return -ENOMEM;
    }
    thread_detach(t);
    return 0;
}

/* Hand the request to initk's port, as the kernel (sender 0), and read
 * its answer into *answer. 0 if it answered; -ENOENT: no initk;
 * -ETIMEDOUT: no answer within POWER_INIT_ANSWER_MS (initk hung); or the
 * error of sending. */
static int ask_init(unsigned a, bool want_urgent, int *answer)
{
    struct port *port;
    if (hooked && hook.use_init) {
        port = hook.init;
        if (port == NULL)
            return -ENOENT;
        kobject_get(&port->object);
    } else {
        port = port_lookup(INIT_PORT_NAME);
        if (port == NULL)
            return -ENOENT;
    }
    struct init_request request;
    memset(&request, 0, sizeof request);
    request.op = INIT_MSG_POWER;
    request.arg = a | (want_urgent ? INIT_POWER_URGENT : 0);
    struct port *answers = port_create();
    int err;
    if (answers == NULL) {
        /* No memory for an answer: asked all the same; its answer is
         * then taken to be yes (the grace and the deadline still hold). */
        err = port_send(port, &request, sizeof request, 0, NULL, 0);
        kobject_put(&port->object);
        *answer = 0;
        return err;
    }
    kobject_get(&answers->object);      /* the message takes this one */
    err = port_send(port, &request, sizeof request, 0, &answers->object,
                    RIGHT_SEND | RIGHT_TRANSFER);
    kobject_put(&port->object);
    if (err < 0) {
        kobject_put(&answers->object);
        kobject_put(&answers->object);
        return err;
    }
    struct port_message *m = NULL;
    err = port_receive(answers, &m, timer_deadline_ms(budget(hook.answer_ms, hook.answer_ms,
                                                             POWER_INIT_ANSWER_MS,
                                                             POWER_INIT_ANSWER_MS, false)));
    if (err == 0) {
        if (m->size >= 2 * sizeof(uint32_t)) {   /* result, op: struct init_reply's start */
            int32_t result;
            memcpy(&result, m->data, sizeof result);
            *answer = result;
        } else {
            err = -EPROTO;
        }
        port_message_free(m);
    }
    kobject_put(&answers->object);
    return err;
}

/* The clean request's steps, in the thread that holds `requested`: ask
 * initk, wait for it (it calls INIT_POWER, and power_request takes the
 * save over), or save here if it doesn't in time. `say`: on the console,
 * tell the person what happens. */
static void clean_steps(bool say)
{
    uint64_t flags = lock_state();
    unsigned a = action;
    bool told_urgent = urgent;
    unlock_state(flags);
    int answer = 0;
    int err = ask_init(a, told_urgent, &answer);
    bool wait = false;
    if (err == 0 && (answer == 0 || answer == -EBUSY)) {
        wait = true;
        if (say)
            kprintf("%s\n", answer == 0 ? "initk is stopping the services..."
                                        : "initk is already stopping the services...");
    } else if (err == 0) {
        klog_warn("Power: initk refused the %s (%s); the kernel does it", action_word(a),
                  error_name(answer));
    } else if (err != -ENOENT) {
        klog_warn("Power: initk did not take the %s (%s); the kernel does it",
                  action_word(a), error_name(err));
    }
    if (wait) {
        flags = lock_state();
        for (;;) {
            if (saving)
                break;
            if (urgent && !told_urgent) {
                /* It became urgent meanwhile: initk hurries too (and is
                 * told what is done now: a restart may have become a
                 * switch-off). */
                told_urgent = true;
                a = action;
                unlock_state(flags);
                int ignored;
                ask_init(a, true, &ignored);
                flags = lock_state();
                continue;
            }
            uint64_t grace = budget(hook.grace_ms, hook.urgent_grace_ms, POWER_INIT_GRACE_MS,
                                    POWER_URGENT_GRACE_MS, urgent);
            uint64_t now = timer_uptime_ms();
            if (now - asked_ms >= grace)
                break;
            wait_queue_wait_idle(&changed, &state_lock,
                                 timer_deadline_ms(grace - (now - asked_ms)));
        }
        bool initk_did = saving;
        bool late_urgent = urgent;
        unlock_state(flags);
        if (initk_did)
            return;
        klog_fail("Power: initk did not %s within %u s; the kernel does it",
                  a == POWER_RESTART ? "restart" : "switch off",
                  budget(hook.grace_ms, hook.urgent_grace_ms, POWER_INIT_GRACE_MS,
                         POWER_URGENT_GRACE_MS, late_urgent) / 1000);
    }
    flags = lock_state();
    bool mine = !saving;
    if (mine)
        __atomic_store_n(&saving, true, __ATOMIC_RELEASE);
    unlock_state(flags);
    if (mine)
        run_save();
}

static int clean_main(void *argument)
{
    (void)argument;
    clean_steps(false);
    thread_done();
    return 0;
}

/* Claim `requested` (state_lock held). False if a shutdown is already on
 * its way. */
static bool claim_request_locked(unsigned a, const char *text, const char *who)
{
    if (requested || saving)
        return false;
    __atomic_store_n(&requested, true, __ATOMIC_RELEASE);
    action = a;
    asked_ms = timer_uptime_ms();
    strlcpy(asked_by, who, sizeof asked_by);
    screen_text = text != NULL && a == POWER_OFF ? text : NULL;
    enter_locked(POWER_PHASE_ASKED);
    return true;
}

/* state_lock held: an urgent request makes whatever is on its way urgent.
 * True if it was not urgent before. */
static bool make_urgent_locked(void)
{
    if (urgent)
        return false;
    __atomic_store_n(&urgent, true, __ATOMIC_RELEASE);
    wait_queue_wake_all(&changed);
    return true;
}

int power_request_clean(unsigned a, const char *text, bool want_urgent)
{
    if (a != POWER_OFF && a != POWER_RESTART)
        return -EINVAL;
    uint64_t flags = lock_state();
    bool on_its_way = requested || saving;
    bool hurried = want_urgent && make_urgent_locked() && on_its_way;
    /* Urgent wins: a restart on its way becomes this switch-off (and a
     * restart initk asks for later does too: power_request). */
    bool turned = false;
    if (want_urgent && a == POWER_OFF) {
        off_wins = true;
        if (on_its_way && action == POWER_RESTART) {
            action = POWER_OFF;
            screen_text = text;
            turned = true;
        }
    }
    bool mine = claim_request_locked(a, text, "the power policy");
    if (mine)
        threads++;
    unlock_state(flags);
    if (turned)
        klog_warn("Power: the restart on its way becomes a switch-off: an urgent switch-off "
                  "was asked for (%s)", text != NULL ? text : "the power policy");
    else if (hurried)
        klog_warn("Power: the shutdown on its way became urgent");
    if (!mine)
        return -EBUSY;
    struct thread *t = thread_create("power-clean", clean_main, NULL);
    if (t == NULL) {
        flags = lock_state();
        __atomic_store_n(&requested, false, __ATOMIC_RELEASE);
        threads--;
        enter_locked(POWER_PHASE_NONE);
        unlock_state(flags);
        return -ENOMEM;
    }
    thread_detach(t);
    return 0;
}

void power_from_console(unsigned a)
{
    if (a != POWER_OFF && a != POWER_RESTART)
        return;
    uint64_t flags = lock_state();
    bool mine = claim_request_locked(a, NULL, "the kernel console");
    enum power_phase was_phase = phase;
    unsigned was_action = action;
    char was_by[48];
    strlcpy(was_by, asked_by, sizeof was_by);
    unlock_state(flags);
    if (!mine) {
        /* Joined, not run twice: the one on its way ends in the power
         * going all the same. */
        kprintf("A %s is already on its way (asked for by %s; now: %s).",
                action_word(was_action), was_by, power_phase_name(was_phase));
        if (was_action != a)
            kprintf(" Your %s is not done instead.", action_word(a));
        kprintf(" This console waits for it.\n");
        stand_still();
        return;
    }
    /* The console's own thread asks and waits (a kernel thread, with
     * nothing else to do now: the shell takes no commands any more). */
    clean_steps(true);
    stand_still();
}

/* ---- tests ------------------------------------------------------------------------ */

bool power_test_install(const struct power_test_hooks *hooks)
{
    uint64_t deadline = timer_uptime_ms() + 10000;
    for (;;) {
        uint64_t flags = lock_state();
        bool idle = threads == 0 && power_record_idle();
        for (int i = 0; i < POWER_HOLDS_MAX; i++)
            idle = idle && holds[i] == NULL;
        if (idle) {
            __atomic_store_n(&requested, false, __ATOMIC_RELEASE);
            __atomic_store_n(&saving, false, __ATOMIC_RELEASE);
            __atomic_store_n(&urgent, false, __ATOMIC_RELEASE);
            ended = false;
            stopped = false;
            off_wins = false;
            ended_by_deadline = false;
            off_returned = false;
            action = 0;
            asked_by[0] = '\0';
            screen_text = NULL;
            saves = 0;
            memset(&storage_report, 0, sizeof storage_report);
            storage_reported = false;
            unwritten_shown_ms = 0;
            save_started_ms = 0;
            hooked = hooks != NULL;
            if (hooks != NULL)
                hook = *hooks;
            else
                memset(&hook, 0, sizeof hook);
            enter_locked(POWER_PHASE_NONE);
        }
        unlock_state(flags);
        if (idle)
            break;
        if (timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(10);
    }
    process_spawns_close(false);
    diskman_test_reopen();
    return true;
}

const char *power_test_screen_note(void)
{
    return power_screen.note;
}

uint32_t power_test_saves(void)
{
    uint64_t flags = lock_state();
    uint32_t n = saves;
    unlock_state(flags);
    return n;
}
