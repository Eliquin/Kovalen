/*
 * abi/hwinfo.h - SYS_HWINFO (81): read-only hardware inventory and
 * sensors, for the System Monitor (user/programs/sysmon/). Shared by the
 * kernel (src/proc/syscall_hwinfo.c, src/drivers/sensors/) and programs:
 * only fixed-size types, every layout checked below.
 *
 *   SYS_HWINFO(op, void *out, size_t size, uint64_t index)  -> bytes written
 *
 *   op                  out                        index    what
 *   HWINFO_CPU          struct hwinfo_cpu          0        CPUID identity, temperatures,
 *                                                           clocks, voltage, energy, throttling
 *   HWINFO_SMBIOS       struct hwinfo_smbios       0        the firmware's inventory (SMBIOS)
 *   HWINFO_ACPI         struct hwinfo_acpi         0        the ACPI tables' headers;
 *                                                           version 2: the AML interpreter
 *   HWINFO_PCI          struct hwinfo_pci          0        every PCI device, its driver
 *   HWINFO_USB          struct hwinfo_usb          0        every USB device Kovalen set up
 *   HWINFO_NVME         struct hwinfo_nvme         disk     identity and SMART/health of
 *                                                           NVMe disk `index` (-ENODEV past
 *                                                           the last one)
 *   HWINFO_INTERRUPTS   struct hwinfo_interrupts   0        interrupt counts per line and CPU;
 *                                                           version 2: per source (every
 *                                                           vector: MSI, MSI-X, legacy);
 *                                                           version 3: each CPU's ticks
 *                                                           and idle sleeps (tickless);
 *                                                           version 4: when those were
 *                                                           read
 *   HWINFO_SYSTEM       struct hwinfo_system       0        kernel name, clock, TSC sync,
 *                                                           IOMMU, framebuffer, firmware;
 *                                                           version 2: Secure Boot and the
 *                                                           boot files' hash check;
 *                                                           version 3: the boot options;
 *                                                           version 4: the boot's steps
 *                                                           and their times; version 5:
 *                                                           the commit it was built from
 *                                                           (the version history below)
 *   HWINFO_LOG          char text[size]            0        the kernel log as text (root only)
 *   HWINFO_WATCHDOG     struct hwinfo_watchdog     0        the kernel watchdog's counts and
 *                                                           its last events (throttling,
 *                                                           corrected machine checks, lockups,
 *                                                           hung threads, interrupt storms,
 *                                                           NVMe critical warnings)
 *   HWINFO_DRIVERS      struct hwinfo_drivers      0        every driver built into the
 *                                                           kernel: what it is for, the
 *                                                           devices it runs, whether it
 *                                                           failed or was turned off
 *   HWINFO_POWER        struct hwinfo_power        0        the batteries, the AC adapter,
 *                                                           the lid, and what the kernel's
 *                                                           power policy is doing (see
 *                                                           "power" below): a kept answer,
 *                                                           cheap to ask once a second;
 *                                                           version 2: the processor's
 *                                                           idle states, HWP, profile;
 *                                                           version 4: the shutdown
 *                                                           (phase, last one's end)
 *   HWINFO_THERMAL      struct hwinfo_thermal      0        the firmware's temperature
 *                                                           sensors (ACPI thermal zones,
 *                                                           Intel INT3403): a kept answer
 *                                                           (see "thermal" below)
 *   HWINFO_FIRMWARE     struct hwinfo_firmware     0        the AML interpreter's counts, the
 *                                                           ACPI devices worth knowing, the
 *                                                           firmware's recent events, the
 *                                                           display backlight's levels (read
 *                                                           only; see "firmware" below)
 *   HWINFO_ENERGY       struct hwinfo_energy       0        the power kit's meters: RAPL
 *                                                           energy (package, cores,
 *                                                           graphics, DRAM, platform),
 *                                                           the battery's energy counted
 *                                                           since boot, the package C-state
 *                                                           limit, device activity (see
 *                                                           "the power kit" below).
 *                                                           index HWINFO_ENERGY_FRESH_BATTERY
 *                                                           (1): also ask the battery driver
 *                                                           to read the battery soon (at most
 *                                                           once a second, its own limit) -
 *                                                           a recorder's denser readings
 *   HWINFO_DEVICE_POWER struct hwinfo_device_power 0        each PCI function's D-state and
 *                                                           its PCIe link's ASPM state
 *   HWINFO_WAKEUPS      struct hwinfo_wakeups      0        IPIs by kind per CPU, wake-ups
 *                                                           per thread (timer or event)
 *   HWINFO_APP_ENERGY   struct hwinfo_app_energy   0        per program and resource group:
 *                                                           CPU time, wake-ups and an
 *                                                           ESTIMATE of the energy (the
 *                                                           package's, split by CPU time)
 *   HWINFO_BOOT_STAGES  struct hwinfo_boot_stages  0        the kernel's boot stages and
 *                                                           their contained workers: each
 *                                                           one's start, end, deadline and
 *                                                           outcome (see "boot stages" below)
 *   HWINFO_LOG_ENTRIES  struct hwinfo_log_entries  from     the kernel log as records (root
 *                                                           only): sequence, time, level,
 *                                                           source and text of up to 64
 *                                                           messages with sequence >= index
 *                                                           (0: from the oldest kept); see
 *                                                           "the log as records" below
 *   HWINFO_RANDOM       struct hwinfo_random       0        the kernel's random generator:
 *                                                           ready or not, where its entropy
 *                                                           came from, what each input
 *                                                           source earned and its health,
 *                                                           the saved seed (see "the random
 *                                                           generator" below). Counts only,
 *                                                           never its state
 *   HWINFO_BOOT_CHECK   struct hwinfo_boot_check   0        root only (-EPERM; an agent
 *                                                           -EACCES): the boot files the
 *                                                           kernel kept, hashed again now
 *                                                           against the list it was given,
 *                                                           and why the boot policy judged
 *                                                           as it did (`bootcheck`). Takes
 *                                                           a moment: every kept file is
 *                                                           hashed
 *
 * GROWING WITHOUT BREAKING
 * Every answer but HWINFO_LOG starts with a struct hwinfo_header whose
 * `size` is the kernel's full size of that structure and `version` its
 * layout version. The kernel writes min(size, its size) bytes and returns
 * that number: an old program with a smaller structure gets the start
 * (new fields are only ever added at the END, before nothing), a new
 * program on an old kernel sees a smaller header.size and knows which
 * fields are missing. `size` must hold at least the header (-EINVAL).
 *
 * VERSIONS
 * A layout grows by appending; each step raises `version`. The kernel
 * writes the version the caller's `size` covers: a program that asks
 * with the old, shorter structure gets the old version number with the
 * old fields, exactly as before (so a program that insists on version
 * 1 keeps working), and one that asks with the whole structure gets the
 * newest. A program accepts any version from 1 up to the one it knows
 * (and treats fields beyond header.size as absent). So far:
 *   HWINFO_INTERRUPTS  4  sources[] appended (HWINFO_INTERRUPTS_V1_SIZE
 *                         bytes or more but less than HWINFO_INTERRUPTS_V2_SIZE:
 *                         1); then cpu_idle[] (tickless idle: each CPU's
 *                         ticks, sleeps and whether its tick is stopped;
 *                         HWINFO_INTERRUPTS_V3_SIZE: 3); then
 *                         idle_sampled_us, when cpu_idle[] was read (the
 *                         whole structure: 4)
 *   HWINFO_SYSTEM      4  version 2: Secure Boot and the boot files' hash
 *                         check appended (HWINFO_SYSTEM_V1_SIZE bytes or
 *                         more: 2 needs HWINFO_SYSTEM_V2_SIZE); version 3:
 *                         the boot options (HWINFO_SYSTEM_V3_SIZE);
 *                         version 4: the boot steps' times
 *                         (HWINFO_SYSTEM_V4_SIZE bytes or more); version 5:
 *                         the commit the kernel was built from (the whole
 *                         structure). Each HWINFO_SYSTEM_Vn_SIZE is where
 *                         version n ENDS - version n+1's first field - so
 *                         a caller with an older, shorter structure gets
 *                         exactly the fields it knows and the version
 *                         those make up.
 *   HWINFO_ACPI        2  the AML interpreter's state and counts appended
 *                         (HWINFO_ACPI_V1_SIZE bytes or more but less than
 *                         the whole: 1)
 *   HWINFO_POWER       4  the processor's power management (`cpu`: idle
 *                         states, Speed Shift, the profile) appended
 *                         (HWINFO_POWER_V1_SIZE bytes or more but less
 *                         than HWINFO_POWER_V2_SIZE: 1); then
 *                         cpu_idle_sampled_us, when the idle counts were
 *                         read (HWINFO_POWER_V3_SIZE: 3); then `shutdown`,
 *                         what a shutdown is doing and how the last one
 *                         ended (the whole structure: 4; K1101, K1105)
 *   everything else    1
 *
 * WHAT IS READ, AND HOW SAFELY (src/drivers/sensors/cpu_sensors.c)
 * Model-specific registers are read only when CPUID says they exist
 * (and, for the non-architectural ones, on Intel family 6 client models
 * the code knows, never under a hypervisor), and always through a
 * fault-safe rdmsr: a register the CPU refuses gives "not available",
 * never a crash. Nothing here ever WRITES a register, an MSR, PCI
 * configuration space or the embedded controller. Per-processor values
 * (core temperature, APERF/MPERF, voltage) are read by each processor
 * itself, on its next timer tick after a request (an idle one whose
 * tick is stopped is sent the reschedule IPI); one that does not
 * answer within a few ticks keeps its previous values, marked stale.
 * NVMe health is two read-only admin commands (Get Log Page 0x02 SMART
 * and 0x01 Error Information), at most once a second per disk.
 *
 * WHO MAY: anyone reads sensors and names. Serial numbers and UUIDs
 * (SMBIOS system/board/chassis/memory, NVMe, the battery) only root: for anyone else
 * they are empty and header.flags has HWINFO_FLAG_MASKED. The kernel log
 * (HWINFO_LOG) only root: it tells a lot about the machine.
 *
 * The power kit (HWINFO_ENERGY .. HWINFO_APP_ENERGY): whole-system
 * figures for anyone, the energy counters coarse for anyone but root (as
 * HWINFO_CPU's: CVE-2020-8694); per-thread and per-program figures only
 * of the caller's own account's programs unless root (the others summed
 * into one "other accounts" line); kernel threads' wake-up counts coarse
 * for anyone but root (as SYS_STATS's CPU times).
 *
 * HWINFO_INTERRUPTS (K473): for anyone but root every COUNT in it - the
 * legacy lines (irq[], spurious), each source's count, each CPU's timer
 * ticks, IPIs and shootdowns, and cpu_idle[]'s ticks and sleeps - is
 * rounded down to a multiple of HWINFO_INTERRUPTS_COARSE (16), and
 * header.flags has HWINFO_FLAG_COARSE. Read fast and exactly, the
 * keyboard's or the mouse's line steps at each key press and release, so
 * another account could time someone's typing. Rounded, it steps only
 * at every 16th interrupt, so no two key presses in a row can be timed;
 * rates per second still read right to within 16/s, which is what
 * System Monitor shows. cpu_idle[] (K494) is KEPT for anyone but root:
 * read at most once every HWINFO_IDLE_KEPT_MS, and the same copy given
 * until then, with idle_sampled_us saying when it was read. Rounding
 * would not hide a key press there: an idle processor's sleep_us grows
 * by the whole sleep at the moment a key press ends it, and its STOPPED
 * flag clears, so a fast reader saw each press however coarse the step.
 * A copy a second old tells only how much each processor slept in each
 * second. Its counts are still rounded as above; its durations (sleep_us,
 * tickless_us) are exact, as they were when read. Root's answer is exact
 * and read now; the kernel's own `power report` reads the counts
 * directly, at the start and the end of a run.
 *
 * HWINFO_POWER's idle counts (cpu.idle_entries and each cstates[]'s
 * usage and residency_us; K508) are KEPT the same way for anyone but
 * root: one copy read at most once every HWINFO_IDLE_KEPT_MS, with
 * cpu_idle_sampled_us saying when, and cpu.flags HWINFO_CPUPM_IDLE_KEPT.
 * The residency grows by a whole sleep when a key press ends it, as
 * sleep_us does. The rest of `cpu` (the profile, HWP, the table itself)
 * is live; a new idle table (_CST read again) is read afresh at once.
 *
 * HWINFO_WAKEUPS' per-processor counts (cpus[]: timer interrupts, IPIs,
 * shootdowns, lazy flushes, idle sleeps; K494) are rounded down to
 * HWINFO_INTERRUPTS_COARSE for anyone but root, for the same reason as
 * HWINFO_INTERRUPTS', and header.flags has HWINFO_FLAG_COARSE (each
 * thread's counts already carried HWINFO_WAKE_COARSE).
 *
 * Errors: -EINVAL unknown op, size below the header, a non-zero unused
 * argument or index; -EFAULT a bad pointer; -ENODEV no such NVMe disk;
 * -EPERM HWINFO_LOG for someone other than root; -ENOMEM.
 *
 * Raw register values are passed as they are (with what was readable in
 * `msr_valid`): turning them into degrees, watts and megahertz needs two
 * samples (energy and APERF are counters) and is the program's job -
 * user/programs/sysmon/model.c does it, and its self-test checks it.
 */
#ifndef ABI_HWINFO_H
#define ABI_HWINFO_H

#include <stdint.h>

#define HWINFO_CPU          0u
#define HWINFO_SMBIOS       1u
#define HWINFO_ACPI         2u
#define HWINFO_PCI          3u
#define HWINFO_USB          4u
#define HWINFO_NVME         5u
#define HWINFO_INTERRUPTS   6u
#define HWINFO_SYSTEM       7u
#define HWINFO_LOG          8u
#define HWINFO_WATCHDOG     9u
#define HWINFO_DRIVERS      10u
#define HWINFO_POWER        11u
#define HWINFO_THERMAL      12u
#define HWINFO_FIRMWARE     13u
#define HWINFO_ENERGY       14u     /* the power kit (docs/POWER.md): meters */
#define HWINFO_DEVICE_POWER 15u     /* ... each PCI function's power state   */
#define HWINFO_WAKEUPS      16u     /* ... what wakes the processors         */
#define HWINFO_APP_ENERGY   17u     /* ... estimated energy per program      */
#define HWINFO_BOOT_STAGES  18u     /* the boot's stages and their outcomes  */
#define HWINFO_LOG_ENTRIES  19u     /* the kernel log as records (G8c)       */
#define HWINFO_RANDOM       20u     /* the random generator (random training) */
#define HWINFO_BOOT_CHECK   21u     /* the boot files hashed again (root; G8d) */
#define HWINFO_OP_COUNT     22u

#define HWINFO_LOG_MAX      (160u * 1024u)      /* bytes HWINFO_LOG returns at most */

struct hwinfo_header {
    uint32_t size;              /* the kernel's full size of this answer      */
    uint32_t version;           /* its layout version (see VERSIONS above)    */
    uint32_t flags;             /* HWINFO_FLAG_*                              */
    uint32_t reserved;          /* 0                                          */
};
_Static_assert(sizeof(struct hwinfo_header) == 16, "struct hwinfo_header is ABI");

#define HWINFO_FLAG_MASKED      (1u << 0)   /* serials/UUIDs left out: not root  */
#define HWINFO_FLAG_TRUNCATED   (1u << 1)   /* more entries than fit             */
#define HWINFO_FLAG_COARSE      (1u << 2)   /* counts rounded down (not root):
                                               HWINFO_INTERRUPTS and
                                               HWINFO_WAKEUPS, "WHO MAY"       */

#define HWINFO_TEXT             64          /* most strings, with their '\0'     */
#define HWINFO_CPUS_MAX         64          /* = the kernel's MAX_CPUS           */

/* ------------------------------------------------------------------ CPU -- */

/*
 * The registers, one bit each in msr_tried (CPUID said it exists, so it
 * was read) and msr_valid (the read worked). A bit in tried but not in
 * valid means the processor refused it (a #GP, as virtual machines do).
 */
