/*
 * boot_log.c - the boot's report: what each step found, logged for the
 * boot screen and the `log` command (the bootloader's handoff, the
 * screen, the CPU and its tables, memory, the programs, PCI, the
 * processors).
 *
 * Split out of kernel.c (G3), which keeps only the order of the steps;
 * the words describing what they found live here. Every function only
 * reads state and logs it - except boot_log_processors, which starts the
 * parked processors because what it reports is how that went.
 */
#include "boot/boot_log.h"
#include "kernel.h"
#include "lib/kprintf.h"
#include "boot/boot_info.h"
#include "drivers/screen.h"
#include "lib/klog.h"
#include "boot/boot_stage.h"
#include "arch/x86_64/cpu_info.h"
#include "lib/panic.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/mem_stats.h"
#include "proc/programs.h"
#include "drivers/iommu/iommu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/lapic.h"

uint64_t boot_log_free_mib(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages * PAGE_SIZE / (1024 * 1024);
}

void print_memory_map(void)
{
    const struct boot_info *boot = boot_info();

    kprintf("Physical memory map (from the bootloader):\n");
    kprintf("  %-18s %-18s %10s  %s\n", "Start", "End", "Size KiB", "Type");
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        kprintf("  %016lx   %016lx   %10lu  %s\n", r->base, r->base + r->length,
                r->length / 1024, boot_memory_type_name(r->type));
    }
    if (boot->memory_dropped > 0)
        kprintf("  WARNING: %lu memory map entries were ignored\n", boot->memory_dropped);

    struct pmm_stats p;
    pmm_get_stats(&p);
    if (p.lost_pages > 0)
        kprintf("  WARNING: %lu usable pages ignored (too many regions)\n", p.lost_pages);
    struct vmm_stats v;
    vmm_get_stats(&v);
    kprintf("  no-execute protection: %s\n", v.nx_supported ? "on" : "NOT SUPPORTED by this CPU");
    kprintf("  caching: %s; global pages: %s\n",
            v.pat_supported ? "own page attribute table (write-combining screen)"
                            : "CPU defaults (NO page attribute table)",
            v.global_pages ? "on" : "not supported");
    kprintf("  kernel area: %lu of %lu pages, %lu blocks (%lu device mappings)\n",
            v.kva_used_pages, v.kva_total_pages, v.kva_allocations, v.kva_device_mappings);
}

#define KIB(bytes) ((bytes) / 1024)
#define MIB(bytes) ((bytes) / (1024 * 1024))

/* The linker script marks where each part of the kernel image is. */
extern char __kernel_start[], __kernel_end[];
extern char __kernel_text_start[], __kernel_text_end[];
extern char __kernel_rodata_start[], __kernel_rodata_end[];
extern char __kernel_data_start[], __kernel_data_end[];

/*
 * The size of the part of the kernel image between two linker symbols.
 * Each symbol is its own object as far as C is concerned, so subtracting
 * the pointers (`end - start`) is formally undefined - C only allows that
 * within one array. Converting both to integers first is the correct way
 * to do address arithmetic on separate linker-defined addresses.
 */
static inline uint64_t span_bytes(const char *start, const char *end)
{
    return (uint64_t)((uintptr_t)end - (uintptr_t)start);
}

void boot_log_bootloader(void)
{
    const struct boot_info *boot = boot_info();
    klog_ok("Bootloader handoff: %s%s%s", boot->bootloader_name,
            boot->bootloader_version[0] ? " " : "", boot->bootloader_version);
    klog_detail("Started by %s firmware", boot_firmware_name(boot->firmware));
    klog_detail("Kernel loaded at physical address %p, running at %p",
                (void *)boot->kernel_physical_base, (void *)boot->kernel_virtual_base);
    klog_detail("Command line: %s", boot->cmdline[0] ? boot->cmdline : "(empty)");
    klog_detail("%lu memory map entries, %lu file(s) loaded with the kernel",
                (uint64_t)boot->memory_count, (uint64_t)boot->module_count);
    /* The limit every entry, file and runtime region was checked against
     * (K467): the processor's width, or 52 bits if CPUID didn't say. */
    uint32_t bits = cpu_info()->physical_address_bits;
    klog_detail("Physical address limit: %u bits (%s)",
                (unsigned)__builtin_ctzll(boot->physical_limit),
                bits >= 32 && bits <= 52 ? "the processor's own"
                                         : "x86-64's most: the processor did not say");
    if (boot->memory_dropped > 0)
        klog_warn("%lu memory map entries ignored (more than %d)", boot->memory_dropped,
                  BOOT_MAX_MEMORY_REGIONS);
    if (boot->memory_invalid > 0)
        klog_warn("%lu memory map entries with no length or past the processor's physical "
                  "addresses: dropped or cut short", boot->memory_invalid);
    if (boot->memory_overlaps > 0)
        klog_warn("%lu overlaps of different types in the memory map: the stricter type "
                  "kept the memory (%lu KiB not used for want of room)", boot->memory_overlaps,
                  boot->memory_overlap_lost / 1024);
    if (boot->tables_problem[0] != '\0')
        klog_warn("A firmware table was refused: %s", boot->tables_problem);
}

