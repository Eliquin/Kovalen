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
#include "boot/boot_info.h"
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

/* G6: the device that shows the boot picture had its decoding left on
 * while its BARs were sized, and the framebuffer is inside one of them. */
KTEST(pci_boot_picture_device_is_found_and_kept_decoding)
{
    const struct boot_info *boot = boot_info();
    bool display = false;
    for (size_t i = 0; i < pci_device_count(); i++)
        display |= pci_device_at(i)->class_code == 0x03;
    const struct pci_device *d = pci_picture_device();
    if (!boot->framebuffer_present || !display) {
        KCHECK(d == NULL);
        return;
    }
    KCHECK(d != NULL);
    KCHECK_EQ(d->class_code, 0x03);
    KCHECK(pci_read16(d, 0x04) & 0x2);                  /* memory decoding on */
    bool inside = false;
    for (int b = 0; b < 6; b++) {
        const struct pci_bar *bar = &d->bars[b];
        inside |= !bar->is_io && bar->size != 0 && boot->framebuffer_physical >= bar->address &&
                  boot->framebuffer_physical - bar->address < bar->size;
    }
    KCHECK(inside);
}

/* G6: devices kept out. A device the IOMMU stopped gets no bus mastering
 * from pci_enable; a held-off one is not enabled at all and pci_find_class
 * skips it; a powered-off one's configuration space is not touched. */
KTEST(pci_forbidden_held_and_powered_off_devices)
{
    const struct pci_device *d = NULL;
    for (size_t i = 0; i < pci_device_count() && d == NULL; i++) {
        const struct pci_device *p = pci_device_at(i);
        if (p->vendor_id == 0x1234 && p->device_id == 0x11E8)    /* QEMU's edu: no driver */
            d = p;
    }
    if (d == NULL)
        return;
    /* As it was, with INTx kept off: pci_enable below marks it enabled
     * and polled (K66). */
    uint16_t command = (uint16_t)(pci_read16(d, 0x04) | 0x0400);
    pci_forbid_dma(d, true);
    pci_enable(d, true);
    bool forbidden_ok = !(pci_read16(d, 0x04) & 0x4) && (pci_read16(d, 0x04) & 0x2);
    pci_forbid_dma(d, false);
    pci_enable(d, true);
    bool allowed_ok = (pci_read16(d, 0x04) & 0x4) != 0;
    pci_write16(d, 0x04, command);

    pci_hold_off(d, true);
    const struct pci_device *found = NULL;
    for (size_t n = 0; (found = pci_find_class(d->class_code, d->subclass, 0xFF, n)) != NULL;
         n++)
        if (found == d)
            break;
    pci_enable(d, true);
    bool held_ok = found == NULL && pci_read16(d, 0x04) == command && pci_held_off(d);
    pci_hold_off(d, false);

    uint32_t id = pci_read32(d, 0x00);
    pci_set_powered_off(d, true);
    bool off_ok = pci_read32(d, 0x00) == 0xFFFFFFFFu && pci_powered_off(d);
    pci_write16(d, 0x04, 0x0007);               /* dropped */
    pci_set_powered_off(d, false);
    off_ok &= pci_read16(d, 0x04) == command && pci_read32(d, 0x00) == id;
    pci_write16(d, 0x04, command);

    KCHECK(forbidden_ok);
    KCHECK(allowed_ok);
    KCHECK(held_ok);
    KCHECK(off_ok);
}

/* Fresh review of K1056 (pci.c, PARTIAL WRITES): an 8- or 16-bit
 * configuration write - the AML's emulated 0xCFC-0xCFF, its PCI_Config
 * regions, pci_write16 - is one write of that width to 0xCFC + (offset & 3),
 * never a read of the dword and a 32-bit write back (which writes 1 into
 * the write-1-to-clear status bits beside it and clears them). QEMU's
 * devices have no status bit the test can set, so the port accesses are
 * checked, plus that the bytes beside the written ones are unchanged. */
KTEST(pci_partial_config_writes_touch_only_their_bytes)
{
    const struct pci_device *d = NULL;
    for (size_t i = 0; i < pci_device_count() && d == NULL; i++) {
        const struct pci_device *c = pci_device_at(i);
        if ((c->header_type & 0x7F) == 0 && !pci_powered_off(c))
            d = c;
    }
    KCHECK(d != NULL);
    if (d == NULL)
        return;
    struct pci_config_trace t;
    uint32_t before = pci_read32(d, 0x3C);
    uint32_t command = pci_read32(d, 0x04) & 0xFFFF;

    /* A byte: Interrupt Line (0x3C, read/write, no effect on the device). */
    uint8_t line = (uint8_t)before;
    KCHECK(pci_config_write_traced(d->bus, d->slot, d->function, 0x3C, 8,
                                   (uint8_t)(line ^ 0x5A), &t));
    KCHECK_EQ(t.data_reads, 0u);
    KCHECK_EQ(t.data_writes8, 1u);
    KCHECK_EQ(t.data_writes16, 0u);
    KCHECK_EQ(t.data_writes32, 0u);
    KCHECK_EQ(t.data_port, 0xCFCu);
    uint32_t after = pci_read32(d, 0x3C);
    KCHECK_EQ(after & 0xFF, (uint32_t)(uint8_t)(line ^ 0x5A));
    KCHECK_EQ(after & 0xFFFFFF00u, before & 0xFFFFFF00u);   /* pin, grant, latency */
    KCHECK(pci_config_write(d->bus, d->slot, d->function, 0x3C, 8, line));
    KCHECK_EQ(pci_read32(d, 0x3C), before);

    /* A word in the upper half: zero into Status (0x06) clears nothing -
     * write-1-to-clear - and must go to 0xCFE without touching Command. */
    KCHECK(pci_config_write_traced(d->bus, d->slot, d->function, 0x06, 16, 0, &t));
    KCHECK_EQ(t.data_reads, 0u);
    KCHECK_EQ(t.data_writes16, 1u);
    KCHECK_EQ(t.data_writes32, 0u);
    KCHECK_EQ(t.data_port, 0xCFEu);
    KCHECK_EQ(pci_read32(d, 0x04) & 0xFFFF, command);

    /* A whole dword stays one 32-bit write. */
    KCHECK(pci_config_write_traced(d->bus, d->slot, d->function, 0x3C, 32, before, &t));
    KCHECK_EQ(t.data_writes32, 1u);
    KCHECK_EQ(t.data_writes8 + t.data_writes16 + t.data_reads, 0u);
    KCHECK_EQ(pci_read32(d, 0x3C), before);
}
