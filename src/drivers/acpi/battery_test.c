/*
 * battery_test.c - the power service (battery.h): what the firmware's
 * numbers mean (made-up answers: units, unknown values, a rate of 0), the
 * low-battery policy step by step, and then the whole path on the test
 * SSDT (tests/acpi/ktest-ssdt.asl) driven through the simulated EC
 * (ec_sim.h): levels crossing 10/5/2 %, the charger cancelling, the lid
 * and its debounce, "Do nothing", the power button's question.
 *
 * No test switches the computer off: battery_test_hook() replaces the
 * shutdown with a call that records "a shutdown would start now".
 */
#include "shell/power.h"
#include "test/ktest.h"
#include "drivers/acpi/battery.h"
#include "drivers/acpi/ec_sim.h"
#include "drivers/acpi/aml.h"
#include "proc/syscall_hwinfo.h"
#include "abi/syscall.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "session/session.h"
#include "proc/cred.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

/* ---- the model ----------------------------------------------------------- */

static struct battery_raw raw_mw(uint32_t state, uint32_t rate, uint32_t remaining)
{
    struct battery_raw r;
    memset(&r, 0, sizeof r);
    r.present = r.have_info = r.bix = r.have_status = true;
    r.unit = 0;
    r.design = 60000;
    r.full = 50000;
    r.design_voltage = 11400;
    r.warning = 3000;
    r.low = 1500;
    r.cycles = 42;
    r.state = state;
    r.rate = rate;
    r.remaining = remaining;
    r.voltage = 11800;
    return r;
}

KTEST(battery_model_reads_mwh_batteries)
{
    struct hwinfo_battery b;
    struct battery_raw r = raw_mw(1, 1500, 40000);
    battery_compute(&r, false, &b);
    KCHECK(b.flags & HWINFO_BAT_PRESENT);
    KCHECK(b.flags & HWINFO_BAT_DISCHARGING);
    KCHECK(b.flags & HWINFO_BAT_BIX);
    KCHECK(!(b.flags & (HWINFO_BAT_UNIT_MA | HWINFO_BAT_CRITICAL | HWINFO_BAT_BELOW_LOW)));
    KCHECK_EQ(b.state, HWINFO_POWER_STATE_DISCHARGING);
    KCHECK_EQ(b.percent, 800);
    KCHECK_EQ(b.minutes, 1600);                 /* 40 Wh at 1.5 W: 26 h 40 min */
    KCHECK_EQ(b.remaining_mwh, 40000);
    KCHECK_EQ(b.full_mwh, 50000);
    KCHECK_EQ(b.design_mwh, 60000);
    KCHECK_EQ(b.wear, 166);                     /* 10 of 60 Wh gone: 16.6 % */
    KCHECK_EQ(b.cycles, 42);
    KCHECK_EQ(b.rate_mw, 1500);
    KCHECK_EQ(b.voltage_mv, 11800);
    KCHECK_EQ(b.design_voltage_mv, 11400);

    /* Charging: the time to full. */
    r = raw_mw(2, 2500, 40000);
    battery_compute(&r, true, &b);
    KCHECK_EQ(b.state, HWINFO_POWER_STATE_CHARGING);
    KCHECK(b.flags & HWINFO_BAT_CHARGING);
    KCHECK_EQ(b.minutes, 240);                  /* 10 Wh at 2.5 W */
    /* Neither bit: full when nearly full, else plugged in but held. */
    r = raw_mw(0, 0, 49800);
    battery_compute(&r, true, &b);
    KCHECK_EQ(b.state, HWINFO_POWER_STATE_FULL);
    KCHECK_EQ(b.minutes, UNKNOWN);
    r = raw_mw(0, 0, 30000);
    battery_compute(&r, true, &b);
    KCHECK_EQ(b.state, HWINFO_POWER_STATE_IDLE);    /* a charge limit at 60 % */
    /* More than full: 100 %. No battery in the slot: nothing. */
    r = raw_mw(2, 100, 52000);
    battery_compute(&r, true, &b);
    KCHECK_EQ(b.percent, 1000);
    KCHECK_EQ(b.minutes, 0);
    r.present = false;
    battery_compute(&r, true, &b);
    KCHECK_EQ(b.flags, 0);
    KCHECK_EQ(b.state, HWINFO_POWER_STATE_NONE);
    KCHECK_EQ(b.percent, UNKNOWN);
}

