/*
 * kernel.c - START READING HERE.
 *
 * WHAT HAPPENS WHEN YOU BOOT:
 *   1. The VM's firmware (BIOS or UEFI) starts and finds the Limine
 *      bootloader on the CD/ISO.
 *   2. Limine reads limine.conf, loads our kernel.elf into memory, switches
 *      the CPU into 64-bit mode, turns on paging (virtual memory), sets up
 *      a graphics mode, and answers our "requests" (see boot/boot_info.c).
 *   3. Limine jumps to kmain() - our code is now in full control of the
 *      computer. There is no Windows, no Linux, no C library: only us.
 *
 * kmain() starts each part of the kernel, in an order where every part only
 * depends on parts that are already running. Startup has two phases:
 *
 * PHASE 1 - kmain(), still on the bootloader's stack and page tables:
 *   serial port      -> so we can report problems from the very start
 *   boot info        -> copy what Limine told us, before we free its memory
 *   screen           -> so kprintf works; then the boot screen
 *                       (boot/boot_screen.c) and the CPU identification
 *   GDT + TSS, IDT   -> so CPU exceptions produce a report, not a reset
 *   physical memory  -> so we can get RAM
 *   virtual memory   -> our own page tables; switch to them
 *   our own stack    -> then jump to phase 2
 *
 * PHASE 2 - kmain_phase2(), entirely on our own memory:
 *   reclaim the bootloader's memory, kernel heap, scheduler (from here on
 *   we are thread "main"), PIC, timer, real-time clock, user mode,
 *   interrupts on, keyboard and mouse, ACPI, PCI, disks, files, then the
 *   session: the desktop or the shell (or, in test mode, the kernel tests)
 *
 * THE BOOT LOG
 * Every step reports what it found through klog (lib/klog.h): a line with
 * a status tag - [  OK  ], [ INFO ], [ WARN ] or [FAILED] - and indented
 * detail lines under it. The boot screen shows them as they come, with a
 * progress bar (the STEP lines below); the `log` command shows them again
 * later. Nothing here stops the boot unless the kernel truly cannot run:
 * missing devices are reported and skipped.
 *
 * Add "nopause" to the command line in limine.conf to skip the short
 * pause at the end of the boot screen.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kernel.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/serial.h"
#include "drivers/driver_list.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "drivers/usb/xhci.h"
#include "drivers/nvme.h"
#include "drivers/sensors/watchdog.h"
#include "drivers/net/netdev.h"      /* [net] */
#include "net/net.h"                  /* [net] */
#include "drivers/audio/audio.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/ps2.h"
#include "drivers/vmmouse.h"
#include "input/input.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "boot/boot_screen.h"
#include "boot/boot_timing.h"
#include "boot/boot_stage.h"
#include "arch/x86_64/cpu_info.h"
#include "input/keymap.h"
#include "fs/logkeep.h"
#include "fs/vfs.h"
#include "lib/panic.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "session/session.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "abi/process.h"
#include "proc/process.h"
#include "security/security.h"
#include "lib/elf_symbols.h"
#include "mm/mem_stats.h"
#include "arch/x86_64/stack_switch.h"
#include "sched/thread.h"
#include "drivers/rtc.h"
#include "arch/x86_64/user_mode.h"
#include "lib/stack_protector.h"
#include "proc/programs.h"
#include "proc/syscall_display.h"
#include "drivers/pci.h"
#include "drivers/iommu/iommu.h"
#include "drivers/ahci.h"
#include "drivers/acpi.h"
#include "drivers/acpi/aml.h"
#include "block/block.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "fs/diskservice.h"
#include "session/homes.h"
#include "session/secure.h"
#include "proc/accounts.h"
#include "fs/diskman.h"
#include "proc/signal.h"
#include "test/ktest.h"
#include "test/kbench.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/cpu_power.h"

/* Size of the kernel's main stack (allocated in phase 1). */
#define BOOT_STACK_PAGES 16             /* 64 KiB */

/* That stack, handed to the scheduler in phase 2. */
static uint8_t *boot_stack;

/*
 * Something essential is missing before the screen works: report it on the
 * serial port and stop. (panic() needs the console, which isn't ready.)
 */
__attribute__((noreturn)) static void early_fatal(const char *message)
{
    serial_write("\n[early boot] FATAL: ");
    serial_write(message);
    serial_write("\n");
    cpu_halt_forever();
}

