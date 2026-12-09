# musl on Kovalen

This is the design of Kovalen's port of musl 1.2.5: the C library for
programs written for Unix (POSIX and Linux), so they can be built for
Kovalen without being rewritten. Kovalen's own programs keep their own
library (`user/lib`); musl is for *ported* programs. When the code and this
file disagree, one of them is a bug.

Status: **Phases 1 and 2 done.** Phase 1: this file, the fetch script, the
overlay, the compiler wrapper, a static hello world that runs in QEMU and
checks the start, TLS, stdio, malloc, clocks, random bytes. Phase 2: the
kernel additions of section 4.3, and the rest of the translation layer
(section 5.5) - threads, signals, files and folders, pipes, poll and
select, sockets, timers, posix_spawn, wait - checked by three test
programs and by musl's own test suite, libc-test (section 8). Phase 3
(section 7.3) waits for review.

## 1. The rules

1. **Linux compatibility lives in the C library only.** The kernel has no
   Linux system call ABI and gets none. musl's code asks for Linux system
   calls; a translation layer *inside musl* (`user/musl/overlay/src/kovalen/`)
   turns each into Kovalen's own calls (`src/abi/syscall.h`). A Linux
   binary still cannot run on Kovalen, and nothing in the kernel knows
   musl exists.
2. **The loader still refuses programs that are not Kovalen's.** Every
   Kovalen program now carries a mark - an ELF note (section 4) - and the
   loader refuses a file without it. musl's `crt1.o` carries the mark, so
   a program built with `kovalen-musl-gcc` has it; a program built for
   Linux does not.