void boot_log_screen(void)
{
    const struct boot_info *boot = boot_info();
    klog_ok("Display: %lu x %lu pixels, 32-bit colour", boot->framebuffer_width,
            boot->framebuffer_height);
    klog_detail("Text console: %lu x %lu characters", screen_columns(), screen_rows());
    klog_detail("Framebuffer at physical address %p, %lu bytes per row",
                (void *)boot->framebuffer_physical, boot->framebuffer_pitch);
}

void boot_log_cpu(void)
{
    const struct cpu_info *cpu = cpu_info();
    klog_ok("CPU: %s", cpu->brand[0] ? cpu->brand : cpu->vendor);
    klog_detail("%s, family %u, model %u, stepping %u", cpu->vendor, cpu->family,
                cpu->model, cpu->stepping);
    char features[256];
    cpu_info_feature_names(features, sizeof features);
    klog_detail("Features: %s", features[0] ? features : "(none reported)");
    if (cpu->physical_address_bits > 0)
        klog_detail("Addresses: %u-bit physical, %u-bit virtual",
                    cpu->physical_address_bits, cpu->virtual_address_bits);
    /* No processor count here (K1076): CPUID leaf 1's "logical
     * processors" field is the APIC id space a package reserves (16 on the
     * Legion's 12 threads). The count comes once they start:
     * boot_log_processors. */
    const char *hypervisor = cpu_hypervisor_name();
    if (hypervisor != NULL)
        klog_detail("Running in a virtual machine: %s", hypervisor);
    else
        klog_detail("Running on real hardware (no hypervisor reported)");
}

void boot_log_cpu_tables(void)
{
    klog_ok("CPU tables loaded: GDT, TSS and IDT");
    klog_detail("GDT: kernel and user code/data segments, plus the TSS");
    klog_detail("TSS: emergency stacks for double faults, NMIs and machine checks");
    klog_detail("IDT: 32 CPU exception handlers and 16 hardware interrupt handlers");
}

/* What the memory map says, added up by kind. */
/*
 * The boot log's memory lines. The categories (reported, managed,
 * available, reserved, reclaimable) are defined in mm/mem_stats.h: the
 * firmware's map is NOT a measurement of installed RAM, so it is never
 * called that.
 */
void boot_log_physical_memory(void)
{
    struct mem_map_summary m;
    struct pmm_stats p;
    mem_map_summarize(&m);
    pmm_get_stats(&p);
    klog_ok("Physical memory: %lu MiB reported as RAM by the firmware; %lu MiB available",
            MIB(m.reported_ram), boot_log_free_mib());
    klog_detail("Managed by the page allocator: %lu MiB in %lu region(s); its bitmap "
                "uses %lu KiB", MIB(p.total_pages * PAGE_SIZE), p.region_count,
                KIB(p.bitmap_pages * PAGE_SIZE));
    klog_detail("Reclaimable: %lu KiB of bootloader data (given back after the boot), "
                "%lu KiB of ACPI tables (kept for power-off)",
                KIB(m.bootloader), KIB(m.acpi_tables));
    klog_detail("Reserved RAM: %lu KiB kernel and modules, %lu KiB firmware storage",
                KIB(m.kernel_and_modules), KIB(m.acpi_nvs));
    /* Plain "reserved" areas are mostly device address ranges, not RAM:
     * shown apart, never added to the RAM figures. */
    klog_detail("Not RAM: %lu reserved area(s) for firmware and devices, %lu MiB; "
                "screen memory %lu KiB", m.other_reserved_areas, MIB(m.other_reserved),
                KIB(m.framebuffer));
    if (m.bad > 0)
        klog_warn("%lu KiB of RAM is marked as broken and will not be used", KIB(m.bad));
    if (m.unknown > 0)
        klog_warn("%lu KiB of the memory map has a type we don't know; left alone",
                  KIB(m.unknown));
    if (p.lost_pages > 0)
        klog_warn("%lu usable pages ignored (too many memory regions)", p.lost_pages);
}

