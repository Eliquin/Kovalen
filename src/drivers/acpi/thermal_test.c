/*
 * thermal_test.c - the firmware's temperatures, the device list and the
 * backlight (thermal.h), with the test SSDT (tests/acpi/ktest-ssdt.asl):
 * \_SB.KTS1, an INT3403 sensor whose _TMP the tests set and can make
 * fail; \_SB.KTS2, one without a _TMP; \_TZ.KTZ0, a thermal zone with a
 * _CRT; \_SB.KGFX.KLCD, a display with _BCL and _BQC.
 *
 * The reader's thread is held while a test changes the sensor, and each
 * test reads in its own thread (thermal_test_refresh), so nothing races.
 * With acpi=noaml (make test-noaml) there is no reader: every answer is
 * empty, and the system call still checks its arguments.
 */
#include "test/ktest.h"
#include "drivers/acpi/battery.h"
#include "drivers/acpi/thermal.h"
#include "drivers/acpi/aml.h"
#include "proc/syscall_hwinfo.h"
#include "drivers/acpi/acpi_report.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/errno.h"

#define KTS1 "\\_SB.KTS1"
#define KTS2 "\\_SB.KTS2"
#define KTZ0 "\\_TZ.KTZ0"
#define KTZ1 "\\_TZ.KTZ1"

/* KTS1's _TMP answers `decikelvin`, or fails. */
static bool set_sensor(uint64_t decikelvin, bool fail)
{
    uint64_t args[2] = { decikelvin, fail ? 1 : 0 };
    struct aml_result r;
    return acpi_aml_evaluate("\\_SB.KTST.STMP", args, 2, &r) == 0;
}

static struct hwinfo_thermal_sensor read_kts1(uint64_t decikelvin, bool fail)
{
    struct hwinfo_thermal_sensor s;
    memset(&s, 0, sizeof s);
    set_sensor(decikelvin, fail);
    thermal_test_refresh();
    thermal_test_sensor(KTS1, &s);
    return s;
}

KTEST(thermal_checks_values_and_names_without_the_firmware)
{
    /* The bounds: -50.0 C to 125.0 C, in tenths of a kelvin. */
    KCHECK(!thermal_value_ok(0));
    KCHECK(!thermal_value_ok(1999));
    KCHECK(!thermal_value_ok(HWINFO_THERMAL_MIN_DK - 1));
    KCHECK(thermal_value_ok(HWINFO_THERMAL_MIN_DK));
    KCHECK(thermal_value_ok(3132));                     /* the Legion's SEN1: 40.0 C */
    KCHECK(thermal_value_ok(HWINFO_THERMAL_MAX_DK));
    KCHECK(!thermal_value_ok(HWINFO_THERMAL_MAX_DK + 1));
    KCHECK(!thermal_value_ok(0xFFFFFFFFull));
    KCHECK(!thermal_value_ok(0x100000C3Cull));          /* 64-bit garbage */
    /* _STR: UTF-16LE (ACPI's Unicode()), or a plain string. */
    char name[32];
    static const uint8_t utf16[] = { 'C', 0, 'P', 0, 'U', 0, ' ', 0, 0xE9, 0, ' ', 0, 0, 0,
                                     'x', 0 };
    KCHECK(thermal_name_from_str(utf16, sizeof utf16, false, name, sizeof name));
    KCHECK_STR_EQ(name, "CPU ?");
    static const uint8_t spaces[] = { ' ', 0, ' ', 0, 'A', 0, ' ', 0 };
    KCHECK(thermal_name_from_str(spaces, sizeof spaces, false, name, sizeof name));
    KCHECK_STR_EQ(name, "A");
    static const uint8_t empty[] = { 0, 0, 'A', 0 };
    KCHECK(!thermal_name_from_str(empty, sizeof empty, false, name, sizeof name));
    KCHECK_STR_EQ(name, "");
    static const uint8_t odd[] = { 'A', 0, 'B' };       /* a half character: dropped */
    KCHECK(thermal_name_from_str(odd, sizeof odd, false, name, sizeof name));
    KCHECK_STR_EQ(name, "A");
    KCHECK(thermal_name_from_str((const uint8_t *)"Charger", 8, true, name, sizeof name));
    KCHECK_STR_EQ(name, "Charger");
    char tiny[4];
    KCHECK(thermal_name_from_str((const uint8_t *)"Charger", 8, true, tiny, sizeof tiny));
    KCHECK_STR_EQ(tiny, "Cha");
}

