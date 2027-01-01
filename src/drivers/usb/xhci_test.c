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
#include "lib/kprintf.h"
#include "mm/memory.h"
#include "sync/mutex.h"
#include "abi/hwinfo.h"
#include "lib/string.h"
#include "lib/panic.h"

#define F_CRCR          (FAKE_OP + 0x18)
#define F_RT_ERSTBA     (FAKE_RT + 0x20 + 0x10)
#define CMD_TIMEOUT_MS  300
#define SWALLOW         0xFFFFu

/* TRB types, copied from the xHCI 1.2 specification's table 6-91 (not
 * from xhci.c: a wrong number there must not be copied here too - K715,
 * where both said 17 for Isoch and the Legion's controller refused it). */
enum {
    T_NORMAL = 1, T_SETUP = 2, T_DATA = 3, T_STATUS = 4, T_ISOCH = 5, T_LINK = 6,
    T_ENABLE_SLOT = 9, T_DISABLE_SLOT = 10, T_CONFIGURE_EP_CMD = 12,
    T_RESET_EP = 14, T_STOP_EP = 15, T_SET_DEQUEUE = 16, T_NOOP_CMD = 23, T_EV_COMMAND = 33,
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
    /* Stop Endpoint answered "context state" while the endpoint stays
     * running, this many times (Intel hosts do; Linux retries). */
    volatile uint32_t stop_cse_running;
    /* Seen. */
    volatile uint32_t seen[64];
    volatile uint32_t aborts;
    volatile uint32_t aborted_type;     /* what the swallowed TRB had become */
    uint64_t swallowed_phys;
    uint32_t swallowed_index;
    bool     swallowed;
    /* K18, the event storm (storm_post): while set, hostile transfer
     * events go on the event ring beside the command completions. */
    volatile bool storm;
    bool     storm_wild;                /* also other event types, any slot,
                                           any pointer (a broken controller) */
    uint64_t storm_rng;
    volatile uint64_t storm_rings[32];  /* xhci_test_fake_rings            */
    volatile uint64_t storm_posted;
    uint64_t ev_phys;
    /* K1070, a late event (late_script): 1 waits for the first transfer on
     * the ring at context index late_dci, then names a TRB of no transfer
     * of it with success; 2 a few turns on, completes the real one short. */
    volatile uint32_t late_step, late_dci, late_turns;
    /* K1190 F1 (answer_script): while set, every transfer queued on the
     * ring at context index 3 (the disk's bulk IN) from answer_index on
     * is answered at once, in full. */
    volatile bool answer_bulk;
    volatile uint32_t answer_index, answered;
    /* K1141: the controller it runs, and whether the runner stops both at
     * the test's end (ktest_at_end) - a failed check never leaves this
     * thread running on a test's memory. */
    struct xhci *x;
    bool at_end;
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

/* A successful Configure Endpoint (xHCI 4.6.6): the endpoints it drops are
 * Disabled (0), the ones it adds Running (1), in the output context. */
static void configure_states(struct fake_xhci *f, uint64_t input, uint32_t control)
{
    const volatile uint32_t *icc = phys_to_virt(input);
    if (icc == NULL)
        return;
    uint32_t drop = icc[0], add = icc[1];
    for (uint32_t dci = 2; dci < 32; dci++) {
        if (drop & (1u << dci))
            endpoint_state(f, (control & 0xFF000000u) | dci << 16, 0);
        if (add & (1u << dci))
            endpoint_state(f, (control & 0xFF000000u) | dci << 16, 1);
    }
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
        if (type == T_STOP_EP && f->stop_cse_running > 0) {
            f->stop_cse_running--;
            post(f, at, 19, control >> 24);             /* still running */
            continue;
        }
        if ((type == T_STOP_EP || type == T_RESET_EP || type == T_SET_DEQUEUE) && code == 1)
            endpoint_state(f, control, 3);
        if (type == T_STOP_EP && code == 19)
            endpoint_state(f, control, 2);
        if (type == T_CONFIGURE_EP_CMD && code == 1)
            configure_states(f, t->param, control);
        post(f, at, code, control >> 24);
    }
}

/* ------------------------------------------------ K18, event storm -- *
 *
 * What a hostile or broken USB device controls is what the controller
 * reports about its transfers: the completion code and the residual
 * length (bytes NOT moved), at any time, for any of its endpoints. The
 * storm writes such Transfer Events into the real event ring the driver
 * reads, up to 12 a turn of the fake (about 1 ms): codes from success to every error and
 * nonsense ones, residuals from 0 to 0xFFFFFF (more than any transfer),
 * pointing at TRBs on the device's own rings (the one in flight, stale
 * ones, the link TRB) or at nothing. `storm_wild` adds what only a broken
 * controller would write: other event types, other slots, any pointer,
 * unaligned ones. The driver must never read or write outside its
 * buffers, never report more bytes than it asked for, never overrun a
 * ring (ring_push's KASSERTs), and keep answering. */

static uint64_t storm_next(struct fake_xhci *f)
{
    uint64_t v = f->storm_rng;          /* xorshift64: a failure repeats */
    v ^= v << 13;
    v ^= v >> 7;
    v ^= v << 17;
    return f->storm_rng = v;
}

/* The newest TRB on a ring (the transfer in flight): where the cycle bit
 * changes from one TRB to the next, else the last before the link. */
static uint32_t storm_newest(uint64_t ring)
{
    const volatile struct ftrb *t = phys_to_virt(ring);
    for (uint32_t j = 0; j + 1 < 255; j++)
        if ((t[j].control & 1) != (t[j + 1].control & 1))
            return j;
    return 254;
}

/* A device that answers "properly" now and then: the status block (CSW,
 * 13 bytes) a bulk IN transfer of 13 bytes asks for, with the tag of the
 * command block 64 bytes before it (storage_command's layout) - status
 * passed, failed or phase error, any residue - and random bytes into a
 * data transfer, so that every path after a good CSW runs too. */
static void storm_answer(struct fake_xhci *f, uint64_t trb_phys, uint32_t *status)
{
    const volatile struct ftrb *t = phys_to_virt(trb_phys);
    if (((t->control >> 10) & 0x3F) != 1)          /* a Normal TRB */
        return;
    uint64_t r = storm_next(f);
    uint32_t length = t->status & 0x1FFFF;
    uint8_t *buffer = phys_to_virt(t->param);
    if (length == 13 && (t->param & 0xFFF) == 64) {
        uint32_t signature = 0x53425355u, tag, residue = (r & 3) ? 0 : (uint32_t)(r >> 8);
        memcpy(&tag, buffer - 64 + 4, 4);
        if ((r & 15) == 0)
            tag ^= 1;                               /* a stale one */
        memcpy(buffer, &signature, 4);
        memcpy(buffer + 4, &tag, 4);
        memcpy(buffer + 8, &residue, 4);
        buffer[12] = (uint8_t)((r >> 4) % 8 == 7 ? 2 : (r >> 4) % 8 >= 5);
        if ((r >> 7) & 7)
            *status = 1u << 24;                     /* success, nothing left */
    } else if (length > 0 && length <= 4096) {
        for (uint32_t k = 0; k < length; k += 61)
            buffer[k] = (uint8_t)(r >> (k % 56));
        if ((r >> 5) & 7)                           /* success or short, any residual */
            *status = ((r >> 7) & 1 ? 1u : 13u) << 24 | (uint32_t)(r >> 8) % (length + 2);
    }
}

static void storm_post(struct fake_xhci *f)
{
    /* Never overrun what the driver has not read: ERDP says where it is
     * (a real controller would report Event Ring Full instead). */
    uint64_t erdp = freg64(f, FAKE_RT + 0x20 + 0x18) & ~0xFull;
    if (erdp < f->ev_phys || erdp >= f->ev_phys + f->ev_size * sizeof(struct ftrb))
        return;
    uint32_t dequeue = (uint32_t)((erdp - f->ev_phys) / sizeof(struct ftrb));
    static const uint8_t codes[] = { 1, 1, 1, 13, 13, 4, 6, 3, 5, 2, 21, 22, 23, 26, 27, 28,
                                     19, 31, 0, 255 };
    static const uint32_t residuals[] = { 0, 1, 13, 31, 512, 4096, 4097, 65536, 0xFFFFFF };
    static const uint8_t dcis[] = { 1, 3, 4, 3, 4, 2, 5, 31 };
    for (int n = 0; n < 12; n++) {
        /* At most a few unread: an answer is made when its transfer is
         * there to be named (hundreds queued would all be stale). */
        uint32_t unread = (f->ev_index + f->ev_size - dequeue) % f->ev_size;
        if (unread >= 4)
            return;
        uint64_t r = storm_next(f);
        uint32_t type = 32, slot = 1, dci = dcis[r % sizeof dcis];
        r >>= 3;
        uint32_t code = codes[(r & 0xFF) % sizeof codes];
        r >>= 8;
        uint32_t residual = (r & 3) == 0 ? (uint32_t)(r >> 2) & 0xFFFFFF
                                         : residuals[(r >> 2) % (sizeof residuals / 4)];
        r >>= 26;
        uint64_t param = 0;
        uint64_t ring = f->storm_rings[dci];
        if (ring != 0 && (r & 7) == 7)
            param = ring + ((r >> 3) % 256) * sizeof(struct ftrb);     /* 255: the link */
        else if (ring != 0 && (r & 7) != 0)
            param = ring + storm_newest(ring) * sizeof(struct ftrb);   /* in flight */
        r >>= 11;
        uint32_t status = code << 24 | residual;
        if (param != 0 && dci != 1)
            storm_answer(f, param, &status);
        if (f->storm_wild) {
            uint64_t w = storm_next(f);
            if ((w & 7) == 0)
                type = (uint32_t)(w >> 3) & 0x3F;
            if (((w >> 9) & 7) == 0)
                slot = (uint32_t)(w >> 12) & 0xFF;
            if (((w >> 20) & 7) == 0)
                dci = (uint32_t)(w >> 23) & 0x1F;
            if (((w >> 28) & 7) == 0)
                param = storm_next(f);
            else if (((w >> 31) & 7) == 0 && param != 0)
                param += 1 + ((w >> 34) & 14);          /* inside a TRB */
        }
        volatile struct ftrb *e = &f->ev[f->ev_index];
        e->param = param;
        e->status = status;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        e->control = type << 10 | slot << 24 | dci << 16 | f->ev_cycle;
        if (++f->ev_index == f->ev_size) {
            f->ev_index = 0;
            f->ev_cycle ^= 1;
        }
        f->storm_posted++;
    }
}

/* A Transfer Event (type 32) for slot 1's endpoint `dci`. */
static void post_transfer(struct fake_xhci *f, uint64_t param, uint32_t status, uint32_t dci)
{
    volatile struct ftrb *e = &f->ev[f->ev_index];
    e->param = param;
    e->status = status;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    e->control = 32u << 10 | 1u << 24 | dci << 16 | f->ev_cycle;
    if (++f->ev_index == f->ev_size) {
        f->ev_index = 0;
        f->ev_cycle ^= 1;
    }
}

static void late_script(struct fake_xhci *f)
{
    uint64_t ring = f->storm_rings[f->late_dci & 31];
    if (ring == 0)
        return;
    const volatile struct ftrb *t = phys_to_virt(ring);
    if (f->late_step == 1 && (t[0].control & 1) && ((t[0].control >> 10) & 0x3F) == 1) {
        /* An earlier transfer's late answer: TRB 100 was never used. */
        post_transfer(f, ring + 100 * sizeof(struct ftrb), 1u << 24, f->late_dci);
        f->late_turns = 0;
        f->late_step = 2;
    } else if (f->late_step == 2 && ++f->late_turns >= 3) {
        post_transfer(f, ring, 13u << 24 | 100, f->late_dci);     /* short by 100 */
        f->late_step = 3;
    }
}

static void answer_script(struct fake_xhci *f)
{
    uint64_t ring = f->storm_rings[3];
    if (ring == 0)
        return;
    const volatile struct ftrb *t = phys_to_virt(ring);
    /* (The cycle bit 1: the test stays inside the ring's first lap.) */
    while (f->answer_index < 255 && (t[f->answer_index].control & 1) &&
           ((t[f->answer_index].control >> 10) & 0x3F) == 1) {
        post_transfer(f, ring + f->answer_index * sizeof(struct ftrb), 1u << 24, 3);
        f->answer_index++;
        f->answered++;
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
            f->ev_phys = erst[0];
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
            if (f->storm)
                storm_post(f);
            if (f->late_step == 1 || f->late_step == 2)
                late_script(f);
            if (f->answer_bulk)
                answer_script(f);
        }
        thread_sleep_ms(1);
    }
    return 0;
}

