# Compressed memory (K851)

What it is, why, and how it fits the rest of memory management. Owner's
decision on 28 December 2026: count half the savings, with a switch for
strict promises.

## 1. What it does

When RAM runs short, the memory keeper squeezes program pages that have
not been used for a while (private anonymous memory: heaps and stacks)
into a compressed pool in RAM, with LZ4. A later touch decompresses the
page in the page-fault handler, which takes a few microseconds; reading
from a disk takes milliseconds. Kovalen has no swap file, so without this
the only answers to a full RAM are dropping file pages and ending programs.

## 2. The promise (owner's decision)

Kovalen promises every program page a full page of RAM when the page is
mapped (mm/user_memory.h, "COMMITTING"). A compressed page keeps its
promise: when it is touched again it needs a full page.

- **Default: half the savings count.** The RAM that compression saves
  (pages compressed minus the pool pages that hold them) counts half
  towards what may still be promised. So more programs fit in the same
  RAM. The other half is margin for the pool's waste and for pages that
  come back at once. Precisely: compressing N pages into P pool pages
  frees N - P pages of RAM and moves N pages from "backed" to "promised,
  not backed"; the promise room (mm/user_memory.c, takeable_pages) adds
  P + (N - P) / 2 for the pool (compressed_counted_pages). The room
  therefore grows by (N - P) / 2, half the saving. Strict counts only P,
  so the room is unchanged: compression then frees RAM for the caches
  and the kernel, never for new promises.
- **A refused promise makes room** (proc/process_memory.c,
  commit_or_compress): when a mapping's promise is refused by the
  machine's room and promises aren't strict, cold pages of other
  programs are compressed, step by step, until the promise fits, nothing
  more compresses, or 16384 pages were compressed for it. The program's
  own limit and its group's are not helped by compressing.
- **If the promise can't be kept** (many compressed pages are touched
  together while RAM is full), the out-of-memory path runs as usual
  (K835): the notice and SIGMEMORY first, then the bands decide,
  background first, the app in front last.
- **Strict promises (a switch):** nothing is counted. Compression then
  only frees RAM for the file cache and the kernel, and no program is
  ever ended because a compressed page came back. Root turns it on with
  `sudo mem strict on` (MEMORY_POLICY in abi/memory.h; an agent never
  may), or for every boot with the boot option `memory.strict`. What
  was already promised stays promised. A Settings switch that is kept
  across restarts is K852.

## 3. What is never compressed

- Shared memory and file pages (the page cache gives file pages back by
  dropping them, K833/K845).
- Pages of a process that holds the Human Only mark (K847, when it
  exists).
- The kernel's own memory.
- Pages that don't compress to 3/4 of a page or less: kept as they are
  (the saving would not pay for the work).

All-zero pages are stored as a mark alone, with no pool space.

## 4. How it works

- **Choosing cold pages.** The keeper walks the private pages of
  programs, background band first (K835's order: background, apps, the
  front app last; services after apps). The CPU sets a page-table entry's
  accessed bit on every use. The keeper clears the bit when it finds it
  set, and compresses a page whose bit is still clear on its next visit:
  not used since the last look.
- **Parking a page** (vmm.c). The entry is changed, under the space's
  lock, from "present, frame F" to "parked, pending, frame F" (not
  present), and the TLBs are flushed. The frame is then compressed
  outside any lock. If the entry is still "pending F", it becomes
  "parked, compressed, handle H" and F is freed. A touch in between finds
  "pending F" and simply maps F again, so nothing is lost.
- **A touch** (proc/process_memory.c). The fault finds a parked entry.
  For "compressed H" it takes a fresh page first, then, under the space's
  lock, decompresses H into it, maps it, and frees H. A failed
  decompression (the pool's memory was damaged) ends that program alone
  with a line in the log; the kernel goes on.
- **The pool** (mm/compressed.c). Size classes of 64 bytes up to 3072
  bytes; each pool page holds slots of one class and nothing else. What
  the pool knows about a pool page (class, used slots, lists) is in a
  descriptor in the kernel's own memory, and a handle names the
  descriptor and the slot (K877): damage to a pool page spoils only the
  pages stored in it - each load fails and ends its program - and the
  programs' teardown frees them normally; no handle makes the kernel read
  a frame the pool doesn't own. A handle carries its descriptor's
  generation (19 bits, bumped each time the descriptor is freed), so a
  stale or damaged handle is refused rather than naming the next owner's
  page; the generation never wraps - a descriptor freed at the top one is
  retired and its index never used again (K1771; it was 8 bits, and the
  256th reuse let a stale handle decode again). A parked entry holds the
  51-bit handle in its bits 12-62. The descriptors' table only grows; its
  first two pages (the directory and room for 85 pool pages) are made at
  boot, so the first compression - which comes when RAM is short - needs
  no RAM for its bookkeeping (K1175). Empty
  pool pages go back at once. The pool is capped at a quarter of RAM.
- **Unmapping and exit.** Unmapping a range frees its parked pages, and
  so does destroying an address space.

## 5. What a person and an agent can see

- `mem` (and `mem --json`): the memory compressed, the pool's RAM, the
  strict switch, and each program's compressed share. SYS_STATS
  STATS_COMPRESSED (abi/stats.h) gives the same to any program: stored,
  pool and counted bytes, the cap, totals since boot (stored, brought
  back, refused) and up to 256 programs with their compressed bytes.
  Anyone may read it, as anyone may list the programs.
- MEMORY_POLICY_STRICT_GET: anyone may read the switch; only root sets
  it (K852 adds the Settings switch and Task Manager's Compressed
  column).

## 6. Tests and measurements

KTESTs for: pages compressed and back unchanged; zero pages; pages that
don't compress; a touch while pending; unmapping and exit with parked
pages (no leaked pool page); the counted saving and the strict switch; a
damaged pool slot ending only its program. The pressure soak (task after
K851) runs programs past the RAM size. Benchmarks: compression and
decompression per page, and a fault on a compressed page.

Measured (KBENCH mm_compressed, src/mm/mm_bench.c; QEMU on the build
host, 3 boots, 28 December 2026 - the boots differ by up to 1.8x, and
the Legion will be faster): compressing a text page and freeing it
17-27 us, an all-zero page 2.5-4.3 us, decompressing a text page
4.5-8.7 us, a whole park, compress and bring back through the vmm
24-44 us. Not measured on the Legion yet.

Pressure soak (src/mm/mm_soak_test.c, `make test-mm-soak
SOAK_SECONDS=N`, 20 s in `make test`): eight `maptest churn` programs
wanting 1.2 times the free RAM, started one after another, each writing
and checking a hot tenth of its memory (9 touches in 10) while the rest
goes cold; all are ended and started again every minute. A program that
loses a write, crashes or ends for any other reason than the out-of-
memory path fails it, and so does a pool or free RAM that doesn't come
back. The pattern with touches spread evenly over more than RAM is
still to be rerun (K853).

15-minute run (QEMU, 256 MiB, 82d9058): 14 cycles, 112 programs, at
most 25 065 pages compressed in 1 358 pool pages (about 18.5 to 1),
475 521 compressed and 473 747 brought back, nothing lost, crashed or
ended for memory; free RAM 42 751 -> 43 082 pages, the pool back to
empty. /tmp refused the soak's own small file (-ENOSPC) in 12 of 14
cycles and a retry made it (K853).

