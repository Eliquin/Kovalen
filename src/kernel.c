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
 *   screen           -> so kprintf works
 *   GDT + TSS, IDT   -> so CPU exceptions produce a report, not a reset
 *   physical memory  -> so we can get RAM
 *   virtual memory   -> our own page tables; switch to them
 *   our own stack    -> then jump to phase 2
 *
 * PHASE 2 - kmain_phase2(), entirely on our own memory:
 *   reclaim the bootloader's memory, kernel heap, scheduler (from here on
 *   we are thread "main"), PIC, timer, real-time clock, keyboard,
 *   interrupts on, then the shell (or, in test mode, the kernel tests)
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kernel.h"
#include "boot/boot_info.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/serial.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/ps2.h"
#include "drivers/vmmouse.h"
#include "input/input.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "shell/shell.h"
#include "sched/thread.h"
#include "drivers/rtc.h"
#include "arch/x86_64/user_mode.h"
#include "proc/programs.h"
#include "drivers/pci.h"
#include "drivers/ahci.h"
#include "drivers/acpi.h"
#include "block/block.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "test/ktest.h"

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
    struct pmm_region regions[BOOT_MAX_MEMORY_REGIONS] = { 0 };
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
    uint64_t used = p.total_pages - p.free_pages;
    kprintf("\nPhysical memory (RAM):\n");
    kprintf("  managed: %lu pages (%lu MiB) in %lu region(s)\n",
            p.total_pages, p.total_pages * PAGE_SIZE / (1024 * 1024), p.region_count);
    kprintf("  free:    %lu pages (%lu MiB)\n",
            p.free_pages, p.free_pages * PAGE_SIZE / (1024 * 1024));
    kprintf("  in use:  %lu pages (%lu KiB)\n", used, used * PAGE_SIZE / 1024);
    if (p.lost_pages > 0)
        kprintf("  WARNING: %lu usable pages ignored (too many regions)\n", p.lost_pages);

    struct vmm_stats v;
    vmm_get_stats(&v);
    kprintf("\nKernel virtual memory:\n");
    kprintf("  allocations: %lu, using %lu of %lu pages (incl. guard pages)\n",
            v.kva_allocations, v.kva_used_pages, v.kva_total_pages);
    kprintf("  no-execute protection: %s\n", v.nx_supported ? "on" : "NOT SUPPORTED by this CPU");

    struct kheap_stats h;
    kheap_get_stats(&h);
    kprintf("\nKernel heap (kmalloc):\n");
    kprintf("  %lu live allocations, %lu bytes\n", h.live_allocations, h.live_bytes);
    kprintf("  %lu slab pages, %lu large-block pages\n", h.slab_pages, h.large_pages);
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
        kprintf("[warn] No PS/2 controller: no keyboard or mouse\n");
        return;
    }
    bool have_mouse = mouse_init();
    bool have_keyboard = keyboard_init();
    ps2_start();

    if (have_keyboard)
        kprintf("[ ok ] Keyboard ready (layout: us; change it with `keymap`)\n");
    else
        kprintf("[warn] No keyboard found\n");
    if (have_mouse) {
        int id = mouse_device_id();
        kprintf("[ ok ] Mouse ready: %s%s\n",
                id == MOUSE_ID_5BUTTONS ? "wheel, 5 buttons"
                : id == MOUSE_ID_WHEEL ? "wheel, 3 buttons" : "3 buttons",
                vmmouse_active() ? ", VMware absolute pointer" : "");
    }
}

__attribute__((noreturn)) static void kmain_phase2(void)
{
    kprintf("[ ok ] Running on our own stack (with guard page)\n");

    /* Nothing uses the bootloader's memory any more: the boot info was
     * copied, the page tables and stack are ours. Give it back. */
    uint64_t reclaimed = pmm_reclaim();
    kprintf("[ ok ] Reclaimed %lu KiB of bootloader memory; %lu MiB free\n",
            reclaimed * PAGE_SIZE / 1024, free_mib());

    kheap_init();
    kprintf("[ ok ] Kernel heap ready\n");

    /* From here on, this code is thread 1 ("main"); later it becomes the
     * shell. Nothing switches threads until the timer starts ticking. */
    sched_init(boot_stack, BOOT_STACK_PAGES);
    kprintf("[ ok ] Scheduler ready (%d ms time slices)\n", SCHED_SLICE_MS);

    /* Interrupt controller, then the devices that use interrupts. */
    pic_init();
    kprintf("[ ok ] PIC remapped (IRQs -> interrupts 32-47)\n");

    timer_init();
    kprintf("[ ok ] Timer running at %d Hz\n", TIMER_HZ);

    rtc_init();

    /* User mode: the FPU, the SYSCALL instruction, and the CPU's own
     * protections against the kernel touching user memory by accident. */
    user_mode_init();
    kprintf("[ ok ] User mode ready (system calls; SMEP %s, SMAP %s)\n",
            cpu_has_smep() ? "on" : "not supported",
            cpu_has_smap() ? "on" : "not supported");
    kprintf("[ ok ] %lu program(s) loaded by the bootloader\n", (uint64_t)program_count());
    if (boot_info()->modules_dropped > 0)
        kprintf("[warn] %lu boot modules ignored (too many)\n",
                (uint64_t)boot_info()->modules_dropped);

    /* Everything is ready: let interrupts in! From now on the timer
     * ticks, and the scheduler can switch threads. */
    interrupts_enable();
    kprintf("[ ok ] Interrupts enabled, multitasking on\n");

    /* Keyboard and mouse. Their setup waits for the devices' answers
     * (with time limits), so it needs the timer ticking. */
    input_devices_init();

    /* The firmware's power-management tables (for shutting down). */
    acpi_init();

    /* Storage: find the devices, then the disks on them. */
    kprintf("[ ok ] PCI: %lu device(s)\n", (uint64_t)pci_init());
    block_init();
    ahci_init();
    /* Files: /, /bin and /tmp, then the FAT32 volumes on the disks. */
    vfs_init();
    kprintf("[ ok ] Files: / /bin /tmp ready\n");
    storage_automount();
    kprintf("\n");

    /* Test mode: run every kernel test, then stop. */
    if (boot_cmdline_has("selftest")) {
        ktest_run_all();
        kprintf("Test run finished. You can turn off the machine.\n");
        cpu_halt_forever();
    }

    /* Normal mode: hand over to the command line. It never returns. */
    shell_run();
}

