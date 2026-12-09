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
 *                                                           vector: MSI, MSI-X, legacy)
 *   HWINFO_SYSTEM       struct hwinfo_system       0        kernel name, clock, TSC sync,
 *                                                           IOMMU, framebuffer, firmware;
 *                                                           version 2: Secure Boot and the
 *                                                           boot files' hash check;
 *                                                           version 3: the boot options;
 *                                                           version 4: the boot's steps
 *                                                           and their times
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
 *   HWINFO_INTERRUPTS  2  sources[] appended (HWINFO_INTERRUPTS_V1_SIZE
 *                         bytes or more but less than the whole: 1)
 *   HWINFO_SYSTEM      4  version 2: Secure Boot and the boot files' hash
 *                         check appended (HWINFO_SYSTEM_V1_SIZE bytes or
 *                         more: 2 needs HWINFO_SYSTEM_V2_SIZE); version 3:
 *                         the boot options (HWINFO_SYSTEM_V3_SIZE);
 *                         version 4: the boot steps' times (the whole
 *                         structure)
 *   HWINFO_ACPI        2  the AML interpreter's state and counts appended
 *                         (HWINFO_ACPI_V1_SIZE bytes or more but less than
 *                         the whole: 1)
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
 * itself, on its next timer tick after a request; one that does not
 * answer within a few ticks keeps its previous values, marked stale.
 * NVMe health is two read-only admin commands (Get Log Page 0x02 SMART
 * and 0x01 Error Information), at most once a second per disk.
 *
 * WHO MAY: anyone reads sensors and names. Serial numbers and UUIDs
 * (SMBIOS system/board/chassis/memory, NVMe) only root: for anyone else
 * they are empty and header.flags has HWINFO_FLAG_MASKED. The kernel log
 * (HWINFO_LOG) only root: it tells a lot about the machine.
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
#define HWINFO_OP_COUNT     11u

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
    uint64_t reserved[4];
    struct hwinfo_core cores[HWINFO_CPUS_MAX];
};
_Static_assert(sizeof(struct hwinfo_cpu) == 7576, "struct hwinfo_cpu is ABI");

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
    uint64_t timer_ticks;                   /* its local APIC timer           */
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
};
#define HWINFO_INTERRUPTS_V1_SIZE (16u + 128u + 8u + 8u + 24u * HWINFO_CPUS_MAX)
_Static_assert(__builtin_offsetof(struct hwinfo_interrupts, source_count) ==
               HWINFO_INTERRUPTS_V1_SIZE, "struct hwinfo_interrupts version 1 is ABI");
_Static_assert(sizeof(struct hwinfo_interrupts) ==
               HWINFO_INTERRUPTS_V1_SIZE + 8 + 48 * HWINFO_IRQ_SOURCES_MAX,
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
_Static_assert(sizeof(struct hwinfo_system) == HWINFO_SYSTEM_V3_SIZE + 8 * HWINFO_BOOT_STEPS,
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

#endif
