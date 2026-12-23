# Rust on Kovalen

How Rust programs are built for Kovalen and what of Rust's standard
library works on it (PLAN.md "Rust step 1"). Kovalen itself stays in C;
the goal is to run existing Rust programs, rebuilt from source on a PC.
When the code and this file disagree, one of them is a bug.

Status (December 2026): **step 1 done** - Rust's stock
`x86_64-unknown-linux-musl` standard library, cross-compiled on the PC,
linked against Kovalen's own musl and marked as a Kovalen program. No new
Rust target, no Linux ABI in the kernel, nothing of Rust in the kernel.
**Step 3 done** (section 9): WordCraft's command line, `wordcraft-cli`,
a real program of about 340 crates, built from its own sources unchanged,
converts .docx to text, PDF and PNG on Kovalen.

## 1. The idea

Rust's standard library for `x86_64-unknown-linux-musl` is written
against musl's C interface: it calls `open`, `pthread_create`,
`syscall(SYS_futex, ...)`, `posix_spawn` and so on. Kovalen already has a
musl whose interface is musl's exactly and whose Linux system calls become
Kovalen's inside the C library (docs/MUSL.md, rule 1). So Rust's prebuilt
standard library, linked against **Kovalen's** `libc.a` and `crt1.o`
instead of the Linux musl that ships with Rust's target, is a Kovalen
program:

```
  Rust program + Rust's std (prebuilt by the Rust project, unchanged)
        |  open, pthread_create, syscall(SYS_futex) ...   (musl's API)
  Kovalen's musl (libc.a, crt1.o with the Kovalen mark)
        |  translation layer (user/musl/overlay/src/kovalen/)
  Kovalen kernel (its own system calls only)
```

The kernel knows nothing about Rust: such a program is a musl program.
Nothing is fetched or committed for it: rustup installs the tool chain on
the PC, as it would for any Rust work.

## 2. Building a Rust program

Install Rust with rustup (https://rustup.rs) and the musl target once:

```
rustup target add x86_64-unknown-linux-musl
make musl                 # Kovalen's musl: build/musl/sysroot
```

The tests ran on Rust 1.97.0 (`KV_RUST_TESTED` in
`tools/kovalen-rust-env.sh`). Another version works if its musl target
is the same; the wrappers then say once that it is not the tested one.
The repository's make rules record `rustc -vV` (`build/rust/toolchain.txt`)
and rebuild every Rust program when it changes. Programs that ship
(Kovalen-apps) pin their tool chain with a `rust-toolchain.toml` in the
crate, which rustup follows.

### 2.1 One file: `tools/kovalen-rustc`

```
tools/kovalen-rustc --edition 2021 -O -o hello hello.rs
```

It is rustc with the target and the flags of section 3. Any other rustc
option can follow.

### 2.2 A crate: `tools/kovalen-cargo`

In the crate's folder:

```
/path/to/Kovalen/tools/kovalen-cargo build --release
# -> target/x86_64-unknown-linux-musl/release/NAME, a Kovalen program
```

It runs the PC's cargo with these set (for the target's crates only:
build scripts and procedural macros still run on the PC):

| Variable | Value |
|---|---|
| `CARGO_BUILD_TARGET` | `x86_64-unknown-linux-musl` |
| `CARGO_TARGET_X86_64_UNKNOWN_LINUX_MUSL_LINKER` | `tools/kovalen-musl-gcc` |
| `CARGO_ENCODED_RUSTFLAGS` | the flags of section 3, then the caller's own `RUSTFLAGS` or `CARGO_ENCODED_RUSTFLAGS` (cargo reads only one of them, so they are folded in, not lost) |
| `CARGO_PROFILE_DEV_PANIC`, `CARGO_PROFILE_RELEASE_PANIC` | `abort` |
| `CC_x86_64_unknown_linux_musl`, `AR_...` | `kovalen-musl-gcc`, `ar`: C code a crate builds with the `cc` crate is compiled against Kovalen's musl too |

Crates from crates.io are fetched by cargo on the PC as usual.

`CARGO_ENCODED_RUSTFLAGS` takes the place of every other source of
flags: cargo then ignores the `rustflags` of a crate's
`.cargo/config.toml` (and `[target...] rustflags`), without a word. Give
such flags to the wrapper in `RUSTFLAGS` (split on blanks, never expanded
as file names) or `CARGO_ENCODED_RUSTFLAGS`; it adds them after its own.

The same settings can go into a crate's `.cargo/config.toml` instead of
using the wrapper:

```toml
[build]
target = "x86_64-unknown-linux-musl"

[target.x86_64-unknown-linux-musl]
linker = "/path/to/Kovalen/tools/kovalen-musl-gcc"
rustflags = ["-C", "link-self-contained=no", "-C", "relocation-model=static",
             "-C", "target-feature=+crt-static", "-C", "panic=abort",
             "-L", "native=/path/to/a/folder/with/only/libunwind.a",
             "--cfg", "rustix_use_libc"]
```

(the wrapper makes that folder itself: `build/rust/unwind-<rustc commit>`,
section 3).

### 2.3 In this repository: `user/rust/` and `make rust`

`user/rust/rust.mk` builds every folder of `user/rust/`: one with a
`Cargo.toml` through `kovalen-cargo build --release --locked --offline`
(its `Cargo.lock` is committed; crates.io dependencies, pinned by SHA-256
there, are fetched first by `kovalen-cargo fetch --locked`; section 8),
one with a `main.rs`
alone through `kovalen-rustc` (edition 2021, `-C opt-level=2 -g -D
warnings`). Results go to `build/rust/bin/`, are checked (section 3.3),
then copied to `build/user/bin/` where the image rules strip and hash
every program. `make rust` builds them alone.

