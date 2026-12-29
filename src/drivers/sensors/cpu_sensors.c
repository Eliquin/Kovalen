/*
 * cpu_sensors.c - what the processor measures about itself: temperatures,
 * clocks, core voltage, energy, throttling. See sensors.h, abi/hwinfo.h.
 *
 * WHERE THE NUMBERS LIVE: MODEL-SPECIFIC REGISTERS
 * Intel processors keep their sensors in MSRs, read with `rdmsr`:
 *
 *   IA32_THERM_STATUS 0x19C       per core: how far below TjMax it is (the
 *                                 "digital readout", bits 22:16), and sticky
 *                                 "it happened" bits: thermal throttling,
 *                                 PROCHOT, power limit
 *   IA32_PACKAGE_THERM_STATUS     the same for the whole package
 *   0x1B1
 *   MSR_TEMPERATURE_TARGET 0x1A2  TjMax (bits 23:16) and the offset the
 *                                 firmware throttles below it (29:24)
 *   IA32_APERF/MPERF 0xE8/0xE7    two counters per logical processor: MPERF
 *                                 at the base (TSC) rate while running,
 *                                 APERF at the real rate. Their ratio over
 *                                 an interval is the real clock.
 *   IA32_PERF_STATUS 0x198        the current ratio (15:8) and core voltage
 *                                 (47:32, in 1/8192 V, on Sandy Bridge and
 *                                 later client processors)
 *   MSR_RAPL_POWER_UNIT 0x606     the units of the energy counters
 *   MSR_PKG/PP0/PP1/DRAM_ENERGY   energy used since power-on, counters that
 *   0x611/0x639/0x641/0x619       wrap at 32 bits: power = delta / time
 *   MSR_PKG_POWER_LIMIT 0x610     PL1 and PL2: what the firmware allows
 *   MSR_PLATFORM_INFO 0xCE        base and lowest ratio
 *   MSR_TURBO_RATIO_LIMIT 0x1AD   the highest ratios by active cores
 *   C-state residency             0x60D, 0x3F8-0x3FA, 0x630-0x632 package;
 *                                 0x3FC-0x3FE per core
 *   MSR_CORE_PERF_LIMIT_REASONS   why the clock is held below what was
 *   0x64F                         asked, now and since last cleared
 *   MSR_PLATFORM_ENERGY_COUNTER   PSys: the whole platform's energy, and
 *   0x64D                         MSR_PKG_CST_CONFIG_CONTROL 0xE2, the
 *                                 package C-state limit - both only planned
 *                                 here; the power kit reads them
 *                                 (src/drivers/power/power_meter.c)
 *
 * WHICH ONES ARE READ (cpu_sensors_plan)
 * Only what CPUID promises: the thermal ones when CPUID 6 says "digital
 * thermal sensor" / "package thermal management", APERF/MPERF when CPUID
 * 6 ECX bit 0 is set, PERF_STATUS with EIST. The rest are not in the
 * architecture: they are read only on Intel family 6 client models that
 * have them (Sandy Bridge to Meteor Lake, the list below), and never in a
 * virtual machine, which may report a real model and refuse its
 * registers. Even then every read is msr_read_safe(): a #GP becomes
 * "not available". Nothing here writes an MSR.
 *
 * READING ON EVERY PROCESSOR, CHEAPLY
 * Temperatures, APERF/MPERF and voltage belong to one core: only that
 * core can read them. Instead of interrupting all of them with a message
 * (an IPI) and waiting with interrupts off, a request number is raised;
 * each processor's own timer interrupt (1000 a second, smp.c) compares it
 * with the last one it served - one comparison - and if it is new, reads
 * its few registers into its slot. An idle processor's tick is stopped
 * (tickless idle): those are sent the reschedule IPI, which does the same
 * comparison, and each looks once more as it stops its tick. The caller reads its own processor at
 * once and sleeps a millisecond at a time, at most CORE_WAIT_MS, for the
 * others. A processor that does not answer in time keeps its previous
 * values, reported without HWINFO_CORE_ANSWERED. Requests come from
 * programs at their refresh rate (the System Monitor: once a second by
 * default), so the cost is a handful of rdmsr per processor per second.
 *
 * A slot is written by its processor while the caller may read it, so it
 * carries a sequence number, odd while being written (a seqlock): the
 * reader copies, checks the number did not change and was even, else
 * tries again.
 */