#define HWINFO_MSR_MICROCODE        (1ull << 0)     /* 0x8B  IA32_BIOS_SIGN_ID     */
#define HWINFO_MSR_PLATFORM_INFO    (1ull << 1)     /* 0xCE  base/min ratios       */
#define HWINFO_MSR_TURBO_RATIOS     (1ull << 2)     /* 0x1AD turbo ratio limits    */
#define HWINFO_MSR_TEMP_TARGET      (1ull << 3)     /* 0x1A2 TjMax and its offset  */
#define HWINFO_MSR_THERM_STATUS     (1ull << 4)     /* 0x19C per core              */
#define HWINFO_MSR_PKG_THERM        (1ull << 5)     /* 0x1B1 package               */
#define HWINFO_MSR_APERF_MPERF      (1ull << 6)     /* 0xE8/0xE7 per CPU           */
#define HWINFO_MSR_PERF_STATUS      (1ull << 7)     /* 0x198 ratio, voltage        */
#define HWINFO_MSR_RAPL_UNIT        (1ull << 8)     /* 0x606                       */
#define HWINFO_MSR_PKG_ENERGY       (1ull << 9)     /* 0x611                       */
#define HWINFO_MSR_PP0_ENERGY       (1ull << 10)    /* 0x639 cores                 */
#define HWINFO_MSR_PP1_ENERGY       (1ull << 11)    /* 0x641 graphics (uncore)     */
#define HWINFO_MSR_DRAM_ENERGY      (1ull << 12)    /* 0x619                       */
#define HWINFO_MSR_PKG_POWER_LIMIT  (1ull << 13)    /* 0x610 PL1/PL2               */
#define HWINFO_MSR_PKG_POWER_INFO   (1ull << 14)    /* 0x614 TDP                   */
#define HWINFO_MSR_PKG_CSTATES      (1ull << 15)    /* 0x60D,0x3F8-A,0x630-2       */
#define HWINFO_MSR_CORE_CSTATES     (1ull << 16)    /* 0x3FC-0x3FE per CPU         */
#define HWINFO_MSR_PERF_LIMITS      (1ull << 17)    /* 0x64F core perf limit reasons */
#define HWINFO_MSR_MISC_ENABLE      (1ull << 18)    /* 0x1A0 (turbo disabled bit)  */
/* Read by the power kit (HWINFO_ENERGY), planned here with the rest: */
#define HWINFO_MSR_PSYS_ENERGY      (1ull << 19)    /* 0x64D platform energy (PSys) */
#define HWINFO_MSR_PKG_CST_CONFIG   (1ull << 20)    /* 0xE2 package C-state limit   */

/* hwinfo_core.valid: what this processor could read (on its last answer). */
#define HWINFO_CORE_THERM       (1u << 0)
#define HWINFO_CORE_APERF_MPERF (1u << 1)
#define HWINFO_CORE_PERF_STATUS (1u << 2)
#define HWINFO_CORE_CSTATES     (1u << 3)
#define HWINFO_CORE_ANSWERED    (1u << 4)   /* answered the latest request (else stale) */
#define HWINFO_CORE_C3          (1u << 5)   /* which core C-state counters worked */
#define HWINFO_CORE_C6          (1u << 6)
#define HWINFO_CORE_C7          (1u << 7)

/* hwinfo_core.topology: how the kernel learned where a processor sits. */
#define HWINFO_TOPOLOGY_UNKNOWN 0   /* a kernel before K108                   */
#define HWINFO_TOPOLOGY_LEAF_1F 1   /* CPUID leaf 0x1F                        */
#define HWINFO_TOPOLOGY_LEAF_0B 2   /* CPUID leaf 0x0B                        */
#define HWINFO_TOPOLOGY_LEGACY  3   /* CPUID leaves 1 and 4                   */
#define HWINFO_TOPOLOGY_ALONE   4   /* nothing said: a core of its own        */

/* hwinfo_core.core_type: hybrid parts (CPUID 7 EDX bit 15, leaf 0x1A). */
#define HWINFO_CORE_TYPE_SAME        0  /* not hybrid: all cores alike     */
#define HWINFO_CORE_TYPE_PERFORMANCE 1  /* P-core                          */
#define HWINFO_CORE_TYPE_EFFICIENT   2  /* E-core                          */
#define HWINFO_CORE_TYPE_OTHER       3

/* One logical processor, read by itself. */
struct hwinfo_core {
    uint32_t index;             /* 0 = the boot processor                     */
    uint32_t apic_id;
    uint32_t valid;             /* HWINFO_CORE_*                              */
    uint32_t reserved;
    uint64_t therm_status;      /* IA32_THERM_STATUS (0x19C) raw              */
    uint64_t perf_status;       /* IA32_PERF_STATUS (0x198) raw               */
    uint64_t aperf, mperf;      /* counters (0xE8, 0xE7)                      */
    uint64_t tsc;               /* its time-stamp counter at that moment      */
    uint64_t core_c3, core_c6, core_c7;     /* residency counters (TSC rate)  */
    uint64_t read_ms;           /* uptime when it read them                   */
    /* Where it sits (K108; zeros from a kernel before it: topology 0). Two
     * processors with the same package and core share one core - its
     * temperature and C-state counters are the same registers. */
    uint16_t package;
    uint16_t core;              /* within the package                         */
    uint8_t  thread;            /* within the core: 0, 1                      */
    uint8_t  core_type;         /* HWINFO_CORE_TYPE_*                         */
    uint8_t  topology;          /* HWINFO_TOPOLOGY_*: where that came from    */
    uint8_t  reserved3;
    uint64_t reserved2[2];
};
_Static_assert(sizeof(struct hwinfo_core) == 112, "struct hwinfo_core is ABI");

struct hwinfo_cpu {
    struct hwinfo_header h;
    char     vendor[16];        /* "GenuineIntel"                             */
    char     brand[HWINFO_TEXT];/* "Intel(R) Core(TM) i7-10750H CPU @ 2.60GHz" */
    char     hypervisor[16];    /* "QEMU/KVM", "" on real hardware            */
    uint32_t family, model, stepping;
    uint32_t cpus;              /* processors running threads                 */
    uint32_t features;          /* the kernel's cpu_feature bits              */
    uint32_t cpuid6_eax;        /* thermal and power features (CPUID 6)       */
    uint32_t cpuid6_ecx;        /* bit 0: APERF/MPERF                         */
    uint32_t cpuid1_ecx;        /* bit 7: EIST                                */
    uint64_t msr_tried;         /* HWINFO_MSR_*                               */
    uint64_t msr_valid;
    uint64_t tsc_hz;            /* the kernel's measured TSC rate (0 unknown) */
    uint64_t microcode;         /* IA32_BIOS_SIGN_ID raw (revision in 63:32)  */
    uint64_t platform_info;     /* MSR_PLATFORM_INFO raw                      */
    uint64_t turbo_ratio_limit; /* MSR_TURBO_RATIO_LIMIT raw                  */
    uint64_t temperature_target;/* MSR_TEMPERATURE_TARGET raw                 */
    uint64_t package_therm;     /* IA32_PACKAGE_THERM_STATUS raw              */
    uint64_t rapl_unit;         /* MSR_RAPL_POWER_UNIT raw                    */
    uint64_t pkg_power_limit;   /* MSR_PKG_POWER_LIMIT raw                    */
    uint64_t pkg_power_info;    /* MSR_PKG_POWER_INFO raw                     */
    uint64_t pkg_energy, pp0_energy, pp1_energy, dram_energy;   /* counters  */
    uint64_t pkg_c2, pkg_c3, pkg_c6, pkg_c7, pkg_c8, pkg_c9, pkg_c10;
    uint64_t perf_limit_reasons;/* MSR_CORE_PERF_LIMIT_REASONS raw            */
    uint64_t misc_enable;       /* IA32_MISC_ENABLE raw                       */
    uint64_t package_tsc;       /* TSC when the package values were read      */
    uint64_t package_ms;        /* ...and the uptime                          */
    uint32_t core_count;        /* entries in cores[]                         */
    uint32_t answered;          /* of them, answered this request             */
    uint32_t physical_cores;    /* distinct (package, core) in cores[] (K108) */
    uint32_t packages;
    uint32_t performance_cores; /* hybrid parts: of the physical cores        */
    uint32_t efficient_cores;
    /* The programs' FPU/vector registers (all 0 from older kernels). */
    uint64_t xcr0;              /* state components saved (XCR0); 0: no XSAVE  */
    uint32_t fpu_state_size;    /* bytes of one thread's save image            */
    uint32_t fpu_flags;         /* HWINFO_FPU_*                                */
    uint32_t fpu_thread_cost;   /* heap bytes per program thread               */
    uint32_t spec_flags;        /* HWINFO_SPEC_*: speculation protections on    */
    uint64_t arch_capabilities; /* IA32_ARCH_CAPABILITIES raw (0: none)        */
    struct hwinfo_core cores[HWINFO_CPUS_MAX];
};
_Static_assert(sizeof(struct hwinfo_cpu) == 7576, "struct hwinfo_cpu is ABI");
/* hwinfo_cpu.fpu_flags */
#define HWINFO_FPU_REPORTED   (1u << 0)     /* the fields above are filled in */
#define HWINFO_FPU_XSAVE      (1u << 1)     /* XSAVE on: AVX usable if in XCR0 */
#define HWINFO_FPU_XSAVEOPT   (1u << 2)     /* ... saved with xsaveopt         */
#define HWINFO_FPU_NOXSAVE    (1u << 3)     /* boot option noxsave turned it off */
/* hwinfo_cpu.spec_flags: the speculative-execution protections the kernel
 * found and turned on (arch/x86_64/spec.h, same values). */
#define HWINFO_SPEC_HAS_SPEC_CTRL  (1u << 0)   /* the CPU has IBRS/IBPB         */
#define HWINFO_SPEC_HAS_ARCH_CAPS  (1u << 1)   /* arch_capabilities is real     */
#define HWINFO_SPEC_HAS_MD_CLEAR   (1u << 2)   /* VERW empties the buffers      */
#define HWINFO_SPEC_EIBRS          (1u << 3)   /* Enhanced IBRS on              */
#define HWINFO_SPEC_IBPB           (1u << 4)   /* IBPB between accounts/agents  */
#define HWINFO_SPEC_VERW           (1u << 5)   /* VERW on each return to programs */
#define HWINFO_SPEC_NOT_AFFECTED   (1u << 6)   /* nothing to clear (MDS, TAA)   */
#define HWINFO_SPEC_SWAPGS_FENCE   (1u << 7)   /* lfence after swapgs           */
/* What is NOT covered on this machine (honest gaps, K870): */
#define HWINFO_SPEC_GAP_BHI        (1u << 8)   /* Branch History Injection      */
#define HWINFO_SPEC_GAP_SMT        (1u << 9)   /* the sibling hyperthread       */
#define HWINFO_SPEC_GAP_GDS        (1u << 10)  /* Gather Data Sampling          */
#define HWINFO_SPEC_GAP_CLEAR      (1u << 11)  /* buffers need clearing, can't  */
/* hwinfo_cpu.features: a few of the kernel's cpu_feature bits by name
 * (what the processor has; usable by programs only if XCR0 has their
 * state too). */
#define HWINFO_FEATURE_AVX      (1u << 7)
#define HWINFO_FEATURE_AVX2     (1u << 8)
#define HWINFO_FEATURE_AVX512F  (1u << 9)
#define HWINFO_FEATURE_XSAVE    (1u << 19)

/* --------------------------------------------------------------- SMBIOS -- */

#define HWINFO_MEMORY_MAX       16
#define HWINFO_SHORT            32

/* A memory module (SMBIOS type 17). */
struct hwinfo_memory_device {
    char     locator[HWINFO_SHORT];         /* "DIMM A", "ChannelA-DIMM0"     */
    char     bank[HWINFO_SHORT];
    char     manufacturer[HWINFO_SHORT];
    char     part_number[HWINFO_SHORT];
    char     serial[HWINFO_SHORT];          /* root only                      */
    uint32_t size_mb;                       /* 0 = empty slot                 */
    uint16_t speed_mts;                     /* rated, MT/s                    */
    uint16_t configured_mts;                /* running at                     */
    uint8_t  memory_type;                   /* 0x1A DDR4, 0x22 DDR5, ...      */
    uint8_t  form_factor;                   /* 0x09 DIMM, 0x0D SODIMM, ...    */
    uint16_t data_width, total_width;       /* bits                           */
    uint16_t min_mv, max_mv, configured_mv; /* millivolts (0 unknown)         */
    uint16_t reserved, reserved2;           /* (named: no hidden padding)     */
};
_Static_assert(sizeof(struct hwinfo_memory_device) == 184, "hwinfo_memory_device is ABI");

#define HWINFO_SMBIOS_PRESENT   (1u << 0)   /* found and parsed                  */
#define HWINFO_SMBIOS_64BIT     (1u << 1)   /* through the SMBIOS 3 entry point  */
#define HWINFO_SMBIOS_BATTERY   (1u << 2)   /* a type 22 (portable battery)      */
#define HWINFO_SMBIOS_DAMAGED   (1u << 3)   /* stopped early at a damaged entry  */

struct hwinfo_smbios {
    struct hwinfo_header h;
    uint32_t flags;             /* HWINFO_SMBIOS_*                            */
    uint8_t  major, minor;      /* SMBIOS version                             */
    uint16_t structures;        /* entries parsed                             */
    uint32_t table_length;
    uint32_t reserved0;
    char     problem[HWINFO_TEXT];          /* why not present, in words      */
    /* type 0 */
    char     bios_vendor[HWINFO_TEXT], bios_version[HWINFO_TEXT], bios_date[HWINFO_SHORT];
    uint32_t bios_rom_kb;
    uint8_t  bios_major, bios_minor, ec_major, ec_minor;    /* 0xFF unknown   */
    /* type 1 */
    char     system_manufacturer[HWINFO_TEXT], system_product[HWINFO_TEXT];
    char     system_version[HWINFO_TEXT], system_serial[HWINFO_TEXT];
    char     system_sku[HWINFO_TEXT], system_family[HWINFO_TEXT];
    uint8_t  system_uuid[16];               /* root only (zero otherwise)     */
    /* type 2 */
    char     board_manufacturer[HWINFO_TEXT], board_product[HWINFO_TEXT];
    char     board_version[HWINFO_TEXT], board_serial[HWINFO_TEXT];
    /* type 3 */
    char     chassis_manufacturer[HWINFO_TEXT], chassis_serial[HWINFO_TEXT];
    uint8_t  chassis_type;                  /* 0x09 laptop, 0x0A notebook...  */
    uint8_t  reserved1[7];
    /* type 4 (the first processor) */
    char     cpu_socket[HWINFO_SHORT], cpu_manufacturer[HWINFO_SHORT];
    char     cpu_version[HWINFO_TEXT];
    uint16_t cpu_max_mhz, cpu_current_mhz, cpu_external_mhz;
    uint8_t  cpu_cores, cpu_enabled_cores, cpu_threads, cpu_voltage_raw;
    uint8_t  reserved2[2];
    /* type 22 (the first battery) */
    char     battery_name[HWINFO_SHORT], battery_manufacturer[HWINFO_SHORT];
    char     battery_chemistry[HWINFO_SHORT];
    uint32_t battery_design_mwh;
    uint16_t battery_design_mv;
    uint16_t reserved3;
    /* type 17 */
    uint32_t memory_count;                  /* entries in memory[]            */
    uint32_t memory_slots;                  /* type 17 entries seen (all)     */
    struct hwinfo_memory_device memory[HWINFO_MEMORY_MAX];
};
_Static_assert(sizeof(struct hwinfo_smbios) == 4252, "struct hwinfo_smbios is ABI");

/* ----------------------------------------------------------------- ACPI -- */

#define HWINFO_ACPI_TABLES_MAX  64

struct hwinfo_acpi_table {
    char     signature[4];
    char     creator[4];
    char     oem_id[8];                     /* 6 characters, '\0'-padded      */
    char     oem_table_id[8];               /* 8 characters, not terminated   */
    uint32_t length;
    uint32_t oem_revision;
    uint32_t creator_revision;
    uint8_t  revision;
    uint8_t  checksum_ok;
    uint8_t  reserved[2];
    uint64_t address;                       /* physical                       */
};
_Static_assert(sizeof(struct hwinfo_acpi_table) == 48, "struct hwinfo_acpi_table is ABI");

/* hwinfo_acpi.aml_state (version 2): the AML interpreter */
#define HWINFO_AML_NOT_STARTED  0u
#define HWINFO_AML_OFF          1u          /* the boot option acpi=noaml     */
#define HWINFO_AML_NO_TABLES    2u
#define HWINFO_AML_FAILED       3u
#define HWINFO_AML_RUNNING      4u

struct hwinfo_acpi {
    struct hwinfo_header h;
    uint32_t count;
    uint8_t  rsdp_revision;                 /* 0: ACPI 1.0, 2+: XSDT          */
    uint8_t  reserved[3];
    char     rsdp_oem[8];
    struct hwinfo_acpi_table tables[HWINFO_ACPI_TABLES_MAX];
    /* Version 2: the AML interpreter (ACPICA, drivers/acpi/aml.h). */
    uint32_t aml_state;                     /* HWINFO_AML_*                   */
    uint32_t aml_version;                   /* ACPICA's, e.g. 0x20260930      */
    uint64_t aml_objects;                   /* in the namespace               */
    uint64_t aml_methods;
    uint64_t aml_errors;                    /* logged and counted since boot  */
};
#define HWINFO_ACPI_V1_SIZE 3104u
_Static_assert(__builtin_offsetof(struct hwinfo_acpi, aml_state) == HWINFO_ACPI_V1_SIZE,
               "struct hwinfo_acpi version 2 is appended");
