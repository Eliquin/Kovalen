/*
 * aml_test.c - the AML interpreter (ACPICA) on the test machine, with the
 * test SSDT (tests/acpi/ktest-ssdt.asl: a battery, an AC adapter, a lid
 * and an EC that the boot leaves alone).
 *
 * The EC tests attach Kovalen's EC driver (ec.c) to \_SB.KEC0 over a
 * simulated EC: the EC protocol on two "ports" in software, with 256
 * registers the test sets - what the battery methods then report, read
 * by the firmware's AML through the EmbeddedControl region, as on the
 * laptop.
 *
 * With the boot option acpi=noaml (make test-noaml) the interpreter must
 * be off and everything else as before: each test checks that instead.
 */
#include "test/ktest.h"
#include "drivers/acpi/aml.h"
#include "drivers/acpi/aml_internal.h"
#include "drivers/acpi/battery.h"
#include "drivers/acpi/ec_sim.h"
#include "drivers/acpi.h"
#include "drivers/pci.h"
#include "drivers/rtc.h"
#include "boot/boot_info.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "shell/acpi_cmds.h"
#include "fs/vfs.h"
#include "mm/kheap.h"

/* With acpi=noaml: the interpreter is off, the old power-off is ready. */
static bool aml_off_by_option(void)
{
    return boot_cmdline_has("acpi=noaml");
}

KTEST(aml_noaml_option_leaves_the_old_acpi_alone)
{
    struct aml_summary s;
    acpi_aml_summary(&s);
    uint16_t a, b;
    if (aml_off_by_option()) {
        KCHECK_EQ(s.state, AML_OFF);
        KCHECK(!acpi_aml_running());
        KCHECK(!acpi_aml_s5(&a, &b));
        struct aml_result r;
        KCHECK_EQ(acpi_aml_evaluate("\\_SB.KBAT._STA", NULL, 0, &r), (uint64_t)-ENODEV);
        KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KBAT._STA", &r), (uint64_t)-ENODEV);
    } else {
        KCHECK_EQ(s.state, AML_RUNNING);
    }
    /* Either way the table decoder's power-off is there (QEMU's \_S5). */
    KCHECK(acpi_table_s5(&a, &b));
    KCHECK(acpi_can_power_off());
}

KTEST(aml_starts_and_counts_the_namespace)
{
    if (aml_off_by_option())
        return;
    struct aml_summary s;
    acpi_aml_summary(&s);
    KCHECK_EQ(s.state, AML_RUNNING);
    KCHECK_EQ(s.version, 0x20260930);
    KCHECK(s.objects > 50);
    KCHECK(s.methods > 5);
    KCHECK(s.methods < s.objects);
    /* QEMU's SCI is on line 9, and ACPICA took it. */
    KCHECK_EQ(s.sci_irq, 9);
    /* \_S5 through the interpreter agrees with the table decoder. */
    uint16_t a, b, ta, tb;
    KCHECK(acpi_aml_s5(&a, &b));
    KCHECK(acpi_table_s5(&ta, &tb));
    KCHECK_EQ(a, ta);
    KCHECK_EQ(b & 7, tb);
}

/* An integer result of a safe evaluation. */
static int eval_integer(const char *path, uint64_t *value)
{
    struct aml_result r;
    int result = acpi_aml_eval_safe(path, &r);
    if (result != 0)
        return result;
    if (r.value.type != AML_INTEGER)
        return -EINVAL;
    *value = r.value.integer;
    return 0;
}

static bool package_integers(const struct aml_result *r, const uint64_t *want, size_t count)
{
    if (r->value.type != AML_PACKAGE || r->count < count)
        return false;
    for (size_t i = 0; i < count; i++)
        if (r->elements[i].type != AML_INTEGER || r->elements[i].integer != want[i])
            return false;
    return true;
}