The programs are test programs (`RUST_PROGRAMS` in the GNUmakefile):
`rusthello` (a cargo crate), `rusttests` (one file) and `glowmoth` (a
game in a window, section 8). `user/rust/lib/` (crates programs use) and
`user/rust/patches/` (section 8) are not programs. They go on the
**test images only** - every image made from `build/limine-test.conf`, with
their own list of hashes `build/test/hashes.b2` (make_iso's sixth
argument) - so `make` (kovalen.iso) and `make release`, whose list of
hashes names every program in `PROGRAMS`, never need Rust installed. The
test images, and so `make test`, do: without rustc or the musl target the
build stops with a message saying what to install (from
`tools/kovalen-rust-env.sh`). `wordcraft-cli`, built from WordCraft's
fetched sources, has an image of its own (section 9).

### 2.4 Apps outside this repository

`make app-sdk` (docs/APPS-SDK.md) names the wrappers for an app
repository: `KOVALEN_RUSTC`, `KOVALEN_CARGO`, `KOVALEN_RUST_CHECK` and
`KOVALEN_RUST_NOTICES` (section 6). An app's Rust program is packed into
its `.kapp` like a C one.

## 3. The flags, and why

All in `tools/kovalen-rust-env.sh` (shared by both wrappers):

| Flag | Why |
|---|---|
| `--target x86_64-unknown-linux-musl` | Rust's own target, unchanged: its prebuilt standard library is the one used |
| `-C link-self-contained=no` | Rust's target carries its own musl (`self-contained/crt1.o`, `libc.a`): that is Linux's musl and must not be linked. With `no`, rustc leaves the C library and the start files to the linker |
| `-C linker=tools/kovalen-musl-gcc` | Kovalen's musl: its `crt1.o` with the Kovalen mark, `libc.a` with the translation layer; static, 4 KiB pages, code apart from data (W^X), no executable stack (docs/MUSL.md section 3) |
| `-C relocation-model=static` | the target's default with a static C library is a static PIE; Kovalen's loader puts a program at its link address (`-no-pie`), so the code needs no relocating start |
| `-C target-feature=+crt-static` | static (Kovalen has no dynamic linker). The target's default; said explicitly so a configuration cannot turn it off |
| `-C panic=abort` | a panic prints its message and calls `abort()` (SIGABRT): no unwinding through musl's frames, smaller programs (section 4) |
| `-L native=build/rust/unwind-<commit>` | a folder holding only Rust's `libunwind.a`, which the prebuilt standard library asks for (`-lunwind`, for backtraces). The folder it comes from (`self-contained/`) also holds Linux's `crt1.o` and `libc.a`, so it is never put on the search path itself. One folder per tool chain (its commit hash), so switching tool chains never links a stale copy |
| `--cfg=rustix_use_libc` | `rustix`, used by many crates (`tempfile`, terminal and file-watching crates), makes raw Linux system calls by default, around musl. This cfg makes it call libc - Kovalen's musl - instead |

rustc links with `-nodefaultlibs`, so gcc's `libgcc.a` is not linked;
gcc's `crtbeginT.o`/`crtend.o` are, as in every musl program (GCC's
runtime exception).

### 3.1 What the result is

`rusthello` as built (Rust 1.97.0): a static `ET_EXEC` at 0x400000, four
`PT_LOAD` segments (R, R+X, R, R+W; none writable and executable, each on
pages of its own), the `Kovalen` note (`NT_VERSION` 1) from `crt1.o`, a
`PT_TLS` segment (Rust's thread-locals and musl's), `PT_GNU_STACK` with no
size (the default 256 KiB main stack, docs/MUSL.md section 4.6) and
`PT_GNU_RELRO`.

### 3.2 PT_TLS

Kovalen's loader does not read `PT_TLS` and needs not: it passes the
program headers in the auxiliary vector (`AT_PHDR`, `AT_PHNUM`), and musl's
`__init_tls` (static programs) finds `PT_TLS` there and sets up the main
thread's block; `pthread_create` copies it for each thread (docs/MUSL.md
section 5.4). Checked by `rusttests tls`: 16 threads with their own
values, a 64 KiB thread-local, alignments of 64 and 4096 bytes in every
thread and in main.

### 3.3 The check after every link: `tools/rust_check_program.sh`

Every Rust program built here is checked before it goes on an image; the
build stops, naming the problem, if:

