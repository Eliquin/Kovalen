# Learning from other operating systems

What this is: for each part of Kovalen, how mature systems solved the same
problem, which of their decisions held up over decades and which they had
to struggle with or replace, and what Kovalen should take from it. The goal
(owner, 28 December 2026) is to learn from their successes and not repeat
their architectural mistakes. It is a study, not a plan: every "adopt" or
"consider" below is a proposal the owner decides on, and what is accepted
becomes a K-row in PLAN.md.

## Rules for sources

- **Open source, read freely:** FreeBSD, OpenBSD, illumos (CDDL), Fuchsia's
  Zircon (MIT/BSD), seL4 (GPL for the kernel, BSD for libraries), XNU
  (Apple Public Source License). Ideas may be used; code only under
  PLAN.md section 7's licence rules.
- **Linux (GPL):** read to understand, never copied. Credit what was
  learned in comments.
- **Windows NT:** only from what Microsoft or authors published: the
  *Windows Internals* books (Russinovich, Solomon, Ionescu, Yosifovich),
  Microsoft's driver and API documentation, Microsoft Research papers.
  **Never leaked source** (such as the Windows Server 2003 code on
  GitHub): it is no licence, and reading it taints the reader.
- Every claim about another system names its public source in the
  sources list at the end of its chapter. Where memory or a secondary
  source is all there is, it says so.

## How each chapter is built

For each decision: what each system chose; **held up** (still the design
decades later, or copied by others); **struggled** (replaced, patched for
years, or a known source of trouble), with the reason; and a **verdict for
Kovalen**: keep (we already chose well), adopt, consider (needs a design
and the owner), or avoid.

---

## Chapter 1. Memory management (28 December 2026)

Compared: Linux, FreeBSD, XNU (macOS/iOS), Windows NT, Fuchsia's Zircon,
and where useful Solaris/illumos. Kovalen's side comes from the src/mm
audit (docs/audit/BUGS_AND_RISKS.md, FEATURE_COMPLETENESS.md section 1).

### 1.1 Promising memory: overcommit or strict commit

- **Linux** overcommits by default: allocations succeed beyond what RAM
  and swap can hold, and the out-of-memory killer ends someone when the
  promises come due. The reason is historical: `fork()` copies a whole
  process on paper, and most of it is never touched, so strict counting
  would refuse forks that would have worked. Strict mode exists
  (`vm.overcommit_memory=2`) but few run it, because so much software
  reserves address space it never uses.
- **Windows NT** has kept a strict **commit charge** since the first
  version: every private page is counted against RAM plus the page file
  when it is reserved for use, and an allocation that can't be backed
  fails at once, where the program can handle it.
- **XNU** overcommits, like Linux, and relies on the compressor and
  jetsam (1.2) instead.
- **Zircon** commits a VMO's pages on use; its out-of-memory handling is
  done in user space, by policy.
- **Held up:** NT's strict commit. Failure comes where a program can
  handle it, not later in a random page fault. Microsoft Research's "A
  fork() in the road" (HotOS 2019) argues that `fork` is the root cause
  of Unix's overcommit and of much complexity besides.
- **Struggled:** Linux overcommit makes failures land far from their
  cause (a page fault in any program), and pushed Linux into the OOM
  killer's long troubles (1.2).
