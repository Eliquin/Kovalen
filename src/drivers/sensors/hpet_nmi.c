/*
 * hpet_nmi.c - the HPET NMI watchdog (PLAN.md K371, G6). See hpet_nmi.h.
 *
 * WHY
 * Everything else that watches the kernel runs on the kernel: the
 * watchdog thread (watchdog.c) needs the scheduler and the timer; the
 * hard-lockup check needs another CPU whose timer still ticks. A boot that
 * hangs with interrupts off on its only CPU, every CPU stuck at once, or
 * the watchdog thread itself never scheduled again - nothing sees those.
 * An NMI from a device that does not need the kernel does: one of the
 * HPET's comparators, programmed once, interrupts the boot CPU with an NMI
 * every HPET_NMI_PERIOD_MS whatever the kernel is doing (`cli` can't stop
 * it), and the handler looks at three signs of life:
 *   - every online CPU's timer ticks (watchdog.c's per-CPU beats);
 *   - the watchdog thread's rounds (it runs once a second);
 *   - the boot's progress: the stage running now against its deadline
 *     plus BOOT_STAGE_HANG_GRACE_MS (boot_stage_now) - which the watchdog
 *     thread acts on itself, unless it is stuck too.
 * What it finds is written into lock-free slots and logged by the
 * watchdog thread when it runs (a "Watchdog:" line, an event of kind
 * LOCKUP); if nothing runs any more, a RELEASE kernel resets the machine
 * (platform_reset_now: the FADT's reset register, then the keyboard
 * controller, port 0xCF9 and a triple fault - K1052) after HPET_NMI_RESET_S seconds
 * of it, after printing one line on the serial port; a development kernel
 * only keeps the findings (the machine stays as it is, to be looked at).
 *
 * THE HARDWARE (IA-PC HPET specification 1.0a, section 2.3)
 * A comparator (timer N) whose capabilities say it can deliver by FSB
 * (Tn_FSB_INT_DEL_CAP, bit 15): its FSB route register holds a message
 * address and data, written when the main counter reaches the comparator -
 * an MSI, sent by the chipset itself. The data's delivery mode is NMI
 * (bits 10:8 = 100b); the address names the boot CPU (an APIC id of 255 or
 * less: a plain message has 8 bits for it). One-shot, re-armed from the
 * handler: periodic mode is optional per comparator, one-shot is not;
 * 64 bits wide where the comparator can be (see rearm). The
 * highest comparator that can do FSB is taken: timers 0 and 1 are the
 * ones "legacy replacement" would take, which Kovalen never switches on.
 * The HPET's own registers are written here (MMIO); no MSR, no I/O APIC.
 *
 * INTERRUPT REMAPPING (K60). With remapping on, a plain-format message is
 * refused unless old-format messages are let through (iommu.c, CFI) - and
 * the HPET's messages pass the IOMMU like a device's. So when remapping
 * goes on the handler's message must name a remapping entry made for the
 * HPET's source id, which the firmware's DMAR table gives (an HPET device
 * scope). iommu.c asks this file to change its message then
 * (hpet_nmi_remapping_on); without an HPET scope the watchdog stops, with
 * a log line, rather than send messages that are refused (and fill the
 * fault log).
 *
 * BOOT OPTION: `nmiwd=off` leaves the HPET's comparators alone.
 */
#include "drivers/sensors/hpet_nmi.h"
#include "drivers/sensors/watchdog.h"
#include "drivers/acpi.h"
#include "drivers/platform_reset.h"
#include "drivers/pci_msi.h"
#include "drivers/iommu/iommu.h"
#include "drivers/iommu/iommu_ir.h"
#include "boot/boot_info.h"
#include "boot/boot_stage.h"
#include "boot/boot_policy.h"
#include "drivers/serial.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/lapic.h"
#include "mm/vmm.h"
#include "drivers/timer.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"

#define HPET_CAPABILITIES   0x000
#define HPET_CONFIG         0x010
#define HPET_COUNTER        0x0F0
#define HPET_TIMER_CONFIG(n)  (0x100 + 0x20 * (n))
#define HPET_TIMER_COMPARE(n) (0x108 + 0x20 * (n))
#define HPET_TIMER_FSB(n)     (0x110 + 0x20 * (n))
#define HPET_ENABLE         1ull
#define HPET_MAP_SIZE       0x400       /* up to 32 comparators */

