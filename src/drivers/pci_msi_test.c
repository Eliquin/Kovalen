/*
 * pci_msi_test.c - message interrupts on the test machine's devices.
 *
 *   - QEMU's "edu" teaching device (in both test runs, no driver): MSI
 *     programmed by hand here, its proof, the message it gets (plain, or
 *     remappable when the IOMMU remaps), the remapping entry, a remapping
 *     fault provoked on purpose, and a proof that is "lost" (fallback).
 *   - The NVMe SSD (MSI-X, one vector per queue) and the xHCI controller
 *     (MSI-X): their drivers switched to interrupts at boot; the table
 *     entries hold the right messages, a masked vector holds its
 *     interrupt until unmasked, and the NVMe driver, its proof lost on
 *     purpose, falls back to polling and still reads - and comes back.
 *   - How often the USB thread wakes now (it woke every 2 ms polling).
 *   - The HD Audio controller: its command answers by MSI.
 */
#include "test/ktest.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "drivers/nvme.h"
#include "drivers/usb/xhci.h"
#include "drivers/audio/hda.h"
#include "drivers/iommu/iommu.h"
#include "drivers/iommu/iommu_ir.h"
#include "drivers/timer.h"
#include "block/block.h"
#include "arch/x86_64/irq_vector.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"

#define EDU_VENDOR      0x1234
#define EDU_DEVICE      0x11E8
#define EDU_IRQ_STATUS  0x24
#define EDU_IRQ_RAISE   0x60
#define EDU_IRQ_ACK     0x64

static const struct pci_device *find_device(uint16_t vendor, uint16_t device)
{
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == vendor && d->device_id == device)
            return d;
    }
    return NULL;
}

/* Interrupts on a vector, after reads. Not one per read: a read the
 * driver finds done by polling does not wait for its interrupt, and
 * messages for one vector that reach a CPU before its handler has run are
 * merged by the local APIC (one IRR bit per vector - SDM vol. 3, 11.8.4).
 * QEMU's trace shows one MSI-X message per completion; on a busy host the
 * vector's CPU can count fewer (G6: seen on the pre-G6 base too). So the
 * check is that they arrive on this vector at all, waiting up to 100 ms
 * for the last one to be handled. */
static uint64_t msi_count_after(const struct pci_msi *m, unsigned index, uint64_t before)
{
    uint64_t deadline = timer_deadline_ms(100);
    while (pci_msi_count(m, index) <= before && timer_ticks() < deadline)
        thread_sleep_ms(1);
    return pci_msi_count(m, index);
}

static bool messages_possible(void)
{
    const char *reason;
    return !pci_msi_disabled_by_boot_option() && irq_vector_usable(&reason);
}

/* ---- capabilities ------------------------------------------------------------ */

KTEST(pci_msi_capabilities_of_the_test_devices)
{
    struct pci_msi_caps caps;
    /* QEMU's NVMe controller: MSI-X only, in BAR 0, a vector per queue. */
    const struct pci_device *nvme = pci_find_class(0x01, 0x08, 0x02, 0);
    if (nvme != NULL && nvme->vendor_id == 0x1B36) {
        KCHECK(pci_msi_caps(nvme, &caps));
        KCHECK(caps.msix_at >= 0x40);
        KCHECK(caps.msix_vectors >= 2);
        KCHECK_EQ(caps.msix_bar, 0);
    }
    /* qemu-xhci: MSI-X. */
    const struct pci_device *xhci = pci_find_class(0x0C, 0x03, 0x30, 0);
    if (xhci != NULL && xhci->vendor_id == 0x1B36) {
        KCHECK(pci_msi_caps(xhci, &caps));
        KCHECK(caps.msix_at != 0);
    }
    /* edu: one MSI vector, 64-bit address. */
    const struct pci_device *edu = find_device(EDU_VENDOR, EDU_DEVICE);
    if (edu != NULL) {
        KCHECK(pci_msi_caps(edu, &caps));
        KCHECK(caps.msi_at != 0);
        KCHECK_EQ(caps.msix_at, 0);
        KCHECK(caps.msi_vectors >= 1);
    }
    /* The host bridge has neither (and the walk ends on any device). */
    for (size_t i = 0; i < pci_device_count(); i++)
        (void)pci_msi_caps(pci_device_at(i), &caps);
}

