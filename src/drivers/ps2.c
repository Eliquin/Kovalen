/*
 * ps2.c - the PS/2 controller ("8042").
 *
 * THE HARDWARE
 * Since the IBM PC/AT (1984), keyboards and mice have been attached to a
 * small controller chip, the Intel 8042 or something pretending to be one.
 * VMware and QEMU emulate it, and on real PCs the firmware fakes it for
 * USB keyboards. The CPU talks to it through two I/O ports:
 *
 *   0x60  data      read: a byte from a device (or a controller answer)
 *                   write: a byte for a device (or a command's argument)
 *   0x64  status    read: bit 0 = a byte waits in 0x60 for us
 *                         bit 1 = the controller is still busy with the
 *                                 last byte we wrote; don't write yet
 *                         bit 5 = the waiting byte came from the mouse
 *         command   write: a command for the CONTROLLER itself
 *
 * The controller has a "configuration byte" (commands 0x20 read, 0x60
 * write) with, among others:
 *   bit 0  raise IRQ 1 when the keyboard sent a byte
 *   bit 1  raise IRQ 12 when the mouse sent a byte
 *   bit 4  keyboard clock OFF          bit 5  mouse clock OFF
 *   bit 6  translate the keyboard's scancode set 2 to set 1
 *
 * Writing to the MOUSE takes two steps: command 0xD4 ("the next data
 * byte is for port 2"), then the byte.
 *
 * ROBUSTNESS
 * Every wait has a time limit: a missing or broken device must never hang
 * the boot. A port that fails its test is treated as absent. And there is
 * a nasty trap: if a byte arrives while the interrupts are still off, it
 * sits in the controller, which then sends NOTHING more (it only has room
 * for one byte). ps2_start() therefore checks for such a byte after
 * enabling the interrupts and hands it over itself.
 *
 * A STUCK CONTROLLER. Reading the data port empties the controller's
 * buffer. One that keeps "output full" set with the same byte read after
 * read (broken firmware emulation, a dying chip) raises its interrupt
 * for ever, and every read hands the keyboard the same phantom key. After
 * STUCK_READS such reads in a row the controller is declared stuck: both
 * its interrupts are masked, the log says so once, and its bytes are no
 * longer passed on. (A real stream never comes close: QEMU's queue holds
 * 16 bytes, a mouse packet repeats a byte three times at most.)
 *
 * ... AND ITS RECOVERY (K1072). The verdict used to be for good: one bad
 * moment of the firmware's emulation (an embedded controller busy with a
 * battery event, a glitch at resume) left the PS/2 keyboard and touchpad
 * dead until the next boot. Now a kernel thread ("ps2 recovery", asleep
 * until a verdict) waits a back-off - 1, 2, 4, 8, 16 s - and then empties
 * the controller's buffer with both interrupts still masked. If "output
 * full" is gone, the controller is quiet again: the counters start
 * afresh, its interrupts are unmasked and the log says so. If not, the
 * next, longer wait. Every look counts against the episode, a successful
 * one too: after PS2_RECOVERY_TRIES looks it gives up for good and says
 * so (bounded: at most five looks, about 31 s of waiting, per episode). A
 * controller that sticks again within PS2_RECOVERY_EPISODE_MS of a
 * recovery continues the same episode - its looks are not given back, and
 * the next wait is longer - so one that flaps recovers at most five times
 * and then stays off, instead of passing phantom bytes on for ever.
 */
#include "drivers/ps2.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/errno.h"

#define DATA_PORT    0x60
#define STATUS_PORT  0x64
#define COMMAND_PORT 0x64

#define STATUS_OUTPUT_FULL 0x01
#define STATUS_INPUT_FULL  0x02
#define STATUS_AUX_DATA    0x20