KTEST(battery_model_converts_mah_and_keeps_ratios_without_a_voltage)
{
    struct hwinfo_battery b;
    struct battery_raw r = raw_mw(1, 900, 1800);
    r.unit = 1;                                 /* mA, mAh */
    r.design = 4000;
    r.full = 3600;
    r.low = 100;
    r.warning = 200;
    battery_compute(&r, false, &b);
    KCHECK(b.flags & HWINFO_BAT_UNIT_MA);
    KCHECK_EQ(b.percent, 500);
    KCHECK_EQ(b.minutes, 120);
    KCHECK_EQ(b.remaining_mwh, 20520);          /* 1800 mAh x 11.4 V */
    KCHECK_EQ(b.full_mwh, 41040);
    KCHECK_EQ(b.design_mwh, 45600);
    KCHECK_EQ(b.rate_mw, 10260);
    KCHECK_EQ(b.low_mwh, 1140);
    KCHECK_EQ(b.wear, 100);
    /* No design voltage: the present one. */
    r.design_voltage = UNKNOWN;
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.remaining_mwh, 1800u * 11800u / 1000u);
    /* No voltage at all: the energies are unknown, the ratios are not. */
    r.voltage = UNKNOWN;
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.remaining_mwh, UNKNOWN);
    KCHECK_EQ(b.full_mwh, UNKNOWN);
    KCHECK_EQ(b.rate_mw, UNKNOWN);
    KCHECK_EQ(b.percent, 500);
    KCHECK_EQ(b.minutes, 120);
    KCHECK_EQ(b.wear, 100);
}

KTEST(battery_model_handles_unknown_values_and_a_rate_of_zero)
{
    struct hwinfo_battery b;
    /* A rate of 0 while discharging: no time left, not a division by 0. */
    struct battery_raw r = raw_mw(1, 0, 40000);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.minutes, UNKNOWN);
    KCHECK_EQ(b.percent, 800);
    /* An unknown rate. */
    r = raw_mw(1, UNKNOWN, 40000);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.minutes, UNKNOWN);
    KCHECK_EQ(b.rate_mw, UNKNOWN);
    /* A negative rate (firmware that signs the discharge): its size. */
    r = raw_mw(1, (uint32_t)-3000, 30000);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.rate_mw, 3000);
    KCHECK_EQ(b.minutes, 600);
    /* The most negative 32-bit rate: no overflow (it was undefined
     * behaviour before G6), a magnitude of 2^31 mW - 0 minutes left. */
    r = raw_mw(1, 0x80000000u, 30000);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.rate_mw, 0x80000000u);
    KCHECK_EQ(b.minutes, 0);
    /* 0x9C40 mW is a real 40 W, not a negative 16-bit number. */
    r = raw_mw(1, 40000, 40000);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.rate_mw, 40000);
    KCHECK_EQ(b.minutes, 60);
    /* An unknown remaining capacity: no percentage, no time. */
    r = raw_mw(1, 1500, UNKNOWN);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.percent, UNKNOWN);
    KCHECK_EQ(b.minutes, UNKNOWN);
    KCHECK_EQ(b.remaining_mwh, UNKNOWN);
    /* An unknown (or 0) full charge: the design capacity instead; no wear. */
    r = raw_mw(1, 1500, 30000);
    r.full = UNKNOWN;
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.percent, 500);
    KCHECK_EQ(b.wear, UNKNOWN);
    r.full = 0;
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.percent, 500);
    /* Neither: no percentage. Unknown cycles stay unknown. */
    r.design = UNKNOWN;
    r.cycles = UNKNOWN;
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.percent, UNKNOWN);
    KCHECK_EQ(b.cycles, UNKNOWN);
    /* A time beyond 100 hours is not believed. */
    r = raw_mw(1, 1, 40000);
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.minutes, UNKNOWN);
    /* Info never read (_BIX and _BIF failed): still a state. */
    r = raw_mw(1, 1500, 40000);
    r.have_info = false;
    battery_compute(&r, false, &b);
    KCHECK_EQ(b.state, HWINFO_POWER_STATE_DISCHARGING);
    KCHECK_EQ(b.percent, UNKNOWN);
    KCHECK_EQ(b.minutes, 1600);
    KCHECK(!(b.flags & (HWINFO_BAT_BIX | HWINFO_BAT_BIF)));
}

KTEST(battery_model_flags_critical_and_the_low_level)
{
    struct hwinfo_battery b;
    struct battery_raw r = raw_mw(1 | 4, 1500, 20000);
    battery_compute(&r, false, &b);
    KCHECK(b.flags & HWINFO_BAT_CRITICAL);
    KCHECK(!(b.flags & HWINFO_BAT_BELOW_LOW));
    r = raw_mw(1, 1500, 1400);                  /* below its low level, 1500 */
    battery_compute(&r, false, &b);
    KCHECK(b.flags & HWINFO_BAT_BELOW_LOW);
    /* A "low" level above a tenth of the battery is not believed. */
    r = raw_mw(1, 1500, 5500);
    r.low = 6000;
    battery_compute(&r, false, &b);
    KCHECK(!(b.flags & HWINFO_BAT_BELOW_LOW));
}

