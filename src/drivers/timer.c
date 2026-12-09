/*
 * timer.c - the clock and the tick.
 *
 * Two jobs that used to be one:
 *
 *  THE CLOCK  says how much time has passed since boot. It is READ from a
 *             counter that runs by itself - the CPU's time-stamp counter,
 *             the HPET or the ACPI PM timer - so it can't fall behind.
 *  THE TICK   is an interrupt every millisecond. It wakes threads whose
 *             deadline has come and ends time slices (sched.c), and that
 *             is all: it no longer keeps the time.
 *
 * WHY THEY WERE SPLIT (debt K46)
 * The clock used to be "the number of tick interrupts so far". Every
 * interrupt that didn't arrive was a millisecond lost for good - and they
 * do go missing: a CPU waiting for a lock with interrupts off can't take
 * one, and under emulation a host that is busy stops a virtual CPU for
 * milliseconds at a time. In one test run with 4 virtual CPUs the clock
 * gained 7.2 s while the real-time clock gained 14. Reading a counter
 * instead means a late interrupt only means a late wake-up, never a wrong
 * time.
 *
 * THE COUNTERS, BEST FIRST
 *
 *  1. The TSC (arch/x86_64/tsc.c): in the CPU, read in nanoseconds, 64
 *     bits. Used only if the CPU promises it is "invariant" (one fixed
 *     rate, never stopping). Its rate must be found: stated by CPUID or a
 *     hypervisor, or measured against one of the counters below (see
 *     CALIBRATION). Each CPU has its own; smp.c measures how far each is
 *     from the boot CPU's when the CPU starts.
 *  2. The HPET ("High Precision Event Timer"): a chip in the chipset since
 *     about 2005, at least 10 MHz, found through the ACPI table "HPET"
 *     and read from memory. One counter shared by all CPUs. Some laptops'
 *     firmware hides it; then
 *  3. the ACPI PM timer: 3,579,545 counts per second, 24 or 32 bits, read
 *     from an I/O port. Slow to read (about a microsecond), but there on
 *     every ACPI PC.
 *  4. Counting tick interrupts: the old way, the last resort when none of
 *     the above exists. The clock then loses time as before.
 *
 *  QEMU and KVM don't claim an invariant TSC unless asked to (+invtsc), so
 *  the clock is usually the HPET there; on the Legion 5 (Comet Lake) it is
 *  the TSC. The boot
 *  option "clock=tsc", "clock=hpet", "clock=pm" or "clock=ticks" forces a
 *  counter if it exists (for testing).
 *
 * READING THE CLOCK
 *     ns = base_ns + (counter - base_count) * ns_per_count
 * where ns_per_count is a fixed-point number with 32 bits of fraction
 * (timer_scale_factor) and the product is done in 128 bits. The three
 * values change only when the clock moves to another counter (at boot, or
 * if a CPU's TSC can't be measured - timer_clock_switch). Readers on other
 * CPUs then must never see half of the change, so they are guarded by a
 * sequence number: the writer makes it odd, changes the values, makes it
 * even; a reader who saw an odd number, or a different number after
 * reading, reads again (a "seqlock"). Finally the clock never returns
 * less than it returned before, on ANY CPU (clock_last_ns): what is left
 * of the difference between two CPUs' counters can only make the clock
 * stand still for a moment, never step back.
 *
 * NARROW COUNTERS
 * The PM timer has 24 bits (it wraps every 4.7 s), the HPET is read as
 * 32 bits (a lap of 43 s at 100 MHz, 5 minutes at 14 MHz), and the PIT's
 * channel 2 has 16 bits (55 ms). Each is widened to 64 bits by remembering
 * the last value seen: the new total is the old one plus the distance the
 * counter moved, taken modulo its size. The counter is read INSIDE a small
 * lock, so no CPU can come with a reading older than the one remembered
 * (which would look like a step of almost a whole lap). Whole laps between
 * two readings would be lost, so the clock must be read at least once a
 * lap - the tick reads it every millisecond. A counter that is not the
 * clock (read only by the tests and the calibration) just starts from
 * wherever it is.
 *
 * TWO POSSIBLE TICK SOURCES
 *
 *  - The PIT (Programmable Interval Timer), IRQ 0 every 1193 counts of its
 *    1,193,182 Hz crystal (about 1000 times a second). Intel chipsets may
 *    stop ("gate") its clock to save power, and then IRQ 0 never comes -
 *    which is what happened on the Lenovo Legion 5.
 *  - The boot CPU's local APIC timer (lapic.c), set to interrupt every
 *    millisecond. It counts at a speed nobody tells us, so it is measured
 *    first. On older CPUs it stops while the CPU sleeps deeply; CPUs that
 *    say "ARAT" (Always Running APIC Timer, CPUID leaf 6) promise it
 *    doesn't.
 *
 *  We use the local APIC timer when the CPU has ARAT or when there is no
 *  working PIT, and the PIT otherwise. Boot options "timer=pit" or
 *  "timer=lapic" force one. With several CPUs every CPU's own local APIC
 *  timer also ticks (smp.c), and each of them may wake threads.
 *
 * PRECISE EVENTS (v0.3)
 * A periodic tick alone rounds every wake-up up to the next millisecond:
 * a 500 us sleep took 1-2 ms. So each CPU's local APIC timer now runs in
 * ONE-SHOT mode: "interrupt me once, at this moment". It is armed for the
 * earlier of two things, and re-armed at every interrupt:
 *   - this CPU's next periodic tick (1 ms after the last one), if the CPU
 *     ticks - the tick stays, it ends time slices and runs the CPU's
 *     periodic chores (sched_local_tick, balancing, TSC_ADJUST checks);
 *   - the earliest deadline of the threads asleep on this CPU (sched.c
 *     keeps one sorted list per CPU and calls timer_event_request when a
 *     new earliest one appears).
 * A BUSY CPU keeps its tick: it ends time slices and does the balancing.
 * An IDLE CPU stops it (TICKLESS IDLE, below).
 *
 * Two one-shot modes, best first:
 *   TSC DEADLINE  the timer fires when this CPU's TSC reaches a value. Used
 *                 when the CPU has it, the TSC's rate is known and steady
 *                 (invariant, or a hypervisor's). No rounding through the
 *                 APIC timer's own measured rate.
 *   ONE-SHOT      the APIC timer counts down once from a number of its
 *                 counts (rate measured at boot, rounded up).
 * Both deadlines are given RELATIVE to now (delta * rate), so the per-CPU
 * TSC offsets (tsc.c) don't matter. Before a CPU trusts a mode it tests
 * it, with interrupts off: arm 100 us ahead and watch the interrupt
 * appear in the APIC's request register within 50 ms. A mode that doesn't
 * fire is logged once and the next is tried; the last resort is today's
 * periodic mode (every interrupt a tick, wake-ups rounded to the tick).
 * Boot options: "timer=nodeadline" skips TSC deadline, "timer=periodic"
 * keeps the old periodic mode. Without a usable local APIC (one CPU, or
 * the firmware turned it off) the PIT ticks and wake-ups are rounded to
 * the tick, as before.
 *
 * TICKLESS IDLE ("NO_HZ idle", PLAN.md K203)
 * With the tick every idle CPU woke 1000 times a second just to find
 * nothing to do, and the deep C-states (cpu_idle.c), worth entering only
 * for hundreds of microseconds, were cut short each time. So when a CPU
 * goes idle (timer_nohz_enter, from the idle loop with interrupts off),
 * its tick is STRETCHED: the next one is due NOHZ_MAX_NS (1 s, or a
 * quarter of a narrow clock counter's lap, see NARROW COUNTERS) after
 * its last tick, and the one-shot event is armed for that or for the
 * earliest sleeper on this CPU, whichever comes first. That is every
 * timer this CPU owns: sleeps, semaphore, mutex and wait-queue timeouts
 * all go through its timer list (sched.c), always on the CPU where the
 * thread blocked, so a deadline is never added to another CPU's list.
 * The governor then sees the real time to the next event. When the CPU
 * leaves its idle thread (timer_nohz_exit, from the switch) the tick is
 * due again one period later. The clock needs nothing: it is read from a
 * counter, so time is exact however long the CPU slept.
 * The stretched tick still comes once a second while a CPU idles and
 * runs the periodic chores (the lockup watchdog's heartbeat, TSC_ADJUST,
 * the safety nets); counting from the LAST tick, not from each idle
 * entry, guarantees it even for a CPU that wakes often for short work.
 * What used to wait for "every CPU's next tick" is sent with the
 * reschedule IPI to the CPUs whose tick is stopped (timer_kick_tickless):
 * a new power profile, a sensor request, and work for an idle CPU
 * (sched.c). An idle CPU checks those requests itself as it stops its
 * tick, after a full barrier, so a request can't slip between the two.
 * Not tickless: a CPU without one-shot events (periodic mode), the boot
 * CPU while the PIT ticks it, the clock of counted ticks (time would
 * stop), and boot option "nohz=off" (the periodic tick, as before).
 *
 * CALIBRATION (finding the TSC's rate, or the local APIC timer's)
 * Measured against the first reference that counts: the HPET, the PM
 * timer, or the PIT's channel 2 (free: it only drives the speaker). The
 * run is cut into CAL_WINDOWS windows of CAL_WINDOW_MS. Each boundary
 * reads the TSC, the reference, and the TSC again; the reference was read
 * somewhere between the two TSC readings, so the shortest of a few tries
 * is kept. Under emulation (QEMU without KVM especially) a virtual CPU may
 * be stopped in the middle of that, which shows as a long bracket, and
 * port reads are slow, so a single window can be far off. The result is
 * the rate over the whole run if both ends were read cleanly and it agrees
 * with the median window; otherwise the median window. A reference whose
 * windows mostly disagree is not trusted at all, and the next one is
 * tried. A rate that CPUID states exactly is preferred if it agrees with
 * the measurement within 0.5%. What was chosen goes to the boot log.
 */