#define CMD_READ_CONFIG    0x20
#define CMD_WRITE_CONFIG   0x60
#define CMD_DISABLE_PORT2  0xA7
#define CMD_ENABLE_PORT2   0xA8
#define CMD_TEST_PORT2     0xA9
#define CMD_SELF_TEST      0xAA
#define CMD_TEST_PORT1     0xAB
#define CMD_DISABLE_PORT1  0xAD
#define CMD_ENABLE_PORT1   0xAE
#define CMD_WRITE_PORT1_OUTPUT 0xD2   /* the next byte "came from" port 1 */
#define CMD_WRITE_PORT2_OUTPUT 0xD3   /* ... from port 2                   */
#define CMD_WRITE_PORT2    0xD4

#define CONFIG_IRQ1        0x01
#define CONFIG_IRQ12       0x02
#define CONFIG_CLOCK1_OFF  0x10
#define CONFIG_CLOCK2_OFF  0x20
#define CONFIG_TRANSLATE   0x40

#define SELF_TEST_OK       0x55
#define PORT_TEST_OK       0x00

/* How long the controller gets for one byte. Generous: emulators can be
 * slow while the host is busy. */
#define CONTROLLER_TIMEOUT_MS 50
/* With interrupts off (interrupt handlers, early boot) the clock doesn't
 * move, so waits also count status reads. Each is an I/O port access of
 * about a microsecond on real hardware (slower, if anything, under a
 * hypervisor), so this caps a wait at roughly CONTROLLER_TIMEOUT_MS. */
#define SPIN_LIMIT            50000
/* The longest a whole command - send, retries, stray bytes - may take. */
#define COMMAND_DEADLINE_MS   1000
#define CONFIG_RESERVED    0x88     /* bits 3 and 7: always 0 */

#define STUCK_READS        64
/* A STUCK CONTROLLER ... AND ITS RECOVERY: tries per episode, the first
 * wait (doubled each try), and how long after a recovery a new verdict
 * still belongs to the same episode. */
#define PS2_RECOVERY_TRIES       5u
#define PS2_RECOVERY_FIRST_MS    1000u
#define PS2_RECOVERY_EPISODE_MS  60000u

/* The two I/O ports, through functions the tests can replace
 * (ps2_test_use_ports): a stuck controller can't be made in QEMU. */
static uint8_t real_in(uint16_t port) { return inb(port); }
static void real_out(uint16_t port, uint8_t value) { outb(port, value); }
static uint8_t (*port_in)(uint16_t port) = real_in;
static void (*port_out)(uint16_t port, uint8_t value) = real_out;

static bool controller_ok;
static bool port_present[3];
static bool port_on[3];
static void (*handlers[3])(uint8_t byte);

/* Serialises everything that writes to the controller, including the
 * keyboard's LED updates from its interrupt handler. */
static struct spinlock ps2_lock = SPINLOCK_INIT("ps2");

/* ----------------------------------------------------- low level -- */

static bool wait_input_empty(void)
{
    uint64_t deadline = timer_uptime_ms() + CONTROLLER_TIMEOUT_MS;
    for (uint32_t spins = 0;; spins++) {
        if ((port_in(STATUS_PORT) & STATUS_INPUT_FULL) == 0)
            return true;
        /* Before the timer runs, or with interrupts off, the clock
         * doesn't move; the spin count still ends the wait. */
        if (timer_uptime_ms() > deadline || spins > SPIN_LIMIT)
            return false;
        cpu_relax();
    }
}

static bool wait_output_full(uint32_t timeout_ms)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    /* The spin cap matters with interrupts off, where the clock stands
     * still and the deadline alone would never pass. */
    uint64_t spin_limit = (uint64_t)SPIN_LIMIT * (timeout_ms / CONTROLLER_TIMEOUT_MS + 1);
    for (uint64_t spins = 0;; spins++) {
        if (port_in(STATUS_PORT) & STATUS_OUTPUT_FULL)
            return true;
        if (timer_uptime_ms() > deadline || spins > spin_limit)
            return false;
        cpu_relax();
    }
}

static bool controller_command(uint8_t command)
{
    if (!wait_input_empty())
        return false;
    port_out(COMMAND_PORT, command);
    return true;
}

