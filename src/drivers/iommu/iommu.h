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
 * HOW KOVALEN USES IT (see iommu.c for the details and the reasons)
 *   - At boot (iommu_init, after the PCI scan, before the drivers) every
 *     IOMMU unit the DMAR table lists is checked and switched on, with
 *     every device it guards whose bus mastering is on in PASSTHROUGH:
 *     DMA works as before, so a device the firmware left running does not
 *     fault while its driver takes it over. A device whose bus mastering
 *     is off does no DMA: it starts BLOCKED (G6).
 *   - When a driver first allocates DMA memory for a device (mm/dma.h),
 *     the device moves into a PRIVATE domain: page tables that map only
 *     what the driver gave it, plus the firmware's reserved regions
 *     (RMRRs) for that device.
 *   - When the drivers have all started (iommu_lockdown, at the end of the
 *     boot), every device nobody claimed is BLOCKED: it reaches nothing
 *     (except its RMRRs). Display devices are the exception: they keep
 *     passthrough, because the screen Kovalen draws on is scanned out by
 *     them and Kovalen has no graphics driver to give them a domain.
 *   - The unit that guards only the integrated graphics is not switched
 *     on at all, for the same reason.
 *   - Faults (a device touching what it may not) are read by a small
 *     thread, logged with the device, the address and the reason, and
 *     rate-limited. A device with more than 32 in a second is stopped
 *     (STOPPED DEVICES below); so are a failed unit's devices. The unit's fault interrupt wakes the thread at once
 *     (K65); without it (no local APIC, "msi=off") it looks every 100 ms,
 *     with it every second as a safety net - and if that net ever finds
 *     faults the interrupt did not announce, twice, the interrupt is
 *     switched off with a log line and the 100 ms polling comes back.
 *   - The device address of a DMA buffer is its physical address: the
 *     private page tables map each buffer at the same address it has in
 *     RAM ("identity" mapping, only for what was given). Drivers must
 *     still use the address the DMA API returns, never assume it.
 *   - "iommu=off" on the kernel command line: no unit is touched at all.
 *     "iommu=lax": devices nobody claimed keep passthrough (for finding
 *     out whether a problem on real hardware is the lockdown). Both, and
 *     "intremap=off", only on a development kernel: a release kernel
 *     ignores them (boot_weakening_option, PLAN.md K155).
 *   - INTERRUPT REMAPPING (K60, iommu_ir.h): where a unit can remap
 *     interrupts (and "intremap=off" is not given), iommu_init gives it an
 *     empty remapping table through the invalidation queue, but leaves
 *     remapping OFF. The first device that switches to MSI and can prove
 *     an interrupt (drivers/pci_msi.c) is the test: remapping goes on, the
 *     device's interrupt is sent through an entry of the table, and only
 *     if it arrives does remapping stay on. If not, it goes off for the
 *     rest of the boot (logged) and every device uses plain messages.
 *     While on, every message interrupt of a guarded device must name an
 *     entry made for that very device; anything else is refused and
 *     logged as a fault - never fatal.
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
size_t iommu_lockdown(void);  /* how many devices could NOT be blocked */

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
 * mapped. IOMMU_UNMAP_UNCONFIRMED (K1070): taken out of the tables, but
 * the unit has failed (or failed this flush), so it may still hold the old
 * translation - the memory must NEVER be reused (dma.c keeps it out of
 * circulation for the rest of the boot). */
#define IOMMU_UNMAP_UNCONFIRMED 1
int  iommu_unmap(const struct pci_device *dev, uint64_t iova, size_t pages);
/* Tests only (K1070): iommu_unmap for `dev` behaves as on a unit that has
 * failed - without failing the real unit, which carries the test machine's
 * disks (NULL ends it). iommu_test_mapped: does `dev`'s domain still map
 * `iova` (its tables, as the unit walks them)? */
void iommu_test_unmap_unit_failed(const struct pci_device *dev);
bool iommu_test_mapped(const struct pci_device *dev, uint64_t iova);

