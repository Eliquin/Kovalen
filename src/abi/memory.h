/*
 * abi/memory.h - SYS_MEMORY (78): mapping files and memory, changing
 * protection, syncing and advice, as programs see it. Shared by the kernel
 * and the user library, so both agree on every number and layout.
 *
 * It is shaped so that a C library can build mmap, munmap, mprotect,
 * msync and madvise directly on it: the same arguments, the same units
 * (bytes, page-aligned addresses), the same error numbers.
 *
 * MEMORY ON DEMAND
 * Every mapping only RESERVES addresses. A page gets RAM the first time the
 * program touches it: zeroes for anonymous memory, the file's bytes for a
 * file mapping (read through the file's page cache, which every program
 * mapping the file and every read() of it share). So mapping a 1 GiB
 * file, or a large heap that is mostly unused, costs nothing until used.
 *
 * Anonymous memory and private writable file mappings are COUNTED when
 * they are mapped ("committed"): a mapping that the machine could not
 * give RAM to if every page were touched is refused at once with
 * -ENOMEM, rather than failing later. If RAM still runs out when a page
 * is first touched (the kernel itself used it meanwhile), only that
 * program is ended, with exit code EXIT_OUT_OF_MEMORY and a line in the
 * log - never the kernel, never another program.
 *
 *   op               a                                b        c       returns
 *   MEMORY_MAP       struct memory_map_request *in    0        0       the address
 *   MEMORY_UNMAP     address                          length   0       0
 *   MEMORY_PROTECT   address                          length   prot    0
 *   MEMORY_SYNC      address                          length   flags   0
 *   MEMORY_ADVISE    address                          length   advice  0
 *   MEMORY_SHM_SIZE  handle                           0        0       bytes
 *
 * Addresses must be page-aligned (4096); lengths are rounded up to whole
 * pages and may not be 0.
 *
 * MEMORY_MAP - a new mapping (struct memory_map_request below).
 *   flags must hold exactly one of MEMORY_PRIVATE and MEMORY_SHARED.
 *   MEMORY_ANONYMOUS: zeroed memory, no file (`handle` and `offset` are
 *       ignored). Shared anonymous memory is a fresh shared memory object
 *       (as SYS_SHM_CREATE) nobody else has a handle to.
 *   Otherwise `handle` is an open file (opened with FILE_READ, handle
 *       right RIGHT_READ) and `offset` a page-aligned byte offset in it.
 *       MEMORY_PRIVATE: copy-on-write - the program sees the file, but
 *       what it writes stays its own and never reaches the file.
 *       MEMORY_SHARED: the program's writes go to the file's page cache,
 *       seen at once by every other mapping and read() of the file, and
 *       written to the file on MEMORY_SYNC, on unmap, when the program
 *       ends, when any handle to the file is finally closed, and when
 *       the system syncs its disks. Writable shared mappings need the
 *       file opened with FILE_WRITE and the handle's RIGHT_WRITE (so a
 *       read-only volume can never be written through a mapping).
 *       Touching a page that lies wholly past the end of the file ends
 *       the program (as a bad address would) - also when the file is
 *       truncated under the mapping by anyone: its pages past the new end
 *       leave every mapping at once, the last page's bytes past the end
 *       read zero, and pages the file grows by again read zero, never the
 *       old bytes. A page of a private mapping the program has already
 *       copied (written) stays its own.
 *   `address` is a hint (0: anywhere): the mapping goes there if that
 *       range is free, else wherever the kernel chooses. With
 *       MEMORY_FIXED it must go exactly there, replacing whatever the
 *       program had mapped in that range (its own program image and stack
 *       can't be replaced: -EINVAL); MEMORY_FIXED_NOREPLACE fails with
 *       -EEXIST instead of replacing. A MEMORY_FIXED call that fails
 *       AFTER the old mappings were removed (-ENOMEM: a limit, or the
 *       commit) leaves the range unmapped, as Linux's MAP_FIXED does:
 *       the old contents are gone either way. A program that must not
 *       lose them maps with MEMORY_FIXED_NOREPLACE into a free range.
 *   MEMORY_ON_TOUCH (added December 2026, K586): only with
 *       MEMORY_PRIVATE | MEMORY_ANONYMOUS (else -EINVAL). The mapping's
 *       memory is promised page by page as it is first touched, not all
 *       when it is made (see "MEMORY ON DEMAND" in mm/user_memory.h):
 *       for thread stacks, of which a program touches only a little. The
 *       address space is still set aside, and the per-program and
 *       resource-group limits count the pages touched. A touch whose
 *       page cannot be promised then ends the program (EXIT_OUT_OF_MEMORY
 *       and a line in the log); no other program is ended for a refused
 *       promise (a promised page that then finds no RAM is handled as
 *       any other: the biggest program may be ended for it), and a
 *       system call copying to such a page fails with -EFAULT and the
 *       program ends on its way back. Giving pages back (MEMORY_UNMAP,
 *       MEMORY_ADVICE_DONT_NEED, the program's end) takes back exactly
 *       the promises of the pages touched. musl's thread stacks use it
 *       (docs/MUSL.md); a program wanting the classic promise leaves it
 *       out.
 *   prot: MEMORY_READ, MEMORY_WRITE (implies read on x86), or
 *       MEMORY_NONE (reserved, any access ends the program). A private
 *       anonymous mapping made MEMORY_NONE is not committed (changed
 *       December 2026, K640): it can't be touched, so only its address
 *       space is set aside; MEMORY_PROTECT commits its pages when it
 *       makes them readable or writable (a runtime reserving its heap's
 *       range, then committing it in pieces, as .NET's GC does).
 *       MEMORY_EXEC is refused (-EPERM): code may only come from program
 *       files that execution control allowed (debt K92).
 *   Errors: -EINVAL (bad flags, alignment, zero or huge length, not a
 *   regular file, address outside user space with MEMORY_FIXED), -EBADF,
 *   -EACCES (file or handle not open for what was asked), -EPERM
 *   (MEMORY_EXEC), -ENOMEM (no room, per-program or system limits, or
 *   the memory could not be committed), -EEXIST (FIXED_NOREPLACE),
 *   -EFAULT (the request itself is unreadable).
 *
 * MEMORY_UNMAP - remove every mapping in [address, address + length):
 *   parts of mappings too (the rest stays). Pages of the range that are
 *   not mapped are fine (nothing to do). A range touching the program
 *   image or the main stack is -EINVAL and changes nothing. Shared file
 *   pages written by the program are written to the file first. The
 *   unmap itself always happens (as POSIX munmap): if that write fails,
 *   the changed pages stay in the file's cache in memory, are tried
 *   again by every later sync of the file or of the system (a
 *   MEMORY_SYNC writes only the pages of its own range), and the failure
 *   is reported - once - by the next MEMORY_SYNC or file sync of that
 *   file (-EIO), also when the system's background flush, `sync` or
 *   another handle's close has written the pages meanwhile (K1711). When the
 *   file's last user is gone, pages that still can't be written are
 *   KEPT in memory (K372): an open of the file finds them again (reads
 *   show them; its syncs say -EIO while they can't be written), every
 *   sync tries them again, and the volume stays mounted until they are
 *   written. Only a volume that goes regardless (its disk unplugged,
 *   power-off) or more such pages than the kernel keeps (32 MiB, the
 *   oldest first) loses them - and the system log says which file and
 *   how much.
 *
 * MEMORY_PROTECT - change the protection of [address, address + length),
 *   which must be completely mapped (-ENOMEM otherwise) by mappings that
 *   are not the program image or stack (-EINVAL). Writing to a page
 *   without MEMORY_WRITE ends the program. -EACCES: write asked for a
 *   shared mapping of a file not open for writing, or of shared memory
 *   mapped read-only. -ENOMEM also if making a private file mapping
 *   writable, or an uncommitted MEMORY_NONE anonymous mapping (K640)
 *   readable or writable, cannot be committed: then nothing changes.
 *   Pages made MEMORY_NONE again stay committed (and keep their
 *   contents) until unmapped or mapped over.
 *
 * MEMORY_SYNC - write the shared file pages of [address, address + length)
 *   that the program changed to their files, before returning (the range
 *   must be mapped: -ENOMEM). flags: MEMORY_SYNC_NOW (as msync's MS_SYNC
 *   or MS_ASYNC: both write before returning) and/or
 *   MEMORY_SYNC_INVALIDATE (accepted: mappings are always coherent with
 *   the page cache). -EIO if a write failed.
 *
 * MEMORY_ADVISE - advice about [address, address + length) (mapped:
 *   -ENOMEM; not the program image or stack: -EINVAL).
 *   MEMORY_ADVICE_NORMAL, _RANDOM, _SEQUENTIAL, _WILL_NEED: accepted, no
 *       effect yet.
 *   MEMORY_ADVICE_DONT_NEED: the pages are given back now. The next touch
 *       sees zeroes (anonymous private), the file's contents again
 *       (private file mapping: the program's changes are dropped), or the
 *       shared contents (shared memory and shared files keep their data;
 *       changed file pages are written first).
 *
 * MEMORY_SHM_SIZE - how many bytes the shared memory object behind
 *   `handle` holds: its size rounded up to whole pages, exactly what
 *   SYS_SHM_MAP maps (so reading that many bytes from the mapping is
 *   always safe). Any handle to the object will do, whatever its rights:
 *   the size is not the contents. A program handed shared memory by
 *   another one asks this BEFORE it maps and reads it, instead of
 *   trusting a size the sender announced (the desktop does, for a
 *   drag's list of paths: wm/protocol.h, WM_DRAG_START_SHARED). -EBADF:
 *   no such handle, or one to something else (a port, a file...);
 *   -EINVAL: b or c not 0.
 *
 * The older calls stay as they were: SYS_MEMORY_MAP (11) is a private
 * anonymous read/write MEMORY_MAP, SYS_MEMORY_UNMAP (12) removes a whole
 * mapping by its start address, SYS_SHM_MAP (15) maps all of a shared
 * memory object. Their memory is given on demand too.
 *
 * FUTEXES IN SHARED MEMORY
 * SYS_FUTEX (abi/thread.h) on a word in shared memory or a shared file
 * mapping is keyed by the object and the offset in it, so two programs
 * that map the same object (anywhere in their address spaces) wait on and
 * wake the same futex. In private memory a futex is private to the
 * program, as before.
 */
