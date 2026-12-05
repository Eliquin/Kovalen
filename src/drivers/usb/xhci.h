/* xhci.h - USB 3 host controllers (xHCI): keyboards and mice. See xhci.c. */
#ifndef DRIVERS_USB_XHCI_H
#define DRIVERS_USB_XHCI_H

#include <stddef.h>
#include <stdint.h>

/* Find the xHCI controllers on the PCI bus and start a thread for each,
 * which sets it up and then serves its keyboards and mice. Returns how
 * many were found. Needs pci_init(), the scheduler and the timer. */
size_t xhci_init(void);

/* Controllers given up after they had our rings' addresses: their pages
 * are kept for good, since a controller may still write them (K19). */
uint64_t xhci_controllers_leaked(void);

/* Every USB device the controllers set up (port, speed, ids, class, what
 * it is used as), for the System Monitor. Asks no device anything. */
struct hwinfo_usb;
void xhci_describe(struct hwinfo_usb *out);

/* For the tests (xhci_test.c): set up a pretend controller whose
 * registers are `size` bytes of RAM at `regs`, with no PCI device (so
 * DMA addresses are physical), and give up on it as a real one would be
 * if it fails. Returns XHCI_FAKE_* or -ENOMEM. Pages kept because the
 * controller had their addresses are listed in *kept for the test to
 * free: pretend hardware never writes them. */
#define XHCI_FAKE_SCRATCH 8
struct xhci_fake_pages {
    void    *dcbaa, *erst, *events, *cmd, *scratch_array;
    void    *scratch_pages[XHCI_FAKE_SCRATCH];
    uint32_t scratch_count;
};
enum {
    XHCI_FAKE_RUNNING,                  /* it started (pages freed after)  */
    XHCI_FAKE_FAILED,                   /* given up before the rings       */
    XHCI_FAKE_FAILED_PROGRAMMED,        /* given up after: pages kept      */
};
int xhci_start_fake(volatile uint8_t *regs, size_t size, struct xhci_fake_pages *kept);

/* For the tests: the first controller's interrupts (pci_msi.h) and how
 * often its thread woke up. present = false if there is none (yet). */
#include <stdbool.h>
struct xhci_interrupt_info {
    bool     present;
    int      mode;                      /* enum pci_msi_mode               */
    bool     irq;                       /* the thread waits for interrupts */
    uint64_t interrupts;
    uint64_t wakeups;                   /* the serving thread's loop       */
};
void xhci_test_interrupt_info(struct xhci_interrupt_info *out);

#endif
