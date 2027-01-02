# Bugs and risks found by the audit

Every finding of the system audit (see MASTER_AUDIT.md), by folder, most
severe first. IDs are the folder's prefix and a number (MM-1, ...). Each
entry gives: subsystem, files and functions, the problem, the evidence,
severity (critical, high, medium, low), consequence, the fix, dependencies,
how it is verified, the verdict (confirmed, true but harmless, already
fixed, wrong, hypothesis) and the status (fixed in <commit>, K-row, or
not to be fixed and why).

## 1. src/mm (28 December 2026)

Sources: the lead's read and four independent reviews (correctness,
concurrency, security, maturity and performance). Agent IDs in brackets
(C, S, X, P) say which review raised it; where several did, all are
listed. Every entry below was checked against the code by the lead.

### High

**MM-1. A copy-on-write fault can free the page it is copying (use after free).**
- Where: `src/mm/page_cache.c` `page_cache_fault` (copy-on-write branch) and
  `map_private_copy`, through `take_frame` -> `make_room` -> `evict`.
- Problem: both hold a `struct cache_page *cp` and then call `take_frame(pc)`.
  When RAM is at the reserve, `take_frame` calls `make_room(pc)`, which
  evicts the oldest clean page of the same cache; `evict` unmaps a mapped
  page everywhere and frees it (`page_free`: frame to the page allocator,
  record to `kfree`). If that was `cp`, the retry of `user_page_alloc` now
  succeeds and `memcpy` reads `cp->frame` from the freed record.
- Evidence: `evict` calls `unmap_everywhere` and then `page_free` with no
  check that the page is in use by the caller; the copy-on-write `cp` comes
  from `page_find` without touching the LRU, so it is often the oldest.
- Consequence: `kfree` poisons the record (0x6B...), `phys_to_virt` of that
  is non-canonical: a #GP and a kernel panic, reachable by an unprivileged
  program under memory pressure. With a reused slot it would copy an
  arbitrary physical page into the program.
- Fix: `make_room` must never evict the page the caller holds (an
  "except" argument), or the frame is taken before the lookup.
- Verify: a KTEST with the per-file limit at 1 and free RAM held at the
  reserve, then a private write fault and a copy-on-write fault.
- Verdict: confirmed [C]. Status: fixed on wip/audit-mm; test `making_room_never_evicts_the_page_being_copied` (proc/memory_test.c) passes with the fix and fails without it (QEMU, 28 December 2026). Not on the Legion yet.

**MM-2. Splitting a shared file mapping races the page cache (kernel panic).**
- Where: `src/proc/process_memory.c` `split_region`, against
  `src/mm/page_cache.c` `unmap_everywhere` (and `merge_with_next`,
  `page_cache_sync`).
- Problem: `split_region` sets `r->pages = lower` under the process's
  `memory_lock` only, and adds the upper piece to the cache's list of
  mappings later, under `pc->lock`. `unmap_everywhere` walks that list
  under `pc->lock` alone. In the window a page of the upper part is
  covered by no region on the list.
- Evidence: a truncate (`page_cache_truncated_locked`), reclaim or
  `make_room` reaching `unmap_everywhere` for such a page finds no region,
  leaves `mapcount` at 1, and `KASSERT(cp->mapcount == 0)` fires.
- Consequence: an unprivileged program (mprotect/munmap of part of a shared
  file mapping in one thread, ftruncate or memory pressure in another)
  panics the kernel; without the assertion a still-mapped frame would be
  freed. A sync in the window can also miss the piece's dirty pages.
- Fix: one page-cache call that, under `pc->lock`, shrinks `r` and attaches
  the piece in the same hold; the same for merges.
- Verify: a KTEST splitting a shared file mapping in a loop while another
  thread truncates the file.
- Verdict: confirmed [S]. Status: fixed on wip/audit-mm; test `cutting_a_shared_file_mapping_is_one_step_for_the_page_cache` (proc/memory_test.c) passes with the fix and fails without it (QEMU, 28 December 2026). Not on the Legion yet.

**MM-3. Page tables and region records are charged to nobody.**
- Where: `src/mm/vmm.c` `table_alloc` (from `walk`, on every user fault);
  `vm_region` records in `src/proc/process_memory.c`.
- Problem: page-table pages for user mappings come straight from
  `pmm_alloc_page_zeroed`: not promised (`user_memory_commit`), not charged
  to the process's resource group, not held to the kernel's reserve, not in
  `private_pages` (the out-of-memory score).
- Evidence/attack: 8192 one-page shared mappings (file or shared anonymous),
  1 GiB apart, each touched once: about 16 000 table pages (64 MiB) per
  process with almost nothing committed. Many processes multiply it.
- Consequence: the promise model breaks (promised first touches of other
  programs find no RAM and are killed), the kernel's reserve drains,
  resource-group limits (meant to confine agents) are bypassed, and the
  out-of-memory picker never picks the attacker. Feeds MM-4.
- Fix: charge table pages to the process and its group when created,
  allocate them through the reserve-aware path, count them in the
  out-of-memory score; optionally limit regions per account.
- Verify: a KTEST mapping and touching sparse pages and checking the charge
  and the refusal at the limit.
- Verdict: confirmed [X]. Status: fixed on wip/audit-mm; test `page_tables_are_charged_to_the_program_and_its_group` (proc/reserve_test.c) passes with the fix and fails without it (QEMU, 28 December 2026). Not on the Legion yet.

**MM-4. Process 1 out of memory in its own code panics the kernel.**
- Where: `src/mm/fault.c` `mm_page_fault`, the out-of-memory branch.
- Problem: `process_kill_because(init)` returns -EPERM; the special case for
  process 1 only covers faults inside system calls (`!from_user`). A fault
  from ring 3 falls through to `process_exit(EXIT_OUT_OF_MEMORY)`, and
  process 1 ending stops the kernel (`init_ending`). The file's own comment
  says process 1 is never ended.
- Consequence: anything that drives free RAM to the reserve (MM-3) while
  initk touches a new page crashes the whole system.
- Fix: never end process 1 from the fault path: keep a small emergency
  reserve for its promised pages and retry from it, else wait and retry.
- Verify: a KTEST with the test hook for process 1 and RAM held at the
  reserve.
- Verdict: confirmed [X]. Status: fixed on wip/audit-mm; test `process_one_out_of_ram_waits_for_memory_and_is_never_ended` (proc/memory_test.c) passes with the fix and fails without it (QEMU, 28 December 2026). Not on the Legion yet.

### Medium

**MM-5. Every user page allocation locks every CPU's page stash.**
- Where: `src/mm/user_memory.c` `above_reserve` and `takeable_pages`;
  `src/mm/page_cache.c` `page_add`; all through `pmm_get_stats` ->
  `lock_everything` in `src/mm/pmm.c`.
- Problem: each first touch, copy-on-write copy, page-cache fill and commit
  takes all stash locks plus `pmm_lock` with interrupts off (13 on the
  Legion) to read one number.
- Consequence: page faults serialise across CPUs and undo the per-CPU
  stashes (K356); interrupt handlers allocating pages wait behind it. One
  program with many threads can slow every CPU's allocations.
- Fix: a lock-free free-page count (free + stashed + deferred) for the
  admission checks; the reserve enforced in the allocator; `pmm_get_stats`
  for statistics only. Measure with a new fault benchmark first.
- Verdict: confirmed [P, C, S, X]. Status: fixed on wip/audit-mm (`pmm_free_pages_now()`, lock-free, and `pmm_total_pages()` on the fault, commit and cache paths). Measured (mm.fault/anon_write_fault, 5 alternated boots, QEMU 4 CPUs): 6219 -> 5333 ns, -14 %, within the noise; the cost grows with the CPU count, so the Legion (12 threads) should show more. Not yet measured there.

**MM-6. A file that grows keeps stray bytes past its old end.**
- Where: `src/mm/page_cache.c` `page_cache_wrote_locked`,
  `page_cache_truncated_locked`.
- Problem: a shared writable mapping may store past end of file inside the
  last page. When the file grows (write past the end, truncate up), those
  bytes become file content in the cache while the disk has zeros, and a
  later write-back can put them on disk.
