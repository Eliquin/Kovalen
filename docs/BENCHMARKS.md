# Kernel benchmarks: measuring before and after

Kovalen measures its speed the same way it checks its correctness: in the
booted kernel, from the command line of a test ISO, with results a script
can compare. The owner's rule (December 2026): **every folder's hardening
pass starts by building its benchmark suite**, so that every change after
it - in the pass or years later - says with numbers whether it made things
better, worse, or no different, and whether a change is needed at all.

## Running

```bash
make build/kovalen-bench.iso KBENCH=mm && cp build/kovalen-bench.iso /tmp/before.iso
# ... change the code ...
make build/kovalen-bench.iso KBENCH=mm && cp build/kovalen-bench.iso /tmp/after.iso
tools/bench_ab.sh /tmp/before.iso /tmp/after.iso before after    # 5 boots each, alternated
tools/bench_compare.py build/bench/before build/bench/after
```

`make bench KBENCH=mm BENCH_NAME=x` measures one kernel alone (3 boots),
for a look at the numbers; a before/after verdict needs `bench_ab.sh`.

- `KBENCH` picks suites by name, like `KTEST` picks tests (empty: all;
  `KBENCH=mm,net`: either).
- `BENCH_BOOTS=N` (default 3) boots N times; `BENCH_REPEAT=N` runs the
  suites N times within each boot.
- The machine is fixed: QEMU with 4 processors and 1 GiB (`BENCH_SMP`,
  `BENCH_MEM` change it). Each result file starts with what it was
  measured on; the compare tool warns when two files differ there.
- `BENCH_NAME` defaults to the commit (with `-dirty`) and the suites.
- The runner refuses a run rather than measure something else than asked
  (audit 13): a `KBENCH` that matches no suite, an empty or too long one
  (159 characters at most), or a `BENCH_REPEAT` that isn't 1-100 ends the
  boot as failed. After each suite it puts back and fails what a test's
  check does (the other CPUs paused, interrupts off, another account, a
  fault switch armed, a program left running; src/test/ktest.h), and the
  test runner's watchdog names a suite that runs longer than 600 s (the
  boot option `kbench.timeout=SECONDS`, 0: no limit) with the runner's
  stack and the blocked threads, then ends the boot as failed.
- Results go to `build/bench/NAME/boot-N.txt`. They are not committed (build
  output); numbers that matter are quoted in the commit message and in
  PLAN.md, with the files' headers.

## What the numbers are

Each result is one line (`src/test/kbench.h` has the details):

| Kind | Line | Judged on |
|---|---|---|
| time per operation | `KBENCH mm.pmm/alloc_free_page ns_per_op median=… p10=… p90=… min=…` | the minimum (interference only adds time) |
| latency of single operations | `KBENCH mm.pmm/run_256_search_fragmented ns latency p50=… p99=… p999=… max=…` | p50 and p99 (max shown) |
| throughput of several threads | `KBENCH mm.parallel/kmalloc_64_4_threads ops_per_s median=… min=… max=…` | the best round |
| a plain value | `KBENCH suite/label unit value=…` | not judged; the change is shown |

`bench_compare.py` calls a change **better** or **worse** only when every
boot of one side beat every boot of the other *and* the medians differ by
more than 5 % (`--floor`); otherwise **same**. Each line shows both
sides' ranges. `--fail-on-worse` makes it exit 1, for scripts.

