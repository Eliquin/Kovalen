/*
 * xhci_test.c - K19: a controller given up during setup gives back its
 * pages only if it never had their addresses.
 *
 * (And, below, G6's recovery from failed and lost commands and from a
 * failing controller, on a pretend controller that answers commands.)
 *
 * Tried on a pretend controller: 8 KiB of RAM as its registers. RAM
 * keeps whatever is written, so a little helper thread plays the part of
 * the reset logic (it clears USBCMD.HCRST once set); "halted" in USBSTS
 * simply stays set, so the controller never runs - given up after it was
 * told where the rings are. (Costs about 100 ms: the driver waits that
 * long for it to start.)
 */
#include <stdint.h>
#include <stdbool.h>
#include "test/ktest.h"
#include "drivers/usb/xhci.h"
#include "mm/dma.h"
#include "mm/kheap.h"
#include "sched/thread.h"

#define FAKE_SIZE       0x2000
#define FAKE_OP         0x20            /* CAPLENGTH */
#define FAKE_RT         0x1000
#define FAKE_DB         0x1800
#define FAKE_USBCMD     (FAKE_OP + 0x00)
#define FAKE_USBSTS     (FAKE_OP + 0x04)
#define FAKE_PAGESIZE   (FAKE_OP + 0x08)
#define FAKE_DCBAAP     (FAKE_OP + 0x30)

static volatile bool resetter_stop;

static int fake_reset_logic(void *argument)
{
    volatile uint32_t *usbcmd = (volatile uint32_t *)((volatile uint8_t *)argument + FAKE_USBCMD);
    while (!resetter_stop) {
        uint32_t v = *usbcmd;
        if (v & 2u)
            *usbcmd = v & ~2u;          /* "reset done" */
        thread_sleep_ms(1);
    }
    return 0;
}

static volatile uint8_t *fake_controller(uint32_t scratchpads)
{
    volatile uint8_t *regs = kzalloc(FAKE_SIZE);
    if (regs == NULL)
        return NULL;
    regs[0x00] = FAKE_OP;                                           /* CAPLENGTH  */
    *(volatile uint32_t *)(regs + 0x04) = 8u | 2u << 24;            /* slots, ports */
    *(volatile uint32_t *)(regs + 0x08) =                           /* scratchpads */
        (scratchpads & 0x1F) << 27 | ((scratchpads >> 5) & 0x1F) << 21;
    *(volatile uint32_t *)(regs + 0x10) = 1;                        /* 64-bit DMA */
    *(volatile uint32_t *)(regs + 0x14) = FAKE_DB;
    *(volatile uint32_t *)(regs + 0x18) = FAKE_RT;
    *(volatile uint32_t *)(regs + FAKE_USBSTS) = 1;                 /* halted     */
    *(volatile uint32_t *)(regs + FAKE_PAGESIZE) = 1;               /* 4 KiB      */
    return regs;
}

static int start_fake(volatile uint8_t *regs, struct xhci_fake_pages *kept)
{
    resetter_stop = false;
    struct thread *t = thread_create("fake xhci reset", fake_reset_logic, (void *)regs);
    if (t == NULL)
        return -1;
    int result = xhci_start_fake(regs, FAKE_SIZE, kept);
    resetter_stop = true;
    thread_join(t);
    return result;
}

KTEST(xhci_given_up_before_its_rings_frees_its_pages)
{
    /* 1023 scratchpad pages (more than one page of addresses holds): it
     * is given up after the device context array and the ring setup
     * began, but before its registers had any address. */
    volatile uint8_t *regs = fake_controller(1023);
    KCHECK(regs != NULL);
    struct dma_stats before, after;
    struct xhci_fake_pages kept;
    uint64_t leaked = xhci_controllers_leaked();
    dma_get_stats(&before);
    KCHECK_EQ(start_fake(regs, &kept), XHCI_FAKE_FAILED);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    KCHECK_EQ(xhci_controllers_leaked(), leaked);
    KCHECK(kept.dcbaa == NULL && kept.cmd == NULL);
    KCHECK_EQ(*(volatile uint64_t *)(regs + FAKE_DCBAAP), 0u);
    kfree((void *)regs);
}

