/*
 * smp.c - bringing up the other CPUs, and the messages between CPUs.
 * Read smp.h first.
 *
 * ============================================================ START-UP ===
 * Limine's MP feature already did the hard part: every CPU runs in 64-bit
 * mode, spinning on a `goto_address` field. Writing an address there makes
 * that CPU jump to it, with a pointer to its info block (in which we leave
 * a pointer to its struct cpu, "extra_argument"). ap_entry.asm then loads
 * the kernel's page tables and the CPU's own stack and calls ap_main().
 *
 * ======================================================= TLB SHOOTDOWN ===
 * Each CPU caches address translations in its own TLB. When a mapping is
 * removed, invlpg only cleans THIS CPU's TLB; another CPU may still use
 * the old translation - and write into a page that has meanwhile been
 * given to someone else. So the CPU that removes a mapping must ask the
 * others to forget it too, and WAIT until they have, before the page can
 * be reused. That request is an IPI; the wait is the "shootdown".
 *
 * There is one request slot. A CPU takes the slot's lock, describes the
 * request, sets one bit per target CPU in `pending`, sends the IPIs and
 * waits until every target has cleared its bit. The danger is a target
 * that can't take the interrupt because it waits with interrupts off -
 * for a spinlock the requester holds, or for the slot itself. Every such
 * wait (spinlock.c) therefore serves pending requests while it spins.
 *
 * A target asleep in its idle thread is not interrupted at all: it gets a
 * note in its struct cpu and flushes its whole TLB as it wakes ("LAZY
 * CPUS" in tlb.h, defer_to_lazy below; PLAN.md K254). Only the targets
 * that are awake take part in the slot, the interrupts and the wait.
 *
 * =================================================== PAUSING THE OTHERS ===
 * A few things (the heap's self-tests, which damage the heap on purpose for
 * a moment) need the other CPUs to stand still - not only "not run this
 * code", but "touch nothing at all". smp_pause_others() asks each of them,
 * with the reschedule IPI, to spin in its interrupt handler until
 * smp_resume_others(). A CPU may only stop where it holds nothing: if the
 * interrupted code holds a spinlock (preempt_count > 0), stopping there
 * could leave the pausing CPU waiting for that lock forever. Such a CPU
 * ignores the request; the pausing CPU repeats the IPI until each CPU has
 * caught a clean moment, which comes within microseconds. A paused CPU
 * keeps serving TLB requests, so the pausing CPU may still free memory.
 *
 * ========================================================== THE PANIC ===
 * When the kernel crashes on one CPU, the others must stop at once: they
 * would otherwise keep changing the state the crash report describes, or
 * crash too and garble it. A normal IPI can be held off by a CPU with
 * interrupts off; an NMI ("non-maskable interrupt") can't. idt.c sees an
 * NMI during a panic and halts the CPU.
 */
#include "sched/profile.h"
#include <stdint.h>
#include <stdbool.h>
#include "limine.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/vectors.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/tlb.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/user_mode.h"
#include "arch/x86_64/fpu.h"
#include "sched/thread.h"
#include "sched/preempt.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "lib/panic.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/bits.h"
#include "drivers/sensors/sensors.h"   /* cpu_sensors_tick */
#include "arch/x86_64/cpu_power.h"       /* cpu_power_tick */
#include "arch/x86_64/mce.h"             /* mce_init_cpu */

/* "Start the other CPUs for us" - Limine fills in the response. No flags:
 * we don't ask for x2APIC mode, but cope if the firmware chose it. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_smp_request smp_request = {
    .id = LIMINE_SMP_REQUEST,
    .revision = 0,
    .flags = 0,
};

/* In ap_entry.asm. */
extern void ap_entry(struct limine_smp_info *info);
/* Read by ap_entry.asm before the CPU uses our page tables. */
uint64_t ap_kernel_cr3;
uint8_t  ap_enable_nx;

volatile bool smp_running;
volatile uint64_t smp_requests_pending;

