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
 * The pages belong to the object, not to any process. They are PROMISED
 * when the object is made (mm/user_memory.h) and taken, zeroed, when
 * first touched (K837, shm.c): a mapping gets a page into its page tables
 * when the program first touches it (proc/process_memory.c), taking it
 * for the object if nobody had yet. Mappings are marked VMM_SHARED so that tearing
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

/* Audit 7, K972: an agent's shared memory, all its objects together, may
 * be at most this fraction (1/N) of its person's share - so an agent
 * can't use up the share the person's own windows draw from. */
#define SHM_AGENT_SHARE_DIVISOR 4

/* Pages of shared memory agent `agent` holds now (tests). */
size_t shm_agent_pages(uint32_t agent);

struct shm {
    struct kobject object;      /* must be first */
    size_t         pages;
    phys_addr_t   *frames;      /* `pages` of them; PHYS_NULL until first
                                 * touched (shm_page), then fixed until the
                                 * object goes                          */
    size_t         resident;    /* frames taken (atomic)               */
    size_t         committed;   /* the machine's promise: `pages`      */
    uint32_t       owner;       /* the account it is counted against   */
    uint32_t       agent;       /* and the agent (0: none; K972)       */
    uint64_t       serial;      /* its futexes' name (sync/futex.h)    */
};

/* A new zero-filled object of at least `bytes` (rounded up to pages), with
 * one reference, counted against the calling thread's account (K153).
 * Returns NULL with *error set (-EINVAL, -ENOMEM: no memory, all shared
 * memory has half of RAM, or this account has its share). */
struct shm *shm_create(size_t bytes, int *error);

/* The same with every page taken at once, for a kernel writer that can't
 * wait for a page when it writes (the camera, from a USB completion). */
struct shm *shm_create_resident(size_t bytes, int *error);

/* Page `index` of the object, taken now (zeroed) if nobody had yet; the
 * same frame for every caller until the object goes. PHYS_NULL: no RAM
 * even after dropping clean caches (the promise was kept, the kernel took
 * the room meanwhile) - a fault answers -ENOMEM. May wait (reclaim). */
phys_addr_t shm_page(struct shm *shm, size_t index);

/* Page `index` if taken, else PHYS_NULL (it reads as zeroes). Never waits. */
phys_addr_t shm_page_if_present(const struct shm *shm, size_t index);

/* Pages of all objects really in RAM right now (the memory breakdown). */
size_t shm_resident_pages(void);

/* Pages of all shared memory objects together, touched or not (their
 * cap: half of RAM). */
size_t shm_total_pages(void);

static inline struct shm *shm_from_object(struct kobject *object)
{
    return (struct shm *)object;
}

#endif