KTEST(thermal_reads_the_test_sensors_and_zone)
{
    struct hwinfo_thermal_sensor s;
    if (!thermal_running()) {
        /* acpi=noaml: no reader, nothing found. */
        KCHECK(!acpi_aml_running());
        KCHECK(!thermal_test_sensor(KTS1, &s));
        return;
    }
    thermal_test_hold(true);
    s = read_kts1(3132, false);
    KCHECK_EQ(s.kind, HWINFO_THERMAL_INT3403);
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    KCHECK(!(s.flags & (HWINFO_THERMAL_FAILED | HWINFO_THERMAL_BAD_VALUE |
                        HWINFO_THERMAL_NO_TMP)));
    KCHECK_EQ(s.current_dk, 3132);
    KCHECK_EQ(s.raw, 3132);
    KCHECK(s.reads >= 1);
    KCHECK(s.updated_ms > 0);
    /* Its name is the firmware's _STR (a Unicode buffer). */
    KCHECK(s.flags & HWINFO_THERMAL_NAMED);
    KCHECK_STR_EQ(s.name, "Test CPU sensor");
    KCHECK(!(s.flags & HWINFO_THERMAL_HAS_CRT));
    /* The second INT3403 has no _TMP: listed, never read, named by number. */
    KCHECK(thermal_test_sensor(KTS2, &s));
    KCHECK(s.flags & HWINFO_THERMAL_NO_TMP);
    KCHECK(!(s.flags & HWINFO_THERMAL_VALID));
    KCHECK(!(s.flags & HWINFO_THERMAL_NAMED));
    KCHECK_STR_EQ(s.name, "Sensor 2");
    KCHECK_EQ(s.current_dk, 0);
    KCHECK_EQ(s.reads, 0);
    /* The thermal zone: 45.0 C, critical at 100.0 C. */
    KCHECK(thermal_test_sensor(KTZ0, &s));
    KCHECK_EQ(s.kind, HWINFO_THERMAL_ZONE);
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    KCHECK_EQ(s.current_dk, 3182);
    KCHECK(s.flags & HWINFO_THERMAL_HAS_CRT);
    KCHECK_EQ(s.critical_dk, 3732);
    KCHECK_STR_EQ(s.name, "Zone KTZ0");
    /* A change shows on the next reading, with min and max since boot. */
    s = read_kts1(3300, false);
    KCHECK_EQ(s.current_dk, 3300);
    KCHECK(s.max_dk >= 3300);
    KCHECK(s.min_dk <= 3132);
    set_sensor(3132, false);
    thermal_test_refresh();
    thermal_test_hold(false);
}

KTEST(thermal_refuses_impossible_values)
{
    if (!thermal_running())
        return;
    thermal_test_hold(true);
    struct hwinfo_thermal_sensor s = read_kts1(3132, false);
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    uint32_t min = s.min_dk, max = s.max_dk;
    /* 0 (an EC not up yet), below -50 C, above 125 C, all ones: no
     * reading - the last good value stays, min and max don't move. (QEMU's
     * DSDT is revision 1: AML integers are 32 bits here.) */
    static const uint64_t bad[] = { 0, 1, HWINFO_THERMAL_MIN_DK - 1, HWINFO_THERMAL_MAX_DK + 1,
                                    0xFFFFFFFF };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        s = read_kts1(bad[i], false);
        KCHECK(!(s.flags & HWINFO_THERMAL_VALID));
        KCHECK(s.flags & HWINFO_THERMAL_BAD_VALUE);
        KCHECK(!(s.flags & HWINFO_THERMAL_FAILED));
        KCHECK_EQ(s.current_dk, 3132);
        KCHECK_EQ(s.raw, (uint32_t)bad[i]);
        KCHECK_EQ(s.min_dk, min);
        KCHECK_EQ(s.max_dk, max);
    }
    /* The bounds themselves are temperatures. */
    s = read_kts1(HWINFO_THERMAL_MIN_DK, false);
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    KCHECK_EQ(s.min_dk, HWINFO_THERMAL_MIN_DK);
    s = read_kts1(HWINFO_THERMAL_MAX_DK, false);
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    KCHECK_EQ(s.max_dk, HWINFO_THERMAL_MAX_DK);
    s = read_kts1(3132, false);
    KCHECK(!(s.flags & HWINFO_THERMAL_BAD_VALUE));
    thermal_test_hold(false);
}