KTEST(aml_reads_the_test_battery_adapter_and_lid)
{
    if (aml_off_by_option())
        return;
    uint64_t v = 0;
    KCHECK_EQ(eval_integer("\\_SB.KBAT._STA", &v), 0);
    KCHECK_EQ(v, 0x1F);
    struct aml_result r;
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KBAT._BST", &r), 0);
    static const uint64_t bst[] = { 1, 1500, 40000, 11400 };
    KCHECK(package_integers(&r, bst, 4));
    KCHECK_EQ(r.value.length, 4);
    char text[160];
    acpi_aml_result_text(&r, text, sizeof text);
    KCHECK_STR_EQ(text, "Package(4) { 0x1, 0x5DC, 0x9C40, 0x2C88 }");

    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KBAT._BIF", &r), 0);
    KCHECK_EQ(r.value.length, 13);
    static const uint64_t bif[] = { 0, 60000, 50000, 1, 11400, 3000, 1500 };
    KCHECK(package_integers(&r, bif, 7));
    KCHECK_EQ(r.elements[9].type, AML_STRING);
    KCHECK_STR_EQ(r.elements[9].string, "KTEST-BAT");
    KCHECK_STR_EQ(r.elements[12].string, "Kovalen");

    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KBAT._BIX", &r), 0);
    KCHECK_EQ(r.value.length, 21);
    static const uint64_t bix[] = { 1, 0, 60000, 50000, 1, 11400, 3000, 1500, 0 };
    KCHECK(package_integers(&r, bix, 9));

    KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), 0);
    KCHECK_EQ(v, 0);
    KCHECK_EQ(eval_integer("\\_SB.KLID._LID", &v), 0);
    KCHECK_EQ(v, 1);
    /* _HID: a string, and an EISA id (an integer) through the same call. */
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KAC0._HID", &r), 0);
    KCHECK_EQ(r.value.type, AML_STRING);
    KCHECK_STR_EQ(r.value.string, "ACPI0003");
    KCHECK_EQ(eval_integer("\\_SB.KBAT._HID", &v), 0);
    KCHECK_EQ(v, 0x0A0CD041);                   /* EisaId("PNP0C0A") */
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.NONE._STA", &r), (uint64_t)-ENOENT);
}

KTEST(aml_eval_allows_only_the_read_only_list)
{
    if (aml_off_by_option())
        return;
    static const char *const allowed[] = {
        "\\_SB.KBAT._STA", "\\_SB.KBAT._BST", "\\_SB.KBAT._BIF", "\\_SB.KBAT._BIX",
        "\\_SB.KAC0._PSR", "\\_SB.KLID._LID", "\\_SB.GFX0.LCD0._BCL", "\\_SB.GFX0.LCD0._BQC",
        "\\_TZ.TZ00._TMP", "\\_SB.KAC0._HID", "\\_SB.KBAT._UID", "\\_SB.PCI0._ADR",
        "\\_SB.PCI0._CRS", "_STA", "^_STA", "\\_SB.KTS1._STR", "\\_TZ.KTZ0._CRT",
    };
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++)
        KCHECK(acpi_aml_eval_allowed(allowed[i]));
    static const char *const refused[] = {
        "\\_SB.KTST.SPIN", "\\_SB.KTST.NTFY", "\\_SB.KTST.WLID", "\\_PTS", "\\_WAK",
        "\\_SB.KEC0._REG", "\\_SB.KEC0._Q50", "\\_TZ.FAN0._ON_", "\\_SB.KBAT.X_BST",
        "\\_SB.KBAT._BSTX", "\\_SB.KBAT._bst", "", "\\", "_ST", "\\_S5_", "\\_SB.KTST._PS3",
        "\\_SB.KTST.STMP", "\\_TZ.KTZ0._SCP", "\\_TZ.KTZ0._PSV", "\\_SB.KGFX.KLCD._BCM",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        KCHECK(!acpi_aml_eval_allowed(refused[i]));
    KCHECK(!acpi_aml_eval_allowed(NULL));
    struct aml_result r;
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KTST.SPIN", &r), (uint64_t)-EPERM);
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KTST.NTFY", &r), (uint64_t)-EPERM);
}

/* Wait (at most 3 s) for an event after `since` with this kind, value and
 * path. */
static bool wait_event(uint64_t since, enum aml_event_kind kind, uint32_t value,
                       const char *path)
{
    uint64_t deadline = timer_uptime_ms() + 3000;
    struct aml_event events[AML_EVENTS_KEPT];
    do {
        size_t n = acpi_aml_events(events, AML_EVENTS_KEPT);
        for (size_t i = 0; i < n; i++)
            if (events[i].sequence > since && events[i].kind == kind &&
                events[i].value == value && strcmp(events[i].path, path) == 0)
                return true;
        thread_sleep_ms(10);
    } while (timer_uptime_ms() < deadline);
    return false;
}

