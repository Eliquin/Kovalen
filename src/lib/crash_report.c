/*
 * crash_report.c - the shared part of kernel crash reports. See
 * crash_report.h.
 */
#include "lib/crash_report.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/elf_symbols.h"
#include "mm/memory.h"
#include "mm/vmm.h"
#include "mm/mem_stats.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "drivers/timer.h"
#include "drivers/sensors/watchdog.h"
#include "boot/build_info.h"
#include "kernel.h"

/* The kernel image's parts, from linker.ld. */
extern const char __kernel_text_start[], __kernel_text_end[];
extern const char __kernel_rodata_start[], __kernel_rodata_end[];
extern const char __kernel_data_start[], __kernel_data_end[];
extern const char __kernel_start[], __kernel_end[];

/* How many log lines a report repeats: enough to see what led up to it,
 * few enough that the registers and stack trace stay on screen. */
#define RECENT_MESSAGES 8

static bool in_range(uint64_t address, const char *start, const char *end)
{
    return address >= (uint64_t)start && address < (uint64_t)end;
}

void crash_describe_address(uint64_t address, char *out, size_t size)
{
    /* x86-64 addresses are 48 bits, sign-extended: bits 63..47 all equal. */
    uint64_t top = address >> 47;
    if (top != 0 && top != 0x1FFFF) {
        ksnprintf(out, size, "not a valid (canonical) address - a garbage pointer");
    } else if (address < PAGE_SIZE) {
        ksnprintf(out, size, "a NULL pointer (+0x%lx): a missing check for NULL", address);
    } else if (address < USER_SPACE_END) {
        ksnprintf(out, size, "user memory (the running program's half)");
    } else if (in_range(address, __kernel_text_start, __kernel_text_end)) {
        char name[96];
        elf_symbol_format(NULL, 0, address, name, sizeof name);
        ksnprintf(out, size, "the kernel's code (%s)", name);
    } else if (in_range(address, __kernel_rodata_start, __kernel_rodata_end)) {
        ksnprintf(out, size, "the kernel's read-only data");
    } else if (in_range(address, __kernel_data_start, __kernel_end)) {
        ksnprintf(out, size, "the kernel's variables (.data/.bss)");
    } else if (vmm_is_guard_page(address)) {
        ksnprintf(out, size, "a GUARD PAGE: a stack overflowed, or code ran past a block");
    } else if (vmm_in_kernel_area(address)) {
        ksnprintf(out, size, "the kernel allocation area (heap blocks, stacks)");
    } else if (address >= hhdm_offset) {
        ksnprintf(out, size, "the direct map of physical RAM (physical %p)",
                  (void *)(address - hhdm_offset));
    } else {
        ksnprintf(out, size, "kernel space, but nothing is ever mapped there");
    }
}

void crash_report_context(void)
{
    uint64_t ms = timer_uptime_ms();
    kprintf_unlocked("\n--- context ---\n");
    kprintf_unlocked("Kovalen %s, built %s; up %lu.%03lu s\n", KOVALEN_VERSION,
                     kovalen_build_date, ms / 1000, ms % 1000);

    char process[PROGRAM_NAME_MAX + 32];
    if (process_describe_current(process, sizeof process))
        kprintf_unlocked("Thread '%s' running %s\n", thread_current_name(), process);
    else
        kprintf_unlocked("Thread '%s' (a kernel thread)\n", thread_current_name());

    mem_stats_print(kprintf_unlocked, "", false);

    kprintf_unlocked("Last kernel messages:\n");
    klog_print_recent(RECENT_MESSAGES);
    watchdog_crash_report();
}