/*
 * K1141 (a full `make test`): a camera test's check failed and returned
 * before fake_xhci_stop; the fake's thread went on with `f` on the dead
 * stack frame and the kernel faulted in fake_xhci_main. So the fake is
 * static memory now (KASSERTed: never on the caller's stack) and the
 * runner stops it at the test's end whatever the checks did
 * (ktest_at_end); fake_xhci_stop, called by the test, does it first and
 * takes that back.
 */
static void fake_xhci_stop(struct fake_xhci *f, struct xhci *x);

static void fake_xhci_end(void *argument)
{
    struct fake_xhci *f = argument;
    f->at_end = false;                  /* (taken off the list already) */
    fake_xhci_stop(f, f->x);
}

static bool on_my_stack(const void *p)
{
    const struct thread *me = thread_current();
    uintptr_t at = (uintptr_t)p, low = (uintptr_t)me->stack;
    return at >= low && at < low + me->stack_pages * PAGE_SIZE;
}

/* The controller and fake for `f` (static memory), started; or with the
 * controller's own wait for each command (cmd_timeout_ms). */
static struct xhci *fake_xhci_start_waiting(struct fake_xhci *f, uint32_t cmd_timeout_ms)
{
    KASSERT(!on_my_stack(f));           /* the runner stops it after we return */
    memset(f, 0, sizeof *f);
    f->regs = fake_controller(0);
    if (f->regs == NULL)
        return NULL;
    f->at_end = ktest_at_end(fake_xhci_end, f);
    f->thread = thread_create("fake xhci", fake_xhci_main, f);
    if (f->thread == NULL)
        return NULL;                    /* (the regs: freed at the end) */
    f->x = xhci_test_fake_running(f->regs, FAKE_SIZE, cmd_timeout_ms);
    return f->x;
}

static struct xhci *fake_xhci_start(struct fake_xhci *f)
{
    return fake_xhci_start_waiting(f, CMD_TIMEOUT_MS);
}

static void fake_xhci_stop(struct fake_xhci *f, struct xhci *x)
{
    if (f->at_end) {
        ktest_at_end_cancel(fake_xhci_end, f);
        f->at_end = false;
    }
    if (x == NULL)
        x = f->x;
    if (x != NULL)
        xhci_test_fake_stop(x);
    f->x = NULL;
    if (f->thread != NULL) {
        f->stop = true;
        thread_join(f->thread);
        f->thread = NULL;
    }
    kfree((void *)f->regs);
    f->regs = NULL;
}

/* K1141: a check that fails right after the fake started returns at
 * once; the runner stops the fake when that test returns (ktest_at_end).
 * Before K1141 its thread ran on, on the test's dead stack frame. */
static struct fake_xhci left_fake;
static struct xhci *left_x;

static void fails_with_the_fake_running(struct ktest_context *ktest_ctx)
{
    left_x = fake_xhci_start(&left_fake);
    KCHECK(left_x != NULL);
    KCHECK(!"failing on purpose: the fake is still running");
    fake_xhci_stop(&left_fake, left_x);             /* (never reached) */
}

KTEST(a_failed_xhci_test_leaves_no_fake_controller_running)
{
    kprintf("\n  (a CHECK FAILED line next is this test's own inner test, on purpose)");
    bool failed = ktest_run_inner(fails_with_the_fake_running);
    bool stopped = left_fake.thread == NULL && left_fake.regs == NULL && left_fake.x == NULL;
    if (!stopped)
        fake_xhci_stop(&left_fake, left_x);         /* the old way: by hand */
    KCHECK(failed);
    KCHECK(left_x != NULL);
    KCHECK(stopped);
}

/* The pages of a disk device (fake): contexts in and out, its control
 * transfer page and ring, two bulk rings, 16 data pages, and the page of
 * its command blocks and statuses (msc_buf, K1190). */
#define DISK_DEVICE_PAGES 23

KTEST(xhci_endpoint_recovery_needs_every_command_to_succeed)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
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
    static struct fake_xhci f;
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
    static struct fake_xhci f;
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

/* A command on a thread of its own (the IOMMU stop's test). */
struct waiting_command {
    struct xhci *x;
    uint32_t code;
    uint64_t ended_ms;
};

static int waiting_command_main(void *argument)
{
    struct waiting_command *w = argument;
    w->code = xhci_test_fake_command(w->x, T_NOOP_CMD);
    w->ended_ms = timer_uptime_ms();
    return 0;
}

/*
 * K1050: a command waits on a controller that does not answer (limit
 * 20 s) when the IOMMU stops it. The wait ends within a second, and the
 * controller's thread gives it up at its next turn - its disk forgotten
 * (read as unplugged), no reset tried, nothing sent any more.
 */
KTEST(xhci_stopped_by_the_iommu_ends_its_waits_and_is_given_up)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start_waiting(&f, 20000);
    KCHECK(x != NULL);
    int device = xhci_test_fake_device(x, false);
    f.swallow_type = T_NOOP_CMD;
    f.swallow_count = 1;
    uint32_t seen = f.seen[T_NOOP_CMD];
    struct waiting_command w = { .x = x, .code = 0 };
    struct thread *t = thread_create("xhci waiting command", waiting_command_main, &w);
    /* Every outcome is taken first and checked after the controller and
     * its fake are stopped: a failed check returns at once, and must not
     * leave the fake's thread running on this frame. */
    bool waiting = false;
    uint64_t took = UINT64_MAX;
    if (t != NULL) {
        uint64_t deadline = timer_uptime_ms() + 2000;
        while (f.seen[T_NOOP_CMD] == seen && timer_uptime_ms() < deadline)
            thread_sleep_ms(5);
        waiting = f.seen[T_NOOP_CMD] > seen;
        thread_sleep_ms(100);
        uint64_t stopped = timer_uptime_ms();
        xhci_test_fake_iommu_stop(x);
        thread_join(t);
        took = w.ended_ms - stopped;
    }
    struct xhci_fake_status failed, given_up;
    xhci_test_fake_status(x, &failed);
    xhci_test_fake_turn(x);
    xhci_test_fake_status(x, &given_up);
    uint32_t after_stop = xhci_test_fake_command(x, T_NOOP_CMD);
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(device, 0);
    KCHECK(t != NULL);
    KCHECK(waiting);                                    /* it was waiting */
    KCHECK_EQ(w.code, 0x100u);                          /* no answer      */
    KCHECK(took < 1000);                                /* not 20 s       */
    KCHECK(failed.failed);
    KCHECK(given_up.gone);
    KCHECK(!given_up.device);                           /* forgotten      */
    KCHECK_EQ(given_up.resets, 0u);                     /* never reset    */
    KCHECK_EQ(after_stop, 0x101u);                      /* nothing sent   */
    KCHECK_EQ(after.buffers, before.buffers);
}