KTEST(xhci_given_up_after_its_rings_keeps_its_pages)
{
    /* Two scratchpad pages; the controller never leaves "halted". */
    volatile uint8_t *regs = fake_controller(2);
    KCHECK(regs != NULL);
    struct dma_stats before, after;
    struct xhci_fake_pages kept;
    uint64_t leaked = xhci_controllers_leaked();
    dma_get_stats(&before);
    KCHECK_EQ(start_fake(regs, &kept), XHCI_FAKE_FAILED_PROGRAMMED);
    dma_get_stats(&after);
    /* Device context array, scratchpad array and pages, command ring,
     * event ring segment table, event ring. */
    KCHECK_EQ(after.buffers, before.buffers + 7);
    KCHECK_EQ(xhci_controllers_leaked(), leaked + 1);
    KCHECK(kept.dcbaa != NULL && kept.erst != NULL && kept.events != NULL &&
           kept.cmd != NULL && kept.scratch_array != NULL);
    KCHECK_EQ(kept.scratch_count, 2u);
    /* The registers had the array's address, and it was told to stop. */
    KCHECK(*(volatile uint64_t *)(regs + FAKE_DCBAAP) != 0);
    KCHECK_EQ(*(volatile uint32_t *)(regs + FAKE_USBCMD) & 1u, 0u);

    /* Pretend hardware never touches them: the test may free them. */
    void *pages[] = { kept.dcbaa, kept.erst, kept.events, kept.cmd, kept.scratch_array,
                      kept.scratch_pages[0], kept.scratch_pages[1] };
    for (size_t i = 0; i < sizeof pages / sizeof pages[0]; i++)
        dma_free_coherent(pages[i], 4096);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    kfree((void *)regs);
}

/* ===================================================================== *
 * G6: what the driver does when commands fail, time out, or the
 * controller breaks - on a pretend controller that answers commands.
 *
 * The thread below plays an xHCI controller well enough for the driver's
 * recovery code: it plays the reset logic (HCRST, RUN/HALTED), learns the
 * command ring (CRCR) and the event ring (ERSTBA) when the controller is
 * made to run, takes every command the driver hands over (by the cycle
 * bit, following the link TRB) and posts a Command Completion Event with
 * the completion code the test scripted for that command type - or
 * swallows it (no event), to make it time out. A Stop or Reset Endpoint
 * that succeeds leaves the endpoint "stopped" in the device's output
 * context, as a controller does. An abort (CRCR.CA) is answered with the
 * Command Aborted and Command Ring Stopped events, or - scripted - never
 * (the ring "won't stop").
 * ===================================================================== */
#include "drivers/usb/xhci.h"
#include "drivers/timer.h"
#include "mm/memory.h"
#include "sync/mutex.h"
#include "abi/hwinfo.h"
#include "lib/string.h"

#define F_CRCR          (FAKE_OP + 0x18)
#define F_RT_ERSTBA     (FAKE_RT + 0x20 + 0x10)
#define CMD_TIMEOUT_MS  300
#define SWALLOW         0xFFFFu

enum {
    T_LINK = 6, T_ENABLE_SLOT = 9, T_DISABLE_SLOT = 10, T_RESET_EP = 14, T_STOP_EP = 15,
    T_SET_DEQUEUE = 16, T_NOOP_CMD = 23, T_EV_COMMAND = 33,
};

struct ftrb {
    uint64_t param;
    uint32_t status, control;
};

struct fake_xhci {
    volatile uint8_t *regs;
    struct thread *thread;
    volatile bool stop;
    bool running;
    volatile struct ftrb *cmd;
    uint64_t cmd_phys;
    uint32_t cmd_index, ccs;
    volatile struct ftrb *ev;
    uint32_t ev_index, ev_size, ev_cycle;
    /* Script: the completion code per command type (0: success). */
    volatile uint16_t code[64];
    volatile uint32_t swallow_type, swallow_count;   /* no event for these */
    volatile bool abort_stops;
    /* Seen. */
    volatile uint32_t seen[64];
    volatile uint32_t aborts;
    volatile uint32_t aborted_type;     /* what the swallowed TRB had become */
    uint64_t swallowed_phys;
    uint32_t swallowed_index;
    bool     swallowed;
};

static uint32_t freg(struct fake_xhci *f, uint32_t at)
{
    return *(volatile uint32_t *)(f->regs + at);
}

static void fset(struct fake_xhci *f, uint32_t at, uint32_t v)
{
    *(volatile uint32_t *)(f->regs + at) = v;
}

static uint64_t freg64(struct fake_xhci *f, uint32_t at)
{
    return freg(f, at) | (uint64_t)freg(f, at + 4) << 32;
}

static void post(struct fake_xhci *f, uint64_t param, uint32_t code, uint32_t slot)
{
    volatile struct ftrb *e = &f->ev[f->ev_index];
    e->param = param;
    e->status = code << 24;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    e->control = (uint32_t)T_EV_COMMAND << 10 | slot << 24 | f->ev_cycle;
    if (++f->ev_index == f->ev_size) {
        f->ev_index = 0;
        f->ev_cycle ^= 1;
    }
}

