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


## src/mm, measured (28 December 2026)

`tools/bench_ab.sh`, 5 boots of each image alternated, QEMU (4 CPUs, KVM
off); `tools/bench_compare.py`. "Before": d790b6d's sources with the new
`mm.fault` suite added (the label says aa32cb3+: the HEAD at build time).
"After": 3845f8f. 7 better, 0 worse, 35 the same within the noise.

| Result | Before | After | Change | Verdict |
|---|---|---|---|---|
| mm.fault/unmap_1gib_one_page (MM-7) | 18.05 ms | 115.4 us | -99.4 % | better |
| mm.fault/largest_free_run (MM-8) | 157.6 us | 30.8 us | -80.4 % | better |
| mm.pmm/run_256_search_fragmented p50 (MM-8) | 78.2 us | 28.9 us | -63.1 % | better |
| mm.pmm/run_256_search_fragmented p99 (MM-8) | 229.4 us | 111.1 us | -51.6 % | better |
| mm.pmm/alloc_free_run_64_fragmented (MM-8) | 77.9 us | 32.5 us | -58.3 % | better |
| mm.pmm/alloc_free_run_64 | 6.0 us | 3.4 us | -44.3 % | better |
| mm.pmm/alloc_free_run_8 | 2.9 us | 1.3 us | -55.1 % | better |
| mm.fault/anon_write_fault (MM-5) | 6.2 us | 5.3 us | -14.2 % | same (noise) |

MM-5 is not proven by these numbers: the saving (one lock per CPU stash
per fault) grows with the CPU count; QEMU's 4 CPUs leave it inside the
noise. To be measured on the Legion. The run searches got faster even
unfragmented because a mixed word is no longer walked bit by bit. Raw
results: build/bench/mm-before, build/bench/mm-after (not in git).

### mm debt speed items (28 December 2026, QEMU, tools/bench_ab.sh)

| Benchmark | Before | After | Change |
|---|---|---|---|
| mm.fault/shm_8mib_touch_one (K837, 3 boots) | 6.04 ms | 42.8 us | -99.3 % |
| mm.kheap/kmalloc_free_2k (K838, 5 boots) | 5842 ns | 2518 ns | -56.9 % |
| mm.kheap/kmalloc_free_4k (K838, 5 boots) | 10.2 us | 4.51 us | -55.8 % |
| mm.kheap/kmalloc_free_8k (K838, 5 boots) | 15.0 us | 8.08 us | -46.1 % |
| mm.fault/anon_fault_4_threads (K831, 5 boots) | 54.5k faults/s | 96.3k faults/s | +76.5 % |
| mm.fault/file_walk_cached (K832, 5 boots) | 273.8 us | 179.9 us | -34.3 % |

Every other heap row the same within the noise. Not measured on the Legion.

K831 (faults read the memory lock side by side): 2 threads +50 % and 1
thread +12 %, both inside the noise; every other mm.fault row the same.
Four threads of one program still fault slower in total than one alone
in QEMU (96k against 213k a second): the lock is no longer the limit,
and what remains (the address space's page-table spinlock, the frame
allocator, TCG itself) needs a real machine to judge. Not measured on
the Legion.

K832 (read-ahead and fault-around): a 64-page cached file is walked in
180 us instead of 274 us, with 4 faults instead of 64 (better, outside
the noise). The cold walk is on /tmp, a RAM file system, where read-ahead
is off by design (a window there only adds a second copy; the first
version, with windows on RAM files too, made the walk 1.2 -> 1.5 ms, which
is why they were turned off). The cold row stays "the same within the
noise" over four runs of 5 boots, but its median came out 14-31 % higher
each time; the fault-around block lookups (15 hash lookups per fault, all
misses on a RAM file) are the only new work on that path. To be judged
on the Legion with a file on the NVMe, where read-ahead saves 59 of 64
disk requests (test faults_read_a_mapped_file_ahead_in_growing_windows).
Not measured on the Legion.