KTEST(xhci_keyboard_report_errors_are_recovered_then_given_up)
{
    static struct fake_xhci f;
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
    static struct fake_xhci f;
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

/* ===================================================================== *
 * Cameras (CAMERAS in xhci.c, uvc.c, drivers/camera/camera.c): a made-up
 * laptop webcam (uvc_test_config.h) on the pretend controller. Its
 * control transfers are answered below as a UVC 1.1 camera would; its
 * isochronous transfers are completed by the test, payload by payload.
 * ===================================================================== */
#include "drivers/usb/uvc_parse.h"
#include "drivers/usb/uvc_test_config.h"
#include "drivers/usb/usb_video.h"
#include "drivers/camera/camera.h"
#include "drivers/camera/camera_access.h"
#include "proc/object.h"
#include "proc/shm.h"
#include "lib/errno.h"

#define T_CONFIGURE_EP  12

struct fake_camera {
    uint8_t  alt;                       /* the streaming interface's setting */
    uint32_t alt_changes;
    uint8_t  probe[34];
    bool     committed;
    uint8_t  shutter;
    uint32_t refuse_commit;             /* answer the commit with a STALL    */
    uint32_t slow_stop_ms;              /* SET_INTERFACE 0 takes this long   */
    uint32_t slow_shutter_ms;           /* the privacy GET_CUR takes this long */
    uint32_t fail_alt0;                 /* SET_INTERFACE 0 unanswered this often */
    const volatile uint32_t *configures; /* the controller's Configure count   */
    uint32_t configures_at_alt0;        /* ...when SET_INTERFACE 0 last came  */
    uint32_t stops_begun;               /* SET_INTERFACE 0 requests come (atomic) */
};

static uint32_t camera_answer(void *context, uint8_t type, uint8_t request, uint16_t value,
                              uint16_t index, uint8_t *data, uint16_t length)
{
    struct fake_camera *c = context;
    if (type == 0x01 && request == 11) {            /* SET_INTERFACE */
        if (index == 1) {
            if (value == 0)
                __atomic_fetch_add(&c->stops_begun, 1, __ATOMIC_RELEASE);
            if (value == 0 && c->configures != NULL)
                c->configures_at_alt0 = *c->configures;
            if (value == 0 && c->fail_alt0 != 0) {
                c->fail_alt0--;
                return 0x100;                       /* no answer in time */
            }
            if (value == 0 && c->slow_stop_ms != 0)
                thread_sleep_ms(c->slow_stop_ms);   /* widen the stop's window */
            __atomic_store_n(&c->alt, (uint8_t)value, __ATOMIC_RELEASE);
            c->alt_changes++;
        }
        return 1;
    }
    if (type == 0x21 && request == 0x01 && index == 1 && length == 34) {
        if (value == 0x0100) {                      /* SET_CUR probe */
            memcpy(c->probe, data, 34);
            return 1;
        }
        if (value == 0x0200) {                      /* SET_CUR commit */
            if (c->refuse_commit)
                return 6;
            c->committed = true;
            return 1;
        }
    }
    if (type == 0xA1 && request == 0x81 && value == 0x0100 && index == 1 && length == 34) {
        struct uvc_probe p;
        uvc_probe_read(c->probe, 34, &p);
        p.max_frame_bytes = p.format_index == 1 ? 614400 : 200000;
        p.max_payload_bytes = 3060;
        uvc_probe_write(&p, data, 34);
        return 1;
    }
    if (type == 0xA1 && request == 0x81 && value == 0x1100 && index == 0x0100 && length == 1) {
        if (c->slow_shutter_ms != 0)
            thread_sleep_ms(c->slow_shutter_ms);
        data[0] = c->shutter;                       /* privacy control */
        return 1;
    }
    return 6;                                       /* STALL: not a request we know */
}

/* One whole 640x480 YUY2 picture, `pattern`-filled, in payloads of 3058
 * bytes (3060 a microframe less the 2-byte header), the last with EOF. */
static bool feed_picture(struct xhci *x, uint8_t fid, uint8_t pattern, uint32_t stop_after)
{
    static uint8_t p[3060];
    const uint32_t total = 640 * 480 * 2, room = sizeof p - 2;
    uint32_t sent = 0, count = 0;
    while (sent < total && count < stop_after) {
        uint32_t n = total - sent < room ? total - sent : room;
        p[0] = 2;
        p[1] = (uint8_t)(0x80 | fid | (sent + n == total ? UVC_HEADER_EOF : 0));
        for (uint32_t k = 0; k < n; k++)
            p[2 + k] = (uint8_t)((sent + k) * 7 + pattern);
        if (xhci_test_fake_iso(x, 0, 1, p, n + 2) != 0)
            return false;
        sent += n;
        count++;
    }
    return true;
}

/* Is slot `slot` of the stream's buffer the picture `pattern` made? */
static bool picture_is(struct kobject *stream, const struct camera_frame *fr, uint8_t pattern)
{
    struct kobject *object;
    if (camera_buffer(stream, &object) != 0)
        return false;
    struct shm *shm = shm_from_object(object);
    bool same = true;
    for (uint32_t k = 0; k < fr->bytes && same; k += 997) {
        uint64_t at = (uint64_t)fr->offset + k;
        const uint8_t *page = phys_to_virt(shm_page_if_present(shm, at / 4096));
        same = page[at % 4096] == (uint8_t)(k * 7 + pattern);
    }
    kobject_put(object);
    return same;
}

static bool report_has(const char *words)
{
    char *text;
    size_t length;
    if (camera_report(&text, &length) != 0)
        return false;
    bool found = strstr(text, words) != NULL;
    kfree(text);
    return found;
}

KTEST(a_usb_camera_streams_through_the_controller_and_turns_off)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    unsigned cameras = camera_test_devices();
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    KCHECK_EQ(camera_test_devices(), cameras + 1);
    struct hwinfo_usb usb;
    xhci_test_fake_describe(x, &usb);
    KCHECK(usb.count == 1 && (usb.devices[0].kinds & HWINFO_USB_CAMERA));

    /* The report: the device, its shutter, what we would show. */
    KCHECK(report_has("USB video device 1234:0005"));
    KCHECK(report_has("privacy shutter: reported; now open"));
    KCHECK(report_has("format 1: YUY2, 16 bits a pixel, 3 sizes"));
    KCHECK(report_has("Kovalen would show: YUY2 640x480 at 30"));
    KCHECK(report_has("Verdict: the camera can be used"));
    cam.shutter = 1;
    KCHECK(report_has("now CLOSED"));
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(info.flags & CAMERA_PRESENT);
    KCHECK(info.flags & CAMERA_SHUTTER);
    cam.shutter = 0;

    /* Open (the kernel itself: no question): probe, commit, setting 3. */
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK(cam.committed);
    KCHECK_EQ(cam.alt, 3);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    KCHECK(v.configured && v.active);
    KCHECK_EQ(v.pending, (uint32_t)USBV_TDS);
    KCHECK_EQ(v.td_bytes, 3060u);
    KCHECK_EQ(v.dci, 3u);
    KCHECK_EQ((v.ep[1] >> 3) & 7, 5u);              /* isochronous IN */
    KCHECK_EQ(v.ep[1] >> 16, 1020u);                /* max packet */
    KCHECK_EQ((v.ep[1] >> 8) & 0xFF, 2u);           /* 3 transactions a microframe */
    KCHECK_EQ((v.ep[1] >> 1) & 3, 0u);              /* no retries */
    KCHECK_EQ((v.ep[0] >> 16) & 0xFF, 0u);          /* every microframe */
    KCHECK_EQ(v.ep[4] >> 16, 3060u);                /* Max ESIT payload */
    KCHECK_EQ((v.trb_control >> 10) & 0x3F, (uint32_t)T_ISOCH);
    KCHECK(v.trb_control & (1u << 31));             /* SIA */
    KCHECK_EQ((v.trb_control >> 16) & 15, 2u);      /* TLBPC: 3 packets */
    KCHECK_EQ(f.seen[T_CONFIGURE_EP], 1u);
    /* One program at a time. */
    struct kobject *second = NULL;
    KCHECK_EQ(camera_open(&who, &want, &second), -EBUSY);

    /* A whole picture, straight into a slot. */
    struct camera_frame fr;
    KCHECK_EQ(camera_frame(s, 0, &fr), -EAGAIN);
    KCHECK(feed_picture(x, 0, 11, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK_EQ(fr.bytes, 614400u);
    KCHECK_EQ(fr.width, 640u);
    KCHECK_EQ(fr.stride, 1280u);
    KCHECK_EQ(fr.format, CAMERA_FORMAT_YUY2);
    KCHECK_EQ(fr.sequence, 1u);
    KCHECK(picture_is(s, &fr, 11));
    /* The next picture goes elsewhere: the held slot is never written. */
    KCHECK(feed_picture(x, 1, 22, UINT32_MAX));
    KCHECK(picture_is(s, &fr, 11));
    struct camera_frame fr2;
    KCHECK_EQ(camera_frame(s, 100, &fr2), 0);
    KCHECK(fr2.slot != fr.slot);
    KCHECK(picture_is(s, &fr2, 22));
    /* Two pictures before the program looks: the older is skipped. */
    KCHECK(feed_picture(x, 0, 33, UINT32_MAX));
    KCHECK(feed_picture(x, 1, 44, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK_EQ(fr.skipped, 1u);
    KCHECK(picture_is(s, &fr, 44));

    /* A missed interval in the middle: that picture is never given. */
    KCHECK(feed_picture(x, 0, 55, 50));
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 23, NULL, 0), 0);    /* missed service */
    KCHECK(feed_picture(x, 0, 55, UINT32_MAX));             /* rest: wrong size */
    KCHECK_EQ(camera_frame(s, 0, &fr), -EAGAIN);
    struct camera_status st;
    KCHECK_EQ(camera_status(s, &st), 0);
    KCHECK(st.damaged >= 1);
    KCHECK(st.flags & CAMERA_STREAM_RUNNING);
    /* An event naming a later transfer: the ones before were lost; the
     * ring keeps every transfer queued. Missed without a name, and a ring
     * overrun, change nothing else. */
    KCHECK_EQ(xhci_test_fake_iso(x, 2, 1, NULL, 0), 0);
    KCHECK_EQ(xhci_test_fake_iso(x, UINT32_MAX, 23, NULL, 0), 0);
    KCHECK_EQ(xhci_test_fake_iso(x, UINT32_MAX, 15, NULL, 0), 0);
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.pending, (uint32_t)USBV_TDS);
    KCHECK_EQ(v.overruns, 1u);
    KCHECK(v.missed >= 2);
    /* Those losses came between pictures: one of them may have been the
     * next picture's first payload, so that picture is never given (as
     * Linux's uvcvideo marks its next buffer in error); the one after is. */
    uint64_t damaged = st.damaged;
    KCHECK(feed_picture(x, 1, 66, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 0, &fr), -EAGAIN);
    KCHECK(feed_picture(x, 0, 67, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 67));
    KCHECK_EQ(camera_status(s, &st), 0);
    KCHECK(st.damaged > damaged);

    /* Closed: stopped, setting 0 (the light goes off), endpoint dropped. */
    uint32_t stops = f.seen[T_STOP_EP];
    kobject_put(s);
    KCHECK_EQ(cam.alt, 0);
    KCHECK_EQ(f.seen[T_STOP_EP], stops + 1);
    KCHECK_EQ(f.seen[T_CONFIGURE_EP], 2u);
    xhci_test_fake_video(x, &v);
    KCHECK(!v.configured && !v.active && !v.broken);
    struct camera_entry list[CAMERA_LIST_MAX];
    KCHECK_EQ(camera_list(list, CAMERA_LIST_MAX), 1u);      /* ended just now */
    KCHECK_EQ(list[0].streams, 0u);

    /* The switch off ends a stream at once; open is refused while off. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK_EQ(camera_set_off(true), 0);
    KCHECK_EQ(cam.alt, 0);
    KCHECK_EQ(camera_frame(s, 0, &fr), -ECANCELED);
    kobject_put(s);
    KCHECK_EQ(camera_open(&who, &want, &s), -EACCES);
    KCHECK_EQ(camera_set_off(false), 0);

    /* The endpoint halts (a STALL): given up, -EIO for the reader. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 6, NULL, 0), 0);
    KCHECK_EQ(camera_frame(s, 0, &fr), -EIO);
    KCHECK_EQ(cam.alt, 0);                          /* the reader's call stopped it */
    kobject_put(s);

    /* The camera refuses the commit: nothing starts. */
    cam.refuse_commit = 1;
    KCHECK_EQ(camera_open(&who, &want, &s), -EIO);
    xhci_test_fake_video(x, &v);
    KCHECK(!v.configured);
    cam.refuse_commit = 0;

    /* A program the person never allowed: refused before the camera. */
    cam_test_reset(false);
    struct camera_who app = { .pid = 4242, .uid = 1000, .subject = "app:cameratest",
                              .name = "cameratest" };
    KCHECK_EQ(camera_open(&app, &want, &s), -EACCES);
    struct camera_config odd = { .flags = 1 };
    KCHECK_EQ(camera_open(&who, &odd, &s), -EINVAL);

    /* Unplugged while streaming: -EIO at once, the camera gone. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK(feed_picture(x, 0, 77, 30));
    xhci_test_fake_unplug(x);
    KCHECK_EQ(camera_frame(s, 100, &fr), -EIO);
    KCHECK_EQ(camera_status(s, &st), 0);
    KCHECK(st.flags & CAMERA_STREAM_GONE);
    KCHECK_EQ(camera_test_devices(), cameras);
    KCHECK_EQ(camera_open(&who, &want, &second), cameras == 0 ? -ENODEV : -EBUSY);
    kobject_put(s);
    if (cameras == 0)
        KCHECK(report_has("Verdict: no camera found"));

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    camera_test_switch_persist(true);
}

/* Wait (at most `ms`) for the camera's setting to become 0. */
static bool alt_becomes_zero(const struct fake_camera *c, uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++) {
        if (__atomic_load_n(&c->alt, __ATOMIC_ACQUIRE) == 0)
            return true;
        thread_sleep_ms(1);
    }
    return __atomic_load_n(&c->alt, __ATOMIC_ACQUIRE) == 0;
}

static int shutter_reader(void *argument)
{
    (void)argument;
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    return 0;
}

/* A review found: a failed stream kept its device streaming (the light
 * on) until its program next called, and the indicator didn't list it;
 * a broken camera's light could stay on after its slot was disabled.
 * Now the camera's own thread stops a failed stream at once, it is listed
 * until then, and a broken camera's USB 2 port is turned off. */
KTEST(a_failed_usb_camera_is_stopped_at_once_and_a_broken_ones_port_turned_off)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    unsigned cameras = camera_test_devices();
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;

    /* One shutter read at a time (a review: a flood of INFO calls each
     * read it, holding the driver's lock in front of a stop): a second
     * caller while one reads takes the last value, at once. */
    cam.slow_shutter_ms = 60;
    camera_test_forget_shutter();
    uint64_t reads = camera_test_shutter_reads();
    struct thread *reader = thread_create("camera shutter", shutter_reader, NULL);
    KCHECK(reader != NULL);
    for (int i = 0; i < 1000 && camera_test_shutter_reads() == reads; i++)
        thread_sleep_ms(1);
    uint64_t t0 = timer_uptime_ms();
    struct camera_info quick;
    memset(&quick, 0, sizeof quick);
    camera_state(&quick);
    uint64_t took = timer_uptime_ms() - t0;
    KCHECK_EQ(thread_join(reader), 0);
    KCHECK_EQ(camera_test_shutter_reads(), reads + 1);
    KCHECK(took < 40);
    cam.slow_shutter_ms = 0;

    /* The endpoint halts; the program never calls again. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK_EQ(cam.alt, 3);
    uint64_t ended = camera_test_ender_ended();
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 6, NULL, 0), 0);
    /* While its setting is still 3 (the controller's lock held: nothing
     * can change it), it is listed as in use, with its program. */
    mutex_lock(xhci_test_fake_lock(x));
    if (__atomic_load_n(&cam.alt, __ATOMIC_ACQUIRE) != 0) {
        struct camera_entry list[CAMERA_LIST_MAX];
        KCHECK(camera_list(list, CAMERA_LIST_MAX) >= 1);
        KCHECK_EQ(list[0].streams, 1u);
        struct camera_info info;
        memset(&info, 0, sizeof info);
        camera_state(&info);
        KCHECK(info.flags & CAMERA_IN_USE);
    }
    mutex_unlock(xhci_test_fake_lock(x));
    KCHECK(alt_becomes_zero(&cam, 2000));           /* no call of the program's */
    for (int i = 0; i < 2000 && camera_test_ender_ended() == ended; i++)
        thread_sleep_ms(1);
    KCHECK_EQ(camera_test_ender_ended(), ended + 1);
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(!(info.flags & CAMERA_IN_USE));
    struct camera_frame fr;
    KCHECK_EQ(camera_frame(s, 0, &fr), -EIO);       /* the program learns */
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    KCHECK(!v.configured);
    kobject_put(s);

    /* The device breaks while streaming: its port is turned off. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK(feed_picture(x, 0, 88, 20));
    xhci_test_fake_video(x, &v);
    uint32_t off_before = v.ports_off;
    xhci_test_fake_break_camera(x);
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.ports_off, off_before + 1);
    KCHECK(v.portsc & 2u);                          /* PED written 1: disable */
    KCHECK_EQ(camera_frame(s, 100, &fr), -EIO);
    KCHECK_EQ(camera_test_devices(), cameras);
    kobject_put(s);

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    camera_test_switch_persist(true);
}

/* A review found a panic: the last handle's put stops the device while
 * the stream is still current with no reference left, and a STOP, the
 * switch or a revoke then took a reference to it (kobject_get at 0).
 * Here one thread closes streams while another keeps ending them, with
 * a slow stop to keep the window open. */
static volatile bool racer_done;
static volatile uint64_t racer_rounds;

static int camera_racer(void *argument)
{
    (void)argument;
    uint64_t i = 0;
    while (!__atomic_load_n(&racer_done, __ATOMIC_ACQUIRE)) {
        switch (i++ % 3) {
        case 0:
            (void)camera_set_off(true);
            (void)camera_set_off(false);
            break;
        case 1:
            (void)camera_stop_pid(0);
            break;
        default:
            (void)camera_stop_subject(0, "kernel");
            break;
        }
        __atomic_fetch_add(&racer_rounds, 1, __ATOMIC_RELAXED);
        thread_yield();
    }
    return 0;
}

/* Every ending path, run from inside the closing stream's window (the
 * destroy hook): each must see the stream at 0 and leave it alone. */
static void end_it_every_way(void)
{
    (void)camera_stop_pid(0);
    (void)camera_stop_subject(0, "kernel");
    (void)camera_set_off(true);
    (void)camera_set_off(false);
}

