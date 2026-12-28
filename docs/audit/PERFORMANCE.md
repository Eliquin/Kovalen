# Performance: what the audit measured and changed

Costs found by the audit (see MASTER_AUDIT.md), by folder. Each entry says
whether its numbers are measured (with the tool and the machine: QEMU or the
Legion) or estimated, and gives the before and after of any change.
Benchmarks: docs/BENCHMARKS.md (`make bench`, `tools/bench_ab.sh`,
`tools/bench_compare.py`).

## 1. src/mm (28 December 2026)

All estimates from reading the code unless marked; nothing measured yet in
this round. `mm_bench` covers the allocators and kernel blocks but not
user faults, file faults, copy-on-write, munmap or mprotect of large
ranges, process exit with a big footprint, cache hits and misses, reclaim,
or shootdowns beyond 4 threads. Those benchmarks come first, before any
speed change (MM-P0).

| ID | Cost | When paid | Fix |
| --- | --- | --- | --- |
| MM-5 | all stash locks + `pmm_lock`, interrupts off, per user page | every fault, CoW, cache fill, commit | lock-free free count, reserve inside the allocator |
| MM-P2 | faults serialised per process; the lock held across disk reads | multi-threaded programs (FFmpeg, .NET, Rust pools) | shared/exclusive lock or per-region locks; fill without locks |
| MM-P3 | one 4 KiB synchronous read per file fault, no fault-around | program start, file mmap (~0.2 s per 10 MB of text, estimate) | map cached neighbours; sequential read-ahead window |
| MM-P4 | 16 MiB per file, 1/4 of RAM in all | big files (video, SQLite, models) thrash | drop the per-file cap; global aging by watermarks |
| MM-P5 | one shootdown per 64 pages, full flush with PGE toggle; flushes on permission upgrades | munmap, free(), mprotect | one shootdown per range; none on upgrades; CR3 reload for user-only |
| MM-P6 | one global shootdown slot | every shootdown in the system | per-CPU request queues |
| MM-7 | per-page four-level walks | munmap/mprotect of big sparse ranges | skip absent upper levels |
| MM-P8 | every heap block over 1 KiB goes through `vmm_alloc` and a deferred purge | IP packets, read misses (128 KiB buffer), cache creation | slab classes to 8 KiB |
| MM-P9 | pages zeroed, then filled, then wiped on evict | every cache page | no zeroing for full fills; read straight into frames; wipe by policy |
| MM-P10 | reclaim in hash-bucket order; accessed bit unused; linear scans | memory pressure | global active/inactive lists |
| MM-P11 | global atomics bounce per fault | every fault | per-CPU counters |
| MM-8 | bit-by-bit bitmap scans with interrupts off | multi-page allocations, stats | word-wise run search |
| MM-P13 | kernel-area bit search | large heap blocks, stacks, after long uptime | ctz on partial words or a free-extent tree |
| MM-P14 | DMA records in one global list | today cold | per-device hash before streaming DMA |
| MM-P15 | full poison write and check on every heap free/alloc | every kmalloc/kfree | boot-time debug level; keep the cheap checks |
| MM-P16 | no PCID: CR3 load flushes user TLB | every process switch | PCID (optional) |
| MM-P17 | shared memory allocated and zeroed at creation | `MEMORY_SHARED` | fill on fault |
| MM-20 | reclaim evicts under the global registry with one shootdown per page | memory pressure | batch per region |

Idle power: src/mm runs no timers or scanners (good); the flip side is
that all reclaim and zeroing cost lands in faults.
