# Kernel benchmarks: measuring before and after

Kovalen measures its speed the same way it checks its correctness: in the
booted kernel, from the command line of a test ISO, with results a script
can compare. The owner's rule (December 2026): **every folder's hardening
pass starts by building its benchmark suite**, so that every change after
it - in the pass or years later - says with numbers whether it made things
better, worse, or no different, and whether a change is needed at all.

## Running

```bash
make bench KBENCH=mm BENCH_NAME=before      # suites whose name has "mm"
# ... change the code ...
make bench KBENCH=mm BENCH_NAME=after
tools/bench_compare.py build/bench/before.txt build/bench/after.txt
```

- `KBENCH` picks suites by name, like `KTEST` picks tests (empty: all;
  `KBENCH=mm,net`: either).
- `BENCH_REPEAT=N` runs them N times in one boot; separate boots (several
  `make bench` with different names) also catch boot-to-boot noise, and
  `bench_compare.py --old a.txt b.txt --new c.txt d.txt` combines them.
- The machine is fixed: QEMU with 4 processors and 1 GiB (`BENCH_SMP`,
  `BENCH_MEM` change it). Each result file starts with what it was
  measured on; the compare tool warns when two files differ there.
- `BENCH_NAME` defaults to the commit (with `-dirty`) and the suites.
- Results go to `build/bench/NAME.txt`. They are not committed (build
  output); numbers that matter are quoted in the commit message and in
  PLAN.md, with the files' headers.

## What the numbers are

Each result is one line (`src/test/kbench.h` has the details):

| Kind | Line | Judged on |
|---|---|---|
| time per operation | `KBENCH mm.pmm/alloc_free_page ns_per_op median=… p10=… p90=… min=…` | the median; noise = half the p10-p90 spread |
| latency of single operations | `KBENCH mm.pmm/run_256_search_fragmented ns latency p50=… p99=… p999=… max=…` | p50 and p99 (max shown) |
| throughput of several threads | `KBENCH mm.parallel/kmalloc_64_4_threads ops_per_s median=… min=… max=…` | the median; noise = half of max - min |
| a plain value | `KBENCH suite/label unit value=…` | not judged; the change is shown |

`bench_compare.py` calls a change **better** or **worse** only when it is
larger than the noise of both sides (and never below 3 %, `--floor`);
otherwise **same**. `--fail-on-worse` makes it exit 1, for scripts.

**QEMU is not the Legion.** Without KVM, QEMU emulates every instruction:
absolute numbers are many times slower than the real processor, and
relative costs differ (a TLB shootdown, an interrupt). The numbers are for
comparing two versions of the code on the same machine. Before a claim
about the Legion, the same suites run there.

## Writing a suite

A `*_bench.c` file next to the code, with `KBENCH(folder_part)` suites
(`mm_pmm` is reported as `mm.pmm`). A suite measures the operations the
folder's users really do, its worst cases (with `kbench_latency`), and its
behaviour on several processors (`kbench_parallel`); it leaves memory and
every other state as it found them, and calls `kbench_fail` when it can't
measure what it means to (the run then fails). The runner checks the
page allocator and the heap afterwards, as the test runner does.

## The suites

| Suite | File | Measures |
|---|---|---|
| `mm.pmm` | `src/mm/mm_bench.c` | one page, a zeroed page, runs of 8-256 pages; in fragmented memory a run and its worst-case search (interrupts off), single pages filling holes |
| `mm.kheap` | | every slab class, large blocks kept for reuse and mapped ones, a burst of 256, `krealloc` growing to 64 KiB |
| `mm.vmm` | | kernel blocks of 1 and 16 pages (with their TLB shootdown), a user page mapped and unmapped, a lookup, an address space made and destroyed |
| `mm.dma` | | a coherent buffer of 4 and 64 KiB |
| `mm.parallel` | | the heap, the page allocator and kernel blocks from 1, 2 and 4 threads |
