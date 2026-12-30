/*
 * battery.h - the batteries, the AC adapter, the lid, the power button,
 * and the kernel's POWER POLICY (PLAN.md, K step B).
 *
 * WHAT IT READS (through the firmware's AML, aml.h)
 *   every PNP0C0A battery (up to HWINFO_BATTERIES_MAX): _STA (is one in
 *   the slot?), _BIX - or _BIF on older firmware - for what does not
 *   change often (design and full-charge capacity, the firmware's warning
 *   and low levels, the cycle count, the names), _BST for what does
 *   (charging or discharging, the rate, the remaining energy, the voltage);
 *   every ACPI0003 adapter's _PSR (is the charger plugged in?);
 *   the PNP0C0D lid's _LID.
 * battery_model.c turns those numbers into a percentage, a state, the
 * time left and the wear (units, unknown values, a rate of 0: abi/hwinfo.h,
 * UNITS); it is pure, so the KTESTs feed it made-up firmware answers.
 *
 * WHEN (a kernel thread, "acpi power")
 *   - when the firmware says something changed: a Notify 0x80 (status) or
 *     0x81 (information: _BIX again) on one of those devices, or any EC
 *     query (_Qxx) - aml.c's notify handler and ec.c call battery_notify /
 *     battery_poke (a query reads at most once a second: the EC raises
 *     them for keys and fans too);
 *   - and on its own: every 30 s while discharging, every 2 min otherwise,
 *     _BIX every 10 min.
 * Programs read the result with SYS_HWINFO's HWINFO_POWER (a copy, no AML).
 *
 * THE POLICY - decided here, in the kernel, never by the desktop alone (a
 * killed desktop must not stop a shutdown):
 *   LOW BATTERY, only while discharging and not on AC (the owner's
 *   thresholds): at 10 % a warning, at 5 % a more urgent one, at 2 % - or
 *   at the firmware's low level, or when _BST says "critical", whichever
 *   comes first - a clean shutdown, seen twice 3 s apart (one odd reading
 *   must not switch the computer off). Each warning comes once; it may
 *   come again only after the charge has gone back above its level (by
 *   1 %, so a reading that wobbles does not repeat it). Plugging in the
 *   charger cancels the warning in force.
 *   THE LID closing: if _LID still says closed 2 s after the Notify (a
 *   bounce does nothing), a clean shutdown - unless the person logged in
 *   chose "Do nothing" (POWER_POLICY_LID, for an external screen). No
 *   sleep, ever (the owner's decision: a sleeping machine keeps the
 *   encrypted homes' key in memory).
 *   THE POWER BUTTON: a press asks "Shut down?" (the desktop shows the
 *   question: Shut down / Restart / Cancel) and shuts down after 60 s
 *   without an answer; a second press shuts down at once; with no desktop
 *   to ask (nobody acknowledges within 3 s) it shuts down at once.
 *   Holding the button is the firmware's own forced off.
 * A CLEAN SHUTDOWN is the shutdown command's own path (shell/power.h,
 * power_request_clean): initk stops the services in order, programs are
 * asked to save, every disk is written, the encrypted homes are locked -
 * then the power goes. The shutdown screen says why ("Battery empty:
 * shutting down...").
 */
#ifndef DRIVERS_ACPI_BATTERY_H
#define DRIVERS_ACPI_BATTERY_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/hwinfo.h"

/* The owner's thresholds, in tenths of a per cent. */
#define BATTERY_WARN_LOW        100     /* 10 %                              */
#define BATTERY_WARN_VERY_LOW   50      /* 5 %                               */
#define BATTERY_SHUTDOWN_AT     20      /* 2 %                               */
#define BATTERY_REARM_MARGIN    10      /* back above a level by 1 %         */
#define BATTERY_CONFIRM_MS      3000    /* empty twice, this far apart       */
#define BATTERY_POLL_DISCHARGING_MS 30000
#define BATTERY_POLL_OTHER_MS   120000
#define BATTERY_INFO_EVERY_MS   600000  /* _BIX again                        */
#define LID_DEBOUNCE_MS         2000
#define BUTTON_ASK_MS           60000   /* the question's time-out           */
#define BUTTON_SHOWN_MS         3000    /* nobody showed it: shut down       */

/* ---- the firmware's answers, and what they mean (battery_model.c, pure) ---- */

/* One battery as its methods described it. Raw values in the firmware's
 * own unit (mW/mWh, or mA/mAh with unit = 1); 0xFFFFFFFF is "unknown". */
struct battery_raw {
    bool     present;                   /* _STA bit 4                         */
    bool     have_info;                 /* _BIX or _BIF answered              */
    bool     bix;                       /* ... and it was _BIX                */
    bool     have_status;               /* _BST answered (now or before)      */
    bool     status_failed;             /* the last _BST failed               */
    uint32_t unit;                      /* 0: mW/mWh, 1: mA/mAh               */
    uint32_t design, full, design_voltage, warning, low, cycles;
    uint32_t state, rate, remaining, voltage;   /* _BST                        */
    char     model[24], serial[24], technology[16], manufacturer[24];
};