void boot_log_virtual_memory(void)
{
    struct vmm_stats v;
    vmm_get_stats(&v);
    klog_ok("Virtual memory: the kernel's own page tables are active");
    klog_detail("Kernel image: %lu KiB at %p (code %lu KiB, constants %lu KiB, data %lu KiB)",
                KIB(span_bytes(__kernel_start, __kernel_end)), (void *)__kernel_start,
                KIB(span_bytes(__kernel_text_start, __kernel_text_end)),
                KIB(span_bytes(__kernel_rodata_start, __kernel_rodata_end)),
                KIB(span_bytes(__kernel_data_start, __kernel_data_end)));
    klog_detail("All RAM is also mapped at %p (the direct map)", (void *)hhdm_offset);
    klog_detail("Code is never writable, data never executable (W^X)");
    if (v.nx_supported)
        klog_detail("No-execute protection: on");
    else
        klog_warn("This CPU has no no-execute (NX) support: data pages stay executable");
    if (!v.pat_supported)
        klog_warn("This CPU has no page attribute table: the screen is write-through, "
                  "not write-combining (slower drawing)");
    if (!v.global_pages)
        klog_detail("This CPU has no global pages: kernel TLB entries are refilled on "
                    "every process switch");
}

/* "greet, hello, inputtest, ..." - the programs the bootloader loaded. */
void boot_log_programs(void)
{
    size_t count = program_count();
    if (count == 0) {
        klog_warn("No programs were loaded with the kernel (limine.conf module_path)");
        return;
    }
    klog_ok("%lu program(s) loaded with the kernel, in /bin", (uint64_t)count);
    char names[256];
    size_t length = 0;
    names[0] = '\0';
    for (size_t i = 0; i < count; i++) {
        int n = (int)ksnprintf(names + length, sizeof names - length, "%s%s",
                               i > 0 ? ", " : "", program_name(i));
        if (n < 0 || length + (size_t)n >= sizeof names) {
            names[length] = '\0';
            break;                      /* out of room: the rest is in `programs` */
        }
        length += (size_t)n;
    }
    klog_detail("%s", names);
    /* The pictures (icons, wallpaper) for graphical programs. Not having
     * them is not a problem for the system, only for those programs. */
    size_t pictures = boot_file_count(BOOT_FOLDER_RESOURCES);
    if (pictures > 0)
        klog_ok("%lu picture(s) for graphical programs, in /res", (uint64_t)pictures);
    else
        klog_info("No pictures in /res: graphical programs will look plainer");
    size_t defaults = boot_file_count(BOOT_FOLDER_DEFAULTS);
    if (defaults > 0)
        klog_ok("%lu file(s) of default settings, in /res/defaults", (uint64_t)defaults);
    if (boot_info()->modules_dropped > 0)
        klog_warn("%lu boot file(s) ignored; the first: %s", boot_info()->modules_dropped,
                  boot_info()->modules_drop_reason);
}

/*
 * The PCI devices, one detail line each - except the many identical
 * "PCI bridge" entries (a VMware VM has dozens of them, one per virtual
 * PCI Express slot), which are only counted.
 */
void boot_log_pci(size_t count)
{
    klog_ok("PCI bus: %lu device(s)", (uint64_t)count);
    size_t bridges = 0;
    for (size_t i = 0; i < count; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d == NULL)
            continue;
        if (d->class_code == PCI_CLASS_BRIDGE && d->subclass == PCI_SUBCLASS_PCI_BRIDGE) {
            bridges++;
            continue;
        }
        klog_detail("%02x:%02x.%x %s %s [%04x:%04x]", d->bus, d->slot, d->function,
                    pci_vendor_name(d->vendor_id), pci_class_name(d),
                    d->vendor_id, d->device_id);
    }
    if (bridges > 0)
        klog_detail("... and %lu PCI-to-PCI bridge(s)", (uint64_t)bridges);
}


/* Start the parked processors and report how it went. */
void boot_log_processors(void)
{
    const char *problem = NULL;
    uint32_t online = smp_start_others(&problem);
    if (online > 1) {
        klog_ok("Multiprocessing: %u processors run threads", online);
        /* Counts per millisecond / 1000 = MHz, with one decimal. */
        unsigned long per_ms = lapic_timer_counts_per_ms();
        klog_detail("Local APIC timers count at %lu.%lu MHz (%s mode); "
                    "device interrupts go to processor 0",
                    per_ms / 1000, per_ms % 1000 / 100,
                    lapic_x2apic_mode() ? "x2APIC" : "xAPIC");
    } else {
        klog_info("Multiprocessing: 1 processor runs threads");
    }
    {
        /* The count of the processors that started and run threads, each
         * placed by its own CPUID (leaf 0x1F / 0x0B; K1076). */
        struct smp_topology_counts counts;
        smp_topology_count(&counts);
        klog_detail("Logical processors: %u running", counts.threads);
        char layout[128];
        smp_topology_text(layout, sizeof layout);
        klog_detail("Processor layout: %s", layout);
    }
    if (problem != NULL)
        boot_stage_fail("%s; %u processor(s) run threads", problem, online); /* optional */
}

/* Progress bar steps: how far the boot is, and what it is doing. */