#include "arch/x86_64/spec.h"
#include "drivers/sensors/sensors.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/cpu_info.h"
#include "arch/x86_64/fpu.h"
#include "boot/boot_info.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tsc.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "lib/string.h"

#define MSR_BIOS_SIGN_ID            0x8B
#define MSR_PLATFORM_INFO           0xCE
#define MSR_MPERF                   0xE7
#define MSR_APERF                   0xE8
#define MSR_PERF_STATUS             0x198
#define MSR_THERM_STATUS            0x19C
#define MSR_MISC_ENABLE             0x1A0
#define MSR_TEMPERATURE_TARGET      0x1A2
#define MSR_TURBO_RATIO_LIMIT       0x1AD
#define MSR_PACKAGE_THERM_STATUS    0x1B1
#define MSR_PKG_C3_RESIDENCY        0x3F8
#define MSR_PKG_C6_RESIDENCY        0x3F9
#define MSR_PKG_C7_RESIDENCY        0x3FA
#define MSR_CORE_C3_RESIDENCY       0x3FC
#define MSR_CORE_C6_RESIDENCY       0x3FD
#define MSR_CORE_C7_RESIDENCY       0x3FE
#define MSR_RAPL_POWER_UNIT         0x606
#define MSR_PKG_C2_RESIDENCY        0x60D
#define MSR_PKG_POWER_LIMIT         0x610
#define MSR_PKG_ENERGY_STATUS       0x611
#define MSR_PKG_POWER_INFO          0x614
#define MSR_DRAM_ENERGY_STATUS      0x619
#define MSR_PKG_C8_RESIDENCY        0x630
#define MSR_PKG_C9_RESIDENCY        0x631
#define MSR_PKG_C10_RESIDENCY       0x632
#define MSR_PP0_ENERGY_STATUS       0x639
#define MSR_PP1_ENERGY_STATUS       0x641
#define MSR_CORE_PERF_LIMIT_REASONS 0x64F

#define CORE_WAIT_MS 12                 /* a dozen ticks for the others     */

/* ------------------------------------------------------------- the plan -- */

/* Intel family 6 client processors with the RAPL, platform-info, turbo
 * ratio, temperature-target and C-state registers this file reads (Intel
 * SDM volume 4, the tables for each microarchitecture). */
static const uint8_t client_models[] = {
    0x2A, 0x3A,                         /* Sandy Bridge, Ivy Bridge          */
    0x3C, 0x45, 0x46,                   /* Haswell                           */
    0x3D, 0x47,                         /* Broadwell                         */
    0x4E, 0x5E,                         /* Skylake                           */
    0x8E, 0x9E,                         /* Kaby, Coffee, Whiskey, Amber Lake */
    0xA5, 0xA6,                         /* Comet Lake (the Legion: 0xA5)     */
    0x66,                               /* Cannon Lake                       */
    0x7D, 0x7E,                         /* Ice Lake                          */
    0x8C, 0x8D,                         /* Tiger Lake                        */
    0xA7,                               /* Rocket Lake                       */
    0x97, 0x9A,                         /* Alder Lake                        */
    0xB7, 0xBA, 0xBF,                   /* Raptor Lake                       */
    0xAA, 0xAC,                         /* Meteor Lake                       */
};
/* Of those, the ones from Skylake on: MSR_CORE_PERF_LIMIT_REASONS is 0x64F
 * there (Haswell had it elsewhere), and package C8-C10 exist. */
#define FIRST_SKYLAKE_INDEX 7

static int client_model_index(uint32_t model)
{
    for (size_t i = 0; i < sizeof client_models; i++)
        if (client_models[i] == model)
            return (int)i;
    return -1;
}

