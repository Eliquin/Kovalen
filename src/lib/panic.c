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

/* Becomes true the first time panic starts. Atomic on both sides (G8c:
 * it was exchanged atomically but read as a plain volatile). */
static bool panicking;

bool panic_in_progress(void)
{
    return __atomic_load_n(&panicking, __ATOMIC_ACQUIRE);
}

bool panic_begin(void)
{
    interrupts_disable();
    /* Atomically set the flag and see if it was already set. */
    if (__atomic_exchange_n(&panicking, true, __ATOMIC_SEQ_CST)) {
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