#include "sched/profile.h"
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "boot/boot_info.h"
#include "drivers/acpi.h"
#include "drivers/timer.h"
#include "mm/vmm.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "sched/thread.h"
#include "drivers/sensors/sensors.h"    /* cpu_sensors_tick */
#include "arch/x86_64/cpu_power.h"      /* cpu_power_tick */

#define PIT_FREQUENCY 1193182ull
#define PIT_CHANNEL0  0x40      /* the counter connected to IRQ 0 */
#define PIT_CHANNEL2  0x42      /* the speaker's counter: free for measuring */
#define PIT_COMMAND   0x43
#define PIT_GATE_PORT 0x61      /* bit 0: channel 2 counts; bit 1: speaker on */

#define PM_TIMER_FREQUENCY 3579545ull

/* Rounded to the nearest whole number: 1193. */
#define PIT_DIVISOR   ((PIT_FREQUENCY + TIMER_HZ / 2) / TIMER_HZ)
_Static_assert(PIT_DIVISOR > 0 && PIT_DIVISOR <= 65535, "PIT divisor must fit in 16 bits");

#define NS_PER_SECOND 1000000000ull
#define NS_PER_MS     1000000ull

/* HPET registers (memory-mapped, 64 bits each). */
#define HPET_CAPABILITIES 0x000     /* bits 63-32: period in femtoseconds */
#define HPET_CONFIG       0x010     /* bit 0: the main counter runs        */
#define HPET_COUNTER      0x0F0
#define HPET_CAP_64BIT    (1ull << 13)
#define HPET_ENABLE       1ull
#define HPET_MAX_PERIOD   100000000ull  /* 100 ns = 10 MHz, the slowest allowed */
#define HPET_MAP_SIZE     1024

#define CAL_WINDOWS    5
#define CAL_WINDOW_MS  10
#define CAL_TRIES      8        /* readings per window boundary; the cleanest wins */

/*
 * "volatile" tells the compiler: this value changes behind your back (in an
 * interrupt), so always really read it from memory. A 64-bit read or write
 * is a single instruction on x86-64, so a reader never sees half a value.
 * It counts tick interrupts: the clock of last resort, and a statistic.
 */
static volatile uint64_t ticks;

static bool use_lapic;          /* the tick comes from the boot CPU's APIC timer */
static char description[96] = "PIT";

/* ------------------------------------------------ 128-bit arithmetic -- */

/* (high:low) / divisor with one `div` instruction. The quotient must fit
 * in 64 bits, i.e. high < divisor - checked, since otherwise the CPU
 * raises a divide error. */
static uint64_t div128(uint64_t high, uint64_t low, uint64_t divisor)
{
    if (divisor == 0 || high >= divisor)
        return 0;
    uint64_t quotient, remainder;
    __asm__ ("divq %4" : "=a"(quotient), "=d"(remainder) : "a"(low), "d"(high), "rm"(divisor));
    (void)remainder;
    return quotient;
}

uint64_t timer_muldiv(uint64_t a, uint64_t b, uint64_t c)
{
    unsigned __int128 product = (unsigned __int128)a * b;
    return div128((uint64_t)(product >> 64), (uint64_t)product, c);
}

uint64_t timer_scale_factor(uint64_t nanoseconds, uint64_t counts)
{
    /* (nanoseconds << 32) / counts, the shift done in 128 bits. */
    return div128(nanoseconds >> 32, nanoseconds << 32, counts);
}

uint64_t timer_scale(uint64_t counts, uint64_t factor)
{
    unsigned __int128 product = (unsigned __int128)counts * factor;
    return (uint64_t)(product >> 32);
}

/* -------------------------------------------- widening narrow counters -- */

struct wide_counter {
    uint64_t total;             /* low bits always equal the last raw value */
    uint64_t mask;              /* 0xFFFF, 0xFFFFFF or 0xFFFFFFFF */
    volatile uint32_t lock;
};

static void wide_start(struct wide_counter *w, uint64_t mask, uint64_t raw)
{
    w->mask = mask;
    w->total = raw & mask;
}

/* See NARROW COUNTERS at the top. Interrupts are off while the lock is
 * held (an interrupt reading the same clock would wait for itself). The
 * wait is bounded: in a crash report, with the lock held by a CPU that
 * was stopped, the reading is still given, just not remembered. */
static uint64_t wide_read(struct wide_counter *w, uint32_t (*raw)(void))
{
    uint64_t flags = irq_save();
    bool locked = false;
    for (unsigned spins = 0; spins < (1u << 22); spins++) {
        if (!__atomic_exchange_n(&w->lock, 1, __ATOMIC_ACQUIRE)) {
            locked = true;
            break;
        }
        cpu_relax();
    }
    uint64_t now = raw();
    uint64_t total = w->total + ((now - w->total) & w->mask);
    if (locked) {
        w->total = total;
        __atomic_store_n(&w->lock, 0, __ATOMIC_RELEASE);
    }
    irq_restore(flags);
    return total;
}

/* -------------------------------------------------------- the counters -- */

/* The HPET, if found (hpet_start). */
static volatile uint64_t *hpet_regs;
static bool hpet_64bit;
static uint64_t hpet_period_fs;
static struct wide_counter hpet_wide;

/* Always read as 32 bits and widened, even when the counter has 64: a
 * 64-bit read is two bus cycles on some chipsets, and the halves could
 * come from different moments (Linux reads it the same way). */
static uint32_t hpet_raw(void)
{
    return *(volatile uint32_t *)&hpet_regs[HPET_COUNTER / 8];
}

static uint64_t hpet_read(void)
{
    return wide_read(&hpet_wide, hpet_raw);
}

/* The PM timer (pm_start). */
static uint16_t pm_port;
static struct wide_counter pm_wide;

static uint32_t pm_raw(void)
{
    return inl(pm_port);
}

static uint64_t pm_read(void)
{
    return wide_read(&pm_wide, pm_raw);
}

/* The PIT's channel 2 (pit2_start): counts DOWN, so it is turned around.
 * The latch command and the two reads belong together: the lock in
 * wide_read keeps another CPU from coming in between. */
static struct wide_counter pit2_wide;

static uint32_t pit2_raw(void)
{
    outb(PIT_COMMAND, 0x80);            /* latch channel 2's count */
    uint32_t low = inb(PIT_CHANNEL2);
    uint32_t high = inb(PIT_CHANNEL2);
    return (0x10000 - (high << 8 | low)) & 0xFFFF;
}

static uint64_t pit2_read(void)
{
    return wide_read(&pit2_wide, pit2_raw);
}

/* Is the counter alive? It must change within a few thousand reads
 * (each read takes about a microsecond; the slowest clock here changes
 * every 0.84 us). A missing chip reads as a constant, usually all ones. */
static bool counter_moves(uint64_t (*read)(void))
{
    uint64_t first = read();
    int changes = 0;
    for (int i = 0; i < 20000 && changes < 3; i++) {
        uint64_t now = read();
        if (now != first) {
            changes++;
            first = now;
        }
    }
    return changes >= 3;
}

/* The ACPI table "HPET" says where its registers are: a "generic address"
 * at offset 40 (byte 0: 0 = memory, bytes 4-11: the address). */