KTEST(a_closing_camera_stream_races_the_switch_and_stop_safely)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    cam.slow_stop_ms = 1;
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    /* Then 200 streams closed while the racer ends them at will (or 30 s):
     * real concurrency, and the stream state checked at the end. Whether
     * the racer meets the window by chance depends on timing - under QEMU
     * on the code's very layout (a change in an unrelated file took it
     * from 3-9 hits per 200 to none in 900) - so it is reported, not
     * required: the window is met on purpose above. */
    uint32_t opened = 0;
    int bad_open = 0;
    /* First the window met on purpose: a few closes with the ending paths
     * run inside it, each one must count as raced (and not take a
     * reference at 0, which panicked before the fix). */
    uint64_t raced_on_purpose = camera_test_raced_destroys();
    uint32_t closed_on_purpose = 0;
    camera_test_set_destroy_hook(end_it_every_way);
    for (int i = 0; i < 20 && bad_open == 0; i++) {
        struct kobject *s = NULL;
        int err = camera_open(&who, &want, &s);
        if (err != 0) {
            if (err != -EBUSY)
                bad_open = err;
            thread_sleep_ms(1);
            continue;
        }
        closed_on_purpose++;
        kobject_put(s);
    }
    camera_test_set_destroy_hook(NULL);
    raced_on_purpose = camera_test_raced_destroys() - raced_on_purpose;
    __atomic_store_n(&racer_done, false, __ATOMIC_RELEASE);
    racer_rounds = 0;
    struct thread *t = thread_create("camera racer", camera_racer, NULL);
    KCHECK(t != NULL);
    uint64_t raced = camera_test_raced_destroys();
    uint64_t until = timer_uptime_ms() + 30000;
    while (opened < 200 && timer_uptime_ms() < until && bad_open == 0) {
        struct kobject *s = NULL;
        int err = camera_open(&who, &want, &s);
        if (err != 0 && err != -EACCES && err != -EBUSY)
            bad_open = err;
        if (err != 0) {
            thread_sleep_ms(1);
            continue;
        }
        opened++;
        kobject_put(s);                             /* the last handle, mostly */
    }
    __atomic_store_n(&racer_done, true, __ATOMIC_RELEASE);
    int joined = thread_join(t);
    raced = camera_test_raced_destroys() - raced;
    bool off_at_end = alt_becomes_zero(&cam, 100);
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    /* The pretend controller stopped before any check can end the test. */
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    camera_test_switch_persist(true);
    kprintf("  camera race: %u streams closed, %lu endings raced them, %lu met a stream "
            "being destroyed\n", opened, (unsigned long)racer_rounds, (unsigned long)raced);
    KCHECK_EQ(bad_open, 0);
    KCHECK_EQ(joined, 0);
    KCHECK(opened >= 50);
    /* The window met on purpose, every time (the stop and the subject's
     * stop each count one; the switch ends it through the same check). */
    KCHECK(closed_on_purpose >= 10);
    KCHECK(raced_on_purpose >= 2u * closed_on_purpose);
    kprintf("  camera race on purpose: %u closes, %lu met at 0; by chance: %lu\n",
            closed_on_purpose, (unsigned long)raced_on_purpose, (unsigned long)raced);
    KCHECK(off_at_end);
    KCHECK(!(info.flags & CAMERA_IN_USE));
    KCHECK(!(info.flags & CAMERA_OFF));
    KCHECK_EQ(after.buffers, before.buffers);
}

/* A review found that a camera's long configuration descriptor was read
 * with one Data TRB into any run of pages, which may cross a 64 KiB
 * boundary (xHCI 6.4.1 forbids it). read_config takes twice the room and
 * xhci_dma_window picks a side that crosses none; control_into asserts
 * the rule for every transfer. */
KTEST(xhci_dma_window_never_crosses_64_kib)
{
    const size_t want = 16384, room = 2 * 16384;
    /* Every page-aligned start within a few boundaries. */
    for (uint64_t phys = 0x100000; phys < 0x100000 + 4 * 0x10000; phys += 4096) {
        size_t at = xhci_dma_window(phys, room, want);
        KCHECK(at != SIZE_MAX);
        KCHECK(at + want <= room);
        uint64_t first = phys + at, last = phys + at + want - 1;
        KCHECK_EQ(first >> 16, last >> 16);
    }
    /* Odd sizes, and sizes that can't fit. */
    for (size_t w = 4097; w <= 16384; w += 1531) {
        size_t r = 2 * ((w + 4095) & ~(size_t)4095);
        for (uint64_t phys = 0x2F000; phys < 0x52000; phys += 4096) {
            size_t at = xhci_dma_window(phys, r, w);
            KCHECK(at != SIZE_MAX);
            KCHECK_EQ((phys + at) >> 16, (phys + at + w - 1) >> 16);
        }
    }
    KCHECK_EQ(xhci_dma_window(0xF000, 8192, 8192), SIZE_MAX);   /* crosses, no room */
    KCHECK_EQ(xhci_dma_window(0x10000, 8192, 8192), 0u);
    KCHECK_EQ(xhci_dma_window(0, 4096, 0), SIZE_MAX);
    KCHECK_EQ(xhci_dma_window(0, 0x20000, 0x10001), SIZE_MAX);
}

/* ===================================================================== *
 * K1712 (the outside review of src/abi, ABI-03): a permission taken back
 * while the stream runs, and a revoke racing the program's exit - the
 * microphone's revoke tests (capture_test.c) for the camera. camera.c
 * A RACE WITH A REVOKE and THE LAST HANDLE AND `current` say the order.
 * ===================================================================== */
#include "proc/process.h"
#include "abi/syscall.h"

static uint32_t camera_question_id(uint32_t uid, const char *subject)
{
    struct camera_question q[CAMERA_QUESTIONS_MAX];
    size_t n = cam_questions(0, q, CAMERA_QUESTIONS_MAX);
    for (size_t i = 0; i < n && i < CAMERA_QUESTIONS_MAX; i++)
        if (q[i].uid == uid && strcmp(q[i].subject, subject) == 0)
            return q[i].id;
    return 0;
}

/* The person allows `subject` of account `uid` (asked, then answered). */
static bool camera_allow(uint32_t uid, const char *subject, int64_t pid)
{
    if (cam_ask(uid, subject, pid, "camtest") != 0)
        return false;
    uint32_t id = camera_question_id(uid, subject);
    return id != 0 && cam_answer(id, CAMERA_ALLOW, uid, NULL) == 0 &&
           cam_allowed_now(uid, subject);
}

/* A hash of every byte of the stream's shared memory (all its slots):
 * whether anything at all was written into it. */
static uint64_t camera_buffer_hash(struct kobject *stream)
{
    struct kobject *object;
    if (camera_buffer(stream, &object) != 0)
        return 0;
    struct shm *shm = shm_from_object(object);
    uint64_t h = 1469598103934665603ull;
    for (size_t page = 0; page < shm->pages; page++) {
        const uint64_t *words = phys_to_virt(shm_page_if_present(shm, page));
        for (size_t k = 0; k < PAGE_SIZE / sizeof *words; k++)
            h = (h ^ words[k]) * 1099511628211ull;
    }
    kobject_put(object);
    return h;
}

/* Was program `pid` listed for the indicator, and with how many streams? */
static bool camera_listed(int64_t pid, uint32_t *streams)
{
    struct camera_entry list[CAMERA_LIST_MAX];
    size_t n = camera_list(list, CAMERA_LIST_MAX);
    for (size_t i = 0; i < n && i < CAMERA_LIST_MAX; i++)
        if (list[i].pid == pid) {
            *streams = list[i].streams;
            return true;
        }
    return false;
}

/* Pictures fed all the time from another thread, as the controller's
 * thread delivers them, while the test takes the permission back. */
static struct xhci *feeder_x;
static volatile bool feeder_done;
static volatile uint32_t feeder_whole, feeder_tries;

static int camera_feeder(void *argument)
{
    (void)argument;
    uint8_t fid = 0, pattern = 100;
    while (!__atomic_load_n(&feeder_done, __ATOMIC_ACQUIRE)) {
        if (feed_picture(feeder_x, fid, pattern, UINT32_MAX))
            __atomic_fetch_add(&feeder_whole, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&feeder_tries, 1, __ATOMIC_RELAXED);
        fid ^= 1;
        pattern++;
        thread_yield();
    }
    return 0;
}

KTEST(a_camera_permission_taken_back_mid_stream_stops_every_picture_and_only_that_apps)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    cam_test_reset(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_config want = { 0 };
    /* Three allowed: the app whose permission is taken back, another app
     * of the same account, and the same app in another account. */
    struct camera_who revoked = { .pid = 7101, .uid = 1000, .subject = "app:camrevoke",
                                  .name = "camrevoke" };
    struct camera_who other = { .pid = 7102, .uid = 1000, .subject = "app:camother",
                                .name = "camother" };
    struct camera_who elsewhere = { .pid = 7103, .uid = 1001, .subject = "app:camrevoke",
                                    .name = "camrevoke" };
    KCHECK(camera_allow(revoked.uid, revoked.subject, revoked.pid));
    KCHECK(camera_allow(other.uid, other.subject, other.pid));
    KCHECK(camera_allow(elsewhere.uid, elsewhere.subject, elsewhere.pid));

    /* Streaming: a picture given, a second one ready and not yet taken. */
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&revoked, &want, &s), 0);
    KCHECK_EQ(cam.alt, 3);
    KCHECK(camera_in_use(revoked.uid, revoked.subject));
    struct camera_frame fr;
    KCHECK(feed_picture(x, 0, 11, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 11));
    KCHECK(feed_picture(x, 1, 22, UINT32_MAX));
    struct camera_status st;
    KCHECK_EQ(camera_status(s, &st), 0);
    KCHECK_EQ(st.frames, 2u);

    /* Pictures keep coming from the controller's side while Settings
     * takes the permission back, as CAMERA_SET does: the table, then the
     * stream. */
    feeder_x = x;
    __atomic_store_n(&feeder_done, false, __ATOMIC_RELEASE);
    feeder_whole = feeder_tries = 0;
    struct thread *t = thread_create("camera feeder", camera_feeder, NULL);
    KCHECK(t != NULL);
    for (int i = 0; i < 2000 && __atomic_load_n(&feeder_whole, __ATOMIC_RELAXED) < 2; i++)
        thread_sleep_ms(1);
    int set = cam_set(revoked.uid, revoked.subject, true, true);
    int stopped = camera_stop_subject(revoked.uid, revoked.subject);
    /* The light is off once the revoke returns (the stop is synchronous). */
    uint8_t alt_after = __atomic_load_n(&cam.alt, __ATOMIC_ACQUIRE);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    struct camera_status at_revoke;
    int status_err = camera_status(s, &at_revoke);
    uint64_t hash_at_revoke = camera_buffer_hash(s);
    /* The feeder goes on trying: the camera's stream is gone. */
    uint32_t tries = __atomic_load_n(&feeder_tries, __ATOMIC_RELAXED);
    for (int i = 0; i < 2000 && __atomic_load_n(&feeder_tries, __ATOMIC_RELAXED) < tries + 20; i++)
        thread_sleep_ms(1);
    thread_sleep_ms(20);
    __atomic_store_n(&feeder_done, true, __ATOMIC_RELEASE);
    KCHECK_EQ(thread_join(t), 0);
    KCHECK_EQ(set, 0);
    KCHECK_EQ(stopped, 1);
    KCHECK_EQ(status_err, 0);
    KCHECK_EQ(alt_after, 0);
    KCHECK(!v.active && !v.configured);
    KCHECK(at_revoke.frames >= 4);                  /* the feeder's did arrive */
    KCHECK(at_revoke.flags & CAMERA_STREAM_STOPPED);
    KCHECK_EQ(at_revoke.flags & CAMERA_STREAM_RUNNING, 0);
    KCHECK_EQ(at_revoke.fps_x100, 0u);

    /* No further picture reaches it: the ready one is not given, nothing
     * more is counted or written, the slot it held is as it was. */
    KCHECK_EQ(camera_frame(s, 0, &fr), -ECANCELED);
    KCHECK_EQ(camera_frame(s, 50, &fr), -ECANCELED);
    KCHECK_EQ(camera_status(s, &st), 0);
    KCHECK_EQ(st.frames, at_revoke.frames);
    KCHECK_EQ(st.given, at_revoke.given);
    KCHECK_EQ(st.damaged, at_revoke.damaged);
    KCHECK_EQ(camera_buffer_hash(s), hash_at_revoke);
    KCHECK(!feed_picture(x, 0, 99, UINT32_MAX));    /* no stream to feed */
    KCHECK_EQ(camera_buffer_hash(s), hash_at_revoke);

    /* The indicator: not in use, the program listed as having just used
     * it (no stream any more); the stream stays stopped. */
    KCHECK(!camera_in_use(revoked.uid, revoked.subject));
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(!(info.flags & CAMERA_IN_USE));
    uint32_t streams = 99;
    KCHECK(camera_listed(revoked.pid, &streams));
    KCHECK_EQ(streams, 0u);
    KCHECK_EQ(camera_stop_subject(revoked.uid, revoked.subject), 0);    /* nothing left */

    /* Only that app's right went: it is refused, the others open. */
    struct kobject *again = NULL;
    KCHECK_EQ(camera_open(&revoked, &want, &again), -EACCES);
    KCHECK(!cam_allowed_now(revoked.uid, revoked.subject));
    KCHECK(cam_allowed_now(other.uid, other.subject));
    KCHECK(cam_allowed_now(elsewhere.uid, elsewhere.subject));
    kobject_put(s);                                 /* the handle's end: no double stop */
    KCHECK_EQ(cam.alt, 0);

    /* The other app streams, and a second revoke of the first app's
     * subject leaves its stream alone. */
    KCHECK_EQ(camera_open(&other, &want, &s), 0);
    KCHECK_EQ(cam.alt, 3);
    KCHECK_EQ(cam_set(revoked.uid, revoked.subject, true, true), 0);
    KCHECK_EQ(camera_stop_subject(revoked.uid, revoked.subject), 0);
    KCHECK(feed_picture(x, 0, 33, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 33));
    KCHECK(camera_in_use(other.uid, other.subject));
    kobject_put(s);
    /* The same app in another account: its own answer, untouched. */
    KCHECK_EQ(camera_open(&elsewhere, &want, &s), 0);
    KCHECK(feed_picture(x, 1, 44, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 44));
    kobject_put(s);
    KCHECK_EQ(cam.alt, 0);

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    cam_test_reset(false);
    camera_test_switch_persist(true);
}

