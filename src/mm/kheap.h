/*
 * kheap.h - the kernel heap: kmalloc() and kfree(), the kernel's version of
 *           malloc() and free(). See kheap.c for how it works.
 *
 * Rules:
 *  - Memory from kmalloc is aligned to 16 bytes and NOT cleared.
 *    Use kzalloc() if you need zeros.
 *  - kmalloc returns NULL when memory runs out. ALWAYS check.
 *  - kfree(NULL) does nothing. Freeing anything else that didn't come from
 *    kmalloc, or freeing twice, is a kernel bug: it panics.
 *  - All functions may be used from interrupt handlers.
 */
#ifndef MM_KHEAP_H
#define MM_KHEAP_H

#include <stddef.h>
#include <stdint.h>

void  kheap_init(void);

void *kmalloc(size_t size);
void *kzalloc(size_t size);                     /* zero-filled            */
void *kcalloc(size_t count, size_t size);       /* zero-filled array,
                                                   overflow-checked       */
void *krealloc(void *ptr, size_t new_size);     /* resize, keeping data   */
void  kfree(void *ptr);

/* How many bytes can really be used at ptr (>= the size asked for). */
size_t ksize(const void *ptr);

/*
 * Check a pointer without freeing it: 0 if it is a live kmalloc block,
 * -EINVAL if it's not a heap pointer at all, -ENOENT if it is a heap slot
 * that's currently free (using it would be a "use after free").
 */
int kheap_validate(const void *ptr);

struct kheap_stats {
    uint64_t live_allocations;  /* kmalloc'd and not yet freed             */
    uint64_t live_bytes;        /* their usable size (slot/block sizes)    */
    uint64_t slab_pages;        /* pages used for small objects            */
    uint64_t large_pages;       /* pages used for large blocks             */
};
void kheap_get_stats(struct kheap_stats *stats);

#endif
