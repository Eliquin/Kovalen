# C# on Kovalen

How C# programs are built for Kovalen, what of .NET works on it, and the
C# binding of Kovalen UI (PLAN.md TK10). Kovalen itself stays in C; C# is
one more language for apps, compiled on a PC. When the code and this file
disagree, one of them is a bug.

Status (24 December 2026, branch `wip/csharp-tk10`): **stage 1 and stage
2 built and tested in QEMU, not yet on the Legion and not merged.** A C#
program is compiled ahead of time by .NET's NativeAOT into one static
program linked against Kovalen's musl; nothing of .NET is installed on
Kovalen and nothing compiles code while a program runs. `Kovalen.Kui`, the
binding, is generated from kui's catalogue; the counter in C# draws
exactly the C counter's pixels with the same meaning tree.

The owner's decisions (23-24 December 2026): C# runs only as Kovalen
programs (no Windows compatibility layer); the .NET SDK (MIT) may be used
on the build machine, fetched and pinned like every other source; nothing
of the SDK ships, only each app's compiled program; the C# test programs
are on a test image of their own (K652; section 6); kui stays a static
library (TK8d option A), so the binding links it into each program.

## 1. The idea

NativeAOT compiles a C# program and the parts of .NET's base library it
uses into machine code on the PC, for a runtime identifier. For
`linux-musl-x64` the result calls musl's C interface (`open`,
`pthread_create`, `mmap`, `syscall(SYS_futex)` ...) and nothing else.
Kovalen already has a musl whose interface is musl's exactly and whose
Linux system calls become Kovalen's inside the C library (docs/MUSL.md),
as Rust's std uses it (docs/RUST.md). Linked against **Kovalen's**
`libc.a` and `crt1.o`, a NativeAOT program is a Kovalen program:

```
  C# program + the base library it uses + NativeAOT's runtime (GC, threads)
        |  compiled to machine code on the PC; one static program
        |  open, pthread_create, mmap, syscall(SYS_futex) ...   (musl's API)
  Kovalen's musl (libc.a, crt1.o with the Kovalen mark)
        |  translation layer (user/musl/overlay/src/kovalen/)
  Kovalen kernel (its own system calls only)
```

The kernel knows nothing about C#. A JIT could not run anyway: Kovalen
refuses writable and executable memory (K92).

## 2. Building

### 2.1 The SDK and the packages: `tools/fetch_dotnet.sh`