KTEST(aml_notify_reaches_the_kernels_handler)
{
    if (aml_off_by_option())
        return;
    struct aml_summary before;
    acpi_aml_summary(&before);
    uint64_t since = acpi_aml_event_sequence();
    uint64_t args[2] = { 3, 0x81 };
    struct aml_result r;
    KCHECK_EQ(acpi_aml_evaluate("\\_SB.KTST.NTFY", args, 2, &r), 0);
    KCHECK(wait_event(since, AML_EVENT_NOTIFY, 0x81, "\\_SB.KLID"));
    args[0] = 1;
    args[1] = 0x80;
    KCHECK_EQ(acpi_aml_evaluate("\\_SB.KTST.NTFY", args, 2, &r), 0);
    KCHECK(wait_event(since, AML_EVENT_NOTIFY, 0x80, "\\_SB.KBAT"));
    struct aml_summary after;
    acpi_aml_summary(&after);
    KCHECK(after.notifies >= before.notifies + 2);
    KCHECK_STR_EQ(acpi_aml_notify_meaning(0x80), "status changed");
}

/* ---- a simulated EC ------------------------------------------------------ */

struct sim_ec {
    struct spinlock lock;
    uint8_t ram[256];
    uint8_t status;
    enum { SIM_IDLE, SIM_READ_ADDRESS, SIM_WRITE_ADDRESS, SIM_WRITE_DATA } state;
    uint8_t address;
    uint8_t out;
    uint8_t pending_query;
    unsigned commands;
};

static uint8_t sim_read(void *context, uint16_t port)
{
    struct sim_ec *ec = context;
    uint64_t flags = spin_lock_irqsave(&ec->lock);
    uint8_t value;
    if (port == 0x66) {
        value = ec->status;
    } else {
        value = ec->out;
        ec->status &= (uint8_t)~0x01;           /* OBF read */
    }
    spin_unlock_irqrestore(&ec->lock, flags);
    return value;
}

static void sim_write(void *context, uint16_t port, uint8_t value)
{
    struct sim_ec *ec = context;
    uint64_t flags = spin_lock_irqsave(&ec->lock);
    if (port == 0x66) {
        ec->commands++;
        if (value == 0x80) {
            ec->state = SIM_READ_ADDRESS;
        } else if (value == 0x81) {
            ec->state = SIM_WRITE_ADDRESS;
        } else if (value == 0x84) {
            ec->out = ec->pending_query;
            ec->pending_query = 0;
            ec->status = (uint8_t)((ec->status | 0x01) & ~0x20);
            ec->state = SIM_IDLE;
        }
    } else if (ec->state == SIM_READ_ADDRESS) {
        ec->out = ec->ram[value];
        ec->status |= 0x01;
        ec->state = SIM_IDLE;
    } else if (ec->state == SIM_WRITE_ADDRESS) {
        ec->address = value;
        ec->state = SIM_WRITE_DATA;
    } else if (ec->state == SIM_WRITE_DATA) {
        ec->ram[ec->address] = value;
        ec->state = SIM_IDLE;
    }
    spin_unlock_irqrestore(&ec->lock, flags);
}

static void sim_set16(struct sim_ec *ec, uint8_t offset, uint16_t value)
{
    ec->ram[offset] = (uint8_t)value;
    ec->ram[offset + 1] = (uint8_t)(value >> 8);
}

static void sim_event(struct sim_ec *ec, uint8_t query)
{
    uint64_t flags = spin_lock_irqsave(&ec->lock);
    ec->pending_query = query;
    ec->status |= 0x20;                         /* SCI_EVT */
    spin_unlock_irqrestore(&ec->lock, flags);
}

static struct sim_ec sim = { .lock = SPINLOCK_INIT("sim ec") };
static const struct acpi_ec_io sim_io = { sim_read, sim_write, &sim };