static volatile uint64_t online_mask = 1;  /* the boot CPU (index 0) */
static uint32_t parked_count;              /* CPUs waiting in the kernel */
static uint32_t machine_cpus = 1;          /* what the machine has */

/* How long a starting CPU may take to answer. Real hardware needs
 * microseconds; a busy host running a VM with many virtual CPUs can be
 * much slower. Counted in pause iterations before the timer runs. */
#define PARK_SPIN_LIMIT   (1ull << 28)
#define ONLINE_TIMEOUT_MS 2000

uint64_t smp_online_cpus(void)
{
    return online_mask;
}

/* ------------------------------------------------------------ start-up -- */

void smp_identify_topology(struct cpu *c)
{
    topology_identify(&c->topology);
    if (c->topology.source == TOPOLOGY_ALONE)
        c->topology.core = c->apic_id;  /* nothing said: a core of its own */
}

void smp_topology_count(struct smp_topology_counts *out)
{
    memset(out, 0, sizeof *out);
    uint32_t packages[MAX_CPUS], cores_pkg[MAX_CPUS], cores_id[MAX_CPUS];
    uint8_t cores_type[MAX_CPUS];
    uint32_t np = 0, nc = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i != 0 && !c->online))
            continue;
        const struct cpu_topology *t = &c->topology;
        out->threads++;
        if (out->source == TOPOLOGY_UNKNOWN || t->source > out->source)
            out->source = t->source;    /* the weakest answer any gave */
        uint32_t k = 0;
        while (k < np && packages[k] != t->package)
            k++;
        if (k == np)
            packages[np++] = t->package;
        k = 0;
        while (k < nc && !(cores_pkg[k] == t->package && cores_id[k] == t->core))
            k++;
        if (k == nc) {
            cores_pkg[nc] = t->package;
            cores_id[nc] = t->core;
            cores_type[nc] = t->core_type;
            nc++;
        }
    }
    out->packages = np;
    out->cores = nc;
    for (uint32_t k = 0; k < nc; k++) {
        if (cores_type[k] == CORE_TYPE_PERFORMANCE)
            out->performance_cores++;
        else if (cores_type[k] == CORE_TYPE_EFFICIENT)
            out->efficient_cores++;
    }
}

static const char *source_name(uint8_t source)
{
    switch (source) {
    case TOPOLOGY_LEAF_1F: return "CPUID leaf 0x1F";
    case TOPOLOGY_LEAF_0B: return "CPUID leaf 0x0B";
    case TOPOLOGY_LEGACY:  return "CPUID leaves 1 and 4";
    default:               return "not reported: each processor counted as a core";
    }
}

void smp_topology_text(char *out, size_t size)
{
    struct smp_topology_counts n;
    smp_topology_count(&n);
    char kinds[64] = "";
    if (n.performance_cores + n.efficient_cores > 0)
        ksnprintf(kinds, sizeof kinds, " (%u performance, %u efficient)",
                  n.performance_cores, n.efficient_cores);
    ksnprintf(out, size, "%u core%s%s in %u package%s, %u thread%s (%s)",
              n.cores, n.cores == 1 ? "" : "s", kinds, n.packages, n.packages == 1 ? "" : "s",
              n.threads, n.threads == 1 ? "" : "s", source_name(n.source));
}

/*
 * The first C code a starting CPU runs: on its own stack and the kernel's
 * page tables, interrupts off. Set up everything that is per CPU, report
 * "parked", wait for the go, then become this CPU's idle thread.
 */