/* A successful Stop/Reset Endpoint: the endpoint is stopped (3) now. A
 * CONTEXT STATE error scripted for Stop: it halted (2) meanwhile. */
static void endpoint_state(struct fake_xhci *f, uint32_t control, uint32_t state)
{
    uint32_t slot = control >> 24, dci = (control >> 16) & 0x1F;
    uint64_t *dcbaa = phys_to_virt(freg64(f, FAKE_DCBAAP));
    if (dcbaa == NULL || dcbaa[slot] == 0)
        return;
    volatile uint32_t *ep = (volatile uint32_t *)((uint8_t *)phys_to_virt(dcbaa[slot]) + dci * 32);
    ep[0] = (ep[0] & ~7u) | state;
}

static void run_commands(struct fake_xhci *f)
{
    for (int guard = 0; guard < 64; guard++) {
        volatile struct ftrb *t = &f->cmd[f->cmd_index];
        uint32_t control = t->control;
        if ((control & 1) != f->ccs)
            return;
        uint32_t type = (control >> 10) & 0x3F;
        uint64_t at = f->cmd_phys + f->cmd_index * sizeof(struct ftrb);
        if (type == T_LINK) {
            if (control & 2)
                f->ccs ^= 1;
            f->cmd_index = 0;
            continue;
        }
        f->cmd_index++;
        f->seen[type]++;
        /* A doorbell (re)starts a stopped ring: running again. */
        if (!(freg(f, F_CRCR) & (1u << 2)))
            fset(f, F_CRCR, 1u << 3);
        if (f->swallow_count > 0 && type == f->swallow_type) {
            f->swallow_count--;
            f->swallowed = true;
            f->swallowed_phys = at;
            f->swallowed_index = f->cmd_index - 1;
            continue;
        }
        uint32_t code = f->code[type] ? f->code[type] : 1;
        if ((type == T_STOP_EP || type == T_RESET_EP) && code == 1)
            endpoint_state(f, control, 3);
        if (type == T_STOP_EP && code == 19)
            endpoint_state(f, control, 2);
        post(f, at, code, control >> 24);
    }
}

static int fake_xhci_main(void *argument)
{
    struct fake_xhci *f = argument;
    while (!f->stop) {
        uint32_t cmd = freg(f, FAKE_USBCMD), sts = freg(f, FAKE_USBSTS);
        if (sts == 0xFFFFFFFFu) {                       /* gone */
            thread_sleep_ms(1);
            continue;
        }
        if (cmd & 2u) {                                 /* HCRST: done, halted */
            f->running = false;
            fset(f, FAKE_USBSTS, 1);
            fset(f, FAKE_USBCMD, cmd & ~2u);
        } else if ((cmd & 1u) && !f->running) {         /* made to run */
            uint64_t crcr = freg64(f, F_CRCR);
            f->cmd_phys = crcr & ~0x3Full;
            f->ccs = (uint32_t)crcr & 1;
            f->cmd = phys_to_virt(f->cmd_phys);
            f->cmd_index = 0;
            const uint64_t *erst = phys_to_virt(freg64(f, F_RT_ERSTBA));
            f->ev = phys_to_virt(erst[0]);
            f->ev_size = (uint32_t)erst[1] & 0xFFFF;
            f->ev_index = 0;
            f->ev_cycle = 1;
            fset(f, F_CRCR, 1u << 3);                   /* CRR: running */
            fset(f, F_CRCR + 4, 0);
            f->running = true;
            fset(f, FAKE_USBSTS, sts & ~1u);
        } else if (!(cmd & 1u) && f->running) {         /* stopped */
            f->running = false;
            fset(f, FAKE_USBSTS, sts | 1u);
        }
        if (f->running && !(sts & (1u << 12))) {
            uint32_t crcr = freg(f, F_CRCR);
            if (crcr & (1u << 2)) {                     /* CA: abort */
                f->aborts++;
                if (f->swallowed)
                    f->aborted_type = (f->cmd[f->swallowed_index].control >> 10) & 0x3F;
                if (f->abort_stops) {
                    if (f->swallowed)
                        post(f, f->swallowed_phys, 25, 0);          /* aborted */
                    post(f, f->cmd_phys + f->cmd_index * sizeof(struct ftrb), 24, 0);
                    fset(f, F_CRCR, 0);
                } else {
                    fset(f, F_CRCR, 1u << 3);           /* still running */
                }
                f->swallowed = false;
            }
            run_commands(f);
        }
        thread_sleep_ms(1);
    }
    return 0;
}

