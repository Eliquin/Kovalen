/*
 * shell.c - a tiny command line, so we can actually USE our kernel.
 *
 * It reads a line from the keyboard, then compares it with the known
 * commands. This is the fun file to experiment in: try adding your own
 * command (see "HOW TO ADD A COMMAND" below).
 */
#include <stdint.h>
#include "shell/shell.h"
#include "kernel.h"
#include "lib/panic.h"
#include "drivers/keyboard.h"
#include "lib/kprintf.h"
#include "drivers/screen.h"
#include "lib/string.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"

#define LINE_MAX 128

/* ---------------------------------------------------------------- commands */

static void cmd_help(const char *args);

static void cmd_clear(const char *args)
{
    (void)args;
    kprintf("\f");             /* form feed: the console clears the screen */
}

static void cmd_echo(const char *args)
{
    kprintf("%s\n", args);
}

static void cmd_uptime(const char *args)
{
    (void)args;
    uint64_t ticks = timer_ticks();
    uint64_t seconds = ticks / TIMER_HZ;
    kprintf("Up for %lu seconds (%lu timer ticks)\n", seconds, ticks);
}

static void cmd_mem(const char *args)
{
    (void)args;
    print_memory_map();
}

static void cmd_info(const char *args)
{
    (void)args;
    kprintf("LearnOS %s - a small x86_64 learning kernel\n", LEARNOS_VERSION);
    kprintf("Screen: %lu x %lu pixels\n", screen_width(), screen_height());
    kprintf("Kernel code is at %p\n", (void *)&cmd_info);
}

/* Wait 3 seconds, so you can see the timer working. */
static void cmd_sleep(const char *args)
{
    (void)args;
    kprintf("Sleeping for 3 seconds...\n");
    timer_sleep_ms(3000);
    kprintf("Awake!\n");
}

/*
 * Deliberately crash, to see the crash reporting in action. Each kind
 * exercises a different part of the error handling:
 *   divide    - a simple CPU exception (divide by zero)
 *   pagefault - reading memory that isn't mapped
 *   stack     - a destroyed stack pointer: the CPU can't even report the
 *               fault, which becomes a DOUBLE FAULT. Without the emergency
 *               stack from the TSS (gdt.c) this would reset the computer.
 *   overflow  - endless recursion: the stack grows down into its GUARD
 *               PAGE (see vmm_alloc), and the report names the cause.
 *   assert    - a failed KASSERT: a kernel bug detected by our own checks
 */
/*
 * Calls itself forever, using 256 bytes of stack per call. The noinline
 * attribute and the asm stop the compiler from turning the recursion into
 * a loop (which would use no stack at all). The compiler also refuses
 * recursion that obviously never ends, so there is an exit it can't rule
 * out: a volatile variable that nothing ever sets.
 */
static volatile bool stop_recursing;

__attribute__((noinline)) static uint64_t recurse_forever(uint64_t depth)
{
    if (stop_recursing)
        return depth;
    volatile uint8_t buffer[256];
    buffer[0] = (uint8_t)depth;
    __asm__ volatile ("" : : "r"(buffer) : "memory");
    return recurse_forever(depth + 1) + buffer[0];
}

static void cmd_crash(const char *args)
{
    if (strcmp(args, "divide") == 0) {
        kprintf("Dividing by zero on purpose...\n");
        /* Assembly, because dividing by zero in C is "undefined behaviour":
         * the compiler might remove it or do something odd. */
        __asm__ volatile ("xor %%ecx, %%ecx\n"
                          "div %%ecx" : : : "eax", "ecx", "edx");
    } else if (strcmp(args, "pagefault") == 0) {
        kprintf("Reading from unmapped address 0x10 on purpose...\n");
        /* The empty asm hides the value from the compiler, which would
         * otherwise (rightly) refuse to compile an obviously bad pointer. */
        uintptr_t address = 0x10;
        __asm__ volatile ("" : "+r"(address));
        volatile uint64_t *bad = (volatile uint64_t *)address;
        (void)*bad;
    } else if (strcmp(args, "stack") == 0) {
        kprintf("Destroying the stack pointer on purpose...\n");
        /* Point rsp at unmapped memory, then use the stack. */
        __asm__ volatile ("xor %%esp, %%esp\n"
                          "push %%rax" : : : "memory");
    } else if (strcmp(args, "overflow") == 0) {
        kprintf("Recursing forever on purpose, until the stack overflows...\n");
        recurse_forever(0);
    } else if (strcmp(args, "assert") == 0) {
        kprintf("Failing an assertion on purpose...\n");
        int two = 2;
        __asm__ volatile ("" : "+r"(two));   /* hide the value from the optimiser */
        KASSERT(two + two == 5);
    } else {
        kprintf("Usage: crash divide | pagefault | stack | overflow | assert\n"
                "Each stops the kernel with an error report.\n");
    }
}

