# Rust on Kovalen

How Rust programs are built for Kovalen and what of Rust's standard
library works on it (PLAN.md "Rust step 1"). Kovalen itself stays in C;
the goal is to run existing Rust programs, rebuilt from source on a PC.
When the code and this file disagree, one of them is a bug.

Status (December 2026): **step 1 done** - Rust's stock
`x86_64-unknown-linux-musl` standard library, cross-compiled on the PC,
linked against Kovalen's own musl and marked as a Kovalen program. No new
Rust target, no Linux ABI in the kernel, nothing of Rust in the kernel.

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
(its `Cargo.lock` is committed; nothing is fetched), one with a `main.rs`
alone through `kovalen-rustc` (edition 2021, `-C opt-level=2 -g -D
warnings`). Results go to `build/rust/bin/`, are checked (section 3.3),
then copied to `build/user/bin/` where the image rules strip and hash
every program. `make rust` builds them alone.

The programs are test programs (`RUST_PROGRAMS` in the GNUmakefile):
`rusthello` (a cargo crate) and `rusttests` (one file). They go on the
**test images only** - every image made from `build/limine-test.conf`, with
their own list of hashes `build/test/hashes.b2` (make_iso's sixth
argument) - so `make` (kovalen.iso) and `make release`, whose list of
hashes names every program in `PROGRAMS`, never need Rust installed. The
test images, and so `make test`, do: without rustc or the musl target the
build stops with a message saying what to install (from
`tools/kovalen-rust-env.sh`).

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
   is found at all: the disassembly was not readable).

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
`PT_INTERP`, and given a W+X segment.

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

Next (PLAN.md): the Redox survey (Rust step 2), `wordcraft-cli` (step 3),
then the egui backend.
