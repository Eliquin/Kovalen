/*
 * dma.h - memory that devices read and write on their own (DMA).
 *
 * A disk controller, a network card or a sound card copies data to and
 * from RAM by itself, using addresses the driver writes into its
 * registers and descriptors. Every driver gets that memory here, never
 * straight from the page allocator, for two reasons:
 *
 *   1. The address a device uses is not always the physical address. With
 *      an IOMMU (drivers/iommu/iommu.h) the device sees memory through
 *      page tables of its own, and only what was mapped there exists for
 *      it. dma_alloc_coherent() maps the new buffer for exactly that
 *      device and returns the address the DEVICE must use. Today that
 *      address happens to equal the physical address (the IOMMU's tables
 *      map each buffer at its own address), but drivers must not rely on
 *      it: they write the returned address into the hardware, and use the
 *      returned pointer themselves.
 *   2. One place knows every DMA buffer: it checks frees (a wrong size or
 *      an unknown pointer is a kernel bug and panics, like the page
 *      allocator's double free), and counts what is in use.
 *
 * "Coherent" means the CPU and the device see the same bytes without
 * cache flushing: true for PCI devices on x86, which snoop the caches.
 *
 * The device argument is the PCI device that will do the DMA. NULL is
 * allowed only for the tests' pretend hardware (registers in RAM): no
 * device, nothing to map, the address is the physical one. It is
 * enforced (K359): outside the kernel tests and benchmarks
 * (ktest_is_running) a NULL device is refused - NULL / -EINVAL, with a
 * failure line in the log naming the caller - because a driver passing
 * NULL by mistake would get memory no IOMMU mapping covers, and find out
 * only when its device's DMA is refused behind an IOMMU.
 *
 * Call these from threads only (not from interrupt handlers): with an
 * IOMMU, mapping waits for the hardware.
 */
#ifndef MM_DMA_H
#define MM_DMA_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/memory.h"
#include "drivers/pci.h"

/* An address as a device sees it. */
typedef uint64_t dma_addr_t;

/* The largest buffer or mapping these functions serve; anything larger
 * is refused (NULL / -EINVAL) before any arithmetic on its size. Drivers
 * ask for a few hundred KiB at most. */
#define DMA_MAX_BYTES ((size_t)64 << 20)

/* dma_alloc_coherent flags */
#define DMA_32BIT       1u      /* the device only does 32-bit addresses */

/*
 * A zeroed, physically contiguous, page-aligned buffer of at least
 * `bytes` (rounded up to whole pages) that `dev` may read and write.
 * Returns the kernel's pointer to it and stores the device's address in
 * *device_address; NULL (and *device_address = 0) if there is no memory,
 * no memory the device can reach (DMA_32BIT), or the IOMMU could not map
 * it.
 */
void *dma_alloc_coherent(const struct pci_device *dev, size_t bytes, unsigned flags,
                         dma_addr_t *device_address);

/*
 * Give a buffer back: unmapped from its device (and the IOMMU's caches
 * flushed) before the pages return to the allocator. `bytes` must be what
 * was asked for. The device must have stopped using it. NULL is ignored.
 */
void dma_free_coherent(void *virt, size_t bytes);

/* dma_map_phys directions: who writes */
#define DMA_TO_DEVICE       1u  /* the device only reads it              */
#define DMA_FROM_DEVICE     2u  /* the device writes it                  */
#define DMA_BIDIRECTIONAL   3u

/*
 * Let `dev` reach memory the kernel already has (whole pages around
 * [phys, phys + bytes)). Stores the device's address of `phys`. 0, or
 * -EINVAL (bad arguments), -EBUSY (those pages are already mapped, or
 * being mapped or unmapped, for this device), -ENOMEM. Undo with
 * dma_unmap_phys: the device, the device address it stored (exactly, the
 * offset into the first page included) and the same `bytes`. Unmapping
 * what is not mapped that way, or a mapping whose dma_map_phys has not
 * returned yet, or one being unmapped already, is a driver bug: a panic.
 * dma_unmap_phys returns 0 when the pages are the caller's to reuse again,
 * or -EIO when the device's IOMMU unit failed and did not confirm the
 * unmap (K1070): the device may still reach them, so the caller must
 * NEVER reuse or free them - keep them out of circulation for the boot
 * (fresh review r2 of K1070). The result can't be ignored (the compiler
 * refuses).
 */
int  dma_map_phys(const struct pci_device *dev, phys_addr_t phys, size_t bytes,
                  unsigned direction, dma_addr_t *device_address);
__attribute__((warn_unused_result))
int  dma_unmap_phys(const struct pci_device *dev, dma_addr_t device_address, size_t bytes);

/* Is there a finished mapping for `dev` that dma_unmap_phys(dev,
 * device_address, bytes) would undo? (For the tests and for checks.) */
bool dma_is_mapped(const struct pci_device *dev, dma_addr_t device_address, size_t bytes);

struct dma_stats {
    size_t   buffers;           /* dma_alloc_coherent buffers in use      */
    uint64_t buffer_pages;
    size_t   mappings;          /* dma_map_phys mappings in place         */
    uint64_t mapped_pages;
    uint64_t failures;          /* allocations or mappings refused        */
    /* Pages of freed buffers kept out of circulation for the rest of the
     * boot: their IOMMU unit failed, so it may still translate to them
     * (K1070; iommu_unmap's IOMMU_UNMAP_UNCONFIRMED). */
    uint64_t kept_pages;
    uint64_t unconfirmed_unmaps;    /* dma_unmap_phys whose unit failed  */
};
void dma_get_stats(struct dma_stats *out);

/*
 * For the kernel tests only: a function called, with no lock held, right
 * before each IOMMU call - BEFORE_MAP while the new buffer or mapping is
 * still "being mapped", BEFORE_UNMAP while it is "being unmapped" (dma.c,
 * A RECORD'S STATE). A test holds a caller there to check what the
 * others see meanwhile. Returns the hook it replaces; NULL removes it.
 * Ignored (and refused by an assertion) outside the kernel tests.
 */
enum dma_test_point { DMA_TEST_BEFORE_MAP, DMA_TEST_BEFORE_UNMAP };
typedef void (*dma_test_hook)(enum dma_test_point point, const struct pci_device *dev,
                              dma_addr_t device_address);
dma_test_hook dma_set_test_hook(dma_test_hook hook);

#endif
