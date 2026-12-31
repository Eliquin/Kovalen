/*
 * ec_sim_serial.c - the end-to-end tests' way to drive the simulated EC
 * (drivers/acpi/ec_sim.h) while the desktop runs: lines on the SECOND
 * serial port (COM2), read by a kernel thread. ONLY IN THE TEST KERNEL.
 *
 * WHY
 * tests/battery-test.sh, tests/classic-shots.sh and tests/sysmon-shots.sh
 * change the test SSDT's battery, charger and lid while they take
 * pictures of the desktop. They used to type `battery simulate ...` in a
 * Terminal, which ran the kernel shell; Terminals run kosh now (a user
 * program), and `battery simulate` drives a kernel test fixture that no
 * system call reaches, on purpose. The kernel's own console is behind the
 * desktop, with no way to it while the desktop runs. So the test kernel
 * listens on COM2 instead: QEMU connects it to a socket the test script
 * writes to (console-drive.py's `serial` step).
 *
 * NOT IN ANY OTHER KERNEL
 * The body below is compiled only with -DKOVALEN_TEST_SIM=1, which only
 * the GNUmakefile's build/sim/kernel.elf (build/kovalen-sim.iso, never
 * signed) passes. Every other kernel - the development kernel, the
 * ktest kernel and the release kernel - gets the empty
 * ec_sim_serial_start() at the end of this file: no thread, no port read,
 * no new way in. `make check-sim-hook` checks it: the strings of the
 * thread are in build/sim/kernel.elf and in neither build/kernel.elf nor
 * the release kernel.
 *
 * Even in the test kernel it accepts one thing: `battery simulate ARGS`
 * (battery_cmds.c's own parser), which works only with the test SSDT
 * (ec_sim_attach refuses -ENOENT on real firmware). Anything else on the
 * line is refused and logged.
 */
#include "drivers/acpi/ec_sim_serial.h"

#if defined(KOVALEN_TEST_SIM) && KOVALEN_TEST_SIM

#include "shell/battery_cmds.h"
#include "arch/x86_64/io.h"
#include "sched/thread.h"
#include "lib/klog.h"
#include "lib/string.h"

#define COM2            0x2F8
#define REG_DATA        0
#define REG_IRQ_ENABLE  1
#define REG_FIFO_CTRL   2
#define REG_LINE_CTRL   3
#define REG_MODEM_CTRL  4
#define REG_LINE_STATUS 5
#define REG_SCRATCH     7
#define LSR_DATA_READY  0x01
#define LINE_MAX        96
#define POLL_MS         20
#define PREFIX          "battery simulate"

/* A UART at COM2? (QEMU gives one with a second -serial; the scratch
 * register keeps what is written to it.) */
static bool com2_present(void)
{
    outb(COM2 + REG_SCRATCH, 0xA5);
    if (inb(COM2 + REG_SCRATCH) != 0xA5)
        return false;
    outb(COM2 + REG_SCRATCH, 0x5A);
    return inb(COM2 + REG_SCRATCH) == 0x5A;
}

static void run_line(char *line)
{
    size_t n = strlen(line);
    while (n > 0 && line[n - 1] == ' ')
        line[--n] = '\0';
    if (n == 0)
        return;
    size_t p = sizeof PREFIX - 1;
    if (strncmp(line, PREFIX, p) != 0 || (line[p] != ' ' && line[p] != '\0')) {
        klog_warn("Test serial input: refused \"%s\" (only '" PREFIX " ...')", line);
        return;
    }
    klog_info("Test serial input: %s", line);
    battery_simulate(line + p);
}

static int reader_main(void *argument)
{
    (void)argument;
    char line[LINE_MAX];
    size_t len = 0;
    bool too_long = false;
    for (;;) {
        while (inb(COM2 + REG_LINE_STATUS) & LSR_DATA_READY) {
            char c = (char)inb(COM2 + REG_DATA);
            if (c == '\n' || c == '\r') {
                line[len] = '\0';
                if (too_long)
                    klog_warn("Test serial input: a line longer than %d bytes refused",
                              LINE_MAX - 1);
                else
                    run_line(line);
                len = 0;
                too_long = false;
            } else if (c < ' ' || c > '~') {
                too_long = true;        /* not text: the line is refused */
            } else if (len + 1 < LINE_MAX) {
                line[len++] = c;
            } else {
                too_long = true;
            }
        }
        thread_sleep_ms(POLL_MS);
    }
    return 0;
}

void ec_sim_serial_start(void)
{
    if (!com2_present()) {
        klog_info("Test serial input: no COM2 port; the simulated EC is driven only from "
                  "the console");
        return;
    }
    outb(COM2 + REG_IRQ_ENABLE, 0x00);  /* polled: no interrupt */
    outb(COM2 + REG_LINE_CTRL, 0x80);   /* divisor 1: 115200 baud */
    outb(COM2 + REG_DATA, 0x01);
    outb(COM2 + REG_IRQ_ENABLE, 0x00);
    outb(COM2 + REG_LINE_CTRL, 0x03);   /* 8 bits, no parity, one stop bit */
    outb(COM2 + REG_FIFO_CTRL, 0x07);   /* FIFO on and cleared */
    outb(COM2 + REG_MODEM_CTRL, 0x03);
    struct thread *t = thread_create("test serial input", reader_main, NULL);
    if (t == NULL) {
        klog_warn("Test serial input: no memory for its thread; not listening");
        return;
    }
    thread_detach(t);
    klog_info("Test serial input: listening on COM2 for '" PREFIX " ...' (test kernel only)");
}

#else

void ec_sim_serial_start(void)
{
}

#endif