_Static_assert(sizeof(struct hwinfo_acpi) == 3136, "struct hwinfo_acpi is ABI");

/* ------------------------------------------------------------------ PCI -- */

#define HWINFO_PCI_MAX          128         /* = the kernel's PCI_MAX_DEVICES */

#define HWINFO_BAR_IO           (1u << 0)
#define HWINFO_BAR_64BIT        (1u << 1)
#define HWINFO_BAR_PREFETCH     (1u << 2)

/* hwinfo_pci_device.intx */
#define HWINFO_INTX_NO_DRIVER   0u          /* no driver enabled it           */
#define HWINFO_INTX_POLLED      1u          /* a driver polls it: INTx off    */
#define HWINFO_INTX_ON          2u          /* a driver takes its interrupts  */

struct hwinfo_pci_bar {
    uint64_t address;
    uint64_t size;
    uint32_t flags;                         /* HWINFO_BAR_*                   */
    uint32_t reserved;
};

struct hwinfo_pci_device {
    uint8_t  bus, slot, function, header_type;
    uint16_t vendor, device;
    uint16_t subsystem_vendor, subsystem_device;
    uint8_t  class_code, subclass, prog_if, revision;
    uint8_t  irq_line, irq_pin;             /* 0xFF / 0 none                  */
    uint8_t  intx;                          /* HWINFO_INTX_*                  */
    uint8_t  bus_master;                    /* the command register says so   */
    uint8_t  iommu;                         /* 0 none, 1 private, 2 blocked,
                                               3 pass-through, 4 untranslated */
    uint8_t  reserved[3];
    char     class_name[HWINFO_SHORT];      /* "NVMe controller"              */
    char     vendor_name[HWINFO_SHORT];     /* "Intel", "" unknown            */
    char     driver[16];                    /* "nvme", "" none                */
    char     enabled_by[HWINFO_SHORT];      /* the function that enabled it   */
    struct hwinfo_pci_bar bars[6];
};
_Static_assert(sizeof(struct hwinfo_pci_device) == 280, "struct hwinfo_pci_device is ABI");

struct hwinfo_pci {
    struct hwinfo_header h;
    uint32_t count;
    uint32_t reserved;
    struct hwinfo_pci_device devices[HWINFO_PCI_MAX];
};
_Static_assert(sizeof(struct hwinfo_pci) == 24 + 280 * HWINFO_PCI_MAX, "struct hwinfo_pci is ABI");

/* ------------------------------------------------------------------ USB -- */

#define HWINFO_USB_MAX          64

#define HWINFO_USB_KEYBOARD     (1u << 0)
#define HWINFO_USB_MOUSE        (1u << 1)
#define HWINFO_USB_STORAGE      (1u << 2)
#define HWINFO_USB_HID_OTHER    (1u << 3)
#define HWINFO_USB_CAMERA       (1u << 4)   /* a USB Video Class camera (drivers/usb/uvc.c) */

struct hwinfo_usb_device {
    uint8_t  controller;                    /* 0, 1, ... (xHCI controllers)   */
    uint8_t  port;                          /* root hub port, 1-based         */
    uint8_t  speed;                         /* xHCI speed id: 1 full, 2 low,
                                               3 high, 4 super, 5 super+      */
    uint8_t  device_class, device_subclass, device_protocol;
    uint16_t vendor, product;
    uint16_t usb_version;                   /* bcdUSB, 0x0210 = 2.1           */
    uint16_t device_version;                /* bcdDevice                      */
    uint16_t reserved0;
    uint32_t kinds;                         /* HWINFO_USB_*                   */
    uint8_t  slot;
    uint8_t  reserved[3];
    char     disk[16];                      /* "usb0" for a storage device    */
    char     controller_pci[16];            /* "00:14.0"                      */
};
_Static_assert(sizeof(struct hwinfo_usb_device) == 56, "struct hwinfo_usb_device is ABI");

struct hwinfo_usb {
    struct hwinfo_header h;
    uint32_t count;
    uint32_t controllers;                   /* running xHCI controllers       */
    struct hwinfo_usb_device devices[HWINFO_USB_MAX];
};
_Static_assert(sizeof(struct hwinfo_usb) == 24 + 56 * HWINFO_USB_MAX, "struct hwinfo_usb is ABI");

/* ----------------------------------------------------------------- NVMe -- */

#define HWINFO_NVME_READ_ONLY   (1u << 0)   /* started without nvme=rw           */
#define HWINFO_NVME_HEALTH      (1u << 1)   /* the SMART fields below are valid  */
#define HWINFO_NVME_ERRLOG      (1u << 2)   /* error_count_latest is valid       */
#define HWINFO_NVME_DEAD        (1u << 3)   /* stopped answering; not used       */

/* NVMe critical_warning bits (NVMe 1.4, figure 194). */
#define HWINFO_NVME_WARN_SPARE      (1u << 0)   /* available spare below threshold */
#define HWINFO_NVME_WARN_TEMP       (1u << 1)   /* a temperature beyond a threshold */
#define HWINFO_NVME_WARN_RELIABILITY (1u << 2)  /* media errors degraded it       */
#define HWINFO_NVME_WARN_READ_ONLY  (1u << 3)   /* the media is read-only now     */
#define HWINFO_NVME_WARN_BACKUP     (1u << 4)   /* volatile memory backup failed  */
#define HWINFO_NVME_WARN_PMR        (1u << 5)   /* persistent memory region      */

struct hwinfo_nvme {
    struct hwinfo_header h;
    char     name[16];                      /* "nvme0"                        */
    char     model[48];
    char     serial[24];                    /* root only                      */
    char     firmware[16];
    char     pci[16];                       /* "02:00.0"                      */
    uint16_t pci_vendor, subsystem_vendor;
    uint32_t version;                       /* NVMe version register          */
    uint64_t size_bytes;                    /* namespace 1                    */
    uint32_t flags;                         /* HWINFO_NVME_*                  */
    uint16_t warning_temp_k;                /* WCTEMP (0 = not reported)      */
    uint16_t critical_temp_k;               /* CCTEMP                         */
    /* SMART / Health Information (log page 0x02, whole controller). */
    uint8_t  critical_warning;              /* HWINFO_NVME_WARN_*             */
    uint8_t  available_spare;               /* percent                        */
    uint8_t  spare_threshold;               /* percent                        */
    uint8_t  percentage_used;               /* may exceed 100                 */
    uint16_t composite_temp_k;              /* kelvin                         */
    uint16_t temp_sensor_k[8];              /* 0 = not reported               */
    uint16_t reserved0;
    uint32_t warning_temp_minutes;          /* time above WCTEMP              */
    uint32_t critical_temp_minutes;         /* time above CCTEMP              */
    uint64_t data_units_read;               /* 1000 x 512 bytes each          */
    uint64_t data_units_written;
    uint64_t host_reads, host_writes;       /* commands                       */
    uint64_t busy_minutes;
    uint64_t power_cycles;
    uint64_t power_on_hours;
    uint64_t unsafe_shutdowns;
    uint64_t media_errors;
    uint64_t error_log_entries;
    uint64_t error_count_latest;            /* log page 0x01, newest entry    */
    uint64_t health_ms;                     /* uptime of the last health read */
    int32_t  health_status;                 /* 0, an NVMe status, or -errno   */
    uint32_t reserved1;
};
_Static_assert(sizeof(struct hwinfo_nvme) == 296, "struct hwinfo_nvme is ABI");

/* ----------------------------------------------------------- interrupts -- */

struct hwinfo_cpu_interrupts {
    uint64_t timer_ticks;                   /* its local APIC timer's interrupts:
                                               ticks and one-shot events      */
    uint64_t ipis;                          /* messages from other CPUs       */
    uint64_t shootdowns;                    /* TLB requests served            */
};

/* hwinfo_irq_source.kind (the kernel's enum irq_kind). */
#define HWINFO_IRQ_LEGACY       1u          /* a line of the 8259 PIC          */
#define HWINFO_IRQ_MSI          2u
#define HWINFO_IRQ_MSIX         3u
#define HWINFO_IRQ_OTHER        4u          /* by message, not a PCI function  */

#define HWINFO_IRQ_SOURCES_MAX  64

/* One interrupt source (version 2): a legacy line that fired, or a
 * vector a driver holds. */
struct hwinfo_irq_source {
    char     name[32];                      /* "nvme0 queue 1 (01:00.0)", "IRQ 1" */
    uint8_t  kind;                          /* HWINFO_IRQ_*                   */
    uint8_t  vector;                        /* the IDT vector                 */
    uint8_t  line;                          /* legacy: the 8259 line, else 0xFF */
    uint8_t  reserved0;
    uint32_t cpu;                           /* where it is delivered          */
    uint64_t count;                         /* since boot / since allocated   */
};
_Static_assert(sizeof(struct hwinfo_irq_source) == 48, "struct hwinfo_irq_source is ABI");

/* Not root: the counts are rounded down to this step (see "WHO MAY"). */
#define HWINFO_INTERRUPTS_COARSE 16u

/*
 * Version 3: each CPU's tick and idle sleeps (tickless idle, PLAN.md
 * K203; src/drivers/timer.c). A busy processor ticks 1000 times a
 * second; an idle one stops its tick and sleeps until its next event, so
 * its timer interrupts per second (timer_ticks above, over time) fall to
 * a handful, and its average sleep (sleep_us / sleeps) grows.
 * Same order as cpus[] (cpu_count entries).
 */
#define HWINFO_CPU_IDLE_TICKLESS    (1u << 0)   /* may stop its tick when idle */
#define HWINFO_CPU_IDLE_STOPPED     (1u << 1)   /* its tick is stopped now     */

struct hwinfo_cpu_idle {
    uint64_t ticks;                         /* ticks that ran (the 1 ms part) */
    uint64_t sleeps;                        /* idle sleeps (hlt/mwait)       */
    uint64_t sleep_us;                      /* their total length            */
    uint64_t tickless_us;                   /* time with its tick stopped    */
    uint32_t flags;                         /* HWINFO_CPU_IDLE_*             */
    uint32_t index;                         /* the processor (0 = boot)      */
};
_Static_assert(sizeof(struct hwinfo_cpu_idle) == 40, "struct hwinfo_cpu_idle is ABI");

struct hwinfo_interrupts {
    struct hwinfo_header h;
    uint64_t irq[16];                       /* legacy lines (8259 PIC), all CPUs */
    uint64_t spurious;                      /* glitches the PIC reported      */
    uint32_t handled_mask;                  /* lines with a handler (bit = line) */
    uint32_t cpu_count;
    struct hwinfo_cpu_interrupts cpus[HWINFO_CPUS_MAX];
    /* ---- version 2 ---- */
    uint32_t source_count;                  /* entries in sources[]           */
    uint32_t source_total;                  /* sources in all (more: TRUNCATED) */
    struct hwinfo_irq_source sources[HWINFO_IRQ_SOURCES_MAX];
    /* ---- version 3 ---- */
    struct hwinfo_cpu_idle cpu_idle[HWINFO_CPUS_MAX];
    /* ---- version 4 ---- */
    uint64_t idle_sampled_us;               /* uptime cpu_idle[] was read at:
                                               now for root, up to
                                               HWINFO_IDLE_KEPT_MS ago for
                                               anyone else ("WHO MAY")    */
};
#define HWINFO_INTERRUPTS_V1_SIZE (16u + 128u + 8u + 8u + 24u * HWINFO_CPUS_MAX)
#define HWINFO_INTERRUPTS_V2_SIZE (HWINFO_INTERRUPTS_V1_SIZE + 8 + 48 * HWINFO_IRQ_SOURCES_MAX)
#define HWINFO_INTERRUPTS_V3_SIZE (HWINFO_INTERRUPTS_V2_SIZE + 40 * HWINFO_CPUS_MAX)
/* Not root: cpu_idle[] is read again at most this often ("WHO MAY"). */
#define HWINFO_IDLE_KEPT_MS     1000u
_Static_assert(__builtin_offsetof(struct hwinfo_interrupts, source_count) ==
               HWINFO_INTERRUPTS_V1_SIZE, "struct hwinfo_interrupts version 1 is ABI");
_Static_assert(__builtin_offsetof(struct hwinfo_interrupts, cpu_idle) ==
               HWINFO_INTERRUPTS_V2_SIZE, "struct hwinfo_interrupts version 2 is ABI");
_Static_assert(__builtin_offsetof(struct hwinfo_interrupts, idle_sampled_us) ==
               HWINFO_INTERRUPTS_V3_SIZE, "struct hwinfo_interrupts version 3 is ABI");
_Static_assert(sizeof(struct hwinfo_interrupts) == HWINFO_INTERRUPTS_V3_SIZE + 8,
               "struct hwinfo_interrupts is ABI");

/* ------------------------------------------------------------- watchdog -- */

/*
 * The kernel watchdog (src/drivers/sensors/watchdog.c) looks once a
 * second, read-only, for: throttling (the thermal/power-limit bits of
 * IA32_THERM_STATUS and IA32_PACKAGE_THERM_STATUS changing), corrected
 * machine-check errors (an MCA bank's STATUS with VAL set, UC clear),
 * soft lockups (a CPU whose timer still ticks but that has not switched
 * threads for lockup_s seconds while a switch was due), hung threads
 * (one in an uninterruptible wait with no deadline for hung_s seconds),
 * interrupt storms (a source above storm_per_s interrupts a second), and
 * NVMe critical-warning changes. Each finding is counted, logged once to
 * the kernel log and kept in a ring of the last HWINFO_WD_EVENTS_MAX.
 * Nothing is cleared: the watchdog never writes a register.
 */
#define HWINFO_WD_THROTTLE      1u          /* value: the live bits           */
#define HWINFO_WD_MCE           2u          /* value: the bank's STATUS       */
#define HWINFO_WD_LOCKUP        3u          /* value: seconds without a switch */
#define HWINFO_WD_HUNG          4u          /* value: seconds in the wait      */
#define HWINFO_WD_STORM         5u          /* value: interrupts a second      */
#define HWINFO_WD_NVME          6u          /* value: the critical_warning byte */
#define HWINFO_WD_SUPPRESSED    7u          /* value: events not logged (too many) */
#define HWINFO_WD_KINDS         8u          /* counts[] size; 0 is unused      */

#define HWINFO_WD_EVENTS_MAX    64
#define HWINFO_WD_BANKS_MAX     32
#define HWINFO_WD_NO_CPU        0xFFFFFFFFu

/* hwinfo_watchdog.active: which checks run on this machine (bit = kind). */
#define HWINFO_WD_ACTIVE(kind)  (1u << (kind))

struct hwinfo_wd_event {
    uint64_t seq;                           /* 1, 2, ... since boot           */
    uint64_t uptime_ms;
    uint32_t kind;                          /* HWINFO_WD_*                    */
    uint32_t cpu;                           /* or HWINFO_WD_NO_CPU            */
    uint64_t value;                         /* see the kinds                  */
    char     text[96];                      /* the kernel log's line          */
};
_Static_assert(sizeof(struct hwinfo_wd_event) == 128, "struct hwinfo_wd_event is ABI");

struct hwinfo_watchdog {
    struct hwinfo_header h;
    uint64_t total;                         /* events since boot              */
    uint64_t rounds;                        /* checks done (one a second)     */
    uint32_t active;                        /* HWINFO_WD_ACTIVE bits          */
    uint32_t event_count;                   /* in events[], oldest first      */
    uint64_t counts[HWINFO_WD_KINDS];       /* per kind, since boot           */
    /* Machine checks: banks in IA32_MCG_CAP, corrected errors per bank. */
    uint32_t mca_banks;
    uint32_t throttle_active;               /* CPUs throttling now (count)    */
    uint64_t mca_corrected[HWINFO_WD_BANKS_MAX];
    /* The thresholds (the kernel's one table). */
    uint32_t period_ms;                     /* between two rounds             */
    uint32_t lockup_s;
    uint32_t hung_s;
    uint32_t storm_per_s;
    uint32_t log_per_min;                   /* events logged per kind a minute */
    uint32_t reserved0;
    uint64_t reserved1[4];
    struct hwinfo_wd_event events[HWINFO_WD_EVENTS_MAX];
};
_Static_assert(sizeof(struct hwinfo_watchdog) ==
               16 + 24 + 8 * HWINFO_WD_KINDS + 8 + 8 * HWINFO_WD_BANKS_MAX + 24 + 32 +
               128 * HWINFO_WD_EVENTS_MAX, "struct hwinfo_watchdog is ABI");