- Fix: on growth, zero [old size, min(new size, page end)) of the old last
  page, as Linux's `pagecache_isize_extended` does.
- Verdict: confirmed [C, X]. Status: fixed on wip/audit-mm; test `a_growing_file_never_takes_bytes_stored_past_its_end` (proc/memory_test.c) passes with the fix and fails without it (QEMU, 28 December 2026). Not on the Legion yet.

**MM-7. Range walks cost the mapped size, not what is present.**
- Where: `src/mm/vmm.c` `unmap_range_core`, `vmm_protect_range`,
  `vmm_harvest_dirty`; `src/mm/page_cache.c` `page_cache_unmap_range`.
- Problem: one four-level walk per 4 KiB, never skipping an absent upper
  level; file ranges are walked under the cache's lock, which every process
  using the file shares.
- Consequence: a program mapping a shared file (a program image) at 4 GiB
  and unmapping it in a loop stalls faults on that file in every other
  program (about 1M walks per unmap). Also slow munmap/mprotect of big GC
  reservations.
- Fix: walkers that skip to the next table boundary when an upper entry is
  absent; refuse file mappings far past the end of the file.
- Verdict: confirmed [X, P]. Status: fixed on wip/audit-mm (`skip_absent` in the three walkers). Test `range_walks_skip_missing_tables_and_miss_no_page` (edges of 2 MiB, 1 GiB, 512 GiB) fails without it and with a skip one level too far. Measured: mm.fault/unmap_1gib_one_page 18.05 ms -> 115 us (-99.4 %).

**MM-8. Unprivileged statistics scan the page bitmap with interrupts off.**
- Where: `src/mm/pmm.c` `pmm_largest_free_run`, from `STATS_MEMORY`
  (`src/proc/syscall_stats.c`, no privilege check); the same scan shape in
  `alloc_pages_once` and `src/mm/vmm.c` `kva_reserve`.
- Problem: bit by bit through partly used words: up to about 4M steps on
  16 GiB under `pmm_lock` with interrupts off.
- Consequence: any program looping the call adds milliseconds of
  interrupt-off time and blocks every CPU's stash refills.
- Fix: step through free runs with ctz/clz on whole words; cache the largest
  run (or compute it only for root).
- Verdict: confirmed [X, S, P]. Status: fixed on wip/audit-mm (word-wise runs in the first fit and the largest run; free words skipped in `kva_reserve`; STATS_MEMORY keeps the largest run 250 ms, capped at what is available). Test `free_runs_are_found_word_by_word_exactly_as_bit_by_bit` fails with the middle runs ignored and with a wrong first fit. Measured: largest_free_run 157.6 -> 30.8 us (-80 %), run_256_search_fragmented p50 78.2 -> 28.9 us, p99 229 -> 111 us, alloc_free_run_64_fragmented 77.9 -> 32.5 us.

### Low

**MM-9. DMA for 32-bit devices does not look below 4 GiB.**
`src/mm/dma.c` `dma_alloc_coherent`: a `DMA_32BIT` request takes any page
and fails if it lies above 4 GiB; no retry from low memory. A 32-bit-only
controller can fail to start late in uptime with plenty of low memory free.
The Legion's HDA, xHCI and NVMe do 64-bit, so not seen there. Fix: an
allocation below a limit. Verdict: confirmed [C, lead]. Status: debt row K824.

**MM-10. A cache whose first stat fails stays registered with size 0.**
`src/mm/page_cache.c` `page_cache_get`: the cache is registered before
`vfs_fstat`; another opener can take a reference in the window, and on
failure it stays registered, reading as an empty file until the last
reference goes. Needs a stat I/O error. Verdict: confirmed (window) [C].
Status: debt row K825.

**MM-11. `vmm_alloc` and `vmm_map_physical` accept dangerous requests.**
`src/mm/vmm.c`: `vmm_alloc` accepts `VMM_EXEC`, uncached and write-combine
for RAM that the direct map also maps writable and write-back (an executable
page with a writable alias; two cache types). `vmm_map_physical` does not
refuse the kernel image's physical range, which is kept out of the direct
map so its code has no writable alias. No caller does either today.
Fix: `vmm_alloc` takes `VMM_WRITE` only; `vmm_map_physical` refuses the
kernel image and allocator-managed RAM. Verdict: confirmed, latent [C].
Status: fixed on wip/audit-mm (`vmm_alloc` takes `VMM_WRITE` only; `vmm_map_physical`
refuses the kernel image). Allocator RAM is still accepted with the direct
map's own cache type (ACPI tables in reclaimed RAM need it; two cache types
were already refused). Test: `vmm_refuses_writable_executable_and_unknown_flags`,
fails without the fix (QEMU).

**MM-12. Plain text of encrypted files is freed unwiped on three paths.**
`page_cache.h` promises an encrypted volume's files leave no plain text in
free memory; cache pages are wiped, but private copy-on-write copies,
`fill_run`'s bounce buffer (up to 128 KiB) and freed DMA buffers
(`dma_free_coherent`) are not. Verdict: confirmed [C, X]. Status: debt row
(wipe, or narrow the contract): K826.

**MM-13. Each freed page scans the region list under the global lock.**
`src/mm/pmm.c` `check_free_locked` -> `pmm_layout_covers` is linear over up
to 1024 regions; `pmm_free_deferred` does it for up to 1152 frames in one
interrupt-off hold. `page_status_unlocked` already has the binary search.
Verdict: confirmed [C]. Status: fixed on wip/audit-mm (binary search to the
first region). Test `pmm_layout_covers_finds_the_region_at_every_edge_of_a_long_table`
guards the answers (it passes with or without the fix: the fix is speed).

**MM-14. A double free of a deferred kernel page is not caught.**
`src/mm/pmm.c` `pmm_free_deferred` clears "used" without the fence and
stash-mark re-check that `pmm_free_pages` has, so a racing buggy free into
a CPU's stash can leave the page free twice, silently. Detection gap only.
Verdict: confirmed [S]. Status: fixed on wip/audit-mm (the same fence and
re-check as `pmm_free_pages`). No test: the race needs two CPUs freeing one
page in the same instant; not reliably reproducible in a KTEST.

**MM-15. The consistency check briefly clears the stash marks.**
`src/mm/pmm.c` `check_stashes_locked` clears marks the lockless
`page_status_unlocked` (used by `kfree`) reads; during a check a stashed
page reads as allocated. Detection only; tests and the shell run it.
Verdict: confirmed [C, S]. Status: debt row K827.

**MM-16. Direct-map edges round outward.** `src/mm/vmm.c`
`map_direct_range` rounds RAM ranges outward while the page allocator
rounds inward: a page shared with MMIO gets a write-back mapping. Needs a
firmware map with sub-page entries. Verdict: hypothesis [C]. Status: debt
row K828.

**MM-17. Any exception-table entry counts as a user copy in the fault
handler.** `src/mm/fault.c`: the probes' entries are accepted too; a probe
on a user address would loop or give RAM on the kernel's behalf. All
probe callers check for kernel addresses today. Verdict: hypothesis,
hardening [X]. Status: fixed on wip/audit-mm (only `user_copy_raw` and
`user_strnlen_raw` may page in). Test
`only_the_user_copy_instructions_may_page_in_from_the_kernel`, fails without
the fix (QEMU).

**MM-18. Without NX, W^X silently does not exist.** `src/mm/vmm.c`
`vmm_init`: no message when NX, SMEP or SMAP is missing. The Legion has all
three. Verdict: confirmed [X]. Status: fixed on wip/audit-mm: a warning line at
boot for each one missing (QEMU's software CPU shows the SMEP and SMAP
lines). A warning, not a failure: Kovalen runs, with less protection.

**MM-19. `vmm_space_destroy` assumes the caller does not migrate.**
Correct for both callers today. Verdict: hypothesis, fragile [S]. Status:
debt row K829.

**MM-20. Reclaim holds the global cache registry across shootdowns.**
`page_cache_reclaim` evicts mapped pages one by one under `registry_lock`,
one TLB shootdown each; every file read waits. Verdict: confirmed
(performance) [S]. Status: debt row K830.

