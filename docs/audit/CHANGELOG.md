# Changes made by the audit

Every fix, change and test the audit makes, newest last, with its commit,
the tests that prove it, and where it was verified (QEMU or the Legion).

## src/mm, round 1 (wip/audit-mm, 28 December 2026)

Each fix was run with its test (QEMU), then taken out again to see the
test fail ("mutation check"). Not on the Legion yet.

| Finding | Change | Test | Fails without the fix |
|---|---|---|---|
| MM-1 | `make_room` / `take_frame` never evict the page the caller holds (`keep`) | making_room_never_evicts_the_page_being_copied | yes |
| MM-2 | `page_cache_split_region` / `page_cache_merge_regions`: the region's new size and the new piece reach the cache under one hold of its lock | cutting_a_shared_file_mapping_is_one_step_for_the_page_cache | yes (kernel panic `cp->mapcount == 0`) |
| MM-3 | user page tables charged to the program (`table_pages`), its group and the machine's promise; counted in the out-of-memory score; one reclaim and retry in the fault path | page_tables_are_charged_to_the_program_and_its_group | yes |
| MM-4 | process 1 out of memory in ring 3 waits (ends another program, sleeps, retries) instead of ending | process_one_out_of_ram_waits_for_memory_and_is_never_ended | yes |
| MM-5 | `pmm_free_pages_now()` (lock-free) and `pmm_total_pages()` replace `pmm_get_stats` on the fault and allocation paths | mm.fault/anon_write_fault: -14 %, within the noise on QEMU | - |
| MM-7 | range walks (unmap, protect, dirty harvest) skip missing upper tables | range_walks_skip_missing_tables_and_miss_no_page; unmap of 1 GiB with one page 18 ms -> 115 us | yes (no skip; a skip one level too far) |
| MM-8 | word-wise run searches; free words skipped in kva_reserve; STATS_MEMORY keeps the largest run 250 ms | free_runs_are_found_word_by_word_exactly_as_bit_by_bit; largest run -80 %, fragmented search -63 % | yes (middle runs ignored; wrong first fit) |
| MM-6 | a file that grows zeroes its old last page past the old end (`zero_past_old_end`) | a_growing_file_never_takes_bytes_stored_past_its_end | yes |
| MM-11 | `vmm_alloc` takes `VMM_WRITE` only; `vmm_map_physical` refuses the kernel image | vmm_refuses_writable_executable_and_unknown_flags | yes |
| MM-13 | `pmm_layout_covers` starts from a binary search | pmm_layout_covers_finds_the_region_at_every_edge_of_a_long_table | no (guards answers; speed fix) |
| MM-14 | `pmm_free_deferred` has the fence and stash-mark re-check | none (race not reproducible in a KTEST) | - |
| MM-17 | only the two user-copy instructions may page in from kernel mode | only_the_user_copy_instructions_may_page_in_from_the_kernel | yes |
| MM-18 | a boot warning for missing NX, SMEP, SMAP | seen in the QEMU log (no SMEP/SMAP there) | - |

Debt rows: K824-K830 (MM-9, 10, 12, 15, 16, 19, 20); K831-K840 (completeness
and performance gaps found by the review).

Also: the reserve and on-touch tests count the program's page tables now
(MM-3 charges them); the MM-8 test was made stronger after it missed a
mutation (it compared over all of RAM). Tests run: every src/mm and
src/proc test before MM-7/MM-8 (513/517: the four on-touch tests then
fixed, 16/16 twice); after MM-7/MM-8 every src/mm test (79/79) and the
memory statistics, Task Manager, reserve and on-touch tests (16/16). The
full `make test` has not run yet.

### Review of the fixes (MMR-1..6)

| Item | Change | Test | Fails without the fix |
|---|---|---|---|
| MMR-1 | table refusals by the process's or group's limit are -EDQUOT | page_tables_are_charged_to_the_program_and_its_group | yes (-12 instead of -122) |
| MMR-2 | process 1 at its own limit ends nobody | process_one_at_its_own_limit_waits_and_ends_nobody | yes (the bystander was ended) |
| MMR-3 | tables marked backed | the table test's unbacked check | yes |
| MMR-4 | make_room writes back pages dirty only in a mapping | making_room_writes_back_pages_dirty_only_in_a_mapping | yes (-ENOMEM) |
| MMR-5 | pmm_total_pages atomic | none (no visible effect) | - |
| MMR-6 | vmm.h account contract | doc only | - |

When MMR-1, 2, 3 and 4 were broken together, the table test failed only on
MMR-3's check, not on MMR-1's. MMR-1 broken alone was caught. Why the
combined run returned -EDQUOT was not found out.
The run of every src/mm and src/proc test on 51ebfcc (before these):
518/519, the one failure the known K823 (a fuzz run hanging at start).
Every src/mm and src/proc test on 11ed9be (after the review fixes):
520/521. The one failure was K823 again (fuzz seed 1 hung at its start,
exit code -2). Alone 4/4 on 1 CPU afterwards. Seen in both folder runs
today: K823 stays open and comes before any merge.

### mm debt, batch 1 (K824-K829)

| Item | Change | Test | Fails without the fix |
|---|---|---|---|
| K824 | 32-bit DMA searched below 4 GiB, one page too | pages_below_a_limit_are_found_there_one_page_too | yes (after the test put a high page into the stash) |
| K825 | a cache whose size can't be read: off the registry, broken | a_cache_whose_size_cannot_be_read_is_never_an_empty_file | yes (read 0 bytes, not -EIO) |
| K826 | private copies, the bounce buffer, freed DMA buffers wiped | a_freed_dma_buffer_..., a_private_copy_of_a_file_page_... | yes (both) |
| K827 | stash check reads the marks only | the_consistency_check_leaves_stashed_pages_free_... | yes |
| K828 | direct map: edge pages only if wholly RAM | the_direct_map_takes_an_edge_page_only_if_all_of_it_is_ram | yes |
| K829 | space teardown repeats until no CPU has it | none (needs a CPU move at one point; tests run on 1 CPU) | - |

Every src/mm test after K824-K829: 82/82 (before K826).

### mm debt, batch 2 (speed: K830, K837, K838)

| Item | Change | Test | Fails without the fix | Measured |
|---|---|---|---|---|
| K837 | shared memory promised at creation, pages on first touch | shared_memory_takes_its_pages_on_first_touch | yes | 8 MiB made, 1 page touched: 6.04 ms -> 43 us (3 boots a side) |
| K830 | reclaim: one TLB flush per 64 mapped pages, frames freed after it | reclaim_flushes_mapped_pages_in_batches | yes | flush requests counted by the test; in part: the flush stays under the cache's lock (registry_lock too) |
| K838 | heap classes 2048/4096/8192 in 32 KiB medium slabs, headers outside the slots | kheap_medium_blocks_never_read_..., aligned_page_runs_... | yes (forged header read as damage) | 2 KiB -57 %, 4 KiB -56 %, 8 KiB -46 %, rest the same (5 boots a side) |

The first K838 folder run panicked in mm_stress (the medium table's pages were added to `registry_pages`, which also sizes the registry's own free); fixed in ca30f5a. Then src/mm, src/lib, src/proc: 622/622. src/mm + src/fs after K830: 300/300.

### mm debt, batch 3 (K831, option A)

| Item | Change | Test | Fails without the fix | Measured |
|---|---|---|---|---|
| K831 | `memory_lock` a reader-writer lock (sync/rwsem.c); faults read it side by side; file pages read with it let go | four rwsem tests, faults_of_one_program_run_side_by_side, a_fault_lets_go_of_the_memory_lock_while_it_reads_the_file | yes (fault taking it to write: 1422; read under the lock: 1493) | 4 threads of one program: 54.5k -> 96.3k faults/s (5 boots a side) |

src/mm, src/proc, src/sync, src/session, src/lib on 4 CPUs: 720/720;
src/mm, src/proc, src/sync on 1 CPU: 556/556.


### Fresh review of the mm debt fixes (K824-K831, K837, K838)