/* --------------------------------------------------------------- system -- */

/* hwinfo_tsc_sync.state (the kernel's enum tsc_sync_state). */
#define HWINFO_TSC_NOT_RUN      0u
#define HWINFO_TSC_IN_STEP      1u
#define HWINFO_TSC_CORRECTED    2u
#define HWINFO_TSC_FAILED       3u

struct hwinfo_tsc_sync {
    int64_t  offset;                        /* counts added to its TSC        */
    uint64_t error;                         /* +/- counts of that measurement */
    int64_t  adjusted;                      /* moved through IA32_TSC_ADJUST  */
    uint64_t repairs;                       /* times firmware changed it back */
    uint32_t state;                         /* HWINFO_TSC_*                   */
    uint32_t adjust_choice;                 /* the kernel's tsc_adjust_choice */
};
_Static_assert(sizeof(struct hwinfo_tsc_sync) == 40, "struct hwinfo_tsc_sync is ABI");

#define HWINFO_FIRMWARE_BIOS    1u
#define HWINFO_FIRMWARE_UEFI    2u

#define HWINFO_BOOT_OPTIONS_MAX 256u

/* hwinfo_system.boot_step_ms[]: when the boot reached each step
 * (src/boot/boot_timing.h). */
#define HWINFO_BOOT_STEPS                  8u
#define HWINFO_BOOT_STEP_KERNEL_READY      0u   /* "Boot complete"            */
#define HWINFO_BOOT_STEP_LOGIN_SHOWN       1u   /* the login screen's first frame */
#define HWINFO_BOOT_STEP_PASSWORD_ACCEPTED 2u
#define HWINFO_BOOT_STEP_DESKTOP_STARTED   3u   /* its process started        */
#define HWINFO_BOOT_STEP_DESKTOP_FRAME     4u   /* its first frame on screen  */
#define HWINFO_BOOT_STEP_DESKTOP_READY     5u   /* it said so (LOGIN_READY)   */

struct hwinfo_system {
    struct hwinfo_header h;
    char     kernel_name[32];               /* "Helium-170"                   */
    char     build_date[32];                /* "2026-12-05 10:00 UTC"         */
    char     bootloader[32];
    char     bootloader_version[32];
    char     clock[32];                     /* "TSC", "HPET", ...             */
    char     tsc_source[HWINFO_TEXT];       /* how its rate was found         */
    uint64_t tsc_hz;
    uint32_t firmware;                      /* HWINFO_FIRMWARE_*, 0 unknown   */
    uint32_t cpus;
    /* The screen the bootloader set up. */
    uint64_t framebuffer_physical;
    uint32_t framebuffer_width, framebuffer_height, framebuffer_pitch;
    uint32_t framebuffer_present;
    /* DMA isolation (drivers/iommu). */
    uint32_t iommu_active;
    uint32_t iommu_units, iommu_translating;
    uint32_t iommu_private, iommu_blocked, iommu_passthrough, iommu_untranslated;
    uint32_t reserved0;
    uint64_t iommu_faults, iommu_faults_not_logged;
    uint64_t iommu_last_fault_address;
    uint8_t  iommu_last_fault_bus, iommu_last_fault_devfn, iommu_last_fault_reason;
    uint8_t  iommu_has_fault;
    uint32_t reserved1;
    char     iommu_last_fault_text[HWINFO_TEXT];
    uint64_t memory_reported;               /* RAM in the firmware's map      */
    uint64_t reserved2[7];
    uint32_t tsc_count;
    uint32_t reserved3;
    struct hwinfo_tsc_sync tsc[HWINFO_CPUS_MAX];
    /* Version 2: how this boot was checked (src/boot/verified_boot.h,
     * docs/SECURE_BOOT.md). */
    uint32_t secure_boot;                   /* HWINFO_SECURE_BOOT_*           */
    int32_t  shim_validation;               /* 1 on, 0 switched off (shim's
                                             * MokSBState), -1 not known      */
    uint32_t boot_hashes;                   /* HWINFO_BOOT_HASH_*             */
    uint32_t boot_files_checked;            /* compared with their hash       */
    uint32_t boot_files_mismatched;         /* ... and different: left out    */
    uint32_t boot_files_unlisted;           /* not in the list: left out      */
    uint32_t boot_kernel_checked;           /* 1: kernel.elf was among them   */
    uint32_t boot_policy;                   /* HWINFO_BOOT_POLICY_* (was
                                             * reserved: 0 from older kernels) */
    char     secure_boot_note[HWINFO_TEXT]; /* why unknown, or a remark       */
    char     boot_first_problem[HWINFO_TEXT]; /* the first file left out      */
    /* The boot policy's verdict (src/boot/boot_policy.h); these were
     * reserved, so 0 means "not reported". */
    uint32_t boot_policy_verdict;           /* HWINFO_BOOT_VERDICT_*          */
    uint32_t boot_policy_built;             /* HWINFO_BOOT_POLICY_* the kernel
                                             * was built with                 */
    uint32_t boot_files_missing;            /* critical files listed, not loaded */
    uint32_t boot_critical_problems;        /* critical files that failed     */
    uint32_t boot_files_left_out;
    uint32_t boot_would_rescue;             /* 1: a release build would stop  */
    uint64_t reserved5;
    /* Version 3: the options this boot was started with - the boot menu
     * entry's "cmdline:" (safe mode, writing to USB disks, ...); "" for
     * the normal entry. */
    char     boot_options[HWINFO_BOOT_OPTIONS_MAX];
    /* Version 4: when this boot reached each step, in milliseconds since
     * the kernel started (HWINFO_BOOT_STEP_*); 0 not (yet) reached. */
    uint64_t boot_step_ms[HWINFO_BOOT_STEPS];
    /* Version 5: the commit the kernel was built from - "15b621f", with
     * "+" after it if built with uncommitted changes; "" without git. */
    char     build_commit[16];
};
#define HWINFO_SYSTEM_V1_SIZE 3040u
#define HWINFO_SYSTEM_V2_SIZE (HWINFO_SYSTEM_V1_SIZE + 192u)
_Static_assert(__builtin_offsetof(struct hwinfo_system, secure_boot) == HWINFO_SYSTEM_V1_SIZE,
               "struct hwinfo_system version 1 is ABI");
_Static_assert(__builtin_offsetof(struct hwinfo_system, boot_options) == HWINFO_SYSTEM_V2_SIZE,
               "struct hwinfo_system version 2 is ABI");
#define HWINFO_SYSTEM_V3_SIZE (HWINFO_SYSTEM_V2_SIZE + HWINFO_BOOT_OPTIONS_MAX)
_Static_assert(__builtin_offsetof(struct hwinfo_system, boot_step_ms) == HWINFO_SYSTEM_V3_SIZE,
               "struct hwinfo_system version 3 is ABI");
#define HWINFO_SYSTEM_V4_SIZE (HWINFO_SYSTEM_V3_SIZE + 8u * HWINFO_BOOT_STEPS)
_Static_assert(__builtin_offsetof(struct hwinfo_system, build_commit) == HWINFO_SYSTEM_V4_SIZE,
               "struct hwinfo_system version 4 is ABI");
_Static_assert(sizeof(struct hwinfo_system) == HWINFO_SYSTEM_V4_SIZE + 16,
               "struct hwinfo_system is ABI");

/* hwinfo_system.secure_boot: what the firmware's SecureBoot variable said. */
#define HWINFO_SECURE_BOOT_UNKNOWN     0u   /* not readable (see the note)   */
#define HWINFO_SECURE_BOOT_NOT_UEFI    1u   /* started by a BIOS             */
#define HWINFO_SECURE_BOOT_OFF         2u
#define HWINFO_SECURE_BOOT_ON          3u
#define HWINFO_SECURE_BOOT_SETUP_MODE  4u   /* off, no platform key enrolled */

/* hwinfo_system.boot_policy and boot_policy_built (0: not reported). */
#define HWINFO_BOOT_POLICY_DEVELOPMENT 1u
#define HWINFO_BOOT_POLICY_RELEASE     2u

/* hwinfo_system.boot_policy_verdict (0: not reported). */
#define HWINFO_BOOT_VERDICT_MET        1u   /* every file matched            */
#define HWINFO_BOOT_VERDICT_DEGRADED   2u   /* files left out, booted on     */
#define HWINFO_BOOT_VERDICT_UNCHECKED  3u   /* development, no usable list   */
#define HWINFO_BOOT_VERDICT_RESCUE     4u   /* release: the rescue console   */

/* hwinfo_system.boot_hashes: the kernel's own check of the boot files. */
#define HWINFO_BOOT_HASH_NONE          0u   /* no list of hashes on the stick */
#define HWINFO_BOOT_HASH_OK            1u   /* every file matched            */
#define HWINFO_BOOT_HASH_FAILED        2u   /* some left out                 */

/* -------------------------------------------------------------- drivers -- */

/*
 * The drivers built into the kernel (src/drivers/driver_list.c): each
 * tells the list when it takes a device, lets one go (a stick pulled
 * out) or could not start one, so this is what happened, not a guess
 * from the device's class. A file system counts its mounted volumes as
 * its devices.
 */
#define HWINFO_DRIVERS_MAX          32
#define HWINFO_DRIVER_DEVICES_MAX   4

/* hwinfo_driver.kind */
#define HWINFO_DRIVER_STORAGE       1u      /* disk controllers, USB disks     */
#define HWINFO_DRIVER_INPUT         2u      /* keyboards, mice                 */
#define HWINFO_DRIVER_NETWORK       3u
#define HWINFO_DRIVER_SOUND         4u
#define HWINFO_DRIVER_DISPLAY       5u
#define HWINFO_DRIVER_BUS           6u      /* USB controllers                 */
#define HWINFO_DRIVER_SYSTEM        7u      /* clock, ACPI, IOMMU, serial port */
#define HWINFO_DRIVER_FILE_SYSTEM   8u
#define HWINFO_DRIVER_CAMERA        9u      /* cameras (USB Video Class)       */

/* hwinfo_driver.state */
#define HWINFO_DRIVER_UNUSED        0u      /* built in; no device for it      */
#define HWINFO_DRIVER_RUNNING       1u      /* runs `devices` devices          */
#define HWINFO_DRIVER_FAILED        2u      /* found a device, couldn't start it
                                               (and runs none): `message` says why */
#define HWINFO_DRIVER_OFF           3u      /* turned off (a boot option):
                                               `message` says which            */

struct hwinfo_driver {
    char     name[16];                      /* "ahci"                          */
    char     what[48];                      /* "SATA disks (AHCI)"             */
    uint8_t  kind;                          /* HWINFO_DRIVER_* kind            */
    uint8_t  state;                         /* HWINFO_DRIVER_* state           */
    uint16_t devices;                       /* devices it runs now             */
    uint32_t failures;                      /* devices it couldn't start, ever */
    uint64_t since_ms;                      /* uptime at its first device; 0   */
    char     device[HWINFO_DRIVER_DEVICES_MAX][24];  /* "00:17.0", "usb0"; the first ones */
    char     message[96];                   /* the last failure, or why it's off */
};
_Static_assert(sizeof(struct hwinfo_driver) == 272, "struct hwinfo_driver is ABI");

struct hwinfo_drivers {
    struct hwinfo_header h;
    uint32_t count;
    uint32_t reserved;
    struct hwinfo_driver drivers[HWINFO_DRIVERS_MAX];
};
_Static_assert(sizeof(struct hwinfo_drivers) == 24 + 272 * HWINFO_DRIVERS_MAX,
               "struct hwinfo_drivers is ABI");

/* ---------------------------------------------------------------- power -- */
/*
 * HWINFO_POWER: the batteries (PNP0C0A: _STA, _BST, _BIX or _BIF), the AC
 * adapter (ACPI0003: _PSR), the lid (PNP0C0D: _LID) and the kernel's power
 * policy (src/drivers/acpi/battery.h). The kernel runs the firmware's
 * methods on a thread of its own - when the firmware says something
 * changed (Notify 0x80/0x81, an EC event) and every 30 s while
 * discharging (every 2 min otherwise) - and keeps the answer: asking
 * costs a copy, no AML. Anyone may ask (the battery's serial: root).
 *
 * EVENTS WITHOUT A PORT. `generation` rises with every change of anything
 * here; a program that shows it (the desktop's battery icon, the System
 * Monitor) asks once a second and redraws only when it moved - the way
 * the desktop follows the network (NET_STATUS's generation). The policy's
 * events carry counters of their own: `warning_sequence` rises once per
 * low-battery warning (and once when plugging in cancels it),
 * `button_sequence` once per press of the power button. The DECISIONS -
 * shutting down at 2 % or when the lid stays closed, the power button's
 * time-out - are the kernel's: no program has to be running for them, and
 * killing the desktop stops none of them. Programs only show them and
 * answer the button's question (SYS_POWER_POLICY, abi/syscall.h).
 *
 * UNITS. Energies in mWh, powers in mW, whatever the firmware uses: a
 * battery that reports mA/mAh (HWINFO_BAT_UNIT_MA) is converted with its
 * design voltage (else its present voltage); if neither is known the
 * energies are HWINFO_POWER_UNKNOWN, but the percentage and the time left
 * (ratios of the firmware's own numbers) still are known. A value the
 * firmware gives as 0xFFFFFFFF ("unknown"), or one that can't be worked
 * out (a time left at a rate of 0), is HWINFO_POWER_UNKNOWN. Percentages
 * are in tenths (0-1000).
 */
#define HWINFO_BATTERIES_MAX    2
#define HWINFO_POWER_UNKNOWN    0xFFFFFFFFu

/* hwinfo_battery.flags */
#define HWINFO_BAT_PRESENT      (1u << 0)   /* _STA: a battery is in the slot   */
#define HWINFO_BAT_DISCHARGING  (1u << 1)   /* _BST state bit 0                 */
#define HWINFO_BAT_CHARGING     (1u << 2)   /* _BST state bit 1                 */
#define HWINFO_BAT_CRITICAL     (1u << 3)   /* _BST state bit 2: the firmware
                                               says it is critically low       */
#define HWINFO_BAT_BIX          (1u << 4)   /* the details came from _BIX       */
#define HWINFO_BAT_BIF          (1u << 5)   /* ... from _BIF (no _BIX)          */
#define HWINFO_BAT_UNIT_MA      (1u << 6)   /* the firmware counts mA and mAh   */
#define HWINFO_BAT_BELOW_LOW    (1u << 7)   /* at or below the firmware's "low"
                                               level (its critical level)       */
#define HWINFO_BAT_READ_FAILED  (1u << 8)   /* the last _BST failed: old values */

/* hwinfo_battery.state and hwinfo_power.state */
#define HWINFO_POWER_STATE_NONE         0u  /* no battery                       */
#define HWINFO_POWER_STATE_DISCHARGING  1u
#define HWINFO_POWER_STATE_CHARGING     2u
#define HWINFO_POWER_STATE_FULL         3u  /* neither, and (nearly) full       */
#define HWINFO_POWER_STATE_IDLE         4u  /* neither, not full: plugged in but
                                               not charging (a charge limit)    */

struct hwinfo_battery {
    uint32_t flags;                         /* HWINFO_BAT_*                     */
    uint32_t state;                         /* HWINFO_POWER_STATE_*             */
    uint32_t percent;                       /* tenths of a per cent; UNKNOWN    */
    uint32_t minutes;                       /* to empty (discharging) or to full
                                               (charging); UNKNOWN              */
    uint32_t remaining_mwh;                 /* the energies (UNITS above)       */
    uint32_t full_mwh;                      /* when last fully charged          */
    uint32_t design_mwh;                    /* when new                         */
    uint32_t warning_mwh;                   /* the firmware's warning level     */
    uint32_t low_mwh;                       /* ... and its low (critical) level */
    uint32_t rate_mw;                       /* drawn or charged, never negative */
    uint32_t voltage_mv;                    /* now                              */
    uint32_t design_voltage_mv;
    uint32_t wear;                          /* tenths of a per cent of the design
                                               capacity lost; UNKNOWN           */
    uint32_t cycles;                        /* charge cycles (_BIX); UNKNOWN    */
    uint32_t raw_state;                     /* _BST's first value, as it was    */
    uint32_t reserved;
    uint64_t updated_ms;                    /* uptime of the last _BST          */
    char     path[40];                      /* "\_SB.PCI0.LPCB.EC0.BAT0"        */
    char     model[24];                     /* _BIX/_BIF's strings, printable   */
    char     serial[24];                    /* root only (HWINFO_FLAG_MASKED)   */
    char     technology[16];                /* "LION", "LiP"                    */
    char     manufacturer[24];
};
_Static_assert(sizeof(struct hwinfo_battery) == 200, "struct hwinfo_battery is ABI");