static bool controller_write_data(uint8_t value)
{
    if (!wait_input_empty())
        return false;
    port_out(DATA_PORT, value);
    return true;
}

/* A controller command that answers with a byte: the byte or -1. */
static int controller_query(uint8_t command)
{
    if (!controller_command(command))
        return -1;
    if (!wait_output_full(CONTROLLER_TIMEOUT_MS))
        return -1;
    return port_in(DATA_PORT);
}

static void drain_output(void)
{
    for (int i = 0; i < 64 && (port_in(STATUS_PORT) & STATUS_OUTPUT_FULL); i++)
        (void)port_in(DATA_PORT);
}

static int read_config(void)
{
    return controller_query(CMD_READ_CONFIG);
}

static bool write_config(uint8_t config)
{
    return controller_command(CMD_WRITE_CONFIG) && controller_write_data(config);
}

/* --------------------------------------------------------- setup -- */

bool ps2_init(void)
{
    /* With no controller, the ports read as all ones ("floating bus"). */
    if (port_in(STATUS_PORT) == 0xFF)
        return false;                   /* the caller reports it */

    /* 1. Silence both devices and throw away anything already waiting. */
    controller_command(CMD_DISABLE_PORT1);
    controller_command(CMD_DISABLE_PORT2);
    drain_output();

    /* 2. No interrupts while we set things up; keep translation on (our
     *    scancode decoder speaks set 1). */
    int config = read_config();
    if (config < 0) {
        klog_warn("PS/2: the controller does not answer");
        return false;
    }
    config &= ~(CONFIG_IRQ1 | CONFIG_IRQ12);
    config |= CONFIG_TRANSLATE;
    bool maybe_two_ports = (config & CONFIG_CLOCK2_OFF) != 0;
    write_config((uint8_t)config);

    /* 3. The controller's self test. Some controllers reset their
     *    configuration while testing, so write it again afterwards. */
    if (controller_query(CMD_SELF_TEST) != SELF_TEST_OK) {
        klog_warn("PS/2: controller self test failed");
        return false;
    }
    write_config((uint8_t)config);

    /* 4. Is there a second (mouse) port? Enabling it must clear the
     *    "mouse clock off" bit. */
    bool two_ports = false;
    if (maybe_two_ports) {
        controller_command(CMD_ENABLE_PORT2);
        int check = read_config();
        two_ports = check >= 0 && (check & CONFIG_CLOCK2_OFF) == 0;
        controller_command(CMD_DISABLE_PORT2);
        drain_output();
    }

    /* 5. Test the ports' wiring. */
    port_present[PS2_KEYBOARD] = controller_query(CMD_TEST_PORT1) == PORT_TEST_OK;
    if (two_ports)
        port_present[PS2_MOUSE] = controller_query(CMD_TEST_PORT2) == PORT_TEST_OK;
    drain_output();

    controller_ok = port_present[PS2_KEYBOARD] || port_present[PS2_MOUSE];
    if (!controller_ok)
        klog_warn("PS/2: neither port works");
    return controller_ok;
}

bool ps2_port_exists(int port)
{
    return controller_ok && (port == PS2_KEYBOARD || port == PS2_MOUSE) &&
           port_present[port];
}

void ps2_port_enable(int port, bool on)
{
    if (!ps2_port_exists(port))
        return;
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    if (port == PS2_KEYBOARD)
        controller_command(on ? CMD_ENABLE_PORT1 : CMD_DISABLE_PORT1);
    else
        controller_command(on ? CMD_ENABLE_PORT2 : CMD_DISABLE_PORT2);
    port_on[port] = on;
    spin_unlock_irqrestore(&ps2_lock, flags);
}

/* ------------------------------------------------------- polling -- */

static bool send_locked(int port, uint8_t byte)
{
    if (port == PS2_MOUSE && !controller_command(CMD_WRITE_PORT2))
        return false;
    return controller_write_data(byte);
}

int ps2_send(int port, uint8_t byte)
{
    if (!ps2_port_exists(port))
        return -ENODEV;
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    bool ok = send_locked(port, byte);
    spin_unlock_irqrestore(&ps2_lock, flags);
    return ok ? 0 : -ETIMEDOUT;
}