KTEST(battery_model_parses_bix_and_bif_packages)
{
    static struct aml_result r;
    memset(&r, 0, sizeof r);
    r.value.type = AML_PACKAGE;
    r.value.length = 13;
    r.count = 13;
    static const uint32_t bif[9] = { 1, 5000, 4500, 1, 14800, 250, 120, 10, 10 };
    for (int i = 0; i < 9; i++) {
        r.elements[i].type = AML_INTEGER;
        r.elements[i].integer = bif[i];
    }
    static const char *const strings[4] = { "L20M4PC1  ", "123", "LiP", "SMP\x01" };
    for (int i = 0; i < 4; i++) {
        r.elements[9 + i].type = AML_STRING;
        strlcpy(r.elements[9 + i].string, strings[i], sizeof r.elements[0].string);
    }
    struct battery_raw raw;
    memset(&raw, 0, sizeof raw);
    KCHECK(battery_parse_info(&r, false, &raw));
    KCHECK(raw.have_info && !raw.bix);
    KCHECK_EQ(raw.unit, 1);
    KCHECK_EQ(raw.design, 5000);
    KCHECK_EQ(raw.full, 4500);
    KCHECK_EQ(raw.design_voltage, 14800);
    KCHECK_EQ(raw.warning, 250);
    KCHECK_EQ(raw.low, 120);
    KCHECK_EQ(raw.cycles, UNKNOWN);
    KCHECK_STR_EQ(raw.model, "L20M4PC1");       /* the padding trimmed */
    KCHECK_STR_EQ(raw.technology, "LiP");
    KCHECK_STR_EQ(raw.manufacturer, "SMP?");    /* printable only */
    /* As a _BIX it is too short. A string where a number goes: refused. */
    KCHECK(!battery_parse_info(&r, true, &raw));
    r.elements[2].type = AML_STRING;
    KCHECK(!battery_parse_info(&r, false, &raw));
    /* _BST */
    memset(&r, 0, sizeof r);
    r.value.type = AML_PACKAGE;
    r.value.length = r.count = 4;
    static const uint32_t bst[4] = { 2, 1200, 2000, 16000 };
    for (int i = 0; i < 4; i++) {
        r.elements[i].type = AML_INTEGER;
        r.elements[i].integer = bst[i];
    }
    KCHECK(battery_parse_status(&r, &raw));
    KCHECK_EQ(raw.state, 2);
    KCHECK_EQ(raw.remaining, 2000);
    r.value.length = r.count = 3;
    KCHECK(!battery_parse_status(&r, &raw));
    r.value.type = AML_INTEGER;
    KCHECK(!battery_parse_status(&r, &raw));
}

KTEST(battery_model_adds_two_batteries)
{
    struct hwinfo_power p;
    memset(&p, 0, sizeof p);
    p.battery_count = 2;
    struct battery_raw a = raw_mw(1, 1000, 40000), b = raw_mw(1, 2000, 10000);
    battery_compute(&a, false, &p.batteries[0]);
    battery_compute(&b, false, &p.batteries[1]);
    battery_total(&p);
    KCHECK_EQ(p.state, HWINFO_POWER_STATE_DISCHARGING);
    KCHECK_EQ(p.percent, 500);                  /* 50 of 100 Wh */
    KCHECK_EQ(p.minutes, 1000);                 /* 50 Wh at 3 W */
    /* One taken out: the other alone. */
    b.present = false;
    battery_compute(&b, false, &p.batteries[1]);
    battery_total(&p);
    KCHECK_EQ(p.percent, 800);
    KCHECK_EQ(p.minutes, 2400);
    /* None. */
    a.present = false;
    battery_compute(&a, false, &p.batteries[0]);
    battery_total(&p);
    KCHECK_EQ(p.state, HWINFO_POWER_STATE_NONE);
    KCHECK_EQ(p.percent, UNKNOWN);
}

/* ---- the low-battery policy ------------------------------------------------ */

static enum battery_action step(struct battery_policy *p, uint32_t percent, bool discharging,
                                uint64_t now)
{
    struct battery_input in = { true, percent, discharging, false };
    return battery_policy_step(p, &in, now);
}