### Review of the fixes (fresh agent, 28 December 2026)

A fresh agent that had not seen the plan reviewed `git diff d790b6d..HEAD
-- src`. Each claim was checked against the code. All six are true; all
fixed on wip/audit-mm.

- **MMR-1 (high): the table charge's refusal was always -ENOMEM.** When a
  group's limit or the process's own limit refused a table, the fault
  treated it as the machine being out of RAM. It ended the biggest program
  of the account, inside the group or not; for root, any program. So an
  agent held in a group could end the person's other programs. Fixed:
  `charge_table` returns -EDQUOT for the process's or group's limit and
  -ENOMEM only for the machine. `table_alloc` and `walk` pass the code on,
  and the fault ends only the toucher, as for a refused promise on touch.
  Test: `page_tables_are_charged_to_the_program_and_its_group` now expects
  -EDQUOT.
- **MMR-2 (medium): process 1's wait ended programs even at its own
  limit.** Ending them frees nothing process 1 may use, so in the worst
  case the session would be emptied one program every 50 ms. Fixed: only
  -ENOMEM ends a victim; at -EDQUOT it waits, and the log says why. Test:
  `process_one_at_its_own_limit_waits_and_ends_nobody` (a bigger bystander
  of the same account survives).
- **MMR-3 (medium): a table took two pages of promise room.** It was
  promised but never marked backed, while its frame also lowered the
  takeable RAM. Fixed: `user_memory_backed(+1/-1)` in charge and uncharge.
  Test: the table test checks that the unbacked promises don't grow with
  the tables.
- **MMR-4 (low-medium): MM-1's `make_room` could give up with -ENOMEM.**
  This happened when every page was clean in the cache but written
  through a mapping (only the page tables knew); the old code wrote one
  back. Fixed: a page that turns out dirty while being evicted becomes the
  write-back candidate. Test: `making_room_writes_back_pages_dirty_only_in_a_mapping`
  (new `maptest write-shared` mode).
- **MMR-5 (low): `pmm_total_pages()` was read without an atomic load,**
  and its comment said "fixed after pmm_init" although the boot regions
  grow it once. Fixed: atomic store and load; the comment is corrected.
  No test: a formal race with no visible effect on x86.
- **MMR-6 (low): vmm.h said uncharge runs after the lock is dropped.** A
  failed walk gives tables back with the lock held. Fixed: the contract
  now says both may run under the lock and must not sleep, allocate or
  lock. Doc only.

The review also named tests that would not catch their bug. The reserve
and on-touch expectations had built in MMR-3's double count (fixed with
it). The MM-2 hook shows the order, not the old interleaving failing (kept
as it is: the mutation check panicked, so it does catch the old order).
`process_handle_fault`, not the full fault path, is what the table test
calls (the fault path's split on -ENOMEM/-EDQUOT is a two-line branch;
the init test covers it from ring 3).

## 2. src/sync, src/sched (28 December 2026)

Four fresh reviews (correctness, concurrency, security, maturity and speed)
that had not seen PLAN.md or docs/. The lead's read was targeted (the
futex, the spinlock, the restart path), not a full read. Each claim below
was checked against the code; verdicts as in section 1.

### High

- **K856, futex requeue onto itself loops with interrupts off.** All
  three bug-hunting reviews found it on their own. Confirmed: in
  `futex_requeue` a moved waiter goes to the tail of the same list with
  the same key and is met again; only the user's `requeue` count stops
  it. Any program can hold one CPU with interrupts off for minutes.
- **K857, a restarted futex wait can come back as SYS_SLEEP and panic the
  kernel.** Confirmed by reading: the restart is matched by address and
  stack only, rax comes from the user's saved context, and a WAIT_FOREVER
  deadline reaches `block_current`'s KASSERT with no queue.

### Medium

- K858 resource groups can be left by creating a new one (to verify).
- K859 a lowered priority isn't kept; root agents above NORMAL.
- K860 root agents set the clock; the zone change moves the RTC before
  saving and hides a failed save (confirmed by reading clock.c).
- K861 no per-account thread/process limits.
- K862 poll's global generation lets any program keep pollers awake.
- K863 one global wait lock; snapshots under it with interrupts off.

### Maturity and speed (design items)

K864 (fair spinlock), K865 (private futex fast path), K866 (interactivity:
EEVDF-like fairness, front-app boost), K867 (topology, affinity,
real-time class, priority inheritance). The reviews found the core sound:
the run-queue lock handed across the switch, the wake/on_cpu protocol,
the idle loop's check-then-halt, tickless arming, the mutex handoff, the
semaphore and rwsem, the futex relock after a requeue, the seqlocks.

### Low

K868 collects the small items (one batch).

### Wrong or harmless

- My own first read flagged `spinlock_timeout_parse` as never storing its
  value: wrong (my filter hid the line).
- Mutex owner ABA (concurrency review 5): harmless, needs another bug first.
- thread_set_priority against a steal: true but harmless (no queue weight
  goes wrong).



## 3. src/arch (29 December 2026)

Four fresh reviews (correctness, concurrency, security, maturity and
performance), none of which saw PLAN.md or docs/. Every claim checked
against the code; verdicts:

| Claim | Found by | Verdict | Action |
|---|---|---|---|
| x2APIC ICR WRMSR not serializing: a shootdown IPI can overtake its request and the requester panics | 3 of 4 | confirmed (SDM 11.12.3) | fixed: mfence; lfence (QEMU's TCG can't show the reorder; no test can fail without it here) |
| The panicking CPU halts itself on the next NMI (HPET watchdog, 1 s) | concurrency | confirmed | fixed: the owner ignores NMIs; test of the owner rule |
| An unclaimed NMI panics (back-to-back NMIs, platform NMIs) | correctness | confirmed | fixed: counted, let go unless SERR/IOCHK; test with a self-NMI |
| #DF with a ring-3 CS treated as the program's fault | correctness | confirmed (SDM 6.15) | fixed; no test (needs a real double fault) |
| Syscall frame mark 0x80 equals MSI vector 128 | correctness | confirmed (dynamic 64-239) | fixed: 0x100 and a static assert |
| Non-canonical RCX after syscall, iretq #GP after swapgs | security, correctness | true, unreachable today | K872 |
| No speculative-execution mitigations | security, maturity | confirmed | K870 (owner: MSRs) |
| MSRs written outside the list (PAT, TSC_ADJUST) | security, maturity | confirmed | K871 (owner) |
| Machine checks: CR4.MCE, no bank report, no CMCI, no microcode | maturity | confirmed | K873: CR4.MCE and the #MC bank report fixed (wip/debt51-b); bank clearing, CMCI, microcode need MSR writes (owner) |
| No I/O APIC | maturity | confirmed (no code in src) | K874 |
| Shootdown cost, PGE toggling, no PCID | maturity, concurrency | confirmed by reading; costs not measured | K875 |
| NMI nested on the IST stack after a fixed-up fault in an NMI panic | concurrency, correctness | true; with the owner fix the nested NMI returns, the outer frame may be overwritten (report only) | K876 |
| A starting CPU reads stale translations before joining online_mask | concurrency | plausible, not shown | K876 watch |
| Lower items (guards, CR4 bits, SYSENTER, fake vectors, xAPIC timeout, stale MSI, irq_register race, LINT1, EFI FPU, monitor line, sysret, MSI lock, polling, 64 CPUs) | various | true, low | K876 |

Server lens: K873 (machine-check reporting) and K874 (I/O APIC, interrupts
spread over CPUs) matter most for a server; the 64-CPU limit is in K876.

## 7. src/proc (29 December 2026)

Four fresh reviews (correctness, concurrency, security, maturity and
performance), none of which saw PLAN.md or docs/. Every claim was checked
against the code on wip/debt51 (42f966b); fixes on wip/audit-proc. Verdicts
(claims found by more than one review are listed once):