/* hwinfo_power.flags */
#define HWINFO_POWER_SERVICE       (1u << 0)    /* the kernel's power service runs
                                                   (it needs the AML interpreter) */
#define HWINFO_POWER_AC_PRESENT    (1u << 1)    /* an AC adapter device exists     */
#define HWINFO_POWER_AC_ONLINE     (1u << 2)    /* ... and the charger is plugged in */
#define HWINFO_POWER_LID_PRESENT   (1u << 3)
#define HWINFO_POWER_LID_OPEN      (1u << 4)
#define HWINFO_POWER_SHUTTING_DOWN (1u << 5)    /* the policy started a shutdown   */

/* hwinfo_power.warning: the low-battery warning in force */
#define HWINFO_POWER_WARN_NONE      0u
#define HWINFO_POWER_WARN_LOW       1u      /* at warn_low (10 %)               */
#define HWINFO_POWER_WARN_VERY_LOW  2u      /* at warn_very_low (5 %)           */
#define HWINFO_POWER_WARN_EMPTY     3u      /* at shutdown_at (2 %), or critical:
                                               shutting down                    */

/* hwinfo_power.button */
#define HWINFO_POWER_BUTTON_NONE    0u
#define HWINFO_POWER_BUTTON_ASKING  1u      /* pressed: "Shut down?" is due; the
                                               kernel shuts down when
                                               button_seconds runs out          */

/* hwinfo_power.lid_action (and SYS_POWER_POLICY's POWER_POLICY_LID) */
#define HWINFO_LID_SHUT_DOWN        0u      /* the default                      */
#define HWINFO_LID_NOTHING          1u      /* an external screen: keep running */

/* hwinfo_power.shutdown_reason: why the policy shut the computer down */
#define HWINFO_POWER_REASON_NONE    0u
#define HWINFO_POWER_REASON_BATTERY 1u
#define HWINFO_POWER_REASON_LID     2u
#define HWINFO_POWER_REASON_BUTTON  3u
#define HWINFO_POWER_REASON_THERMAL 4u      /* a thermal zone reached its _CRT  */

/*
 * hwinfo_power.cpu (HWINFO_POWER version 2): the processor's own power
 * management (src/arch/x86_64/cpu_power.h, cpu_idle.h; PLAN.md K step C).
 * Filled whether or not the AML interpreter runs.
 *
 *   IDLE STATES. What an idle processor does: `hlt` (C1), or `mwait` with
 *   a hint for a deeper C-state - from the firmware's _CST (its FFH
 *   entries), else CPUID leaf 5's C1/C1E. A state deeper than C1E is used
 *   only when the APIC timer keeps running in it (CPUID ARAT). The idle
 *   loop picks a state per sleep from the time to the next timer event
 *   and the recent sleeps (a small "menu" governor). usage/residency_us
 *   add up every processor; they only ever grow (a new table, read from
 *   _CST after the boot, starts them again).
 *   SPEED SHIFT (HWP). The processor picks its own clock within the range
 *   and with the energy-performance preference (EPP) the profile sets.
 *   TICKLESS IDLE. An idle CPU stops its 1 ms tick and sleeps until its
 *   next timer event (at most tickless_max_ms); boot option nohz=off keeps
 *   the tick. Each CPU's ticks and sleeps: HWINFO_INTERRUPTS version 3.
 *   PROFILES. HWINFO_PROFILE_*: the person's choice (profile_chosen) and
 *   the one in force (profile: Power saver while on battery when
 *   saver_on_battery is set). Set with SYS_POWER_POLICY.
 */
#define HWINFO_PROFILE_SAVER        0u
#define HWINFO_PROFILE_BALANCED     1u      /* the default                  */
#define HWINFO_PROFILE_PERFORMANCE  2u
#define HWINFO_PROFILE_COUNT        3u

/* hwinfo_cpu_power.flags */
#define HWINFO_CPUPM_HWP            (1u << 0)   /* the processor has HWP      */
#define HWINFO_CPUPM_HWP_ON         (1u << 1)   /* ... and it is on          */
#define HWINFO_CPUPM_HWP_FIRMWARE   (1u << 2)   /* the firmware had switched
                                                   it on already             */
#define HWINFO_CPUPM_EPP            (1u << 3)   /* HWP has the EPP field     */
#define HWINFO_CPUPM_EPB            (1u << 4)   /* IA32_ENERGY_PERF_BIAS     */
#define HWINFO_CPUPM_MWAIT          (1u << 5)   /* MONITOR/MWAIT             */
#define HWINFO_CPUPM_ARAT           (1u << 6)   /* the APIC timer always runs */
#define HWINFO_CPUPM_NOHWP          (1u << 7)   /* boot option nohwp: no MSR
                                                   write at all              */
#define HWINFO_CPUPM_IDLE_HALT      (1u << 8)   /* boot option idle=halt     */
#define HWINFO_CPUPM_ON_BATTERY     (1u << 9)   /* the power service says so */
#define HWINFO_CPUPM_OSC            (1u << 10)  /* _OSC or _PDC told the
                                                   firmware what Kovalen does */
#define HWINFO_CPUPM_TICKLESS       (1u << 11)  /* tickless idle: an idle CPU
                                                   stops its 1 ms tick       */
#define HWINFO_CPUPM_NOHZ_OFF       (1u << 12)  /* boot option nohz=off      */
#define HWINFO_CPUPM_IDLE_KEPT      (1u << 13)  /* idle_entries and cstates[]'
                                                   usage/residency_us are the
                                                   kept copy read at
                                                   cpu_idle_sampled_us (anyone
                                                   but root; "WHO MAY")       */

/* hwinfo_cpu_power.idle_source */
#define HWINFO_IDLE_HLT             0u      /* hlt only                     */
#define HWINFO_IDLE_CPUID           1u      /* CPUID leaf 5: C1 (and C1E)   */
#define HWINFO_IDLE_CST             2u      /* the firmware's _CST          */

#define HWINFO_CSTATES_MAX          8
#define HWINFO_CSTATE_HLT           0xFFFFFFFFu /* mwait_hint: `hlt`, not mwait */

struct hwinfo_cstate {
    char     name[8];                       /* "C1", "C1E", "C6", "C10"     */
    uint32_t mwait_hint;                    /* or HWINFO_CSTATE_HLT          */
    uint32_t latency_us;                    /* to wake up from it            */
    uint32_t target_us;                     /* the shortest sleep worth it   */
    uint32_t reserved;
    uint64_t usage;                         /* times entered, all CPUs       */
    uint64_t residency_us;                  /* time spent in it, all CPUs    */
};
_Static_assert(sizeof(struct hwinfo_cstate) == 40, "struct hwinfo_cstate is ABI");

struct hwinfo_cpu_power {
    uint32_t flags;                         /* HWINFO_CPUPM_*                */
    uint32_t profile;                       /* in force: HWINFO_PROFILE_*    */
    uint32_t profile_chosen;                /* the person's choice           */
    uint32_t saver_on_battery;              /* 1: Power saver on battery     */
    uint32_t idle_source;                   /* HWINFO_IDLE_*                 */
    uint32_t cstate_count;                  /* entries in cstates[]          */
    /* HWP: IA32_HWP_CAPABILITIES, and IA32_HWP_REQUEST as written (ratios:
     * x 100 MHz on Intel's client processors); all 0 without HWP. */
    uint8_t  hwp_highest, hwp_guaranteed, hwp_efficient, hwp_lowest;
    uint8_t  req_min, req_max, req_desired, req_epp;
    uint32_t epb;                           /* 0-15 as written, or UNKNOWN   */
    uint32_t cpus_applied;                  /* processors running the profile */
    uint32_t cpus_online;
    uint32_t msr_refused;                   /* writes the allowlist refused  */
    uint32_t msr_faults;                    /* writes the processor refused  */
    uint32_t tickless_max_ms;               /* TICKLESS: the longest an idle
                                               CPU goes without a tick (0 from
                                               a kernel before K203)         */
    uint64_t idle_entries;                  /* every sleep, all CPUs         */
    struct hwinfo_cstate cstates[HWINFO_CSTATES_MAX];
};
#define HWINFO_CPU_POWER_SIZE   (64 + 40 * HWINFO_CSTATES_MAX)
_Static_assert(sizeof(struct hwinfo_cpu_power) == HWINFO_CPU_POWER_SIZE,
               "struct hwinfo_cpu_power is ABI");

/*
 * HWINFO_POWER version 4 (K1101, K1105): the SHUTDOWN, honestly (docs/AI.md
 * 3.1: the desktop, the Task Manager and agents can read what it is doing
 * instead of guessing from a frozen screen). shell/power.h has the phases.
 *   phase            HWINFO_SHUTDOWN_PHASE_*: NONE while no shutdown or
 *                    restart is on its way
 *   action           POWER_OFF or POWER_RESTART (abi/syscall.h); 0: none
 *   flags            HWINFO_SHUTDOWN_URGENT (the battery empty, heat: the
 *                    short budgets)
 *   phase_since_ms   uptime the phase began
 *   save_since_ms    uptime the kernel's save began (PROGRAMS); 0 before
 *   asked_by         who asked: "initk", "the power policy", "the kernel
 *                    console", "the program in front"
 *   waiting_for      what the phase waits for now ("the disk manager's
 *                    job", "fsck repair" ...); "" when nothing
 * And how the LAST shutdown ended - the one before this start - read from
 * its record on the system disk (lib/shutdown_record.h) when that disk
 * was first there:
 *   last             HWINFO_LAST_SHUTDOWN_*
 *   last_action      POWER_OFF / POWER_RESTART; 0 (no shutdown)
 *   last_phase       SAVING, CUT: the phase it stopped in; DONE: STORAGE
 *   last_flags       HWINFO_SHUTDOWN_URGENT, _UNWRITTEN (a disk refused
 *                    its last writes: last_unwritten names them), _IN_USE
 *                    (last_busy volumes stayed in use; written anyway)
 *   last_uptime_ms   how long that start had run when the record was written
 *   last_save_ms     how long its save had run
 *   last_asked_by, last_waiting_for, last_unwritten  as above
 * Anyone may read it: none of it is private.
 */
#define HWINFO_SHUTDOWN_PHASE_NONE      0u
#define HWINFO_SHUTDOWN_PHASE_ASKED     1u      /* initk stops the services   */
#define HWINFO_SHUTDOWN_PHASE_PROGRAMS  2u      /* stopping programs          */
#define HWINFO_SHUTDOWN_PHASE_WORK      3u      /* kernel disk work ending    */
#define HWINFO_SHUTDOWN_PHASE_NETWORK   4u      /* the access point told      */
#define HWINFO_SHUTDOWN_PHASE_STORAGE   5u      /* volumes written, unmounted */
#define HWINFO_SHUTDOWN_PHASE_DISKS     6u      /* the disks told             */
#define HWINFO_SHUTDOWN_PHASE_HOLD      7u      /* the screen's least time    */
#define HWINFO_SHUTDOWN_PHASE_OFF       8u      /* switching off, restarting  */

#define HWINFO_SHUTDOWN_URGENT          (1u << 0)
#define HWINFO_SHUTDOWN_UNWRITTEN       (1u << 1)
#define HWINFO_SHUTDOWN_IN_USE          (1u << 2)

#define HWINFO_LAST_SHUTDOWN_NOT_READ   0u      /* no system disk yet this start */
#define HWINFO_LAST_SHUTDOWN_NONE       1u      /* no record on it (the first
                                                 * start that keeps one, or a
                                                 * new disk; read-only disks
                                                 * keep none)                  */
#define HWINFO_LAST_SHUTDOWN_STOPPED    2u      /* no shutdown at all: the power
                                                 * went, a crash, a reset, the
                                                 * power button held           */
#define HWINFO_LAST_SHUTDOWN_SAVING     3u      /* its save began, never ended:
                                                 * the power went or a reset in
                                                 * last_phase (or its deadline
                                                 * cut it there and could not
                                                 * write that)                 */
#define HWINFO_LAST_SHUTDOWN_CUT        4u      /* cut by its deadline in
                                                 * last_phase                  */
#define HWINFO_LAST_SHUTDOWN_DONE       5u      /* the save finished (see
                                                 * last_flags)                 */
#define HWINFO_LAST_SHUTDOWN_DAMAGED    6u      /* the record was unreadable   */

#define HWINFO_SHUTDOWN_TEXT            48

struct hwinfo_shutdown {
    uint32_t phase;
    uint32_t action;
    uint32_t flags;
    uint32_t reserved;                      /* 0                              */
    uint64_t phase_since_ms;
    uint64_t save_since_ms;
    char     asked_by[HWINFO_SHUTDOWN_TEXT];
    char     waiting_for[HWINFO_SHUTDOWN_TEXT];
    uint32_t last;
    uint32_t last_action;
    uint32_t last_phase;
    uint32_t last_flags;
    uint32_t last_busy;
    uint32_t last_reserved;                 /* 0                              */
    uint64_t last_uptime_ms;
    uint64_t last_save_ms;
    char     last_asked_by[HWINFO_SHUTDOWN_TEXT];
    char     last_waiting_for[HWINFO_SHUTDOWN_TEXT];
    char     last_unwritten[HWINFO_SHUTDOWN_TEXT];
};
#define HWINFO_SHUTDOWN_SIZE 312
_Static_assert(sizeof(struct hwinfo_shutdown) == HWINFO_SHUTDOWN_SIZE,
               "struct hwinfo_shutdown is ABI");

struct hwinfo_power {
    struct hwinfo_header h;
    uint64_t generation;                    /* rises with every change below    */
    uint32_t flags;                         /* HWINFO_POWER_*                   */
    uint32_t battery_count;                 /* entries in batteries[]           */
    /* All batteries together. */
    uint32_t state;                         /* HWINFO_POWER_STATE_*             */
    uint32_t percent;                       /* tenths; UNKNOWN                  */
    uint32_t minutes;                       /* to empty or to full; UNKNOWN     */
    /* Low battery (only while discharging, not on AC). */
    uint32_t warning;                       /* HWINFO_POWER_WARN_*              */
    uint64_t warning_sequence;              /* +1 per warning or cancellation   */
    uint32_t warn_low;                      /* per cent: 10                     */
    uint32_t warn_very_low;                 /* 5                                */
    uint32_t shutdown_at;                   /* 2                                */
    /* The power button. */
    uint32_t button;                        /* HWINFO_POWER_BUTTON_*            */
    uint64_t button_sequence;               /* +1 per press                     */
    uint32_t button_seconds;                /* ASKING: seconds before it shuts down */
    /* The lid. */
    uint32_t lid_action;                    /* HWINFO_LID_* in force now        */
    uint32_t lid_closes;                    /* times it was seen closing        */
    uint32_t shutdown_reason;               /* HWINFO_POWER_REASON_*            */
    uint64_t refreshes;                     /* firmware reads since boot        */
    uint64_t events;                        /* notifications that woke it       */
    struct hwinfo_battery batteries[HWINFO_BATTERIES_MAX];
    /* Version 2: the processor's power management (above). */
    struct hwinfo_cpu_power cpu;
    /* Version 3 (K508): the uptime cpu's idle counts were read at - now
     * for root, up to HWINFO_IDLE_KEPT_MS ago for anyone else ("WHO
     * MAY"). A share of time over two answers uses this interval. */
    uint64_t cpu_idle_sampled_us;
    /* Version 4 (K1101, K1105): the shutdown - what one on its way is
     * doing, and how the last one ended (struct hwinfo_shutdown, above). */
    struct hwinfo_shutdown shutdown;
};
#define HWINFO_POWER_V1_SIZE    (112 + 200 * HWINFO_BATTERIES_MAX)
#define HWINFO_POWER_V2_SIZE    (HWINFO_POWER_V1_SIZE + HWINFO_CPU_POWER_SIZE)
#define HWINFO_POWER_V3_SIZE    (HWINFO_POWER_V2_SIZE + 8)
_Static_assert(__builtin_offsetof(struct hwinfo_power, cpu) == HWINFO_POWER_V1_SIZE,
               "struct hwinfo_power is ABI");
_Static_assert(__builtin_offsetof(struct hwinfo_power, cpu_idle_sampled_us) ==
               HWINFO_POWER_V2_SIZE, "struct hwinfo_power version 2 is ABI");
_Static_assert(__builtin_offsetof(struct hwinfo_power, shutdown) == HWINFO_POWER_V3_SIZE,
               "struct hwinfo_power version 3 is ABI");