uint64_t cpu_sensors_plan(const struct cpu_sensor_id *id)
{
    if (!id->intel || id->family < 6)
        return 0;                       /* AMD and others: not in this round */
    uint64_t plan = HWINFO_MSR_MICROCODE | HWINFO_MSR_MISC_ENABLE;   /* architectural */
    if (id->cpuid6_eax & (1u << 0))
        plan |= HWINFO_MSR_THERM_STATUS;
    if (id->cpuid6_eax & (1u << 6))
        plan |= HWINFO_MSR_PKG_THERM;
    if (id->cpuid6_ecx & (1u << 0))
        plan |= HWINFO_MSR_APERF_MPERF;
    if (id->cpuid1_ecx & (1u << 7))
        plan |= HWINFO_MSR_PERF_STATUS;
    int index = id->family == 6 ? client_model_index(id->model) : -1;
    if (index < 0 || id->hypervisor)
        return plan;
    plan |= HWINFO_MSR_PLATFORM_INFO | HWINFO_MSR_TURBO_RATIOS | HWINFO_MSR_RAPL_UNIT |
            HWINFO_MSR_PKG_ENERGY | HWINFO_MSR_PP0_ENERGY | HWINFO_MSR_PP1_ENERGY |
            HWINFO_MSR_DRAM_ENERGY | HWINFO_MSR_PKG_POWER_LIMIT | HWINFO_MSR_PKG_POWER_INFO |
            HWINFO_MSR_PKG_CSTATES | HWINFO_MSR_CORE_CSTATES | HWINFO_MSR_PKG_CST_CONFIG;
    if (id->cpuid6_eax & (1u << 0))
        plan |= HWINFO_MSR_TEMP_TARGET;
    /* MSR_PLATFORM_ENERGY_COUNTER (0x64D, PSys) is in the Skylake table
     * (SDM vol. 4, table 2-39) and the later client tables that build on
     * it; it reads 0 where the platform and firmware did not enable it
     * (the power kit says so: HWINFO_EDOM_ZERO). */
    if (index >= FIRST_SKYLAKE_INDEX)
        plan |= HWINFO_MSR_PERF_LIMITS | HWINFO_MSR_PSYS_ENERGY;
    return plan;
}

/* ------------------------------------------------- the per-core slots -- */

struct core_slot {
    volatile uint32_t seq;              /* odd while its processor writes   */
    volatile uint64_t served;           /* the request it last answered     */
    struct hwinfo_core core;            /* its last reading                 */
};

static struct core_slot slots[MAX_CPUS];
static volatile uint64_t request;       /* raised by each cpu_sensors_read  */
static uint64_t plan;                   /* set once, before the first request */
static bool plan_ready;
static struct cpu_sensor_id identity;
static struct mutex read_lock = MUTEX_INIT(read_lock, "sensors");

/* Read one MSR if the plan has it; true if the processor gave it. */
static bool try_msr(uint64_t bit, uint32_t msr, uint64_t *value)
{
    if (!(plan & bit))
        return false;
    return msr_read_safe(msr, value) == 0;
}

/* This processor reads its own registers into its slot. Interrupts are
 * off (the timer interrupt, or the caller's irq_save). */