#ifndef ABI_MEMORY_H
#define ABI_MEMORY_H

#include <stdint.h>

/* SYS_MEMORY operations. */
#define MEMORY_MAP          0u
#define MEMORY_UNMAP        1u
#define MEMORY_PROTECT      2u
#define MEMORY_SYNC         3u
#define MEMORY_ADVISE       4u
#define MEMORY_SHM_SIZE     5u      /* added December 2026 (K263) */
#define MEMORY_POLICY       6u      /* added December 2026 (K851) */

/*
 * MEMORY_POLICY (a = MEMORY_POLICY_*, b, c = 0): the machine's memory
 * rules (docs/COMPRESSED_MEMORY.md).
 *   MEMORY_POLICY_STRICT_GET (b = 0): 1 if promises are strict - the RAM
 *       compression saves is not promised to programs - else 0. Anyone.
 *   MEMORY_POLICY_STRICT_SET (b = 0 or 1): set it. Root only (an agent
 *       never is root), so a person decides, in Settings; -EPERM for
 *       anyone else, -EINVAL for another b. Takes effect at once: what
 *       was already promised stays promised.
 */
#define MEMORY_POLICY_STRICT_GET  0u
#define MEMORY_POLICY_STRICT_SET  1u

/* Protection (as PROT_*). */
#define MEMORY_NONE         0u
#define MEMORY_READ         (1u << 0)
#define MEMORY_WRITE        (1u << 1)
#define MEMORY_EXEC         (1u << 2)
#define MEMORY_PROT_ALL     (MEMORY_READ | MEMORY_WRITE | MEMORY_EXEC)