KTEST(thermal_failing_tmp_is_counted_not_fatal)
{
    if (!thermal_running())
        return;
    thermal_test_hold(true);
    struct hwinfo_thermal_sensor s = read_kts1(3132, false);
    uint32_t failures = s.failures;
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    /* The AML divides by zero: an error, counted; the kernel goes on. */
    s = read_kts1(3132, true);
    KCHECK(s.flags & HWINFO_THERMAL_FAILED);
    KCHECK(!(s.flags & HWINFO_THERMAL_VALID));
    KCHECK_EQ(s.failures, failures + 1);
    KCHECK_EQ(s.current_dk, 3132);                     /* the last good one, kept */
    s = read_kts1(3132, true);
    KCHECK_EQ(s.failures, failures + 2);
    acpi_aml_summary(&after);
    KCHECK(after.errors >= before.errors + 2);
    /* The others are read as before. */
    struct hwinfo_thermal_sensor zone;
    KCHECK(thermal_test_sensor(KTZ0, &zone));
    KCHECK(zone.flags & HWINFO_THERMAL_VALID);
    /* Mended: valid again at once (a forced read ignores the delay). */
    s = read_kts1(3150, false);
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    KCHECK(!(s.flags & HWINFO_THERMAL_FAILED));
    KCHECK_EQ(s.current_dk, 3150);
    set_sensor(3132, false);
    thermal_test_refresh();
    thermal_test_hold(false);
}

static const struct hwinfo_fw_device *find_device(const struct hwinfo_firmware *f,
                                                  const char *kind, const char *path)
{
    for (uint32_t i = 0; i < f->device_count && i < HWINFO_FW_DEVICES_MAX; i++)
        if (strcmp(f->devices[i].kind, kind) == 0 && strcmp(f->devices[i].path, path) == 0)
            return &f->devices[i];
    return NULL;
}