static void read_this_core(uint64_t for_request)
{
    uint32_t index = this_cpu_index();
    if (index >= MAX_CPUS)
        return;
    struct core_slot *slot = &slots[index];
    struct hwinfo_core c;
    memset(&c, 0, sizeof c);
    c.index = index;
    c.apic_id = this_cpu()->apic_id;
    if (try_msr(HWINFO_MSR_THERM_STATUS, MSR_THERM_STATUS, &c.therm_status))
        c.valid |= HWINFO_CORE_THERM;
    if (try_msr(HWINFO_MSR_PERF_STATUS, MSR_PERF_STATUS, &c.perf_status))
        c.valid |= HWINFO_CORE_PERF_STATUS;
    /* APERF, MPERF and the TSC as close together as possible: their
     * ratios are what matters. */
    if ((plan & HWINFO_MSR_APERF_MPERF) && msr_read_safe(MSR_MPERF, &c.mperf) == 0 &&
        msr_read_safe(MSR_APERF, &c.aperf) == 0)
        c.valid |= HWINFO_CORE_APERF_MPERF;
    c.tsc = tsc_read_raw();
    if (try_msr(HWINFO_MSR_CORE_CSTATES, MSR_CORE_C3_RESIDENCY, &c.core_c3))
        c.valid |= HWINFO_CORE_C3;
    if (try_msr(HWINFO_MSR_CORE_CSTATES, MSR_CORE_C6_RESIDENCY, &c.core_c6))
        c.valid |= HWINFO_CORE_C6;
    if (try_msr(HWINFO_MSR_CORE_CSTATES, MSR_CORE_C7_RESIDENCY, &c.core_c7))
        c.valid |= HWINFO_CORE_C7;
    if (c.valid & (HWINFO_CORE_C3 | HWINFO_CORE_C6 | HWINFO_CORE_C7))
        c.valid |= HWINFO_CORE_CSTATES;
    c.read_ms = timer_uptime_ms();

    slot->seq++;                                        /* odd: writing   */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot->core = c;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot->seq++;                                        /* even: done     */
    __atomic_store_n(&slot->served, for_request, __ATOMIC_RELEASE);
}

void cpu_sensors_tick(void)
{
    /* Before the first request (and almost always after it): one load
     * and one compare. */
    uint64_t wanted = __atomic_load_n(&request, __ATOMIC_ACQUIRE);
    uint32_t index = this_cpu_index();
    if (__builtin_expect(index >= MAX_CPUS || slots[index].served == wanted, 1))
        return;
    if (!__atomic_load_n(&plan_ready, __ATOMIC_ACQUIRE))
        return;
    read_this_core(wanted);
}

/* Copy slot `index` without tearing it; false if its processor kept
 * writing. */
static bool copy_slot(uint32_t index, struct hwinfo_core *out, uint64_t *served)
{
    struct core_slot *slot = &slots[index];
    for (int attempt = 0; attempt < 8; attempt++) {
        uint32_t before = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        if (before & 1) {
            cpu_relax();
            continue;
        }
        *served = __atomic_load_n(&slot->served, __ATOMIC_ACQUIRE);
        *out = slot->core;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&slot->seq, __ATOMIC_RELAXED) == before)
            return true;
    }
    return false;
}

/* The identity and the plan, once. */
static void prepare(void)
{
    if (plan_ready)
        return;
    const struct cpu_info *info = cpu_info();
    uint32_t a, b, c, d;
    cpuid(0, &a, &b, &c, &d);
    uint32_t max_leaf = a;
    identity.intel = strcmp(info->vendor, "GenuineIntel") == 0;
    identity.hypervisor = info->hypervisor;
    identity.family = info->family;
    identity.model = info->model;
    if (max_leaf >= 1) {
        cpuid(1, &a, &b, &c, &d);
        identity.cpuid1_ecx = c;
    }
    if (max_leaf >= 6) {
        cpuid(6, &a, &b, &c, &d);
        identity.cpuid6_eax = a;
        identity.cpuid6_ecx = c;
    }
    plan = cpu_sensors_plan(&identity);
    __atomic_store_n(&plan_ready, true, __ATOMIC_RELEASE);
}

uint64_t cpu_sensors_current_plan(void)
{
    prepare();
    return plan;
}