KTEST(aml_ec_driver_reads_the_battery_as_the_firmware_does)
{
    if (aml_off_by_option()) {
        KCHECK_EQ(acpi_ec_test_attach("\\_SB.KEC0", &sim_io), (uint64_t)-ENODEV);
        return;
    }
    memset(sim.ram, 0, sizeof sim.ram);
    sim.status = 0;
    sim.state = SIM_IDLE;
    /* The EC's registers (ktest-ssdt.asl's ERAM field). */
    sim.ram[0x10] = 2;                          /* charging */
    sim_set16(&sim, 0x12, 2500);                /* rate */
    sim_set16(&sim, 0x14, 33333);               /* remaining */
    sim_set16(&sim, 0x16, 12000);               /* voltage */
    sim_set16(&sim, 0x18, 48000);               /* last full */
    sim.ram[0x1A] = 1;                          /* on AC */
    sim.ram[0x1B] = 0;                          /* lid closed */
    sim_set16(&sim, 0x1C, 77);                  /* cycles */

    struct aml_result r;
    KCHECK_EQ(acpi_aml_evaluate("\\_SB.KEC0.ECON", NULL, 0, &r), 0);
    KCHECK_EQ(r.value.integer, 0);              /* no EC handler yet */
    KCHECK_EQ(acpi_ec_test_attach("\\_SB.KEC0", &sim_io), 0);
    KCHECK_EQ(acpi_ec_test_attach("\\_SB.KEC0", &sim_io), (uint64_t)-EBUSY);
    /* Installing the handler ran the region's _REG: ECON = 1. */
    int ok = acpi_aml_evaluate("\\_SB.KEC0.ECON", NULL, 0, &r);
    if (ok != 0 || r.value.integer != 1) {
        acpi_ec_test_detach();
        KCHECK_EQ(ok, 0);
        KCHECK_EQ(r.value.integer, 1);
    }

    uint64_t timeouts = acpi_ec_timeouts();
    int bst = acpi_aml_eval_safe("\\_SB.KBAT._BST", &r);
    static const uint64_t want_bst[] = { 2, 2500, 33333, 12000 };
    bool bst_ok = bst == 0 && package_integers(&r, want_bst, 4);
    int bif = acpi_aml_eval_safe("\\_SB.KBAT._BIF", &r);
    bool bif_ok = bif == 0 && r.count >= 3 && r.elements[2].integer == 48000;
    int bix = acpi_aml_eval_safe("\\_SB.KBAT._BIX", &r);
    bool bix_ok = bix == 0 && r.count >= 9 && r.elements[3].integer == 48000 &&
                  r.elements[8].integer == 77;
    uint64_t psr = 9, lid = 9;
    int psr_result = eval_integer("\\_SB.KAC0._PSR", &psr);
    int lid_result = eval_integer("\\_SB.KLID._LID", &lid);
    /* AML writing the EC: the lid register through the region. */
    uint64_t one = 1;
    int wlid = acpi_aml_evaluate("\\_SB.KTST.WLID", &one, 1, &r);
    uint8_t written = sim.ram[0x1B];
    uint64_t lid_after = 9;
    eval_integer("\\_SB.KLID._LID", &lid_after);

    /* An EC event: query 0x50 runs _Q50, which notifies the battery. */
    uint64_t since = acpi_aml_event_sequence();
    sim_event(&sim, 0x50);
    acpi_ec_test_poll();
    bool query_seen = wait_event(since, AML_EVENT_EC_QUERY, 0x50, "\\_SB.KEC0");
    bool notify_seen = wait_event(since, AML_EVENT_NOTIFY, 0x80, "\\_SB.KBAT");
    sim_event(&sim, 0x52);
    acpi_ec_test_poll();
    bool lid_notify_seen = wait_event(since, AML_EVENT_NOTIFY, 0x80, "\\_SB.KLID");
    bool sci_evt_cleared = !(sim.status & 0x20);

    acpi_ec_test_detach();
    /* Removing the handler ran _REG again: ECON = 0, the defaults back. */
    KCHECK_EQ(acpi_aml_evaluate("\\_SB.KEC0.ECON", NULL, 0, &r), 0);
    KCHECK_EQ(r.value.integer, 0);
    KCHECK_EQ(acpi_aml_eval_safe("\\_SB.KBAT._BST", &r), 0);
    static const uint64_t default_bst[] = { 1, 1500, 40000, 11400 };
    KCHECK(package_integers(&r, default_bst, 4));

    KCHECK_EQ(bst, 0);
    KCHECK(bst_ok);
    KCHECK_EQ(bif, 0);
    KCHECK(bif_ok);
    KCHECK_EQ(bix, 0);
    KCHECK(bix_ok);
    KCHECK_EQ(psr_result, 0);
    KCHECK_EQ(psr, 1);
    KCHECK_EQ(lid_result, 0);
    KCHECK_EQ(lid, 0);
    KCHECK_EQ(wlid, 0);
    KCHECK_EQ(written, 1);
    KCHECK_EQ(lid_after, 1);
    KCHECK(query_seen);
    KCHECK(notify_seen);
    KCHECK(lid_notify_seen);
    KCHECK(sci_evt_cleared);
    KCHECK_EQ(acpi_ec_timeouts(), timeouts);
}

/* An EC that never answers: each access gives up after its time limit,
 * the AML method fails, and nothing else is harmed. */
static uint8_t dead_read(void *context, uint16_t port)
{
    (void)context;
    return port == 0x66 ? 0x02 : 0xFF;         /* IBF stuck */
}

static void dead_write(void *context, uint16_t port, uint8_t value)
{
    (void)context;
    (void)port;
    (void)value;
}

static const struct acpi_ec_io dead_io = { dead_read, dead_write, NULL };