static struct xhci *fake_xhci_start(struct fake_xhci *f)
{
    memset(f, 0, sizeof *f);
    f->regs = fake_controller(0);
    if (f->regs == NULL)
        return NULL;
    f->thread = thread_create("fake xhci", fake_xhci_main, f);
    if (f->thread == NULL)
        return NULL;
    return xhci_test_fake_running(f->regs, FAKE_SIZE, CMD_TIMEOUT_MS);
}

static void fake_xhci_stop(struct fake_xhci *f, struct xhci *x)
{
    if (x != NULL)
        xhci_test_fake_stop(x);
    if (f->thread != NULL) {
        f->stop = true;
        thread_join(f->thread);
    }
    kfree((void *)f->regs);
}

/* The pages of a disk device (fake): contexts in and out, its control
 * transfer page and ring, two bulk rings, 16 data pages. */
#define DISK_DEVICE_PAGES 22

KTEST(xhci_endpoint_recovery_needs_every_command_to_succeed)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    struct xhci_fake_status s;

    /* Halted (a STALL): reset, then the ring moved. Both succeed. */
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    xhci_test_fake_set_endpoint(x, 3, 2);
    KCHECK(xhci_test_fake_recover(x, 3));
    KCHECK_EQ(f.seen[T_RESET_EP], 1u);
    KCHECK_EQ(f.seen[T_SET_DEQUEUE], 1u);
    xhci_test_fake_status(x, &s);
    KCHECK(!s.broken && !s.storage_gone);

    /* Running (a time-out), and the Stop is answered "context state" (it
     * halted meanwhile): looked at again, reset, moved. */
    xhci_test_fake_set_endpoint(x, 3, 1);
    f.code[T_STOP_EP] = 19;
    KCHECK(xhci_test_fake_recover(x, 3));
    KCHECK_EQ(f.seen[T_STOP_EP], 1u);
    KCHECK_EQ(f.seen[T_RESET_EP], 2u);
    f.code[T_STOP_EP] = 0;

    /* The Stop fails outright (TRB error): before G6 the ring was moved
     * anyway and the next transfer used the pages a late one could still
     * fill. Now the device is broken, its disk gone... */
    xhci_test_fake_set_endpoint(x, 3, 1);
    f.code[T_STOP_EP] = 5;
    uint32_t moves = f.seen[T_SET_DEQUEUE];
    KCHECK(!xhci_test_fake_recover(x, 3));
    KCHECK_EQ(f.seen[T_SET_DEQUEUE], moves);           /* not moved   */
    xhci_test_fake_status(x, &s);
    KCHECK(s.broken && s.storage_gone);
    /* ...and at the thread's next turn forgotten, its pages kept. */
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &s);
    KCHECK(!s.device);
    KCHECK_EQ(s.kept_pages, (uint64_t)DISK_DEVICE_PAGES);
    KCHECK_EQ(f.seen[T_DISABLE_SLOT], 1u);
    f.code[T_STOP_EP] = 0;

    /* The ring move (Set TR Dequeue Pointer) fails: broken too. */
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    xhci_test_fake_set_endpoint(x, 3, 2);
    f.code[T_SET_DEQUEUE] = 5;
    KCHECK(!xhci_test_fake_recover(x, 3));
    xhci_test_fake_status(x, &s);
    KCHECK(s.broken);
    f.code[T_SET_DEQUEUE] = 0;
    xhci_test_fake_turn(x);

    /* The Stop never answers: aborted, and broken. */
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    xhci_test_fake_set_endpoint(x, 3, 1);
    f.abort_stops = true;
    f.swallow_type = T_STOP_EP;
    f.swallow_count = 1;
    KCHECK(!xhci_test_fake_recover(x, 3));
    xhci_test_fake_status(x, &s);
    KCHECK(s.broken && !s.failed);
    KCHECK_EQ(f.aborts, 1u);
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &s);
    KCHECK_EQ(s.kept_pages, 3ull * DISK_DEVICE_PAGES);

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
}