/* The registers of the whole package, read on whichever processor we are. */
static void read_package(struct hwinfo_cpu *out)
{
    struct { uint64_t bit; uint32_t msr; uint64_t *value; } const list[] = {
        { HWINFO_MSR_PLATFORM_INFO,   MSR_PLATFORM_INFO,        &out->platform_info },
        { HWINFO_MSR_TURBO_RATIOS,    MSR_TURBO_RATIO_LIMIT,    &out->turbo_ratio_limit },
        { HWINFO_MSR_TEMP_TARGET,     MSR_TEMPERATURE_TARGET,   &out->temperature_target },
        { HWINFO_MSR_PKG_THERM,       MSR_PACKAGE_THERM_STATUS, &out->package_therm },
        { HWINFO_MSR_RAPL_UNIT,       MSR_RAPL_POWER_UNIT,      &out->rapl_unit },
        { HWINFO_MSR_PKG_POWER_LIMIT, MSR_PKG_POWER_LIMIT,      &out->pkg_power_limit },
        { HWINFO_MSR_PKG_POWER_INFO,  MSR_PKG_POWER_INFO,       &out->pkg_power_info },
        { HWINFO_MSR_PKG_ENERGY,      MSR_PKG_ENERGY_STATUS,    &out->pkg_energy },
        { HWINFO_MSR_PP0_ENERGY,      MSR_PP0_ENERGY_STATUS,    &out->pp0_energy },
        { HWINFO_MSR_PP1_ENERGY,      MSR_PP1_ENERGY_STATUS,    &out->pp1_energy },
        { HWINFO_MSR_DRAM_ENERGY,     MSR_DRAM_ENERGY_STATUS,   &out->dram_energy },
        { HWINFO_MSR_PERF_LIMITS,     MSR_CORE_PERF_LIMIT_REASONS, &out->perf_limit_reasons },
        { HWINFO_MSR_MISC_ENABLE,     MSR_MISC_ENABLE,          &out->misc_enable },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        if (!(plan & list[i].bit))
            continue;
        out->msr_tried |= list[i].bit;
        if (msr_read_safe(list[i].msr, list[i].value) == 0)
            out->msr_valid |= list[i].bit;
    }
    /* The microcode revision: the SDM's recipe writes 0 to the register
     * first; we never write MSRs, so only CPUID 1 (which latches it on
     * current processors) and the read. */
    if (plan & HWINFO_MSR_MICROCODE) {
        uint32_t a, b, c, d;
        cpuid(1, &a, &b, &c, &d);
        out->msr_tried |= HWINFO_MSR_MICROCODE;
        if (msr_read_safe(MSR_BIOS_SIGN_ID, &out->microcode) == 0)
            out->msr_valid |= HWINFO_MSR_MICROCODE;
    }
    if (plan & HWINFO_MSR_PKG_CSTATES) {
        struct { uint32_t msr; uint64_t *value; } const c[] = {
            { MSR_PKG_C2_RESIDENCY, &out->pkg_c2 }, { MSR_PKG_C3_RESIDENCY, &out->pkg_c3 },
            { MSR_PKG_C6_RESIDENCY, &out->pkg_c6 }, { MSR_PKG_C7_RESIDENCY, &out->pkg_c7 },
            { MSR_PKG_C8_RESIDENCY, &out->pkg_c8 }, { MSR_PKG_C9_RESIDENCY, &out->pkg_c9 },
            { MSR_PKG_C10_RESIDENCY, &out->pkg_c10 },
        };
        out->msr_tried |= HWINFO_MSR_PKG_CSTATES;
        for (size_t i = 0; i < sizeof c / sizeof c[0]; i++)
            if (msr_read_safe(c[i].msr, c[i].value) == 0)
                out->msr_valid |= HWINFO_MSR_PKG_CSTATES;   /* any of them */
    }
    out->package_tsc = tsc_read_raw();
    out->package_ms = timer_uptime_ms();
}

_Static_assert(HWINFO_FEATURE_AVX == CPU_FEATURE_AVX && HWINFO_FEATURE_AVX2 == CPU_FEATURE_AVX2 &&
               HWINFO_FEATURE_AVX512F == CPU_FEATURE_AVX512F &&
               HWINFO_FEATURE_XSAVE == CPU_FEATURE_XSAVE, "abi/hwinfo.h's feature bits");

