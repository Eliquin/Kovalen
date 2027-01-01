# musl on Kovalen

This is the design of Kovalen's port of musl 1.2.5: the C library for
programs written for Unix (POSIX and Linux), so they can be built for
Kovalen without being rewritten. Kovalen's own programs keep their own
library (`user/lib`); musl is for *ported* programs. When the code and this
file disagree, one of them is a bug.

Status: **Phases 1, 2 and 3 done.** Phase 1: this file, the fetch script,
the overlay, the compiler wrapper, a static hello world that runs in QEMU
and checks the start, TLS, stdio, malloc, clocks, random bytes. Phase 2:
the kernel additions of section 4.3, and the rest of the translation layer
(section 5.5) - threads, signals, files and folders, pipes, poll and
select, sockets, timers, posix_spawn, wait - checked by three test
programs and by musl's own test suite, libc-test (section 8). Phase 3:
`/dev` with `null`, `zero` and `shm` in the kernel (section 4.4; `random`
and `urandom` later, K649);
eventfd, timerfd, signalfd, epoll, memfd_create and a small-mapping arena
in the layer (section 5.6); Lua 5.4.7 built unchanged and run in QEMU;
benchmarks against `user/lib` (section 8.2); a host fuzzer of the layer's
conversions; crash resilience checks (section 8).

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
  `build/musl/obj` (`--disable-shared`, `-O2 -g -fstack-protector-strong`;
  musl's own start code is built without it, and Kovalen's `_start`
  (`overlay/arch/x86_64/crt_arch.h`) gives the main thread a temporary
  thread pointer until `__init_tls`, because the translation layer's C
  may run before it and the canary is read at `%fs:0x28` - the mmap of a
  TLS block too big for musl's built-in one does, which `musltls` and
  `a_musl_program_with_big_thread_local_storage_starts` check; audit 14).
  `tools/kovalen-musl-gcc` passes `-fstack-protector-strong` to every
  program too, whatever the build machine's gcc does by default; musl's
  `__init_ssp` sets the canary from AT_RANDOM.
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
* `tools/fetch_lua.sh` fetches Lua 5.4.7's release tarball the same way
  (SHA-256 `9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30`,
  lua.org or its PUC-Rio mirror) for the real-program test; `musl.mk`
  unpacks it into `build/musl/lua` and runs Lua's own Makefile with
  `CC=tools/kovalen-musl-gcc`.
* `tools/fetch_zlib.sh` fetches zlib 1.3.1's release tarball the same way
  (SHA-256 `9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23`,
  zlib's GitHub release or zlib.net's archive); `musl.mk` unpacks it into
  `build/musl/zlib`, runs `./configure --static` and `make minigzip`
  with `CC=tools/kovalen-musl-gcc`.
* `tools/fetch_sqlite.sh` fetches SQLite 3.55.0's "autoconf" tarball
  from sqlite.org (its published SHA3-256 matched; the script checks the
  SHA-256 `1d9c4569215c99f8e8e1c4a8aa405a89105de45bb1ce010a6bfba9dfa74049e8`);
  `musl.mk` compiles `shell.c` and `sqlite3.c` with FTS5, the math
  functions and no extension loading.
* TinyCC (0.9.28rc, commit `79ba990875c3c316f8cd06672896063e38f40887`)
  is an app of Kovalen-apps since December 2026: `tcc/` there fetches it
  (`tcc/fetch_tcc.sh`, SHA-256 checked), builds it unchanged with this
  SDK's musl (`make app-sdk`, docs/APPS-SDK.md) and packs `tcc.kapp`: the
  compiler, musl's headers, `libc.a`, the `crt` files (without
  `.note.gnu.property`, which TinyCC would join into a note too long for
  the loader), TinyCC's own headers and `libtcc1.a`, and its `licenses/`
  (TinyCC's `COPYING`, `SOURCE.txt`, musl's `COPYRIGHT`). Kovalen keeps
  only its KTEST (below), which runs when that `tcc.kapp` is on the test
  disk. The licences of the musl programs on the stick are in
  `/res/licenses` (`tools/make_licenses.sh`, PLAN.md K259).
* `tools/fetch_mbedtls.sh` fetches Mbed TLS 3.6.8 and
  `tools/fetch_cacerts.sh` Mozilla's root list (both SHA-256 checked);
  `user/musl/mbedtls.mk` builds `libkvtls.a` (kv_tls and Mbed TLS),
  `fetch` (a musl program since G7c: it links TLS; the bridge gained
  `sockets.c`, `dns_client.c` and `src/lib`'s `dns.c` and `sha256.c` for
  it), `tlstest` and `tlsselftest`. docs/TLS.md has the whole design.
* `tools/fetch_ffmpeg.sh` and `tools/fetch_dav1d.sh` fetch FFmpeg 9.1
  and dav1d 1.5.5; `user/musl/ffmpeg.mk` builds them as static libraries
  for programs to link, and `avtest` (section 8.5).
* Programs built with musl that ship on the test ISO are listed in
  `MUSL_PROGRAMS` in the GNUmakefile (stripped and hashed like every
  program); those in `MUSL_SHIPPED` - `lua`, `minigzip`, `sqlite3`,
  `muslbench`, `muslwindow`, `muslframes`, `fetch` - go on the user's stick too,
  the rest are test-only (avtest too, since K332: the Video Player is an app). Building either ISO therefore needs the
  tarballs: `make` fetches them once.

### 3.1 Windows, drawing and sound: the bridge

A musl program gets Kovalen's windows, drawing and sound from the same
sources as native programs, built a second time against musl:

```
make kovalen-musl    # build/musl/kovalen/libkovalen-musl.a
```