KTEST(aml_ec_that_never_answers_fails_the_method_not_the_kernel)
{
    if (aml_off_by_option())
        return;
    /* The power service must not read the battery through it meanwhile
     * (each of its reads would wait 500 ms too, and this one with them). */
    battery_test_hold(true);
    if (acpi_ec_test_attach("\\_SB.KEC0", &dead_io) != 0) {
        battery_test_hold(false);
        KCHECK(false);
    }
    uint64_t timeouts = acpi_ec_timeouts();
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    uint64_t start = timer_uptime_ms();
    uint64_t v;
    int result = eval_integer("\\_SB.KAC0._PSR", &v);
    uint64_t took = timer_uptime_ms() - start;
    acpi_ec_test_detach();
    battery_test_hold(false);
    acpi_aml_summary(&after);
    KCHECK_EQ(result, (uint64_t)-EIO);
    KCHECK(acpi_ec_timeouts() > timeouts);
    KCHECK(after.errors > before.errors);
    KCHECK(took >= 400 && took < 3000);         /* one 500 ms step */
    /* And the interpreter carries on. */
    KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), 0);
    KCHECK_EQ(v, 0);
}

/* The EC circuit breaker (ec.c, G6): an EC that keeps timing out is
 * taken for hung after 3 timeouts in a row; then every access fails at
 * once (no 500 ms wait), until the pause is over and a probe finds it
 * answering again. */
static void breaker_checks(struct ktest_context *ktest_ctx)
{
    uint64_t trips0, fast0, trips1, fast1;
    acpi_ec_breaker_stats(&trips0, &fast0);
    uint64_t v;
    KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), 0);           /* works */

    /* Hung: the first three accesses wait out their 500 ms step each. */
    ec_sim_stall(true);
    uint64_t start = timer_uptime_ms();
    for (int i = 0; i < 3; i++)
        KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), (uint64_t)-EIO);
    KCHECK(timer_uptime_ms() - start >= 1200);
    acpi_ec_breaker_stats(&trips1, &fast1);
    KCHECK_EQ(trips1, trips0 + 1);
    /* Paused: at once, and the ports are not touched. */
    start = timer_uptime_ms();
    for (int i = 0; i < 20; i++)
        KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), (uint64_t)-EIO);
    KCHECK(timer_uptime_ms() - start < 2000);  /* 20 x 500 ms without it */
    acpi_ec_breaker_stats(&trips1, &fast1);
    KCHECK(fast1 >= fast0 + 20);

    /* Still hung after the pause: the probe times out once and the pause
     * starts again (one more trip, after one step - not three). */
    thread_sleep_ms(1600);
    start = timer_uptime_ms();
    KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), (uint64_t)-EIO);
    KCHECK(timer_uptime_ms() - start < 1200);
    acpi_ec_breaker_stats(&trips1, &fast1);
    KCHECK_EQ(trips1, trips0 + 2);

    /* It answers again: after the pause the probe works, and so does all. */
    ec_sim_stall(false);
    ec_sim_set8(EC_SIM_ACIN, 1);
    thread_sleep_ms(1600);
    KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), 0);
    KCHECK_EQ(v, 1);
    KCHECK_EQ(eval_integer("\\_SB.KAC0._PSR", &v), 0);
}

KTEST(aml_ec_circuit_breaker_fails_fast_then_recovers)
{
    if (aml_off_by_option())
        return;
    battery_test_hold(true);
    int err = ec_sim_attach();
    if (err == 0) {
        uint64_t old_pause = acpi_ec_test_breaker_ms(1500);
        breaker_checks(ktest_ctx);
        acpi_ec_test_breaker_ms(old_pause);
        ec_sim_stall(false);
        ec_sim_detach();
    }
    battery_test_hold(false);
    KCHECK_EQ(err, 0);
}

KTEST(aml_endless_loop_is_stopped_by_the_limit)
{
    if (aml_off_by_option())
        return;
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    uint64_t start = timer_uptime_ms();
    struct aml_result r;
    int result = acpi_aml_evaluate("\\_SB.KTST.SPIN", NULL, 0, &r);
    uint64_t took = timer_uptime_ms() - start;
    acpi_aml_summary(&after);
    KCHECK_EQ(result, (uint64_t)-EIO);
    KCHECK(took >= 4000 && took < 15000);       /* AML_LOOP_LIMIT_S = 5 */
    KCHECK(after.errors > before.errors);
    uint64_t v;
    KCHECK_EQ(eval_integer("\\_SB.KBAT._STA", &v), 0);
    KCHECK_EQ(v, 0x1F);
}