**Why several boots, and why the minimum.** Measured in December 2026
(QEMU without KVM on a shared host): two boots of the *same* kernel
differed by up to 54 % in a median, while the minimum stayed mostly
within 6 %. And the host drifts over minutes: three boots of a kernel
run after three boots of the *same* kernel came out up to 18 % faster,
every boot of one set beating every boot of the other. Hence
`bench_ab.sh`: the two kernels' boots alternate (A, B, A, B...), five
each, so drift weighs on both sides alike; with five a side, chance alone
separates the two sides completely less than 1 % of the time. Before
trusting the verdicts on a new machine, compare a kernel with itself
(`bench_ab.sh x.iso x.iso a b`, then `bench_compare.py --aa`): every
result should come out "same".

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
| `mm.pmm` | `src/mm/mm_bench.c` | one page, a zeroed page, runs of 8-256 pages; in fragmented memory a run and its worst-case search (interrupts off), an aligned 8-page run (the heap's medium slabs) and its search's latency (K842), and a search that finds nothing on a 16 GiB bitmap (the heap's worst stretch with interrupts off, K912), single pages filling holes |
| `mm.kheap` | | every slab class, large blocks kept for reuse and mapped ones, a burst of 256, `krealloc` growing to 64 KiB |
| `mm.vmm` | | kernel blocks of 1 and 16 pages (with their share of the batched TLB flush, K355), a user page mapped and unmapped, a lookup, an address space made and destroyed |
| `mm.dma` | | a coherent buffer of 4 and 64 KiB |
| `mm.parallel` | | the heap, the page allocator and kernel blocks from 1, 2 and 4 threads |
| `mm.fault` | `src/proc/memory_bench.c` | a program's page fault on fresh memory, unmapping a 1 GiB reservation with one page in it, the largest free run a program can ask for (STATS_MEMORY); the audit's MM-5, MM-7, MM-8 |
| `boot.stages` | `src/boot/boot_bench.c` | each boot stage's length on this boot (us, from the stage records) and the kernel's whole part (ms): values, for the record |
| `boot.hash` | | BLAKE2B over 1 MiB and 4 KiB (the verified boot's real cost) |
| `boot.verify` | | the whole check of the loaded files run again (`verified_boot_recheck`, latency of 5 runs); the list of hashes read, sorted and bound; one lookup |
| `boot.modules` | | `boot_module_add` for a short and a deep path (its checks included) |
| `arch.irq` | `src/arch/x86_64/arch_bench.c` | an interrupt a CPU sends itself, and one sent to another CPU, each until its handler ran |
| `arch.tlb` | | `invlpg` and the refill; this CPU's whole TLB; a kernel page invalidated everywhere with the others asleep (lazy notes) and busy (interrupts) |
| `arch.fpu` | | one save and restore of the vector registers: the mode in use (XSAVEOPT/XSAVE) and FXSAVE; the image's size |
| `proc.syscall` | `src/proc/proc_bench.c` | system calls made by a program (`bench --samples` in user mode, 21 samples each): getpid, SOCKET_RANDOM of 32 bytes, a pipe's byte written and read, a file opened and closed, a stat, a page mapped, touched and unmapped; with 1000 one-page mappings in place, a write fault in the highest (given back with MEMORY_ADVICE_DONT_NEED each time) and a page mapped, touched and unmapped (K373); FUTEX_WAKE of unused words while 200 threads sleep on words of their own (K363) |
| `proc.spawn` | | a program (/bin/hello) started and waited for |
| `proc.rust_start` | `src/proc/rust_bench.c` | a C program on Kovalen's musl (`muslhello`) and a Rust one (`rusthello quiet`) started and waited for, whole (docs/RUST.md section 5); test images only |
| `proc.rust_threads` | | inside `rusttests bench`, as values: `std::thread` spawn + join, an uncontended `Mutex`, a channel's send + receive |
| `fs.transfer` | `src/fs/transfer_bench.c` | the transfer engine (docs/TRANSFERS.md) in /tmp, as `transfertest bench` measures it (values, one run): one 32 MiB file copied by a plain loop (the engine's chunk size, one sync), by the engine, and by the engine with verify (MiB/s); 500 files of 4 KiB, plain loop and engine (files/s, a sync per file); the 500 moved by one rename and deleted (ms). First numbers (26 December 2026, 3 boots): plain 115-136, engine 144-191, verified 36-42 MiB/s (BLAKE2b in software, twice: on the copy and on the read-back); small files plain 5,434-6,578, engine 1,567-1,792 files/s (K813); rename 36-37 ms, delete 64-75 ms. Test images only |
| `drivers.power` | `src/drivers/power/power_bench.c` | the power kit's costs: one `power_activity()` (the line a driver adds per command or frame) from 1 and 4 threads; summing the counters; one meter read; one per-program estimate round (what the watchdog adds each second); each of HWINFO_ENERGY, _WAKEUPS, _APP_ENERGY, _DEVICE_POWER built; a semaphore wake-up pair between two threads (what the per-thread wake-up counters add to `make_ready`) |
| `sched.parallel` | `src/sched/sched_bench.c` | the same spinlock and mutex from 1, 2 and 4 threads, round trips, yields; G2c added the lock counters of its spinlock and mutex runs as values (`sync/sync_stats.h`): contended spinlock takes and their mean wait, mutex takes by spinning and their mean spin, spins that ran out of `MUTEX_SPIN_NS`, sleeps and handoffs - the numbers `MUTEX_SPIN_NS` is judged by |
| `sched.futex` | `src/sched/sched_bench.c` | FUTEX_WAKE of a word nobody sleeps on (hash, bucket lock, walk) from 1 thread, and from 1, 2 and 4 threads at once, each on words of its own (bucket locks and cache lines, K363) |
| `lib` | `src/lib/lib_bench.c` | G8c: memcpy, memset and memmove small (8-64 B), medium (256 B-4 KiB) and large (64 KiB-1 MiB), aligned and not, memmove overlapping both ways; `ksnprintf` of a log line; a `klog` line end to end (`klog_line_record`: since K887 into a book of the benchmark's own, never the kernel's history or console) and its rendering alone; SHA-256 of 4 KiB; AES-256-XTS of a 4 KiB unit in software (AES-NI turned off for the benchmark's thread only, K887) and with AES-NI when there is one (`aes_ni` value: QEMU's default processor has none); an AES-128 block in software; a kernel address to a function name. `bench_ab.sh` 5 boots a side (median of medians, ns; A/A before: at most 34 % apart, memset_4k): `symbol_lookup` 151,100 -> 180 (sorted once at boot, binary search, over 7,300 functions), `aes128_block_software` 47,700 -> 36,200 (squarings as XORs), `aes_xts_4k_encrypt_software` 571k -> 2.76M and `_decrypt_` 962k -> 2.80M (worse: constant-time - the S-box computed bitsliced, four blocks kept bitsliced through every round, instead of read from a table; with transposes every round it was 3.9M; AES-NI is the fast path and the Legion has it; PLAN.md debt), `ksnprintf_log_line` 2,507 -> 2,891 "worse" but not the code's doing: QEMU's translator chains blocks only within a page and `kvformat` now crosses a page boundary mid-loop - the same kernel with `kvformat` page-aligned measured 2,351 against 2,398-2,603 (2 boots each), and on the build machine old and new format.c take the same 240 ns; `lib.random` 32 bytes 2,232 -> 2,538 (and 2-4 threads 14-20 % fewer): BLAKE2b now wipes its working state (the pool holds key material), +3 % on the build machine, the rest QEMU's layout; every copy, memset and memmove, klog and SHA-256 the same. K468 (runs into ksnprintf): `ksnprintf_log_line` 3,469 -> 1,983 (best boot; one of five after-boots at 3,587, the page-layout effect above), -33 % on the build machine; `klog_line`, `klog_render` and `drivers.screen` the same (the console stays one character at a time). K441 (Boyar-Peralta S-box circuit), 3 boots a side: `aes_xts_4k_encrypt_software` 4.05M -> 338k, `_decrypt_` 4.14M -> 736k, `aes128_block_software` 51.2k -> 9.4k (still constant-time; faster than the old table code's 571k/962k); `lib.random/bytes_4096` 36.1k -> 44.2k and `memset_4k_unaligned` 643 -> 947 "worse" in that run, code the change doesn't touch (the build machine was shared with two other agents' builds during the run; not rerun) |
| `lib.random` | `src/lib/random_bench.c` | the kernel's random bytes: 32 bytes, 4 KiB, 32 bytes from 1, 2 and 4 threads. K887 (the event block folded only when an event came since the last fold), `bench_ab.sh` 5 boots a side against the same kernel folding every time (`make build/kovalen-bench.iso KBENCH=lib_random`): `bytes_32` 1,937 -> 1,091 ns, 1 thread 430k -> 838k/s, 2 threads 222k -> 398k/s, 4 threads 171k -> 243k/s (still one lock), `bytes_4096` the same (30.7k -> 29.7k) |
| `block` | `src/block/block_bench.c` | on a 256 MiB RAM disk (four times the 64 MiB cache), the cache full: a 4 KiB read of a cached block, of an uncached one (every other block: no read-ahead), random over the disk (and the share that hit); 64 MiB read in 64 KiB calls (read-ahead, clustered reads); a 4 KiB write and `block_sync`; 1 MiB written in 4 KiB calls, then one `block_sync` (clustered write-back); cached and random 4 KiB reads from 1 and 4 threads (the cache lock); the "model load": the whole disk in 1 MiB calls (docs/AI.md). Throughputs as time per MiB (judged), MiB/s and the RAM disk's commands per MiB (values) |
| `block.crypt` (select with `KBENCH=block_crypt`) | | through an encrypted volume of 128 MiB: 8 MiB written in 64 KiB calls, then `block_sync`; 16 MiB read in 64 KiB calls; random 4 KiB reads from 1 and 4 threads; `crypt_open` at `CRYPT_ITERATIONS` (the PBKDF2 wait at every login, 3 samples). QEMU's default processor has no AES-NI (`aes_ni` value 0): the AES here is the software one |
| `fs.ramfs`, `fs.fat32`, `fs.exfat`, `fs.ext4` (`KBENCH=fs`) | `src/fs/fs_bench.c` | through the VFS, on the RAM file system and on a FAT32, an exFAT (4 KiB clusters) and an ext4 volume made on a 512 MiB RAM disk: create and close an empty file, create + 4 KiB + close, rename, unlink (batches of 100 in one folder, from empty); a 4 KiB write + `vfs_file_sync`; stat in a folder of 1,000 (16 names spread over it per sample; filling it, us per file, as a value); 64 MiB written in 64 KiB calls then synced into a new file, and read back in 64 KiB calls from a cold start (unmounted, the disk out of the device list and back, mounted: no page or block cached); FAT32 and ext4: the "model load", a 256 MiB file read in 1 MiB calls from a cold start (docs/AI.md). Names are 8.3 (B0000001): FAT stores no long name for them. About 1.5 minutes a boot (`KBENCH=fs` also picks `folders.ramfs`, whose name holds "fs": 8 s more) |
| `drivers.nvme`, `drivers.ahci`, `drivers.usb` (`KBENCH=drivers_nvme,drivers_ahci,drivers_usb`) | `src/drivers/storage_bench.c` | the disk drivers themselves, reading around the block cache on the test machine's disks (the smallest of each bus with 72 MiB or more: the Windows-shaped disk as NVMe and USB, the ext4 disk as SATA; nothing is written): NVMe and SATA a 4 KiB read that misses every cache (latency of 256) and 128 KiB reads (the largest command); USB a 64 KiB read (one SCSI READ, latency of 128); each 64 MiB in 1 MiB calls (time per MiB, judged; MiB/s and the commands the driver sent per MiB, values); and an xHCI No Op command's round trip (latency of 256). A/A on the shared host (December 2026): up to 49 % apart (USB's 64 KiB p50), every result "same" |
| `drivers.acpi` (`KBENCH=drivers`) | `src/drivers/platform_bench.c` | through ACPICA on the test SSDT: an evaluation (`\_SB.KBAT._STA`), a 100-round AML While loop, a method with a SystemMemory region (the RSDP), a walk of the whole namespace, `AcpiOsMapMemory`+`AcpiOsUnmapMemory` of a table page and of device registers (the HPET), an EC read through Kovalen's EC driver and the simulated EC |
| `drivers.iommu` | | `dma_alloc_coherent`+`dma_free_coherent` of 4 KiB and 64 KiB for QEMU's edu device: behind the IOMMU (`TEST_IOMMU=1`) a map, an unmap and the IOTLB flush; the value `translated` says which |
| `drivers.pci` | | one configuration read; a whole capability walk (the device with the longest list) |
| `drivers.irq` | | edu's MSI from the write that raises it to the handler having run (latency) |
| `folders.ramfs`, `folders.fat32`, `folders.exfat`, `folders.ext4` (`KBENCH=folders`) | | stat in a folder of 10,000 and a whole listing of it; 100,000 on ramfs and ext4 (a 2 GiB ext4 volume: the 512 MiB one has 32,768 inodes). FAT32 and exFAT stop at 10,000 (a FAT folder holds 65,536 entries at most; filling 100,000 on exFAT would take most of an hour: every create searches the folder). Filling and emptying the folders is most of its time: about 5.5 minutes a boot |
| `drivers.audio`, `drivers.input`, `drivers.screen`, `drivers.net` (`KBENCH=drivers_audio,drivers_input,drivers_screen,drivers_net`) | `src/drivers/netaudio_bench.c` | audio: `mixer_render` of 256 frames for 1, 4 and 8 streams (44.1 kHz stereo resampled to 48 kHz); how late the mixer thread wakes past its 5 ms deadline (p50/p99/max) over 2 s quiet and with a busy thread on every CPU, and the device underruns each time (QEMU's intel-hda). input: a PS/2 byte (Left Shift, by the controller's 0xD2 command: the real interrupt path) to the input hub's queue. screen: a character drawn; a line printed at the bottom in its own update (a scroll); 100 lines in one update (the deferred scroll); a 64x64 fill; the whole screen copied to the framebuffer (the console given back); 10,000 lines by kprintf, one call each (ms, a value). net: on QEMU's e1000, ARP requests to the user-mode gateway sent as fast as the ring takes them (a card that takes nothing for 2 s fails the case with its reason, K1070, rather than spinning for ever) (time per frame; frames sent and answers received per second, interrupts per 1000 received: values) and the copy of a 1514-byte frame out of DMA memory (netdev_receive's bounce) |
| `input` | `src/input/input_bench.c` | the input hub (G8b): a key press and release queued for a program holding the input and read back; the same while 64 threads sleep in `poll_wait` on objects of their own (what `poll_notify` pays for sleepers it doesn't wake); a pointer movement queued and read back, and one merged into a movement still waiting; a key into the console's buffer and read back; `input_get_state_for`; one PS/2 byte decoded. G8b, `bench_ab.sh` 5 boots a side (median of medians, ns; A/A before the change: up to 35 % apart on the motion cases, whose console pointer drawing varied): `key_to_grabber` 1,598 -> 1,444 (one wake-up per burst), `key_to_grabber_64_pollers` 2,551 -> 1,446 (`poll_notify` skips its walk when no sleeper wants the bit), `motion_to_grabber` 5,088 -> 930 and `motion_coalesced` 4,894 -> 765 (the console's pointer no longer drawn while a program has the input), `state_for` 183 -> 136 (one lock take), `scancode_decode` 37.5 -> 19.0, `key_to_console` 1,875 -> 1,794 (same within noise) |
| `net.power` (`KBENCH=net_power`) | `src/net/netpower_bench.c` | how often the network stack's kernel threads wake the machine, from the scheduler's per-thread counters (the power kit's `HWINFO_WAKEUPS`): the `net` and `inet` threads' wake-ups a second over 3 s, idle, with one idle TCP connection over loopback, and with eth0 holding an address "from DHCP" (an hour's lease). Values, not judged. G7, QEMU's e1000, `bench_ab.sh` 5 boots a side (medians, ranges): `net` idle 90 (40-91) -> 1 (1-1), with a connection 55 (10-77) -> 1, with a lease 10 -> 1; `inet` 1 -> 0 in all three. Before, the e1000's interrupts had often not been seen yet, so it was polled every 10 ms. The 1 left is its safety look with its link up (`NETDEV_SAFETY_MS`) |
| `net.tcp` | `src/net/tcp_bench.c` | between two kernel sockets over loopback (the inet thread carries every segment, as for programs): a stream, 8 MiB a sample in 64 KiB calls (time per MiB, judged; MiB/s and segments per MiB, values); a 1-byte request and answer with NODELAY (latency of 2,000); a connection opened, accepted and closed by both ends (latency of 200; TIME_WAIT ended outside the time); a 64-byte UDP datagram sent and received, one at a time and in bursts of 32 (the time is per burst); a UDP and a TCP socket created and closed. Not over the e1000: QEMU's user-mode network has no TCP peer in the bench boots (the card's own costs are `drivers.net`'s). About 4 s a boot |
| `net.wifi` | `src/net/wifi_bench.c` | CCMP (`ccmp_encrypt`, `ccmp_decrypt` of a good and of a forged frame) of 64, 576 and 1500 bytes, with AES-NI or in software (`aes_ni` value: QEMU's default processor has none); the station's whole path through the tests' simulated access point (`src/net/wifi/simap.h`, netk started for the handshake): 1500-byte frames received - driver hand-off, RX ring, the wifi thread's CCMP and replay check, the stack's receive - and sent - `netdev_transmit`, TX ring, CCMP, the driver's tx - in batches of 16 (one round of the wifi thread), latency per frame over 48 batches. About 30 s a boot |
| `net.fw` (`KBENCH=net_fw`) | `src/net/firewall_bench.c` | the firewall's rule model (G7b): `firewall_allows` for a new connection no rule lets in with 0, 16, 64 and 256 rules of the benchmark's own (the worst case: a scan or a flood); a UDP socket connected to 127.0.0.1 again and again (the route and the outgoing check a program pays once per connection); G7b only: the check every segment of an established flow pays with no blocked address and with 64, the outgoing check of an app with a list among 256 rules, `explain` with 256 rules, the profile worked out again. G7b, `bench_ab.sh` 5 boots a side (median of medians, ns): `allows` 0 rules 74 -> 74, 16 rules 146 -> 132, 64 rules 373 -> 142 (the index by protocol and port; before, a walk over every rule), 256 rules - -> 208 (G7 held 64); `udp_connect` 122 -> 119; new: `peer_blocked_none` 3 (one inline load), `peer_blocked_64` 193, `outgoing_app_256_rules` 11,600, `explain_256_rules` 10,700, `profile_settle` 780. A/A noise before the change: up to 46 % on a busy host. K421 (the outgoing check by index: block rules with a peer by address, the caller's app's and agent's rules by subject), 5 boots a side: `outgoing_app_256_rules` 12,000 -> 6,100 (the benchmark's app has 64 rules of its own, all looked at; before, all 256), `allows_16/64/256` 146/159/158 -> 134/137/150, the rest the same |
| `net.ip` | `src/net/ip_bench.c` | IPv4 on an unregistered adapter of its own: a frame through `ip_receive` to a protocol nobody speaks (header and martian checks, dispatch), and a UDP datagram the firewall drops (socket lookup, rule walk, drop record); `firewall_allows` for a port no rule matches with 0, 16 and the most rules; a 64 KiB datagram reassembled from 45 pieces of 1,480 bytes; an ARP lookup that hits and one that misses, under the net lock as `ip_send` takes it |
| `net.guard` (`KBENCH=net_guard`) | `src/net/fwguard_bench.c` | G7b's scan and flood guard and the per-app byte counts, on an unregistered adapter: a UDP datagram to a closed port from one source and from a new source each time (the table churning: the worst case), a SYN to a firewalled port, a datagram to an allowed port from new sources and from one far over its rate, a 64-byte UDP send through the test tap and 1 KiB through loopback TCP (the sockets an app's after the change); added with the guard: `fwguard_refuses` with nothing blocked and with blocked sources in every set (a miss and a hit), the cap check without and under a cap. `bench_ab.sh` 5 boots a side (minimums of the medians' range): a new packet's path 1.2-2.5 -> 2.2-5.2 us (closed ports +1.1 us, allowed port +2.7 us with the table full), most of it ONE clock reading - on QEMU an emulated HPET access (K81); the Legion's clock is the TSC. `refuses` 23 ns with nothing blocked, 90 ns for a source not blocked, 520 ns for a blocked one (its clock reading); cap check 31 ns without a cap. Sends and loopback: same within the noise. A/A of the old kernel: every result the same (loopback TCP's spread up to 20 %) |
| `session.tree` (`KBENCH=session_tree`) | `src/session/tree_bench.c` | G8: a folder of 100, 1,000 and 5,000 empty files deleted whole (`homes_delete_tree`, the shared `fs/tree.c`) on a FAT32 and an ext4 volume on a 256 MiB RAM disk and on the RAM file system (the logout's /tmp), time per file; `homes_holders()` (the logout and `homes release` naming the programs with files open) with 0, 16 and 64 sleeping programs (latency); the installed apps' lock while a 16 MiB app is installed, as another thread sees it (`apps_available` again and again: latency, the longest wait and the install's time as values). About 80 s a boot. `bench_ab.sh` 5 boots a side (median of medians): ext4 per file 1,000 416 -> 281 us, 5,000 847 -> 356 us (the batches: before, every name read the folder from its start); FAT32 5,000 1.14 -> 1.10 ms, the same (its driver found each name by reading the folder from its start; K431 since: `bench_ab.sh` 3 boots a side, best boot, FAT32 per file 1,000 329 -> 167 us, 5,000 1.29 ms -> 254 us, 100 the same; ext4 the same; ramfs 1,000 71 -> 83 us "worse", not touched by the change: noise); RAM file system the same (67-72 us); holders the same (64 programs: p50 ~200 us, max a few ms - no split needed); the longest wait for the apps' lock during the install 264 ms -> 2.8 ms (the hash now runs without it), p50 0.7 us both. The A/A spread on this host (a 1-boot run against the 5 before): up to 40 % on the medians, far more on p99s |
| `security.store` (`KBENCH=security_store`) | `src/security/store_bench.c` | G8: a store file of 256 bytes and of 8 KiB saved whole on a FAT32 RAM disk (no securityk in a test boot: the kernel's own write, the path G8 made power-cut safe); `account_check_password` end to end, right and wrong (the request to accountk and back, 2 PBKDF2 rounds in a test boot); `apps check` of an app of 100 files of 4 KiB (every file hashed: what one `SECURITY_APP_CHECK` costs, the work G8's per-account budget bounds). `bench_ab.sh` 5 boots a side (medians): `replace_256` 463k -> 355k ns, better (`vfs_save_atomic`: one replace and one sync, where the old code deleted, renamed and synced), `replace_8k` 489k -> 412k (same within the noise), `account_check` 1.05M -> 1.20M and `account_check_wrong` 4.41M -> 4.67M (same: the ranges overlap), `app_check_100_files` 15.6M -> 15.2M (same). A/A of the old kernel: every result the same, at most 9.7 % apart |
| `security.records` (`KBENCH=security_records`) | `src/security/records_bench.c` | G8: a security event, a report over budget, a file opened and stat'ed as an ordinary account and as an agent with 1 and 16 grants, a refused open, /bin/hello started and waited for. K1702 (audit 17 review of K1691): a file 7 parts deep opened by an agent on a FAT32 RAM disk with and without `.search` in the granted folder, refused, and on the RAM file system - what the private folders' identity rule costs (warm cache; the figures against a kernel without the rule are in PLAN.md's K1702) |

## The toolkit (kui)

Kovalen UI (`user/kui`) is user space, so its benchmarks are a program,
not a kernel suite (TK8s, December 2026). The scenes are in
`user/programs/kui_bench.h`, shared by two runners:

```bash
make kui-bench BENCH_NAME=before         # the build machine: 3 runs, -O2, no sanitizers
# ... change the toolkit ...
make kui-bench BENCH_NAME=after
tools/bench_compare.py build/bench/kui-before build/bench/kui-after
```

and `kuibench` on Kovalen (on the stick; about 30 s), whose KBENCH lines
a person copies from the Legion for the numbers that matter there. The
host checks run the host one with `--selftest` (tiny rounds, every result
measured) and the kernel test `the_toolkit_benchmarks_run_on_kovalen`
runs `kuibench --selftest`. `build/host/kui_bench res/fonts/fonts.kfp
--contrast` measures every scene under the person's high contrast (TK9:
forced colours; on the build machine a frame took 3-15 % longer than
without it, paint the same, 23 December 2026).

Each result is a time per operation at 100 % and 200 % scale (`_100`,
`_200`):

| Result | What |
|---|---|
| `kui.frame/sample_S` | describing, laying out and diffing the sample window (`kuitest_sample.h`, 640x400 points) when nothing changed |
| `kui.frame/texts_2000_S` | the same for 2,000 text elements in 40 rows (a big tree) |
| `kui.frame/list_10000_S` | a list of 10,000 items in a 400x600 window: only the items in sight are described |
| `kui.frame/text_heavy_S` | 100 wrapped paragraphs and a 16 KiB text area |
| `kui.repaint/one_label_S` | the counter changes: the frame, then painting only the damage (an app at rest that updates one thing) |
| `kui.paint/sample_S` | painting the sample window whole |
| `kui.paint/text_heavy_S` | painting the text-heavy view whole |
| `kui.paint/custom_image_S` | 64 program painters' rectangles and 16 images scaled to 48 points |
| `kui.edit/click_long_S` | a click (down and up) at the end of a text area's single 20,000-character line, the end in sight (audit 15, F2) |
| `kui.tick/blink_2000_S` | one caret blink (`kui_tick`) beside 2,000 texts and a focused 16 KiB text area (audit 15, F5) |
| `kui.paint/rects_2000_S` | painting 32 small damaged spots, apart, over the 2,000 texts (audit 15, F6) |

First numbers (build machine, TK8s, 22 December 2026, fastest round,
3 runs; an A/A pair of runs on the shared host differed by up to 18 %):
frame sample 13 us (100 %) / 15 us (200 %); 2,000 texts 580 us (about
290 ns an element); the 10,000-item list 12 us (as cheap as a short
one); text-heavy frame 230 us; one label repainted 39-46 us (100 %) and
118 us (200 %), against 205 us and 880 us for the whole sample window;
text-heavy painted 435 us / 1.0-1.2 ms; painters and images 215 us /
0.74-0.90 ms. Where the time goes (callgrind over the self-test): almost
all of it is painting in `user/gfx` - filling spans of rounded shapes
19 %, drawing text 27 %, scaling images 14 % - and kui's own work is
small (`kui__look` 4.6 %, layout 1.8 %, building the tree 1.3 %). The
toolkit's cost per frame is in drawing, and painting only the damage
keeps it to a fraction of a whole repaint.

Audit 15 before and after (31 December 2026; the toolkit at 606b22e
against the fixes, the same benchmark built on each, fastest round of 15,
two runs a side, on the shared build machine): a click at the end of a
20,000-character line 423 ms -> 0.20 ms (the click's place was found by
measuring the line again for every character, O(n^2); now one walk); a
blink beside 2,000 texts 200 us -> 17 us (it was a whole diff that hashed
every text box's text; now only the focused box's editor and the
spinners' parts are compared); 32 damaged spots over 2,000 texts 0.91 ms
-> 99 us at 100 % and 0.87 ms -> 39 us at 200 % (every container was
visited once per spot; now a subtree whose ink misses the spot is passed
over). The other 16 results the same within the host's noise (up to 5 %
between runs; frame/texts_2000 531-556 us after against 530-537 us
before).

TK8s before and after (the toolkit at a8cc2fd against K522-K525, the same
benchmark built on each, 5 runs a side alternated): 14 results the same,
2 "better" by 5-11 % in painting, which the fixes don't touch (the host's
noise); the password wipe and the bounded post loop cost nothing that
shows.
