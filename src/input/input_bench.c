/*
 * input_bench.c - what one input event costs (G8b, before and after the
 * input hardening): suite "input" (`make bench KBENCH=input`).
 *
 *   key_to_grabber        a key press and release reported by a driver and
 *                         queued for a program holding the input, then read
 *                         back (input_report_key + input_read): the path
 *                         every keystroke takes to the desktop
 *   motion_to_grabber     a pointer movement queued and read back: the
 *                         path a mouse takes, 100s of times a second
 *   motion_coalesced      a movement merged into one still waiting (the
 *                         queue's coalescing; the reader is slow)
 *   key_to_console        a key press and release into the text console's
 *                         buffer, then read back (tty_read)
 *   state_for             input_get_state_for (SYS_INPUT_STATE) as the
 *                         holder of the input
 *   scancode_decode       one PS/2 byte decoded (a mix of plain, E0 and
 *                         Pause sequences)
 *   key_to_grabber_64_pollers
 *                         key_to_grabber while 64 threads sleep in
 *                         poll_wait on objects of their own (other
 *                         programs waiting on their windows' ports): what
 *                         each event's poll_notify pays for sleepers it
 *                         doesn't wake (G8b P1)
 *
 * The suite runs with nobody else holding the input (it takes it itself)
 * and puts everything back as it was at the end.
 */
#include "test/kbench.h"
#include "input/input.h"
#include "input/tty.h"
#include "input/scancode.h"
#include "drivers/keyboard.h"
#include "drivers/timer.h"
#include "sched/poll.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"

static struct input_client *bench_client;

static void drain(void)
{
    struct input_event events[16];
    while (input_read(bench_client, events, 16, 0, false) > 0)
        ;
}

static void key_to_grabber(void *arg, uint64_t n)
{
    (void)arg;
    struct input_event e[4];
    for (uint64_t i = 0; i < n; i++) {
        input_report_key(KEY_F9, true);
        input_report_key(KEY_F9, false);
        (void)input_read(bench_client, e, 4, 0, false);
    }
}

static void motion_to_grabber(void *arg, uint64_t n)
{
    (void)arg;
    struct input_event e[4];
    for (uint64_t i = 0; i < n; i++) {
        input_report_motion(1, (i & 1) ? 1 : -1, 0, 0, 0);
        (void)input_read(bench_client, e, 4, 0, false);
    }
}

static void motion_coalesced(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        input_report_motion(1, (i & 1) ? 1 : -1, 0, 0, 0);
    drain();
}

static void key_to_console(void *arg, uint64_t n)
{
    (void)arg;
    char text[8];
    for (uint64_t i = 0; i < n; i++) {
        input_report_key(KEY_A, true);
        input_report_key(KEY_A, false);
        (void)tty_read_until(text, sizeof text, false, 0);
    }
}

static void state_for(void *arg, uint64_t n)
{
    struct input_state *s = arg;
    for (uint64_t i = 0; i < n; i++)
        input_get_state_for(s, 0, true);
}

static void decode_bytes(void *arg, uint64_t n)
{
    (void)arg;
    static const uint8_t stream[] = {
        0x1E, 0x9E, 0xE0, 0x48, 0xE0, 0xC8, 0x2A, 0x10, 0x90, 0xAA,
        0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5, 0x39, 0xB9,
    };
    struct scancode_decoder d;
    scancode_decoder_reset(&d);
    struct key_change out[4];
    for (uint64_t i = 0; i < n; i++)
        (void)scancode_decode(&d, stream[i % sizeof stream], out);
}

/* ------------------------------------------- sleepers in poll_wait -- */

#define POLLERS 64

static volatile bool pollers_stop;
static int pollers_parked;              /* atomic: how many reached their wait */
static uint64_t poller_masks[POLLERS];

/* Sleep in poll_wait on a key of its own until told to stop (a wake-up
 * of everyone, poll_notify(NULL), with pollers_stop set). */
static int poller(void *arg)
{
    uint64_t mask = *(const uint64_t *)arg;
    bool counted = false;
    while (!__atomic_load_n(&pollers_stop, __ATOMIC_ACQUIRE)) {
        uint64_t seen = poll_generation();
        if (!counted) {
            __atomic_add_fetch(&pollers_parked, 1, __ATOMIC_ACQ_REL);
            counted = true;
        }
        (void)poll_wait(seen, mask, WAIT_FOREVER);
    }
    return 0;
}

/* Start POLLERS sleepers whose keys never share the client's bit (a
 * shared bit is a wake-up, not the cost measured here). False if one
 * could not be started (the ones that were are stopped again). */
static bool pollers_start(struct thread **threads, const void *client_key)
{
    uint64_t avoid = poll_mask(client_key);
    pollers_stop = false;
    __atomic_store_n(&pollers_parked, 0, __ATOMIC_RELEASE);
    unsigned started = 0;
    for (unsigned i = 0; i < POLLERS; i++) {
        uint64_t bit = 1ull << (i % 64);
        poller_masks[i] = bit == avoid ? avoid << 1 | avoid >> 63 : bit;
        threads[i] = thread_create("kbench poller", poller, &poller_masks[i]);
        if (threads[i] == NULL)
            break;
        started++;
    }
    if (started < POLLERS) {
        __atomic_store_n(&pollers_stop, true, __ATOMIC_RELEASE);
        poll_notify(NULL);
        for (unsigned i = 0; i < started; i++)
            thread_join(threads[i]);
        return false;
    }
    /* Wait (at most 2 s) until they all went to sleep at least once. */
    uint64_t until = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&pollers_parked, __ATOMIC_ACQUIRE) < POLLERS &&
           timer_uptime_ms() < until)
        thread_yield();
    return true;
}

static void pollers_stop_all(struct thread **threads)
{
    __atomic_store_n(&pollers_stop, true, __ATOMIC_RELEASE);
    poll_notify(NULL);
    for (unsigned i = 0; i < POLLERS; i++)
        thread_join(threads[i]);
}

KBENCH(input)
{
    bench_client = kzalloc(sizeof *bench_client);
    struct input_state *s = kmalloc(sizeof *s);
    if (bench_client == NULL || s == NULL) {
        kfree(bench_client);
        kfree(s);
        return;
    }
    input_client_init(bench_client, "kbench");
    if (input_grab(bench_client) == 0) {
        kbench_time(kb, "key_to_grabber", key_to_grabber, NULL);
        kbench_time(kb, "motion_to_grabber", motion_to_grabber, NULL);
        kbench_time(kb, "motion_coalesced", motion_coalesced, NULL);
        drain();
        kbench_time(kb, "state_for", state_for, s);
        struct thread **threads = kmalloc(POLLERS * sizeof *threads);
        if (threads != NULL && pollers_start(threads, bench_client)) {
            kbench_time(kb, "key_to_grabber_64_pollers", key_to_grabber, NULL);
            pollers_stop_all(threads);
        } else {
            kbench_fail(kb, "could not start %d poll_wait sleepers", POLLERS);
        }
        kfree(threads);
        drain();
        input_release(bench_client);
    }
    tty_discard_input();
    kbench_time(kb, "key_to_console", key_to_console, NULL);
    tty_discard_input();
    kbench_time(kb, "scancode_decode", decode_bytes, NULL);
    input_reset_state();
    kfree(s);
    kfree(bench_client);
}
