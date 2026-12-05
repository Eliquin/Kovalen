/*
 * page_cache.h - the pages of a mapped file, shared by every mapping of it
 * and by read() and write().
 *
 * WHY
 * When two programs map the same file, they must see the same bytes - and
 * a third that read()s the file must see them too. So a file's pages are
 * kept once, in its PAGE CACHE, and every mapping points its page tables
 * at those same physical pages:
 *
 *      program A  ----\                                /--- read()
 *                      >---- page cache of the file ---<
 *      program B  ----/      (page 0, page 7, ...)     \--- write()
 *                                    |
 *                             the file system (fill on a miss,
 *                             write back what mappings changed)
 *
 * A SHARED mapping writes straight into the cache's pages; the CPU marks
 * the page-table entry "dirty", and the cache collects those marks and
 * writes the pages back through the file system's ordinary write path
 * (which refuses read-only volumes) on MEMORY_SYNC, unmap, exit, handle
 * close and vfs_sync_all. A PRIVATE mapping maps the cache's pages
 * read-only; the first write to one makes the program its own copy
 * ("copy-on-write"), so its changes never reach the cache or the file.
 *
 * WHICH FILE
 * A cache belongs to a FILE, not to one open of it: it is found by
 * (file system, the driver's node) - FAT, ramfs and bootfs give every open
 * of one file the same node. (exFAT and NTFS give each open its own node;
 * they are read-only, so separate caches there can never disagree, they
 * only share less.) A cache exists while something uses it: a mapping
 * (each holds a reference), a read or write in progress, a futex key. It
 * keeps one open of the file to fill pages from (the "reader") and, once a
 * writable shared mapping exists, one to write back through (the
 * "writer"); open files can't be renamed or deleted (fs/vfs.h), so the
 * identity stays valid. While a cache exists, read() and write() of the
 * file go through it, so mapped and read data always agree; without one
 * they go straight to the file system as before (debt K91).
 *
 * BOUNDED
 * One file keeps at most PAGE_CACHE_FILE_MAX_PAGES pages (a 1 GiB mapping
 * streams through them: the oldest page is dropped - written back first
 * if dirty - and simply read again if touched again), and all caches
 * together at most a quarter of RAM. When RAM runs short, clean pages
 * (mapped or not: their mappings are removed first and fault them in
 * again) are given back (page_cache_reclaim, called by user_page_alloc).
 *
 * LOCKING
 * Each cache has a mutex. Order: a process's memory_lock, then a cache's
 * lock, then the file system's lock. Every page-table entry that points at
 * a cache page is made and removed with the cache's lock held, so the
 * cache always knows how many there are (`mapcount`) and can find them
 * through its list of mapping regions. The global list of caches has its
 * own mutex, taken after a cache lock at most; reclaiming from other
 * caches only TRIES their locks, so it can run inside any cache's fill.
 */
#ifndef MM_PAGE_CACHE_H
#define MM_PAGE_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct page_cache;
struct vfs_file;
struct vm_region;

/* At most this many pages of one file (16 MiB). */
#define PAGE_CACHE_FILE_MAX_PAGES 4096

/* The cache of the file `file` is an open of, made if there is none yet,
 * with a new reference: 0 or -ENOMEM (or a file system error). */
int  page_cache_get(struct vfs_file *file, struct page_cache **out);
/* The cache of that file if one exists (a new reference), else NULL. */
struct page_cache *page_cache_find(struct vfs_file *file);
void page_cache_hold(struct page_cache *pc);
void page_cache_put(struct page_cache *pc);

/* --- for the VFS (fs/vfs.c): read() and write() while a cache exists --- */

/* Read through the cache: bytes read (0 at the end), or an error. */
long page_cache_read(struct page_cache *pc, uint64_t offset, void *buffer, size_t size);
/* Around a write or truncate of the file through any open of it: the
 * VFS does the file system's work between lock and unlock, and tells the
 * cache what it did, so no fill can slip in with the old bytes. */
void page_cache_lock(struct page_cache *pc);
void page_cache_unlock(struct page_cache *pc);
void page_cache_wrote_locked(struct page_cache *pc, uint64_t offset, const void *data,
                             size_t size);
void page_cache_truncated_locked(struct page_cache *pc, uint64_t size);
/* Write back everything mappings changed: 0 or -EIO. */
int  page_cache_sync(struct page_cache *pc);
/* page_cache_sync for every cache (vfs_sync_all): 0 or -EIO. */
int  page_cache_sync_all(void);

/* --- for mappings (proc/process_memory.c) ---
 * `r` is a file region of a process (struct vm_region, proc/process.h)
 * whose `cache` is pc. */

/* A new mapping region uses the cache (it holds a reference already).
 * `writer`: an open of the file allowed to write, for a writable shared
 * mapping (NULL otherwise); the cache keeps it for writing back. */
void page_cache_attach(struct page_cache *pc, struct vm_region *r, struct vfs_file *writer);
/* The region (all of its pages unmapped already) no longer uses it. */
void page_cache_detach(struct page_cache *pc, struct vm_region *r);
/* A region was split: `piece` (its new second half) uses the cache too. */
void page_cache_attach_piece(struct page_cache *pc, struct vm_region *piece);
/*
 * A fault at user page `va` of r (the access is allowed by r's
 * protection): map the cache page (shared, or read-only for private), or
 * make the private copy a write to a private mapping needs. 0, -EFAULT
 * (past the end of the file), -ENOMEM, -EIO.
 */
int  page_cache_fault(struct page_cache *pc, struct vm_region *r, uintptr_t va, bool write);
/* Remove r's pages in [va, va + pages * 4096): cache pages lose a mapping
 * (a shared region's changes are noted and written back), private copies
 * are freed. 0, or -EIO if the write-back failed (the pages are unmapped
 * all the same; the data stays dirty in the cache). */
int  page_cache_unmap_range(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                            size_t pages);
/* Write back what r (if shared) changed in that range: 0 or -EIO. */
int  page_cache_sync_range(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                           size_t pages);

/* --- memory pressure --- */

/* Give back up to `want` clean pages from caches whose lock is free right
 * now. Returns how many were freed. */
size_t page_cache_reclaim(size_t want);
/* Pages held by all caches, and of those the ones known to be clean. */
size_t page_cache_pages(void);
size_t page_cache_clean_pages(void);

/* --- for tests --- */
size_t page_cache_resident(struct page_cache *pc);
size_t page_cache_count(void);          /* caches that exist */
/* Set the per-file limit (0: back to PAGE_CACHE_FILE_MAX_PAGES). */
void page_cache_set_file_limit_for_tests(size_t pages);

#endif
