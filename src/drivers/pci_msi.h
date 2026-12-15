/*
 * pci_msi.h - interrupts by message: MSI and MSI-X.
 *
 * WIRES AND MESSAGES
 * A PCI device used to interrupt by pulling a wire (INTx), shared with
 * other devices and routed through the chipset to an interrupt
 * controller. PCI Express devices still pretend to have the wire, but
 * what they really do is send a message. "Message Signalled Interrupts"
 * (MSI) make that explicit: the driver gives the device an ADDRESS and a
 * DATA word, and to interrupt, the device simply writes the data to the
 * address. The address (0xFEExxxxx) belongs to the local APICs: it names
 * a CPU, and the data names the vector to run there. No sharing, no
 * "was it you?", no chipset routing to get wrong.
 *
 *   MSI     one capability in configuration space, one address and data,
 *           up to 32 vectors (we use 1). An optional mask bit per vector.
 *   MSI-X   a TABLE in one of the device's memory BARs: one address, data
 *           and mask bit per vector, up to 2048 of them - so an NVMe SSD
 *           can give each queue its own interrupt. A "function mask" in
 *           the capability masks them all at once (used during setup).
 *
 * TRUST, BUT VERIFY
 * A laptop's firmware, chipset or device can get any of this wrong, and
 * a driver that waits for an interrupt that never comes looks exactly
 * like a hang. So a driver only switches to messages through
 * pci_msi_enable(), which also PROVES the interrupt: it asks the driver
 * to make the device interrupt once (a harmless command), and if no
 * interrupt arrives within the time limit everything is put back and the
 * call fails - the driver keeps doing what it did before (polling, or its
 * legacy line), and logs one line saying so. The boot option "msi=off"
 * makes every driver do so without trying.
 *
 * INTERRUPT REMAPPING (drivers/iommu: K60)
 * With an IOMMU that remaps interrupts, the message a device sends no
 * longer names a CPU and vector itself: it names an entry in a table the
 * IOMMU checks (the entry says which device may use it, and where it
 * goes). pci_msi asks the IOMMU for an entry for each vector and writes
 * the "remappable" form of the message instead. The first device proven
 * here also proves the remapping: the IOMMU switches remapping on only
 * for that test, keeps it on if the interrupt came through, and switches
 * it off again (for good, with a log line) if not - then the device is
 * tried once more the plain way.
 */
#ifndef DRIVERS_PCI_MSI_H
#define DRIVERS_PCI_MSI_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "arch/x86_64/irq_vector.h"

#define PCI_MSI_MAX_VECTORS 4       /* per device; more than any driver uses */

enum pci_msi_mode {
    PCI_MSI_OFF  = 0,
    PCI_MSI_MSI  = 1,
    PCI_MSI_MSIX = 2,
};

/* The capabilities a device offers (from its configuration space). */
struct pci_msi_caps {
    uint8_t  msi_at;                /* capability offset, 0 = none          */
    uint8_t  msix_at;
    bool     msi_64bit;
    bool     msi_maskable;          /* per-vector mask bits                 */
    unsigned msi_vectors;           /* it could do 1, 2, 4 ... 32           */
    unsigned msix_vectors;          /* table entries                        */
    uint8_t  msix_bar;              /* the BAR that holds the table          */
    uint32_t msix_offset;           /* where in it                           */
};

/* Read a device's MSI and MSI-X capabilities. False if it has neither. */
bool pci_msi_caps(const struct pci_device *d, struct pci_msi_caps *out);

/* Find capability `id` in the device's list: its offset, or 0. (The list
 * is walked with a bound, so a looping list in a broken device ends.) */
uint8_t pci_find_capability(const struct pci_device *d, uint8_t id);

struct pci_msi_vector {
    uint8_t  vector;                /* the IDT vector (irq_vector.h)         */
    uint32_t cpu, apic_id;
    bool     remapped;              /* through an IOMMU remapping entry      */
    uint16_t handle;                /* that entry                            */
};

/* One device's message interrupts. Zero it before the first use. */
struct pci_msi {
    const struct pci_device *pci;
    enum pci_msi_mode mode;
    unsigned count;                 /* vectors in use                        */
    struct pci_msi_caps caps;
    struct pci_msi_vector vectors[PCI_MSI_MAX_VECTORS];
    volatile uint32_t *table;       /* MSI-X: the mapped table               */
    size_t   table_bytes;
};