.NET 10 (LTS): SDK 10.0.405 with runtime 10.0.16, and six NuGet packages
(the compiler's MSBuild package, the compiler for the PC, its target
package, the trimmer's tasks, the NativeAOT runtime for linux-musl-x64 and
the ordinary runtime pack the SDK insists on). The script fetches them
into `external/` (git-ignored) and checks them: the SDK by SHA-256 (its
SHA-512 matched Microsoft's release metadata when pinned), each package
by version and SHA-512 (nuget.org's catalog `packageHash`; each is
author-signed by Microsoft and repository-signed by nuget.org, checked
with `dotnet nuget verify --all` when pinned). `--unpack DIR` (run by the
build) unpacks the SDK into `build/csharp/sdk` and the packages into its
`feed/`. Nothing of it is committed and nothing of it ships.

### 2.2 `tools/kovalen-dotnet`

The pinned SDK with everything else shut out: its own `DOTNET_ROOT`, NuGet
caches and CLI home under `build/csharp`, telemetry and first-run work
off, no build servers or node reuse, and for build/publish/restore
`RestoreSources` set to the pinned feed alone (which replaces every
configured source: the restore is offline and can only find the pinned
bytes) and `user/csharp/Kovalen.props` imported before the project.

### 2.3 `user/csharp/Kovalen.props`

What makes a project a Kovalen program: `net10.0`, `linux-musl-x64`,
`PublishAot`, self-contained, `StaticExecutable` with PIE off (NativeAOT
then passes `-static`), the linker `tools/kovalen-dotnet-link`, debugging
information kept in `build/` (the image rules strip it, as for every
program; symbols stay for crash reports), `InvariantGlobalization` (no
ICU), no EventSource, warnings as errors (a trimming or AOT warning means
the program may fail at run time), and the GC's settings for Kovalen
(section 4). Its mark, the runtime setting `Kovalen.Props.Version`, is
baked into the program; the check looks for it.

### 2.4 `tools/kovalen-dotnet-link`

`tools/kovalen-musl-gcc` (Kovalen's musl, static, `-no-pie`, 4 KiB pages,
W^X, no executable stack) with NativeAOT's command line made to fit it:
`--target=x86_64-linux-musl` (added because the PC's glibc is not the
target) is dropped, any other target refused; `-Wl,--discard-all` is
dropped (the check attributes instructions to functions by their local
symbols); `-pie`, `-static-pie`, `-shared` and linkers other than GNU ld
are refused.

**The runtime's cookie (K648).** NativeAOT keeps its stack-guard value,
`__security_cookie`, in read-only data; at start-up `RhInitialize` makes
that page writable (`mprotect` through `PalVirtualProtect`), writes a
new value - upstream that is `minipal_lowres_ticks()`, a millisecond tick
count, which is guessable - and makes it read-only again. Kovalen does not let a program
change its own image's protection (`changeable()` in
`src/proc/process_memory.c`), so the call failed and every C# program
ended at once with exit 255 and no message. Rather than open the image to
`mprotect`, the wrapper links a changed copy of the runtime's
`startup.cpp.o` ahead of its archive: its `.rodata` - checked to be
exactly the 8-byte cookie, or the link is refused - becomes writable data
(`.data.kovalen_cookie`), and its `PalVirtualProtect` calls go to
`tools/kovalen_dotnet_cookie.c`, which answers "done" for exactly the
cookie (already writable) and passes everything else to the runtime's
own function. On the second call ("read-only again") it replaces the
tick count with 8 bytes from `getrandom` (waiting for the kernel
generator's seed); `RhInitialize` is `main()`'s first call, before any
managed code runs (`InitializeModules` comes after), so no frame holds the
old value, and if the generator can't answer the runtime stops at start.
`cstests random` reports the cookie and the kernel test checks that two
starts give different 64-bit values with high bits set (a tick count has
none). The cost: the cookie stays writable after start-up, next to other
writable globals (as musl's and glibc's stack canaries in thread-local
storage are writable).

The wrapper refuses a link that did not give it both archives by path
(`-l` forms and response files are refused outright), checks that its
rewrite of `startup.cpp.o` took (the cookie's section writable data, the
cookie in it, no `PalVirtualProtect` call left), and checks the linked
program afterwards (the cookie in writable data, `kovalen_cookie_protect`
and `kovalen_random_fill` there, minipal's own random code gone),
deleting it if not.

**The runtime's random bytes (K649).** .NET's minipal reads
`/dev/urandom`; Kovalen had none then (its strong source is the kernel's
generator behind `getrandom`, K466; `/dev/urandom` exists now, reading
the same generator and waiting for its seed the same way, and
`muslhello` reads it as minipal does). Its secure call then failed and its
other call fell back to `lrand48` seeded with the time in seconds, so two
programs started in the same second had the same string hash seed and the
same `Random.Shared` sequence (the random kernel test caught it). The
wrapper links `tools/kovalen_dotnet_random.c` ahead of `libaotminipal.a`
instead of minipal's `random.c.o` - checked to define exactly the two
functions replaced, or the link is refused: both read musl's `getrandom`,
which waits until the kernel's generator is seeded. The replacement
stays: it needs no file handle, and the link checks prove minipal's own
code is gone.

Kovalen.props relinks a program when the wrapper or either file changes.

### 2.5 In this repository: `user/csharp/` and `make csharp`

A program is a folder `user/csharp/NAME/` with `NAME.csproj`, listed in
`CSHARP_PROGRAMS` (GNUmakefile; the build fails when the two disagree).
`user/csharp/csharp.mk` publishes it into `build/csharp/publish/NAME`,
checks it (section 3) and copies it to `build/csharp/prog/NAME` and
`build/user/bin/`. Today: `cshello`, `cstests`, `cscounter`, on the test
images only (`TEST_IMAGE_PROGRAMS`; `make` and `make release` never need
the SDK). C files in a program's folder are compiled with Kovalen's musl
and linked in (only a program using Kovalen.Kui may have them, linked
before kui so they may call it): `cscounter/reference.c`.

`make csharp-sdk` fetches and unpacks; `make csharp` builds every program;
`make kui-cs-binding` regenerates the binding (section 7).

## 3. What the result is, and the checks

A static executable at a fixed address (0x400000), four LOAD segments (R,
R+X, R, RW), PT_TLS, a 1.5 MiB main stack (NativeAOT's
`IlcDefaultStackSize`), no PT_INTERP or PT_DYNAMIC. NativeAOT's code sits
in its `__managedcode` section.

### 3.1 `tools/csharp_check_program.sh`, after every link

First every check of `tools/rust_check_program.sh` (docs/RUST.md 3.3: the
Kovalen mark, Kovalen's musl, static at a fixed address, no W+X segment,
and no `syscall`, `sysenter` or `int $0x80` in any function outside
Kovalen's musl and the Kovalen libraries named). NativeAOT's runtime and
System.Native make every system call through musl's functions, so they
pass unchanged; one of their own would reach the kernel with a Linux
number. Then: (6) a `__managedcode` section (NativeAOT, nothing compiled
at run time); (7) the `Kovalen.Props.Version` setting (built with
Kovalen.props, so the GC's settings are in it); (8) PT_GNU_STACK present
and not executable.

It is a lint, not a proof (the guard that holds is the kernel's). Its
known gaps: functions are told apart by symbol names, so a static
function of the program named like one of musl's would pass check 5;
the disassembly is linear, so bytes hidden in data inside a code section
are not seen as instructions; check 7 matches the setting's name as a
string anywhere in the file and does not read its value.

### 3.2 The check refuses what it must: `make csharp-check-test`

Part of `make test`: a C# program whose linked C code makes a raw system
call (the refusal names the function), a plain musl C program (no
NativeAOT code), cshello with its mark changed, cshello made a PIE, given
PT_INTERP, a W+X segment, an executable stack or none stated
(tests/rust/mangle_elf.py); and the linker
wrapper refusing `-pie`, `-static-pie`, `-shared`, `-Wl,-pie`, another
target and another linker; and a runtime whose `startup.cpp.o` holds
more than the cookie in its read-only data (`tests/csharp/notthecookie.c`
in an archive named like the runtime's), or whose `random.c.o` defines
more than the two functions replaced (`tests/csharp/nottherandom.c`); a
link without the runtime's archives, `-laotminipal`,
`-lRuntime.WorkstationGC` and a response file.

## 4. Memory and the garbage collector

.NET's GC sets aside one range of addresses for its heap at start
("regions"), by default 256 GiB or twice the RAM, reserved with no access
(`mmap(PROT_NONE)`), and makes pieces of it usable (`mprotect` read/write)
as the heap grows; it gives pieces back by mapping `PROT_NONE` over them.
Two things on Kovalen did not fit:

- One mapping may be at most 4 GiB (`MEMORY_MAP_MAX_BYTES`), and a program
  may set aside at most eight times its memory limit in all
  (`PROCESS_MAPPED_LIMIT_PAGES`; the limit is half the RAM, at least
  256 MiB, at most 8 GiB). The GC never commits more heap than its range
  holds, so the range is chosen per machine at start
  (`tools/kovalen_dotnet_gc.c`, linked into every program by the link
  wrapper): the RAM - twice the memory limit, which is what .NET's
  documentation advises ("two times the amount of physical memory
  available to your process") - at least 1 GiB, at most 4 GiB, in whole
  MiB. That fits both rules on every machine (on the smallest, 1 GiB of
  2 GiB). It reaches the GC through `DOTNET_GCRegionRange`, set before
  `main` and taken away again right after the runtime's `InitializeGC`
  has read it (in the cookie step, `kovalen_dotnet_cookie.c`), so child
  processes never inherit it. A range the environment or the program's
  own project (`System.GC.RegionRange`) names is left alone.
  Kovalen.props keeps 1 MiB regions. Not a kernel limit loosened: a
  setting of the program. (Until audit 14 the props baked a fixed 1 GiB
  range in, which held every C# heap under 1 GiB even where programs may
  use 8 GiB.) The 4 GiB one mapping can hold is the heap's ceiling on
  machines with more than 8 GiB of RAM (K1252).
- Kovalen promised (committed) a private anonymous mapping whole when it
  was made, whatever its access, so the 1 GiB reservation itself was
  refused on the 256 MiB test machine, and the program ended before Main
  with exit 255 and no message. **The kernel change (K640):** a private
  anonymous mapping made with no access is not promised when it is made
  (it can't be touched, so it can never need RAM); only its address space
  is counted, under the same 8x limit. When the program makes pages of it
  readable or writable, exactly those pages are promised then, whole,
  before the protection changes, or the call fails with -ENOMEM and
  nothing changes. Pages made inaccessible again keep their promise (and
  their contents); unmapping or mapping over gives it back. This is still
  no overcommit (the owner's rule of 23 December 2026: every usable page
  is promised before it can be touched); it is how Linux's strict
  accounting (`overcommit_memory=2`) treats such mappings too. The page
  fault path refuses RAM to such a page outright (no RAM without a
  promise). Code: `src/proc/process_memory.c` ("RESERVED, NOT YET
  USABLE", `promise_first`); tests: `src/proc/reserve_test.c`. **It needs
  a fresh security review** (PLAN.md K640).

So a C# program's heap is held by the program's memory limit like every
program's (up to the 4 GiB range above; `cstests gc` checks the range the
GC uses against the RAM, and `csharp_a_gc_range_from_the_environment_is_kept`
an environment's own), and the GC's out-of-memory becomes an `OutOfMemoryException`
(`cstests oom` with `DOTNET_GCHeapHardLimit`). A program may set other
values with the same items in its project; the environment
(`DOTNET_GCRegionRange` ...) overrides them, and a value that does not
fit stops the program at start - never anything worse
(`csharp_hostile_input_is_refused_cleanly`). The environment's numbers
are hexadecimal **without** `0x` (`DOTNET_GCHeapHardLimit=4000000`):
NativeAOT's runtime reads no prefix, unlike what .NET's documentation
says for CoreCLR, and ignores a value with one. (Until audit 14 the
kernel tests passed `0x` values, so their heap limits and ranges were
ignored without a word; they now take effect, and the hostile test
requires the three settings that can't fit to be refused.)

## 5. What works

`cstests PART` checks one part per run; `src/proc/csharp_test.c` runs
each as a kernel test (section 6). In short:

| Part | What is checked |
|---|---|
| threads | 64 threads at once, `[ThreadStatic]`, `ThreadLocal`, a 16 MiB stack's deep recursion and a 256 KiB one, threads in threads, `Join` with a time-out, 1,000 pool items, 200 tasks, an async chain, `Parallel.For`, 20 rounds |
| sync | `lock`, `Monitor` wait/pulse and its time-out, `SemaphoreSlim`, `ReaderWriterLockSlim`, `Barrier`, `Lazy`, `BlockingCollection`, `Channel`, `ManualResetEventSlim` time-out, 8 threads allocating while the GC runs |
| time | `Stopwatch` never goes back (also across 8 threads), sleeps never short, `Task.Delay`, a 10 ms `Timer`, the wall clock and `DateTime.UtcNow` against `Stopwatch`, a new file's time |
| random | the system's random bytes (`getrandom` straight from musl) wait for the kernel's generator (K466), are evenly spread and differ between runs; `Random.Shared` (seeded from them), seeded `Random`, per-process string hash seeds |
| files | folders three levels deep, UTF-8 text written, appended and read by lines, 3 MiB in uneven pieces, seeking, `SetLength` both ways, `CreateNew` and copy onto a file refused, copy, move, `GetFullPath`, enumeration with patterns, a recursive delete |
| console | 1,000 lines arrive whole and in order, UTF-8, standard error |
| exceptions | throw/catch/finally, filters, nested and aggregate exceptions, stack traces with method names; a null dereference and a division by zero become exceptions on 8 threads at once (hardware faults through musl's signals) |
| gc | the baked settings read back, finalizers, large objects, pinned memory, `NoGCRegion`, background collection under churn, `OutOfMemoryException` for an array too big; the committed memory falls back |
| env | arguments (spaces, UTF-8), the environment, the working folder, the temporary folder; `Process.Start` throws (Kovalen has no fork; K643) |
| hostile | broken UTF-8, deep and truncated JSON, a 10,000-digit number, garbage, an empty file: refused cleanly |

Crashes end with a clear message and a clear exit: an unhandled
exception (also on another thread), a null dereference outside a `try`
and `Environment.FailFast` print .NET's own report and end the program
with SIGABRT's code. A stack overflow has no report of NativeAOT's own on
Linux (its signal handler has no stack left to run on): the guard page's
fault ends the program as a crash, `EXIT_CRASHED(14)`, and the kernel's
crash report names the recursing method and its callers.
`Environment.Exit(n)` (also from another thread) gives `n`.

What does not work (each a debt row): `Process.Start` (no fork; K643);
culture data (InvariantGlobalization; K644); the crypto classes
(`RandomNumberGenerator` included) and `SslStream` - on Linux they are
OpenSSL's, which Kovalen hasn't: the first use prints "No usable version
of libssl was found" and ends the program with SIGABRT's code
(`cstests crypto-refused` checks it); secure random bytes come from
musl's `getrandom` (cstests' `SystemRandom`), TLS from kv_tls through a
binding of the program's own (K644); an anonymous `MemoryMappedFile`
(.NET makes a temporary file and removes its name while open, which the
RAM file system refuses: an `IOException`, K760); named pipes and
Unix-domain sockets (Kovalen has no AF_UNIX: a `SocketException` or
`IOException`); named mappings (.NET refuses them on Unix);
`FileSystemWatcher` (no inotify: turning it on throws, and it raises no
made-up events); the Legion (K646).

What K645 added and checks (`cstests sockets`, `http`, `mapped`, `pipes`,
`watcher`): TCP and UDP on 127.0.0.1, blocking and through .NET's async
socket engine (accept, connect, send, receive, the peer's close, timeouts,
a refused connection); `HttpClient` GET and POST to a server of the test's
own (plain HTTP); a file mapped shared, written by one view, seen by
another and in the file after; a read-only view refusing writes; 256 kB
through an anonymous pipe; `Console.ReadKey` without a terminal refused.
The async engine needed fixes in musl's epoll (docs/MUSL.md 5.6): a
socket added while the engine already waited was not seen (every async
socket call hung); `EPOLLET` was reported level-triggered (an idle
connected socket kept the engine busy: 1012 ms of CPU a second, now 2 ms,
measured by the test); a closed socket stayed in the epoll (the next
socket given its number failed to register: EEXIST); and an EAGAIN that
re-arms an edge-triggered entry now wakes the waiting engine. And the
C# programs now relink when Kovalen's musl changes (`Kovalen.props`):
before, a fix in musl reached them only with a change of their own.
Not yet seen: `Console.ReadKey` and the window size
on a real terminal, and the window mode of Kovalen.Kui apps (K645).

## 6. Tests

The C# test programs (cshello, cstests, cscounter: 10.7 MB) are on an
image of their own, `build/kovalen-csharp.iso`: the test image's files
and the C# programs. Boot files stay in RAM, and on the usual images
they left the 256 MiB test machine with 177 MiB free after boot instead
of 188, too little for Notepad's 50 MB self-test late in the full run
(K652; the owner chose this image over more RAM for every test). `make
test-csharp` (part of `make test`; `REPEAT=N`, `TEST_SMP=4`) boots it and
runs only the C# tests and the runner's two checks below
(`ktest=csharp,c_sharp`). The usual test images (plain,
IOMMU, no-AML) leave them out by name with `ktest.not=csharp`
(tests/limine-test.conf, src/test/ktest.c), and the run says how many it
left out. `make test-one KTEST=...` picks the C# image whenever KTEST
contains `csharp`; `make bench` runs on it too (csharp_bench starts
cshello). Run on an image without the programs anyway, every C# test
fails with "cshello is not on this image" rather than passing with
nothing checked. `ktest_not_leaves_out_exactly_the_c_sharp_tests`
holds the word to exactly this file's tests, and
`ktest_c_sharp_tests_run_where_their_programs_are` checks on every image
that the C# tests run where the programs are and are left out by name
where they are not (src/test/ktest_test.c). The `memory_reserved` and
`memory_on_touch` tests need no C# program and stay in the plain run.

Kernel tests (`make test-csharp`, or `make test-one KTEST=csharp`), each
runs the programs on Kovalen:

- `a_csharp_program_runs_on_kovalens_musl`: cshello on the console and
  into a file.
- `csharp_threads_start_join_and_pool`, `csharp_locks_waits_and_channels_work`,
  `csharp_time_is_monotonic_and_sleeps_hold`,
  `csharp_random_bytes_wait_for_the_generator_and_differ`,
  `csharp_files_and_folders_work`, `csharp_console_output_arrives_whole`,
  `csharp_exceptions_and_hardware_faults_are_caught`,
  `csharp_gc_collects_within_kovalens_limits`,
  `csharp_running_out_of_heap_is_an_exception`,
  `csharp_arguments_and_environment_arrive`,
  `csharp_exit_codes_reach_the_parent`,
  `a_csharp_crash_ends_with_a_clear_message`: the parts of section 5
  (the last also the crypto classes' refusal, K644). Each run is given
  an empty file as its standard input.
- `csharp_hostile_input_is_refused_cleanly`: hostile files, and hostile
  GC settings in the environment (a 2^56 range, a heap limit of one byte,
  words, a negative size, a range bigger than one mapping): the program
  ends with the runtime's refusal or runs, never hangs, and leaves
  nothing promised behind.
- `a_csharp_kui_counter_draws_the_c_counters_pixels`: section 7.
- `csharp_sockets_and_http_work_on_loopback`,
  `csharp_mapped_files_pipes_and_refusals_work`: K645, above.
- `csharp_gc_soak_keeps_its_regions_few`: 150 rounds of allocating and
  dropping 16 MiB with decommitting collections while the program's
  region count is sampled (at most 76 seen in four runs; K651).
- In the plain run (no C# program needed):
  `memory_reserved_none_promises_only_what_is_made_usable`,
  `memory_reserved_a_refused_commit_changes_nothing`,
  `memory_reserved_many_reservations_stop_at_the_mapped_limit`,
  `memory_reserved_the_region_cap_during_a_commit_changes_nothing`,
  `memory_reserved_on_touch_with_no_access_is_promised_by_touch`,
  `memory_reserved_two_threads_protecting_overlapping_ranges_keep_the_books`:
  K640.

Host checks: `make kui-cs-binding-test` (part of `make host-tests`).
`make csharp-check-test` is part of `make test`.

## 7. Kovalen UI in C#: `Kovalen.Kui`

A C# app is kui's own model (docs/TOOLKIT.md section 2): a state, a view
that describes the window from it, an update that changes it on a
message. `user/csharp/cscounter/Program.cs` is the example:

```csharp
sealed class Counter : App<CounterState> {
    protected override bool Undo => true;
    protected override CounterState Init() => new();
    protected override CounterState Copy(CounterState s) => s.Clone();
    protected override void View(Ui ui, CounterState s) =>
        ui.Column(new ColumnProps { Key = "counter", Width = Length.Grow, Pad = 24, Gap = 16 }, () => {
            ui.Text(s.Count.ToString(), new TextProps { Key = "count", Font = Font.Display });
            ui.Button("Add one", new ButtonProps { Key = "add", Variant = ButtonVariant.Primary, Msg = "add" });
            ...
        });
    protected override void Update(CounterState s, Message m, Control ctl) { ... }
}
static int Main(string[] args) => new Counter().Run(args);   // or --selftest
```

### 7.1 Generated from the catalogue

`tools/kui_cs_binding.c`, built for the PC with kui itself, writes
`user/csharp/Kovalen.Kui/Kui.g.cs` from kui's catalogue (`kui_catalog`,
`kui_catalog_props`, `kui_catalog_has`) and headers: one method per element
a binding may describe (kui_element's rule: what a layout file holds, plus
list, item and cell; 56 of 62 today), a props struct per element with
exactly the properties it takes, typed by the catalogue (numbers, true or
false, `Length`, `Edges`, `Color`, an enum per set of choices and per
element's variants), the C structs the binding passes laid out by
`offsetof`/`sizeof` (so they can't drift), and kui's constants. `make
kui-cs-binding-test` regenerates it and fails when the committed file
differs, as `docs/KUI_CATALOG.md` is held to the catalogue.

Each element method writes its properties as text and calls
`kui_element`, kui's one by-name entry for bindings (the Lua binding
uses the same). kui checks every name and value and refuses a wrong one
with its reason, which becomes a `KuiException`; the C# side holds no
second copy of kui's rules.

### 7.2 Calling kui

kui is linked statically into each program from the musl bridge
(`libkovalen-musl.a`), named in `Kovalen.Kui.props`; "kui" is a
DirectPInvoke library, so NativeAOT emits direct calls resolved at link
time (no `dlopen` on Kovalen) and every signature is blittable. kui calls
view and update through `[UnmanagedCallersOnly]` functions with a
`GCHandle` of the app as `user`; no exception crosses into C. The binding's
sources are compiled into each program (`<Import
Project="../Kovalen.Kui/Kovalen.Kui.props" />`), not built as a separate
assembly.

### 7.3 Messages, undo, failures

Messages are names (`Msg = "add"`), numbered for kui per app. Undo, when
the app turns it on, follows kui's own (TOOLKIT.md "UNDO") as the Lua
binding does: kui's state is an 8-byte generation number, and the binding
keeps the app's `Copy()` for each generation kui can bring back, freeing
what `kui_undo_states` no longer lists. (Writing this found the same bug
in the Lua binding - a copy kui still needed was dropped by the sweep
after 256 undoable steps - fixed there too, K641.) A view or update that
throws shows "This app stopped working" with the reason and a Quit button,
as a Lua app's does; `Run` returns 1 and says why on stderr.

### 7.4 The self-test

`PROGRAM --selftest` drives the app without a window
(`Tester<TState>`): the standard checks (two sizes, a meaning tree), then
the app's own with Lua's verbs - `Press`, `Type`, `Set` by key path,
`Tick`, `Undo`/`Redo`, `AsAgent`, `Meaning()`, `Paint`/`Pixels` (FNV-1a
64, golden.h's hash), `TryView` and `DescribeEveryElement`. cscounter's
self-test: the Lua counter's steps; this window against the C counter
(`reference.c` draws `counter_view` itself into the same theme) pixel for
pixel and meaning tree for meaning tree at four states; the golden hash
the C and Lua counters share (`0e2f3cd5865185c9`); a disabled Reset
refused with kui's words; an agent's press; 300 steps with kui's 100 undo
steps back and forth; every generated element accepted by kui; a wrong
value refused with kui's words. It passed on the build machine (the
binding run by .NET's JIT against a host build of kui) and runs on
Kovalen as `a_csharp_kui_counter_draws_the_c_counters_pixels`.

### 7.5 People and agents (docs/AI.md 3.1)

Every control has a key, so a test or an agent names it by path; the
meaning tree is kui's (honest state: Reset is disabled while there is
nothing to reset, and a press on it is refused with the rule); messages
carry their source (person, program, agent) to update; the person-only
property is in every props struct; undo is kui's, so an agent's step can
be taken back like the person's.

## 8. Measurements

(QEMU without KVM on the build machine, as `make bench` runs it; the
Legion will differ and is not measured yet. `make bench KBENCH=csharp`:
`src/proc/csharp_bench.c`.)

Start-up: spawn to exit of a program that prints nothing (`quiet`),
4 CPUs, 3 boots x 3 rounds x 21 runs; the median of the nine medians
(the range of the nine in brackets), 24 December 2026:

| Program | Start to exit |
|---|---|
| muslhello (C, musl) | 23.8 ms (21.0-30.0) |
| rusthello (Rust std) | 62.4 ms (59.6-77.6) |
| cshello (C#, NativeAOT) | 363 ms (333-386) |

A C# program costs about 0.3 s more to start under QEMU without KVM. Not
broken down yet (K650): likely the GC's start (its 1 GiB reservation and
the first regions committed and touched), the runtime's threads (the
finalizer, the GC's background thread) and the program's 2 MB of pages
faulted in. Measure on the Legion first, then `profile`.

Size (bytes; as linked / `strip --strip-debug`, what the image carries /
`strip --strip-all`):

| Program | As linked | On the image | No symbols |
|---|---|---|---|
| muslhello | 918,224 | 156,448 | 137,016 |
| rusthello | 5,283,848 | 620,312 | 508,264 |
| cshello | 7,408,328 | 2,056,296 | 1,303,112 |
| cstests | 13,779,424 | 5,707,648 | 3,104,104 |
| cscounter | 10,066,256 | 2,995,160 | 2,079,176 |

cshello's 2 MB is mostly NativeAOT's runtime, the GC and the parts of the
base library any program pulls in (strings, exceptions with stack traces,
the console); the symbols are kept for crash reports (section 2.4).
cscounter adds kui, the binding and its C reference drawing (about
0.9 MB).

## 9. Licences

Nothing of the SDK ships. What a C# program carries: its own code, the
parts of .NET's base library and NativeAOT's runtime it uses (MIT, .NET
Foundation), with the code .NET itself took from others under the notices
in its `THIRD-PARTY-NOTICES.TXT` (all permissive: MIT, BSD, zlib, Apache
2.0 with the LLVM exception for libunwind, Unicode, Boost; nothing GPL);
Kovalen's musl (MIT) and, with Kovalen.Kui, kui (MIT, this repository).
The test programs are on the C# test image only, so no stick carries them
and `/res/licenses` does not list .NET yet; the first C# program that
ships must add .NET's `LICENSE.TXT` and `THIRD-PARTY-NOTICES.TXT` there
(K647).

## 10. Not done, and open

- K640: the kernel change of section 4 needs a fresh security review.
- K641: the Lua binding's undo sweep (fixed; found while writing this).
- K642: an app outside this repository: the SDK side (`make app-sdk`
  carrying Kovalen.props, the wrappers and the binding; a C# app template
  and `.kapp` packaging) is not done.
- K643-K647: section 5's gaps, the Legion, licences when one ships.
- K648: the runtime's cookie stays writable (section 2.4); a kernel
  alternative (letting a program make one page of its own read-only data
  writable once) would need its own security design.
- K649 (done): `/dev/urandom` and `/dev/random` read the kernel's
  generator (src/fs/devfs.c); C# programs still read `getrandom`
  (section 2.4).
- K650: a C# program's start-up time (section 8), not broken down yet.
- K651: the GC's decommitted pieces never merge with their reservation;
  measured small (at most 76 regions in the soak), watched.