_Static_assert(sizeof(struct hwinfo_power) == HWINFO_POWER_V3_SIZE + HWINFO_SHUTDOWN_SIZE,
               "struct hwinfo_power is ABI");

/* -------------------------------------------------------------- thermal -- */
/*
 * HWINFO_THERMAL: the temperatures the FIRMWARE knows (src/drivers/acpi/
 * thermal.h). The processor's own temperatures are HWINFO_CPU's (its
 * thermal status registers); these are the others - the ones laptops
 * keep behind ACPI:
 *   - ACPI thermal zones (ThermalZone objects, usually \_TZ.TZ00): _TMP,
 *     and _CRT, the temperature at which the firmware itself switches off;
 *   - Intel's Dynamic Platform and Thermal Framework sensors (INT3403
 *     devices, e.g. the Legion 5's \_SB.PCI0.LPCB.EC0.SEN1-SEN7): _TMP, and
 *     _STR, the firmware's own name for it, if it has one.
 * The kernel reads them on a thread of its own ("acpi thermal") every
 * HWINFO_THERMAL_POLL_MS and keeps the answer: asking costs a copy, no
 * AML. Nothing is ever written: no trip point, no fan, no _SCP.
 *
 * ACTED ON (G6): a zone that reads at or above its _CRT twice in a row
 * (two polls, ~2 s apart) makes the kernel shut down cleanly, as ACPI
 * asks ("the OS must shut down immediately"): flag CRITICAL, and
 * hwinfo_power's shutdown_reason THERMAL. At or above its _HOT the
 * firmware asks for hibernation (S4), which Kovalen does not have: flag
 * HOT and a warning in the log, nothing else.
 *
 * UNITS. Temperatures in tenths of a kelvin, as ACPI gives them;
 * programs show (dk - 2732) / 10 degrees Celsius (ACPI's and Linux's
 * convention: 3132 is 40.0 C). 0 means "not known". A _TMP answer
 * outside HWINFO_THERMAL_MIN_DK..HWINFO_THERMAL_MAX_DK (-50 to 125 C) is
 * no reading (firmware that answers 0, or garbage, before its EC is up):
 * flag BAD_VALUE, VALID cleared, the last good value kept. A _TMP that
 * fails (an AML error) is FAILED, the same way, and is tried again less
 * and less often (up to once a minute) so a broken one does not fill the
 * log. min_dk/max_dk are over the good readings since boot.
 *
 * WHO MAY: anyone. Names and paths are the firmware's, the same on every
 * machine of a model.
 */
#define HWINFO_THERMAL_MAX      16
#define HWINFO_THERMAL_MIN_DK   2232u       /* -50.0 C                          */
#define HWINFO_THERMAL_MAX_DK   3982u       /* 125.0 C                          */
#define HWINFO_THERMAL_POLL_MS  2000u

/* hwinfo_thermal.flags */
#define HWINFO_THERMAL_SERVICE      (1u << 0)   /* the reader runs (it needs the AML
                                                   interpreter)                   */
#define HWINFO_THERMAL_TRUNCATED    (1u << 1)   /* more sensors than fit           */

/* hwinfo_thermal_sensor.kind */
#define HWINFO_THERMAL_ZONE         1u          /* an ACPI ThermalZone              */
#define HWINFO_THERMAL_INT3403      2u          /* an Intel DPTF sensor             */

/* hwinfo_thermal_sensor.flags */
#define HWINFO_THERMAL_VALID        (1u << 0)   /* the latest _TMP was a good reading */
#define HWINFO_THERMAL_NO_TMP       (1u << 1)   /* it has no _TMP: never read         */
#define HWINFO_THERMAL_FAILED       (1u << 2)   /* the latest _TMP failed (AML error) */
#define HWINFO_THERMAL_BAD_VALUE    (1u << 3)   /* the latest _TMP was out of bounds  */
#define HWINFO_THERMAL_NAMED        (1u << 4)   /* `name` is the firmware's (_STR)    */
#define HWINFO_THERMAL_HAS_CRT      (1u << 5)   /* critical_dk is the zone's _CRT     */
#define HWINFO_THERMAL_HOT          (1u << 6)   /* the zone is at or above its _HOT   */
#define HWINFO_THERMAL_CRITICAL     (1u << 7)   /* ... at or above _CRT: the kernel
                                                   shuts down after two readings */

struct hwinfo_thermal_sensor {
    uint32_t flags;                         /* HWINFO_THERMAL_VALID, ...        */
    uint32_t kind;                          /* HWINFO_THERMAL_ZONE / _INT3403   */
    uint32_t current_dk;                    /* the last good reading; 0 none    */
    uint32_t min_dk, max_dk;                /* since boot; 0 none               */
    uint32_t critical_dk;                   /* _CRT; 0 none                     */
    uint32_t raw;                           /* _TMP's last answer, as it was    */
    uint32_t failures;                      /* _TMP failures since boot         */
    uint64_t reads;                         /* good readings since boot         */
    uint64_t updated_ms;                    /* uptime of the last good reading  */
    char     path[48];                      /* "\_SB.PCI0.LPCB.EC0.SEN1"        */
    char     name[32];                      /* _STR, printable; else "Sensor 1"
                                               (or a zone's "Zone TZ00")       */
};
_Static_assert(sizeof(struct hwinfo_thermal_sensor) == 128,
               "struct hwinfo_thermal_sensor is ABI");

struct hwinfo_thermal {
    struct hwinfo_header h;
    uint64_t generation;                    /* rises with every change below    */
    uint32_t flags;                         /* HWINFO_THERMAL_SERVICE, ...      */
    uint32_t count;                         /* entries in sensors[]             */
    uint32_t poll_ms;                       /* how often they are read          */
    uint32_t reserved;
    uint64_t passes;                        /* reading passes since boot        */
    uint64_t reserved2[2];
    struct hwinfo_thermal_sensor sensors[HWINFO_THERMAL_MAX];
};
_Static_assert(sizeof(struct hwinfo_thermal) == 64 + 128 * HWINFO_THERMAL_MAX,
               "struct hwinfo_thermal is ABI");

/* ------------------------------------------------------------- firmware -- */
/*
 * HWINFO_FIRMWARE: what root's `acpi`, `acpi devices` and `acpi events`
 * show, for everyone, read-only:
 *   - the AML interpreter: state, counts, the EC, the SCI;
 *   - the devices worth knowing (battery, charger, lid, buttons, EC,
 *     fans, thermal zones and sensors, WMI, the backlight): what each is
 *     and its namespace path - listed by the thermal reader's thread (it
 *     runs _STA) once after boot, then every 10 minutes;
 *   - the firmware's last HWINFO_FW_EVENTS_MAX events (Notify, the power
 *     button, EC queries, GPEs switched off), oldest first;
 *   - the first display with a backlight (_BCL): its levels and, if _BQC
 *     answers, the level now (read with the temperatures). Only READ:
 *     Kovalen never calls _BCM.
 * Who may: anyone. The paths and levels are the firmware's, the same on
 * every machine of the model; the events say only that the charger, the
 * lid or the power button did something (HWINFO_POWER already tells as
 * much) - nothing of any account. Running a method stays root's (`acpi
 * eval`).
 */
#define HWINFO_FW_DEVICES_MAX       48
#define HWINFO_FW_EVENTS_MAX        32
#define HWINFO_BACKLIGHT_LEVELS_MAX 128

/* hwinfo_fw_event.kind (= drivers/acpi/aml.h's enum aml_event_kind) */
#define HWINFO_FW_EVENT_NOTIFY      1u
#define HWINFO_FW_EVENT_BUTTON      2u          /* the power button              */
#define HWINFO_FW_EVENT_GPE_OFF     3u          /* a GPE that fired too often    */
#define HWINFO_FW_EVENT_EC_QUERY    4u          /* the EC asked for _Qxx         */

/* hwinfo_firmware.flags */
#define HWINFO_FW_DEVICES_READ      (1u << 0)   /* the device list was made      */
#define HWINFO_FW_DEVICES_TRUNCATED (1u << 1)

/* hwinfo_firmware.backlight_flags */
#define HWINFO_BACKLIGHT_PRESENT    (1u << 0)   /* a display with _BCL           */
#define HWINFO_BACKLIGHT_LEVELS     (1u << 1)   /* _BCL answered a package       */
#define HWINFO_BACKLIGHT_CURRENT    (1u << 2)   /* _BQC answered                 */
#define HWINFO_BACKLIGHT_TRUNCATED  (1u << 3)   /* more levels than fit          */

struct hwinfo_fw_device {
    char     kind[24];                      /* "battery", "Intel thermal sensor" */
    char     path[40];                      /* "\_SB.PCI0.LPCB.EC0.BAT0"        */
};
_Static_assert(sizeof(struct hwinfo_fw_device) == 64, "struct hwinfo_fw_device is ABI");

struct hwinfo_fw_event {
    uint64_t sequence;                      /* 1, 2, ... since boot             */
    uint64_t uptime_ms;
    uint32_t kind;                          /* HWINFO_FW_EVENT_*                */
    uint32_t value;                         /* the Notify value, the query's xx */
    char     path[48];
};
_Static_assert(sizeof(struct hwinfo_fw_event) == 72, "struct hwinfo_fw_event is ABI");

struct hwinfo_firmware {
    struct hwinfo_header h;
    uint32_t aml_state;                     /* HWINFO_AML_*                     */
    uint32_t aml_version;                   /* ACPICA's, e.g. 0x20260930        */
    uint64_t objects, methods;              /* in the namespace                 */
    uint64_t errors, warnings;              /* ACPICA's messages and the glue's */
    uint64_t sci, gpes, notifies;           /* since boot                       */
    uint64_t ec_timeouts;                   /* EC transactions that timed out   */
    uint64_t init_ms;                       /* how long starting it took        */
    int32_t  sci_irq;                       /* -1: no SCI (events polled)       */
    uint32_t flags;                         /* HWINFO_FW_*                      */
    char     why[64];                       /* AML_FAILED: which step           */
    char     ec[96];                        /* "\_SB.PCI0.LPCB.EC0 ports 0x62/0x66 GPE 0x16" */
    uint32_t device_count;                  /* entries in devices[]             */
    uint32_t event_count;                   /* entries in events[]              */
    uint64_t event_sequence;                /* the newest event's (0: none)     */
    struct hwinfo_fw_device devices[HWINFO_FW_DEVICES_MAX];
    struct hwinfo_fw_event  events[HWINFO_FW_EVENTS_MAX];
    /* The backlight (read only). */
    uint32_t backlight_flags;               /* HWINFO_BACKLIGHT_*               */
    uint32_t backlight_count;               /* brightness levels in _BCL (all)  */
    uint32_t backlight_ac;                  /* _BCL's first: the level on AC    */
    uint32_t backlight_battery;             /* ... second: on battery           */
    uint32_t backlight_min, backlight_max;  /* of the levels                    */
    uint32_t backlight_current;             /* _BQC                             */
    uint32_t backlight_age_ms;              /* how old backlight_current is, ms
                                               (UINT32_MAX: older); 0 without
                                               HWINFO_BACKLIGHT_CURRENT. A read
                                               that failed for want of memory
                                               keeps the last level (K653)  */
    char     backlight_path[48];            /* "\_SB.PCI0.GFX0.DD1F"            */
    uint16_t backlight_levels[HWINFO_BACKLIGHT_LEVELS_MAX];    /* as listed     */
};
_Static_assert(sizeof(struct hwinfo_firmware) ==
               280 + 64 * HWINFO_FW_DEVICES_MAX + 72 * HWINFO_FW_EVENTS_MAX + 80 +
               2 * HWINFO_BACKLIGHT_LEVELS_MAX, "struct hwinfo_firmware is ABI");

/* ------------------------------------------------------------ the power kit --
 *
 * docs/POWER.md explains every number here, how exact it is and how to
 * measure with it. In short, each value is one of:
 *   MEASURED POWER/ENERGY  a counter the hardware or firmware keeps: RAPL
 *                          (the processor's own energy counters), the
 *                          battery's rate and its remaining capacity
 *   ESTIMATE               worked out from measured numbers with an
 *                          assumption that is said (per-program energy:
 *                          the package's energy split by CPU time)
 *   ACTIVITY ONLY          a count of work done (commands, frames, bytes)
 *                          with no energy behind it
 *   UNAVAILABLE            not readable here, with the reason
 * Every counter is cumulative since boot: a program that wants "since I
 * started" keeps the first answer and subtracts (no reset operation: this
 * call never changes anything).
 */

/* hwinfo_energy.domains[] (RAPL energy domains, Intel SDM vol. 3B 15.10) */
#define HWINFO_EDOM_PKG         0u      /* MSR 0x611: the whole processor package */
#define HWINFO_EDOM_CORES       1u      /* 0x639 (PP0): the cores - PART of PKG   */
#define HWINFO_EDOM_GFX         2u      /* 0x641 (PP1): integrated graphics - PART
                                           of PKG                                */
#define HWINFO_EDOM_DRAM        3u      /* 0x619: the memory (when the platform
                                           reports it)                           */
#define HWINFO_EDOM_PSYS        4u      /* 0x64D: the platform (PSys) - everything
                                           the processor's power delivery feeds,
                                           when the firmware enabled it          */
#define HWINFO_EDOMS            5u

/* hwinfo_energy_domain.flags */
#define HWINFO_EDOM_TRIED       (1u << 0)   /* CPUID/the model list say it exists */
#define HWINFO_EDOM_VALID       (1u << 1)   /* it was read                       */
#define HWINFO_EDOM_ZERO        (1u << 2)   /* it reads 0 and never moved: not
                                               enabled (PSys needs the firmware) */
#define HWINFO_EDOM_GAP         (1u << 3)   /* two reads were further apart than
                                               the counter takes to wrap at the
                                               package's limit: a wrap may be
                                               missing (energy_uj too low)       */

struct hwinfo_energy_domain {
    uint64_t energy_uj;                     /* counted since boot, wraps added  */
    uint64_t raw;                           /* the 32-bit register, last read    */
    uint32_t flags;                         /* HWINFO_EDOM_*                    */
    uint32_t wraps;                         /* times the register wrapped        */
    uint64_t read_ms;                       /* uptime of the last read           */
};
_Static_assert(sizeof(struct hwinfo_energy_domain) == 32, "hwinfo_energy_domain is ABI");

/* hwinfo_battery_meter.flags */
#define HWINFO_BMETER_PRESENT       (1u << 0)   /* a battery reports to the service */
#define HWINFO_BMETER_DISCHARGING   (1u << 1)   /* the last reading: discharging   */
#define HWINFO_BMETER_RATE          (1u << 2)   /* the last reading had a rate     */
#define HWINFO_BMETER_CAPACITY      (1u << 3)   /* ... and a remaining capacity    */

/*
 * The battery as an energy meter (src/drivers/power/power_model.c). The
 * firmware's _BST gives a rate (mW, often the embedded controller's own
 * average) and the remaining capacity (mWh); the kernel reads it every
 * 30 s while discharging (faster while `power report` runs). Two
 * independent measures of the energy drawn, both only over stretches
 * where two readings in a row were discharging:
 *   integrated_uwh / integrated_ms   the rate integrated over time
 *                                    (trapezoids between readings)
 *   capacity_drop_mwh / capacity_ms  what the fuel gauge's remaining
 *                                    capacity fell by (coarse: whole mWh,
 *                                    and some gauges step in 10s of mWh)
 * Their averages (energy / time) are the system's power from the
 * battery - everything: processor, screen, Wi-Fi, disks, the NVIDIA GPU,
 * the fans, the charger's own losses excluded.
 */
struct hwinfo_battery_meter {
    uint32_t flags;                         /* HWINFO_BMETER_*                  */
    uint32_t rate_mw;                       /* the last reading (or UNKNOWN)    */
    uint64_t sample_ms;                     /* uptime of the last _BST used     */
    uint64_t samples;                       /* distinct readings since boot     */
    uint64_t integrated_uwh;                /* the rate, integrated             */
    uint64_t integrated_ms;                 /* ... over this much time          */
    uint64_t capacity_drop_mwh;             /* the remaining capacity's drops   */
    uint64_t capacity_ms;                   /* ... over this much time          */
    uint32_t rate_min_mw, rate_max_mw;      /* over discharging readings (UNKNOWN
                                               before the first)                */
    uint32_t remaining_mwh;                 /* the last reading (or UNKNOWN)    */
    uint32_t poll_ms;                       /* the service reads this often now */
};
_Static_assert(sizeof(struct hwinfo_battery_meter) == 72, "hwinfo_battery_meter is ABI");

/* hwinfo_energy.activity[]: counts the drivers keep (power_activity.h).
 * ACTIVITY ONLY: work done, no energy behind it. */
