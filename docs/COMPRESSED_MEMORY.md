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
  come back at once.
- **If the promise can't be kept** (many compressed pages are touched
  together while RAM is full), the out-of-memory path runs as usual
  (K835): the notice and SIGMEMORY first, then the bands decide,
  background first, the app in front last.
- **Strict promises (a switch):** nothing is counted. Compression then
  only frees RAM for the file cache and the kernel, and no program is
  ever ended because a compressed page came back. The person turns it on
  in Settings, or with the boot option `memory.strict`.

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
  bytes; each pool page holds slots of one class, with a small header
  in the page itself. A handle names the pool page and the slot. Empty
  pool pages go back at once. The pool is capped at a quarter of RAM.
- **Unmapping and exit.** Unmapping a range frees its parked pages, and
  so does destroying an address space.

## 5. What a person and an agent can see

- `mem` and SYS_STATS: pages compressed, pool pages, the saving, and how
  much of what is promised rests on the counted half.
- Task Manager: a Compressed column for each process.
- Settings > System > Memory: the strict switch (person only; an agent
  may read it).

## 6. Tests and measurements

KTESTs for: pages compressed and back unchanged; zero pages; pages that
don't compress; a touch while pending; unmapping and exit with parked
pages (no leaked pool page); the counted saving and the strict switch; a
damaged pool slot ending only its program. The pressure soak (task after
K851) runs programs past the RAM size. Benchmarks: compression and
decompression per page, and a fault on a compressed page.