#define TN_INT_TYPE_LEVEL   (1ull << 1)
#define TN_INT_ENABLE       (1ull << 2)
#define TN_PERIODIC         (1ull << 3)
#define TN_SIZE_64          (1ull << 5)     /* the comparator has 64 bits */
#define TN_32BIT_MODE       (1ull << 8)
#define TN_FSB_ENABLE       (1ull << 14)
#define TN_FSB_CAPABLE      (1ull << 15)

#define MSI_DELIVERY_NMI    (4u << 8)   /* the message's data, bits 10:8 */

static volatile uint64_t *regs;
static unsigned timer = 0xFF;           /* the comparator in use             */
static uint64_t period_fs;              /* of the main counter               */
static uint64_t period_ticks;           /* HPET_NMI_PERIOD_MS in ticks       */
static uint32_t target_apic;            /* the boot CPU                       */
static bool armed;                      /* NMIs are coming                    */
static bool remapped;                   /* the message names an IRTE          */
static char why_not[96] = "not started";

/* The NMI handler's own state: only it writes these (one CPU). */
static uint64_t last_counter;           /* the counter at the last NMI         */
static bool wide;                       /* 64-bit counter and comparator       */
static uint64_t elapsed_ms_base;        /* uptime (ms) at arming              */
static uint64_t elapsed_ticks;          /* HPET ticks since arming            */
static uint64_t cpu_beats[MAX_CPUS];
static uint64_t cpu_still_since[MAX_CPUS];  /* uptime ms of its last beat     */
static uint64_t rounds_seen, rounds_still_since;
static bool reset_started;

/* What the handler found, for the watchdog thread (lock-free). */
static volatile uint64_t nmis;
static volatile uint32_t finding_seq;   /* rises with every new finding       */
static volatile uint32_t finding_kind;  /* HPET_NMI_FOUND_*                   */
static volatile uint32_t finding_cpu;
static volatile uint64_t finding_seconds;
static volatile uint64_t finding_rip;
static uint32_t finding_logged;         /* the watchdog thread's              */

/* The stall limits (tests shorten them: hpet_nmi_test_limits). */
static uint32_t cpu_stall_s = HPET_NMI_CPU_STALL_S;
static uint32_t thread_stall_s = HPET_NMI_THREAD_STALL_S;

/* Tests: freeze what the handler sees of the watchdog thread's rounds. */
static volatile bool test_freeze_rounds;
static uint64_t frozen_rounds;

static uint32_t rd32(size_t offset)
{
    return *(volatile uint32_t *)((volatile uint8_t *)regs + offset);
}

/* The main counter: all 64 bits read as two halves, again if the high
 * half moved in between (a 64-bit read is two bus cycles on some
 * chipsets); in 32-bit mode the low half. */
static uint64_t rd_counter(void)
{
    if (!wide)
        return rd32(HPET_COUNTER);
    for (;;) {
        uint32_t high = rd32(HPET_COUNTER + 4);
        uint32_t low = rd32(HPET_COUNTER);
        if (rd32(HPET_COUNTER + 4) == high)
            return (uint64_t)high << 32 | low;
    }
}

static uint64_t rd64(size_t offset)
{
    return *(volatile uint64_t *)((volatile uint8_t *)regs + offset);
}

static void wr64(size_t offset, uint64_t value)
{
    *(volatile uint64_t *)((volatile uint8_t *)regs + offset) = value;
}

static void wr32(size_t offset, uint32_t value)
{
    *(volatile uint32_t *)((volatile uint8_t *)regs + offset) = value;
}

/* The comparator, `period_ticks` from now. In 64-bit mode (where the
 * HPET has it), so the comparator is never behind a wrapped counter: in
 * 32-bit mode QEMU, at least, also interrupts at every wrap of the low
 * half (every 43 s at 100 MHz), an NMI nobody could tell apart from an
 * unknown one. */
static void rearm(uint64_t now)
{
    if (wide)
        wr64(HPET_TIMER_COMPARE(timer), now + period_ticks);
    else
        wr32(HPET_TIMER_COMPARE(timer), (uint32_t)(now + period_ticks));
}