KTEST(battery_policy_warns_once_at_each_level)
{
    struct battery_policy p;
    memset(&p, 0, sizeof p);
    uint64_t t = 1000;
    KCHECK_EQ(step(&p, 150, true, t), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 101, true, t), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 100, true, t), BATTERY_WARN);
    KCHECK_EQ(p.warning, HWINFO_POWER_WARN_LOW);
    KCHECK_EQ(p.sequence, 1);
    KCHECK_EQ(step(&p, 99, true, t), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 100, true, t), BATTERY_NOTHING);     /* wobbling: not again */
    KCHECK_EQ(step(&p, 105, true, t), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 100, true, t), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 60, true, t), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 50, true, t), BATTERY_WARN);
    KCHECK_EQ(p.warning, HWINFO_POWER_WARN_VERY_LOW);
    KCHECK_EQ(p.sequence, 2);
    KCHECK_EQ(step(&p, 30, true, t), BATTERY_NOTHING);
    /* 2 %: seen once, then again 3 s later: shut down, once. */
    KCHECK_EQ(step(&p, 20, true, t), BATTERY_CONFIRM);
    KCHECK_EQ(step(&p, 20, true, t + 1000), BATTERY_CONFIRM);
    KCHECK_EQ(step(&p, 19, true, t + BATTERY_CONFIRM_MS), BATTERY_SHUT_DOWN);
    KCHECK_EQ(p.warning, HWINFO_POWER_WARN_EMPTY);
    KCHECK_EQ(p.sequence, 3);
    KCHECK_EQ(step(&p, 18, true, t + 5000), BATTERY_NOTHING);
    KCHECK_EQ(p.sequence, 3);
}

KTEST(battery_policy_rearms_only_above_the_level)
{
    struct battery_policy p;
    memset(&p, 0, sizeof p);
    KCHECK_EQ(step(&p, 95, true, 10), BATTERY_WARN);
    KCHECK_EQ(step(&p, 110, true, 10), BATTERY_NOTHING);    /* 11.0 %: within the margin */
    KCHECK_EQ(step(&p, 100, true, 10), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 111, true, 10), BATTERY_NOTHING);    /* above: re-armed */
    KCHECK_EQ(step(&p, 100, true, 10), BATTERY_WARN);
    KCHECK_EQ(p.sequence, 2);
    /* Falling fast straight to 5 %: one warning, the urgent one. */
    memset(&p, 0, sizeof p);
    KCHECK_EQ(step(&p, 45, true, 10), BATTERY_WARN);
    KCHECK_EQ(p.warning, HWINFO_POWER_WARN_VERY_LOW);
    KCHECK_EQ(step(&p, 90, true, 10), BATTERY_NOTHING);
}

KTEST(battery_policy_charger_cancels_and_does_not_rewarn)
{
    struct battery_policy p;
    memset(&p, 0, sizeof p);
    KCHECK_EQ(step(&p, 80, true, 10), BATTERY_WARN);
    KCHECK_EQ(step(&p, 80, false, 10), BATTERY_CANCEL);     /* plugged in */
    KCHECK_EQ(p.warning, HWINFO_POWER_WARN_NONE);
    KCHECK_EQ(p.sequence, 2);
    KCHECK_EQ(step(&p, 82, false, 10), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 82, true, 10), BATTERY_NOTHING);     /* unplugged: not again */
    /* On AC nothing is ever done, even at 1 %. */
    KCHECK_EQ(step(&p, 10, false, 10), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 10, false, 10 + BATTERY_CONFIRM_MS), BATTERY_NOTHING);
    /* An empty reading, then the charger before the second: no shutdown. */
    KCHECK_EQ(step(&p, 15, true, 100), BATTERY_CONFIRM);
    KCHECK_EQ(step(&p, 15, false, 200), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 15, true, 100 + BATTERY_CONFIRM_MS), BATTERY_CONFIRM);
    /* One odd reading among good ones: no shutdown either. */
    memset(&p, 0, sizeof p);
    KCHECK_EQ(step(&p, 20, true, 100), BATTERY_CONFIRM);
    KCHECK_EQ(step(&p, 300, true, 2000), BATTERY_NOTHING);
    KCHECK_EQ(step(&p, 20, true, 100 + BATTERY_CONFIRM_MS), BATTERY_CONFIRM);
}

KTEST(battery_policy_critical_and_unknown)
{
    struct battery_policy p;
    memset(&p, 0, sizeof p);
    /* The firmware's critical flag (or its low level) at any percentage. */
    struct battery_input in = { true, 400, true, true };
    KCHECK_EQ(battery_policy_step(&p, &in, 50), BATTERY_CONFIRM);
    KCHECK_EQ(battery_policy_step(&p, &in, 50 + BATTERY_CONFIRM_MS), BATTERY_SHUT_DOWN);
    /* No percentage: no warnings; critical still counts. */
    memset(&p, 0, sizeof p);
    struct battery_input none = { false, 0, true, false };
    KCHECK_EQ(battery_policy_step(&p, &none, 50), BATTERY_NOTHING);
    KCHECK_EQ(p.sequence, 0);
    none.critical = true;
    KCHECK_EQ(battery_policy_step(&p, &none, 60), BATTERY_CONFIRM);
}