static bool hpet_start(void)
{
    uint32_t length = 0;
    const uint8_t *table = acpi_table_map("HPET", &length);
    if (table == NULL)
        return false;
    uint64_t address = 0;
    bool memory = length >= 56 && table[40] == 0;
    if (memory)
        __builtin_memcpy(&address, table + 44, 8);
    acpi_table_unmap(table, length);
    if (!memory || address == 0 || (address & 7) != 0)
        return false;

    volatile uint64_t *regs = vmm_map_physical(address, HPET_MAP_SIZE, VMM_WRITE | VMM_UNCACHED);
    if (regs == NULL)
        return false;
    uint64_t capabilities = regs[HPET_CAPABILITIES / 8];
    uint64_t period = capabilities >> 32;
    /* A missing chip reads all ones; the standard says the period is
     * non-zero and at most 100 ns. */
    if (capabilities == UINT64_MAX || period == 0 || period > HPET_MAX_PERIOD) {
        vmm_unmap_physical((void *)regs, HPET_MAP_SIZE);
        return false;
    }
    /* Start the main counter if the firmware left it stopped. Only bit 0:
     * bit 1 ("legacy replacement") would take IRQ 0 away from the PIT,
     * and no comparator is armed, so nothing starts interrupting. */
    uint64_t config = regs[HPET_CONFIG / 8];
    if (!(config & HPET_ENABLE))
        regs[HPET_CONFIG / 8] = config | HPET_ENABLE;

    hpet_regs = regs;
    hpet_period_fs = period;
    hpet_64bit = (capabilities & HPET_CAP_64BIT) != 0;
    wide_start(&hpet_wide, 0xFFFFFFFFu, hpet_raw());
    if (!counter_moves(hpet_read)) {
        hpet_regs = NULL;
        vmm_unmap_physical((void *)regs, HPET_MAP_SIZE);
        return false;
    }
    return true;
}

static bool pm_start(void)
{
    bool wide = false;
    if (!acpi_pm_timer(&pm_port, &wide))
        return false;
    wide_start(&pm_wide, wide ? 0xFFFFFFFFu : 0xFFFFFFu, pm_raw());
    if (counter_moves(pm_read))
        return true;
    pm_port = 0;
    return false;
}

static bool pit2_start(void)
{
    /* Gate on, speaker off; mode 2 (rate generator), reload 65536. */
    outb(PIT_GATE_PORT, (uint8_t)((inb(PIT_GATE_PORT) & ~0x02) | 0x01));
    outb(PIT_COMMAND, 0xB4);
    outb(PIT_CHANNEL2, 0);
    outb(PIT_CHANNEL2, 0);
    wide_start(&pit2_wide, 0xFFFF, pit2_raw());
    return counter_moves(pit2_read);
}

/* --------------------------------------------------------- the clock -- */

struct clock_counter {
    const char *name;
    bool available;
    uint64_t factor;            /* ns per count, 32 fraction bits */
};

static struct clock_counter counters[TIMER_CLOCK_COUNT] = {
    [TIMER_CLOCK_TSC]   = { "TSC",          false, 0 },
    [TIMER_CLOCK_HPET]  = { "HPET",         false, 0 },
    [TIMER_CLOCK_PM]    = { "ACPI PM timer", false, 0 },
    /* Until timer_init, ticks are milliseconds (they are all 0 anyway). */
    [TIMER_CLOCK_TICKS] = { "tick count",   true,  NS_PER_MS << 32 },
};

static uint64_t tsc_hz;
static const char *tsc_rate_source = "unknown";
/* The same, short enough for HWINFO's 64-byte text (System Monitor's
 * "Clock:" line): the long one above is for the boot log. */
static char tsc_rate_summary[64] = "unknown";

/* Guarded by clock_seq (READING THE CLOCK, at the top). */
static volatile uint32_t clock_seq;
static volatile uint32_t clock_kind = TIMER_CLOCK_TICKS;
static volatile uint64_t clock_base_ns;
static volatile uint64_t clock_base_count;
static volatile uint64_t clock_factor = NS_PER_MS << 32;
static volatile uint64_t clock_last_ns;      /* the clock never returns less */
static volatile uint32_t clock_switch_lock;

static uint64_t counter_read(enum timer_clock clock)
{
    switch (clock) {
    case TIMER_CLOCK_TSC: {
        /* This CPU's counter plus its offset (tsc.h): both halves on the
         * same CPU, so no thread switch in between. */
        uint64_t flags = irq_save();
        uint64_t value = tsc_read_synced();
        irq_restore(flags);
        return value;
    }
    case TIMER_CLOCK_HPET:
        return hpet_regs != NULL ? hpet_read() : 0;
    case TIMER_CLOCK_PM:
        return pm_port != 0 ? pm_read() : 0;
    default:
        return ticks;
    }
}

uint64_t timer_uptime_ns(void)
{
    uint32_t kind;
    uint64_t base_ns, base_count, factor, count;
    /* The limit on retries only matters if the kernel crashed in the
     * middle of a switch: a crash report still gets a time. */
    for (unsigned tries = 0;; tries++) {
        uint32_t seq = __atomic_load_n(&clock_seq, __ATOMIC_ACQUIRE);
        if ((seq & 1) && tries < 1000000) {
            cpu_relax();
            continue;
        }
        kind = __atomic_load_n(&clock_kind, __ATOMIC_RELAXED);
        base_ns = __atomic_load_n(&clock_base_ns, __ATOMIC_RELAXED);
        base_count = __atomic_load_n(&clock_base_count, __ATOMIC_RELAXED);
        factor = __atomic_load_n(&clock_factor, __ATOMIC_RELAXED);
        count = counter_read((enum timer_clock)kind);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&clock_seq, __ATOMIC_RELAXED) == seq || tries >= 1000000)
            break;
    }
    /* A counter a hair behind the base (another CPU's TSC right after a
     * switch) counts as no time at all, not as 584 years. */
    uint64_t elapsed = (int64_t)(count - base_count) > 0 ? count - base_count : 0;
    uint64_t now = base_ns + timer_scale(elapsed, factor);

    uint64_t last = __atomic_load_n(&clock_last_ns, __ATOMIC_RELAXED);
    while (now > last) {
        if (__atomic_compare_exchange_n(&clock_last_ns, &last, now, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return now;
    }
    return last;
}

bool timer_clock_switch(enum timer_clock clock)
{
    if (clock >= TIMER_CLOCK_COUNT || !counters[clock].available || counters[clock].factor == 0)
        return false;
    uint64_t flags = irq_save();
    while (__atomic_exchange_n(&clock_switch_lock, 1, __ATOMIC_ACQUIRE))
        cpu_relax();
    /* The new counter starts where the old clock is now. */
    uint64_t now = timer_uptime_ns();
    uint64_t count = counter_read(clock);
    __atomic_store_n(&clock_seq, clock_seq + 1, __ATOMIC_RELEASE);     /* odd: changing */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&clock_kind, (uint32_t)clock, __ATOMIC_RELAXED);
    __atomic_store_n(&clock_base_ns, now, __ATOMIC_RELAXED);
    __atomic_store_n(&clock_base_count, count, __ATOMIC_RELAXED);
    __atomic_store_n(&clock_factor, counters[clock].factor, __ATOMIC_RELAXED);
    __atomic_store_n(&clock_seq, clock_seq + 1, __ATOMIC_RELEASE);     /* even: done */
    __atomic_store_n(&clock_switch_lock, 0, __ATOMIC_RELEASE);
    irq_restore(flags);
    return true;
}

enum timer_clock timer_clock_kind(void)
{
    return (enum timer_clock)__atomic_load_n(&clock_kind, __ATOMIC_RELAXED);
}

const char *timer_clock_name(enum timer_clock clock)
{
    return clock < TIMER_CLOCK_COUNT ? counters[clock].name : "?";
}

bool timer_clock_available(enum timer_clock clock)
{
    return clock < TIMER_CLOCK_COUNT && counters[clock].available;
}

uint64_t timer_clock_read_ns(enum timer_clock clock)
{
    if (!timer_clock_available(clock))
        return 0;
    return timer_scale(counter_read(clock), counters[clock].factor);
}

uint64_t timer_tsc_hz(void)
{
    return tsc_hz;
}

const char *timer_tsc_rate_summary(void)
{
    return tsc_rate_summary;
}

const char *timer_tsc_rate_source(void)
{
    return tsc_rate_source;
}

/* ------------------------------------------------------- calibration -- */

static void sort_u64(uint64_t *values, unsigned count)
{
    for (unsigned i = 1; i < count; i++)
        for (unsigned j = i; j > 0 && values[j - 1] > values[j]; j--) {
            uint64_t swap = values[j];
            values[j] = values[j - 1];
            values[j - 1] = swap;
        }
}