struct aml_result;
/* Fill `raw`'s info part from a _BIX (bix true) or _BIF package; false if
 * the package is not one (too short, wrong types). */
bool battery_parse_info(const struct aml_result *r, bool bix, struct battery_raw *raw);
/* Its status part from a _BST package. */
bool battery_parse_status(const struct aml_result *r, struct battery_raw *raw);

/* What one battery means: percentage, state, time, energies in mWh, wear
 * (abi/hwinfo.h's fields; path and updated_ms are left alone). `ac`:
 * the charger is plugged in (a battery that does neither is "full" or
 * "not charging" by its charge). */
void battery_compute(const struct battery_raw *raw, bool ac, struct hwinfo_battery *out);
/* All of them together into p->state, p->percent, p->minutes. */
void battery_total(struct hwinfo_power *p);

/* ---- the low-battery policy (battery_model.c, pure) ------------------------ */

struct battery_policy {
    uint32_t warned;                    /* BATTERY_WARNED_* given, not re-armed */
    uint32_t warning;                   /* HWINFO_POWER_WARN_* in force        */
    uint64_t sequence;                  /* +1 per warning or cancellation      */
    uint64_t empty_since;               /* 0, or when "empty" was first seen   */
    uint64_t confirm_ms;                /* 0: BATTERY_CONFIRM_MS (tests: less)  */
};
#define BATTERY_WARNED_LOW       (1u << 0)
#define BATTERY_WARNED_VERY_LOW  (1u << 1)

struct battery_input {
    bool     known;                     /* there is a percentage               */
    uint32_t percent;                   /* tenths                              */
    bool     discharging;               /* a battery discharges, not on AC     */
    bool     critical;                  /* _BST's critical bit, or at the
                                           firmware's low level               */
};

enum battery_action {
    BATTERY_NOTHING,
    BATTERY_WARN,                       /* a new warning: p->warning           */
    BATTERY_CANCEL,                     /* the warning in force ended (AC)     */
    BATTERY_CONFIRM,                    /* empty once: read again in
                                           BATTERY_CONFIRM_MS                  */
    BATTERY_SHUT_DOWN,                  /* empty, confirmed: shut down         */
};

/* One reading's step. `now_ms` must not be 0. */
enum battery_action battery_policy_step(struct battery_policy *p, const struct battery_input *in,
                                        uint64_t now_ms);

/* ---- the service (battery.c) ---------------------------------------------- */

/* Find the devices and start the thread (acpi_aml_init, AML running). */
void battery_start(void);
bool battery_running(void);

/* aml.c's notify handler: a Notify(device, value) of the firmware. True if
 * it was one of ours (its work is queued; nothing is evaluated here). */
bool battery_notify(void *device, uint32_t value);
/* An EC query ran, or anything else that may have changed the battery:
 * read everything again soon - at most once a second, however often it is
 * called (pokes in between are merged). */
void battery_poke(void);
/* Start the clean shutdown for `reason` (HWINFO_POWER_REASON_*), once -
 * the policy's own way, recorded in hwinfo_power (thermal.c: a zone at
 * its _CRT). A test's battery_test_hook sees it instead. */
void battery_shutdown_for(uint32_t reason);
/* The power button was pressed (the fixed event or a PNP0C0C Notify). */
void battery_power_button(void);

/* HWINFO_POWER: the kept answer (root: with the serial numbers). */
void battery_read(struct hwinfo_power *out, bool root);

/* SYS_POWER_POLICY's operations, after the caller was checked: 0 or -errno
 * (abi/syscall.h). The lid setting holds for the login in force when it
 * is set - whoever set it (that person, or root on their behalf) - and
 * reverts to shutting down once that login has ended. */
int battery_set_lid_action(uint32_t action);
int battery_button_shown(void);
int battery_button_cancel(void);

/* Words for the shell, the System Monitor's report. */
const char *battery_state_name(uint32_t state);

/* ---- for the KTESTs ------------------------------------------------------------ */

/* Instead of shutting down, call `hook(reason)` (HWINFO_POWER_REASON_*);
 * NULL: shut down for real. Also clears the policy's "already fired". */
void battery_test_hook(void (*hook)(uint32_t reason));
/* Hold the thread (no AML from it) while a test owns the EC; true again
 * reads everything at once. */
void battery_test_hold(bool hold);
/* Read everything now and run the policy, in the calling thread; returns
 * when done. */
void battery_test_refresh(void);
/* Forget the low-battery policy's state and the button's, the lid
 * setting (back to shut down), as at boot. */
void battery_test_reset(void);
/* Set the debounce and time-outs (0: the normal ones). */
void battery_test_times(uint64_t lid_ms, uint64_t button_ms, uint64_t shown_ms,
                        uint64_t confirm_ms);

/* True for the reasons that can't wait for the shutdown screen's least
 * time (an empty battery, heat): power_request_clean's `urgent`. */
bool battery_shutdown_urgent(uint32_t reason);

#endif