/*
 * STOPPED DEVICES (G6). The IOMMU stops a device's DMA for the rest of the
 * boot - bus mastering off and kept off (pci_forbid_dma), its context
 * blocked - when it makes more than 32 refused accesses within a second
 * (QUARANTINE), or when the unit that guards it stops answering
 * (UNIT_FAILED: the unit fails closed, translation stays on). Display
 * devices are never stopped (the screen is scanned out by them). Its
 * driver is told through the function it registered, from the IOMMU's
 * thread, without the IOMMU's lock (K1050: every DMA driver registers
 * one - NVMe, AHCI, xHCI, HD Audio, e1000, rtl8168, iwlwifi). The
 * function gives the device up at once: it marks the device stopped or
 * dead with an atomic flag, wakes every thread waiting for the device
 * (so their waits end now, not at their time limit), and reports it with
 * iommu_report_stop. It must not wait for the driver's own locks (a
 * command may hold one for its whole time limit) and frees no DMA
 * memory (a driver thread may still be using it; the memory stays, as
 * after a time-out). New DMA mappings for a stopped device fail with
 * -EIO.
 */
enum iommu_stop_reason {
    IOMMU_STOP_QUARANTINE = 1,  /* too many refused accesses in a second    */
    IOMMU_STOP_UNIT_FAILED,     /* its IOMMU unit stopped answering          */
};
typedef void (*iommu_stop_fn)(const struct pci_device *dev, enum iommu_stop_reason why,
                              void *context);
/* A driver asks to be told (one function per device; NULL stops it).
 * 0, or -ENODEV for a device the IOMMU does not know. */
int  iommu_on_stop(const struct pci_device *dev, iommu_stop_fn fn, void *context);
bool iommu_device_stopped(const struct pci_device *dev);
/* "too many refused DMA accesses in a second" / "its IOMMU unit failed". */
const char *iommu_stop_reason_text(enum iommu_stop_reason why);
/*
 * A stop function's report (any thread, no locks held): the log line
 * "NAME (00:1d.0): stopped by the IOMMU (REASON); its driver gave it up",
 * and in the driver list (driver_list.h) the device detached and the
 * driver's message saying the same - the machine-readable state the
 * System Monitor and an agent read. `driver` is an enum driver_id; pci
 * NULL (pretend hardware in the tests): the log line only.
 */
void iommu_report_stop(int driver, const struct pci_device *pci, const char *name,
                       enum iommu_stop_reason why);

/* Tests: the quarantine's limit per second (0: the default 32), returns
 * the old one; stop dev as a failed unit stops its devices (0, -ENODEV
 * if no translating unit guards it, -EBUSY already stopped or a display);
 * lift a stop (0, -EINVAL if it was not stopped) - the caller switches
 * bus mastering on again. */
uint32_t iommu_test_quarantine_limit(uint32_t per_second);
/* Tests (K1050): the stop function registered for dev, or NULL. */
iommu_stop_fn iommu_test_stop_fn(const struct pci_device *dev);
int  iommu_test_fail_closed(const struct pci_device *dev);
int  iommu_test_release(const struct pci_device *dev);
/* Tests only (K882): the lockdown's failure path. The next `devices`
 * devices iommu_lockdown tries to block fail as if out of memory; and a
 * blocked device without a driver (no RMRR, not a display) put back in
 * pass-through, as it was before the lockdown (0, or -EINVAL). */
void iommu_test_fail_lockdown(unsigned devices);
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool iommu_test_fail_lockdown_disarm(void);
/* Tests only (K1070): the next remapping-entry flush fails as if the unit
 * had not answered; the unit failure that follows stops only `scope`
 * (as iommu_test_fail_closed does) rather than every device on the unit.
 * NULL cancels. */
void iommu_test_fail_next_remap_flush(const struct pci_device *scope);
/* Tests only (K1080): the unit of `dev` stands in for the one the DMAR
 * names for the HPET, with HPET source id `source`, so a test can drive
 * iommu_ir_map_hpet_nmi (QEMU's table names no HPET). NULL ends it and
 * empties the entry made meanwhile. iommu_test_hpet_entry: the HPET's
 * current entry (false: none). */
void iommu_test_hpet_unit(const struct pci_device *dev, uint16_t source);
bool iommu_test_hpet_entry(uint16_t *index);
/* Remapping-entry flushes asked for since boot (K1080's test). */
uint64_t iommu_test_remap_flushes(void);
int  iommu_test_passthrough(const struct pci_device *dev);