An agent that had not seen the plan reviewed `31461ab^..fac3085` (src only). Each claim checked against the code:

| # | Claim | Verdict | Action |
|---|---|---|---|
| 1 | a 1-8 KiB kmalloc fails when no 32 KiB aligned run is free (no fallback) | true | falls back to a large block; test kheap_medium_sizes_fall_back_when_no_span_can_be_had (mutation caught) |
| 2 | 1-8 KiB blocks lost their guard page | true, a hardening trade-off | K841 |
| 3 | a half-read page and two private-copy failure paths freed unwiped | true | wiped; test a_failed_page_read_is_wiped_and_not_read_again (mutation caught; the copy paths can't be failed from a test) |
| 4 | futex keys, file mapping lists, range checks take the memory lock to write | true | read; covered by faults_of_one_program_run_side_by_side (mutation caught) |
| 5 | a failing page is read three times per fault | true | the unlocked read's error is the answer; same test (mutation caught) |
| 6 | batched reclaim leaves empty page tables charged | true, bounded | K843 |
| - | the aligned page scan starts at word 0 with interrupts off | true, minor | K842 |

The review found the rwsem, the parallel fault paths, the lazy shared memory, the batched TLB flush and K827-K829 correct.

### mm design item K832 (read-ahead and fault-around)

- A fault that finds its page missing reads a window, in one request:
  4 pages, doubling to 32 (128 KiB) while the faults come in order. Only
  for files on a device; a RAM file system's pages are copied one by one.
- After mapping its page, a fault maps the cached pages of its 16-page
  block (one page table).
- Tests: faults_read_a_mapped_file_ahead_in_growing_windows (a file on the
  test disk: 5 requests, not 64), a_fault_maps_the_cached_pages_around_it,
  a_ram_file_is_not_read_ahead; each mutation-checked (the window off;
  fault-around off; windows on RAM files).
- Folder runs: 4 CPUs (mm, proc, sync, fs, lib) 868/868; 1 CPU (mm, proc,
  sync) 559/560, the one failure the desktop's frame test (K844), which
  passed 4/4 when rerun.
- Benchmark: PERFORMANCE.md (cached walk -34 %).

### mm design items K833 and K834 (aging across files; the memory keeper)

- K833: every cached page is on one of two global lists (inactive and
  active) under one spinlock. A use (a fault that maps the page, or a
  read that doesn't just go on where the last stopped) counts; a page
  used twice moves to the active list when reclaim meets it. Reclaim
  walks the lists across all files and only TRIES each cache's lock.
- K834: the "memory keeper" kernel thread gives back clean unmapped
  cache when free RAM falls below a low mark (reserve + max(RAM/256,
  1 MiB)), up to a high mark (low + the same). The marks and the pages
  given back early (by the thread) and late (inside an allocation) are
  in struct memory_stats and in `mem`.
- Tests: reclaim_keeps_pages_used_twice_over_newer_pages_used_once,
  the_memory_keeper_gives_back_cache_below_the_low_mark, each mutation-
  checked (no second chance; a keeper that gives nothing back).
- Fresh review (one agent, code only), checked against the code:

| # | Finding | Verdict | Done |
|---|---|---|---|
| 1 | a small file read whole again counts as used once (only the page number was compared) | true | a read is a new use unless it goes on where the last stopped; test a_small_file_read_whole_twice_outlives_a_newer_one_read_once (mutation caught) |
| 2 | the keeper is woken for every page taken while nothing is left to give | true | no wake within 1 s of a futile run; test the_memory_keeper_is_not_woken_again_while_nothing_is_left (mutation caught) |
| 3 | one reclaim call can walk every cached page twice under registry_lock | true | at most 32 pages looked at per page asked for |
| 4 | a busy cache's page loses its use on a skip | true, minor | the use is put back when the cache's lock is busy |
| 5 | the K833 test could take A's pages after B's in the same call | true (depends on what else is cached) | the test reclaims one page per call |
| 6 | the keeper test assumes free RAM stays steady | true but harmless | none |

  The review found the cache lifetime (destroy against a reclaimer
  holding the trylock), the lock order, the counts, the flush order and
  the wait-queue use correct. It is noted that mapped pages' use isn't
  seen (K845).
- Folder runs before the review fixes: 4 CPUs (mm, proc, sync, fs, lib,
  block) 925/925; 1 CPU (mm, proc, sync) 563/563. Not measured on the
  Legion; no benchmark (the change is about which pages go, not speed;
  the per-hit cost is one atomic store).

## K835: memory bands, the front app, SIGMEMORY (28 December 2026)

Owner's design: four bands ended last to first (services never for a
program's memory; the front app; the other apps; background agents and
jobs), a warning to programs before anything is ended, the band shown
and changed in Task Manager. Contract: abi/process.h MEMORY BANDS.

- Kernel: `struct process` memory_band; band_locked (services, process
  1 and securityk SYSTEM; the desktop's front pid FRONT); PROCESS_MEMORY_BAND
  (op 12) with SIGNAL_SEND's rules; PROCESS_SET_FRONT (op 13, the screen's
  owner only; cleared when it lets go); the picker by band, then size;
  a service that runs out itself is ended when it holds more than the
  band's pick; SIGMEMORY (23, ignored by default) to bands 1-3 at most
  every 2 s, one sender at a time; every failing touch waits until 250 ms
  after the last notice; the memory keeper warns early.
- Desktop: tells the kernel the front program on every focus change.
- Task Manager: a Memory band column (off by default), Properties shows
  and moves the band (Apps <-> Background; Apps is person-only), refusals
  name the rule, `--json` gives `memory_band`.

Fresh review (security and concurrency), every point checked:

| # | Claim | Verdict |
|---|-------|---------|
| 1 | An agent could move the person's programs (the desktop too) into Background | true, fixed (agent_may_touch) |
| 2 | Same uid was enough: a background program could demote the desktop | true, fixed (descendant or foreground, as signals) |
| 3 | A leaking service ended every user program before itself | true, fixed |
| 4 | The notice's static array could be overwritten by a second sender | true, fixed (one sender at a time) |
| 5 | The 250 ms grace held only for the notice's sender | true, fixed (wait after any notice) |
| 6 | low_mark read plainly; unsigned wrap | true, fixed |
| 7 | Band before size: a small job is ended before a big app | true, by design; documented |
| 8 | A stale front pid after the desktop lets go | true, fixed (cleared on release) |
| 9 | A comment and the contract's field name wrong | true, fixed |
| 10 | Tests didn't prove some claims | partly fixed (agent refusal, foreground rule, leaking service); open: a handler receiving SIGMEMORY and the fault path's wait are not tested |

Tests (QEMU): memory_band_test.c (4), desktop_front_test.c,
syscalltest test_memory_bands, Task Manager's selftest; 12/12 with the
old out-of-memory and Task Manager tests. Mutations, each caught: band
order, the 2 s limit, the agent's raise, the agent touching the person's
program, the foreground rule, the leaking service, SIGMEMORY ignored by
default, the desktop naming the front app. Not on the Legion.

## K845: mapped pages aged by the CPU's accessed bits (28 December 2026)

Before: the page cache's aging (K833) could not see a program using a
mapped page, so reclaim took a running program's busy code and data as
readily as pages nobody touched.

Now: `page_cache_reclaim` reads and clears the accessed bit in every
mapping of a mapped page it meets (`vmm_test_clear_accessed`, under the
space's lock; cleared entries join the walk's TLB batch so CPUs look them
up afresh). A page used since the last look counts as two uses and is
kept. Each page is asked once per reclaim call. The memory keeper and
`page_cache_shrink` touch no page tables. `RECLAIM_HARD`, the fault
path's last step before a program is warned or ended, takes used mapped
pages too.

Test: `reclaim_keeps_mapped_pages_a_program_uses_and_takes_the_rest`
(maptest's `hot` mode reads 16 of 64 mapped pages in a loop; reclaim must
take the 48 others and never the 16; then a hard reclaim takes them and
the program reads them back). Mutation (the check switched off): a used
page went missing after 54 of 132 steps, the test failed. With the fix:
0 lost. Second mutation (the hard reclaim behaving as the normal one):
it took 0 of the 16 used pages, the test failed; with the fix it takes
16 and the program reads all 16 back (3/3 runs). Related tests (reclaim,
page cache, mapped files, read-ahead, CPU caches, out of memory, memory
bands) 66/66 with repeat 2; the K845 test 60/60 on one CPU before the
review fixes. QEMU only; not on the Legion.

Fresh review (read-only agent), verdicts:

| # | Claim | Verdict |
|---|-------|---------|
| 1 | A kept page could be demoted by the balancing and asked again in the same call, its bit just cleared, and taken | True; fixed (asked once a call) |
| 2 | That made the test a flake risk | True; fixed with 1 |
| 3 | The keeper cleared bits (and flushed TLBs on every CPU) for mapped pages it can never take | True; fixed (only the mapped pass asks) |
| 4 | No fallback: if every mapped page was used, reclaim freed nothing and a program was ended sooner | True; fixed (RECLAIM_HARD in the fault path) |
| 5 | Header comment overstated | True; rewritten |

Lock order, TLB flushing, mapcount matching and the dirty-bit race were
checked by the review and found correct.

## K851: compressed memory (28 December 2026)

Kovalen has no swap, so a full RAM could only drop file pages or end a
program. Cold private pages of programs are now compressed with LZ4
1.10.0 (BSD, vendored in src/lib/lz4 with SHA-256 hashes) into a pool
in RAM, at most a quarter of it, and brought back on the next touch.
The design and the owner's decision (half the saving counts towards
promises, a strict switch counts none) are in docs/COMPRESSED_MEMORY.md.