/* ---- the edu device ------------------------------------------------------------ */

static volatile uint8_t *edu_regs;
static uint64_t edu_calls;

static void edu_interrupt(void *context)
{
    (void)context;
    __atomic_add_fetch(&edu_calls, 1, __ATOMIC_RELAXED);
}

static void edu_raise(void)
{
    /* Acknowledge what is left, then raise: each raise sends one message. */
    *(volatile uint32_t *)(edu_regs + EDU_IRQ_ACK) =
        *(volatile uint32_t *)(edu_regs + EDU_IRQ_STATUS);
    *(volatile uint32_t *)(edu_regs + EDU_IRQ_RAISE) = 1;
}

static bool edu_prove(void *context)
{
    (void)context;
    edu_raise();
    return true;
}

static bool wait_calls_ms(uint64_t want, uint64_t limit_ms)
{
    uint64_t deadline = timer_uptime_ms() + limit_ms;
    while (__atomic_load_n(&edu_calls, __ATOMIC_RELAXED) < want) {
        if (timer_uptime_ms() > deadline)
            return false;
        thread_sleep_ms(1);
    }
    return true;
}

static bool wait_calls(uint64_t want)
{
    return wait_calls_ms(want, 1000);
}

static void edu_request(struct pci_msi_request *r)
{
    memset(r, 0, sizeof *r);
    r->name = "edu test";
    r->vectors = 1;
    r->min_vectors = 1;
    r->allow_msi = true;
    r->allow_msix = true;
    r->handlers[0] = edu_interrupt;
    r->cpu = -1;
    r->prove = edu_prove;
}

/* The message in the device's registers is the one for its vector: the
 * plain form naming the CPU and vector, or - remapped - the entry's
 * handle, with the entry naming the CPU, vector and the device. */
static bool message_is_right(const struct pci_msi *m, const struct pci_device *d, unsigned i)
{
    uint64_t address;
    uint32_t data;
    if (!pci_msi_hw_message(m, i, &address, &data))
        return false;
    const struct pci_msi_vector *v = &m->vectors[i];
    uint64_t plain;
    if (!v->remapped)
        return pci_msi_plain_address(v->apic_id, &plain) && address == plain &&
               data == v->vector;
    uint16_t handle;
    uint64_t low, high;
    if (!iommu_ir_handle_of(address, &handle) || handle != v->handle || data != 0)
        return false;
    if (!iommu_ir_entry(d, handle, &low, &high))
        return false;
    uint16_t source = (uint16_t)(d->bus << 8 | d->slot << 3 | d->function);
    return (low & IRTE_PRESENT) && ((low >> 16) & 0xFF) == v->vector &&
           (high & 0xFFFF) == source && (high & IRTE_SVT_VERIFY);
}

/* G6: a plain message names its CPU in 8 bits; an x2APIC id above 255 is
 * refused, not cut to its low byte (which would name another CPU). */
KTEST(pci_msi_plain_message_refuses_an_x2apic_id_above_255)
{
    uint64_t address = 0;
    KCHECK(pci_msi_plain_address(0, &address));
    KCHECK_EQ(address, 0xFEE00000ull);
    KCHECK(pci_msi_plain_address(0xFF, &address));
    KCHECK_EQ(address, 0xFEEFF000ull);
    address = 0x1234;
    KCHECK(!pci_msi_plain_address(0x100, &address));
    KCHECK(!pci_msi_plain_address(0x1FF, &address));
    KCHECK_EQ(address, 0x1234);                 /* untouched */
}