/* Has the counter reached the comparator? */
static bool due(uint64_t now)
{
    uint64_t compare = rd64(HPET_TIMER_COMPARE(timer));
    return wide ? (int64_t)(now - compare) >= 0
                : (int32_t)((uint32_t)now - (uint32_t)compare) >= 0;
}

static uint64_t ticks_to_ms(uint64_t ticks)
{
    /* ms = ticks x fs-per-tick / 1e12. fs per tick is at most 1e8, and
     * ticks x 1e8 overflows 64 bits after 2^37 ticks (a few hours at the
     * slowest HPET): so in two parts, millions of ticks and the rest. */
    return ticks / 1000000 * period_fs / 1000000 +
           (ticks % 1000000) * period_fs / 1000000000000ull;
}

/* ---- the pure part ---------------------------------------------------------- */

enum hpet_nmi_found hpet_nmi_judge(const struct hpet_nmi_signs *s, uint32_t *cpu,
                                   uint64_t *seconds)
{
    *cpu = HWINFO_WD_NO_CPU;
    *seconds = 0;
    enum hpet_nmi_found worst = HPET_NMI_FOUND_NOTHING;
    for (uint32_t i = 0; i < s->cpus && i < MAX_CPUS; i++) {
        if (!s->online[i] || s->now_ms < s->cpu_still_since[i])
            continue;
        uint64_t still = (s->now_ms - s->cpu_still_since[i]) / 1000;
        if (still >= __atomic_load_n(&cpu_stall_s, __ATOMIC_RELAXED) && still > *seconds) {
            worst = HPET_NMI_FOUND_CPU;
            *cpu = i;
            *seconds = still;
        }
    }
    uint64_t thread = s->now_ms >= s->rounds_still_since
                          ? (s->now_ms - s->rounds_still_since) / 1000 : 0;
    if (s->watchdog_running && thread >= __atomic_load_n(&thread_stall_s, __ATOMIC_RELAXED) &&
        (worst == HPET_NMI_FOUND_NOTHING || thread > *seconds)) {
        worst = s->stage_hung ? HPET_NMI_FOUND_BOOT : HPET_NMI_FOUND_THREAD;
        *cpu = HWINFO_WD_NO_CPU;
        *seconds = thread;
    }
    return worst;
}

bool hpet_nmi_should_reset(enum hpet_nmi_found found, uint64_t seconds, bool release)
{
    return release && found != HPET_NMI_FOUND_NOTHING && seconds >= HPET_NMI_RESET_S;
}

/* ---- the NMI ------------------------------------------------------------------ */

static void reset_now(enum hpet_nmi_found found, uint32_t cpu, uint64_t seconds)
{
    if (reset_started)
        return;
    reset_started = true;
    /* serial_putc takes no lock: the one thing that may still be said. */
    char line[128];
    ksnprintf(line, sizeof line,
              "\nWatchdog (HPET NMI): %s for %lu s: resetting the machine\n",
              found == HPET_NMI_FOUND_CPU ? "a processor has not ticked"
              : found == HPET_NMI_FOUND_BOOT ? "the boot is hung and the watchdog thread stuck"
                                             : "the watchdog thread has not run",
              seconds);
    (void)cpu;
    for (const char *p = line; *p != '\0'; p++)
        serial_putc(*p);
    /* Every way a PC offers, not only the FADT's register - on firmware
     * without one, that alone did nothing and the machine stayed stuck
     * (K1052). NMI-safe: platform_reset.c takes no lock. */
    platform_reset_now();
}