- **Kovalen:** strict commit, with an explicit on-touch variant
  (MEMORY_ON_TOUCH) and reservations; no `fork` (owner's decision, K240).
  **Keep.** This is the NT decision, and it suits a system that promises
  honest state. The price is that strict commit with no swap wastes RAM
  on promises never used; 1.5 (compression) is the answer that keeps the
  promise honest.

### 1.2 Running out: who is ended, and when

- **Linux:** the kernel OOM killer runs only when allocation has already
  failed, after reclaim has thrashed for a long time; for years desktops
  froze for minutes before it acted. The fixes came from outside the old
  design: **PSI** (pressure stall information, 2018) measures how long
  tasks wait on memory, and user-space daemons act on it early
  (Facebook's oomd, then systemd-oomd; Android's lmkd).
  `oom_score_adj` lets each process be ranked.
- **XNU: jetsam / memorystatus.** Every process is in a priority band
  (foreground app, background app, idle, daemon...). Under pressure the
  kernel first warns (apps get a memory warning and drop caches), then
  ends idle and background processes in band order, long before the
  front app or the system services suffer. This is why iOS runs well with
  little RAM.
- **NT:** strict commit makes "out of commit" a refused allocation, not a
  killing. It offers **memory resource notifications**
  (`CreateMemoryResourceNotification`: low or high memory) so programs can
  react, and trims working sets (1.3) before paging.
- **Held up:** act early, by priority, and warn first (XNU, Android, and
  Linux's own late turn to PSI).
- **Struggled:** Linux's in-kernel killer that acts last and judges by
  size alone. Twenty years of patches did not fix it; measuring pressure
  and acting early from user space did.
- **Kovalen:** ends the biggest program of the toucher's account when RAM
  is gone; process 1 waits (MM-4, MMR-2); a group's own limit ends only
  its member (MMR-1). No priorities, no warning (K835), and reclaim starts
  only when an allocation fails (K834). **Adopt** XNU's model in
  Kovalen's terms: priority bands set by sessionk (the person's front
  app, other apps, background agents, services), a pressure signal to
  programs before anything is ended (kui apps drop caches), and ending in
  band order. This also serves docs/AI.md: an agent's background job is
  ended before the person's open document.

### 1.3 Which pages stay: replacement and aging

- **Linux** used two LRU lists (active and inactive) for twenty years,
  with heuristics that were tuned again and again and still misjudged
  workloads (a large file read pushing out a desktop's working set). In
  6.1 (2022) Google's **multi-generational LRU** replaced it for many
  users, after measurements on Android and ChromeOS showed fewer kills and
  less CPU spent scanning.
- **FreeBSD:** page queues (active, inactive, laundry) aged by a clock
  over the pages' accessed bits; the laundry queue (2017) separated dirty
  pages from clean so cleaning and freeing don't fight.
- **NT:** a **working set** per process (the pages it currently holds),
  trimmed under pressure; trimmed pages go to the **standby list**, still
  valid and quickly given back on a fault, and are freed only when needed.
  Since Vista the standby list has eight priorities (SuperFetch keeps the
  pages of programs you use often at a higher priority).
- **XNU:** active and inactive queues plus the compressor (1.5).
- **Held up:** aging by accessed bits over a global view (FreeBSD's clock,
  MGLRU's generations); NT's standby list, which makes freeing a page and
  losing it two different steps.
- **Struggled:** Linux's two-list heuristics (replaced after two decades);
  per-process working sets can be unfair when one process grows fast.
- **Kovalen:** an LRU per file in the page cache, a quarter of RAM in
  all, no global aging, accessed bits not read (K833). **Adopt** global
  aging with generations or a clock over accessed bits, one view across
  files. **Consider** a standby list: a page given back stays valid until
  its frame is really needed, so a closed file reopened soon costs
  nothing.

### 1.4 One cache or two: files, blocks and the buffer cache

- Old Unix had a **buffer cache** (disk blocks) and, with mmap, a page
  cache for mapped files: the same data in RAM twice, and coherency bugs
  between `read()` and a mapping. **Linux** unified them in 2.4 (2001);
  FreeBSD unified its VM and buffer cache; **NT**'s Cache Manager never had
  the problem: it maps files into memory through the memory manager, so
  file data has one home. SunOS 4 (1987) was the first to unify.
- **Held up:** one copy of file data, owned by the memory manager.
- **Kovalen:** the page cache (files) and the block cache (blocks) both
  exist; the audit marked double caching "likely" for file data read
  through both. **Adopt:** confirm, then make the page cache the one home
  of file data and keep the block cache for metadata only, as Linux and
  FreeBSD ended up doing.

### 1.5 More in the same RAM: compression and swap

- **macOS** (10.9, 2013) compresses inactive pages before writing
  anything to disk; **Windows 10** (2015) added a compression store in the
  same spirit; **Linux** has zram and zswap. On desktops with SSDs this
  beat swap by a wide margin: compressing a page is far faster than
  writing it, and typical memory compresses about 2-3 times.
- **Held up:** compression first, swap (if any) last.
- **Kovalen:** no swap, no compression; strict commit keeps it correct.
  **Consider, later:** a compressed store for inactive private pages.
  With strict commit it would not raise what may be promised (the
  promise must hold even for pages that don't compress); it would leave
  more RAM for the page cache and for the person's apps. Not urgent on
  the Legion's 16 GiB.

### 1.6 Faults and the address-space lock

- **Linux** took every fault under one lock per process (`mmap_sem`, later
  `mmap_lock`). For twenty years it was a famous scaling problem
  (threaded programs, and a fault doing disk I/O stalling every other
  thread's fault). Speculative page faults were tried for years and
  dropped; **per-VMA locks** (6.4, 2023) finally fixed it.
- **FreeBSD:** a lock per VM object, the map lock taken briefly.
- **Held up:** the lock that a fault takes covers only what the fault
  touches, and no disk I/O is done while holding a lock others need.
- **Struggled:** Linux's one lock per address space; fixing it after
  millions of lines depended on it took two decades.
- **Kovalen:** the same shape as Linux's old design: one `memory_lock`
  per process held over the whole fault, file reads included (K831).
  **Adopt early, before more code depends on it:** this is the clearest
  case of "fix it while it is still cheap". Design per-region locking
  (or drop the lock over I/O and retry) now.

### 1.7 Memory as an object

- **Mach** (inherited by XNU and the BSDs): a **VM object** behind each
  mapping, with **shadow objects** for copy-on-write. Fork after fork
  builds long shadow chains; collapsing them correctly is a known source
  of complexity and bugs in every Mach-derived VM.
- **NT:** **section objects** (shared memory and mapped files are the same
  thing) behind handles with security descriptors.
- **Zircon:** a **VMO** (virtual memory object) is a handle with rights
  (read, write, map, duplicate); files, shared memory, DMA buffers and
  copy-on-write clones are all VMOs. There is no fork, so no deep shadow
  chains.
- **Held up:** one memory object type behind a handle with rights (NT
  sections, Zircon VMOs).
- **Struggled:** Mach's shadow chains, a cost of `fork`.
- **Kovalen:** regions inside a process; shared memory objects
  (`shm.c`), file mappings and DMA buffers are three separate kinds.
  **Consider:** one memory object behind a handle with rights, the
  Zircon way. It fits PLAN.md section 5 and docs/AI.md (narrow,
  explicit permissions: pass a read-only view of a buffer to an agent).
  A design step of its own, not a fix.

### 1.8 Big pages

- **Linux transparent huge pages** (2011) silently merge memory into 2
  MiB pages. For years databases (Redis, MongoDB, Oracle) told users to
  turn THP off: background merging (khugepaged) and compaction caused
  latency spikes and memory bloat. Linux's later answer was **folios**
  (5.16 onwards): bigger units of memory handled explicitly.
- **NT and XNU:** large pages only on request (NT needs a privilege).
- **Struggled:** transparent, automatic huge pages.
- **Kovalen:** huge pages for the kernel's direct map only. **Avoid**
  transparent huge pages. If programs need them later: explicit, on
  request, like NT.

### 1.9 The kernel's own allocator

- **Solaris slab allocator** (Bonwick, 1994) and its **magazines and
  vmem** (2001: per-CPU caches of objects, an arena for address ranges)
  became the model everywhere: Linux (SLAB, then SLUB; SLOB removed in
  2023), FreeBSD's UMA, XNU's zalloc.
- **NT:** pool allocations carry a four-letter **pool tag** naming their
  owner, so a leak or an overflow points at its owner at once (poolmon);
  **Driver Verifier**'s special pool puts an allocation against a guard
  page to catch overruns as they happen.
- **Held up:** slab with per-CPU magazines; pool tags; a switchable
  verifier.
- **Kovalen:** per-CPU size classes up to 1 KiB with sealed headers and
  poison; nothing from 1 KiB to 8 KiB (K838); no owner tags; the leak
  checks count totals. **Adopt** size classes up to 8 KiB (K838) and
  **consider** owner tags per allocation (cheap, and leaks found in
  seconds) and a verifier-style special-pool mode for one driver or
  subsystem at a time.

### 1.10 Address layout and execution rights

- **OpenBSD** made W^X the rule in 2003 and randomised everything it
  could; **NT** added DEP (2004) and ASLR (Vista, 2007), at first opt-in
  per program, which left years of unprotected programs; **Linux** made
  PIE the default in distributions much later.
- **Struggled:** opt-in protection. Programs that didn't opt in stayed
  exposed for a decade.
- **Kovalen:** W^X refused in both halves; stacks, heap and mappings
  randomised; programs load at a fixed address (K836). **Adopt** PIE for
  every program by default, not opt-in, while Kovalen has few programs.

### 1.11 Limits for groups of programs

- **Linux cgroups v1** let each controller (memory, CPU, I/O) have its
  own hierarchy; the result was inconsistent and hard to use, and
  **cgroups v2** (2016) moved to one hierarchy for all controllers, with
  memory pressure signals and `memory.high` (slow down before the hard
  limit).
- **NT job objects:** limits for a group of processes, one level.
- **Held up:** one hierarchy for all resources; a soft limit that
  pushes back before the hard limit refuses.
- **Kovalen:** resource groups (rgroup) with a memory limit, one tree.
  **Keep** the single hierarchy; **adopt** a soft limit and pressure
  signal per group (part of K835).

### 1.12 Reporting memory honestly

- **Linux**'s "free" memory misled people for years: cache counted as
  "used", so systems looked full. `MemAvailable` was added in 2014 because
  every tool guessed differently.
- **Held up:** one number the kernel computes for "available now", with
  the same meaning in every tool.
- **Kovalen:** STATS_MEMORY reports available, the largest free run
  (cached 250 ms, MM-8) and promised pages. **Keep**, and keep it one
  documented definition used by Task Manager, System Monitor and agents
  (docs/AI.md 3.1: honest machine-readable state).

### 1.13 Summary of verdicts

| # | Decision | Verdict | Where |
|---|---|---|---|
| 1.1 | Strict commit, no fork | keep | (done) |
| 1.2 | Priority bands, early warning, end in band order | adopt | K835, K834 |
| 1.3 | Global aging by accessed bits | adopt | K833 |
| 1.3 | Standby list (freed pages stay valid until needed) | consider | new |
| 1.4 | One home for file data | adopt (confirm first) | new |
| 1.5 | Compressed memory | consider, later | new |
| 1.6 | Fault locking narrower than the process, no I/O under it | adopt early | K831 |
| 1.7 | One memory object behind a handle with rights | consider (design step) | new |
| 1.8 | Transparent huge pages | avoid | - |
| 1.9 | Kernel heap classes to 8 KiB | adopt | K838 |
| 1.9 | Owner tags; special-pool verifier mode | consider | new |
| 1.10 | PIE for every program by default | adopt | K836 |
| 1.11 | Group soft limit and pressure signal | adopt | K835 |
| 1.12 | One definition of "available" | keep | (done) |

### 1.14 Where Kovalen can go further than any of them

Each system above was held back by what it already had: Linux by `fork`
and overcommit, NT by thirty years of programs, XNU by Mach's shadow
objects. Starting from scratch, Kovalen can put together decisions that
none of them has in one place:

- **Promises that hold, and pressure that is told early.** NT's strict
  commit (no surprise kills) together with XNU's warnings and priority
  bands (who goes first, decided early). Today nobody has both: NT has
  no jetsam, XNU overcommits.
- **Memory that knows whose it is.** Every page charged to a program, its
  group and its agent identity (docs/AGENTS.md), with priority bands that
  put an agent's background work below the person's open document. The
  person can see, limit and stop an agent's memory like its files.
- **Honest, machine-readable memory state.** One definition of
  "available", the pressure level, who holds what and why something was
  ended, in a stable record agents and Task Manager read the same way.
  Linux got there late (MemAvailable, PSI) and in pieces.
- **Memory objects with rights from the start** (the Zircon idea) instead
  of adding sharing, file maps and DMA as three mechanisms and joining
  them later.
- **The narrow locks before the code grows** (1.6), instead of a
  twenty-year retrofit.

These are directions for the owner to choose, not yet designs.

### Sources (public)

- Linux: kernel documentation (admin-guide/mm, "Overcommit accounting",
  PSI, cgroup-v2, multigen_lru, transhuge), LWN.net articles on MGLRU,
  per-VMA locks, speculative page faults, folios and the SLOB removal.
- FreeBSD: McKusick, Neville-Neil, Watson, *The Design and Implementation
  of the FreeBSD Operating System*, 2nd ed., chapter 6; the laundry queue
  commit notes (FreeBSD 12).
- XNU: Apple's xnu source (osfmk/vm, bsd/kern/kern_memorystatus.c) and
  Apple's developer documentation on memory warnings; Levin, *\*OS
  Internals*.
- Windows NT: Yosifovich, Ionescu, Russinovich, Solomon, *Windows
  Internals*, 7th ed., Part 1, chapter 5 (memory management); Microsoft
  documentation for CreateMemoryResourceNotification, large pages and
  Driver Verifier.
- Zircon: Fuchsia documentation (kernel objects: VMO, handles and rights).
- Solaris: Bonwick, "The Slab Allocator" (USENIX 1994); Bonwick and
  Adams, "Magazines and Vmem" (USENIX 2001).
- Baumann, Appavoo, Krieger, Roscoe, "A fork() in the road" (HotOS 2019).
- These summaries are from those sources as known to the author; before
  a verdict becomes a design, its sources are read again.

---

## Chapters to come: the big mistakes to avoid

The owner's example is Windows' "DLL hell". Each of these gets a chapter
when its part of Kovalen is audited; listed here so they are checked.

| Mistake (system) | What went wrong | Kovalen's position now |
|---|---|---|
| DLL hell (Windows 9x/2000) | shared libraries in one global folder, replaced by any installer; one app's install broke another. WinSxS (side by side) fixed it at the cost of a huge store | apps are `.kapp` packages, the SDK static or versioned; to check in the apps/SDK chapter |
| One global registry (Windows) | every program's settings in one shared database: corruption, bloat, no ownership | settings per domain and per app (K481); check ownership and recovery |
| glibc symbol versioning, unstable ABIs (Linux) | binaries break across distributions; Linux keeps only the kernel ABI stable | kernel ABI frozen (abi-v1), kui API 1.0; check the libc story |
| X11's trust model (Unix desktops) | any client could read every key and screen; fixed only by replacing X (Wayland) | the compositor owns input and screens; check in the desktop chapter |
| Root and setuid (Unix) | all-or-nothing power, setuid binaries a constant source of exploits | PROCESS_SPAWN_AS, narrow root calls; check against capabilities |
| Signals (Unix) | asynchronous, few, hard to use safely | to check in the proc chapter |
| `ioctl` as a catch-all (Unix) | unstructured, unchecked interfaces to drivers | to check in the drivers chapter |
| Opt-in security (NT ASLR/DEP, many) | protections nobody turned on | W^X default; PIE planned by default (K836) |
| Ambient authority (Unix, NT) | a program can reach every file its user can | to check against Capsicum, pledge/unveil and Zircon handles |