/*
 * K1053: which "forever" waits are cut. A thread runs firmware AML that
 * keeps the interpreter (KTST.HOLD: Stall in a loop) for 1.5 s, past a
 * forever limit shortened to 300 ms. A second evaluation must WAIT for
 * the interpreter, however long - before K1053 its wait was cut at the
 * limit and ACPICA ran it inside the interpreter beside the first
 * (AcpiExEnterInterpreter ignores the failure): two threads in the
 * namespace. The long wait is counted and logged, never given up. An
 * Acquire (Mutex, 0xFFFF) the AML asks for itself is still cut.
 */
struct aml_bg_eval {
    const char *path;
    uint64_t arg;
    volatile bool started;
    int result;
};

static int aml_bg_eval_main(void *argument)
{
    struct aml_bg_eval *job = argument;
    struct aml_result r;
    __atomic_store_n(&job->started, true, __ATOMIC_RELEASE);
    job->result = acpi_aml_evaluate(job->path, &job->arg, 1, &r);
    return 0;
}

/* Start `path`(arg) on its own thread and give it 100 ms to get into the
 * interpreter (it busy-waits or sleeps there far longer). */
static struct thread *aml_bg_start(struct aml_bg_eval *job)
{
    struct thread *t = thread_create("aml hold", aml_bg_eval_main, job);
    if (t == NULL)
        return NULL;
    uint64_t deadline = timer_uptime_ms() + 2000;
    while (!__atomic_load_n(&job->started, __ATOMIC_ACQUIRE) && timer_uptime_ms() < deadline)
        thread_sleep_ms(1);
    thread_sleep_ms(100);
    return t;
}

KTEST(aml_interpreter_lock_wait_is_never_cut)
{
    if (aml_off_by_option())
        return;
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    aml_os_test_forever_limit(300);
    struct aml_bg_eval job = { .path = "\\_SB.KTST.HOLD", .arg = 1500 };
    struct thread *t = aml_bg_start(&job);
    uint64_t start = timer_uptime_ms();
    uint64_t v = 0;
    int result = eval_integer("\\_SB.KBAT._STA", &v);
    uint64_t took = timer_uptime_ms() - start;
    if (t != NULL)
        thread_join(t);
    aml_os_test_forever_limit(0);
    acpi_aml_summary(&after);
    KCHECK(t != NULL);
    KCHECK_EQ(job.result, 0);
    KCHECK_EQ(result, 0);
    KCHECK_EQ(v, 0x1F);
    /* It waited for HOLD to end (~1.4 s more), not the 300 ms limit. */
    KCHECK(took >= 1000);
    KCHECK_EQ(after.waits_cut, before.waits_cut);
    KCHECK(after.internal_waits_long > before.internal_waits_long);
}

KTEST(aml_acquire_forever_is_still_cut)
{
    if (aml_off_by_option())
        return;
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    aml_os_test_forever_limit(300);
    struct aml_bg_eval job = { .path = "\\_SB.KTST.HMTX", .arg = 1500 };
    struct thread *t = aml_bg_start(&job);
    uint64_t start = timer_uptime_ms();
    struct aml_result r;
    int result = acpi_aml_evaluate("\\_SB.KTST.AMTX", NULL, 0, &r);
    uint64_t took = timer_uptime_ms() - start;
    if (t != NULL)
        thread_join(t);
    aml_os_test_forever_limit(0);
    acpi_aml_summary(&after);
    KCHECK(t != NULL);
    KCHECK_EQ(job.result, 0);
    KCHECK_EQ(result, 0);
    KCHECK_EQ(r.value.type, AML_INTEGER);
    KCHECK_EQ(r.value.integer, 1);              /* the Acquire timed out */
    KCHECK(took >= 250 && took < 1200);
    KCHECK(after.waits_cut > before.waits_cut);
    /* Free again: the same Acquire now succeeds. */
    KCHECK_EQ(acpi_aml_evaluate("\\_SB.KTST.AMTX", NULL, 0, &r), 0);
    KCHECK_EQ(r.value.integer, 0);
}

/*
 * K1056: AML's use of the port pairs the kernel shares. KTST.PCFR writes
 * CONFIG_ADDRESS (0xCF8), sleeps 2 ms, reads CONFIG_DATA (0xCFC); KTST.CMRD
 * does the same with the CMOS (0x70, 0x71). Meanwhile another thread uses
 * the pair through the kernel (pci_read32 of another device; the CMOS's
 * status A). Before K1056 the kernel's selector write landed between the
 * AML's two accesses and the AML read the other device's id, or status A
 * - now the AML's selector is a shadow and its data access is done whole
 * under the kernel's lock, so every answer is the one it asked for.
 */