int ps2_receive(int port, uint32_t timeout_ms)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    /* A spin cap as in wait_output_full: with interrupts off (or before
     * the timer runs) the clock stands still and the deadline never
     * comes. Bytes for the other device count as spins too, so a device
     * that keeps talking can't hold us here either. */
    uint64_t spin_limit = (uint64_t)SPIN_LIMIT * (timeout_ms / CONTROLLER_TIMEOUT_MS + 1);
    for (uint64_t spins = 0;; spins++) {
        if (timer_uptime_ms() > deadline || spins > spin_limit)
            return -ETIMEDOUT;
        uint8_t status = port_in(STATUS_PORT);
        if (status & STATUS_OUTPUT_FULL) {
            uint8_t byte = port_in(DATA_PORT);
            /* With both ports on, a byte from the other device (a key
             * pressed while the mouse starts up) is not our answer.
             * Bit 5 tells them apart. */
            bool from_mouse = (status & STATUS_AUX_DATA) != 0;
            bool both_on = port_on[PS2_KEYBOARD] && port_on[PS2_MOUSE];
            if (!both_on || from_mouse == (port == PS2_MOUSE))
                return byte;
            continue;
        }
        cpu_relax();
    }
}

int ps2_command(int port, uint8_t byte)
{
    /* One deadline for the whole exchange: a device that keeps sending
     * other bytes (a mouse still streaming movement) would otherwise keep
     * the "skip stray bytes" loop below going forever. */
    uint64_t deadline = timer_uptime_ms() + COMMAND_DEADLINE_MS;
    for (int attempt = 0; attempt < 3; attempt++) {
        int err = ps2_send(port, byte);
        if (err < 0)
            return err;
        /* Some devices take a while (a mouse reset answers only after
         * its self test); the caller then waits for the rest. */
        for (unsigned strays = 0;; strays++) {
            if (timer_uptime_ms() > deadline || strays > 256)
                return -ETIMEDOUT;
            int reply = ps2_receive(port, 250);
            if (reply < 0)
                return reply;
            if (reply == PS2_ACK)
                return 0;
            if (reply == PS2_RESEND)
                break;                  /* try again */
            /* Anything else: a stray byte (e.g. a movement report from
             * a mouse that is still streaming); keep waiting. */
        }
    }
    return -EIO;
}

int ps2_command_arg(int port, uint8_t byte, uint8_t argument)
{
    int err = ps2_command(port, byte);
    return err < 0 ? err : ps2_command(port, argument);
}

/* ---------------------------------------------------- interrupts -- */

static void dispatch(int port, uint8_t byte)
{
    if (handlers[port] != NULL)
        handlers[port](byte);
}

/*
 * Both interrupts read the same data port, and the byte waiting there is
 * not necessarily from the device whose interrupt fired: with keyboard
 * and mouse active at once, IRQ 1 can find a mouse byte (the two raced,
 * or the IRQ 12 was still masked). The status register says whose byte
 * it is (AUX = mouse); route by that, never by the interrupt number -
 * a mouse byte fed to the keyboard decoder becomes a phantom keypress,
 * and a lost one desynchronises the mouse's 3-byte packets.
 */
/*
 * `stuck` is set by the interrupt handler and cleared by the recovery
 * thread (on any CPU), so it is atomic. stuck_reads and last_byte belong
 * to the handler while the controller is not stuck, and to the recovery
 * (both interrupts masked) while it is: never to both at once.
 */
static bool stuck;                  /* A STUCK CONTROLLER (atomic)       */
static unsigned stuck_reads;        /* same byte, still full, in a row   */
static uint8_t last_byte;
/* Which legacy interrupts ps2_start unmasked: the ones a recovery gives
 * back. */
static bool irq_used[3];

/* ... AND ITS RECOVERY (the top). Under recovery_lock, taken with
 * interrupts off (the handler marks a verdict under it too). */