What changed: the pool (mm/compressed.c); parked page-table entries
(PTE_PARKED, PTE_PARK_PENDING, PTE_NO_COMPRESS) in mm/vmm.c; cold walks
per process with a 250 ms cold guard, the bands' order and one
compressor at a time (proc/process_memory.c, proc/process.c); the
memory keeper, the fault path and a refused promise compress before
anything is ended; the out-of-memory pick counts compressed pages half;
STATS_COMPRESSED and MEMORY_POLICY for user space; `mem` shows it all
and takes `strict on|off` (root). The Settings switch and a Task
Manager column are K852.

Tests (src/mm/compressed_test.c, 5 KTESTs): the pool stores and brings
back zero, text and noise pages; the vmm parks, restores, finishes,
brings back and frees entries on unmap and on destroy, and keeps a
table that holds only a compressed entry; a real program (`maptest
cold`) keeps every page intact while half its memory is compressed and
half of that is unmapped, and its count of compressed pages matches its
page tables at that moment; a damaged pool slot ends only its program;
a refused promise compresses cold pages of another program, not when
strict. Also syscalltest (the new ops, -EPERM for a plain user) and the
`mem` self-test. Wider run (memory, process, fault, syscall fuzz and
the rest): 189/189 before step 2.

Mutations, each caught by a failing check:

| Mutation | Caught by |
|----------|-----------|
| A refused promise doesn't compress | the refused-promise test |
| Strict ignored by the retry | the refused-promise test |
| A fault doesn't bring a compressed page back | the program tests |
| Unmapping doesn't account compressed pages | the program test's count |
| No cold guard (a page called cold at once) | the program test |
| A table with only parked entries counted empty | the vmm test |

Benchmark (KBENCH mm_compressed, QEMU, 3 boots): compress a text page
17-27 us, a zero page 2.5-4.3 us, decompress 4.5-8.7 us, park +
compress + bring back 24-44 us. QEMU only; not on the Legion.

Fresh review (read-only agent), verdicts:

| # | Claim | Verdict |
|---|-------|---------|
| 1 | The per-program compressed count could wrap: the entry said "compressed" before the count went up, and a fault could bring it back in between | True; fixed (counted first, undone if finish loses), and asserted never below 0 |
| 2 | "Freed" counted every stored page, not the RAM given back less the pool pages taken | True; fixed (net of pool growth) |
| 3 | Compressibility side channel and copies left in the pool | True; fixed: freed slots wiped, compressed byte counts root only, securityk and the account service never compressed |
| 4 | A damaged page: wrong message; a system call's copy didn't end the program; a log line per touch | True; fixed (the program is ended once, said once, right message) |
| 5 | The strict switch left no record | True; fixed (a log line with who) |
| 6 | Bringing back clears a page LZ4 then overwrites | True, minor; kept: user_page_alloc's reclaim on shortage is wanted there (about 1 us in 4.5-8.7) |
| 7 | Bring-back giving up after 8 rounds failed a debugger write with -EFAULT | True; fixed (-EAGAIN, retried) |
| 8 | Programs past 256 per band never compressed | Wrong: there are never more than 256 programs (PROCESS_LIST_MAX) |
| 9 | Pages written only by the kernel look cold | True but harmless (debugger writes) |
| 10 | The keeper warned programs before compression had a second look | True; fixed (a hard pass first when below the low mark) |
| 11 | Exact-match compares on pending entries are brittle | True, low risk: nothing sets bits in a not-present entry; kept |
| T | No concurrency test; tests raced the keeper | True; fixed: a program writing while compressed hundreds of times (no write lost), tests now take the compressor's lock |

Checked by the review and found sound: park, flush, compress and finish
order (no lost write through a stale TLB entry), the compressor against
unmap, exit and mprotect, the lock order, the handle encoding, the two
new system call ops.

Mutations of the review fixes, each caught: RAM given back counted
gross (the program test), the slot not wiped (the wiped-slot test),
protected services compressed (the protected test), the copy path not
ending the program (same test), the count after finish again (the
certain race test: "assertion failed: was > 0"; with random timing
alone the churn test did not hit that window in 3 runs, hence the
test-only switch that brings a page back at once).

### Outside review of src/mm (owner, 28 December 2026)

| Point | Verdict |
|---|---|
| P1 compressed_free zeroes with an unchecked length; decode doesn't check header geometry | true (reached only by memory damage or a kernel bug); K854 |
| P2 pmm_alloc_pages_below ignores the last partial bitmap word | true but harmless today (the 32-bit DMA limit is aligned); K855 |
| Keep auditing address-space teardown, TLB shootdown, deferred frees and parked pages together | agreed; K841-K843 and the next concurrency pass |
| Measure the cost of always-on heap checks | agreed; part of the next mm bench pass |
| Hardware validation | open: the Legion check |

### The full test before the merge (28 December 2026)

`make test` on 529f751: plain kernel 1743/1745. Both failures were my K835
tests assuming pid 1 (accountk) is alive; an earlier test in a full run
restarts accountk. Fixed (they now pick a live service or someone else's
program) and rerun 2/2 after the account-service test. The rest of
`make test` then ran from the IOMMU part on: IOMMU 723/724 (a USB
twin-stick reattach test, a timing flake: 3/3 on rerun), the licence
check failed (LZ4 missing from its list: fixed, passes), then host
checks, Secure Boot, boot policy 18/18, boot stages 13/13, recovery,
boot menu, GPT stick, secure screen, hardware faults, service kill,
scrollback, battery, Rust and C# checks, the quick fuzzers, early fault,
no-AML 311/311 and C# 20/20 all passed. QEMU only.

## Audit 2, round 1 fixes (wip/audit-sync, 29 December 2026)

| Item | Fix | Test | Mutation |
|---|---|---|---|
| K856 futex requeue onto itself | equal keys stay, counted once | threadtest pthreadcalls: requeue onto itself | caught (gave 1000000) |
| K857 restart as another call | deadline kept with its call; SYS_SLEEP refuses no deadline | signaltest: restart as another call | caught (-EINVAL from the second wall) |
| K854 pool metadata | header geometry checked; slot wiped by class size | damaged_pool_metadata_is_refused_and_never_written_past | both caught (the header part after the test moved to slot 0) |
| K855 unaligned low limit | last bitmap word in part | pages_below_a_limit_are_found_there_one_page_too | caught |
| K858 group escape | no group creation in a limited group | syscalltest rgroupcreate | caught |
| K859 agent raises priority | agents only lower | an_agent_only_lowers_its_programs_priority | caught |
| K860 zone order, agents | save first, report failure; agents -EACCES | the_clock_can_be_set_and_given_a_time_zone | caught (order) |