struct port_hammer {
    const struct pci_device *dev;       /* NULL: hammer the CMOS instead */
    volatile bool stop;
    uint64_t rounds;
};

static int port_hammer_main(void *argument)
{
    struct port_hammer *h = argument;
    while (!__atomic_load_n(&h->stop, __ATOMIC_ACQUIRE)) {
        if (h->dev != NULL)
            (void)pci_read32(h->dev, 0);
        else
            (void)rtc_cmos_read(0x0A);
        h->rounds++;
        if (h->rounds % 64 == 0)
            thread_yield();
    }
    return 0;
}

KTEST(aml_shared_port_pairs_are_atomic_against_the_kernel)
{
    if (aml_off_by_option())
        return;
    const struct pci_device *host = NULL, *other = NULL;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->bus == 0 && d->slot == 0 && d->function == 0)
            host = d;
    }
    KCHECK(host != NULL);
    if (host == NULL)
        return;
    uint32_t host_id = pci_read32(host, 0);
    for (size_t i = 0; i < pci_device_count() && other == NULL; i++)
        if (pci_read32(pci_device_at(i), 0) != host_id)
            other = pci_device_at(i);
    KCHECK(other != NULL);
    if (other == NULL)
        return;
    struct aml_summary before, after;
    acpi_aml_summary(&before);

    /* PCI configuration: 0:0.0 offset 0 (vendor and device id). */
    struct port_hammer h = { .dev = other };
    struct thread *t = thread_create("pci hammer", port_hammer_main, &h);
    KCHECK(t != NULL);
    unsigned wrong = 0, rounds = 0;
    for (; rounds < 40; rounds++) {
        uint64_t address = 0x80000000u;             /* bus 0, device 0, function 0, reg 0 */
        struct aml_result r;
        if (acpi_aml_evaluate("\\_SB.KTST.PCFR", &address, 1, &r) != 0 ||
            r.value.type != AML_INTEGER || r.value.integer != host_id)
            wrong++;
    }
    __atomic_store_n(&h.stop, true, __ATOMIC_RELEASE);
    if (t != NULL)
        thread_join(t);
    KCHECK_EQ(wrong, 0);
    KCHECK(h.rounds > 0);

    /* CMOS: status B (0x0B) while the kernel reads status A (0x0A) - and
     * once with bit 7 (the NMI mask) set, which is never written. */
    uint8_t status_b = rtc_cmos_read(0x0B);
    KCHECK(status_b != rtc_cmos_read(0x0A));    /* so a mix-up shows */
    struct port_hammer c = { .dev = NULL };
    t = thread_create("cmos hammer", port_hammer_main, &c);
    KCHECK(t != NULL);
    wrong = 0;
    for (rounds = 0; rounds < 40; rounds++) {
        uint64_t index = rounds == 0 ? 0x8B : 0x0B;
        struct aml_result r;
        if (acpi_aml_evaluate("\\_SB.KTST.CMRD", &index, 1, &r) != 0 ||
            r.value.type != AML_INTEGER || r.value.integer != status_b)
            wrong++;
    }
    __atomic_store_n(&c.stop, true, __ATOMIC_RELEASE);
    if (t != NULL)
        thread_join(t);
    KCHECK_EQ(wrong, 0);
    KCHECK(c.rounds > 0);

    acpi_aml_summary(&after);
    /* Each PCFR: one address write, one data read; each CMRD likewise. */
    KCHECK(after.ports_emulated >= before.ports_emulated + 160);
    KCHECK_EQ(after.ports_refused, before.ports_refused);
    KCHECK(after.ports_nmi_mask_dropped >= before.ports_nmi_mask_dropped + 1);
}

struct tree_seen {
    long lines;
    bool bst, bat;
};

static void tree_line(const char *text, void *context)
{
    struct tree_seen *s = context;
    s->lines++;
    if (strcmp(text, "\\_SB.KBAT._BST  Method (0 arguments)") == 0)
        s->bst = true;
    if (strcmp(text, "\\_SB.KBAT  Device") == 0)
        s->bat = true;
}

KTEST(aml_tree_shows_the_namespace)
{
    if (aml_off_by_option()) {
        KCHECK_EQ(acpi_aml_tree(NULL, tree_line, NULL), (uint64_t)-ENODEV);
        return;
    }
    struct tree_seen s = { 0 };
    long n = acpi_aml_tree("\\_SB.KBAT", tree_line, &s);
    KCHECK(n >= 8);
    KCHECK_EQ(n, s.lines);
    KCHECK(s.bst);
    KCHECK(s.bat);
    struct tree_seen all = { 0 };
    struct aml_summary sum;
    acpi_aml_summary(&sum);
    long total = acpi_aml_tree(NULL, tree_line, &all);
    KCHECK(total > 50);
    KCHECK(all.bst && all.bat);
    KCHECK_EQ(acpi_aml_tree("\\_SB.NOPE", tree_line, &s), (uint64_t)-ENOENT);
}