bool hpet_nmi_handle(uint64_t rip)
{
    if (!__atomic_load_n(&armed, __ATOMIC_ACQUIRE))
        return false;
    /* Ours? The counter has reached the comparator (32-bit arithmetic:
     * the comparator is in 32-bit mode). Another NMI that comes while ours
     * is not due is not taken. */
    uint64_t now = rd_counter();
    if (!due(now))
        return false;
    rearm(now);
    __atomic_add_fetch(&nmis, 1, __ATOMIC_RELAXED);

    elapsed_ticks += wide ? now - last_counter : (uint32_t)(now - last_counter);
    last_counter = now;
    uint64_t now_ms = elapsed_ms_base + ticks_to_ms(elapsed_ticks);

    /* Static, not on the NMI's stack (it is small): only the boot CPU
     * takes these NMIs, one at a time. */
    static struct hpet_nmi_signs s;
    memset(&s, 0, sizeof s);
    s.now_ms = now_ms;
    s.cpus = cpu_count() < MAX_CPUS ? cpu_count() : MAX_CPUS;
    for (uint32_t i = 0; i < s.cpus; i++) {
        const struct cpu *c = cpu_at(i);
        s.online[i] = c != NULL && (i == 0 || c->online);
        uint64_t beats = watchdog_cpu_beats(i);
        if (beats != cpu_beats[i] || cpu_still_since[i] == 0) {
            cpu_beats[i] = beats;
            cpu_still_since[i] = now_ms;
        }
        s.cpu_still_since[i] = cpu_still_since[i];
    }
    uint64_t rounds = __atomic_load_n(&test_freeze_rounds, __ATOMIC_ACQUIRE)
                          ? frozen_rounds : watchdog_rounds();
    if (rounds != rounds_seen || rounds_still_since == 0) {
        rounds_seen = rounds;
        rounds_still_since = now_ms;
    }
    s.rounds_still_since = rounds_still_since;
    s.watchdog_running = watchdog_running();
    enum boot_stage stage;
    uint64_t started;
    s.stage_hung = boot_stage_now(&stage, &started) && boot_stage_hung(stage, started, now_ms);

    uint32_t cpu;
    uint64_t seconds;
    enum hpet_nmi_found found = hpet_nmi_judge(&s, &cpu, &seconds);
    /* A finding is new when what or who changes; while it lasts, the
     * reset clock runs but the log hears of it once. */
    static enum hpet_nmi_found last_kind;
    static uint32_t last_cpu;
    bool fresh = found != HPET_NMI_FOUND_NOTHING && (found != last_kind || cpu != last_cpu);
    last_kind = found;
    last_cpu = cpu;
    if (fresh) {
        finding_kind = found;
        finding_cpu = cpu;
        finding_seconds = seconds;
        finding_rip = rip;
        __atomic_add_fetch(&finding_seq, 1, __ATOMIC_RELEASE);
    }
    if (hpet_nmi_should_reset(found, seconds, boot_policy_built() == BOOT_POLICY_RELEASE))
        reset_now(found, cpu, seconds);
    return true;
}

/* ---- starting it ---------------------------------------------------------------- */

static void refuse(const char *why)
{
    strlcpy(why_not, why, sizeof why_not);
    klog_info("HPET NMI watchdog: off - %s", why);
}

/* Why program_message last failed: iommu_ir_map_hpet_nmi's error, or 0
 * when the boot CPU can't be named by a plain message. */
static int message_error;

/* The message: plain (to the boot CPU, NMI), or through an IRTE. */
static bool program_message(void)
{
    uint64_t address;
    uint32_t data;
    uint16_t handle;
    int r = iommu_ir_map_hpet_nmi(target_apic, &handle);
    if (r == 1) {
        iommu_ir_message(handle, &address, &data);
        remapped = true;
    } else if (r == 0 && pci_msi_plain_address(target_apic, &address)) {
        data = MSI_DELIVERY_NMI | 2;    /* (the vector is ignored for an NMI) */
        remapped = false;
    } else {
        message_error = r;
        return false;
    }
    wr64(HPET_TIMER_FSB(timer), (uint64_t)address << 32 | data);
    return true;
}