KTEST(thermal_hwinfo_answers_for_everyone)
{
    struct hwinfo_thermal *t = kzalloc(sizeof *t);
    struct hwinfo_firmware *f = kzalloc(sizeof *f);
    KCHECK(t != NULL && f != NULL);
    if (t == NULL || f == NULL) {
        kfree(t);
        kfree(f);
        return;
    }
    /* Not root: the same answers (nothing in them is root's). */
    KCHECK_EQ(hwinfo_fill(HWINFO_THERMAL, 0, false, t), 0);
    KCHECK_EQ(t->h.size, sizeof *t);
    KCHECK_EQ(t->h.version, 1);
    KCHECK_EQ(t->h.flags, 0);
    KCHECK_EQ(hwinfo_fill(HWINFO_FIRMWARE, 0, false, f), 0);
    KCHECK_EQ(f->h.size, sizeof *f);
    KCHECK_EQ(f->h.version, 1);
    KCHECK(f->event_count <= HWINFO_FW_EVENTS_MAX);
    if (!thermal_running()) {
        KCHECK(!(t->flags & HWINFO_THERMAL_SERVICE));
        KCHECK_EQ(t->count, 0);
        KCHECK_EQ(f->aml_state, HWINFO_AML_OFF);
        KCHECK_EQ(f->device_count, 0);
        KCHECK_EQ(f->backlight_flags, 0);
    } else {
        KCHECK(t->flags & HWINFO_THERMAL_SERVICE);
        KCHECK_EQ(t->count, 4);                         /* KTZ1, KTZ0, KTS1, KTS2 */
        KCHECK_EQ(t->poll_ms, HWINFO_THERMAL_POLL_MS);
        KCHECK(t->passes >= 1);
        KCHECK_EQ(f->aml_state, HWINFO_AML_RUNNING);
        KCHECK_EQ(f->aml_version, 0x20260930);
        KCHECK(f->objects > 50 && f->methods > 5);
        KCHECK_EQ(f->sci_irq, 9);
        /* The device list, as `acpi devices`. */
        KCHECK(f->flags & HWINFO_FW_DEVICES_READ);
        KCHECK(find_device(f, "battery", "\\_SB.KBAT") != NULL);
        KCHECK(find_device(f, "Intel thermal sensor", KTS1) != NULL);
        KCHECK(find_device(f, "Intel thermal sensor", KTS2) != NULL);
        KCHECK(find_device(f, "thermal zone", KTZ0) != NULL);
        KCHECK(find_device(f, "thermal zone", KTZ1) != NULL);
        KCHECK(find_device(f, "display backlight", "\\_SB.KGFX.KLCD") != NULL);
        /* The backlight: read, never set. */
        KCHECK_EQ(f->backlight_flags, HWINFO_BACKLIGHT_PRESENT | HWINFO_BACKLIGHT_LEVELS |
                                      HWINFO_BACKLIGHT_CURRENT);
        KCHECK_STR_EQ(f->backlight_path, "\\_SB.KGFX.KLCD");
        KCHECK_EQ(f->backlight_count, 11);
        KCHECK_EQ(f->backlight_ac, 80);
        KCHECK_EQ(f->backlight_battery, 50);
        KCHECK_EQ(f->backlight_min, 0);
        KCHECK_EQ(f->backlight_max, 100);
        KCHECK_EQ(f->backlight_current, 70);
        KCHECK_EQ(f->backlight_levels[0], 0);
        KCHECK_EQ(f->backlight_levels[10], 100);
        KCHECK_EQ(f->backlight_levels[11], 0);
        /* Events: oldest first, numbered. */
        for (uint32_t i = 1; i < f->event_count; i++)
            KCHECK(f->events[i].sequence > f->events[i - 1].sequence);
        if (f->event_count > 0)
            KCHECK_EQ(f->events[f->event_count - 1].sequence, f->event_sequence);
    }
    kfree(t);
    kfree(f);
    /* The system call checks its arguments: only user memory, no index,
     * nothing past the fifth, a size that holds the header. */
    struct hwinfo_header h;
    KCHECK_EQ(sys_hwinfo(HWINFO_THERMAL, (uint64_t)(uintptr_t)&h, sizeof h, 0, 0),
              (uint64_t)-EFAULT);
    KCHECK_EQ(sys_hwinfo(HWINFO_FIRMWARE, (uint64_t)(uintptr_t)&h, sizeof h, 0, 0),
              (uint64_t)-EFAULT);
    KCHECK_EQ(sys_hwinfo(HWINFO_THERMAL, 0x1000, sizeof h, 1, 0), (uint64_t)-EINVAL);
    KCHECK_EQ(sys_hwinfo(HWINFO_FIRMWARE, 0x1000, sizeof h, 0, 1), (uint64_t)-EINVAL);
    KCHECK_EQ(sys_hwinfo(HWINFO_FIRMWARE, 0x1000, sizeof h - 1, 0, 0), (uint64_t)-EINVAL);
    KCHECK_EQ(sys_hwinfo(HWINFO_OP_COUNT, 0x1000, sizeof h, 0, 0), (uint64_t)-EINVAL);
}

/* ---- _CRT and _HOT (G6) ------------------------------------------------------- */

static uint32_t shutdown_calls, shutdown_reason;

static void shutdown_hook(uint32_t reason)
{
    shutdown_calls++;
    shutdown_reason = reason;
}

static bool set_zone(uint64_t decikelvin)
{
    struct aml_result r;
    return acpi_aml_evaluate("\\_SB.KTST.SZTM", &decikelvin, 1, &r) == 0;
}

/* Set KTZ1's temperature, read it once (this thread), give its entry. */
static struct hwinfo_thermal_sensor read_ktz1(uint64_t decikelvin)
{
    struct hwinfo_thermal_sensor s;
    memset(&s, 0, sizeof s);
    if (set_zone(decikelvin)) {
        thermal_test_refresh();
        thermal_test_sensor(KTZ1, &s);
    }
    return s;
}