/* ---- on the test SSDT ------------------------------------------------------- */

static volatile uint32_t hook_calls, hook_reason;

static void hook(uint32_t reason)
{
    hook_reason = reason;
    __atomic_add_fetch(&hook_calls, 1, __ATOMIC_ACQ_REL);
}

/* Before each: a known state, the simulated EC attached at 80 %, the
 * shutdown replaced by the hook. False without the service (acpi=noaml,
 * or no test SSDT): the test then checks only that. */
static void cleanup(void);
static void cleanup_at_end(void *unused)
{
    (void)unused;
    cleanup();
}

/* The pretend battery and the shut-down hook, put back after the test
 * even when a check fails before its own cleanup() (ktest_at_end; audit
 * 13: a hook left set turns a later real shut-down into nothing, a
 * pretend battery left empty shuts the test machine down once the hook
 * goes). */
static bool setup(bool hold)
{
    if (!battery_running())
        return false;
    ktest_at_end_cancel(cleanup_at_end, NULL);
    if (!ktest_at_end(cleanup_at_end, NULL))
        return false;                   /* (no room: nothing set up) */
    ec_sim_detach();
    battery_test_hook(hook);
    battery_test_reset();
    battery_test_times(0, 0, 0, 300);
    hook_calls = 0;
    hook_reason = 0;
    if (ec_sim_attach() != 0)
        return false;
    battery_test_hold(hold);
    battery_test_refresh();
    return true;
}

static void cleanup(void)
{
    ktest_at_end_cancel(cleanup_at_end, NULL);
    ec_sim_detach();
    battery_test_hold(false);
    battery_test_reset();
    battery_test_times(0, 0, 0, 0);
    battery_test_refresh();
    battery_test_hook(NULL);
}

static struct hwinfo_power now_state(void)
{
    struct hwinfo_power p;
    battery_read(&p, true);
    return p;
}

/* Set the battery and read it (the thread held: this thread reads). */
static struct hwinfo_power at(uint32_t percent, bool ac)
{
    ec_sim_battery_percent(percent, ac);
    battery_test_refresh();
    return now_state();
}

static bool wait_hook(uint64_t ms)
{
    uint64_t end = timer_uptime_ms() + ms;
    while (timer_uptime_ms() < end) {
        if (__atomic_load_n(&hook_calls, __ATOMIC_ACQUIRE) > 0)
            return true;
        thread_sleep_ms(20);
    }
    return __atomic_load_n(&hook_calls, __ATOMIC_ACQUIRE) > 0;
}

KTEST(battery_service_reads_the_test_ssdt)
{
    struct hwinfo_power p;
    static uint8_t answer[sizeof(struct hwinfo_power)];
    /* An earlier test's EC may have gone without an event: read again. */
    battery_test_refresh();
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, false, answer), 0);
    memcpy(&p, answer, sizeof p);
    KCHECK_EQ(p.h.size, sizeof(struct hwinfo_power));
    KCHECK_EQ(p.h.version, 4);       /* 2: the processor's part; 3: its moment; 4: shutdown */
    if (!battery_running()) {
        /* acpi=noaml: no service, an empty answer; the policy calls refused. */
        KCHECK(!(p.flags & HWINFO_POWER_SERVICE));
        KCHECK_EQ(sys_power_policy(POWER_POLICY_LID, HWINFO_LID_NOTHING, 0, 0, 0),
                  (uint64_t)-ENODEV);
        return;
    }
    KCHECK(p.flags & HWINFO_POWER_SERVICE);
    KCHECK_EQ(p.battery_count, 1);
    KCHECK_STR_EQ(p.batteries[0].path, "\\_SB.KBAT");
    KCHECK(p.flags & HWINFO_POWER_AC_PRESENT);
    KCHECK(p.flags & HWINFO_POWER_LID_PRESENT);
    /* The SSDT's values without an EC: 80 %, discharging, unplugged. */
    KCHECK_EQ(p.percent, 800);
    KCHECK_EQ(p.state, HWINFO_POWER_STATE_DISCHARGING);
    KCHECK(!(p.flags & HWINFO_POWER_AC_ONLINE));
    KCHECK(p.flags & HWINFO_POWER_LID_OPEN);
    KCHECK_EQ(p.batteries[0].design_mwh, 60000);
    KCHECK_EQ(p.batteries[0].wear, 166);
    KCHECK_EQ(p.batteries[0].cycles, 0);
    KCHECK_STR_EQ(p.batteries[0].model, "KTEST-BAT");
    KCHECK_EQ(p.warning, HWINFO_POWER_WARN_NONE);
    KCHECK_EQ(p.warn_low, 10);
    KCHECK_EQ(p.warn_very_low, 5);
    KCHECK_EQ(p.shutdown_at, 2);
    KCHECK_EQ(p.lid_action, HWINFO_LID_SHUT_DOWN);
    /* The serial: root only. */
    KCHECK_STR_EQ(p.batteries[0].serial, "");
    KCHECK(p.h.flags & HWINFO_FLAG_MASKED);
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, answer), 0);
    memcpy(&p, answer, sizeof p);
    KCHECK_STR_EQ(p.batteries[0].serial, "0001");
    /* The policy calls check their arguments. */
    KCHECK_EQ(sys_power_policy(9, 0, 0, 0, 0), (uint64_t)-EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_LID, 7, 0, 0, 0), (uint64_t)-EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_BUTTON_CANCEL, 0, 1, 0, 0), (uint64_t)-EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_BUTTON_CANCEL, 0, 0, 0, 0), (uint64_t)-EALREADY);
}