/* Hand RAM to the physical memory manager: usable memory right away, the
 * bootloader's memory marked "reclaim later" (we're still using it). */
static void pmm_setup(void)
{
    const struct boot_info *boot = boot_info();
    /* static: 512 regions are 12 KiB, too much for the boot stack. */
    static struct pmm_region regions[BOOT_MAX_MEMORY_REGIONS];
    size_t count = 0;

    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        if (r->type == BOOT_MEMORY_USABLE || r->type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE) {
            regions[count].base = r->base;
            regions[count].length = r->length;
            regions[count].reclaim_later = r->type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE;
            count++;
        }
    }
    pmm_init(regions, count);
}

static uint64_t free_mib(void)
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

/* --------------------------------------------------------------------------
 * The boot log: what each step found, for the boot screen (and `log`).
 * -------------------------------------------------------------------------- */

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

static void log_bootloader(void)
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
    if (boot->memory_dropped > 0)
        klog_warn("%lu memory map entries ignored (more than %d)", boot->memory_dropped,
                  BOOT_MAX_MEMORY_REGIONS);
    if (boot->memory_invalid > 0)
        klog_warn("%lu memory map entries with no length or past the physical address space: "
                  "dropped or cut short", boot->memory_invalid);
}

static void log_screen(void)
{
    const struct boot_info *boot = boot_info();
    klog_ok("Display: %lu x %lu pixels, 32-bit colour", boot->framebuffer_width,
            boot->framebuffer_height);
    klog_detail("Text console: %lu x %lu characters", screen_columns(), screen_rows());
    klog_detail("Framebuffer at physical address %p, %lu bytes per row",
                (void *)boot->framebuffer_physical, boot->framebuffer_pitch);
}

static void log_cpu(void)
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
    klog_detail("Logical processors: %u", cpu->logical_processors);
    const char *hypervisor = cpu_hypervisor_name();
    if (hypervisor != NULL)
        klog_detail("Running in a virtual machine: %s", hypervisor);
    else
        klog_detail("Running on real hardware (no hypervisor reported)");
}