void hpet_nmi_start(void)
{
    if (regs != NULL)
        return;
    if (boot_cmdline_has("nmiwd=off")) {
        refuse("nmiwd=off on the command line");
        return;
    }
    uint32_t length = 0;
    const uint8_t *table = acpi_table_map("HPET", &length);
    if (table == NULL) {
        refuse("no HPET table");
        return;
    }
    uint64_t address = 0;
    bool memory = length >= 56 && table[40] == 0;
    if (memory)
        memcpy(&address, table + 44, 8);
    acpi_table_unmap(table, length);
    if (!memory || address == 0 || (address & 7) != 0) {
        refuse("the HPET table names no memory address");
        return;
    }
    volatile uint64_t *r = vmm_map_physical(address, HPET_MAP_SIZE, VMM_WRITE | VMM_UNCACHED);
    if (r == NULL) {
        refuse("its registers could not be mapped");
        return;
    }
    regs = r;
    uint64_t caps = rd64(HPET_CAPABILITIES);
    period_fs = caps >> 32;
    unsigned timers = (unsigned)((caps >> 8) & 0x1F) + 1;
    if (caps == UINT64_MAX || period_fs == 0 || period_fs > 100000000ull) {
        vmm_unmap_physical((void *)r, HPET_MAP_SIZE);
        regs = NULL;
        refuse("the HPET does not answer");
        return;
    }
    /* The highest comparator that can deliver by FSB, not 0 or 1. */
    for (unsigned n = timers; n-- > 2;) {
        uint64_t config = rd64(HPET_TIMER_CONFIG(n));
        if ((config & TN_FSB_CAPABLE) && !(config & TN_INT_ENABLE)) {
            timer = n;
            break;
        }
    }
    if (timer == 0xFF) {
        vmm_unmap_physical((void *)r, HPET_MAP_SIZE);
        regs = NULL;
        refuse("no free HPET comparator can send a message (FSB); the I/O APIC is not used");
        return;
    }
    const struct cpu *boot_cpu = cpu_at(0);
    target_apic = boot_cpu != NULL ? boot_cpu->apic_id : 0xFFFFFFFFu;
    uint64_t address_check;
    if (!pci_msi_plain_address(target_apic, &address_check)) {
        vmm_unmap_physical((void *)r, HPET_MAP_SIZE);
        regs = NULL;
        refuse("the boot processor's APIC id does not fit a message");
        return;
    }
    /* ms -> ticks: 1e12 fs per ms. */
    period_ticks = (uint64_t)HPET_NMI_PERIOD_MS * 1000000000000ull / period_fs;
    if (period_ticks == 0 || period_ticks > 0x7FFFFFFFull) {
        vmm_unmap_physical((void *)r, HPET_MAP_SIZE);
        regs = NULL;
        refuse("the HPET's rate gives no usable period");
        return;
    }
    /* The main counter runs (the timer may have started it; if not, it
     * is started here - bit 0 only, as timer.c does). */
    uint64_t config = rd64(HPET_CONFIG);
    if (!(config & HPET_ENABLE))
        wr64(HPET_CONFIG, config | HPET_ENABLE);
    /* The comparator: edge, one-shot, 32-bit, FSB, enabled last. */
    uint64_t tconfig = rd64(HPET_TIMER_CONFIG(timer));
    tconfig &= ~(TN_INT_TYPE_LEVEL | TN_INT_ENABLE | TN_PERIODIC | TN_FSB_ENABLE);
    wide = (caps & (1ull << 13)) && (tconfig & TN_SIZE_64);    /* COUNT_SIZE_CAP too */
    if (wide)
        tconfig &= ~TN_32BIT_MODE;
    else
        tconfig |= TN_32BIT_MODE;
    wr64(HPET_TIMER_CONFIG(timer), tconfig);
    if (!program_message()) {
        vmm_unmap_physical((void *)r, HPET_MAP_SIZE);
        regs = NULL;
        refuse("no message can reach the boot processor");
        return;
    }
    elapsed_ms_base = timer_uptime_ms();
    last_counter = rd_counter();
    __atomic_store_n(&armed, true, __ATOMIC_RELEASE);
    rearm(last_counter);
    wr64(HPET_TIMER_CONFIG(timer), tconfig | TN_FSB_ENABLE | TN_INT_ENABLE);
    strlcpy(why_not, "", sizeof why_not);
    klog_ok("HPET NMI watchdog: comparator %u sends the boot CPU an NMI every %u ms; %s", timer,
            HPET_NMI_PERIOD_MS,
            boot_policy_built() == BOOT_POLICY_RELEASE
                ? "a machine that stops for 60 s is reset"
                : "findings are logged (a development kernel never resets)");
}

/* Interrupt remapping went on (iommu.c): the plain message would be
 * refused from now on - unless old-format messages still pass, which
 * iommu_ir_map_hpet_nmi answers with 0. */