#define HWINFO_ACT_NVME_COMMANDS    0u      /* I/O commands completed           */
#define HWINFO_ACT_NVME_BYTES       1u
#define HWINFO_ACT_AHCI_COMMANDS    2u
#define HWINFO_ACT_AHCI_BYTES       3u
#define HWINFO_ACT_USB_TRANSFERS    4u      /* bulk/interrupt/control, completed */
#define HWINFO_ACT_USB_BYTES        5u
#define HWINFO_ACT_WIFI_TX          6u      /* frames handed to the firmware    */
#define HWINFO_ACT_WIFI_RX          7u      /* frames the firmware gave us      */
#define HWINFO_ACT_AUDIO_PERIODS    8u      /* the mixer's 5 ms passes while sound plays */
#define HWINFO_ACT_KINDS            9u
#define HWINFO_ACT_MAX              16u

/* hwinfo_energy.flags */
/* HWINFO_ENERGY's index: 0, or this (a fresh battery reading asked for). */
#define HWINFO_ENERGY_FRESH_BATTERY 1u

#define HWINFO_ENERGY_RAPL          (1u << 0)   /* the RAPL unit register was read  */
#define HWINFO_ENERGY_COARSE        (1u << 1)   /* not root: energies in 1/16 J steps,
                                                   at most twice a second           */
#define HWINFO_ENERGY_CST_CONFIG    (1u << 2)   /* pkg_cst_config is valid          */
#define HWINFO_ENERGY_ATTRIBUTION   (1u << 3)   /* the per-program estimate runs    */
#define HWINFO_ENERGY_HYPERVISOR    (1u << 4)   /* a virtual machine: no RAPL       */
#define HWINFO_ENERGY_DECODED_CST   (1u << 5)   /* cst_limit is decoded (a model whose
                                                   encoding the kernel knows)       */

/* hwinfo_energy.backlight_way */
#define HWINFO_BL_UNDECIDED     0u      /* the slider has not moved yet           */
#define HWINFO_BL_NONE          1u      /* dimmed in software only               */
#define HWINFO_BL_INTEL         2u      /* the Intel GPU's PWM                   */
#define HWINFO_BL_ACPI          3u      /* the firmware's _BCM                   */
/* hwinfo_energy.backlight_flags */
#define HWINFO_BL_READ          (1u << 0)   /* the PWM registers were read        */
#define HWINFO_BL_PANEL_ON      (1u << 1)   /* PP_STATUS bit 31                   */
#define HWINFO_BL_PWM_ON        (1u << 2)   /* PWM_CTL bit 31                     */
#define HWINFO_BL_SET           (1u << 3)   /* backlight_percent was set by Kovalen */

/* hwinfo_energy.wifi_power_save */
#define HWINFO_WIFI_PS_UNKNOWN  0u      /* no Wi-Fi driver said                   */
#define HWINFO_WIFI_PS_OFF      1u      /* always awake (CAM)                     */
#define HWINFO_WIFI_PS_ON       2u      /* the firmware's power save              */

/* hwinfo_energy.cst_limit: the deepest package C-state MSR 0xE2 allows
 * (decoded for Skylake and later client models, SDM vol. 4 table 2-39). */
#define HWINFO_PC_LIMIT_UNKNOWN 0xFFu

struct hwinfo_energy {
    struct hwinfo_header h;
    uint64_t now_ms;                        /* uptime of this answer              */
    uint64_t polls;                         /* times the meters were read         */
    uint64_t max_gap_ms;                    /* longest time between two reads     */
    uint32_t flags;                         /* HWINFO_ENERGY_*                    */
    uint32_t energy_unit_shift;             /* RAPL: one count = 1/2^n J          */
    struct hwinfo_energy_domain domains[HWINFO_EDOMS];
    struct hwinfo_battery_meter battery;
    /* MSR_PKG_CST_CONFIG_CONTROL (0xE2), read on one processor (it is per
     * core on these models; the firmware sets them alike): bits 3:0 the
     * package C-state limit, bit 15 the lock (CFG Lock: nobody can change
     * it until reset), bits 25-30 auto-demotion. */
    uint64_t pkg_cst_config;
    uint32_t cst_limit;                     /* 2 = PC2 ... 10 = PC10, 0 = none,
                                               HWINFO_PC_LIMIT_UNKNOWN           */
    uint32_t cst_locked;                    /* bit 15 (1: locked)                 */
    /* The per-program estimate (HWINFO_APP_ENERGY), summed: the package
     * energy shared out so far, to programs, to the kernel's threads,
     * and what could not be (programs that ended between two rounds). */
    uint64_t attributed_apps_uj, attributed_kernel_uj, unattributed_uj;
    uint64_t attribution_rounds;
    /* Device activity (HWINFO_ACT_*). */
    uint32_t activity_kinds;                /* entries of activity[] in use       */
    uint32_t wifi_power_save;               /* HWINFO_WIFI_PS_*                   */
    uint64_t activity[HWINFO_ACT_MAX];
    /* The display. */
    uint32_t backlight_way;                 /* HWINFO_BL_*                        */
    uint32_t backlight_flags;
    uint32_t backlight_percent;             /* last set, or HWINFO_POWER_UNKNOWN  */
    uint32_t backlight_duty;                /* INTEL: the PWM's duty ...          */
    uint32_t backlight_frequency;           /* ... out of this                    */
    /* Sound. */
    uint32_t audio_streams;                 /* open streams                       */
    uint32_t audio_flags;                   /* bit 0: a sound device; bit 1: the
                                               null output (no device)            */
    uint32_t reserved32;
    uint64_t reserved[8];
};
_Static_assert(sizeof(struct hwinfo_energy) == 16 + 32 + 160 + 72 + 16 + 32 + 8 + 128 + 32 + 64,
               "struct hwinfo_energy is ABI");

/* hwinfo_devpower_fn.status */
#define HWINFO_DEVPOWER_READ        0u      /* the fields below were read          */
#define HWINFO_DEVPOWER_SKIPPED     1u      /* not touched on purpose (`why`): the
                                               discrete GPU powered off (default)  */
#define HWINFO_DEVPOWER_GONE        2u      /* it read all ones: off or removed    */

/* hwinfo_devpower_fn.pm_flags (the PM capability, PCI PM 1.2) */
#define HWINFO_PM_CAP           (1u << 0)   /* it has one                         */
#define HWINFO_PM_D1            (1u << 1)   /* supports D1                        */
#define HWINFO_PM_D2            (1u << 2)   /* supports D2                        */
#define HWINFO_PM_PME_D3COLD    (1u << 3)   /* can wake the system from D3cold    */
#define HWINFO_PM_NO_SOFT_RESET (1u << 4)   /* keeps its state through D3hot->D0  */
#define HWINFO_PM_PME_ENABLED   (1u << 5)   /* PMCSR: PME_En                      */
#define HWINFO_PM_PME_STATUS    (1u << 6)   /* PMCSR: PME_Status (it asked to wake) */

/* hwinfo_devpower_fn.link_flags (the PCI Express capability) */
#define HWINFO_LINK_PCIE        (1u << 0)   /* it has one (the fields below)      */
#define HWINFO_LINK_CLKPM_CAP   (1u << 1)   /* LNKCAP: clock power management     */
#define HWINFO_LINK_CLKPM_ON    (1u << 2)   /* LNKCTL: enabled                    */
#define HWINFO_LINK_ACTIVE      (1u << 3)   /* LNKSTS: data link layer active
                                               (reported by ports that can)      */
#define HWINFO_LINK_ACTIVE_CAP  (1u << 4)   /* ... and this one can               */

/* ASPM bits (aspm_support from LNKCAP 11:10, aspm_control from LNKCTL 1:0) */
#define HWINFO_ASPM_L0S         (1u << 0)
#define HWINFO_ASPM_L1          (1u << 1)

struct hwinfo_devpower_fn {
    uint8_t  bus, slot, function, status;   /* HWINFO_DEVPOWER_*                  */
    uint16_t vendor, device;
    uint8_t  class_code, subclass;
    uint8_t  d_state;                       /* 0-3 (D3hot), 0xFF: no PM capability */
    uint8_t  pm_flags;                      /* HWINFO_PM_*                        */
    uint8_t  link_flags;                    /* HWINFO_LINK_*                      */
    uint8_t  pcie_type;                     /* the capability's device/port type  */
    uint8_t  aspm_support, aspm_control;    /* HWINFO_ASPM_*                      */
    uint8_t  link_speed, link_width;        /* LNKSTS: generation 1.., lanes      */
    uint8_t  max_speed, max_width;          /* LNKCAP                             */
    char     driver[16];                    /* "nvme", "" none                    */
    char     why[32];                       /* SKIPPED: why                       */
};
_Static_assert(sizeof(struct hwinfo_devpower_fn) == 68, "struct hwinfo_devpower_fn is ABI");

/* hwinfo_device_power.flags */
#define HWINFO_DEVPOWER_DGPU_OFF    (1u << 0)   /* dGPU powered off (default)     */

struct hwinfo_device_power {
    struct hwinfo_header h;
    uint32_t count;
    uint32_t flags;
    struct hwinfo_devpower_fn fns[HWINFO_PCI_MAX];
};
_Static_assert(sizeof(struct hwinfo_device_power) == 24 + 68 * HWINFO_PCI_MAX,
               "struct hwinfo_device_power is ABI");

/* One processor's wake-ups by kind. There is no "call a function" IPI in
 * Kovalen: a processor is interrupted by another only to reschedule (or
 * to be paused, the same vector) and for TLB shootdowns. */
struct hwinfo_wakeup_cpu {
    uint32_t index;
    uint32_t reserved;
    uint64_t timer_interrupts;              /* its local APIC timer's             */
    uint64_t resched_ipis;                  /* reschedule (and pause) IPIs         */
    uint64_t tlb_ipis;                      /* TLB shootdown IPIs                  */
    uint64_t shootdowns;                    /* requests it served (several may come
                                               with one IPI)                       */
    uint64_t lazy_tlb_flushes;              /* whole flushes on waking (no IPI)    */
    uint64_t idle_sleeps;                   /* times it went to sleep idle         */
};
_Static_assert(sizeof(struct hwinfo_wakeup_cpu) == 56, "struct hwinfo_wakeup_cpu is ABI");

/* hwinfo_wakeup_thread.flags */
#define HWINFO_WAKE_KERNEL      (1u << 0)   /* a kernel thread (pid 0)            */
#define HWINFO_WAKE_COARSE      (1u << 1)   /* counts rounded down to 16 (not root) */

struct hwinfo_wakeup_thread {
    uint64_t tid;
    int64_t  pid;                           /* 0: a kernel thread                 */
    uint32_t uid;
    uint32_t flags;                         /* HWINFO_WAKE_*                      */
    uint64_t wakeups;                       /* made ready after a wait, since it
                                               started (every kind)               */
    uint64_t timer_wakeups;                 /* ... of them, because its time-out
                                               or sleep ran out                   */
    char     name[32];
};
_Static_assert(sizeof(struct hwinfo_wakeup_thread) == 72, "struct hwinfo_wakeup_thread is ABI");

#define HWINFO_WAKEUP_THREADS_MAX 256

struct hwinfo_wakeups {
    struct hwinfo_header h;
    uint32_t cpu_count;
    uint32_t thread_count;                  /* entries in threads[]                */
    uint32_t thread_total;                  /* threads there are (more: TRUNCATED) */
    uint32_t reserved;
    uint64_t hidden_wakeups;                /* other accounts' threads, summed     */
    uint64_t hidden_timer_wakeups;
    struct hwinfo_wakeup_cpu cpus[HWINFO_CPUS_MAX];
    struct hwinfo_wakeup_thread threads[HWINFO_WAKEUP_THREADS_MAX];
};
_Static_assert(sizeof(struct hwinfo_wakeups) ==
               48 + 56 * HWINFO_CPUS_MAX + 72 * HWINFO_WAKEUP_THREADS_MAX,
               "struct hwinfo_wakeups is ABI");

/* hwinfo_app_energy.flags (without HWINFO_APP_ENERGY_ON, `why` says why) */
#define HWINFO_APP_ENERGY_ON        (1u << 0)   /* the estimate runs              */

/*
 * The per-program ESTIMATE. Once a second (the kernel watchdog's round),
 * the package energy RAPL counted since the last round is shared out by
 * CPU time: each program gets energy x (its CPU time in the round) /
 * (all processors' busy time in the round); the kernel's own threads get
 * the busy time no program had. It is an estimate: the package's idle
 * power is charged to whoever ran, interrupts count for the program they
 * interrupted, the cores' clocks are not weighed, and the screen, Wi-Fi,
 * disks and the rest of the platform are not in it at all. It is the
 * basis of docs/AI.md FR-13's energy budgets (per resource group).
 */
struct hwinfo_app_energy_entry {
    int64_t  pid;
    uint32_t uid;
    uint32_t threads;
    uint64_t group_id;                      /* its resource group, 0 none          */
    char     name[32];
    char     group[32];                     /* the group's name                    */
    uint64_t cpu_ns;                        /* CPU time since it started           */
    uint64_t energy_uj;                     /* ESTIMATE since it started           */
    uint64_t wakeups;                       /* its threads', live and ended        */
    uint64_t timer_wakeups;
};
_Static_assert(sizeof(struct hwinfo_app_energy_entry) == 120, "hwinfo_app_energy_entry is ABI");

struct hwinfo_group_energy {
    uint64_t id;
    char     name[32];
    uint64_t energy_uj;                     /* ESTIMATE, members past and present  */
    uint64_t cpu_ns;
    uint32_t members;
    uint32_t reserved;
};
_Static_assert(sizeof(struct hwinfo_group_energy) == 64, "struct hwinfo_group_energy is ABI");

#define HWINFO_APPS_MAX     128
#define HWINFO_GROUPS_MAX   32

struct hwinfo_app_energy {
    struct hwinfo_header h;
    uint32_t flags;                         /* HWINFO_APP_ENERGY_*                 */
    uint32_t count;                         /* entries in apps[]                   */
    uint32_t total;                         /* programs listed and not (others' too) */
    uint32_t group_count;
    uint64_t rounds;                        /* estimate rounds so far              */
    uint64_t kernel_uj;                     /* the kernel's threads                */
    uint64_t unattributed_uj;               /* programs that ended mid-round       */
    uint64_t others_uj;                     /* other accounts' programs, summed    */
    uint64_t others_cpu_ns;
    uint64_t others_wakeups;
    char     why[64];                       /* no estimate: why                    */
    struct hwinfo_app_energy_entry apps[HWINFO_APPS_MAX];
    struct hwinfo_group_energy groups[HWINFO_GROUPS_MAX];
};
_Static_assert(sizeof(struct hwinfo_app_energy) ==
               144 + 120 * HWINFO_APPS_MAX + 64 * HWINFO_GROUPS_MAX,
               "struct hwinfo_app_energy is ABI");

/* ---------------------------------------------------------- boot stages -- */

/*
 * HWINFO_BOOT_STAGES: how this boot's kernel part went, stage by stage
 * (src/boot/boot_stage.h): for every stage and every CONTAINED WORKER
 * (the threads that start the disk controllers and the network adapters
 * side by side) its start and end, its deadline and its outcome. Times
 * are milliseconds since the kernel's first instruction - the same clock
 * as the "Boot stage:" log lines - and 0 when not known (`timed` is 0: the
 * counter's rate was never learnt; or the stage has not started/ended).
 *
 * A stage's outcome:
 *   NOT_RUN        not reached (yet)
 *   RUNNING        started, not ended (read during the boot)
 *   IN_TIME        ended within its deadline
 *   OVERRAN        ended, but after its deadline (the watchdog said so)
 *   ABANDONED      contained: a worker was still running at its deadline,
 *                  the boot went on without it, and it has not finished
 *   FINISHED_LATE  contained: every worker the boot left running finished
 *                  after all (what they started is there, late)
 *   RECOVERY       hung past deadline and grace: the hang answer acted
 *                  (the rescue console, or a stop with a report)
 * A worker's: RUNNING, IN_TIME, ABANDONED or FINISHED_LATE, as above.
 * HWINFO_BOOT_STAGE_FAILED adds that the stage reported a problem
 * (`problem` says which; only root reads it, else HWINFO_FLAG_MASKED).
 *
 * Anyone may ask: the stages' names and times say no more than the
 * boot's steps in HWINFO_SYSTEM. Version 1; grows only at the end.
 */
#define HWINFO_BOOT_STAGES_MAX        16
#define HWINFO_BOOT_WORKERS_MAX       16
#define HWINFO_BOOT_NAME              16
#define HWINFO_BOOT_PROBLEM           96