static uint64_t distance(uint64_t a, uint64_t b)
{
    return a > b ? a - b : b - a;
}

/* Parts per million of `base` that `part` is (saturating). */
static uint64_t ppm(uint64_t part, uint64_t base)
{
    if (base == 0)
        return UINT64_MAX;
    uint64_t result = timer_muldiv(part, 1000000, base);
    return result == 0 && part >= base ? UINT64_MAX : result;
}

uint64_t timer_calibration_result(const uint64_t *tsc, const uint64_t *ns, const uint64_t *bracket,
                                  unsigned points, uint32_t *spread_ppm, const char **method)
{
    enum { MAX_WINDOWS = 32 };
    *spread_ppm = UINT32_MAX;
    *method = "no usable window";
    if (points < 2 || points - 1 > MAX_WINDOWS)
        return 0;
    unsigned windows = points - 1;

    /* Each window's rate. A window whose two boundary readings were slow
     * (more than 0.1% of its length: the CPU was stopped mid-reading) is
     * left out, unless all are like that. */
    uint64_t clean[MAX_WINDOWS], all[MAX_WINDOWS];
    unsigned clean_count = 0, all_count = 0;
    for (unsigned i = 0; i < windows; i++) {
        uint64_t counts = tsc[i + 1] - tsc[i];
        uint64_t elapsed = ns[i + 1] - ns[i];
        if (elapsed == 0 || counts == 0 || (int64_t)counts < 0 || (int64_t)elapsed < 0)
            continue;
        uint64_t rate = timer_muldiv(counts, NS_PER_SECOND, elapsed);
        if (rate == 0)
            continue;
        all[all_count++] = rate;
        if (ppm((bracket[i] + bracket[i + 1]) / 2, counts) <= 1000)
            clean[clean_count++] = rate;
    }
    uint64_t *rates = clean_count > 0 ? clean : all;
    unsigned count = clean_count > 0 ? clean_count : all_count;
    if (count == 0)
        return 0;
    sort_u64(rates, count);
    uint64_t median = count % 2 ? rates[count / 2]
                                : rates[count / 2 - 1] + (rates[count / 2] - rates[count / 2 - 1]) / 2;

    /* How far the windows are from the median; a reference whose windows
     * mostly disagree by more than 1% is broken, not noisy. */
    uint64_t worst = 0;
    unsigned agreeing = 0;
    for (unsigned i = 0; i < count; i++) {
        uint64_t off = ppm(distance(rates[i], median), median);
        if (off > worst)
            worst = off;
        if (off <= 10000)
            agreeing++;
    }
    *spread_ppm = worst > UINT32_MAX ? UINT32_MAX : (uint32_t)worst;
    if (agreeing * 2 <= count)
        return 0;

    /* The whole run: far more precise (its length is all windows put
     * together), if both of its ends were read cleanly and it agrees with
     * the median. */
    uint64_t counts = tsc[points - 1] - tsc[0];
    uint64_t elapsed = ns[points - 1] - ns[0];
    if (elapsed != 0 && (int64_t)counts > 0 && (int64_t)elapsed > 0) {
        uint64_t whole = timer_muldiv(counts, NS_PER_SECOND, elapsed);
        uint64_t end_error = ppm((bracket[0] + bracket[points - 1]) / 2, counts);
        uint64_t allowed = worst > 1000 ? worst : 1000;
        if (whole != 0 && end_error <= 200 && ppm(distance(whole, median), median) <= allowed) {
            *method = "whole run";
            return whole;
        }
    }
    *method = "median window";
    return median;
}

/* The reference for calibrating: its reader and its rate (ns per count). */
static uint64_t (*ref_read)(void);
static uint64_t ref_factor;
static const char *ref_name;

static uint64_t ref_ns(void)
{
    return timer_scale(ref_read(), ref_factor);
}

static uint64_t ref_us(void)
{
    return ref_ns() / 1000;
}

/* One window boundary: the TSC and the reference at the same moment. */
static void calibration_point(uint64_t *tsc, uint64_t *ns, uint64_t *bracket)
{
    *bracket = UINT64_MAX;
    for (int i = 0; i < CAL_TRIES; i++) {
        uint64_t before = tsc_read_raw();
        uint64_t reference = ref_ns();
        uint64_t after = tsc_read_raw();
        if (after - before < *bracket) {
            *bracket = after - before;
            *tsc = before + (after - before) / 2;
            *ns = reference;
        }
    }
}

/* Measure the TSC against the current reference. 0 if it can't be done. */
static uint64_t measure_tsc(uint32_t *spread_ppm, const char **method)
{
    uint64_t tsc[CAL_WINDOWS + 1], ns[CAL_WINDOWS + 1], bracket[CAL_WINDOWS + 1];
    calibration_point(&tsc[0], &ns[0], &bracket[0]);
    for (int w = 1; w <= CAL_WINDOWS; w++) {
        /* Keep reading the reference (narrow counters must be read often)
         * until the window's time has passed; a guard against a reference
         * that stops in the middle. */
        uint64_t end = ns[w - 1] + CAL_WINDOW_MS * NS_PER_MS;
        uint64_t guard = 0;
        while (ref_ns() < end && ++guard < (1ull << 26))
            cpu_relax();
        if (guard >= (1ull << 26))
            return 0;
        calibration_point(&tsc[w], &ns[w], &bracket[w]);
    }
    return timer_calibration_result(tsc, ns, bracket, CAL_WINDOWS + 1, spread_ppm, method);
}

static void use_reference(const char *name, uint64_t (*read)(void), uint64_t factor)
{
    ref_name = name;
    ref_read = read;
    ref_factor = factor;
}

/* Find the TSC's rate; returns it (0 if unknown) and logs how. */
static uint64_t find_tsc_rate(bool have_hpet, bool have_pm, bool have_pit2)
{
    bool exact = false;
    const char *stated_how = NULL;
    uint64_t stated = tsc_cpuid_hz(&exact, &stated_how);

    uint64_t measured = 0;
    uint32_t spread = 0;
    const char *method = NULL;
    const char *against = NULL;
    struct { bool have; const char *name; uint64_t (*read)(void); uint64_t factor; } refs[] = {
        { have_hpet, "the HPET", hpet_read, counters[TIMER_CLOCK_HPET].factor },
        { have_pm, "the ACPI PM timer", pm_read, counters[TIMER_CLOCK_PM].factor },
        { have_pit2, "the PIT", pit2_read, timer_scale_factor(NS_PER_SECOND, PIT_FREQUENCY) },
    };
    for (unsigned i = 0; i < sizeof refs / sizeof refs[0] && measured == 0; i++) {
        if (!refs[i].have || refs[i].factor == 0)
            continue;
        use_reference(refs[i].name, refs[i].read, refs[i].factor);
        measured = measure_tsc(&spread, &method);
        if (measured != 0)
            against = refs[i].name;
        else
            klog_warn("Clock: measuring the TSC against %s gave no consistent answer "
                      "(windows %u ppm apart); trying the next clock", refs[i].name, spread);
    }

    static char source[96];
    if (measured != 0 && stated != 0 && exact &&
        ppm(distance(stated, measured), measured) <= 5000) {
        ksnprintf(source, sizeof source, "%s; measured against %s within %lu ppm",
                  stated_how, against, ppm(distance(stated, measured), measured));
        ksnprintf(tsc_rate_summary, sizeof tsc_rate_summary, "from CPUID; %s agrees within %lu ppm",
                  against, ppm(distance(stated, measured), measured));
        tsc_rate_source = source;
        return stated;
    }
    if (measured != 0) {
        ksnprintf(source, sizeof source, "measured against %s (%s, windows within %u ppm)",
                  against, method, spread);
        ksnprintf(tsc_rate_summary, sizeof tsc_rate_summary, "measured against %s, within %u ppm",
                  against, spread);
        if (stated != 0)
            klog_warn("Clock: the CPU says the TSC runs at %lu kHz, measured %lu kHz; "
                      "using the measurement", stated / 1000, measured / 1000);
        tsc_rate_source = source;
        return measured;
    }
    if (stated != 0) {
        tsc_rate_source = stated_how;
        ksnprintf(tsc_rate_summary, sizeof tsc_rate_summary, "%s", stated_how);
        return stated;
    }
    return 0;
}


/* ------------------------------------------------------ precise events -- */

enum event_mode {
    EVENT_NONE,             /* this CPU's local APIC timer is not used      */
    EVENT_PERIODIC,         /* the old way: every interrupt is a tick        */
    EVENT_ONE_SHOT,
    EVENT_TSC_DEADLINE,
};