__attribute__((noreturn)) void ap_main(struct cpu *c);
void ap_main(struct cpu *c)
{
    percpu_install(c);              /* before anything that takes a lock */
    gdt_init_cpu(c, c->ist_tops);
    idt_load();
    vmm_init_cpu();                 /* PAT, write protection, global pages */
    smp_identify_topology(c);       /* CPUID on itself (K108)              */
    __atomic_store_n(&c->parked, true, __ATOMIC_RELEASE);

    while (!__atomic_load_n(&c->go, __ATOMIC_ACQUIRE))
        cpu_relax();

    /* First of all, while the boot CPU waits for exactly this: compare
     * our time-stamp counter with its (tsc.c). Nothing on this CPU may
     * read the clock before. */
    tsc_sync_ap(c);

    /* Can it use what the boot CPU chose for the FPU? A CPU that can't
     * (another core type, a mixed machine) would fault on XSETBV or save
     * state in a form the others can't read: it stops here, and the boot
     * goes on without it, saying why. */
    const char *fpu_problem = fpu_check_this_cpu();
    if (fpu_problem != NULL) {
        __atomic_store_n(&c->start_refused, fpu_problem, __ATOMIC_RELEASE);
        cpu_halt_forever();
    }

    /* FPU, SMEP/SMAP/UMIP, the syscall MSRs - only now: the CPUs are
     * parked early in the boot, long before the boot CPU's
     * user_mode_init() decides which protections the machine has. Done
     * while parked, they copied "none", and only the boot CPU was
     * protected. */
    user_mode_init_cpu();
    mce_init_cpu();                 /* CR4.MCE (K873) */

    timer_lapic_cpu_start(true);    /* its local APIC, tick and events */
    sched_enter_cpu(c);             /* never returns */
}

/* Memory for one more CPU: its struct, its start-up stack (which becomes
 * its idle thread's stack), its three emergency stacks and its second NMI
 * stack, each behind a guard page (vmm_alloc). Nothing is freed on
 * failure: a CPU we can't set up is simply not used, and the memory is a
 * few pages. */
static struct cpu *prepare_cpu(uint32_t index, uint32_t apic_id)
{
    size_t struct_pages = (sizeof(struct cpu) + PAGE_SIZE - 1) / PAGE_SIZE;
    struct cpu *c = vmm_alloc(struct_pages, VMM_WRITE);
    if (c == NULL)
        return NULL;
    c->self = c;
    c->index = index;
    c->apic_id = apic_id;
    c->boot_stack_pages = THREAD_STACK_PAGES;
    c->boot_stack = vmm_alloc(c->boot_stack_pages, VMM_WRITE);
    if (c->boot_stack == NULL)
        return NULL;
    c->boot_stack_top = (uint64_t)(c->boot_stack + c->boot_stack_pages * PAGE_SIZE);
    for (int i = 0; i < 3; i++) {
        uint8_t *ist = gdt_alloc_ist_stack();
        if (ist == NULL)
            return NULL;
        c->ist_tops[i] = (uint64_t)(ist + IST_STACK_SIZE);
    }
    uint8_t *nested = gdt_alloc_ist_stack();    /* the second NMI stack */
    if (nested == NULL)
        return NULL;
    c->nmi_nested_top = (uint64_t)(nested + IST_STACK_SIZE);
    return c;
}

bool smp_park_others(uint32_t *found)
{
    struct limine_smp_response *response = smp_request.response;
    *found = 1;
    if (response == NULL || response->cpu_count <= 1)
        return true;                /* nothing to take over */
    machine_cpus = (uint32_t)(response->cpu_count < 0xFFFFFFFFu ? response->cpu_count : 0xFFFFFFFFu);
    *found = machine_cpus;

    boot_cpu.apic_id = response->bsp_lapic_id;
    ap_kernel_cr3 = vmm_kernel_cr3();
    ap_enable_nx = vmm_nx_supported();

    /* Point each CPU at ap_entry. CPUs beyond MAX_CPUS stay where they are
     * - in the bootloader's memory, so then nothing may be reclaimed. */
    uint32_t next_index = 1;
    bool all_taken = true;
    for (uint64_t i = 0; i < response->cpu_count; i++) {
        struct limine_smp_info *info = response->cpus[i];
        if (info->lapic_id == response->bsp_lapic_id)
            continue;
        if (next_index >= MAX_CPUS) {
            all_taken = false;
            continue;
        }
        struct cpu *c = prepare_cpu(next_index, info->lapic_id);
        if (c == NULL) {
            all_taken = false;
            continue;
        }
        next_index++;
        info->extra_argument = (uint64_t)c;
        /* The write that starts it. Everything above must be visible
         * first: a release store orders it after them. */
        __atomic_store_n(&info->goto_address, ap_entry, __ATOMIC_RELEASE);

        uint64_t spins = 0;
        while (!__atomic_load_n(&c->parked, __ATOMIC_ACQUIRE) && ++spins < PARK_SPIN_LIMIT)
            cpu_relax();
        if (!c->parked) {
            /* It may still arrive later and run our code; never hand it
             * work, and keep the bootloader's memory (it may be in there). */
            all_taken = false;
            continue;
        }
        percpu_register(c);
        parked_count++;
    }
    return all_taken;
}

