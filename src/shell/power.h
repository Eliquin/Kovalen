/*
 * power.h - switching the computer off and restarting it, safely.
 *
 * "Safely" means: stop every program (so their files get closed), let the
 * kernel's own disk work finish, write all cached data to the disks and
 * unmount them, THEN cut the power or reset. The kernel console's
 * `shutdown` and `reboot`, the power policy (drivers/acpi/battery.h: the
 * battery empty, the lid, heat, the power button) and the desktop's Shut
 * down (through initk, then SYS_INIT's INIT_POWER) all come here.
 *
 * ONE SHUTDOWN AT A TIME (audit 13): there is one state machine, in
 * power.c, and every path goes through its claims. Its phases:
 *
 *   NONE      nothing is on its way
 *   ASKED     initk (process 1) was asked and stops the services in
 *             order; the kernel waits for it (POWER_INIT_GRACE_MS, or
 *             POWER_URGENT_GRACE_MS when urgent) and does it itself if
 *             initk doesn't
 *   PROGRAMS  the kernel's save has begun (one owner, claimed): no new
 *             program may start (process_spawns_close); every program is
 *             asked to stop (SIGTERM), the stubborn are killed
 *   WORK      the kernel's own disk work finishes: the disk manager's job
 *             (a check is cancelled; a repair stops at its next safe step,
 *             what it fixed written - K1212; another job that writes runs
 *             to its end),
 *             the console's long commands (fsck repair, image, recover:
 *             power_hold; each sees the shutdown and stops at its next
 *             safe step), disks still claimed - waited for, bounded
 *   NETWORK   the access point told goodbye
 *   STORAGE   every volume written and unmounted, the kept log written;
 *             what could not be written is said - in the log, on the
 *             shutdown screen (a second line, held POWER_SCREEN_MS) and in
 *             the record - never "written" regardless (K1104)
 *   DISKS     the disks told the power is going
 *   HOLD      the shutdown screen's least time (not when urgent)
 *   OFF       switching off or restarting: the point of no return. Watched
 *             too: still on POWER_OFF_LIMIT_MS later (the firmware's _PTS
 *             or _S5 hung, say), the kernel says it is safe to turn the
 *             computer off, stops the HPET NMI watchdog (it would reset a
 *             halted release machine), halts every CPU and stops
 *
 * THE RECORD (K1105, shell/power_record.h): each phase up to STORAGE, the
 * end (DONE, with what failed) and a cut (CUT) are written to a small
 * file on the system disk, read and logged at the next start, and shown
 * to programs (HWINFO_POWER's `shutdown`, `power state`) with the phase
 * on its way now (K1101).
 *
 * Each phase is timed and logged. A save that hangs (a dead USB bridge,
 * a controller that stopped answering) can't leave "Shutting down..." up
 * forever: POWER_SAVE_LIMIT_MS (POWER_URGENT_SAVE_LIMIT_MS when urgent)
 * after the save began, a deadline thread says which phase was stuck and
 * switches off (or restarts) without it.
 *
 * URGENT (the battery empty, a thermal zone at its critical temperature):
 * initk is told (INIT_POWER_URGENT: its services get INIT_URGENT_LIMIT_MS
 * in all), the kernel waits for it only POWER_URGENT_GRACE_MS, programs
 * get POWER_URGENT_PROGRAM_MS to stop, the kernel's own disk work
 * POWER_URGENT_WORK_MS, and the screen is not held. An urgent request
 * while a normal shutdown is on its way makes that one urgent too - and
 * an urgent switch-off makes a restart on its way a switch-off (also one
 * initk asks for afterwards): a machine never restarts on an empty
 * battery. Logged.
 */
#ifndef SHELL_POWER_H
#define SHELL_POWER_H

#include <stdbool.h>
#include <stdint.h>
#include "abi/init.h"
#include "abi/hwinfo.h"

/* Ask for it from anywhere (a system call: SYS_POWER without initk, or
 * initk's INIT_POWER): a kernel thread does the save, so the program
 * asking can be stopped like all the others. `action` is POWER_OFF or
 * POWER_RESTART (abi/syscall.h). 0, -EINVAL (unknown action), -EBUSY
 * (the save is already running), -ENOMEM. A clean request waiting for
 * initk (ASKED) is not "running": this is initk's answer to it. */
int power_request(unsigned action);

/*
 * The kernel console's `shutdown` and `reboot`. The same clean path as
 * power_request_clean (initk asked first, so the services stop in order;
 * its answer read: a refusal or no initk means the kernel does it at
 * once). The console then waits for the end. If a shutdown is already on
 * its way, it says which (and who asked) and joins it: nothing runs
 * twice. Returns only in the tests (power_test_install) or if the request
 * could not be made at all (said).
 */
#define POWER_INIT_GRACE_MS   75000     /* initk's 60 s for the services + 15 s */
#define POWER_URGENT_GRACE_MS (INIT_URGENT_LIMIT_MS + 3000)
#define POWER_INIT_ANSWER_MS  5000      /* initk answers a power request at once */
void power_from_console(unsigned action);

/*
 * The same clean path, asked for by the kernel itself from any thread
 * (the power policy, drivers/acpi/battery.h: the battery is empty, the
 * lid closed, heat, the power button's question timed out): a new kernel
 * thread asks initk, waits for it, and does it itself if initk doesn't.
 * `screen_text` (NULL: the usual "Shutting down...") is what the shutdown
 * screen says. `urgent` (the battery empty, too hot): the short budgets
 * above, also for a shutdown already on its way. Returns at once: 0,
 * -EBUSY (a shutdown is already on its way; an urgent request still made
 * it urgent), -EINVAL, -ENOMEM.
 */