/*
 * Restart the computer. The old keyboard controller can pulse the CPU's
 * reset line - command 0xFE on port 0x64. Strange but true, and it works
 * on almost every PC and virtual machine.
 */
static void cmd_reboot(const char *args)
{
    (void)args;
    kprintf("Rebooting...\n");
    interrupts_disable();
    while (inb(0x64) & 2)       /* wait until the controller is ready */
        ;
    outb(0x64, 0xFE);
    for (;;)
        cpu_halt();
}

/*
 * HOW TO ADD A COMMAND
 *   1. write a function like the ones above:  static void cmd_xyz(const char *args)
 *   2. add a line for it in this table
 * `args` is the text typed after the command name (or "" if none).
 */
struct command {
    const char *name;
    void (*function)(const char *args);
    const char *description;
};

static const struct command commands[] = {
    { "help",   cmd_help,   "show this list" },
    { "clear",  cmd_clear,  "clear the screen" },
    { "echo",   cmd_echo,   "print some text, e.g. 'echo hello'" },
    { "info",   cmd_info,   "show system information" },
    { "mem",    cmd_mem,    "show the memory map and free RAM" },
    { "uptime", cmd_uptime, "time since boot" },
    { "sleep",  cmd_sleep,  "wait 3 seconds using the timer" },
    { "crash",  cmd_crash,  "crash on purpose: divide|pagefault|stack|overflow|assert" },
    { "reboot", cmd_reboot, "restart the computer" },
};

#define COMMAND_COUNT (sizeof(commands) / sizeof(commands[0]))

static void cmd_help(const char *args)
{
    (void)args;
    kprintf("Commands:\n");
    for (unsigned i = 0; i < COMMAND_COUNT; i++)
        kprintf("  %s - %s\n", commands[i].name, commands[i].description);
}

/* ----------------------------------------------------------------- the shell */

/* Read one line of input, showing each character as it is typed. */
static void read_line(char *line)
{
    unsigned length = 0;
    for (;;) {
        char c = keyboard_getc();

        if (c == '\n') {
            kputc('\n');
            line[length] = '\0';
            return;
        }
        if (c == '\b') {
            if (length > 0) {        /* don't delete past the prompt */
                length--;
                kputc('\b');
            }
            continue;
        }
        if (c >= ' ' && length < LINE_MAX - 1) {   /* printable characters only */
            line[length++] = c;
            kputc(c);
        }
    }
}

/* Find and run the command typed in `line`. */
static void execute(char *line)
{
    /* Skip leading spaces. */
    while (*line == ' ')
        line++;
    if (*line == '\0')
        return;                     /* empty line: do nothing */

    /* Split "echo hello world" into name "echo" and args "hello world". */
    char *args = line;
    while (*args && *args != ' ')
        args++;
    if (*args == ' ') {
        *args = '\0';               /* end the name here... */
        args++;                     /* ...and the args start after it */
    }

    for (unsigned i = 0; i < COMMAND_COUNT; i++) {
        if (strcmp(line, commands[i].name) == 0) {
            commands[i].function(args);
            return;
        }
    }
    kprintf("Unknown command '%s'. Type 'help' for a list.\n", line);
}

void shell_run(void)
{
    char line[LINE_MAX];

    kprintf("Type 'help' to see what you can do.\n\n");
    for (;;) {
        screen_set_color(COLOR_GREEN);
        kprintf("learnos> ");
        screen_set_color(COLOR_WHITE);
        read_line(line);
        screen_set_color(COLOR_GRAY);
        execute(line);
    }
}