KTEST(battery_levels_through_the_firmware_warn_once_and_shut_down)
{
    if (!setup(true))
        return;
    struct hwinfo_power p = at(50, false);
    uint64_t seq0 = p.warning_sequence;
    bool fine_at_50 = p.percent == 500 && p.warning == HWINFO_POWER_WARN_NONE &&
                      p.state == HWINFO_POWER_STATE_DISCHARGING && p.minutes == 100;
    p = at(10, false);
    bool low = p.warning == HWINFO_POWER_WARN_LOW && p.warning_sequence == seq0 + 1;
    p = at(9, false);
    bool once = p.warning_sequence == seq0 + 1;
    p = at(5, false);
    bool very_low = p.warning == HWINFO_POWER_WARN_VERY_LOW && p.warning_sequence == seq0 + 2;
    p = at(4, false);
    bool once_more = p.warning_sequence == seq0 + 2 && hook_calls == 0;
    /* The charger cancels, and nothing comes back on unplugging. */
    p = at(4, true);
    bool cancelled = p.warning == HWINFO_POWER_WARN_NONE && p.warning_sequence == seq0 + 3 &&
                     (p.flags & HWINFO_POWER_AC_ONLINE) &&
                     p.state == HWINFO_POWER_STATE_CHARGING;
    p = at(4, false);
    bool quiet = p.warning == HWINFO_POWER_WARN_NONE && p.warning_sequence == seq0 + 3;
    /* 2 % (below the SSDT's low level too): seen twice, then the shutdown. */
    p = at(2, false);
    bool not_yet = hook_calls == 0 && !(p.flags & HWINFO_POWER_SHUTTING_DOWN);
    thread_sleep_ms(400);
    battery_test_refresh();
    bool fired = wait_hook(1000);
    p = now_state();
    bool reason = hook_reason == HWINFO_POWER_REASON_BATTERY &&
                  p.shutdown_reason == HWINFO_POWER_REASON_BATTERY &&
                  (p.flags & HWINFO_POWER_SHUTTING_DOWN) && p.warning == HWINFO_POWER_WARN_EMPTY;
    battery_test_refresh();
    bool only_once = hook_calls == 1;
    cleanup();
    KCHECK(fine_at_50);
    KCHECK(low);
    KCHECK(once);
    KCHECK(very_low);
    KCHECK(once_more);
    KCHECK(cancelled);
    KCHECK(quiet);
    KCHECK(not_yet);
    KCHECK(fired);
    KCHECK(reason);
    KCHECK(only_once);
}

KTEST(battery_low_level_of_the_firmware_comes_first)
{
    if (!setup(true))
        return;
    /* 2.8 %: above 2 %, below the SSDT's low level (1500 mWh, 3 %). */
    ec_sim_set16(EC_SIM_BREM, 1400);
    ec_sim_event(EC_SIM_Q_BATTERY);
    battery_test_refresh();
    struct hwinfo_power p = now_state();
    bool below = (p.batteries[0].flags & HWINFO_BAT_BELOW_LOW) && p.percent == 28;
    thread_sleep_ms(400);
    battery_test_refresh();
    bool fired = wait_hook(1000) && hook_reason == HWINFO_POWER_REASON_BATTERY;
    cleanup();
    KCHECK(below);
    KCHECK(fired);
}