int power_request_clean(unsigned action, const char *screen_text, bool urgent);

/* The least time the shutdown screen stays up, in ms (the saving counts
 * towards it): POWER_SCREEN_MS, or 0 for an urgent shutdown. */
#define POWER_SCREEN_MS 2000u
uint32_t power_screen_hold_for(bool urgent);

/* The save's budgets (ms). The programs' share is SIGTERM's grace, then
 * as long again at most for the killed to be gone. */
#define POWER_PROGRAM_MS            5000u       /* = SIGNAL_GRACE_MS */
#define POWER_URGENT_PROGRAM_MS     1000u
#define POWER_WORK_MS               30000u
#define POWER_URGENT_WORK_MS        3000u
#define POWER_SAVE_LIMIT_MS         120000u
#define POWER_URGENT_SAVE_LIMIT_MS  30000u
/* The switch-off itself (OFF), from the moment it began: then the last
 * resort ("It is now safe to turn off the computer"). */
#define POWER_OFF_LIMIT_MS          10000u

enum power_phase {
    POWER_PHASE_NONE,
    POWER_PHASE_ASKED,
    POWER_PHASE_PROGRAMS,
    POWER_PHASE_WORK,
    POWER_PHASE_NETWORK,
    POWER_PHASE_STORAGE,
    POWER_PHASE_DISKS,
    POWER_PHASE_HOLD,
    POWER_PHASE_OFF,
    POWER_PHASE_COUNT
};

/* "waiting for initk", "stopping programs", ... */
const char *power_phase_name(enum power_phase phase);

/* The state, honestly: what is on its way, since when, who asked. */
struct power_state {
    enum power_phase phase;
    unsigned         action;            /* POWER_OFF / POWER_RESTART; 0 none */
    bool             urgent;
    uint64_t         since_ms;          /* uptime when the phase began */
    uint64_t         save_since_ms;     /* uptime the save began; 0 not yet */
    char             asked_by[48];      /* "the kernel console", "initk", ... */
    char             waiting_for[48];   /* WORK: what it waits for; "" */
};
void power_state_get(struct power_state *out);

/* HWINFO_POWER version 4's `shutdown` (abi/hwinfo.h; K1101, K1105): the
 * state above in the ABI's words, and how the last shutdown ended
 * (shell/power_record.h). For anyone: nothing in it is private. */
void power_shutdown_report(struct hwinfo_shutdown *out);

/* Is a shutdown or restart on its way (any phase but NONE)? */
bool power_shutting_down(void);

/*
 * Kernel work that writes to disks and must end before they are switched
 * off: the console's fsck repair, image and recover, the disk manager's
 * job. power_hold(what) before it starts: a hold number (>= 0), or
 * -ESHUTTINGDOWN when a shutdown is already on its way (say so and don't
 * start; K1106: not -EBUSY, it won't pass in this boot), or
 * -EAGAIN (POWER_HOLDS_MAX at once). power_release(hold) when it ended
 * (a negative hold is ignored, so a refused one can be released too).
 * The save's WORK phase waits for every hold (bounded), and long work
 * looks at power_shutting_down() between steps to stop early: image and
 * recover between their pieces; an fsck repair (FAT and exFAT) between
 * folders and entry sets and in its allocation-table passes, where what
 * it fixed so far is whole - it writes that and leaves the volume marked
 * as not cleaned up, for the next repair (fs/fat.h, fs/exfat.h).
 */
#define POWER_HOLDS_MAX 16
int  power_hold(const char *what);
void power_release(int hold);

/* ---- tests only ---------------------------------------------------------------- */

/*
 * The state machine with its ends replaced, so the tests run it for real
 * without switching anything off. `phase[p]` (NULL: the real one) runs
 * instead of phase p's work (PROGRAMS..HOLD); `off` instead of switching
 * off or restarting (by_deadline: the deadline thread ended it), after
 * which the thread doing it just ends. `stopped` instead of the last
 * resort (hung: the switch-off did not end within `off_limit_ms`, or
 * POWER_OFF_LIMIT_MS when 0) - the HPET NMI watchdog has been stopped
 * when it is called (hpet_nmi_test_resume starts it again). `init` (if
 * `use_init`) is asked instead of initk's port (NULL: no initk). The
 * times, when not 0, replace the grace, answer, work and save limits
 * (normal and urgent).
 * power_test_install: NULL takes the hooks away. Either way the whole
 * state is reset - after waiting (up to 10 s) for the power threads to
 * end and every hold to be released. False if they did not (a test
 * failure: the state is then left alone).
 */
struct port;
struct storage_shutdown_report;
struct power_test_hooks {
    void (*phase[POWER_PHASE_COUNT])(unsigned action);
    void (*off)(unsigned action, bool by_deadline);
    void (*stopped)(unsigned action, bool hung);
    uint32_t     off_limit_ms;
    bool         use_init;
    struct port *init;
    uint32_t     grace_ms, urgent_grace_ms, answer_ms;
    uint32_t     work_ms, urgent_work_ms;
    uint32_t     save_limit_ms, urgent_save_limit_ms;
    /* The shutdown record (K1105) is written into this folder (NULL: no
     * record at all in the test). */
    const char  *record_folder;
    /* The real STORAGE phase (phase[POWER_PHASE_STORAGE] NULL) calls
     * these instead of storage_shutdown_begin/_end when set (K1104). */
    int        (*storage_begin)(struct storage_shutdown_report *report);
    int        (*storage_end)(struct storage_shutdown_report *report);
};
bool power_test_install(const struct power_test_hooks *hooks);
/* How many times the save began since the last install. */
uint32_t power_test_saves(void);
/* The shutdown screen's second line (K1104: a failed write); "" none. */
const char *power_test_screen_note(void);

#endif