KTEST(pci_msi_on_the_edu_device_is_programmed_proven_and_given_back)
{
    const struct pci_device *edu = find_device(EDU_VENDOR, EDU_DEVICE);
    if (edu == NULL || !messages_possible())
        return;
    struct mem_snapshot mem_before, mem_after;
    mem_snapshot_now(&mem_before);
    size_t vectors_before = irq_vector_in_use();
    edu_regs = vmm_map_physical(edu->bars[0].address, PAGE_SIZE, VMM_WRITE | VMM_UNCACHED);
    KCHECK(edu_regs != NULL);
    uint16_t command = pci_read16(edu, 0x04);
    pci_enable(edu, true);              /* a message is a write: bus master */

    struct pci_msi m;
    memset(&m, 0, sizeof m);
    struct pci_msi_request r;
    edu_request(&r);
    const char *why;
    edu_calls = 0;
    KCHECK_EQ(pci_msi_enable(&m, edu, &r, &why), 0);
    KCHECK_EQ(m.mode, PCI_MSI_MSI);
    KCHECK_EQ(m.count, 1);
    KCHECK(pci_msi_hw_enabled(edu, PCI_MSI_MSI));
    KCHECK(edu_calls >= 1);                             /* the proof */
    KCHECK(message_is_right(&m, edu, 0));
    KCHECK_EQ(irq_vector_in_use(), vectors_before + 1);
    /* Remapped exactly when the IOMMU remaps interrupts. */
    KCHECK_EQ(m.vectors[0].remapped, iommu_ir_state(edu) == IOMMU_IR_ON);

    /* Three more messages, three more calls. */
    uint64_t calls = edu_calls;
    for (int i = 0; i < 3; i++) {
        edu_raise();
        KCHECK(wait_calls(calls + (uint64_t)i + 1));
    }
    KCHECK_EQ(pci_msi_count(&m, 0), edu_calls);

    if (m.vectors[0].remapped) {
        /* Remapping off and on again (with the table kept), and the
         * interrupt still comes through. */
        KCHECK_EQ(iommu_ir_test_cycle(), 0);
        calls = edu_calls;
        uint64_t sent = timer_uptime_ms();
        edu_raise();
        /* (Under QEMU's software CPU the first interrupt after the unit
         * switched remapping off and on has been seen arriving over a
         * second late, now and then; it does arrive. Its delay is shown.) */
        KCHECK(wait_calls_ms(calls + 1, 5000));
        uint64_t late = timer_uptime_ms() - sent;
        if (late > 100)
            kprintf("(first interrupt after the switch: %lu ms) ", late);

        /* Its entry emptied: the next message is refused by the IOMMU,
         * recorded as a fault naming the entry - and the fault arrives
         * by the IOMMU's own interrupt (K65). Not fatal. */
        struct iommu_stats s;
        iommu_get_stats(&s);
        uint64_t faults_before = s.faults, fault_irqs_before = s.fault_interrupts;
        uint16_t handle = m.vectors[0].handle;
        iommu_ir_unmap(edu, handle);
        calls = edu_calls;
        edu_raise();
        uint64_t deadline = timer_uptime_ms() + 1000;
        for (;;) {
            iommu_get_stats(&s);
            if (s.fault_interrupt ? s.fault_interrupts > fault_irqs_before
                                  : true)
                break;
            if (timer_uptime_ms() > deadline)
                break;
            thread_sleep_ms(1);
        }
        if (s.fault_interrupt)
            KCHECK(s.fault_interrupts > fault_irqs_before);
        iommu_poll_faults();
        iommu_get_stats(&s);
        KCHECK(s.faults > faults_before);
        struct iommu_fault f;
        KCHECK(iommu_last_fault(&f));
        KCHECK(f.interrupt);
        KCHECK_EQ(f.index, handle);
        KCHECK_EQ(f.reason, 0x22);                      /* an empty entry */
        KCHECK_EQ(f.bus, edu->bus);
        KCHECK_EQ(edu_calls, calls);                    /* nothing got through */

        /* The entry made again (the lowest free one: the same), and the
         * device's unchanged message works again. */
        uint16_t again;
        KCHECK_EQ(iommu_ir_map(edu, m.vectors[0].vector, m.vectors[0].apic_id, &again), 1);
        KCHECK_EQ(again, handle);
        edu_raise();
        KCHECK(wait_calls(calls + 1));
    }

    pci_msi_disable(&m);
    KCHECK_EQ(m.mode, PCI_MSI_OFF);
    KCHECK(!pci_msi_hw_enabled(edu, PCI_MSI_MSI));
    KCHECK_EQ(irq_vector_in_use(), vectors_before);

    /* A proof that never arrives: everything is put back. */
    pci_msi_test_lose_next_proof(edu);
    KCHECK_EQ(pci_msi_enable(&m, edu, &r, &why), -ETIMEDOUT);
    KCHECK_EQ(m.mode, PCI_MSI_OFF);
    KCHECK(!pci_msi_hw_enabled(edu, PCI_MSI_MSI));
    KCHECK_EQ(irq_vector_in_use(), vectors_before);

    /* Bad requests change nothing. */
    r.vectors = 0;
    KCHECK_EQ(pci_msi_enable(&m, edu, &r, &why), -EINVAL);
    edu_request(&r);
    r.allow_msi = false;                /* edu has no MSI-X */
    KCHECK_EQ(pci_msi_enable(&m, edu, &r, &why), -ENODEV);
    KCHECK_EQ(irq_vector_in_use(), vectors_before);

    pci_write16(edu, 0x04, command | 0x0400);       /* as it was, INTx kept off (K66) */
    vmm_unmap_physical((void *)edu_regs, PAGE_SIZE);
    edu_regs = NULL;
    KCHECK(mem_settle_like(&mem_before, 5000, &mem_after));
    KCHECK_EQ(mem_after.heap_allocations, mem_before.heap_allocations);
    KCHECK_EQ(mem_after.comparable_pages, mem_before.comparable_pages);
}

