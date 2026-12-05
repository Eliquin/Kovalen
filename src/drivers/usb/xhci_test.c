/*
 * xhci_test.c - K19: a controller given up during setup gives back its
 * pages only if it never had their addresses.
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