uint32_t smp_start_others(const char **problem)
{
    *problem = NULL;
    if (parked_count == 0) {
        if (machine_cpus > 1)
            *problem = "the other processors did not start";
        return 1;
    }
    if (!lapic_probe(problem))
        return 1;
    if (lapic_timer_counts_per_ms() == 0) {
        *problem = "the local APIC timer could not be measured";
        return 1;
    }

    /* The boot CPU joins first: its local APIC receives the IPIs, and its
     * own timer takes over the time slices (sched.c: sched_local_tick).
     * If that timer is already the clock's tick source (timer.c), it is
     * running: leave it alone. */
    uint64_t flags = irq_save();
    if (!timer_uses_lapic())
        timer_lapic_cpu_start(true);
    smp_running = true;
    irq_restore(flags);

    /* Release them one at a time: each starts with the TSC hand-shake
     * (ap_main), and that must be one CPU at a time. Our side runs with
     * interrupts off, so neither of us is held up half-way, and it ends
     * within TSC_SYNC_MASTER_MS even if the CPU never answers. The rest
     * of their start runs while we hand-shake with the next one. */
    bool released[MAX_CPUS] = { false };
    for (uint32_t i = 1; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !c->parked)
            continue;
        if (!sched_prepare_cpu(c)) {
            *problem = "out of memory for a processor's idle thread";
            continue;
        }
        __atomic_store_n(&c->go, true, __ATOMIC_RELEASE);
        uint64_t sync_flags = irq_save();
        enum tsc_sync_state sync = tsc_sync_master(c);
        irq_restore(sync_flags);
        timer_cpu_clock_checked(c->index, sync, c->tsc_offset, c->tsc_sync_error, c->tsc_adjusted,
                                (int)c->tsc_adjust_choice);
        released[i] = true;
    }

    /* Then one deadline for all of them: a machine with many processors
     * that don't come online waits ONLINE_TIMEOUT_MS once, not per CPU. */
    uint64_t deadline = timer_uptime_ms() + ONLINE_TIMEOUT_MS;
    for (;;) {
        bool waiting = false;
        for (uint32_t i = 1; i < MAX_CPUS && !waiting; i++)
            waiting = released[i] && !__atomic_load_n(&cpu_at(i)->online, __ATOMIC_ACQUIRE) &&
                      __atomic_load_n(&cpu_at(i)->start_refused, __ATOMIC_ACQUIRE) == NULL;
        if (!waiting || timer_uptime_ms() >= deadline)
            break;
        thread_sleep_ms(1);
    }
    uint32_t online = 1;
    for (uint32_t i = 1; i < MAX_CPUS; i++) {
        if (!released[i])
            continue;
        struct cpu *c = cpu_at(i);
        const char *refused = __atomic_load_n(&c->start_refused, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&c->online, __ATOMIC_ACQUIRE)) {
            online++;
            timer_cpu_events_log(c->index);
        } else if (refused != NULL) {
            klog_warn("SMP: processor %u (APIC %u) is not used: %s", c->index, c->apic_id,
                      refused);
            *problem = "a processor could not use the boot processor's FPU settings";
        } else {
            *problem = "a processor did not come online in time";
        }
    }
    return online;
}

