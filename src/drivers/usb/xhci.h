/* xhci.h - USB 3 host controllers (xHCI): keyboards and mice. See xhci.c. */
#ifndef DRIVERS_USB_XHCI_H
#define DRIVERS_USB_XHCI_H

#include <stddef.h>

/* Find the xHCI controllers on the PCI bus and start a thread for each,
 * which sets it up and then serves its keyboards and mice. Returns how
 * many were found. Needs pci_init(), the scheduler and the timer. */
size_t xhci_init(void);

#endif