/* A revoke racing the program's exit. The stream's handle and its
 * buffer's (mapped read-only, as CAMERA_BUFFER and SYS_SHM_MAP leave
 * them) are in a real program's table; the program is killed while the
 * permission is taken back. Three ways, in turn: the revoke on another
 * thread, let go by the kill and 0-7 turns later (it meets the program
 * alive, exiting or gone); the revoke run inside the window where the
 * last handle is gone and the stream is still current (the destroy
 * hook, met on purpose); the revoke just before the exit. Every stream is destroyed exactly once, its buffer freed
 * (only the test's own reference left), the camera's slot free for the
 * next program, its light off. */
static volatile uint32_t exit_destroys;
static volatile bool revoke_in_window;
static volatile int window_revoked;

static void camera_count_destroy(void)
{
    __atomic_fetch_add(&exit_destroys, 1, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&revoke_in_window, __ATOMIC_ACQUIRE)) {
        /* Still current, no reference left: the revoke must leave it to
         * the destroy (kobject_try_get at 0), never take it. */
        int set = cam_set(1000, "app:camexit", true, true);
        int stopped = camera_stop_subject(1000, "app:camexit");
        __atomic_store_n(&window_revoked, set == 0 ? stopped : -100, __ATOMIC_RELEASE);
    }
}

static volatile int revoker_go;
static volatile int revoker_result;

static int camera_revoker(void *argument)
{
    /* Started by the kill, then `yields` turns later: early rounds meet
     * the program still alive, later ones its exit under way or done. */
    uint32_t yields = (uint32_t)(uintptr_t)argument;
    while (__atomic_load_n(&revoker_go, __ATOMIC_ACQUIRE) == 0)
        thread_yield();
    for (uint32_t i = 0; i < yields; i++)
        thread_yield();
    int set = cam_set(1000, "app:camexit", true, true);
    int stopped = camera_stop_subject(1000, "app:camexit");
    __atomic_store_n(&revoker_result, set == 0 ? stopped : -100, __ATOMIC_RELEASE);
    return 0;
}

KTEST(a_camera_revoke_racing_its_programs_exit_frees_the_stream_once)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_config want = { 0 };
    exit_destroys = 0;
    camera_test_set_destroy_hook(camera_count_destroy);
    uint64_t raced = camera_test_raced_destroys();
    const uint32_t rounds = 24;
    uint32_t opened = 0, freed = 0, lights_off = 0, idle = 0, window_met = 0;
    uint32_t thread_rounds = 0, thread_found = 0;
    int bad = 0;
    for (uint32_t round = 0; round < rounds && bad == 0; round++) {
        unsigned mode = round % 3;
        cam_test_reset(false);
        const char *argv[] = { "spin", "sleep" };
        struct process *p;
        if (process_spawn("spin", argv, 2, NULL, &p) != 0) {
            bad = 1;
            break;
        }
        struct camera_who who = { .pid = process_pid(p), .uid = 1000,
                                  .subject = "app:camexit", .name = "spin" };
        struct kobject *s = NULL, *shm = NULL;
        uintptr_t at = 0;
        if (!camera_allow(who.uid, who.subject, who.pid) || camera_open(&who, &want, &s) != 0) {
            bad = 2;
        } else {
            opened++;
            /* As the program would hold them: the stream's handle, the
             * buffer's handle and its read-only mapping. */
            if (camera_buffer(s, &shm) != 0 ||
                handle_install(&p->handles, s, RIGHT_READ) < 0 ||
                handle_install(&p->handles, shm, RIGHT_READ) < 0 ||
                process_map_shared(p, shm_from_object(shm), false, &at) != 0)
                bad = 3;
            kobject_put(s);                         /* the program's handle only */
            s = NULL;
            if (bad == 0 && !feed_picture(x, round & 1, (uint8_t)round, UINT32_MAX))
                bad = 4;                            /* it streams */
        }
        struct thread *t = NULL;
        __atomic_store_n(&revoker_go, 0, __ATOMIC_RELEASE);
        revoker_result = -200;
        window_revoked = -200;
        if (bad == 0 && mode == 0) {
            t = thread_create("camera revoker", camera_revoker,
                              (void *)(uintptr_t)(round / 3));
            if (t == NULL)
                bad = 5;
        } else if (bad == 0 && mode == 1) {
            __atomic_store_n(&revoke_in_window, true, __ATOMIC_RELEASE);
        } else if (bad == 0 && mode == 2) {
            if (cam_set(who.uid, who.subject, true, true) != 0 ||
                camera_stop_subject(who.uid, who.subject) != 1)
                bad = 6;
        }
        int killed = process_kill(p);
        __atomic_store_n(&revoker_go, 1, __ATOMIC_RELEASE);
        int code = 0;
        int waited = process_wait(p, &code, false, timer_deadline_ms(5000));
        process_release(p);
        if (t != NULL) {
            (void)thread_join(t);
            thread_rounds++;
            if (revoker_result == 1)
                thread_found++;                     /* before the exit ended it */
            else if (revoker_result != 0)
                bad = 7;
        }
        __atomic_store_n(&revoke_in_window, false, __ATOMIC_RELEASE);
        if (killed != 0 || waited != 0 || code != EXIT_KILLED)
            bad = bad != 0 ? bad : 8;
        if (mode == 1 && bad == 0) {
            if (window_revoked == 1)
                window_met++;
            else
                bad = 9;
        }
        /* Its buffer freed by the stream and the program: only ours left. */
        if (shm != NULL) {
            for (int i = 0; i < 2000 && __atomic_load_n(&shm->references, __ATOMIC_ACQUIRE) != 1;
                 i++)
                thread_sleep_ms(1);
            if (__atomic_load_n(&shm->references, __ATOMIC_ACQUIRE) == 1)
                freed++;
            kobject_put(shm);
        }
        if (alt_becomes_zero(&cam, 1000))
            lights_off++;
        struct camera_info info;
        memset(&info, 0, sizeof info);
        camera_state(&info);
        if (!(info.flags & CAMERA_IN_USE) && !camera_in_use(who.uid, who.subject))
            idle++;
    }
    camera_test_set_destroy_hook(NULL);
    raced = camera_test_raced_destroys() - raced;
    uint32_t destroys = __atomic_load_n(&exit_destroys, __ATOMIC_ACQUIRE);
    /* The slot is free: the next program opens at once. */
    struct camera_who kernel;
    camera_who_of(NULL, &kernel);
    struct kobject *next = NULL;
    int next_open = camera_open(&kernel, &want, &next);
    if (next_open == 0)
        kobject_put(next);
    cam_test_reset(false);
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    camera_test_switch_persist(true);
    kprintf("  camera revoke vs exit: %u rounds, revoke before the exit ended it %u of %u, "
            "in the window %u, met at 0 %lu\n", opened, thread_found, thread_rounds, window_met,
            (unsigned long)raced);
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(opened, rounds);
    KCHECK_EQ(destroys, opened);                    /* each exactly once */
    KCHECK_EQ(freed, opened);
    KCHECK_EQ(lights_off, opened);
    KCHECK_EQ(idle, opened);
    KCHECK_EQ(window_met, rounds / 3);
    KCHECK(raced >= window_met);                    /* the window's revoke saw it at 0 */
    KCHECK_EQ(next_open, 0);
    KCHECK_EQ(after.buffers, before.buffers);
}

/* ===================================================================== *
 * The owner's Legion (24 December 2026): the stream ended on a TRB Error
 * (code 5); the stop after it ignored a Stop Endpoint that left the
 * endpoint running, the camera didn't answer SET_INTERFACE 0, and the
 * ring was freed while the controller could still read it - the IOMMU
 * blocked the read, the controller reported a Host System Error and its
 * reset took the system's USB stick. These would have caught each part.
 * ===================================================================== */

/* Wait (at most `ms`) for the stream to stop being configured. */
static bool stream_unconfigured(struct xhci *x, uint32_t ms)
{
    struct xhci_fake_video v;
    for (uint32_t i = 0; i < ms; i++) {
        xhci_test_fake_video(x, &v);
        if (!v.configured)
            return true;
        thread_sleep_ms(1);
    }
    xhci_test_fake_video(x, &v);
    return !v.configured;
}

/* Per-interval errors lose their interval and go on; a TRB Error (the
 * endpoint in its Error state) is started again by the controller's
 * thread, three times in ten seconds; the fourth ends the stream. */
/* K715 (the Legion, 25 December 2026): the controller refused the very
 * first Isoch TRB of every stream. A stream whose FIRST transfer is
 * refused is started again with the next form (VIDEO FORMS): no BEI,
 * then no BEI and no ISP; the form that works is kept for the device,
 * the next stream starts with it, and the report says which. */
KTEST(a_usb_camera_whose_first_transfer_is_refused_tries_the_other_trb_forms)
{
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.variant, 0u);
    KCHECK(v.oldest_control & (1u << 9));           /* form 0: BEI on the first */
    KCHECK(v.oldest_control & (1u << 2));           /* ...and ISP */

    /* Refused at once: form 1, no BEI on any transfer. */
    xhci_test_fake_set_endpoint(x, v.dci, 4);
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 5, NULL, 0), 0);
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.variant, 1u);
    KCHECK(!(v.oldest_control & (1u << 9)) && (v.oldest_control & (1u << 2)));
    KCHECK(report_has("Isoch TRB form 1 (no BEI)"));
    KCHECK(report_has("the endpoint's context as the controller holds it"));

    /* Refused again: form 2, no BEI and no ISP. */
    xhci_test_fake_set_endpoint(x, v.dci, 4);
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 5, NULL, 0), 0);
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.variant, 2u);
    KCHECK(!(v.oldest_control & (1u << 9)) && !(v.oldest_control & (1u << 2)));
    KCHECK_EQ((v.oldest_control >> 10) & 0x3F, (uint32_t)T_ISOCH);

    /* It works now: pictures come, and the form stays. */
    xhci_test_fake_set_endpoint(x, v.dci, 1);
    KCHECK(feed_picture(x, 0, 21, UINT32_MAX));
    KCHECK(feed_picture(x, 1, 22, UINT32_MAX));
    struct camera_frame fr;
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 22));
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.variant, 2u);

    /* The next stream starts with the form that worked. */
    kobject_put(s);
    s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.variant, 2u);
    KCHECK(!(v.oldest_control & (1u << 9)) && !(v.oldest_control & (1u << 2)));
    kobject_put(s);
    fake_xhci_stop(&f, x);
}

/* K715, the Legion (26 December 2026): every form was refused on the 3 x
 * 1020 setting and the stream ended with nothing delivered. The camera
 * then keeps to one-transaction settings (uvc.c, ONE TRANSACTION ONLY):
 * the next start streams a smaller YUY2 picture on the 1024-byte
 * setting, and the report says so. */