KTEST(xhci_command_without_answer_is_aborted_as_a_no_op)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    struct xhci_fake_status s;

    /* Enable Slot never answers: the ring is aborted - after the command
     * was made a No Op in place, so a restarted ring cannot run it. */
    f.abort_stops = true;
    f.swallow_type = T_ENABLE_SLOT;
    f.swallow_count = 1;
    KCHECK_EQ(xhci_test_fake_command(x, T_ENABLE_SLOT), 0x100u);
    KCHECK_EQ(f.aborts, 1u);
    KCHECK_EQ(f.aborted_type, (uint32_t)T_NOOP_CMD);
    xhci_test_fake_status(x, &s);
    KCHECK(!s.failed);
    /* The ring goes on working. */
    KCHECK_EQ(xhci_test_fake_command(x, T_NOOP_CMD), 1u);

    /* A ring that will not stop: the controller has failed... */
    f.abort_stops = false;
    f.swallow_type = T_ENABLE_SLOT;
    f.swallow_count = 1;
    KCHECK_EQ(xhci_test_fake_command(x, T_ENABLE_SLOT), 0x100u);
    xhci_test_fake_status(x, &s);
    KCHECK(s.failed);
    KCHECK_EQ(xhci_test_fake_command(x, T_NOOP_CMD), 0x101u);  /* nothing sent */
    /* ...and its thread resets it: it works again, on new rings. */
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &s);
    KCHECK(!s.failed && !s.gone);
    KCHECK_EQ(s.resets, 1u);
    KCHECK_EQ(xhci_test_fake_command(x, T_NOOP_CMD), 1u);

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
}

KTEST(xhci_controller_error_resets_it_keeping_every_page)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    struct xhci_fake_status s;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);

    /* Host Controller Error: noticed at the thread's turn; the device is
     * forgotten, its pages and the controller's own (device context
     * array, event ring and its table, command ring) kept; new ones. */
    fset(&f, FAKE_USBSTS, freg(&f, FAKE_USBSTS) | 1u << 12);
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &s);
    KCHECK(!s.device && !s.failed && !s.gone);
    KCHECK_EQ(s.resets, 1u);
    KCHECK_EQ(s.kept_pages, (uint64_t)DISK_DEVICE_PAGES + 4);
    KCHECK_EQ(xhci_test_fake_command(x, T_NOOP_CMD), 1u);

    /* Gone from the bus: left alone for good, nothing sent. */
    fset(&f, FAKE_USBSTS, 0xFFFFFFFFu);
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &s);
    KCHECK(s.gone);
    KCHECK_EQ(s.resets, 1u);
    KCHECK_EQ(xhci_test_fake_command(x, T_NOOP_CMD), 0x101u);

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
}

KTEST(xhci_keyboard_report_errors_are_recovered_then_given_up)
{
    struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    struct xhci_fake_status s;
    KCHECK_EQ(xhci_test_fake_device(x, true), 0);

    /* Ten transaction errors in a row: each time the endpoint is reset,
     * the ring moved and the next report queued (before G6 the first
     * error stopped the keyboard for good). */
    for (int i = 0; i < 10; i++) {
        xhci_test_fake_hid_event(x, 4);
        xhci_test_fake_set_endpoint(x, 3, 2);
        xhci_test_fake_turn(x);
        xhci_test_fake_status(x, &s);
        KCHECK(s.hid_active && !s.broken);
        KCHECK_EQ(s.hid_pending, 1u);
    }
    KCHECK_EQ(f.seen[T_RESET_EP], 10u);
    /* The eleventh within the second: given up. */
    xhci_test_fake_hid_event(x, 4);
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &s);
    KCHECK(!s.hid_active);
    KCHECK(s.device && !s.broken);
    KCHECK_EQ(f.seen[T_RESET_EP], 10u);
    fake_xhci_stop(&f, x);
}

static volatile int holder_state;

static int hold_lock(void *argument)
{
    struct mutex *m = argument;
    mutex_lock(m);
    holder_state = 1;
    thread_sleep_ms(1000);
    mutex_unlock(m);
    return 0;
}

KTEST(xhci_describe_does_not_wait_for_a_long_command)
{
    struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    struct hwinfo_usb *out = kzalloc(sizeof *out);
    KCHECK(out != NULL);
    /* Another thread holds the controller's lock for a second, as a disk
     * command waiting for a slow device does (up to 20 s). */
    holder_state = 0;
    struct thread *t = thread_create("usb lock holder", hold_lock, xhci_test_fake_lock(x));
    KCHECK(t != NULL);
    while (holder_state == 0)
        thread_sleep_ms(1);
    uint64_t start = timer_uptime_ms();
    xhci_test_fake_describe(x, out);
    KCHECK(timer_uptime_ms() - start < 500);
    KCHECK_EQ(out->count, 1u);
    KCHECK_EQ(out->devices[0].kinds, HWINFO_USB_STORAGE);
    KCHECK_EQ(out->devices[0].port, 1u);
    thread_join(t);
    kfree(out);
    fake_xhci_stop(&f, x);
}
