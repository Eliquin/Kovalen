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