3. **musl's source is never in the repository.** `tools/fetch_musl.sh`
   downloads the release tarball at a pinned version and checks its
   SHA-256 (`external/`, git-ignored). What the repository holds is the
   *overlay* (files that replace or add to musl's), a list of musl files
   to remove, and (later) patches.
4. **musl's public interface and ABI are kept exactly.** Headers,
   structure layouts, `errno` values, symbol names and calling conventions
   are musl's x86_64 ones, untouched: a port compiles as it would against
   musl on Linux. Only what is *below* the system call boundary changes.
5. **Kernel additions are Kovalen features**, designed and tested as such
   (KTESTs), useful to Kovalen's own programs too - never "Linux mode".

## 2. How it fits together

```
  ported program (unmodified C)
        |  printf, pthread_create, open, socket ...   (musl's API, musl's ABI)
  musl 1.2.5 (unchanged C, except the overlay)
        |  __syscall(SYS_write, ...)                  (Linux numbers, in registers)
  arch/x86_64/syscall_arch.h (overlay)
        |  static inline __kv_syscall(): hot calls translated inline
  src/kovalen/ (overlay): __kv_dispatch() - one switch on the Linux number
        |  syscall instruction with Kovalen numbers   (src/abi/syscall.h)
  Kovalen kernel
```

* `user/musl/overlay/` - files with the same paths as in musl's tree,
  copied over the unpacked tarball:
  * `arch/x86_64/syscall_arch.h` - musl's `__syscall0..6` call
    `__kv_syscall` instead of executing `syscall`.
  * `arch/x86_64/crt_arch.h` - musl's `_start`, plus the Kovalen note.
  * `src/internal/kovalen_syscall.h` - the inline fast paths (read and
    write on an fd already known, getpid, sched_yield, clock_gettime,
    futex wake, mmap) and the fd table's layout.
  * `src/kovalen/*.c` - the translation layer: `dispatch.c` (the switch,
    identity, limits, futexes, uname), `fd.c` (the fd table, read/write,
    fcntl, ioctl, lseek, dup), `memory.c` (mmap family), `time.c` (clocks,
    sleeping, getrandom).
  * The assembly files of musl's tree that execute `syscall` themselves,
    replaced by C files (`.c` wins over musl's `.s` once the `.s` is
    removed): `src/thread/x86_64/{__set_thread_area,__unmapself,clone,syscall_cp}.c`,
    `src/signal/x86_64/restore.c`.
* `user/musl/remove.list` - the musl files taken out: those `.s` files and
  `src/process/x86_64/vfork.s` (the generic `vfork` calls `fork`, which is
  ENOSYS).
* `user/musl/patches/*.patch` - patches applied after unpacking (none in
  Phase 1; the iconv fixes for CVE-2025-26519 are candidates).
* `tools/musl_check_syscalls.sh` - run after every build: fails if any
  file of the unpacked tree that is compiled for x86_64 still contains a
  `syscall` instruction outside the overlay. So a musl update that adds an
  assembly file with a raw system call cannot slip through untranslated.

### Why translate in the library

Because rule 1 says so, and because it keeps the cost where the benefit is:
Kovalen's kernel stays one ABI, tested one way; the translation is
ordinary user code that can be unit-tested, fuzzed and changed without a
kernel rebuild. The cost is a function call per system call (the fast
paths are inline) and that some Linux semantics must be emulated in user
space (fds, `O_APPEND`, `umask`, `dup`). Where emulation would be wrong
or slow, Kovalen grows a *native* feature (section 7).

## 3. Building

```
make musl            # build/musl/sysroot: libc.a, crt1.o, crti.o, crtn.o, include/
make musl-hello      # build/musl/bin/muslhello
tools/kovalen-musl-gcc -O2 -o prog prog.c
```

* `tools/fetch_musl.sh` downloads `musl-1.2.5.tar.gz` (SHA-256
  `a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4`) into
  `external/`, trying musl.libc.org and then mirrors (Debian's orig
  tarball is byte-identical); `MUSL_URL` overrides. `--check` only checks.
  The ISO build runs it when the tarball is missing.
* `user/musl/musl.mk` (included by the GNUmakefile) unpacks into
  `build/musl/src`, applies patches and the remove list, copies the overlay,
  and runs musl's own `configure` and `Makefile` out of tree in
  `build/musl/obj` (`--disable-shared`, `-O2 -g -fno-stack-protector`).
  Incremental: an overlay `.c` rebuilds its object; an overlay header or a
  `src/abi/` header deletes the objects (musl's Makefile tracks no header
  dependencies).
* The translation layer includes Kovalen's ABI headers (`abi/...`) through
  `-idirafter src`, after all of musl's include folders, so the two never
  mix: musl's headers win for every name they define. `_Static_assert`s in
  `dispatch.c` tie the numbers the inline header spells out to the ABI.
* `tools/kovalen-musl-gcc` is gcc with a specs file (like musl's own
  `musl-gcc`): musl's headers instead of the host's, `crt1.o crti.o
  crtbeginT.o ... crtend.o crtn.o`, `-static -no-pie`, 4 KiB max page size,
  `-z separate-code` (W^X: Kovalen's loader refuses a segment that is both
  writable and executable, or two segments sharing a page) and
  `-z noexecstack`. A port's build system uses it as `CC`.
* Programs built with musl that ship on the test ISO are listed in
  `MUSL_PROGRAMS` in the GNUmakefile (test-only, stripped and hashed like
  every program). Building the test ISO therefore needs the tarball:
  `make` fetches it once.

## 4. Kernel changes

### 4.1 The Kovalen mark (`src/abi/program.h`)

A `PT_NOTE` segment holding one ELF note: name `"Kovalen"`, type
`KOVALEN_NOTE_PROGRAM` (1), a 4-byte descriptor holding the ABI version
(`KOVALEN_NOTE_ABI`, 1). 24 bytes. The loader (`src/proc/elf.c`,
`elf_file.c`) requires at least one `PT_NOTE` segment of sane size inside
the file, reads each, and refuses the program with `-ENOEXEC` unless one
holds the mark. Kovalen's own programs get it from `user/lib/crt0.asm`
(section `.note.kovalen`) placed by `user/user.ld`; musl programs from
`crt1.o` (`crt_arch.h`). Before this, a static non-PIE Linux binary passed
the loader's structural checks; now it is refused before anything is
mapped.

Why a note: it is the standard ELF place for "which OS/ABI is this for"
(Linux's `.note.ABI-tag`, NetBSD's `.note.netbsd.ident`, FreeBSD's
`.note.tag`); it is in a loaded, read-only segment the loader already
walks; it is not a magic value in the ELF header (`EI_OSABI` would need
every tool to agree). A version field leaves room for an ABI change.

KTEST `programs_without_the_kovalen_mark_are_refused`; the ELF fuzzer
(`tools/fuzz/storage/fuzz_elf.c`) runs the note parser and its seeds have
marked, unmarked and two-note files.

### 4.2 The System V start (`process.c: push_arguments`)

A new program's stack is now the System V x86-64 initial stack, as every
C library expects: `argc`, `argv[]`, NULL, `envp[]` (empty: Kovalen passes
no environment yet), NULL, then the auxiliary vector:

| AT_ | value |
|---|---|
| PHDR, PHENT, PHNUM | the program headers (in the image, or a copy on the stack) |
| PAGESZ | 4096 |
| BASE, FLAGS | 0 |
| ENTRY | the entry point |
| UID, EUID, GID, EGID | the process's identity |
| SECURE | 0 |
| RANDOM | 16 random bytes (musl's stack protector and pointer guard) |
| HWCAP, HWCAP2 | CPUID 1 EDX, 0 |
| CLKTCK | 100 |
| PLATFORM | `"x86_64"` |
| EXECFN | the program's path |

`rdi`/`rsi` still carry `argc`/`argv`, so `user/lib`'s `crt0` is unchanged.
musl's `_start` reads `rsp`. The auxiliary vector is what lets musl find
its static TLS image (`AT_PHDR` → `PT_TLS`) with no special Kovalen code.

### 4.3 Phase 2

All Kovalen-native (any program can use them), each with KTESTs:

| Change | Where | KTEST |
|---|---|---|
| Boot modules: `BOOT_MAX_MODULES` 128 → 256 (memory regions 512); past the limit a module is dropped, counted and logged, and the boot goes on; `make_conf` reads the limit from the header | `boot/boot_info.[ch]` | `boot_modules_fit_up_to_the_limit_and_more_are_dropped_and_counted` |
| Environments: `PROCESS_SPAWN_ENVIRONMENT` gives a child an environment block (`struct process_spawn_env`); without it a child inherits its parent's (same account) or gets its account's default (PATH, HOME, USER, LOGNAME, LANG). It reaches the program as `envp` on the System V start; `user/lib` programs ignore it | `proc/environment.[ch]`, `syscall_spawn.c` | `src/proc/environment_test.c` |
| `THREAD_CREATE_EX` (set id, clear-and-wake id, no handle), `THREAD_SET_CLEAR_ID`, `THREAD_EXIT_RANGE` (end the thread and unmap its stack) | `abi/thread.h`, `proc/syscall.c` | `the_kernel_calls_pthreads_are_built_on_work` (threadtest) |
| `FUTEX_WAIT_NS` (nanoseconds; relative, absolute monotonic or absolute real-time; a bitset), `FUTEX_WAKE_MASK`, `FUTEX_REQUEUE` with an optional compare. A requeued sleeper's timeout stays clean (the waiter knows its current bucket) | `sync/futex.c` | the same |
| `SYS_CONSOLE_INFO` (89): the console's columns and rows (the screen's text window, or 80×25 marked as a guess), whether input/output are redirected, and its modes (line mode with echo: the only ones it has) | `proc/terminal.h`, `proc/syscall.c` | `the_console_tells_its_size_and_modes` |

The shared time page (section 7.1) is not done: Phase 3's benchmarks
decide whether `clock_gettime`'s cost matters.

## 5. The translation layer

### 5.1 Calls and errors

`syscall_arch.h`'s `__syscallN` are static inline and call
`__kv_syscall(n, a..f)`, itself static inline: a `switch` with the few hot
calls translated in place, everything else to the out-of-line
`__kv_dispatch`. Kovalen's error returns are `-errno` with Linux's values
except `EUNTRUSTED` (140), which becomes `EACCES`; the console calls'
`-1` becomes `EBADF` where Linux would say so.

Cancellation points: musl's `__syscall_cp_asm` (`syscall_cp.c`) keeps the
`__cp_begin`/`__cp_end`/`__cp_cancel` labels musl's cancellation handler
needs around one `syscall` instruction. It sets a thread-local flag and
calls the dispatcher; a blocking Kovalen call made while the flag is set
goes through `__kv_cp_syscall`, whose single `syscall` instruction sits
between the labels (section 5.5).

### 5.2 File descriptors

Kovalen has handles (128 per process); Linux has small-integer fds with
`dup`, `O_CLOEXEC` per fd and 0-2 meaning standard streams. The layer
keeps the fd table in user space: 1024 entries, each one 64-bit word
(handle, kind, flags), updated with atomic operations (no lock).
Handles are reference counted in user space, so `dup` never asks the
kernel, and the handle is closed when its last fd goes.

fds 0-2 start as "standard": on first use the layer asks the kernel what
the handle is (a pipe, a file, or nothing - then it is the console, used
through `CONSOLE_READ`/`CONSOLE_WRITE`, because Kovalen gives a program
handles 0-2 only when its output was redirected).

### 5.3 Memory, time, identity

Direct translations (table below). `brk` fails (mallocng then maps), which
is what musl does on any kernel refusing `brk`.

### 5.4 TLS

`arch_prctl(ARCH_SET_FS)` and musl's `__set_thread_area` →
`THREAD_SET_TLS`, the existing Kovalen call. musl lays out its TLS as on
Linux (variant II, the thread pointer at `%fs:0`).

### 5.5 Phase 2: what the layer adds

The files are `user/musl/overlay/src/kovalen/*.c` (one per area) and the
replaced musl sources `thread/x86_64/{clone,__unmapself,syscall_cp}.c`
and `process/posix_spawn{,p}.c`.

* **Threads** (`clone.c`): `clone` with pthread_create's flags →
  `THREAD_CREATE_EX` (TLS, the id written before the call returns, the
  clear-and-wake word for `pthread_join` and musl's thread list lock). A
  detached thread frees its own stack with `THREAD_EXIT_RANGE`.
* **Futexes**: WAIT and WAIT_BITSET → `FUTEX_WAIT_NS` (cancellable),
  WAKE(_BITSET) → `FUTEX_WAKE(_MASK)`, (CMP_)REQUEUE → `FUTEX_REQUEUE`.
  The PI operations are ENOSYS (K234).
* **Signals** (`signal.c`): the program's actions are kept in a table of
  the layer; the kernel is given one trampoline, called with Kovalen's
  `signal_info` and `signal_context`. It builds a Linux `siginfo_t` and
  `ucontext_t` (general registers in Linux's order, `fpregs` pointing at
  the saved FPU state, the blocked mask), calls the handler, and copies
  registers and mask back - so a handler that changes `uc_mcontext` (as
  musl's cancellation handler does) is obeyed. `SIGCANCEL` never gets
  `SA_RESTART`; when it lands at the end of a cancellable call that
  returned `EINTR`, the trampoline shows musl the instruction pointer of
  the `syscall` instruction, so musl acts on the cancel. `sigtimedwait`
  has no kernel call: temporary catching actions plus `SIGNAL_SUSPEND`
  (K238).
* **Timers** (`timer.c`): one helper thread of the layer (made with
  `THREAD_CREATE_EX`, every signal blocked, its own mapped stack) sleeps
  with `FUTEX_WAIT_NS` until the next deadline and sends the signal to
  the process or thread. 32 timers; slot 0 is `setitimer`/`alarm`.
* **Files and folders** (`file.c`): paths resolved in user space against
  the working folder or a dirfd's path; `struct stat` from `FILE_STAT`
  (`st_ino` a hash of the path, K236); `fcntl` locks on `SYS_LOCK`
  (per open file, K237); `pread`/`pwrite` as seek, transfer, seek back.
  fds 0-2 are resolved before the first handle is made, so a new handle
  never takes their numbers.
* **Waiting for several** (`poll.c`): `poll`/`select` build one
  `HANDLE_WAIT` (up to 128 handles). Files and folders are always ready;
  the console is polled in 20 ms slices of `CONSOLE_READ` with a timeout
  when mixed with handles, its read-ahead kept for the next `read` (K239).
* **Sockets** (`socket.c`): TCP and UDP over IPv4 on `SYS_SOCKET`,
  addresses and options translated; IPv6 and AF_UNIX are EAFNOSUPPORT.
* **The console** (`console.c`): `TIOCGWINSZ` from `SYS_CONSOLE_INFO`;
  `TCGETS` says canonical with echo; `TCSETS` accepts settings that keep
  them (K235).
* **Processes** (`process.c`, `posix_spawn.c`): `posix_spawn` works the
  file actions out in the parent (what the child's 0-2 and working folder
  will be), then `PROCESS_SPAWN` with the environment; `posix_spawnp`
  searches `PATH`. `wait4`/`waitid` → `SYS_WAIT` with Linux statuses
  (exit codes, and signal deaths as `WIFSIGNALED`). `execve` is spawn,
  wait, and exit with the child's status (a signal death is raised again);
  the pid changes (K240). `fork` stays ENOSYS.
* **Limits**: `RLIMIT_NOFILE` can be lowered and is enforced by the fd
  table; the other limits report what Kovalen allows.

## 6. The system call table

Every Linux system call musl 1.2.5 can make on x86_64 (those its source
names that exist on x86_64, plus the socket calls it reaches through
`socketcall`), and what Kovalen does with it. *Phases 1 and 2* are done;
*3* is the plan; *never* returns `ENOSYS` (or the error named) for the
reason given, and musl or the program copes as on a Linux kernel without
that call. musl's public `syscall()` function goes through the same
dispatcher, so a program calling it directly gets the same answers.

| Linux call | Phase | Kovalen |
|---|---|---|
| `arch_prctl` | **1 (done)** | ARCH_SET_FS → `THREAD_SET_TLS`; ARCH_GET_FS reads %fs:0; others EINVAL |
| `brk` | **1 (done)** | ENOMEM: no heap break; mallocng then uses mmap (as on any kernel refusing brk) |
| `clock_getres` | **1 (done)** | `CLOCK_OP_GET` / `CLOCK_OP_RESOLUTION`: REALTIME(_COARSE) → realtime, MONOTONIC(_RAW/_COARSE), BOOTTIME → monotonic, process/thread CPU clocks |
| `clock_gettime` | **1 (done)** | `CLOCK_OP_GET` / `CLOCK_OP_RESOLUTION`: REALTIME(_COARSE) → realtime, MONOTONIC(_RAW/_COARSE), BOOTTIME → monotonic, process/thread CPU clocks |
| `clock_nanosleep` | **1 (done)** | `CLOCK_OP_SLEEP` (ns, relative or TIMER_ABSTIME, remaining time on EINTR) |
| `close` | **1 (done)** | fd table entry freed; the Kovalen handle `HANDLE_CLOSE`d when its last fd goes |
| `dup` | **1 (done)** | fd table only (handles are reference counted in user space) |
| `dup2` | **1 (done)** | fd table only (handles are reference counted in user space) |
| `dup3` | **1 (done)** | fd table only (handles are reference counted in user space) |
| `execve` | **1 (done)** | spawn + wait + exit with the child's status (process.c; a signal death is raised again). The pid changes (K240) |
| `execveat` | **1 (done)** | as execve for AT_FDCWD or an absolute path; others ENOSYS |
| `exit` | **1 (done)** | `THREAD_EXIT` (the last thread's exit ends the process) |
| `exit_group` | **1 (done)** | `SYS_EXIT` |
| `fcntl` | **1 (done)** | `F_DUPFD(_CLOEXEC)`, `F_GETFD/SETFD`, `F_GETFL/SETFL` (O_NONBLOCK → `PIPE_SET_FLAGS` / `SOCKET_SETOPT`); locks (`F_SETLK(W)`, `F_GETLK`, OFD forms) → `SYS_LOCK`, per open file (K237) |
| `fork` | **1 (done)** | ENOSYS: Kovalen has no fork; `posix_spawn` is built on `SYS_SPAWN` (K240) |
| `futex` | **1 (done)** | WAIT/WAIT_BITSET → `FUTEX_WAIT_NS` (ns, relative or absolute, monotonic or realtime, bitset), WAKE/WAKE_BITSET → `FUTEX_WAKE(_MASK)`, (CMP_)REQUEUE → `FUTEX_(CMP_)REQUEUE`; PI ops ENOSYS (K234) |
| `getegid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `geteuid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getgid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getgroups` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getpid` | **1 (done)** | `SYS_GETPID`; inline fast path |
| `getrandom` | **1 (done)** | `SOCKET_RANDOM` in 256-byte pieces (flags ignored: never blocks) |
| `getresgid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getresuid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getrlimit` | **1 (done)** | read only: RLIMIT_STACK 256 KiB, RLIMIT_NOFILE 1024, others unlimited; lowering accepted but not enforced, raising above the maximum EPERM |
| `gettid` | **1 (done)** | `THREAD_SELF` (masked to 30 bits, as futex owner fields need) |
| `getuid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `ioctl` | **1 (done)** | `TIOCGWINSZ` (the console's size from `SYS_CONSOLE_INFO`), `TCGETS` (canonical, echo), `TCSETS*` (EINVAL unless ICANON and ECHO kept: K235), `FIONBIO`, `FIONREAD` |
| `lseek` | **1 (done)** | `FILE_SEEK`; ESPIPE for console, pipes, sockets |
| `madvise` | **1 (done)** | `MEMORY_ADVISE` (MADV_FREE as MADV_DONTNEED) |
| `membarrier` | **1 (done)** | ENOSYS: musl falls back to its signal-based barrier |
| `mmap` | **1 (done)** | `MEMORY_MAP` (prot/flags translated; a file fd → its handle); MAP_32BIT, MAP_HUGETLB → EINVAL; non-file fd → ENODEV |
| `mprotect` | **1 (done)** | `MEMORY_UNMAP` / `MEMORY_PROTECT` / `MEMORY_SYNC` |
| `msync` | **1 (done)** | `MEMORY_UNMAP` / `MEMORY_PROTECT` / `MEMORY_SYNC` |
| `munmap` | **1 (done)** | `MEMORY_UNMAP` / `MEMORY_PROTECT` / `MEMORY_SYNC` |
| `nanosleep` | **1 (done)** | `CLOCK_OP_SLEEP` (ns, relative or TIMER_ABSTIME, remaining time on EINTR) |
| `prlimit64` | **1 (done)** | read only: RLIMIT_STACK 256 KiB, RLIMIT_NOFILE 1024, others unlimited; lowering accepted but not enforced, raising above the maximum EPERM |
| `read` | **1 (done)** | fd table (below): console → `CONSOLE_READ/WRITE`, file → `FILE_READ/WRITE`, pipe/socket → their handle calls; inline fast path |
| `readv` | **1 (done)** | the same; writev gathers up to 4 KiB into one call (one console line stays whole) |
| `rt_sigprocmask` | **1 (done)** | `SIGNAL_MASK` (same `how` values, one 64-bit set) |
| `sched_yield` | **1 (done)** | `SYS_YIELD`; inline fast path |
| `set_tid_address` | **1 (done)** | `THREAD_SET_CLEAR_ID`; returns the tid |
| `setfsgid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setfsuid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setgid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setgroups` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setregid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setresgid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setresuid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setreuid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `setrlimit` | **1 (done)** | read only: RLIMIT_STACK 256 KiB, RLIMIT_NOFILE 1024, others unlimited; lowering accepted but not enforced, raising above the maximum EPERM |
| `setuid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `uname` | **1 (done)** | filled in user space: `Kovalen`, `kovalen`, release `0.3`, `x86_64` |
| `vfork` | **1 (done)** | ENOSYS: Kovalen has no fork; `posix_spawn` is built on `SYS_SPAWN` (K240) |
| `write` | **1 (done)** | fd table (below): console → `CONSOLE_READ/WRITE`, file → `FILE_READ/WRITE`, pipe/socket → their handle calls; inline fast path |
| `writev` | **1 (done)** | the same; writev gathers up to 4 KiB into one call (one console line stays whole) |
| `accept` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; `SOCKET_ACCEPT` |
| `accept4` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; `SOCKET_ACCEPT` with SOCK_NONBLOCK/CLOEXEC |
| `access` | **2 (done)** | `FILE_STAT` + the mode bits against `SYS_IDENTITY` |
| `adjtimex` | **2 (done)** | EPERM (Kovalen's time service sets the clock) |
| `bind` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `chdir` | **2 (done)** | `CHDIR`, `GETCWD` |
| `chmod` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `chown` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `clock_adjtime` | **2 (done)** | EPERM (Kovalen's time service sets the clock) |
| `clock_settime` | **2 (done)** | EPERM (Kovalen's time service sets the clock) |
| `clone` | **2 (done)** | `THREAD_CREATE_EX` (new: set/clear child id, no handle) for the flags pthread_create uses (thread/x86_64/clone.c); posix_spawn does not clone |
| `connect` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT (blocking calls cancellable) |
| `copy_file_range` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `faccessat` | **2 (done)** | `FILE_STAT` + the mode bits against `SYS_IDENTITY` |
| `faccessat2` | **2 (done)** | as faccessat (AT_EACCESS the same: one identity) |
| `fadvise64` | **2 (done)** | 0 (advice; EBADF for a bad fd) |
| `fallocate` | **2 (done)** | EOPNOTSUPP (posix_fallocate falls back to writing) |
| `fchdir` | **2 (done)** | `CHDIR` to the fd's path |
| `fchmod` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `fchmodat` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `fchmodat2` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `fchown` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `fchownat` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `fdatasync` | **2 (done)** | `FS_SYNC` |
| `flock` | **2 (done)** | `SYS_LOCK` (advisory, per open file) |
| `fstat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path, st_atime = st_mtime (K236); `FILE_FSTAT` for an fd |
| `fstatfs` | **2 (done)** | `FS_INFO` on the fd's path |
| `fsync` | **2 (done)** | `FS_SYNC` |
| `ftruncate` | **2 (done)** | `FILE_TRUNCATE` |
| `futimesat` | **2 (done)** | ENOSYS: no settable file times (K236) |
| `get_robust_list` | **2 (done)** | ENOSYS |
| `getcpu` | **2 (done)** | 0: Kovalen moves threads freely |
| `getcwd` | **2 (done)** | `GETCWD` |
| `getdents` | **2 (done)** | never called (musl uses getdents64) |
| `getdents64` | **2 (done)** | `DIR_READ` → linux_dirent64 (d_ino a hash of the path) |
| `getitimer` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241) |
| `getpeername` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `getpgid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `getppid` | **2 (done)** | `PROCESS_INFO`'s parent (0 for a program the kernel started) |
| `getpriority` | **2 (done)** | PRIO_PROCESS → `SCHED_GET_PRIORITY`/`SCHED_SET_PRIORITY` mapped to nice values; others EINVAL |
| `getrusage` | **2 (done)** | `CLOCK` process/thread CPU time as user time; children and the rest 0 |
| `getsid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `getsockname` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `getsockopt` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; options one by one, others ENOPROTOOPT |
| `gettimeofday` | **2 (done)** | clock_gettime(CLOCK_REALTIME) (musl itself uses clock_gettime) |
| `kill` | **2 (done)** | `SIGNAL_SEND`; pid 0 and -1 mean only ourselves (K238) |
| `lchown` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path) |
| `link` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `linkat` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `listen` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `lstat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path, st_atime = st_mtime (K236); symbolic links not followed |
| `mincore` | **2 (done)** | ENOSYS |
| `mkdir` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `mkdirat` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `mlock` | **2 (done)** | 0: Kovalen never pages memory out |
| `mlock2` | **2 (done)** | 0: Kovalen never pages memory out |
| `mlockall` | **2 (done)** | 0: Kovalen never pages memory out |
| `mremap` | **2 (done)** | ENOSYS: musl's realloc maps and copies |
| `munlock` | **2 (done)** | 0 |
| `munlockall` | **2 (done)** | 0 |
| `newfstatat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path, st_atime = st_mtime (K236) |
| `open` | **2 (done)** | `FILE_OPEN` (flags translated; O_APPEND → `FILE_APPEND`; dirfd resolved by its path) |
| `openat` | **2 (done)** | `FILE_OPEN` (flags translated; O_APPEND → `FILE_APPEND`; dirfd resolved by its path) |
| `pause` | **2 (done)** | `SIGNAL_SUSPEND` on the current mask |
| `personality` | **2 (done)** | 0 (PER_LINUX) only |
| `pipe` | **2 (done)** | `PIPE_CREATE` |
| `pipe2` | **2 (done)** | `PIPE_CREATE` (O_NONBLOCK → `PIPE_SET_FLAGS`, O_CLOEXEC kept in the fd table) |
| `poll` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239) |
| `ppoll` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239); the mask is set around the wait, not atomically |
| `prctl` | **2 (done)** | PR_SET_NAME/GET_NAME kept in user space; others EINVAL |
| `pread64` | **2 (done)** | seek, read/write, seek back (no positional call; two threads at once on one fd can disturb each other: K237) |
| `preadv` | **2 (done)** | seek, read/write, seek back (no positional call; two threads at once on one fd can disturb each other: K237) |
| `preadv2` | **2 (done)** | seek, read/write, seek back (no positional call; two threads at once on one fd can disturb each other: K237) |
| `pselect6` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239); the mask is set around the wait, not atomically |
| `pwrite64` | **2 (done)** | seek, read/write, seek back (no positional call; two threads at once on one fd can disturb each other: K237) |
| `pwritev` | **2 (done)** | seek, read/write, seek back (no positional call; two threads at once on one fd can disturb each other: K237) |
| `pwritev2` | **2 (done)** | seek, read/write, seek back (no positional call; two threads at once on one fd can disturb each other: K237) |
| `readahead` | **2 (done)** | 0 (advice; EBADF for a bad fd) |
| `readlink` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `readlinkat` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `recvfrom` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; MSG_PEEK/MSG_OOB EOPNOTSUPP |
| `recvmmsg` | **2 (done)** | one recvmsg after another |
| `recvmsg` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT (iovecs gathered; no ancillary data) |
| `rename` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `renameat` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `renameat2` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY); any flag (RENAME_NOREPLACE...) EINVAL |
| `rmdir` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `rt_sigaction` | **2 (done)** | `SIGNAL_ACTION` with the layer's trampoline: Linux siginfo and ucontext built and read back (signal.c); SIGCANCEL without SA_RESTART |
| `rt_sigpending` | **2 (done)** | signal.c: `SIGNAL_PENDING` / `SIGNAL_SUSPEND`; sigtimedwait from temporary catching actions + SIGNAL_SUSPEND (5 ms polls with a timeout; K238) |
| `rt_sigqueueinfo` | **2 (done)** | as kill: the value is not carried (K238) |
| `rt_sigreturn` | **2 (done)** | never called: the trampoline returns with `SIGNAL_RETURN` |
| `rt_sigsuspend` | **2 (done)** | signal.c: `SIGNAL_PENDING` / `SIGNAL_SUSPEND`; sigtimedwait from temporary catching actions + SIGNAL_SUSPEND (5 ms polls with a timeout; K238) |
| `rt_sigtimedwait` | **2 (done)** | signal.c: `SIGNAL_PENDING` / `SIGNAL_SUSPEND`; sigtimedwait from temporary catching actions + SIGNAL_SUSPEND (5 ms polls with a timeout; K238) |
| `sched_get_priority_max` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_get_priority_min` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_getaffinity` | **2 (done)** | every processor (`SYS_SYSTEM_INFO`); setaffinity accepted, not enforced (K240) |
| `sched_getparam` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_getscheduler` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_rr_get_interval` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_setaffinity` | **2 (done)** | every processor (`SYS_SYSTEM_INFO`); setaffinity accepted, not enforced (K240) |
| `sched_setparam` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_setscheduler` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `select` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239) |
| `sendfile` | **2 (done)** | read and write through a 4 KiB buffer (pread with an offset) |
| `sendmmsg` | **2 (done)** | one sendmsg after another |
| `sendmsg` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT (iovecs gathered; no ancillary data) |
| `sendto` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `set_robust_list` | **2 (done)** | accepted, not kept: a thread that dies holding a robust mutex ends the program on Kovalen (K234) |
| `setitimer` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241) |
| `setpgid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `setpriority` | **2 (done)** | PRIO_PROCESS → `SCHED_GET_PRIORITY`/`SCHED_SET_PRIORITY` mapped to nice values; others EINVAL |
| `setsid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `setsockopt` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; options one by one, others ENOPROTOOPT |
| `settimeofday` | **2 (done)** | EPERM (Kovalen's time service sets the clock) |
| `shutdown` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `sigaltstack` | **2 (done)** | `SIGNAL_ALTSTACK` |
| `socket` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `socketpair` | **2 (done)** | EOPNOTSUPP for AF_UNIX, else EAFNOSUPPORT: Kovalen has no local sockets yet |
| `splice` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `stat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path, st_atime = st_mtime (K236) |
| `statfs` | **2 (done)** | `FS_INFO` → struct statfs (f_files = blocks: no node counts) |
| `statx` | **2 (done)** | ENOSYS: musl uses newfstatat on x86_64 |
| `symlink` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `symlinkat` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `sync` | **2 (done)** | `FS_SYNC` |
| `sync_file_range` | **2 (done)** | 0 (advice; EBADF for a bad fd) |
| `syncfs` | **2 (done)** | `FS_SYNC` |
| `sysinfo` | **2 (done)** | `SYS_SYSTEM_INFO` (uptime, memory, processes) |
| `tee` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `timer_create` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241); SIGEV_THREAD timers are musl's own threads |
| `timer_delete` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241) |
| `timer_getoverrun` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241) |
| `timer_gettime` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241) |
| `timer_settime` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns 0, CPU-time timers EINVAL (K241) |
| `times` | **2 (done)** | `CLOCK` process CPU time |
| `tkill` | **2 (done)** | `SIGNAL_SEND_THREAD` (pthread_kill, pthread_cancel) |
| `truncate` | **2 (done)** | `FILE_TRUNCATE` (opened by path) |
| `umask` | **2 (done)** | kept in user space, applied to the mode of `FILE_OPEN` / `DIR_CREATE` |
| `unlink` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `unlinkat` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `utimensat` | **2 (done)** | ENOSYS: no settable file times (K236) |
| `utimes` | **2 (done)** | ENOSYS: no settable file times (K236) |
| `vmsplice` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `wait4` | **2 (done)** | `SYS_WAIT` for children started by posix_spawn; exit codes and signal deaths as Linux statuses |
| `waitid` | **2 (done)** | `SYS_WAIT` for children started by posix_spawn; WNOWAIT EINVAL (K240) |
| `epoll_create` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `epoll_create1` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `epoll_ctl` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `epoll_pwait` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `epoll_wait` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `eventfd` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `eventfd2` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `memfd_create` | 3 | `SHM_CREATE` as an fd (no name, no file operations but mmap/ftruncate) |
| `signalfd` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `signalfd4` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `timerfd_create` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `timerfd_gettime` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `timerfd_settime` | 3 | Phase 3, after a real program needs them: emulated on pipes + `HANDLE_WAIT` |
| `acct` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `capget` | never | ENOSYS: no Linux capabilities or namespaces |
| `capset` | never | ENOSYS: no Linux capabilities or namespaces |
| `chroot` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `delete_module` | never | ENOSYS: no loadable kernel modules, no port I/O from programs |
| `fanotify_init` | never | ENOSYS: no file change notification |
| `fanotify_mark` | never | ENOSYS: no file change notification |
| `fgetxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `flistxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `fremovexattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `fsetxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `getxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `init_module` | never | ENOSYS: no loadable kernel modules, no port I/O from programs |
| `inotify_add_watch` | never | ENOSYS: no file change notification |
| `inotify_init` | never | ENOSYS: no file change notification |
| `inotify_init1` | never | ENOSYS: no file change notification |
| `inotify_rm_watch` | never | ENOSYS: no file change notification |
| `ioperm` | never | ENOSYS: no loadable kernel modules, no port I/O from programs |
| `iopl` | never | ENOSYS: no loadable kernel modules, no port I/O from programs |
| `lgetxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `listxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `llistxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `lremovexattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `lsetxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `mknod` | never | ENOSYS: no device nodes made by programs (EPERM) |
| `mknodat` | never | ENOSYS: no device nodes made by programs (EPERM) |
| `mount` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `mq_getsetattr` | never | ENOSYS: no POSIX message queues |
| `mq_notify` | never | ENOSYS: no POSIX message queues |
| `mq_open` | never | ENOSYS: no POSIX message queues |
| `mq_timedreceive` | never | ENOSYS: no POSIX message queues |
| `mq_timedsend` | never | ENOSYS: no POSIX message queues |
| `mq_unlink` | never | ENOSYS: no POSIX message queues |
| `msgctl` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `msgget` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `msgrcv` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `msgsnd` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `name_to_handle_at` | never | ENOSYS: no file handles |
| `open_by_handle_at` | never | ENOSYS: no file handles |
| `pivot_root` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `process_vm_readv` | never | ENOSYS: no debugging of another process through the C library |
| `process_vm_writev` | never | ENOSYS: no debugging of another process through the C library |
| `ptrace` | never | ENOSYS: no debugging of another process through the C library |
| `quotactl` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `reboot` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `remap_file_pages` | never | ENOSYS: deprecated on Linux too |
| `removexattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `semctl` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `semget` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `semop` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `semtimedop` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `set_thread_area` | never | ENOSYS: not used on x86_64 (arch_prctl is) |
| `setdomainname` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `sethostname` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `setns` | never | ENOSYS: no Linux capabilities or namespaces |
| `setxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `shmat` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `shmctl` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `shmdt` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `shmget` | never | ENOSYS: no System V IPC (Phase 3 could build shm on `SHM_CREATE`) |
| `swapoff` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `swapon` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `syslog` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `umount2` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `unshare` | never | ENOSYS: no Linux capabilities or namespaces |
| `vhangup` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |

## 7. Phase 2 and 3 plans

### 7.1 Kernel additions (Kovalen-native, each with KTESTs) - done but the time page

| Addition | Why | Who else gains |
|---|---|---|
| `THREAD_CREATE_EX`: like `THREAD_CREATE`, plus a "set child tid" address written before the thread runs and a "clear child tid" address the kernel zeroes and futex-wakes when the thread ends; no handle (a detached kernel thread) | musl's `pthread_create` (`clone` with `CLONE_CHILD_SETTID`/`CLEARTID`): `pthread_join` and the thread list lock wait on that word | `user/lib`'s threads could drop their join handles |
| `THREAD_SET_CLEAR_ID` (the main thread's `set_tid_address`) | the main thread's exit wakes waiters too | - |
| `THREAD_EXIT_RANGE`: end the thread and unmap [base, base+len) | musl's `__unmapself` (a detached thread frees its own stack, which `mprotect` of the guard page split into two mappings) | user/lib detached threads |
| `FUTEX_WAIT_NS` (nanoseconds, relative or absolute, monotonic or realtime) and `FUTEX_WAIT_BITSET`-style mask | condition variable and `sem_timedwait` deadlines; Rust's std uses `FUTEX_WAIT_BITSET` with an absolute deadline | user/lib's timed waits |
| `FUTEX_REQUEUE` / `FUTEX_CMP_REQUEUE` | musl's condition variables (without it, a wake of all waiters: correct, thundering herd) | - |
| A shared, read-only time page (maybe) | `clock_gettime` with no system call (Linux's vDSO). Only if the benchmarks show the call matters | every program |

All of them exist in the kernel's own terms (wait queues with nanosecond
deadlines already exist: `wait_queue_wait_interruptible_ns`).

### 7.2 Phase 2: threads, signals, files, sockets, poll - done (section 5.5)

* **Threads**: `clone` → `THREAD_CREATE_EX`; `set_robust_list` accepted
  in user space.
* **Signals**: `rt_sigaction` → `SIGNAL_ACTION` with musl's `__restore_rt`
  (already Kovalen's `SIGNAL_RETURN`) as the restorer. Kovalen's signal
  frame differs from Linux's `ucontext_t`; the layer translates the
  `siginfo_t` and the `ucontext_t`'s general registers on the way in and
  out, keeping musl's ABI (a handler sees a Linux-shaped `ucontext_t`).
  `SIGCANCEL` (pthread_cancel) is installed without `SA_RESTART`, so a
  blocking call returns `EINTR` and musl's `__syscall_cp_c` acts on it.
* **Files**: `open`, `stat` family, directories, `pipe`, `fcntl` locks,
  `poll`/`select` on `HANDLE_WAIT`. `O_APPEND` emulated (seek-to-end under
  the fd's lock) unless Kovalen grows a native append flag.
* **Sockets**: `SYS_SOCKET`, `sockaddr` translated.
* **Processes**: `posix_spawn` → `SYS_SPAWN` (musl's `posix_spawn` uses
  `clone` + `execve`; the overlay replaces `src/process/posix_spawn.c`
  with one built on `SYS_SPAWN`, the file actions emulated where Kovalen
  has an equivalent), `waitpid` → `SYS_WAIT`, `system()`/`popen()` follow.
* **Tests**: libc-test (Rich Felker's musl test suite), built as one
  multi-call binary (each test's `main` renamed with `objcopy`, so it is
  one module on the test ISO), source fetched at a pinned revision with
  checksums like musl's; the KTEST runs it and compares against a list of
  expected failures kept in the repository.

### 7.3 Phase 3: a real program, benchmarks, fuzzing

* Port one real program (candidates: Lua, sqlite3's shell, or BusyBox's
  applets that need no fork) with its own build system and
  `CC=tools/kovalen-musl-gcc`.
* Benchmarks: system call cost (inline vs dispatch vs `user/lib`),
  malloc, stdio throughput, thread create/join, futex ping-pong.
* Fuzzing the translation layer on the host (the dispatcher is plain C:
  a host build with a fake kernel underneath).

## 8. Tests

* `make musl musl-hello` - builds musl and the first program;
  `tools/musl_check_syscalls.sh` fails the build on an untranslated
  `syscall`.
* KTESTs `a_program_built_with_musl_runs_on_the_console` and
  `a_program_built_with_musl_writes_to_a_redirected_output`
  (`src/proc/musl_test.c`): `muslhello` exits 0 having checked the start
  (arguments, auxiliary vector), static TLS, stdio, malloc (small, large,
  aligned), mmap/mprotect/munmap, libm and strtod, nanosleep, the clocks,
  getrandom, uname, getpid, isatty (console vs file), EBADF and ENOSYS.
* KTEST `programs_without_the_kovalen_mark_are_refused` and the ELF
  fuzzer's seeds (section 4.1).
* Phase 2's test programs (`user/musl/tests/`), each run by a KTEST in
  `src/proc/musl_test.c` that wants exit 0 and "NAME: all checks passed":
  - `muslthreads` (`musl_threads_mutexes_conditions_and_cancellation_work`):
    create and join, detached threads freeing their own stacks,
    thread-local storage, mutexes and condition variables (broadcast,
    timed waits), cancellation (also of a thread blocked in a read),
    barriers, semaphores, `pthread_once`, thread-directed signals, and a
    stress round of many threads hammering one mutex.
  - `muslsignals` (`musl_signals_handlers_waits_and_timers_work`):
    `SA_SIGINFO` handlers (the siginfo and ucontext built by the
    trampoline), raise and kill, the mask, `sigpending`, `sigsuspend`,
    `sigwait`/`sigtimedwait`, the alternate stack, `SA_RESETHAND`,
    `SA_RESTART` against `EINTR`, a handler changing the interrupted
    registers, `alarm`, `setitimer` and POSIX timers (SIGEV_SIGNAL and
    SIGEV_THREAD).
  - `muslfiles` (`musl_files_pipes_sockets_and_spawn_work`, run with its
    output in a file and again on the console): files and folders
    (open flags, stat, rename, links, readdir, truncate, `fcntl` locks
    and `flock`, `pread`),
    pipes, `poll`/`select`, TCP and UDP over loopback, `posix_spawn` with
    file actions and an environment, `waitpid`, `getenv`, the console's
    size and termios.
* **libc-test** (`musl_libc_test_has_no_unexpected_failures`): musl's own
  test suite at a pinned commit of a mirror (kraj/libc-test), every file
  SHA-256 checked (`user/musl/libc-test/SHA256SUMS`,
  `tools/fetch_libc_test.sh` → `external/`, never committed). The
  functional and regression tests (131; the dynamic-linking and
  memory-exhaustion ones are in `skip.txt`) are linked into one program,
  `libctest`, each test's `main` renamed with `objcopy`
  (`tools/build_libc_test.sh`). `libctest` runs each test in a process of
  its own (posix_spawn of itself, output through a pipe, a 10 s limit)
  and exits 0 only if every failure is listed in
  `user/musl/libc-test/expected-failures.txt` - with a reason and a debt
  row each - and no listed test passes (the list can only shrink).
  Today: 110 of 131 pass; the 21 expected failures are fork/vfork (5),
  no shell or tools (3), System V IPC and `/dev/shm` (6), robust and PI
  mutexes (3), `/dev/null` and `/dev/zero` (2), file times (1) and
  strptime's `%F %s %z`, which came after musl 1.2.5 (1).

## 9. Questions for review

Phase 1's eight questions were answered (all approved as proposed; the
console's real size and termios, the environment block and the boot
module limit were done in Phase 2). Phase 2's:

1. **Signals through a layer trampoline** (section 5.5): the kernel calls
   one trampoline per program, which builds Linux's `siginfo_t` and
   `ucontext_t`; Kovalen's signal frame is unchanged. The cost is a copy
   of about 1 KiB per signal. The alternative is a Linux-shaped frame
   from the kernel for marked musl programs.
2. **Timers on a helper thread** in each program that uses them (no
   kernel timer objects). The alternative is a kernel `SYS_TIMER`.
3. **`execve` as spawn + wait + exit** (the pid changes; the old program
   stays in memory until the new one ends). Fine for shells' `exec`, not
   for programs that check their pid across `exec`.
4. **Expected failures** of libc-test: the list in section 8. Which of
   K240 (fork), K242 (a shell), K243 (System V IPC, `/dev/shm`) and K244
   (`/dev/null`) should Phase 3 or later take on?

### Phase 1's questions (answered)

1. **The mark as a `PT_NOTE`** (section 4.1), required of *every* Kovalen
   program. Alternative: `EI_OSABI` in the ELF header (one byte, no
   segment, but `ld` sets it only with a custom emulation or a post-link
   patch).
2. **The fd table in user space** with user-space reference counts on
   handles. Consequence: `dup`'d fds share the *handle*, so the offset is
   shared as on Unix; but `O_NONBLOCK` set through one fd is per fd here
   (on Unix it is per open file). Fine until a program relies on it.
3. **Console fds**: fds 0-2 without a handle mean the console, used through
   `CONSOLE_READ`/`CONSOLE_WRITE`; `isatty` is true, `TIOCGWINSZ` says
   80×25, `TCGETS` is ENOTTY until Phase 2 gives the console a termios
   translation. Alternative: give every program real handles 0-2 (a
   kernel change for all programs).
4. **The planned kernel thread/futex calls** (section 7.1), especially
   `THREAD_CREATE_EX` returning no handle.
5. **`SIGCANCEL` without restart** (section 7.2) instead of porting musl's
   cancellation by instruction-pointer inspection as-is: the labels are
   kept, so both work; the question is which the kernel's signal frame
   should support.
6. **libc-test's source**: musl's git server refused connections from the
   build machine; a pinned mirror (a jsDelivr copy of the upstream
   repository, file by file with SHA-256 per file) is the fallback. Is a
   third-party mirror acceptable if every file is checksummed?
7. **Boot modules**: the test ISO carries 125 of the 128 modules the
   kernel accepts (`BOOT_MAX_MODULES`). Phase 2's libc-test binary makes
   126. Raise the limit (and `BOOT_MAX_MEMORY_REGIONS`, the make_conf
   check) now, or when it is reached?
8. **No environment** is passed to programs yet (`envp` is empty); musl's
   `getenv` returns NULL. A Kovalen-native environment block for
   `SYS_SPAWN` would be a Phase 2 kernel addition.

## 10. Known limits (PLAN.md debts)

K229-K233 (Phase 1): K229 (no environment at spawn) and K230 (futex
timeouts in milliseconds) are done in Phase 2, and K233 (the console's
fixed size, no termios) partly: the real size and a canonical termios,
no raw mode (K235). Open: `O_NONBLOCK` per fd (K231); a fixed 256 KiB
main stack (K232).

K234-K244 (Phase 2): no robust or priority-inheriting mutexes (K234); the
console has no raw or no-echo mode (K235); no inode numbers or settable
file times (K236); `pread`/`pwrite` and `fcntl` locks only approximate
POSIX (K237); signals: no `sigqueue` value, `sigtimedwait` polls, `kill`
reaches only ourselves (K238); `poll` on the console in slices and
`ppoll`'s mask not atomic (K239); no fork, process groups or sessions,
`execve` changes the pid, no affinity (K240); timers follow the monotonic
clock and count no overruns (K241); no shell or Unix tools (K242); no
System V IPC or `/dev/shm` (K243); no `/dev/null`, `/dev/zero` (K244).