static struct spinlock recovery_lock = SPINLOCK_INIT("ps2 recovery");
static struct wait_queue recovery_queue = WAIT_QUEUE_INIT(recovery_queue, "ps2 recovery");
static unsigned recovery_tries;     /* looks in this episode, recoveries too */
static bool recovery_given_up;      /* PS2_RECOVERY_TRIES failed: for good */
static bool recovery_waiting;       /* a verdict the thread hasn't taken */
static uint64_t recovered_at_ms;    /* the last recovery (0: none)       */
static uint64_t recoveries;         /* since boot (ps2_recoveries)       */
static uint64_t episode;            /* bumped when an episode starts afresh */

static inline bool is_stuck(void)
{
    return __atomic_load_n(&stuck, __ATOMIC_ACQUIRE);
}

/* A STUCK CONTROLLER (the top): mask both interrupts, say it once, and
 * wake the recovery thread. Interrupt context. */
static void controller_stuck(uint8_t byte)
{
    __atomic_store_n(&stuck, true, __ATOMIC_RELEASE);
    pic_mask(1);
    pic_mask(12);
    spin_lock(&recovery_lock);          /* interrupts are off already */
    uint64_t now = timer_uptime_ms();
    /* Long quiet since the last recovery: a new episode, a full set of
     * tries. Soon after one: the same episode goes on. */
    if (recovered_at_ms == 0 || now - recovered_at_ms >= PS2_RECOVERY_EPISODE_MS) {
        recovery_tries = 0;
        episode++;                      /* a back-off still running is stale */
    }
    bool retry = !recovery_given_up && recovery_tries < PS2_RECOVERY_TRIES;
    unsigned wait_ms = retry ? PS2_RECOVERY_FIRST_MS << recovery_tries : 0;
    if (retry)
        recovery_waiting = true;
    else
        recovery_given_up = true;       /* the episode's looks are used up */
    spin_unlock(&recovery_lock);
    if (retry) {
        wait_queue_wake_all(&recovery_queue);
        klog_warn("PS/2: the controller keeps reporting byte 0x%02x without end; its "
                  "interrupts are off (keyboard and mouse on PS/2 stop) - trying again "
                  "in %u ms", byte, wait_ms);
    } else {
        klog_warn("PS/2: the controller keeps reporting byte 0x%02x without end; its "
                  "interrupts are off for good (keyboard and mouse on PS/2 stop working)",
                  byte);
    }
}

/*
 * One look (... AND ITS RECOVERY): empty the buffer with both interrupts
 * masked; quiet afterwards means recovered - counters afresh, interrupts
 * back. Returns true when recovered. Only while stuck; serialised with
 * every other controller access by ps2_lock.
 */
static bool recovery_attempt(void)
{
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    bool recovered;
    if (!is_stuck()) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return true;                    /* nothing to recover (no try used) */
    }
    if (ps2_recovery_given_up()) {      /* (recovery_lock inside ps2_lock: only here) */
        spin_unlock_irqrestore(&ps2_lock, flags);
        return false;                   /* stuck for good: no more looks */
    }
    drain_output();
    recovered = (port_in(STATUS_PORT) & STATUS_OUTPUT_FULL) == 0;
    if (recovered) {
        stuck_reads = 0;
        last_byte = 0;
        __atomic_store_n(&stuck, false, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&ps2_lock, flags);

    flags = spin_lock_irqsave(&recovery_lock);
    unsigned tries;
    bool give_up = false;
    if (recovered) {
        recovered_at_ms = timer_uptime_ms() | 1;    /* 0 means "never" */
        recoveries++;
        recovery_waiting = false;
        /* A recovery uses one of the episode's looks too: a controller
         * that sticks again soon after (the same episode) has fewer left,
         * so one that flaps ends stuck for good after PS2_RECOVERY_TRIES
         * looks in all - not an endless cycle of up to 63 phantom bytes
         * and two log lines each time (fresh review of K1072). */
        tries = ++recovery_tries;
    } else {
        tries = ++recovery_tries;
        if (recovery_tries >= PS2_RECOVERY_TRIES) {
            recovery_given_up = true;
            recovery_waiting = false;
            give_up = true;
        }
    }
    spin_unlock_irqrestore(&recovery_lock, flags);

    if (recovered) {
        if (irq_used[PS2_KEYBOARD])
            pic_unmask(1);
        if (irq_used[PS2_MOUSE])
            pic_unmask(12);
        klog_info("PS/2: the controller is quiet again (try %u of %u); keyboard and mouse "
                  "on PS/2 work again", tries, PS2_RECOVERY_TRIES);
    } else if (give_up) {
        klog_warn("PS/2: the controller still reports without end after %u tries; its "
                  "interrupts stay off for good (keyboard and mouse on PS/2 stop working "
                  "until the next boot)", PS2_RECOVERY_TRIES);
    }
    return recovered;
}