KTEST(a_usb_camera_refused_on_a_multi_transaction_setting_falls_back_to_one)
{
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.td_bytes, 3060u);                   /* 640x480 YUY2: 3 x 1020 */
    /* Refused four times in a row (each form, then the last one again):
     * the stream ends with nothing delivered. */
    for (int i = 0; i < 4 && v.active; i++) {
        xhci_test_fake_set_endpoint(x, v.dci, 4);
        KCHECK_EQ(xhci_test_fake_iso(x, 0, 5, NULL, 0), 0);
        xhci_test_fake_turn(x);
        xhci_test_fake_video(x, &v);
    }
    KCHECK(!v.active);
    KCHECK(report_has("one transaction a service interval only"));
    KCHECK(report_has("Kovalen shows YUY2 320x240"));
    kobject_put(s);
    s = NULL;

    /* The next start: one transaction, the smaller picture. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.td_bytes, 1024u);
    kobject_put(s);
    fake_xhci_stop(&f, x);
}

/* K1140 (a full `make test`): the test above failed at its second OPEN
 * with -EBUSY. The failed stream was being stopped by the ender (which
 * holds a reference while it stops the device), so the program's close
 * was not the last reference, and the OPEN right after it found the old
 * stream still `current`. An OPEN waits for a stream that is ending now
 * (camera.c, AN OPEN WHILE A STREAM ENDS). Here the stop is slowed to 300
 * ms and the close and OPEN come while the ender is inside it. */
KTEST(a_camera_closed_while_its_failed_stream_is_stopped_opens_again)
{
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    cam.slow_stop_ms = 300;
    uint32_t begun = __atomic_load_n(&cam.stops_begun, __ATOMIC_ACQUIRE);
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 6, NULL, 0), 0);    /* it halts: the ender ends it */
    for (int i = 0; i < 2000 && __atomic_load_n(&cam.stops_begun, __ATOMIC_ACQUIRE) == begun;
         i++)
        thread_sleep_ms(1);
    /* Inside the ender's stop now (it holds its reference): the program's
     * close is not the last one, and its OPEN comes at once. */
    bool stopping = __atomic_load_n(&cam.stops_begun, __ATOMIC_ACQUIRE) != begun;
    kobject_put(s);
    s = NULL;
    uint64_t t0 = timer_uptime_ms();
    int again = camera_open(&who, &want, &s);
    uint64_t waited = timer_uptime_ms() - t0;
    uint8_t alt = __atomic_load_n(&cam.alt, __ATOMIC_ACQUIRE);
    if (s != NULL)
        kobject_put(s);
    cam.slow_stop_ms = 0;
    fake_xhci_stop(&f, x);
    camera_test_switch_persist(true);
    KCHECK(stopping);
    KCHECK_EQ(again, 0);                            /* not -EBUSY */
    KCHECK_EQ(alt, 3);                              /* the new stream runs */
    KCHECK(waited < 5000);                          /* the old stop's time, not the limit */
}

KTEST(a_usb_camera_stream_goes_on_after_transfer_errors_and_a_trb_error)
{
    struct dma_stats before, during, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.endpoint_state, 1u);                /* Running after Configure */
    dma_get_stats(&during);

    /* 1500 transaction errors among 2500 good intervals: lost intervals,
     * not the end (before: more than 1000 in a second gave it up). */
    for (int i = 0; i < 2500; i++) {
        KCHECK_EQ(xhci_test_fake_iso(x, 0, 1, NULL, 0), 0);
        if (i < 1500)
            KCHECK_EQ(xhci_test_fake_iso(x, 0, 4, NULL, 0), 0);
    }
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.transaction, 1500u);
    KCHECK_EQ(v.pending, (uint32_t)USBV_TDS);
    struct camera_frame fr;
    KCHECK(feed_picture(x, 0, 12, UINT32_MAX));
    KCHECK(feed_picture(x, 1, 13, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 13));

    /* A TRB Error: the endpoint is in its Error state (xHCI 4.8.3). */
    xhci_test_fake_set_endpoint(x, v.dci, 4);
    uint32_t dequeues = f.seen[T_SET_DEQUEUE];
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 5, NULL, 0), 0);
    xhci_test_fake_video(x, &v);
    KCHECK(v.needs_restart && !v.active && v.configured);
    KCHECK_EQ(v.trb_errors, 1u);
    KCHECK_EQ((v.bad_trb_control >> 10) & 0x3F, (uint32_t)T_ISOCH); /* kept */
    KCHECK_EQ(v.variant, 0u);           /* after good transfers: no other form */
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 1, NULL, 0), -ENOENT);
    xhci_test_fake_turn(x);                         /* the controller's thread */
    xhci_test_fake_video(x, &v);
    KCHECK(v.active && !v.needs_restart && !v.broken);
    KCHECK_EQ(v.restarts, 1u);
    KCHECK_EQ(v.pending, (uint32_t)USBV_TDS);
    KCHECK_EQ(f.seen[T_SET_DEQUEUE], dequeues + 1);
    xhci_test_fake_set_endpoint(x, v.dci, 1);       /* the doorbell ran it */
    KCHECK(feed_picture(x, 0, 14, UINT32_MAX));
    KCHECK(feed_picture(x, 1, 15, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 15));
    KCHECK(report_has("1 TRB Error"));
    KCHECK(report_has("the first TRB the controller refused"));
    KCHECK(report_has("endpoint started again 1 time"));

    /* A halted endpoint after a babble: Reset Endpoint, then started. */
    uint32_t resets = f.seen[T_RESET_EP];
    xhci_test_fake_set_endpoint(x, v.dci, 2);
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 3, NULL, 0), 0);
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.restarts, 2u);
    KCHECK_EQ(f.seen[T_RESET_EP], resets + 1);

    /* Two more in ten seconds: the third is started, the fourth ends it. */
    for (int round = 0; round < 2; round++) {
        xhci_test_fake_set_endpoint(x, v.dci, 4);
        KCHECK_EQ(xhci_test_fake_iso(x, 0, 5, NULL, 0), 0);
        xhci_test_fake_turn(x);
        xhci_test_fake_video(x, &v);
        if (round == 0) {
            KCHECK(v.active);
            KCHECK_EQ(v.restarts, 3u);
        }
    }
    KCHECK(!v.active);
    KCHECK_EQ(v.restarts, 3u);
    KCHECK_EQ(camera_frame(s, 100, &fr), -EIO);
    /* The ender stopped it: dropped, setting 0 - and not one page given
     * back while the slot lives (STREAM PAGES). */
    KCHECK(stream_unconfigured(x, 2000));
    KCHECK(alt_becomes_zero(&cam, 2000));
    xhci_test_fake_video(x, &v);
    KCHECK(v.pages && !v.broken);
    KCHECK_EQ(v.endpoint_state, 0u);                /* dropped: Disabled */
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, during.buffers);
    KCHECK(report_has("it ended on its own: the stream's endpoint failed 4 times"));
    kobject_put(s);

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    camera_test_switch_persist(true);
}

/* A stop frees nothing the controller can reach: the endpoint must be
 * seen stopped (a Context State Error with the endpoint still running is
 * stopped again), it is dropped before SET_INTERFACE 0, an unanswered
 * SET_INTERFACE 0 is tried again, and the pages stay with the device -
 * reused by the next start, freed when its slot is disabled, kept for
 * good when the endpoint can't be stopped. */
KTEST(a_usb_camera_stop_never_frees_what_the_controller_can_reach)
{
    struct dma_stats before, during, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    cam.configures = &f.seen[T_CONFIGURE_EP];
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    dma_get_stats(&during);
    struct xhci_fake_video v;

    /* Stop answered "context state" twice while it still runs, and the
     * camera doesn't answer the first SET_INTERFACE 0. */
    uint32_t stops = f.seen[T_STOP_EP];
    f.stop_cse_running = 2;
    cam.fail_alt0 = 1;
    kobject_put(s);
    KCHECK_EQ(f.seen[T_STOP_EP], stops + 3);
    KCHECK_EQ(cam.configures_at_alt0, 2u);          /* dropped before setting 0 */
    KCHECK_EQ(cam.alt, 0);                          /* the second try */
    xhci_test_fake_video(x, &v);
    KCHECK(!v.configured && v.pages && !v.broken);
    KCHECK_EQ(v.stop_retries, 2u);
    KCHECK_EQ(v.alt0_failures, 0u);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, during.buffers);       /* nothing given back */

    /* The next start reuses the pages; its stream works. */
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, during.buffers);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.pending, (uint32_t)USBV_TDS);
    KCHECK_EQ((v.trb_control >> 10) & 0x3F, (uint32_t)T_ISOCH);   /* the ring starts afresh */
    struct camera_frame fr;
    KCHECK(feed_picture(x, 0, 21, UINT32_MAX));
    KCHECK_EQ(camera_frame(s, 100, &fr), 0);
    KCHECK(picture_is(s, &fr, 21));

    /* (SET_INTERFACE 0 never answered: K716's test below.) */

    /* The endpoint never stops: the device is broken, SET_INTERFACE 0 is
     * not sent, and every page it had is kept, never reused. */
    struct xhci_fake_status status;
    xhci_test_fake_status(x, &status);
    uint64_t kept = status.kept_pages;
    f.stop_cse_running = 100;
    kobject_put(s);
    f.stop_cse_running = 0;
    xhci_test_fake_video(x, &v);
    KCHECK(v.broken);
    KCHECK_EQ(cam.alt, 3);
    xhci_test_fake_turn(x);                         /* retire_broken */
    xhci_test_fake_status(x, &status);
    KCHECK(status.kept_pages >= kept + 1 + USBV_TDS);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, during.buffers);       /* kept, not freed */

    fake_xhci_stop(&f, x);                          /* gives the kept ones back */
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    camera_test_switch_persist(true);
}

/* K716: a camera that answers neither SET_INTERFACE 0 may go on
 * streaming to nobody, its light on. Its endpoint is dropped first (the
 * controller is safe); then it is retired: its USB 2 port turned off,
 * its pages kept, and the port left free to attach it afresh - the reset
 * of that attach puts it back to setting 0, so a built-in webcam comes
 * back without a replug. */
KTEST(a_usb_camera_that_refuses_setting_zero_is_turned_off_and_reset)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    cam.configures = &f.seen[T_CONFIGURE_EP];
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    size_t cameras = camera_test_devices();
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    KCHECK_EQ(cam.alt, 3);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    uint32_t off_before = v.ports_off;

    cam.fail_alt0 = 2;                              /* both tries unanswered */
    kobject_put(s);
    KCHECK_EQ(cam.configures_at_alt0, 2u);          /* dropped before setting 0 */
    xhci_test_fake_video(x, &v);
    KCHECK(!v.configured);
    KCHECK_EQ(v.alt0_failures, 1u);
    KCHECK(report_has("alternate setting 0 refused 1 time (last code 256)"));
    struct xhci_fake_status status;
    xhci_test_fake_status(x, &status);
    KCHECK(status.broken);                          /* to be retired */

    xhci_test_fake_turn(x);                         /* retire_broken */
    xhci_test_fake_video(x, &v);
    KCHECK_EQ(v.ports_off, off_before + 1);
    KCHECK(v.portsc & 2u);                          /* PED written 1: disable */
    xhci_test_fake_status(x, &status);
    KCHECK(!status.device);                         /* forgotten, pages kept */
    KCHECK_EQ(status.port_failed, 0u);              /* attached again next scan */
    KCHECK_EQ(camera_test_devices(), cameras - 1);
    KCHECK(camera_open(&who, &want, &s) < 0);       /* gone until then */

    fake_xhci_stop(&f, x);                          /* gives the kept ones back */
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    camera_test_switch_persist(true);
}

/* A fresh review of wip/camera-fix (24 December 2026): a TRB Error naming
 * the Link TRB (or no TRB) was taken for a stale event and ignored, so a
 * stream whose endpoint sat in its Error state just stopped; an endpoint
 * whose Halted state was written back after its event was never noticed;
 * the refused TRB's physical address went into the log; and a start that
 * failed wiped the last stream's counts. */