void cpu_sensors_read(struct hwinfo_cpu *out)
{
    prepare();
    const struct cpu_info *info = cpu_info();
    strlcpy(out->vendor, info->vendor, sizeof out->vendor);
    strlcpy(out->brand, info->brand, sizeof out->brand);
    const char *hv = cpu_hypervisor_name();
    strlcpy(out->hypervisor, hv != NULL ? hv : "", sizeof out->hypervisor);
    out->family = info->family;
    out->model = info->model;
    out->stepping = info->stepping;
    out->features = info->features;
    out->cpuid6_eax = identity.cpuid6_eax;
    out->cpuid6_ecx = identity.cpuid6_ecx;
    out->cpuid1_ecx = identity.cpuid1_ecx;
    out->tsc_hz = timer_tsc_hz();
    out->spec_flags = spec_flags();
    out->arch_capabilities = spec_arch_capabilities();
    out->xcr0 = fpu_xcr0();
    out->fpu_state_size = (uint32_t)fpu_state_size();
    out->fpu_thread_cost = (uint32_t)fpu_state_cost();
    out->fpu_flags = HWINFO_FPU_REPORTED |
                     (fpu_xsave_enabled() ? HWINFO_FPU_XSAVE : 0) |
                     (fpu_mode() == FPU_MODE_XSAVEOPT ? HWINFO_FPU_XSAVEOPT : 0) |
                     (boot_cmdline_has("noxsave") ? HWINFO_FPU_NOXSAVE : 0);

    /* One request at a time: a second program waits for the first. */
    mutex_lock(&read_lock);
    uint64_t wanted = __atomic_add_fetch(&request, 1, __ATOMIC_ACQ_REL);
    uint64_t flags = irq_save();
    read_this_core(wanted);             /* our own processor, at once      */
    read_package(out);
    irq_restore(flags);

    /* The others answer on their next tick; one idling with its tick
     * stopped (drivers/timer.c, TICKLESS IDLE) is kicked now. */
    timer_kick_tickless();
    uint64_t online = smp_active() ? smp_online_cpus() : (1ull << this_cpu_index());
    for (uint32_t waited = 0; waited < CORE_WAIT_MS; waited++) {
        bool all = true;
        for (uint32_t i = 0; i < MAX_CPUS && all; i++)
            if ((online & (1ull << i)) && slots[i].served != wanted)
                all = false;
        if (all)
            break;
        thread_sleep_ms(1);
    }

    uint32_t count = 0, answered = 0;
    for (uint32_t i = 0; i < MAX_CPUS && count < HWINFO_CPUS_MAX; i++) {
        if (!(online & (1ull << i)))
            continue;
        struct hwinfo_core core;
        uint64_t served = 0;
        if (!copy_slot(i, &core, &served)) {
            memset(&core, 0, sizeof core);
            core.index = i;
        }
        core.index = i;                 /* (a never-answered slot is zero) */
        const struct cpu *c = cpu_at(i);
        if (c != NULL) {                /* written once, as it started */
            core.package = (uint16_t)c->topology.package;
            core.core = (uint16_t)c->topology.core;
            core.thread = (uint8_t)c->topology.thread;
            core.core_type = c->topology.core_type;
            core.topology = c->topology.source;
        }
        if (served == wanted) {
            core.valid |= HWINFO_CORE_ANSWERED;
            answered++;
        }
        out->cores[count++] = core;
    }
    mutex_unlock(&read_lock);
    out->core_count = count;
    out->answered = answered;
    struct smp_topology_counts layout;
    smp_topology_count(&layout);
    out->physical_cores = layout.cores;
    out->packages = layout.packages;
    out->performance_cores = layout.performance_cores;
    out->efficient_cores = layout.efficient_cores;
    out->cpus = count;
    /* What the cores read counts as tried/valid for the whole answer. */
    uint64_t per_core = plan & (HWINFO_MSR_THERM_STATUS | HWINFO_MSR_APERF_MPERF |
                                HWINFO_MSR_PERF_STATUS | HWINFO_MSR_CORE_CSTATES);
    out->msr_tried |= per_core;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = out->cores[i].valid;
        if (v & HWINFO_CORE_THERM)       out->msr_valid |= HWINFO_MSR_THERM_STATUS;
        if (v & HWINFO_CORE_APERF_MPERF) out->msr_valid |= HWINFO_MSR_APERF_MPERF;
        if (v & HWINFO_CORE_PERF_STATUS) out->msr_valid |= HWINFO_MSR_PERF_STATUS;
        if (v & HWINFO_CORE_CSTATES)     out->msr_valid |= HWINFO_MSR_CORE_CSTATES;
    }
}