/* The recovery thread: asleep until a verdict, then the back-off and a
 * look, as often as the episode allows. */
static int recovery_thread(void *unused)
{
    (void)unused;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&recovery_lock);
        /* Idle (K509): a verdict may never come; the watchdog's
         * hung-thread check must leave it out. */
        while (!recovery_waiting)
            wait_queue_wait_idle(&recovery_queue, &recovery_lock, WAIT_FOREVER);
        unsigned tries = recovery_tries;
        uint64_t mine = episode;
        /* The back-off, as a wait a new episode (or ps2_test_unstick)
         * cuts short: before, a plain sleep of up to 16 s left over from
         * an earlier episode held back the first look of the next one
         * (the full make test of 31 December 2026, no-AML run). */
        uint64_t until = timer_deadline_ms(PS2_RECOVERY_FIRST_MS <<
                                           (tries < PS2_RECOVERY_TRIES ? tries : 0));
        while (episode == mine && timer_ticks() < until)
            wait_queue_wait_idle(&recovery_queue, &recovery_lock, until);
        bool stale = episode != mine;
        spin_unlock_irqrestore(&recovery_lock, flags);
        if (stale)
            continue;                   /* start the new episode's back-off */
        if (!is_stuck()) {
            /* Unstuck meanwhile (a test's ps2_test_unstick): nothing to do. */
            flags = spin_lock_irqsave(&recovery_lock);
            recovery_waiting = false;
            spin_unlock_irqrestore(&recovery_lock, flags);
            continue;
        }
        (void)recovery_attempt();
    }
    return 0;
}

static void irq_read(void)
{
    if (is_stuck())
        return;
    uint8_t status = port_in(STATUS_PORT);
    if (!(status & STATUS_OUTPUT_FULL))
        return;
    uint8_t byte = port_in(DATA_PORT);
    if ((port_in(STATUS_PORT) & STATUS_OUTPUT_FULL) && byte == last_byte) {
        if (++stuck_reads >= STUCK_READS) {
            controller_stuck(byte);
            return;
        }
    } else {
        stuck_reads = 0;
    }
    last_byte = byte;
    dispatch((status & STATUS_AUX_DATA) ? PS2_MOUSE : PS2_KEYBOARD, byte);
}

static void irq1(struct interrupt_frame *frame)
{
    (void)frame;
    irq_read();
}

static void irq12(struct interrupt_frame *frame)
{
    (void)frame;
    irq_read();
}

void ps2_set_handler(int port, void (*handler)(uint8_t byte))
{
    if (port == PS2_KEYBOARD || port == PS2_MOUSE)
        handlers[port] = handler;
}