K833 and K834 (aging across files; the memory keeper), 5 boots each side
against 8a9afca: all 10 mm.fault rows the same within the noise (the
cached walk 271 -> 215 us, the cold walk 2.24 -> 2.22 ms, the anonymous
faults -13 % to +12 %). As predicted before the run: one atomic store per
page hit and one global spinlock per page added or dropped cost nothing
measurable next to a fault. The noise was wider than in earlier runs (a
kernel build ran on the host beside part of it), so a small cost would
not have shown; the change is about which pages go, which the tests
check. Not measured on the Legion.

## 7. src/proc (29 December 2026)

Estimates from reading the code (review 4 and the concurrency review);
nothing measured in this round. `proc_bench.c` has proc.syscall and
proc.spawn only; the benchmarks K978 lists come first (port round trip,
thread create/join, spawn under load, group kill, process_list latency and
the longest irq-off hold of process_lock, pipe throughput, handle churn).

| ID | Cost | When paid | Fix |
| --- | --- | --- | --- |
| P7-1 | one global irq-off `process_lock` | every get/put, thread start/exit, priority read, wait; stats walks over all processes and threads | per-process locks, atomic refcounts (K978) |
| P7-2 | process_find walks the list | every kill/stat by pid | pid index (K978) |
| P7-3 | kill(0/-1), signal_send_tree: O(N^2), ~770 lock trips at N=256 | Ctrl+C on a job, logout | one pass collecting references (K978) |
| P7-4 | wake-everyone on join, child exit and every pipe read/write | thread pools, builds, pipelines | per-thread join waits, zombie sublist, threshold wakeups (K978) |
| P7-5 | ports: user-stack-kmalloc-user copies, no hand-off | the desktop's WM traffic, services' requests | port_call with direct hand-off, small-message slab (K978) |
| P7-6 | handle_count scans 128 slots per process under process_lock | every PROCESS_LIST | a live count (K977) |