Found on the way: the K824 below-limit test failed by itself 2 runs in 5
(on Development too): it assumed a second free run below the limit. Each
allocation is now checked with the known free run back; 8/8.

### Fresh review of the round 1 fixes (29 December 2026)

| Claim | Verdict | Action |
|---|---|---|
| K856, K857 correct, tests catch | true | - |
| A: stat_bytes drifts or wraps on a damaged length (the test caused it) | true | hook keeps the count; saturating; test checks mid-way (first check hid at zero: mutation survived, then reworked, caught) |
| B: pmm comments say whole words | true | fixed |
| C/D: K858 escapable from an unlimited group | true | any group refused; mutation caught |
| E: a zone that can't be saved is refused now | true (by design) | kept, reason shown by `timezone`; noted for the owner |
| F: time_now failure saved the zone and left the RTC | true | refused before the save |
| Priority check/set race; service-started programs | plausible, not shown | open in K859 |
| Test layout and pmm refill races could fail a test spuriously | plausible | watched in the full run |
| Nested restart overwrites the outer one | true but pre-existing, low | noted |

## Audit 3, round 1 fixes (wip/audit-arch, 29 December 2026)

| Fix | Test | Mutation |
|---|---|---|
| x2APIC ICR fence | none can fail in QEMU (TCG doesn't reorder); Legion | - |
| Panic owner: NMIs halt only other CPUs | an_nmi_during_a_panic_stops_only_the_other_cpus (the rule) | caught |
| Unclaimed NMI let go and reported | an_nmi_nobody_claims_is_counted_and_let_go | caught (the kernel panicked) |
| #DF never a program's fault | none (needs a real double fault) | - |
| Syscall frame mark 0x100 | static assert | caught (the build stops) |

Related tests on 1 and 4 CPUs, twice each: 50/50 and 52/52.

### Fresh review of the audit 3 round 1 fixes (29 December 2026)

| Claim | Verdict | Action |
|---|---|---|
| x2APIC fence, #DF, syscall mark: correct | true | - |
| F2.1 a nested panic now reads the APIC before seeing the claim | true | returns first; touches nothing |
| F2.2 x2APIC id 0xFFFFFFFE collides with EARLY | true, theoretical | such ids count as no reading |
| F2.3 the comment on the HPET comparator | true (32-bit wrap) | comment fixed |
| F3.1 port 0x61 status read without its enable bits | true | idt_nmi_reason_is_error; test; mutation caught |
| F3.2 an unclaimed-NMI flood hangs silently | true | over 10000 per watchdog round is fatal (no test: it panics) |
| F3.3 check_hpet_nmi's comment moved | true | fixed |
| TSC-deadline and EOI WRMSRs also unfenced | true, no data handed over | noted (K876) |
| Tests: the owner rule only, not idt.c's call | true | stated; a panic can't run in a KTEST |

After the fixes: the related tests on 1 CPU, twice, 48/48. (Correction, 29 December 2026: the run called "4 CPUs" had TEST_SMP=1, which is one CPU - TEST_SMP is a count. Rerun on 4 CPUs with the panic tests added: 58/58.)

## K870: the speculation protections (wip/audit-arch, 29 December 2026)

Owner, 29 December 2026: SPEC_CTRL (0x48) and PRED_CMD (0x49) may be written, with their cost measured.

| What | Where | Test (mutation) |
|---|---|---|
| The decision rule from CPUID 7, ARCH_CAPABILITIES, AMD's leaf, SMT, GDS | spec.c spec_decide | speculation_protections_follow_what_the_cpu_says (VERW on MD_CLEAR with MDS_NO: caught; eIBRS without IBRS_ALL: caught) |
| Enhanced IBRS on every CPU, read back | spec.c apply_here | speculation_protections_are_on_as_decided (checks each CPU) |
| IBPB on a change of account or agent | spec.c spec_domain_step | an_ibpb_comes_only_when_the_account_or_agent_changes (IBPB on every switch: caught) |
| VERW on interrupt_return and user_enter | interrupts.asm, user_entry.asm | programs_run_with_verw_on_every_return (ud2 in its place: caught) |
| VERW on the NMI (paranoid) return to a program | interrupts.asm | an_nmi_in_a_program_returns_through_verw, 4 CPUs (ud2: caught) |
| lfence after the conditional swapgs | interrupts.asm | none possible in QEMU (no speculation to observe) |
| spec_index on the syscall table, handle tables, agent gate | syscall.c, object.c | a_table_index_is_masked_past_the_end (wrong mask: caught) |
| The report for programs | abi/hwinfo.h, cpu_sensors.c | static assert that the flags agree |

Cost (tools/bench_ab.sh, 5 alternated boots each, proc_syscall, arch_irq, sched_switch): 0 better, 0 worse, 19 the same within the noise. Under QEMU only the fence and the masks run; IBRS, IBPB and VERW need the Legion's numbers (K870).

### Fresh review of K870 (29 December 2026)

| Claim | Verdict | Action |
|---|---|---|
| F1 the paranoid (NMI) return to a program has no VERW | true | VERW added; counted; test with NMIs to busy programs; mutation caught |
| F2 VERW on MD_CLEAR with MDS_NO clears nothing for MMIO; MMIO alone needs no clear on return | true (Intel: FB_CLEAR; Linux clears for MMIO alone only on VM entry) | VERW for MDS or TAA with MD_CLEAR; SPEC_GAP_CLEAR without it; the Legion's class needs none |
| F3 "Enhanced IBRS on" overclaims: Branch History Injection; GDS, TAA unreported | true | SPEC_GAP_BHI, SPEC_GAP_GDS reported; TAA in the rule; the BHI clear sequence open (K870) |
| F4 Hyper-Threading: sibling not covered, not reported | true | SPEC_GAP_SMT (CPUID 0xB); STIBP open (K870) |
| F5 edge cases: TAA, FB_CLEAR, AMD, no allow-list, idle | TAA and AMD true, fixed; the rest true but harmless | written in spec.c |
| F6 the handle table's lookup is not masked | true | spec_index in handle_get and handle_close_if; the agent gate gets the masked number |
| F7 no spec_index test; one CPU checked; the IBPB test leaves a fake domain | true | tests added; each CPU's SPEC_CTRL read back; the real domain put back |
| F8 the flags stay writable after boot; the test hook ships | true, low | open (K870) |

After the fixes: the speculation, NMI, handle, signal and system call tests, twice, 42/42 on 1 CPU and 48/48 on 4 CPUs.

### The full test before Helium-848, and the camera race test (29 December 2026)

Full `make test` on d45713c: plain kernel 1757/1757; IOMMU 723/724 - `a_closing_camera_stream_races_the_switch_and_stop_safely` (900 closes, no ending met a closing stream). Rerun 3 times behind the IOMMU: 1/3; in no-AML 310/311 the same test. Every other part passed (host checks, Secure Boot, boot policy, boot stages, recovery, boot menu, GPT stick, secure screen, hw faults, service kill, scrollback, battery, Rust and C# checks, quick fuzzers, early fault, C# 20/20).

Bisected: Development 3-9 hits per 200 closes; 9e4d431 the same; 4419e03 (NMI code the test never runs) none. The window - a stream with no reference left, still current - is a few instructions wide (the test's streams never start, so the slow stop never widens it), and under QEMU meeting it depended on the kernel's layout. Fixed in the test: a destroy hook runs the three ending paths inside the window on every close (20 closes, 60 met at 0, every run); the racer part stays, its hits reported. Mutation (a reference taken at 0, the original bug): caught.

## K877: the compressed pool's bookkeeping out of its pages (29 December 2026)

Outside review of src/mm (owner, 29 December 2026), checked against the code:

| Claim | Verdict | Action |
|---|---|---|
| A damaged pool header ends the program at the fault, then panics the kernel in the teardown's compressed_free | true (vmm teardown frees parked handles; decode refused the same header) | descriptors in kernel memory; the test overwrites a program's whole pool page and lets the teardown run |
| The K854 test restores the header before freeing, hiding it | true | it no longer restores |
| decode dereferences the frame a handle names before knowing it is a pool page | true | handles name descriptors; no frame is read for an unknown handle |
| Separate a bad handle (kernel bug, panic) from damaged pool memory (end the program) | agreed | a bad handle still panics; damage can no longer reach the bookkeeping |
| (found while checking) the header's list links reached the next allocation | true | gone with the header |

Tests: 130/130 mm tests twice on 1 CPU, 36/36 compressed/cold/reclaim twice on 4 CPUs. Mutation (decode trusting the page's stored length): caught.

Cost (tools/bench_ab.sh, 5 alternated boots, mm_compressed and mm_fault): 2 better, 0 worse, 12 the same - load_text_page 5124 -> 2432 ns, store_free_text_page 9532 -> 7744 ns (QEMU; why the load halved is not measured apart: the classes are 32 bytes wider, and no pool page's header is read).

### Fresh review of K877 (29 December 2026)

| Claim | Verdict | Action |
|---|---|---|
| No race a correct caller can hit; the fault-kill-teardown path no longer panics | true | - |
| 1 A stale or doubly freed handle comes back bit for bit (LIFO reuse, slot 0 first) and names the next owner's slot | true | 8-bit generation in each handle; test; mutation caught |
| 2 A damaged parked page-table entry still panics at teardown | true | the generation catches most; page tables are kernel memory: open in K877 |
| 3 Descriptor pages outside the cap and the promise | true | counted (meta_pages); the round-trip test checks; mutation caught |
| 4 Descriptor fields read without the lock (formal race; a bad handle could see a new frame with an old class) | true, low | frame published last with release, read with acquire; used atomic; slot bounded to the page |
| 5 The scribble hook hits other programs' slots in a shared pool page | true (test only) | compressed_fresh_pages_for_tests: the test's pages are its own |
| 6 The test hooks decode without the lock | true (test only) | under pool_lock |
| 7 Free slots stay dirty after a scribble | true, harmless | only used slots are scribbled |
| 8 The full-path test: teardown frees the scribbled handle; the kill code isn't checked exactly | true | stated; the teardown free that panicked is exercised |
| 9 Header comments misplaced | true | fixed |

After the fixes: mm tests 132/132 twice on 1 CPU; compressed, cold, reclaim and camera race 40/40 twice on 4 CPUs.

## Helium-848 merged; the outside reviews of src/arch and src/sync (29 December 2026)

Helium-848 (wip/audit-arch at 8a8395a) went to `Development` after the
kernel parts passed on it: plain 1759/1759, IOMMU 724/724, no-AML
311/311, C# 20/20 (every other part had passed on d45713c). The owner
got the signed release ISO of 13e46ee (sbverify: signature OK).

### Outside review of src/arch (K878)

| Claim | Verdict | Action |
|---|---|---|
| 1 interrupt_common and the paranoid path call C without realigning RSP | wrong | in 64-bit mode the CPU aligns RSP to 16 before the frame (SDM vol. 3, 6.14.2); every entry pushes 22 qwords. Now asserted in interrupt_handler, frame size checked statically |
| 2 Every CPU applies the boot CPU's XCR0 without checking it can | true | fpu_check_this_cpu before each further CPU's FPU set-up; a CPU that can't is left out, the log says why; test on the pure rule; mutations caught |
| Qualification campaign (interrupt storms, CPU start, TLB under pressure, TSC, FPU across migration) | agreed | K880 |
| "i5-10500H" | not checked | the owner's machine is the Legion 5 15IMH6 |

### Outside review of src/sync (K879)

| Claim | Verdict | Action |
|---|---|---|
| 1 rwsem's reader count has no overflow guard | true but harmless | bounded by THREADS_MAX_TOTAL; checked now (KASSERT in add_reader_locked; no test can reach it) |
| 2 Futex requeue lifecycle needs more tests | partly true | timeout after requeue, requeue onto itself and the cross-CPU storm existed; added: a requeued sleeper interrupted by a signal, and requeues within one bucket (13 and 22 of 4095 hops stayed in their bucket on 1 and 4 CPUs); mutation caught |
| 3 The watchdog's multi-CPU timeout calls a suspected stall a deadlock | true | "likely deadlock" for the timeout and spin-count cases; one-CPU and same-CPU stay "deadlock"; test checks each; mutation caught |
| 4 More failure injection | agreed | K880 |

Tests: the chosen kernel tests (fpu, spinlock, rwsem, futex, signaltest,
requeue, smp, cpu, interrupt, nmi) 111/111 on 1 CPU and 111/111 on 4.

## Audit 4: src/boot and kernel.c, round 1 (29 December 2026)

Four fresh reviews (code only, no project notes): verified boot and
policy; stages and kernel.c; boot-loader data as hostile input; speed
and a headless server. Each claim checked against the code.

### Boot-loader data (review 3)

| Claim | Verdict | Action |
|---|---|---|
| 1 The early-fault screen skips every framebuffer check and draws to a mode the boot refused | true | one rule, boot_framebuffer_problem; the early report refuses a refused mode; test |
| 2 A huge memory map count spins for ever | true | entries past the table counted, not walked |
| 3 NULL entries and unbounded strlcpy of the command line | true, low | NULL map entries skipped; the command line read only as far as fits |
| 4 Framebuffer checked against 2^52, not the processor's limit; not against the map | true | the processor's limit now; the map's types: K882 |
| 5 RSDP/SMBIOS/EFI table not checked against the limit | true, low | K882 |
| 6 Modules not checked against map types | true, low | K882 |
| 7 Control characters of the command line reach the console | true | turned into spaces when copied |
| 8 Overlapping map entries panic in pmm | true (safe) | K882 |

### Verified boot and policy (review 1)

| Claim | Verdict | Action |
|---|---|---|
| 1 The kernel splits words on spaces, initk on tabs too: a release filter bypass | true (needs the command line: Secure Boot off) | control characters become spaces; test |
| 2 Release filters only service.securityk=off | true | every service.NAME=off on release; dev keeps them; test |
| 3 Secure Boot off: the whole set can be replaced; no anti-rollback | true (design) | K885 |
| 4 GetVariable decoding untested | true | K882 |
| 5 Leaving out a bad file is not KTESTed | true (secureboot-test.sh covers it end to end) | K882 |
| 6 The policy test checks 6 of 9 words | true | all nine now |
| 7 secure_boot_unknown test passes a case for another reason | true | K882 |

### Stages and kernel.c (review 2)

| Claim | Verdict | Action |
|---|---|---|
| 1 The recoverable stages are never failed by real errors; a failed IOMMU lockdown only warned | true | the lockdown's failure fails the security stage; no test (K882) |
| 2 contained_stall_ms is never reset | true (test option) | only its own stage; boot-stage-test stall-storage |
| 3 hang_acted set after the unlock: services and rescue together | true | set under the lock |
| 4 No hang guard before the scheduler | true (design) | K882 |
| 5 A hung optional stage panics a release build | true (design) | K882 |
| 6 current written plainly | true, harmless | release store |
| 7 options_read published first | true, harmless today | set last, release |
| 8 Report mixes snapshot and live | true, cosmetic | K882 |
| 9-11 Test gaps | true | K882 |

### Speed and server (review 4)

Recorded as K883 (speed, to be measured on the Legion before changing)
and K884 (headless server, part of K869). Its "works without a display"
findings were checked and are true.

Tests: the boot kernel tests (cmdline, graphics mode, boot_*, policy,
verified, iommu, spinlock, signaltest) 87/87 on 4 CPUs and 87/87 on 1;
boot-stage cases stages-clean, stall-network, stall-ahci, stall-storage
(new), hang-security, hang-devices: all passed. Mutations, each caught:
pitch*height unchecked; control characters kept; only securityk
filtered; the stall applied to every contained stage (stall-storage
failed with the network stage's stall, as before the fix).

### Fresh review of the audit 4 fixes (29 December 2026)

| Claim | Verdict | Action |
|---|---|---|
| Claims 1, 3-7 correct; no window left in the stage race; no deadlock | true | - |
| 1 The map walk is not bounded when the entries past the array are NULL or refused | true | the walk itself capped at BOOT_MEMMAP_WALK_MAX (8192); entries == NULL refused |
| 2 Devices on a failed or non-translating unit are skipped by the lockdown, uncounted | partly wrong | a failed unit stops its devices (unit_fail, fail closed); translating is never set back to false; a unit that never translated is reported at the start - fail closed for it is an owner question (K882) |
| 3 An RMRR device whose domain fails now sends every boot to rescue | true (a choice) | owner question (K882) |
| 4 Stale comment | true | fixed |
| 5 Early screen checked against 2^52 before the CPU's limit is known | true, harmless | stated |

After the fixes: boot, cmdline, graphics mode and iommu tests 74/74 on 4 CPUs.

## Audit 5: src/lib, round 1 (29 December 2026)

Four fresh reviews (crypto; the random generator; strings and
formatting; logging, panic and the parsers), none of which had read the
plan. Each claim checked against the code. Fixed: K886; open: K887.

### Crypto (review 1)

| Claim | Verdict | Action |
|---|---|---|
| No correctness bug in AES, XTS, SHA-1/256, HMAC, PBKDF2, BLAKE2b, ChaCha20 | true as far as read | - |
| 1 aes_xts_init doesn't refuse equal key halves (IEEE 1619) | true, harmless | the one caller (crypt.c) uses a random 512-bit key; K887 |
| 2 No ciphertext stealing | true, harmless | refused cleanly (units are multiples of 16) |
| 3 PBKDF2 takes 0 iterations, and an output size wrapping the block counter | true, harmless | every caller bounds both (crypt, accountk, WPA's 4096); K887 |
| 4 SHA working variables and AES planes not wiped | true, low | K887 |
| 5 memcmp on key material | true, harmless | a test-only path |
| Gaps: SHA at the padding edges, CRC-32C check value, XTS vectors 11-14 | true | first two added (sha256_padding_edges, crc32c_check_value); XTS 11-14 in K887 |

### Random generator (review 2)

| Claim | Verdict | Action |
|---|---|---|
| 1 READY counts credit since boot, not entropy in one reseed (catastrophic reseed) | true | fixed: a new key before READY only from a pool with 256 credited bits; READY from that reseed (random_becomes_ready_only_from_one_full_reseed) |
| 2 The jitter's stuck test passes period-two patterns | true | fixed: a delta equal to the one before last earns nothing |
| 3 A counted saved seed can be forged by whoever writes the disk offline | true, inherent | K887 |
| 4 Stack canary on the boot TSC alone without RDRAND | true, low (the Legion has RDRAND) | K887 |
| 5 Every random_bytes takes the global lock and rehashes the events | true (speed) | K887 |

### Strings and formatting (review 3)

| Claim | Verdict | Action |
|---|---|---|
| No high or medium bug; kprintf locking deadlock-free | true as far as read | - |
| 1 The line editor accepts invalid UTF-8 | true, low | K887 |
| 2 format.c's comment: an unknown letter consumes nothing, so %n shifts every later argument | true | fixed: %n's pointer consumed, never written (ksnprintf_takes_n_off_the_list_and_never_writes_it); comment corrected |
| 3 utf16_to_utf8 leaves its output part-written on false | true, harmless today | fixed: an empty string (utf16_to_utf8_that_does_not_fit_leaves_an_empty_string) |
| 4 path_join checks no names | true, by design | stated in K887 |

### Logging, panic and parsers (review 4)

| Claim | Verdict | Action |
|---|---|---|
| dns.c, elf_symbols.c, log_chain.c sound against hostile input; panic path's locking sound | true as far as read | - |
| 1 One line logged during klog_entries hides most of the ring | true | fixed: an entry logged after the snapshot waits for the next read (klog_entries_keep_the_ring_when_a_line_lands_mid_read) |
| 2 A crash inside a crash halts with no end marker and no test exit | true, low | K887 (needs a bounded wait so a second CPU's panic can't cut the owner's report) |
| 3 A torn slot rendered without a bound on the crash path | true, low | K887 |
| 4 Stream order may differ from sequence order | true, harmless | lines never torn; K887 |
| 5 The klog_line benchmark overwrites the log and measures the console | true | K887 |
| 6 The software-AES benchmark turns AES-NI off kernel-wide | true, harmless | K887 |
| 7 Stale symbol-lookup benchmark comment | true | fixed |

Tests: random, devfs and klog tests 47/47 on 4 CPUs and 47/47 on 1;
kprintf, unicode, sha1/sha256, crc32c and aes_xts tests 18/18 on 4 and
on 1.
Mutations, each caught: a fold keying a short pool; every counted seed
reseeding; period-two jitter passing; a mid-read entry moving the order
check; %n consuming nothing; utf16_to_utf8 leaving no terminator.

Owner (29 December 2026, K882): devices behind an IOMMU unit that never
switched on are reported and the boot goes on (unchanged code).

### Fresh review of the audit 5 fixes (29 December 2026)

| Claim | Verdict | Action |
|---|---|---|
| No path gives secure bytes before a full 256-bit reseed; READY always reachable; locking sound; jitter, klog, %n, UTF-16 changes correct | true as far as read | - |
| 1 random_init still reseeds a short pool, throwing a short boot's CPU and jitter credit away | true | fixed: reseeds only with 256 bits in the pool; the boot log's figure is the pool's while not ready. Boot-only: no KTEST can rerun random_init (stated) |
| 2 HWINFO, login and Settings show credit since boot, not what READY needs | true | fixed: random_stats.pool_bits; HWINFO's credited_bits is the pool's (plus pending input) while not ready; hwinfo.h comment corrected |
| 3 The new KTEST leaves the generator not ready if a check fails | true | fixed: values recorded, state restored, then checked |
| 4 The KTEST doesn't cover reseed_locked's condition, maybe_reseed or random_init | true | the fold and seed guards are covered (mutations caught); the rest is recorded in K887 |
| 5 Restore keeps READY from known test seeds | true, test-only | as the stress test does already; recorded |

After: random, urandom, devfs, hwinfo and seed tests 49/49 on 4 CPUs and
on 1; the boot reached READY from timing jitter with the period-two rule.

## Audit 6: src/abi, round 1 (29 December 2026)

Four fresh reviews (layouts and leaks; handler validation; the stability
machinery; errors and agents). Fixed: K888; open: K889.

### Layouts and leaks (review 1)

| Claim | Verdict | Action |
|---|---|---|
| F1 FAT readdir leaks hidden home names through file_entry.name's tail | true | fixed (name cleared per entry; vfs private loop clears too); test |
| F2 agent_spawn uses raw pointers, no size assertion | true, low | K889 |
| F3 many system-only structs without size checks; net_svc_handshake's 4-byte hole | true; the hole doesn't leak (zeroed) | K889 |
| F4 bytes after '\0' relayed (DNS domain from netk, zone name from root) | true, harmless (not kernel memory) | K889 |

### Handler validation (review 2)

| Claim | Verdict | Action |
|---|---|---|
| 1 TERMINAL_INPUT_KEYS drops keys past a full input, reports all taken | true | fixed; test |
| 2 SYS_LOGIN cuts its op to 32 bits | true | fixed; abiprobe row |
| 3 CLOCK_OP_SET_ZONE accepts unknown flags | true (root) | fixed; test |
| 4 FUTEX ignores stray compare / a5 | true | K889 (version 2: refusing could break v1 programs) |
| 5 SECURITY_ALLOW cuts flags to 32 bits | true (root) | fixed; abiprobe row |
| 6 SYS_FS_SYNC's argument undocumented | true | K889 |
| 7 signal_stack.reserved never checked | true | K889 |
| 8 unused arguments ignored in many calls | true | K889 (version 2) |
| 9 error-code nits, LOG_WRITE copy, receive info copy, INIT_LOG C1 | true, low | K889 |

### Stability machinery (review 3)

| Claim | Verdict | Action |
|---|---|---|
| 1 nothing added since v1.lock is protected | true | fixed: v1.1.lock, freeze-additions, release check |
| 2 hex #defines never captured | true (`is_integer_expression('0x7FFu')` was False) | fixed |
| 3 string, multi-line, function-like macros skipped | true | fixed (hash; joined lines; samples) |
| 4 field types not locked | true | fixed (type hash) |
| 5 camera.h and kovalen.h's system headers outside the lock | true | camera.h added; the rest K889 |
| 6 behaviour tests narrow | true | K889 |

Every new host-test case fails with the old tool and passes with the new.

### Errors and agents (review 4)

| Claim | Verdict | Action |
|---|---|---|
| 1 a hard link turns a read grant into write access | true | fixed; test |
| 2 a handle parked in a port queue survives revocation | true | fixed at receive; test |
| 3 incoming network traffic not covered by grants | true | K889 (a design change to the firewall's agent rules) |
| 4 escalation attempts refused without a record | true | K889 |
| 5 EACCES doesn't name the rule; no agent field in logs | true | K889 |
| 6 SECURITY_STATUS shows the default root password to all | true | K889 |
| 7 nothing proves a person answered | true (design) | K889 |
| 8 securityk's result not range-checked | true | K889 |
| 9-13 versioning, lifetime, display filtering, budgets, errno notes | true, low | K889 |

## Debt batch B: arch, sched, sync, mm (wip/debt50-b, 29 December 2026)

Rows K872, K876 (in part), K868 (in part) and K843. Each fix was run with
its test on 4 and 1 CPUs (QEMU), then taken out again to see the test
fail ("mutation check"). Not on the Legion yet.

| Finding | Change | Test | Fails without the fix |
|---|---|---|---|
| K872 syscall at the top of user space | syscall_dispatch refuses a call whose return address is USER_SPACE_END | a_system_call_at_the_end_of_user_space_ends_only_its_program | yes |
| K872 faulting iretq on the user's GS | one iretq into programs (iretq_to_user); GS swapped back, the fault becomes the program's | a_faulting_iretq_into_a_program_becomes_the_programs_fault (bad SS: QEMU lets an iretq to a non-canonical address through) | yes (kernel panic) |
| K876 boot IST stacks unguarded | vmm_alloc stacks with guard pages, set up after vmm_init | every_cpus_emergency_stacks_have_guard_pages | yes |
| K876 nested NMI reuses the IST stack | a second NMI stack per CPU, the TSS slot swapped while the first is in use | an_nmi_nested_after_a_fixed_up_fault_gets_a_stack_of_its_own || yes (CPU 0 locked up) |
| K876 firmware's CR4 bits | FSGSBASE, PCE, PKE, PKS, CET cleared on every CPU | cr4_bits_kovalen_does_not_use_are_off_on_every_cpu | yes |
| K876 xAPIC IPI written after its timeout | not written; lapic_send_ipi returns false, the shootdown panics with the reason | an_ipi_is_not_written_over_a_busy_icr | yes |
| K876 stale MSI on a reused vector | a freed vector rests 100 ms | a_freed_vector_is_not_handed_straight_to_the_next_driver | yes |
| K876 irq_register's check outside its lock | irq_try_register checks and claims under one hold | an_irq_line_is_exclusive_or_shared_never_both, two_drivers_asking_for_one_irq_line_at_once_never_both_get_it | yes, with the old check-then-claim's gap widened (437 of 4000 rounds both won); the bare gap is a few instructions and rarely lost on QEMU |
| K876 context_switch.asm header | rewritten | - | - |
| K868 futex_wake_name after reuse | futex keys carry the shared object's serial | a_clear_id_wake_never_reaches_a_stranger_on_a_reused_object | yes |
| K868 IPIs with need_resched set | no interrupt when the flag was set already; sched_stats.kicks_saved | a_cpu_told_to_switch_is_not_interrupted_again_for_it | yes |
| K843 batched unmap keeps empty tables | unlinked at the unmap, freed after the flush | vmm_a_batched_unmap_frees_the_tables_it_empties_at_the_flush, vmm_a_batch_full_of_emptied_tables_flushes_early_and_keeps_none | yes |

### Debt batch B: the fresh review of wip/debt50-b (f02a632)

| Claim | Verdict | Action | Test | Fails without the fix |
|---|---|---|---|---|
| 1 the NMI slot was put back and nmi_depth dropped before the pops and iretq: an NMI let in there landed on the first one's frame | true | the two NMI stacks take turns (no put-back); the asm drops nmi_depth; an NMI in nmi_exit_window..nmi_exit_window_end is a nested one | an_nmi_in_the_first_ones_exit_stays_off_its_frame | yes |
| 2 a kick lost to a busy ICR left need_resched set, every later kick skipped | true | smp_kick returns the result; the CPU owes a kick (kick_owed) and the next kick sends it | a_kick_that_could_not_be_sent_is_sent_by_the_next | yes |
| 3 a nested NMI is only counted, a second real one lost | true, by design | written down (idt.c, PLAN.md K876) | - | - |
| 4 irq_unregister masks a line irq_register never unmasked | true, harmless | documented: drivers unmask; with no handler masked is the safe state | - | - |

## src/proc, round 1 (wip/audit-proc, 29-30 December 2026)

Audit 7's confirmed findings (BUGS_AND_RISKS.md section 7), K960-K974.
Each fix was run with its test on 4 and 1 CPUs (QEMU, `make test-one`),
then taken out again to see the test fail ("mutation check"). Not on the
Legion yet.

| Finding | Change | Test | Fails without the fix |
|---|---|---|---|
| K960 an agent's receive that can't report its handle kept agent_map_lock | one exit that unlocks | agent_receive_that_cannot_tell_its_handle_gives_the_lock_back | yes (kernel panic: "mutex 'agent map' locked twice") |
| K961 a left thread loading a freed address space | switch_hardware: sched_thread_loads_program_space | a_thread_that_left_its_program_never_loads_its_space | yes |
| K962 display_lock held over sleeping user copies | rects before the lock; rows copied with copy_from_user_nosleep; pages faulted in with the lock dropped | display_present_brings_pixels_in_without_the_display_lock | yes |
| K963 unkillable kernel print into a full terminal | killable wait; the shell's end wakes writers | a_kernel_print_waiting_on_a_full_terminal_ends_when_stopped | yes |
| K964 any desktop app could take the screen's foreground for its child | only the holder hands it on | only_the_holder_hands_the_screens_foreground_on | yes |
| K965 other accounts read command lines and paths | hidden, PROCESS_DETAIL_COMMAND_HIDDEN; STATS_SUBJECT path: refused | process_details_tell_path_command_line_and_cwd | yes |
| K966 a full use table was a KASSERT | -EAGAIN | a_full_account_use_table_refuses_instead_of_asserting | yes (kernel panic: the assertion) |
| K967 tid 0 and abandoned threads' signals | skipped; dropped at abandon | signals_for_a_thread_never_started_go_with_it | yes |
| K968 a polite stop of an ending program kept it | refused (-ESRCH) | a_polite_stop_of_an_ending_program_is_not_kept | yes |
| K969 the legacy sound and recordings list open to every account | the volume's rule; list filtered | another_accounts_program_cannot_stop_the_persons_sound | yes |
| K970 SCHED_SUSPEND skipped the foreground rule | refused outside it (resume open) | suspending_follows_the_foreground_rule_of_signals | yes |
| K971 queued port messages uncounted | counted per account and agent | queued_port_messages_are_counted_per_account_and_agent | yes |
| K971 review: one program filling the share | a count per program, a reserve | one_program_cannot_fill_its_accounts_port_share_or_silence_the_rest | yes |
| K972 an agent's shared memory | a quarter of the person's share | shared_memory_an_agent_takes_only_its_part_of_the_persons_share | yes |
| K973 the thread report printed under process_lock | snapshot, print after | - (diagnostic) | - |
| K974 the input barrier decided on a stale pid | the holder now, as one step | input_ctrl_alt_backspace_bars_the_program_until_a_hand_over | yes |

Tests run (QEMU, `make test-one`, three batches of 8, 10 and 10 tests: the
new tests and the existing signal, security, agent, port, display,
input-barrier and app-interface tests): 28/28 on 4 CPUs and 28/28 on 1 CPU.
The mutation runs took the fixes out in four builds (most together, K960,
K966 and K971 alone since they panic or share code); every listed test
failed, and passed again with the fixes back. `make host-tests` passed;
the transferk host check under ThreadSanitizer failed its timing twice
while the machine was loaded with other runs and passed on the third
(that code is not touched here).


## src/security, src/session, round 1 (wip/audit-sec, 30 December 2026)

Audit 8's confirmed findings (BUGS_AND_RISKS.md section 8), K980-K994 and
K996. Each fix was run with its test on 4 and 1 CPUs (QEMU, `make
test-one`), then taken out again to see the test fail ("mutation check").
Not on the Legion yet.

| Finding | Change | Test | Fails without the fix |
|---|---|---|---|
| K980 an agent's programs resumed each other past its pause | `agent_held`, the agent's own hold | agent_pause_holds_against_sched_resume | yes |
| K981 the expiry thread missed a kick | kicks counted, compared before the wait; one clock read | agent_grant_added_while_the_expiry_thread_looks_still_ends | yes |
| K982 a program started during agent_remove's stop outlived it | the agent's programs ended again after the mark | agent_removed_ends_a_program_started_during_its_stop | yes |
| K983 logout's stop_screen used a freed secure screen | a reference across the kill | logout_holds_the_secure_screen_it_stops | yes (kernel panic: "process descriptor ... is corrupted") |
| K984 unlock decided on a stale session | logout round, screen pid and uid re-checked; count_failure under its lock | by reading (two KDFs on cue) | - |
| K985 the recovery slot through the password path | names with control bytes refused first | vault_recovery_key_login_reminds_root_until_changed | yes (after the test was made to use the slot's own key form: its first version passed without the fix, since the raw key failed for its dashes) |
| K986 account changes during `homes release` came back | -EROFS; the commands and Settings say why | homes_release_lets_the_encrypted_disk_be_repartitioned | yes |
| K987 typed names in the security log | "(unknown name)" unless root or a slot on the volume | vault_recovery_key_login_reminds_root_until_changed | yes |
| K988 invisible characters in an asked folder | agent_shown_text_ok | agent_asks_and_only_its_person_answers | yes |
| K989 lost notices past their room | held to what was written | log_batch_lost_notices_stay_within_their_room | yes |
| K990 std handles escaped a revocation at start | revocation count before the take, check under the child's agent_map_lock | agent_start_handles_taken_back_by_a_revocation_meanwhile | yes |
| K991 the stop key waited on an agent's lock | pause_mutex | agent_pause_never_waits_on_a_lock_the_agent_holds | yes |
| K992 a home's delete under homes_lock | renamed aside under it, deleted after | a_home_is_deleted_without_holding_the_homes_lock | yes |
| K993 password checks waited for `homes setup` | `setting_up`: checks go on without the vault | vault_setup_moves_the_homes_and_logins_open_them | yes |
| K994 a place trusted before saved | skipped until saved | security_programs_run_only_from_trusted_places | yes |
| K996 session_name, logged_in, manager takeover | under their locks; compare-and-set | by reading | - |
| review 1: a late pause walk held an active agent's program | held only while PAUSED (process lock) | agent_pause_holds_against_sched_resume | yes |
| review 2: -EROFS before the old password logged a must-change root in | old password checked first | homes_release_lets_the_encrypted_disk_be_repartitioned | yes |
| review 3: the stop waited on an agent's lock | agent_stop on pause_mutex | agent_pause_never_waits_on_a_lock_the_agent_holds | yes |

Tests run: the 13 new and changed tests 13/13 on 4 CPUs and 13/13 on 1
CPU; every agent, security, root, account, vault, session, homes, secure
screen, login, logout, su, keepfiles, apps and policy test (397 matched)
396/397 on 4 CPUs and on 1 CPU - the one failure is
audio_program_ending_mid_stream_frees_everything, matched by "program",
which fails the same way on wip/audit-proc's code when run after the
microphone tests (a test-order dependency outside this folder) and passes
alone 2/2. The mutation runs took the fixes out in four builds; every
listed test failed and passed again with the fixes back. `make
host-tests` passed. After the fresh review's fixes: the agent pause,
stop, removal, grant, revocation and ASK tests and the homes-release test
17/17 on 4 CPUs and 17/17 on 1 CPU; each of the three fixes taken out
alone failed its test. After merging wip/debt51 (6454d4b, the same
expiry fix; one kept): every agent, root-run and run-as test, the memory
fault test it changed, and audit 8's vault, homes, secure screen and
policy tests, 73/73 on 4 CPUs and 73/73 on 1 CPU.
## Audit 9: src/block, src/fs, round 1 (wip/audit-fs, 30 December 2026)

Audit 9's confirmed findings (BUGS_AND_RISKS.md section 9), K1000-K1016.
Each fix was run with its test on 4 and 1 CPUs (QEMU, `make test-one`),
then taken out again to see the test fail ("mutation check"). Not on the
Legion yet.

| Finding | Change | Test | Fails without the fix |
|---|---|---|---|
| K1000 a journal replay changing the superblock's shape overflowed the volume's buffers | the shape kept or the volume refused | ext4_journal_replay_that_changes_the_inode_size_is_refused; fuzzer seed ext4-journal-superblock | yes (kernel crash: the heap overwritten) |
| K1001 the in-inode attribute walk unchecked (heap overflow) | every entry checked before anything changes | ext4_inline_attribute_removal_checks_every_entry | yes |
| K1002 bitmaps offering metadata; linked inodes reused | the system zone; linked inodes refused; the volume failed | ext4_bitmap_offering_metadata_fails_the_volume | yes (the inode table overwritten) |
| K1003 ramfs unmount recursion | iterative | ramfs_unmount_frees_a_tree_deeper_than_the_stack | yes (double fault: stack overflow) |
| K1004 one 256-entry write-access table | entries made as needed, hashed | files_open_for_writing_have_no_shared_limit_to_fill | yes |
| K1005 checks open on stat errors | fail closed | open_refuses_when_the_rights_cant_be_read | yes |
| K1006 meta_write's dangling index entry | read first, then join | - (needs an allocation failure at one point) | - |
| K1007 stale FAT entries after a run over the end marker | the slot after marked END | fat_new_name_over_the_end_marker_keeps_stale_entries_hidden | yes |
| K1008 FAT/exFAT frees and folders without barriers | barriers | powercut_every_write_* operations overwrite and mkdir2, judged before the repair | FAT truncate yes; FAT mkdir and exFAT not caught (by reading) |
| K1009 extent truncate trusted the leaf order | checked; damage fails the volume | - (by reading; the zone part by K1002's test) | - |
| K1010 agents and drives, serials | refused / zeroed / grant-checked | agent_volume_serial_needs_a_grant_covering_the_place | yes |
| K1011 no reserve on the FAT system disk | 1%, 2-64 MiB, for root and services | fat_system_disk_keeps_its_last_clusters_for_root | yes |
| K1012 /tmp and /dev/shm unlimited | half the RAM, a quarter per account | ramfs_one_account_takes_only_its_share | yes |
| K1013 no private creation | FILE_PRIVATE (app interface addition), musl's open uses it | private_creation_and_planted_files_in_tmp | yes |
| K1014 planted files in sticky folders | protected regular files | private_creation_and_planted_files_in_tmp | yes |
| K1015 a folder moved without write on it | checked | moving_someone_elses_folder_needs_write_on_it | yes |
| K1016 (c) sync skipped a volume during an unmount | the walk restarts | - (by reading) | - |