void ps2_start(void)
{
    if (!controller_ok)
        return;
    bool keyboard = handlers[PS2_KEYBOARD] != NULL && port_present[PS2_KEYBOARD];
    bool mouse = handlers[PS2_MOUSE] != NULL && port_present[PS2_MOUSE];

    if (keyboard)
        irq_register(1, irq1);
    if (mouse)
        irq_register(12, irq12);
    irq_used[PS2_KEYBOARD] = keyboard;
    irq_used[PS2_MOUSE] = mouse;
    /* A STUCK CONTROLLER ... AND ITS RECOVERY: its thread, asleep until a
     * verdict. Without one the verdict stays for good, as before - said
     * now, not when it happens. */
    if (keyboard || mouse) {
        struct thread *t = thread_create("ps2 recovery", recovery_thread, NULL);
        if (t != NULL)
            thread_detach(t);
        else
            klog_warn("PS/2: no thread to recover a stuck controller; one would stay off "
                      "until the next boot");
    }

    uint64_t flags = irq_save();
    spin_lock(&ps2_lock);
    /* Read-modify-write the configuration with both devices silent, so
     * that no device byte can be mistaken for the controller's answer. */
    controller_command(CMD_DISABLE_PORT1);
    controller_command(CMD_DISABLE_PORT2);
    /* A key pressed (or the mouse moved) just before the ports went off
     * may still sit in the output buffer; reading the configuration now
     * would return THAT byte, and writing it back would program the
     * controller with garbage. Empty the buffer first, and accept only a
     * value whose always-zero bits are zero. */
    drain_output();
    int config = read_config();
    if (config >= 0 && (config & CONFIG_RESERVED)) {
        drain_output();
        config = read_config();
    }
    if (config >= 0 && (config & CONFIG_RESERVED)) {
        klog_warn("PS/2: implausible configuration byte 0x%x; not changing it", config);
        config = -1;
    }
    if (config >= 0) {
        if (keyboard)
            config = (config | CONFIG_IRQ1) & ~CONFIG_CLOCK1_OFF;
        if (mouse)
            config = (config | CONFIG_IRQ12) & ~CONFIG_CLOCK2_OFF;
        write_config((uint8_t)config);
    }
    if (keyboard)
        controller_command(CMD_ENABLE_PORT1);
    if (mouse)
        controller_command(CMD_ENABLE_PORT2);
    port_on[PS2_KEYBOARD] = keyboard;
    port_on[PS2_MOUSE] = mouse;

    /* The trap described at the top: a byte that arrived in between.
     * Hand it over after dropping the lock (the handler may send), but
     * still with interrupts off, as a real interrupt would. */
    uint8_t status = port_in(STATUS_PORT);
    spin_unlock(&ps2_lock);
    if (status & STATUS_OUTPUT_FULL) {
        uint8_t byte = port_in(DATA_PORT);
        dispatch((status & STATUS_AUX_DATA) ? PS2_MOUSE : PS2_KEYBOARD, byte);
    }
    irq_restore(flags);

    if (keyboard)
        pic_unmask(1);
    if (mouse)
        pic_unmask(12);
}

bool ps2_send_async(int port, uint8_t byte)
{
    if (!ps2_port_exists(port))
        return false;
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    bool ok = send_locked(port, byte);
    spin_unlock_irqrestore(&ps2_lock, flags);
    return ok;
}

/* Not in a release kernel (K1400 review 2 N7; GNUmakefile's
 * RELEASE_VARIANT_SOURCES): ps2_inject could make a key - Ctrl+Alt+Del
 * included - that no person pressed, and the test doors below replace
 * the controller's ports. Only kernel tests and benchmarks call them;
 * tools/check_release_kernel.sh checks they are gone. */
#ifndef KOVALEN_RELEASE
/* How long ps2_inject waits for the byte before it to be read. A byte is
 * read within microseconds of its interrupt; 100 ms only bounds a stuck
 * controller. */
#define INJECT_DRAIN_MS 100u

/*
 * Wait until the controller's output buffer is empty: every byte injected
 * (or sent by the device) before has been read by the interrupt handler.
 * Not under ps2_lock and only with interrupts on, so the handler can run
 * here too (legacy IRQ 1 and 12 come to the boot processor alone). false
 * if it stayed full; with interrupts off nothing can empty it, so true
 * at once (the caller then takes its chance, as before).
 */