static const char *const event_mode_names[] = {
    [EVENT_NONE] = "none", [EVENT_PERIODIC] = "periodic",
    [EVENT_ONE_SHOT] = "one-shot", [EVENT_TSC_DEADLINE] = "TSC deadline",
};

/* Each CPU's own; touched only by that CPU, with interrupts off (other
 * CPUs only read `mode` for logs and tests). */
struct cpu_events {
    uint8_t  mode;              /* enum event_mode                          */
    bool     started;
    bool     ticks;             /* this timer gives the CPU its tick         */
    bool     deadline_failed;   /* TSC deadline was tried and didn't fire    */
    bool     one_shot_failed;
    bool     deadline_lost;     /* TSC deadline stopped firing later on     */
    uint32_t watchdog_countdown;
    uint64_t next_tick_ns;      /* when the next tick is due                 */
    uint64_t armed_ns;          /* what the timer is armed for, or UINT64_MAX */
    volatile uint64_t last_event_ns;   /* its last interrupt (the watchdog) */
    uint32_t lost;              /* events found lost (timer_lapic_check)     */
    /* TICKLESS IDLE: the tick is stretched while this CPU idles. */
    volatile bool nohz;
    uint64_t last_tick_ns;      /* when its last tick ran                    */
    uint64_t nohz_since;
    /* Statistics (read by other CPUs as hints). */
    volatile uint64_t ticks_run;        /* ticks (the periodic part)         */
    volatile uint64_t nohz_entries;     /* times its tick was stopped        */
    volatile uint64_t nohz_ns;          /* time with its tick stopped        */
};
static struct cpu_events events[MAX_CPUS];

/* The longest one arming covers: a farther deadline is re-armed when this
 * runs out (it must fit the one-shot counter's 32 bits at any rate). */
#define EVENT_MAX_DELTA_NS  (1000ull * NS_PER_MS)
#define EVENT_TEST_DELAY_NS 100000ull           /* the self-test's event   */
#define EVENT_TEST_WAIT_NS  (50ull * NS_PER_MS) /* ...must fire within this */
/* THE WATCHDOG: a CPU whose timer stays silent this long is asked (by
 * another CPU's tick, with a reschedule IPI) to look at it; an event this
 * overdue that is not even pending was lost. */
#define EVENT_WATCHDOG_NS   (100ull * NS_PER_MS)
#define EVENT_LATE_NS       (50ull * NS_PER_MS)
#define EVENT_WATCHDOG_TICKS 64

/* TICKLESS IDLE (at the top): the longest an idle CPU goes without a
 * tick. */
#define NOHZ_MAX_NS         (1000ull * NS_PER_MS)
static bool nohz_off;                   /* boot option nohz=off             */

static bool cpu_has_hypervisor(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    return (ecx & (1u << 31)) != 0;
}

/* Arm this CPU's timer for `target` (clock ns), `now` being the time. */
static void event_program(struct cpu_events *e, uint64_t target, uint64_t now)
{
    uint64_t delta = target > now ? target - now : 0;
    if (delta > EVENT_MAX_DELTA_NS) {
        delta = EVENT_MAX_DELTA_NS;
        target = now + delta;
    }
    if (e->mode == EVENT_TSC_DEADLINE) {
        /* Rounded up: firing a hair early would only mean one more event. */
        uint64_t counts = timer_muldiv(delta, tsc_hz, NS_PER_SECOND) + 1;
        lapic_timer_arm_tsc(tsc_read_raw() + counts);
    } else {
        uint64_t per_ms = lapic_timer_counts_per_ms();
        uint64_t counts = timer_muldiv(delta, per_ms, NS_PER_MS) + 1;
        if (counts > 0xFFFFFFFFu)
            counts = 0xFFFFFFFFu;
        lapic_timer_arm_counts((uint32_t)counts);
    }
    e->armed_ns = target;
}

static void event_disarm(struct cpu_events *e)
{
    if (e->mode == EVENT_TSC_DEADLINE)
        lapic_timer_arm_tsc(0);
    else
        lapic_timer_arm_counts(0);
    e->armed_ns = UINT64_MAX;
}

/* Arm for the earlier of the next tick and the earliest sleeper here. */
static void event_rearm(struct cpu_events *e, uint32_t index, uint64_t now)
{
    uint64_t target = e->ticks ? e->next_tick_ns : UINT64_MAX;
    uint64_t wake = sched_next_wake_ns(index);
    if (wake < target)
        target = wake;
    if (target == UINT64_MAX)
        event_disarm(e);
    else
        event_program(e, target, now);
}

/* ------------------------------------------------------ tickless idle -- */

static bool event_mode_precise(const struct cpu_events *e)
{
    return e->mode == EVENT_ONE_SHOT || e->mode == EVENT_TSC_DEADLINE;
}

/* A clock counter's lap in ns, if it is narrow (0: 64 bits, no lap). */
static uint64_t clock_lap_ns(void)
{
    uint32_t kind = __atomic_load_n(&clock_kind, __ATOMIC_RELAXED);
    const struct wide_counter *w = kind == TIMER_CLOCK_HPET ? &hpet_wide
                                 : kind == TIMER_CLOCK_PM   ? &pm_wide : NULL;
    if (w == NULL || w->mask == 0 || w->mask >= 0xFFFFFFFFFFull)
        return 0;
    return timer_scale(w->mask + 1, counters[kind].factor);
}

uint64_t timer_nohz_max_ns(void)
{
    /* The clock must be read at least once a lap (NARROW COUNTERS): a
     * quarter of it leaves room for a late interrupt. */
    uint64_t lap = clock_lap_ns();
    uint64_t limit = lap != 0 && lap / 4 < NOHZ_MAX_NS ? lap / 4 : NOHZ_MAX_NS;
    return limit < TIMER_TICK_NS ? TIMER_TICK_NS : limit;
}

bool timer_nohz_enabled(void)
{
    return !nohz_off && __atomic_load_n(&clock_kind, __ATOMIC_RELAXED) != TIMER_CLOCK_TICKS;
}

/* May CPU `index` stop its tick? Not the boot CPU while the PIT ticks
 * it (the PIT can't be stopped), nor a CPU without one-shot events. */
static bool nohz_allowed(const struct cpu_events *e, uint32_t index)
{
    return timer_nohz_enabled() && e->started && e->ticks && event_mode_precise(e) &&
           (index != 0 || use_lapic);
}

void timer_nohz_enter(void)
{
    KASSERT(!interrupts_enabled());
    uint32_t index = this_cpu_index();
    if (index >= MAX_CPUS)
        return;
    struct cpu_events *e = &events[index];
    if (e->nohz || !nohz_allowed(e, index))
        return;
    uint64_t now = timer_uptime_ns();
    __atomic_store_n(&e->nohz, true, __ATOMIC_RELAXED);
    /* Pairs with timer_kick_tickless(): either the requester sees `nohz`
     * and sends the IPI, or we see its request here. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    cpu_sensors_tick();
    cpu_power_tick();
    e->nohz_since = now;
    e->nohz_entries++;
    /* Stretched: one NOHZ max after the last tick, never earlier than the
     * tick already due (a CPU that comes and goes still ticks). */
    uint64_t stretched = e->last_tick_ns + timer_nohz_max_ns();
    if (stretched > e->next_tick_ns)
        e->next_tick_ns = stretched;
    uint64_t target = e->next_tick_ns;
    uint64_t wake = sched_next_wake_ns(index);
    if (wake < target)
        target = wake;
    if (target != e->armed_ns)
        event_program(e, target, now);
}

void timer_nohz_exit(uint64_t now)
{
    uint32_t index = this_cpu_index();
    if (index >= MAX_CPUS)
        return;
    struct cpu_events *e = &events[index];
    if (!e->nohz)
        return;
    __atomic_store_n(&e->nohz, false, __ATOMIC_RELAXED);
    if (now > e->nohz_since)
        e->nohz_ns += now - e->nohz_since;
    if (e->next_tick_ns > now + TIMER_TICK_NS)
        e->next_tick_ns = now + TIMER_TICK_NS;
    if (e->armed_ns > e->next_tick_ns)
        event_program(e, e->next_tick_ns, now);
}

bool timer_nohz_somewhere(void)
{
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (((online >> i) & 1) && nohz_allowed(&events[i], i))
            return true;
    return false;
}

bool timer_tick_stopped(uint32_t index)
{
    return index < MAX_CPUS && __atomic_load_n(&events[index].nohz, __ATOMIC_RELAXED);
}