/* What a driver asks for. */
struct pci_msi_request {
    const char *name;               /* "NVMe 01:00.0": names the vectors     */
    unsigned    vectors;            /* 1..PCI_MSI_MAX_VECTORS wanted         */
    unsigned    min_vectors;        /* fewer than this: not worth it (>= 1)  */
    bool        allow_msix, allow_msi;
    irq_vector_handler_t handlers[PCI_MSI_MAX_VECTORS];
    void       *contexts[PCI_MSI_MAX_VECTORS];
    const char *labels[PCI_MSI_MAX_VECTORS];    /* "admin", "queue 1"; or NULL */
    int         cpu;                /* -1: spread; else that CPU             */
    /*
     * The proof: make the device send interrupt `prove_vector` once (a
     * harmless command). Called with the vectors enabled; returns false
     * if the device didn't even do the command. NULL: no way to make the
     * device interrupt on demand - then the caller must check the first
     * real interrupt itself (pci_msi_count), and the device is never the
     * one that proves interrupt remapping (it waits for it to be decided).
     */
    bool      (*prove)(void *context);
    void       *prove_context;
    unsigned    prove_vector;
    uint32_t    prove_timeout_ms;   /* 0: 100 ms                              */
};

/*
 * Before a driver starts the device: switch its MSI-X capability on, every
 * vector held back by the function mask (nothing is sent, and INTx is off
 * as it already is: K66). Some devices only wire a vector to a queue that
 * is created while MSI-X is on - QEMU's NVMe controller for its admin
 * queue - so the driver calls this before it creates its first queue.
 * pci_msi_enable() then takes it from there; if that fails, the
 * capability is off again. Does nothing with msi=off, without a local
 * APIC, or for a device without MSI-X.
 */
void pci_msi_prepare(const struct pci_device *d);
/* Undo a pci_msi_prepare() that no pci_msi_enable() followed (a driver
 * that gave up first). Leaves a capability in real use alone. */
void pci_msi_unprepare(const struct pci_device *d);

/*
 * Switch the device to MSI-X (preferred) or MSI with as many vectors as
 * it allows (between min_vectors and vectors), program and prove them.
 * 0: on, m->mode and m->count say how; the device's INTx stays off.
 * Negative: nothing changed (vectors freed, capability off), and *why
 * says why in words for the driver's log line: -ENODEV (no capability,
 * or "msi=off", or no local APIC: *why says which), -ETIMEDOUT (the
 * proof's interrupt never came), -EIO (the proof's command failed),
 * -ENOSPC, -ENOMEM, -EAGAIN (needs a proof: remapping not decided yet).
 */
int  pci_msi_enable(struct pci_msi *m, const struct pci_device *d,
                    const struct pci_msi_request *r, const char **why);

/* Switch messages off again and give everything back (the device can
 * not interrupt at all afterwards: INTx stays off). Safe on an m that is
 * off. Not from interrupt handlers. */
void pci_msi_disable(struct pci_msi *m);

/* Mask or unmask one vector at the device (MSI-X: its table entry; MSI:
 * the mask bit, if the device has one). A masked vector's interrupt is
 * held by the device ("pending") and sent when unmasked. False if this
 * device can't mask it. */
bool pci_msi_mask(struct pci_msi *m, unsigned index, bool masked);
bool pci_msi_masked(const struct pci_msi *m, unsigned index);

/* How often vector `index` fired since it was enabled. */
uint64_t pci_msi_count(const struct pci_msi *m, unsigned index);

/* For a driver's log line: "MSI-X, 2 vectors on CPU 1, 2, remapped". */
void pci_msi_describe(const struct pci_msi *m, char *out, size_t size);

/* When a device's interrupt did not come (a failed proof, a driver's own
 * check): what the device's registers say, for one log line - the PCI
 * command and status (bus master on? INTx pending instead?), the MSI
 * capability as read back (enable, address, data, mask and pending bits)
 * or MSI-X's control and first entry, the vector and its count. Reads
 * configuration space only; safe while messages are on. */
void pci_msi_explain(const struct pci_msi *m, char *out, size_t size);

/* "MSI-X", "MSI" or "off", for log lines. */
const char *pci_msi_mode_name(enum pci_msi_mode mode);

/* "msi=off" on the command line. */
bool pci_msi_disabled_by_boot_option(void);

/* ---- for the kernel tests ------------------------------------------------ */

/* The next proof for device `d` pretends its interrupt never came (the
 * fallback test). NULL clears it. */
void pci_msi_test_lose_next_proof(const struct pci_device *d);

/* What the device's capability registers say right now (not our copy). */
bool pci_msi_hw_enabled(const struct pci_device *d, enum pci_msi_mode mode);
/* The address and data in MSI-X table entry / MSI registers `index`. */
bool pci_msi_hw_message(const struct pci_msi *m, unsigned index, uint64_t *address,
                        uint32_t *data);

/* The plain (not remapped) message's address for a CPU: false if its
 * APIC id does not fit the message's 8 bits (an x2APIC id above 255),
 * which only interrupt remapping can reach. */
bool pci_msi_plain_address(uint32_t apic_id, uint64_t *address);

#endif
