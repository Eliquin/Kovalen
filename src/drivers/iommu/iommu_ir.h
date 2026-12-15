/*
 * iommu_ir.h - the formats of VT-d interrupt remapping (K60): the table
 * entries and the "remappable" message a device sends. Pure functions,
 * no hardware: iommu.c owns the table and the registers, the tests check
 * these encodings bit by bit.
 *
 * HOW REMAPPING WORKS
 * Without it, an MSI message carries its own destination: the address
 * names a CPU, the data a vector, and any device - or a buggy driver's
 * stray DMA write to 0xFEExxxxx - can interrupt any CPU with any vector.
 * With it, the IOMMU sits in the way. The device's message only carries
 * an INDEX ("handle") into the Interrupt Remapping Table (IRT), which the
 * kernel fills in: each 16-byte entry (IRTE) says
 *   - which CPU and vector the interrupt goes to,
 *   - and which device may use it (its PCI requester id, "source id"):
 *     a message from another device that names this entry is refused.
 * A message naming an empty entry, or arriving in the old format while
 * that format is blocked, is refused and recorded as a fault.
 *
 * THE REMAPPABLE MESSAGE (VT-d spec 5.1.2.2)
 *   address  0xFEE | handle[14:0] << 5 | 1 << 4 (remappable)
 *            | 0 << 3 (no subhandle) | handle[15] << 2
 *   data     0 (with no subhandle the IOMMU ignores it)
 *
 * THE ENTRY (VT-d spec 9.10, the "remapped" format)
 *   bit 0       present
 *   bit 1       fault processing disable (0: faults are recorded)
 *   bit 2       destination mode (0: physical APIC id)
 *   bit 3       redirection hint (0: exactly that CPU)
 *   bit 4       trigger mode (0: edge)
 *   bits 5-7    delivery mode (0: fixed; 4: NMI, the HPET watchdog's)
 *   bit 15      0: remapped (1 would be "posted", for virtual machines)
 *   bits 16-23  vector
 *   bits 32-63  destination: x2APIC mode the whole 32-bit APIC id; xAPIC
 *               mode the 8-bit id in bits 40-47
 *   bits 64-79  source id (bus << 8 | device << 3 | function)
 *   bits 80-81  source-id qualifier (0: compare all 16 bits)
 *   bits 82-83  source validation type (1: check the source id)
 */
#ifndef DRIVERS_IOMMU_IOMMU_IR_H
#define DRIVERS_IOMMU_IOMMU_IR_H

#include <stdint.h>
#include <stdbool.h>

#define IOMMU_IRT_ENTRIES   256     /* one 4 KiB page of 16-byte entries    */
#define IOMMU_IRT_SIZE_CODE 7       /* IRTA.S: 2^(S+1) entries               */

#define IRTE_PRESENT        (1ull << 0)
#define IRTE_FPD            (1ull << 1)
#define IRTE_VECTOR(v)      ((uint64_t)(v) << 16)
#define IRTE_SVT_VERIFY     (1ull << 18)    /* in the upper half             */

/* The lower half of an entry: present, fixed, edge, physical, `vector`
 * to the CPU with `apic_id`. */
uint64_t iommu_irte_low(uint8_t vector, uint32_t apic_id, bool x2apic_mode);

/* The lower half for an NMI (delivery mode 100b in bits 7:5; the vector
 * is ignored) to the CPU with `apic_id` (K371: the HPET NMI watchdog). */
uint64_t iommu_irte_low_nmi(uint32_t apic_id, bool x2apic_mode);

/* The upper half: only device `source_id` may use the entry. */
uint64_t iommu_irte_high(uint16_t source_id);

/* The message a device must send to use entry `handle`. */
void iommu_ir_message(uint16_t handle, uint64_t *address, uint32_t *data);

/* Decode a remappable address back into its handle (the tests; and the
 * fault log). False if the address is not in remappable format. */
bool iommu_ir_handle_of(uint64_t address, uint16_t *handle);

/* A tiny allocator for table entries: a bitmap of IOMMU_IRT_ENTRIES.
 * Entry 0 is never handed out (a zeroed message from a confused device
 * names it, and it stays empty, so such a message is a fault). */
struct iommu_irt_bitmap {
    uint64_t used[IOMMU_IRT_ENTRIES / 64];
};
int  iommu_irt_alloc(struct iommu_irt_bitmap *b);      /* index or -ENOSPC */
void iommu_irt_free(struct iommu_irt_bitmap *b, unsigned index);
unsigned iommu_irt_in_use(const struct iommu_irt_bitmap *b);

#endif