void timer_kick_tickless(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* the request, before `nohz` */
    uint64_t online = smp_online_cpus();
    uint32_t me = this_cpu_index();
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (i != me && (online & (1ull << i)) && timer_tick_stopped(i))
            smp_kick(i);
}

void timer_cpu_stats(uint32_t index, struct timer_cpu_stats *out)
{
    memset(out, 0, sizeof *out);
    if (index >= MAX_CPUS)
        return;
    const struct cpu_events *e = &events[index];
    out->ticks = e->ticks_run;
    out->nohz_entries = e->nohz_entries;
    out->nohz_ns = e->nohz_ns;
    out->stopped = e->nohz;
    out->tickless = nohz_allowed(e, index);
    if (out->stopped) {                 /* the stretch going on now */
        uint64_t since = __atomic_load_n(&e->nohz_since, __ATOMIC_RELAXED);
        uint64_t now = timer_uptime_ns();
        if (now > since && __atomic_load_n(&e->nohz, __ATOMIC_RELAXED))
            out->nohz_ns += now - since;
    }
}

/* Does `mode` fire on this CPU? Interrupts are off: the interrupt stays
 * pending in the request register, where we look for it. If it fires it
 * is left pending (it arrives as an early event once interrupts are on,
 * which is harmless); if not, the mode is switched off again. */
static bool event_mode_works(struct cpu_events *e, enum event_mode mode)
{
    e->mode = (uint8_t)mode;
    lapic_timer_set_mode(mode == EVENT_TSC_DEADLINE ? LAPIC_TIMER_TSC_DEADLINE
                                                    : LAPIC_TIMER_ONE_SHOT);
    uint64_t start = timer_uptime_ns();
    event_program(e, start + EVENT_TEST_DELAY_NS, start);
    uint64_t guard = 0;
    while (!lapic_timer_pending()) {
        if (timer_uptime_ns() - start > EVENT_TEST_WAIT_NS || ++guard > (1ull << 30)) {
            lapic_timer_stop();
            e->mode = EVENT_NONE;
            e->armed_ns = UINT64_MAX;
            return false;
        }
        cpu_relax();
    }
    e->armed_ns = UINT64_MAX;           /* fired */
    return true;
}

void timer_lapic_cpu_start(bool ticks)
{
    KASSERT(!interrupts_enabled());
    uint32_t index = this_cpu_index();
    KASSERT(index < MAX_CPUS);
    struct cpu_events *e = &events[index];
    e->ticks = ticks;
    if (!e->started) {
        e->started = true;
        e->armed_ns = UINT64_MAX;
        lapic_enable(index == 0);
        bool steady_tsc = tsc_hz != 0 && (tsc_is_invariant() || cpu_has_hypervisor());
        bool precise = !boot_cmdline_has("timer=periodic") && lapic_timer_counts_per_ms() != 0;
        if (precise && steady_tsc && lapic_timer_has_tsc_deadline() &&
            !boot_cmdline_has("timer=nodeadline")) {
            if (!event_mode_works(e, EVENT_TSC_DEADLINE))
                e->deadline_failed = true;
        }
        if (precise && e->mode == EVENT_NONE && !event_mode_works(e, EVENT_ONE_SHOT))
            e->one_shot_failed = true;
        if (e->mode == EVENT_NONE)
            e->mode = EVENT_PERIODIC;
    }
    if (e->mode == EVENT_PERIODIC) {
        /* The fallback: ticking (if wanted) as before, no events. */
        if (ticks)
            lapic_timer_start();
        else
            lapic_timer_stop();
        return;
    }
    uint64_t now = timer_uptime_ns();
    e->nohz = false;
    e->last_tick_ns = now;
    e->next_tick_ns = now + TIMER_TICK_NS;
    e->last_event_ns = now;
    e->watchdog_countdown = EVENT_WATCHDOG_TICKS;
    event_rearm(e, index, now);
}

/*
 * A one-shot timer that is never re-armed, or whose TSC deadline is
 * pushed far away (firmware moving the TSC back, or TSC_ADJUST put back
 * by tsc_adjust_check), would leave its CPU without ticks: no time
 * slices, no balancing. Two defences:
 *   - timer_lapic_rearm() after this CPU changed its own TSC;
 *   - THE WATCHDOG: every EVENT_WATCHDOG_TICKS ticks each CPU looks at
 *     the others' last event; one silent for EVENT_WATCHDOG_NS gets a
 *     reschedule IPI, whose handler calls timer_lapic_check(). That
 *     re-arms an event overdue by EVENT_LATE_NS that is not pending (a
 *     CPU that merely had interrupts off has it pending, and is left
 *     alone). A TSC deadline lost twice is given up for one-shot mode.
 */
void timer_lapic_rearm(void)
{
    uint32_t index = this_cpu_index();
    struct cpu_events *e = &events[index];
    if (e->mode != EVENT_ONE_SHOT && e->mode != EVENT_TSC_DEADLINE)
        return;
    event_rearm(e, index, timer_uptime_ns());
}

uint64_t timer_next_event_ns(uint64_t now)
{
    uint32_t index = this_cpu_index();
    if (index >= MAX_CPUS)
        return now + TIMER_TICK_NS;
    const struct cpu_events *e = &events[index];
    if (!e->started || (e->mode != EVENT_ONE_SHOT && e->mode != EVENT_TSC_DEADLINE))
        return now + TIMER_TICK_NS;     /* a periodic tick, or the PIT's */
    return e->armed_ns;
}

void timer_lapic_check(void)
{
    uint32_t index = this_cpu_index();
    struct cpu_events *e = &events[index];
    if (e->mode != EVENT_ONE_SHOT && e->mode != EVENT_TSC_DEADLINE)
        return;
    uint64_t now = timer_uptime_ns();
    bool overdue = e->armed_ns != UINT64_MAX ? e->armed_ns + EVENT_LATE_NS < now
                                             : e->ticks;     /* a ticking CPU is always armed */
    if (!overdue || lapic_timer_pending())
        return;
    e->lost++;
    if (e->mode == EVENT_TSC_DEADLINE && e->lost >= 2) {
        e->mode = EVENT_ONE_SHOT;
        e->deadline_lost = true;
        lapic_timer_set_mode(LAPIC_TIMER_ONE_SHOT);
        klog_warn("Timer: processor %u: TSC-deadline events were lost; using one-shot mode",
                  index);
    }
    e->next_tick_ns = now + TIMER_TICK_NS;
    e->last_event_ns = now;
    event_rearm(e, index, now);
}

void timer_events_watchdog(void)
{
    uint32_t index = this_cpu_index();
    struct cpu_events *mine = &events[index];
    /* A ticking CPU looks every EVENT_WATCHDOG_TICKS ticks; one whose
     * tick is stretched (tickless idle) at each of its rare ticks. */
    if (!mine->nohz && (mine->watchdog_countdown == 0 || --mine->watchdog_countdown != 0))
        return;
    mine->watchdog_countdown = EVENT_WATCHDOG_TICKS;
    uint64_t now = timer_uptime_ns();
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu_events *e = &events[i];
        if (i == index || !(online & (1ull << i)) || !e->ticks || !event_mode_precise(e))
            continue;
        if (__atomic_load_n(&e->nohz, __ATOMIC_RELAXED)) {
            /* Silent by design: only an event long overdue is suspect. */
            uint64_t armed = __atomic_load_n(&e->armed_ns, __ATOMIC_RELAXED);
            if (armed != UINT64_MAX && armed + EVENT_WATCHDOG_NS < now)
                smp_kick(i);
            continue;
        }
        uint64_t last = __atomic_load_n(&e->last_event_ns, __ATOMIC_RELAXED);
        if (last + EVENT_WATCHDOG_NS < now)
            smp_kick(i);
    }
}

bool timer_lapic_event(void)
{
    uint32_t index = this_cpu_index();
    struct cpu_events *e = &events[index];
    if (e->mode == EVENT_PERIODIC || e->mode == EVENT_NONE) {
        e->ticks_run++;
        return true;                    /* every interrupt is a tick */
    }
    uint64_t now = timer_uptime_ns();
    e->armed_ns = UINT64_MAX;
    e->last_event_ns = now;
    bool tick = false;
    if (e->ticks && now >= e->next_tick_ns) {
        tick = true;
        e->ticks_run++;
        e->last_tick_ns = now;
        if (e->nohz) {
            /* Idle with the tick stopped: the next one, a stretch later. */
            e->next_tick_ns = now + timer_nohz_max_ns();
        } else {
            /* The next one a period later; after a long stop (a virtual
             * CPU the host didn't run) one tick, not a burst to catch up. */
            e->next_tick_ns += TIMER_TICK_NS;
            if (e->next_tick_ns <= now)
                e->next_tick_ns = now + TIMER_TICK_NS;
        }
    }
    if (sched_next_wake_ns(index) <= now) {
        sched_wake_due(now);
        /* A sleeper woke on a CPU with its tick stopped: the thread
         * will run and timer_nohz_exit() restart the tick - armed for
         * it here already, so that wake costs one reprogram, not two.
         * (If the thread runs elsewhere, one tick finds nothing and is
         * stretched again.) */
        if (e->nohz && e->next_tick_ns > now + TIMER_TICK_NS)
            e->next_tick_ns = now + TIMER_TICK_NS;
    }
    event_rearm(e, index, now);
    return tick;
}

