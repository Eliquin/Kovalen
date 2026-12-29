/*
 * panic.c - stop the kernel safely after a fatal error, with a report.
 */
#include <stdarg.h>
#include <stdbool.h>
#include "lib/panic.h"
#include "arch/x86_64/smp.h"
#include "lib/kprintf.h"
#include "drivers/screen.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/stacktrace.h"
#include "test/ktest.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "lib/crash_report.h"
#include "arch/x86_64/lapic.h"

/* Who is panicking: 0 nobody yet, else the CPU's local APIC id + 1, or
 * PANIC_OWNER_EARLY before the local APIC can be read (one CPU then).
 * One word, set once, so "a panic is on" and "on which CPU" can never
 * disagree - even for an NMI that comes between two instructions of
 * panic_begin (audit 3: the CPU printing the report used to halt itself
 * on the next NMI, the HPET watchdog's every second, cutting the report
 * off). By the APIC, not GS: an NMI can come in the middle of a swapgs. */
static uint32_t panic_owner;

bool panic_in_progress(void)
{
    return __atomic_load_n(&panic_owner, __ATOMIC_ACQUIRE) != 0;
}

static uint32_t this_cpu_as_owner(void)
{
    if (!lapic_ready())
        return PANIC_OWNER_EARLY;
    uint32_t id = lapic_id();
    /* 0xFFFFFFFF is x2APIC's broadcast id, never a CPU's; 0xFFFFFFFE
     * would read as PANIC_OWNER_EARLY. Neither is real: such a reading is
     * as good as none (review of audit 3). */
    return id < 0xFFFFFFFEu ? id + 1 : PANIC_OWNER_EARLY;
}

bool panic_owner_is(uint32_t owner, uint32_t me)
{
    return owner != 0 && (owner == PANIC_OWNER_EARLY || owner == me);
}

bool panic_here(void)
{
    uint32_t owner = __atomic_load_n(&panic_owner, __ATOMIC_ACQUIRE);
    return owner != 0 && panic_owner_is(owner, this_cpu_as_owner());
}

bool panic_begin(void)
{
    interrupts_disable();
    /* A crash while handling a crash: stop, touching nothing - not even
     * the local APIC, which might be what faulted (review of audit 3). */
    if (panic_in_progress())
        return false;
    /* Atomically claim the panic and see if it was already claimed. */
    uint32_t nobody = 0;
    if (!__atomic_compare_exchange_n(&panic_owner, &nobody, this_cpu_as_owner(), false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        /*
         * We crashed WHILE handling a crash (e.g. the stack trace code
         * touched bad memory). Printing more could crash again in a loop,
         * so just stop. The first report is already on the serial port.
         */
        return false;
    }
    screen_set_quiet(false);            /* a quiet shutdown screen: speak */
    /* Stop the other CPUs (an NMI, which even a CPU with interrupts off
     * takes; idt.c halts it for good because a panic is in progress).
     * Otherwise they would keep running threads, print over the report,
     * and possibly hold locks the report needs forever anyway. */
    smp_stop_others();
    /* If a program owns the screen, take it back by force: the report
     * must be seen. If the boot screen narrowed the text to its middle
     * part, use the whole screen again: it needs every line it can get. */
    screen_console_attach();
    /* Scrolled back? Show the live screen (from the back buffer), and
     * leave the scrollback alone from now on: the report must not depend
     * on it, and nobody can scroll a halted machine anyway. */
    screen_scrollback_stop();
    screen_use_whole_screen();
    screen_set_color(COLOR_RED);
    return true;
}

void panic_finish(void)
{
    /* What led here: uptime, process, memory, the last log lines. */
    crash_report_context();
    kprintf_unlocked("\nSystem halted. Tip: on Linux/WSL, `addr2line -e build/kernel.elf ADDRESS`\n"
                     "shows the source line for an address in the stack trace.\n");
    kprintf_unlocked("%s\n", CRASH_REPORT_END);

    /* When running the automated tests, a panic means the tests failed:
     * tell QEMU to exit right away instead of waiting for the timeout. */
    ktest_report_panic();

    cpu_halt_forever();
}

void panic(const char *format, ...)
{
    if (!panic_begin())
        cpu_halt_forever();

    /*
     * We use the UNLOCKED print: if the crash happened while someone held
     * the console lock, the normal kprintf would wait for that lock forever.
     */
    kprintf_unlocked("\n%s KERNEL PANIC\n", CRASH_REPORT_MARKER);

    va_list args;
    va_start(args, format);
    char message[256];
    kvsnprintf(message, sizeof message, format, args);
    va_end(args);
    kprintf_unlocked("%s\n", message);
    kprintf_unlocked("(in thread '%s'%s)\n\n", thread_current_name(),
                     in_interrupt() ? ", inside an interrupt handler" : "");

    /* Who called panic? __builtin_frame_address(0) is the current rbp. */
    stacktrace_print((uint64_t)__builtin_frame_address(0));

    panic_finish();
}