struct devices_seen {
    long lines;
    bool battery, adapter, lid;
};

static void device_line(const char *text, void *context)
{
    struct devices_seen *s = context;
    s->lines++;
    if (strstr(text, "battery") == text && strstr(text, "\\_SB.KBAT") != NULL)
        s->battery = true;
    if (strstr(text, "AC adapter") == text && strstr(text, "\\_SB.KAC0") != NULL)
        s->adapter = true;
    if (strstr(text, "lid") == text && strstr(text, "\\_SB.KLID") != NULL)
        s->lid = true;
}

KTEST(aml_devices_lists_battery_charger_and_lid)
{
    struct devices_seen s = { 0 };
    long n = acpi_aml_devices(device_line, &s);
    if (aml_off_by_option()) {
        KCHECK_EQ(n, (uint64_t)-ENODEV);
        return;
    }
    KCHECK(n >= 3);
    KCHECK_EQ(n, s.lines);
    KCHECK(s.battery);
    KCHECK(s.adapter);
    KCHECK(s.lid);
}

/* 'acpi tree PATH > FILE' and 'acpi devices >> FILE': the text lands in
 * the file, none of it is lost, and >> adds to the end. */
KTEST(aml_acpi_command_writes_into_a_file)
{
    if (aml_off_by_option())
        return;
    const char *file = "/tmp/ktacpi.txt";
    vfs_unlink(file);
    cmd_acpi("tree \\_SB.KBAT > /tmp/ktacpi.txt");
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(file, 1 << 20, &data, &size), 0);
    bool has_bst = data != NULL && strstr(data, "\\_SB.KBAT._BST  Method (0 arguments)\n");
    bool has_count = data != NULL && strstr(data, " objects)\n");
    kfree(data);
    KCHECK(has_bst);
    KCHECK(has_count);
    size_t first = size;
    cmd_acpi("devices >> /tmp/ktacpi.txt");
    data = NULL;
    KCHECK_EQ(vfs_read_whole(file, 1 << 20, &data, &size), 0);
    bool kept = data != NULL && strstr(data, "\\_SB.KBAT._BST") != NULL;
    bool added = data != NULL && strstr(data, "\\_SB.KLID") != NULL;
    kfree(data);
    KCHECK(size > first);
    KCHECK(kept);
    KCHECK(added);
    /* The whole namespace: far more than any screen. */
    cmd_acpi("tree > /tmp/ktacpi.txt");
    data = NULL;
    KCHECK_EQ(vfs_read_whole(file, 8 << 20, &data, &size), 0);
    long lines = 0;
    for (size_t i = 0; i < size; i++)
        lines += ((char *)data)[i] == '\n';
    kfree(data);
    KCHECK(lines > 50);
    vfs_unlink(file);
}

/* 'acpi backlight' (K198): reads only. On the test machine: the test
 * SSDT's display with its 11 levels and no _BCM, QEMU's graphics card
 * listed, and no Intel GPU, so no registers are read. */
KTEST(aml_acpi_backlight_reports_without_changing_anything)
{
    if (aml_off_by_option())
        return;
    const char *file = "/tmp/ktbacklight.txt";
    vfs_unlink(file);
    cmd_acpi("backlight > /tmp/ktbacklight.txt");
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(file, 1 << 20, &data, &size), 0);
    const char *text = data != NULL ? data : "";
    KCHECK(strstr(text, "Display:        \\_SB.KGFX.KLCD\n") != NULL);
    KCHECK(strstr(text, "Levels (_BCL):  11, from 0 to 100 (on AC 80, on battery 50)\n") != NULL);
    KCHECK(strstr(text, "_BCM            missing\n") != NULL);
    KCHECK(strstr(text, "_BQC            exists (not run)\n") != NULL);
    KCHECK(strstr(text, "2. The graphics devices\n") != NULL);
    KCHECK(strstr(text, "(class 03.") != NULL);
    KCHECK(strstr(text, "No Intel GPU at 00:02.0.\n") != NULL);
    KCHECK(strstr(text, "4. What the brightness slider uses: software dimming\n") != NULL);
    kfree(data);
    vfs_unlink(file);
}