/* One refused DMA access or interrupt, as the IOMMU recorded it. */
struct iommu_fault {
    uint8_t  bus, devfn;        /* the device (its requester id)            */
    uint64_t address;           /* the page it tried to reach               */
    uint8_t  reason;            /* VT-d fault reason code                   */
    bool     write;             /* a write (else a read)                    */
    bool     interrupt;         /* an interrupt refused by remapping (reason
                                   0x20 and up); then `index` is the entry  */
    uint16_t index;
};

/* Read and clear every unit's fault records now (the fault thread does
 * this when the fault interrupt wakes it, or every 100 ms without one;
 * the tests call it to see at once). Returns how many new faults there
 * were. */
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
    uint64_t interrupt_faults;  /* of those, interrupts refused by remapping */
    uint64_t faults_not_logged; /* beyond the log's rate limit              */
    uint64_t mapped_pages;      /* in all private domains                   */
    uint64_t table_pages;       /* page table and context table pages       */
    size_t   units_remapping;   /* interrupt remapping on                   */
    size_t   remap_entries;     /* remapping table entries in use           */
    bool     fault_interrupt;   /* faults arrive by interrupt (K65)         */
    uint64_t fault_interrupts;  /* how many came                            */
    size_t   devices_stopped;   /* DMA stopped: quarantine, failed unit     */
    size_t   units_failed;      /* stopped answering: failed closed         */
};
void iommu_get_stats(struct iommu_stats *out);

/* ---- interrupt remapping (K60), for drivers/pci_msi.c ------------------- */

enum iommu_ir_state {
    IOMMU_IR_OFF,               /* no remapping for this device              */
    IOMMU_IR_UNDECIDED,         /* ready, waiting for the first proof        */
    IOMMU_IR_TRIAL,             /* on, while that proof runs                 */
    IOMMU_IR_ON,
};
enum iommu_ir_state iommu_ir_state(const struct pci_device *dev);

/* Switch remapping on for the proof of dev's interrupt. False (state
 * OFF afterwards) if the unit would not switch it on. */
bool iommu_ir_trial_begin(const struct pci_device *dev);
enum iommu_ir_trial_result {
    IOMMU_IR_TRIAL_PROVEN,      /* the interrupt came through: stays on      */
    IOMMU_IR_TRIAL_FAILED,      /* it did not: off for good                  */
    IOMMU_IR_TRIAL_ABORTED,     /* no proof either way: off, still undecided */
};
void iommu_ir_trial_end(const struct pci_device *dev, enum iommu_ir_trial_result result,
                        const char *who);

/*
 * An entry for one vector of `dev`: interrupts naming it go to `vector`
 * on the CPU with `apic_id`, and only dev may use it. 1: remapped,
 * *handle is the entry (iommu_ir_message() gives the device's message);
 * 0: remapping is off for this device, use a plain message; -ENOSPC;
 * -EIO: the unit did not confirm the entry's flush (K1070: the entry is
 * retired and the unit taken for failed) or is failed already.
 */
int  iommu_ir_map(const struct pci_device *dev, uint8_t vector, uint32_t apic_id,
                  uint16_t *handle);
/*
 * K371: an entry for the HPET's NMI (the HPET NMI watchdog,
 * drivers/sensors/hpet_nmi.c) to the CPU with `apic_id`, usable only by
 * the HPET's source id from the DMAR table. 1: made (*handle; one at a
 * time, a new one replaces the old); 0: no remapping in the HPET's way,
 * use a plain message; -ENODEV: plain messages are refused and the DMAR
 * names no HPET, so no entry can be made; -ENOSPC; -EIO as iommu_ir_map.
 */
int  iommu_ir_map_hpet_nmi(uint32_t apic_id, uint16_t *handle);

/* Empty the entry again (the device must not use it any more). If the
 * unit does not confirm it forgot the entry, the entry is retired (never
 * handed out again this boot) and the unit taken for failed (K1070). */
void iommu_ir_unmap(const struct pci_device *dev, uint16_t handle);

/* The tests: an entry as the unit sees it; switching remapping off and on
 * again (0, or -ENODEV if no unit remaps, -EIO if the unit refused). */
bool iommu_ir_entry(const struct pci_device *dev, uint16_t handle, uint64_t *low,
                    uint64_t *high);
int  iommu_ir_test_cycle(void);

/* "intremap=off" on the command line. */
bool iommu_ir_disabled_by_boot_option(void);

#endif