/* ---- the NVMe SSD ------------------------------------------------------------------ */

/* Read `sectors` from the SSD itself (past the block cache). */
static int nvme_read(uint64_t lba, size_t sectors)
{
    struct block_device *dev = nvme_test_block_device();
    void *buffer = kmalloc(sectors * SECTOR_SIZE);
    if (buffer == NULL)
        return -ENOMEM;
    int err = dev->ops->read(dev, lba, sectors, buffer);
    kfree(buffer);
    return err;
}

KTEST(nvme_waits_for_msix_interrupts_one_vector_per_queue)
{
    struct nvme_interrupt_info info;
    nvme_test_interrupt_info(&info);
    if (!info.present || !messages_possible())
        return;
    const struct pci_msi *m = nvme_test_msi();
    const struct pci_device *pci = m->pci;
    KCHECK_EQ(info.mode, PCI_MSI_MSIX);
    KCHECK_EQ(info.vectors, 2);
    KCHECK(info.admin_irq && info.io_irq);
    KCHECK(info.admin_interrupts >= 1 && info.io_interrupts >= 1);
    KCHECK(pci_msi_hw_enabled(pci, PCI_MSI_MSIX));
    for (unsigned i = 0; i < m->count; i++) {
        KCHECK(message_is_right(m, pci, i));
        KCHECK(!pci_msi_masked(m, i));
        KCHECK_EQ(m->vectors[i].remapped, iommu_ir_state(pci) == IOMMU_IR_ON);
    }
    KCHECK(m->vectors[0].vector != m->vectors[1].vector);

    /* Reads: each one an interrupt on the I/O queue's vector. */
    uint64_t before = pci_msi_count(m, 1), commands = info.commands, sleeps = info.sleeps;
    for (int i = 0; i < 20; i++)
        KCHECK_EQ(nvme_read((uint64_t)i * 64, 64), 0);
    nvme_test_interrupt_info(&info);
    KCHECK(msi_count_after(m, 1, before) > before);
    kprintf("(20 reads: %lu interrupts, %lu sleeps) ", pci_msi_count(m, 1) - before,
            info.sleeps - sleeps);
    KCHECK_EQ(info.commands, commands + 20);

    /* Masked, the vector holds its interrupt (the read still completes:
     * the driver looks again every 10 ms); unmasked, it is delivered. */
    struct pci_msi *mm = nvme_test_msi();
    KCHECK(pci_msi_mask(mm, 1, true));
    KCHECK(pci_msi_masked(mm, 1));
    before = pci_msi_count(m, 1);
    KCHECK_EQ(nvme_read(8, 8), 0);
    thread_sleep_ms(5);
    KCHECK_EQ(pci_msi_count(m, 1), before);
    KCHECK(pci_msi_mask(mm, 1, false));
    uint64_t deadline = timer_uptime_ms() + 1000;
    while (pci_msi_count(m, 1) == before && timer_uptime_ms() < deadline)
        thread_sleep_ms(1);
    KCHECK_EQ(pci_msi_count(m, 1), before + 1);
}