1. the Kovalen note is missing (not linked with Kovalen's `crt1.o`);
2. `__kv_dispatch` is missing (not linked with Kovalen's musl but with
   Rust's own Linux musl);
3. it is not a fixed-address static executable (`PT_INTERP`, `PT_DYNAMIC`
   or a PIE);
4. a `PT_LOAD` segment is writable and executable;
5. any function outside Kovalen's `libc.a` executes a `syscall`,
   `sysenter` or `int $0x80` instruction (or no system call instruction
   is found at all: the disassembly was not readable). A program that
   links Kovalen's own C libraries (the musl bridge, whose functions make
   Kovalen's system calls) names them after `libc.a`: their global
   functions are allowed by name, their local ones only by name and size
   (section 8.1).

Check 5 is a **lint**, not a proof. It reads the disassembly and trusts
symbol names: code made at run time or hidden in data is not seen, and a
crate's function that happens to share the name of one of musl's own
local helpers would pass. The guard that holds is the kernel's, where
every call is checked like any other.

The last one matters: a crate that makes a raw Linux system call itself
(inline assembly, the `sc` or `syscalls` crates, rustix without
`rustix_use_libc`, `linux-raw-sys` users) would reach Kovalen's kernel
with a **Linux** number in `rax`. The kernel does not refuse it as foreign
- it reads it as the Kovalen call with that number (Linux's `getpid` is 39,
Kovalen's 39 is a different call), with that call's permission checks, so
nothing is unsafe, but the program would misbehave in confusing ways. The older ways in
end the program: `int $0x80` meets a gate a program may not use (#GP,
SIGSEGV: only the breakpoint gate is open to ring 3), and `sysenter`
faults too (#GP on Intel, whose SYSENTER MSRs Kovalen never sets; #UD
on AMD in 64-bit mode). So all three are refused at build time instead.
`make rust-check-test` (part of `make test`) shows each refusal: a
program with an inline `syscall`, `int 0x80` and `sysenter` (all three
named), a program built for Linux by plain
`rustc --target x86_64-unknown-linux-musl` (no note), and copies of
`rusthello` stripped (no `__kv_dispatch`), made a PIE's type, given a
`PT_INTERP`, and given a W+X segment, and a raw call under the name of
one of the bridge's local helpers with the bridge given (named too).

The check runs in the make rules and is in the SDK
(`KOVALEN_RUST_CHECK`), not inside `kovalen-rustc`/`kovalen-cargo`: the
wrappers can't tell which of cargo's outputs is the program to ship.

## 4. What works

Each line is checked by a KTEST running the program in QEMU
(`src/proc/rust_test.c`; `rusttests PART` prints a `FAIL:` line per failed
check and ends with `rusttests PART: PASS (N checks)`):

| Part of std | What is checked | KTEST |
|---|---|---|
| start, console, exit | `rusthello`: std's start-up (poll on fds 0-2, SIGPIPE ignored, the stack-overflow handler's signal stack), output to the console and to a file, arguments | `a_rust_program_runs_on_kovalens_musl` |
| `std::thread` | 64 threads at once; 40 rounds of 16 under stress; 250 of the default 2 MiB stack alive at once, 8 rounds (2,000 threads; stacks promised on touch, K586; every promise back when the program ends); unique ids; names; stack sizes 128 KiB and 16 MiB (8 MiB of recursion), 1.5 MiB of recursion on the default stack; threads spawning threads; `thread::scope`; `park`/`unpark`, `park_timeout`; `available_parallelism` (`sched_getaffinity`) | `rust_threads_spawn_and_join_under_stress` |
| `std::sync` (futexes) | `Mutex` from 16 threads, `try_lock`; `Condvar` bounded queue (4 producers, 4 consumers), `wait_timeout_while`; `RwLock` really shared by 4 readers, invariant kept against 2 writers; `Barrier`; `mpsc` channels (8 senders), rendezvous `sync_channel(0)`, `recv_timeout`, disconnection; `OnceLock`, `LazyLock` initialised once | `rust_mutexes_condvars_rwlocks_and_channels_work` |
| `thread_local!` | own values per thread, a 64 KiB one, 64- and 4096-byte alignment, destructors at thread exit (std's own list on musl's pthread keys: musl has no `__cxa_thread_atexit_impl`) | `rust_thread_locals_are_per_thread_and_dropped_at_exit` |
| `std::fs` | `create_dir_all`, write, read, append, `sync_all`, seek (start, end, current), `set_len` both ways, 3 MiB in uneven pieces, metadata (file, folder, `symlink_metadata`, `modified`), `fs::copy` (std tries `copy_file_range`, gets `ENOSYS`, falls back), rename (plain, into a folder, over a file), `read_dir` with file types, `canonicalize`, error kinds (`NotFound`, `AlreadyExists`, a folder not empty, reading a folder), `remove_file`, `remove_dir`, `remove_dir_all` | `rust_files_and_folders_work` |
| `std::time` | `Instant` monotonic (100,000 samples; 8 threads; across threads), `sleep` of 1, 20 and 100 ms never short, `Instant` and `SystemTime` agree over 200 ms (in one of three tries: the wall clock is re-anchored to the real-time clock's second each minute and may step), the wall clock is a real date, a new file's time is now | `rust_time_is_monotonic_and_sleeps_hold` |
| `std::env` | arguments as given (with a space, UTF-8), `args_os`, `var`, `set_var`, `remove_var`, `vars`, seen by another thread, `current_dir`, `set_current_dir` (relative names follow), `temp_dir` is `/tmp` | `rust_arguments_and_environment_arrive` |
| allocation | a `Vec` grown to 32 MiB one push at a time, 48 MiB zeroed, 200,000 small boxes, `HashMap` and `BTreeMap` of 100,000 and 50,000, alignments up to 64 KiB, `try_reserve` of 1 TiB and of half the address space failing cleanly, 8 threads allocating at once | `rust_allocations_big_small_and_aligned_work` |
| `std::process` | `Command::output` (stdout, stderr, environment, exit code 7), `status`, piped stdin, `try_wait`, `kill` (the child ends by signal 9), a missing program is `NotFound` (std uses `posix_spawn`) | `rust_command_spawns_waits_pipes_and_kills` |
| `std::net` | TCP over 127.0.0.1: 10 clients, up to 27 KB each, `set_nodelay`, `shutdown(Write)`; a read time-out (`SO_RCVTIMEO`); `ConnectionRefused`; UDP both ways, `connect`ed; numeric `to_socket_addrs` | `rust_tcp_and_udp_work_over_loopback` |
| `HashMap`'s keys | `getrandom(GRND_INSECURE)` on a generator not yet seeded waits instead of panicking (K584); a fixed value hashes differently in two runs | `rust_hashmap_waits_for_an_unseeded_generator` |
| exit codes | `process::exit(0, 3, 255)`, `ExitCode::from(42)`, `main` returning `Err` (`Error: ...`, exit 1) | `rust_exit_codes_reach_the_parent` |
| panics | a panic in main or in a thread: std's message (`thread 'doomed' ... panicked at ...`), then SIGABRT; the program goes no further | `a_rust_panic_aborts_with_its_message` |
| stack overflow | a thread's stack runs into musl's guard page: std's SIGSEGV handler, on its own `sigaltstack`, says `thread 'deep' ... has overflowed its stack` and aborts | `a_rust_threads_stack_overflow_is_reported` |

`std::env::consts::OS` says `"linux"` and `cfg(target_os = "linux")` is
true: it is Linux's target. Crates therefore take their Linux paths (see
section 7).

## 5. Measurements

(23 December 2026, QEMU 8.2.2 without KVM on the build machine's Xeon,
4 processors and 1 GiB, as `make bench` runs it; the Legion will differ
and is not measured yet. `make bench KBENCH=rust`: `src/proc/rust_bench.c`;
results in `build/bench/NAME/`.)

**Sizes** (bytes; Rust 1.97.0, `opt-level=2`):

| Program | As linked (with `-g`) | Shipped on the test image (`strip --strip-debug`) | `strip --strip-all` |
|---|---|---|---|
| `muslhello` (C, Kovalen's musl) | 914,768 | 156,408 | 137,016 |
| `rusthello` (cargo crate) | 5,277,576 | 620,192 | 508,264 |
| `rusttests` (one file, 1,300 lines) | 11,414,008 | 1,233,808 | 967,152 |

std's share of a small program is about 470 KB stripped (formatting, the
panic machinery and its messages, `std::io`, the backtrace printer even
with `panic=abort`). Shipping strips debug information like every other
program; symbols stay so crash reports can name functions.

**Start-up** (a program started and waited for, output to a file; median
of 21, p10-p90 in brackets):

| | median |
|---|---|
| `muslhello quiet` | 19.2 ms (18.1-20.5) |
| `rusthello quiet` | 52.8 ms (50.9-55.3) |

The Rust program costs about 33 ms more under QEMU's emulation. std's own
set-up is only a few system calls; the rest is not broken down yet (K588:
most likely the bigger file's pages faulting in, and Rust's start-up
code). Measure on the Legion before changing anything.

**Threads and locks** (inside `rusttests bench`, one run each):

| | |
|---|---|
| `thread::spawn` + `join` (2 MiB stack: mmap, guard page, clone, futex wait) | 1,429 us |
| an uncontended `Mutex` lock + unlock | 38 ns |
| a channel's `send` + `recv` on one thread | 437 ns |

A first run measured 1,376 us, 31 ns and 236 ns: one run is noisy under
emulation, so compare with `tools/bench_compare.py` over several boots
(`BENCH_BOOTS`). Those numbers are from before K586 (stacks promised
whole); section 5.1 has the run after it.

**Threads at once:** with each stack promised whole, 81 threads of the
default 2 MiB stack fit on the 256 MiB test machine. Since K586 (musl's
thread stacks promised page by page as they are touched,
`MEMORY_ON_TOUCH`), 250 run at once - the per-program cap of 256 threads
(`PROCESS_MAX_THREADS`) is the limit now, not memory - and
`rusttests threads` runs 2,000 in rounds of 250.

### 5.1 After K586

Measured in QEMU (23 December 2026, wip/rust-step1), not on the Legion:

- `rusttests threads` (2,000 default-stack threads, 250 alive at once,
  each recursing a little; plus the rest of the threads part) passes on
  1 CPU (about 48 s) and on 4 CPUs (about 9 s), twice each; afterwards
  the machine's promised pages are back to what they were before.
- Thread spawn and join (`proc.rust_threads/thread_spawn_join`, 100
  threads): about 1.03 ms before K586 and 1.05-1.07 ms after, 3 boots
  each alternated (`tools/bench_ab.sh`'s loop): the same within the
  noise. A touched stack page now costs a promise check in the fault;
  a thread's stack touches few pages.
- The mm and proc benchmarks (`KBENCH=mm,proc`), 3 boots each: 6 better,
  2 worse, 43 the same within the noise. Neither change is in code K586
  touched: `proc.syscall/stat` +7.9% (file system), and
  `proc.rust_start/spawn_wait_muslhello`, whose before-side runs failed
  (the before image's suite refused: "runs did not exit 0"), so that
  row compares nothing. Three boots is fewer than the five a verdict
  needs; read these as "no visible cost", not as a measurement of gain.

## 6. Licences

A Rust program for Kovalen holds three works besides its own code; none
is GPL:

| Part | Licence | Where its text comes from |
|---|---|---|
| Rust's standard library (core, alloc, std and the crates they are built from: hashbrown, foldhash (Zlib), compiler_builtins, memchr, gimli, addr2line, miniz_oxide, rustc-demangle, ...) | Apache-2.0 OR MIT (foldhash: Zlib; core's Unicode tables: Unicode-3.0; a Fuchsia file: BSD-2-Clause, not built for this target) | `$(rustc --print sysroot)/share/doc/rust/COPYRIGHT-library.html` and `licenses/` beside it |
| LLVM's libunwind (`libunwind.a` of Rust's musl target, built from `src/llvm-project/libunwind`) | Apache-2.0 WITH LLVM-exception AND NCSA (Rust's `COPYRIGHT.html`, entry `src/llvm-project`) | `licenses/Apache-2.0.txt`, `LLVM-exception.txt`, `NCSA.txt` |
| musl (Kovalen's port) | MIT | `COPYRIGHT` in musl's tarball |

Rust's COPYRIGHT-library also lists `fortanix-sgx-abi` (MPL-2.0) and
`r-efi` (MIT OR Apache-2.0 OR LGPL-2.1-or-later): they are for the SGX and
UEFI targets and are not in a linux-musl program. The GPL texts in Rust's
`licenses/` folder belong to the compiler's own build, not to anything a
program links.

`tools/rust_notices.sh OUT` writes `rust-std.txt`, `libunwind.txt` and
`musl.txt` from those files (never typed in): what a package with a Rust
program carries as its `licenses/`, as kui-lua's notices are carried. The
Rust programs of this repository are test programs, on the test images
only, so no stick carries them and `/res/licenses` (tools/make_licenses.sh)
lists no Rust part yet; the first Rust program that ships adds its entry
there.

## 7. What does not work yet, and what is open

- **Not a target of our own.** `cfg(target_os = "linux")` is true, so
  crates take Linux paths: winit would choose X11 or Wayland, crates may
  read `/proc` or `/sys` (absent on Kovalen: they get `ENOENT`, most fall
  back). A Kovalen backend for such a crate needs a feature flag or a
  `[patch]` (PLAN.md's later `x86_64-unknown-kovalen` target would end
  this).
- **Raw system calls** outside musl are refused at build time (section
  3.3); `rustix` is told to use libc. A crate that cannot be told so needs
  a patch.
- **`std::process::Command`** works through `posix_spawn` only: options
  that make std fall back to `fork` (`pre_exec`, `uid`/`gid`,
  `process_group` with other options...) fail with the error `fork` gives
  on Kovalen (`ENOSYS`, docs/MUSL.md K240: no fork, by the owner's
  decision).
- **Thread stacks are promised as they are touched (K586, done; the
  owner's choice).** std gives a thread 2 MiB of stack; musl maps it with
  `MAP_STACK`, which Kovalen's musl turns into `MEMORY_ON_TOUCH`
  (abi/memory.h): each page is promised at its first touch, so a thread
  costs the stack it uses. The price is the one Linux's overcommit has:
  a thread that runs deep into its stack when the machine (or the
  program's resource group) has nothing left to promise ends the program
  (`EXIT_OUT_OF_MEMORY`, a line in the log naming it) instead of getting
  an error at `spawn`. No other program is ended for a refused promise
  (once promised, a page that finds no RAM is handled as any other: the
  biggest program may be ended for it, docs/MUSL.md), and the guard
  page still catches an overflow (the stack-overflow message). The
  thread's TLS and descriptor at the top of the stack are promised at
  `spawn`, so a thread that can't have them still fails there with
  `WouldBlock`. At most 256 threads per program (`PROCESS_MAX_THREADS`);
  the address space a program may set aside at all (eight times its
  memory limit, `PROCESS_MAPPED_LIMIT_PAGES`) bounds its stacks too.
- **`getrandom(GRND_INSECURE)` waits (K584).** std's `HashMap` asks with
  it and panics on `EAGAIN`, so on Kovalen it waits for the generator
  like a plain call and never returns unseeded bytes. Where the generator
  seeds slowly (no trusted CPU source and little timing jitter, so it
  waits for input events), a Rust service started at boot waits at its
  first `HashMap` until the generator is ready - possibly until a person
  types. `GRND_RANDOM | GRND_INSECURE` is refused (`EINVAL`), as on
  Linux.
- **`std::env::current_exe`** reads `/proc/self/exe`: it fails (`NotFound`)
  on Kovalen (K587, with thread names and backtraces below). Programs that
  need their own path use `args[0]`.
- **Thread names** (`Builder::name`) are kept by std and shown in its
  panic messages; musl's `pthread_setname_np` writes `/proc/.../comm`,
  which Kovalen does not have, so the name never reaches the kernel (std
  ignores the error).
- **Panics never unwind** (`panic=abort`): `catch_unwind` cannot catch,
  and a crate that needs unwinding (some test harnesses) does not work.
  `cargo test` on Kovalen is not a goal of step 1.
- **Backtraces** (`RUST_BACKTRACE=1`): std's symboliser reads the
  program's own file through `/proc/self/exe`, so it prints addresses at
  most. Not checked.
- **DNS names** in `to_socket_addrs` go through musl's resolver
  (`/etc/hosts`, then DNS): reported by `rusttests net`, not checked.
- **IPv6** (`[::1]`): Kovalen has no IPv6; std returns the error.

Next (PLAN.md): the Redox survey (Rust step 2), then egui over the
window back end (step 4's second half, section 8). `wordcraft-cli`
(step 3) is section 9.

## 8. Windows: winit and softbuffer (Rust step 4)

A Rust program opens Kovalen windows the way it would on Linux or
Windows: through [winit](https://github.com/rust-windowing/winit)
(windows, input, the event loop) and
[softbuffer](https://github.com/rust-windowing/softbuffer) (a picture
drawn on the processor, shown in the window). Both carry a Kovalen back
end, so the program's source is the ordinary one:

```toml
[dependencies]
winit = { version = "=0.30.13", default-features = false, features = ["rwh_06"] }
softbuffer = { version = "=0.4.8", default-features = false }

[patch.crates-io]   # Kovalen's back ends (tools/fetch_rust_crates.sh)
winit = { path = "../../../build/rust/crates/winit-0.30.13" }
softbuffer = { path = "../../../build/rust/crates/softbuffer-0.4.8" }
raw-window-handle = { path = "../../../build/rust/crates/raw-window-handle-0.6.2" }
```

### 8.1 The layers

| Layer | Where | What it does |
|---|---|---|
| The flat C interface | `user/wm/wm_flat.h`, `wm_flat.c` (in the musl bridge `libkovalen-musl.a`, and in `libkovalen.a`) | Kovalen's window client (`wm.h`) with nothing but numbers, sizes and plain structs across it, for other languages: windows are named by a number never used twice (a closed window's number is refused with `ENOENT`, never mistaken for a new one); `kvw_present` copies a picture in, clipped to the window, opaque, with up to 32 damage boxes (cut to the window; more become their union); `kvw_wait` gives one flat `struct kvw_event` (keys with their text, the pointer, focus, close, resize, visibility, the frame callback, settings, the desktop gone) or wakes up through a pipe another thread writes (`kvw_wake`). An ABI number and the event's size are checked at start. |
| `kovalen-window` | `user/rust/lib/kovalen-window` (MIT) | The safe Rust crate over it: `open`, `present`, `wait`, `set_size` ... return `Result`; every size and length is checked before it crosses; the C library is not thread-safe, so one lock guards it, and a thread blocked in `wait` is woken through the pipe when another thread needs the library (it waits at most 10 ms a slice when there is no desktop, and empties the pipe itself then). Neither side can starve the other: a waiter told to let go first looks for an event without waiting, and a thread calling the library nonstop yields (a bounded number of times) to a waiter about to take the lock, as std's Mutex is not fair. With no window open, a wait watches only the pipe and the time: wm.h disconnects when the last window closes, and that is "no windows now", not "the desktop is gone" (a program may close its last window and open another). Its `Key` enum mirrors the kernel's key codes, checked against the C side's count at start. |
| winit's back end | `user/rust/patches/winit-0.30.13/` (`src/platform_impl/kovalen/`, and `winit-0.30.13.patch`: `build.rs`, `Cargo.toml` and the platform lists) | winit 0.30's whole platform interface: `EventLoop` with `run_app`; `EventLoopProxy` (wakes the loop through the pipe), `ControlFlow::Wait`/`WaitUntil`/`Poll`, windows with title, size (asked sizes are kept between 64 and 4096 and on the screen; the answer comes as `Resized`), full screen, cursor icons, focus, scale factor (Settings' scale) and theme (Settings' look; both followed while running); keys as winit's `PhysicalKey`, `Key` (text with Shift, AltGr and dead keys applied by Kovalen), `location`, `repeat` and modifiers; the pointer (`CursorMoved`, `CursorEntered`/`Left`, buttons, the wheel in lines both ways, `MouseMotion`). `request_redraw` asks the desktop for a frame callback and delivers `RedrawRequested` when it comes (or after 250 ms if none does), so a program that redraws in every `RedrawRequested` runs at the screen's rate and no faster. What Kovalen has not (window position, maximize and minimize asked by the program - the person does them -, icons, IME, transparency, custom cursors, drag-resize from the program) is a no-op or `NotSupported`, as winit allows. |
| softbuffer's back end | `user/rust/patches/softbuffer-0.4.8/` | A buffer of the window's size in the program (`try_reserve`: a size the program cannot have is an error, not an abort); `present` and `present_with_damage` copy it into the window (damage outside is `DamageOutOfRange`); sizes above 4096 are `SizeOutOfRange`; `buffer.age()` is honest (1 after a present). |
| raw-window-handle | `user/rust/patches/raw-window-handle-0.6.2/` | A `Kovalen` window handle (the window's number) and display handle, so softbuffer and winit meet. |

Why pixels are copied rather than lent: the window's buffer is the
desktop's shared memory, which a resize replaces under the program
(`wm.c` unmaps the old one while events are read); a Rust slice into it
could outlive it. One copy per frame of the damaged part is cheap next to
drawing it.

**How winit is told it is on Kovalen.** Rust's target says Linux, so
winit would choose X11 and Wayland. `tools/kovalen-cargo` and
`kovalen-rustc` pass `--cfg=kovalen` (section 3), and the patched crates
choose Kovalen by it (`cfg(kovalen)` in code, `[target.'cfg(kovalen)']`
in their `Cargo.toml`, so no X11, Wayland or `calloop` crate is even
built). Built without it (a plain cargo), `kovalen-window`'s build stops
with a message.

**The patched crates are not committed.** `tools/fetch_rust_crates.sh`
fetches each `.crate` from crates.io into `external/rust-crates/`, checks
its SHA-256 (the one crates.io's index publishes), unpacks it into
`build/rust/crates/`, applies `NAME-VERSION.patch` and copies
`NAME-VERSION/` over it; `rust.mk` runs it again when a patch changes.
A patch must fit exactly (`patch -F0`, no fuzz), and a crate folder that
is missing is fetched again even if the stamp is there. The other
dependencies are plain crates.io crates in the program's `Cargo.lock`
(with their SHA-256s), fetched by `kovalen-cargo fetch --locked`: that
needs the network when cargo's cache is cold (K613), and cargo refuses
any crate whose bytes don't match the lock's checksum. They are, for glowmoth: `bitflags`, `cursor-icon`,
`dpi`, `smol_str`, `tracing`, `tracing-core`, `pin-project-lite` and, at
build time, `cfg_aliases`.

**The check after the link** (section 3.3) is given the bridge
(`libkovalen-musl.a`) as well: its functions make Kovalen's own system
calls through `kovalen.h`, as every native program does. Its global
functions are allowed by name, its local (static) ones only as local
functions of the same name AND size (a static name need not be unique);
anything else that makes one is still refused (`make rust-check-test`
checks a raw call under a bridge helper's name).

### 8.2 glowmoth, the test program

`user/rust/glowmoth`: a small original game (fly a moth to the lanterns
before they burn out; each one that goes out lets in another shade, and
three touches end the night). It is a plain winit + softbuffer program -
the same `main.rs` would build for Linux or Windows - drawing a 640x400
picture scaled to the window (arrows or WASD, or the pointer; Enter or a
click starts, Space pauses, Esc quits). It is on the test images only
(`RUST_PROGRAMS`).

`glowmoth --selftest [--golden-out DIR]` (KTEST
`rust_window_game_plays_resizes_and_closes`, `src/proc/rust_window_test.c`):

1. The game alone: its rules (a lantern scores, a pause stops the game,
   keys and the pointer move the moth, a shade costs one life and not
   two, the last life ends the game, the best score is kept) and three
   golden pictures (title, a scripted game, the end; golden.h's FNV-1a,
   saved as BMP/PNG with `--golden-out`).
2. In a real window, what a careless program may do: a 1x1 window
   (raised to 64), a 100000x100000 one (cut to the screen), back to
   640x400 (each answered by `Resized`); a 5000x5000 softbuffer buffer
   (`SizeOutOfRange`); a picture for a window closed a moment before
   (`ENOENT`), its size and title (errors), a second close (nothing); a
   short picture, a picture of no size and one too wide (refused); damage
   boxes at `i32::MAX`, negative, empty and of `u32::MAX` size (cut to the
   window); a title with a NUL and one too long (cut); a window and a
   size too big (refused). Then another thread wakes the event loop,
   which waits with no time limit and draws nothing of its own: 20 user
   events through `EventLoopProxy` (each must arrive, in order) and a
   `request_redraw` (its `RedrawRequested` must come).
3. Played by the test as a person would, while a second thread of the
   program calls the window library nonstop: Enter, the right arrow
   held, Space twice, the pointer across the window, a click, Super+Up
   (maximize: the program checks it got bigger), F2 and Alt+F4. On F2
   the program shows a picture whose every pixel says where it is in the
   window; the test reads it back from the framebuffer around the
   screen's middle, so a copy with a wrong offset or stride fails. On
   Alt+F4 the program closes its last window inside the event loop, runs
   300 ms with none, opens a new one, shows a frame in it and ends with
   exit code 0. The exit code's bits say what was missed; the summary
   line counts frames, wake-test events and the other thread's calls.

A screenshot of a test: `TEST_MONITOR=PATH make test-one KTEST=...` puts
QEMU's monitor on a Unix socket; the test logs `rust_window_test:
glowmoth is playing` while the maximized game runs, and a `screendump
FILE.ppm` sent to the socket then takes the picture.

**Sizes** (Rust 1.97.0, `opt-level=2`): glowmoth is 7,665,120 bytes as
linked with `-g`, 1,088,968 shipped (`strip --strip-debug`) and 887,152
with `strip --strip-all` - about 380 KB more than `rusthello` stripped
the same way, for winit, softbuffer, the game, its self-test and the window client.

**Licences** (`cargo metadata` on the program; nothing GPL, LGPL, AGPL or
MPL): winit Apache-2.0; softbuffer, bitflags, smol_str MIT OR Apache-2.0;
raw-window-handle, cursor-icon MIT OR Apache-2.0 OR Zlib; dpi Apache-2.0
AND MIT; tracing, tracing-core, cfg_aliases MIT; pin-project-lite
Apache-2.0 OR MIT; kovalen-window and glowmoth MIT. Kovalen's changes to
the three patched crates are under each crate's own licence. glowmoth is
a test program, so no stick carries these yet; the first Rust program
with a window that ships adds their notices (`tools/rust_notices.sh`) and
`/res/licenses` entries.

### 8.3 What is open

- **egui** (the step after this, PLAN.md Rust step 4): egui with a
  processor renderer (egui's shapes into the softbuffer picture) on top
  of this back end, then our clipboard and file dialogs - the way to
  WordCraft (K610).
- **The clipboard, drag and drop, IME and text input fields** are not in
  the flat interface yet (winit has no clipboard of its own; egui will
  need ours; K611).
- **One window per program in the test**: the back end handles several
  (up to Kovalen's 8 per program), but only one is tested.
- **The starvation test is weak** (K614): it runs a thread calling the
  library nonstop during play, but the old code passed it too.
- **Building the test images fetches crates** from crates.io when
  cargo's cache lacks them (K613).
- **Not on the Legion yet**; frame pacing and the picture's copy cost are
  measured there first (K612).

## 9. WordCraft's command line: `wordcraft-cli` (Rust step 3)

[WordCraft](https://github.com/storytold/wordcraft) is a word processor
written in Rust (MIT OR Apache-2.0). Its command line, `wordcraft-cli`,
drives the same document engine as the app without a window: it reads
and writes .docx (and Markdown, HTML, text, ODT, RTF...), lays pages out,
and draws them to PDF and PNG on the processor. It is the first real Rust
program on Kovalen: about 340 crates (XML, ZIP, DEFLATE, text shaping
with harfrust, ICU, page layout, a PDF writer, a rasteriser, PNG), built
from WordCraft's sources **unchanged**, with no patch and no feature
changed, for the stock `x86_64-unknown-linux-musl` target on Kovalen's
musl (sections 1-3). Nothing in Kovalen's musl or kernel needed a Rust
or WordCraft special case; the one kernel change is the size cap on a
program file (`PROGRAM_FILE_MAX`, 16 to 128 MiB: the pages are mapped on
first touch from the file's page cache, so a big file costs no memory by
itself).

### 9.1 How it is built

`user/rust/wordcraft.mk` (included by `rust.mk`; `make
build/rust/bin/wordcraft-cli`):

1. `tools/fetch_wordcraft.sh` downloads GitHub's archive of commit
   `c2505f8a` (WordCraft 0.22.0) into `external/` and checks its SHA-256
   (compared file by file with a git clone at that commit when the hash
   was taken). It is unpacked into `build/wordcraft/src-COMMIT/`.
2. `tools/fetch_wordcraft.sh --crates` runs `cargo fetch --locked` for
   Kovalen's target and the PC's (build scripts): the crates
   WordCraft's `Cargo.lock` names, every crates.io one checked against
   the SHA-256 in the lock file, the git ones (WordCraft's craft-libs,
   craft-ai-integrations, its egui and winit forks) at the full commit the
   lock file names. They go into `build/wordcraft/cargo-home` (CARGO_HOME;
   about 1.1 GB with the unpacked sources), never into git.
3. `tools/rust_licence_check.py` lists every crate the program links
   (`cargo tree`, normal dependencies without procedural macros) with its
   licence into `build/wordcraft/licences.txt` and stops the build on
   anything not permissive (section 9.4).
4. `tools/kovalen-cargo rustc --release --locked --offline -p
   wordcraft-cli -- -C link-arg=-Wl,-z,stack-size=8388608`: WordCraft's
   own release profile (opt-level 3, thin LTO), nothing fetched, the lock
   file unchanged. The one flag of ours goes to the final link only (no
   crate is rebuilt for it): an 8 MiB main stack as on Linux (Kovalen's
   default is 256 KiB, docs/MUSL.md 4.6).
5. `tools/rust_check_program.sh` (section 3.3) passes: the Kovalen mark,
   static at 0x400000, W^X, and no `syscall` instruction outside musl -
   in 45 MB of code from 340 crates, including `ring`'s C and assembly,
   `rustix` (through libc, `rustix_use_libc`), `getrandom`, `mio` and
   `notify`/`inotify`.

The first build takes about 17 minutes on the build machine's 4
processors and needs about 3 GB of disk (the crates, cargo's 1.6 GB
build folder); later builds only relink.

### 9.2 What works, and the tests

The program is on an image of its own, `build/kovalen-wordcraft.iso`
(`make test-wordcraft`, part of `make test`; `REPEAT=N`, `TEST_SMP=4`):
74 MB as shipped, and boot files stay in RAM, so on the usual test images
it would take 74 of the test machine's 256 MiB from every test (it did:
`rusttests threads` stopped fitting its threads). The image carries
everything the test image does plus `wordcraft-cli`, and runs only the
seven KTESTs of `src/proc/wordcraft_test.c` (on the other test images
they say the program is not there; on an image that asks for them its
absence fails them):

| KTEST | What it checks |
|---|---|
| `wordcraft_cli_turns_markdown_into_a_word_file` | A Markdown sample the test writes (a title, sections, a list with bold and italic, a table, 60 long paragraphs) becomes a .docx made by WordCraft itself: a ZIP with `word/document.xml` and `[Content_Types].xml` |
| `wordcraft_cli_reads_the_text_of_a_word_file` | `text`: every line comes back, the formatting marks gone |
| `wordcraft_cli_says_what_a_word_file_holds` | `info`: JSON with 6 pages, 2049 words, 75 paragraphs; `inspect`: the structure as JSON with the text in it |
| `wordcraft_cli_writes_a_pdf` | `convert` to PDF: the `%PDF-` header, `%%EOF` at the end, `startxref` pointing at the cross-reference table, and as many page objects as `info` counts pages (6) |
| `wordcraft_cli_renders_a_page_as_png` | `render --page 1 --scale 1`: a PNG of 596 x 842 pixels (A4), the same bytes every run on 1 and 4 processors (its BLAKE2b is in the test); with the host disk there, it and a scale-2 render go to `build/golden/wordcraft-page1*.png` |
| `wordcraft_cli_refuses_broken_word_files_cleanly` | `text` and `convert` to PDF of an empty file, 8 KiB of garbage, the sample cut in half, without its last 100 bytes, a ZIP whose directory lies, without its first third: exit 1 with WordCraft's message ("not a valid zip package: ..."), nothing written, in about 0.3 s; the sample with 1 KiB overwritten: read as far as it goes (exit 0) or refused; afterwards the program still works |
| `wordcraft_cli_answers_version_and_usage_errors` | `--version`, a usage error (exit 2), a missing file (exit 1) |

Runs (23 December 2026, QEMU without KVM, 256 MiB, `make test-wordcraft
REPEAT=2`, each test twice in one boot): 1 processor 14/14, 4 processors
14/14, the page's hash the same in every run. On the usual test image the
seven say the program is not there, and the Rust tests pass as before
(`KTEST=rust_,a_rust,answers_version`, 15/15).

The environment is fixed for the tests (`WORDCRAFT_REGION=en-GB`: A4 paper
whatever the locale), so the page hash does not depend on the machine's
region.

### 9.3 Measurements

(23 December 2026, QEMU 8.2.2 without KVM on the build machine's Xeon,
1 processor, 256 MiB; one run each, two rounds agreed within 10 %. The
Legion will differ and is not measured yet.)

**Size** (bytes): as linked 73,728,488 (WordCraft's release profile has
no debug information, so this is the symbol table: crash reports name
functions); shipped (`strip --strip-debug`, as every program)
73,597,112; `strip --strip-all` 60,563,384. Of the stripped 60.7 MB:
code 45.5 MB, constants 11.2 MB (the 19 bundled fonts are 5.6 MB of
it), unwind tables 3.5 MB. The command line links
all of WordCraft's engine: the MCP server, Zotero, the network client
for downloadable fonts (`ureq`, `rustls`, `ring`), every picture codec,
ICU (K621).

**Time** (from spawn to exit, the sample's 6 pages):

| | |
|---|---|
| `--version` (start-up of a 74 MB program) | 150 ms |
| refusing a broken file | 250-350 ms |
| Markdown to .docx | 1.7-1.8 s |
| `text` of the .docx | 1.6-1.8 s |
| `info` / `inspect` | 2.7 s / 3.0 s |
| .docx to PDF (6 pages) | 3.0 s |
| page 1 to PNG at scale 1 / scale 2 | 3.0 s / 3.7 s |

Opening a document costs about 1.4 s more than starting the program; not
broken down (K624).

**Memory** (sampled every 10 ms by the test): to PDF at most 15 MiB
promised and 5.2 MiB of private pages in RAM; to PNG at most 26 MiB
promised and 14 MiB in RAM. The program's code and constants are shared
pages of the file's page cache (section 1 of docs/MUSL.md), not counted
there.

### 9.4 Licences

WordCraft is MIT OR Apache-2.0 (Kovalen takes it under MIT).
`tools/rust_licence_check.py` checks every crate it links at every
build; `build/wordcraft/licences.txt` is the full list (343 crates). By
licence (each crate counted once, a choice like "MIT OR Apache-2.0"
under its first):

- MIT and/or Apache-2.0 (with or without LLVM-exception, or a Zlib or
  0BSD choice): the great majority, WordCraft's own crates and its
  craft-libs among them.
- Unicode-3.0: ICU's crates and data (`icu_*`, `zerovec`, `tinystr`...),
  `unicode-ident` - as in Rust's own std.
- BSD-2/3-Clause, ISC, Zlib: `brotli`, `subtle`, `tiny-skia-path`,
  `exr`, `rustls-webpki`, `untrusted`, `zlib-rs`, `foldhash`...
- Others, permissive (outside PLAN.md section 7's list; the checker
  names each with why, K622): `xxhash-rust` (BSL-1.0), `notify` (CC0-1.0),
  `jpeg-encoder` (MIT OR Apache-2.0, AND IJG), `webpki-roots`
  (CDLA-Permissive-2.0, Mozilla's CA list as data), `memchr`, `walkdir`,
  `same-file`, `aho-corasick` (Unlicense OR MIT).
- **MPL-2.0: `option-ext` 0.2.0** (through `dirs` 7, used by
  craft-ai-agents for the user's folders). File-level copyleft: linking
  the unchanged file is allowed, its source stays available. On the test
  image only; the owner decides before anything that ships links it
  (K620).
- The fonts WordCraft embeds (19 files, 5.6 MB): Source Sans 3 and Source
  Serif 4 (Adobe), Inter and JetBrains Mono, all SIL OFL 1.1 in
  WordCraft's copies (their texts are in its `assets/fonts/`). OFL allows
  bundling fonts with software; the fonts may not be sold alone.

Nothing GPL, LGPL or AGPL is linked (`self_cell`, "Apache-2.0 OR
GPL-2.0-only", is not in the program). `fontconfig` is not linked either:
the crate that would use it loads it with `dlopen` at run time, which a
static Kovalen program cannot do, and WordCraft falls back to its bundled
fonts. wordcraft-cli is on a test image only: no stick carries it, so
`/res/licenses` has no entry for it yet.

### 9.5 Not done, and open

- Not tested on Kovalen: the MCP server (`mcp`), Zotero, `run` scripts,
  password-protected files, formats other than Markdown, .docx, text,
  JSON, PDF and PNG; the network (downloadable fonts) - K623.
- Hostile input beyond the seven broken files above is not covered: no
  ZIP bomb, no fuzzing of the .docx reader on Kovalen (WordCraft fuzzes
  its own parsers upstream) - K623.
- Size (K621) and the time to open a document (K624).
- On the Legion: not run yet.