static bool wait_output_drained(void)
{
    if (!interrupts_enabled())
        return true;
    uint64_t deadline = timer_uptime_ms() + INJECT_DRAIN_MS;
    while (port_in(STATUS_PORT) & STATUS_OUTPUT_FULL) {
        if (timer_uptime_ms() > deadline)
            return false;
        cpu_relax();
    }
    return true;
}

/*
 * Tests and benchmarks: make the controller deliver `byte` as if the
 * device on `port` had sent it - commands 0xD2 and 0xD3 put it in the
 * output buffer and raise the port's interrupt, so it takes exactly the
 * path a real key or mouse byte takes (QEMU's 8042 and real ones both
 * have them). false if the controller stayed busy.
 *
 * It first waits for the byte before it to be read (K435). A real device
 * never sends into a full buffer - the controller holds its clock - but
 * 0xD2/0xD3 write into it whatever it holds: QEMU's 8042 keeps one
 * pending byte beside the buffer and the next one overwrites it. With
 * several processors the interrupt is handled on the boot processor while
 * a test on another injects back to back, so AA 00 05 00 could arrive as
 * AA 00 and look like a mouse reset.
 */
bool ps2_inject(int port, uint8_t byte)
{
    if (!ps2_port_exists(port))
        return false;
    if (!wait_output_drained())
        return false;
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    bool ok = controller_command(port == PS2_KEYBOARD ? CMD_WRITE_PORT1_OUTPUT
                                                      : CMD_WRITE_PORT2_OUTPUT) &&
              controller_write_data(byte);
    spin_unlock_irqrestore(&ps2_lock, flags);
    return ok;
}

/* ------------------------------------------------------------- tests -- */

void ps2_test_use_ports(uint8_t (*in)(uint16_t port), void (*out)(uint16_t port, uint8_t value))
{
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    port_in = in != NULL ? in : real_in;
    port_out = out != NULL ? out : real_out;
    spin_unlock_irqrestore(&ps2_lock, flags);
}

void ps2_test_interrupt(void)
{
    uint64_t flags = irq_save();        /* as a real interrupt runs */
    irq_read();
    irq_restore(flags);
}

bool ps2_test_stuck(void)
{
    return is_stuck();
}

void ps2_test_unstick(void)
{
    uint64_t flags = spin_lock_irqsave(&ps2_lock);
    bool was = is_stuck();
    stuck_reads = 0;
    last_byte = 0;
    __atomic_store_n(&stuck, false, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&ps2_lock, flags);
    flags = spin_lock_irqsave(&recovery_lock);
    recovery_tries = 0;
    recovery_given_up = false;
    recovery_waiting = false;
    recovered_at_ms = 0;
    episode++;
    wait_queue_wake_all(&recovery_queue);   /* a back-off in progress is stale
                                             * (interrupts are off here) */
    spin_unlock_irqrestore(&recovery_lock, flags);
    if (was && irq_used[PS2_KEYBOARD])
        pic_unmask(1);
    if (was && irq_used[PS2_MOUSE])
        pic_unmask(12);
}

bool ps2_test_recover_now(void)
{
    return recovery_attempt();
}

void ps2_test_start_back_off(unsigned tries)
{
    uint64_t flags = spin_lock_irqsave(&recovery_lock);
    recovery_tries = tries;
    recovery_waiting = true;
    wait_queue_wake_all(&recovery_queue);   /* (interrupts are off here) */
    spin_unlock_irqrestore(&recovery_lock, flags);
}
#endif /* KOVALEN_RELEASE */

bool ps2_recovery_given_up(void)
{
    uint64_t flags = spin_lock_irqsave(&recovery_lock);
    bool given_up = recovery_given_up;
    spin_unlock_irqrestore(&recovery_lock, flags);
    return given_up;
}

uint64_t ps2_recoveries(void)
{
    uint64_t flags = spin_lock_irqsave(&recovery_lock);
    uint64_t n = recoveries;
    spin_unlock_irqrestore(&recovery_lock, flags);
    return n;
}

void (*ps2_handler(int port))(uint8_t byte)
{
    return port == PS2_KEYBOARD || port == PS2_MOUSE ? handlers[port] : NULL;
}