| Claim | Found by | Verdict | Action |
|---|---|---|---|
| PORT_RECEIVE's "can't tell the handle" -EFAULT path returns with the agent's `agent_map_lock` held: the agent's next open panics (recursive mutex), revocation hangs holding `control_mutex` | correctness, concurrency, security (critical) | confirmed | K960 fixed: one exit; KTEST agent_receive_that_cannot_tell_its_handle_gives_the_lock_back (agenttest losthold) |
| A left-but-not-dead thread switched in reads `p->space` while the exiter frees it (page-table use after free) | concurrency | confirmed (window of a few instructions, real under virtualisation) | K961 fixed: a left thread never loads its program's space |
| `display_lock` held across `copy_from_user` of the frame: a slow file-backed page delays Ctrl+Alt+Backspace | correctness (low), concurrency (medium) | confirmed | K962 fixed: rectangles read before the lock, pixels copied without sleeping, pages brought in with the lock dropped |
| Kernel prints into a full terminal wait uninterruptibly: the program can't be killed | concurrency | confirmed | K963 fixed: killable wait; the shell's end also wakes writers |
| Any desktop app may hand the screen's foreground to its own child, leaving Task Manager outside it | security (medium) | confirmed | K964 fixed: only the holder hands on the screen's foreground |
| Other accounts read a program's full command line, path and devaccess subject | security (medium) | confirmed | K965 fixed: hidden as the cwd is (root and the own account see them); PROCESS_LIST's names stay (decision below) |
| `use_slot_locked` KASSERTs a free entry | correctness (low) | confirmed, theoretical | K966 fixed: -EAGAIN |
| SIGNAL_SEND_THREAD with tid 0 reaches an unstarted thread; an abandoned thread's queued signals stay keyed by a freed pointer | concurrency (low) | confirmed | K967 fixed |
| A polite stop of an exiting program pins its zombie for the grace period | correctness, concurrency (low) | confirmed | K968 fixed |
| Any account may stop/play the legacy sound and read every account's recordings list | security (low) | confirmed | K969 fixed |
| SCHED_SUSPEND skips the foreground rule of signals and End | security (low) | confirmed | K970 fixed (resume stays open) |
| Port queues are uncharged kernel memory (about 2.4 MiB per process) | security (low) | confirmed | K971 fixed: counted per account and agent |
| An agent's shared memory has no sub-limit within its person's share | security (low) | confirmed (terminals and audio streams: not in an agent's calls, so not affected) | K972 fixed |
| process_report_threads prints with process_lock held, interrupts off | concurrency (low) | confirmed (diagnostic only) | K973 fixed: copied under the lock, printed after |
| Two concurrent hand-overs can lift the input barrier in the wrong order | concurrency (low) | confirmed | K974 fixed: decided by the holder now, as one step |
| su/sudo's "at the keyboard" holds for any terminal window, not only the one in front | security (low) | true | K975 (needs the desktop's window focus in the kernel) |
| With nobody logged in, power and volume calls are open to every account | security (low) | true but low: logout ends every program of the person (session.c end_all_programs), so only services and programs that ignored the end remain | K976 (fixed 30 December 2026: root and the login screen only) |
| The process table (256), threads (256/2048), handles (128, linear scan), spawn arguments (32 / 4 KiB) | maturity | confirmed | K977 |
| One global irq-off `process_lock`; linear process_find; kill(0/-1) O(N^2); wake-everyone joins, waits and pipes; ports: three copies, no call/reply | maturity, concurrency (low) | confirmed by reading; costs not measured | K978 |
| No process groups/sessions/job control, `#!`, exec, rusage, crash records, debugger, subreaper | maturity | confirmed | K979 |
| MEMORY_FIXED drops the old range before adding the new one (ENOMEM leaves a hole) | correctness (info) | true but harmless: POSIX allows it and Linux does the same | none |
| copy_from_user's K93 check and the copy are two steps | security (info) | true but harmless: only the program's own memory | none |
| An unprivileged parent may SIGKILL its SPAWN_AS child (sudo) | security (info) | true, intended | decision: kept - the person at the terminal can always stop what they started (Ctrl+C on sudo), as terminal job control does |