void timer_event_request(uint64_t deadline_ns)
{
    uint32_t index = this_cpu_index();
    struct cpu_events *e = &events[index];
    if (e->mode != EVENT_ONE_SHOT && e->mode != EVENT_TSC_DEADLINE)
        return;                         /* the tick will do (rounded up) */
    if (deadline_ns >= e->armed_ns)
        return;                         /* already armed for earlier */
    event_program(e, deadline_ns, timer_uptime_ns());
}

bool timer_events_precise(uint32_t index)
{
    return index < MAX_CPUS &&
           (events[index].mode == EVENT_ONE_SHOT || events[index].mode == EVENT_TSC_DEADLINE);
}

const char *timer_event_mode_name(uint32_t index)
{
    return index < MAX_CPUS ? event_mode_names[events[index].mode] : "?";
}

/* The boot log line about one CPU's events. */
static void log_events(uint32_t index, bool always)
{
    struct cpu_events *e = &events[index];
    if (e->deadline_failed)
        klog_warn("Timer: processor %u: TSC-deadline mode did not fire; using %s mode",
                  index, event_mode_names[e->mode]);
    if (e->one_shot_failed)
        klog_warn("Timer: processor %u: one-shot mode did not fire; wake-ups are "
                  "rounded to the tick", index);
    if (!always && !e->deadline_failed && !e->one_shot_failed && e->mode == events[0].mode)
        return;
    if (e->mode == EVENT_ONE_SHOT || e->mode == EVENT_TSC_DEADLINE)
        klog_detail("Wake-ups at their deadline on processor %u (%s events)", index,
                    event_mode_names[e->mode]);
    else
        klog_info("Timer: processor %u wakes sleepers only at its tick (no one-shot events)",
                  index);
}

void timer_cpu_events_log(uint32_t index)
{
    if (index < MAX_CPUS && events[index].started)
        log_events(index, false);
}

/* ------------------------------------------------------------ the tick -- */

/* One tick: count it, tell the scheduler what time it is. Interrupts off. */
static void tick(void)
{
    ticks = ticks + 1;
    sched_tick();
}

/* IRQ 0, from interrupt_handler() in idt.c. */
static void timer_irq(struct interrupt_frame *frame)
{
    /* (Only without the boot processor's local timer is this its only
     * tick: then its samples for the profiler come from here; otherwise
     * from that timer, or it would be sampled twice.) */
    bool local_ticks = events[0].started &&
                       (events[0].mode == EVENT_PERIODIC || events[0].ticks);
    if (!use_lapic && !local_ticks)
        profile_sample(frame);
    tick();
}

bool timer_uses_lapic(void)
{
    return use_lapic;
}

void timer_lapic_tick(void)
{
    if (use_lapic)
        tick();
}

/* Intel only: the core crystal's frequency, from CPUID, in Hz (0 if the
 * CPU doesn't say). Its local APIC timer counts at this speed. */
static uint64_t cpuid_crystal_hz(void)
{
    uint32_t max, ebx, ecx, edx;
    cpuid(0, &max, &ebx, &ecx, &edx);
    bool intel = ebx == 0x756E6547 && edx == 0x49656E69 && ecx == 0x6C65746E;
    if (!intel || max < 0x15)
        return 0;
    uint32_t denominator, numerator, crystal, unused;
    cpuid(0x15, &denominator, &numerator, &crystal, &unused);
    if (crystal != 0)
        return crystal;
    /* Not stated (e.g. 10th-gen laptops): derive it from the base
     * frequency (leaf 0x16, in MHz) and the TSC/crystal ratio. */
    if (max < 0x16 || denominator == 0 || numerator == 0)
        return 0;
    uint32_t base_mhz;
    cpuid(0x16, &base_mhz, &unused, &unused, &unused);
    return (uint64_t)base_mhz * 1000000 * denominator / numerator;
}

static bool cpu_has_arat(void)
{
    uint32_t max, eax, ebx, ecx, edx;
    cpuid(0, &max, &ebx, &ecx, &edx);
    if (max < 6)
        return false;
    cpuid(6, &eax, &ebx, &ecx, &edx);
    return (eax & (1u << 2)) != 0;
}

/* The TSC as a microsecond clock, for measuring the local APIC timer when
 * no reference chip exists but the TSC's rate is known from CPUID. */
static uint64_t tsc_us(void)
{
    return timer_muldiv(tsc_read_raw(), 1000000, tsc_hz);
}

/* Measure the local APIC timer. Returns what we measured it against, or
 * NULL. */
static const char *calibrate_lapic(void)
{
    static char how[64];
    if (ref_read != NULL && lapic_timer_calibrate(ref_us) != 0) {
        ksnprintf(how, sizeof how, "measured against %s", ref_name);
        return how;
    }
    if (tsc_hz != 0 && lapic_timer_calibrate(tsc_us) != 0)
        return "measured against the TSC";
    uint64_t crystal = cpuid_crystal_hz();
    uint64_t per_ms = crystal / 16 / 1000;        /* the APIC divides by 16 */
    if (per_ms != 0 && per_ms <= 0xFFFFFFFFu) {
        lapic_timer_set_rate((uint32_t)per_ms);
        return "rate from the CPU's crystal (CPUID)";
    }
    return NULL;
}

/* Which counter the clock is built on: a forced one if it exists, else
 * the best one. */
static enum timer_clock choose_clock(bool tsc_invariant, const char **forced_by)
{
    *forced_by = NULL;
    static const struct { const char *option; enum timer_clock clock; } forced[] = {
        { "clock=tsc", TIMER_CLOCK_TSC }, { "clock=hpet", TIMER_CLOCK_HPET },
        { "clock=pm", TIMER_CLOCK_PM }, { "clock=ticks", TIMER_CLOCK_TICKS },
    };
    for (unsigned i = 0; i < sizeof forced / sizeof forced[0]; i++) {
        if (!boot_cmdline_has(forced[i].option))
            continue;
        if (counters[forced[i].clock].available) {
            *forced_by = forced[i].option;
            return forced[i].clock;
        }
        klog_warn("Clock: \"%s\" asked for, but there is no %s; choosing myself",
                  forced[i].option, counters[forced[i].clock].name);
    }
    if (tsc_invariant && counters[TIMER_CLOCK_TSC].available)
        return TIMER_CLOCK_TSC;
    if (counters[TIMER_CLOCK_HPET].available)
        return TIMER_CLOCK_HPET;
    if (counters[TIMER_CLOCK_PM].available)
        return TIMER_CLOCK_PM;
    return TIMER_CLOCK_TICKS;
}

