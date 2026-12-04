/*
 * timer.c - the clock: counts time since boot, TIMER_HZ ticks per second.
 *
 * Every tick we add 1 to a counter, so the kernel knows how much time has
 * passed - and we tell the scheduler, which uses the tick to switch
 * threads and to wake sleeping ones.
 *
 * TWO POSSIBLE TICK SOURCES
 *
 *  - The PIT (Programmable Interval Timer): a chip with a crystal that
 *    ticks 1,193,182 times per second. We give it a "divisor" N, and it
 *    fires IRQ 0 every N crystal ticks: N = 1193 gives ~1000 interrupts per
 *    second. Every PC since 1981 had one... but modern laptops may not: to
 *    save power, Intel chipsets can stop ("gate") its clock, and the
 *    firmware switches it off. Then IRQ 0 never comes and time stands
 *    still - which is exactly what happened on a Lenovo Legion 5 (2021).
 *
 *  - The boot CPU's local APIC timer (lapic.c), set to interrupt every
 *    millisecond. Every x86-64 CPU has one. It counts at a speed nobody
 *    tells us, so first we MEASURE it against a clock we know (below).
 *    On older CPUs it stops while the CPU sleeps deeply; CPUs that say
 *    "ARAT" (Always Running APIC Timer, CPUID leaf 6) promise it doesn't.
 *
 *  We use the local APIC timer when the CPU has ARAT or when there is no
 *  working PIT, and the PIT otherwise (no local APIC, or no ARAT).
 *
 * CLOCKS TO MEASURE WITH (no interrupts needed: we read them in a loop)
 *
 *  1. The PIT's channel 2, if it counts at all.
 *  2. The ACPI power-management timer: 3,579,545 counts per second, in
 *     the chipset, port given by the ACPI tables (acpi.c). Survives when
 *     the PIT is gone.
 *  3. The CPU itself: CPUID leaf 0x15 (and 0x16) give the frequency of the
 *     "core crystal", which on Intel CPUs since 2015 is what the local
 *     APIC timer counts. No measuring at all.
 *
 *  Boot options for testing: "timer=pit" or "timer=lapic" force a source.
 *
 * WHY "ABOUT" 1000? (PIT only)
 * 1193182 / 1193 = 1000.15 interrupts per second, not exactly 1000 (the
 * divisor must be a whole number). Treating each tick as exactly 1 ms
 * would make the clock gain 13 seconds per day. So conversions between
 * ticks and milliseconds use the real numbers: one tick lasts
 * tick_units / units_per_second seconds. The local APIC timer's tick is
 * a measured millisecond: 1 / 1000.
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "arch/x86_64/lapic.h"
#include "boot/boot_info.h"
#include "drivers/acpi.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
#include "sched/thread.h"

#define PIT_FREQUENCY 1193182ull
#define PIT_CHANNEL0  0x40      /* the counter connected to IRQ 0 */
#define PIT_CHANNEL2  0x42      /* the speaker's counter: free for measuring */
#define PIT_COMMAND   0x43
#define PIT_GATE_PORT 0x61      /* bit 0: channel 2 counts; bit 1: speaker on */

#define PM_TIMER_FREQUENCY 3579545ull

/* Rounded to the nearest whole number: 1193. */
#define PIT_DIVISOR   ((PIT_FREQUENCY + TIMER_HZ / 2) / TIMER_HZ)
_Static_assert(PIT_DIVISOR > 0 && PIT_DIVISOR <= 65535, "PIT divisor must fit in 16 bits");

/*
 * "volatile" tells the compiler: this value changes behind your back (in an
 * interrupt), so always really read it from memory, never assume it's the
 * same as last time. Forgetting this is a classic kernel bug.
 * A 64-bit read or write is a single instruction on x86-64, so a reader
 * can never see a half-updated value.
 */
static volatile uint64_t ticks;

static bool use_lapic;          /* the tick comes from the boot CPU's APIC timer */
static uint64_t tick_units = PIT_DIVISOR;
static uint64_t units_per_second = PIT_FREQUENCY;
static char description[96] = "PIT";

/* One tick: count it, tell the scheduler. Interrupts are off. */
static void tick(void)
{
    uint64_t now = ticks + 1;
    ticks = now;
    sched_tick(now);
}

