# Redox OS: what Kovalen could take from it (survey, 23 December 2026)

This is step 2 of the Rust plan (PLAN.md, "Rust apps"). It looks at
Redox OS (https://gitlab.redox-os.org/redox-os, the real home;
github.com/redox-os is a mirror) and lists what Kovalen could reuse:
apps, Rust libraries, the C library's lessons, the port recipes, and
kernel ideas. Nothing here changes Kovalen's code. Every item that would
be used still goes through PLAN.md section 7 (licence, fetched by SHA-256,
sandboxed, tested, maintained).

How it was checked: the Redox repositories were cloned on 23 December 2026
and their `LICENSE` files and `Cargo.toml` files read (the main repo
`redox-os/redox` at c5629c1, which now holds the cookbook's recipes under
`recipes/`; relibc 05799d8; orbclient 861606e; base 63f882c). Upstream
licences (NetSurf, SDL, Mesa, ...) were read from their own repositories.
"Guess" marks what was not checked. No code was built or run.

Effort: **S** = days, **M** = one to three weeks, **L** = more than a
month. All efforts are guesses by reading, not measured.

Kovalen runs Rust as the stock `x86_64-unknown-linux-musl` target linked
against Kovalen's musl (Rust step 1). One fact shapes the whole survey:
**on that target `cfg(target_os = "linux")` is true**, so every crate
takes its Linux code paths (X11/Wayland in winit, `/proc`, inotify,
netlink, and rustix's raw system calls, below). A Redox-only path
(`cfg(target_os = "redox")`, `redox_syscall`, `libredox`, `orbclient`'s
Orbital backend) is never compiled. So: plain Rust over std and libc
should build; anything for a window, or tied to Redox's schemes, needs a
Kovalen backend, chosen by a cargo feature or a `[patch]`.

## Summary: the top recommendations, ranked

| # | What | Licence | Effort | Feeds | Why |
|---|---|---|---|---|---|
| 1 | **SDL2 with a Kovalen backend** (video, input, sound), modelled on Redox's Orbital driver (about 1,050 lines of C) | zlib ([LICENSE.txt](https://github.com/libsdl-org/SDL/blob/SDL2/LICENSE.txt)) | M | SDL, games, emulators, `ffplay`; later OpenGL | Most C games and emulators in Redox's cookbook stand on SDL. One backend carries them all. `sdl12-compat` (zlib) then runs SDL 1.2 programs (DOSBox) on it. |
| 2 | **A Kovalen backend for winit + softbuffer**, modelled on `winit-orbital` (1,602 lines) and softbuffer's Orbital backend (279 lines) | winit Apache-2.0, softbuffer MIT OR Apache-2.0 ([winit](https://github.com/rust-windowing/winit/blob/master/Cargo.toml), [softbuffer](https://github.com/rust-windowing/softbuffer/blob/master/Cargo.toml)) | M | Rust apps (egui, iced, WordCraft) | One backend carries every winit-based Rust GUI. It may replace the planned "egui backend" (Rust step 4) with something wider: owner decision 4. |
| 3 | **NetSurf as the browser**, with a small Kovalen "surface" for its MIT framebuffer library `libnsfb` | NetSurf: **GPL-2.0 only** (+ OpenSSL exception); its libraries MIT ([COPYING](https://github.com/netsurf-browser/netsurf/blob/master/COPYING)) | M | The browser | Redox ships it with a 140-line patch. No JIT (Duktape is an interpreter), so it fits W^X (K92). **Needs the owner's yes: GPL** (decision 1). |
| 4 | **os-test** as a checklist for Kovalen's musl: POSIX tests with published results for musl and Redox | ISC ([sortix.org/os-test](https://sortix.org/os-test/)) | S | musl, Rust step 1 | Tells us which POSIX behaviours real programs hit and where we differ. Redox runs it (`recipes/tests/os-test`). |
| 5 | **Read `ihdgd`**, Redox's Intel display driver: it lists Comet Lake (the Legion's GPU) as Kaby Lake-compatible | MIT ([base/LICENSE](https://gitlab.redox-os.org/redox-os/base/-/blob/main/LICENSE)) | S (reading) | Display (mode setting, outside screens) | Ideas only. A small, modern, readable mode-setting driver for our exact GPU family. |
| 6 | **Mesa's software OpenGL** (softpipe first; llvmpipe needs a JIT) | MIT (Mesa's [license page](https://docs.mesa3d.org/license.html)) | L | OpenGL, SDL's GL, 3D games | Redox does it through OSMesa on a Mesa 24.0 fork. OSMesa was **removed in Mesa 25.1** ([release notes](https://docs.mesa3d.org/relnotes/25.1.0.html)), and llvmpipe's JIT clashes with K92. Later, after 1 and 2. |
| 7 | Small Rust crates: `termion`, `ransid`, `posix-regex`, `calc`, `cosmic-text` | MIT / MIT OR Apache-2.0 | S each | Rust apps, Terminal | Plain Rust, few or no dependencies, maintained. |

**Not recommended:** Redox's own GUI apps (few, small, many tied to
Orbital or the retired OrbTk); the `ion` shell (needs `fork`); the
COSMIC apps Redox now uses (GPL-3.0); most cookbook games (GPL or not
original; decision 3).

## 1. Redox's apps and games

Redox's desktop has changed: OrbTk is retired ("OrbTk is sunsetting",
[README](https://github.com/redox-os/orbtk/blob/develop/README.md)), the
old OrbUtils file manager and editor are gone, and the desktop apps are
now System76's COSMIC apps (`recipes/cosmic/`). What is left of Redox's
own GUI is small.

**Is orbclient a good lever?** `orbclient` is small: 5,276 lines of Rust,
of which the Orbital backend is 720 and an SDL2 backend 905
([Cargo.toml](https://gitlab.redox-os.org/redox-os/orbclient/-/blob/master/Cargo.toml),
MIT). On a non-Redox target it already uses **SDL2**. So once
recommendation 1 exists, orbclient apps build through their SDL2 path with
no new code. A Kovalen backend in orbclient itself (about 700-900 lines)
would carry few apps worth having. Verdict: **don't write one; let SDL2
carry them**.

| Name | What | Licence | Maintained (last commit) | Depends on | Fit for Kovalen | Effort | Verdict |
|---|---|---|---|---|---|---|---|
| orbterm | Terminal emulator | MIT ([repo](https://gitlab.redox-os.org/redox-os/orbterm)) | yes (2026-10) | orbclient, orbfont, ransid; opens `/dev/ptmx` (`src/getpty.rs`) | Kovalen has its own Terminal on kernel terminals (`src/proc/terminal.h`), no `/dev/ptmx` | M | **No**. Its VT parser `ransid` is the useful part (section 2) |
| orbutils | Login screen, background, image viewer, launcher (2,946 lines) | MIT code; README: "as a whole ... GPLv3" because of dependencies ([README](https://gitlab.redox-os.org/redox-os/orbutils/-/blob/master/README.md)) | yes (2026-11) | orbclient, orbfont, winit, softbuffer, `redox_users`, `libredox` | All are Kovalen's own parts already | - | **No** |
| orbcalculator | Calculator | MIT | no (2021) | OrbTk (retired), `calc` | Kovalen has Calculator | - | **No** |
| sodium | Vim-like editor | MIT ([repo](https://gitlab.redox-os.org/redox-os/sodium)) | yes (2026-10) | orbclient 0.3 only | Would build via orbclient's SDL2 path | S after SDL2 | Maybe (low value) |
| periodictable | Periodic table viewer | MIT | yes (2026-10) | orbclient 0.3, OrbTk 0.2 (retired) | OrbTk blocks it | - | **No** |
| calc | Command-line calculator and its engine (`calculate`) | MIT ([repo](https://gitlab.redox-os.org/redox-os/calc)) | slow (2024) | clap, num, decimal, liner | Plain Rust | S | Maybe (as a library, section 2) |
| games | Terminal minigames: snake, minesweeper, tetris ("reblox"), flappy, reversi, sudoku, ... | MIT ([repo](https://gitlab.redox-os.org/redox-os/games)) | yes (2026-11) | termion, rand, liner | Builds as plain Rust (guess). But most recreate existing games | S | **No**: Kovalen's games must be original (CLAUDE.md) and Kovalen-apps already has snake and tetris |
| 2048-rs | 2048 in a terminal | MIT | no (2023) | termion 1.2, rustc-serialize | Kovalen-apps has 2048 | - | **No** |
| rs-nes, rust64, rustual-boy | NES, C64, Virtual Boy emulators (Rust) | MIT; MIT; MIT OR Apache-2.0 | no (2022-2025) | orbclient 0.3; minifb; - | Old deps; ROMs are someone else's problem | M | **No** (owner decision 3 if wanted) |
| hematite | Minecraft-like voxel viewer | MIT | no (2023) | piston, gfx, glutin (OpenGL) | Needs OpenGL; not original | - | **No** |
| smith | Terminal text editor | MIT | slow (2024) | termion, ropey | Plain Rust | S | Maybe |
| COSMIC apps (files, edit, term, settings, store) | Redox's desktop apps now | **GPL-3.0-only** ([cosmic-files](https://github.com/pop-os/cosmic-files/blob/master/Cargo.toml), [cosmic-edit](https://github.com/pop-os/cosmic-edit/blob/master/Cargo.toml), [cosmic-term](https://github.com/pop-os/cosmic-term/blob/master/Cargo.toml)); their toolkit libcosmic **MPL-2.0** ([LICENSE](https://github.com/pop-os/libcosmic/blob/master/LICENSE)) | yes | libcosmic, iced, winit, wgpu or tiny-skia | GPL; and Kovalen's own apps are the reference look | L | **No** |

## 2. Rust libraries Redox wrote or maintains

| Name | What | Licence | Maintained | Depends on | Fit for Kovalen | Effort | Verdict |
|---|---|---|---|---|---|---|---|
| winit-orbital (in winit) | winit's Redox backend, 1,602 lines | Apache-2.0 ([winit](https://github.com/rust-windowing/winit/blob/master/Cargo.toml)) | yes, upstream | winit-core, Orbital | **The model for a Kovalen winit backend** (recommendation 2). Apache-2.0 is fine for us | M | **Take (as the model)** |
| softbuffer Orbital backend | CPU pixels into a window, 279 lines | MIT OR Apache-2.0 ([Cargo.toml](https://github.com/rust-windowing/softbuffer/blob/master/Cargo.toml)) | yes, upstream | orbclient-style window | Same, for softbuffer; egui and iced draw on the CPU through it | S | **Take (as the model)** |
| orbclient | Window, events, drawing for Orbital (above) | MIT | yes (2026-11) | libredox on Redox; SDL2 elsewhere | Carried by SDL2 for free | - | No new backend |
| orbfont | Font rendering for orbclient | MIT ([Cargo.toml](https://gitlab.redox-os.org/redox-os/orbfont/-/blob/master/Cargo.toml)) | slow (2026-06) | rusttype 0.9 | Kovalen has its own font files | - | **No** |
| orbimage | Image loading for orbclient | MIT | no (2019) | image 0.21 | Old | - | **No** |
| termion | Terminal control (colours, raw mode, keys) | MIT ([Cargo.toml](https://gitlab.redox-os.org/redox-os/termion/-/blob/master/Cargo.toml)) | yes (2025-11) | libc, numtoa | Linux path uses termios + `TIOCGWINSZ`, which Kovalen's musl has (docs/MUSL.md 5.5) | S | **Take** (it comes with many CLI crates anyway) |
| ransid | VT100/ANSI parser for terminals, 949 lines | MIT ([repo](https://gitlab.redox-os.org/redox-os/ransid)) | slow (2025-07) | vte, log | Could check or inform our Terminal's escape handling (C); only directly usable from Rust | S | Maybe |
| posix-regex | POSIX regular expressions, no dependencies, 2,588 lines | MIT ([Cargo.toml](https://gitlab.redox-os.org/redox-os/posix-regex/-/blob/master/Cargo.toml)) | yes (2026-12) | none | musl has `regcomp` already | - | No (musl covers it) |
| calc (`calculate`) | Expression evaluator | MIT | slow (2024) | num, decimal | For a Rust app that needs one | S | Maybe |
| cosmic-text (System76, used by Redox) | Text shaping, layout, editing in pure Rust | MIT OR Apache-2.0 ([Cargo.toml](https://github.com/pop-os/cosmic-text/blob/main/Cargo.toml)) | yes | rustybuzz, swash, fontdb | For Rust apps needing real shaping (WordCraft brings its own; guess) | S | Maybe |
| ion | Shell | MIT ([LICENSE](https://gitlab.redox-os.org/redox-os/ion/-/blob/master/LICENSE)) | yes (2026-09) | calc, liner, regex, nix | **Calls `fork()`** (`src/lib/shell/pipe_exec/fork.rs`); Kovalen has no fork (K240) and has kosh | - | **No** |
| coreutils, extrautils, userutils, findutils | Unix commands in Rust | MIT | yes / mixed | `libredox`, `redox_users`, `redox-scheme` in places | Kovalen's commands are its own programs in /bin (G8d). Redox-only crates block several | - | **No** |
| uutils (mirror) | The big Rust coreutils | MIT (upstream, guess not re-checked) | upstream yes | many | Possible later as a separate app; not needed | M | Maybe later |
| redoxfs | Copy-on-write FS, checksums, AES-XTS encryption with Argon2 keys | MIT ([README](https://gitlab.redox-os.org/redox-os/redoxfs/-/blob/master/README.md)) | yes (2026-12) | aes, argon2, xts-mode, lz4, `redox_syscall` | Kovalen chose ext4 (PLAN.md "File systems"). Read for ideas (section 5) | - | Ideas only |
| redox-fatfs | FAT driver | MIT | no (2023) | `redox_syscall` 0.2 | Kovalen has FAT | - | **No** |
| pkgar / pkgutils | Package archive: per-file BLAKE3 hashes, Ed25519-signed header | MIT ([pkgar](https://gitlab.redox-os.org/redox-os/pkgar)) | yes (merged into pkgutils, 2026-12) | blake3, dryoc, lzma | Kovalen has `.kapp`; the format is an idea for signed kapps (section 5) | - | Ideas only |
| smoltcp (mirror) | TCP/IP stack | 0BSD ([repo](https://gitlab.redox-os.org/redox-os/smoltcp)) | Redox mirror stale (2022); upstream active (guess) | - | Kovalen has its own network stack | - | **No** |
| ring (Redox fork) | Crypto used by rustls | ISC-style + others (not re-checked) | fork of upstream | - | Needed only if a Rust app uses rustls; note pkgar patches `ring` for Redox ([Cargo.toml](https://gitlab.redox-os.org/redox-os/pkgar/-/blob/master/Cargo.toml)) | - | Watch |
| OrbTk | Old Redox GUI toolkit | MIT | **retired** ([README](https://github.com/redox-os/orbtk/blob/develop/README.md)) | - | - | - | **No** |

GUI toolkits that Redox runs (none are Redox's own): iced (MIT,
[Cargo.toml](https://github.com/iced-rs/iced/blob/master/Cargo.toml)),
egui (MIT OR Apache-2.0, [Cargo.toml](https://github.com/emilk/egui/blob/main/Cargo.toml)),
Slint (**GPL-3.0 or a royalty-free licence**, [LICENSE.md](https://github.com/slint-ui/slint/blob/master/LICENSE.md):
an owner decision if ever wanted). With a winit + softbuffer backend
(recommendation 2), iced and egui come almost for free (guess: both have
CPU renderers, tiny-skia for iced and egui's own for egui).

**A warning for Rust step 1, found on the way.** rustix (used by
tempfile, many I/O crates) **makes raw Linux system calls by default** on
x86-64 Linux, which would go round Kovalen's musl and be refused. Build
with `RUSTFLAGS=--cfg=rustix_use_libc` or its `use-libc` feature
([rustix README](https://github.com/bytecodealliance/rustix/blob/main/README.md)).
Other crates with inline `syscall` instructions would need the same
check; a `tools/musl_check_syscalls.sh`-style scan of each Rust binary
would catch them (guess: not yet done).

## 3. relibc: a checklist, not a replacement

relibc is Redox's C library in Rust (MIT,
[LICENSE](https://gitlab.redox-os.org/redox-os/relibc/-/blob/master/LICENSE)).
Kovalen keeps musl. What is useful is relibc's **platform layer**: the
list of operations an OS must provide for a POSIX C library to work
(`src/platform/pal/*.rs`). This is what real ports needed. Each is marked
against Kovalen's musl (docs/MUSL.md section 6).

| Area | relibc's platform calls | Kovalen's musl today |
|---|---|---|
| Files | open(at), read/write, pread/pwrite, readv/writev, lseek, close, dup/dup2, fstat/lstat/stat/fstatat, fstatvfs, fcntl, flock, fsync/fdatasync, ftruncate, posix_fallocate, getdents | Done. fallocate is EOPNOTSUPP (falls back); `st_ino` is a path hash (K236) |
| Paths | access/faccessat, chdir/fchdir, getcwd, mkdir(at), rmdir, rename(at), renameat2, unlink(at), link(at), symlink(at), readlink(at), chmod/fchmod(at), chown/fchown(at)/lchown, umask, utimens/futimens/utimensat | Done (K236 file times done) |
| FIFOs, device nodes | mkfifo(at), mknod(at) | mknod never (EPERM). mkfifo: not checked |
| Memory | mmap, munmap, mprotect, mremap, msync, madvise, mlock/munlock(all), brk | Done; mremap ENOSYS (realloc copies). **Executable anonymous memory refused (K92)** |
| Time | clock_gettime/getres/settime, gettimeofday, nanosleep, timer_create/settime/gettime/delete, timerfd | Done (timers on one helper thread, K249) |
| Threads | clone (`rlct_clone`), thread kill, exit_thread, futex wait/wake, gettid, sched_yield | Done; PI mutexes ENOSYS (K234) |
| Processes | **fork**, execve, fexecve, spawn, waitpid, exit, getpid/getppid, getpgid/setpgid, getsid/setsid | posix_spawn done. **No fork** (K240, won't-do); execve is spawn+wait (pid changes) |
| Identity | getuid/geteuid/getgid/getegid, getres[ug]id, setres[ug]id, getgroups/setgroups | Done (guess for setgroups: not checked) |
| Limits, info | getrlimit/setrlimit, getrusage, getpriority/setpriority, uname, getpagesize, getrandom | Done |
| Signals | sigaction, sigprocmask, sigpending, sigsuspend, sigtimedwait, sigaltstack, kill, killpg, raise, sigqueue, setitimer/getitimer | Done (K238) |
| Waiting | poll, ppoll, epoll (create1, ctl, pwait) | Done (epoll is level-triggered only, K245) |
| Sockets | socket, socketpair, bind, listen, accept, connect, send/recv(msg/to/from), get/setsockopt, getpeername/getsockname, shutdown | IPv4 TCP/UDP done. **No AF_UNIX, no IPv6, no ancillary data** |
| Pipes | pipe2 | Done |
| Terminals | pty (relibc header `pty`, Redox's `ptyd`) | Kernel terminals, but **no `/dev/ptmx`** (guess: `openpty` fails) |
| Debugging | ptrace | Never (decided) |
| Async I/O | io_uring setup/enter/register | Not there (not needed by the ports below) |
| Dynamic loading | relibc ships its own `ld.so` and `dlopen` (`src/ld_so`) | **No dynamic linking**: the kernel refuses programs that need a loader (PLAN.md TK8d; option B later) |

relibc's licence is MIT, so reading its code for behaviour is fine, but
Kovalen's rule is to follow musl's and POSIX's behaviour, not relibc's.

## 4. The cookbook's port recipes

Recipes live in `recipes/` of the main repo (169 working, about 3,200
"wip"). Each is a `recipe.toml`: a pinned tarball or a Redox fork, patches,
build flags. What each needed:

| Port | Licence | What Redox needed | What it would cost Kovalen |
|---|---|---|---|
| **SDL2** 2.0.33 ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/libs/sdl2/recipe.toml)) | zlib ([LICENSE.txt](https://github.com/libsdl-org/SDL/blob/SDL2/LICENSE.txt)) | A fork with an Orbital video driver (`src/video/orbital`, 1,044 lines: window, framebuffer, events, OpenGL through OSMesa), a Redox audio driver, a joystick driver; pthreads | **M.** A Kovalen video driver on `wm.h` (window, frame, keys, mouse, full screen, clipboard), audio on `audio_stream_*`, timers and threads from musl. SDL2's own pthread code should just work (guess). GL later (Mesa row) |
| **SDL 1.2** ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/libs/sdl1/recipe.toml)) | **LGPL-2.1** ([COPYING](https://github.com/libsdl-org/SDL-1.2/blob/main/COPYING)) | A fork with an Orbital driver | Don't. Use **sdl12-compat** (zlib, [LICENSE.txt](https://github.com/libsdl-org/sdl12-compat/blob/main/LICENSE.txt)) on top of SDL2; Redox has it in wip too |
| **FFmpeg** 6.1.5 ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/libs/ffmpeg6/recipe.toml)) | LGPL-2.1+ (in Kovalen's configuration; docs/MUSL.md 8.5) | A 12-line patch (`--target-os=redox` accepted), shared libraries, `--disable-network`, SDL2 for `ffplay` | **Already done** in Kovalen (docs/MUSL.md 8.5, statically, with dav1d). Nothing to take. `ffplay` comes with SDL2 if wanted |
| **NetSurf** 3.11 ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/web/netsurf/recipe.toml), [patch](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/web/netsurf/01_redox.patch)) | Browser **GPL-2.0 only** with an OpenSSL exception; libcss, libdom, hubbub, libnsfb, libparserutils, libwapcaplet, libnsgif, libnsbmp, libsvgtiny, libnsutils, libnslog, libnspsl all **MIT** ([netsurf COPYING](https://github.com/netsurf-browser/netsurf/blob/master/COPYING), [libcss COPYING](https://github.com/netsurf-browser/libcss/blob/master/COPYING), [libnsfb COPYING](https://github.com/netsurf-browser/libnsfb/blob/master/COPYING)); Duktape MIT ([LICENSE.txt](https://github.com/svaarala/duktape/blob/master/LICENSE.txt)) | The framebuffer front end on libnsfb's **SDL 1.2 surface**; curl, OpenSSL 3, nghttp2, expat, libjpeg, libpng, zlib, FreeType, libiconv; `HAVE_MMAP`, `HAVE_DIRFD`, `unlinkat`, `fstatat`, `strptime` turned off; `NO_IPV6` when `AF_INET6` is missing; `<machine/endian.h>`; Duktape on (JavaScript, interpreted) | **M.** Write a Kovalen surface for libnsfb (MIT; its SDL surface is 753 lines, the RAM one 137) instead of using SDL 1.2. Kovalen's musl has mmap, dirfd, unlinkat and fstatat, so most of the patch is not needed (guess). Runtime FreeType is new to Kovalen (fonts are pre-drawn today). TLS: NetSurf's OpenSSL use is optional (`WITH_OPENSSL` in `content/fetchers/curl.c`); curl can do TLS with Mbed TLS, which Kovalen already has (guess: the certificate viewer is lost). No IPv6 needed. No threads needed (guess). **No JIT, so no K92 change.** HTML 4 / CSS 2.1 with parts of CSS 3: many modern sites will look wrong. NetSurf is active (commit on 2026-12-21 in its git) |
| Other browsers in Redox's wip | Servo **MPL-2.0** ([LICENSE](https://github.com/servo/servo/blob/main/LICENSE)); Firefox MPL-2.0; Dillo GPL-3 (guess, not re-checked); Lynx GPL-2 (guess) | Servo: a Redox fork (`redox-0.7.0`), Mesa (llvmpipe) for drawing, SpiderMonkey built from source, fontconfig, FreeType; Redox reports it renders basic pages, "not fully functional" ([Phoronix, Nov 2026](https://phoronix.com/news/Redox-OS-November-2026), [WebProNews, Oct 2025](https://www.webpronews.com/redox-oss-rust-powered-leap-servo-runs-in-october-2025)). Firefox: "compiled, need testing", needs GTK3, Mesa, clang ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/wip/web/firefox/recipe.toml)) | Servo: **L+**: OpenGL, a JavaScript JIT (K92) or SpiderMonkey without JIT (guess: possible but slow), many threads, MPL. Firefox: no (GTK, X11/Wayland, dynamic linking) |
| **DOSBox** 0.74-3 ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/emulators/dosbox/recipe.toml)) | **GPL-2.0+** (DOSBox's COPYING; not re-checked here) | A 24-line patch (a `powf` clash; key symbols instead of scancodes), SDL 1.2, OpenGL off | **S after SDL2 + sdl12-compat.** Its dynamic CPU core is a JIT: use the normal core (K92). GPL, so only as a separate app (decision 1). 0.74-3 is from 2019; dosbox-staging is in Redox's wip |
| **Mesa** (fork `redox-24.0`, [recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/libs/mesa/recipe.toml)) | MIT ([license](https://docs.mesa3d.org/license.html)) | Gallium `swrast` (softpipe and llvmpipe), **LLVM 21**, OSMesa, a Redox platform; static build has no EGL/Vulkan ("strictly requires shared library support"); `-lstdc++`; a hand-written list of LLVM libraries | **L.** Needs C++ (libstdc++ or libc++ on musl), LLVM for llvmpipe (Apache-2.0 with LLVM exception; large), and **executable memory for the JIT (K92)**. softpipe needs no LLVM and no JIT, but is slow. OSMesa is gone from Mesa 25.1 on ([notes](https://docs.mesa3d.org/relnotes/25.1.0.html)), so a current Mesa needs another way to draw into memory (guess: EGL surfaceless + read back, which needs EGL, which Redox only has with dynamic linking) |
| OSMesa demo ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/demos/osdemo/recipe.toml)) | - | One C file: OSMesa draws into memory, liborbital shows it | Shows the simplest route: GL into a buffer, our window shows the buffer |
| liborbital ([recipe](https://gitlab.redox-os.org/redox-os/redox/-/blob/master/recipes/libs/liborbital/recipe.toml)) | MIT | C bindings to orbclient, used by Mesa, SDL, DOSBox, ClassiCube | Kovalen's `wm.h` already is the C interface (docs/MUSL.md 3.1) |
| Games on SDL2 (ClassiCube, OpenTTD, Quakespasm, PrBoom + Freedoom, OpenTyrian, Neverball, Sopwith, OpenJazz, DevilutionX, ...) ([recipes/games](https://gitlab.redox-os.org/redox-os/redox/-/tree/master/recipes/games)) | Mixed: ClassiCube BSD-3 ([license.txt](https://github.com/ClassiCube/ClassiCube/blob/master/license.txt)); DevilutionX "Sustainable Use License" ([LICENSE.md](https://github.com/diasurgical/devilutionX/blob/master/LICENSE.md), not open source); sm64ex and SpaceCadetPinball are decompiled commercial games; most others GPL (guess, not each re-checked) | SDL2, often Mesa (OpenGL) | After SDL2: S-M each. But: recreations and trademarks clash with Kovalen's "original games" rule, and most are GPL. **Owner decision 3.** Never the decompiled ones |
| Emulators (ScummVM GPL-3 [COPYING](https://github.com/scummvm/scummvm/blob/master/COPYING), mGBA MPL-2.0 [LICENSE](https://github.com/mgba-emu/mgba/blob/master/LICENSE), RetroArch, Mednafen, Flycast) | GPL / MPL | SDL2 | After SDL2. GPL or MPL: decisions 1 and 2 |
| Languages (Lua 5.4, LuaJIT, Python 3.12, PHP, RustPython) | various | - | Lua is done in Kovalen; LuaJIT needs a JIT (K92) |

The cookbook's way of pinning (a tarball and a hash, plus patches; Redox
uses BLAKE3) is the same as Kovalen's fetch scripts (SHA-256). Nothing to
change.

## 5. Kernel and drivers: ideas only

Redox is a microkernel: drivers and services are user programs, and
everything is reached through "schemes" (URL-like paths served by a
program). Kovalen's design is different, so nothing here is code to copy.
All of it is MIT (each repo's `LICENSE`), so reading is free; Kovalen
writes its own and credits what it learned (CLAUDE.md).

| Idea | Where | Why read it |
|---|---|---|
| Intel display mode setting, Kaby Lake / Comet Lake / Tiger Lake | `base/drivers/graphics/ihdgd` (4,839 lines; device ids in `src/device/mod.rs`, Comet Lake 0x9BC4 etc. marked "seems to be compatible with Kaby Lake") | Kovalen draws on the firmware's framebuffer today. This is a small, readable model for changing modes and driving outside screens on the Legion's GPU. Note: Redox's own book still says "Tiger Lake and later" ([graphics-windowing.md](https://gitlab.redox-os.org/redox-os/book/-/blob/master/src/graphics-windowing.md)); the code says more |
| Local sockets as a service | `base/udsd` (AF_UNIX stream and datagram) | Kovalen has no AF_UNIX. Many ports (Wayland-style IPC, Ladybird-style multi-process browsers, D-Bus) want it. Design input for a native feature (a kernel item per section 7 rule 5) |
| Pseudo-terminals as a service | `base/ptyd` | If ported terminal programs need `/dev/ptmx` (orbterm, terminal multiplexers), a model for adding it to Kovalen's terminals |
| A dynamic loader in a memory-safe language | `relibc/src/ld_so` | For TK8d option B (a user-space loader, its own security review). Read how relocation and TLS are done |
| fork in user space | `relibc/redox-rt/src/proc.rs` | Only to know the cost: Kovalen decided no fork (K240). Confirms that ports that need it (ion, many shells) are better patched to `posix_spawn` |
| Sandboxing by namespace | `contain` | Ideas for PLAN.md section 7 rule 3 (helpers that parse outside data), e.g. a browser's helper seeing only one folder |
| Copy-on-write FS with checksums and AES-XTS + Argon2 | `redoxfs` | Ideas for S8 (encryption) and for checksummed metadata; Kovalen keeps ext4 |
| Signed packages with per-file hashes | `pkgar` (BLAKE3 per file, Ed25519 signed header) | Ideas for signing `.kapp` files and checking each file on install |
| A kernel test suite run on the OS | `acid` (MIT, 6,898 lines) | Compare with Kovalen's KTESTs for missing cases (signals, threads, memory) |
| User-space audio mixing | `base/audiod` | Kovalen mixes in the kernel (K8); only a comparison |
| Drivers for hardware we lack | `base/drivers`: `ixgbed`, `rtl8139d`, `e1000d`, `virtio-*`, `sb16d`, `ac97d` | Only if Kovalen meets that hardware |

## What Kovalen's musl and kernel would need

Distilled from relibc's platform layer and the recipes above. "Have" is
from docs/MUSL.md; "?" was not checked.

| Need | Who needs it | Kovalen |
|---|---|---|
| Threads, futexes, TLS, pthread mutexes/conds | SDL2, Mesa, Servo, every Rust GUI | Have |
| `mmap`/`munmap`/`mprotect`, `MAP_SHARED` files, `/dev/shm`, `shm_open` | SDL2 framebuffers, Mesa, orbclient-style apps | Have |
| **Executable anonymous memory, W^X** (map writable, then flip to executable) | llvmpipe, LuaJIT, DOSBox dynamic core, JavaScript JITs | **Missing: K92** ("with the browser"). NetSurf does not need it |
| poll / epoll / eventfd / timerfd | SDL2 event loops, winit (guess: winit's Linux loop uses them), tokio | Have (epoll level-triggered, K245) |
| Sockets, IPv4 TCP/UDP, DNS | NetSurf (through curl), any network app | Have |
| **IPv6** | NetSurf can go without (patch) | Missing |
| **AF_UNIX, `socketpair`, fd passing** | Multi-process browsers (Ladybird-style, guess), Wayland, D-Bus | Missing |
| **`/dev/ptmx`, `openpty`** | Terminal emulators, terminal multiplexers | Missing (kernel terminals exist) |
| **`fork`** | ion, some shells, old Unix programs | Won't-do (K240); patch to `posix_spawn` |
| **Dynamic linking, `dlopen`** | Mesa EGL/Vulkan, SDL's optional modules, Firefox | Missing (TK8d option B later); static builds work for SDL2, NetSurf, softpipe |
| C++ runtime (libstdc++ or libc++), exceptions, `std::thread` | DOSBox, Mesa, LLVM, Ladybird, Servo's SpiderMonkey | ? Not in docs/MUSL.md. **Needed for any C++ port** |
| Runtime font rasteriser (FreeType) | NetSurf, SDL2_ttf, Mesa text, most ports | Fonts are pre-drawn today; FreeType (FTL or GPL-2, [freetype.org/license](https://freetype.org/license.html)) would be a new reused library |
| iconv | NetSurf | musl's (have) |
| Software OpenGL | SDL GL, ClassiCube, 3D games, Servo | Missing (Mesa, recommendation 6) |
| Rust: no raw system calls | rustix users | Build with `--cfg=rustix_use_libc` (section 2) |

## Owner decisions needed

**The owner's answers (23 December 2026):**
- GPL programs: yes, as separate apps (`.kapp` in Kovalen-apps), each
  with its full source published beside it. Kovalen itself stays MIT.
- Existing open-source games and emulators: may be ported, with the
  original creators credited in the app (its About box). The "original
  games" rule is for games we write ourselves. Decompiled games and
  non-open licences stay out.
- Rust GUI: the winit backend (with softbuffer) first, then egui.
- The order of the top picks is agreed.
- No NetSurf: it can't run modern sites such as YouTube. A modern engine
  is to be ported instead (choice below, in PLAN.md).

1. **GPL programs as separate apps.** NetSurf (GPL-2.0 only), DOSBox
   (GPL-2.0+), ScummVM (GPL-3.0) and most cookbook games are GPL. PLAN.md
   section 7 says "No GPL code linked into what we ship". In plain words,
   what GPL asks: anyone who gets the program may ask for its full
   source, including our changes and everything **linked into that
   program** (our libnsfb surface, kui or wm code it links). That part
   must be under a GPL-compatible licence. MIT, BSD, zlib, ISC are;
   **Apache-2.0-only code is not compatible with GPL-2.0-only**. Mbed TLS
   is fine (it is "Apache-2.0 OR GPL-2.0-or-later",
   [LICENSE](https://github.com/Mbed-TLS/mbedtls/blob/development/LICENSE));
   FreeType is fine (FTL or GPL-2). The rest of Kovalen stays MIT: a
   separate program on the same disk is not "linked". Adding the licence
   text and a credit is needed but **not enough**: the source must be
   offered too. The option: the browser lives in **Kovalen-apps** as its
   own `.kapp`, with its source (or a written offer) published beside
   each release, and is not on the stick. Is that acceptable? For
   NetSurf, the alternative without GPL is to use only its MIT libraries
   (libcss, libdom, hubbub, ...) under a new layout engine, which goes
   against "an existing engine ported, not a new one".
2. **MPL-2.0** (Servo, Firefox, mGBA, libcosmic). Per-file copyleft: our
   own files stay MIT, changed MPL files must be published. Section 7 says
   it needs the owner's yes. Only relevant if Servo is chosen later.
3. **Ports of existing games and emulators.** Kovalen's rule is original
   games. Does it also forbid porting existing open-source games (OpenTTD,
   Freedoom + PrBoom, ClassiCube, a DOS emulator) as apps? Decompiled
   commercial games (sm64ex, SpaceCadetPinball) and DevilutionX's
   non-open licence should be refused whatever the answer.
4. **winit backend or egui backend.** Rust step 4 plans an egui backend.
   A Kovalen winit + softbuffer backend (recommendation 2) would carry
   egui and iced and most Rust GUI apps at once, but is more general work
   and needs a fork or `[patch]` of winit (the linux-musl target makes
   winit pick X11/Wayland). Which one first?
5. **K92 (executable memory) timing.** NetSurf does not need it. Mesa's
   llvmpipe, LuaJIT, DOSBox's fast core and any modern JavaScript engine
   do. Keep K92 tied to "the browser", or tie it to OpenGL?

## What could not be verified

- No Redox code or recipe was built or run; every "effort" is a guess.
- Whether winit's and iced's Linux code paths build on Kovalen's
  linux-musl without a fork: not tried (Rust step 1 is not finished).
- The DOSBox, Dillo, Lynx and most games' licences were taken from
  general knowledge, not re-read (marked "guess").
- Whether NetSurf runs single-threaded and how much of its OpenSSL
  certificate code curl + Mbed TLS replaces: read from one source file
  only.
- Servo's state on Redox is from news reports, not from running it.
- GitHub's API was not reachable from this session; NetSurf's activity
  was checked by cloning its git (last commit 2026-12-21).
