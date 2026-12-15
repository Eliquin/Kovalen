/*
 * iommu_ir.c - encodings of VT-d interrupt remapping (see iommu_ir.h).
 */
#include "drivers/iommu/iommu_ir.h"
#include "lib/errno.h"

uint64_t iommu_irte_low(uint8_t vector, uint32_t apic_id, bool x2apic_mode)
{
    /* Fixed delivery, edge, physical destination, no redirection hint,
     * faults recorded: all those fields are zero. */
    uint64_t destination = x2apic_mode ? (uint64_t)apic_id << 32
                                       : (uint64_t)(apic_id & 0xFF) << 40;
    return IRTE_PRESENT | IRTE_VECTOR(vector) | destination;
}

uint64_t iommu_irte_low_nmi(uint32_t apic_id, bool x2apic_mode)
{
    uint64_t destination = x2apic_mode ? (uint64_t)apic_id << 32
                                       : (uint64_t)(apic_id & 0xFF) << 40;
    return IRTE_PRESENT | 4ull << 5 | destination;
}

uint64_t iommu_irte_high(uint16_t source_id)
{
    return (uint64_t)source_id | IRTE_SVT_VERIFY;   /* SQ 0: all 16 bits must match */
}

void iommu_ir_message(uint16_t handle, uint64_t *address, uint32_t *data)
{
    *address = 0xFEE00000ull | (uint64_t)(handle & 0x7FFF) << 5 | 1u << 4 |
               (uint64_t)(handle >> 15) << 2;
    *data = 0;
}

bool iommu_ir_handle_of(uint64_t address, uint16_t *handle)
{
    if ((address & 0xFFF00000ull) != 0xFEE00000ull || !(address & (1u << 4)))
        return false;
    *handle = (uint16_t)(((address >> 5) & 0x7FFF) | ((address >> 2) & 1) << 15);
    return true;
}

int iommu_irt_alloc(struct iommu_irt_bitmap *b)
{
    for (unsigned i = 1; i < IOMMU_IRT_ENTRIES; i++) {
        if (!(b->used[i / 64] & (1ull << (i % 64)))) {
            b->used[i / 64] |= 1ull << (i % 64);
            return (int)i;
        }
    }
    return -ENOSPC;
}

void iommu_irt_free(struct iommu_irt_bitmap *b, unsigned index)
{
    if (index > 0 && index < IOMMU_IRT_ENTRIES)
        b->used[index / 64] &= ~(1ull << (index % 64));
}

unsigned iommu_irt_in_use(const struct iommu_irt_bitmap *b)
{
    unsigned n = 0;
    for (unsigned i = 0; i < IOMMU_IRT_ENTRIES / 64; i++)
        for (uint64_t bits = b->used[i]; bits != 0; bits &= bits - 1)
            n++;                        /* (no libgcc: no popcount call) */
    return n;
}