/* IRQ 0, from interrupt_handler() in idt.c. */
static void timer_irq(struct interrupt_frame *frame)
{
    (void)frame;        /* unused; this line avoids a compiler warning */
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

/* ------------------------------------------- clocks read by polling -- */

/* Each reader keeps a running total of the counts it has seen; it must be
 * called more often than its counter wraps (55 ms for the PIT, 4.6 s for
 * a 24-bit PM timer) - the calibration loop calls it constantly. */
static uint64_t reference_total;
static uint32_t reference_last;
static uint64_t reference_hz;
static uint32_t (*reference_read)(void);
static uint32_t reference_mask;
static bool reference_counts_down;

static uint32_t pit2_read(void)
{
    outb(PIT_COMMAND, 0x80);            /* latch channel 2's count */
    uint32_t low = inb(PIT_CHANNEL2);
    uint32_t high = inb(PIT_CHANNEL2);
    return high << 8 | low;
}

static uint16_t pm_port;
static uint32_t pm_read(void)
{
    return inl(pm_port);
}

static uint64_t reference_us(void)
{
    uint32_t now = reference_read() & reference_mask;
    uint32_t delta = reference_counts_down ? reference_last - now : now - reference_last;
    reference_total += delta & reference_mask;
    reference_last = now;
    return reference_total * 1000000 / reference_hz;
}

/* Is the counter alive? It must change within a few thousand reads
 * (each read takes about a microsecond; the slowest clock here changes
 * every 0.84 us). A missing chip reads as a constant, usually all ones. */
static bool reference_start(uint32_t (*read)(void), uint32_t mask, bool down, uint64_t hz)
{
    reference_read = read;
    reference_mask = mask;
    reference_counts_down = down;
    reference_hz = hz;
    reference_total = 0;
    uint32_t first = read() & mask;
    int changes = 0;
    for (int i = 0; i < 20000 && changes < 3; i++) {
        uint32_t now = read() & mask;
        if (now != first) {
            changes++;
            first = now;
        }
    }
    reference_last = read() & mask;
    return changes >= 3;
}

static bool start_pit_channel2(void)
{
    /* Gate on, speaker off; mode 2 (rate generator), reload 65536. */
    outb(PIT_GATE_PORT, (uint8_t)((inb(PIT_GATE_PORT) & ~0x02) | 0x01));
    outb(PIT_COMMAND, 0xB4);
    outb(PIT_CHANNEL2, 0);
    outb(PIT_CHANNEL2, 0);
    return reference_start(pit2_read, 0xFFFF, true, PIT_FREQUENCY);
}

static bool start_pm_timer(void)
{
    bool wide = false;
    if (!acpi_pm_timer(&pm_port, &wide))
        return false;
    return reference_start(pm_read, wide ? 0xFFFFFFFFu : 0xFFFFFFu, false, PM_TIMER_FREQUENCY);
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

/* Measure the local APIC timer. Returns what we measured it against, or
 * NULL. *pit_alive tells whether the PIT counts at all. */
static const char *calibrate_lapic(bool *pit_alive)
{
    *pit_alive = start_pit_channel2();
    if (*pit_alive && lapic_timer_calibrate(reference_us) != 0)
        return "measured against the PIT";
    if (start_pm_timer() && lapic_timer_calibrate(reference_us) != 0)
        return "measured against the ACPI PM timer";
    uint64_t crystal = cpuid_crystal_hz();
    uint64_t per_ms = crystal / 16 / 1000;        /* the APIC divides by 16 */
    if (per_ms != 0 && per_ms <= 0xFFFFFFFFu) {
        lapic_timer_set_rate((uint32_t)per_ms);
        return "rate from the CPU's crystal (CPUID)";
    }
    return NULL;
}

void timer_init(void)
{
    bool force_pit = boot_cmdline_has("timer=pit");
    bool force_lapic = boot_cmdline_has("timer=lapic");

    const char *reason = NULL;
    bool have_lapic = lapic_probe(&reason);
    bool pit_alive = false;
    const char *how = have_lapic ? calibrate_lapic(&pit_alive) : NULL;
    if (how == NULL)
        pit_alive = start_pit_channel2();
    bool arat = cpu_has_arat();

    if (how != NULL && !force_pit && (force_lapic || arat || !pit_alive)) {
        use_lapic = true;
        tick_units = 1;
        units_per_second = TIMER_HZ;
        unsigned long per_ms = lapic_timer_counts_per_ms();
        ksnprintf(description, sizeof description,
                  "local APIC, %lu.%lu MHz, %s%s", per_ms / 1000, per_ms % 1000 / 100,
                  how, pit_alive ? "" : "; no PIT");
        uint64_t flags = irq_save();
        lapic_enable(true);
        lapic_timer_start();
        irq_restore(flags);
        return;
    }
    if (!pit_alive && !force_pit)
        panic("no working timer: the PIT doesn't count and the local APIC "
              "timer could not be measured (%s)", have_lapic ? "no clock to measure it with" : reason);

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

const char *timer_description(void)
{
    return description;
}

uint64_t timer_ticks(void)
{
    return ticks;
}

/* The products below only overflow after a hundred years of uptime. */
uint64_t timer_ticks_to_ms(uint64_t count)
{
    return count * tick_units * 1000 / units_per_second;
}

uint64_t timer_ms_to_ticks(uint64_t milliseconds)
{
    /* Huge values (e.g. "wait forever" passed by mistake) would overflow
     * the multiplication; clamp them to ~130 years instead. */
    const uint64_t limit = 1ull << 42;
    if (milliseconds > limit)
        milliseconds = limit;
    uint64_t denominator = tick_units * 1000;
    return (milliseconds * units_per_second + denominator - 1) / denominator;
}

uint64_t timer_uptime_ms(void)
{
    return timer_ticks_to_ms(ticks);
}

uint64_t timer_deadline_ms(uint64_t milliseconds)
{
    return ticks + timer_ms_to_ticks(milliseconds) + 1;
}
