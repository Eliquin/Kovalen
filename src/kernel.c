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
 * kmain() then starts each part of the kernel in order:
 *   serial port -> screen -> GDT -> IDT -> PIC -> timer -> keyboard -> shell
 */
#include <stdint.h>
#include <stddef.h>
#include "limine.h"
#include "io.h"
#include "serial.h"
#include "screen.h"
#include "kprintf.h"
#include "gdt.h"
#include "idt.h"
#include "pic.h"
#include "timer.h"
#include "keyboard.h"
#include "shell.h"
#include "kernel.h"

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

/* Markers so Limine knows exactly where the requests begin and end. */
__attribute__((used, section(".limine_requests_start")))
static volatile LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile LIMINE_REQUESTS_END_MARKER;

/* ======================================================================= */

/* Stop forever. Used if something is wrong before we can even print. */
static void halt_forever(void)
{
    interrupts_disable();
    for (;;)
        cpu_halt();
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
    case LIMINE_MEMMAP_KERNEL_AND_MODULES: return "kernel";
    case LIMINE_MEMMAP_FRAMEBUFFER:            return "framebuffer";
    default:                                   return "unknown";
    }
}

/*
 * The memory map: not all RAM can be used. Some areas belong to the
 * firmware, to devices, or hold our own kernel. Limine gives us a list of
 * areas and what each one is. A real kernel's memory manager starts here:
 * it would hand out the "usable" areas to programs, page by page.
 */
void print_memory_map(void)
{
    struct limine_memmap_response *map = memmap_request.response;
    if (map == NULL) {
        kprintf("No memory map from the bootloader.\n");
        return;
    }

    uint64_t usable = 0;
    kprintf("Start             End               Type\n");
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *e = map->entries[i];
        kprintf("%lx - %lx  %s\n", e->base, e->base + e->length, memory_type_name(e->type));
        if (e->type == LIMINE_MEMMAP_USABLE)
            usable += e->length;
    }
    kprintf("Usable RAM: %lu MiB\n", usable / (1024 * 1024));
}

/* --------------------------------------------------------------------------
 * The entry point. Limine jumps here. It must never return - there is
 * nothing to return TO.
 * -------------------------------------------------------------------------- */
void kmain(void)
{
    /* 1. Serial port first: our debug output, even if the screen fails. */
    serial_init();
    serial_write("\n[serial] LearnOS kernel started\n");

    /* Does this Limine version understand our requests? */
    if (LIMINE_BASE_REVISION_SUPPORTED == 0) {
        serial_write("[serial] ERROR: Limine base revision not supported\n");
        halt_forever();
    }

    /* 2. The screen. Did Limine give us a framebuffer? */
    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count < 1) {
        serial_write("[serial] ERROR: no framebuffer\n");
        halt_forever();
    }
    struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
    if (fb->bpp != 32) {
        /* Our screen code assumes 4 bytes per pixel. */
        serial_write("[serial] ERROR: framebuffer is not 32 bits per pixel\n");
        halt_forever();
    }
    screen_init(fb->address, fb->width, fb->height, fb->pitch);

    /* From here on kprintf works, on both screen and serial. */
    screen_set_color(COLOR_CYAN);
    kprintf("  _                           ___  ____\n");
    kprintf(" | |    ___  __ _ _ __ _ __  / _ \\/ ___|\n");
    kprintf(" | |   / _ \\/ _` | '__| '_ \\| | | \\___ \\\n");
    kprintf(" | |__|  __/ (_| | |  | | | | |_| |___) |\n");
    kprintf(" |_____\\___|\\__,_|_|  |_| |_|\\___/|____/\n\n");
    screen_set_color(COLOR_GRAY);

    kprintf("[ ok ] Screen: %lu x %lu pixels\n", fb->width, fb->height);

    /* 3. CPU tables: segments and interrupts. */
    gdt_init();
    kprintf("[ ok ] GDT loaded (code/data segments)\n");

    idt_init();
    kprintf("[ ok ] IDT loaded (48 interrupt handlers)\n");

    /* 4. Interrupt controller, then the devices that use interrupts. */
    pic_init();
    kprintf("[ ok ] PIC remapped (IRQs -> interrupts 32-47)\n");

    timer_init();
    kprintf("[ ok ] Timer running at %d Hz\n", TIMER_HZ);

    keyboard_init();
    kprintf("[ ok ] Keyboard ready\n");

    /* 5. Everything is ready: let interrupts in! */
    interrupts_enable();
    kprintf("[ ok ] Interrupts enabled\n\n");

    /* 6. Hand over to the command line. It never returns. */
    shell_run();
}