| Part | What a program gets |
|---|---|
| `user/wm` | `wm/wm.h`: windows on the desktop (or the whole screen without one), events, frame callbacks, whole frames (`WM_FLAG_FLIP`), full screen, clipboard, drag and drop |
| `user/wm/wm_flat.c` | `wm/wm_flat.h`: the same windows with only numbers and plain structs across the interface, for other languages (Rust's winit and softbuffer back ends, docs/RUST.md section 8) |
| `user/gfx` (+ its fonts) | `gfx/gfx.h`: surfaces, rectangles, text, images, gradients |
| `user/look` | `look/look.h`, `look/edit.h`: the system's look (colours, frames) and the one-line text field |
| `user/lib`: `audio.c`, `clipboard.c`, `util.c`, `settings.c`, `settings_format.c`, `safesave.c` | `kovalen.h`'s sound streams (`audio_stream_*`, the clock `audio_stream_position`), the clipboard, `uptime_ms`/`uptime_ns`, `error_name`, settings, safe saving |

How a program uses it (two make variables from `user/musl/musl.mk`):

```
CC=tools/kovalen-musl-gcc
$(CC) -O2 $(KOVALEN_MUSL_CFLAGS) -c player.c
$(CC) -o player player.o $(KOVALEN_MUSL_LIBS)    # (and -lpthread etc. as usual)
```

`KOVALEN_MUSL_CFLAGS` is `-std=gnu11 -DKOVALEN_MUSL` and the folders
`src` (the ABI headers), `user/include` (`kovalen.h`) and `user` (`wm/`,
`gfx/`, `look/`) as `-idirafter`, so musl's headers come first and win
for every name both define. `-std=gnu11` matters: the sources use GNU C.
`KOVALEN_MUSL_LIBS` is the library's absolute path and `-lm`. A build
outside this tree (FFmpeg's player) points at the same files; the
library has no other dependencies.

The seams are small `#ifdef KOVALEN_MUSL` blocks (also turned on
automatically when `kovalen.h` sees musl's `<stdint.h>`): `kovalen.h`
then leaves out what musl already gives - `exit`, `getpid`, `kill`,
`chdir`/`getcwd`, stdio, `malloc`, `user/lib`'s threads, mutexes and
futexes, signals and `assert` - and includes musl's headers for them
instead. Everything Kovalen-only stays: handles, ports, shared memory,
`audio_stream_*`, `uptime_*`, `handle_wait`. The handles the library
opens (the desktop's port, the window buffers' shared memory, sound
streams) are Kovalen handles, not file descriptors; the translation
layer's fd table lives beside them and never sees them, so they behave
exactly as in a native program. Use pthreads, not `user/lib`'s
`thread_*`, for threads: the wm library and the sound calls take no
locks of their own, so one thread should own the window (another can
own the sound stream).

Two example programs, both in `MUSL_SHIPPED`:
* `user/musl/tests/muslwindow.c` - a window with text and shapes
  (`gfx`, `look`), a text field, keys, the mouse, resizing, closing, and
  a short tone (`audio_stream_*`); `--clock` measures the sound clock.
* `user/musl/tests/muslframes.c` - a benchmark of frames per second at
  any window size, plain and whole-frame (section 8.2).

**For a video player** (the frame path and the clock, in short):
* Open the window with `WM_FLAG_FLIP | WM_FLAG_RESIZABLE`. The surface
  (`wm_window_surface`) is shared memory the desktop shows directly:
  have libswscale write the RGB picture straight into `surface->pixels`
  with `surface->stride` (bytes are B, G, R, X: `AV_PIX_FMT_BGR0`), then
  `wm_window_present(w, NULL, 0)`. After a present the surface is the
  other frame; write into it only when `wm_window_ready(w)` (present
  says `-EBUSY` otherwise). YUV to RGB is libswscale's job; `user/gfx`
  has no converter and needs none.
* Pace on frame callbacks: `wm_window_request_frame(w)`, then on
  `WM_EVENT_FRAME` show the picture whose time is due at the event's
  `next_ns` (when the desktop composes the next frame, which goes to
  the screen at once), measured on
  the sound clock below. A frame callback comes only while the window
  can be seen.
* `wm_window_set_fullscreen(w, true)` for full screen (a resize to the
  screen's size follows; F11 or Esc back is the player's job).
* The sound clock: `audio_stream_position(stream, &frames, &now_ns,
  &status)` gives the frames heard at `now_ns` (`uptime_ns`); the
  timeline, pause, seek with flush and the latency are explained in
  `src/abi/audio.h`, "A/V SYNC". Under QEMU it stays within about 2.5 ms
  of the monotonic clock (`muslwindow --clock`).

**The Video Player** is the first real musl window program, built
exactly as above plus FFmpeg's libraries (section 8.5). It now lives in
the Kovalen-apps repository (`video/`), built against this tree's app SDK
(`make app-sdk`, docs/APPS-SDK.md) and installed as an app
(`install video.kapp`); it is no longer on the stick (K344).
A reader thread fills two bounded packet queues; a video thread decodes
into a ring of 12 pictures; an audio thread decodes, has libswresample
mix down to stereo S16 at 48 kHz and writes the stream. The main thread
owns the window: on each frame it asks the sound clock
(`audio_stream_position`, or the monotonic clock for a file without
sound) which picture is due, drops the late ones and has libswscale
scale it into the flip surface with black bars. A seek bumps a serial
number under the one lock: the reader seeks and queues a flush, each
decoder flushes when it meets it, the audio thread flushes the stream,
and anything older is thrown away where it is found. Text subtitles are
decoded by the reader, an `.srt` beside the file is read in UTF-8 or
Latin-1. `video --selftest` checks every clip headless (play, seek, the
subtitles, the damaged copies; its kernel test is Kovalen-apps'
`video/tests/video_test.c`, run by `make test-video` there, with the
window on the desktop) and `video --bench FILE` measures
decoding, scaling and presenting: under QEMU without KVM (1 processor,
no AVX2), 1080p H.264 decodes at 14 pictures/s and at 8.4 with scaling
to 1280x800 and presenting (80 ms a picture to scale); the Legion's
numbers are still to be taken (K345). It is 15.5 MB stripped; as an
app it is read from the disk when started, not kept in memory from boot. One lesson for the next program: in
a file that includes `kovalen.h`, include the C library's headers (and
FFmpeg's, `pthread.h`) first - `kovalen.h`'s `lib/string.h` makes
`memcpy` a macro that breaks any of them included after it.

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
| KOVALEN_STACK (`0x4b56`, Kovalen's own) | the main stack's size in bytes (section 4.6) |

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
| `SYS_FILE_SYNC` (91, K250): fsync of one open file or folder - its mapped pages, data and what describes it on the disk, without the whole volume's sync (FAT: its FAT window and the cache, no FSInfo; exFAT: the cache, VolumeDirty left set; ext4: the journal commit). `fsync` and `fdatasync` use it; `syncfs` is `SYS_FS_SYNC` on the descriptor's path | `fs/vfs.c` (`vfs_file_sync`), `proc/syscall_file.c`, the drivers | `musl_files_pipes_sockets_and_spawn_work`, `safe_save_kondensar_extract_survives_power_cuts` |

The shared time page (section 7.1) is not done, on Phase 3's numbers
(section 8.2).

### 4.4 Phase 3: `/dev`

| Change | Where | KTEST |
|---|---|---|
| A fixed device folder at `/dev` (`devfs`): `null` (reads end at once, writes vanish), `zero` (reads give zeroes, writes vanish) - a new file type, `FILE_TYPE_DEVICE`, which is never run (not even by root) and never mapped - and `shm` | `fs/devfs.c`, `abi/file.h`, `proc/cred.c` | `dev_null_and_dev_zero_read_and_write_as_on_unix`, `dev_is_fixed_and_its_devices_are_neither_run_nor_mapped` |
| `/dev/random` and `/dev/urandom` (K649): the kernel's generator, the same for both. A read waits until the generator is seeded, as `getrandom` does (never unseeded bytes; Linux's `urandom` would give them), outside devfs's lock and the open file's own (`fs_ops.read_wait`), and a signal or a kill ends the wait (EINTR); a read gives up to 1 MiB at a time, takes no devfs lock (`fs_ops.read_without_lock`), and a long `read`/`pread` ends early at a signal or a kill with the bytes so far; the system call clears its buffers after the copy. Mode 0444, writes refused (EACCES; EPERM for root): Linux mixes them into its pool, Kovalen seeds only from sources it vouches for. No non-blocking mode (Kovalen's files have none): `O_NONBLOCK` waits too | `fs/devfs.c`, `fs/vfs.c`, `lib/random.c`, `proc/syscall_file.c` | `dev_random_and_urandom_give_the_generators_bytes_and_take_none`, `dev_urandom_waits_for_an_unseeded_generator_outside_the_devfs_lock`, `musl_reading_dev_urandom_waits_for_an_unseeded_generator`, `dev_urandom_waiters_on_one_open_file_can_be_stopped`, `dev_urandom_reads_without_the_devfs_lock`, `musl_dev_urandom_bytes_leave_nothing_in_the_kernels_buffers`, `musl_a_signal_ends_a_long_read_of_dev_urandom` |
| `SIGURG` is Kovalen's `SIGMEMORY` (23; K835): sent when RAM is short, before any program is ended, to every program but the services (at most once in 2 s), asking it to give back what it can (drop caches, `malloc_trim`-like work: musl's malloc gives freed memory back by itself; Kovalen's own malloc gives a free block of 256 KiB or more back by itself once 256 KiB were freed since the last time (K1231), and a native program calls `malloc_release()` from its main loop for the rest, or `malloc_release_soon()` from the handler, which only sets a flag the next malloc or free acts on - malloc itself is not async-signal-safe). Ignored by default, as Linux's `SIGURG`; Kovalen has no urgent (out-of-band) TCP data, so the number means only this | `proc/signal.c`, `proc/process.c`, `mm/fault.c`, `mm/reclaim.c` | `the_memory_notice_is_ignored_by_default_and_sent_at_most_every_two_seconds` |
| `/dev/shm`: shared memory by name - a ramfs (mode 01777, like `/tmp`) where a file may be removed while it is open or mapped (POSIX's rule, `ramfs_unlink_open`); it lives on, nameless, until its last handle or mapping goes. Everywhere else an open file is still busy (EBUSY) | `fs/ramfs.c`, `fs/vfs.c` | `dev_shm_holds_shared_memory_by_name_for_everyone` |

Why in the kernel and not emulated by the layer: a child's standard
streams are kernel handles, so `posix_spawn` with "stdin from
`/dev/null`" (what Rust's `Stdio::null()` does) needs a real file to
open; and Kovalen's own programs, services and Rust programs get them
too, with one set of permission checks. `shm_open` is musl's own,
unchanged: it opens a file in `/dev/shm` and maps it `MAP_SHARED`, which
Kovalen's page cache keeps coherent between programs - so the video frame
path can share a frame buffer by name. No new system call was needed.
`memfd_create` is a file in `/dev/shm` made with no name at all
(`FILE_UNNAMED`, abi/file.h; K246; section 5.6). `tmpfile()` is one
too (user/musl/overlay/src/stdio/tmpfile.c, K654): musl's own made
`/tmp/tmpfile_XXXXXX` and unlinked it while open, which Kovalen refuses
outside `/dev/shm`, so every temporary file stayed in `/tmp`, in RAM, for
good. Without `/dev/shm` it fails with ENOSYS rather than leave a file
(`muslfiles` checks that it works and leaves no name).
`/dev` itself is fixed: nothing can be made, removed or renamed in it
(EPERM), and its devices' modes cannot be changed.

### 4.5 What a program reads of itself (K587)

Kovalen has no `/proc`, and gets none: the layer answers the two things
programs read there.

- `readlink("/proc/self/exe")` (and `readlinkat`) gives the path the
  kernel put in the program's auxiliary vector at its start
  (`AT_EXECFN`: the file it was started from, resolved and absolute;
  `src/proc/process.c`). Rust's `std::env::current_exe` and its
  backtraces' symboliser read it. Nothing else under `/proc` exists.
- Thread names are the kernel's (`SYS_THREAD`: `THREAD_SET_NAME`,
  `THREAD_GET_NAME`, abi/thread.h): `prctl(PR_SET_NAME)` names the calling
  thread (15 bytes, Linux's cut), and `pthread_setname_np` /
  `pthread_getname_np` are Kovalen's own
  (`user/musl/overlay/src/thread/`; musl's wrote and read
  `/proc/self/task/N/comm` for other threads): any thread of the same
  program, up to 31 bytes (ERANGE beyond; a buffer under 16 bytes is
  ERANGE, as on Linux), another program's threads ESRCH. The kernel keeps
  a name's controls, broken UTF-8 and direction marks as `?`, so a crash
  report or thread list can't be forged with them. KTESTs:
  `threadtest_passes_as_an_ordinary_user_and_as_root` and
  `the_kernel_calls_pthreads_are_built_on_work` (threadtest's thread-name
  checks), `rust_finds_its_own_file_and_names_its_threads`.

One more Kovalen-own call, for the window bridge: `__kovalen_fd_adopt
(handle, access, path)` makes a descriptor that owns a Kovalen handle the
program was given rather than opened through the layer - the system file
chooser's answer (`wm/wm_flat.h` KVW_EVENT_CHOSEN; Rust's
kovalen-window turns it into a `std::fs::File`). A handle a descriptor
names already is refused (EBADF), so nothing ends up with two owners.

### 4.5 Console modes (K235)

Before this the console had one way of reading: each key's bytes as
they are typed, nothing echoed (Kovalen's own programs edit and echo
their lines themselves, `user/lib`'s `readline`), Ctrl+C always an
interrupt. musl's `TCGETS` claimed canonical with echo, which was not
what a musl program got. Now the console - the screen's, and each
terminal window's - has a MODE, kept by the kernel
(`proc/console_mode.[ch]`, `SYS_CONSOLE_MODE` = 90, `struct
console_mode` in `abi/syscall.h`):

| Flag | Meaning |
|---|---|
| `CONSOLE_LINE_MODE` | the kernel edits a line and hands it over at Enter: Backspace (and DEL) erases a character, Ctrl+U the line, Ctrl+W a word; arrows and other escape sequences are left out; Ctrl+D on an empty line is the end of input (a read returns 0), on a non-empty one hands it over without a newline; lines up to 1023 bytes |
| `CONSOLE_ECHO` | what is typed is shown (printable bytes as they are, control bytes as `^X`, erasing as `\b \b`) |
| `CONSOLE_SIGNALS` | Ctrl+C is the interrupt (the shell stops the program, or SIGINT); without it, Ctrl+C is the byte 3 |
| `CONSOLE_ENTER_CR` | Enter - and a pasted line end - is `'\r'` (a Unix terminal without ICRNL); else `'\n'` |
| `min`, `time` | without line mode: VMIN and VTIME, all four combinations (wait for `min` bytes; just look; at most `time` tenths for one; `time` between two) |

The default is `CONSOLE_SIGNALS` with `min` 1 - exactly what the
console did before, so every Kovalen program reads as it did. Arrows and
function keys are always escape sequences (`input/tty.c`: Up `ESC [ A`,
F1 `ESC O P`, F5 `ESC [ 15 ~` ...).

* **Where.** Ctrl+C and Enter are translated as keys arrive, by the
  flags in force (`tty_translate_mode`; the screen's console in
  `tty.c`, a terminal window's in `terminal.c`). Line editing and echo
  happen as the program READS (`console_mode_read`, called by
  `SYS_CONSOLE_READ`): only the foreground program reads, so nothing is
  echoed into another program's screen. A read with
  `CONSOLE_READ_TIMEOUT` waits for its first byte (in line mode: a whole
  line) at most that long; VMIN/VTIME do not apply to it.
* **Who may set it.** Only the foreground program, as only it may read
  (`CONSOLE_MODE_SET` waits until the caller is brought forward, like a
  read; Linux would stop it with SIGTTOU). `CONSOLE_MODE_SET_FLUSH` also
  forgets the input not read yet (`TCSAFLUSH`).
* **Put back.** The mode belongs to the console, not to the program: a
  program's children inherit it, as on Unix. Each program that sets a
  mode has the mode before it kept (a stack of `CONSOLE_MODE_DEPTH` = 8;
  the 9th program one inside the other gets EBUSY); when it ends -
  exit, crash, kill, `process_exit` in every case - the mode before
  comes back, with those of programs it started that still run. The
  console's shell also goes back to the default before every prompt (and
  before a password), so it can never be left raw, without echo or
  without Ctrl+C; kosh (every terminal window's shell) sets its own
  prompt mode and gives it back (`CONSOLE_MODE_GIVE_BACK`) before a
  program starts, so a musl program finds depth 0 and takes Linux's
  line mode with echo. `CONSOLE_MODE_GET` reports `depth`: how many running
  programs have set a mode (0: the default, nobody).
* **The Terminal app** sends key events (`TERMINAL_INPUT_KEYS`), so the
  kernel translates them by the mode: nothing changes in how it sends
  keys. It asks the mode (`CONSOLE_MODE_GET_TERMINAL` on its terminal
  handle) for one decision: while a program reads raw (a mode set, no
  line mode), plain Ctrl+V goes to the program instead of pasting
  (Ctrl+Shift+V and Shift+Insert still paste), as an editor wants.

KTESTs: `console_line_mode_edits_echoes_and_hides_a_password`,
`console_raw_mode_gives_keys_at_once_and_ctrl_c_as_a_byte`,
`console_mode_comes_back_when_the_program_that_set_it_ends`
(`src/proc/console_mode_test.c`, keys injected with
`input_report_key`, echo caught with `kprintf_capture`); the musl ones
in section 8.

### 4.6 The main stack's size (K232)

A program's main stack is 256 KiB (`USER_STACK_PAGES`) unless its file
asks for more. A port that needs a deeper stack links with

```
tools/kovalen-musl-gcc ... -Wl,-z,stack-size=8388608
```

and gets an 8 MiB main stack. The GNU linker writes the size into the
`PT_GNU_STACK` program header (`p_memsz`; 0 when the flag is not given),
and the loader (`proc/elf.c`, `check_segments`) reads it with the other
program headers:

* 0, or less than 256 KiB: 256 KiB. Otherwise the size rounded up to
  whole pages.
* More than 64 MiB (`USER_STACK_MAX_PAGES`): the file is refused,
  `-ENOEXEC` (`posix_spawn` returns `ENOEXEC`), and the log says
  `ELF: a program asks for a main stack of N bytes (PT_GNU_STACK), more
  than the 67108864 allowed (64 MiB): refused`. A program built to need a big stack
  is not started with less.
* The stack is a `REGION_STACK` mapping of that size below the
  (randomised) stack top. As for every private mapping, all of it is
  promised at start (`mm/user_memory.h`), so it counts in the per-program
  limit (`process_memory_limit_pages()`: half the RAM, from 256 MiB to
  8 GiB) and in what the machine
  can promise - a machine that could not give the program its stack
  refuses it with `-ENOMEM` instead of killing it later; but RAM comes
  page by page, as the program touches it. Nothing is ever mapped below
  its lowest page, so an overflow still ends in SIGSEGV at the bottom.
  There are no per-account limits on private memory (K153 covers shared
  memory, terminals and audio streams), so there is nothing more to count.
* The size reaches the program in the auxiliary vector,
  `AT_KOVALEN_STACK` (`abi/program.h`). The layer's `prlimit64`
  (`getrlimit`/`setrlimit`) reports it as `RLIMIT_STACK`, soft and hard.
  Lowering is accepted and remembered (getrlimit reports the lowered
  values) but does not shrink the stack already there; raising the hard
  limit past what was given, or the soft one past the hard one, is
  `EPERM`/`EINVAL`, as on Linux for an unprivileged process.

Why `PT_GNU_STACK` and not a field in the Kovalen mark (section 4.1): it
is the standard place, set by a standard linker flag that a port's build
system can pass through `LDFLAGS` with no source change - a field in the
note would need a new note layout, a way for each program to fill it in
(crt1 is shared by all programs) and a new ABI version. The loader
already walks the program headers inside the checked table, so reading it
is one bounded number: nothing in the file is followed or parsed. The
header's flags (an executable stack) are ignored: Kovalen's stacks are
never executable.

KTESTs: `the_main_stack_size_comes_from_pt_gnu_stack`
(`src/proc/proc_test.c`: the sizes the loader takes and refuses) and
`a_program_can_ask_for_a_bigger_main_stack` (`muslstack`, section 8).

### 4.7 Signals: values, waiting, broadcasts (K238)

Five new operations of `SYS_SIGNAL` (no new system call; all in
`abi/signal.h`, Kovalen-native):

| Operation | What | Used for |
|---|---|---|
| `SIGNAL_SEND_VALUE` (8), `SIGNAL_SEND_THREAD_VALUE` (9) | `SIGNAL_SEND` / `SIGNAL_SEND_THREAD` carrying a 64-bit value: the receiver's `signal_info` has code `SIGNAL_FROM_QUEUE` and `.value` (a new member of the union), with the sender's pid and user | `sigqueue`, `rt_tgsigqueueinfo` |
| `SIGNAL_WAIT` (12) | take a signal of a set without delivering it: one sleep until one is pending, another signal comes (-EINTR) or a nanosecond timeout passes (-EAGAIN); restarted unnoticed to the same deadline when a wake turns out to need nothing | `sigtimedwait`, `sigwaitinfo`, `sigwait` (signalfd's reads too) |
| `SIGNAL_SEND_TREE` (10) | the caller and the programs it started (still running), the caller last | `kill(0)` |
| `SIGNAL_SEND_ALL` (11) | every program the caller may signal but process 1, the services and itself | `kill(-1)` |

How the kernel keeps them (`proc/signal.c`): a process-wide signal's
info was already kept whole; a thread's first pending signal was only
two bits (sent by the kernel or not), so a value sent to a thread takes
a queue record from the start (`pending_queued`). A waiting thread's set
(`waiting`) counts as unblocked for waking it and for choosing which
thread gets a process-wide signal, so the waiter is woken directly; its
mask never changes. A signal that every thread blocks, or that a thread
waits for, is no longer thrown away when its action ignores it (Linux's
rule; thrown away at delivery if it is still ignored) - which is what
lets a blocked `SIGCHLD` with its default action be waited for. K280's
order stays: a child's `SIGCHLD` is queued under the process lock before
any wait for the child returns.

`SIGNAL_SEND_TREE` and `SIGNAL_SEND_ALL` check every program they reach
with `SIGNAL_SEND`'s own rules (same user or root, never the protected
security service or process 1, the foreground rule for programs that are
not the caller's descendants) and skip the ones refused; services are
left out of `SIGNAL_SEND_ALL` even for root.

KTESTs: `musl_signals_handlers_waits_and_timers_work`,
`musl_sigtimedwait_sleeps_once_until_its_deadline`,
`musl_kill_reaches_the_group_and_everyone_it_may` (section 8), and the
`signal` tests (`src/proc/signal_test.c`) unchanged.

## 5. The translation layer

### 5.1 Calls and errors

`syscall_arch.h`'s `__syscallN` are static inline and call
`__kv_syscall(n, a..f)`, itself static inline: a `switch` with the few hot
calls translated in place, everything else to the out-of-line
`__kv_dispatch`. Kovalen's error returns are `-errno` with Linux's values
except `EUNTRUSTED` (140), which becomes `EACCES`, `ENOTREADY` (141,
the random generator not ready yet), which becomes `EAGAIN`.
`ESHUTTINGDOWN` (142, the computer is shutting down) goes through as it
is: Kovalen's musl names it in `<errno.h>` and `strerror` says "The
computer is shutting down" (user/musl/patches/0012, K1281), so C, Rust
(`raw_os_error() == Some(142)`) and C# programs can tell it from an
ordinary busy resource; the console calls'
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
is what musl does on any kernel refusing `brk`. Small mappings go through
the arena of section 5.6.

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
  the `syscall` instruction, so musl acts on the cancel. A delivery that
  finds SIG_DFL in the table (the action changed after the kernel queued
  it) ends the program the kernel's way only while the table still says
  SIG_DFL, judged with a compare-exchange and checked again after the
  kernel call; a handler another thread installed meanwhile keeps its
  place in the kernel and gets the signal (fresh review of audit 14, F4).
  Since K238:
  * `sigtimedwait`, `sigwaitinfo` and `sigwait` are the kernel's
    `SIGNAL_WAIT`: one sleep until a signal of the set is pending (it is
    taken, with its info, and no handler runs), another signal comes
    (`EINTR`, which musl's `sigtimedwait` answers by waiting again) or
    the timeout passes (`EAGAIN`) - no catching actions, no polling. A
    signal of the set sent to the process goes to the waiting thread.
    As on Linux, a signal that every thread blocks is kept even if its
    action ignores it, so a blocked `SIGCHLD` with its default action
    can be waited for (abi/signal.h).
  * `sigqueue` (`rt_sigqueueinfo`) is `SIGNAL_SEND_VALUE`, and
    `rt_tgsigqueueinfo` `SIGNAL_SEND_THREAD_VALUE`: the receiver's
    `siginfo_t` has `si_code` `SI_QUEUE`, `si_value` (the whole union
    sigval) and the sender's `si_pid` and `si_uid`, filled in by the
    kernel. Each is queued with its own value, as everything is (K98);
    beyond the queue's caps it merges and its value is lost - Linux
    would fail with `EAGAIN` instead.
  * A fault's `siginfo_t` (K1243): `si_addr` is the address (the
    instruction for faults other than page faults), and a `SIGSEGV`'s
    `si_code` is `SEGV_ACCERR` when a mapping covers the address but its
    protection refuses the access (a write to a read-only page, any touch
    of a `PROT_NONE` one: the kernel's `SIGNAL_FAULT_PROTECTION` in
    `fault_flags`), `SEGV_MAPERR` when nothing is mapped there - as on
    Linux, so garbage collectors and JITs that use protection can tell.
  * `kill(0, sig)` (and `kill(-getpid(), sig)`) is `SIGNAL_SEND_TREE`:
    there are no process groups for programs (K240), so "the caller's
    group" is the caller and every program it started, directly or not,
    that is still running (the job Ctrl+C reaches); the caller gets it
    last. `kill(-1, sig)` is `SIGNAL_SEND_ALL`: every running program the
    caller may signal, except process 1, the services (stopped through
    process 1 only, root's broadcast included) and the caller. Both
    apply `SIGNAL_SEND`'s rules to each program and leave out the ones
    it refuses: another user's programs (unless the caller is root), the
    protected security service, and - from a program not in the
    foreground - everything but its own descendants. `kill(-1)` is
    `ESRCH` when nobody was reached; another program's group
    (`kill(-pid)`) is `ESRCH`, as each program reports itself as its own
    group.
* **Timers** (`timer.c`): one helper thread of the layer (made with
  `THREAD_CREATE_EX`, every signal blocked, its own mapped stack, and a
  small thread block as its FS base holding the process's stack canary at
  0x28, which the stack protector reads: with none, its first protected
  frame was a NULL read and every program with a timer crashed - found
  after audit 14) sleeps
  with `FUTEX_WAIT_NS` until the next deadline and sends the signal to
  the process or thread. 32 timers; slot 0 is `setitimer`/`alarm`.
  A `timer_create` timer's signal carries a value naming the timer
  (`SIGNAL_SEND_VALUE`), and only one is out at a time: further
  expirations until it is taken are counted (K241). When a handler or a
  sigwait takes it, the layer fills `SI_TIMER`, `si_timerid`,
  `si_overrun` and the sigevent's `si_value`, and `timer_getoverrun`
  answers that count. A signal thrown away (made ignored) or taken
  without its value frees the timer to send again, so it never falls
  silent. Absolute `CLOCK_REALTIME` deadlines are converted to the
  monotonic clock once: a step of the wall clock is not followed (K241:
  the kernel tells nobody of one).
* **Files and folders** (`file.c`): paths resolved in user space against
  the working folder or a dirfd's path; `struct stat` from `FILE_STAT`
  (`st_ino` a hash of the path, K236); `fcntl` locks on `SYS_LOCK`
  (`F_SETLK`/`F_SETLKW`/`F_GETLK` the program's, as POSIX says -
  closing any descriptor of the file drops them; the OFD forms and
  `flock` per open file; K237); `pread`/`pwrite` on `SYS_FILE_PREAD`/`SYS_FILE_PWRITE`.
  fds 0-2 are resolved before the first handle is made, so a new handle
  never takes their numbers.
* **Waiting for several** (`poll.c`): `poll`/`select` build one
  `HANDLE_WAIT` (up to 128 handles). Files and folders are always ready;
  the console is polled in 20 ms slices of `CONSOLE_READ` with a timeout
  when mixed with handles, its read-ahead kept for the next `read` (K239).
  `ppoll`'s, `pselect`'s and `epoll_pwait`'s signal mask goes to the
  kernel with each wait (`struct handle_wait_signals`, abi/syscall.h),
  which sets it in the same step as the wait begins - a signal it
  unblocks, sent just before, ends the wait with EINTR instead of being
  missed - and puts the old one back when the call returns, or after the
  handler on EINTR (K239). With the console in the set, the mask's
  signals are looked at between its slices. `poll` with no descriptors
  sleeps for its timeout, as on Linux.
* **Sockets** (`socket.c`): TCP and UDP over IPv4 on `SYS_SOCKET`,
  addresses and options translated; IPv6 and AF_UNIX are EAFNOSUPPORT.
  A UDP descriptor is marked (`KV_FDF_DATAGRAM`) and receives with
  `SOCKET_RECV_DATAGRAM`, so a datagram cut to fit the buffer is reported
  as Linux reports it (G7): `MSG_TRUNC` in recvmsg's `msg_flags`, and
  with `MSG_TRUNC` as a flag the datagram's whole length is returned.
* **The console** (`console.c`): `TIOCGWINSZ` from `SYS_CONSOLE_INFO`;
  termios on the console's mode (section 4.5). `TCSETS`, `TCSETSW` (the
  same: output is never queued) and `TCSETSF` (with a flush) map
  `ICANON` → line mode, `ECHO` → echo, `ISIG` → Ctrl+C as a signal,
  `ICRNL` off → Enter as `'\r'`, and `VMIN`/`VTIME`; every other flag is
  accepted. `TCGETS` reports what the console really does, built from the
  kernel's mode: `ICANON`, `ISIG`, `ICRNL` as set; with `ECHO` also
  `ECHOE`, `ECHOK`, `ECHOKE`, `ECHOCTL` (erasing rubs out, control bytes
  show as `^X`); always `OPOST|ONLCR` (output is always translated) and
  `B38400|CS8|CREAD`; never `IXON`, `IEXTEN`, `ECHONL`, `TOSTOP` (no flow
  control, no Ctrl+V literal, no job control). `c_cc`: VINTR ^C, VERASE
  ^H (what Backspace sends; DEL works too), VKILL ^U, VEOF ^D, VWERASE
  ^W, VMIN, VTIME; the others 0 (disabled). So a program that sets
  `cfmakeraw` and reads it back sees `OPOST` still on - honest, and
  harmless (Linux's `tcsetattr` also succeeds when only some changes
  take). `TCFLSH` forgets the typed input too (the same mode set again
  with a flush).
  A Linux program expects a terminal that reads lines with echo, so at
  its first console read (`read`, `poll`, `select`), if no running
  program has set a mode (`depth` 0), the layer sets line mode with echo
  and signals; the kernel puts the default back when it ends. If the
  program that started it set one, it is inherited as it is. `TCGETS`
  before that first read already reports line mode with echo.
* **Processes** (`process.c`, `posix_spawn.c`): `posix_spawn` works the
  file actions out in the parent (what the child's 0-2 and working folder
  will be), then `PROCESS_SPAWN` with the environment; `posix_spawnp`
  searches `PATH`. `wait4`/`waitid` → `SYS_WAIT` with Linux statuses
  (exit codes, and signal deaths as `WIFSIGNALED`). `execve` is spawn,
  wait, and exit with the child's status (a signal death is raised again);
  the pid changes (K240). While it stands in for the new program it
  closes the descriptors marked close-on-exec (they would hold files,
  locks and pipe ends open), and passes the catchable signals sent to it
  on to the program (SIGTERM, SIGINT, SIGHUP, ... - audit 14); other
  threads, timers and SIGKILL/SIGSTOP are not covered (K1240: exec in
  place in the kernel). File actions: any number of `addopen`s, each
  descriptor closed at the end; a descriptor 3 or up an action opened or
  dup'ed is remembered for a later `adddup2`, and one an `addclose`
  closed makes a later `adddup2` from it EBADF, as in the child on Linux
  (fresh review of audit 14, N2); a joined path too long is
  ENAMETOOLONG; `posix_spawnp` tries only a `PATH` folder that has the
  name, so the file actions run once. Signals (K1242,
  `PROCESS_SPAWN_SIGNALS`): the child's mask is the caller's, or
  `POSIX_SPAWN_SETSIGMASK`'s; a signal the caller ignores stays ignored
  in the child unless `POSIX_SPAWN_SETSIGDEF` names it; every other
  signal starts at its default; the kernel sets them before the child's
  first instruction. `execve`'s child keeps the mask and the ignored
  signals too. musl's own signals 32-34 are never passed on blocked or
  ignored. `fork` stays ENOSYS.
* **Limits**: `RLIMIT_NOFILE` can be lowered and is enforced by the fd
  table; `RLIMIT_STACK` is the main stack's real size (section 4.6);
  `RLIMIT_CORE` and `RLIMIT_RTPRIO` are 0 (no core files, no realtime
  priorities). The others read unlimited and a change is EINVAL: Kovalen
  keeps them per account or resource group, not per process, and a
  success that limits nothing would be a lie (audit 14; K1241).
* **Sockets** (audit 14): `MSG_DONTWAIT` is that call's alone
  (`SOCKET_CALL_DONTWAIT`, abi/socket.h): a thread blocked in a receive
  on the same socket never sees EAGAIN from it, and the socket's own mode
  is never touched. `sendmsg`, `writev` and `readv` keep a UDP datagram
  whole (one datagram, EMSGSIZE past 65535 bytes; the receive is
  scattered over the pieces); on a stream the pieces go in order. Large
  gathers use a mapping, never the stack, so 16 KiB thread stacks are
  enough for any socket call and for `epoll_wait`/`pselect`.
* **Links** (audit 14): `fchmodat` and `fchownat` with
  `AT_SYMLINK_NOFOLLOW` change the file the path names when its last part
  is not a link, and refuse a link with EOPNOTSUPP (Kovalen links have no mode or owner of
  their own; `FILE_BENEATH_CHMOD` / `FILE_BENEATH_CHOWN`, abi/file.h);
  an unknown flag is EINVAL. `fchmod` and `fchown` (and `fchownat` with
  AT_EMPTY_PATH) change the open file itself: `FILE_BENEATH_RIGHTS` on
  its folder, which acts only while the fd's name is still that very file
  (fresh review of audit 14, F1: by name, a root program's
  mkstemp-fchown-rename in a folder others write could have its fchown
  land on a hard link to another file put at that name). A file renamed
  or replaced since it was opened gives ESTALE where Linux would still
  change it; `fchown(fd, -1, -1)` changes nothing and returns 0.
* **select's sets and sendmsg's pieces** (fresh review of audit 14, F2,
  F3): `select`/`pselect` read the three sets once into a copy, and
  `sendmsg` of a datagram reads each piece's length once and never copies
  past the total it measured, so another thread changing them during the
  call can't make libc write past its own buffers.

### 5.6 Phase 3: what the layer adds

* **Event objects** (`events.c`): eventfd, timerfd, signalfd and epoll
  are *layer objects* - an fd of kind `KV_FD_OBJ` names one, counted by
  the fds that name it (`dup`). Kovalen's `HANDLE_WAIT` watches pipes, so
  an object that can become readable carries a pipe of its own (never an
  fd) holding one byte exactly while it is readable; `poll`, `select` and
  epoll wait on that pipe with everything else.
  * eventfd: a 64-bit counter (EFD_SEMAPHORE, EFD_NONBLOCK, the 0xffff...
    limit and EINVAL cases as Linux).
  * timerfd: a slot of `timer.c`'s helper thread that counts expirations
    into the object instead of sending a signal; relative and
    `TFD_TIMER_ABSTIME`, intervals, `timerfd_gettime`.
  * signalfd: reads pending signals of its set (through `sigtimedwait`) as
    `signalfd_siginfo` records. A poll or epoll that includes one hands
    its set to the kernel's wait as `struct handle_wait_signals`' watch:
    a *blocked* signal of the set ends the wait at once, without being
    taken (K245).
  * epoll: an interest list of up to 1024 entries in an anonymous
    mapping; `epoll_wait` is a poll of the list. An epoll inside a poll or
    another epoll is looked at, then its members' own wake-ups (their
    handles, readiness pipes, signal sets, nested epolls) join the outer
    wait, so it wakes at once too (K245). Each turn of a wait looks at
    everything again, so such a wake-up only needs to be a hint. The
    epoll's own pipe says "the list changed": `epoll_ctl` ADD or MOD puts
    its byte while a thread waits in `epoll_wait`, which looks at the new
    list at once (K645: .NET's socket engine waits before it adds its
    sockets, and hung); with several threads waiting on one epoll one of
    them sees it at once, the others at their next wake-up, and an epoll
    inside a poll at that poll's next wake-up. `EPOLLONESHOT` is kept.
    `EPOLLET` (K645): a reported condition of an edge-triggered entry is
    neither reported nor waited for again until that side re-arms. Linux
    reports a new edge when new data or room comes, which the layer can't
    see, so it re-arms where the program has done all there was: a read
    or receive that said EAGAIN or gave fewer bytes than asked, or any
    accept, re-arms the read side; a write or send that said EAGAIN or
    took fewer bytes, or a connect that said EINPROGRESS, the write side
    ("fewer" against the program's own total: `sendmsg` and `recvmsg`
    with several buffers gather at most 64 KiB at once)
    (`__kv_again`, a count per descriptor and side, bumped by the read,
    write, socket and accept paths and `__kv_dispatch`); a hang-up or
    error re-arms with either; `EPOLL_CTL_MOD` re-arms it too. The first
    re-arm of a side an entry sits out also wakes the waiters of every
    epoll, which look again (a thread already waiting would otherwise
    sleep through the data); later ones don't, until the next report, so a
    busy socket costs one wake-up per report. So "read until EAGAIN"
    (.NET, mio, libuv) and "stop at a short read or write" (nginx) both
    work, and an idle connected socket (always writable) isn't reported
    without end, as it was level-triggered (1012 ms of CPU in a second in
    .NET's engine; 2 ms now). A re-armed side that is still ready is
    reported again where Linux would wait for new data: a spare wake-up,
    which EPOLLET programs take. A closed descriptor (`close`, or replaced
    by `dup2`) leaves every epoll at once, as on Linux - only its own
    entries, matched by number and file, so a descriptor another thread
    opens with the same number meanwhile keeps its entry, and its
    reported bits are left alone (a stale one costs a spare wake-up); an
    ADD over an entry left for an earlier file replaces it, and an
    `epoll_ctl` on a descriptor closed while it ran says EBADF. A report after a wait goes
    only to the entry that was looked at (an ADD number per entry), and
    `epoll_ctl` and `epoll_wait` hold the epoll for the call, so a close
    of it by another thread frees nothing under them (K645 review). An
    entry whose fd was closed (or now names another file) is dropped,
    where Linux watches the open file while any duplicate lives (K245);
    `fcntl`'s flags (`O_NONBLOCK`, `FD_CLOEXEC`) don't make it another
    file.
* **memfd_create**: a file in `/dev/shm` with no name
  (`SYS_FILE_OPEN("/dev/shm", FILE_UNNAMED | FILE_READ | FILE_WRITE)`,
  K246): made and opened in one step under the file system's lock, so no
  program ever sees it in the folder or opens it by a name. It is an
  ordinary fd (read, write, `ftruncate`, `mmap MAP_SHARED`, `fstat`)
  whose memory goes with its last fd or mapping. Its pages count in
  `/dev/shm`'s file system. `MFD_ALLOW_SEALING` is accepted; seals
  themselves are EINVAL (`F_ADD_SEALS`, `F_GET_SEALS`): a seal kept by the
  layer would bind only the program's own calls, not a sender that uses
  the kernel directly, so none is claimed (K246).
* **The small-mapping arena** (`arena.c`): musl's malloc asks for its
  memory in many small anonymous mappings; Linux merges neighbouring ones,
  Kovalen keeps each as a region with a guard page and allows a program
  1024 regions (a bound on the kernel memory a program can make it
  spend). Lua holding 30 MB of small objects hit that bound ("not enough
  memory" with RAM to spare). So private read/write anonymous mappings of
  at most 128 KiB with no address asked are cut from 2 MiB chunks, one
  Kovalen mapping each, with a page bitmap; `munmap` gives the frames
  back (`MEMORY_ADVICE_DONT_NEED`: zeroes for the next user) and a chunk
  that is all free again is unmapped. Given up on purpose: no guard page
  between two small mappings, and a page touched after its `munmap` reads
  zeroes instead of faulting (K247). Bigger, shared, file, fixed and other
  mappings go to the kernel as before; a `MAP_FIXED` mapping over arena
  pages takes them out of the arena for good. `mprotect` goes to the
  kernel too, but the arena remembers the pages it touched and makes them
  read and write again when they are unmapped (K585: a guard page a
  program made inside a small mapping - Rust's std does it for every
  thread's signal stack - came back from the next `mmap` still
  `PROT_NONE`, and malloc faulted on it). If that can't be undone (a
  split refused at the region cap, the kernel out of memory), the page
  stays out of circulation and is never handed out protected. Range calls
  (munmap, `MAP_FIXED`, mprotect) walk the chunks the range meets, not the
  range page by page under the arena's spin lock; a `MAP_FIXED` over
  arena pages takes them out of the arena before the kernel maps it, so
  no other thread is handed one meanwhile.
* **Thread stacks promised on touch** (K586; `memory.c` and
  `user/musl/patches/0001-thread-stacks-promised-on-touch.patch`):
  `MAP_STACK` on private anonymous memory becomes
  `MEMORY_ON_TOUCH` (abi/memory.h): its pages are promised one by one as
  they are touched, not all at the mmap - what Linux's overcommit gives
  every mapping. musl's `pthread_create` maps every thread stack with
  `MAP_STACK` (the patch) and maps the top of it (TLS and the thread
  structure, written at once) again as ordinary memory, so a thread that
  can't have those fails with `EAGAIN` at its creation. A touch deeper in
  the stack that can't be promised ends the program (`EXIT_OUT_OF_MEMORY`).
  `MAP_NORESERVE` is not taken as a promise on touch: everything but
  stacks stays no-overcommit, so it is promised whole at the mmap (an
  mmap larger than can be promised fails with `ENOMEM` at once). The
  start arguments `pthread_create` writes below the TLS are inside the
  promised top too (checked; a mismatch crashes at once).
  Rust's std (2 MiB per thread) went from 81 threads at once on the 256
  MiB test machine to the 256-thread cap.
* **Reserved with no access, promised when usable** (K640, TK10; the
  kernel's change, nothing in musl): a private anonymous `mmap` with
  `PROT_NONE` is not promised at the mmap, only its address space is set
  aside; `mprotect` to read or write promises exactly those pages then,
  or fails with `ENOMEM` and changes nothing. .NET's GC reserves its
  heap's range this way (docs/CSHARP.md section 4). Still no overcommit:
  every usable page is promised before it can be touched.
* **Fixed by the host fuzzer**: `recvfrom` with `MSG_WAITALL` wrote the
  sender's address a second time using the length the first write had
  already changed to the full size - a write past a short address buffer.

### 5.6b The shell: `/bin/sh` is kosh (K242)

musl's `system()` and `popen()` start `/bin/sh -c LINE`, and ported
programs run command lines the same way (`execl("/bin/sh", ...)`,
`posix_spawnp("sh")`, `execvp("sh")`). Kovalen's shell is kosh
(`/bin/kosh`, G8d), and its commands are programs in `/bin` (`echo`,
`cat`, `ls`, ...). The layer's spawn (`src/kovalen/process.c`,
`shell_path`) starts the exact path `/bin/sh` as `/bin/kosh`, with the
arguments as given (kosh takes `-c LINE`); nothing else is renamed, and
no `/bin/sh` file exists. kosh is started like any other program: the
same account, the same spawn checks, the same permissions - a ported
program gets no more through it than it has itself.

What a command line may hold is kosh's own small syntax
(`user/programs/kosh/parse.h`, owner's decision of 21 December 2026):
pipes, `<` `>` `>>`, `;` `&&` `||` `&`, quotes, `$NAME` and `$?`, `exit N`.
There is no `[`/`test`, no `{ ...; }` groups, no `read`, loops, functions
or globbing: a line written for a POSIX sh that uses them fails (kosh
says which word it could not run, exit code 127). libc-test's
`functional/spawn` now passes; `functional/popen` (`read a ; test ... &&
kill -USR1`) and `regression/execle-env` (`[ ... ] || { ...; }`) still
fail for that reason (`user/musl/libc-test/expected-failures.txt`).
`muslfiles` checks `system` (exit codes, redirection, a missing program:
127), `popen` both ways, `execle("/bin/sh")` with its own environment,
and `posix_spawnp` of `echo` and of `sh` (KTEST
`musl_files_pipes_sockets_and_spawn_work`).

### 5.6c Name lookups: localhost and the hosts file

musl's resolver (`getaddrinfo`, `gethostbyname`, `getnameinfo`; Rust's
`ToSocketAddrs` calls `getaddrinfo`) is musl's own, unchanged but for
one patch (`user/musl/patches/0010-localhost-names-and-hosts-file.patch`,
December 2026). Before it, `getaddrinfo("localhost")` found no
`/etc/hosts` (Kovalen has no `/etc`), then asked a DNS server at
127.0.0.1 - musl's default without `/etc/resolv.conf` - where nobody
listens: about 5 seconds, then `EAI_AGAIN`. With the patch:

* **Localhost names** (RFC 6761 section 6.3): `localhost`, `localhost.`
  and every name ending in `.localhost`, in any case, are 127.0.0.1,
  answered first and never asked of a server (a server's answer could
  send local traffic off the machine; a hosts line can't redirect them
  either). Kovalen has no IPv6 (an `AF_INET6` socket is refused), so the
  answer is 127.0.0.1 alone; `AF_INET6` alone gets `EAI_NODATA`, and
  `AI_V4MAPPED` gives `::ffff:127.0.0.1` as for any IPv4 answer. Kovalen's
  own resolver (`user/lib/dns_client.c`, `dns.h`) follows the same rule
  (`dns_is_localhost_name`, src/lib/dns.c).
* **The hosts file** is `/config/hosts`, each person's, the one
  Kovalen's resolver reads, for names and for `getnameinfo`'s reverse.
* **`getnameinfo`** names a loopback address (127.0.0.0/8, `::1`,
  `::ffff:127.x`) "localhost" when the hosts file doesn't, with no PTR
  question.

**Other names** (K720) go to a name server, as on any musl system, but
the servers come from Kovalen, not from `/etc/resolv.conf` (which
Kovalen doesn't have; a file someone writes there still wins). Patch
0011 has `__get_resolv_conf` ask `__kv_dns_conf`
(`overlay/src/kovalen/dns.c`):

* **your own servers first**: `[dns]` of `/config/network.conf`, when
  `mode = "custom"` and `servers` holds at least one usable IPv4
  address (0.0.0.0 and anything that isn't an address are passed over;
  at most 3) - what Settings > Network writes and Kovalen's own
  resolver reads;
* **else DHCP's** (`SYS_NET` `NET_DNS`), with the lease's domain as the
  search domain when it is a plain name;
* **else none**: the lookup fails at once with `EAI_AGAIN` ("try again":
  no network yet). musl asked 127.0.0.1, where nobody listens, and
  every name took 5 s to fail.

Every question's id is two bytes from the kernel's random generator
(`getrandom`; musl used the clock's nanoseconds, which a blind attacker
can guess), and the kernel picks a random source port; no random bytes,
no question. musl programs and Kovalen's own (`dns_client.c`) read the
same servers but don't share a cache: each musl program asks for itself
(K806).

`muslnet` checks all of this, each answer timed (KTEST
`musl_resolver_answers_localhost_names_itself`): the names, `AF_INET`,
`AF_INET6` with and without `AI_V4MAPPED`, `AI_NUMERICHOST`,
`gethostbyname`, `getnameinfo` both ways, a TCP connection to
"localhost", and `/config/hosts` (only when the account has none: a
person's file is never touched). `muslnet dns` (KTEST
`musl_resolver_asks_the_persons_name_servers_with_random_ids`, as root:
it serves port 53) runs its own server on 127.0.0.1:53 named in
`[dns]`, finds a name through it with `getaddrinfo` and
`gethostbyname`, sees a new id on every question and an unknown name
fail quickly, and that with `mode = "automatic"` its server is no longer
asked.

### 5.7 What a Kovalen answer means, next to Linux's (G4b)

Kovalen's errors carry Linux's numbers (section 5.1), but not every
answer means what the same number means on Linux. Each row is one of
three kinds: **Linux's** (the same answer for the same reason: the layer
passes it through), **Linux-like** (Linux's number with Kovalen's
meaning: the layer turns it into Linux's answer where they differ), or
**Kovalen's own** (no Linux call behaves so; the layer makes the Linux
answer). Each row was checked against the code named, and most are
checked by `abiprobe` (src/proc/abi_probe_test.c) on every test run.

| Behaviour | Kind | Kovalen (where) | What the layer does |
|---|---|---|---|
| A futex wait or a join that reaches its timeout: `-ETIMEDOUT` | Linux's | `FUTEX_WAIT(_NS)`, `THREAD_JOIN` (abi/thread.h) | passes it |
| A port receive that finds nothing in time (timeout 0 just looks): `-ETIMEDOUT`, not `-EAGAIN` | Kovalen's own | `SYS_PORT_RECEIVE` (proc/port.c `port_receive`) | not used by musl |
| A socket's receive or send timeout (`SOCKET_OPT_*_TIMEOUT`) runs out, or a non-blocking socket can't go on: `-EAGAIN` | Linux's (SO_RCVTIMEO) | net/socket.c `sock_wait` | passes it |
| A TCP connect nobody answers: `-ETIMEDOUT` | Linux's | net/socket.c (connect) | passes it |
| A file lock in the way: `FILE_LOCK_TRY` `-EAGAIN`; `FILE_LOCK_WAIT` with a timeout: `-ETIMEDOUT` | Linux-like: Linux's F_SETLKW has no timeout | proc/syscall_lock.c, abi/file.h | F_SETLK, F_OFD_SETLK, flock: `EAGAIN`/`EWOULDBLOCK` |
| `SIGNAL_WAIT` at its deadline: `-EAGAIN` | Linux's (sigtimedwait) | proc/signal.c | passes it |
| `SYS_WAIT` with `WAIT_NO_HANG` and the child still running: `-EAGAIN` | Kovalen's own (waitpid's WNOHANG returns 0) | proc/syscall.c `sys_wait` | `wait4`/`waitid`: 0 (process.c) |
| `SOCKET_RANDOM` before the generator is seeded: waits a second, then `-EAGAIN` | Kovalen's own (Linux's getrandom blocks) | net/socket.c | `getrandom` waits as Linux's does (tries again until seeded, K466); `GRND_INSECURE` waits too (K584: Linux never fails it; Rust's HashMap panics on `EAGAIN`), still never giving unseeded bytes; `GRND_NONBLOCK`: `EAGAIN` (time.c) |
| `SYS_CONSOLE_READ` with `CONSOLE_READ_TIMEOUT` that times out: 0 bytes, no error | Kovalen's own | proc/syscall.c `sys_console_read` | `read` of a console with VMIN/VTIME: 0 |
| `SYS_HANDLE_WAIT` timing out: 0 ready, no error | Linux's (poll) | proc/syscall.c | `poll`, `select`, `epoll_wait`: 0 |
| A wait cut short by a signal: `-EINTR`; with `SIGNAL_RESTART` made again with the same arguments, a sleep or futex wait only until the first call's deadline; `SYS_HANDLE_WAIT`, `SIGNAL_SUSPEND`, `SIGNAL_WAIT` never | Linux-like (SA_RESTART; Linux's poll and sigsuspend aren't restarted either) | proc/signal.c `restartable_after_handler`, abi/signal.h | SA_RESTART is `SIGNAL_RESTART` |
| `FUTEX_WAIT_NS` cut short by a handler: always `-EINTR`, never restarted | Kovalen's own | proc/syscall_thread.c | musl looks at its word again and waits again to its deadline |
| A call that had done part of its work when a signal came (a pipe write): returns what it did | Linux's | abi/signal.h | passes it |
| Writing to a pipe with no reader: SIGPIPE, which ends the program; ignored or blocked: `-EPIPE` | Linux's | proc/pipe.c | passes it |
| Sending on a socket after shutdown or the peer's reset: `-EPIPE`, and no SIGPIPE from the kernel | Linux-like: Linux also sends SIGPIPE (unless MSG_NOSIGNAL) | net/socket.c (no signal is raised there: SOCKET_SEND has no flag to refuse one, and native callers such as kv_tls get the error alone) | `EPIPE` and, as on Linux, SIGPIPE to the sending thread unless `MSG_NOSIGNAL` - send, sendto, sendmsg, sendmmsg, write and writev (socket.c `__kv_send_result`, K465) |
| Writing a handle opened for reading (or reading one opened for writing): `-EPERM` | Linux-like: Linux says `EBADF` | proc/syscall_file.c (handle rights) | `-EBADF` (fd.c, file.c) |
| Mapping a shared memory handle without the right for it: `-EPERM` | Linux-like: mmap says `EACCES` | proc/syscall.c `sys_shm_map` | not reached by musl's mmap |
| A program a place may not run: `-EUNTRUSTED` (140) | Kovalen's own | security/ (execution control) | `EACCES` (section 5.1) |
| Not yet: the random generator isn't ready (a new password's salt, K470): `-ENOTREADY` (141) | Kovalen's own | user/programs/accountk (through SYS_LOGIN, SYS_ACCOUNT) | `EAGAIN` |
| The computer is shutting down: a spawn, kernel disk work or a disk job refused (K1106): `-ESHUTTINGDOWN` (142) | Kovalen's own | proc/process.c, shell/power.c, fs/diskman.c | `ESHUTTINGDOWN` (142) as it is: musl's `<errno.h>` names it and `strerror` says "The computer is shutting down" (patch 0012, K1281) |
| `SYS_KILL` of a process that is not the caller's child: `-ESRCH` (the others are ended through `SYS_PROCESS_END` or signals) | Kovalen's own | proc/syscall.c `sys_kill` | `kill` goes to `SIGNAL_SEND` |
| Deleting a folder with `SYS_FILE_DELETE`: `-EISDIR`; a folder that isn't empty: `-ENOTEMPTY` | Linux's (unlink, rmdir) | fs/vfs.c | passes it |
| Renaming a folder into itself: `-EINVAL`; across volumes: `-EXDEV` | Linux's | fs/vfs.c | passes it |
| `SYS_RENAME` onto a name that exists: `-EEXIST` on FAT, exFAT and the RAM file system (ext4 replaces) | Linux-like: Linux's rename replaces | fs/ (each file system) | `rename`: a file over a file through `SYS_FILE_REPLACE`; folder over file `ENOTDIR`, file over folder `EISDIR` (file.c `rename_over`) |
| `SYS_FILE_REPLACE` (a file takes another's place in one step) with a folder: `-EISDIR` | Kovalen's own (rename, files only, power-cut safe) | fs/vfs.c `vfs_replace` | `rename` over a file uses it |
| `FILE_NOFOLLOW` on a link: `-ELOOP` | Linux's (O_NOFOLLOW) | fs/vfs.c | passes it |
| pread/pwrite at an offset over INT64_MAX: `-EINVAL`; a file opened with `FILE_APPEND` is still written at its end | Linux's | proc/syscall_file.c | passes it |
| A non-blocking pipe with nothing in it: `-EAGAIN`; a pipe whose writers are all gone: 0 (the end) | Linux's | proc/pipe.c | passes it |
| A reserved field or an unused argument that isn't 0, an unknown flag bit: `-EINVAL` | Linux-like (Linux leaves some unchecked) | every call (APPS-SDK.md section 1) | passes 0s |

## 6. The system call table

Every Linux system call musl 1.2.5 can make on x86_64 (those its source
names that exist on x86_64, plus the socket calls it reaches through
`socketcall`), and what Kovalen does with it. *Phases 1, 2 and 3* are
done; *never* returns `ENOSYS` (or the error named) for the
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
| `fcntl` | **1 (done)** | `F_DUPFD(_CLOEXEC)`, `F_GETFD/SETFD`, `F_GETFL/SETFL` (O_NONBLOCK → `PIPE_SET_FLAGS` / `SOCKET_SETOPT`); locks (`F_SETLK(W)`, `F_GETLK`, OFD forms) → `SYS_LOCK`: the POSIX forms with `FILE_LOCK_PROCESS` (the program's: never in its own way, dropped by closing any descriptor of the file or at its end), the OFD forms per open file (K237) |
| `fork` | **1 (done)** | ENOSYS: Kovalen has no fork, a decided won't-do; `posix_spawn` is built on `SYS_SPAWN` (K240) |
| `futex` | **1 (done)** | WAIT/WAIT_BITSET → `FUTEX_WAIT_NS` (ns, relative or absolute, monotonic or realtime, bitset), WAKE/WAKE_BITSET → `FUTEX_WAKE(_MASK)`, (CMP_)REQUEUE → `FUTEX_(CMP_)REQUEUE`; PI ops ENOSYS (K234) |
| `getegid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `geteuid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getgid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getgroups` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getpid` | **1 (done)** | `SYS_GETPID`; inline fast path |
| `getrandom` | **1 (done)** | `SOCKET_RANDOM` in 256-byte pieces; waits for an unseeded generator unless `GRND_NONBLOCK` (K466; `GRND_INSECURE` waits too, K584: a program asking at boot where the generator seeds slowly waits, possibly for a person's input); `GRND_RANDOM \| GRND_INSECURE`: `EINVAL`, as Linux |
| `getresgid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getresuid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `getrlimit` | **1 (done)** | RLIMIT_NOFILE 1024, enforced by the fd table, and RLIMIT_STACK the main stack's size (section 4.6), both lowerable; RLIMIT_CORE and RLIMIT_RTPRIO 0; every other limit reads unlimited and a change to it is EINVAL (audit 14: never a success that limits nothing; K1241); raising above the maximum EPERM |
| `gettid` | **1 (done)** | `THREAD_SELF` (masked to 30 bits, as futex owner fields need) |
| `getuid` | **1 (done)** | `SYS_IDENTITY` (read once): Kovalen has one identity per process |
| `ioctl` | **1 (done)** | `TIOCGWINSZ` (the console's size from `SYS_CONSOLE_INFO`), `TCGETS`/`TCSETS`/`TCSETSW`/`TCSETSF`/`TCFLSH` on `SYS_CONSOLE_MODE` (ICANON, ECHO, ISIG, ICRNL, VMIN, VTIME honoured; section 5.5), `FIONBIO`, `FIONREAD` |
| `lseek` | **1 (done)** | `FILE_SEEK`; ESPIPE for console, pipes, sockets |
| `madvise` | **1 (done)** | `MEMORY_ADVISE` (MADV_FREE as MADV_DONTNEED) |
| `membarrier` | **1 (done)** | ENOSYS: musl falls back to its signal-based barrier |
| `mmap` | **1 (done)** | `MEMORY_MAP` (prot/flags translated; a file fd → its handle); MAP_32BIT, MAP_HUGETLB → EINVAL; non-file fd → ENODEV; MAP_STACK on private anonymous memory → `MEMORY_ON_TOUCH` (K586, section 5.6); MAP_NORESERVE ignored (promised whole, as every mapping). Small private read/write anonymous ones from the arena (Phase 3, section 5.6) |
| `mprotect` | **1 (done)** | `MEMORY_UNMAP` / `MEMORY_PROTECT` / `MEMORY_SYNC` |
| `msync` | **1 (done)** | `MEMORY_UNMAP` / `MEMORY_PROTECT` / `MEMORY_SYNC` |
| `munmap` | **1 (done)** | `MEMORY_UNMAP` / `MEMORY_PROTECT` / `MEMORY_SYNC`; arena pages: `MEMORY_ADVICE_DONT_NEED` and marked free |
| `nanosleep` | **1 (done)** | `CLOCK_OP_SLEEP` (ns, relative or TIMER_ABSTIME, remaining time on EINTR) |
| `prlimit64` | **1 (done)** | RLIMIT_NOFILE 1024, enforced by the fd table, and RLIMIT_STACK the main stack's size (section 4.6), both lowerable; RLIMIT_CORE and RLIMIT_RTPRIO 0; every other limit reads unlimited and a change to it is EINVAL (audit 14: never a success that limits nothing; K1241); raising above the maximum EPERM |
| `read` | **1 (done)** | fd table (below): console → `CONSOLE_READ/WRITE`, file → `FILE_READ/WRITE`, pipe/socket → their handle calls; inline fast path |
| `readv` | **1 (done)** | the same; writev gathers up to 4 KiB into one call (one console line stays whole); on a socket, readv and writev are recvmsg and sendmsg: a UDP datagram stays whole (audit 14) |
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
| `setrlimit` | **1 (done)** | RLIMIT_NOFILE 1024, enforced by the fd table, and RLIMIT_STACK the main stack's size (section 4.6), both lowerable; RLIMIT_CORE and RLIMIT_RTPRIO 0; every other limit reads unlimited and a change to it is EINVAL (audit 14: never a success that limits nothing; K1241); raising above the maximum EPERM |
| `setuid` | **1 (done)** | EPERM: identity changes only through Kovalen's login/sudo services |
| `uname` | **1 (done)** | filled in user space: `Kovalen`, `kovalen`, release `0.3`, `x86_64` |
| `vfork` | **1 (done)** | ENOSYS: Kovalen has no fork, a decided won't-do; `posix_spawn` is built on `SYS_SPAWN` (K240) |
| `write` | **1 (done)** | fd table (below): console → `CONSOLE_READ/WRITE`, file → `FILE_READ/WRITE`, pipe/socket → their handle calls; inline fast path |
| `writev` | **1 (done)** | the same; writev gathers up to 4 KiB into one call (one console line stays whole); on a socket, readv and writev are recvmsg and sendmsg: a UDP datagram stays whole (audit 14) |
| `accept` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; `SOCKET_ACCEPT` |
| `accept4` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; `SOCKET_ACCEPT` with SOCK_NONBLOCK/CLOEXEC |
| `access` | **2 (done)** | `FILE_STAT` + the mode bits against `SYS_IDENTITY` |
| `adjtimex` | **2 (done)** | EPERM (Kovalen's time service sets the clock) |
| `bind` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `chdir` | **2 (done)** | `CHDIR`, `GETCWD` |
| `chmod` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `chown` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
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
| `fchmod` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms: `FILE_BENEATH_RIGHTS`, only while the fd's name is that file, else ESTALE; F1); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `fchmodat` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `fchmodat2` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `fchown` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms: `FILE_BENEATH_RIGHTS`, only while the fd's name is that file, else ESTALE; F1); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `fchownat` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `fdatasync` | **2 (done)** | `FILE_SYNC` on the descriptor's handle, as fsync (a file's size and entry are written with its data anyway); EINVAL for a pipe, socket or the console |
| `flock` | **2 (done)** | `SYS_LOCK` (advisory, per open file) |
| `fstat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path (K236); one call, `FILE_TIMES` STAT/FSTAT: the details and the times with nanoseconds from one walk of the path (a kernel without it: two calls); `FILE_FSTAT` for an fd |
| `fstatfs` | **2 (done)** | `FS_INFO` on the fd's path |
| `fsync` | **2 (done)** | `FILE_SYNC` (91) on the descriptor's handle: that file's data and what describes it on the disk, not the whole volume (K250); a folder too; EINVAL for a pipe, socket or the console |
| `ftruncate` | **2 (done)** | `FILE_TRUNCATE` |
| `futimesat` | **2 (done)** | `FILE_TIMES` SET (microseconds to nanoseconds), as utimensat (K236) |
| `get_robust_list` | **2 (done)** | the calling thread's list head and its size (`src/thread/kovalen_robust.c`, K234); another thread: ESRCH |
| `getcpu` | **2 (done)** | 0: Kovalen moves threads freely |
| `getcwd` | **2 (done)** | `GETCWD` |
| `getdents` | **2 (done)** | never called (musl uses getdents64) |
| `getdents64` | **2 (done)** | `DIR_READ` → linux_dirent64 (d_ino a hash of the path) |
| `getitimer` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241) |
| `getpeername` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `getpgid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `getppid` | **2 (done)** | `PROCESS_INFO`'s parent (0 for a program the kernel started) |
| `getpriority` | **2 (done)** | PRIO_PROCESS → `SCHED_GET_PRIORITY`/`SCHED_SET_PRIORITY` mapped to nice values; others EINVAL |
| `getrusage` | **2 (done)** | `CLOCK` process/thread CPU time as user time; children and the rest 0 |
| `getsid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `getsockname` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `getsockopt` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; options one by one, others ENOPROTOOPT |
| `gettimeofday` | **2 (done)** | clock_gettime(CLOCK_REALTIME) (musl itself uses clock_gettime) |
| `kill` | **2 (done)** | `SIGNAL_SEND`; pid 0 (and -getpid()) `SIGNAL_SEND_TREE`: ourselves and the programs we started; -1 `SIGNAL_SEND_ALL`: every program we may signal but process 1, the services and ourselves (K238, section 5.5) |
| `lchown` | **2 (done)** | `CHMOD` / `CHOWN` by path (fd forms through the fd's path); AT_SYMLINK_NOFOLLOW (and lchown) on a link EOPNOTSUPP, unknown flags EINVAL (audit 14, section 5.6) |
| `link` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `linkat` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `listen` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `lstat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path (K236); one call, `FILE_TIMES` STAT/FSTAT: the details and the times with nanoseconds from one walk of the path (a kernel without it: two calls); symbolic links not followed |
| `mincore` | **2 (done)** | ENOSYS |
| `mkdir` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `mkdirat` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `mlock` | **2 (done)** | 0: Kovalen never pages memory out |
| `mlock2` | **2 (done)** | 0: Kovalen never pages memory out |
| `mlockall` | **2 (done)** | 0: Kovalen never pages memory out |
| `mremap` | **2 (done)** | ENOSYS: musl's realloc maps and copies |
| `munlock` | **2 (done)** | 0 |
| `munlockall` | **2 (done)** | 0 |
| `newfstatat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path (K236); one call, `FILE_TIMES` STAT: the details and the times with nanoseconds from one walk of the path (a kernel without it: two calls) |
| `open` | **2 (done)** | `FILE_OPEN` (flags translated; O_APPEND → `FILE_APPEND`; dirfd resolved by its path) |
| `openat` | **2 (done)** | `FILE_OPEN` (flags translated; O_APPEND → `FILE_APPEND`; dirfd resolved by its path) |
| `pause` | **2 (done)** | `SIGNAL_SUSPEND` on the current mask |
| `personality` | **2 (done)** | 0 (PER_LINUX) only |
| `pipe` | **2 (done)** | `PIPE_CREATE` |
| `pipe2` | **2 (done)** | `PIPE_CREATE` (O_NONBLOCK → `PIPE_SET_FLAGS`, O_CLOEXEC kept in the fd table) |
| `poll` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239) |
| `ppoll` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239); the mask set atomically with the wait (`handle_wait_signals`) |
| `prctl` | **2 (done)** | PR_SET_NAME (cut to 15 bytes) / PR_GET_NAME → `THREAD_SET_NAME` / `THREAD_GET_NAME` on the calling thread (K587); others EINVAL |
| `pread64` | **2 (done)** | `SYS_FILE_PREAD` / `SYS_FILE_PWRITE`: at the offset, the position untouched (K237, done) |
| `preadv` | **2 (done)** | `SYS_FILE_PREAD` / `SYS_FILE_PWRITE`: at the offset, the position untouched (K237, done) |
| `preadv2` | **2 (done)** | `SYS_FILE_PREAD` / `SYS_FILE_PWRITE`: at the offset, the position untouched (K237, done) |
| `pselect6` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239); the mask set atomically with the wait (`handle_wait_signals`) |
| `pwrite64` | **2 (done)** | `SYS_FILE_PREAD` / `SYS_FILE_PWRITE`: at the offset, the position untouched (K237, done) |
| `pwritev` | **2 (done)** | `SYS_FILE_PREAD` / `SYS_FILE_PWRITE`: at the offset, the position untouched (K237, done) |
| `pwritev2` | **2 (done)** | `SYS_FILE_PREAD` / `SYS_FILE_PWRITE`: at the offset, the position untouched (K237, done) |
| `readahead` | **2 (done)** | 0 (advice; EBADF for a bad fd) |
| `readlink` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink); `/proc/self/exe` answered from `AT_EXECFN`, the program's path (K587) |
| `readlinkat` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink); `/proc/self/exe` as readlink |
| `recvfrom` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; MSG_PEEK/MSG_OOB EOPNOTSUPP; UDP through `SOCKET_RECV_DATAGRAM`: MSG_TRUNC returns a cut datagram's whole length (G7; EOPNOTSUPP on TCP) |
| `recvmmsg` | **2 (done)** | one recvmsg after another (at most 1024); MSG_WAITFORONE stops waiting after the first; the timeout is looked at after each datagram and the time left written back, as on Linux (audit 14) |
| `recvmsg` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT (iovecs gathered; no ancillary data); MSG_TRUNC in `msg_flags` for a cut datagram (G7) |
| `rename` | **2 (done)** | `RENAME`, and over an existing file (FAT, exFAT and ramfs refuse the name) `FILE_REPLACE`, as Linux replaces it (K321); a file over a folder EISDIR, a folder over a file ENOTDIR; folder over folder and links on either side still EEXIST (paths resolved against dirfd's path); ramfs refuses replacing an open file (EBUSY) |
| `renameat` | **2 (done)** | `RENAME`, and over an existing file (FAT, exFAT and ramfs refuse the name) `FILE_REPLACE`, as Linux replaces it (K321); a file over a folder EISDIR, a folder over a file ENOTDIR; folder over folder and links on either side still EEXIST (paths resolved against dirfd's path); ramfs refuses replacing an open file (EBUSY) |
| `renameat2` | **2 (done)** | as renameat; RENAME_NOREPLACE EEXIST if the name is there (looked at first, not atomic); RENAME_EXCHANGE/RENAME_WHITEOUT EINVAL |
| `rmdir` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `rt_sigaction` | **2 (done)** | `SIGNAL_ACTION` with the layer's trampoline: Linux siginfo and ucontext built and read back (signal.c); SIGCANCEL without SA_RESTART |
| `rt_sigpending` | **2 (done)** | signal.c: `SIGNAL_PENDING` / `SIGNAL_SUSPEND` |
| `rt_sigqueueinfo` | **2 (done)** | `SIGNAL_SEND_VALUE`: `si_value` and `SI_QUEUE` delivered, `si_pid`/`si_uid` from the kernel (K238) |
| `rt_sigreturn` | **2 (done)** | never called: the trampoline returns with `SIGNAL_RETURN` |
| `rt_sigsuspend` | **2 (done)** | signal.c: `SIGNAL_PENDING` / `SIGNAL_SUSPEND` |
| `rt_sigtimedwait` | **2 (done)** | signal.c: `SIGNAL_WAIT`, one sleep until a signal of the set, another signal (EINTR) or the timeout (EAGAIN) (K238) |
| `sched_get_priority_max` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_get_priority_min` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_getaffinity` | **2 (done)** | every processor (`SYS_CPU_STATS`); setaffinity accepts a mask of every processor and refuses a narrower one with EINVAL - Kovalen pins no thread (K240; audit 14: it was accepted) |
| `sched_getparam` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_getscheduler` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_rr_get_interval` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_setaffinity` | **2 (done)** | every processor (`SYS_CPU_STATS`); setaffinity accepts a mask of every processor and refuses a narrower one with EINVAL - Kovalen pins no thread (K240; audit 14: it was accepted) |
| `sched_setparam` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `sched_setscheduler` | **2 (done)** | SCHED_OTHER/BATCH/IDLE with priority 0 only (no realtime classes: EPERM); rr interval 10 ms |
| `select` | **2 (done)** | `HANDLE_WAIT` on pipes and sockets (max 128); files and folders always ready; the console in 20 ms slices of `CONSOLE_READ` with a timeout (K239) |
| `sendfile` | **2 (done)** | pread and write through a 4 KiB buffer; the input must be a file (EINVAL); without an offset the file's position moves by what was sent, so a short write loses nothing (audit 14) |
| `sendmmsg` | **2 (done)** | one sendmsg after another (at most 1024) |
| `sendmsg` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT (iovecs gathered; no ancillary data); MSG_TRUNC in `msg_flags` for a cut datagram (G7) |
| `sendto` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `set_robust_list` | **2 (done)** | accepted, nothing to keep: musl walks a thread's robust list itself when it ends, and a thread can't end any other way on Kovalen (a fault ends the program). So robust mutexes work, private and process-shared (futex words are the program's own) - K234 |
| `setitimer` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241) |
| `setpgid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `setpriority` | **2 (done)** | PRIO_PROCESS → `SCHED_GET_PRIORITY`/`SCHED_SET_PRIORITY` mapped to nice values; others EINVAL |
| `setsid` | **2 (done)** | a program's process group and session are itself; other pids ESRCH (K240) |
| `setsockopt` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT; options one by one, others ENOPROTOOPT |
| `settimeofday` | **2 (done)** | EPERM (Kovalen's time service sets the clock) |
| `shutdown` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `sigaltstack` | **2 (done)** | `SIGNAL_ALTSTACK`; a stack smaller than a handler needs is refused with ENOMEM (K1244: the kernel's frame, AT_MINSIGSTKSZ, plus the trampoline's 1536 and 1024 for the handler; MINSIGSTKSZ is 6144, SIGSTKSZ 16384, sysconf(_SC_MINSIGSTKSZ) says the real minimum; patch 0013) |
| `socket` | **2 (done)** | `SYS_SOCKET`: TCP and UDP over IPv4, `sockaddr_in` translated (socket.c); AF_INET6 and AF_UNIX EAFNOSUPPORT |
| `socketpair` | **2 (done)** | EOPNOTSUPP for AF_UNIX, else EAFNOSUPPORT: Kovalen has no local sockets yet |
| `splice` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `stat` | **2 (done)** | `FILE_STAT` → struct stat; st_ino a hash of the path (K236); one call, `FILE_TIMES` STAT: the details and the times with nanoseconds from one walk of the path (a kernel without it: two calls) |
| `statfs` | **2 (done)** | `FS_INFO` → struct statfs (f_files = blocks: no node counts) |
| `statx` | **2 (done)** | ENOSYS: musl uses newfstatat on x86_64 |
| `symlink` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `symlinkat` | **2 (done)** | `SYS_LINK` (hard and symbolic links, readlink) |
| `sync` | **2 (done)** | `FS_SYNC` |
| `sync_file_range` | **2 (done)** | 0 (advice; EBADF for a bad fd) |
| `syncfs` | **2 (done)** | `FS_SYNC` with the descriptor's path (the one file system it is on; all of them if the path isn't known) |
| `sysinfo` | **2 (done)** | `SYS_SYSTEM_INFO` (uptime, memory, processes) |
| `tee` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `timer_create` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241); SIGEV_THREAD timers are musl's own threads |
| `timer_delete` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241) |
| `timer_getoverrun` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241) |
| `timer_gettime` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241) |
| `timer_settime` | **2 (done)** | a helper thread of the layer (timer.c: `THREAD_CREATE_EX`, `FUTEX_WAIT_NS` absolute) sends the signal; 32 timers, slot 0 for setitimer/alarm; overruns counted (one signal out at a time), CPU-time timers EINVAL, a step of the wall clock not followed (K241) |
| `times` | **2 (done)** | `CLOCK` process CPU time |
| `tkill` | **2 (done)** | `SIGNAL_SEND_THREAD` (pthread_kill, pthread_cancel) |
| `rt_tgsigqueueinfo` | **2 (done)** | `SIGNAL_SEND_THREAD_VALUE` to a thread of this program, as `rt_sigqueueinfo` (K238) |
| `truncate` | **2 (done)** | `FILE_TRUNCATE` (opened by path) |
| `umask` | **2 (done)** | kept in user space, applied to the mode of `FILE_OPEN` / `DIR_CREATE` |
| `unlink` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `unlinkat` | **2 (done)** | `FILE_DELETE`, `DIR_CREATE`/`DIR_DELETE`, `RENAME` (paths resolved against dirfd's path); ramfs refuses removing an open file (EBUSY) |
| `utimensat` | **2 (done)** | `FILE_TIMES` SET / FSET (abi/file.h, FILE TIMES; K236): UTIME_NOW and UTIME_OMIT; a NULL path is the descriptor's file (futimens: FSET, which needs a descriptor opened to write; a folder's by its path); AT_SYMLINK_NOFOLLOW on a link is EOPNOTSUPP; the access time is never moved by reads |
| `utimes` | **2 (done)** | `FILE_TIMES` SET, as utimensat (K236) |
| `vmsplice` | **2 (done)** | ENOSYS: musl and programs fall back to read/write |
| `wait4` | **2 (done)** | `SYS_WAIT` for children started by posix_spawn; exit codes and signal deaths as Linux statuses |
| `waitid` | **2 (done)** | `SYS_WAIT` for children started by posix_spawn; WNOWAIT EINVAL (K240) |
| `epoll_create` | **3 (done)** | a layer object: an interest list polled with `HANDLE_WAIT`; ET reported level-triggered, closed fds dropped (events.c, K245) |
| `epoll_create1` | **3 (done)** | a layer object: an interest list polled with `HANDLE_WAIT`; ET reported level-triggered, closed fds dropped (events.c, K245) |
| `epoll_ctl` | **3 (done)** | ADD/MOD/DEL on the layer's interest list (1024 entries); EPOLLONESHOT kept, EPOLLET edge-triggered by EAGAIN re-arming (section 5.6), EPOLLEXCLUSIVE accepted; ADD and MOD wake a waiting `epoll_wait` |
| `epoll_pwait` | **3 (done)** | a poll of the interest list (`HANDLE_WAIT`), the mask set atomically with the wait as `ppoll`'s |
| `epoll_wait` | **3 (done)** | a poll of the interest list (`HANDLE_WAIT`), plus the epoll's "list changed" pipe |
| `eventfd` | **3 (done)** | a layer object: a 64-bit counter and a readiness pipe (events.c) |
| `eventfd2` | **3 (done)** | a layer object: a 64-bit counter and a readiness pipe; EFD_SEMAPHORE, EFD_NONBLOCK, EFD_CLOEXEC |
| `memfd_create` | **3 (done)** | a file in `/dev/shm` with no name (`FILE_UNNAMED`): an ordinary fd (read, write, ftruncate, mmap); no seals (K246) |
| `signalfd` | **3 (done)** | a layer object reading its set through `sigtimedwait`; a wait on it ends when a signal of the set comes (the kernel's watch, K245) |
| `signalfd4` | **3 (done)** | a layer object reading its set through `sigtimedwait`; a wait on it ends when a signal of the set comes (the kernel's watch, K245) |
| `timerfd_create` | **3 (done)** | a layer object fed by a slot of timer.c's helper thread (expirations counted) |
| `timerfd_gettime` | **3 (done)** | the slot's remaining time and interval |
| `timerfd_settime` | **3 (done)** | the slot armed: relative or TFD_TIMER_ABSTIME, with an interval |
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
| `msgctl` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `msgget` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `msgrcv` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `msgsnd` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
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
| `semctl` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `semget` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `semop` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `semtimedop` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `set_thread_area` | never | ENOSYS: not used on x86_64 (arch_prctl is) |
| `setdomainname` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `sethostname` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `setns` | never | ENOSYS: no Linux capabilities or namespaces |
| `setxattr` | never | ENOSYS: no extended attributes (ENOTSUP) |
| `shmat` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `shmctl` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `shmdt` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `shmget` | never | ENOSYS: no System V IPC, a decided won't-do (K243); `shm_open` (`/dev/shm`) is the way |
| `swapoff` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `swapon` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `syslog` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `umount2` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |
| `unshare` | never | ENOSYS: no Linux capabilities or namespaces |
| `vhangup` | never | ENOSYS: system administration belongs to Kovalen's own services and commands |

## 7. Phase 2 and 3 plans

### 7.1 Kernel additions (Kovalen-native, each with KTESTs) - done; the time page not needed

| Addition | Why | Who else gains |
|---|---|---|
| `THREAD_CREATE_EX`: like `THREAD_CREATE`, plus a "set child tid" address written before the thread runs and a "clear child tid" address the kernel zeroes and futex-wakes when the thread ends; no handle (a detached kernel thread) | musl's `pthread_create` (`clone` with `CLONE_CHILD_SETTID`/`CLEARTID`): `pthread_join` and the thread list lock wait on that word | `user/lib`'s threads could drop their join handles |
| `THREAD_SET_CLEAR_ID` (the main thread's `set_tid_address`) | the main thread's exit wakes waiters too | - |
| `THREAD_EXIT_RANGE`: end the thread and unmap [base, base+len) | musl's `__unmapself` (a detached thread frees its own stack, which `mprotect` of the guard page split into two mappings) | user/lib detached threads |
| `FUTEX_WAIT_NS` (nanoseconds, relative or absolute, monotonic or realtime) and `FUTEX_WAIT_BITSET`-style mask | condition variable and `sem_timedwait` deadlines; Rust's std uses `FUTEX_WAIT_BITSET` with an absolute deadline | user/lib's timed waits |
| `FUTEX_REQUEUE` / `FUTEX_CMP_REQUEUE` | musl's condition variables (without it, a wake of all waiters: correct, thundering herd) | - |
| ~~A shared, read-only time page~~ not done | `clock_gettime` with no system call (Linux's vDSO). The benchmarks (section 8.2) say it does not matter yet | every program |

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

### 7.3 Phase 3: a real program, benchmarks, fuzzing - done

* `/dev/null`, `/dev/zero`, `/dev/shm` in the kernel (section 4.4); the
  13 event calls and `memfd_create` in the layer (section 5.6).
* Lua 5.4.7, unchanged, built by its own Makefile with
  `CC=tools/kovalen-musl-gcc` (section 8). Its library, `liblua.a`, is
  linked into `kui-lua` (TK6, `user/musl/kuilua`): Kovalen UI from Lua
  through the bridge, which now carries kui itself (`user/kui`, its
  Kovalen runner, and `system_prefs.c` with the kernel library's time and
  format code it needs). `/bin/kui-lua` is on both ISOs, and every app
  written in Lua carries a copy as its program (docs/APPS-SDK.md "Apps in
  Lua"; KTEST `lua_apps_install_from_kapp_and_pass_their_selftests`).
* zlib 1.3.1's `minigzip`, unchanged, built by zlib's own configure and
  Makefile (section 8).
* SQLite 3.55.0's shell `sqlite3`, unchanged: `shell.c` and the
  amalgamation `sqlite3.c` compiled as sqlite.org's own instructions do
  (section 8). Lua, `minigzip`, `sqlite3` and `muslbench` are on the
  user's stick too (`MUSL_SHIPPED`), the rest of the musl programs only
  on the test ISO.
* TinyCC as an installable app, `tcc.kapp` (section 3 and 8; built by
  Kovalen-apps): a C compiler on Kovalen. Anyone may compile; what it makes runs only where
  the execution policy allows programs - root compiles into a folder
  root allowed with `security allow` - and `tcc -run` cannot work, by
  design, since it needs memory both writable and executable.
  Its `app.conf` has `terminal = tcc -v`: TinyCC has no window, so the
  Start menu opens it in the Terminal (`terminal --app=tcc`), which reads
  that line from the installed app.conf and types `run tcc -v`. As every
  program in Kovalen's shell, it is started with `run`:
  `run tcc hello.c -o hello`.
* Benchmarks of musl against `user/lib` (section 8.2).
* A host fuzzer of the layer's conversions (section 8).
* Crash resilience: a musl program that faults takes down only itself
  (section 8).
* Decided won't-dos (owner, Phase 2 review): `fork`/`vfork` (K240) and
  System V IPC (K243). The shell: `/bin/sh` is kosh (K242, section 5.6b).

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
  `src/proc/musl_test.c` that wants exit 0 and "NAME: all checks passed".
  Audit 14 added (each mutation-checked: the check fails with its fix
  taken out): `muslthreads` - a cancelled thread's cleanup handler that
  blocks on a mutex and sleeps; `muslsignals` - actions switched between
  a handler and SIG_IGN/SIG_DFL while another thread raises (`dflrace`:
  the death is by the signal, never SIGSEGV) and the `execve` stand-in
  (`execwrap`/`execchild`: SIGTERM passed on, a close-on-exec lock let
  go); `muslfiles` - `AT_SYMLINK_NOFOLLOW` for fchmodat/fchownat, refused
  rlimits and affinity, many `addopen`s leaking nothing, `posix_spawnp`
  running an `O_EXCL` action once; `muslevents` - a short sendmsg/
  recvmsg re-arms an EPOLLET entry; and `muslnet sockets`
  (`musl_socket_calls_keep_datagrams_whole_and_dontwait_per_call`):
  sendfile's position after a short send, recvmmsg's MSG_WAITFORONE and
  timeout, whole UDP datagrams through writev/readv/sendmsg (EMSGSIZE),
  MSG_DONTWAIT per call against a blocking reader, 16 KiB thread stacks
  for recvmsg and epoll_wait, epoll's maxevents. sockettest checks
  `SOCKET_CALL_DONTWAIT` itself and the beneath KTEST `FILE_BENEATH_CHOWN`.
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
    SIGEV_THREAD); and (K238) `sigqueue` values to the process and to a
    thread, in order, `sigtimedwait`/`sigwaitinfo` woken within 2 ms of
    the send (the median of 9: the old 5 ms looks gave 2.5 ms or more),
    timeouts, `EINTR`, a blocked `SIGCHLD` waited for, and `kill(0)` /
    `kill(-1)` with children of its own. Two kernel tests run it in
    other modes: `musl_sigtimedwait_sleeps_once_until_its_deadline`
    (the waiting thread stays asleep on one 10 s deadline and uses no
    CPU time for 300 ms, then a signal ends the wait at once) and
    `musl_kill_reaches_the_group_and_everyone_it_may` (as a user of its
    own in the foreground: `kill(0)` misses a program of that user it did
    not start, `kill(-1)` reaches it, and another user's program is
    reached by neither).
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
  Today: 116 of 131 pass; the 15 expected failures are fork/vfork (5,
  won't-do), no shell or tools (2), System V IPC (3, won't-do),
  priority-inheriting mutexes (2: K808; robust ones work since K234),
  named semaphores (2: `sem_open` tells semaphores
  apart by `st_ino`, a hash of the path here, K236) and
  strptime's `%F %s %z`, which came after musl 1.2.5 (1). Phase 3 closed
  `stat`, `syscall-sign-extend` (`/dev/null`) and `pthread_cancel-points`
  (`shm_open`).
* Phase 3's programs, run the same way:
  - `muslevents` (`musl_eventfd_timerfd_signalfd_epoll_memfd_and_shm_work`):
    eventfd (semaphore mode, limits, a thread adding while another
    waits, `dup`), timerfd (one-shot, periodic counts, absolute,
    disarming), signalfd (read, poll, epoll), epoll (pipes, eventfd,
    timerfd and a listening socket in one list, one-shot, MOD/DEL and
    their errors, timeouts, a closed fd leaving the list),
    memfd_create (write, mmap shared, ftruncate), `/dev/null` and
    `/dev/zero` (also as a spawned child's output), `shm_open` between
    two programs, and the arena (3000 small mappings - three times the
    region limit - unmapped and mapped again zeroed, `MAP_FIXED` laid over
    them, 40 MB of small mallocs, 600 guard pages made with `mprotect`
    and unmapped, K585).
  - `muslterm` (section 4.5; `user/musl/tests/muslterm.c`): termios
    through the layer while someone else types. On the screen's console
    (`musl_raw_mode_reads_single_bytes_and_the_console_mode_comes_back`,
    `musl_no_echo_and_line_modes_read_lines_and_the_mode_comes_back`
    in `musl_test.c`: the program says "muslterm: type up" and the KTEST
    injects the key with `input_report_key`, as `input_test.c` does):
    `cfmakeraw` then single bytes - 'a' alone, Up as `ESC [ A`, Ctrl+C as
    the byte 3 (no interrupt counted), Enter as `'\r'` - VMIN 0/VTIME 0
    (0 at once) and VMIN 0/VTIME 2 (0 after 0.2 s); a password read with
    ECHO off; a line edited with Backspace and an arrow (left out), then
    Ctrl+D as the end of input; and the console back to the default -
    Ctrl+C an interrupt again - after it exits in raw mode and after it
    crashes in raw mode. In a terminal window
    (`a_terminal_reads_raw_and_no_echo_and_puts_the_mode_back`, `termtest
    rawmode`): the same, plus what is shown - the edited line's echo
    ("hellp\b \bo world"), the password never - the terminal's mode
    read through its handle, and the shell echoing and stopping a program
    with Ctrl+C afterwards.
    libc-test has no test that touches termios (none names `tcgetattr`,
    `tcsetattr`, `cfmakeraw`, `isatty` or a pty).
  - `muslcrash` (`a_musl_program_that_crashes_takes_down_only_itself`):
    children that dereference NULL, overflow the main stack, overflow a
    thread's stack, fault in a thread, `abort`, and return from a SIGSEGV
    handler (`SA_RESETHAND`); each ends alone with the signal `waitpid`
    reports, the parent goes on, and another program runs afterwards.
  - `muslstack` (`a_program_can_ask_for_a_bigger_main_stack`, K232): one
    source built three ways (`user/musl/musl.mk`). `muslstack`, linked
    with `-z stack-size=8 MiB`, and `muslstack256`, linked plainly, each
    check `getrlimit(RLIMIT_STACK)` (8 MiB and 256 KiB), that raising
    it is EPERM and lowering it is reported, that a child recursing
    until 64 KiB is left survives, and that one recursing without end
    gets SIGSEGV just below the stack's bottom (its handler, on an
    alternate stack, checks the fault address). `muslstackhuge` asks for
    128 MiB: the KTEST's spawn and `muslstack`'s `posix_spawn` both get
    ENOEXEC.
  - `lua` (`lua_built_unchanged_with_musl_runs_a_script`): Lua 5.4.7 from
    its release tarball (`tools/fetch_lua.sh`, SHA-256 checked, in
    `external/`), built by its own Makefile (`posix` settings) with
    `CC=tools/kovalen-musl-gcc`, not one file changed, shipped as
    `/bin/lua` on both ISOs (about 460 KB on the stick). The KTEST writes a script to `/tmp` and
    runs it: 34 checks - numbers through printf and strtod, string
    patterns, `string.pack`, utf8, sorting, closures, coroutines, errors
    through setjmp/longjmp, the C stack overflowing safely, 200 000 small
    tables allocated and collected, files in `/tmp` (lines, seek,
    rename, remove, `tmpname`), `strerror`, `os.time`/`os.date`/`mktime`,
    `load` and `string.dump`.
  - `minigzip` (`minigzip_built_unchanged_with_musl_packs_and_unpacks_gzip`):
    zlib 1.3.1's own small gzip, from its release tarball
    (`tools/fetch_zlib.sh`, SHA-256 checked), built by zlib's configure
    and Makefile, not one file changed; about 210 KB on the stick. The
    KTEST packs 200 KB (half text, half random) with `-9` - the original
    goes, the `.gz` has gzip's magic and is smaller - and unpacks it
    byte for byte; opens a `.gz` the build machine's gzip made; and a
    damaged `.gz` ends with minigzip's own error (exit 1), not a crash.
  - `sqlite3` (`sqlite3_built_unchanged_with_musl_keeps_a_database`):
    SQLite 3.55.0's shell, about 1.7 MB on the stick. Three processes on
    one database in `/tmp`, each running a script with `-bail` whose
    checks go into a table: the first inserts 20 000 rows in a
    transaction and checks sums, an index, JSON, `sqrt`, dates,
    `randomblob` (getrandom) and an FTS5 full-text search; the second
    reopens it (all there, `integrity_check` ok), rolls a `DELETE` back,
    switches to WAL (a `MAP_SHARED` mapping of the `-shm` file, `fcntl`
    locks) and updates in it; the third sees the update, checks integrity
    again and checkpoints.
  - `tcc` (`tcc_installed_as_an_app_compiles_c_on_kovalen`, in
    `src/proc/kapp_test.c`; only with Kovalen-apps' `tcc.kapp` on the
    test disk, as its `make test-tcc` does): root installs it; a user compiles
    two files and the program is refused in `/tmp` (not a trusted
    place); root compiles them into a folder it then allows, and the
    user runs it (qsort, malloc, `snprintf`, `sqrt`, a function from the
    second file); `tcc -run` fails; a file with a syntax error gives
    TinyCC's error, exit 1 and no output; root uninstalls it.
  - `muslbench` and `libbench` (`libc_benchmarks_run_with_musl_and_with_user_lib`):
    section 8.2.
* **The host fuzzer** (`make fuzz-net-quick` runs it with the others, a
  few seconds; `make fuzz-net` for minutes): `tools/fuzz/net/fuzz_musl.c`
  builds the layer's files unchanged for the build machine
  (`KOVALEN_HOST_FUZZ` turns the `syscall` instruction into a call to a
  made-up kernel) under ASan and UBSan, and drives the conversions both
  ways: paths (`__kv_resolve`: working folder, dirfds, `.`, `..`, too
  long), `struct stat` from any file information (files, folders,
  devices, links, pipes, sockets, the console), `getdents64` records with
  any buffer size, socket addresses to the kernel (any family and length)
  and back (into a buffer of any length, `MSG_WAITALL` too), the signal
  frame through the trampoline into `siginfo_t`/`ucontext_t` and the
  handler's changes back, wait statuses from any exit code, `statfs` and
  `readlink`. The kernel side keeps its documented promises (names
  NUL-terminated, counts no larger than asked); the values are anything.
  It found the `recvfrom` overflow of section 5.6. Environment blocks are
  not converted by the layer (the kernel builds them from `envp`;
  `src/proc/environment_test.c` tests that side).

* The bridge (section 3.1), in `src/proc/musl_window_test.c`, on a real
  desktop:
  - `muslwindow --selftest`
    (`musl_window_types_resizes_clicks_closes_and_plays`): the test types
    "kv" into its field, maximizes it (Super+Up), clicks its middle and
    closes it (Alt+F4); the program checks it saw each, then plays a tone
    and waits until it was heard.
  - `muslframes --selftest` (`musl_window_flips_whole_frames_to_the_screen`):
    five colours flipped with `WM_FLAG_FLIP`, the framebuffer's middle
    pixel read for each (both halves of the buffer, and a new buffer after
    a resize), the last one full screen with the screen's edges checked;
    then one second of each path, whose numbers go to the log.
  - `muslwindow --clock` (`musl_audio_clock_follows_the_sound`): the sound
    clock's rate against the monotonic clock (within 5%) and its deviation
    every 5 ms, pause (it holds), flush for a seek (it lands exactly on
    what was written), drain.

### 8.2 Benchmarks

`muslbench` and `libbench` are the same source
(`user/musl/bench/libc_bench.h`), built once with musl and once with
`user/lib`; each measurement is the median of five rounds. `make test-one
KTEST=libc_benchmarks KTEST_CMDLINE=bench=full` runs the full set (about
five minutes); the KTEST in `make test` runs a tenth of it and only wants
both to finish. The numbers are from QEMU **without** KVM (the build
machine has no `/dev/kvm`): every instruction is emulated, so absolute
times are far above real hardware and run-to-run noise is large (getpid
moved from 554 to 875 ns between two runs of the same code). Ratios
between the two columns are what to read; re-measuring on the Legion is
K248. Run B is the final code (with the arena); run A was before it.

| ns per operation (median) | musl, run A | musl, run B | user/lib, run A | user/lib, run B |
|---|---:|---:|---:|---:|
| system call (`getpid`) | 554 | 875 | 595 | 577 |
| `clock_gettime` | 2 687 | 1 761 | 1 761 | 1 943 |
| `memcpy` 64 B | 92 | 82 | 83 | 86 |
| `memcpy` 4 KiB | 28 386 | 28 208 | 28 342 | 31 831 |
| `memcpy` 1 MiB (source misaligned by 1) | 7 594 027 | 8 074 148 | 1 901 367 | 1 990 165 |
| `strlen` 1000 B | 274 | 273 | 2 592 | 2 936 |
| `malloc`+`free` 64 B | 2 266 | 3 267 | 27 112 | 27 316 |
| `malloc`+`free` 4 KiB | 1 068 | 1 162 | 68 230 | 79 509 |
| `malloc`+`free` 256 KiB | 111 354 | 80 320 | 88 697 | 47 986 |
| thread start + join | 189 376 | 240 629 | 150 437 | 82 073 |
| futex ping-pong (one way) | 8 425 | 9 668 | 11 297 | 8 431 |

What they say:
* **System calls cost the same** through musl's layer as through
  `user/lib` (`getpid`: one Kovalen call either way; the differences are
  noise). The inline fast paths work.
* **`clock_gettime`** is one Kovalen call in both, and the two runs swap
  which is faster: within noise. musl looks for a vDSO once (none) and
  then calls the layer. **No shared time page**: at about a microsecond
  per call even under emulation, a video player asking the time a few
  thousand times a second spends well under 1% there. The question comes
  back if a profile on real hardware says otherwise.
* **`strlen`** is 10× faster in musl (a word at a time; `user/lib` goes
  byte by byte); **small `malloc`s** 10-60× (mallocng's slots against
  `user/lib`'s simple allocator).
* **Large `memcpy` from a misaligned source** is 4× slower in musl under
  emulation: musl's `memcpy.s` uses `rep movsq`, which QEMU's TCG runs
  slowly, while `user/lib` copies with SSE loops chosen for exactly that
  (see `src/lib/string.c`). On real processors `rep movsq` is fast; K248
  is to check on the Legion before deciding anything.
* **256 KiB `malloc`** is a fresh `mmap`/`munmap` each time in musl
  (above mallocng's threshold): two system calls and page faults.
* **Thread start + join** costs more in musl (a stack mapped with a
  guard page, TLS copied, `THREAD_CREATE_EX`, the join's futex) - 1.3× to
  3× under emulation; it is not on any hot path of the planned ports.
* **Futex ping-pong** is the same kernel path in both.

**Frames to the screen (`muslframes [seconds]`).** It opens a window
the size of the screen (a 1920x1080 window where the screen allows),
draws on frame callbacks (copies of prepared pictures and a moving bar,
as a player copies decoded frames) and reports frames per second, the
program's time per frame (drawing, presenting), the desktop's (composing,
of which the copy to the screen), missed frames, and the same costs
scaled to 1920x1080. Plain is the ordinary window (the wm library draws
into a private copy and copies the changed part into the shared buffer
on present); flip is `WM_FLAG_FLIP` (no copy in the program). From the
KTEST under QEMU **without** KVM, a 1264x734 window (December 2026; two
runs, so the noise shows):

| per frame | plain | flip |
|---|---:|---:|
| frames/s (60 Hz clock) | 39.7 / 58.7 | 42.7 / 54.9 |
| program: draw | 2.84 / 2.05 ms | 3.09 / 2.52 ms |
| program: present | 2.42 / 1.58 ms | 0.07 / 0.05 ms |
| desktop: compose (to the screen) | 20.3 (14.4) / 13.3 (9.4) ms | 20.0 (14.8) / 14.8 (10.7) ms |
| scaled to 1080p: program / desktop | 11.8 / 45.3 ms; 8.1 / 29.8 ms | 7.1 / 44.6 ms; 5.8 / 33.0 ms |

The flip removes the program's copy (present: 2.4 ms to under 0.1 ms;
at 1080p about 5 ms of emulated copying a frame). What is left is the
desktop's two copies (the window into its back buffer, the back buffer to
the framebuffer), each 8 MB at 1080p. Under emulation they cost 30-45 ms
together; on the Legion an 8 MB copy in memory takes about 1-2 ms and
the write-combined copy to the framebuffer a few ms, so 60 frames a
second at 1080p is within reach - to be measured there (`muslframes 10`
in a terminal; PLAN.md K336). Running both copies only for the changed
part and skipping covered layers already happens (desktop `compose.c`).

### 8.5 FFmpeg and dav1d: the libraries of a media player

What a player will link, built and checked; the player itself is not
here. Everything is in `user/musl/ffmpeg.mk` (included by `musl.mk`).

**Sources.** FFmpeg 9.1 (`tools/fetch_ffmpeg.sh`: ffmpeg.org's
`ffmpeg-9.1.tar.xz`, SHA-256
`1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433`,
whose detached signature was checked with FFmpeg's release key FCF9 86EA
15E6 E293 A564 4F10 B432 2F04 D676 58D8 - FFmpeg publishes no checksum
file) and dav1d 1.5.5 (`tools/fetch_dav1d.sh`: VideoLAN's
`dav1d-1.5.5.tar.xz`, SHA-256
`ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e`, the
value VideoLAN publishes beside it; its signature checked too, with the
VideoLAN release key 65F7 C6B4 206B D057 A7EB 7378 7180 713B E58D 1ADC,
which gpg reports as expired). Tarballs in `external/`, never committed;
**built unchanged**: no patch, no file changed, and nothing had to be
added to the translation layer (below).

**dav1d** is built by meson and ninja. meson is not a tool of the build
machine: `make` installs one version (1.12.1, its wheel's SHA-256 pinned
with `pip --require-hashes`) into a venv, `build/meson-venv`. A cross
file (`build/musl/dav1d-cross.txt`) names `tools/kovalen-musl-gcc` as the
compiler and the host as "linux x86_64" - musl's interface is Linux's.
Options: static, `-Dbitdepths=8,16` (8-bit and 10/12-bit AV1),
`-Denable_asm=true` (its SSE2 ... AVX2 and AVX-512 code, chosen at run
time), no tools, tests, examples or docs.

**FFmpeg** is built by its configure and Makefile, out of tree in
`build/musl/ffmpeg-obj`, with `--enable-cross-compile --arch=x86_64
--target-os=linux --cc=tools/kovalen-musl-gcc`, finding dav1d through the
build machine's `pkg-config` (`PKG_CONFIG_LIBDIR=build/musl/av/lib/pkgconfig`,
`--pkg-config-flags=--static`), and `FFMPEG_CONFIGURE`:

```
--enable-static --disable-shared --disable-programs --disable-doc
--disable-avdevice --disable-avfilter --disable-network --disable-autodetect
--disable-hwaccels --disable-debug --enable-pthreads --enable-x86asm --x86asmexe=nasm
--disable-everything --enable-libdav1d --enable-protocol=file
--enable-demuxer=matroska,mov,avi,mpegts,mpegps,mpegvideo,ogg,flv,wav,mp3,aac,flac,srt,ass,webvtt,asf
--enable-demuxer=h264,hevc,vvc,m4v,obu,ivf,mxf,nut,yuv4mpegpipe,dv,wtv,vc1,vc1t,h263
--enable-demuxer=caf,aiff,ape,tta,wv,dts,truehd,eac3,ac3,mlp,w64,amr,mpc,mpc8,xwma
--enable-demuxer=microdvd,subviewer,subviewer1,sami,mpl2,realtext,pjs,jacosub,vplayer,stl
--enable-decoder=h264,hevc,vp8,vp9,libdav1d,mpeg4,mpeg2video,mpeg1video,msmpeg4v3,theora,mjpeg
--enable-decoder=vvc,vc1,wmv1,wmv2,wmv3,h263,h263p,flv
--enable-decoder=prores,dnxhd,dvvideo,ffv1,huffyuv,ffvhuff,utvideo,rawvideo
--enable-decoder=aac,aac_latm,ac3,eac3,dca,mp3,mp2,opus,vorbis,flac,alac,truehd,wmav2,'pcm_*'
--enable-decoder=wmav1,wmapro,wmalossless,amrnb,amrwb
--enable-decoder=ape,wavpack,tta,tak,mp1,gsm,adpcm_ms,adpcm_ima_wav,speex,mlp
--enable-decoder=subrip,srt,ass,ssa,movtext,webvtt,dvdsub,pgssub
--enable-decoder=dvbsub,text,microdvd,subviewer,subviewer1,sami,xsub,mpl2,realtext,pjs
--enable-decoder=jacosub,vplayer,stl,ccaption
--enable-parser=h264,hevc,vp8,vp9,av1,mpeg4video,mpegvideo,mjpeg,vp3,aac,aac_latm,ac3,dca
--enable-parser=mpegaudio,opus,vorbis,flac,mlp,dvdsub
--enable-parser=vvc,vc1,h263,dnxhd,prores,dvbsub,gsm,amr,tak,ffv1
--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc,vp9_superframe_split
--enable-bsf=extract_extradata,av1_frame_split
```

Why: `--disable-everything` then only what films and series need;
`--disable-autodetect` so no library of the build machine slips in (it
would not exist on Kovalen); no GPL or nonfree part, and the build fails
if configure stops saying "License: LGPL version 2.1 or later"; no
programs, devices, filters, network or GPU decoding (no GPU driver);
`--disable-debug` (DWARF would quadruple the libraries); threads and the
x86 SIMD code because 1080p on the processor needs every core and AVX2.
In (FFmpeg's `config_components.h` after configure): 114 decoders
(configure adds `vp3` for Theora; many of them PCM variants), 55
demuxers, 29 parsers, 7 bitstream filters, the `file` protocol. The
first line of each kind is the original set (MKV/WebM, MP4/MOV, AVI,
MPEG-TS, MPEG-PS, MPEG video (which MPEG-PS needs to find MPEG-1/2
pictures, K342), Ogg, FLV, WAV, MP3, AAC, FLAC, SRT, ASS, WebVTT,
ASF/WMA); the rest came with the Video Player's maturing (K890): Windows
Media video (WMV1-3, VC-1), VVC, H.263 and Sorenson H.263 in FLV, the
studio formats (ProRes, DNxHD, DV, FFV1, HuffYUV, UtVideo), WMA 1/Pro/
Lossless, AMR, APE, WavPack, TTA, TAK, MP1, GSM, ADPCM, Speex, MLP, DVB
subtitles, closed captions and ten text subtitle formats.

**Left out on purpose (K1164, owner, 31 December 2026).** K890 had
also enabled RealMedia (the `rm` demuxer, RealVideo 1-4, Cook,
RealAudio 14.4/28.8, SIPR, ATRAC3/3+, and the `cook`, `rv34` and `sipr`
parsers), Indeo 3-5, Sorenson SVQ1/SVQ3, Cinepak, Motion JPEG-B,
QuickTime Animation (`qtrle`), H.261 (demuxer, decoder, parser), Intel
H.263 (`h263i`), MS-MPEG-4 v1/v2 and On2 VP6/VP7. These old decoders
have a long record of security holes, run unsandboxed inside the player,
and nothing tracks FFmpeg's advisories for the pinned version, so they
are gone (140 decoders, 57 demuxers and 33 parsers before). None of the
kept parts selects one of them in configure. A program does not fail
on such a file with FFmpeg's generic words: `user/include/av_removed.h`
(header-only, in the app SDK) gives the sentence for a removed codec id
(`av_removed_codec`: "Cinepak video is not supported: its decoders were
removed for security") and, after `avformat_open_input` failed with
`AVERROR_INVALIDDATA`, for a removed container recognised by its first
bytes (`av_removed_file`: RealMedia's `.RMF`/`.ra`, raw H.261's picture
and group start codes). avtest and the Video Player use it. Kept: the
`realtext` subtitle format (plain text, its own demuxer), H.263 and FLV's
Sorenson H.263, MS-MPEG-4 v3 and WMV1-3. AV1 is
dav1d (FFmpeg's own AV1 decoder only drives GPUs); `mp3` and `mp2` are
FFmpeg's fixed-point decoders. musl's `iconv` is used (configure probes
the C library's own even with `--disable-autodetect`), so subtitles can
be recoded
(`sub_charenc`). Both libraries install into `build/musl/av`.

**Linking them** (a player, later):

```
$(MUSL_CC) $(FFMPEG_CFLAGS) ... -o prog prog.c $(FFMPEG_LIBS)    # depend on $(FFMPEG_STAMP)
FFMPEG_CFLAGS = -Ibuild/musl/av/include
FFMPEG_LIBS   = build/musl/av/lib/{libavformat,libavcodec,libswscale,libswresample,libavutil,libdav1d}.a -lm -lpthread
```

What a player should know: decoders want `thread_count = 0` (automatic:
FFmpeg asks `sched_getaffinity` through musl, which the layer answers
with every processor; `av_cpu_count()` and `sysconf(_SC_NPROCESSORS_ONLN)`
give the same number) and `thread_type = FF_THREAD_FRAME |
FF_THREAD_SLICE`; frame threads delay output by a frame per thread.
dav1d through libavcodec takes the same setting. Convert pictures with
`sws_scale_frame` (FFmpeg 9's API; the decoder's frames are usually
yuv420p, 10-bit ones yuv420p10) and sound with `swr_convert`. avtest
(below) is a working example of each. Pitfalls: link order as above;
give the program a big main stack (`-Wl,-z,stack-size=8388608`, section
4.6; avtest does) if it decodes in its main thread; float sound decoders
(AAC, AC-3, E-AC-3, DTS, Opus, Vorbis, WMA) round differently with and
without SIMD, harmless for listening.

Nothing was missing from the translation layer: threads, futexes,
`sched_getaffinity`, `sysconf`, `clock_gettime`, `mmap`/`munmap`/
`mprotect`, `posix_memalign`, `prctl`, `iconv` and files all worked as
they were. (dav1d asks `dlsym` for `__pthread_get_minstack`; musl's
static `dlsym` says no, and dav1d then picks its own thread stack
size, as on any static build.)

**avtest** (`user/musl/tests/avtest.c`, on the test ISO as `/bin/avtest`; off the user's stick since K332):

* `avtest FILE` - every stream decoded, one line per frame with an MD5
  (like `ffmpeg -f framemd5`): pictures converted to yuv420p by
  libswscale (bit-exact mode), sound to interleaved s16 by libswresample
  (plus the sum of the samples' sizes), subtitles as times, text and
  pixels.
* `avtest --verify DIR`, `avtest --hostile DIR` - the checks below.
* `avtest --bench FILE [SECONDS]` - the video as fast as it can with all
  processors (default 10 s, going round the file; 0 = once through),
  then again converting each picture to BGRA as a player would: pictures
  per second and the real-time factor. **This is the number to measure
  on the Legion with real 1080p files.**
* `--cpuflags FLAGS` first restricts FFmpeg's SIMD (`0` = plain C).

**Tests.** `tests/make-video-clips.py` (run by `make` before the QEMU
tests; skipped without an `ffmpeg` on the build machine) makes 35 clips
with the build machine's ffmpeg (6.1 here, with libx264, libx265,
libvpx, libaom, SVT-AV1, libtheora, libvorbis, libopus, libmp3lame and
its own encoders): 320x240, 25 pictures/s, 2 s, stereo 48 kHz (5.1 for
E-AC-3, DTS, TrueHD), subtitle tracks in MP4 (mov_text), MKV (SRT and
ASS), WebM (WebVTT) and picture subtitles in MKV (PGS copied, and DVD
`dvdsub` encoded, from a PGS stream the script builds by hand: ffmpeg
can't turn text into bitmap subtitles; K340) - H.264 (8- and 10-bit) in MP4, MKV, FLV and
MPEG-TS (AAC-LATM), Sorenson H.263 with MP3 in FLV, HEVC (8- and 10-bit), VP8, VP9, AV1 (8- and 10-bit),
MPEG-4, MS-MPEG-4 v3 and MP3 in AVI, MPEG-2 in TS, MPEG-1 in PS, Theora
in Ogg, MJPEG in AVI and MOV, and sound alone: DTS, TrueHD, ALAC, WMA v2,
FLAC, PCM s16 and f32, MP3, MP2, ADTS AAC, Opus, Vorbis; and SRT and ASS
files. Plus `bench.mp4`,
1080p H.264, 2 s with grain (1.8 MB). The references come from
`build/host-av/avtest`: avtest built for the build machine against the
**same** FFmpeg 9.1 and dav1d 1.5.5 (built a second time, with its own
gcc and glibc, by `ffmpeg.mk`), never the system's ffmpeg. Each clip is
listed four times on the build machine - all its SIMD (AVX-512), the
Legion's (AVX2), QEMU's default processor's (`qemu64`: SSE3 at most),
plain C; `--cpuflags` limits FFmpeg's code through `av_force_cpu_flags`
and dav1d's through its own `dav1d_set_cpu_flags_mask`, which FFmpeg's
setting does not reach - and the script fails unless they agree:
pictures, subtitles and the integer
sound decoders to the bit (the decoders run with
`AV_CODEC_FLAG_BITEXACT`, which makes MPEG-4's IDCT exact); float sound
within rounding (the same frames and sizes, MD5s aside, the sums within
one per sample). Clips with float sound keep the plain C listing too
(`NAME.cref`). `tests/run-tests.sh` puts them on the host-made FAT32 disk
(`Kovalen/av`, the damaged copies in `Kovalen/avbad`, about 11.5 MB;
the files in removed formats in `Kovalen/avremoved`, K1164).
KTESTs in `src/proc/avtest_test.c`:

* `ffmpeg_and_dav1d_decode_every_clip_as_on_the_build_machine`:
  `avtest --verify` - every clip against its `.ref` with all of
  Kovalen's processor's SIMD, then the clips with float sound again in
  plain C against `.cref` (to the bit but for one WMA v2 frame: its
  tables are computed with `sin`/`cos` at start, and musl's libm and
  glibc's differ in a last bit, so that line is within rounding too).
  Each stream's lines are kept apart and written stream by stream, as
  frame threads hand pictures and sound out in an order that depends on
  the number of processors.
* `ffmpeg_ends_cleanly_on_damaged_clips`: `avtest --hostile` runs itself
  on 38 damaged copies (every clip up to 200 KB cut at 40%, and with
  0.5% of its bits flipped), each in its own process with a 120 s limit;
  each must end by itself with exit 0 (decoded what it could) or 1
  (refused) - no signal, no hang.
* `ffmpeg_refuses_removed_formats_by_name`: the files in
  `Kovalen/avremoved` (made by the same script: RealVideo 2 with
  RealAudio 14.4 in RealMedia, raw H.261, Cinepak and MS-MPEG-4 v2 in
  AVI, SVQ1 with PCM in MOV; K1164) are each named by `avtest FILE` with
  the sentence of `av_removed.h` - refused with exit 1, or for the MOV,
  its video stream's line naming the format while the sound decodes.
* `avtest_bench_decodes_1080p`: `avtest --bench bench.mp4 0`.

**Results** (QEMU 8.2 without KVM, `make test-one`): with 1 processor
and with `TEST_SMP=4`, all three pass - 32 clips as on the build machine
(15 with float sound within rounding; 17 again in plain C, 16 to the
bit), 38 damaged files each ended by itself (9 refused as unreadable),
and the benchmark on `bench.mp4` (1080p H.264, 50 pictures):

| QEMU, no KVM | decode | decode + BGRA |
|---|---|---|
| 1 processor (`qemu64`), one thread | 7.50 pictures/s, 0.30x real time | 7.99 pictures/s, 0.32x |
| 4 processors (`qemu64`), 5 frame threads | 29.23 pictures/s, 1.17x | 28.78 pictures/s, 1.15x |
| 4 processors (`-cpu max`, AVX2), 5 frame threads | 21.58 pictures/s, 0.86x | 17.81 pictures/s, 0.71x |

These say only that it runs: QEMU without KVM translates every
instruction (and emulates AVX2 slower than SSE2). The Legion's number
comes from `avtest --bench` on real files there.

**QEMU's `-cpu max` and dav1d's AVX2 (K330).** With `TEST_CPU=max` the
AV1 clip `av1-opus.mkv` gives one different picture, and twice avtest
ended with a page fault inside `dav1d_ipred_z2_8bpc_avx2` (a
`vpgatherdq` reading 2 GiB below the stack: only avtest ended, the
kernel and the other tests went on). dav1d's own `checkasm`, built for
Kovalen and run there single-threaded, fails exactly one function,
`intra_pred_z2_w4_8bpc_avx2`; all its SSSE3 versions pass, and on the
build machine the same code passes and the AVX2, AVX-512, SSE and C
listings agree. A plain `vpgatherdq` test (index register's upper half
full of garbage) passes in Kovalen under the same QEMU. So this is
QEMU 8.2's emulation of that AVX2 sequence, not Kovalen: the default
processor (`qemu64`, no AVX2) the tests use is unaffected. On the Legion
`avtest --verify` on the clips would settle it.

**Sizes.** The libraries (no DWARF), with K890's formats and without
K1164's: libavcodec.a 13.8 MB (14.9 MB before K1164), libdav1d.a 3.6
MB, libswscale.a 2.9 MB, libavutil.a 1.5 MB, libavformat.a 1.7 MB (1.8),
libswresample.a 0.2 MB: 23.8 MB in all (24.9 before K1164; 20.1 before
K890). avtest: 19.3 MB as linked, 16.2 MB stripped (16.9 before K1164;
its code 15.8 MB, 16.5 before). It is on the test ISO only
(K332: until then both ISOs carried it, `kovalen.iso` 42.1 MB with it, and
it was in memory at every boot; without it `kovalen.iso` is 32 MB). The clips on the test disk: 11.5 MB.

**Licences.** FFmpeg's parts are LGPL 2.1 or later, dav1d BSD-2-Clause;
both are in the ISO's notices (`make licenses`: FFmpeg's LICENSE.md and
COPYING.LGPLv2.1, dav1d's COPYING) with a source note
(`user/musl/ffmpeg-SOURCE.txt.in`) naming the exact tarballs, their
SHA-256s, that they were built unchanged with `user/musl/ffmpeg.mk`, and
how to relink avtest with a changed FFmpeg (the Video Player's package
carries its own note: Kovalen-apps' `video/SOURCE.txt.in`) - LGPL's condition for a
statically linked program (their own sources are in this repository).
What the build cannot do: hand the FFmpeg and dav1d sources to whoever
gets an ISO; giving an ISO away means putting the two tarballs beside it
(or a written offer) (K331).

## 9. Questions for review

Phase 1's and Phase 2's questions were answered (below). Phase 3's:

1. **`/dev` in the kernel** (section 4.4): a fixed device folder with
   `null`, `zero` and a `/dev/shm` ramfs where files may be removed while
   open. The alternative was the layer emulating `/dev/null` - which
   cannot give a spawned child a handle. Is a kernel device folder (a
   new file type, `FILE_TYPE_DEVICE`) the shape you want for later
   devices (`/dev/random`, `/dev/tty`)?
2. **The small-mapping arena** (section 5.6): small anonymous mappings
   share 2 MiB chunks in the layer, losing the guard pages between them
   (K247). The alternative is in the kernel: merge neighbouring anonymous
   mappings as Linux does (and drop the guard page between them), or raise
   the 1024-region limit (the region list is a linked list: lookups would
   get slower).
3. **No time page**: the benchmarks (section 8.2) do not show
   `clock_gettime` mattering. Agree to leave it until a profile on real
   hardware asks for it?
4. **Event objects in the layer** (section 5.6): signalfd and epoll's
   approximations (level-triggered ET, dropped closed fds, K245; the
   slices are gone: signals and nested epolls wake the wait). A kernel
   event object would give true edge triggering; worth it before Rust's
   async runtimes arrive?
5. **Lua as the real program**: unchanged source, checked by a script the
   KTEST writes. Should Lua's own test suite (lua-5.4.7-tests) follow, or
   is the next real program the Rust standard library (ROADMAP step 3)?

### Phase 2's questions (answered)

1. Signals through the layer trampoline (Linux `siginfo_t`/`ucontext_t`
   built in user space, Kovalen's frame unchanged): approved.
2. POSIX timers on one helper thread per program: approved for now; to
   revisit if video playback needs many precise timers (K249).
3. `execve` as spawn + wait + exit: approved as a documented compromise
   (K240).
4. Next gaps: `/dev/null` and `/dev/zero` (K244) and `shm_open` (K243's
   `/dev/shm` part) in Phase 3 - done (section 4.4); `fork` (K240) and
   System V IPC (K243) are won't-dos; the shell stays a later plan item
   (K242).

### Phase 1's questions (answered)

1. **The mark as a `PT_NOTE`** (section 4.1), required of *every* Kovalen
   program. Alternative: `EI_OSABI` in the ELF header (one byte, no
   segment, but `ld` sets it only with a custom emulation or a post-link
   patch).
2. **The fd table in user space** with user-space reference counts on
   handles. Consequence: `dup`'d fds share the *handle*, so the offset is
   shared as on Unix. `O_NONBLOCK` is per open file too, as on Unix:
   `F_SETFL` or `FIONBIO` on one fd changes every fd naming the same
   handle (K231, done).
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
and the rest with K235 (raw and no-echo modes, done: section 4.5); a
program may ask for a main stack bigger than 256 KiB (K232, done: section
4.6); `O_NONBLOCK` is shared by dup'd fds (K231, done).

K234-K244 (Phase 2): robust mutexes (K234, done: musl's own walk at
thread exit; priority inheritance is K808); the
console's raw and no-echo modes (K235, done: section 4.5; what they
leave approximate, K275); no inode numbers or settable
file times (K236); `fcntl` locks only approximate POSIX (K237; `pread`
and `pwrite` are positional now); signals: `sigqueue`'s value, `sigtimedwait`, `kill(0)` and
`kill(-1)` (K238, done: section 5.5); `poll` on the console in slices and
the console seen in slices by `poll` when mixed with handles (K239); no fork, process groups or sessions,
`execve` changes the pid, no affinity (K240); timers follow the monotonic
clock, so a step of the wall clock is not followed, and CPU-time timers are
EINVAL (K241; overruns are counted now); `/bin/sh` is kosh with its own
small syntax, no POSIX sh grammar (K242, section 5.6b); no
System V IPC, a decided won't-do (K243; its `/dev/shm` part done in
Phase 3); `/dev/null`, `/dev/zero` (K244, done in Phase 3).

K245-K249 (Phase 3): epoll reports EPOLLET as level-triggered and drops
entries whose fd was closed, and an entry added during a wait is seen at
its next wake-up (K245; signalfd and nested epolls wake at once now); `memfd_create` has no seals (K246); the small-mapping arena
gives up guard pages between small mappings, and a page touched after
its `munmap` reads zeroes (K247); the benchmarks are from emulation only,
and musl's misaligned large `memcpy` is 4× slower there (K248); POSIX
timers share one helper thread per program, 32 of them, to revisit if
video playback needs many precise timers (K249).

K330-K333 (FFmpeg and dav1d, section 8.5): dav1d's AVX2 `ipred_z2` fails
under QEMU 8.2's `-cpu max`, to be confirmed fine on the Legion (K330);
an ISO given away needs the FFmpeg and dav1d tarballs beside it (K331);
avtest is on the test ISO only (K332, done); `dvdsub` and `pgssub`
have test clips now (built from a hand-made PGS stream, K340), float
sound is checked within rounding (K333).

K340-K346 (the Video Player, section 3.1): bitmap subtitles (PGS,
DVD) are shown, scaled with the picture (K340, done); "Open..." uses the system file chooser now and opens the
chosen path (K341, done); MPEG-1 video in `.mpg` is taken for sound for want of FFmpeg's
`mpegvideo` demuxer (K342); the pointer is not hidden in full screen
(K343); its speed is known
only under QEMU (K345); seeking in `.ts`/`.mpg` lands late when key
frames are over 16 s apart (K346; a `.ts` is a film only when its bytes
say so, and a film's place is kept by its size and ends, not its path).