#define HWINFO_BOOT_OUTCOME_NOT_RUN       0u
#define HWINFO_BOOT_OUTCOME_RUNNING       1u
#define HWINFO_BOOT_OUTCOME_IN_TIME       2u
#define HWINFO_BOOT_OUTCOME_OVERRAN       3u
#define HWINFO_BOOT_OUTCOME_ABANDONED     4u
#define HWINFO_BOOT_OUTCOME_FINISHED_LATE 5u
#define HWINFO_BOOT_OUTCOME_RECOVERY      6u
#define HWINFO_BOOT_OUTCOMES              7u

/* hwinfo_boot_stage.class: what a failure of the stage means. */
#define HWINFO_BOOT_CLASS_FATAL           1u    /* a stop with a report     */
#define HWINFO_BOOT_CLASS_RECOVERABLE     2u    /* the rescue console       */
#define HWINFO_BOOT_CLASS_OPTIONAL        3u    /* logged, the boot goes on */

/* hwinfo_boot_stage.flags */
#define HWINFO_BOOT_STAGE_FAILED          (1u << 0)   /* it reported a problem   */
#define HWINFO_BOOT_STAGE_CONTAINED       (1u << 1)   /* its work runs in workers */
#define HWINFO_BOOT_STAGE_WATCHDOG        (1u << 2)   /* reported late while running */

struct hwinfo_boot_stage {
    char     name[HWINFO_BOOT_NAME];        /* "storage", "file systems"      */
    uint64_t start_ms, end_ms;              /* since the kernel started; 0    */
    uint32_t deadline_ms;
    uint32_t outcome;                       /* HWINFO_BOOT_OUTCOME_*          */
    uint32_t class;                         /* HWINFO_BOOT_CLASS_*            */
    uint32_t flags;                         /* HWINFO_BOOT_STAGE_*            */
    char     problem[HWINFO_BOOT_PROBLEM];  /* "" none (or masked)            */
};
_Static_assert(sizeof(struct hwinfo_boot_stage) == 144, "struct hwinfo_boot_stage is ABI");

struct hwinfo_boot_worker {
    char     name[HWINFO_BOOT_NAME];        /* "nvme", "net0 00:03.0"         */
    uint32_t stage;                         /* its index in stages[]          */
    uint32_t outcome;                       /* HWINFO_BOOT_OUTCOME_*          */
    uint32_t deadline_ms;                   /* from its start                 */
    uint32_t reserved;                      /* 0                              */
    uint64_t start_ms, end_ms;              /* end: its work returned; 0 not  */
};
_Static_assert(sizeof(struct hwinfo_boot_worker) == 48, "struct hwinfo_boot_worker is ABI");

struct hwinfo_boot_stages {
    struct hwinfo_header h;
    uint32_t stage_count;                   /* entries in stages[]            */
    uint32_t worker_count;                  /* entries in workers[]           */
    uint64_t total_ms;                      /* to the end of the last stage   */
    uint32_t timed;                         /* 1: the times above are known   */
    uint32_t reserved;                      /* 0                              */
    struct hwinfo_boot_stage  stages[HWINFO_BOOT_STAGES_MAX];
    struct hwinfo_boot_worker workers[HWINFO_BOOT_WORKERS_MAX];
};
_Static_assert(sizeof(struct hwinfo_boot_stages) ==
               40 + 144 * HWINFO_BOOT_STAGES_MAX + 48 * HWINFO_BOOT_WORKERS_MAX,
               "struct hwinfo_boot_stages is ABI");

/*
 * THE LOG AS RECORDS (HWINFO_LOG_ENTRIES, G8c; docs/AI.md 3.1). The same
 * history HWINFO_LOG gives as text (which stays as it was), as fields a
 * program reads without parsing screen lines - what an agent passes on
 * when it explains what went wrong. Root only (-EPERM), as HWINFO_LOG.
 *
 *   index      the first sequence wanted: entries[] holds up to
 *              HWINFO_LOG_ENTRIES_MAX messages with sequence >= index,
 *              oldest first (0: from the oldest still kept). To read on,
 *              ask again with the last entry's sequence + 1; count 0 means
 *              nothing newer yet.
 *   sequence   1, 2, 3 ... over the boot, one per message, also for one
 *              the history had no room for: a jump in the numbers is a
 *              message that was not kept (first_kept and boot_lost say
 *              how many), never a silent loss.
 *   source     the subsystem or program it is about ("Timer", "Wi-Fi",
 *              "files[12] uid 1000"), taken from the message's own
 *              "source: " start; a detail line has its message's. Empty
 *              when the message names none.
 *   text       the message without "source: "; HWINFO_LOG_ENTRY_CUT when
 *              it was longer than the history keeps.
 * The boot's messages are kept for good; later ones take turns in the
 * rest of the history (lib/klog.h).
 */
#define HWINFO_LOG_ENTRIES_MAX  64
#define HWINFO_LOG_SOURCE       32          /* with its '\0'                     */
#define HWINFO_LOG_TEXT         160         /* with its '\0'                     */

/* hwinfo_log_entry.level */
#define HWINFO_LOG_OK           0           /* [  OK  ] a step worked            */
#define HWINFO_LOG_INFO         1           /* [ INFO ] worth knowing            */
#define HWINFO_LOG_WARN         2           /* [ WARN ] missing or odd           */
#define HWINFO_LOG_FAIL         3           /* [FAILED] should work and does not */
#define HWINFO_LOG_DETAIL       4           /* more about the message before     */

/* hwinfo_log_entry.flags */
#define HWINFO_LOG_ENTRY_CUT    (1u << 0)   /* the text was cut to fit           */
#define HWINFO_LOG_ENTRY_BOOT   (1u << 1)   /* logged during the boot            */

struct hwinfo_log_entry {
    uint64_t sequence;
    uint64_t time_ms;                       /* uptime when it was logged          */
    uint8_t  level;                         /* HWINFO_LOG_*                       */
    uint8_t  flags;                         /* HWINFO_LOG_ENTRY_*                 */
    uint8_t  reserved[6];
    char     source[HWINFO_LOG_SOURCE];
    char     text[HWINFO_LOG_TEXT];
};
_Static_assert(sizeof(struct hwinfo_log_entry) == 216, "struct hwinfo_log_entry is ABI");

struct hwinfo_log_entries {
    struct hwinfo_header h;
    uint64_t first_kept;                    /* the oldest sequence still kept     */
    uint64_t next;                          /* the sequence the next message gets */
    uint64_t boot_lost;                     /* boot messages the history lost     */
    uint32_t count;                         /* entries[0..count)                  */
    uint32_t reserved;
    struct hwinfo_log_entry entries[HWINFO_LOG_ENTRIES_MAX];
};
_Static_assert(sizeof(struct hwinfo_log_entries) == 48 + 216 * HWINFO_LOG_ENTRIES_MAX,
               "struct hwinfo_log_entries is ABI");

/* ------------------------------------------------- the random generator -- */

/*
 * HWINFO_RANDOM: what the kernel's random generator (src/lib/random.h)
 * is built on, for anyone - Settings > Security's "Your own randomness",
 * the login screen's progress line, `random`. COUNTS ONLY: nothing here
 * says anything about the generator's key or pool.
 *
 *   flags            HWINFO_RANDOM_*: READY; the CPU's generator counted
 *                    (or not trusted: random.trust_cpu=off; or broken);
 *                    the saved seed used / trusted (counted); COARSE (below)
 *   credited_bits    not READY: the entropy gathered toward READY now (the
 *                    pool's credit - READY comes from one reseed of
 *                    ready_bits, 256, in it - with what input earned but
 *                    the generator has not folded in yet); READY: the
 *                    credit since the start
 *   cpu_bits, jitter_bits, input_bits, seed_bits
 *                    of those, from each origin (a source's credit is
 *                    counted as it is folded in)
 *   ready_ms         uptime when it became ready; 0: not yet
 *   folds            "fold in now"s a person asked for (SECURITY_RANDOM_FOLD)
 *   sources[]        per input source ("keyboard", "pointer"): its events
 *                    (every one mixed in), the credit it EARNED (eighths of
 *                    a bit: a quarter for an irregular event of a healthy
 *                    source, under its cap), how many earned nothing and
 *                    why (index = HWINFO_RANDOM_VERDICT_*), its health
 *                    (NIST SP 800-90B's continuous tests), its cap
 *   seed_state       the saved seed this start (HWINFO_RANDOM_SEED_*), and
 *                    the saves since (seed_saves, seed_saved_ms, the last
 *                    error in seed_error)
 *
 * WHO SEES IT EXACTLY: root, and the programs of the person logged in
 * (with nobody logged in: the login screen only, K976). For anyone else - a
 * program of another account, an agent - the answer is the one made at
 * most a second ago (HWINFO_RANDOM_COARSE): event counts read fast would
 * tell another account when the person types (a password's rhythm).
 * Version 1; grows only at the end.
 */
#define HWINFO_RANDOM_SOURCES_MAX   4
#define HWINFO_RANDOM_VERDICTS      8
#define HWINFO_RANDOM_READY_BITS    256

/* hwinfo_random.flags */
#define HWINFO_RANDOM_READY         (1u << 0)   /* keys can be made            */
#define HWINFO_RANDOM_CPU_COUNTED   (1u << 1)   /* the CPU's generator counts  */
#define HWINFO_RANDOM_CPU_UNTRUSTED (1u << 2)   /* random.trust_cpu=off        */
#define HWINFO_RANDOM_CPU_BROKEN    (1u << 3)   /* it repeated a value: unused */
#define HWINFO_RANDOM_SEED_USED     (1u << 4)   /* a saved seed was mixed in   */
#define HWINFO_RANDOM_SEED_TRUSTED  (1u << 5)   /* ... and counted             */
#define HWINFO_RANDOM_COARSE        (1u << 6)   /* as of up to a second ago    */
#define HWINFO_RANDOM_JITTER_UNTRUSTED (1u << 7) /* random.trust_jitter=off    */

/* hwinfo_random.cpu_source */
#define HWINFO_RANDOM_CPU_NONE      0u
#define HWINFO_RANDOM_CPU_RDSEED    1u
#define HWINFO_RANDOM_CPU_RDRAND    2u

/* hwinfo_random_source.health */
#define HWINFO_RANDOM_HEALTH_GOOD   0u
#define HWINFO_RANDOM_HEALTH_FAILED 1u          /* earns nothing until a clean
                                                 * window of 512 events passed */

/* hwinfo_random_source.verdicts[]: what each event came to. */
#define HWINFO_RANDOM_VERDICT_EARNED      0u
#define HWINFO_RANDOM_VERDICT_FIRST       1u    /* nothing to compare with     */
#define HWINFO_RANDOM_VERDICT_SAME        2u    /* the same as the last        */
#define HWINFO_RANDOM_VERDICT_STUCK       3u    /* its timing: stuck           */
#define HWINFO_RANDOM_VERDICT_REGULAR     4u    /* its timing: too regular     */
#define HWINFO_RANDOM_VERDICT_UNHEALTHY   5u    /* its source failed a test    */
#define HWINFO_RANDOM_VERDICT_CAPPED      6u    /* over the source's cap       */

/* hwinfo_random.seed_state: the saved seed at this start. */
#define HWINFO_RANDOM_SEED_NOT_YET        0u    /* no system volume (yet)      */
#define HWINFO_RANDOM_SEED_NONE           1u    /* none saved: a first start   */
#define HWINFO_RANDOM_SEED_COUNTED        2u    /* fresh: mixed in and counted */
#define HWINFO_RANDOM_SEED_NOT_CLEAN      3u    /* mixed in only: the last start
                                                 * ended without a save        */
#define HWINFO_RANDOM_SEED_OTHER_MACHINE  4u    /* mixed in only: written on
                                                 * another computer            */
#define HWINFO_RANDOM_SEED_SEEN_BEFORE    5u    /* mixed in only: read before  */
#define HWINFO_RANDOM_SEED_NOT_REPLACED   6u    /* mixed in only: it could not
                                                 * be replaced before use      */
#define HWINFO_RANDOM_SEED_DAMAGED        7u    /* refused, not used           */
#define HWINFO_RANDOM_SEED_UNREADABLE     8u    /* the disk would not read it  */
#define HWINFO_RANDOM_SEED_READ_ONLY      9u    /* the system volume takes no
                                                 * writes: no seed is kept     */
#define HWINFO_RANDOM_SEED_STATES         10u

struct hwinfo_random_source {
    char     name[16];                      /* "keyboard", "pointer"          */
    uint64_t events;                        /* since the start, all mixed in  */
    uint64_t earned_eighths;                /* credit earned, 1/8 bit         */
    uint64_t verdicts[HWINFO_RANDOM_VERDICTS];
    uint64_t health_failures;               /* repetition + proportion tests  */
    uint32_t health;                        /* HWINFO_RANDOM_HEALTH_*         */
    uint32_t cap_bits_per_s;                /* the most it earns a second     */
};
_Static_assert(sizeof(struct hwinfo_random_source) == 112, "struct hwinfo_random_source is ABI");

struct hwinfo_random {
    struct hwinfo_header h;
    uint32_t flags;                         /* HWINFO_RANDOM_*                */
    uint32_t cpu_source;                    /* HWINFO_RANDOM_CPU_*            */
    uint32_t credited_bits;                 /* toward READY (see above)       */
    uint32_t ready_bits;                    /* 256                            */
    uint64_t ready_ms;                      /* 0: not ready                   */
    uint64_t reseeds;
    uint32_t cpu_bits, jitter_bits;         /* credited from each origin      */
    uint32_t input_bits, seed_bits;
    uint64_t folds;                         /* asked for by a person          */
    uint64_t last_fold_ms;                  /* uptime; 0: none                */
    uint32_t seed_state;                    /* HWINFO_RANDOM_SEED_*           */
    uint32_t seed_saves;                    /* written since the start        */
    uint64_t seed_saved_ms;                 /* uptime of the last; 0: none    */
    int32_t  seed_error;                    /* the last save's error; 0       */
    uint32_t source_count;                  /* entries in sources[]           */
    struct hwinfo_random_source sources[HWINFO_RANDOM_SOURCES_MAX];
};
_Static_assert(sizeof(struct hwinfo_random) == 104 + 112 * HWINFO_RANDOM_SOURCES_MAX,
               "struct hwinfo_random is ABI");

/* HWINFO_BOOT_CHECK (boot/verified_boot.h's recheck). Only the copies the
 * kernel kept are hashed: the stick is not read again, so a file that
 * changed now means memory that was overwritten. */
#define HWINFO_BOOT_LIST_ABSENT   0u        /* no list of hashes was loaded  */
#define HWINFO_BOOT_LIST_EMPTY    1u
#define HWINFO_BOOT_LIST_DAMAGED  2u
#define HWINFO_BOOT_LIST_FOREIGN  3u        /* not the list this kernel was
                                             * built with                    */
#define HWINFO_BOOT_LIST_VALID    4u

#define HWINFO_BOOT_FILE_CHANGED   1u       /* listed, another hash          */
#define HWINFO_BOOT_FILE_UNLISTED  2u       /* not in the list               */
#define HWINFO_BOOT_FILE_NOT_LOADED 3u      /* listed, not loaded            */

#define HWINFO_BOOT_CHECK_FILES 16u         /* files named; the rest counted */

struct hwinfo_boot_check_file {
    char     path[64];
    uint32_t outcome;                       /* HWINFO_BOOT_FILE_*             */
    uint32_t critical;                      /* 1: a critical file             */
};
_Static_assert(sizeof(struct hwinfo_boot_check_file) == 72,
               "struct hwinfo_boot_check_file is ABI");

struct hwinfo_boot_check {
    struct hwinfo_header h;
    uint32_t list;                          /* HWINFO_BOOT_LIST_*             */
    uint32_t checked;                       /* files hashed again             */
    uint32_t changed;                       /* ... whose hash is not the list's */
    uint32_t unlisted;                      /* files the list doesn't name    */
    uint32_t not_loaded;                    /* listed files not here          */
    uint32_t critical_not_loaded;
    uint32_t reported;                      /* files that are not a match: the
                                             * first ..._FILES are in files[] */
    uint32_t fails_closed;                  /* 1: the policy fails closed     */
    char     policy_reason[160];            /* at boot: the first problem ""  */
    struct hwinfo_boot_check_file files[HWINFO_BOOT_CHECK_FILES];
};
_Static_assert(sizeof(struct hwinfo_boot_check) == 16 + 32 + 160 + 72 * HWINFO_BOOT_CHECK_FILES,
               "struct hwinfo_boot_check is ABI");

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct hwinfo_cpu_interrupts) == 24, "ABI");
_Static_assert(sizeof(struct hwinfo_pci_bar) == 24, "ABI");

#endif
