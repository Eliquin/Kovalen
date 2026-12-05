/*
 * iommu.h - DMA isolation with Intel VT-d: each device reaches only the
 * memory given to it.
 *
 * WHY
 * A device that does DMA writes into RAM on its own, with no CPU check:
 * without an IOMMU, a network card, a disk controller or the Wi-Fi card
 * can write ANYWHERE, including over the kernel. A bug in a driver (a
 * wrong address in a descriptor), a bug in the device's firmware, or a
 * hostile device (a Thunderbolt or USB4 gadget, a Wi-Fi chip whose
 * firmware was attacked over the radio) is then a kernel compromise. The
 * IOMMU checks every DMA access against page tables of the device's own,
 * so the worst a device can do is spoil its own buffers.
 *
 * HOW LEARNOS USES IT (see iommu.c for the details and the reasons)
 *   - At boot (iommu_init, after the PCI scan, before the drivers) every
 *     IOMMU unit the DMAR table lists is checked and switched on, with
 *     every device it guards in PASSTHROUGH: DMA works as before, so a
 *     device the firmware left running does not fault while its driver
 *     takes it over.
 *   - When a driver first allocates DMA memory for a device (mm/dma.h),
 *     the device moves into a PRIVATE domain: page tables that map only
 *     what the driver gave it, plus the firmware's reserved regions
 *     (RMRRs) for that device.
 *   - When the drivers have all started (iommu_lockdown, at the end of the
 *     boot), every device nobody claimed is BLOCKED: it reaches nothing
 *     (except its RMRRs). Display devices are the exception: they keep
 *     passthrough, because the screen LearnOS draws on is scanned out by
 *     them and LearnOS has no graphics driver to give them a domain.
 *   - The unit that guards only the integrated graphics is not switched
 *     on at all, for the same reason.
 *   - Faults (a device touching what it may not) are read by a small
 *     thread, logged with the device, the address and the reason, and
 *     rate-limited.
 *   - The device address of a DMA buffer is its physical address: the
 *     private page tables map each buffer at the same address it has in
 *     RAM ("identity" mapping, only for what was given). Drivers must
 *     still use the address the DMA API returns, never assume it.
 *   - "iommu=off" on the kernel command line: no unit is touched at all.
 *     "iommu=lax": devices nobody claimed keep passthrough (for finding
 *     out whether a problem on real hardware is the lockdown).
 * Interrupt remapping is left off (see the debt register, K60): MSI and
 * MSI-X messages are not DMA in VT-d's eyes and keep working unchanged.
 */
#ifndef DRIVERS_IOMMU_IOMMU_H
#define DRIVERS_IOMMU_IOMMU_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "drivers/pci.h"
#include "mm/memory.h"

/* Boot, after pci_init() and before any driver: find and enable the
 * units. Logs what it does; never fails the boot. */
void iommu_init(void);

/* Boot, after every driver had its chance to claim its device: block the
 * devices nobody claimed (unless "iommu=lax"). */
void iommu_lockdown(void);

/* True if at least one unit translates DMA. */
bool iommu_active(void);

/* How a device's DMA is treated right now. */
enum iommu_device_state {
    IOMMU_DEVICE_UNTRANSLATED,  /* no unit translates it: reaches all RAM  */
    IOMMU_DEVICE_PASSTHROUGH,   /* translated as "pass through": all RAM   */
    IOMMU_DEVICE_BLOCKED,       /* reaches nothing but its RMRRs           */
    IOMMU_DEVICE_PRIVATE,       /* reaches only what its driver mapped     */
};
enum iommu_device_state iommu_device_state(const struct pci_device *dev);
const char *iommu_device_state_name(enum iommu_device_state state);

/*
 * For mm/dma.c only. Make `pages` pages at iova reach phys for `dev`
 * (IOMMU_ACCESS_* rights, iommu_pt.h), moving the device into its
 * private domain first if needed. 0 also when the device is not
 * translated (nothing to do: it reaches all RAM anyway). -ENOMEM,
 * -EBUSY (already mapped elsewhere), -EINVAL.
 */
int  iommu_map(const struct pci_device *dev, uint64_t iova, phys_addr_t phys, size_t pages,
               unsigned access);

/* Take the mapping away and wait until the IOMMU has forgotten it (IOTLB
 * flushed), so the memory can be reused. 0, or -EINVAL if it was not
 * mapped. */
int  iommu_unmap(const struct pci_device *dev, uint64_t iova, size_t pages);

/* One refused DMA access, as the IOMMU recorded it. */
struct iommu_fault {
    uint8_t  bus, devfn;        /* the device (its requester id)            */
    uint64_t address;           /* the page it tried to reach               */
    uint8_t  reason;            /* VT-d fault reason code                   */
    bool     write;             /* a write (else a read)                    */
};

/* Read and clear every unit's fault records now (the fault thread does
 * this every 100 ms; the tests call it to see at once). Returns how many
 * new faults there were. */
size_t iommu_poll_faults(void);

/* The most recent fault; false if there was none. */
bool iommu_last_fault(struct iommu_fault *out);

/* A fault reason code in words ("no mapping for the address", ...). */
const char *iommu_fault_reason_name(uint8_t reason);

struct iommu_stats {
    size_t   units;             /* listed in the DMAR table                 */
    size_t   units_translating;
    size_t   devices_private;
    size_t   devices_blocked;
    size_t   devices_passthrough;
    size_t   devices_untranslated;
    uint64_t faults;            /* recorded since boot                      */
    uint64_t faults_not_logged; /* beyond the log's rate limit              */
    uint64_t mapped_pages;      /* in all private domains                   */
    uint64_t table_pages;       /* page table and context table pages       */
};
void iommu_get_stats(struct iommu_stats *out);

#endif