/* The checks (a KCHECK that fails returns from here; the caller cleans up). */
static void critical_zone_checks(struct ktest_context *ktest_ctx)
{
    struct hwinfo_thermal_sensor s = read_ktz1(3132);          /* 40.0 C */
    KCHECK(s.flags & HWINFO_THERMAL_VALID);
    KCHECK(s.flags & HWINFO_THERMAL_HAS_CRT);
    KCHECK_EQ(s.critical_dk, 3682);
    KCHECK(!(s.flags & (HWINFO_THERMAL_HOT | HWINFO_THERMAL_CRITICAL)));
    /* _HOT (90 C): flagged, nothing else. */
    s = read_ktz1(3640);
    KCHECK(s.flags & HWINFO_THERMAL_HOT);
    KCHECK(!(s.flags & HWINFO_THERMAL_CRITICAL));
    KCHECK_EQ(shutdown_calls, 0);
    /* _CRT (95 C) once, then below: no shutdown, the count starts over. */
    s = read_ktz1(3690);
    KCHECK(s.flags & HWINFO_THERMAL_CRITICAL);
    KCHECK_EQ(shutdown_calls, 0);
    s = read_ktz1(3600);
    KCHECK(!(s.flags & HWINFO_THERMAL_CRITICAL));
    KCHECK(!(s.flags & HWINFO_THERMAL_HOT));
    s = read_ktz1(3690);
    KCHECK_EQ(shutdown_calls, 0);
    /* Twice in a row: the clean shutdown, once, for the right reason. */
    s = read_ktz1(3700);
    KCHECK_EQ(shutdown_calls, 1);
    KCHECK_EQ(shutdown_reason, HWINFO_POWER_REASON_THERMAL);
    struct hwinfo_power p;
    battery_read(&p, true);
    KCHECK(p.flags & HWINFO_POWER_SHUTTING_DOWN);
    KCHECK_EQ(p.shutdown_reason, HWINFO_POWER_REASON_THERMAL);
    /* A reading that is no temperature (over 125 C) is not counted. */
    s = read_ktz1(4500);
    KCHECK(s.flags & HWINFO_THERMAL_BAD_VALUE);
}

/*
 * K653: a _BQC read that fails because ACPICA is short of memory keeps the
 * last level, with its age. It used to come back as -EIO, which gave _BQC
 * up until the next boot: "not reported" from then on (once in a full run, right after a test that took
 * every page: "_BQC failed (AE_NO_MEMORY)", then the backlight flags 3 in
 * thermal_hwinfo_answers_for_everyone). acpi_os_test_fail_allocations
 * makes this thread's ACPICA allocations fail, as the page-cache test's
 * did for the thermal thread.
 */
KTEST(thermal_backlight_level_outlasts_a_read_without_memory)
{
    if (!thermal_running())
        return;
    struct hwinfo_firmware *f = kzalloc(sizeof *f);
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    thermal_test_hold(true);
    thermal_test_read_backlight();
    thermal_firmware_read(f);
    KCHECK(f->backlight_flags & HWINFO_BACKLIGHT_CURRENT);
    KCHECK_EQ(f->backlight_current, 70);
    KCHECK(f->backlight_age_ms < 1000);

    acpi_os_test_fail_allocations(true);
    struct aml_result r;
    int direct = acpi_aml_eval_safe("\\_SB.KGFX.KLCD._BQC", &r);
    thread_sleep_ms(30);                /* the kept level ages */
    thermal_test_read_backlight();
    acpi_os_test_fail_allocations(false);
    /* Not -EIO (the method failing) nor -EINVAL (a bad path): finding the
     * object already needs memory (AcpiGetHandle). */
    KCHECK_EQ(direct, -ENOMEM);
    thermal_firmware_read(f);
    KCHECK(f->backlight_flags & HWINFO_BACKLIGHT_CURRENT);
    KCHECK_EQ(f->backlight_current, 70);
    KCHECK(f->backlight_age_ms >= 30);

    /* With memory again: read, and fresh. */
    thermal_test_read_backlight();
    thermal_firmware_read(f);
    KCHECK(f->backlight_flags & HWINFO_BACKLIGHT_CURRENT);
    KCHECK_EQ(f->backlight_current, 70);
    KCHECK(f->backlight_age_ms < 30);
    thermal_test_hold(false);
    kfree(f);
}