/* Called by sched_enter_cpu() when CPU `c` is ready for threads. */
void smp_cpu_online(struct cpu *c);
void smp_cpu_online(struct cpu *c)
{
    __atomic_or_fetch(&online_mask, 1ull << c->index, __ATOMIC_SEQ_CST);
    /*
     * Until this moment the CPU was not in online_mask, so TLB shootdowns
     * skipped it - yet it ran kernel code on the kernel's page tables
     * since it was parked, and a CPU may cache translations of ANY mapped
     * address, even ones it never touched (speculation). Kernel mappings
     * are global and survive CR3 loads. So it may hold translations of
     * memory the boot CPU has meanwhile unmapped and reused (heap pages,
     * thread stacks), and would read stale data through them. Forget
     * everything now, AFTER joining the mask: an unmap before this point
     * is covered by the flush, one after it by the shootdown.
     */
    tlb_flush_local_everything();
    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------ the IPI vectors -- */

bool smp_kick(uint32_t index)
{
    struct cpu *c = cpu_at(index);
    if (c == NULL || !c->online || index == this_cpu_index())
        return true;
    return lapic_send_ipi(c->apic_id, VECTOR_RESCHEDULE);
}

void smp_timer_interrupt(const struct interrupt_frame *frame)
{
    lapic_eoi();
    this_cpu()->timer_ticks++;          /* every local timer interrupt */
    /* In one-shot mode the timer also fires for sleepers' deadlines
     * (drivers/timer.c, PRECISE EVENTS): those are handled there, and only
     * an interrupt that is also this CPU's tick goes on. While the CPU
     * idles its tick is stretched to once a second (TICKLESS IDLE): the
     * chores below then run that rarely, which they allow. */
    if (!timer_lapic_event())
        return;
    profile_sample(frame);              /* one per tick, while a profile runs */
    /* The boot CPU's timer may also be the clock (timer.c). That tick
     * does the scheduler's local part itself while only one CPU runs. */
    if (this_cpu_index() == 0 && timer_uses_lapic()) {
        timer_lapic_tick();
        if (!smp_active())
            return;
    } else if (smp_active()) {
        /* Every CPU's tick may wake the threads whose deadline has come,
         * not only the boot CPU's: under emulation a host may stop one
         * virtual CPU for milliseconds, and its sleepers would wait for it.
         * The clock is read, not counted, so it is the same time whichever
         * CPU asks (timer.c), and an early peek keeps this cheap. */
        sched_tick();
    }
    sched_local_tick();
    timer_events_watchdog();                /* looks at the others' timers now and then */
    uint64_t repairs = this_cpu()->tsc_adjust_repairs;
    tsc_adjust_check(timer_ticks());        /* does something once a minute */
    if (this_cpu()->tsc_adjust_repairs != repairs)
        timer_lapic_rearm();                /* a TSC deadline was armed on the old TSC */
    cpu_sensors_tick();                     /* the System Monitor asked? (one compare) */
    cpu_power_tick();                       /* a new power profile? (one compare) */
}

static void pause_if_asked(void);

void smp_reschedule_interrupt(void)
{
    /* The sender already set our need_resched (if it wants a switch); the
     * switch happens at the end of this interrupt (sched_irq_exit). The
     * same IPI also carries "pause" requests (see the top). */
    this_cpu()->ipis_received++;
    this_cpu()->kicks_received++;
    lapic_eoi();
    timer_lapic_check();                    /* the timer watchdog's kick (timer.c) */
    /* What a CPU whose tick is stopped is kicked for (timer_kick_tickless):
     * one compare each, as in the tick. */
    cpu_sensors_tick();
    cpu_power_tick();
    pause_if_asked();
}

void smp_tlb_interrupt(void)
{
    this_cpu()->ipis_received++;
    smp_handle_requests();
    lapic_eoi();
}

/* ------------------------------------------------------- TLB shootdown -- */

enum request_kind {
    REQUEST_PAGES,          /* forget [start, start + pages pages)        */
    REQUEST_LEAVE_SPACE,    /* stop using `space`                         */
};

/* The one request slot (see the top). Written by the lock holder before it
 * sets `pending` (smp_requests_pending); read by the targets after. */
static struct {
    enum request_kind kind;
    uintptr_t         start;
    size_t            pages;
    const void       *space;
} request;
static struct spinlock request_lock = SPINLOCK_INIT("TLB shootdown");

/* Above this many pages, flushing everything is cheaper than invlpg one
 * by one (and a full flush is always correct). */
#define FULL_FLUSH_PAGES 32

void smp_handle_requests(void)
{
    /* Interrupts off: a TLB IPI arriving in the middle must not run this
     * again (it would clear our bit of a LATER request it hadn't done). */
    uint64_t flags = irq_save();
    uint64_t me = 1ull << this_cpu_index();
    if (__atomic_load_n(&smp_requests_pending, __ATOMIC_ACQUIRE) & me) {
        switch (request.kind) {
        case REQUEST_PAGES:
            if (request.pages > FULL_FLUSH_PAGES) {
                tlb_flush_local_everything();
            } else {
                for (size_t i = 0; i < request.pages; i++)
                    invlpg(request.start + i * PAGE_SIZE);
            }
            break;
        case REQUEST_LEAVE_SPACE:
            vmm_leave_space(request.space);
            break;
        }
        this_cpu()->shootdowns++;
        __atomic_and_fetch(&smp_requests_pending, ~me, __ATOMIC_RELEASE);
    }
    irq_restore(flags);
}

/* Post the request (already filled in) to `targets`, wait for all. */
static void post_and_wait(uint64_t targets)
{
    __atomic_store_n(&smp_requests_pending, targets, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        /* Not sent (this CPU's APIC never finished its last IPI, K876):
         * no answer can come, and waiting would only end in the panic
         * below naming the wrong cause. */
        if ((targets & (1ull << i)) &&
            !lapic_send_ipi(cpu_at(i)->apic_id, VECTOR_TLB_SHOOTDOWN) && !panic_in_progress())
            panic("TLB shootdown: this CPU's local APIC never finished sending its last "
                  "interrupt (CPU %u not asked)", i);
    }
    uint64_t spins = 0;
    uint64_t pending;
    while ((pending = __atomic_load_n(&smp_requests_pending, __ATOMIC_ACQUIRE)) != 0) {
        cpu_relax();
        if (panic_in_progress())
            return;             /* the others are being stopped: don't wait */
        if (++spins == (1ull << 31)) {
            uint32_t late = (uint32_t)__builtin_ctzll(pending);
            panic("TLB shootdown: CPU %u does not answer (pending mask %lx)", late, pending);
        }
    }
}

static bool begin_request(uint64_t *targets, uint64_t *flags)
{
    if (!smp_running)
        return false;
    *flags = irq_save();
    *targets &= online_mask & ~(1ull << this_cpu_index());
    if (*targets == 0) {
        irq_restore(*flags);
        return false;
    }
    /* raw: interrupts are off, so preemption needs no accounting; the
     * wait in spin_lock_contended serves other CPUs' requests meanwhile. */
    raw_spin_lock(&request_lock);
    return true;
}

static void end_request(uint64_t flags)
{
    raw_spin_unlock(&request_lock);
    irq_restore(flags);
}

/*
 * LAZY CPUS (tlb.h): of `targets`, leave each one asleep in its idle
 * thread a note instead of an interrupt - unless page tables were freed.
 * Returns the targets that still need the interrupt; *deferred gets the
 * ones that got a note, *forced counts those asleep but interrupted
 * anyway. Called after the entries were changed (tlb_invalidate_range's
 * fence); each note is a sequentially consistent compare-and-swap, which
 * also publishes those changes to the CPU that reads it.
 */
static uint64_t defer_to_lazy(uint64_t targets, bool tables_freed, uint64_t *deferred,
                              uint64_t *forced)
{
    uint64_t send = 0;
    *deferred = 0;
    *forced = 0;
    for (uint64_t rest = targets; rest != 0; rest &= rest - 1) {
        uint32_t i = (uint32_t)__builtin_ctzll(rest);
        uint64_t bit = 1ull << i;
        volatile uint64_t *word = &cpu_at(i)->tlb_lazy;
        uint64_t seen = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        if (tables_freed) {
            if (seen & TLB_LAZY_ASLEEP)
                (*forced)++;
            send |= bit;
            continue;
        }
        /* A note if it sleeps (tlb.h: the count makes every note a new
         * value), else the interrupt. */
        if (tlb_lazy_note(word, seen))
            *deferred |= bit;
        else
            send |= bit;
    }
    return send;
}

void smp_tlb_shootdown(uint64_t targets, uintptr_t start, size_t pages,
                       enum tlb_cause cause, bool tables_freed)
{
    if (!smp_running || pages == 0) {
        uint64_t flags = irq_save();
        tlb_count(cause, 0, 0, 0, 0);
        irq_restore(flags);
        return;
    }
    uint64_t flags = irq_save();
    targets &= online_mask & ~(1ull << this_cpu_index());
    uint64_t deferred = 0, forced = 0;
    targets = defer_to_lazy(targets, tables_freed, &deferred, &forced);
    tlb_count(cause, 1, (uint64_t)popcount64(targets),
              (uint64_t)popcount64(deferred), forced);
    if (targets != 0) {
        /* raw: interrupts are off (see begin_request). */
        raw_spin_lock(&request_lock);
        request.kind = REQUEST_PAGES;
        request.start = start;
        request.pages = pages;
        request.space = NULL;
        post_and_wait(targets);
        raw_spin_unlock(&request_lock);
    }
    irq_restore(flags);
}

void smp_leave_space(uint64_t targets, const void *space)
{
    uint64_t flags;
    if (!begin_request(&targets, &flags))
        return;
    /* Must run ON each target: never deferred, lazy or not. */
    uint64_t asleep = 0;
    for (uint64_t rest = targets; rest != 0; rest &= rest - 1)
        if (__atomic_load_n(&cpu_at((uint32_t)__builtin_ctzll(rest))->tlb_lazy,
                            __ATOMIC_RELAXED) & TLB_LAZY_ASLEEP)
            asleep++;
    tlb_count(TLB_CAUSE_LEAVE_SPACE, 1, (uint64_t)popcount64(targets), 0, asleep);
    request.kind = REQUEST_LEAVE_SPACE;
    request.start = 0;
    request.pages = 0;
    request.space = space;
    post_and_wait(targets);
    end_request(flags);
}

/* ------------------------------------------------- pausing the others -- */

static struct mutex pause_mutex = MUTEX_INIT(pause_mutex, "CPU pause");
static volatile uint64_t pause_requested;   /* asked, not yet stopped     */
static volatile uint64_t paused;            /* stopped, spinning          */
static volatile bool     pause_release;     /* smp_resume_others() says go */
static bool              pause_active;      /* between pause and resume   */
static volatile bool     pause_halts;       /* smp_halt_others: for good  */

/* How long the others may take to reach a clean moment. They normally do
 * within microseconds; a CPU that doesn't in this time is stuck. */
#define PAUSE_TIMEOUT_SPINS (1ull << 32)
#define PAUSE_RESEND_SPINS  (1ull << 14)

/* In the reschedule IPI's handler: interrupts off, irq_nesting 1. */
static void pause_if_asked(void)
{
    uint64_t me = 1ull << this_cpu_index();
    if (!(__atomic_load_n(&pause_requested, __ATOMIC_ACQUIRE) & me))
        return;
    /* A clean moment? The interrupted code holds no spinlock (raw locks
     * are only held with interrupts off, so they can't be interrupted),
     * and this isn't an interrupt that arrived inside another one. */
    if (this_cpu_preempt_count() != 0 || this_cpu_irq_nesting() != 1)
        return;                         /* the next IPI will ask again */

    __atomic_or_fetch(&paused, me, __ATOMIC_ACQ_REL);
    __atomic_and_fetch(&pause_requested, ~me, __ATOMIC_ACQ_REL);
    /* The end of a shutdown without power-off: stand still for good,
     * halted (interrupts are off here), not spinning at full power. */
    if (__atomic_load_n(&pause_halts, __ATOMIC_ACQUIRE))
        cpu_halt_forever();
    while (!__atomic_load_n(&pause_release, __ATOMIC_ACQUIRE)) {
        cpu_relax();
        smp_service_requests();         /* TLB requests from the pauser */
    }
    __atomic_and_fetch(&paused, ~me, __ATOMIC_RELEASE);
}

void smp_pause_others(void)
{
    /* Serialised by a mutex, not a spinlock: a second pauser must SLEEP
     * while it waits - spinning with a spinlock held, its CPU could never
     * reach a clean moment, and the first pauser would wait forever. */
    sched_assert_may_block();
    mutex_lock(&pause_mutex);
    /* From here this thread stays on this CPU until smp_resume_others(). */
    preempt_disable();
    pause_active = true;
    if (!smp_running)
        return;                         /* nobody else runs anything */

    uint64_t me = 1ull << this_cpu_index();
    uint64_t targets = online_mask & ~me;
    if (targets == 0)
        return;
    __atomic_store_n(&pause_release, false, __ATOMIC_RELEASE);
    __atomic_store_n(&pause_requested, targets, __ATOMIC_RELEASE);

    uint64_t spins = 0;
    uint64_t waiting;
    while ((waiting = __atomic_load_n(&pause_requested, __ATOMIC_ACQUIRE)) != 0) {
        if (spins % PAUSE_RESEND_SPINS == 0) {
            for (uint32_t i = 0; i < MAX_CPUS; i++)
                if (waiting & (1ull << i))
                    lapic_send_ipi(cpu_at(i)->apic_id, VECTOR_RESCHEDULE);
        }
        cpu_relax();
        smp_service_requests();
        if (++spins == PAUSE_TIMEOUT_SPINS)
            panic("CPU %u does not pause (pending mask %lx)",
                  (uint32_t)__builtin_ctzll(waiting), waiting);
    }
}

void smp_resume_others(void)
{
    KASSERT(pause_active && mutex_is_held_by_me(&pause_mutex));
    __atomic_store_n(&pause_release, true, __ATOMIC_RELEASE);
    /* Wait until all have left the loop, so a following pause can't find
     * one still spinning in the old one. */
    while (__atomic_load_n(&paused, __ATOMIC_ACQUIRE) != 0)
        cpu_relax();
    pause_active = false;
    preempt_enable();
    mutex_unlock(&pause_mutex);
}

void smp_halt_others(void)
{
    __atomic_store_n(&pause_halts, true, __ATOMIC_RELEASE);
    smp_pause_others();                 /* never resumed */
}

bool smp_others_paused(void)
{
    return pause_active && mutex_is_held_by_me(&pause_mutex);
}

/* ----------------------------------------------------------- the panic -- */

void smp_stop_others(void)
{
    if (cpu_count() <= 1)
        return;
    uint32_t me = this_cpu_index();
    /* Every CPU we know, parked or running: an NMI reaches them all.
     * (Without a local APIC set up there is no way to send one - but
     * then no other CPU runs kernel threads either.) */
    if (!smp_running)
        return;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c != NULL && i != me)
            lapic_send_nmi(c->apic_id);
    }
}