static void log_cpu_tables(void)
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
static void log_physical_memory(void)
{
    struct mem_map_summary m;
    struct pmm_stats p;
    mem_map_summarize(&m);
    pmm_get_stats(&p);
    klog_ok("Physical memory: %lu MiB reported as RAM by the firmware; %lu MiB available",
            MIB(m.reported_ram), free_mib());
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

static void log_virtual_memory(void)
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
static void log_programs(void)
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
static void log_pci(size_t count)
{
    klog_ok("PCI bus: %lu device(s)", (uint64_t)count);
    size_t bridges = 0;
    for (size_t i = 0; i < count; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d == NULL)
            continue;
        if (d->class_code == 0x06 && d->subclass == 0x04) {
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

static size_t count_mounts(void)
{
    size_t n = 0;
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    while (vfs_mount_at_index(n, path, &fs))
        n++;
    return n;
}

/* --------------------------------------------------------------------------
 * Phase 2: everything here runs on our own stack and page tables.
 * -------------------------------------------------------------------------- */
/*
 * The input devices: the PS/2 controller, then the mouse and the keyboard
 * on it (each set up while the other's port is quiet), then interrupts on.
 * Missing devices are reported but never stop the boot.
 */
static void input_devices_init(void)
{
    input_init();
    if (!ps2_init()) {
        klog_info("No PS/2 controller: the keyboard and mouse can only be USB");
        return;
    }
    klog_ok("PS/2 controller: %s%s%s", ps2_port_exists(PS2_KEYBOARD) ? "keyboard port" : "",
            ps2_port_exists(PS2_KEYBOARD) && ps2_port_exists(PS2_MOUSE) ? " and " : "",
            ps2_port_exists(PS2_MOUSE) ? "mouse port" : "");
    bool have_mouse = mouse_init();
    bool have_keyboard = keyboard_init();
    ps2_start();

    if (have_keyboard)
        driver_attach(DRIVER_PS2_KEYBOARD, "PS/2 port 1");
    else if (ps2_port_exists(PS2_KEYBOARD))
        driver_fail(DRIVER_PS2_KEYBOARD, "PS/2 port 1", "no keyboard answered");
    if (have_mouse)
        driver_attach(DRIVER_PS2_MOUSE, "PS/2 port 2");
    else if (ps2_port_exists(PS2_MOUSE))
        driver_fail(DRIVER_PS2_MOUSE, "PS/2 port 2", "no mouse answered");
    if (have_mouse && vmmouse_active())
        driver_attach(DRIVER_VMMOUSE, "VMware backdoor");

    if (have_keyboard) {
        const struct keymap *map = input_layout();
        klog_ok("Keyboard: layout %s (%s)", keymap_name(map), keymap_description(map));
        klog_detail("%lu layouts built in; change it with the `keymap` command",
                    (uint64_t)keymap_count());
    } else {
        klog_warn("No keyboard found");
    }
    if (have_mouse) {
        int id = mouse_device_id();
        klog_ok("Mouse: PS/2, %s", id == MOUSE_ID_5BUTTONS ? "wheel and 5 buttons"
                                   : id == MOUSE_ID_WHEEL ? "wheel and 3 buttons" : "3 buttons");
        if (vmmouse_active())
            klog_detail("VMware absolute pointer: the mouse moves in and out of the "
                        "window freely, no capture needed");
    }
}

struct back_buffer_request {
    void  *memory;
    size_t size;
    bool   attached;
};

static void attach_back_buffer_locked(void *context)
{
    struct back_buffer_request *r = context;
    r->attached = screen_attach_back_buffer(r->memory, r->size);
}

static void attach_scrollback_locked(void *context)
{
    struct back_buffer_request *r = context;
    r->attached = screen_attach_scrollback(r->memory, r->size);
}

/* The text of lines that scroll off the screen, for Shift+Page Up
 * (drivers/screen.c). Without it the console just has no scrollback. */
static void attach_scrollback(void)
{
    size_t size = screen_scrollback_size();
    if (size == 0)
        return;
    struct back_buffer_request r = { NULL, size, false };
    size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    r.memory = vmm_alloc(pages, VMM_WRITE);
    if (r.memory != NULL)
        console_draw(attach_scrollback_locked, &r);
    if (r.attached) {
        klog_ok("Console scrollback: %lu KiB of RAM for the last lines that scrolled away "
                "(Shift+Page Up)", (uint64_t)KIB(size));
    } else {
        if (r.memory != NULL)
            vmm_free(r.memory, pages);
        klog_warn("No memory for the console's scrollback: Shift+Page Up does nothing");
    }
}

static void attach_back_buffer(void)
{
    size_t size = screen_back_buffer_size();
    if (size == 0)
        return;                         /* no screen */
    struct back_buffer_request r = { NULL, size, false };
    size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    r.memory = vmm_alloc(pages, VMM_WRITE);
    if (r.memory != NULL)
        console_draw(attach_back_buffer_locked, &r);
    if (r.attached) {
        klog_ok("Screen back buffer: %lu KiB of RAM for fast scrolling", (uint64_t)KIB(size));
    } else {
        if (r.memory != NULL)
            vmm_free(r.memory, pages);
        klog_warn("No memory for the screen's back buffer: scrolling will be slower");
        return;                         /* (scrollback needs it) */
    }
    attach_scrollback();
}

/* Start the parked processors and report how it went. */
static void log_processors(void)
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
        char layout[128];
        smp_topology_text(layout, sizeof layout);
        klog_detail("Processor layout: %s", layout);
    }
    if (problem != NULL)
        boot_stage_fail("%s; %u processor(s) run threads", problem, online); /* optional */
}

/* Progress bar steps: how far the boot is, and what it is doing. */
#define STEP(percent, task) boot_screen_progress((percent), (task))

static void start_process_one(void);

__attribute__((noreturn)) static void kmain_phase2(void)
{
    klog_ok("Kernel stack: %d KiB, with a guard page below it",
            BOOT_STACK_PAGES * (int)PAGE_SIZE / 1024);

    boot_stage_begin(BOOT_STAGE_BOOT_FILES);
    /* Function names for crash reports come from kernel.elf's symbol
     * table, which the bootloader handed us (lib/elf_symbols.h). Keep a
     * copy NOW: the next step gives the bootloader's memory away. */
    size_t symbols = elf_symbols_keep_kernel();
    if (symbols > 0)
        klog_ok("Kernel symbols: %lu functions, so crash reports show names", symbols);
    else
        klog_warn("Kernel symbols: not available; crash reports show bare addresses");

    /* Every boot file once more against the list of hashes it came with
     * (boot/verified_boot.h): a file that does not match is left out.
     * Now, while the kernel's own file is still in the bootloader's
     * memory, and before anything uses a module. */
    STEP(21, "Checking the boot files' hashes");
    verified_boot_check_files();

    /* The other processors wait in a loop the bootloader left them in -
     * in the bootloader's memory, which is about to be given back. Move
     * them into the kernel first (they wait there until the scheduler
     * runs; see smp.h). */
    boot_stage_begin(BOOT_STAGE_HANDOVER);
    STEP(22, "Taking over the other processors");
    uint32_t processors = 1;
    bool all_parked = smp_park_others(&processors);
    smp_identify_topology(this_cpu());  /* the others did on their way in */
    if (processors > 1)
        klog_ok("Processors: %u found, %u waiting to start", processors, cpu_count() - 1);
    if (!all_parked)
        klog_warn("A processor did not answer; the bootloader's memory is kept "
                  "(it may still be running code there)");

    /* Nothing uses the bootloader's memory any more: the boot info was
     * copied, the page tables and stack are ours. Give it back. */
    STEP(24, "Reclaiming the bootloader's memory");
    if (all_parked) {
        uint64_t reclaimed = pmm_reclaim();
        klog_ok("Bootloader memory given back: %lu KiB; %lu MiB free now",
                reclaimed * PAGE_SIZE / 1024, free_mib());
    }

    /* A copy of the screen in RAM, so scrolling never reads the (slow,
     * uncached) video memory. Without it everything still works. */
    STEP(26, "Setting up the screen's back buffer");
    attach_back_buffer();

    STEP(28, "Starting the kernel heap");
    kheap_init();
    klog_ok("Kernel heap (kmalloc) ready");
    klog_detail("Small objects share pages (slabs); big ones get whole pages");

    /* From here on, this code is thread 1 ("main"); later it becomes the
     * session. Nothing switches threads until the timer starts ticking. */
    boot_stage_begin(BOOT_STAGE_SCHEDULER);
    STEP(32, "Starting the scheduler");
    sched_init(boot_stack, BOOT_STACK_PAGES);
    klog_ok("Scheduler: threads take turns every %d ms", SCHED_SLICE_MS);
    klog_detail("This code is now thread 1, \"main\"; it becomes the session");

    /* Interrupt controller, then the devices that use interrupts. */
    STEP(36, "Starting the interrupt controller and the timer");
    pic_init();
    klog_ok("Interrupt controller (8259 PIC): IRQ 0-15 on vectors 32-47");
    timer_init();
    klog_ok("Timer: %d ticks per second", TIMER_HZ);
    klog_detail("Ticks from the %s", timer_description());
    boot_stage_clock_ready();           /* the stages so far get their times */

    STEP(40, "Reading the real-time clock");
    rtc_init();

    /* User mode: the FPU, the SYSCALL instruction, and the CPU's own
     * protections against the kernel touching user memory by accident. */
    STEP(44, "Preparing user mode");
    user_mode_init();
    klog_ok("User mode: system calls ready");
    {
        /* The programs' FPU/vector registers (arch/x86_64/fpu.c). */
        char fpu[160];
        fpu_describe(fpu, sizeof fpu);
        klog_detail("CPU: %s; %lu bytes per program thread", fpu,
                    (unsigned long)fpu_state_cost());
    }
    klog_detail("SMEP (kernel never runs user code): %s",
                cpu_has_smep() ? "on" : "not supported by this CPU");
    klog_detail("SMAP (kernel never reads user memory by accident): %s",
                cpu_has_smap() ? "on" : "not supported by this CPU");
    klog_detail("UMIP (programs can't see where the kernel's tables are): %s",
                cpu_has_umip() ? "on" : "not supported by this CPU");
    log_programs();

    /* Was the boot loader's signature checked? Asked from the firmware
     * now: interrupts still off, no program and no other processor
     * running yet (boot/efi_vars.c). Read only. */
    STEP(46, "Asking the firmware about Secure Boot");
    verified_boot_read_secure_boot();
    verified_boot_log();

    /* Everything is ready: let interrupts in! From now on the timer
     * ticks, and the scheduler can switch threads. */
    STEP(50, "Enabling interrupts");
    interrupts_enable();
    klog_ok("Interrupts enabled: multitasking is on");

    /* The watchdog: throttling, machine checks, lockups, hung threads,
     * interrupt storms, NVMe warnings - logged, never acted on. As soon
     * as the scheduler and the timer can carry it, so that a driver that
     * hangs while it starts, or a boot stage past its deadline, is
     * reported too (boot/boot_stage.h). */
    watchdog_start();

    /* The other processors: each gets its own local timer and idle
     * thread, and from then on takes threads from the run queue. */
    boot_stage_begin(BOOT_STAGE_PROCESSORS);
    STEP(52, "Starting the other processors");
    log_processors();
    /* Idle states (CPUID's; the firmware's _CST comes with the AML
     * interpreter) and Speed Shift with the Balanced profile on every
     * processor (arch/x86_64/cpu_idle.h, cpu_power.h). Boot options
     * idle=halt and nohwp turn them off. */
    cpu_idle_init();
    cpu_power_init();

    /* Keyboard and mouse. Their setup waits for the devices' answers
     * (with time limits), so it needs the timer ticking. */
    boot_stage_begin(BOOT_STAGE_CORE_DRIVERS);
    STEP(55, "Detecting the keyboard and mouse");
    input_devices_init();

    /* The screen for graphical programs (needs the scheduler and input). */
    STEP(60, "Preparing the display for graphical programs");
    display_init();

    /* The firmware's power-management tables (for shutting down). */
    STEP(65, "Reading the ACPI tables");
    acpi_init();

    /* Storage: find the devices, then the disks on them. */
    STEP(70, "Scanning the PCI bus");
    log_pci(pci_init());

    /* The IOMMU (VT-d), before any driver gives a device DMA memory:
     * from here on each driver's device reaches only what it is given. */
    STEP(72, "Setting up DMA isolation");
    iommu_init();

    /* The firmware's AML (ACPICA): the EC, the battery, the lid, events.
     * After the tables and PCI (AML reaches PCI configuration space);
     * before the drivers, as on other systems. acpi=noaml: not at all. */
    STEP(73, "Starting ACPI's AML interpreter");
    acpi_aml_init();

    /* USB keyboards and mice: a thread per controller sets it up and
     * serves it, so the boot doesn't wait for the devices. */
    boot_stage_begin(BOOT_STAGE_DEVICES);
    STEP(74, "Starting the USB controllers");
    if (xhci_init() == 0)
        klog_info("No USB 3 (xHCI) controller: USB keyboards and mice won't work");

    /* Sound (drivers/audio/): its own thread finds the HD Audio
     * controller and codec, so the boot doesn't wait for them either. */
    STEP(76, "Starting the sound card");
    audio_init();

    boot_stage_begin(BOOT_STAGE_STORAGE);
    STEP(78, "Starting the disk controllers");
    block_init();
    size_t sata = ahci_init();
    size_t nvme = nvme_init();
    if (sata == 0 && nvme == 0)
        klog_info("No SATA (AHCI) or NVMe disk: only the RAM file systems are available");

    /* [net] Network adapters, and the stack that asks for an address
     * (DHCP) in the background: the boot doesn't wait for the network. */
    boot_stage_begin(BOOT_STAGE_NETWORK);
    STEP(84, "Starting the network adapters");
    net_init();
    netdev_init();

    /* Files: /, /bin and /tmp, then the FAT32 volumes on the disks. */
    boot_stage_begin(BOOT_STAGE_FILE_SYSTEMS);
    STEP(88, "Setting up the file system");
    accounts_init();                    /* root, until the disk has more */
    signal_init();                      /* polite stops that turn into kills */
    vfs_init();
    /* From now on the disk flusher also syncs the filesystems (FAT keeps
     * state of its own in memory; see block_set_sync_hook). */
    block_set_sync_hook(vfs_sync_all);
    block_set_change_hook(disk_service_changed);
    klog_ok("File system: / and /tmp in RAM, programs in /bin");
    STEP(94, "Mounting the disks");
    size_t mounts_before = count_mounts();
    /* Only the system disk now: the rest is the disk service's, or -
     * without one (tests, the rescue console) - mounted below. */
    storage_mount_system_disk();
    if (count_mounts() == mounts_before)
        klog_info("No FAT32 volume found on the disks (see `disks`, `format`)");
    homes_init();                       /* /home and the accounts: disk or RAM */
    diskman_init();                     /* the Disks app's describer and worker */

    /* Every driver has had its chance to claim its device: the devices
     * nobody claimed lose their access to memory. */
    boot_stage_begin(BOOT_STAGE_SECURITY);
    STEP(98, "Locking down DMA");
    iommu_lockdown();
    boot_stage_begin(BOOT_STAGES);              /* the kernel's part is done */

    rtc_align_start();                          /* K104 */

    /* The timer's uptime starts when the timer does; the stages count
     * from the kernel's first instruction, which is the honest total. */
    uint64_t since_start = boot_stage_total_ms();
    if (since_start > 0)
        klog_ok("Boot complete in %lu ms (%lu ms from the kernel's first instruction)",
                timer_uptime_ms(), since_start);
    else
        klog_ok("Boot complete in %lu ms", timer_uptime_ms());
    boot_step_reached(BOOT_STEP_KERNEL_READY);

    /* The summary stays on the console for the shell. */
    struct klog_counts counts;
    klog_get_counts(&counts);
    bool selftest = boot_cmdline_has("selftest");
    if (selftest && boot_policy_built() == BOOT_POLICY_RELEASE) {
        /* The tests run programs as root and make a test account with a
         * known password: never on a release kernel. */
        klog_warn("Tests: 'selftest' ignored - a release build does not run the kernel tests");
        selftest = false;
    }
    boot_screen_choose_pause();         /* root's setting is readable now */
    boot_screen_finish(!selftest);

    screen_set_color(COLOR_WHITE);
    kprintf("Kovalen %s is ready: ", KOVALEN_VERSION);
    screen_set_color(COLOR_GRAY);
    kprintf("\x1b[92m%lu OK\x1b[0m", counts.ok);
    if (counts.warn > 0)
        kprintf(", \x1b[93m%lu warning(s)\x1b[0m", counts.warn);
    if (counts.fail > 0)
        kprintf(", \x1b[91m%lu failure(s)\x1b[0m", counts.fail);
    if (counts.warn + counts.fail == 0)
        kprintf(", no problems");
    kprintf(".\nType 'log' to see the boot messages again");
    if (counts.warn + counts.fail > 0)
        kprintf(", 'log problems' for just the problems");
    kprintf(".\n");

    /* Test mode: run every kernel test, then stop. */
    if (selftest) {
        /* The tests run in root's session: /config is root's settings. */
        char home[FILE_PATH_MAX];
        if (homes_session_begin("root", UID_ROOT, home) < 0)
            klog_warn("Tests: no session for root");
        /* ...and know one more account: "ktuser", uid 1000 (CRED_USER).
         * Test mode: quick password hashes, no delays after a wrong one. */
        accounts_test_mode(true);
        /* The accounts are accountk's (docs/SERVICES.md section 13): it
         * runs for the whole test run, started by the kernel. */
        int started = accounts_service_start(false, 5000);
        if (started < 0)
            klog_fail("Tests: the account service did not start (%s)", error_name(started));
        uint32_t uid = 0;
        struct account_entry who;
        if (account_by_name("ktuser", &who))
            uid = who.uid;
        else if (account_create("ktuser", "ktuser", &uid) == 0)
            homes_create("ktuser", uid);
        if (uid != UID_USER)
            klog_warn("Tests: ktuser is uid %u, not %u", uid, UID_USER);
        storage_automount();            /* no disk service: every volume */
        /* "kbench": the benchmarks instead of the tests (src/test/kbench.h,
         * `make bench`). Same set-up, so they measure the same kernel. */
        if (boot_cmdline_has("kbench"))
            kbench_run_all();
        else
            ktest_run_all();
        kprintf("Test run finished. You can turn off the machine.\n");
        cpu_halt_forever();
    }

    /* Normal mode: process 1 (initk) starts the services - securityk,
     * then sessionk, which brings up the login screen or the console
     * (docs/SERVICES.md). This thread becomes the console thread. */
    logkeep_start();                    /* the log on the system disk too */
    security_service_init();
    session_secure_start();             /* Ctrl+Alt+Del and the lock */
    start_process_one();
    session_console_thread();
}

/*
 * Process 1: /bin/initk as root, in a group of its own (docs/SERVICES.md
 * section 2). If it can't start - or the boot menu said initk=off, or
 * the release boot policy was not met - the rescue console takes over: the computer is still usable at the
 * console, without services.
 */
#define INIT_PROGRAM "initk"

/* Without process 1 there is no disk service: the kernel mounts every
 * volume itself, as it always did (docs/SERVICES.md section 15). */
static void rescue_without_services(const char *reason)
{
    storage_automount();
    session_rescue(reason);
}

static void start_process_one(void)
{
    char reason[INIT_RESCUE_REASON_MAX];
    /* The release boot policy failed closed (boot/boot_policy.h): a
     * critical boot file is changed or missing, or the list of hashes is.
     * Nothing from the stick is trusted enough to run as a service. */
    const char *policy = verified_boot_rescue_reason();
    if (policy != NULL) {
        klog_fail("Init: not started - the release boot policy was not met");
        ksnprintf(reason, sizeof reason, "release boot policy: %s", policy);
        rescue_without_services(reason);
        return;
    }
    /* A recoverable boot stage failed (boot/boot_stage.h): the kernel
     * runs, but not well enough to hand the machine to the services. */
    const char *stage = boot_stage_rescue_reason();
    if (stage != NULL) {
        klog_fail("Init: not started - a boot stage failed");
        rescue_without_services(stage);
        return;
    }
    /* The boot menu's rescue entry: no services, the console for repairs
     * (root's password still asked: it weakens nothing). */
    if (boot_cmdline_has("rescue")) {
        klog_info("Init: not started - the boot menu's rescue entry was chosen");
        rescue_without_services("chosen from the boot menu (Kovalen - rescue console): no services "
                       "were started");
        return;
    }
    if (boot_cmdline_has("initk=off")) {
        klog_warn("Init: initk=off: no services this boot");
        rescue_without_services("the boot menu said initk=off: no services were started");
        return;
    }
    const char *argv[] = { INIT_PROGRAM };
    struct cred root = CRED_ROOT;
    storage_service_mode();             /* diskk mounts the other volumes */
    struct process *p;
    int err = process_spawn_as(INIT_PROGRAM, argv, 1, NULL, "/", SPAWN_INIT | SPAWN_NEW_GROUP,
                               &root, &p);
    if (err < 0) {
        klog_fail("Init: can't start /bin/%s: %s", INIT_PROGRAM, error_name(err));
        ksnprintf(reason, sizeof reason, "process 1 (/bin/%s) could not be started: %s",
                  INIT_PROGRAM, error_name(err));
        rescue_without_services(reason);
        return;
    }
    /* Our reference stays: process 1 never ends (if it does, the kernel
     * stops - process.c). */
    if (process_pid(p) != 1)
        klog_warn("Init: %s is process %ld, not 1 (something started before it)",
                  INIT_PROGRAM, process_pid(p));
    klog_ok("Init: %s started as process %ld", INIT_PROGRAM, process_pid(p));
}

/* --------------------------------------------------------------------------
 * The entry point. Limine jumps here. It must never return - there is
 * nothing to return TO.
 * -------------------------------------------------------------------------- */
__attribute__((no_stack_protector))     /* it sets the canary: see below */
void kmain(void)
{
    /* Before anything else: the secret stack canary (lib/stack_protector.c).
     * Every function that returns after this checks it. */
    stack_protector_init();

    /* 0. This CPU's own data (percpu.h) - before anything takes a lock:
     *    every spinlock records which CPU holds it, and the preemption
     *    counter lives there. */
    percpu_install(&boot_cpu);
    /* Before anything can fault (K139): Limine leaves the interrupt table
     * undefined, and a fault without one is a silent black screen. */
    idt_init_early();
    boot_stage_begin(BOOT_STAGE_EARLY);         /* the stages' time starts here */

    /* 1. Serial port first: our debug output, even if the screen fails. */
    serial_init();
    serial_write("\n[early boot] Kovalen kernel started\n");

    /* 2. Copy the bootloader's answers before anything can overwrite them. */
    const char *problem = boot_info_collect();
    if (problem != NULL)
        early_fatal(problem);
    const struct boot_info *boot = boot_info();
    hhdm_offset = boot->hhdm_offset;
    /* make test's early-fault check (K139): a fault where the Legion's
     * was - before the screen and the interrupt table - must be reported. */
    if (boot_cmdline_has("selftest") && boot_cmdline_has("early_fault_test"))
        (void)*(volatile uint64_t *)0x8000000000000000ull;      /* non-canonical: #GP */

    /* 3. The screen. Without one we keep running with serial output only:
     *    a missing display is no reason to stop the whole OS. The address
     *    is in the direct map, which our own page tables keep identical. */
    bool have_screen = false;
    if (boot->framebuffer_present)
        have_screen = screen_init(phys_to_virt(boot->framebuffer_physical),
                                  boot->framebuffer_width, boot->framebuffer_height,
                                  boot->framebuffer_pitch);
    if (boot->framebuffer_present && !have_screen)
        boot_info_set_screen_problem("the screen driver refused the graphics mode "
                                     "(too small for the text console?)");
    if (have_screen) {
        char mode[24];
        ksnprintf(mode, sizeof mode, "%lu x %lu", boot->framebuffer_width,
                  boot->framebuffer_height);
        driver_attach(DRIVER_SCREEN, mode);
    } else if (boot->framebuffer_present) {
        driver_fail(DRIVER_SCREEN, "framebuffer", "the graphics mode is too small");
    }
    if (!have_screen) {
        serial_write("[early boot] no usable screen: ");
        serial_write(boot->framebuffer_problem);
        serial_write("; serial console only\n");
    }

    /* From here on kprintf, klog (and panic) work. The boot screen takes
     * over the display; every step below reports through klog. */
    boot_screen_start();
    /* Which build this is, first: a log from the wrong stick is then
     * plain from its first line. */
    klog_info("Kovalen %s, kernel %s, %s%s%s%s", boot_policy_built() == BOOT_POLICY_RELEASE
              ? "release" : "development", kovalen_kernel_name,
              kovalen_build_commit[0] ? "commit " : "", kovalen_build_commit,
              kovalen_build_commit[0] ? ", built " : "built ", kovalen_build_date);
    STEP(2, "Reading the bootloader's information");
    log_bootloader();
    if (have_screen)
        log_screen();
    else
        klog_warn("Display: none usable - %s. Messages go to the serial port only",
                  boot->framebuffer_problem);

    STEP(5, "Identifying the processor");
    cpu_info_collect();
    log_cpu();

    /* 4. CPU tables: segments, emergency stacks and interrupts. */
    STEP(8, "Loading the CPU tables");
    gdt_init();
    idt_init();
    log_cpu_tables();

    /* 5. Memory. */
    boot_stage_begin(BOOT_STAGE_MEMORY);
    STEP(12, "Setting up physical memory");
    pmm_setup();
    log_physical_memory();

    STEP(16, "Setting up virtual memory");
    vmm_init();
    log_virtual_memory();

    /* The firmware's runtime regions: now a fault in reading them is
     * caught, and memory outside the direct map can be mapped (K139: on
     * the Legion it was a black screen, then a map that couldn't be read). */
    boot_info_collect_efi_runtime();
    if (boot->efi_map_problem[0] != '\0')
        klog_warn("UEFI memory map: %s; Secure Boot will show as unknown",
                  boot->efi_map_problem);
    if (boot->efi_runtime_invalid > 0)
        klog_warn("UEFI memory map: %lu runtime region(s) left out, the first: %s",
                  boot->efi_runtime_invalid, boot->efi_runtime_invalid_first);

    /*
     * 6. Our own stack. Limine's stack is in memory we want to reclaim, so
     *    we allocate a new one (with a guard page below it, so an overflow
     *    is caught) and move onto it. A stack grows DOWN, so we start at
     *    its top. rbp = 0 marks the end of the stack trace chain.
     *    We CALL phase 2 and it never returns, so nothing ever touches the
     *    old stack again. The top is page-aligned, so also 16-byte aligned
     *    as the calling convention requires (checked by the switch).
     */
    STEP(20, "Switching to the kernel's own stack");
    boot_stack = vmm_alloc(BOOT_STACK_PAGES, VMM_WRITE);
    if (boot_stack == NULL)
        panic("could not allocate the kernel stack");
    uint64_t stack_top = (uint64_t)(boot_stack + BOOT_STACK_PAGES * PAGE_SIZE);

    /* The switch itself is a small assembly routine (stack_switch.asm):
     * changing rsp inside a C function would break the compiler's own
     * assumptions about its stack frame. */
    stack_switch_and_call(stack_top, kmain_phase2);
}
