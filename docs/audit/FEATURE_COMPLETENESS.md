# Feature completeness against mature implementations

Each component is judged against what a mature implementation of its kind
provides (Linux, the BSDs, XNU, Windows NT for the kernel; the established
apps of each kind for user space), not only against Kovalen's own plans.
For each: its purpose, the capabilities a mature one has, what Kovalen has,
the gaps marked ESSENTIAL or OPTIONAL with their reason and dependencies,
and the maturity class: COMPLETE, FUNCTIONAL BUT INCOMPLETE, PARTIALLY
IMPLEMENTED, FRAGILE, EXPERIMENTAL or PLACEHOLDER. Gaps proposed for work
become K-rows in PLAN.md; the owner chooses what is built.

## 1. src/mm: memory management (28 December 2026)

Purpose: give the kernel and programs memory safely and quickly, keep
files cached, and stay correct when RAM runs out. Judged against Linux,
FreeBSD, XNU and NT. Source: the maturity review (independent of PLAN.md),
checked by the lead.

| Capability of a mature mm | Kovalen | Gap | E/O |
| --- | --- | --- | --- |
| Physical allocator with watermarks, zones, contiguity | bitmap + per-CPU stashes, double-free detection | no watermarks (reserve checked by callers, expensive: MM-5); no DMA32 zone (MM-9); no buddy or free-run index | watermarks E; zone E-low; buddy O |
| Page tables, W^X, NX, PAT, guard pages | complete; W^X refused in both halves | no PCID; per-page range walks (MM-7) | PCID O |
| Demand paging | yes | faults serialised per process, the lock held over disk reads; no fault-around or read-ahead on file faults; no shared zero page | E (fault locking, read-ahead) |
| Copy-on-write | private file mappings | no anonymous CoW (no fork, owner's decision K240) | by design |
| Shared memory | shm objects, coherent shared file maps | allocated and zeroed in full at creation; no resize or seals | lazy shm E-medium; seals O |
| File page cache | per-file hash and LRU, idle caches, wipe on evict | 16 MiB per file and 1/4 of RAM in all; no global aging (accessed bit unread); likely double-cached with the block cache | E |
| Reclaim | direct reclaim of clean cache and pools | no background reclaimer, no aging, no anonymous reclaim | background reclaim E |
| Swap / compressed memory | none | strict commit keeps it correct without | O (compressed memory the useful variant) |
| Huge pages | kernel direct map only | no user or transparent huge pages | O |
| Overcommit policy | strict commit, on-touch and reserve variants | snapshot check by design | complete |
| Out-of-memory handling | kills the biggest same-account program | no priorities (compositor = app); no reaper; process 1 panics (MM-4); page tables not counted (MM-3) | priorities E |
| Per-process limits and accounting | commit cap, region cap, resource groups | no fault counters, no PSS/USS; page tables uncharged (MM-3) | E (observability) |
| ASLR | stack and map base | no PIE (fixed program image), no KASLR | PIE E (security) |
| Memory-pressure signal to programs | none | apps cannot drop caches before the kill | E for a desktop |
| Kernel heap | 7 power-of-two classes, per-CPU, sealed headers | nothing between 1 KiB and a page-plus-guard block; poison checks always on | classes to 8 KiB E (speed) |
| DMA | coherent buffers, IOMMU, audited records | no streaming scatter-gather (NVMe bounces); one global record list | E (I/O speed) |
| Debugging | poison, seals, leak tracking, memtest | no KASAN-like shadow, no race detector | O |
| JIT support | none (no executable user mappings) | browsers and JIT runtimes need a policy-gated dual mapping | O, later |

Maturity classes:
- Physical allocator: FUNCTIONAL BUT INCOMPLETE (correct and hardened; no
  watermarks or zones; statistics misused on the hot path).
- Page tables: COMPLETE for correctness; slow range operations.
- Kernel area (`vmm_alloc`): FUNCTIONAL BUT INCOMPLETE (1 GiB fixed, linear
  search).
- Kernel heap: FUNCTIONAL BUT INCOMPLETE (no mid-size classes).
- Demand paging and faults: FUNCTIONAL BUT INCOMPLETE (serialised, no
  read-ahead), FRAGILE under memory pressure until MM-1 is fixed.
- Shared file mappings: FRAGILE until MM-2 is fixed.
- Page cache: FRAGILE for performance (cliffs at 16 MiB per file).
- Reclaim: PARTIALLY IMPLEMENTED.
- Commit accounting: COMPLETE by design, but page tables escape it (MM-3).
- Out-of-memory handling: FUNCTIONAL BUT INCOMPLETE.
- ASLR: PARTIALLY IMPLEMENTED.
- W^X: COMPLETE.
- DMA: FUNCTIONAL BUT INCOMPLETE.
- Leak checking, memtest: COMPLETE.

More complex than needed: the deferred-free machinery for the kernel area
exists mostly because every heap block over 1 KiB goes through
`vmm_alloc`; slab classes to 8 KiB would remove most of that traffic. Two
caches (block and page) each with its own reclaim, budget and wiping.
