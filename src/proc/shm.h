/*
 * shm.h - shared memory: physical pages that several processes can map.
 *
 * Normally each process's memory is private: the same address means
 * different RAM in different processes. A shared memory object is a set of
 * physical pages that can be mapped into SEVERAL address spaces at once -
 * what one process writes, the others see immediately, with no copying.
 *
 * This is how the window manager (Stage 8) will work: each application
 * draws its window into a shared buffer, and the window manager reads the
 * pixels straight from it to compose the screen.
 *
 * The pages belong to the object, not to any process. They are taken
 * when the object is made (zeroed); a MAPPING of it gets them into its
 * page tables only when the program first touches each page
 * (proc/process_memory.c). Mappings are marked VMM_SHARED so that tearing
 * down a process's page tables doesn't free them; the object frees them
 * when its last reference goes. A futex in shared memory is keyed by the
 * object and the offset (sync/futex.c), so programs sharing it meet.
 */
#ifndef PROC_SHM_H
#define PROC_SHM_H

#include <stddef.h>
#include <stdint.h>
#include "proc/object.h"
#include "mm/memory.h"

/* The biggest shared memory object: room for a 4K screen's pixels. */
#define SHM_MAX_BYTES (64ull * 1024 * 1024)

struct shm {
    struct kobject object;      /* must be first */
    size_t         pages;
    phys_addr_t   *frames;      /* the physical pages, `pages` of them */
    uint32_t       owner;       /* the account it is counted against   */
};

/* A new zero-filled object of at least `bytes` (rounded up to pages), with
 * one reference, counted against the calling thread's account (K153).
 * Returns NULL with *error set (-EINVAL, -ENOMEM: no memory, all shared
 * memory has half of RAM, or this account has its share). */
struct shm *shm_create(size_t bytes, int *error);

/* Pages held by all shared memory objects together right now (for a task
 * manager's memory breakdown, SYS_STATS). */
size_t shm_total_pages(void);

static inline struct shm *shm_from_object(struct kobject *object)
{
    return (struct shm *)object;
}

#endif
