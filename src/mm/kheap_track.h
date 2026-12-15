/*
 * kheap_track.h - who allocated the kernel heap blocks that are still
 *                 alive? A switch for leak tests (PLAN.md K375).
 *
 * A leak test (mm/leakcheck.h) sees THAT the kernel heap holds more
 * blocks after some work than before; it cannot see WHICH. While tracking
 * is on, every kmalloc records the new block with the chain of functions
 * that asked for it, and every kfree drops it again. What is left when the
 * test reports is exactly the set of blocks made during the window that
 * still live: the leak is among them, named by its callers.
 *
 * Off (the normal state) it costs one predictable branch on a variable in
 * kmalloc and kfree; nothing is recorded and no memory is held. The table
 * is allocated by kheap_track_start and freed by kheap_track_stop.
 */
#ifndef MM_KHEAP_TRACK_H
#define MM_KHEAP_TRACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* How many callers each record keeps (the innermost first). */
#define KHEAP_TRACK_FRAMES 6

/*
 * Start recording (up to `capacity` live blocks at once; more are counted
 * as missed and the report says so). Returns 0, -EBUSY if tracking is on
 * already (one user at a time), -EINVAL for a capacity of 0 or above
 * 65536, or -ENOMEM.
 * The table is a heap block itself, made BEFORE recording starts: take
 * the leak test's "before" snapshot after this call and the "after"
 * snapshot before kheap_track_stop, and both count it.
 */
int kheap_track_start(size_t capacity);

/*
 * Print every recorded block that is still alive - its address, size and
 * callers - grouped by call chain, at most `max_groups` groups, and return
 * how many blocks are alive. Tracking stays on.
 */
size_t kheap_track_report(size_t max_groups);

/* Forget every record so far, keep recording: the window starts again
 * (after the leak test's "before" snapshot, say). */
void kheap_track_reset(void);

/* How many recorded blocks are alive now (0 when tracking is off). */
size_t kheap_track_live(void);

/* Is `ptr` a recorded live block? If so, and `caller` isn't NULL, its
 * innermost caller (the code that called kmalloc, kzalloc...) goes there. */
bool kheap_track_lookup(const void *ptr, uint64_t *caller);

/* Stop recording and free the table. Does nothing when it is off. */
void kheap_track_stop(void);

/* ---- for kheap.c only ---- */
extern bool kheap_tracking;
void kheap_track_note_alloc(void *ptr, size_t size, uint64_t frame);
void kheap_track_note_free(const void *ptr);

#endif