KTEST(nvme_falls_back_to_polling_when_its_interrupt_does_not_come)
{
    struct nvme_interrupt_info info;
    nvme_test_interrupt_info(&info);
    if (!info.present || !messages_possible() || info.mode == PCI_MSI_OFF)
        return;
    struct mem_snapshot mem_before, mem_after;
    mem_snapshot_now(&mem_before);
    size_t vectors_before = irq_vector_in_use();

    /* The proof's interrupt "lost": back to polling, and still reading. */
    KCHECK_EQ(nvme_test_redo_interrupts(true), 0);
    nvme_test_interrupt_info(&info);
    KCHECK_EQ(info.mode, PCI_MSI_OFF);
    KCHECK(!info.admin_irq && !info.io_irq);
    KCHECK(!pci_msi_hw_enabled(nvme_test_msi()->pci, PCI_MSI_MSIX));
    KCHECK_EQ(irq_vector_in_use(), vectors_before - 2);
    uint64_t sleeps = info.sleeps;
    for (int i = 0; i < 10; i++)
        KCHECK_EQ(nvme_read((uint64_t)i * 64, 64), 0);
    nvme_test_interrupt_info(&info);
    uint64_t polled_sleeps = info.sleeps - sleeps;

    /* And back to interrupts. */
    KCHECK_EQ(nvme_test_redo_interrupts(false), 0);
    nvme_test_interrupt_info(&info);
    KCHECK_EQ(info.mode, PCI_MSI_MSIX);
    KCHECK(info.admin_irq && info.io_irq);
    KCHECK_EQ(irq_vector_in_use(), vectors_before);
    uint64_t before = pci_msi_count(nvme_test_msi(), 1);
    sleeps = info.sleeps;
    for (int i = 0; i < 10; i++)
        KCHECK_EQ(nvme_read((uint64_t)i * 64, 64), 0);
    nvme_test_interrupt_info(&info);
    KCHECK(msi_count_after(nvme_test_msi(), 1, before) > before);
    kprintf("(10 reads polled: %lu sleeps of 1 ms; with interrupts: %lu waits) ",
            polled_sleeps, info.sleeps - sleeps);
    KCHECK(mem_settle_like(&mem_before, 5000, &mem_after));
    KCHECK_EQ(mem_after.heap_allocations, mem_before.heap_allocations);
    KCHECK_EQ(mem_after.comparable_pages, mem_before.comparable_pages);
}

/* ---- the USB controller ------------------------------------------------------------- */

KTEST(xhci_sleeps_until_its_interrupt_instead_of_every_2_ms)
{
    struct xhci_interrupt_info info;
    xhci_test_interrupt_info(&info);
    if (!info.present || !messages_possible())
        return;
    KCHECK(info.mode == PCI_MSI_MSIX || info.mode == PCI_MSI_MSI);
    KCHECK(info.irq);
    KCHECK(info.interrupts >= 1);                   /* at least the proof */
    /* Half a second idle: polling woke 250 times; now the port scans
     * (every 250 ms) and whatever the devices report. A USB mouse that
     * reports nothing costs nothing. */
    uint64_t before = info.wakeups;
    thread_sleep_ms(500);
    xhci_test_interrupt_info(&info);
    uint64_t wakeups = info.wakeups - before;
    kprintf("(%lu wake-ups in 500 ms) ", wakeups);
    KCHECK(wakeups < 100);
}

/* ---- the sound card ------------------------------------------------------------------ */

KTEST(hda_answers_arrive_by_message)
{
    struct hda_interrupt_info info;
    hda_test_interrupt_info(&info);
    if (!info.present || !messages_possible())
        return;
    /* QEMU's HD Audio controllers have MSI (no MSI-X). */
    KCHECK(info.irq);
    KCHECK_EQ(info.mode, PCI_MSI_MSI);
    KCHECK(info.interrupts >= 1);                   /* the proof at least */
    kprintf("(%lu verbs, %lu interrupts, %lu waits) ", info.verbs, info.interrupts,
            info.waits);
}
