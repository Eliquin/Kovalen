/*
 * kernel.c - START READING HERE.
 *
 * WHAT HAPPENS WHEN YOU BOOT:
 *   1. The VM's firmware (BIOS or UEFI) starts and finds the Limine
 *      bootloader on the CD/ISO.
 *   2. Limine reads limine.conf, loads our kernel.elf into memory, switches
 *      the CPU into 64-bit mode, turns on paging (virtual memory), sets up
 *      a graphics mode, and answers our "requests" (see below).
 *   3. Limine jumps to kmain() - our code is now in full control of the
 *      computer. There is no Windows, no Linux, no C library: only us.
 *
 * kmain() then starts each part of the kernel, in an order where every part
 * only depends on parts that are already running:
 *
 *   serial port      -> so we can report problems from the very start
 *   screen           -> so kprintf works
 *   GDT + TSS, IDT   -> so CPU exceptions produce a report, not a reset
 *   physical memory  -> so later parts can get RAM
 *   PIC, timer, keyboard, then interrupts on
 *   shell (or, in test mode, the kernel tests)
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "limine.h"
#include "kernel.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/serial.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "drivers/keyboard.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "shell/shell.h"
#include "test/ktest.h"

/* ==========================================================================
 * LIMINE REQUESTS
 *
 * How do we ask the bootloader for things? We place special structures
 * ("requests") in our program. Each starts with a unique magic ID number.
 * Before starting us, Limine searches kernel.elf for these IDs, and for each
 * one it finds, it fills in the `response` field. It's like leaving a form
 * on the desk that the bootloader fills in before we arrive.
 *
 *   __attribute__((used))      : keep it even though no code seems to use it
 *   section(".limine_requests"): put it where Limine will look (linker.ld)
 *   volatile                   : Limine writes it, not our code, so the
 *                                compiler must not assume it's unchanged
 * ========================================================================== */

/* Which version of the Limine protocol we speak. */
__attribute__((used, section(".limine_requests")))
static volatile LIMINE_BASE_REVISION(3);

/* "Please set up a graphics framebuffer for me." */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST,
    .revision = 0,
};

/* "Please tell me which parts of RAM are free to use." */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST,
    .revision = 0,
};

/* "Where did you map all of physical RAM?" (see mm/memory.h) */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST,
    .revision = 0,
};

/* "What was written after `cmdline:` in limine.conf?" */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST,
    .revision = 0,
};

/* Markers so Limine knows exactly where the requests begin and end. */
__attribute__((used, section(".limine_requests_start")))
static volatile LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile LIMINE_REQUESTS_END_MARKER;

/* ========================================================================= */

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

/*
 * Is `word` one of the space-separated words on the kernel command line?
 * E.g. with cmdline "selftest verbose", kernel_cmdline_has("selftest") is
 * true but kernel_cmdline_has("self") is false.
 */
static bool kernel_cmdline_has(const char *word)
{
    if (cmdline_request.response == NULL || cmdline_request.response->cmdline == NULL)
        return false;

    const char *p = cmdline_request.response->cmdline;
    size_t word_len = strlen(word);

    while (*p) {
        while (*p == ' ')
            p++;
        const char *start = p;
        while (*p && *p != ' ')
            p++;
        if ((size_t)(p - start) == word_len && strncmp(start, word, word_len) == 0)
            return true;
    }
    return false;
}

/* Turn a Limine memory type number into a readable name. */
static const char *memory_type_name(uint64_t type)
{
    switch (type) {
    case LIMINE_MEMMAP_USABLE:                 return "usable";
    case LIMINE_MEMMAP_RESERVED:               return "reserved";
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:       return "ACPI reclaimable";
    case LIMINE_MEMMAP_ACPI_NVS:               return "ACPI NVS";
    case LIMINE_MEMMAP_BAD_MEMORY:             return "bad memory";
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return "bootloader";
    case LIMINE_MEMMAP_KERNEL_AND_MODULES:     return "kernel";
    case LIMINE_MEMMAP_FRAMEBUFFER:            return "framebuffer";
    default:                                   return "unknown";
    }
}

/*
 * Hand all USABLE memory to the physical memory manager.
 *
 * Why not the "bootloader" areas too? They hold things we still use right
 * now: our current stack, the page tables, and this very memory map! They
 * can be reclaimed once we have our own page tables and stack (Stage 2).
 */
static void memory_init(void)
{
    struct limine_memmap_response *map = memmap_request.response;
    if (map == NULL)
        panic("the bootloader did not provide a memory map");

    /* Limine may report many entries; collect the usable ones. The array
     * lives on the stack; 128 entries is far more than any PC reports.
     * If there are ever more, we say so instead of failing. */
    struct pmm_region usable[128] = { 0 };
    size_t count = 0;
    uint64_t skipped_bytes = 0;
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE)
            continue;
        if (count == 128) {
            skipped_bytes += e->length;
            continue;
        }
        usable[count].base = e->base;
        usable[count].length = e->length;
        count++;
    }
    pmm_init(usable, count);
    if (skipped_bytes > 0)
        kprintf("[warn] %lu KiB of usable RAM ignored: too many memory map entries\n",
                skipped_bytes / 1024);
}