The audit's own changes: K962 adds one preempt_disable/enable pair per
copied row of a present (cheap next to a row's copy) and a fault-in round
only for pages not in RAM; K971 one short-table lookup under its own lock
per message sent and freed by a person's program (64 entries at most);
K965/K973 change nothing on hot paths.

## 8. src/security, src/session (30 December 2026)

Estimates from reading the code (the maturity and concurrency reviews);
nothing measured in this round, and no benchmark exists for these paths
yet (K999 lists the ones to add first: agent_file_check per open, login
time to desktop, app start's verdict, a store write on a slow stick).

| ID | Cost | When paid | Fix |
| --- | --- | --- | --- |
| P8-1 | agent_file_check and net_granted take the global irq-off agents_lock twice and write shared counters | every open and connect of an agent's program | per-agent read-mostly tables, per-CPU counters (K999) |
| P8-2 | work_lock across the first login's 600k-round PBKDF2 and the mount, then accountk's own KDF | each login and unlock | narrower lock, one KDF (K999) |
| P8-3 | each app start re-hashes every file of the app under apps_mutex; verdicts lost at logout | app starts | signed persisted verdicts, tree stamps (K999) |
| P8-4 | the store: one request at a time, whole-file rewrite and fsync per change | settings and grants on slow sticks | an append log, batching (K999) |
| P8-5 | the secure screen thread wakes 5 times a second | always (battery) | wait on the screen's end (K999) |

The audit's own changes: K991 one more mutex per pause; K990 one count read
and, only when a revocation happened during a start, a grant check per
standard handle; K992 one rename per deleted home; K981 one counter under
expiry_lock per kick. None is on a hot path.
## 9. src/block, src/fs (30 December 2026)

Read, not measured in this round (review 4; the harness is in
docs/BENCHMARKS.md, suites src/fs/fs_bench.c and src/block/block_bench.c).

| # | Cost | Where it bites | Direction (debt) |
|---|---|---|---|
| P9-1 | each path costs O(depth^2) driver lookups (realpath, check_traverse, check_open, the driver's walk); no dentry cache, ext4 nodes die at refs 0 | every open/stat; builds, file servers | dentry and negative cache, one checked walk (K1017) |
| P9-2 | one fs->lock per volume, held across ext4 commits and FAT's settling syncs | one program's fsync loop stalls every other on the same volume | read/write locks, commit I/O outside the lock (K1017) |
| P9-3 | a listing is one system call, two locks and a mount scan per entry | Files, `ls -l` of large folders | a batched dir_read (K1017) |
| P9-4 | synchronous block I/O, one command per thread, 64 KiB read-ahead with one hint per disk | NVMe throughput, two readers | queues and per-file read-ahead (K1018) |
| P9-5 | an ext4 commit flushes the disk twice; fsync commits the whole volume | saves during a big copy | FUA commit block, range syncs (K1018) |
| P9-6 | write-back under pressure 4 KiB at a time in the writer; no dirty limits | large copies | background write-back, throttling (K1018) |
| P9-7 | 64 MiB block cache; file data cached twice (page cache and block cache) | RAM use, cold reads | sized from pressure, data straight into the page cache (K1018) |

The audit's own changes on hot paths: K1004 makes each first open for
writing one kmalloc (outside the spinlock) and a hash lookup instead of a
256-entry scan (cheaper when many files are open); K1002 adds a binary
search over the merged system zone per ext4 allocation and free (a few
dozen ranges); K1012 one 64-entry account lookup per ramfs page and inode
taken or given back (only on /tmp and /dev/shm); K1014 one stat of the
parent when an open that may create finds the file there and owned by
another account; K1008 one write barrier per FAT/exFAT truncate that
frees clusters, folder made and exFAT delete (a disk flush: the cost of
the order, as remove_entry already paid). None measured.

## 10-12. Drivers, network and input: idle and power (30 December 2026)

From the eight reviews of audits 10-12, checked against the code; the
Legion's own numbers come from the owner's reports (K1045: xHCI 100-148
wake-ups a second, the desktop 96-145, TLB shootdowns 134 a second on
battery; 11.4 W idle at 50 % brightness, K381). None of the costs below
is measured yet; each has the baseline to take before a change.

| Id | Cost (file) | Effect | Baseline, then fix |
|---|---|---|---|
| P10-1 | xHCI scans every port 4 times a second even with working interrupts; 10 ms while a key is held, 2 ms without interrupts (xhci.c ~3280-3313); each transfer spins up to 20 000 times before it sleeps (xhci.c ~1118) | idle wake-ups (K1045) | wake-ups/s and package C-state residency idle; drive the scan from port-change events |
| P10-2 | each plugged USB disk wakes a thread 5 times a second to notice an unplug (msc.c ~1325) | idle wake-ups | same; use the port-change event |
| P10-3 | the audio thread wakes 10 times a second idle and sends jack verbs twice a second (audio.c ~128, 1442); every 5 ms while playing; codec and controller never in D3 | idle and playback power | power with the codec in D3; HDA unsolicited jack events |
| P10-4 | the watchdog's NVMe health read every 60 s wakes the SSD out of APST | SSD power | APST residency; read health from the driver's snapshot (K1049) |
| P10-5 | no ASPM/L1 substates, no runtime D3 for driverless devices (both need ECAM), no USB LPM, no AHCI ALPM, no suspend | platform power | package C-state on battery; ECAM first (K1073) |
| P10-6 | the HPET NMI at 1 Hz, the tickless cap of 1 s per CPU (timer.c ~847), the IOMMU safety poll 1 Hz (10 Hz without its interrupt), the RTC realign each minute | idle wake-ups (small) | wake-ups/s per source |
| P10-7 | Wi-Fi thread: 20 wake-ups a second with the radio off, 10 connected and idle, 200 polled | idle power | wake-ups/s; event-driven waits |
| P10-8 | a copy per frame both ways and no interrupt moderation on e1000/RTL8168 | CPU per packet | interrupts per frame and throughput on the Legion's RTL8168 |
| P10-9 | the console lock with interrupts off across polled serial and whole-window copies (K1067); the network lock across large copies, a linear lookup and an HMAC per SYN (K1068); a global CAS per clock read (timer.c ~517); a global lock per MSI (irq_vector.c ~215) | latency, SMP scaling | hold times on 1 and 4 CPUs (K1067/K1068 measure first) |
| P10-10 | MMIO registers mapped and unmapped per AML access, even in the SCI handler (hypothesis) | TLB shootdowns (K1045's 134/s?) | AML mapping cache counters and shootdowns per second |