Decisions made for the owner (asleep; delegated): the screen's foreground
is passed on by its holder only (kosh, su and sudo on the screen's console
hold it when they hand it on, so nothing they do changes); terminals keep
their rule (the job's tree, inside one window). PROCESS_LIST keeps every
account's names, accounts and numbers (Task Manager shows the services;
Windows and `ps` show every program's name too); only the arguments, the
path and the working folder are the account's own. STATS_SUBJECT answers
"app:" and "bin:" for anyone (they name no more than the name) and refuses
another account's "path:". The legacy sound follows the volume's rule.
Queued messages are charged to the SENDER (who made the allocation; a
flood fills its own share, not the receiver's). An agent's shared memory
is a quarter of its person's share.

Server lens (K869): K977 (limits sized from RAM, a growable handle table)
and K978 (per-process locks, a pid index) matter most for a server; K979's
crash records and accounting next.

### Audit 7: the fresh review of wip/audit-proc (7f42817)

No in-session agent tool was available to start a separate reviewer, so
the review ran as the `/code-review` skill's forked reviewer on the commit
(it had not seen the plan). Its first run, on the wrong range, reviewed
wip/debt51's own 66ec552 instead; those two points are left to that
branch's owner (listed in the report).

| Claim | Verdict | Action | Test | Fails without the fix |
|---|---|---|---|---|
| One program can fill its account's whole queued-message share (128 ports x 64), and then every other program of the person (the desktop, transferk) gets -EAGAIN | true | a count per sending program: at most 1024 queued, and a reserve of 64 past a full share | one_program_cannot_fill_its_accounts_port_share_or_silence_the_rest | see CHANGELOG |
| K974's check still reads the holder and unbars in two steps, so a stale check can lift the barrier after a newer check kept it | true | the read, decision and unbar under one mutex | by reading (the interleaving can't be forced from a test) | - |


## 8. src/security, src/session (30 December 2026)

Four fresh reviews (correctness, security, maturity and performance,
concurrency), none of which saw PLAN.md or docs/. Every claim was checked
against the code on wip/audit-proc; fixes on wip/audit-sec. Claims found by
more than one review are listed once.

| Claim | Found by | Verdict | Action |
|---|---|---|---|
| PORT_RECEIVE's -EFAULT path keeps the agent's `agent_map_lock` (panic or a hung revocation) | concurrency (C1) | already fixed | K960 (audit 7) |
| An agent's programs resume each other with SCHED_RESUME: AGENT_PAUSE and Ctrl+Alt+Pause don't hold, while every view says PAUSED | security (H1) | confirmed, high | K980 fixed: the agent's pause is a hold of its own that only the agent's resume lifts |
| Logout's stop_screen reads the secure screen while the secure thread drops its last references (use after free) | correctness (M1), concurrency (C2) | confirmed | K983 fixed |
| The recovery slot ("\x01recovery") opens through the ordinary password path | correctness (LM1) | confirmed | K985 fixed: names with control bytes refused before the vault |
| A program started between agent_remove's stop and its removal outlives it; `spawn` turns STOPPED into ACTIVE outside control_mutex | correctness (L1), concurrency (C9) | confirmed | K982 fixed: the removal ends the agent's programs again after the mark (spawn's check under the process lock makes that complete) |
| The "lost" notices at the start of a log batch can push `used` past `size` | correctness (L2, L3) | true, not reachable today (16 KiB buffers) | K989 fixed |
| close_mappings compares a mapping with the live `fs->serial` | correctness (L4) | wrong | the page cache holds a vfs_file reference (the volume can't go under it) and the serial is the cache's futex name, not a mount number |
| exec_policy_allow trusts a place before it is saved | correctness (L5) | confirmed (root only) | K994 fixed |
| random_seed tells volumes apart by their struct pointer | correctness (L6), concurrency (C10) | true but harmless: only the seed's generation number suffers; a fix by mount serial was tried and taken out (a remount would reload the seed and count its credit twice) | K999 (by volume identity) |
| homes_session_begin writes `session_name` before homes_lock | correctness (L7) | confirmed | K996 fixed |
| LOGIN_LOGOUT reads `logged_in` outside state_lock; two managers both take over; session_desktop_unavailable's static buffer | correctness (L8) | first two confirmed, the buffer true but harmless (the same bytes) | K996 fixed |
| session_unlock isn't re-checked after the slow password check; count_failure without its lock | correctness (L9), concurrency (C8) | confirmed | K984 fixed |
| An account deleted, made or given a password during `homes release` comes back at the next login | security (M1) | confirmed | K986 fixed: -EROFS while released |
| Typed login names go verbatim into the security and kernel logs | security (L1) | confirmed | K987 fixed: "(unknown name)" unless root or a slot on the volume |
| AGENT_ASK folder paths accept invisible and direction characters | security (L2) | confirmed | K988 fixed |
| The lock and login screens' only brute-force brake is a wait capped at 30-60 s | security (L3), maturity (7) | true, by the owner's rule S10 ("never locked out") | kept; K997 (2) proposes a longer cap after many failures for the owner |
| A FAT32 stick inserted at the login screen (no encrypted homes) becomes the accounts store | security (L4) | true (physical access) | K998 (3) |
| Microphone and camera consent per /bin program and per path | security (L5), maturity (6) | true | K998 (2) |
| Key slots survive where the code can't reach them; the volume key never changes | security (L6), maturity (4) | true | K997 (4) |
| The grant-expiry thread can miss a kick (a new timed grant waits for the stale end, for ever if none) | concurrency (C3) | confirmed (fixed the same way on wip/debt51 in 6454d4b at the same time; merged, one fix kept) | K981 fixed (plus the clock read once) |
| Standard handles handed to a new program escape a revocation between take and install | concurrency (C4) | confirmed | K990 fixed |
| The stop key waits on control_mutex, which a revocation holds while it waits on an agent's agent_map_lock | concurrency (C5) | confirmed | K991 fixed: pause_mutex |
| A home's delete runs under homes_lock (every login and SYS_SESSION waits) | concurrency (C6) | confirmed | K992 fixed: renamed aside under the lock, deleted after |
| `homes setup` holds work_lock for the whole copy: every password check waits | concurrency (C7) | confirmed | K993 fixed: checks go on without the vault during a setup; vault_get_status still waits (K999) |
| The security service's waits can miss a kick | concurrency (C10) | true but harmless (5 s poll) | K999 |
| LOGIN_TRY's `pending` checked before the slow check | concurrency (C10) | true but harmless: both creds verified, the caller is the trusted login screen | none |
| apps_commit holds apps_mutex across the store write and the staging delete | concurrency (C10), maturity (12) | true (root only) | K999 |
| device_access re-reads an unreadable store on every call | concurrency (C10) | true | K999 |
| vault_test_forget reads `volume` before crypt_close | concurrency (C10) | true, test path only | none |
| No groups or roles; no MFA; one seat, no remote login; the audit trail stays on the box | maturity (1, 7, 8, 9) | confirmed (design gaps) | K995 |
| 4-character passwords, 30k-round account hashes; no TPM or unattended unlock | maturity (2, 3) | confirmed | K997 |
| Files are open to every app of the person | maturity (5) | confirmed | K998 (1) |
| agents_lock twice per check, the work_lock across the first login's KDF, the app start's re-hash under apps_mutex, the store's single request and whole-file rewrite, refusals not coalesced, the secure thread's 5 Hz wake, no package signatures | maturity (10-16) | confirmed by reading; not measured | K999 |

Decisions made for the owner (asleep; delegated): the agent's pause is
the kernel's hold, not the program's suspended flag (a person's or agent's
SCHED_RESUME no longer lifts it; Task Manager shows both as suspended).
Account changes during `homes release` are refused (-EROFS), not queued:
a queued revocation that fails later is a silent one. The owner's S10 rule
is kept for the lock screen (a longer cap is proposed in K997). A home that
can't be moved aside is deleted in place as before (FAT keeps files open
by name). The password-policy and KDF upgrade (K997) is its own step:
accountk's store, its self-tests and the forced-change flow move together.

Server lens (K869): K995 (groups and an admin role, MFA, remote login, logs
shipped off the box) and K997 (3) (TPM-sealed unattended unlock, a system
data volume that doesn't lock at logout) are the blockers for a headless
server; K999's store limits next.

### Audit 8: the fresh review of wip/audit-sec

No in-session agent tool was available to start a separate reviewer, so
the review ran as the `/code-review` skill's forked reviewer (high effort)
on origin/wip/audit-proc..039947c; it had not seen the plan.

| Claim | Verdict | Action | Test | Fails without the fix |
|---|---|---|---|---|
| With the pause off control_mutex (K991), a stop and the owner's new start during a pause's walk leave an ACTIVE agent with a program held for ever (its resume answers "not paused") | true (K991 made it possible) | process_set_agent_held holds only while the agent reads PAUSED, under the process lock, as spawn decides | agent_pause_holds_against_sched_resume (a late hold on an active agent: -EALREADY, not held) | yes |
| account_change_password answers -EROFS before the old password is checked; LOGIN_CHANGE's unsaved_change takes -EROFS as "saved failed after the check" and logs root in: any old password logged a must-change root in while the homes were released | true, important (introduced by K986) | the old password is checked first while released; -EROFS only after it | homes_release_lets_the_encrypted_disk_be_repartitioned (an unknown name's change: -EACCES, not -EROFS) | yes |
| agent_stop and agent_remove still take control_mutex, which a revocation holds while it waits on an agent's agent_map_lock | true, older than this branch | agent_stop takes pause_mutex instead (K991); agent_remove's own registry step keeps control_mutex after its stop has ended the programs (K999) | agent_pause_never_waits_on_a_lock_the_agent_holds (the stop completes while the revocation waits) | yes |

## 9. src/block, src/fs (30 December 2026)

Four fresh reviews (correctness on hostile disks, security, concurrency
and crash ordering, maturity and performance), none of which saw PLAN.md
or docs/. Every claim was checked against the code on wip/audit-proc;
fixes on wip/audit-fs. Verdicts (claims found by more than one review are
listed once):

| Claim | Found by | Verdict | Action |
|---|---|---|---|
| An ext4 journal replay may write a superblock with another block or inode size; the volume is read again with it while its buffers keep the first sizes (heap overflow up to 63 KiB) | correctness A (high) | confirmed | K1000 fixed: the shape must not change; KTEST ext4_journal_replay_that_changes_the_inode_size_is_refused, fuzzer seed |
| remove_inline_attribute walks the in-inode attribute entries unchecked: ~270 bytes written past the inode buffer | correctness B (high) | confirmed | K1001 fixed: every entry checked before anything changes; KTEST ext4_inline_attribute_removal_checks_every_entry |
| ext4_meta_write's read-error path ignores the transaction index rebuild's failure (dangling pointer) | correctness C (low) | confirmed (needs an allocation failure there) | K1006 fixed: read first, then join; by reading |
| The ext4 allocator trusts the bitmaps (no system zone); a linked free inode is reused | correctness D (medium) | confirmed | K1002 fixed: system zone, linked inodes refused; KTEST ext4_bitmap_offering_metadata_fails_the_volume |
| FAT find_free_slots leaves stale entries after a run over the end marker | correctness E (low) | confirmed | K1007 fixed; KTEST fat_new_name_over_the_end_marker_keeps_stale_entries_hidden |
| ramfs destroy_tree recurses once per level; renames build any depth: the unmount overflows the kernel stack | correctness F (medium) | confirmed | K1003 fixed: iterative; KTEST ramfs_unmount_frees_a_tree_deeper_than_the_stack |
| ext4 extent truncate trusts the rightmost leaf's order | correctness G (low) | confirmed; cross-links into another file's data remain for the checker | K1009 fixed: order checked, damage fails the volume; the zone refuses metadata frees |
| One 256-entry write-access table for the machine: one account stops every save and every app start | security F1 (high), concurrency F1 (high), maturity 8 | confirmed | K1004 fixed: entries made as needed; KTEST files_open_for_writing_have_no_shared_limit_to_fill |
| No reserve on the FAT32 system disk | security F2 (medium) | confirmed | K1011 fixed: 1% (2-64 MiB) for root and services; KTEST fat_system_disk_keeps_its_last_clusters_for_root |
| /tmp and /dev/shm have no size limit | security F3 (medium) | confirmed | K1012 fixed: half the RAM, a quarter per account; KTEST ramfs_one_account_takes_only_its_share |
| Files always created 0644: a window before chmod | security F4 (medium) | confirmed | K1013 fixed: FILE_PRIVATE; KTEST private_creation_and_planted_files_in_tmp |
| Permission checks fail open on a driver's stat error | security F5 (medium) | confirmed | K1005 fixed: fail closed; KTEST open_refuses_when_the_rights_cant_be_read |
| Agents eject and mount drives and read every volume's serial and plug | security F6, F7 (low) | confirmed | K1010 fixed; KTEST agent_volume_serial_needs_a_grant_covering_the_place |
| No protected regular files in sticky folders | security F8 (low) | confirmed | K1014 fixed; KTEST private_creation_and_planted_files_in_tmp |
| Removable FAT/exFAT volumes are 0755 for the logged-in person | security F9 (low) | true | K1016 (a) |
| Moving a folder needs no write right on the folder itself | security F10 (low) | confirmed | K1015 fixed; KTEST moving_someone_elses_folder_needs_write_on_it |
| One machine-wide file-lock count | security F11 (low) | true | K1016 (b) |
| FAT truncate to 0 frees the clusters with the old entry still on the disk | concurrency F2 (medium) | confirmed | K1008 fixed: barrier; power-cut operation "overwrite" |
| FAT mkdir: the folder's zeroed cluster not ordered before its entry | concurrency F3 (medium) | confirmed | K1008 fixed; power-cut operation "mkdir2" (a folder made over old entry-like bytes) |
| fs->lock held across ext4 commits and FAT's settling syncs (latency) | concurrency F4 (medium/low) | true | K1017 (needs the lock split; not contained) |
| exFAT delete and shrink free clusters without a barrier (and mkdir) | concurrency F5 (low) | confirmed | K1008 fixed; the power-cut operations run on exFAT too |
| sync_mounted walks the mount table by index without the lock: an unmount skips a volume | concurrency F6 (low) | confirmed | K1016 (c) fixed: a removal restarts the walk; by reading |
| A direct block write leaves a block cached and dirtied meanwhile with stale sectors | concurrency F7 (low) | true but not reachable (only the encrypted volume writes direct, to a range nothing caches) | K1016 (d) |
| An in-place ext4 write failing after the commit leaves a mixed cache view | concurrency F8 (low) | true (the volume is read-only by then; the next mount replays) | K1016 (e) |
| No dentry/inode cache: O(depth^2) lookups; one mutex per volume; FILE_PATH_MAX 256; one entry per listing call | maturity 1-3, 9 | confirmed by reading; not measured | K1017 |
| Synchronous block layer, fixed read-ahead; fsync commits the volume and flushes the disk twice; no dirty limits; 64 MiB block cache with double caching; no TRIM; encrypted writes serial | maturity 4-7, 10, 14 | confirmed by reading | K1018 |
| No change notification, fallocate, xattrs, quotas, delayed allocation, snapshots, scrub, mount options | maturity 11-13, 15 | confirmed | K1019 |

None wrong: the reviews were right on every point checked (two were
narrower than stated: F7 can't be reached today, and G's cross-links
need the checker rather than the truncate).

Decisions made for the owner (asleep; delegated):
- The FAT32 system disk keeps 1% of its clusters (at least 2 MiB, at most
  64 MiB, never more than an eighth) for root and the service accounts;
  agents never use it, whoever their person is. Linux's ext4 keeps 5% for
  root; 1% is enough for the store and the logs and costs a person little.
- /tmp and /dev/shm hold at most half the RAM each (Linux's tmpfs
  default), one account other than root a quarter of the RAM and half the
  inodes. A RAM home (no disk) is not limited this way.
- The write-access table has no per-account cap: each entry stands for an
  open handle or a running program, and those already have per-account
  limits (K977). A cap here would only add a second, smaller wall.
- FILE_PRIVATE is an app interface addition (bit 12, outside the frozen
  FILE_OPEN_FLAGS mask); on FAT and exFAT the place decides the rights, so
  it changes nothing there.
- Protected regular files apply to root too (Linux's protected_regular=1
  does the same): root's careless open in /tmp is exactly what it guards.
- Agents may not eject or mount drives (no grant kind covers drives; the
  person does it in Files), and get no serial or plug numbers.

Server lens (K869): K1017 (the per-volume lock and the lookup cost) is
the first wall a file or build server hits, then K1018's fsync and
write-back, then K1019's quotas and change notification.

### Audit 9: the fresh review of wip/audit-fs

No in-session agent tool was available to start a separate reviewer, so
the review ran as the `/code-review` skill's forked reviewer (high effort)
on origin/wip/audit-proc..wip/audit-fs; it had not seen the plan.

| Claim | Verdict | Action | Test |
|---|---|---|---|
| A grow whose step committed ends as "failed", without its checkpoint and backups, when the system zone can't be rebuilt (no memory) | true | the old zone kept with a warning; the grow goes on | by reading (needs an allocation failure at that point) |
| The replay check compares the journal's inode number, not inode 8's map: a hostile log could move the journal | true, older than this audit | K1016 (f) | - |
| ramfs charges a file's pages to its owner, not to whoever writes them; chown moves charges past a limit | true but intended: quotas charge the owner (as Linux's); a file anyone may write is its owner's choice; chown is root's | none | - |
| Only 64 accounts could hold things in one ramfs; the 65th was refused outright | true | the records grow (16, doubled, up to 4096) | ramfs_many_accounts_each_keep_their_share (fails with a fixed 64: kept 64 of 100) |

## 10-12. src/drivers, src/net, src/input (30 December 2026)

Eight fresh reviews, none of which saw PLAN.md or docs/: four by area
(storage, USB and camera; network cards, Wi-Fi and audio; ACPI, PCI,
IOMMU, power, sensors and clocks; input and the kernel console), two for
the network stack (correctness and concurrency; security, maturity and
speed), and two across all drivers (interrupts, locks and DMA; hostile
devices, radios and images end to end). Each also covered the owner's
full audit standard (28 December): a maturity grade per feature, power
and idle cost, architecture, missing capabilities, the human-AI
partnership, and the baseline to measure for every speed claim. Every
claim below was checked against the code on Development d768026 (wip/
int-851); fixes on wip/audit-drv. The reviewers' full reports are kept
with the audit's working notes; their maturity tables are summarised in
FEATURE_COMPLETENESS.md and their power findings in PERFORMANCE.md.

No review found a way for a hostile device, radio, network peer or disk
image to corrupt or leak kernel memory, hang the kernel or pass a
permission: every device-reported length is bounded, short replies are
zero-filled, key reinstallation is refused twice, A-MSDU and fragments
are dropped.

| Claim | Found by | Verdict | Action |
|---|---|---|---|
| The watchdog round calls nvme_describe (disk lock, 60 s admin limit, reset on failure); a stalled SSD stops the rounds and the HPET NMI watchdog resets a release kernel at 60 s | storage 1 (high), concurrency 1 (high) | confirmed (the Legion's watchdog is armed) | K1049 |
| ACPICA's internal mutexes are binary semaphores; acpi_os.c cuts every FOREVER wait at 30 s and AcpiExEnterInterpreter runs on after a failed acquire | platform 1 (high) | confirmed | K1053 |
| The NVMe health query holds the I/O lock with a 60 s limit and counts its failure against the reset budget | storage 4 (medium) | confirmed | K1049 |
| No driver registers iommu_on_stop: a quarantined device is noticed only by its own time-outs | concurrency 2 (medium) | confirmed | K1050 |
| AHCI has no gone/dead state: a removed disk costs ~25 s per request, for ever, and slows shutdown | storage 3 (medium) | confirmed by reading | K1051 |
| The NMI watchdog's reset calls only acpi_reset, which does nothing without a FADT reset port | concurrency 3 (low) | confirmed | K1052 |
| The GPE storm switch-off (AcpiSetGpe DISABLE) is undone by ACPICA's conditional enable after the next method | platform 2 (medium) | confirmed (EnableMask stays) | K1054 |
| Every display-class device stays in IOMMU pass-through, the driverless NVIDIA GPU too | platform 3 (medium) | confirmed; on the Legion too (Helium-851: "1 display device(s) keep reaching all memory" counts only translating units, so it is the NVIDIA 01:00.0) | K1055 |
| AML port I/O reaches 0xCF8-0xCFF and 0x70-0x71 without config_lock/cmos_lock (ACPICA's own list applies only for _OSI Windows XP) | platform 4 (medium) | confirmed; the Legion's tables decide the real impact | K1056 |
| PCI RTL8169/8110 rings may be placed above 4 GiB without 64-bit DMA | net-audio 2 (medium) | confirmed in code (not the Legion's 8168H) | K1057 |
| iwl has no stalled-TX watchdog; iwl_txq_reclaim accepts any ssn | net-audio 1 (medium), 3 (low) | confirmed | K1058 |
| A closing-first program runs out of sockets at ~4 connections/s (TIME_WAIT keeps the account charge and a table slot 60 s) | net-correctness 1, net-security 5 (medium) | confirmed | K1059 |
| A SYN onto TIME_WAIT is challenged and the peer's RST ignored: port reuse blocked 60 s | net-correctness 2 (medium) | confirmed | K1060 |
| No per-account share of socket memory and the socket table | net-security 4 (medium) | confirmed | K1061 |
| One global sequential IPv4 ID (and a second plain counter in net.c) | net-security 6 (medium) | confirmed | K1062 |
| After an address change clears the ARP cache, the first claim for the gateway sticks and the real router is refused as the impostor | net-security 1 (medium) | confirmed | K1063 |
| NET_WIFI_STATUS/SCAN/RESULTS/KNOWN have no permission check (saved networks, nearby BSSIDs: location) | net-security 3 (medium) | confirmed | K1064 |
| A forged deauth or an impostor AP with the same name is reported as a wrong password and stops retries | net-security 2, hostile F1 (medium) | confirmed | K1065 |
| A background job on the text console counts as foreground and can read the shell's lines; a blocked reader is not re-checked when the foreground moves | input 2 (medium) | confirmed (the sudo race by reading) | K1066 |
| Console output (polled serial, whole-window copies, parked-text drain from interrupts) under the console lock with interrupts off | input 1 (medium) | true; size to be measured | K1067 |
| One network lock held with interrupts off across copies up to 64 KiB/512 KiB, a linear lookup and an HMAC per SYN | net-correctness 3 (medium) | true; size to be measured | K1068 |
| USB mass-storage reset recovery leaves the data toggle out of step for endpoints that were not halted | storage 2 (medium) | plausible (spec-based); needs hardware | K1069 (a) |
| hpet_nmi_handle's static state assumes the boot CPU; a narrow race could judge a false reset | platform 6 (medium) | plausible | K1069 (b) |
| AML PCI_Config above offset 255 refused (no ECAM); may break the dGPU's _OFF | platform 5 (medium) | hypothesis; Legion tables decide | K1069 (c) |
| Of the drivers' lows, fixed on wip/debt54-b with tests: RTL probe failure frees rings without stopping DMA (now: reset, bus mastering off and read back, else the rings are kept); USB re-enumeration unlimited (now: 8 re-plugs in 60 s, then the port rests until still for 15 s); PM1 power-off without read-modify-write (now as ACPICA: SCI_EN and the other bits kept); 4 KiB on the stack in stop_and_tell (now one driver at a time, no list; thread context only); failed interrupt-entry flush ignored (now: entry retired, map fails with -EIO, unit taken for failed) | all | true (low), fixed | K1070 (in part) |
| The lows: xHCI lock across 20 s disk waits; AHCI legacy IRQ only; 5 ms drain after a bulk time-out; HDA 20 ms verb time-out and one-way mode switch; jack verbs under audio.lock; RF-kill only logged; RTL probe failure frees rings without stopping DMA; bench loop without limit; chord during auto-repeat hides a release; one key state for all keyboards; relative motion lost at the edge; console escapes erase kernel messages; SYS_INPUT_STATE root exception without agent check; PS/2 stuck verdict permanent; accept failure sends FIN not RST; connect success during a half-open simultaneous open; connections not ended when the address goes; path MTU never raised, MSS down to 76; mixed atomic counters; four reassembly slots; netk's shared 16-slot queue; strict outgoing mode only for apps; agents' incoming judged at accept; buffer_writable writes stale bytes back; one group key kept; forged beacons overwrite the joined AP's entry; USB re-enumeration unlimited; a new keyboard trusted at once (recommendation); IOMMU failed unit leaves freed pages mapped; failed interrupt-entry flush ignored; ACPICA table mappings unchecked; MMIO map per access; global CAS per clock read; PM1 power-off without read-modify-write; MSI global lock; 4 KiB on the stack in stop_and_tell | all | true (low); SYS_INPUT_STATE's: true but harmless (the agent call gate refuses the call first, and no agent has root's uid) | K1070 (drivers), K1071 (net; fixed 30 December 2026: the accept reset, the simultaneous-open connect, connections ended when their address goes, the path MTU floor and raise, forged beacons for the joined AP), K1072 (input: the chord release, relative motion at the edge, console escapes and the PS/2 verdict fixed with tests, 30 December 2026) |
| Of the lows, fixed on wip/fix853-d (31 December 2026) with tests, each mutation-checked: the bench loop (a 2 s limit); the IOMMU failed unit (tables cleared, pages kept, a failed IOTLB flush fails the unit); ACPICA table mappings (kernel memory refused); the 5 ms drain (only an event naming the transfer's own TRBs ends it); mixed atomic counters (all _Atomic); four reassembly slots (eight, two per sender); netk's queue (12 for DHCP, 4 kept for EAPOL); agents' incoming (judged at the SYN); buffer_writable (an atomic no-change write); the HPET entry replacement (K1080, flushed before the free); the boot log's processor count (K1076); AHCI hot-plug (K1078). The MMIO map per access: true but mostly harmless since K281 | all | true (low), fixed | K1070, K1071, K1076, K1078, K1080; the rest K1190-K1199 |
| The UVC picture_bytes overflow | hostile (withdrawn) | wrong: width and height are capped at 4096 first (uvc.c:305) | none |

## 13. src/shell, src/test (30-31 December 2026)

Four fresh reviews (correctness, concurrency, security, maturity), each
given the owner's full audit standard (docs/audit/OWNER_AUDIT_COMMAND.md)
word for word: 95 findings, 14 of them high. The owner chose (30 December
2026): terminals run kosh, and fix now the shutdown safety, recover and
image. Every claim was checked against the code on wip/int-853; fixes on
wip/audit13-a/b/c and wip/fix853-a/c, then three more fresh reviews of all
the fixes together (31 December 2026) with their confirmed points fixed on
wip/fix853-h/i/j. Every fix has a KTEST or host test that fails without it
(mutation-checked). QEMU only; the Legion checks are in PLAN.md.

| Claim | Found by | Verdict | Action |
|---|---|---|---|
| A terminal window runs the ring-0 kernel shell; a NULL-parent spawn skips the root-task check | security 1-2 (high), maturity F1 | confirmed | K12 done: terminals start /bin/kosh as the opener's child (process_spawn_terminal_shell), CONSOLE_MODE_GIVE_BACK (v1.6), K1081 |
| Shutdown: power_from_console without a claim, phases without deadlines, disks cut under fsck/image/recover, spawns during the save, two threads reaping one job | correctness (high), concurrency (high) | confirmed | the shutdown state machine (power.c, docs/POWER.md), K1100-K1109 |
| recover opens .part following links; image writes beside the source | security (high), correctness | confirmed | K1120-K1125; image's own files by no-follow lookups (K1213) |
| The harness: no-match selection green, no per-test limit, knobs and hooks left armed, wait_for_disks leaks, global power-cut state, app_install leaks | correctness F5-F8/F16-F19, concurrency F7-F8/F14-F15, maturity F14 | confirmed | K1170 (watchdog, ktest_leftovers_check, KSKIP, per-disk cuts); K1171-K1175 |
| su/sudo/run-as/kill/clock/vault/disk jobs not in the security log | security 5, maturity F28 | confirmed | SECURITY_EVENT_ADMIN (K1180); secrets redacted, long lines cut with a hash, C1 escaped (review r3) |
| rm -r crosses mounts, no preserve-root; ls prints raw control bytes; recovery key and passwords on serial or the command line; cp/mv/echo > truncate in place; fsck's NVMe rule by volume type; format past diskman and onto a swapped disk; crash and battery simulate in release | security 7-13, correctness F4/F7/F11-F12/F22-F23, maturity F13/F20/F23 | confirmed | K1180-K1183; review r3: real paths, no crossing in the walk, bind sources, private temporaries, CONSOLE_WRITE_SCREEN_ONLY and DISK_PLUG (v1.6) |
| format leaves the GPT backup header | maturity | wrong: ptable_new's wipe_old zeroes both copies (now tested) | none |
| Account enumeration; the shell's copy of the process rules; resize/grow | security 10, 14, correctness F24 | true but harmless | K1185, K1187 |
| fsck FAT repair trusts copy 0; rescue reset trusts "no vault now"; test setters linked in production files | correctness F13, security 15, security 11 | confirmed, later | K1181, K1186, K1184 |
| Fresh review r1: switch-off unwatched (and the HPET NMI watchdog resets a halted machine), fsck repair not stopping, image through a link, restart beating an urgent switch-off | review r1 (medium, low) | confirmed | K1210-K1215; lows K1216-K1218 |
| Fresh review r2: a refused hot-plugged SATA disk never retried, a reset command sent unchecked, TIME_WAIT ended before the agent check, SYN refusals unrecorded, dma_unmap_phys reuse, HPA growth taken for a new disk | review r2 (medium, low) | confirmed | fixed on wip/fix853-h; K1200, K1201 |
| Fresh review r3: passwords via sudo in the security log, the recovery key on serial through /bin/homes, rm through links and bind sources, world-readable copy temporaries | review r3 (2 high, medium) | confirmed | fixed on wip/fix853-j; K1220 (scrollback), K1221 |
| Full make test (31 December 2026): the PS/2 recovery thread's back-off was a plain sleep of up to 16 s, so a back-off left from an earlier episode held back the next episode's first look (no-AML run); the USB fuzzer's stand-ins lacked five functions the new code calls | full make test | confirmed | the back-off is a wait a new episode cuts short (ps2_a_new_episode_does_not_wait_out_an_old_back_off, mutation-checked); stand-ins added |

## 15. user/kui, user/wm, user/look, user/gfx, user/programs/desktop (31 December 2026)

Four fresh reviews: kui (12 findings, 4 medium), wm and gfx (12, 3
medium), the desktop (15, 1 high, 3 medium), and one across them (16, 1
high, 7 medium). Every claim was checked against the code; the verdicts
are in PLAN.md's done rows K1340 (kui), K1354 (the desktop's trust
boundary) and the K1360 group (pictures and the main loop).

Bugs fixed, each with a test that fails without its fix:
- A password box with no name gave the password to the meaning tree and
  the inspector (kui F1). Undo merged an agent's typing into the person's
  step (F3); an agent's timers and posts were marked as the program's (F11).
- WM_LOCK was taken from any program; agents' requests to the desktop were
  not checked against `sender_agent`; one program could fill every client
  place; any program could close or minimize system windows; titles and
  tray texts were drawn unfiltered; key releases were dropped on a full
  backlog.
- A 5.7 KB JPEG made the thumbnailer allocate 3.1 GB; a side over 16384
  wrote through a null pointer; the image fuzzer was not in `make test`.
  `gfx_image_save` overwrote in place (now a safe save).
- The wallpaper was decoded and settings were saved on the desktop's main
  thread; the idle desktop woke 24 times in 10 s (now 10).
- The islands' redraw rects were 14 px short on each side
  (`gfx_rect_inset` with a negative value shrinks), so an island's edge
  was cut off and an expired island stayed on screen (K1390; found by the
  owner on the Legion; the golden images drew whole frames and missed it,
  so the scene test now checks per-frame redraws against a full repaint).

Risks left open:
- No trusted path for the root password (r3 F1, high): owner's decision,
  the prompt moves to the secure screen (K1400, in progress).
- Shutdown does not ask windows about unsaved work (r3 F2) and every kui
  app ends when the desktop restarts (r4 X1): each its own step.
- Debt: K1341-K1344 (kui), K1350-K1353 (desktop), K1360-K1364 (pictures in
  a sandbox, file work on the main thread, polls, saves).

## 16. The services and the shell (31 December 2026 - 1 January 2027)

Four fresh reviews: the core services (initk, sessionk, accountk, diskk,
keepfiles; 1 high, 5 medium), the trust surfaces (portalk, login; 1
high, 1 medium), Transfers (7 medium) and kosh with the commands (1
high, 5 medium), plus about 40 lows. Every claim was checked against the
code; the verdicts are in PLAN.md's rows K1430-K1459. A fresh review of
all the fixes (K1530) found 1 medium and 5 lows, all confirmed.

Bugs fixed, each with a test that fails without its fix:
- One oversized message to "init" wedged process 1 at 100 % CPU; agents
  could stop services with the person's or root's rights through initk.
- The kernel's out-of-memory kill of the desktop read as a logout and
  ended the session; initk never retried a refused power-off.
- A disk rule for one serial gave rights [all] withheld; rules can now
  name a disk's full identity, and leave-outs follow [all].
- Passwords: 200 000 PBKDF2 rounds with an upgrade at login; new
  passwords need 8 characters and no common password.
- AltGr could not be typed on the login, lock or root screens; the
  secure screen is started only from the boot image.
- The engine's copies and cross-volume cp/mv made private files
  world-readable; delete jobs and self-paused jobs waited for ever;
  agents could take every transferk slot and list every job.
- `mv` across volumes deleted the destination when the source stayed;
  write errors on redirected output were swallowed; `mkdir -p` could
  succeed without making anything; JSON previews were invalid; the
  recovery key went to the serial log.
- From the fix review: a message with attachments could get a limited
  service ended; hostile names could fake lines in command output.

Risks left open:
- No service has limits yet: each needs a figure measured on the Legion
  (K1529).
- initk replies as process 1 to any port a request carries (K1532); the
  foreground check is made when initk reads a power request (K1531).
- Debt: the open parts of K1433-K1459, K1540 (a test for K1440's L14).

## 17. The system apps, and the outside kernel reviews (1 January 2027)

Four fresh reviews of the system apps (Settings, Task Manager, System
Monitor, the tools: search, terminal, disks, transfers, vkeyboard,
magnifier, snip) and two fresh reviews of the fixes. The verdicts are in
PLAN.md's rows K1601-K1706.

Bugs fixed, each with a test that fails without its fix:
- Agents: Search let an agent choose what to list and widen the index;
  Task Manager's Add a startup app and Run new task acted on an agent's
  queued text; an agent's program started by AGENT_SPAWN took its parent's
  redirected standard handles (K1704).
- Files: the kernel's `.search` rule compared spellings, so FAT's 8.3 alias
  got past it (K1691); handle checks judged a moved or replaced file at the
  path it was opened at (K1705); a second name (a link) to a file in a
  private folder is refused for everyone (K1706).
- Apps: the Magnifier could not turn back on; the terminal cut pastes past
  1 KB and passed their control characters to the shell; Transfers' buttons
  were not bound to their job; Disks closed a dialog on one failed read.

The owner's outside reviews of the kernel folders, each claim checked:
- Bugs confirmed and fixed with tests: BLOCK-01 (crypt_close ignored a
  refused flush; now it retries, closes and says CRYPT_CLOSED_UNFLUSHED,
  K1747), kernel.c's boot worker run inline and unbounded when no thread
  could be made (K1763), MM-01 (the compressed pool's 8-bit generation
  gave back a freed handle after 256 reuses; now 19 bits and retired at
  the top, K1771), SYNC-01 (a spinlock ticket drawn before the slow path
  turned interrupts off, reopening the cross-lock deadlock for a few
  instructions, K1791), ARCH-01/05 (irq_restore, the xAPIC ICR wait,
  K1732/K1733).
- Wrong or already done: SCHED-01, PROC-06, PROC-07, SEC-01, the input
  review's phantom release.
- Written down: the rest, mostly test campaigns (K1740-K1794).

