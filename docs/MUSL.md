# musl on Kovalen

This is the design of Kovalen's port of musl 1.2.5: the C library for
programs written for Unix (POSIX and Linux), so they can be built for
Kovalen without being rewritten. Kovalen's own programs keep their own
library (`user/lib`); musl is for *ported* programs. When the code and this
file disagree, one of them is a bug.

Status: **Phase 1 done** (this file, the fetch script, the overlay, the
compiler wrapper, a static hello world that runs in QEMU and checks the
start, TLS, stdio, malloc, clocks, random bytes). Phases 2 and 3 are
designs, waiting for review.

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

## 4. Kernel changes in Phase 1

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
needs around one `syscall` instruction, for the blocking calls Phase 2
routes through it; in Phase 1 it checks the cancel flag then dispatches.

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

## 6. The system call table

Every Linux system call musl 1.2.5 can make on x86_64 (those its source
names that exist on x86_64, plus the socket calls it reaches through
`socketcall`), and what Kovalen does with it. *Phase 1* is done; *2* and
*3* are the plan; *never* returns `ENOSYS` (or the error named) for the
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
| `execve` | **1 (done)** | ENOSYS: Kovalen replaces no process image (`MEMORY_EXEC` refused); Phase 2 may emulate execve as spawn + wait + exit |
| `execveat` | **1 (done)** | ENOSYS: Kovalen replaces no process image (`MEMORY_EXEC` refused); Phase 2 may emulate execve as spawn + wait + exit |
| `exit` | **1 (done)** | `THREAD_EXIT` (the last thread's exit ends the process) |
| `exit_group` | **1 (done)** | `SYS_EXIT` |
| `fcntl` | **1 (done)** | `F_DUPFD(_CLOEXEC)`, `F_GETFD/SETFD`, `F_GETFL/SETFL` (O_NONBLOCK → `PIPE_SET_FLAGS` / `SOCKET_SETOPT`); locks Phase 2 (`SYS_LOCK`) |
| `fork` | **1 (done)** | ENOSYS: Kovalen has no fork; `posix_spawn` (Phase 2) maps to `SYS_SPAWN` |
| `futex` | **1 (done)** | WAIT → `FUTEX_WAIT` (timeout rounded up to ms), WAKE → `FUTEX_WAKE` (inline); REQUEUE, WAIT_BITSET etc. Phase 2 |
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
| `ioctl` | **1 (done)** | `TIOCGWINSZ` (console 80×25), `FIONBIO`, `FIONREAD` (`PIPE_AVAILABLE`); `TCGETS` → ENOTTY until Phase 2 (termios) |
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
| `set_tid_address` | **1 (done)** | returns the tid; the clear-on-exit address needs `THREAD_SET_CLEAR_ID` (Phase 2) |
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
| `vfork` | **1 (done)** | ENOSYS: Kovalen has no fork; `posix_spawn` (Phase 2) maps to `SYS_SPAWN` |
| `write` | **1 (done)** | fd table (below): console → `CONSOLE_READ/WRITE`, file → `FILE_READ/WRITE`, pipe/socket → their handle calls; inline fast path |
| `writev` | **1 (done)** | the same; writev gathers up to 4 KiB into one call (one console line stays whole) |
| `accept` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `accept4` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `access` | 2 | `FILE_STAT` + the mode bits and `SYS_IDENTITY` |
| `adjtimex` | 2 | EPERM (the system clock is set by Kovalen's time service) |
| `bind` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `chdir` | 2 | `CHDIR`, `GETCWD` |
| `chmod` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `chown` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `clock_adjtime` | 2 | EPERM (the system clock is set by Kovalen's time service) |
| `clock_settime` | 2 | EPERM (the system clock is set by Kovalen's time service) |
| `clone` | 2 | `THREAD_CREATE_EX` (new: set/clear child tid, no handle) for the CLONE_VM|CLONE_THREAD flags pthread_create uses; anything else EINVAL/ENOSYS |
| `connect` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `copy_file_range` | 2 | ENOSYS: musl and programs fall back to read/write |
| `faccessat` | 2 | `FILE_STAT` + the mode bits and `SYS_IDENTITY` |
| `faccessat2` | 2 | as faccessat |
| `fadvise64` | 2 | 0 (advice) / EOPNOTSUPP (fallocate) |
| `fallocate` | 2 | 0 (advice) / EOPNOTSUPP (fallocate) |
| `fchdir` | 2 | `CHDIR`, `GETCWD` |
| `fchmod` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `fchmodat` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `fchmodat2` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `fchown` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `fchownat` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `fdatasync` | 2 | `FS_SYNC` |
| `flock` | 2 | `SYS_LOCK` |
| `fstat` | 2 | `FILE_STAT` / `FILE_FSTAT` → struct stat (no inode numbers yet, see debts) |
| `fstatfs` | 2 | `FS_INFO` |
| `fsync` | 2 | `FS_SYNC` |
| `ftruncate` | 2 | `FILE_TRUNCATE` |
| `futimesat` | 2 | ENOSYS until the file system keeps settable times |
| `get_robust_list` | 2 | accepted and remembered in user space (no kernel robust list); robust mutexes of a dead *thread* recovered by musl |
| `getcpu` | 2 | getaffinity: all CPUs from `SYS_SYSTEM_INFO`; set: EINVAL unless all; getcpu: 0 |
| `getcwd` | 2 | `CHDIR`, `GETCWD` |
| `getdents` | 2 | `DIR_READ` → linux_dirent64 |
| `getdents64` | 2 | `DIR_READ` → linux_dirent64 |
| `getitimer` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `getpeername` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `getpgid` | 2 | `SYS_PROCESS` queries; job control calls ENOSYS/EPERM where Kovalen has no sessions |
| `getppid` | 2 | `SYS_PROCESS` queries; job control calls ENOSYS/EPERM where Kovalen has no sessions |
| `getpriority` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `getrusage` | 2 | `CLOCK` process/thread CPU clocks |
| `getsid` | 2 | `SYS_PROCESS` queries; job control calls ENOSYS/EPERM where Kovalen has no sessions |
| `getsockname` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `getsockopt` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `gettimeofday` | 2 | not called by musl on x86_64 (it uses clock_gettime); clock_gettime |
| `kill` | 2 | `SYS_SIGNAL` SEND (process) / thread send; tkill is what pthread_kill and pthread_cancel use |
| `lchown` | 2 | `CHMOD` / `CHOWN` (by path; fd forms through the fd's path) |
| `link` | 2 | `SYS_LINK` |
| `linkat` | 2 | `SYS_LINK` |
| `listen` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `lstat` | 2 | `FILE_STAT` / `FILE_FSTAT` → struct stat (no inode numbers yet, see debts) |
| `mincore` | 2 | mincore: all resident; mlock family: 0 (Kovalen does not swap) |
| `mkdir` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `mkdirat` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `mlock` | 2 | mincore: all resident; mlock family: 0 (Kovalen does not swap) |
| `mlock2` | 2 | mincore: all resident; mlock family: 0 (Kovalen does not swap) |
| `mlockall` | 2 | mincore: all resident; mlock family: 0 (Kovalen does not swap) |
| `mremap` | 2 | ENOMEM unless shrinking (musl's realloc copies then) |
| `munlock` | 2 | mincore: all resident; mlock family: 0 (Kovalen does not swap) |
| `munlockall` | 2 | mincore: all resident; mlock family: 0 (Kovalen does not swap) |
| `newfstatat` | 2 | `FILE_STAT` / `FILE_FSTAT` → struct stat (no inode numbers yet, see debts) |
| `open` | 2 | `FILE_OPEN` (flags translated; dirfd other than AT_FDCWD resolved by the fd's path) |
| `openat` | 2 | `FILE_OPEN` (flags translated; dirfd other than AT_FDCWD resolved by the fd's path) |
| `pause` | 2 | rt_sigsuspend on the current mask |
| `personality` | 2 | 0 (PER_LINUX) only |
| `pipe` | 2 | `PIPE_CREATE` |
| `pipe2` | 2 | `PIPE_CREATE` |
| `poll` | 2 | `HANDLE_WAIT` (console: input readiness) |
| `ppoll` | 2 | `HANDLE_WAIT` (console: input readiness) |
| `prctl` | 2 | PR_SET_NAME/GET_NAME in user space; others EINVAL |
| `pread64` | 2 | seek + read/write under the fd's lock (no positional call yet) |
| `preadv` | 2 | seek + read/write under the fd's lock (no positional call yet) |
| `preadv2` | 2 | seek + read/write under the fd's lock (no positional call yet) |
| `pselect6` | 2 | `HANDLE_WAIT` (console: input readiness) |
| `pwrite64` | 2 | seek + read/write under the fd's lock (no positional call yet) |
| `pwritev` | 2 | seek + read/write under the fd's lock (no positional call yet) |
| `pwritev2` | 2 | seek + read/write under the fd's lock (no positional call yet) |
| `readahead` | 2 | 0 (advice) / EOPNOTSUPP (fallocate) |
| `readlink` | 2 | `SYS_LINK` |
| `readlinkat` | 2 | `SYS_LINK` |
| `recvfrom` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `recvmmsg` | 2 | loops over sendmsg/recvmsg |
| `recvmsg` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `rename` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `renameat` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `renameat2` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `rmdir` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `rt_sigaction` | 2 | `SIGNAL_ACTION` with `__restore_rt` as the restorer |
| `rt_sigpending` | 2 | `SYS_SIGNAL`'s PENDING / SUSPEND / WAIT / QUEUE / ALTSTACK |
| `rt_sigqueueinfo` | 2 | `SYS_SIGNAL`'s PENDING / SUSPEND / WAIT / QUEUE / ALTSTACK |
| `rt_sigreturn` | 2 | `SIGNAL_RETURN` (only from `__restore_rt`) |
| `rt_sigsuspend` | 2 | `SYS_SIGNAL`'s PENDING / SUSPEND / WAIT / QUEUE / ALTSTACK |
| `rt_sigtimedwait` | 2 | `SYS_SIGNAL`'s PENDING / SUSPEND / WAIT / QUEUE / ALTSTACK |
| `sched_get_priority_max` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `sched_get_priority_min` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `sched_getaffinity` | 2 | getaffinity: all CPUs from `SYS_SYSTEM_INFO`; set: EINVAL unless all; getcpu: 0 |
| `sched_getparam` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `sched_getscheduler` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `sched_rr_get_interval` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `sched_setaffinity` | 2 | getaffinity: all CPUs from `SYS_SYSTEM_INFO`; set: EINVAL unless all; getcpu: 0 |
| `sched_setparam` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `sched_setscheduler` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `select` | 2 | `HANDLE_WAIT` (console: input readiness) |
| `sendfile` | 2 | ENOSYS: musl and programs fall back to read/write |
| `sendmmsg` | 2 | loops over sendmsg/recvmsg |
| `sendmsg` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `sendto` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `set_robust_list` | 2 | accepted and remembered in user space (no kernel robust list); robust mutexes of a dead *thread* recovered by musl |
| `setitimer` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `setpgid` | 2 | `SYS_PROCESS` queries; job control calls ENOSYS/EPERM where Kovalen has no sessions |
| `setpriority` | 2 | `SYS_SCHED` priority levels mapped to nice values; other policies EINVAL |
| `setsid` | 2 | `SYS_PROCESS` queries; job control calls ENOSYS/EPERM where Kovalen has no sessions |
| `setsockopt` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `settimeofday` | 2 | EPERM (the system clock is set by Kovalen's time service) |
| `shutdown` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `sigaltstack` | 2 | `SYS_SIGNAL`'s PENDING / SUSPEND / WAIT / QUEUE / ALTSTACK |
| `socket` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `socketpair` | 2 | `SYS_SOCKET` (AF_INET/AF_INET6 TCP and UDP; AF_UNIX through Kovalen's local sockets if present, else EAFNOSUPPORT) |
| `splice` | 2 | ENOSYS: musl and programs fall back to read/write |
| `stat` | 2 | `FILE_STAT` / `FILE_FSTAT` → struct stat (no inode numbers yet, see debts) |
| `statfs` | 2 | `FS_INFO` |
| `statx` | 2 | `FILE_STAT` / `FILE_FSTAT` → struct stat (no inode numbers yet, see debts) |
| `symlink` | 2 | `SYS_LINK` |
| `symlinkat` | 2 | `SYS_LINK` |
| `sync` | 2 | `FS_SYNC` |
| `sync_file_range` | 2 | 0 (advice) / EOPNOTSUPP (fallocate) |
| `syncfs` | 2 | `FS_SYNC` |
| `sysinfo` | 2 | `SYS_SYSTEM_INFO` |
| `tee` | 2 | ENOSYS: musl and programs fall back to read/write |
| `timer_create` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `timer_delete` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `timer_getoverrun` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `timer_gettime` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `timer_settime` | 2 | a timer thread in user space + `SYS_SIGNAL` send (musl's SIGEV_THREAD timers use threads anyway) |
| `times` | 2 | `CLOCK` process/thread CPU clocks |
| `tkill` | 2 | `SYS_SIGNAL` SEND (process) / thread send; tkill is what pthread_kill and pthread_cancel use |
| `truncate` | 2 | `FILE_TRUNCATE` |
| `umask` | 2 | kept in user space, applied to the mode of `FILE_OPEN` / `DIR_CREATE` |
| `unlink` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `unlinkat` | 2 | `DIR_CREATE`, `DIR_DELETE`, `FILE_DELETE`, `RENAME` |
| `utimensat` | 2 | ENOSYS until the file system keeps settable times |
| `utimes` | 2 | ENOSYS until the file system keeps settable times |
| `vmsplice` | 2 | ENOSYS: musl and programs fall back to read/write |
| `wait4` | 2 | `SYS_WAIT` for children started by posix_spawn |
| `waitid` | 2 | `SYS_WAIT` for children started by posix_spawn |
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

### 7.1 Kernel additions (Kovalen-native, each with KTESTs)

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

### 7.2 Phase 2: threads, signals, files, sockets, poll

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

## 9. Questions for review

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

K229-K233 in PLAN.md: no environment at spawn; futex timeouts in
milliseconds until `FUTEX_WAIT_NS`; `O_NONBLOCK` per fd; a fixed 256 KiB
main stack (`RLIMIT_STACK` reports it, and cannot raise it); the console's
fixed 80×25 size and no termios.