void timer_init(void)
{
    bool force_pit = boot_cmdline_has("timer=pit");
    nohz_off = boot_cmdline_has("nohz=off");
    bool force_lapic = boot_cmdline_has("timer=lapic");

    /* 1. The counters there are. */
    bool have_hpet = hpet_start();
    if (have_hpet) {
        counters[TIMER_CLOCK_HPET].available = true;
        counters[TIMER_CLOCK_HPET].factor = timer_scale_factor(hpet_period_fs, 1000000);
    }
    bool have_pm = pm_start();
    if (have_pm) {
        counters[TIMER_CLOCK_PM].available = true;
        counters[TIMER_CLOCK_PM].factor = timer_scale_factor(NS_PER_SECOND, PM_TIMER_FREQUENCY);
    }
    bool pit_alive = pit2_start();

    /* 2. The TSC's rate, and whether it may be the clock. */
    bool invariant = tsc_is_invariant();
    tsc_hz = find_tsc_rate(have_hpet, have_pm, pit_alive);
    if (tsc_hz != 0) {
        counters[TIMER_CLOCK_TSC].factor = timer_scale_factor(NS_PER_SECOND, tsc_hz);
        counters[TIMER_CLOCK_TSC].available = counters[TIMER_CLOCK_TSC].factor != 0;
    }

    /* 3. The tick. The local APIC timer is measured against the best
     * reference there is. */
    if (have_hpet)
        use_reference("the HPET", hpet_read, counters[TIMER_CLOCK_HPET].factor);
    else if (have_pm)
        use_reference("the ACPI PM timer", pm_read, counters[TIMER_CLOCK_PM].factor);
    else if (pit_alive)
        use_reference("the PIT", pit2_read, timer_scale_factor(NS_PER_SECOND, PIT_FREQUENCY));
    else
        ref_read = NULL;
    const char *reason = NULL;
    bool have_lapic = lapic_probe(&reason);
    const char *how = have_lapic ? calibrate_lapic() : NULL;
    bool arat = cpu_has_arat();

    if (how != NULL && !force_pit && (force_lapic || arat || !pit_alive)) {
        use_lapic = true;
        counters[TIMER_CLOCK_TICKS].factor = NS_PER_MS << 32;     /* a measured millisecond */
        unsigned long per_ms = lapic_timer_counts_per_ms();
        ksnprintf(description, sizeof description,
                  "local APIC, %lu.%lu MHz, %s%s", per_ms / 1000, per_ms % 1000 / 100,
                  how, pit_alive ? "" : "; no PIT");
    } else {
        if (!pit_alive && !force_pit)
            panic("no working timer: the PIT doesn't count and the local APIC "
                  "timer could not be measured (%s)",
                  have_lapic ? "no clock to measure it with" : reason);
        /* 1193182 / 1193 = 1000.15 interrupts per second, not exactly
         * 1000: as a clock of last resort, each tick counts its real
         * length, 1193 / 1193182 s. */
        counters[TIMER_CLOCK_TICKS].factor = timer_scale_factor(NS_PER_SECOND * PIT_DIVISOR,
                                                                PIT_FREQUENCY);
        /*
         * Command byte 0x36 = 0011 0110:
         *   bits 6-7 = 00  channel 0
         *   bits 4-5 = 11  we will send the divisor as low byte, then high byte
         *   bits 1-3 = 011 mode 3, "square wave": repeat forever
         *   bit 0    = 0   count in binary
         */
        outb(PIT_COMMAND, 0x36);
        outb(PIT_CHANNEL0, PIT_DIVISOR & 0xFF);         /* low byte  */
        outb(PIT_CHANNEL0, (PIT_DIVISOR >> 8) & 0xFF);  /* high byte */
        irq_register(0, timer_irq);
        pic_unmask(0);
    }

    /* 4. The clock: from here on, time comes from the counter. */
    const char *forced_by = NULL;
    enum timer_clock clock = choose_clock(invariant, &forced_by);
    timer_clock_switch(clock);
    klog_ok("Clock: the %s%s%s%s", counters[clock].name, forced_by ? " (boot option \"" : "",
            forced_by ? forced_by : "", forced_by ? "\")" : "");
    if (tsc_hz != 0)
        klog_detail("TSC: %lu.%03lu MHz, %s; %s", tsc_hz / 1000000, tsc_hz / 1000 % 1000,
                    invariant ? "invariant" : "not invariant", tsc_rate_source);
    else
        klog_detail("TSC: rate unknown, not used");
    if (have_hpet)
        klog_detail("HPET: %lu.%03lu MHz, %s counter", (uint64_t)(1000000000ull / hpet_period_fs),
                    (uint64_t)(1000000000000ull / hpet_period_fs % 1000), hpet_64bit ? "64-bit" : "32-bit");
    if (clock == TIMER_CLOCK_TICKS)
        klog_warn("Clock: no counter to read, so time is counted in tick interrupts "
                  "and runs slow when interrupts are late");

    /* 5. The boot CPU's local APIC timer: its tick (if it is the tick
     * source) and its one-shot events (PRECISE EVENTS). Without a counter
     * there is no "moment" to arm for: the tick alone, as before. */
    if (how != NULL && (use_lapic || clock != TIMER_CLOCK_TICKS)) {
        uint64_t flags = irq_save();
        if (clock == TIMER_CLOCK_TICKS) {
            events[0].started = true;
            events[0].mode = EVENT_PERIODIC;
            lapic_enable(true);
        }
        timer_lapic_cpu_start(use_lapic);
        irq_restore(flags);
        log_events(0, true);
        if (nohz_off)
            klog_info("Timer: boot option nohz=off - idle processors keep the 1 ms tick");
        else if (!timer_nohz_enabled())
            klog_info("Timer: idle processors keep the tick (no clock counter to read)");
        else if (timer_events_precise(0))
            klog_detail("Timer: tickless idle - an idle processor's tick waits for its next "
                        "event, at most %lu ms%s", (uint64_t)(timer_nohz_max_ns() / NS_PER_MS),
                        use_lapic ? "" : " (not the boot processor: the PIT ticks it)");
    } else {
        klog_info("Timer: no local APIC timer, so wake-ups are rounded to the PIT's tick");
    }
}

void timer_cpu_clock_checked(uint32_t index, int sync_state, int64_t offset, uint64_t error,
                             int64_t adjusted, int adjust_choice)
{
    if (sync_state == TSC_SYNC_IN_STEP && adjusted != 0) {
        klog_info("Processor %u: TSC set equal to processor 0's through TSC_ADJUST "
                  "(it was %ld counts away; now within %lu)", index, adjusted, error);
        return;
    }
    if (sync_state == TSC_SYNC_IN_STEP) {
        klog_detail("Processor %u: TSC in step with processor 0 (within %lu counts)", index, error);
        return;
    }
    if (sync_state == TSC_SYNC_CORRECTED && adjusted != 0) {
        klog_info("Processor %u: TSC moved %ld counts through TSC_ADJUST; the %ld left "
                  "(+/- %lu) corrected in software", index, adjusted, offset, error);
        return;
    }
    if (sync_state == TSC_SYNC_CORRECTED) {
        const char *why = tsc_adjust_reason((enum tsc_adjust_choice)adjust_choice);
        klog_info("Processor %u: TSC is %ld counts away from processor 0's "
                  "(+/- %lu); corrected in software%s%s%s", index, offset, error,
                  why[0] ? " (" : "", why, why[0] ? ")" : "");
        return;
    }
    klog_warn("Processor %u: its TSC could not be compared with processor 0's", index);
    if (timer_clock_kind() != TIMER_CLOCK_TSC)
        return;
    /* The clock reads each CPU's own TSC: one we couldn't measure might be
     * far off. Move the clock to a counter all CPUs share, if there is one;
     * otherwise the clock still never runs backwards (it may stand still
     * for a moment on that CPU). */
    for (enum timer_clock c = TIMER_CLOCK_HPET; c <= TIMER_CLOCK_PM; c++) {
        if (timer_clock_switch(c)) {
            klog_warn("Clock: moved from the TSC to the %s", counters[c].name);
            return;
        }
    }
}

const char *timer_description(void)
{
    return description;
}

uint64_t timer_ticks(void)
{
    return timer_uptime_ns() / NS_PER_MS;
}

uint64_t timer_ticks_to_ms(uint64_t count)
{
    return count;
}

uint64_t timer_ms_to_ticks(uint64_t milliseconds)
{
    /* Huge values (e.g. "wait forever" passed by mistake) are clamped to
     * ~130 years, so adding them to "now" can't wrap around. */
    const uint64_t limit = 1ull << 42;
    return milliseconds > limit ? limit : milliseconds;
}

uint64_t timer_uptime_ms(void)
{
    return timer_ticks();
}

uint64_t timer_deadline_ms(uint64_t milliseconds)
{
    return timer_ticks() + timer_ms_to_ticks(milliseconds) + 1;
}

uint64_t timer_deadline_ns(uint64_t nanoseconds)
{
    uint64_t now = timer_uptime_ns();
    return nanoseconds >= UINT64_MAX - 1 - now ? UINT64_MAX - 1 : now + nanoseconds;
}

uint64_t timer_tick_deadline_to_ns(uint64_t tick_deadline)
{
    if (tick_deadline == UINT64_MAX)
        return UINT64_MAX;
    if (tick_deadline >= (UINT64_MAX - 1) / NS_PER_MS)
        return UINT64_MAX - 1;
    return tick_deadline * NS_PER_MS;
}

uint64_t timer_resolution_ns(void)
{
    uint64_t factor = __atomic_load_n(&clock_factor, __ATOMIC_RELAXED);
    /* ns per count with 32 fraction bits: round up to whole ns. */
    uint64_t ns = (factor >> 32) + ((factor & 0xFFFFFFFFu) != 0);
    return ns == 0 ? 1 : ns;
}
