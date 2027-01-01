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
 * (file system, vfs_file_identity) - the driver's node, which FAT, exFAT,
 * ext4, ramfs and bootfs give every open of one file, or NTFS's record
 * number (fs/lock.h). It keeps its OWN open of the file to fill pages
 * from (the "reader": read-only, opened by the kernel at the path the
 * file was opened at, and checked to be the same file) and, once a
 * writable shared mapping exists, one to write back through (the
 * "writer"). An open keeps the driver's node and the file system alive,
 * so the identity can't be reused by another file while a cache carries
 * it, and a volume is never unmounted under one.
 *
 * KEPT AFTER USE (debt K91)
 * Every read() of a file on a disk goes through its cache, made at the
 * first read, so a second read of the same bytes comes from RAM - also
 * after the last open is closed: a cache nobody uses (no mapping, no
 * open read or write in progress) becomes IDLE instead of going away.
 * Idle caches are kept on a list, least recently used first, within a
 * budget (PAGE_CACHE_IDLE_FILES files, an eighth of RAM in pages); past
 * it the oldest go. Only a cache of a file on a disk (not ramfs or
 * bootfs: in memory already) with its own reader, no writer and no
 * changed pages is kept. While a cache exists - idle or not - every
 * write() and truncate of the file through any open goes through it too
 * (fs/vfs.c finds it under the file system's lock, so a write can't miss
 * a cache made at that moment), so its pages always say what the file
 * says. What would make them wrong drops them: vfs.c drops the idle caches
 * of a file before deleting or renaming it (and, should the driver still
 * find the file busy, every idle cache of the volume), and all idle caches
 * of a volume before unmounting it - an eject, a USB stick pulled out, the
 * encrypted homes locked - or checking it. A volume that comes back is
 * another struct filesystem, so nothing cached from the old one can ever
 * show. A cache that goes away clears its pages (secure_zero): an
 * encrypted volume's files leave no plain text in free memory.
 *
 * CHANGES THAT CAN'T BE WRITTEN (K372; G5, the owner's policy, as the block
 * layer's WHEN WRITES FAIL, block/block.h)
 * A shared mapping's changes the file system refuses - a disk the block
 * layer made read-only after its own writes failed - are never dropped
 * silently. They stay dirty in the cache, tried again by every sync (the
 * flusher's every few seconds, `sync`, a file sync, MEMORY_SYNC), and
 * each sync that can't write them says -EIO. When the file's last user
 * goes - the mapping unmapped, the program gone, its handle closed (the
 * close says so in the log) - the cache is KEPT: tried once more, then
 * put on a list of kept caches with an open of its own to write through
 * (the program's open, and its file locks, can close), found again by
 * the next open of the file (so a read shows the changes, and a file sync
 * reports -EIO while they still can't be written), and written by the
 * next sync that succeeds - then it goes. Its opens keep the volume
 * mounted: unmounting (eject, locking the encrypted homes) is refused
 * with -EBUSY, and the log says why. A person decides: `disk retry` (the
 * block layer writes its kept blocks, the disk is writable again, the
 * next sync writes these) - or the volume goes regardless (a disk
 * unplugged, power-off, vfs_unmount_discarding): then the kept changes
 * are LOST, loudly (klog_fail, naming the file and how much). Bounded:
 * the kept caches' changed pages are at most PAGE_CACHE_KEPT_MAX_PAGES
 * together; past that, the oldest failures are lost, loudly, first.
 *
 * BOUNDED
 * One file keeps at most PAGE_CACHE_FILE_MAX_PAGES pages (a 1 GiB mapping
 * streams through them: the oldest page is dropped - written back first
 * if dirty - and simply read again if touched again), and all caches
 * together at most a quarter of RAM. When RAM runs short, clean pages
 * (mapped or not: their mappings are removed first and fault them in
 * again) are given back (page_cache_reclaim, called by user_page_alloc
 * through mm/reclaim.h), idle caches' pages first, then pages nobody
 * maps, then mapped ones. And before the page allocator itself says "no
 * more" to the kernel, or a ramfs write says "full", the cache is asked
 * for idle and unmapped clean pages (page_cache_shrink, through
 * mm/reclaim.h, which asks the block cache next).
 *
 * LOCKING
 * Each cache has a mutex. Order: a process's memory_lock, then a cache's
 * lock, then the file system's lock. Every page-table entry that points at
 * a cache page is made and removed with the cache's lock held, so the
 * cache always knows how many there are (`mapcount`) and can find them
 * through its list of mapping regions. The global list of caches has its
 * own mutex, taken after a cache lock or a file system's lock at most
 * (vfs.c looks a cache up under the file system's lock); reclaiming from
 * other caches only TRIES their locks, so it can run inside any cache's
 * fill. Caches are destroyed (their opens closed) with no lock held.
 */
#ifndef MM_PAGE_CACHE_H
#define MM_PAGE_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct page_cache;
struct filesystem;
struct vfs_file;
struct vm_region;

/* At most this many pages of one file (16 MiB). */
#define PAGE_CACHE_FILE_MAX_PAGES 4096
/* At most this many idle caches (each keeps an open of its file). */
#define PAGE_CACHE_IDLE_FILES 128
/* At most this many changed pages (32 MiB) kept, together, by caches
 * nobody uses whose changes could not be written (K372). */
#define PAGE_CACHE_KEPT_MAX_PAGES 8192

/* The cache of the file `file` is an open of, made if there is none yet,
 * with a new reference: 0 or -ENOMEM (or a file system error); -EINVAL
 * for an open with FILE_FROM_MEDIA (it is never mapped). */
int  page_cache_get(struct vfs_file *file, struct page_cache **out);
/* The cache of that file if one exists (a new reference), else NULL. */
struct page_cache *page_cache_find(struct vfs_file *file);
void page_cache_hold(struct page_cache *pc);
/* Its serial, a futex's name for it (sync/futex.h); the caller holds it. */
uint64_t page_cache_serial(const struct page_cache *pc);
void page_cache_put(struct page_cache *pc);
/* Where the cache's file is: its file system, and the path inside it its
 * reader was opened by (NULL: not known; another link to the same file
 * may be what a program opened). Both fixed for the cache's life: valid
 * while a reference is held. For an agent's revocation (K430). */
struct filesystem *page_cache_place(const struct page_cache *pc, const char **relative_out);

/* --- for the VFS (fs/vfs.c): read() and write() while a cache exists --- */

/* Drop the idle caches of file system `fs` (NULL: of every one) whose
 * reader was opened at a path inside fs for which match(path, arg) is
 * true (match NULL: all of them). A cache in use is left alone. Returns
 * how many went. Call it with no lock held. */
size_t page_cache_drop_idle(struct filesystem *fs,
                            bool (*match)(const char *relative, void *arg), void *arg);

/* Drop the kept caches (K372) of `fs` (NULL: of every one): their changes
 * that still can't be written are lost - each is logged with its file,
 * how much, and `reason`. For a volume that goes away whatever happens
 * (a disk unplugged, power-off, a forced unmount). Kept caches someone
 * uses right now (a sync, a new open) are left. Returns how many went.
 * No lock held. */
size_t page_cache_discard_kept(struct filesystem *fs, const char *reason);
/* The changed pages kept caches of `fs` (NULL: of all) hold. */
size_t page_cache_kept_pages(const struct filesystem *fs);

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
/* A file sync (vfs_file_sync): write back everything mappings changed.
 * 0 or -EIO - also -EIO, once, when an earlier write-back that nobody
 * could be told of (an unmap's, the background flush's) failed since the
 * last file sync or MEMORY_SYNC of the file said so (abi/memory.h). */
int  page_cache_sync(struct page_cache *pc);
/* The same write-back for a caller that answers to no program (a
 * handle's close, the flush): its own result only; a failure still owed
 * to the file's next sync stays owed (K1711). */
int  page_cache_flush(struct page_cache *pc);
/* page_cache_flush for every cache (vfs_sync_all): 0 or -EIO. */
int  page_cache_sync_all(void);
/* The same, passing by the caches of the filesystems `skip` says yes to
 * (NULL: none) - vfs_sync_background's, for disks that are away. */
int  page_cache_sync_except(bool (*skip)(const struct filesystem *fs));

/* --- for mappings (proc/process_memory.c) ---
 * `r` is a file region of a process (struct vm_region, proc/process.h)
 * whose `cache` is pc. */

/* A new mapping region uses the cache (it holds a reference already).
 * `writer`: an open of the file allowed to write, for a writable shared
 * mapping (NULL otherwise); the cache keeps it for writing back. */
void page_cache_attach(struct page_cache *pc, struct vm_region *r, struct vfs_file *writer);
/* The region (all of its pages unmapped already) no longer uses it. */
void page_cache_detach(struct page_cache *pc, struct vm_region *r);
/* A region is cut: r keeps its first `lower` pages and `piece` (its new
 * second half, which holds its own reference) uses the cache too. The
 * cut and the attach are one step for the cache (audit MM-2). */
void page_cache_split_region(struct page_cache *pc, struct vm_region *r, size_t lower,
                             struct vm_region *piece);
/* Two regions become one: r grows by next's pages and next (all of its
 * pages now covered by r) leaves the cache's list, in one step. The
 * caller then drops next's reference. */
void page_cache_merge_regions(struct page_cache *pc, struct vm_region *r,
                              struct vm_region *next);
/*
 * A fault at user page `va` of r (the access is allowed by r's
 * protection): map the cache page (shared, or read-only for private), or
 * make the private copy a write to a private mapping needs. 0, -EFAULT
 * (past the end of the file), -ENOMEM, -EIO.
 */
int  page_cache_fault(struct page_cache *pc, struct vm_region *r, uintptr_t va, bool write);
/* For a fault that lets go of its process's memory lock while the disk is
 * read (K831): is page `index` cached now (a hint - it may go at once)?
 * And read it into the cache: 0, or -EIO / -ENOMEM / -EFAULT (past the
 * end) - the fault that follows meets the same answer and gives it. The
 * caller holds a reference to pc. */
bool page_cache_has(struct page_cache *pc, uint64_t index);
int  page_cache_fill(struct page_cache *pc, uint64_t index);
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
/* The same, but mapped pages are taken whether a program used them lately
 * or not (K845): the last step before a program is warned or ended. */
size_t page_cache_reclaim_hard(size_t want);
/* The same, for a caller that may hold any lock: only TRIES the list's
 * lock too, and leaves pages a program maps alone (mm/reclaim.h,
 * RECLAIM_TRY). */
size_t page_cache_shrink(size_t want);
/* The same as page_cache_reclaim, but pages a program maps stay (the
 * background reclaim, mm/reclaim.h: it must not take a running program's
 * code to keep free memory above a mark). */
size_t page_cache_reclaim_unmapped(size_t want);
/* Pages held by all caches, and of those the ones known to be clean. */
size_t page_cache_pages(void);
size_t page_cache_clean_pages(void);

/* --- for tests --- */
size_t page_cache_resident(struct page_cache *pc);
size_t page_cache_count(void);          /* caches in use (not idle) */
/* Idle caches of files on fs (NULL: on any), and the pages they hold. */
size_t page_cache_idle_count(const struct filesystem *fs);
size_t page_cache_idle_pages(const struct filesystem *fs);
/* Set the per-file limit (0: back to PAGE_CACHE_FILE_MAX_PAGES). */
void page_cache_set_file_limit_for_tests(size_t pages);
/* Tests only (K825): `hook` runs where a new cache reads its file's size;
 * a negative result stands for that read failing. NULL: none. */
void page_cache_set_size_hook_for_tests(int (*hook)(void));
/* Tests: what a page read from the file system returns is the hook's
 * answer (given the frame and what was read); NULL to stop. */
void page_cache_set_read_hook_for_tests(long (*hook)(void *frame_bytes, long read));
/* Audit MM-1: make room in the file's cache while holding page `index`,
 * as a copy-on-write fault does. 0 if another page went, -ENOMEM if
 * nothing else could go, -EFAULT if the held page was evicted (the bug),
 * -ENOENT if the file or page is not cached. */
int page_cache_make_room_keeping_for_tests(struct vfs_file *file, uint64_t index);
/* Set the idle caches' budget in pages (0: back to the default; trimmed
 * at once). */
void page_cache_set_idle_budget_for_tests(size_t pages);
/* The frame holding page `index` of the file `file` is an open of, if
 * its cache holds it. */
bool page_cache_frame_for_tests(struct vfs_file *file, uint64_t index, uint64_t *frame);
/* Set the kept caches' budget in pages (0: back to the default;
 * trimmed at once). */
void page_cache_set_kept_budget_for_tests(size_t pages);
/* What a shared writable mapping through `writer` (open for writing) does
 * when the program stores `size` bytes at file offset `offset`: the cache
 * pages change and are dirty, written back by the next sync, an eviction
 * or the cache's last put - without a program. Within the file's last
 * page (-EFAULT past it, as a mapping faults). 0 or an error. */
int  page_cache_write_mapped_for_tests(struct vfs_file *writer, uint64_t offset,
                                       const void *data, size_t size);
/* Changed pages the cache of `file`'s file holds (0: no cache). */
size_t page_cache_dirty_pages_for_tests(struct vfs_file *file);
/* Called by page_cache_sync_all, in the syncing thread, with how many of
 * the caches it holds belong to `fs` (the one given with the hook), once
 * it has taken them and before it syncs any (each stays busy - an unmount
 * of its volume is -EBUSY - until the hook returns). NULL: none, the
 * normal state. One at a time; K451's test makes the busy window certain
 * with it on one CPU too. */
typedef void (*page_cache_sync_hook)(size_t caches_of_fs_held);
void page_cache_set_sync_all_hook_for_tests(page_cache_sync_hook hook,
                                            const struct filesystem *fs);

#endif