KTEST(battery_notify_wakes_the_service)
{
    if (!setup(false))
        return;
    /* The thread runs: an EC event (_Q50: Notify battery) is enough. */
    struct hwinfo_power before = now_state();
    ec_sim_set16(EC_SIM_BREM, 31000);
    ec_sim_event(EC_SIM_Q_BATTERY);
    uint64_t end = timer_uptime_ms() + 3000;
    struct hwinfo_power p = now_state();
    while (p.percent != 620 && timer_uptime_ms() < end) {
        thread_sleep_ms(20);
        p = now_state();
    }
    bool seen = p.percent == 620 && p.generation > before.generation &&
                p.events > before.events;
    ec_sim_set8(EC_SIM_ACIN, 1);
    ec_sim_event(EC_SIM_Q_AC);
    end = timer_uptime_ms() + 3000;
    while (!(now_state().flags & HWINFO_POWER_AC_ONLINE) && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    bool ac = (now_state().flags & HWINFO_POWER_AC_ONLINE) != 0;
    cleanup();
    KCHECK(seen);
    KCHECK(ac);
}

/* EC queries (battery_poke) read the battery at most once a second,
 * however many come (G6): a burst of 40 in 0.4 s costs one or two
 * readings, not 40. */
KTEST(battery_pokes_are_rate_limited)
{
    if (!setup(false))
        return;
    thread_sleep_ms(1100);                      /* past the last reading's second */
    struct hwinfo_power before = now_state();
    for (int i = 0; i < 40; i++) {
        battery_poke();
        thread_sleep_ms(10);
    }
    thread_sleep_ms(1300);                      /* the merged reading is due by now */
    struct hwinfo_power after = now_state();
    cleanup();                                  /* before any KCHECK can return */
    uint64_t readings = after.refreshes - before.refreshes;
    KCHECK(readings >= 1);
    KCHECK(readings <= 3);
    KCHECK(after.events >= before.events + 40);
}

KTEST(battery_lid_closed_briefly_does_nothing_held_shuts_down)
{
    if (!setup(false))
        return;
    uint32_t closes = now_state().lid_closes;
    /* Closed for less than the debounce (2 s), then open again. */
    ec_sim_lid(false);
    thread_sleep_ms(800);
    ec_sim_lid(true);
    thread_sleep_ms(2500);
    struct hwinfo_power p = now_state();
    bool bounce_ignored = hook_calls == 0 && p.lid_closes == closes + 1 &&
                          (p.flags & HWINFO_POWER_LID_OPEN);
    /* Closed and kept closed: the shutdown path, about 2 s later. */
    uint64_t start = timer_uptime_ms();
    ec_sim_lid(false);
    bool fired = wait_hook(5000);
    uint64_t took = timer_uptime_ms() - start;
    bool lid = hook_reason == HWINFO_POWER_REASON_LID &&
               now_state().shutdown_reason == HWINFO_POWER_REASON_LID;
    cleanup();
    KCHECK(bounce_ignored);
    KCHECK(fired);
    KCHECK(lid);
    KCHECK(took >= 1900 && took < 4500);
}

KTEST(battery_lid_set_to_do_nothing)
{
    if (!setup(false))
        return;
    int set = sys_power_policy(POWER_POLICY_LID, HWINFO_LID_NOTHING, 0, 0, 0);
    bool shown = now_state().lid_action == HWINFO_LID_NOTHING;
    ec_sim_lid(false);
    thread_sleep_ms(3000);
    bool nothing = hook_calls == 0 && !(now_state().flags & HWINFO_POWER_LID_OPEN);
    /* Back to shutting down: the next close counts. */
    ec_sim_lid(true);
    thread_sleep_ms(300);
    int back = sys_power_policy(POWER_POLICY_LID, HWINFO_LID_SHUT_DOWN, 0, 0, 0);
    ec_sim_lid(false);
    bool fired = wait_hook(5000) && hook_reason == HWINFO_POWER_REASON_LID;
    cleanup();
    KCHECK_EQ(set, 0);
    KCHECK(shown);
    KCHECK(nothing);
    KCHECK_EQ(back, 0);
    KCHECK(fired);
}

/* "Do nothing" set by root (this test's thread) while someone is logged
 * in holds for that login - and goes when it ends. (The full run once
 * failed here: an earlier test had left a person logged in, and the
 * setting was tied to the caller's uid, not to the login.) */
KTEST(battery_lid_do_nothing_holds_for_the_login_in_force)
{
    if (!setup(true))
        return;
    session_test_forget();
    session_test_login("ktuser", CRED_USER);
    int set = sys_power_policy(POWER_POLICY_LID, HWINFO_LID_NOTHING, 0, 0, 0);
    battery_test_refresh();
    bool holds = now_state().lid_action == HWINFO_LID_NOTHING;
    session_test_forget();              /* ktuser logs out */
    battery_test_refresh();
    bool gone = now_state().lid_action == HWINFO_LID_SHUT_DOWN;
    /* Set with nobody logged in, then someone logs in: not theirs. */
    int again = sys_power_policy(POWER_POLICY_LID, HWINFO_LID_NOTHING, 0, 0, 0);
    battery_test_refresh();
    bool nobody = now_state().lid_action == HWINFO_LID_NOTHING;
    session_test_login("ktuser", CRED_USER);
    battery_test_refresh();
    bool not_theirs = now_state().lid_action == HWINFO_LID_SHUT_DOWN;
    session_test_forget();
    cleanup();
    KCHECK_EQ(set, 0);
    KCHECK(holds);
    KCHECK(gone);
    KCHECK_EQ(again, 0);
    KCHECK(nobody);
    KCHECK(not_theirs);
}

KTEST(battery_power_button_asks_before_shutting_down)
{
    if (!setup(false))
        return;
    battery_test_times(0, 1500, 500, 300);
    /* Nobody shows the question (no desktop): it shuts down at once. */
    uint64_t seq = now_state().button_sequence;
    battery_power_button();
    struct hwinfo_power p = now_state();
    bool asking = p.button == HWINFO_POWER_BUTTON_ASKING && p.button_sequence == seq + 1 &&
                  p.button_seconds >= 1 && p.button_seconds <= 2 && hook_calls == 0;
    bool unanswered = wait_hook(2000) && hook_reason == HWINFO_POWER_REASON_BUTTON;

    /* Shown, then Cancel: nothing. */
    battery_test_reset();
    battery_test_hook(hook);
    hook_calls = 0;
    battery_power_button();
    int shown = sys_power_policy(POWER_POLICY_BUTTON_SHOWN, 0, 0, 0, 0);
    thread_sleep_ms(900);
    bool waits = hook_calls == 0;
    int cancel = sys_power_policy(POWER_POLICY_BUTTON_CANCEL, 0, 0, 0, 0);
    bool gone = now_state().button == HWINFO_POWER_BUTTON_NONE;
    thread_sleep_ms(1500);
    bool cancelled = hook_calls == 0;

    /* Shown, no answer: the time-out shuts down. */
    battery_power_button();
    sys_power_policy(POWER_POLICY_BUTTON_SHOWN, 0, 0, 0, 0);
    uint64_t start = timer_uptime_ms();
    bool timed_out = wait_hook(4000) && hook_reason == HWINFO_POWER_REASON_BUTTON;
    uint64_t took = timer_uptime_ms() - start;

    /* Pressed twice: at once. */
    battery_test_reset();
    battery_test_hook(hook);
    hook_calls = 0;
    battery_power_button();
    sys_power_policy(POWER_POLICY_BUTTON_SHOWN, 0, 0, 0, 0);
    battery_power_button();
    bool twice = hook_calls == 1 && hook_reason == HWINFO_POWER_REASON_BUTTON;
    cleanup();
    KCHECK(asking);
    KCHECK(unanswered);
    KCHECK_EQ(shown, 0);
    KCHECK(waits);
    KCHECK_EQ(cancel, 0);
    KCHECK(gone);
    KCHECK(cancelled);
    KCHECK(timed_out);
    KCHECK(took >= 1200);
    KCHECK(twice);
}

/*
 * The shutdown screen (shell/power.h): every shutdown holds "Shutting
 * down..." for 2 s at least (owner, 30 December 2026: it was 3 s), the
 * saving counting towards it - except an empty battery or heat, which
 * switch off as soon as everything is saved.
 */
KTEST(an_empty_battery_or_heat_does_not_hold_the_shutdown_screen)
{
    KCHECK_EQ(power_screen_hold_for(false), 2000u);
    KCHECK_EQ(power_screen_hold_for(true), 0u);
    KCHECK(battery_shutdown_urgent(HWINFO_POWER_REASON_BATTERY));
    KCHECK(battery_shutdown_urgent(HWINFO_POWER_REASON_THERMAL));
    KCHECK(!battery_shutdown_urgent(HWINFO_POWER_REASON_LID));
    KCHECK(!battery_shutdown_urgent(HWINFO_POWER_REASON_BUTTON));
}

/* A check that fails between setup() and cleanup() still has the pretend
 * battery taken away and the shut-down hook let go (ktest_at_end; audit
 * 13): the next test must find the real state. */
static bool inner_setup_ran;
static void fails_after_setup(struct ktest_context *ktest_ctx)
{
    inner_setup_ran = setup(false);
    KCHECK(inner_setup_ran && ec_sim_attached());
    KCHECK(false);                      /* the failure before cleanup() */
}

KTEST(battery_test_setup_is_put_back_after_a_failed_check)
{
    if (!battery_running())
        KSKIP("no battery service on this machine");
    inner_setup_ran = false;
    KCHECK(ktest_run_inner(fails_after_setup));
    KCHECK(inner_setup_ran);
    KCHECK(!ec_sim_attached());
}
