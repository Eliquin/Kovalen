/*
 * pci_test.c - tests for the PCI legacy-interrupt rule (K66).
 *
 * A polled device must keep its INTx line switched off: on a line it
 * shares with a device that does use interrupts, nobody would claim its
 * interrupts and the kernel would mask the line - deafening the other
 * device. pci_enable() therefore switches INTx off, and only pci_intx()
 * (called by a driver after registering its handler) lets it through.
 *
 * The test machine has several such devices: the NVMe SSD, the HD Audio
 * controller and the xHCI USB controller are polled; the AHCI controllers
 * and the e1000 network card use their (sometimes shared) lines. In the
 * IOMMU run the NVMe SSD shares IRQ 10 with the chipset's AHCI controller,
 * so a polled device with INTx on would also show up there as a masked
 * line (tests/run-tests.sh fails on that message).
 */
#include "test/ktest.h"
#include "drivers/pci.h"
#include "arch/x86_64/cpu.h"

KTEST(pci_polled_devices_keep_intx_off)
{
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        enum pci_intx_state state = pci_intx_state(d);
        if (state == PCI_INTX_OFF) {
            if (!pci_intx_disabled(d))
                ktest_fail(ktest_ctx, __FILE__, __LINE__,
                           "%02x:%02x.%u (%04x:%04x) is polled but its INTx is on", d->bus,
                           d->slot, d->function, d->vendor_id, d->device_id);
        } else if (state == PCI_INTX_ON) {
            KCHECK(!pci_intx_disabled(d));
        }
    }
    /* The polled NVMe SSD of the test machine must be among them. */
    const struct pci_device *nvme = pci_find_class(0x01, 0x08, 0x02, 0);
    if (nvme != NULL && pci_intx_state(nvme) != PCI_INTX_NOT_ENABLED)
        KCHECK_EQ(pci_intx_state(nvme), PCI_INTX_OFF);
}

KTEST(pci_enable_switches_intx_off_and_pci_intx_back_on)
{
    /* Any enabled device will do: switch its line on and off again and
     * put it back as it was. Prefer a polled one (no handler to upset). */
    const struct pci_device *d = NULL;
    for (size_t i = 0; i < pci_device_count() && d == NULL; i++)
        if (pci_intx_state(pci_device_at(i)) == PCI_INTX_OFF)
            d = pci_device_at(i);
    if (d == NULL)
        return;                         /* nothing enabled and polled here */
    KCHECK(pci_intx_disabled(d));
    /* Interrupts off meanwhile: a line asserted for that moment reaches
     * no processor, and goes quiet again with INTx off. */
    uint64_t flags = irq_save();
    pci_intx(d, true);
    bool on = !pci_intx_disabled(d) && pci_intx_state(d) == PCI_INTX_ON;
    pci_intx(d, false);
    irq_restore(flags);
    KCHECK(on);
    KCHECK(pci_intx_disabled(d));
    KCHECK_EQ(pci_intx_state(d), PCI_INTX_OFF);
}

KTEST(pci_untracked_device_reads_as_not_enabled)
{
    /* A copy is not one of the scanned devices: not tracked, no crash. */
    if (pci_device_count() == 0)
        return;
    struct pci_device copy = *pci_device_at(0);
    KCHECK_EQ(pci_intx_state(&copy), PCI_INTX_NOT_ENABLED);
}