void hpet_nmi_remapping_on(void)
{
    if (!__atomic_load_n(&armed, __ATOMIC_ACQUIRE) || remapped)
        return;
    uint64_t tconfig = rd64(HPET_TIMER_CONFIG(timer));
    wr64(HPET_TIMER_CONFIG(timer), tconfig & ~TN_INT_ENABLE);
    if (!program_message()) {
        __atomic_store_n(&armed, false, __ATOMIC_RELEASE);
        refuse(message_error == -EIO
                   ? "interrupt remapping is on and the IOMMU did not confirm the HPET's entry"
                   : message_error == -ENOSPC
                   ? "interrupt remapping is on and its entry table is full"
                   : "interrupt remapping is on and the firmware names no HPET for it (DMAR)");
        return;
    }
    wr64(HPET_TIMER_CONFIG(timer), tconfig | TN_INT_ENABLE);
    if (remapped)
        klog_detail("HPET NMI watchdog: its message now goes through interrupt remapping");
}

/* ---- stopping it ---------------------------------------------------------------- */

/* Stopped by hpet_nmi_stop: the comparator is ours still (tests resume it). */
static bool stopped_for_good;

void hpet_nmi_stop(void)
{
    if (!__atomic_load_n(&armed, __ATOMIC_ACQUIRE))
        return;
    /* The interrupt off first, then `armed`: an NMI already on its way
     * finds the handler still armed and is taken as ours; one after
     * that (none should come) is an unclaimed NMI, counted and let go. */
    uint64_t tconfig = rd64(HPET_TIMER_CONFIG(timer));
    wr64(HPET_TIMER_CONFIG(timer), tconfig & ~TN_INT_ENABLE);
    stopped_for_good = true;
    __atomic_store_n(&armed, false, __ATOMIC_RELEASE);
    strlcpy(why_not, "stopped at the end of a shutdown", sizeof why_not);
}

void hpet_nmi_test_resume(void)
{
    if (!stopped_for_good || __atomic_load_n(&armed, __ATOMIC_ACQUIRE) || regs == NULL)
        return;
    stopped_for_good = false;
    strlcpy(why_not, "", sizeof why_not);
    /* The handler's clocks go on from now: the stretch it was off is
     * no CPU's stall. */
    uint64_t now = rd_counter();
    elapsed_ticks += wide ? now - last_counter : (uint32_t)(now - last_counter);
    last_counter = now;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        cpu_still_since[i] = 0;
    rounds_still_since = 0;
    __atomic_store_n(&armed, true, __ATOMIC_RELEASE);
    rearm(now);
    uint64_t tconfig = rd64(HPET_TIMER_CONFIG(timer));
    wr64(HPET_TIMER_CONFIG(timer), tconfig | TN_INT_ENABLE);
}

/* ---- reading it ----------------------------------------------------------------- */

void hpet_nmi_status(struct hpet_nmi_status *out)
{
    memset(out, 0, sizeof *out);
    out->armed = __atomic_load_n(&armed, __ATOMIC_ACQUIRE);
    out->remapped = remapped;
    out->comparator = out->armed ? timer : 0xFF;
    out->nmis = __atomic_load_n(&nmis, __ATOMIC_RELAXED);
    out->findings = __atomic_load_n(&finding_seq, __ATOMIC_ACQUIRE);
    strlcpy(out->why_not, why_not, sizeof out->why_not);
}

bool hpet_nmi_take_finding(struct hpet_nmi_finding *out)
{
    uint32_t seq = __atomic_load_n(&finding_seq, __ATOMIC_ACQUIRE);
    if (seq == finding_logged)
        return false;
    finding_logged = seq;
    out->kind = (enum hpet_nmi_found)finding_kind;
    out->cpu = finding_cpu;
    out->seconds = finding_seconds;
    out->rip = finding_rip;
    return true;
}

void hpet_nmi_test_limits(uint32_t cpu_s, uint32_t thread_s)
{
    __atomic_store_n(&cpu_stall_s, cpu_s ? cpu_s : HPET_NMI_CPU_STALL_S, __ATOMIC_RELAXED);
    __atomic_store_n(&thread_stall_s, thread_s ? thread_s : HPET_NMI_THREAD_STALL_S,
                     __ATOMIC_RELAXED);
}

void hpet_nmi_test_freeze_rounds(bool frozen)
{
    frozen_rounds = watchdog_rounds();
    __atomic_store_n(&test_freeze_rounds, frozen, __ATOMIC_RELEASE);
}