/* MEMORY_MAP flags (as MAP_*). */
#define MEMORY_SHARED           (1u << 0)
#define MEMORY_PRIVATE          (1u << 1)
#define MEMORY_ANONYMOUS        (1u << 2)
#define MEMORY_FIXED            (1u << 3)
#define MEMORY_FIXED_NOREPLACE  (1u << 4)
#define MEMORY_ON_TOUCH         (1u << 5)   /* added December 2026 (K586) */
#define MEMORY_MAP_FLAGS    (MEMORY_SHARED | MEMORY_PRIVATE | MEMORY_ANONYMOUS | \
                             MEMORY_FIXED | MEMORY_FIXED_NOREPLACE | MEMORY_ON_TOUCH)

/* MEMORY_SYNC flags. */
#define MEMORY_SYNC_NOW         (1u << 0)
#define MEMORY_SYNC_INVALIDATE  (1u << 1)
#define MEMORY_SYNC_FLAGS   (MEMORY_SYNC_NOW | MEMORY_SYNC_INVALIDATE)

/* MEMORY_ADVISE advice (as MADV_*). */
#define MEMORY_ADVICE_NORMAL      0u
#define MEMORY_ADVICE_RANDOM      1u
#define MEMORY_ADVICE_SEQUENTIAL  2u
#define MEMORY_ADVICE_WILL_NEED   3u
#define MEMORY_ADVICE_DONT_NEED   4u

/* The largest single mapping (bytes). */
#define MEMORY_MAP_MAX_BYTES    (1ull << 32)

/* Exit code of a program ended because a page it touched could not be
 * given RAM (see "MEMORY ON DEMAND"), or ended by the kernel to free RAM
 * for another (the biggest program in the worst band; audit 16: never
 * EXIT_KILLED, which says someone asked). Next to EXIT_KILLED
 * (abi/syscall.h). */
#define EXIT_OUT_OF_MEMORY      (-1001)

struct memory_map_request {
    uint64_t address;           /* hint, or the address (MEMORY_FIXED)       */
    uint64_t length;            /* bytes (rounded up to pages)               */
    uint32_t protection;        /* MEMORY_READ | MEMORY_WRITE, or MEMORY_NONE */
    uint32_t flags;             /* MEMORY_SHARED or MEMORY_PRIVATE, ...      */
    int64_t  handle;            /* a file handle (not MEMORY_ANONYMOUS)      */
    uint64_t offset;            /* byte offset in the file, page-aligned     */
};
_Static_assert(sizeof(struct memory_map_request) == 40, "memory_map_request layout");

#endif