void print_memory_map(void)
{
    struct limine_memmap_response *map = memmap_request.response;
    if (map == NULL) {
        kprintf("No memory map from the bootloader.\n");
        return;
    }

    kprintf("Physical memory map (from the bootloader):\n");
    kprintf("  %-18s %-18s %10s  %s\n", "Start", "End", "Size KiB", "Type");
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        kprintf("  %016lx   %016lx   %10lu  %s\n",
                e->base, e->base + e->length, e->length / 1024,
                memory_type_name(e->type));
    }

    struct pmm_stats stats;
    pmm_get_stats(&stats);
    uint64_t used = stats.total_pages - stats.free_pages;
    kprintf("\nPhysical memory manager:\n");
    kprintf("  managed: %lu pages (%lu MiB) in %lu region(s)\n",
            stats.total_pages, stats.total_pages * PAGE_SIZE / (1024 * 1024),
            stats.region_count);
    kprintf("  free:    %lu pages (%lu MiB)\n",
            stats.free_pages, stats.free_pages * PAGE_SIZE / (1024 * 1024));
    kprintf("  in use:  %lu pages (%lu KiB)\n", used, used * PAGE_SIZE / 1024);
    kprintf("  bitmap:  %lu page(s)\n", stats.bitmap_pages);
    if (stats.lost_pages > 0)
        kprintf("  WARNING: %lu usable pages ignored (too many regions)\n",
                stats.lost_pages);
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

    /* Does this Limine version understand our requests? */
    if (!LIMINE_BASE_REVISION_SUPPORTED)
        early_fatal("Limine base revision 3 is not supported by this bootloader");

    /* We can't reach physical memory without the direct map. */
    if (hhdm_request.response == NULL)
        early_fatal("the bootloader did not provide the higher-half direct map");
    hhdm_offset = hhdm_request.response->offset;

    /* 2. The screen. Without one we keep running with serial output only:
     *    a missing display is no reason to stop the whole OS. */
    struct limine_framebuffer *fb = NULL;
    if (framebuffer_request.response != NULL &&
        framebuffer_request.response->framebuffer_count > 0)
        fb = framebuffer_request.response->framebuffers[0];

    bool have_screen = false;
    if (fb != NULL && fb->bpp == 32 && fb->memory_model == LIMINE_FRAMEBUFFER_RGB)
        have_screen = screen_init(fb->address, fb->width, fb->height, fb->pitch);
    if (!have_screen)
        serial_write("[early boot] no usable 32-bit framebuffer; serial console only\n");

    /* From here on kprintf (and panic) work. */
    screen_set_color(COLOR_CYAN);
    kprintf("  _                           ___  ____\n");
    kprintf(" | |    ___  __ _ _ __ _ __  / _ \\/ ___|\n");
    kprintf(" | |   / _ \\/ _` | '__| '_ \\| | | \\___ \\\n");
    kprintf(" | |__|  __/ (_| | |  | | | | |_| |___) |\n");
    kprintf(" |_____\\___|\\__,_|_|  |_| |_|\\___/|____/\n\n");
    screen_set_color(COLOR_GRAY);

    if (have_screen)
        kprintf("[ ok ] Screen: %lu x %lu pixels\n", fb->width, fb->height);

    /* 3. CPU tables: segments, emergency stacks and interrupts. */
    gdt_init();
    kprintf("[ ok ] GDT and TSS loaded (with emergency stacks)\n");

    idt_init();
    kprintf("[ ok ] IDT loaded (48 interrupt handlers)\n");

    /* 4. Memory. */
    memory_init();
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    kprintf("[ ok ] Physical memory: %lu MiB free\n",
            stats.free_pages * PAGE_SIZE / (1024 * 1024));

    /* 5. Interrupt controller, then the devices that use interrupts. */
    pic_init();
    kprintf("[ ok ] PIC remapped (IRQs -> interrupts 32-47)\n");

    timer_init();
    kprintf("[ ok ] Timer running at %d Hz\n", TIMER_HZ);

    keyboard_init();
    kprintf("[ ok ] Keyboard ready\n");

    /* 6. Everything is ready: let interrupts in! */
    interrupts_enable();
    kprintf("[ ok ] Interrupts enabled\n\n");

    /* 7a. Test mode: run every kernel test, then stop. */
    if (kernel_cmdline_has("selftest")) {
        ktest_run_all();
        kprintf("Test run finished. You can turn off the machine.\n");
        cpu_halt_forever();
    }

    /* 7b. Normal mode: hand over to the command line. It never returns. */
    shell_run();
}