KTEST(a_usb_camera_restarts_after_a_link_trb_error_or_a_silent_halt)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    camera_test_switch_persist(false);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    KCHECK_EQ(xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam), 0);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), 0);
    struct xhci_fake_video v;
    xhci_test_fake_video(x, &v);
    uint64_t streams = v.streams;

    /* A TRB Error naming the Link TRB at the ring's end. */
    xhci_test_fake_set_endpoint(x, v.dci, 4);
    KCHECK_EQ(xhci_test_fake_iso_link(x, 5, false), 0);
    xhci_test_fake_video(x, &v);
    KCHECK(v.needs_restart && !v.active);
    KCHECK_EQ(v.trb_errors, 1u);
    KCHECK_EQ(v.bad_slot, 255u);
    KCHECK_EQ((v.bad_trb_control >> 10) & 0x3F, 6u);    /* a Link TRB */
    KCHECK_EQ(v.bad_trb_high, 0u);                      /* no physical address */
    KCHECK(v.bad_trb_low <= 0xFFF);
    KCHECK(report_has("ring slot 255 (the Link TRB)"));
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active && !v.needs_restart);
    KCHECK_EQ(v.restarts, 1u);

    /* A TRB Error naming no TRB at all. */
    xhci_test_fake_set_endpoint(x, v.dci, 4);
    KCHECK_EQ(xhci_test_fake_iso_link(x, 5, true), 0);
    xhci_test_fake_video(x, &v);
    KCHECK(v.needs_restart);
    KCHECK_EQ(v.trb_errors, 2u);
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);
    KCHECK_EQ(v.restarts, 2u);

    /* Halted with no event saying so: noticed once the stream has been
     * silent for 200 ms, then started again. */
    xhci_test_fake_set_endpoint(x, v.dci, 1);
    KCHECK_EQ(xhci_test_fake_iso(x, 0, 1, NULL, 0), 0);
    xhci_test_fake_set_endpoint(x, v.dci, 2);
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active);                               /* not silent long enough */
    KCHECK_EQ(v.restarts, 2u);
    thread_sleep_ms(250);
    xhci_test_fake_turn(x);
    xhci_test_fake_video(x, &v);
    KCHECK(v.active && !v.broken);
    KCHECK_EQ(v.silent_halts, 1u);
    KCHECK_EQ(v.restarts, 3u);
    kobject_put(s);

    /* A start that fails (no bus time) keeps the last stream's counts. */
    f.code[T_CONFIGURE_EP_CMD] = 8;
    KCHECK(camera_open(&who, &want, &s) != 0);
    f.code[T_CONFIGURE_EP_CMD] = 0;
    xhci_test_fake_video(x, &v);
    KCHECK(!v.configured);
    KCHECK_EQ(v.restarts, 3u);
    KCHECK_EQ(v.trb_errors, 2u);
    KCHECK_EQ(v.streams, streams);
    KCHECK(report_has("endpoint started again 3 times (1 found halted with no event)"));

    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    camera_test_switch_persist(true);
}

/* ===================================================================== *
 * K18: the event storm (storm_post) against a disk, a keyboard and a
 * camera. Each runs twice: what a hostile device can make the controller
 * report (codes, residuals, at any time), then with what only a broken
 * controller would add (storm_wild). Fixed seeds: a failure repeats.
 * ===================================================================== */

#define STORM_MS 1500

static void storm_start(struct fake_xhci *f, struct xhci *x, bool wild, uint64_t seed)
{
    uint64_t phys[32];
    xhci_test_fake_rings(x, phys);
    for (int i = 0; i < 32; i++)
        f->storm_rings[i] = phys[i];
    f->storm_rng = seed;
    f->storm_wild = wild;
    f->storm_posted = 0;
    __atomic_store_n(&f->storm, true, __ATOMIC_RELEASE);
}

static void storm_stop(struct fake_xhci *f, struct xhci *x)
{
    __atomic_store_n(&f->storm, false, __ATOMIC_RELEASE);
    thread_sleep_ms(5);                 /* its last batch is on the ring */
    xhci_test_fake_turn(x);             /* ...and read */
}

/* One disk under the storm: SCSI reads and writes of every size while
 * events say anything about them. Every answer is one storage_command may
 * give, never more bytes than asked, never a byte written past the
 * buffer; the controller is never failed by it; nothing leaks. */
static bool disk_storm(bool wild, uint64_t seed, uint32_t *commands_out, uint64_t *posted_out)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    if (x == NULL)
        return false;
    bool ok = xhci_test_fake_device(x, false) == 0;
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);         /* running */
    enum { MAX = 16 * 4096, GUARD = 64 };
    uint8_t *data = kmalloc(MAX + GUARD);
    ok = ok && data != NULL;
    static const uint32_t sizes[] = { 0, 13, 512, 4095, 4096, 4097, 3 * 4096 + 7, MAX };
    uint32_t commands = 0, outcome[4] = { 0 };     /* passed, failed, EIO, ENODEV */
    if (ok) {
        storm_start(&f, x, wild, seed);
        uint64_t end = timer_uptime_ms() + STORM_MS, pick = seed;
        while (ok && timer_uptime_ms() < end) {
            pick = pick * 6364136223846793005ull + 1442695040888963407ull;
            uint32_t length = (pick >> 33) % 4 == 0 ? (uint32_t)(pick >> 40) % (MAX + 1)
                                                    : sizes[(pick >> 35) % 8];
            bool in = (pick >> 50) & 1;
            uint8_t cdb[10] = { in ? 0x28 : 0x2A, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
            memset(data, in ? 0x5A : 0x3C, length);
            memset(data + length, 0xA5, GUARD);
            uint32_t actual = 0xDEADBEEF;
            int r = xhci_test_fake_storage_command(x, cdb, sizeof cdb, in, data, length, &actual);
            if (!(r == 0 || r == 1 || r == -EIO || r == -ENODEV) || actual > length) {
                kprintf("    disk storm: command %u (%u bytes, %s) gave %d, %u bytes\n",
                        commands, length, in ? "in" : "out", r, actual);
                ok = false;
            }
            outcome[r == 0 ? 0 : r == 1 ? 1 : r == -EIO ? 2 : 3]++;
            for (uint32_t k = 0; k < GUARD && ok; k++)
                if (data[length + k] != 0xA5) {
                    kprintf("    disk storm: byte %u past the %u-byte buffer written\n", k,
                            length);
                    ok = false;
                }
            if (++commands % 8 == 0)
                xhci_test_fake_turn(x);
        }
        storm_stop(&f, x);
        struct xhci_fake_status s;
        xhci_test_fake_status(x, &s);
        if (s.failed || s.gone)
            ok = false;
        kprintf("    (%s: %u passed, %u failed, %u EIO, %u gone)\n", wild ? "wild" : "device",
                outcome[0], outcome[1], outcome[2], outcome[3]);
    }
    kfree(data);
    *posted_out = f.storm_posted;
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    *commands_out = commands;
    return ok && after.buffers == before.buffers;
}

KTEST(a_usb_disk_survives_a_storm_of_hostile_transfer_events)
{
    uint32_t commands;
    uint64_t posted;
    KCHECK(disk_storm(false, 0x18D15C0001ull, &commands, &posted));
    kprintf("    (%u commands, %lu events)\n", commands, (unsigned long)posted);
    KCHECK(commands >= 10);
    KCHECK(posted >= 500);
    KCHECK(disk_storm(true, 0x18D15C0002ull, &commands, &posted));
    kprintf("    (%u commands, %lu events)\n", commands, (unsigned long)posted);
    KCHECK(commands >= 10);
    KCHECK(posted >= 500);
}

/* A keyboard: its report endpoint completes with anything; the driver
 * decodes at most its packet, recovers or gives up, and never queues a
 * second report beside the first. */
static bool keyboard_storm(bool wild, uint64_t seed, uint64_t *posted_out)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    if (x == NULL)
        return false;
    bool ok = xhci_test_fake_device(x, true) == 0;
    xhci_test_fake_set_endpoint(x, 1, 1);
    xhci_test_fake_set_endpoint(x, 3, 1);
    if (ok) {
        storm_start(&f, x, wild, seed);
        uint64_t end = timer_uptime_ms() + STORM_MS;
        while (ok && timer_uptime_ms() < end) {
            xhci_test_fake_turn(x);
            struct xhci_fake_status s;
            xhci_test_fake_status(x, &s);
            if (s.hid_pending > 1 || s.failed) {
                kprintf("    keyboard storm: %u reports queued, failed %d\n", s.hid_pending,
                        s.failed);
                ok = false;
            }
            thread_sleep_ms(1);
        }
        storm_stop(&f, x);
    }
    *posted_out = f.storm_posted;
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    return ok && after.buffers == before.buffers;
}

KTEST(a_usb_keyboard_survives_a_storm_of_hostile_transfer_events)
{
    uint64_t posted;
    KCHECK(keyboard_storm(false, 0x18CB0001ull, &posted));
    KCHECK(posted >= 500);
    KCHECK(keyboard_storm(true, 0x18CB0002ull, &posted));
    KCHECK(posted >= 500);
}

/* A camera streaming: its isochronous transfers complete with anything.
 * Every payload handed on is at most a transfer's size, a picture given
 * is never bigger than its slot, the ring never overruns, the stream is
 * given up or restarted cleanly, and closing and unplugging free all. */
static bool camera_storm(bool wild, uint64_t seed, uint64_t *posted_out)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    if (x == NULL)
        return false;
    static uint8_t cfg[1024];
    size_t n = tcfg_build(cfg, sizeof cfg);
    static struct fake_camera cam;
    memset(&cam, 0, sizeof cam);
    bool ok = xhci_test_fake_camera(x, cfg, n, 3, camera_answer, &cam) == 0;
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    ok = ok && camera_open(&who, &want, &s) == 0;
    if (ok) {
        xhci_test_fake_set_endpoint(x, 3, 1);
        storm_start(&f, x, wild, seed);
        uint64_t end = timer_uptime_ms() + STORM_MS;
        while (ok && timer_uptime_ms() < end) {
            xhci_test_fake_turn(x);
            struct xhci_fake_video v;
            xhci_test_fake_video(x, &v);
            if (v.pending > USBV_TDS) {
                kprintf("    camera storm: %u transfers queued\n", v.pending);
                ok = false;
            }
            struct camera_frame fr;
            if (camera_frame(s, 0, &fr) == 0 && fr.bytes > 640u * 480u * 2u) {
                kprintf("    camera storm: a %u-byte picture\n", fr.bytes);
                ok = false;
            }
            thread_sleep_ms(1);
        }
        storm_stop(&f, x);
    }
    if (s != NULL)
        kobject_put(s);
    xhci_test_fake_unplug(x);
    *posted_out = f.storm_posted;
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    return ok && after.buffers == before.buffers;
}

KTEST(a_usb_camera_survives_a_storm_of_hostile_transfer_events)
{
    camera_test_switch_persist(false);
    uint64_t posted;
    KCHECK(camera_storm(false, 0x18CA0001ull, &posted));
    KCHECK(posted >= 500);
    KCHECK(camera_storm(true, 0x18CA0002ull, &posted));
    KCHECK(posted >= 500);
    camera_test_switch_persist(true);
}

/* K1070: a flapping port. Port 1 of the pretend controller says
 * "connected, connect change" at every scan (its change bits are RAM:
 * clearing them writes 1s, which stay), and its port never enables, so
 * every attach fails at once. Before K1070 each connect change started
 * the attach tries afresh: an attach at every scan, without end. Now the
 * port gets `max` re-plugs in its window, then rests - and is tried
 * again by itself once it has been still for the quiet time. */
#define F_PORTSC1       (FAKE_OP + 0x400)

KTEST(xhci_a_flapping_port_rests_after_its_replug_limit)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    enum { MAX = 3, QUIET_MS = 300 };
    xhci_test_fake_replug_limits(x, MAX, 60000, QUIET_MS);
    /* Connected, powered, high speed; CSC and PRC set (PRC: a port reset
     * ends at once); PED never set: the attach fails at its reset. */
    const uint32_t flapping = 1u | 1u << 9 | 3u << 10 | 1u << 17 | 1u << 21;
    fset(&f, F_PORTSC1, flapping);
    struct xhci_fake_status status;
    for (int scan = 0; scan < 3 * MAX; scan++) {
        fset(&f, F_PORTSC1, freg(&f, F_PORTSC1) | flapping);
        xhci_test_fake_scan(x);
    }
    xhci_test_fake_status(x, &status);
    KCHECK_EQ(status.attaches, (uint64_t)MAX);      /* not one per scan */
    KCHECK(status.port_resting);
    KCHECK(!status.device);

    /* Still flapping: the rest goes on (each change pushes its end). */
    thread_sleep_ms(QUIET_MS / 2);
    fset(&f, F_PORTSC1, freg(&f, F_PORTSC1) | flapping);
    xhci_test_fake_scan(x);
    thread_sleep_ms(QUIET_MS / 2 + 50);
    fset(&f, F_PORTSC1, freg(&f, F_PORTSC1) | flapping);
    xhci_test_fake_scan(x);
    xhci_test_fake_status(x, &status);
    KCHECK_EQ(status.attaches, (uint64_t)MAX);
    KCHECK(status.port_resting);

    /* Still for the quiet time (no change bits): tried again, once. */
    fset(&f, F_PORTSC1, 1u | 1u << 9 | 3u << 10);
    thread_sleep_ms(QUIET_MS + 50);
    xhci_test_fake_scan(x);
    xhci_test_fake_status(x, &status);
    KCHECK(!status.port_resting);
    KCHECK_EQ(status.attaches, (uint64_t)MAX + 1);

    fset(&f, F_PORTSC1, 0);                         /* unplugged */
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
}

/*
 * K1070 (audit 10, drivers): a bulk transfer took the first event for its
 * endpoint as its own completion, whichever TRB it named - an earlier
 * transfer's answer that came after the 5 ms drain of a time-out's
 * recovery (or a hostile device's) ended it early, with the full length
 * counted as moved. Now an event naming none of the transfer's TRBs is
 * stale: passed over, counted, and the real completion (short by 100
 * bytes here) is the one that counts.
 */