/* --------------------------------------------------------------------------
 * The entry point. Limine jumps here. It must never return - there is
 * nothing to return TO.
 * -------------------------------------------------------------------------- */
void kmain(void)
{
    /* 1. Serial port first: our debug output, even if the screen fails. */
    serial_init();
    serial_write("\n[early boot] LearnOS kernel started\n");

    /* 2. Copy the bootloader's answers before anything can overwrite them. */
    const char *problem = boot_info_collect();
    if (problem != NULL)
        early_fatal(problem);
    const struct boot_info *boot = boot_info();
    hhdm_offset = boot->hhdm_offset;

    /* 3. The screen. Without one we keep running with serial output only:
     *    a missing display is no reason to stop the whole OS. The address
     *    is in the direct map, which our own page tables keep identical. */
    bool have_screen = false;
    if (boot->framebuffer_present)
        have_screen = screen_init(phys_to_virt(boot->framebuffer_physical),
                                  boot->framebuffer_width, boot->framebuffer_height,
                                  boot->framebuffer_pitch);
    if (!have_screen)
        serial_write("[early boot] no usable 32-bit framebuffer; serial console only\n");

    /* From here on kprintf (and panic) work. */
    screen_set_color(COLOR_CYAN);
    kprintf("  _                           ___  ____\n");
    kprintf(" | |    ___  __ _ _ __ _ __  / _ \\/ ___|\n");
    kprintf(" | |   / _ \\/ _` | '__| '_ \\| | | \\___ \\\n");
    kprintf(" | |__|  __/ (_| | |  | | | | |_| |___) |\n");
    kprintf(" |_____\\___|\\__,_|_|  |_| |_|\\___/|____/   %s\n\n", LEARNOS_VERSION);
    screen_set_color(COLOR_GRAY);

    if (have_screen)
        kprintf("[ ok ] Screen: %lu x %lu pixels\n",
                boot->framebuffer_width, boot->framebuffer_height);
    if (boot->memory_dropped > 0)
        kprintf("[warn] %lu memory map entries ignored (too many)\n", boot->memory_dropped);

    /* 4. CPU tables: segments, emergency stacks and interrupts. */
    gdt_init();
    kprintf("[ ok ] GDT and TSS loaded (with emergency stacks)\n");

    idt_init();
    kprintf("[ ok ] IDT loaded (48 interrupt handlers)\n");

    /* 5. Memory. */
    pmm_setup();
    kprintf("[ ok ] Physical memory: %lu MiB free\n", free_mib());

    vmm_init();
    kprintf("[ ok ] Own page tables active (W^X, no-execute, guard pages)\n");

    /*
     * 6. Our own stack. Limine's stack is in memory we want to reclaim, so
     *    we allocate a new one (with a guard page below it, so an overflow
     *    is caught) and move onto it. A stack grows DOWN, so we start at
     *    its top. rbp = 0 marks the end of the stack trace chain.
     *    We CALL phase 2 and it never returns, so nothing ever touches the
     *    old stack again.
     */
    boot_stack = vmm_alloc(BOOT_STACK_PAGES, VMM_WRITE);
    if (boot_stack == NULL)
        panic("could not allocate the kernel stack");
    uint64_t stack_top = (uint64_t)(boot_stack + BOOT_STACK_PAGES * PAGE_SIZE);

    __asm__ volatile ("mov %0, %%rsp\n"
                      "xor %%ebp, %%ebp\n"
                      "call *%1\n"
                      "ud2\n"                   /* never reached */
                      :
                      : "r"(stack_top), "r"(kmain_phase2)
                      : "memory");
    __builtin_unreachable();
}