/*
 * K653 review: a _BCM that ACPICA could not run for want of memory used to
 * give the firmware's brightness up until the next boot (bcm_failed). Now
 * the level waits to be tried again. (The test SSDT has no _BCM, but with
 * allocations failing, finding it already fails with -ENOMEM - the path
 * under test. Without them it is a real failure: given up.)
 */
KTEST(thermal_backlight_set_short_of_memory_is_tried_again)
{
    if (!thermal_running())
        return;
    thermal_test_hold(true);
    bool gave_up = true;
    acpi_os_test_fail_allocations(true);
    int32_t left = thermal_test_bcm_step(50, &gave_up);
    acpi_os_test_fail_allocations(false);
    KCHECK(!gave_up);
    KCHECK_EQ(left, 50);                /* waiting for the next pass */
    left = thermal_test_bcm_step(50, &gave_up);
    KCHECK(gave_up);                    /* no _BCM: a real failure */
    KCHECK_EQ(left, -1);
    thermal_test_hold(false);
}

/* K653 review: the allocation-failure hook is switched off by the KTEST
 * runner after every test (acpi_os_test_fail_allocations_left), so a test
 * that stops early can't leave its thread failing allocations. */
KTEST(acpi_allocation_failures_are_switched_off_after_a_test)
{
    KCHECK(!acpi_os_test_fail_allocations_left());
    acpi_os_test_fail_allocations(true);
    KCHECK(acpi_os_test_fail_allocations_left());
    KCHECK(!acpi_os_test_fail_allocations_left());
    if (!thermal_running())
        return;
    struct aml_result r;
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KGFX.KLCD._BQC", &r), 0);    /* works again */
}

/* K653 review: `acpi eval` says what an -ENOMEM is. */
KTEST(acpi_eval_says_when_acpi_is_short_of_memory)
{
    if (!thermal_running())
        return;
    char *text = NULL;
    size_t length = 0;
    acpi_os_test_fail_allocations(true);
    int rc = acpi_report(ACPI_REPORT_EVAL, "\\_SB.KGFX.KLCD._BQC", &text, &length);
    acpi_os_test_fail_allocations(false);
    KCHECK_EQ(rc, 0);
    KCHECK(text != NULL && strstr(text, "short of memory") != NULL);
    kfree(text);
}

/* A zone at its _CRT: one reading warns, the second in a row shuts the
 * machine down (through the power service's hook here); one reading below
 * in between starts the count again. _HOT only flags. */
KTEST(thermal_critical_zone_shuts_down_after_two_readings)
{
    if (!thermal_running() || !battery_running())
        return;
    thermal_test_hold(true);
    battery_test_reset();
    battery_test_hook(shutdown_hook);
    shutdown_calls = 0;
    shutdown_reason = 0;
    critical_zone_checks(ktest_ctx);
    read_ktz1(3132);
    battery_test_reset();
    battery_test_hook(NULL);
    thermal_test_hold(false);
}

KTEST(thermal_bcl_levels_as_percent_or_hardware_steps)
{
    /* Percentages, as ACPI says: the nearest; never 0 with a level above. */
    static const uint16_t percent[] = { 0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };
    KCHECK_EQ(thermal_bcl_level_for(percent, 11, 50), 50);
    KCHECK_EQ(thermal_bcl_level_for(percent, 11, 54), 50);
    KCHECK_EQ(thermal_bcl_level_for(percent, 11, 0), 10);
    KCHECK_EQ(thermal_bcl_level_for(percent, 11, 100), 100);
    KCHECK_EQ(thermal_bcl_level_for(percent, 11, 250), 100);
    /* The hardware's own steps (0-255): a share of the highest. */
    static const uint16_t raw[] = { 0, 25, 51, 76, 102, 127, 153, 178, 204, 229, 255 };
    KCHECK_EQ(thermal_bcl_level_for(raw, 11, 50), 127);
    KCHECK_EQ(thermal_bcl_level_for(raw, 11, 100), 255);
    KCHECK_EQ(thermal_bcl_level_for(raw, 11, 10), 25);
    KCHECK_EQ(thermal_bcl_level_for(raw, 11, 0), 25);
    KCHECK_EQ(thermal_bcl_level_for(raw, 0, 50), 0);
}