KTEST(a_usb_bulk_transfer_passes_over_an_earlier_transfers_late_event)
{
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    if (x == NULL)
        return;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);         /* running */
    uint64_t phys[32];
    xhci_test_fake_rings(x, phys);
    f.storm_rings[3] = phys[3];                         /* bulk IN */
    f.late_dci = 3;
    uint64_t stale = xhci_test_stale_bulk_events();
    __atomic_store_n(&f.late_step, 1, __ATOMIC_RELEASE);
    uint32_t actual = 0;
    uint32_t code = xhci_test_fake_bulk_in(x, 4096, &actual);
    KCHECK_EQ(code, 1u);                                /* a short one: success */
    KCHECK_EQ(actual, 4096u - 100u);                    /* the real answer's length */
    KCHECK_EQ(f.late_step, 3u);
    KCHECK_EQ(xhci_test_stale_bulk_events(), stale + 1);
    struct xhci_fake_status st;
    xhci_test_fake_status(x, &st);
    KCHECK(!st.failed && !st.broken);
    fake_xhci_stop(&f, x);
}

/* ---------------------------------- K1190, disks wait without the lock -- */

/* A bulk IN transfer on a thread of its own: the fake disk's data stage. */
struct waiting_bulk {
    struct xhci *x;
    volatile uint32_t code;
    uint32_t actual;
    volatile bool ended;
    uint64_t ended_ms;
};

static int waiting_bulk_main(void *argument)
{
    struct waiting_bulk *w = argument;
    w->code = xhci_test_fake_bulk_in(w->x, 4096, &w->actual);
    w->ended_ms = timer_uptime_ms();
    __atomic_store_n(&w->ended, true, __ATOMIC_RELEASE);
    return 0;
}

/* Start a waiting bulk transfer on the fake disk; true once its TRB is
 * on the ring (the fake answers no transfer: it waits). */
static bool start_waiting_bulk(struct xhci *x, struct waiting_bulk *w, struct thread **t)
{
    uint64_t phys[32];
    xhci_test_fake_rings(x, phys);
    const volatile struct ftrb *ring = phys_to_virt(phys[3]);
    memset(w, 0, sizeof *w);
    w->x = x;
    *t = thread_create("xhci waiting bulk", waiting_bulk_main, w);
    if (*t == NULL)
        return false;
    uint64_t deadline = timer_uptime_ms() + 2000;
    while (!(ring[0].control & 1) && timer_uptime_ms() < deadline)
        thread_sleep_ms(1);
    thread_sleep_ms(20);                /* past its spin: asleep, unlocked */
    return (ring[0].control & 1) != 0 && !w->ended;
}

/*
 * K1190 (audit 10 drivers): a disk's transfer held the controller's lock
 * until the disk answered - up to 20 s - so a stalled disk held up the
 * keyboards' recovery, the cameras and the port scan. Now, while the
 * transfer waits (here for a disk that never answers, its limit cut to
 * 1.5 s), the lock is free within milliseconds and a command runs at
 * once; at its limit the transfer still times out, recovered as before
 * (Stop Endpoint, Set TR Dequeue Pointer), the device not broken.
 */
KTEST(a_stalled_usb_disk_transfer_does_not_hold_the_controller)
{
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    if (x == NULL)
        return;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);         /* running */
    xhci_test_fake_bulk_timeout(x, 1500);
    uint32_t stops = f.seen[T_STOP_EP], moves = f.seen[T_SET_DEQUEUE];
    static struct waiting_bulk w;
    struct thread *t = NULL;
    bool waiting = start_waiting_bulk(x, &w, &t);
    uint64_t before = timer_uptime_ms();
    mutex_lock(xhci_test_fake_lock(x));
    uint64_t locked_after = timer_uptime_ms() - before;
    mutex_unlock(xhci_test_fake_lock(x));
    before = timer_uptime_ms();
    uint32_t noop = xhci_test_fake_command(x, T_NOOP_CMD);
    uint64_t command_after = timer_uptime_ms() - before;
    bool still_waiting = !__atomic_load_n(&w.ended, __ATOMIC_ACQUIRE);
    if (t != NULL)
        thread_join(t);
    struct xhci_fake_status st;
    xhci_test_fake_status(x, &st);
    uint32_t stops_seen = f.seen[T_STOP_EP] - stops, moves_seen = f.seen[T_SET_DEQUEUE] - moves;
    fake_xhci_stop(&f, x);
    KCHECK(t != NULL);
    KCHECK(waiting);
    kprintf("    (lock free after %lu ms, a command took %lu ms)\n",
            (unsigned long)locked_after, (unsigned long)command_after);
    KCHECK(locked_after < 100);                         /* not 1.5 s      */
    KCHECK_EQ(noop, 1u);
    KCHECK(command_after < 200);
    KCHECK(still_waiting);                              /* ...meanwhile   */
    KCHECK_EQ(w.code, XHCI_TEST_CC_TIMEOUT);
    KCHECK_EQ(w.actual, 0u);
    KCHECK_EQ(stops_seen, 1u);                          /* recovered      */
    KCHECK_EQ(moves_seen, 1u);
    KCHECK(!st.failed && !st.broken && st.device);
}

/*
 * K1190: while a disk's transfer waits without the lock, its device may
 * be unplugged (the port scan disables the slot and frees its pages) or
 * its controller stopped by the IOMMU. Either ends the wait at once -
 * well inside the 20 s limit - and the unplugged device is never touched
 * again (CC_GONE: -ENODEV to msc.c); nothing leaks.
 */
KTEST(a_usb_disk_transfer_ends_at_once_when_its_device_goes)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    static struct fake_xhci f;
    static struct waiting_bulk w;
    struct thread *t = NULL;

    /* Unplugged. */
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    if (x == NULL)
        return;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);
    bool waiting = start_waiting_bulk(x, &w, &t);
    uint64_t unplugged = timer_uptime_ms();
    xhci_test_fake_unplug(x);
    if (t != NULL)
        thread_join(t);
    uint64_t took = w.ended_ms - unplugged;
    struct xhci_fake_status st;
    xhci_test_fake_status(x, &st);
    fake_xhci_stop(&f, x);
    KCHECK(t != NULL && waiting);
    KCHECK_EQ(w.code, XHCI_TEST_CC_GONE);
    KCHECK(took < 1000);
    KCHECK(!st.device && !st.failed);

    /* The controller stopped by the IOMMU. */
    x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    if (x == NULL)
        return;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);
    t = NULL;
    waiting = start_waiting_bulk(x, &w, &t);
    uint64_t stopped = timer_uptime_ms();
    xhci_test_fake_iommu_stop(x);
    if (t != NULL)
        thread_join(t);
    took = w.ended_ms - stopped;
    xhci_test_fake_turn(x);                             /* given up */
    xhci_test_fake_status(x, &st);
    fake_xhci_stop(&f, x);
    dma_get_stats(&after);
    KCHECK(t != NULL && waiting);
    KCHECK_EQ(w.code, XHCI_TEST_CC_BROKEN);
    KCHECK(took < 1000);
    KCHECK(st.gone && !st.device);
    KCHECK_EQ(after.buffers, before.buffers);
}

/*
 * K1190, the fresh review's F1: every transfer's end upped the disk's
 * semaphore, but only a thread asleep on it took the up - most transfers
 * end while their thread still reads the event ring itself - so the ups
 * piled up (about 48 000 per GB copied), and every later long wait (a
 * disk spinning up) ran through them in quick wake-ups for nothing: an
 * event ring read, a register read and the controller's lock taken each
 * time. Now bulk() empties the semaphore before each transfer. Here 100
 * transfers the fake answers at once, then one it never answers (its
 * limit cut to 300 ms): that wait wakes for nothing not once.
 */
KTEST(a_usb_disk_slow_transfer_after_fast_ones_sleeps_quietly)
{
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    if (x == NULL)
        return;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);         /* running */
    uint64_t phys[32];
    xhci_test_fake_rings(x, phys);
    f.storm_rings[3] = phys[3];                         /* bulk IN */
    f.answer_index = 0;
    f.answer_bulk = true;
    unsigned fast_ok = 0;
    for (int i = 0; i < 100; i++) {
        uint32_t actual = 0;
        if (xhci_test_fake_bulk_in(x, 4096, &actual) == 1u && actual == 4096)
            fast_ok++;
    }
    f.answer_bulk = false;
    xhci_test_fake_bulk_timeout(x, 300);
    uint32_t actual = 0;
    uint32_t code = xhci_test_fake_bulk_in(x, 4096, &actual);
    uint32_t empty = xhci_test_fake_storage_empty_wakes(x);
    struct xhci_fake_status st;
    xhci_test_fake_status(x, &st);
    fake_xhci_stop(&f, x);
    kprintf("    (%u fast transfers, then %u wake-up(s) for nothing)\n", fast_ok, empty);
    KCHECK_EQ(fast_ok, 100u);
    KCHECK_EQ(code, XHCI_TEST_CC_TIMEOUT);
    KCHECK_EQ(empty, 0u);
    KCHECK(!st.failed && !st.broken && st.device);
}

/* ------------------------- K1380, one SCSI command at a time per disk -- */

/* A whole SCSI command (READ (10) of a page) on a thread of its own. */
struct scsi_command_job {
    struct xhci *x;
    uint8_t data[4096];
    volatile int result;
    volatile bool ended;
};

static int scsi_command_main(void *argument)
{
    struct scsi_command_job *w = argument;
    static const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 8, 0 };
    uint32_t actual = 0;
    w->result = xhci_test_fake_storage_command(w->x, cdb, sizeof cdb, true, w->data,
                                               sizeof w->data, &actual);
    __atomic_store_n(&w->ended, true, __ATOMIC_RELEASE);
    return 0;
}

/* TRBs the driver has put on a ring so far (cycle bit set; the fake's
 * rings start zeroed with cycle state 1). */
static uint32_t trbs_on_ring(uint64_t phys)
{
    const volatile struct ftrb *ring = phys_to_virt(phys);
    uint32_t n = 0;
    for (uint32_t i = 0; i < 16; i++)
        if (ring[i].control & 1)
            n++;
    return n;
}

/*
 * K1380 (the owner on the Legion, release a96fd1b: Files hung "not
 * responding", its processes could not be ended, the restart hung). Since
 * K1190 bulk() lets the controller's lock go while the device answers -
 * and that lock was all that kept two SCSI commands on one disk apart. A
 * disk is read by many threads at once (programs' reads, the flusher, the
 * vault on top), so a second command wrote its CBW into the same msc_buf,
 * queued it beside the first one's and took over the one waiting slot:
 * the first command's answer was passed over as stale, the stick saw two
 * CBWs at once (Bulk-Only allows one), and every command ran into its 20 s
 * limit and a reset, again and again. Now a command holds the disk from
 * its CBW to its CSW: while one waits (here for a disk that never
 * answers), a second command on the same disk queues nothing - only the
 * first CBW is on the bulk OUT ring.
 */
KTEST(a_usb_disk_runs_one_scsi_command_at_a_time)
{
    static struct fake_xhci f;
    struct xhci *x = fake_xhci_start(&f);
    KCHECK(x != NULL);
    if (x == NULL)
        return;
    KCHECK_EQ(xhci_test_fake_device(x, false), 0);
    for (uint32_t dci = 1; dci <= 4; dci++)
        xhci_test_fake_set_endpoint(x, dci, 1);         /* running */
    xhci_test_fake_bulk_timeout(x, 1000);
    uint64_t phys[32];
    xhci_test_fake_rings(x, phys);
    static struct scsi_command_job a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.x = b.x = x;
    struct thread *ta = thread_create("usb command a", scsi_command_main, &a);
    uint64_t deadline = timer_uptime_ms() + 2000;
    while (ta != NULL && trbs_on_ring(phys[4]) == 0 && timer_uptime_ms() < deadline)
        thread_sleep_ms(1);
    uint32_t first = trbs_on_ring(phys[4]);
    thread_sleep_ms(20);                /* a: past its spin, waiting unlocked */
    struct thread *tb = thread_create("usb command b", scsi_command_main, &b);
    thread_sleep_ms(200);               /* b: had it run, its CBW is queued   */
    uint32_t both = trbs_on_ring(phys[4]);
    bool a_waiting = !__atomic_load_n(&a.ended, __ATOMIC_ACQUIRE);
    if (ta != NULL)
        thread_join(ta);
    if (tb != NULL)
        thread_join(tb);
    struct xhci_fake_status st;
    xhci_test_fake_status(x, &st);
    fake_xhci_stop(&f, x);
    kprintf("    (CBWs queued: %u, then %u while the first waited; results %d, %d)\n", first,
            both, a.result, b.result);
    KCHECK(ta != NULL && tb != NULL);
    KCHECK_EQ(first, 1u);
    KCHECK(a_waiting);                  /* the window the test looks into */
    KCHECK_EQ(both, 1u);                /* b waited its turn: no second CBW */
    KCHECK(a.result < 0 && b.result < 0);       /* a disk that never answers */
    KCHECK(!st.failed);
}
