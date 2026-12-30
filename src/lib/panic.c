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
#include "arch/x86_64/tsc.h"
#include "drivers/serial.h"
#include "drivers/timer.h"

/* Who is panicking: 0 nobody yet, else the CPU's local APIC id + 1, or
 * PANIC_OWNER_EARLY before the local APIC can be read (one CPU then).
 * One word, set once, so "a panic is on" and "on which CPU" can never
 * disagree - even for an NMI that comes between two instructions of
 * panic_begin (audit 3: the CPU printing the report used to halt itself
 * on the next NMI, the HPET watchdog's every second, cutting the report
 * off). By the APIC, not GS: an NMI can come in the middle of a swapgs. */
static uint32_t panic_owner;

/* Set by panic_finish once the whole report (end marker included) is out
 * and the test runner told: a crash inside the crash then has nothing
 * left to add (K887). */
static bool panic_report_done;

/* make test's nested-crash check (K887, tests/early-fault-test.sh): the
 * report faults on purpose, the way a stack trace through bad memory
 * would. Only set by kmain under "selftest nested_crash_test". */
static bool fault_in_report;

void panic_test_fault_in_report(void)
{
    fault_in_report = true;
}

/* How long a crash inside a crash waits for the first report to finish:
 * a report is a few KB, about half a second at 115200 baud. It waits
 * while the report is still being written - the serial port took bytes
 * in the last NESTED_WAIT_SECONDS - up to NESTED_WAIT_MAX_SECONDS, so a
 * slow line or a long stack trace is not cut into (review of K887), and a
 * report that stopped (this CPU's own, which faulted) is given up on
 * after one quiet window. */
#define NESTED_WAIT_SECONDS 5
#define NESTED_WAIT_MAX_SECONDS 60
/* The TSC's rate before the timer has measured it (an early crash): a
 * high guess, so the wait is never shorter than meant, only longer. */
#define NESTED_TSC_HZ_GUESS 4000000000ull

/*
 * A crash while a crash is being handled (K887). The CPU that crashed
 * first may still be printing its report - or this IS that CPU, and its
 * report just faulted (a stack trace through bad memory). Telling the two
 * apart needs the local APIC, which might be what faulted, so: wait a
 * bounded time for the report to finish, touching only the TSC. If it
 * finished, it said everything (and the test runner already heard);
 * otherwise add one line on the serial port - raw, no console lock, no
 * screen - the end marker so tools can cut the report out, and tell the
 * test runner, so `make test` fails at once instead of waiting out its
 * hang guard.
 */
__attribute__((noreturn)) static void panic_nested(void)
{
    uint64_t hz = timer_tsc_hz();
    if (hz == 0)
        hz = NESTED_TSC_HZ_GUESS;
    uint64_t start = tsc_read_raw(), window_start = start;
    uint64_t bytes = serial_bytes_written();
    while (!__atomic_load_n(&panic_report_done, __ATOMIC_ACQUIRE)) {
        uint64_t now = tsc_read_raw();
        if (now - start >= hz * NESTED_WAIT_MAX_SECONDS)
            break;
        if (now - window_start >= hz * NESTED_WAIT_SECONDS) {
            uint64_t b = serial_bytes_written();
            if (b == bytes)
                break;                      /* a whole window without a byte */
            bytes = b;
            window_start = now;
        }
        __builtin_ia32_pause();
    }
    if (!__atomic_load_n(&panic_report_done, __ATOMIC_ACQUIRE)) {
        serial_write("\n[crash] another fault while the crash report was printed: "
                     "the report above is cut off\n");
        serial_write(CRASH_REPORT_END "\n");
        ktest_report_panic();
    }
    cpu_halt_forever();
}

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

void panic_begin(void)
{
    interrupts_disable();
    /* A crash while handling a crash: touch nothing - not even the local
     * APIC, which might be what faulted (review of audit 3) - and end it
     * with a bounded wait and one line (panic_nested; K887). */
    if (panic_in_progress())
        panic_nested();
    /* Atomically claim the panic and see if it was already claimed. */
    uint32_t nobody = 0;
    if (!__atomic_compare_exchange_n(&panic_owner, &nobody, this_cpu_as_owner(), false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        /*
         * We crashed WHILE handling a crash (e.g. the stack trace code
         * touched bad memory). Printing more could crash again in a loop,
         * so only the bounded ending of panic_nested.
         */
        panic_nested();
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
    /* The crash may have come in the middle of a program's output: the
     * report is the kernel's text, with the kernel's own decoder (a
     * half-written escape of the program's must not eat it; K1072). */
    screen_text_source(SCREEN_TEXT_KERNEL);
    screen_set_color(COLOR_RED);
}

void panic_finish(void)
{
    if (fault_in_report)    /* the nested-crash check: non-canonical, #GP */
        (void)*(volatile uint64_t *)0x8000000000000000ull;
    /* What led here: uptime, process, memory, the last log lines. */
    crash_report_context();
    kprintf_unlocked("\nSystem halted. Tip: on Linux/WSL, `addr2line -e build/kernel.elf ADDRESS`\n"
                     "shows the source line for an address in the stack trace.\n");
    kprintf_unlocked("%s\n", CRASH_REPORT_END);

    /* When running the automated tests, a panic means the tests failed:
     * tell QEMU to exit right away instead of waiting for the timeout. */
    ktest_report_panic();
    __atomic_store_n(&panic_report_done, true, __ATOMIC_RELEASE);

    cpu_halt_forever();
}

void panic(const char *format, ...)
{
    panic_begin();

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
