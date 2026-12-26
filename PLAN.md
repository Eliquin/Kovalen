# Kovalen Plan

This is how Kovalen is built from here on: what belongs where, who may
depend on whom, in what order the work is done, and what "done" means.
[ROADMAP.md](ROADMAP.md) is the list of work; this file is the set of
rules that decides how that list is ordered and how each item is built.

Why it exists: by December 2026 Kovalen had grown fast - a desktop, a
dozen apps, sound, networking - and the apps started to run ahead of the
kernel beneath them. Each app agent found something the kernel could not
do yet (threads inside a program, priorities, mixing sound, a list of
windows) and worked around it. Two agents picked the same system call
number. None of that is a disaster, but it is how operating systems turn
into a pile of patches. The operating system is the foundation everything
else stands on, so the foundation gets planned, not discovered.

---

## 1. The layers

Every piece of Kovalen belongs to exactly one layer. The layer decides
how much it may do, who may change it, how carefully it is tested and
what happens when it fails.

```
  +---------------------------------------------------------------+
  |  Layer 4  USER APPS        Paint, Music, Photos, Calendar ...  |  optional, installable
  +---------------------------------------------------------------+
  |  Layer 3  SYSTEM APPS      Files, Settings, Terminal, Disks,   |  ship with the OS,
  |                            Task Manager                        |  ordinary rights
  +---------------------------------------------------------------+
  |  Layer 2  SYSTEM SERVICES  desktop (window manager, panel),    |  the OS's own programs,
  |                            login, (future) sound mixer, Wi-Fi  |  trusted, protected
  |                            manager                             |
  +---------------------------------------------------------------+
  |  SDK      libkovalen, gfx, wm, look, settings, calendar, the   |  the public contract
  |           image and sound decoders - and src/abi/             |  for layers 2-4
  ===================== system calls (src/abi/) ==================== <- the security line
  |  Layer 1  DRIVERS AND      display, input, storage, file       |  ring 0, critical
  |           KERNEL SERVICES  systems, sound controller, network, |
  |                            Wi-Fi, USB, (future) power          |
  +---------------------------------------------------------------+
  |  Layer 0  KERNEL CORE      memory, scheduler, processes,       |  ring 0, the heart
  |                            handles, IPC, permissions, VFS,     |
  |                            system call dispatch                |
  +---------------------------------------------------------------+
```

### What each layer is

**Layer 0 - Kernel core** (`src/arch`, `src/mm`, `src/sched`, `src/sync`,
`src/proc`, the VFS in `src/fs/vfs.c`, `src/lib`). Memory, threads and
the scheduler, processes, handles, IPC, credentials and permissions, the
system call entry. If it is wrong, everything is wrong. Changes here are
the slowest and most reviewed in the project.

**Layer 1 - Drivers and kernel services** (`src/drivers`, `src/block`,
`src/fs`, `src/input`, `src/net`, `src/session`, `src/shell`). They talk
to hardware or keep state for the whole machine: the display controller,
the keyboard and mouse, the disks and their file systems, the sound
controller, the network cards and Wi-Fi, USB. They run in ring 0, so a
bug in any of them is a bug in the kernel. **These are the critical
parts**: the Wi-Fi *driver* is here; so is the code that changes the
screen's resolution; so is the sound *controller* driver.

**Layer 2 - System services** (user programs, but part of the operating
system). The desktop (window manager, compositor, panel, notifications),
login, and services still to come: a sound mixer that lets several
programs play at once, a Wi-Fi manager that remembers networks. They run
in user space with ordinary CPU protection, but the system depends on
them: if the desktop dies, the session manager restarts it. They are
started by the system, not by the user, and (once installation exists,
v0.3) only root may replace them.

**Layer 3 - System apps.** The apps that come with Kovalen because you
need them to look after the machine: Files, Settings, Terminal, Disks,
Task Manager. They are ordinary programs with the rights of whoever runs
them. When they do something powerful (format a disk, change the
volume), it is the kernel that checks the right to do it, never the app.
Note the split: the Wi-Fi *driver* is layer 1, the Wi-Fi *menu* in the
panel is layer 2, the Wi-Fi *page* in Settings is layer 3. The display
*driver* is layer 1; the *screen settings* are layer 3. A broken settings
page must never be able to break the hardware underneath.

**Layer 4 - User apps.** Paint, Music, Photos, Calendar, Notepad,
Calculator, games. Nothing in the system depends on them. Anyone could
write a better Paint and use it instead. They may only use the SDK and
system calls, and once installation exists (Stage v0.3) they are
installed, updated and removed like any downloaded app. A crash in one
takes down that app and nothing else.

**The SDK** (`user/lib`, `user/gfx`, `user/wm`, `user/look`, the shared
headers in `user/include`, and `src/abi/` for the system call numbers and
structures). The only thing layers 2-4 may build on. It changes
carefully: adding is fine, changing or removing needs every caller fixed
in the same change and a note in the ROADMAP.

**Developer and test tools** (`syscalltest`, `fuzz`, `crashme`, `spin`,
`memtest`, the `*test` programs, `hello`, `gfxdemo`...). Not part of any
layer above. Today they sit in `/bin` with everything else; from v0.3
they move to `/system/tests` so an ordinary installation is not full of
programs whose job is to crash.

### The rules between layers

1. **Dependencies only point down.** An app may use the SDK; the SDK may
   use system calls; nothing below ever depends on something above. The
   kernel never knows a particular app exists (no "if program is paint").
   The one allowed exception is the session manager knowing the name of
   the desktop program - and that is a setting, not a rule baked in.
2. **The system call line is the security line.** Everything above it is
   untrusted from the kernel's point of view, including the desktop. Every
   system call checks its arguments and the caller's rights as if the
   caller were hostile.
3. **Apps never include kernel headers** except `src/abi/`, which exists
   exactly for that.
4. **Parse untrusted data as high up as possible.** A JPEG, an MP3, a
   PNG is decoded in the app (layer 4) by the SDK, so a bad file crashes
   one app, not the machine. Only what must be in the kernel - file
   systems, network packets, USB descriptors - is parsed there, and that
   code gets the strictest testing (fuzzing, section 5).
5. **Hardware belongs to one owner.** Only a layer 1 driver touches a
   device. Programs reach it through its system call, which decides who
   may do what (anyone may play sound; only the person at the computer
   may change the volume).
6. **Each layer has its own failure rule.**
   - Layer 0/1: a bug is a kernel bug - assertions, a panic report,
     never silent corruption.
   - Layer 2: restarted by the session manager, with a limit (three crashes
     in a minute, then stop and say so).
   - Layers 3-4: the app dies, its windows and handles are cleaned up,
     nothing else notices.
7. **The kernel provides mechanisms; services provide policy.** The
   kernel gives what only it can: drivers, network interfaces and
   sockets, address spaces, credentials and the checks that enforce
   them, mounts. Decisions about *how* to use them - which address to
   ask DHCP for, which Wi-Fi to join and the WPA handshake, who may log
   in and the account files, which disk to mount - belong to services in
   layer 2. A service that crashes is restarted; a kernel that crashes
   takes everything with it, and every line in it is a line an attacker
   can aim at. DHCP and the WPA handshake moved out to `netk` in v0.3
   Foundation 2 item 2, the account store to `accountk` (item 3) and the
   mount policy to `diskk` (item 4). (Owner's decision, December 2026.)

### Where every program belongs today

| Layer | Programs |
|---|---|
| 1 (inside the kernel, but logically services) | drivers (including the Intel Wi-Fi driver `src/drivers/net/iwl` and the 802.11 station with CCMP `src/net/wifi` - the WPA2 key handshake is `netk`'s); the shell (`src/shell`), the session manager and login check (`src/session`) - see debt K12 |
| 2 System services | `initk` (process 1, the service manager), `sessionk` (sessions), `netk` (the network service: DHCP and the WPA2 handshake), `desktop`, `login`, `securityk` (the protected security service, S4) |
| 3 System apps | `files`, `settings`, `terminal`, `disks`, `taskmgr`, `sysmon` (System Monitor); command-line tools `config`, `ifconfig`, `ping`, `volume`, `notify`, `nslookup`, `fetch`, `nc`, `netstat`, `httpd`, `wifi`, `security`, `firewall` |
| 4 User apps | `paint`, `imgview` (Photos), `calendar`, `notepad`, `calc`, `play`, `beep`, `music` |
| Developer and test tools | `syscalltest`, `fuzz`, `sectest`, `signaltest`, `pipetest`, `crashme`, `spin`, `memtest`, `filetest`, `fputest`, `gfxtest`, `cliptest`, `inputtest`, `ipctest`, `ipcchild`, `maptest`, `nettest`, `permtest`, `settingstest`, `termtest`, `wmtest`, `sockettest`, `traydemo`, `audiotest`, `gfxdemo`, `hello`, `greet`, `args` |

A new program is placed in this table by the same change that adds it.

---

## 2. Contracts that must never clash

### System call numbers

`src/abi/syscall.h` is the code; this table is the reservation book. A
number is reserved here **before** any work on it starts, and a number is
never reused, even if its call is removed.

| Number | Name | Status |
|---|---|---|
| 0-60 | the original calls (see `src/abi/syscall.h`) | in use |
| 61 | `SYS_AUDIO` | in use (v0.3 mixer, K8: operations 6-14 - sound streams, the program list and per-program volume; `src/abi/audio.h`) |
| 62 | `SYS_NET` | in use (Wi-Fi: operations 32-40) |
| 63 | `SYS_VOLUME` | in use |
| 64 | `SYS_DISK` | in use |
| 65 | `SYS_INPUT_CONFIG` | in use |
| 66 | `SYS_STATS` | in use |
| 67 | was reserved for Music, not needed (it added `AUDIO_FADE_OUT`, op 5 of `SYS_AUDIO`): released, never used | free |
| 68 | free (was reserved for Photos: not needed, it uses shared memory and files) | - |
| 69 | was reserved for Wi-Fi, not needed (Wi-Fi is ops 32-40 of `SYS_NET`): released, never used | free |
| 70 | `SYS_SOCKET` (TCP, UDP; sockets are handles) | in use |
| 71 | `SYS_THREAD` - threads inside a program: create, exit, join, detach, self, TLS (abi/thread.h) | in use |
| 72 | `SYS_FUTEX` - waiting on a word in memory, with timeout (abi/thread.h) | in use |
| 73 | `SYS_SECURITY` - execution control, the security log, the security service's own calls (operations in `src/abi/security.h`) | in use |
| 74 | `SYS_SCHED` - priorities, suspend and resume (abi/thread.h) | in use |
| 75 | `SYS_PIPE` - pipes: a pair of handles, read and write ends; standard handles for a spawned child (`src/abi/pipe.h`; v0.3 Foundation, K2) | in use |
| 76 | `SYS_SIGNAL` - signals: handlers, masks, sending, suspend, return from a handler (`src/abi/signal.h`; v0.3 Foundation, K3) | in use |
| 77 | `SYS_CLOCK` - nanosecond clocks, CPU-time clocks, precise sleep (v0.3 Foundation, K80; `src/abi/clock.h`, `src/sched/clock.c`) | in use |
| 78 | `SYS_MEMORY` - map (anonymous or a file, private or shared, hint or fixed), partial unmap, protection changes, sync and advice: what mmap, munmap, mprotect, msync and madvise are built on (operations in `src/abi/memory.h`; v0.3 Foundation, K5) | in use |
| 79 | was held for frame pacing and the window list, not needed (they are window protocol messages, and `display_info.refresh_mhz` in `SYS_DISPLAY_INFO`): released, never used | free |
| 80 | was held for the second foundation wave's sound mixer, not needed (the mixer is operations 6-14 of `SYS_AUDIO`): released, never used | free |
| 81 | `SYS_HWINFO` - read-only hardware inventory and sensors for the System Monitor: processor temperatures, clocks, voltage, power, throttling; SMBIOS; PCI and USB devices; disk health; every interrupt source (`HWINFO_INTERRUPTS` version 2: name, kind, vector, CPU, count); the kernel watchdog's counts and events (`HWINFO_WATCHDOG`); every driver built in with its state, devices and failures (`HWINFO_DRIVERS`, Foundation 2 item 6) (owner's request, December 2026). Versioned answers (header with size and version; a program asking with an older, shorter structure gets the older version number), only reads; serials, UUIDs and the kernel log for root only (`src/abi/hwinfo.h`, `src/proc/syscall_hwinfo.c`) | in use |
| 82 | `SYS_PROCESS` - process handles, service groups, spawning for services (`src/abi/process.h`, docs/SERVICES.md) | in use |
| 83 | `SYS_INIT` - the calls only process 1 (initk) may make (`src/abi/process.h`) | in use |
| 84 | `SYS_SESSION` - what the session manager (sessionk) asks the kernel (`src/abi/session.h`) | in use |
| 85 | `SYS_LINK` - symbolic and hard links: create a symbolic link, read one, create a hard link, stat without following (`src/abi/file.h`, `src/fs/vfs.c`; Stage F step 1, December 2026) | in use |
| 86 | `SYS_LOCK` - advisory file locks: whole-file shared/exclusive and byte ranges, held by an open file, waiting with a timeout (`src/abi/file.h`, `src/fs/lock.c`; Stage F step 1, December 2026) | in use |
| 87+ | free - reserve here first | |

v0.2 also reserves: `SYS_NET` operations 48-63 for the firewall (S6).
Kernel object type 8 is threads (K1, in use: `KOBJECT_THREAD`). (Type 9 was reserved for the
security service, S4: not needed - the service is a process the kernel
marks as protected. Released, never used; v0.3 took it for pipe ends,
`KOBJECT_PIPE`, K2.) Type 10 is a sound stream (`KOBJECT_AUDIO_STREAM`, v0.3, K8). `SYS_LOGIN` gained
`LOGIN_CHANGE` (4) and `LOGIN_WAIT` (5) for S10.

Every new system call comes with, in the same change: permission checks,
a `syscalltest` case for each bad argument, a `fuzz` entry (shaped so it
cannot end the test run), a KTEST, and a line in this table.

### Other shared names

The same rule applies to anything two pieces of work could both invent:
kernel object types (`src/proc/object.h`), `SYS_NET` operations
(`src/abi/net.h`), window protocol message numbers (`user/wm/protocol.h`; taken so far:
requests 1-20 and events 101-124 - v0.3 Foundation's frame pacing and
window list took requests 10-14 and events 111-116; drag and drop took
requests 17-20 and events 119-124), clipboard formats
(`src/abi/clipboard.h`), settings domains and file names in `/config`,
panel parts and popup kinds in the desktop, tray ids (each program's own,
0 to `WM_TRAY_PER_PROGRAM` - 1), and **service names**. Before adding one, look in
the file that defines them; when several agents work at once, the brief
for each says which numbers it may take.

**Service names end in `k`** (owner's decision, December 2026: *k for
kernel - everyone else ends theirs in d, for daemon*). A program that
runs as a system service, started and watched by init, is named
`<what>k`: `initk` (init and the service manager), `securityk` (today's
`securityd`), `sessionk` (login loop and user sessions), `accountk`,
`netk`, `diskk`. Apps and tools keep plain names. `securityd`
was renamed (Boot hardening item 1): the old `securityd=off` boot option
is still accepted, with a log line, for one version.

---

## 3. How the work is ordered

### Four tracks, kept in balance

| Track | Contents |
|---|---|
| **K - Kernel core** | memory, scheduler, processes, IPC, the system call surface, performance |
| **S - Security** | the threat model, hardening, isolation, secure defaults |
| **H - Hardware** | drivers for the target laptop and its devices |
| **A - Apps and desktop** | layers 2-4 and the SDK |

**The balance rule:** after a stage that is mostly track A, the next
stage is K and S. An app may not work around a kernel gap silently: it
either waits for the kernel, or does the simplest honest thing and
records the gap in the debt register (section 4) in the same change.

### The stages

Each stage has a goal, a list, and an exit check. A stage ends when its
exit check passes, not when the list feels mostly done.

**v0.1 - Alpha** ✅ - the desktop, files, apps. (ROADMAP Stages 0-8.)

**v0.1.x - The app wave** ✅ (December 2026) - Settings, Task
Manager, Terminal, Paint, Calendar, TCP/UDP/DNS, Music, Photos with
PNG/JPEG/GIF, Wi-Fi (Intel AX201 driver, WPA2-Personal; verified under
simulation; connected on the real card in v0.2) ✅. *No new apps start after these until
v0.2 is done.*

**v0.2 - Foundations and security** ✅ (December 2026; tracks K and S). Exit check met: no "must fix in v0.2" debt open; `make test` passed twice in a row (397 KTESTs, plain and IOMMU runs); the threat model answers every item (section 5); booted and checked on the Legion (DMA isolation, the TSC clock on 12 threads, Wi-Fi connected)
1. **Kernel audit**: every file in `src/` read for bugs, debt and risks;
   findings fixed or recorded in the debt register. (The same kind of
   audit as the Stage 8 review that produced the four fix tasks.)
2. **Threat model** written (section 5) and a security review of all
   kernel code that parses outside data.
3. **Network hardening before Wi-Fi and TCP meet real networks**: a
   default-deny firewall for incoming connections, limits on every queue
   and table, host-side fuzzing of the packet parsers.
4. **Security 3-5**: IOMMU (VT-d) so a device or a buggy driver can only
   reach its own memory; execution control (only programs from trusted
   places run, nothing runs from `/tmp` or a USB stick unless allowed);
   a protected security service. A forced root password change at first
   login.
5. **Kernel core debt**: threads inside a program (K1), scheduler
   priorities (K4), cleanup of all kernel memory a process used (K6),
   raising the child limit (K7), a fast `memcpy`/`memset` in the user
   library (K10), the flaky fuzz check (K11). *Done: all six closed;
   the audit of `src/proc`, `sched`, `sync`, `mm` and `arch` added
   K40-K45.* The clock that lost time with lost interrupts (K46) now
   reads the TSC, HPET or PM timer (debt K80-K83).
6. **Exit check**: the debt register's "must fix in v0.2" items are
   closed; `make test` passes twice in a row with no flaky checks; the
   threat model has an answer for every item; it boots and works on the
   Legion.

**v0.3 Foundation - a kernel the big apps can stand on** (track K;
started December 2026). A video player, a web browser and a mail client
need more from the kernel than anything so far. Before the platform
work, the kernel gets:
1. **Memory on demand** (K5): pages given at first touch, copy-on-write,
   file mappings through a page cache that the file reads share.
2. **Processes talking to processes**: pipes (K2), signals and polite
   stop requests (K3), futexes across programs in shared memory (K42), a
   thread-safe `printf` (K43).
3. **Precise time and a scheduler for 12 threads**: nanosecond clocks and
   sleeps, CPU time measured by the clock (K80), run queues and locks per
   CPU (K4).
4. **Interrupts by message** (MSI/MSI-X) for the drivers that poll, with
   interrupt remapping (K60) and the IOMMU fault interrupt (K65).
5. **A sound mixer** (K8): several programs at once, volume per program,
   resampling, and a clock of what has been played (for video sync).
6. **Frame pacing and a window list** (K9): an event when a frame is on
   the screen, so programs draw at the screen's rate. ✅ (debt K120-K123)

7. **The System Monitor and a health watchdog** (owner's request): the
   `sysmon` app (sensors with expected ranges, devices, diagnostics, a
   saved text report) and, after it, a watchdog in the kernel that is
   always on, modelled on what Linux, Windows and macOS do (hardware
   protects itself; the kernel notices and records): a log line and a
   counter when the processor's thermal or power-limit throttling flags
   change; corrected machine-check errors (memory, cache) read from the
   processor's error banks; a CPU that has not scheduled for seconds and
   a thread blocked far too long (soft lockup, hung thread); interrupt
   storms; NVMe critical warnings. It logs and warns - it never stops the
   system on purpose until its detectors have earned trust - and its
   events go into crash reports and the System Monitor. Read-only
   hardware access only (no MSR or EC writes) until v0.4's ACPI and power
   management. ✅ (`src/drivers/sensors/watchdog.c`, `HWINFO_WATCHDOG`;
   the System Monitor's Events and Diagnostics; debt K125-K129)

8. **The stick protected from the other system** (S9, then S8; moved
   earlier by the owner because the stick also goes into Windows):
   verified boot, so a kernel or boot file changed elsewhere is refused;
   then encryption of the homes and settings on the stick.
   S9 ✅ in QEMU (`make test-secureboot`: OVMF with Secure Boot and
   Microsoft's keys; on the Legion still to be checked). The chain is
   Debian's Microsoft-signed shim, then Limine signed with the owner's
   key, with its config's hash enrolled and every file's BLAKE2B hash,
   then the kernel checking each file again and logging Secure Boot (read
   only) - `docs/SECURE_BOOT.md`, debt K130-K134. S8 ✅ in QEMU
   (Stage F step 5, below): `homes setup PARTITION` puts the homes, the
   accounts and the logs on ext4 inside AES-256-XTS, opened by the
   login and locked at logout; debt K157-K163.

Parts 1-3 are the first wave, 4-6 the second, 8 the third, 7 runs beside
them; each is its own branch
with its own tests, merged after `make test` passes twice. **Exit
check:** one stress program maps a 1 GB file, runs 8 threads in two
programs that share a frame ring guarded by a futex across them, passes
data through a pipe, plays two sounds at once and draws at the screen's
rate, with no memory lost; it passes in QEMU and on the Legion. Then
Foundation 2 (below), and only then the musl layer and the platform.

**v0.3 Boot hardening - a boot that can be trusted, measured and
recovered** (track K and S; owner's decision, December 2026, after a
third-party review of the boot path at ec76007 - taken as advice, not as
a script). Firmware to desktop, one small item at a time, each with
tests; most of it prepares Foundation 2's init (below):
1. ✅ **Names**: `securityd` becomes `securityk` (service names, section 2). (done: the program, its process and keeper threads, the `securityk=off` boot option and the docs; `securityd=off` still works this version and says it is the old name)
2. ✅ **Secure Boot reported exactly** (done: shim's state is "on" only when `MokSBStateRT` is absent or says so; a failed read is unknown and logged as NOT checked; `verified_boot_signed_chain`, KTEST `secure_boot_unknown_never_counts_as_checked`; with item 3 the log has four separate reports - Secure Boot, shim's checks, boot files, boot policy - before the summary): today an unreadable `MokSBStateRT`
   (the firmware faulted) is counted like an absent one, i.e. shim's
   checks on. States become on / off / not applicable / unknown / error,
   and unknown or error never count as "checked". The log says four
   things apart: the firmware's Secure Boot, shim's signature checks, the
   kernel's file hashes, and whether this boot met the boot policy.
3. ✅ **A boot policy, development or release** (done: the policy is compiled in - `make release` builds `kovalen-release.iso`, whose kernel differs from the development one only in `src/boot/boot_policy_built.c`'s data - the policy and the hash of its own list, so a list rewritten to match a changed file is refused (the build checks the release kernel holds them); `bootpolicy=release` tightens a development build, `bootpolicy=development` is ignored on a release one. The list of hashes is read strictly (`src/boot/boot_policy.c`); critical are the kernel, `initk`, `securityk`, `sessionk`, `login`, the desktop and every service file; on release a critical file changed, unlisted or missing, or no, an empty or a damaged list, opens the rescue console before process 1 with the reason; optional files are left out with a warning, and with no usable list every file is; `selftest` is ignored. A code review of the change found the list unbound to the kernel, unchecked files still used, `selftest` getting round it, test programs in the release list and `/boot/<name>` aliases: all fixed and tested. A development build says DEVELOPMENT BUILD on the boot screen and in the log, with what a release build would have done. Secure Boot is reported, not required. `HWINFO_SYSTEM` reports the policy and verdict, shown by the System Monitor and Settings → About. KTESTs in `src/boot/boot_policy_test.c`, `tests/boot-policy-test.sh` boots 14 changed sticks; docs/SECURE_BOOT.md "The boot policy"): a release build refuses to
   start normally without the list of hashes; the critical files (the
   kernel, `initk` once it exists, login, `securityk`, the desktop) fail
   CLOSED - to the rescue console, not to a normal boot - while optional
   ones (a game, a driver for absent hardware) are left out with a
   warning, as today. Development builds keep today's behaviour with an
   unmistakable warning. KTESTs for: no list, empty list, malformed list,
   a critical file changed, an optional file changed, a critical file
   missing, Secure Boot unknown, a firmware read that faults.
4. ✅ **Boot stages** (done: from process 1 on, every service's start is a named, timed log line - `initk: <name>: <old> -> <new> (<why>)` - with a start deadline and a class (Foundation 2 item 1); the desktop's readiness is item 7. Before process 1 the kernel's start is twelve stages - early, memory, boot files, handover, scheduler, processors, core drivers, devices, storage, network, file systems, security - each logged with its start and end from the kernel's first instruction (the TSC, so the stages before the timer are timed too), with a deadline and a class: fatal -> crash report, recoverable -> rescue console, optional -> logged, the boot goes on. "Boot complete" also gives the time from the kernel's first instruction. The watchdog starts right after interrupts are on, before the drivers, and reports a stage past its deadline while it runs, with what the boot thread waits for. `bootstage.fail=` / `bootstage.stall=` inject each answer (ignored on release); `src/boot/boot_stage.c`, KTESTs in `boot_stage_test.c`, `tests/boot-stage-test.sh`; docs/SERVICES.md section 11): named stages (early kernel, memory, CPUs, scheduler,
   core drivers, storage, file systems, security, login shown, desktop
   ready), each with its start and end time in the log, a deadline for
   the critical ones and a class for its failure - fatal (stop with a
   report), recoverable (rescue console), optional (log and go on: no
   display -> text login, no sound, no network, a USB controller that
   times out). The watchdog starts as soon as the scheduler and the
   clock can carry it, not at the end, so a lockup during driver start
   is reported too.
5. ✅ **Boot time to the desktop, measured** (done: `src/boot/boot_timing.c` logs "Boot: <step> at N ms" for kernel ready, login screen shown (its first frame), password accepted, desktop started and its first frame, each the first time only; `HWINFO_SYSTEM` version 4 reports them and the System Monitor shows "Boot time" and "Desktop" on its Summary, every step in its report; KTEST `boot_steps_keep_the_first_time_only`. "desktop ready" since item 7. Still open: comparing cold and warm boots on the Legion): "Boot complete in N ms" is
   logged before the session starts today. Add login shown, password
   accepted, desktop started, its first frame, and desktop ready; the
   System Monitor shows them, and cold and warm boots are compared. Then
   optimise against those numbers only (Foundation 2 item 5's rule).
6. ✅ **Pauses only when they help** (done: `bootpause=always|problems|failures|never`, else root's `config set boot pause.when ...` in `/home/root/Settings/boot.conf`, else "problems" - a clean boot no longer waits; `nopause` still means never; `src/boot/boot_screen.c`, KTEST `boot_pause_setting_is_read_from_its_section`; a release build defaults to "failures" since item 3): the 1.5 s "all well" pause and the
   15 s problem pause become a setting (boot option and Settings); a
   release build pauses only for failures, not for warnings.
7. ✅ **Readiness, not existence** (done: the desktop says ready through `SYS_LOGIN` `LOGIN_READY` after its first frame, once it waits for input; only the session's own desktop may. A crash before that is "failed while starting": tried once more, then `SESSION_NEVER_READY` and the console; a crash after it is restarted as before (3 in a minute); an error exit says "while starting". KTEST `session_tells_a_failed_start_from_a_crash_after_ready`. A desktop that hasn't said ready 30 s after it started is ended and counted as a failed start, `SESSION_READY_DEADLINE_MS`, KTEST `session_ends_a_program_that_never_says_ready`): the desktop tells the session manager
   "ready" (its first frame is on the screen and input works) instead of
   the session watching only for the process to exit. "Started",
   "ready", "failed while starting" and "crashed after ready" are
   different events with different answers (retry, text login, restart).
8. ✅ **Recovery that needs no desktop** (done: the rescue console is the kernel's console on the screen and the serial line, with the reason above root's login; it opens with `initk=off`, when `initk` can't start, when a critical service fails for good, or from the boot menu's fixed entry *Kovalen (rescue console)* (`rescue`; it weakens nothing, root's password is asked), and takes the screen and keyboard back from whatever had them. From it: `log problems`, `fsck /disk`, `bootcheck` (the boot's verdict on the boot files and every module in memory hashed again, `src/shell/boot_cmds.c`, `verified_boot_recheck`), `passwd NAME` for any account, `service stop|start`. `tests/recovery-test.sh` types them on the development and the release stick. By the owner's decision the entries that weaken security - `reset-root-password`, `execpolicy=off`, `securityk=off` - stay out of the menu until the encryption work (S8)): fixed boot menu entries for the
   recovery options (K132: Limine's editor can't open our entries), and
   a rescue console reachable on the screen too, not only on the serial
   line (the K12 decision): logs, `fsck`, the hash check of the boot
   files, switching a service or driver off, resetting an account.
9. ✅ **A trusted lock and login surface** (done: Ctrl+Alt+Del is caught by the kernel and never delivered; the kernel starts `/bin/login --secure` as `nobody` over the desktop - only it may open the screen and the input on top (`DISPLAY_OPEN_SECURE`, `INPUT_OPEN_SECURE`), and the covered desktop's frames are dropped and it gets no input, then `INPUT_EVENT_EXPOSE`. Its menu: Lock / Sign out / Cancel. The lock is the kernel's (`LOGIN_LOCK` from the desktop or it; `LOGIN_UNLOCK` only from it): a curtain that only Ctrl+Alt+Del lifts, then the password. Fail closed: while locked the screen and input hold even between two secure screens; a crashed one is started again, 3 crashes in a minute end the session; Ctrl+Alt+Backspace does nothing while covered. The desktop no longer draws a lock screen or sees the password. `docs/SERVICES.md` section 14; tests: `src/session/secure_test.c`, `syscalltest`, `tests/secure-screen-test.sh`): today the lock
   screen is drawn by the desktop, an ordinary process another program
   could imitate. Plan a secure-attention key (Ctrl+Alt+Del, seen only
   by the kernel) that always brings up the system's own login surface,
   and password entry only there.
10. ✅ **Fault-injection runs** (done for items 4 and 7 and the services: `src/proc/initk_run_test.c` runs the real `initk` against a crash loop, a service that never says ready, a broken service file, a dependency cycle, a critical service that crash-loops and one whose program is missing; `src/session/session_test.c` runs the real `sessionk` against a desktop that crash-loops, fails to start, never says ready or is ended from a task manager; `security_service_that_hangs_or_crashes_is_stopped_and_replaced`; the hw-matrix boots, among them `rescue-initk-off`; item 4's kernel stages: `tests/boot-stage-test.sh` makes an optional, a recoverable (before and after the timer) and a fatal stage fail and one stall past its deadline. Each checks the policy's answer and the log line. item 3's cases: `src/boot/boot_policy_test.c` and `tests/boot-policy-test.sh` - changed kernel, critical, service and optional files, a missing critical file, no list, a damaged or rewritten list, an aliased critical program, `selftest` and a loosening option ignored): for each failure in items 3, 4 and 7 a test
   that causes it (QEMU options or boot options) and checks the result
   matches the policy - continue, continue degraded, text login, rescue
   console or a clean stop - and that the log says so.
   Hardware that fails while Kovalen runs: `tests/hw-fault-test.sh`
   (`make test-hw-faults`) uses QEMU's blkdebug and monitor - a SATA disk,
   an NVMe SSD and a USB stick whose reads all fail (each reported by its
   name, nothing mounted, the login screen comes); a disk that dies after
   its first flush (the block cache gives up, logs a [FAILED] line and
   makes the disk read-only, and a password change on it is refused as not
   saved instead of reported done); a USB stick and keyboard pulled out
   (and the keyboard plugged back) and the network cable pulled and put
   back. What the runs found and fixed: lost writes used to be dropped
   silently (now: read-only disk, `lost_writes`, every `block_sync` of it
   fails - KTEST `a_disk_that_loses_writes_turns_read_only_and_its_syncs_fail`),
   the security store and the settings, calendar, Notepad, Paint and Music
   savers ignored the sync's answer (now `vfs_sync_path` / `fs_sync_path`
   for the one disk they wrote), and the NVMe driver's first warnings had
   no disk name.
Not taken from the review: its finding that the interrupt frame's
saved RSP and SS are missing for kernel-to-kernel interrupts. That holds
for 32-bit x86, but in 64-bit mode the processor always pushes SS:RSP
(Intel SDM vol. 3, 6.14.2), so `struct interrupt_frame` is right for
every entry; the same-privilege and IST paths are already tested
(early-fault test, NMI return of K127). Measured boot with the TPM stays
with disk encryption (K133, S8).
**Exit check:** each item's tests; a release-policy ISO refuses a
changed kernel and boots a changed optional file without it; the boot
timeline shows on the Legion; `make test` twice.

**v0.3 Foundation 2 - services out of the kernel, and kernel hardening**
(track K; owner's decision, December 2026: *the meat and potatoes first,
done right from the start; the video player and other big apps wait
until the kernel is hardened and fast*). After the Foundation:
1. ✅ **Init and a service manager** (`initk`, process 1) (done, phases A-D: the kernel starts only `/bin/initk`, as process 1, and panics with a report if it ends; `initk` reads `/res/services/*.conf`, starts `securityk` and `sessionk` in dependency order, restarts them within limits, fails a critical one to the rescue console (`INIT_RESCUE`), logs every state change, serves the `init` port and the `service` command, and stops everything in reverse order at shutdown - `SYS_POWER` is refused to every other program; the kernel's keeper and session threads are gone, the login loop is `sessionk` over `SYS_SESSION`. Tests: `initk --selftest`, `sessionk --selftest`, `service_test.c`, `service_cli_test.c`, `session_test.c`, `initk_run_test.c` (the real `initk` against crash loops, hangs, broken files, cycles, critical failures), the hw-matrix `rescue-initk-off` case. `docs/SERVICES.md`): one program
   started by the kernel starts every service from a description file
   (what, in which order, as which user, critical or optional, a start
   deadline), watches them, restarts one that crashes with a limit
   (the layer 2 rule, which the session manager carries today), keeps
   each service's output in the log, and stops them in order at shutdown
   (taking over K140's sequence). Each service has a state - stopped,
   starting, ready, failed, stopping - and says "ready" itself (Boot
   hardening item 7). The kernel then starts exactly one program. Done
   in steps: first the contract for process 1 (what it may do, what
   happens if it dies), then initk calling today's start-up code, then
   ordering and restarts, then the session manager (`sessionk`) out of
   `src/session/session.c` - the old path stays until the new one has
   the same tests. **The design is `docs/SERVICES.md`** (owner's
   decision, December 2026: done as THE_BIG_PICTURE section I's core, in
   four phases, each with its own tests and commits):
   - **A. Kernel mechanisms**: process handles (`SYS_PROCESS`, waitable),
     service groups, spawning as a user / protected / in the foreground,
     `SYS_WAIT` -1 and orphans adopted by process 1, the process 1 rules
     (can't be ended, its end is a panic, only it powers off, the `init`
     port name, `SYS_INIT`).
   - **B. `initk`**: service files in `/res/services`, the dependency
     graph, states and restart policy, the `init` port, the `service`
     command, service output in the log, shutdown in order.
   - **C. Out of the kernel**: `securityk` kept by `initk` (the kernel
     keeper thread goes), the session manager becomes `sessionk`.
   - **D. Fault injection** (Boot hardening item 10) and the docs.
2. ✅ **A network service** (done: `netk`, started by `initk` from `res/services/netk.conf` - role `net`, restarted always, at most 5 times a minute, not critical. `src/net/dhcp.c` and `src/net/wifi/eapol.c` are gone from the kernel: the DHCP client (`user/programs/netk/dhcp.c`) and the 4-way and group key handshakes (`wpa.c`, `eapol.c`, `wpa_keys.c`) run in netk with the same rules as before - sanity-checked answers (K31), two remembered messages 1 (K35), no key reinstallation (KRACK). The kernel's side is `src/net/service.c`: `SYS_NET` operations 64-70 (`abi/netservice.h`), usable only by the one process `initk` started with `PROCESS_SPAWN_NET_SERVICE`; adapter and handshake changes are state, not a queue, so none is lost; frames for netk wait in a 16-slot ring; everything netk sends is checked like any program's (DHCP only 68 -> 67 broadcast, an address that makes sense - `net_service_check_address` - EAPOL and keys only for the current handshake). The kernel keeps the 802.11 station, CCMP, the anti-KRACK check on a group key and the address; it drops a DHCP address itself when the lease ends or the link goes down. Killed, netk is restarted: addresses and an up Wi-Fi connection stay, and the new netk resumes the handshake's keys (`NET_SVC_HANDSHAKE_RESUMED`). Tests: `netk --selftest` (46 checks), KTESTs in `src/net/netk_test.c` (only the network service may attach; killing netk keeps the address and a new netk takes over), the network and simulated-access-point KTESTs with netk running (`KTEST_WITH_NETK`), `servicetest`'s -EPERM checks, and host fuzzers running netk's code unchanged (`dhcp`, `eapol` with the whole handshake, `netsvc` for what a hostile netk could ask the kernel). docs/SERVICES.md section 12): DHCP and the Wi-Fi WPA handshake (EAPOL) move
   to a user-space service. The kernel keeps the drivers, interfaces,
   sockets, the firewall, a channel for handshake frames and installing
   the keys the handshake produced; a malformed frame from the air then
   crashes a service, not the kernel.
3. ✅ **An account service** (done: `accountk`, started by `initk` from `res/services/accountk.conf` - role `accounts`, protected, critical, restarted always at most 3 times a minute, ready once it has published the directory. `src/security/throttle.c` and the kernel's file parser and PBKDF2 checks are gone: `user/programs/accountk/` keeps the file (`accounts.c`, read strictly, written whole through the store), the hashes, the wait after wrong passwords (`throttle.c`, the same S10/K56 rules) and every change. The kernel's side is `src/proc/accounts.c`: `SYS_SECURITY` operations 32-38 (`abi/accountservice.h`), usable only by the one process started with `PROCESS_SPAWN_ACCOUNT_SERVICE` (process 1 only, and only the boot image's `/bin/accountk`, protected like `securityk`); 16 request slots with a 10 s deadline, passwords wiped from the kernel once accountk has copied them; a request accountk took but didn't answer stops it; its end fails what is in flight with `-EHOSTDOWN`. An identity comes only from a CHECK the kernel sent, with the uid and gid of the published directory, which is checked whole (root 0/0, people 1000-65533, service accounts 100-999, gid = uid, no repeats). The functions keep their names, so the console, `SYS_LOGIN`, su, sudo, passwd and users are unchanged. Service accounts: `netk` is uid 100 and `res/services/netk.conf` runs netk as it (K141). The rescue console starts accountk itself; if it can't run, the console stays locked and retries, in every build (since K142; a development build used to open as root without a password) (a stick with `accountk` taken out must not give root; `accountk` is a critical boot file; so does a release stick whose list of hashes is missing or damaged: it is written again, not repaired from the console). initk goes round its start pass until nothing more starts (accountk sorts before securityk, which it waits for), sends the account service only its role flag (the kernel's protected flag is securityk's), and warns about an unknown `user` only when no account service will make it. Tests: `accountk --selftest`, KTESTs in `src/proc/accounts_test.c` with accountk running for the whole test run (only the service may attach, it is protected, the directory, killing it fails checks with `-EHOSTDOWN` until a new one takes over), `servicetest`'s -EPERM checks, the host fuzzer `accounts` (the file and raw requests), and `tests/recovery-test.sh`'s `dev-no-accountk` stick): the account store, password checks and their
   throttling move to a service; the kernel keeps credentials, private
   homes and permission checks, and only lets a process change identity
   through that service. **The design is `docs/SERVICES.md` section 13**
   (`accountk`, protected and critical; the kernel keeps a directory of
   names and numbers without hashes, and gives an identity only for a
   check it asked for itself). Owner's decision, December 2026: the
   rescue console checks root's password through `accountk` - the kernel
   starts it for the console if needed - and opens without one only when
   `accountk` itself can't run, saying why. Service accounts come with it
   (debt K141: `netk` stops running as root). In phases:
   - **A. The kernel's end**: `SYS_SECURITY`'s `ACCOUNT_SVC_*` operations,
     `PROCESS_SPAWN_ACCOUNT_SERVICE`, the request queue with its
     deadline, the published directory and its checks, the store's bytes
     and security log lines for the service; `src/proc/accounts.c`
     becomes a client with the same functions.
   - **B. `accountk`**: the file, PBKDF2, the wait after wrong passwords
     (`src/security/throttle.c` moves), the requests, the service
     accounts, `--selftest`, `res/services/accountk.conf`.
   - **C. The switch**: the kernel's file and throttle code removed, the
     rescue console's fallback, `netk` as its service account, the tests
     (KTESTs with `accountk` running, a host fuzzer for the file, a
     recovery-test stick without `accountk`), the docs.
4. ✅ **The disk manager** (done: `diskk`, started by `initk` from `res/services/diskk.conf` - role `disks`, user `diskk` (uid 103), rules in `/res/defaults/disks.conf` under root's `/home/root/Settings/disks.conf`; the kernel mounts only the system disk itself, and everything when no disk service runs (rescue, selftest); `src/fs/diskservice.c`, `user/programs/diskk/`, KTESTs in `src/fs/diskk_test.c`; docs/SERVICES.md section 15): mount policy (which stick to mount where, the
   "in use" bookkeeping the Files app shows) moves to a service; the
   kernel keeps the mount mechanism and the file systems.
   Owner's choice (December 2026): the move plus **rules per volume**
   (always at a folder, read-only, never by itself), kept by root. The
   kernel keeps the system disk (mounted by itself at boot), eject, "in
   use" and the volume list. Design: docs/SERVICES.md section 15. Steps:
   - **A. The kernel's channel**: `PROCESS_SPAWN_DISK_SERVICE`, role
     `disks`, `DISK_SVC_ATTACH/WAIT/MOUNT/RULES` with the folder checks;
     a volume's serial and label read without mounting it; the boot
     mounts only the system disk when `initk` runs; the serial in
     `VOLUME_LIST`; the service account `diskk` (uid 103).
   - **B. `diskk`**: the rules (strict, `[all]` and per volume), the
     decisions, `--selftest`, `res/services/diskk.conf`,
     `res/defaults/disks.conf`.
   - **C. Switch over and tests**: `KTEST_WITH_DISKK`, the kernel's
     automount only as the fallback, KTESTs (attach, refused folders,
     ejected, read-only, plug-in, kill and restart), `servicetest`, the
     hw-fault test, Files and `mount` show the serial, the docs.
5. ✅ **Kernel hardening** (done, December 2026: the second audit
   ran over all of `src/` in eight parts and its findings are fixed - the
   worst a signal handler's forged FPU image (MXCSR) that could crash the
   kernel, two `wait` calls collecting the same child, key state readable
   by any program, keys typed right after Ctrl+Alt+Del reaching the
   desktop; K153, K154, K155 and K156 are done; K108 and K126 are done; the futex
   leak-check failure was a dying thread of the test before still holding
   its stack - `mem_snapshot_now` now waits for dead threads to be freed,
   and `make test-one KTEST=name REPEAT=n` repeats one test; the log is
   kept on the system disk, `Kovalen/Logs/kernel.log` and the two boots
   before (`fs/logkeep.h`, `log previous`); `profile [seconds]` samples
   where the processors spend their time (`sched/profile.h`); `bench`
   measures. **The numbers to beat**, QEMU (TCG, one processor) in the
   test run - the Legion's own are to be taken with `bench` there: system
   call 391 ns, thread switch 6.9 us, page fault 2.8 us, thread start
   54 us, kernel ready at 523 ms. **The Legion's** (Helium-351, December
   2026): system call 195 ns, thread switch 1.3 us, page fault 1.26 us,
   thread start 19.8 us, kernel ready at 744 ms, login shown at 807 ms,
   the desktop ready 52 ms after the password; memtest on the Legion (Helium-358,
   December 2026): 14088 MiB of free RAM, 5 patterns, no errors in 61 s
   (Helium-351's run had found a kernel bug instead: a 2 MiB run that
   crossed two touching memory regions could not be freed - fixed); `selftest`
   there: the 12 apps' self-tests, all passed; K90 done after it, December 2026: programs are
   mapped from their files, not copied): a second full audit of `src/` after the v0.3
   changes; the kernel debt that is cheap now and expensive later
   (program images mapped instead of copied K90, CPU exceptions as
   signals K95, CPU topology K108, idle waits marked as such K126; the
   rare futex leak-check failure has a likely fix - an unsettled
   starting count - to confirm over many runs); a log kept across reboots on the
   stick; and **measuring before optimising**: a sampling profiler (where
   the processors spend their time), boot time, the cost of a system
   call, a context switch and a page fault, each with a number to beat.
6. ✅ **The System Monitor catches up** (done: the Summary and the report say every boot option the kernel knows in words, the boot menu's safe mode as one; a kernel list of the drivers built in - `src/drivers/driver_list.c`, `SYS_HWINFO` `HWINFO_DRIVERS` - which each driver tells when it takes a device, lets one go or can't start one, the file systems counting their mounted volumes; the System Monitor's **Drivers** page groups them by kind with their state, devices and failures, beside the Services page; a failed driver is a Diagnostics finding; the report has Drivers and Services sections; KTESTs in `driver_list_test.c`, `sysmon --selftest` "drivers"; owner's request, compared with
   Windows' msinfo32): the Summary shows which boot options this boot
   used (safe mode, writing to USB disks, ...), also in the saved
   report; a **Software** page lists the loaded drivers and, once item 1
   exists, the services with their state and restarts.
7. **Exit check** (QEMU part done, December 2026; the Legion part left):
   no DHCP, EAPOL or account-file code left in `src/` (checked: the kernel
   keeps only the PMK derivation and CCMP); killing any service makes init
   restart it and the desktop keeps working (`tests/service-kill-test.sh`
   in `make test`: netk, diskk and sessionk come back within 0.5 s, the
   desktop is not started again, accountk and securityk can't be killed);
   boot to the desktop is no slower than before (kernel ready at 515 and
   550 ms in two test runs against 523 - the emulator's own spread); the
   Foundation stress program still passes (`user/programs/stress.c`, in
   `make test` with 16 MB and `make test-stress` with a 1 GB file on a FAT
   disk: no damaged frame, every page and heap object back); `make test`
   twice; checked on the Legion: `bench` and a boot to the desktop done
   (Helium-351); `stress` there too (Helium-358, December 2026: a 256 MB
   file in /tmp mapped, checked, changed and read back, 6000 frames
   through the ring with none damaged, 8 MB through a pipe, two sound
   streams, 229 window frames - passed in 1921 ms), with `memtest` and
   `selftest`. **The exit check is complete.**

**v0.3 - The platform** (tracks K and A)
**First: the base for reusing existing code** (section 7): a C library
(musl, with a layer that turns its Linux system calls into ours), then a
C++ runtime (libc++), each with its own tests; the base libraries next
(zlib, libpng, libjpeg-turbo, FreeType with HarfBuzz). Then:
pipes and a way to tell a program to stop (K2, K3); a sound mixer
service (K8); a window list in the window protocol (K9); one shared
widget toolkit in the SDK, used by every system app; **app packages and
installation**: user apps move to `/apps/<name>/` with a manifest (name,
icon, version, which rights it asks for - network, sound, files outside
home), the desktop's app list is built from the manifests instead of the
fixed list in `apps.c`, and apps can be installed and removed; developer
tools move to `/system/tests`.

**The order agreed with the owner (December 2026)** - the platform work
above, in this order. *Status (11 December 2026): 1 and 2 are done; the
toolkit was moved up to come next, before Rust (owner's answer in
docs/TOOLKIT.md section 12), so the order is now fonts, musl, **the
toolkit (TK1-TK10 below)**, Rust, `wordcraft-cli`, WordCraft's desktop
app. The video player and the apps repository (Kovalen-apps) came in
between: see "Groundwork for video playback" and K344, K350, K353.*
*The order after the toolkit's core (owner, 23 December 2026): once TK7 and TK9 part 1 are merged and checked on the Legion, **Rust step 1** (step 3 below: the stock musl standard library linked against Kovalen's musl) starts at once, side by side with TK9 part 2 (the screen reader, whose design goes to the owner first); then **TK10 (C#)**, which reuses Rust's linking work (NativeAOT also targets linux-musl); then the **Redox survey** (Rust step 2) once a Rust program runs. Rust sooner rather than later.*
*Kovalen's own ecosystem (owner, 23 December 2026): Kovalen does not aim to be compatible with Windows or Linux and runs no foreign binaries. Programs are built for Kovalen - C, Lua, Rust and C# (C# chosen for its syntax: native Kovalen programs through NativeAOT, no Windows UI, no compatibility layer) - and compiled on a PC for now, for both Rust and C# (a compiler on Kovalen itself is a later, separate step). To get there faster, borrow existing libraries and behaviours instead of reinventing them (section 7's licences), the web browser included: an existing engine ported, not a new one.*
1. ✅ **Fonts as files.** The pre-rendered fonts leave the programs (about
   22,000 generated lines of C arrays) and become checked font files in
   `/res/fonts`, loaded and validated at run time; one small font stays
   built in for the secure screen and rescue.
2. ✅ **musl.** musl's interface is kept exactly; the translation from its
   Linux system calls to ours lives inside the C library and never in the
   kernel (section 5, "No foreign programs as they are"). Must-haves, not
   stubs: `pthread` (threads, mutexes, condition variables, TLS),
   `clock_gettime(CLOCK_MONOTONIC)`, `nanosleep`, `mmap`/`munmap`,
   aligned allocation, `poll`, files and folders, sockets, `getrandom`.
   Each gets tests of its own, with threads under stress.
3. **Rust, cross-compiled.** The stock `x86_64-unknown-linux-musl` standard
   library, linked on a PC against Kovalen's musl and marked as a Kovalen
   program; the goal is to run existing Rust programs, not to write
   Kovalen in Rust. A compiler on Kovalen itself comes much later.
4. **`wordcraft-cli`** (https://github.com/storytold/wordcraft, MIT/Apache):
   its pure-Rust document engine as the first real Rust program.
5. **The shared toolkit** - now third, before Rust: Kovalen UI (`kui`),
   docs/TOOLKIT.md and "The toolkit (TK0-TK10)" below. Its look is taken
   from Task Manager, Paint, System Monitor, Disks, Files, Notepad,
   Music, Calculator, Calendar, Photos, Settings and Search; conflicts
   between them are decided with the owner. The apps move over one by
   one.
6. **WordCraft's desktop app.** A Kovalen back end for winit, and egui drawn
   on the processor (no wgpu); the Linux-only extras (D-Bus, X11, the
   updater) left out.
7. The shell as a user program: postponed by the owner ("leave it as is
   for the moment").

**Groundwork for video playback, laid during the musl port** (owner's
question, December 2026). It made sure nothing had to be redone when a
player came - and the player came: ✅ the Video Player, `video.kapp` in
Kovalen-apps (K344), on FFmpeg 9.1 and dav1d 1.5.5. Target set by the owner:
playback of 1080p video, decoded on the processor; 4K is not a goal yet.
- **AVX in user programs (kernel).** ✅ Done (K215): XSAVE on every
  processor (CR4.OSXSAVE, XCR0 = x87 | SSE | AVX, plus AVX-512's three
  components where all exist), each thread's full state saved and restored
  (`xsaveopt` where the processor has it), save areas sized from CPUID 0Dh,
  the whole state in signal frames (checked on return), `fxsave` as before
  without XSAVE or with `noxsave`. `avxtest` checks AVX2 code, threads on
  several processors, signals, clean starts and damaged frames. Programs
  must still check CPUID's OSXSAVE and XCR0 (xgetbv) before using AVX, as
  everywhere.
- **Threads and clocks in musl** (step 2's must-haves): decoders split
  their work across threads.
- **Kovalen's windows, drawing and sound for musl programs.** ✅ Done
  (December 2026): `user/wm`, `user/gfx`, `user/look` and `user/lib`'s
  sound, clipboard, settings and safe-saving files built a second time
  against musl into `build/musl/kovalen/libkovalen-musl.a`
  (`make kovalen-musl`; `KOVALEN_MUSL_CFLAGS`/`KOVALEN_MUSL_LIBS` in
  `user/musl/musl.mk`), with `#ifdef KOVALEN_MUSL` seams in `kovalen.h`
  for what musl gives itself (docs/MUSL.md section 3.1). `muslwindow`
  (text, shapes, a text field, keys, mouse, resize, close, a tone) is
  tested on a real desktop.
- **A frame path for video** in the window protocol. ✅ Done (December
  2026): `WM_FLAG_FLIP` windows have two frames in their shared buffer;
  the program draws into the one not shown and sends `WM_FLIP`, so a
  frame goes from the decoder's output to the screen without a copy in
  the program; `wm_window_ready()` says when the other frame is free.
  Frame callbacks (`WM_EV_FRAME`, already there) say when a frame
  reached the screen and when the next is composed - that is the pacing;
  "show this frame at time T" is the player's choice of picture for
  `next_ns`, not a protocol message. Full screen for a window
  (`WM_FULLSCREEN`). `muslframes` measures frames per second (K336 for
  the Legion), KTESTs check the flipped frames on the framebuffer.
  The desktop still copies twice (window to back buffer, back buffer to
  framebuffer) and does not wait for the vertical blank (K335).
- **YUV to RGB conversion and scaling**: not in `user/gfx` after all -
  FFmpeg's libswscale does it in the player, writing into the window's
  frame (`AV_PIX_FMT_BGR0`).
- **An audio clock.** ✅ Done (December 2026): `audio_stream_position()`
  gives the frames heard at a monotonic time (`AUDIO_STREAM_STATUS`'s
  played frames at the moment the DMA position was read, carried forward
  to now); pause holds it, a flush for a seek lands it on what was
  written; `src/abi/audio.h` "A/V SYNC" explains the timeline. KTEST
  `musl_audio_clock_follows_the_sound`: rate within 0.01% under QEMU,
  within about 2.5 ms of the monotonic clock.
- ✅ Done after musl: dav1d (AV1), the Opus, Vorbis and FLAC decoders and
  FFmpeg's libavcodec (docs/MUSL.md section 8.5), then the media player
  app (`video.kapp`, Kovalen-apps). Decoding by the graphics
  hardware needs a GPU driver and is far off; the processor path doesn't
  depend on it.

**Safe saving** (from an outside review of Kondensar, December 2026; the
review's fixes are in, see the Kondensar hardening commit). Three steps,
in the owner's order, then two smaller ones. They matter for every
program that saves files, not just Kondensar.

1. ✅ **Replace a file in one step (kernel)** (December 2026; design and
   the per-file-system reasoning in `docs/SAFE_SAVING.md`). Before,
   `file_rename` refused a name that exists on FAT, exFAT and the RAM file
   system, so every saver moved the old file aside and renamed twice: a
   cut between the two could leave the name missing. Done:
   - `file_replace(from, to)` (`SYS_FILE_REPLACE`, 92; `vfs_replace`; a
     new `replace` driver call): replaces a *file* (a folder -EISDIR,
     across volumes -EXDEV, an open file -EBUSY, read-only -EACCES); a
     missing target is a rename; a link at `to` is followed. On the disk
     when it returns.
   - FAT: the old file's short entry is rewritten in place (new first
     cluster, size, attributes, times; name and creation time kept) in
     one sector write, after the new file's entry is deleted and before
     the old clusters are freed, with barriers between. exFAT: the same
     with the set's file and stream entries and a new checksum; Kovalen
     never starts a set at a sector's last slot, so both entries are in
     one sector; a foreign set that is split is first moved unchanged
     (copy, delete) and then rewritten the same way (K320). ext4: its rename is one journal
     transaction, followed by a commit. RAM: under the lock. A cut leaves
     the whole old or whole new file, at worst lost clusters a check
     frees. NTFS stays read-only.
   - `user/lib/safesave.c` (`file_save_begin/write/commit/abort`,
     `file_save_atomic`): temp file, sync, the old permissions, replace;
     the kernel's `vfs_save_atomic`. On it now: Notepad (and its
     recovery file), Paint, Photos, Music, Search, the settings and
     calendar libraries, securityk, the firewall's rules, the time zone,
     and Kondensar (`kzp_rename` keeps the aside path only on -ENOSYS).
     Their loaders still read what older builds left.
   - Tests: every saver under power cuts on FAT32, exFAT and ext4
     (`safe_save_*_survives_power_cuts`, through the programs' `--selftest
     save PATH N` and `settingstest save`), the exFAT relocation path
     (`safe_save_exfat_split_set_survives_power_cuts`), the call's rules
     (`safe_save_replace_rules`); the cuts now also close in on the write
     where the name changes; the split set is also cut after every
     write request (`safe_save_exfat_split_set_cut_at_every_write`).
     Debt K251, K252, K320, K321 done.
2. ✅ **Data on the disk before the name changes** (December 2026). A
   rename can reach the disk before the file's data does (the cache
   writes back later, in disk order), so a power cut could leave a
   complete-looking name over an empty or short file. Done:
   - Kondensar: `kzp_sync(path)` in the platform layer (Kovalen:
     `fs_sync_path`; the host: a no-op unless `KZ_HOST_SYNC=1`, failing
     with `KZ_HOST_SYNC_FAIL=1`). `kz_create`/`kz_add` sync the
     temporary archive before the rename (a failed sync is an error: the
     temporary file goes, the old archive stays); extraction syncs once
     at the end, not per file ("done" means on the disk; a failed sync is
     an error saying the files may not all be there).
   - Paint and Photos (the turned picture) sync the new file before any
     rename; Photos no longer deletes the old picture before the new one
     has its name (moved aside, put back on failure); fault steps for
     the sync (now Paint step 2, Photos step 1, in their self-tests).
   - securityk synced nothing before replacing a store file: it now syncs
     NAME.new first (so did the kernel's time-zone file, clock.c).
   - A second gap the power-cut tests found: FAT frees a deleted file's
     clusters in a sector written *before* the directory's, so deleting
     the moved-aside old file in the same write-back as the renames could
     leave the name, after a cut, over freed clusters ("can't be read").
     Every saver that moves the old file aside now syncs after the
     renames and deletes it after (Kondensar's `kzp_rename` hands the
     aside name back to `kz_create`/`kz_add`; Paint, Notepad, Music,
     Search, settings, calendar, the firewall's store, `recover`); those
     that delete first sync between the deletion and the rename
     (securityk, Notepad's recovery file, clock.c, `image`).
   - Tests: `src/proc/safe_save_test.c` -
     `safe_save_kondensar_create_survives_power_cuts`,
     `safe_save_kondensar_add_survives_power_cuts`,
     `safe_save_paint_survives_power_cuts`,
     `safe_save_photos_survives_power_cuts`: the real programs save over
     an old file on a FAT32 and an exFAT RAM disk with the writes cut at
     32 places across the save and the unmount after it; each time the
     name holds the whole old file or the whole new one, byte for byte
     (archives also pass `kondensar test`). Without the syncs they fail.
     `safe_save_kondensar_sync_cost` times a 1000-file archive made and
     extracted on the host-made FAT32 disk. The power-cut wrapper is
     shared with the ext4 tests (`src/test/ktest_disk.c`, with the exFAT
     volume maker from exfat_test.c). Debt K250-K252 (all done: the
     per-file `SYS_FILE_SYNC`, every saver under power cuts, step 1).
3. **Simulated out-of-memory in the host tests.** The host builds of
   Kondensar (and later the settings, fonts and app-list libraries) link
   malloc, calloc, realloc and strdup through a counter
   (`-Wl,--wrap=malloc` ...); each test scenario runs again with the Nth
   allocation failing, for every N it makes. Each run must end with a
   clean error status, no crash, nothing leaked (AddressSanitizer's leak
   check) and no partial file left. This tests every out-of-memory path
   instead of trusting them by reading - including verify's error path,
   which nothing else reaches.
4. **Leftovers in Files.** Kondensar now reports a `.kz-part-*` or
   `.kz-old-*` file left by an interrupted write instead of deleting it;
   Files shows such files with a note and a *Delete* button.
5. **Fuzz the name rules and archive creation**: `kz_name_fit` and
   `kz_name_clean` with random names (Windows rules on and off: the result
   always obeys the rules or is an error), and `kz_create` over random
   trees of names, as the archive readers are fuzzed now.

**Kondensar - archives, like KDE's Ark** (track A; owner's request,
December 2026):
1. ✅ **The library and the command** (December 2026): `user/lib/kondensar`
   with its C API in `user/include/kondensar.h` (open from a file or
   memory, list, test, read one entry, extract all or some, create,
   add; a progress and cancel callback, a report callback for what is
   skipped or renamed, an ask callback for existing files; every result
   a status and a message). zip (stored, deflate, ZIP64 read and written,
   data descriptors, UTF-8 and CP437 names), tar (ustar and pax read and
   written, GNU long names read), tar.gz and gzip, told apart by content;
   DEFLATE is miniz 3.0.2's, vendored unchanged with its SHA-256s
   (`tools/fetch_miniz.sh --check`; vendored rather than fetched, as
   section 7 rule 2 would have it, at the owner's request). Extraction is
   planned whole before anything is written: unsafe names, links, bombs,
   free space, FAT32's 4 GiB, names the disk can't hold, existing files;
   each file goes through a temporary name; files are the extracting
   account's, 0644/0755. `/bin/kondensar list|test|extract|create|add|help`
   with percentage lines, Esc and Ctrl+C cancel. Tests: `make
   kondensar-host-test` (sanitizers; unzip, tar, gzip judge the output),
   KTESTs `src/proc/kondensar_test.c`, the `fuzz-archive-*` fuzzers. Left
   out: K165-K169.
2. ✅ **The window app and Files' menu** (December 2026):
   `user/programs/kondensar-app` ("Kondensar" in the app list, icon
   `res/archive.bmp`): the contents as a tree (folders open and close,
   sizes and packed sizes added up), Open, Extract (all or the
   selection) to a folder after a dry run shown as "Extract?" (what will
   be written, already there, skipped, refused), Test, Create (files and
   folders, zip / tar / tar.gz / gz, level 0-9). Every job runs on a
   worker thread whose progress callback wakes the window through a
   pipe: a bar with Cancel, and `ask_existing` as a question (Overwrite,
   Rename, Skip, "the same for every file"); errors show kz_result's
   message. Files: double-clicking an archive opens it; the right-click
   menu has "Extract here" (`--extract-here`: into a new folder named
   after the archive unless it holds one thing, no question when the dry
   run is clean, then a notification), "Extract to..." and "Compress..."
   (`--compress PATHS`, or `--compress-list FILE` past the command line's
   limits). The kernel shell's `kondensar` (K167). Tests: `kondensar-app
   --selftest` (command line, tree, summary, the jobs for real in /tmp)
   from `src/proc/kondensar_app_test.c`; Files' self-test checks which
   menu items which selections get. Left out: drag and drop (no drag
   and drop between windows yet), a file chooser (paths are typed, as in
   Notepad's Open), and K169's helper process (the window runs the
   library in its own worker thread).

**Search, grown up** (track A; owner's request, December 2026) ✅:
`user/programs/search`, the same look, now
1. **faster and smaller:** an entry is 24 bytes (its size field holds a
   folder's place in the path order), the names pool is laid out in name
   order so a search reads it straight through, the name order is a
   merge sort of 8-byte keys, the Path column sorts by each folder's rank
   instead of building paths, `search_state` looks only through what the
   shorter word found while typing, and the walk reads folders in
   batches. All the slow work runs on a thread of its own (worker.c): the
   window never waits for a walk, a load or a save. `search --bench N`
   (bench.c, KTEST `the_search_app_benchmark_runs`) gives the numbers, in
   TCG, 100 000 made-up entries:

   | | before | after |
   |---|---|---|
   | walk of / (about 7 200 entries) | 366 ms, 412 KB | 253 ms, 300 KB |
   | made-up tree: build / name order | 424 / 584 ms | 284 / 331 ms |
   | memory per entry (all of it) | 66 bytes | 47 bytes |
   | everything, by name | 35 ms | 1.8 ms |
   | `report` / `zzqx` / `img 2026` | 59 / 51 / 51 ms | 47 / 49 / 50 ms |
   | `*.jpg` / `ext:txt;md` / `!test` | 89 / 57 / 62 ms | 66 / 44 / 53 ms |
   | `path:music` | 630 ms | 36 ms |
   | `report` by path | 457 ms | 53 ms |
   | everything by path | 14.5 s | 59 ms |
   | everything by size / date | 177 / 166 ms | 53 / 56 ms |
   | typing "holiday-2026", as the window does | 343 ms in all, 35 ms slowest | 60 ms in all, 35 ms slowest |
   | typing "kovalen", as the window does | 202 ms in all, 37 ms slowest | 38 ms in all, 33 ms slowest |
   | the saved file: size, write, read and check | - | 4.6 MB, 53 ms, 55 ms |

   (QEMU without KVM, so every figure moves by 10-30 % from run to run;
   the made-up tree is the same but for folders past the walk's depth
   limit, which are files now.)

2. **a saved index:** `~/.search/index` in the person's own home (the
   folder made 0700, the file 0600; only names the walk could list with
   their rights), its own format (store.c: "KOVSRCH\x1a", version 1, the
   header's size, the owner's uid, the options' hash, the counts and a
   CRC-32; every offset, parent, count and the name order checked; a
   damaged, cut, foreign or other-version file is refused with a reason
   and built again), written atomically (index.new synced, renamed over;
   index.old taken when a save was cut between its renames). Host fuzzer
   `searchidx` in tools/fuzz/net (decode, encode again byte for byte,
   search and sort what was accepted), in `make fuzz-net-quick`.
3. **refreshed on its own:** every 6 hours by default (1, 6, 12, 24,
   never: [index] refresh_hours), at the start when the saved index is
   older than that or was made with other folders, F5 and "Index now";
   the window keeps the old index until the new one is ready and keeps
   the selection by path. The status bar: how old, how many, how big.
4. **settings** (the gear in the status bar, Ctrl+,): the interval, the
   folders to index and to leave out, USB drives, hidden files, minimize
   to the tray, start in the tray at login (a `search --tray` startup
   entry), Ctrl+Space; `res/defaults/search.conf`, only what differs is
   written.
5. **Ctrl+Space** (the desktop, summon.c; the rules in
   `user/include/search_prefs.h`): Search running - with a window or only
   its tray icon - is raised and gets WM_EV_SUMMON (its window back, the
   search selected); otherwise it is started (not twice within 4 s).
   Never on the login screen (no desktop) or the locked screen (the
   secure screen has the keys), and not when the setting is off (the key
   is then the window's).
6. **the tray:** minimized, Search closes its window and keeps a tray
   icon (WM_TRAY_MENU, a menu the desktop draws: Show Search, Index now,
   the last indexed line greyed, Settings, Quit; WM_EV_TRAY_MENU back).
7. **columns:** the header's dividers drag with a <-> pointer (the new
   WM_SET_CURSOR), minimum widths, a double click fits the column to what
   it shows, widths and sort kept in the settings; Ctrl+1..4 sort,
   Ctrl+Shift+O opens the folder.
Tests: `search --selftest` (rules, narrowing, the walk with hidden files
and left-out folders, the path order, the file's round trip and its
corruptions, saving and loading on disk, the schedule, the settings and
the startup entry, the column arithmetic, the tray menu, the Ctrl+Space
rules) from KTEST `the_search_app_passes_its_selftest`; pictures with
`tests/search-shots.sh` (build/search-shots/). Debt K190-K195.

**Next steps (owner's decisions, December 2026).** K first: the owner
uses Kovalen daily and the Legion ran out of battery with no warning.
1. *K step A: an AML interpreter* - ACPICA ported (section 7: reuse
   proven code), the embedded controller for AML, `acpi=noaml` to switch
   it off; tested in QEMU with a fake battery, AC adapter and lid.
   **Step A done (December 2026):** ACPICA 20260930 vendored unchanged
   (src/drivers/acpica, `tools/fetch_acpica.sh` checks every file's
   SHA-256), Kovalen's OS layer and EC driver in src/drivers/acpi/,
   started at boot after the IOMMU (step 73), `acpi=noaml` to turn it
   off, root's `acpi` command (tree, a read-only `eval`, events), the
   AML line in `hw`; KTESTs `aml_*` on a test SSDT
   (tests/acpi/ktest-ssdt.asl: a battery, an AC adapter, a lid and an
   EC), `make test-noaml`, the host fuzzer `make fuzz-aml`. Debt
   K177-K183.
2. *K step B: what AML gives first:* the battery (charge, time left,
   charging, wear; a tray icon; warnings at 10 % and 5 %, a clean
   shutdown at 2 %), the AC adapter, the lid; then the real backlight
   and the brightness keys.
   **Step B done in QEMU and checked on the Legion (December 2026,
   Helium-479: the battery icon, flyout and `battery`, the lid's "Do
   nothing" and "Shut down", the power button's dialog; the low-battery
   warnings not seen there yet):** the kernel's power service (src/drivers/acpi/battery.c, the
   arithmetic and the policy apart in battery_model.c) reads `_BST` and
   `_BIX`/`_BIF` of every present PNP0C0A, `_PSR` of every ACPI0003 and
   `_LID` of PNP0C0D, again on their Notify, on EC queries and on a poll
   (30 s on battery, 2 min otherwise). It decides everything itself:
   "Battery low" at 10 %, "very low" at 5 %, a clean shutdown at 2 % or
   at the firmware's critical level (two readings 3 s apart; the
   shutdown screen says "Battery empty: shutting down..."), warnings
   taken back when the charger is plugged in and not repeated until the
   charge has risen above the level again; the lid closed for 2 s shuts
   down by the same path as `shutdown` (Settings > Power: "Do nothing",
   for the person logged in only); the power button asks "Shut down?"
   on the desktop and shuts down after 60 s, or after 3 s when no desktop
   shows the question (console, login screen, a locked screen). Programs
   read it all through SYS_HWINFO's HWINFO_POWER (anyone; the serial
   number root only) and answer through SYS_POWER_POLICY (88: the lid's
   setting, the button's question; root or the person logged in). The
   desktop's tray icon and flyout, the warnings, the question; System
   Monitor values, Devices rows and a Diagnostics row; Settings > Power;
   the shell's `battery` (and, with the test SSDT only, `battery
   simulate`). KTESTs `battery_*`, the end-to-end `make test-battery`
   (tests/battery-test.sh). The backlight is still to do. Debt K184-K189.
   **Thermal monitoring and the firmware view (December 2026, from the
   Legion 5 15IMH6's own `acpi devices` and `battery`):** the kernel's
   thermal reader ("acpi thermal", src/drivers/acpi/thermal.c) finds the
   ACPI thermal zones and Intel's INT3403 DPTF sensors (the Legion has
   no `_TZ` but seven INT3403, SEN1-SEN7 under IETM), names them from
   `_STR` (else "Sensor N"), reads `_TMP` every 2 s on its own thread
   through the read-only allowlist (`_STR` and `_CRT` added), keeps the
   since-boot range, refuses values outside -50..125 C ("not read" with
   the reason: no `_TMP`, a failed `_TMP` - backed off up to 60 s - or
   an impossible value) and publishes a kept answer, HWINFO_THERMAL
   (12, anyone). HWINFO_FIRMWARE (13, anyone) gives the AML summary, the
   devices worth knowing, the last 32 firmware events and the
   backlight's `_BCL` and `_BQC` - read only (abi/hwinfo.h says why
   none of it is root's; evaluating methods stays root's `acpi eval`).
   The System Monitor has Thermal, Power and Firmware pages (temperature
   cards coloured by level with their history; the battery in detail, a
   ten-minute graph of the power drawn and the time left at that
   average; the charger, lid and low-battery levels; the backlight's
   levels; the fans "controlled by the firmware"), the report and `hw`
   have `thermal`, `power` and `firmware` parts, and the shell has
   `sensors`. KTESTs `thermal_*`, `sysmon --selftest` "firmware".
   Debt K196-K200.
3. *Using less power:* the CPU's idle states (`_CST`, not just `hlt`),
   frequency scaling (Intel's HWP) and power profiles (Battery saver /
   Balanced / Performance). These need a small, reviewed set of MSR
   writes - asked of the owner before they are allowed. Fans stay under
   the firmware's control: read only, never driven.
   **Step C done in QEMU (December 2026; the Legion is not checked
   yet).** *The owner's approval (2026-12-09)* allows exactly three MSR
   writes and nothing else: IA32_PM_ENABLE (0x770, bit 0: HWP on, one-way
   until reset), IA32_HWP_REQUEST (0x774: minimum, maximum, desired
   performance and the EPP field) and IA32_ENERGY_PERF_BIAS (0x1B0, the
   0-15 hint). Every write goes through one function,
   `cpu_power_wrmsr` (src/arch/x86_64/cpu_power.c): any other address is
   refused (-EPERM, a warning), a register CPUID does not show is
   refused (-ENODEV: 06H:EAX bit 7 HWP, bit 10 EPP, ECX bit 3 EPB; Intel
   only), reserved bits are refused (PM_ENABLE only bit 0, HWP_REQUEST
   bits 0-23 and the EPP byte only with EPP, minimum <= maximum, EPB
   0-15), the write is #GP-safe (an exception-table fixup: a fault is a
   logged error, never a panic) and the first write of each register is
   logged. Power limits, the voltage mailbox, MSR_POWER_CTL, turbo
   ratios, TjMax, lock bits, HWP_REQUEST_PKG and MISC_ENABLE are never
   written; legacy P-states (IA32_PERF_CTL) neither. User space has no
   MSR system call: it chooses a profile number.
   *Idle states* (src/arch/x86_64/cpu_idle.c, src/drivers/acpi/cstate.c):
   every processor is told through `_OSC` (Intel's processor UUID) or
   else `_PDC` that Kovalen does MWAIT C-states (capabilities 0x31A);
   then the first processor's `_CST` gives the states (FFH entries: the
   MWAIT hint; C1 as an I/O or FFH class 1: HLT). Without `_CST`, CPUID
   leaf 5 gives C1 (and C1E); without MWAIT, HLT. States deeper than C1
   are used only with ARAT (the local APIC timer keeps running), hints
   CPUID does not list are dropped. A menu governor picks the deepest
   state whose target residency (twice its exit latency) fits the time
   to the next timer event and twice the average of the last eight
   sleeps; each state's entries and residency are counted.
   *Speed Shift (HWP)*, src/arch/x86_64/cpu_power.c: on every processor
   (each applies the current request in its own timer tick), HWP is
   switched on if firmware left it off (or used as firmware left it),
   HWP_REQUEST is built from IA32_HWP_CAPABILITIES and the profile, EPB
   set where it exists. *Profiles*: Power saver (lowest to guaranteed,
   EPP 0xC0, EPB 8), Balanced (lowest to highest, EPP 0x80, EPB 6, the
   default), Performance (most efficient to highest, EPP 0x00, EPB 0);
   "Use Power saver on battery" (on by default) switches on the
   charger's events. Settings > Power has the picker and the switch, the
   battery flyout a quick switch; both saved in desktop.conf `[power]`
   and handed to the kernel through SYS_POWER_POLICY ops 3 and 4 (root
   or the person logged in). The shell's `power` shows the profile, HWP,
   every idle state with its share of the time and each processor's
   effective clock (APERF/MPERF); `power saver|balanced|performance` and
   `power battery-saver on|off` set them. HWINFO_POWER version 2 carries
   it all; the System Monitor has a "Processor power" group and the
   report and `hw` a part. Boot options `idle=halt` (HLT only) and
   `nohwp` (no power register written), together in the Limine entry
   "Kovalen (power management off)"; a release build takes both. KTESTs
   `cpupm_*` (the allowlist, masks, an unsupported processor, the #GP
   fixup, the profiles from the Legion's capabilities, the governor,
   CPUID checks, `_OSC`/`_PDC`/`_CST` on fake processors in the test
   SSDT, the system call, the boot options). To check on the Legion:
   the battery's discharge rate at idle on the desktop before (boot
   "power management off") and after, in each profile. Debt K201-K208.
   **Tickless idle (December 2026, K203; done in QEMU, the Legion
   pending):** an idle processor no longer takes the 1 ms tick
   (src/drivers/timer.c "TICKLESS IDLE", src/sched/sched.c). As the idle
   loop goes to sleep (`timer_nohz_enter`, interrupts off) the tick is
   stretched to one second after the processor's last tick (a quarter
   of a narrow clock counter's lap at most, so the HPET or PM timer is
   still read often enough) and the one-shot event - TSC deadline, else
   the APIC's one-shot count - is armed for that or for the front of the
   processor's timer list, which holds every deadline of the threads
   that blocked there (sleeps, semaphore and wait-queue timeouts,
   futexes): deadlines are only ever added by the processor itself, so
   no other processor needs to move its event. Switching away from the
   idle thread restarts the tick (`timer_nohz_exit`). The clock is read
   from a counter, so time stays exact and monotonic however long a
   processor slept; CPU time was already measured with the clock.
   What idle processors used to find at their tick now comes to them:
   a thread made ready there brings the reschedule IPI (as before); a
   busy processor with threads waiting in its queue kicks an idle one at
   its tick; a new power profile and a System Monitor sensor request
   are sent with the reschedule IPI to the processors whose tick is
   stopped (`timer_kick_tickless`), whose handler applies them, and each
   processor looks once more as it stops its tick, after a full barrier.
   The stretched tick still runs the periodic chores once a second
   (the lockup watchdog's heartbeat, TSC_ADJUST, the timer watchdog,
   which now also checks idle processors' overdue events). The profiler
   samples busy processors only and counts idle time from the clock.
   Not tickless: the boot processor while the PIT ticks it (no ARAT,
   e.g. QEMU's default processor), periodic-mode timers, the clock of
   counted ticks. Boot option `nohz=off` keeps the tick (a release build
   takes it; in the "power management off" entry with `idle=halt
   nohwp`). `power` shows each processor's timer interrupts a second
   and average sleep, the System Monitor's "Processor power" group the
   same (HWINFO_INTERRUPTS version 3, per processor; HWINFO_POWER's
   flags TICKLESS and NOHZ_OFF). Measured in QEMU (4 processors,
   `-cpu max`, HLT idle, one second of an idle test): with `nohz=off`
   1004-1043 timer interrupts a second per processor and sleeps of
   0.97-1.0 ms; tickless 5, 25, 76 and 142 a second and average sleeps
   of 154, 36, 12 and 7 ms (the rest are kernel threads that poll,
   K211). With QEMU's default processor the three application
   processors take 1 timer interrupt a second and sleep 250-590 ms on
   average (the boot processor keeps the PIT's tick). With MWAIT idle
   QEMU returns from MWAIT at once, so sleeps there say nothing; the
   timer interrupts fall from about 1000 to 14-48 a second. KTESTs
   `tickless_*` (sleeps of 50 us to 1.5 s on time, semaphore timeouts,
   a wake-up from another processor after 50-100 ms of idle within a
   millisecond and the 2 ms sleep right after it, waiting threads
   spread to idle processors, uptime against a second counter after
   long idles, idle time counted, a profile change and a sensor read
   reaching idle processors, the profiler, `nohz=off`); `make test-one
   KTEST=... KTEST_CMDLINE=nohz=off` runs tests with a boot option. Debt
   K209-K214.
4. **No sleep and no resume (owner's decision):** closing the lid shuts
   Kovalen down cleanly (programs asked to save, every disk written, the
   encrypted homes locked and their key wiped), for security: a sleeping
   machine keeps the key in memory. Sleep/suspend and resume are not
   planned.
5. *Finish persistence: installing apps* ("After Stage F", items 2-4;
   the owner moved the platform work - fonts, musl, Rust, the toolkit -
   ahead of it, December 2026):
   `NAME.kapp` packages (Kondensar's library packs and checks them),
   `install` by root only, installed in one step, every file hashed and
   checked before it runs; the Applications menu; removing an app.
   **Done (December 2026):** items 2-6 of "After Stage F" below (K13).
Short debt rounds between the steps; TLS stays in v0.5.

**v0.4 - The laptop** (track H)
Wi-Fi verified on the real card; the touchpad (I2C-HID); USB hubs;
power - battery, the lid (it shuts down; no sleep, owner's decision),
idle states and frequency (ACPI's AML interpreter); remembering the
volume; HDMI audio.

**v0.5 - The internet** (tracks K, S, A)
TLS (so HTTPS) and certificate checks with a ported library (mbedTLS or
BearSSL, plus a certificate list and good random numbers), libcurl as
the HTTP, IMAP and SMTP client, SQLite; then the apps that need them,
each reusing existing code (section 7): video (pl_mpeg as a first
proof, then FFmpeg with only the decoders we need), a web browser
(NetSurf first; Ladybird once the C++ runtime is solid), a mail client
(our window on libcurl, mbedTLS and SQLite).

Later, each its own stage: app sandboxing using the manifests' rights
(S7), writing to exFAT. (Memory on demand and the page cache
(K5), finer scheduler locking (K4), encryption and verified boot (S8,
S9) moved into the v0.3 Foundation.)

**Rust apps (owner's decision, December 2026; the road changed the same
month - see "The order agreed with the owner" above).** Kovalen will run
existing Rust programs, rebuilt from source; Kovalen itself stays in C.
**The road now:** once musl is ported, Rust's stock
`x86_64-unknown-linux-musl` standard library is linked on a PC against
Kovalen's musl (musl's Linux calls become Kovalen's inside the C
library, never in the kernel), and the result is marked as a Kovalen
program. That reuses the musl work instead of writing a Rust target
first. The steps below were the first plan and stay as the reference: an
own target (`x86_64-unknown-kovalen`) may still come later, and the
Redox survey is still worth doing. Most new desktop software is written in
Rust, and the first goal is WordCraft (github.com/storytold/wordcraft,
MIT/Apache-2.0): a word processor that reads and writes .docx, built in
layers whose user interface (egui) can be swapped and whose page
renderer draws on the processor (vello_cpu), so it needs no graphics
driver. Its sister apps from ArtCraft (a spreadsheet, an image editor
and more) would follow the same road, each checked first for what it
needs. The order:
1. **Rust's standard library on Kovalen** (`x86_64-unknown-kovalen`):
   files, threads, thread-local storage (the loader learns `PT_TLS`),
   locks on futexes, time, arguments and environment, processes,
   sockets; panics abort. Nightly Rust with `build-std`. The biggest
   step, and done once for every Rust program. Redox OS's target
   (`x86_64-unknown-redox`, upstream in Rust) is the worked example to
   read first.
2. **Survey Redox OS** (github.com/redox-os, mostly MIT), once our
   target builds: their apps and games (written for their Orbital
   window system: a thin layer to move onto ours), Rust libraries, the
   `relibc` C library (which POSIX calls real programs need) and the
   cookbook's port recipes (SDL, FFmpeg, NetSurf, DOSBox, Mesa's
   software OpenGL...: what each needed from the system). The result is
   a list of what to take, each with its licence checked (section 7);
   their kernel and drivers are a different design, ideas only.
3. **`wordcraft-cli`**: .docx to PDF, PNG and text, and inspecting
   documents - the proof that the engine runs here.
4. **An egui backend for Kovalen**: our window protocol's input in,
   egui's shapes drawn on the processor into our window; our clipboard,
   fonts and file dialogs in place of `arboard`, system fonts and `rfd`.
   Then WordCraft as a desktop app.
5. **The other ArtCraft apps**, one at a time.

**Rust step 1 (23 December 2026, wip/rust-step1; docs/RUST.md): done,
not yet on the Legion.** Rust's stock `x86_64-unknown-linux-musl`
standard library (Rust 1.97.0 from rustup on the PC; nothing fetched or
committed) linked against Kovalen's musl: `tools/kovalen-rustc` and
`tools/kovalen-cargo` (the flags in `tools/kovalen-rust-env.sh`:
`link-self-contained=no`, Kovalen's `kovalen-musl-gcc` as the linker,
static, no PIE, `panic=abort`, only Rust's `libunwind.a` on the search
path, `--cfg=rustix_use_libc`), `user/rust/rust.mk` (`make rust`; a crate
with cargo `--locked --offline`, a single file with rustc), and
`tools/rust_check_program.sh` after every link (the Kovalen mark,
Kovalen's musl, static, W^X, no raw system call outside musl; its own
check `make rust-check-test`, part of `make test`). The app SDK names
them (`KOVALEN_RUSTC`, `KOVALEN_CARGO`, `KOVALEN_RUST_CHECK`,
`KOVALEN_RUST_NOTICES`). Test programs `rusthello` (a cargo crate) and
`rusttests` (threads, sync, thread-locals, files, time, env, alloc,
process, net, random, exit codes, panics, a thread's stack overflow), on
the test images only (`RUST_PROGRAMS`, `build/test/hashes.b2`): `make`
and `make release` don't need Rust, the test images do. 14 KTESTs
(src/proc/rust_test.c) and two benchmarks (src/proc/rust_bench.c). Fixed
in the musl port, each with a test: K584 (`GRND_INSECURE` waits, so a
HashMap never panics early), K585 (the arena gave back pages still
`PROT_NONE` after an `mprotect`: Rust programs crashed in malloc once
threads ended), K586 (the owner's choice: thread stacks promised page by
page as they are touched, `MEMORY_ON_TOUCH`; 250 Rust threads at once
instead of 81). Open: K587 (`/proc`-based std features: `current_exe`,
thread names, backtraces), K588 (Rust's start-up is slower, not broken
down yet), K589 (the wall clock steps in QEMU). Licences: Rust's
std Apache-2.0 OR MIT, LLVM's libunwind Apache-2.0 WITH LLVM-exception
AND NCSA, musl MIT - nothing GPL; `tools/rust_notices.sh` writes the
notices a package with a Rust program carries (no stick carries Rust
yet). Tests: the Rust KTESTs with every musl test (`KTEST=rust_,a_rust,musl`,
35 tests) twice in one boot on 1 CPU (70/70) and on 4 CPUs (70/70);
the other ported programs' tests (`musl,lua,sqlite,minigzip,tls,fetch,
avtest,frames,libc_bench`) 28/28 on 1 CPU; `make rust-check-test`;
`make bench KBENCH=rust` (docs/RUST.md section 5). The full `make test`
did NOT run.

The outside review of 25a7e78 (a fresh agent, 23 December 2026), each
point checked against the code: (1) true - `__kv_arena_protected` walked a
huge mprotect page by page under the arena's spin lock: the range calls
now walk the chunks the range meets (test: mprotect of 2^50 bytes returns
at once); (2) true - a failed re-protect still freed the page: now one
call per run, checked, and a page that fails stays out of circulation
(test at the region cap); (3) true - an objdump failure passed: checked,
and no system call found at all is a failure; (4) true in part - prefixed
forms, `sysenter` and `int $0x80` are found now, and docs/RUST.md says
it is a lint and what each does at run time (#GP, SIGSEGV); "global
symbols only" would refuse every program (musl's own static helpers make
system calls), so local names stay, written down as a gap of the lint;
(5) true - documented (a slow-seeding boot waits), and
`GRND_RANDOM | GRND_INSECURE` is EINVAL now, as Linux (muslhello);
(6) true - the RandomState check proved nothing: the KTEST compares a
fixed value's hash across two runs now; (7) recorded as K589; (8) true -
documented, and RUSTFLAGS is no longer glob-expanded (`set -f`); (9) the
tested version is recorded (`KV_RUST_TESTED`, a note when another runs)
and `build/rust/toolchain.txt` rebuilds the programs when rustc changes;
shipped programs pin with rust-toolchain.toml (Kovalen-apps, later);
(10) done - `make rust-check-test` refuses a stripped program, a PIE's
type, PT_INTERP and W+X; (11) true, pre-existing - MAP_FIXED over free
arena pages marked them after the kernel mapped: now before, under the
lock (tests: a page mapped over is never handed out again; MAP_FIXED over
the program's own arena pages for 2,000 rounds while another thread maps
small pages. A first version of that test mapped over a FREE page while
the other thread allocated - which the other thread can take before the
call, the program's own race - and failed on 4 CPUs for that reason). Tests for K586 and the review, 23 December 2026, in QEMU: the mm,
musl, Rust and memory set (`KTEST=memory,maptest,rust_,a_rust,musl,
system_calls_reject,running_out,commit_accounting,bad_accesses,
a_fault_under`, 97 tests) twice on 1 CPU: 193/194 (K590, mm_stress;
3/3 alone); twice on 4 CPUs: 191/194 (K590 again, and the first
version of the MAP_FIXED race test, both failures its own flaw, see
above); after that fix, `musl,rust_,a_rust,memory_on_touch` twice:
78/78 on 1 CPU and 78/78 on 4 CPUs. `make rust-check-test` passes. Not
run: the full `make test`, the Legion.

A second fresh review of d9f185d (K586), 23 December 2026; the kernel's
books it found right. Verdicts: (1) true - musl's start arguments
(struct start_args, then __clone's struct start) are written by the
creating thread below the TLS, outside the promised top when TLS and
thread data end near a page boundary: `top` now includes them with 64
bytes of alignment room, and pthread_create crashes at once if they
would fall below it (the check runs at every thread creation in every
test; a program whose TLS lands exactly on that boundary was not built).
(2) true - the coordinator's decision: only MAP_STACK means on-touch;
MAP_NORESERVE is ordinary memory promised whole (muslevents: a 1 GiB
MAP_NORESERVE mmap fails with ENOMEM, a 1 GiB MAP_STACK one maps). (3)
true - process 1 can't be killed, so a refused touch in its system
call's copy just fails the call: now said in fault.c and its log line
rate-limited (one per 10 s, with a count); not an assertion, since a
musl initk's thread stacks may be on-touch. Not tested (process 1 can't
be made to fault in a test). (4) true - the kill's first reason is kept:
`process_kill_because` sets `kill_exit_code` only if no kill is pending,
and a fault from ring 3 ends with a pending kill's code (test:
memory_on_touch_a_kill_keeps_its_first_reason, both orders). (5) true -
only a refused promise picks no victim; a promised page that then finds
no RAM goes the ordinary out-of-memory way (K94): abi/memory.h,
user_memory.h, fault.c, RUST.md and K586 corrected (d9f185d's commit
message says "never an OOM victim"; it can't be changed, pushed). New
tests as asked: a bystander program (outside the group, on-touch memory
of its own) runs while the victims are ended and must exit 0; ordinary
memory mapped over a partly touched on-touch mapping and the reverse;
touches racing DONT_NEED and unmaps; a program ending while four threads
touch; each with the machine's promised pages back to the start
(on_touch_test.c notes that these exact counts assume KTESTs run alone).
Tests after these fixes, in QEMU: the same mm, musl, Rust and memory set
(now 101 tests) twice on 1 CPU: 201/202, and twice on 4 CPUs: 201/202;
the one failure each time is K590 (mm_stress's one page more free, in
the second repetition only, right after a test whose program crashes).
A first 4-CPU run crashed the test kernel through K591 (fixed); the
first versions of the NORESERVE test asked for more than one mapping
(4 GiB) and one program (8x its limit) may have, and were corrected.

**Rust step 4, first half: windows (23 December 2026, wip/rust-winit;
docs/RUST.md section 8): done, not yet on the Legion.** Rust programs
open Kovalen windows through winit 0.30.13 and softbuffer 0.4.8, each
with a Kovalen back end (`user/rust/patches/`: new files and a small
patch, applied by `tools/fetch_rust_crates.sh` to the crates fetched from
crates.io by SHA-256; raw-window-handle 0.6.2 gains a Kovalen handle),
over a safe crate `kovalen-window` (`user/rust/lib/`) and a flat C
interface to the window client (`user/wm/wm_flat.c`, in the musl bridge).
winit picks it by `--cfg=kovalen`, which `kovalen-cargo` and
`kovalen-rustc` now pass. `rust_check_program.sh` takes the bridge as an
optional third argument (its functions make Kovalen's own system calls).
The test program `glowmoth` (an original game, plain winit + softbuffer
code; test images only) checks its rules and three golden pictures, then
hostile sizes and calls in a real window, then is played by the KTEST
`rust_window_game_plays_resizes_and_closes` (keys, pointer, click,
maximize, Alt+F4). Licences: winit Apache-2.0, the rest MIT and/or
Apache-2.0 (or Zlib); nothing GPL, LGPL, AGPL or MPL. glowmoth: 1,088,968
bytes shipped. Tests: the new KTEST with every Rust and musl-window test
(`KTEST=rust_,a_rust,musl_window REPEAT=2`, 17 tests twice in one boot) on
1 CPU 34/34 and on 4 CPUs 34/34; `make rust-check-test`. A screenshot of
the maximized game in its window was taken in the test (TEST_MONITOR,
docs/RUST.md 8.2). A fresh agent then reviewed 791484a; its seven
findings were checked and fixed, each with a test that fails without the
fix: closing the last window ended the event loop with "desktop gone"
(wm.h disconnects then; the flat wait now watches only the wake pipe with
no window open; the self-test closes its window inside the loop, opens a
new one and must end with 0), pixels were never checked on the screen
(F2 shows a position-coded picture the KTEST reads back from the
framebuffer), the cross-thread wake had no test (another thread sends 20
user events and a redraw request while the loop waits with no time
limit), the waiter could be starved by a thread calling the library
nonstop (it now polls once before letting go, and such a thread yields to
a pending waiter a bounded number of times; the self-test runs one during
play), the standalone wake pipe was never emptied (it is now),
`rust_check_program.sh` accepted any local name of the bridge (now only
globals by name, locals by name and size; `make rust-check-test` refuses
a raw call under a bridge helper's name), and the fetch script took
fuzzy patches and missed a deleted crate under a kept stamp (`-F0`; the
stamp is redone). Each fix was undone in a QEMU run to see the test fail: the no-window
wait (the loop ended with -EPIPE, no new window), the copy's offset (the
read-back named the first wrong pixel), the wake's pipe write (the loop
never woke: no ready file) and the rust-check case (the old script let
the call through) all failed as they should; undoing the starvation fix
did NOT fail the test, on 1 or 4 CPUs (K614). Tests after the fixes:
`KTEST=rust_,a_rust,musl_window REPEAT=2` on 1 CPU 34/34 and on 4 CPUs
34/34; `make rust-check-test`. The full `make test` did NOT run.
Open: K610 (egui, next), K611 (clipboard, drag and drop, IME), K612 (the
Legion), K613 (the test images fetch crates), K614 (the starvation test does not fail without its fix).

**Rust step 3, `wordcraft-cli` (23 December 2026, wip/rust-wordcraft;
docs/RUST.md section 9): done, not yet on the Legion.** WordCraft's
command line (github.com/storytold/wordcraft, commit c2505f8a, 0.22.0,
MIT OR Apache-2.0) built from its own sources **unchanged** - no patch,
no feature changed - with `tools/kovalen-cargo` on step 1's tools: 343
crates linked, 74 MB as shipped, passing `tools/rust_check_program.sh`
(no raw system call in 45 MB of code, `ring`'s C and assembly included).
Nothing in Kovalen's musl needed changing (so nothing in `user/musl` for
the merge with wip/rust-step1). Kernel: `PROGRAM_FILE_MAX` 16 to 128 MiB
(src/proc/process.h; pages are mapped from the page cache on first touch,
so the size costs nothing by itself). Build: `tools/fetch_wordcraft.sh`
(the source archive by SHA-256; `--crates`: `cargo fetch --locked`, the
lock file's checksums, into `build/wordcraft/cargo-home`),
`user/rust/wordcraft.mk` (`cargo rustc --locked --offline`, an 8 MiB main
stack at the final link only), `tools/rust_licence_check.py` (every
linked crate's licence at each build; anything not permissive stops it;
the list in `build/wordcraft/licences.txt`). First build about 17
minutes and 3 GB of disk. Tests: its own image `build/kovalen-wordcraft.iso`
(`make test-wordcraft`, part of `make test`; WORDCRAFT_PROGRAMS), because
boot files stay in RAM and 74 MB on every test image broke `rusttests
threads` on the 256 MiB test machine. 7 KTESTs (src/proc/wordcraft_test.c):
Markdown to .docx made by WordCraft itself, `text`, `info`/`inspect`, PDF
(header, xref, `%%EOF`, 6 pages as `info` counts), PNG of page 1 (A4,
596 x 842, the same BLAKE2b every run; saved to `build/golden/`),
broken files (empty, garbage, cut, a lying ZIP directory, damaged:
exit 1 with a message in about 0.3 s, never a hang or a crash), usage
errors. `make test-wordcraft REPEAT=2`: 1 CPU 14/14, 4 CPUs 14/14; on the
usual test image the seven say the program is not there and the Rust
tests pass (`rust_,a_rust,answers_version`, 15/15). Measured (QEMU, no
KVM, 1 CPU): start-up 150 ms, `text` 1.6 s, .docx to PDF 3.0 s (15 MiB
promised, 5 MiB in RAM), page to PNG 3.0 s (26 MiB, 14 MiB). Open: K620
(an MPL-2.0 crate: the owner decides before anything that ships links
it), K621 (the size), K622 (the permissive licences outside section 7's
list: the owner confirms), K623 (what is not tested), K624 (opening a
document takes 1.4 s). The full `make test` did NOT run.

**Rust apps moved to Kovalen-apps (24 December 2026, wip/rust-steps;
owner's decision; docs/RUST.md section 10).** `glowmoth` and
`wordcraft-cli` are no longer in this repository or on any of its images:
they are apps of Kovalen-apps (`glowmoth/`, `wordcraft/`), built against
`make app-sdk` and installed as `.kapp` files like every other app. Kept
here: the Rust support any program needs (the wrappers, the env, the
check, the musl patch, K586, `user/wm/wm_flat`, the kovalen-window crate,
the winit/softbuffer/raw-window-handle patches and their fetch script)
and the test programs rusthello and rusttests (test images only). Gone:
`user/rust/glowmoth`, `user/rust/wordcraft.mk`, `tools/fetch_wordcraft.sh`
(now Kovalen-apps' `wordcraft/fetch_wordcraft.sh`), WORDCRAFT_PROGRAMS,
the WordCraft test image and `make test-wordcraft` (and its place in
`make test`). The SDK now names what a Rust app needs
(`KOVALEN_RUST_LICENCES`, `KOVALEN_MUSL_LIBC`, `KOVALEN_MUSL_BRIDGE_LIB`,
`KOVALEN_MUSL_BRIDGE`, `KOVALEN_RUST_CRATES`, `KOVALEN_RUST_WINDOW_CRATE`;
`make rust-sdk` makes the patched crates and the bridge, apart from
app-sdk so an app without Rust fetches nothing; docs/APPS-SDK.md).
`tools/rust_licence_check.py` grew what a package needs: `--notices DIR`
(every linked crate with its licence, authors and the licence texts of
its source, each text once), `--accept CRATE=LICENCE` (an MPL-2.0 crate
now fails the build unless the owner accepted that crate; an acceptance
that no crate needs is refused), and cargo run through kovalen-cargo, so
`cfg(kovalen)` and `rustix_use_libc` decide the target-specific crates
(the old list named winit's X11/Wayland crates for glowmoth, none of
which is linked, and missed `errno` in wordcraft-cli); its own test is in
`make rust-check-test` (tests/rust/licence_check_test.py). The KTESTs
moved to the app-package path: `rust_window_game_plays_resizes_and_closes`
and the seven `wordcraft_cli_*` install the package from the test disk
(test/app_install.h), run the program by its name and uninstall it; with
no package (no TEST_KAPPS) they say so and pass, but asked for by name
(`ktest=wordcraft...`) a missing wordcraft.kapp fails them. glowmoth
gained `--selftest --unattended` (everything that needs no one at the
keys) for its app.conf's selftest line; wordcraft-cli's is `info` of a
Markdown file (the line may hold 64 bytes). `PROGRAM_FILE_MAX` stays 128
MiB: it holds for installed apps too, and wordcraft-cli is 74 MB.
Sizes: glowmoth.kapp 502,243 bytes (glowmoth 1,089,080 installed);
wordcraft.kapp 27,977,940 bytes, 73,595,864 for the program installed
(the package's licence notices 1.3 MB). Installing wordcraft.kapp (QEMU
without KVM, 1 CPU) takes 5.7-6.5 s; its first start after the install
hashes the whole app (the hash rule): `--version` 1.16-1.18 s against
0.16-0.17 s for the next start, which the verdict cache answers - about
1.0 s once per install and per boot (K621). Tests: in QEMU without KVM: Kovalen-apps' `make test-glowmoth REPEAT=2`
(the app runner with the unattended selftest, then the KTEST, which
installs the package and plays) 4/4 and 2/2 on 1 CPU, 4/4 and 2/2 on 4
CPUs; `make test-wordcraft REPEAT=2` 4/4 and 14/14 on 1 CPU, 4/4 and
14/14 on 4 CPUs; here `KTEST=rust_,a_rust,musl,memory_on_touch,
musl_window,app_packages REPEAT=2` 92/92 on 1 CPU and 92/92 on 4 CPUs
(the app tests saying there is no package), after one fix: twice in four
1-CPU runs before it, `memory_on_touch_a_refused_touch_ends_only_that_
program` found 1-2 kernel heap objects fewer at its end - its two
out-of-memory reports go to the log keeper, which writes the system
disk, and the app package tests before it had read the host disk, so a
disk cache block left; it now compares apart from the block cache, as
proc_test.c does (K375), and prints the counts if the heap differs (not
seen again in three 1-CPU runs and one 4-CPU run of the set); `make
host-tests` and `make rust-check-test` pass; Kovalen-apps' `make video`
and `make tetris` still build. The release image (unsigned, `make
release`) has the same 211 files as `Development`'s (99e88b8), none of
them a Rust program: 50,485,248 bytes against 50,415,616 (+68 KiB: the
kernel +61,776 bytes - K586's on-touch stacks, the Rust KTESTs and
benchmarks it carries - and muslwindow and kui-lua +4.2 KB each,
the musl programs about 120 bytes each). Not run: the full `make test`,
the Legion.
Open: K621 (size, and now the first start's hash), K625 (Kovalen's own
`make test` no longer runs a Rust window program).

**Groundwork for Rust apps (24 December 2026, wip/rust-ground): what egui
and WordCraft need from Kovalen before they are ported.**
A program's windows: the limit was 8 per program
(`WM_WINDOWS_PER_PROGRAM`), with no reason on record (the history before
af7a846 is squashed). What a window costs is the desktop's: its buffer
(width x height x 4 bytes, twice for a flipped window) is shared memory
the desktop makes and maps, plus a slot in the desktop's table (now 128,
`MAX_WINDOWS`, from 48) and one in the program's library. A count alone
either stops a document editor at 8 or lets one program take hundreds
of megabytes of the desktop's memory. Now: 32 windows per program, and
their buffers together at most `WM_PROGRAM_SCREENS` (8) screens - the old
worst case, 8 full-screen windows. A new window over the budget is
refused with -EDQUOT (and the desktop logs it once per program: who, how
much); a program's own WM_SET_SIZE or WM_FULLSCREEN over it is not
carried out; what the person does to a frame is never refused. The app
interface lock lets this limit only grow (`tools/app_interface.py`
GROWS, docs/APPS-SDK.md section 1: old apps' wm.c keeps its own table of
8 and refuses the 9th itself). Tested by `wmtest raw` (KTEST
`desktop_serves_windows_and_survives_bad_programs`): 32 then -EMFILE,
big flipped windows until -EDQUOT within the budget (4 of the biggest
the 1280 x 800 test screen allows), a grow and full screen over it ignored, a grow
after a close carried out.
A fresh security review (24 December 2026) found five points, each
checked against the code: (1) true - nothing kept the desktop's table
for its own windows, so four programs of 32 could stop the file chooser,
the root dialog and the desktop's dialogs from opening. Now 8 of the
128 slots (`WINDOWS_RESERVED`) are only for the desktop's and the
portal's windows; a program's window past the rest is -ENFILE (KTEST
`desktop_keeps_window_slots_for_the_file_chooser`: four `wmtest fill`
programs get 120 between them, then the chooser opens and is cancelled).
The owner chose (25 December 2026, K704 option a) a second budget per
account: every program of one uid shares `WM_ACCOUNT_SCREENS` (12)
screens beside each program's own 8 - one program at its full 8 and
room for the account's other apps, instead of 24 x 8 for one account.
The uid is the kernel's (`process_details` when the program says hello),
counted live from the window table like the program's budget; the
desktop's and the portal's windows count against no account. A refusal
is -EDQUOT, logged once per account. KTEST
`desktop_window_budget_is_shared_by_an_account`: two programs of one
ordinary account (`wmtest fill-big`), the second refused at the
account's budget sooner than its own; a root program still gets as
many as the first. The owner also confirmed (25 December 2026) that
`WM_WINDOWS_PER_PROGRAM` may grow from 8 to 32 in the frozen app
interface (`tools/app_interface.py` GROWS).
(3) true - a resize's new buffer is made while the shown one stays
mapped, but the budget counted only the new one; now it counts the
larger of the shown and a pending buffer beside the new one, and a
request no bigger than the window is always carried out (a shrink after
the person maximized it; `wmtest raw` step 11 checks the grow between
the two rules). (5) true - the zero-width and invisible characters
(U+00AD, U+180E, U+200B-U+200D, U+2060-U+2064, U+FEFF) passed into
thread names and the program log; now '?' (`a_program_log_line_is_one_safe_line`,
threadtest). (2) true but harmless - `__kovalen_fd_adopt` asked whether
a handle was named before resolving 0-2, but fd.c's constructor resolves
them before main, so a chooser's answer can't come first; resolved first
now anyway (no test can fail without it: the constructor always runs).
(4) true but harmless today - wm_flat kept pointers into wm.c's drag
and chooser slots, which newer messages can free during any call that
waits for an answer; the one caller in the tree (kovalen-window) copies
them before any other call, but wm_flat.h is a public interface: it now
keeps its own copy until the next `kvw_wait` (-ENOMEM if it can't). No
test makes the freeing happen on demand (it needs a drag or answer to
arrive inside another call); `rust_window_crate_...` runs the paths.
K587 (closed): Rust's `std::env::current_exe` works - Kovalen's musl
answers `readlink("/proc/self/exe")` with the path the kernel gave the
program (`AT_EXECFN`), no `/proc` - and so std's backtraces name the
program's functions. Thread names reach the kernel: `SYS_THREAD` gained
`THREAD_SET_NAME` / `THREAD_GET_NAME` (abi/thread.h; only threads of the
caller's own program, -ESRCH otherwise; 31 bytes; the name kept as
people read it, controls as '?'), and musl's `prctl(PR_SET_NAME)` and
`pthread_{set,get}name_np` use them (docs/MUSL.md section 4.5). Crash
reports and the kernel's thread lists show them. Tests: threadtest's
thread-name checks (refusals included), the new KTEST
`rust_finds_its_own_file_and_names_its_threads` (reads the names in the
kernel's own list while the Rust program waits). Open: K700 (Task
Manager has no thread view).
K611 (closed) and the system's own dialogs and choices: the flat window
interface is version 3 (`user/wm/wm_flat.h`): drag and drop (events,
answers, a drag of the program's own), the system file chooser (Open,
Save with its commit, Folder; the chosen file comes as a descriptor the
musl layer adopts, `__kovalen_fd_adopt`, docs/MUSL.md section 4.5; root
work stays out), every system-wide choice (`kvw_choices`, struct sized
by the caller so it can grow), the clipboard (text, files, BMP pictures;
any thread) and the last event's paths copied out one at a time. The
kovalen-window crate follows (events stay `Copy`; `drag_paths`,
`chooser`, `clipboard`, `choices`, errors naming the window limits), and
winit's back end gives `HoveredFile` / `DroppedFile` /
`HoveredFileCancelled` (answering "copy" where the source allows it,
since winit can't refuse or ask for a move); `ScaleFactorChanged` and
`ThemeChanged` were there already. Kovalen has no input method (K701).
K625 (closed): Kovalen's own test image has a Rust window program again,
`rustwindow` (kovalen-window alone, no crate fetched: rust.mk fetches the
patched crates only for a crate that names them), run by the KTEST
`rust_window_crate_clipboard_limit_drags_and_chooser_work` on a real
desktop: the clipboard, the choices, 32 windows and the refusal, two
drags between its own windows (dropped as a copy; cancelled with Esc),
Open, Save and Cancel in the chooser with this test's keys. No new
parser of outside data, so no new fuzzer: a drag's paths are checked by
the desktop and wm.c (`wm_drag_paths_check`), the clipboard's contents
read by clipboard.c, and the flat layer only copies what they give.
Open: K701-K703.

**The microphone and the Recorder (24 December 2026, wip/mic-recorder;
owner's decision; docs/AUDIO.md): done in QEMU, not yet on the Legion.**
Stage 0: `audio report` (root) lists every codec's input pins with their
configuration, ADCs and the path from each input, which input records,
the controller, whether a DSP (Intel SST/SOF) is there, ACPI NHLT's
digital microphone arrays, and a Verdict: whether the built-in
microphone is reachable through HD Audio or sits on the DSP (then the
headset jack is the target, K660). Stage 1: HD Audio capture (the first
input stream, its own ring and BDL, the input path's pin bias, boost,
amplifiers and selectors, jack presence every 500 ms, a stalled or
faulting stream restarted once then marked broken, never a wait without
a time-out), capture streams as kernel objects (48 kHz 16-bit mono or
stereo, 8 in all and 2 per program, the peak for a meter), and the
person's control: per program and account the first use asks in the
system's window (`portalk mic`, armed as K486), the answer kept in the
security store, Settings > Privacy & Security > Microphone (global
mute, the apps with Turn off and Forget; person-only), the desktop's
indicator with Stop, every refusal naming its rule, and agents never
recording (no SYS_AUDIO in their lot). The `audio` command (state,
report, mute, apps, deny/forget, stop). SYS_AUDIO ops 15-27 appended
(`AUDIO_OP_COUNT` stays 15 for the frozen interface; `AUDIO_OP_END`).
QEMU's microphone is fed a 1 kHz tone through an ALSA file PCM over a
FIFO (tests/mic-tone.py) and recorded by
`microphone_records_the_tone_fed_to_qemu`. Stage 2: the Recorder
(`user/programs/recorder`, Start menu): record, pause, stop with a level
meter and the time, the recordings in ~/Recordings (safe save), play with
a position slider, rename, delete (asks), Save as and Open through the
system chooser; a strict WAV reader with a host test and a fuzzer
(`make fuzz-wav`); `--selftest` with a fake microphone and speaker and
five golden pictures; Record, Rename and Delete person-only.
Bugs the new tests found and fixed: a capture start handed over the
whole stale input ring at once (LPIB less the FIFO taken round the ring
before LPIB passed the FIFO; `capture_records_reads_and_stops_the_input_
when_closed` read 1/3 s in 0 ms), a 0 byte inside the microphone store
cut a subject short, `path:` subjects need not have been absolute and
`app:`/`bin:` names could hold '/'. The QEMU test machine now has two
codecs when the tone is fed (playing on the timer-paced "none" back end,
recording from ALSA paced by `in.buffer-length`; ALSA's null device took
sound as fast as it came and broke the playing clock tests).
Tests (QEMU without KVM, the combined branch): `make test-one REPEAT=2
KTEST=hda_,capture_,mic_,microphone_,audio_,musl_audio,the_audio_command,
portalk,the_file_chooser,the_recorder,desktop_shell,the_settings_app`
124/124 on 1 CPU and 124/124 on 4 CPUs; `make host-tests` (the WAV
reader 3353 checks under ASan/UBSan); `make fuzz-wav-quick` 1.7 million
runs, no crash. The launcher's golden pictures changed for the new
Recorder entry (six hashes in shellscene.c, looked at). Not run: the
full `make test`, the Legion (K668).
A fresh agent's security review of 9fae86e/4c12bc4, every point checked
against the code and fixed with a test that would have caught it:
un-muting, forgetting and denying another program were open to any
program of the person's account (the volume rule): now the person's own
(Settings or portalk of the boot image, the desktop's, as the person;
`mic_person_program`), every un-mute/forget/deny in the security log
(new SECURITY_EVENT_MICROPHONE), muting and a program denying itself
open to all, the microphone ops refusing agents again (-EACCES);
per-account shares of the answers (16) and the questions (2), denying
only what was asked about, the store's writes paced to one a second by
a thread (K669); an ask budget per account (3 unanswered in a row, then
every subject waits, doubling) so copying a program to new paths gives
no fresh prompts, quiet times kept per account so cycling subjects
pushes out nothing; the indicator kept 3 s after a stream ends (kernel
`recent` list, streams = 0; the pill holds too) so a sub-second
recording is seen; a program an app started counts as itself, not as
the app (`net_app_own`); the answer bound to the portalk the desktop
named for the question (new AUDIO_MIC_SHOW, op 28) and the window's
headline and the pill naming the verified subject, not argv[0]
(K670); stopped streams off the limits; a waiting read looks every
second and breaks the streams when the input is gone or no pump came
for 3 s; the mute test compares the tone before muting, an open/revoke
race test on threads, and tests that need a microphone say SKIPPED (and
fail when a tone was fed). docs/AUDIO.md says root records without a
question, seen only on the indicator. Tests: the targeted set (split in
two runs: the kernel keeps 160 characters of `ktest=`) twice on 1 CPU
160/160 and twice on 4 CPUs 159/160 - the one failure is
`kprintf_capture_keeps_one_owner_while_every_cpu_races_for_it`, which
fails 3/3 on 4 CPUs on 4c12bc4 too (K671); `make host-tests`; `make
fuzz-wav-quick` 1.76 million runs, no crash. The question window's two
golden pictures changed (the headline; looked at).
Open: K660-K671.


**The camera and the Camera app (24 December 2026, wip/camera, built on
wip/mic-recorder; owner's request: "an app that can turn on or off my
laptop camera. No recording for the moment"; docs/CAMERA.md): done in
QEMU on a made-up webcam, not yet on the Legion.** `camera report`
(root) lists every USB video device, its units, the privacy shutter,
streaming interfaces, alternate settings, endpoints, formats, sizes and
rates, descriptor problems, what Kovalen would show and a Verdict line;
the owner runs it on the Legion first (K694). xHCI isochronous IN
(one page per interval, K692; missed service, overruns and transaction
errors survived; stalls and floods given up; stop = Stop Endpoint,
SET_INTERFACE 0 so the light goes off, drop). The UVC driver
(uvc_parse.c, pure and fuzzed; uvc.c): probe/commit, YUY2/NV12 up to
1280x720 at 15+ fps when the bus has room, else MJPEG; pictures written
straight into the reader's read-only shared memory, three slots, damaged
pictures never given. SYS_CAMERA (97): agents refused on every op, the
person's answer per program (security/device_access.c, the microphone's
rules made generic and shared), the camera switch (damaged reads as
off), person-only changes in the security log, root-only report.
User side: portalk's "Let PROGRAM use the camera?" window, the camera
pill beside the microphone's with Stop, Settings > Privacy & Security >
Camera, and the Camera app on kui (one On/Off button, the live picture
scaled with its aspect kept, a status line with device, size, format and
measured fps, a plain message for every refusal; turning on is
person-only, an agent can read the state but never gets the picture).
The JPEG decoder gained the standard Huffman tables Motion JPEG leaves
out. No photos or videos (K690). Tests: KTESTs for the parser, the
probe, the assembler, the whole stream through the pretend controller
(a_usb_camera_streams_through_the_controller_and_turns_off), the
privacy store and switch, the agents' lot, the camera command and the
app's selftest with 7 golden images (off, on, light, high contrast,
150%, no camera, denied) and portalk's camera question golden.
`make test-one REPEAT=2`, 1 CPU: the camera, microphone, xHCI, desktop,
Settings, file chooser and picture sets 112/116 at first (four failures
in the new tests: two test mistakes, a missing message size, a wrong
words check; fixed), then 158/158 (camera, camera_, agents, sysmon,
driver list, every command's selftest). 4 CPUs, REPEAT=2: 111/112, the
one failure `kprintf_capture_keeps_one_owner_while_every_cpu_races_for_it`
(the known K671, caught by the `capture_` prefix; not camera code). make host-tests
passed; the uvc fuzzer ran 43.7 million inputs with no crash. Not run:
the full make test (with the microphone, before the merge), the Legion.
A fresh independent review of c4304e0..d2cdd2f (24 December 2026), each
point checked against the code: (1) true, HIGH: a STOP, the switch or a
revoke took a reference to a stream whose last handle was being
destroyed (kobject_get at 0, a panic); fixed with kobject_try_get.
(2) true: a failed stream kept streaming (light on, not listed) until
its program called; the camera's own thread now stops it at once and it
stays listed until then; a broken camera's USB 2 port is turned off.
(3) true: an unreadable switch left the camera on; now off, said so
(CAMERA_SWITCH_UNREAD), read again each call. (4) true: the long
configuration descriptor's one Data TRB could cross 64 KiB; double room,
xhci_dma_window, and control_into asserts it. (5) true, minor: one
shutter read at a time. (6) by design, K698. Tests (each but (4)'s pure
one also run against the unfixed code: the race panicked in kobject_get,
the shutter read twice, the failed stream never stopped, the switch read
as on): make test-one REPEAT=2 of xhci_, camera_, uvc_, capture_, mic_,
agent_calls, Settings, desktop dialogs and shell, file chooser and
Recorder: 1 CPU 116/116; 4 CPUs 115/116, the one failure the known K671
kprintf race; make host-tests; the uvc fuzzer 11.3 million more runs.
Open: K690-K699.
**The camera on the Legion (owner, 24 December 2026, ISO of Helium-841;
wip/camera-fix).** The camera (04f2:b725, high speed, UVC 1.10; YUY2
640x480 at 30 fps, setting 7 = 1020x3 bytes a microframe) didn't start:
the log said "the stream's endpoint failed (code 5)", then "it refused
alternate setting 0 (code 256)", then the IOMMU blocked a read by the
USB controller at 0x9b42000, the controller reported a Host System
Error, its reset took the system's USB stick (crypt0) with it, and the
system volume went read-only (Settings couldn't save). Three bugs, all
fixed in xhci.c (CAMERAS, STOPPING, STREAM PAGES) with tests:
(1) the stop freed what the controller could reach: `video_stop`
accepted a Context State Error from Stop Endpoint without reading the
endpoint's state (a host may answer so with the endpoint still running:
Linux's xhci_handle_cmd_stop_ep reads the state and stops it again), sent SET_INTERFACE 0 before
the drop, and freed the ring and 64 buffers right after the drop - the
blocked read (at a page start, as a ring's first TRB is) came 1 ms
after that free; which page it was can't be told from the log. Now the state must read Stopped, Halted or Error (Stop again, up
to 4 times), the drop must succeed, SET_INTERFACE 0 comes last, and the
stream's pages belong to the device until its slot is disabled (reused
by the next start; kept for good if the endpoint can't be stopped), so
nothing a camera endpoint ever had is unmapped while the slot lives.
(2) code 5 is the TRB Error (xHCI table 6-90; USB Transaction Error is
4), which leaves the endpoint in its Error state (xHCI 4.8.3); it ended
the stream. Now it, and any error that leaves the endpoint Halted or in
Error, is started again by the controller's thread (Reset Endpoint if
halted, Set TR Dequeue past all, every transfer queued afresh), three
times in ten seconds at most; per-interval errors (transaction, babble,
data buffer, overruns, missed service) only lose their interval, and an
error flood ends the stream only when bad intervals outnumber good ones
(more than 1000 in a second). Code 256 is ours: no answer within 1 s
(CC_TIMEOUT); SET_INTERFACE 0 is now tried twice, then reported, and
can't harm the controller any more since the endpoint is dropped first.
(3) why the controller refused a TRB is not known yet (K715): the
endpoint context and the Isoch TRB match the xHCI rules and Linux's
xhci-mem.c/xhci-ring.c for a high-bandwidth high speed endpoint (Max
Packet 1020, Max Burst 2, Mult 0, Max ESIT Payload 3060, Interval 0;
SIA, TBC 0, TLBPC 2, ISP, IOC, BEI on 7 of 8 as Linux's AVOID_BEI for
Intel hosts; one page per TD, no 64 KiB crossing; the camera's 3060
bytes fit high speed's microframe budget). `camera report` now shows the
last stream's counts by completion code, restarts, the first refused TRB
word for word with the endpoint's state, Stop retries and refused
SET_INTERFACE 0 - the owner's next report says what the controller
does. Tests: KTESTs
`a_usb_camera_stream_goes_on_after_transfer_errors_and_a_trb_error` and
`a_usb_camera_stop_never_frees_what_the_controller_can_reach` (the
pretend controller now sets endpoint states as Configure Endpoint, Set
TR Dequeue and a scripted "context state while running" Stop do).
`make test-one KTEST=xhci,camera,uvc REPEAT=2` (25 tests, twice each):
plain 50/50 (three runs); behind the IOMMU (TEST_IOMMU=1) first 49/50
twice - `a_closing_camera_stream_races_the_switch_and_stop_safely`
closed about 300 streams in its 10 s without meeting a stream being
destroyed (a timing test: the stop no longer frees 65 pages, so its
window is shorter); its limit is 30 s now, then 50/50 behind the IOMMU
and 50/50 plain, no IOMMU fault logged. Not run: the full make test, the
uvc fuzzer (uvc_parse.c untouched), the Legion.
Not touched here: the USB stick's recovery after a controller reset
(wip/usb-recover). Open: K715, K716.
A fresh independent review of wip/camera-fix (24 December 2026) found
nothing freed early, and five points, each checked against the code and
xHCI: (1) true: a TRB Error naming the Link TRB (slot 255) or no TRB was
taken for a stale event and ignored - not counted, no TRB kept, no
restart, so the picture would just stop with the endpoint in Error. Now
an unmatched event that is a TRB Error, or finds the endpoint Halted or
in Error, restarts the stream, and the TRB is kept from anywhere in the
ring page (the report says "ring slot 255 (the Link TRB)"). Our Link TRB
follows xHCI 4.11.5.1/6.4.4.1 (no Chain bit is needed: no TD spans it;
Linux chains isochronous Link TRBs only for AMD 0.96 hosts), so it stays
one suspect for K715, no more. (2) true: the endpoint's state may be
written back after its event; a halted endpoint ignores doorbells. Now
the controller's thread checks a stream silent for 200 ms and restarts
it if it reads Halted or Error (counted: "found halted with no event").
(3) true: the refused TRB's buffer or ring address (physical) went into
the log; only its page offset is kept now. (4) true: a failed start
cleared the last stream's counts; they are cleared only once Configure
Endpoint succeeded. (5) true but harmless: usbv_stream_stats waits for
the controller's lock, which a disk command may hold for long - but the
same report reads the privacy shutter with a control transfer under
that lock anyway, and it is a root-only diagnostic; left as it is. Test:
KTEST `a_usb_camera_restarts_after_a_link_trb_error_or_a_silent_halt`
(on the code before it can't pass: the unmatched TRB Error returned
early, nothing noticed the silent halt, the failed start wiped the
counts - by reading, the old code was not run with it). `make test-one
KTEST=xhci,camera,uvc REPEAT=2`: plain 52/52, behind the IOMMU 52/52.
**The Virtual Keyboard (25 December 2026, wip/vkeyboard; docs/
VKEYBOARD.md).** An on-screen keyboard like Windows', in Kovalen's look:
the owner chose design A (the full keyboard) with a Dock button. The app
(`user/programs/vkeyboard`, kui) draws every key with its own painter
(main block, function keys, the navigation cluster and arrows, the
number pad behind its toggle), has sticky keys (one click holds a
modifier for the next key, a double click keeps it), a docked layout
along the bottom of the screen (picture C, no suggestions), resizing
with the keys keeping their shape, hover to type with its time, key
repeat with the person's delay and rate, labels from the active layout
(the kernel's keymap, now in the user library, with `keymap_level` and
`keymap_keypad_decimal` added), "Types into WINDOW" or "Keys off:
REASON", kept settings, the theme, high contrast and text size, and a
meaning tree with every key's honest state; every key is person-only.
In the Applications menu (with its icon) and Settings > Accessibility >
Typing. The desktop (`desktop/vkeys.c`): `WM_FLAG_NO_FOCUS` windows
(raised, never focused), `WM_KEY_SEND` typed into the active window with
the desktop's own keymap and marked `WM_INPUT_FROM_KEYBOARD` (the longer
`wm_ev_input_from`, so app interface version 1 holds), `WM_DOCK` (the
work area shrinks; given back on close or death), `WM_KEYBOARD_START`,
`WM_EV_KEY_TARGET`; the gate's six rules (wm/protocol.h): only the
system's /bin/vkeyboard the desktop started, as the logged-in person,
not root or an agent (`PROCESS_DETAIL_AGENT`, new), through its own
shown no-focus window, the person's real pointer on it, a program's
window as the target (never the desktop's, a system window, the root
dialog or a locked screen), and a rate limit; held keys let go on every
refusal and target change. kui 1.8: `kui_keyboard_window`,
`kui_key_send`, `kui_dock`, `kui_resize` and their headless readers.
Tests: `vkeyboard --selftest` (205 checks: geometry at 20 sizes, clicks,
sticky and locked modifiers, Shift and Caps labels, hover and repeat
timing, dock, number pad, settings, the meaning tree, agents refused,
7 golden images); `make vkeyboard-host-test` (240592 checks: geometry,
hit-testing, labels of every layout, the key engine); kui_core_test's
`test_keyboard_asks`; KTESTs
`desktop_types_the_virtual_keyboards_keys_and_refuses_everyone_else`
(a click on the docked space bar types into a test window that keeps
the focus; a stranger and an agent refused; nothing typed while the
desktop's Run box or the root dialog has the keys; the dock given back
when the keyboard is killed), `process_details_say_which_processes_run_for_an_agent`,
`keymap_levels_give_each_keys_printed_characters`; the Applications
menu's and Settings' pictures changed by the new entry only (looked at;
hashes updated). Run: `make test-one REPEAT=2` of every desktop_ test, Settings, the keyboard's, the agent flag and keymap tests 62/62, then again after the last fixes (the keyboard's, the shell scene, Settings, the window protocol) 18/18; `make host-tests` passed (the generated C# binding regenerated for kui 1.8; rebased on wip/int-842, whose kui 1.7 came first). Not run: the full make test (it goes in the combined run); the Legion (K787).
**Fresh security review of da97fe4 (25 December 2026; no memory bugs, no
way to take the keyboard's role), each claim checked against the code:**
(1) true - a window of root's or another account's (`sudo files`, `su`)
got the person's on-screen keys: `target_now` now refuses it,
`WM_KEYS_OTHER_ACCOUNT`; (2) true - `WM_KEYBOARD_START` was taken from
anyone and raised the keyboard at once (a click could land on a key the
person didn't aim at): it is now taken only from the person's own
program (not root, a root task, another account or an agent) that owns
the window with the keys, within `WM_KEYBOARD_ASK_MS` (2 s) of the
person's real key or button press, one per `WM_KEYBOARD_START_GAP_MS`
(1 s), refusals logged with the rule; Settings' Typing card is
person-only; and every key within `WM_KEYS_SETTLE_MS` (500 ms) of the
keyboard being shown, raised, moved, docked or uncovered is refused
(`WM_KEYS_JUST_SHOWN`, watched on every key and every batch, whatever
caused the change); (3) true - hover to type came on from the settings
file any program can write: option "confirm in the keyboard" chosen -
a saved "on" is only offered ("Hover to type?" in the strip), turned on
only by the person's click there or on the Options switch (both
person-only), and "Hover to type is on" is always in the strip and the
status while on; (4) true - any program could open a
`WM_FLAG_NO_FOCUS` window (a fake keyboard): nothing else needs it, so
`on_create` refuses it (-EPERM) to all but the genuine keyboard; no
debt row needed; (5) all true - a minimized docked keyboard kept its
strip (`vkeys_dock_height` checks `minimized`, the layout follows);
Run, a program icon and the menu started /bin/vkeyboard directly,
around the start's rules (the code fixed: every desktop launch of it
goes through `vkeys_keyboard_start`, the doc names Run); after the 8 s
patience every ask could start another keyboard (now none while the one
started before still runs without its window, -EBUSY). Tests added: the
KTEST starts from a background program, an agent and root (none taken),
a key within the settle time refused then typed, minimize/restore of the
dock, a stranger refused a no-focus window, a root-owned target that
gets nothing; `vkeyboard --selftest` `test_hover_needs_the_person`.
Rebased on wip/int-842: kui's keyboard additions are 1.8 (int-842's
1.7 came first), `PROCESS_DETAIL_AGENT` is bit 7 (K539's root task
took bit 6), the built-in table moved to user/lib/app_catalog.c (the
Virtual Keyboard entry with `own` "vkeyboard").
Open: K780-K789.
Why not Linux compatibility: downloaded Linux desktop apps also need
glibc's dynamic linker, an X11 or Wayland server and OpenGL/Vulkan
drivers, so they would be rebuilt from source anyway; a Linux system
call layer is open-ended work and would bend the kernel and its
security model toward Linux. That stays a separate goal (existing
command-line software) for later, if ever wanted.

**The Magnifier (25 December 2026, wip/magnifier; docs/MAGNIFIER.md).**
The owner asked for a simple magnifier: a lens around the pointer with
its width, height and zoom (1x-32x) as settings, an on/off switch, and a
thin outline in the system's accent colour; of the pictures they chose
the 2 px outline with the zoom label. The desktop draws the lens itself
from the frame it composes (`user/programs/desktop/magnify.c`, the pure
part `lens.c`), so no program reads the screen: the app
(`user/programs/magnifier`, kui) sends only on/off, size and zoom
(`WM_MAGNIFY` 36 / `WM_EV_MAGNIFIER` 134, `wm_magnify()`, kui 1.9
`kui_magnifier` / `kui_magnify`). Only the system's /bin/magnifier the
desktop started, run by the person (not root, not an agent), is
listened to - the Virtual Keyboard's rules 1 and 2; the lens goes when
that program ends, and Super+Esc takes it away at once. The lens is
redrawn only when the pointer moves or something under it changes; the
pointer goes over it. In the app, turning the lens on is person-only;
off and the sizes are open to agents, every control is named with its
value. Tests: `magnifier --selftest` with six golden images, the host
check `lens-host-test` (sanitizers), and the KTEST
`desktop_shows_the_magnifiers_lens_and_refuses_everyone_else`, which
reads the real framebuffer. The shell scene's six launcher pictures
changed (the Applications menu lists the Magnifier; checked by eye).
Tests on 4d57c5b+: the magnifier KTESTs 6/6 (twice), the desktop,
keyboard, Settings and frames tests 35/36 with the launcher hashes the
only failure, then the shell scene 2/2 with the new hashes;
`make host-tests` passed. Not yet: the full `make test`, the Legion,
and a fresh agent's review (the owner asked for this one to be done
without other agents; the gate is the keyboard's, already reviewed).
Open: K790-K794.

**Snip (25 December 2026, wip/magnifier; docs/SNIP.md).** The owner
asked for a simple snipping tool like Windows 11's, nothing fancy; of
the design pictures they chose snip, copy and save only (no pen, no
crop). The desktop takes the picture (`user/programs/desktop/snip.c`):
WM_SNIP (37) from the system's /bin/snip the desktop started, run by
the person (the Magnifier's rules 1 and 2), after its delay (0/3/5/10
s) freezes the scene once more without the pointer and without Snip's
own windows, dims it, and shows a small bar (rectangle, window, whole
screen, X) and a hint; all input is the capture's; a drag, a click on a
window or a click for the screen takes it, Esc / X / a lock / the root
dialog end it with nothing taken. The chosen part goes to Snip alone as
READ-only shared memory with WM_EV_SNIP (135; `wm_snip()`, kui 1.9
`kui_snipper` / `kui_snip`, KUI_WHAT_SNIP 34). Super+Shift+S starts
`snip --new`, or summons the running Snip. The app
(`user/programs/snip`, kui): New (person-only), the way and the delay
(segmented), Copy (a BMP on the clipboard, done at once after a snip)
and Save (a PNG through the system's Save dialog; the PNG writer is
miniz's, already vendored: `png_write_xrgb`, user/lib/kondensar/kz_png.c).
Tests: `snip --selftest` (86 checks, five golden images: the copy's
BMP and the PNG decoded back to the same pixels, agents refused New, a
faked desktop answer ignored), and the KTEST
`desktop_lets_the_person_snip_and_refuses_everyone_else`: strangers and
agents refused, the real screen dimmed to half, Esc taking nothing,
the key summoning the running Snip with its window left out of the
picture, a dragged 201 x 101 rectangle arriving on the clipboard byte
for byte the right size, and the capture ending with Snip. Both passed
twice, with the Magnifier's tests. The shell scene's six launcher
pictures changed again (Snip in the menu; checked by eye). Then the
desktop, keyboard, Settings, frames, wmtest, Snip and Magnifier tests
56/56 and `make host-tests` passed. Not yet: the
full `make test`, the Legion, a fresh agent's review (the owner asked
for no other agents). Open: K796-K798 (K795, the clipboard limit, fixed the same day: 64 MB per item).
The owner booted the signed ISO (e68e54d) on the Legion: Snip's three
ways with the touchpad and a mouse, a whole-screen snip pasted into
Paint, Save as PNG, the Magnifier and Super+Esc, the Virtual Keyboard
and a big file copied in Files all work. One finding: Snip refused on
the root account's own desktop - the shared rule 2 of the three tools
said "not root", meant for a `sudo` program on a person's desktop. The
owner chose: all three work on root's own desktop. The rule is now "the
desktop's own account, not an agent" (and the keyboard's typing rule
"a window of the desktop's own account"), so root's programs on a
person's desktop, other accounts and agents stay refused. KTEST
`desktop_lets_root_snip_on_roots_own_desktop`.

**Shortcuts (25 December 2026, wip/shortcuts; docs/SHORTCUTS.md).** The
owner found the gap ("I just now wanted to create a shortcut for a
folder on desktop... or a video") and chose shortcut files (not
symbolic links, which only ext4 has), the mark "A" (a white rounded
tile with an accent arrow, bottom left) and the target's own name
("Projects (2)" when taken). `NAME.kshortcut` holds two lines ("Kovalen
shortcut 1", `target=` an absolute canonical path), read as hostile
input (`user/fileops/shortcut_text.c`: 4096 bytes at most, no NUL, one
target, no "..", no control characters). A shortcut opens its target
exactly as opening the target would, through the same gates (running a
program stays the person's); no arguments or command line; a shortcut to
a shortcut is never followed. Files: Create shortcut (or the desktop
when the folder can't be changed), Add shortcut to desktop, Open target
location, Undo, rename without the extension, Properties' Target line,
a broken one's "Delete shortcut", `files --json` with `target` and
`target_kind`. The desktop: the mark, opening, rename, Create shortcut.
The listing keeps the target's kind in the item's spare attribute bits
(one small read per shortcut). Tests: `make shortcut-host-test` (57
checks), the fuzzer `fuzz-shortcut` (it found a refused file leaving its
first target in the result; fixed, with a test), the Files self-test
(made, named, listed, opened, broken, hostile; the window's Create
shortcut by an agent, rename, Enter, Delete shortcut) and the desktop's
(the mark's pixels and bounds). Open: K799, K800.

**The Run box redesigned (25 December 2026, wip/run-redesign; docs/RUN.md).**
The owner sent Windows 11's Run box with its big list and asked for one in
Kovalen's own look, small and narrow, the list opening up or down by where
the box is; the mockups were approved as drawn. The box is a bare window
(no frame, see-through corners, its own shadows: `struct window`'s
`bare`) with the icon, the field ("Type a program, folder or file to
open") and the accent Run button; the explanation, the hint and OK/Cancel
are gone (Esc closes, Enter runs). Up or Down, or typing, opens the card of
suggestions: Recent (the history, a clock mark - kui 1.10's
`KUI_MARK_CLOCK` - and what each is: App, App + file, Folder, File,
Command), then the catalogue's apps; while typing, the best match and
"Apps and commands" (history, apps by program or name, /bin's commands,
folders of "/", a typed path's folder). The card opens below the box, or
above it when there is more room above; the box never moves for it. The
best match is offered to Enter only when it completes what was typed (never
a command that drops typed words). A lone absolute path opens: a folder in
Files, a file with what opens its kind. Holding the box's body (not its
field or button) moves it (the owner's ask, `window_ops.grab`); the card
closes for the move. Agents: the field, the button and every row are
person-only, as Run's OK was. Refusals are said in the card. The "Run ↵"
button of the mockup reads "Run": the system font has no ↵ (U+21B5).
Tests: the desktop's dialogs self-test (box, card below and above, keys,
filter, path, agents, grab, 200 % text) and six reference pictures
(compact, list, above, typing, light, high contrast).

**The right-click menus redesigned (25 December 2026, wip/menus).** The
owner sent Windows 11's two menus as a reference for the items, their
order and the tool row only; the look stays Kovalen's. Mockups approved
as drawn, then made snug (each menu as wide as its longest line). kui 1.11
adds 23 line icons (cut, copy, paste, rename, trash, open, list, archive,
path, properties, shortcut, desktop, star, grid, sort, refresh, undo,
new, apps, gear, terminal, folder, file), a menu item's icon in its
leading column, and `kui_mark_draw` for drawing one outside kui. The
desktop's own menu engine (ui.c) gained icons, shortcut texts, a dot for
the current choice, submenus (hover, click, Right; Left or Esc back one
level; three levels), a tool row with tooltips (Up from the first item
reaches it) and the snug width. **The empty desktop:** View > (Align icons
to grid, Show desktop), Sort by > (Name, Date modified, Type, Size; the
choice is kept), Refresh, Paste, New > (Folder, Text file), **Open >** -
the app categories (System, Media, Office, Accessories, Games; fixed
names, owner's choice), each with its apps, then All apps... - one
**Settings** item instead of Display settings and Personalize, and Open in
Terminal; Run..., About, Computer properties, Task Manager and Open Files
left it. **A desktop item:** the tool row (Cut, Copy, Paste into a folder,
Rename, Move to Trash), Open, Open in new window / Open with > / Open target
location, Compress..., Copy path, Properties, Open in Terminal for a
folder, Create shortcut. **Files** (an item, the folder's empty space and
the Trash) the same order and icons, with its tool row as named kui icon
buttons (Tab reaches them; an agent's press on a person-only one is
refused as before), and the folder's menu View >, Sort by >, Refresh |
Paste, Undo, New > | Open in Terminal, Properties. The catalogue's apps
carry a category; a .kapp says `category =` in app.conf (strict;
accessories by default). Share and "Show more options" were left out
(owner). Tests: appconf host test (22 checks), kui host tests, the desktop
shell scene (the menu, Open >, Sort by > by the keyboard and the tool row,
in the dark, light and high-contrast looks; Left/Esc, a dimmed tool, a
tool's and a submenu item's id) and the Files self-test (the tool row's
Move to Trash refused to an agent). Open: K801-K804.

**Ten more debt rows, on the same branch (25 December 2026):** K400 and K740 (too-long or empty test options refused), K803 (Files' Paste into this folder), K730 (lookalike titles), K750 (Task Manager fits a column to its widest cell), K800 (the file chooser follows shortcuts; apps on the desktop split out as K805), K784 (the docked keyboard stays on top), K788 (the keyboard follows a layout change at once) and K573 (Paint's Colours drop-down). Each has a test; the rows say which. Looked at and left: K760 (a removed /tmp file kept while open: a kernel change to every program's /tmp, too wide for this batch), K786 (dragging a window by its body needs a new window request), K569's Browse (the desktop asking portalk for itself); K569's completion is in the Run box redesign (Best match, /bin's programs and paths as you type).

**File systems (owner's decision, December 2026).** Homes and settings
move to **ext4**, inside the S8 encryption: Kovalen's owners and
permissions without translation, a journal, files over 4 GB, and Linux's
`mkfs.ext4` / `e2fsck` to check our writing in `make test` (as
`mkfs.fat` / `fsck.fat` check FAT today). **exFAT** gets writing, for
swapping files with Windows on sticks and drives. **NTFS stays
read-only for good**: writing it safely is the riskiest work there is
(an undocumented format; Linux needed some 15 years), and its Windows
permission model doesn't fit Kovalen's. FAT32 stays for the boot stick
and old drives. A file system designed from scratch for Kovalen is not
planned while ext4 serves.

**Links (Stage F step 1, December 2026).** The VFS has symbolic and
hard links, ready for ext4: `SYS_LINK` (make a symbolic link, read
one, make a hard link, stat without following), `FILE_NOFOLLOW`, and
a link count in `struct file_info`. The VFS follows links part by
part, at most 40 per path (`-ELOOP`), and every check (permissions,
private homes, the security store, which programs may run) judges the
real path. Protected symbolic and hard links work as on Linux. Only
the RAM file system has links now; FAT, exFAT, NTFS and the boot file
system have none (`-EPERM`). ext4 gets them when it comes.

**Reading ext4 (Stage F step 2, December 2026).** `src/fs/ext4.c` reads
ext4 as `mkfs.ext4` 1.47 makes it (extents, 64bit, flex_bg, htree
folders read in order, metadata_csum checked on every piece of metadata,
inline data, orphan_file), older ext4 and ext2/ext3 (block maps), with
links, owners and modes as stored. It never writes a byte; a volume
whose journal needs recovery, or that uses encryption or features it
doesn't know, is not mounted. Tested on volumes Linux's own tools made
(the disk must be unchanged after the run) and on damaged ones built in
the test; fuzzed. Step 3 is writing, with the journal.

**Writing ext4 (Stage F step 3, December 2026).** ext4 is written, through
its jbd2 journal, as Linux writes it: `ext4_alloc.c` (bitmaps, group
descriptors and their checksums, lazy groups, extent trees that grow,
split and shrink, the orphan list), `ext4_write.c` (create, write with
holes and past 4 GiB, truncate, unlink, mkdir, rmdir, rename with `..`
and link counts, hard and symbolic links, chmod, chown), `ext4_journal.c`
(transactions of metadata blocks kept in memory, committed at safe
points with descriptor, revoke and commit blocks and checksum v3;
file data written first, as data=ordered; checkpointing; replay at
mount in Linux's three passes; freed blocks reused only after their
commit), `ext4_mkfs.c` (`format --ext4`) and `ext4_fsck.c` (`fsck`,
a check that only reads). Decisions: ~~an htree folder loses its index at
its first change~~ **done (owner's decision, December 2026): the htree
index is kept up to date** (`ext4_htree.c`: names go into and out of the
right leaf by Linux's hash - legacy, half MD4 or TEA, signed or unsigned,
with the volume's seed; a full leaf splits, with the "continued" bit
when a hash spans two leaves; the index grows from one level to two, and
to three with largedir; past that a new name is refused with -ENOSPC
before anything changes, and the log says why; a folder outgrowing its
first block gets an index on dir_index volumes; lookups go through the
index; every index block's checksum tail kept and journaled; `fsck`
checks every index; an index Kovalen can't use is still dropped, as
before); inline files and folders become extent-mapped at
their first change; files mapped by ext2/ext3 block maps are not
written (`-EROFS`). Read-only, with the reason in the log and the
shell: ext2, ext3, a volume with errors or an orphan_file still holding
inodes, a damaged journal or one with unknown features, quotas,
bigalloc, meta_bg, MMP, casefolding, ea_inode, fast_commit. The usual
device gates stay (USB with `usbdisk=rw`, never the NVMe SSD, never the
boot stick's partitions). Tested in QEMU (every operation, permissions,
ENOSPC for space and inodes, deep extent trees, an htree folder, files
deleted while open, journal replay, 24 power cuts on a RAM disk that
stops writing), on volumes Linux made (`e2fsck -fn` and `debugfs` after
the run) and on the host (`make ext4-host-check`: hundreds of power cuts,
each replayed by Kovalen and by Linux and checked by `e2fsck`).
**Done (owner's decision, December 2026): volumes can grow.** `format
--ext4` makes flex_bg (bitmaps and inode tables of up to 16 groups
together), a resize inode with reserved descriptor blocks (room to grow
1024 times, as mke2fs) and dir_index, `e2fsck -fn` clean at 16 sizes.
`ext4_grow.c` grows an unmounted volume to fill its partition (`disk
resize PART SIZE`, `disk merge`, and `disk grow PART` when the partition
is already bigger): new groups added in steps, each one journal
transaction (superblock, descriptors, the resize inode and its lists,
the old last group's bitmap), the one block past the old end written and
synced first; backups rewritten at the end. Refused with a plain reason:
shrinking, meta_bg, bigalloc, sparse_super2, past 2^32 blocks (that needs
meta_bg) or 2^32 inodes, past the reserved descriptor blocks (and with
no resize inode, past the last descriptor block). Tested: power cuts at 200 places
during a grow in many steps (50 in `make ext4-host-check`), each clean after Kovalen's and Linux's
replay; volumes Linux made grown by Kovalen; volumes grown by
`resize2fs` mounted and written. Not yet: the orphan_file feature (the
classic orphan list is used), access times, shrinking ext4, growing
online (mounted), the Disks app offering ext4 resizing (the kernel and
the `disk` command do). Homes stay on FAT32 until step 5 (homes on ext4, inside the S8
encryption), which can now build on this: it needs `format --ext4` on
the encrypted device and the security store moved to an ext4 volume.

**Encrypted homes on ext4 (Stage F step 5, S8, December 2026).** Root
runs `homes setup PARTITION` (a partition, never a whole disk, never the
NVMe SSD or the boot stick's boot partitions; the name typed again and
root's password asked). The partition becomes an *encrypted volume*
(`src/block/crypt.c`): AES-256-XTS on 512-byte sectors
(`src/lib/aes_xts.c`, AES-NI when the processor has it, a table-based
software AES otherwise, checked against IEEE 1619 and FIPS-197 vectors
both ways), with ext4 inside (`ext4_format`, label `Kovalen`), mounted
at `/vault`; the homes, the security store (accounts, policy, the
security log) and the kernel's logs are copied in, each file read back
and compared by SHA-256, and `/home` and `/config` move onto it
(`src/session/vault.c`, `homes.c`). The old FAT32 folders are
overwritten with zeros and deleted, and a note `Kovalen/ENCRYPTED`
(the volume's id) is left on the FAT32 disk. *The header* (4 KiB, in
two copies at sectors 0 and 8, data from sector 2048): magic
`KOVCRYPT`, version, cipher name, sector size, data offset and size, a
volume id, a sequence number, a READY flag, a check of the volume key
(HMAC-SHA-256), 16 key slots and a SHA-256 of it all. *A key slot*:
kind (password or recovery), PBKDF2-SHA-256 iterations (600 000; the
count is in the slot), a 32-byte salt, a tag (SHA-256 of salt and
account name, so a login finds its slot without trying all), the
64-byte volume key XORed with a pad from the password's key, and an
HMAC over all of it. *Changing a slot* writes the copy that isn't the
newest first, syncs, then the other: a power cut leaves the old slot or
the new one, never neither (tested at every sector, torn writes
included). *Unlocking*: the volume key exists only in the kernel's
memory - as the cipher's key schedules - from a login until the session
ends (the logout locks the volume again, K158) or `storage_shutdown`
wipes it; nothing is written in the clear.
While locked, `/home` is in memory and the accounts are only the
built-in ones, so the first login (desktop, console or the rescue
console) goes to the volume first: the name's slot and the password
open it, then the accounts are read from it and the login goes on as
always; a wrong password gets the same answer as before and, after the
third, a growing wait. Root's password (its slot is made by `homes
setup`) or any account's opens it; the other accounts get their slot at
their first login after the setup; `passwd` and root setting a password
re-wrap the slot, creating an account makes one, deleting removes it.
The *recovery key* (32 characters, shown once by `homes setup` and by
`homes recovery-key`) opens it as root's password when every password
is forgotten, and becomes root's password. *Outside the encryption*:
the boot stick's FAT32 partition (Limine, the kernel, the programs,
their hashes), the volume's header (salts, iterations, wrapped keys, a
salted hash per slot that lets a guessed account name be confirmed),
the volume's size, and the note. *A setup cut by a power cut* (tested
at 35 points, from the first sector to the wiping of the old folders):
before READY, the FAT32 disk's homes are used as before and the note
is taken back; after it, the volume holds everything and the old
folders go at the next login. Private homes: the VFS hides other
people's entries in the volume's `Kovalen/Home` (`private_dir`), as
FAT32 and the RAM homes do; root sees all. The FAT32 system disk and the
RAM homes stay for computers without a volume; the persistent partition
(below) is the partition `homes setup` is meant for. **On the Legion**
(Helium-441, December 2026): `homes setup usb0p4` on a 1 GiB partition
of the boot stick, then a reboot; the desktop shows about 1.5 s after
the password (the 600 000 PBKDF2 rounds, by design; about 50 ms without
encryption); a text file written there is back, contents intact, after
a reboot; `homes release` locks the volume (it leaves Files' drive list)
and `homes attach` with root's password opens it again, the file there.

**After Stage F: a persistent partition, and installing apps (owner's
decisions, December 2026).** Simple like the Mac, robust, no back doors.
1. *The partition.* The ISO is built with free partition-table slots
   (a GPT: dropping the Mac HFS+ part makes xorriso write one; checked
   by the boot-menu, Secure Boot and release tests and a boot on the
   Legion). **Step 1 done (December 2026):** `pack_iso.sh` makes a GPT
   (Gap0, the EFI system partition, Gap1; 52 entries, `limine
   bios-install --no-gpt-to-mbr-isohybrid-conversion`), 44 KiB smaller
   than before; `bootdisk.c` finds the stick by its GPT disk GUID, and
   `ptable.c` edits a GPT whose backup sits at the image's end, moving it
   to the stick's end on the first change (`sgdisk -e`). Checked in QEMU
   (UEFI and BIOS, pc and q35, as a stick and as a CD: `disk create usb0
   1G raw` after the boot partitions, the boot partitions refused,
   booting again afterwards: `make test-gpt-stick`) and by the KTESTs `bootdisk`, `ptable`,
   `disk`. **Booted on the Legion with Secure Boot on** (Helium-441,
   written with Rufus in DD image mode, December 2026): the 52-entry
   GPT is accepted, so the MBR fallback is not needed; `disk create usb0
   1G raw` on the boot stick, then a reboot: it boots to the desktop again.
   Kovalen itself makes the partition in the stick's free space
   (`disk`; `block/bootdisk.c` already allows a partition after the boot
   partitions and nothing else): ext4 inside the S8 encryption, holding
   `/home`, `/config`, `/InstalledApps` and the logs and crash reports
   that should outlive a restart.
   **Step 2 done (December 2026): the offer.** At root's first login
   (right after the forced password change) the desktop starts
   `keepfiles --login`: "Keep your files on this stick?", a size (all the
   free space after the boot partitions, at least 256 MiB), *Set up* /
   *Not now* / *Don't ask again*; then root's password, the progress,
   the recovery key once, and what happens next. The kernel side is
   `session/keepfiles.c` (SYS_DISK `DISK_KEEP_*`): it only ever looks at
   the one disk `bootdisk.c` marked (and refuses two look-alikes), makes
   partition 4 "Kovalen homes" through the disk manager
   (`DISK_OP_CREATE`, as `disk create`; the EFI boot partition the
   desktop mounts read-only at /disk is unmounted for it, at the next
   whole MiB after the image's end), checks the new partition is on
   that stick after the boot partitions and not on an NVMe, then runs
   `vault_setup` (the `homes setup` code) on it. "Not now" is kept in
   memory (asked again at the next start); "Don't ask again" is one
   sector at the stick's end minus 34 sectors, outside every partition
   and the GPT's backup, holding a magic, the stick's GPT disk GUID and
   a CRC (written, read back; cleared by "Ask at login again"). Never
   offered: a CD or an MBR stick, the rescue console, homes encrypted
   already, too little room, a stick another disk looks just like (K173),
   a partition already there (Settings
   offers "use the existing partition"). A power cut between the
   partition and the end of the vault leaves partition 4 with no ready
   header: the stick still boots, and the offer and Settings say
   "finish" and redo the vault on it. Also `homes stick ...` at the
   console, and Settings > Storage. Checked by KTEST
   `keepfiles_offers_and_sets_up_only_the_boot_stick` (a second USB
   disk and an NVMe look-alike with the stick's GUID stay byte for byte
   the same; refusals; the cut setup finished) and by `make
   test-gpt-stick` (Not now, Don't ask again, Set up with a second USB
   disk and an NVMe attached; reboots in UEFI and BIOS, pc and q35; a
   file written after the restart is there at the next). Debt
   K171-K176.
   **With the normal boot entries (K171 done, December 2026, owner's
   decision):** without `usbdisk=rw` the boot stick's OWN SPACE - from
   the first whole MiB after its boot partitions to its end - may be
   written, nothing else: the block layer decides it for every write
   (`block_own_space`; block.h "THE BOOT STICK'S OWN SPACE"), the USB
   driver checks again, and the one table change allowed is adding the
   partition there (main GPT sectors 1-14 and the backup, never sector
   0). So the offer, the setup and the kept files all work from the
   default entry; `make test-gpt-stick` PART keep now runs every start
   with the normal entries (a file written after a normal start is there
   after the next).
2. *An app is one self-contained folder*: `/InstalledApps/NAME/` with
   `app.conf` (name, version, program, icon, description), its program
   and its files; it travels as one file, `NAME.kapp` (that folder
   packed). Apps never depend on other apps.
3. *Only root installs* (`install FILE.kapp`): the package is checked
   first (names, sizes, nothing outside its folder, a valid `app.conf`),
   its name, version and size are shown and must be confirmed; it is
   unpacked into a hidden folder on the same volume, **a hash of every
   file is recorded** in the list of installed apps (root's, kept like
   the boot hashes), and the folder is renamed into place in one step -
   a power cut leaves the old app or the new one, never half. The same
   app again is an update, done the same way.
4. *Running*: a program in `/InstalledApps` runs only if its hash
   matches the list (as boot files are checked); app files are root's
   and read-only to everyone else; a changed or added file means it
   does not run ("install it again"). Programs still don't run from
   anywhere else (homes, USB sticks). Not signed with the owner's key
   for now (maybe later).
5. *Data* lives in the user's home (`~/AppData/NAME`), never in the
   app's folder; `uninstall NAME` removes the app and its list entry
   and keeps people's data unless asked.
6. *Found* by `run NAME`, the Start menu, and *Install* on a `.kapp` in
   Files.
7. *Libraries, codecs, drivers*: an app carries its own code; Kovalen
   provides the platform - the C library, windows and graphics, sound,
   network, later video/audio codecs and fonts - with the system and
   its Verified Boot, updated with it. Drivers only ever come with the
   system, never with apps.
Order: the partition, then programs run from disk with the hash rule
(K13), then `install`/`uninstall` and the format; the owner's first own
app is the first one installed this way.
**Items 2-6 done (December 2026).**
- *The hash rule (K13 closed)*: `src/security/apps.c`. A program in
  `/InstalledApps` (a bind of `Kovalen/Apps` on the kept-files volume,
  made only when the homes are that ext4 volume) gets its own verdict in
  `exec_policy_open_image`: after `vfs_deny_write` on the one open file,
  `apps_check_image` hashes the app's whole folder - a manifest of every
  folder and file (path, size, BLAKE2b-512 of its bytes), sorted, itself
  hashed - reading the program through that same open file, and compares
  with the list. The pages are then mapped from that file, which can't
  be written meanwhile, so what was hashed is what runs (no gap between
  check and use). Links, other programs in the folder, extra or missing
  files: refused, "install it again". Homes and USB sticks stay refused.
- *The list*: `installed-apps` in the security store (written through
  `security_store_replace`, like the execution policy), one line per app
  - name, install generation, program, hash - parsed strictly
  (`apps_list.c`: one wrong byte and no installed app runs; /bin is
  never affected), fuzzed (`applist`).
- *The package*: `NAME.kapp`, a zip of the folder (Kondensar's library;
  zip because every system makes and opens it, entries can be listed and
  judged before anything is unpacked, and Kondensar already checks names,
  bombs and CRCs; a tar.gz would have to be unpacked twice to be judged).
  `app.conf` is parsed strictly (`user/lib/appconf.c`, fuzzed: `appconf`).
- *install / uninstall / apps* (`/bin/kondensar`, run by the shell
  commands; no new boot module): root only, the package shown and
  confirmed (`--yes`), unpacked into `.install-NAME-GEN` made by the
  kernel (SECURITY_APP_BEGIN), then SECURITY_APP_COMMIT makes the files
  root's and read-only, hashes, writes the list (the commit point) and
  renames into place; an update the same way (the old folder renamed
  aside, then deleted). At the next attach, a cut install is rolled
  forward if the list names it, else deleted; a cut uninstall likewise.
  `uninstall NAME` keeps `~/AppData/NAME` unless `--delete-data`.
  Without the kept-files partition both refuse and point to *Keep your
  files on this stick*.
- *Found* by `run NAME` (a name not in /bin), the Start menu (the
  desktop reads the list and each `app.conf`, its icon from the app),
  and *Install* on a `.kapp` in Files: Settings' install window
  (`settings --install-app FILE`, December 2026, K228) shows the
  package's name, version, title, description, size and the version it
  replaces, asks root's password in its own field, and runs `install
  --path-file LIST --expect NAME --progress --yes` in Settings' hidden
  shell - the path goes in a file only Settings can write, never into
  the line - with a progress bar and the result.
- *Checked* by `apps check NAME` (December 2026, K226): every changed,
  missing and added file of a changed app, against the manifest kept at
  install (`/InstalledApps/.manifests/NAME`, believed only while it
  hashes to the list); a refusal names the command.
- *Removed* from Settings > Apps (December 2026): the installed apps
  (title, name, version, size, folder) with *Uninstall...* on each; its
  sheet runs `uninstall NAME --yes [--delete-data]` in Settings' hidden
  shell, `sudo ` and root's password (asked by the shell) when not root,
  as Users does for accounts - no new kernel path, still root only. It
  says when the app is open (it keeps running; it can't be started
  again). KTEST `apps_uninstall_as_settings_apps_page_does`.
- *Sample and tests*: `apps/hello-window` (a window; `~/AppData`
  counter; `--selftest`), hostile fixtures from `tests/make-kapps.py`;
  KTESTs `apps_` (parser, hash rule, install/update/uninstall, power
  cuts, the end-to-end run with refusals); `make test-gpt-stick` installs
  an app on a stick, restarts, changes it, restarts. Debt K223-K228.
- *On the Legion* (Helium-513, December 2026, the owner): `hello-window.kapp`
  installed and run, its window shown. Still to see there: the Start
  menu entry, the update with `hello-window-2.kapp`, `uninstall`.

**Apps from strangers: signed apps and an app store (owner's decision,
December 2026; a later stage, after TLS in v0.5).** Today a `.kapp` is
trusted because the person installing it trusts whoever gave it to them
(K225: nothing proves who made it). For apps shared between strangers:
1. *Who signs what (public-key signatures, Ed25519).* Three levels, as
   in Apple's and Microsoft's schemes, made small:
   - **The Kovalen root key** - the owner's, kept offline (never on the
     build machine, never in the repository, like the Secure Boot keys).
     Its public half is built into every Kovalen release and checked by
     the boot policy with the rest of the system.
   - **Developer certificates** - a developer registers on the owner's
     web page, makes a key pair on their own machine (the private half
     never leaves it) and sends the public half; the owner signs a small
     certificate: the developer's name, their public key, an id, valid
     from/until. The root key signs only certificates, never apps.
   - **App signatures** - the developer signs each `.kapp` with their
     private key; the package carries the signature and the certificate.
2. *Checking before install*: the certificate is signed by the Kovalen
   root key and in date; the package's signature is the developer's; the
   developer and the app are not on the **revocation list** (signed by
   the root key, fetched from the store, also shipped with each
   release). Any failure: not installed, with the reason. An update
   must come from the same developer id as the installed app. The
   installed-apps list records the developer id (closes K225's "who").
   Unsigned packages stay installable by root after a clear warning
   (friends sharing apps, the owner's own development).
3. *The store also checks*: apps submitted to the store are reviewed
   and counter-signed by the store, so a stolen developer key alone
   can't publish to it; the store shows who made each app.
4. *Rights per app* (with the toolkit or before the store): an app says
   what it needs in `app.conf` - network, sound, files outside its own
   data folder - and the person is asked; the kernel enforces it.
   Without this, a signature only says who made an app, not that it is
   harmless.
5. *The store app* ("App Store", owner's sketches: a game launcher's
   layout - December 2026): a sidebar (Library, Store, Downloads,
   Updates, Settings); the Library as a grid of app covers with an
   install/open button and search, categories, filters and A-Z; an app
   page with its cover, description, developer (verified), size,
   version, rights asked, install path, and Install/Open/Uninstall;
   Downloads with a speed graph, progress, a queue, pause and cancel;
   per-app settings. Kovalen's own look (the toolkit: System Monitor,
   Search, Task Manager), not a copy of the sketches.
6. *The server side* (the owner's web page): developer registration,
   certificate signing (offline, by the owner), app submission and
   review, the catalogue and the revocation list over HTTPS.
7. *Refinements (owner's decision, December 2026), so the scheme holds
   up in practice:*
   - **The root key is used rarely.** It lives on a hardware key
     (YubiKey or Nitrokey), with a second hardware key and a paper
     backup kept apart. It signs only an **intermediate key** (valid
     about two years), which signs developer certificates; a leaked
     intermediate is revoked and replaced without touching the root
     built into every release. Both are offline: the store server never
     holds either.
   - **Short-lived developer certificates** (one year, renewed), so a
     forgotten leaked key expires on its own.
   - **Signatures carry their time**, stamped by the store at
     submission; the check is "was the certificate valid when it
     signed", so apps don't stop installing when a certificate expires.
   - **The revocation list has an expiry date**: each release ships the
     latest, the store refreshes it before every install, and an old
     list (a machine long offline) means a warning before installing.
   - **Updates follow The Update Framework (TUF)** rather than our own
     invention: versions only go up (no rollback to an older, vulnerable
     version), the catalogue is signed with its own expiry date (a
     server can't freeze a machine on old versions), keys have separate
     roles (root, catalogue, timestamp, store) and limits.
   - **Two signatures for the store**: the developer's and the store's
     counter-signature; a stolen key of either alone publishes nothing.
   - **The owner's side**: reviews take time per app; developers'
     personal data on the web page falls under the GDPR; liability and
     payments need deciding before the store opens to the public.
Needs first: TLS (v0.5), the toolkit, per-app rights. A design review
of the key handling before any key is made.
**Recovery hardened after an outside review (December 2026).** An
outside review of the console and recovery code found real gaps, all
fixed with failure-injection tests: `image --resume` checks that the map
belongs to the disk (`# source:` line; `--force-source` only when no id
exists or the owner is certain) and that the image really holds what the
map calls copied (short parts are copied again, never padded; FILE.sums
checks copied chunks); `recover` counts what it could not list and copies
an incomplete plan only with `--partial`; a FAT `fsck` without repair
writes nothing; `fsck` no longer reads a released device; the final lines
say exactly what happened ("verified" never with unreadable sectors); the
rescue banner offers only what works there, and `help recovery` guides.
Later, not now: moving `recover` and `image` out of the kernel into
programs (the kernel keeping device access and policy), so a bug in them
can't take the system down.

**Fonts out of the programs (December 2026).** The fonts were C arrays
(`tools/make_font.py` output, about 22,000 lines) compiled into every
program that drew text: 225-370 KB per graphical program, 4.4 MB over
the 19 of them. Now they are one versioned binary file,
`/res/fonts/fonts.kfp` (417 KB: Sans 11-28, Sans Bold 13-28, Mono 12-24;
format and rules in `user/gfx/fontpack.h`), made by `make_font.py pack`
and committed like the other pictures in `res/`. The library maps it
read-only at a program's first text (page-cache frames, shared by every
program), checks every offset, length, count and table first and
refuses a bad file with the reason (`gfx_font_pack_parse`, host fuzz
target `fonts` in `make fuzz-net-quick`), and falls back to two built-in
fonts (Sans 13 and Mono 14, ~40 KB, in `user/gfx/fonts/`) when the file
is missing, left out by the boot check or refused - so the login and
secure screens always draw text - logging why once per program. The
file is in the boot's list of hashes as an optional file (a changed
copy is left out; `make test-boot-policy` case `release-font`).
Rendering is unchanged pixel for pixel: the file was converted byte for
byte from the old arrays, and `make host-tests` and `gfxtest` compare
every font with hashes of its content and of what the drawing code drew
from the old compiled-in font (`user/programs/gfxtest_fonts.h`);
`tests/font-shots.sh` takes before/after pictures (login, desktop,
secure screen, Notepad at all five zooms, terminal, Settings: 0 pixels
differ). Measured in QEMU: the ISO 26.9 -> 23.1 MB, RAM the boot modules
hold 20 -> 16 MiB; programs' own memory unchanged (23.9 MB for 13
programs); opening, mapping and checking the file costs 0.35 ms per
program (`gfxtest`); app start to a still window (screen polled: notepad,
calc, settings, sysmon, files, 3 times each) the same within the
measurement's noise (0.1-0.6 s either way). Notepad's own Mono
12/20/24 are in the file too (`gfx_font_exact`); `gfx_font_get` still
chooses among the same sizes as before. Debt K216-K219.

### The gardening pass (G1-G12)

Before the toolkit (owner, 14 December 2026): one careful pass over the
whole source tree, folder by folder, so that everything later - the
toolkit, Rust, the AI environment (docs/AI.md) - stands on a foundation
that is rock solid. The rules are `engineering_directive.md` and
section 6. For every folder:

0. build its benchmark suite first (docs/BENCHMARKS.md, `make bench`;
   owner, 14 December 2026) and record the numbers before any change;
1. read every file in it, whole, with the code it calls;
2. list what is found: bugs, unchecked errors, races, leaks, unbounded
   work, integer overflow, slow paths, missing tests, unfinished
   features;
3. fix it, each fix with a test (a KTEST, a host test or a fuzzer seed)
   that fails before and passes after; a speed change measured before
   and after with the folder's suite (`tools/bench_compare.py`);
4. write what is left (too large for the pass, or needing the owner) as
   a debt row (K-number) and what was fixed in the step's line below;
5. the folder's tests pass; a full `make test` before the work reaches
   `Development`.

Moving or rewriting working code for looks is not part of the pass.
Vendored code (ACPICA, miniz) is checked only where Kovalen calls it.

- [x] G1 `src/mm` - physical pages, the heap, page tables, user memory, the page cache, DMA
  (14 December 2026). Benchmarks first: the kernel benchmark kit
  (docs/BENCHMARKS.md) and the mm suites. Fixed: runs of pages searched a
  word at a time (256 pages: 5.3 -> 3.7 us, QEMU); promises of memory made
  in one atomic step (two CPUs could both pass the check); from an outside
  review: DMA sizes capped before any arithmetic, the page cache's counter
  written atomically, page_cache_read bounded by subtraction. New KTESTs
  for each, and a 4-thread stress test of every kind of memory. Measured
  after (5 boots each, alternated): 36 of 37 results the same, one heap
  burst 7.5 % slower with no heap code changed (where its slabs land
  moved); an A/A check of the same kernel: 37 of 37 the same. Left: K355-K359
- [x] G2 `src/sync`, `src/sched` - locks, wait queues, the scheduler, clocks and timers
  (14 December 2026). Benchmarks first: sched_bench.c (switches, wake-ups,
  sleeps, locks, clocks, snapshots, 1-4 threads). Fixed: a lock convoy in
  the mutex (it now spins while the owner runs on another CPU: 2 threads
  39 400 -> 2 450 000 lock pairs a second, 4 threads 34 400 -> 109 600);
  the boot CPU never marked itself online, so no reschedule IPI reached
  CPU 0 (a woken thread could wait up to a second; found through a flaky
  test that never counted CPU 0); a read of another CPU's thread that
  could be freed meanwhile (cpu_for_woken); idle_cpus written at every
  switch; plain writes to fields read without a lock (current, a
  semaphore's count, a spinlock's holder). The wall clock's clamp is a
  tested pure function; every wait checks its return contract;
  statistics moved to sched_report.c. From two outside reviews (sched,
  sync): what was agreed. Measured before -> after (5 boots each,
  alternated, QEMU): 2 better, 2 worse, 23 the same - the 2 worse
  (wake-to-run, round trips) come from the CPU 0 fix alone (checked
  with and without it): the bug had let the waker's CPU steal the thread
  (K364). Left: K360-K364.
  Second pass (owner: "top performance, enterprise level"): mutex waiters
  in their own FIFO list with Linux's handoff rule (a waiter beaten to
  the mutex once is handed it next), so spinners may take a freed mutex
  on several CPUs - 4 threads 86 000 -> 1 120 000 lock pairs a second,
  2 threads 2.35 -> 1.90 million (still 48 times the start); with one
  CPU unlock hands over as before (freeing it there let the unlocker
  take it back again and again: threadtest hit its thread limit; found,
  bisected and fixed). Sync wake-ups (K364, done): round trip 97 -> 3 us.
  The profiler no longer frees its buffer while an interrupt may still
  write it. The whole kernel suite (4 CPUs): 936 of 937, the one a Wi-Fi
  race that fails 1 run in 10 before G2 too (K365).
  Resource groups (G1 + G2, for docs/AI.md; criteria agreed with the
  owner): a memory limit over a group's processes, checked in one step
  where memory is promised; a CPU cap per 100 ms period (300 permille
  held at 310-316 on 4 CPUs, 301-307 on 1; a first version let a group
  run 595 on 4 CPUs: busy members were charged only when they left their
  CPU, now at every tick too); membership fixed at spawn, inherited; a
  throttled member killed within 5 ms. Measured outside any group: 0
  results worse, 64 the same (5 boots each, alternated). Full suite
  (4 CPUs): 939 of 941 - K365, and fpu_avxtest_passes, whose 4 threads on
  4 CPUs no longer had to move once CPU 0 could be woken (it now runs 8
  threads and up to 3 times: 20 of 20). Left: K366
- [x] G3 `src/arch`, `src/boot`, `src/kernel.c` - CPU set-up, interrupts, SMP start, the boot stages
  First part, `src/boot` (14 December 2026). Benchmarks first:
  boot_bench.c (each stage's length on this boot, BLAKE2B, the whole
  check of the loaded files rerun, the list read and a lookup,
  boot_module_add). Fixed: the bootloader's answers are checked before
  use, in pure functions (boot_input.c, KTESTs and a host fuzzer):
  module paths must be canonical (no `//`, `.`, `..`, control character
  or trailing `/`; refused, counted and the first logged with its path);
  a module or the kernel's own file below the direct map or past 2^52 is
  dropped; memory map entries that wrap or run past 2^52 are cut short or
  dropped; UEFI runtime descriptors not page aligned, of no pages or past
  2^52 are left out and counted; a _Static_assert that the longest
  module path (117) fits BOOT_PATH_MAX (128). efi_vars.c: the page total
  can't overflow, runtime DATA and device regions are mapped NX (CODE
  kept as it was, K368), an overlapping code page stays executable, and
  a damaged map is tested to give "Secure Boot: unknown". securityk.conf
  joins the required files, and the build refuses any stick that lacks a
  required file or a `res/services/*.conf` (tools/secureboot/
  check_required.sh reads boot_policy_required[] itself; host test on
  made-up sticks). boot_stage.c: records marked under the lock, the
  clock's rate published with release/acquire. Host fuzzers `boot-list`
  and `boot-path`: 300 s each (1.7 and 141 million inputs), no crash.
  Tests: the boot KTESTs 54/54 with 4 and 1 CPUs and under OVMF (UEFI:
  GetVariable answered with the NX tables); the whole kernel suite (4
  CPUs) 945/946, the one `watchdog_notices_a_hard_lockup_and_finds_where`
  (the NMI found the CPU in post_and_wait, not the test's loop; no boot
  code involved), then 946/946 on the rerun; make host-tests passed.
  Not run: test-secureboot (no sbsign on this host). Measured (5 boots
  each, alternated, QEMU): 6 the same, 2 worse - boot_module_add 133 ->
  238 ns and 171 -> 383 ns, the canonical-path scan; 160 files a boot,
  about 17 us in all under QEMU, kept. Left: K368, K369
  Second part, `src/kernel.c` (14 December 2026, agreed with the
  owner from the review; the boot watchdog as options 1A and 2A).
  Contained stages: storage (AHCI, NVMe) and the network adapters start
  in a worker the boot waits for only until the stage's deadline, then
  records "did not finish" and goes on (boot_stage_run_contained). A
  hung stage (deadline + 15 s) is acted on in a release, or with
  `bootstage.hang=act`: fatal, or before the file system is up -> a
  crash report naming the stage and what the boot thread waits for;
  later -> the rescue console in its own thread, no services, and the
  boot thread ends if it ever gets past. Phase 2 is a table of named
  step functions, the bar's percentage from the step's place; the boot
  log helpers moved to src/boot/boot_log.c; console_locked() names the
  console lock where no drawing happens; "Boot complete" leads with the
  time from the kernel's first instruction and the three slowest
  stages; the PS/2 line says which ports answer; PCI bridge constants;
  a duplicate include gone; a test run switches the machine off (ACPI)
  instead of halting. Tests: the boot-stage KTESTs 7/7 (1 and 4 CPUs;
  new: hung arithmetic, contained flags, the worker given up at its
  deadline and finishing later, the stall applied in the worker, the
  slowest stages); tests/boot-stage-test.sh 11/11, new cases
  stall-network (contained), stall-devices, hang-security (rescue),
  hang-devices (crash report). Measured (5 boots each, alternated,
  QEMU): 0 better, 0 worse, 8 the same; the stages' own times within
  the boot-to-boot noise (whole kernel 1395 -> 1441 ms). Left: K371
  (the chipset's TCO watchdog, option 3A, in G6)
  Third part, `src/arch` (14 December 2026, from the outside review;
  agreed with the owner). Benchmarks first: arch_bench.c (arch.irq: an
  interrupt sent to this CPU and to another until its handler ran;
  arch.tlb: invlpg, the whole local TLB, a kernel page invalidated
  everywhere with the others asleep and busy; arch.fpu: save and
  restore, the mode in use and FXSAVE). Fixed: a lazy CPU could lose a
  TLB note - a second note wrote STALE over STALE during the waking
  CPU's flush, and its swap after the flush succeeded; every note now
  raises a count in the word (tlb_lazy_note, tlb_lazy_settle), and
  KTEST tlb_lazy_note_during_the_wake_up_flush_is_not_lost fails on the
  old protocol (checked) and passes. The TLB and idle statistics use
  relaxed atomic loads and stores (one writer each); the idle tables
  are installed at most twice a boot (CPUID's, then _CST), a third is
  refused (KTEST; replaced in K258 by readers that say when they read); irq_vector_count reads a slot under the table lock.
  Not changed: the review's "RSP/SS not pushed from the kernel" is the
  32-bit rule - 64-bit mode always pushes SS:RSP (SDM 6.14.2), said in
  idt.h. Tests: the arch KTESTs 36/36 (4 and 1 CPUs); the TLB tests 10
  times on 4 CPUs, 30/30, 0 stale reads. Measured (5 boots each,
  alternated, QEMU without XSAVE): 0 better, 0 worse, 8 the same. Not
  measured here: XSAVE against FXSAVE and the idle states' residency
  (need the Legion)
- [x] G4 `src/proc`, `src/abi` - processes, threads, system calls, signals, handles, IPC
  14 December 2026: the owner's outside review of `src/abi`, and a
  review of `src/proc` done in this pass (no review came for it).
  Benchmarks first: proc.syscall (system calls from user mode, via
  `bench --samples` and kbench_time_samples), proc.spawn, lib.random.
  Fixed: a seeded random generator (ChaCha20, fast key erasure;
  RDSEED/RDRAND checked, or timing jitter; READY at 256 bits;
  random_bytes_secure for keys, salts, SOCKET_RANDOM -> -EAGAIN); std
  handles a child inherits (only a pipe or file, the right way,
  transferable or the program's own); THREAD_EXIT's exit codes;
  THREAD_JOIN/DETACH closing a reused handle; spawn's r+x on the opened
  image; SYS_PORT_SEND's attach number and rights bits; the account
  service's events. The ABI's rule for reserved fields and unused
  arguments (APPS-SDK.md, with musl's two v1 exceptions); unmap's
  write-back failure reported by the next sync (K372); UDP
  SOCKET_RECV_DATAGRAM (truncation); HWINFO's version table; abiprobe
  (v1's behaviour, checks only ever added) and a host test that the
  freeze catches broken headers. K366's system call: PROCESS_RGROUP_*
  (create, limits, stats, spawn, kill). Tests: the wide set 962/962 on
  1 CPU; on 4 CPUs 961/962, the one K365 (netk killed mid-handshake,
  known, G7); host checks pass. Two of this pass's own changes were
  caught by tests and corrected: "rights with NO_HANDLE refused" broke
  imgview (v1 behaviour, so dropped); mm_stress turned flaky (K374).
  Measured (5 boots each, alternated): 6 better, 0 worse, 6 the same -
  32 random bytes 27.7 -> 2.2 us in the kernel and SOCKET_RANDOM 29.2 ->
  3.8 us; with 4 threads 22.7k -> 114.7k calls/s. Left: K372, K373, K374
- [ ] G5 `src/block`, `src/fs` - block devices, the VFS, FAT, exFAT, ext4, NTFS, ramfs
  G5 part 1, `src/block` (outside review agreed with the owner, 14
  December 2026; wip/g5-block). Benchmarks first: suites `block` and
  `block_crypt` on RAM disks (cache hit/miss/random, sequential and
  "model load" reads, write+sync, clustered writeback, 1 vs 4 threads,
  encrypted read/write, crypt_open at the default rounds); A/A noise up
  to 26% on the small cases, so 5 alternated boots a side. Encrypted
  volumes: a header is checked field by field before any PBKDF2 run or
  registration (exact data offset, bounds by subtraction, flags,
  reserved bytes, slot kinds, KDF, 1000-10,000,000 rounds, at least one
  slot, one recovery slot at most); a new header fuzzer (fuzz_crypt, in
  `make test`) found that a header with no slot made a wrong name cost
  600,000 rounds. Slot salts from the seeded generator; fill_slot reports
  failure instead of leaving a volume nobody can open. Reads, writes and
  flushes count themselves in and out, so crypt_wipe/crypt_close wipe the
  key only after the I/O in flight ends. AES-XTS is documented as
  confidentiality only. The cache: writes a disk refuses three times are
  KEPT (quarantined, readable), the disk turns read-only, nothing retries
  them on its own and its syncs fail until a person chooses Retry writes
  or Discard (owner's choice: no automatic retries; Disks app, `disk
  retry|discard`, DISK_OP_RETRY_WRITES/_DISCARD_WRITES, root); unplugging
  with kept data logs the loss; after Discard the disk stays read-only
  until it is plugged in again. block_write_own_table holds the cached
  blocks across its direct write (a concurrent sync can't put an older
  GPT back). One synchronisation method per field. A hard cap of 2 x
  max_blocks where threads wait (not a stacked disk's inner requests).
  Resource groups count disk bytes read and written (docs/AI.md).
  Partitions: GPT headers must follow the UEFI layout (no self-pointing
  backup, arrays off the headers and the usable space, copies that agree
  byte for byte); a backup left at an image's end stays editable; a
  truncated image's GPT (backup past the disk's end) is read from its
  main copy but never written; ptable_write refuses damaged tables, bad
  entries and hybrid MBRs except the one-good-copy repair. MBR logical
  chains only move forward, at most 24 boot records, one extended
  partition; partition names lose control characters;
  block_create_single_partition rescans after any attempted write.
  Fuzzers: ptable 1.5M runs, crypt 150k runs, 0 crashes. Measured: block
  and block_crypt the same within noise (no regression); the 128-entry
  GPT scan unchanged (~1.3-1.6 ms). Found by the benchmarks, for G5's
  second round: K376-K379.
  G5 round 2, crypt (wip/g5-crypt2): an encrypted volume's data goes
  past the cache of the disk under it (block_read_direct /
  block_write_direct: whole 4 KiB blocks straight to the driver, up to
  64 KiB a command, coherent with blocks the cache does hold, no copy
  left; write gates and flush order as block_write / block_sync), so a
  volume's block is cached once, plain (K378); reads decrypt in place,
  and a volume reads and writes 16 commands per MiB (was 256 and 22-43).
  Writes a disk refuses are kept in the volume's cache: crypt_close says
  -EIO until they are retried or discarded (vault's undo of a failed
  homes setup discards them). Hardening: crypt_open/crypt_create take
  the device before reading the header (two at once could make two
  volumes on one disk); a header at its last sequence number opens but
  takes no change (-ERANGE); the volume's ops check their range; slot
  tags compared in constant time; headers and refused recovery keys
  wiped; bootdisk_end ignores entries outside the disk. Measured: random
  4 KiB reads through a volume +34% (1 thread) and +53% (4), the rest
  the same; fuzz_crypt 114k runs, 0 crashes.
  The cache, G5 round 2 (wip/g5-cache2): a hit takes no global lock -
  per-bucket spinlocks for the hash table, a CLOCK "referenced" flag
  instead of moving the block to the LRU head on every hit, per-CPU
  hit/miss counters, the hard cap's wake-up as an atomic handshake; the
  lock order is in block.c's header (K376: cached 4 KiB reads on 4
  threads 163k -> 1.61M/s, random 54k -> 161k/s). Staging buffers per
  nesting level, 2 x 4 (K377 for stacked disks that still read through
  the cache). A dirty list and a sync lock per disk: a sync that meets
  another waits, then writes the rest still clustered (K379: 4 syncs at
  once write 2 MiB in 32 commands). Found by a new SMP stress test with
  failing writes (exact data and leak check): read-ahead could cache
  data older than the disk when a block was written back and thrown out
  during its read (the single-lock cache had the same window);
  read-ahead now checks the disk's writeback count (direct writes count
  too). Also fixed: a block's mutex was unlocked after its user was
  dropped (use-after-free); wrap-around checks on sector math;
  ramdisk_destroy refuses a registered disk and throws out the cached blocks of one never registered (block_cache_forget_disk). From the review: block_write_own_table counts as a write for read-ahead, a quarantine wakes threads at the hard cap, dropped clean blocks are wiped. K376, K377 and K379 done; K388 left.
  G5 part 2, `src/fs` (outside review agreed with the owner, 14-15
  December 2026; merged into wip/g5-block). Benchmarks first: suites
  `fs` (create, rename, unlink, write+fsync, stat, 64 MiB sequential
  write and cold read, a 256 MiB model load; ramfs, FAT32, exFAT, ext4
  on RAM disks) and `folders` (10,000 and 100,000 entries); A/A noise up
  to 23%, so `--floor 24`. ext4 journal (P1): replay goes up to the first
  damaged committed transaction and replays each transaction whole or
  not at all (passes SCAN, REVOKE, VERIFY, REPLAY); a damaged journal is
  kept as found and the volume mounts read-only with "journal
  transaction N is damaged (block B): replayed up to N-1"; the revoke
  table is capped at 2^18 blocks; async-commit journals without
  checksums are not replayed; fsck reports a pending journal. VFS (P1):
  a truncating open empties the file under the page cache's lock (as
  vfs_truncate does), so no sync can write a mapping's old pages back
  after it (K20 kept through VFS_OPEN_EMPTYING); vfs_seek refuses sizes
  and positions beyond INT64_MAX; vfs_read_whole's contract for a file
  that changes while read is written down; vfs_save_atomic checks its
  arguments; a mount point is checked and recorded under its file
  system's lock, so it can't be removed, renamed or mounted twice, even
  through a bind. K372 resolved (below). Confined lookups:
  vfs_open_beneath/vfs_stat_beneath (RESOLVE_BENEATH and NO_XDEV
  semantics, kernel-internal; the base for G8's folder handles and
  docs/AI.md 6.2). ramfs: limits on pages, inodes and names per folder
  (-ENOSPC). NTFS (read-only): strict fixups, no zero-length or
  overlapping runs, compression units at most 64 KiB, reparse points
  never followed. A power-cut harness (src/fs/powercut_test.c) cuts
  every write of create, replace, rename, grow, delete, mkdir and save
  on FAT32, exFAT and ext4, dropped or failing, then checks or repairs
  the volume and the files. It found that on FAT32 and exFAT a grown
  size could reach the disk before its data, and that FAT32's delete
  could free clusters before its entry was gone: sizes are now written
  after a data sync and a delete has a barrier (one sync per close of a
  grown file: FAT create+4K+close +57%, exFAT +14%). fat_check finds FAT
  copies that differ and repairs them; exFAT names with unpaired
  surrogates can be opened and deleted. Fuzzers: NTFS 1.24M runs, ext4
  255k, FAT 375k, exFAT 411k, 0 crashes. Also found by the combined run:
  the secure screen was never collected after it ended (a zombie per
  Ctrl+Alt+Del or lock screen); fixed. New debt: K382-K387.
- [ ] G6 `src/drivers` - PCI, IOMMU, storage, USB, input, audio, ACPI glue, sensors, display
  G6 plan (our own review, three readers; agreed with the owner, 15
  December 2026). Owner's decisions: SATA disks get a `sata=rw` gate like
  NVMe and USB; a failing IOMMU stops DMA (fails closed) instead of
  turning translation off; the MSR rule is worded as power/platform MSRs
  (0x770, 0x774, 0x1B0) with the architectural TSC-deadline (0x6E0) and
  x2APIC (0x800-0x8FF) writes the kernel already does allowed, no
  performance counters; the discrete GPU's power-off comes behind
  `dgpu=off`, off by default until checked on the Legion. Work: a
  `drivers` benchmark suite first; storage and USB (P1: a failed USB
  flush reported as done; a late USB transfer into a reused buffer;
  NVMe fixed timeouts, CSTS checks and controller reset; xHCI HCE/HSE
  detection, command abort and reset; HID error recovery; descriptor
  sense; AHCI names and standby at power-off; fuzzers for NVMe/AHCI
  identify); IOMMU and PCI (fault quarantine, fail closed, MSI x2APIC
  check, double map); Wi-Fi, NICs, audio, input (iwl command index and RX
  ownership, HDA stall recovery, NIC reset on SYSERR/TX hang, RX copied
  out of DMA memory, poll budget, mouse reset detection, screen scroll;
  fuzzers for iwl firmware/RX, mouse, scancodes, the screen's parser;
  Wi-Fi interrupts); ACPI and power (EC circuit breaker, RTC deadline,
  AML kept off OS RAM, _CRT shutdown, battery UB, GPE re-enable, wakeup
  cuts, NVMe APST, `dgpu=off`, K371 with an HPET NMI and a read-only TCO
  probe); and a power kit (the owner's request): measured energy (battery,
  RAPL, PSYS), idle residency, wakeups per source, device power states
  and activity, per-app energy estimates, a power page in System
  Monitor that says what is measured, estimated, activity only or
  unavailable, and a recorded power report to compare runs. Later,
  measured: NVMe queue depth > 1 without the bounce copy (model load).
  Done, on Development (four parts, merged and tested together; full
  `make test` on 7a82bfc, run once, the owner waived the second run;
  the Legion checks below are still open):
  - Storage and USB: drivers.nvme/ahci/usb benchmarks; a USB flush counts
    as done only when the drive confirms it (ILLEGAL REQUEST alone is
    success, remembered), fixed and descriptor sense; xHCI endpoint
    recovery checks every command (a broken device is forgotten with its
    pages kept), a timed-out command becomes a No Op and the ring is
    aborted (CRCR.CA), HSE/HCE/all-ones found at every wait and the
    controller reset (pages kept, at most 3), HID errors recovered (more
    than 10 a second drop the endpoint), `xhci_describe` from a snapshot;
    NVMe fixed limits (30 s I/O, 60 s admin), CSTS at every wait, a
    controller reset with the old memory kept (3 a minute, 16 in all,
    then dead), APST from the SSD's own table (`nvme.apst=off`); the
    `sata=rw` gate (the test ISO, `kovalen-satarw.iso` for hw-fault and
    service-kill, the rescue entry); AHCI FLUSH CACHE EXT and STANDBY
    IMMEDIATE at power-off, IDENTIFY filtered; pretend NVMe and xHCI
    controllers in KTESTs; fuzz_nvme, fuzz_ahci. Bench: the same within
    noise (QEMU: NVMe 431 -> 453, AHCI 515 -> 546, USB 127 -> 127 MiB/s).
  - Wi-Fi, NICs, audio, input: drivers.audio/input/screen/net benchmarks;
    iwl answers move the command queue only for a slot in flight, RX
    buffer ownership kept by the driver, a duplicate or unknown buffer, a
    full queue or an unanswered command restarts the firmware; MSI with
    the ALIVE as proof and a kick (K111 in code), the Wi-Fi safety poll
    20 ms joining / 100 ms otherwise (was 2-5 ms) with wake-ups logged;
    the NICs' transmit watchdog and SYSERR reset (3 in 5 minutes, then
    given up with bus mastering off), the e1000 last-slot TX hang, RX
    copied out of DMA memory, the poll budget, RDT once per poll; a
    restart counted only after its dropped frames (a test race); HDA
    answers matched by codec address, a stream error or a 50 ms stall
    restarts it once, a second within 10 s switches to the null output;
    PS/2 byte loss found by timing, a mouse reset only after 50 ms of
    silence, a stuck controller masked; scrolling deferred within one
    screen update (100 lines 177 -> 6.4 ms); e1000 interrupts per 1000
    frames 155 -> 21. Fuzzers iwl_fw, iwl_rx, mouse, scancode, screen,
    hda_codec in make test.
  - Platform: drivers.acpi/iommu/pci/irq benchmarks; the EC circuit
    breaker (3 time-outs: 30 s of failing at once, then a probe);
    `rtc_read` gives up after 10 ms and rtc-align sleeps to the second;
    AML SystemMemory regions over the kernel's RAM, the screen or bad RAM
    refused; kept ACPI mappings only for ACPI, NVS and reserved memory;
    `_CRT` twice shuts down cleanly (reason THERMAL), `_HOT` warns; the
    battery rate UB; a GPE storm is retried after 10 s, doubling to 10
    min; AcpiOsWaitEventsComplete from a worker; the EC poll backs off to
    8 s; SMBIOS overflows; `_BCL` above 100. The IOMMU fails closed: a
    unit that stops answering keeps translating and stops its devices'
    DMA (bus mastering off and kept off); a device with more than 32
    refused accesses in a second is quarantined; devices with bus
    mastering off at boot start blocked; one owner per page-table leaf;
    plain MSI refuses an x2APIC id above 255; the boot picture's device
    keeps decoding while its BARs are sized. `dgpu=off` (off by default):
    NVIDIA functions held off, D3hot, the root port's D3hot, `_PS3` and
    `_PR3` off, then never touched (KTEST on a fake `_PR3`; the PCI half
    needs the Legion). K371: an HPET comparator sends the boot CPU an NMI
    every second (FSB, remapped when remapping is on) and checks every
    CPU, the watchdog thread and the boot stage; a release resets after
    60 s; `nmiwd=off`; a read-only TCO probe at boot. Bench: one better
    (a kept table mapping 3.40 -> 1.06 us), one worse on purpose (MMIO
    outside the map is no longer kept: 3.4 -> 10.1 us).
  - The power kit (owner's request; docs/POWER.md): measured energy
    (battery integration, RAPL package/cores/graphics/DRAM/PSys, never
    summed), MSR 0xE2's package C-state limit (read only), wake-ups per
    source (interrupts, timers, IPIs, per thread), device power states
    (PCI D-state, ASPM, link), driver activity counters, per-program and
    per-group energy estimates (the base of FR-13 budgets), `power report
    [seconds] [file]`, the System Monitor's Power page (each number says
    measured, estimate, activity only or unavailable). Costs: an activity
    count 15.9 ns, the meter's 1 Hz poll ~1 us (on the watchdog's own
    wake-up). Host check, fuzz target `power`, the drivers.power bench.
  - Also: the NVMe interrupt tests counted one interrupt per read; the
    local APIC merges messages for one vector, so they failed about 1
    run in 2 on 4 CPUs (the pre-G6 base too); they now check that
    interrupts arrive. System Monitor names `sata=rw`, `nvme.apst=off`,
    `dgpu=off`, `nmiwd=off`.
  - K710 (24 December 2026, wip/usb-recover, after the Legion's camera
    fault reset the xHCI controller under the boot stick): a USB disk in
    use that drops off its bus waits up to 30 s, its I/O held; a disk that
    appears is taken for it only after the identity and content check
    (USB ids, serial number, INQUIRY model, size, block size, protection,
    the first 40 sectors, every clean cached block), then its block device
    carries on with the new transport; anything else is refused and is a
    new disk, nothing written to it; not back in time: lost as before.
    The xHCI driver reads a disk's serial number now. KTESTs (the same
    disk with FAT, an encrypted volume and ext4 mounted and files open
    across the drop; a different disk refused; one that never comes back;
    I/O during the reset) in src/drivers/usb/msc_reattach_test.c. Found
    by them: a block_sync of one disk that waited for another writeback
    pass while the disk was unplugged returned 0 although its kept blocks
    were dropped (the disk was off the list its flush step looks at);
    now it checks the disk's lost and kept counts itself. The USB fuzzer
    (fuzz_usb) runs the new probe and wait paths. A fresh review then
    found six points, each checked against the code; fixed with a test
    that fails without the fix (each run with the fix taken out): TWINS
    (a same-looking stick that dropped too - lost, or lost in the last
    ~38 s, kept in msc_gone - makes a re-attach ambiguous: refused); the
    drive's own cache (the last 32 writes since the last flush are read
    back before a re-attach - one missing refuses it - and older
    unchecked ones make the first flush after say -EIO once); the
    flusher, its vfs hook (vfs_sync_background) and the cache's
    room-making writeback pass by a disk that is away (block_waiting,
    block_sync_background; DISK_WAITING in the disk listings and the
    Disks app); a shutdown does not wait for it (block_set_shutting_down);
    serial numbers whole (all 126 UTF-16 units compared, the reply's real
    end found, no second string request after a time-out). Wrong as a
    hazard: requests woken after the gap in another order - nothing sends
    two writes of one place at once (the rule is in msc.c's design
    comment, ORDER). A second fresh review (on c27611c) found more, all
    fixed with tests that fail without them: the "-EIO once" for
    unchecked writes could be swallowed by the background flusher - now
    a lasting error (block_mark_lost, K711); a sync that found
    `unflushed` clear while another sync's flush was still on its way
    said 0 at once (older, but a flush can now wait ~38 s) - FLUSH
    GENERATIONS in sync_disks: it waits for that flush and takes its
    result; the last block of each write is checked too, and writes
    overwritten in part count as unchecked; a bridge without SYNCHRONIZE
    CACHE takes each sync as its flush point; one 10 s deadline for the
    whole content check. A short drop during storage_shutdown loses the
    kept data at once now instead of waiting. Open: K711 (the owner's
    choice), K712, the owner's confirmation in K710.
  For the Legion: Wi-Fi by MSI and its wake-ups (`wifi log`), APST on
  the SSD, `dgpu=off` (the boot log's dGPU lines, then the battery draw),
  the HPET NMI and TCO lines, any "is the kernel's memory: refused" line,
  `power report` idle at backlight 100/50/floor (docs/POWER.md), and the
  RTL8168 and HDA recovery paths if they ever trigger.
- [ ] G7 `src/net` - the stack, TCP, Wi-Fi, the firewall
  G7 plan (an outside review checked against the code, plus our own
  items; agreed with the owner, 15 December 2026). Owner's decisions:
  TCP's sequence secret and SYN-cookie key come only from a READY
  generator - a connect or listen waits up to 1 s for it, then fails
  with -EAGAIN (the boot is not held); UDP truncation is reported by a
  new receive operation, the old one unchanged (frozen interface); a
  per-app network permission in G7, in the kernel (apps without the
  manifest line keep the network for now); Wi-Fi power save and rate
  selection in G7. Work: a `net` benchmark suite first (TCP/UDP
  throughput and latency, firewall cost per rule, reassembly, ARP);
  IPv4 source 0.0.0.0 refused but for the DHCP answer; the CCMP packet
  number never wraps (a rekey or disconnect before 2^48); reassembly
  allocates outside its interrupts-off lock, and a fragmented datagram
  with options is refused (not silently changed); DHCP lease arithmetic
  saturates; TCP stress (sequence wrap, ACKs during retransmission,
  overlapping out-of-order data, window close and reopen, peer gone
  mid-write, listener closed with pending connections), RFC 5961
  challenge ACKs, timestamps/PAWS checked; ARP: unsolicited replies
  don't overwrite a fresh entry, a changed gateway MAC is logged; DNS
  ID, port and question matching; firewall persistence under power
  cuts and a read-only disk (never broader than the valid rules);
  netk killed while Wi-Fi is up and DHCP renews; K354; the net thread
  sleeps to its next deadline (91 wake-ups a second idle on the
  Legion); Wi-Fi power save and rate selection (K399). AI (docs/AI.md):
  FR-05 per-app network permission, a per-program connection log
  (no hidden transfers), one machine-readable network status record,
  and a "network off" switch (P5, offline-first).
  Done, on Development (four parts merged, 15 December 2026; full
  `make test` with the login redesign: 1160/1160, IOMMU 537/537, no-AML
  223/223, every end-to-end test, all 36 fuzzers; run once, the owner
  waived the second run):
  - TCP and sockets: `net.tcp` bench (loopback stream, round trip,
    connect/accept/close, UDP 64 B, socket create/close). The ISN and
    SYN-cookie keys come only from a READY generator: connect/listen
    wait up to 1 s, then -EAGAIN; a cookie period without a ready key
    drops the SYN (fails closed). RFC 5961: a SYN on a synchronized
    connection gets a challenge ACK whatever its sequence number;
    challenge ACKs limited per connection only (a global counter is
    CVE-2016-5696's side channel). UDP truncation: the kernel's
    `SOCKET_RECV_DATAGRAM` (G4) already reported it, so no new op;
    musl now uses it (MSG_TRUNC in `msg_flags`, MSG_TRUNC returns the
    whole length, EOPNOTSUPP on TCP). A partial write no longer
    swallows the connection's error. Stress KTESTs on the test clock:
    sequence wrap, ACKs during retransmission, overlapping and
    duplicate out-of-order pieces, window shut and reopened 20 times,
    peer gone mid-write, listener closed with pending children, 300
    retransmission rounds without leaks. A/B: the same within noise.
    PAWS: the stack never negotiates timestamps (K401).
  - IPv4, ARP, DNS, firewall: `net.ip` bench. 0.0.0.0 refused but for
    a DHCP answer to an adapter without an address (decided off the
    common path: a first version cost +47% per packet). Reassembly
    allocates outside its lock and hands out its own buffer (64 KiB
    datagram 227 -> 136 us, -40%); expired buffers are freed outside
    `net_lock` too; a first piece with options refuses its datagram.
    ARP: an entry confirmed in the last 30 s is never overwritten by
    another MAC (refusals counted, logged once a minute); a gateway
    MAC change is logged; expired entries kept for comparison; a miss
    524 -> 120 ns. DNS: no guessable ID when the generator is not
    ready (-EAGAIN); port, server and question matching were already
    in. firewall.conf fails safe (a damaged file keeps its valid
    rules, firewall on, pings off); fixed a real loss: 64 long rules
    made one line over the reader's limit, so every rule was lost at
    the next boot (now 16 rules a line, long lines read). Power cuts
    after every write of a save, plain and with the disk turning
    read-only, on FAT32, exFAT and ext4 (`firewall_test.c`).
  - Wi-Fi and netk: `net.wifi` bench. CCMP's contract checked (header
    length, Protected bit, PN 1..2^48-1, key id, sizes, no overlap)
    and every failed decrypt wipes the output. The PN never wraps:
    from 2^48-1-65536 the station joins again for new keys; past the
    limit a frame is dropped, never sent with PN 0. The lease end
    saturates. netk killed 5 times while connected and mid-renewal
    with no leak (found and fixed a race: a netk killed right after
    message 1 could read as "wrong password"). K354 fixed. K399's
    Wi-Fi part: firmware power save while connected (`wifi
    powersave on|off`, kept; boot option `wifips=off`, also on the
    "power management off" entry) and firmware rate selection (TLC,
    with the AP's legacy rates; 12 Mb/s when TLC is missing or
    refused).
  - Power and AI: the net thread sleeps to its next deadline (`wlan0`
    driven by events only; a card with working interrupts gets a
    safety look every 1 s with a link, 5 s without): `net.power`, net
    thread idle 90 -> 1 wake-ups a second, with a TCP connection
    55 -> 1, with a lease 10 -> 1 (QEMU, 5 boots a side). FR-05: the
    `app.conf` line `network = yes|no`, read by the kernel from the
    hash-checked folder; a `network = no` app and its children (even
    `/bin` programs it starts) get -EACCES at socket creation and for
    ping; an unreadable or damaged line refuses; undeclared apps keep
    the network, logged once a boot. Connection log (`NET_CONN_LOG`,
    `net log`; root sees all, others their own), one status record
    (`NET_REPORT`, `net status`; no MAC addresses), and the root-only
    switch `net off` / `net on` (TCP reset, routing refuses all but
    loopback, DHCP released, the radio held off; not kept across a
    restart).
  - Also in this branch: the G6 Legion diagnostics (MSI read-back when
    a test interrupt is lost), and the NVIDIA GPU powered off by
    default (the owner's Legion: 23.8 W idle on battery with it on,
    11.3 W off; the boot entry "NVIDIA graphics on", `dgpu=on`, keeps
    it).
  For the Legion: `power report` with the net thread near 0-1 wake-ups
  a second; `wifi log` shows "the firmware chooses the data rate" and
  no refused command; `wifi` shows power saving on; pings after idling
  and a large `fetch` (faster than ~1 MB/s); ARP "not believed" or
  "gateway moved" lines; DHCP with no address yet (WIFI_TESTING.md
  section 6).
- [ ] G7b `src/net/firewall` - a mature firewall, with the AI parts
  Agreed with the owner, 15 December 2026, after G7. Firewall: network
  PROFILES (Home / Public; a network is known by its Wi-Fi name and its
  gateway's MAC; a new one starts Public: nothing in, no pings); rules
  TIED TO A PROGRAM (app identity, not only a port); OUTGOING rules per
  app (hosts, networks, ports; beyond G7's yes/no); SCAN AND FLOOD
  protection (a source probing many closed ports is blocked for a while;
  new connections per source rate-limited); BLOCK rules (an address or
  network, both directions); TIMED rules, a hit counter and the last use
  per rule. AI (docs/AI.md 3.1): rules keyed by the hash-checked app
  identity, so an agent identity can be a rule subject later (FR-04,
  FR-05); structured audit records for every rule change, app refusal
  and block (FR-12, FR-18); `firewall explain` - which rule decides and
  why (P6); a machine-readable, versioned firewall record (profile,
  rules, counters); per-app byte counters and an optional cap (FR-13,
  P8); the firewall stays root-only, with no way for an app or agent to
  change it. Left for the toolkit (owner): "ask" approvals and the
  Settings page. Benchmarks first (cost per packet, per rule, per
  connection), then the work with KTESTs, a fuzzer for the new rule
  syntax and the file, power-cut tests for the saved settings, a
  before/after measurement and a full `make test`.
  Done, on Development with G8 (two parts merged and joined; full
  `make test` 16 December 2026: 1215/1215, IOMMU 567/567, no-AML
  224/224, every end-to-end test, all 43 fuzzers; run once, as the owner
  asked - three earlier runs failed on test noise, fixed below):
  - Rule model: rules v2 (allow / block; in, out or both; protocol and
    ports; peer address or network; subject any or the hash-checked app,
    an agent reserved for FR-04; profile Home, Public or both; timed; a
    hit count and the last use each). Block rules win; replies pass
    unless their peer is blocked. Profiles: a network is known by its
    gateway's MAC and its Wi-Fi name (`firewall network home`); an
    unknown one is Public (nothing in, no pings); G7's rules become
    Home-only. Outgoing lists per app, checked at connect and the first
    datagram (`strict` refuses an app without one); timed rules end on
    the net thread's deadline; `firewall explain` (which rule, why, in
    which profile); NET_FW_REPORT (versioned); audit records FIREWALL and
    FIREWALL_REFUSED. firewall.conf v2 reads v1, fails safe (and turns
    `strict` on when a rule may be lost). Indexed by protocol and port:
    64 rules 373 -> 142 ns, 256 rules 208 ns (net.fw).
  - Guard: scans (20 closed ports in 10 s, or 30 in 15 minutes: nmap
    -T2 and -T1) and floods (token buckets per source: TCP 20/s burst
    50, UDP 500/s burst 1000) block a source for 1 minute, doubling to
    1 hour; loopback never, the gateway and DNS never rate-limited; a
    fixed keyed table in which a running block is never evicted (as
    accountk's throttle). Per-app bytes (network and loopback apart) and
    a root cap per hour: sends fail with -EDQUOT, receives never
    dropped. `net guard`, `net unblock`, `net apps`, `net cap`.
  - Joined: `firewall explain` names a guard block (reason GUARD, with
    the time left and how to lift it); moving to another network (by
    gateway MAC and Wi-Fi name; "no network" in between changes
    nothing) forgets the guard's blocks.
  Tests: the guard and firewall tests 70/70 on 4 and 1 CPUs (REPEAT=2);
  each part's own runs 212/212 + 76/76 and 120/120 + 146/146 on 4 and 1
  CPUs; power cuts on FAT32, exFAT and ext4; fwconf fuzzed 10 minutes.
  For the Legion: the profile on real Wi-Fi, `firewall network home`,
  an nmap scan from another machine against `net guard`, `net apps`,
  and the guard's cost per new packet with the TSC clock (K416).
- [ ] G7c TLS - Kovalen reaches the encrypted web (owner, 15 December 2026)
  Today `fetch` refuses every https:// address: there is no TLS, so
  most of the web, and every online AI service, is out of reach. Port
  **Mbed TLS** (Apache-2.0; TLS 1.2 and 1.3; maintained by Trusted
  Firmware, with security advisories; made for systems without an OS:
  its own memory and entropy hooks) - chosen over BearSSL, which stops
  at TLS 1.2 and has had no release since 2018 (section 7 rule 6).
  Fetched at a fixed version, SHA-256 checked, never committed. Entropy
  from the kernel's READY generator (random_bytes_secure, G4) only.
  Certificates: a root store shipped on the boot image (hash-checked
  like every boot file), full chain and host name checks, no way to
  turn checking off from an app, dates from the RTC with a clear error
  when the clock is wrong. TLS runs in the program (a user-space
  library through musl), never in the kernel. `fetch https://`, then a
  small `kv_tls` API for apps; fuzzers on the record and handshake
  parsers (Mbed TLS's own plus ours), tests against a local TLS server
  in QEMU, and the cost measured (handshake time, MB/s).
  **Built (16 December 2026, branch wip/g7c-tls; docs/TLS.md):** Mbed
  TLS 3.6.8 (the LTS line; the tarball's files compared with git tag
  v3.6.8) and Mozilla's 113 roots of 2026-12-03, both SHA-256 pinned and
  re-checked each time the build uses them. kv_tls (user/include/
  kv_tls.h) in libkvtls.a: TLS 1.2/1.3 client, ECDHE + AEAD only,
  VERIFY_REQUIRED set once inside the library, randomness only from the
  READY generator (fails closed), the clock rule, a cut connection is
  KV_TLS_E_TRUNCATED. `fetch` is a musl program with https:// (exit 6
  when TLS refuses; no https -> http redirect). /res/certs/roots.pem on
  every image; the tests' own authority, made at build time, only on test
  images. In the app SDK as KV_TLS_LIBS. For the person and for agents
  (docs/AI.md 3.1): every refusal is one KV_TLS_E_* code plus a sentence
  naming the rule; no program can loosen a rule.
  Reviews: our own read, and an independent fresh-agent review (security
  code). Its points, checked against the code: TRUE and fixed - a TCP
  close without close_notify read as a proper end (mbedtls_ssl_read
  returns 0 for it; the critical one; the e2e cut case now sends a clean
  FIN and fails), the build not re-checking hashes, size-0 reads,
  -ETIMEDOUT taken as a time-out, deadlines able to wrap, errors not
  sticky, the random-failure flag shared, fetch's chunked match, 1xx and
  Location-less 3xx, relative redirects. TRUE, pre-existing, left: fetch
  names the file from the final URL and truncates it before the download
  (K480). No point was wrong. The QEMU runs found two more, fixed: three
  roots signed with SHA-1 didn't parse (SHA-1 now built for parsing
  only), and TLS 1.3 to RSA servers failed (RSA-PSS was missing).
  Tests: `make test-one KTEST=net_tools_end_to_end_with_the_host` passes
  (tlstest unit, Mbed TLS's self-test, 3 good servers, fetch https 3 MB
  SHA-256 checked, cut and proper ends, no downgrade, 10 refusals each
  for its own reason); `make fuzz-tls-quick` (4 fuzzers). Cost in QEMU
  (not the Legion): a full handshake 37 ms (TLS 1.3, RSA-2048 chain) and
  41 ms (TLS 1.2, ECDSA), 16-17 MB/s. For the Legion: fetch https:// from
  real sites over Wi-Fi, the real cost with AES-NI, fetch right after
  boot. Open: K477-K480.
  Merged to Development as Helium-832 (16 December 2026). Full `make
  test`: the plain kernel tests 1276/1276 and the IOMMU run 568/568, the
  end-to-end and disk host checks, the licence check (after its fix);
  the run stopped at building the signed release image (no Wi-Fi
  firmware in that container), so the Secure Boot test and the checks
  after it did NOT run - the owner waived the rest. An unsigned release
  image was built for the Legion (no signing key in the session).
- [ ] G8 `src/security` and `src/session` (owner, 15 December 2026: these
  two now; `src/shell`, `src/input`, `src/lib`, `src/test` are G8b)
  Plan agreed with the owner (two outside reviews checked against the
  code, and our own independent review). Fixes:
  1. Accounts FAIL CLOSED (owner): a damaged or unreadable accounts file
     never falls back to root's built-in password and is never written
     over; it is kept aside, root is locked, recovery is the recovery
     key or the rescue console. (Today accountk keeps a table with only
     root/toor, and the next change overwrites the file.)
  2. The kernel's own store write (store.c) is power-cut safe
     (vfs_save_atomic); a leftover NAME.new is promoted or removed when
     the store is attached.
  3. The security log can't be flooded away: SECURITY_REPORT has a
     budget per account, reports are kept apart from real events, more
     old copies are kept (today any program rotates it away in ~5 min).
  4. `su` and `sudo` refuse while root must change its built-in password.
  5. Tree deletion in batches of names, never following links, with a
     limit while the folder keeps growing: homes.c, vault.c's shred,
     three places in apps.c; the logout's cleanup stops if programs are
     still running.
  6. SECURITY_APP_CHECK / CHECK_EXEC rate-limited (or root only); the
     installed-apps list limit made true (APPS_MAX vs the request size);
     no mount may cover the security store; the recovery key wiped only
     after it reached the caller; a deleted account loses its vault key
     slot even while the vault is locked; the vault's wrong-password
     wait counted per name.
  7. From the outside reviews: /config not shown is told to the person
     and settings writes refused, not saved elsewhere; a KTEST that the
     keep-files partition unmounts only boot partitions; one checked
     path_join for every path built; apps_mutex and holders() measured,
     split only if they stall; every spelling of a path into the store
     tried (8.3, case, `..`, renames).
  AI foundations (docs/AI.md 3.1; FR-04, FR-05, FR-12, FR-18): an AGENT
  identity in every process (inherited, can't be dropped or forged; a
  kernel registry); GRANTS - an agent's rights as revocable, expiring
  grants (a folder, through the kernel's open-beneath confinement made
  available to programs; network destinations, through G7b's agent
  subject; tools later); typed ACTION RECORDS (agent, right, target,
  result, approval) in an append-only store with quotas per principal;
  the person can list, pause and stop any agent. Approval dialogs wait
  for the toolkit. Benchmarks first, KTESTs, fuzzers for anything
  parsed, power-cut tests, then one full `make test` with G7b.
  Done, on Development (three parts merged, 16 December 2026; the full
  `make test` with G7b, above). Before it passed, three full runs failed
  on the tests' own noise, now fixed: the firewall writes a saved rule in
  its thread after the test that added it, which moved the system-wide
  counts of the memory tests (they and every leak test now wait for it:
  firewall_test_settle); the firewall tests now pass run twice in one
  boot (the audit window followed the test clock).
  - Accounts and store: accounts FAIL CLOSED - a damaged file is kept
    aside (accounts.damaged-N, never written over), an unreadable one
    left alone and read again; root locked meanwhile (no password opens
    it, toor included), the login screen and the console say so; back in
    with the recovery key, or - without encrypted homes only - at the
    rescue console (physical access; owner to confirm), whole lines of
    the old file kept. The kernel's store write is vfs_save_atomic, and
    a leftover NAME.new is tidied at attach. su/sudo refuse the built-in
    password. APP_CHECK / CHECK_EXEC budgets per account; the apps list
    fits (16 KiB requests); no mount on, in or over the store; the
    keep-files key wiped only once delivered; no account delete while
    the homes are locked; vault waits per name. Every spelling of a path
    into the store tried (8.3, case, `..`, renames, mounts).
    security.store: replace_256 463 -> 355 us, the rest the same.
  - Session: one tree deletion (fs/tree.c): batches of 64 names, every
    name through vfs_*_beneath (never a link; a mount inside is -EXDEV),
    depth 32, -EBUSY when a folder keeps growing; used by homes.c,
    vault.c's shred, apps.c and the logout's /tmp (kept, and logged,
    while programs of the session still run). ext4 5,000 files 847 -> 356
    us a file; FAT32 unchanged (K431). /config not shown: a read-only
    empty folder, LOGIN_FLAG_NO_SETTINGS and a desktop notice. Keep-files
    unmounts only the stick's boot partitions (DISK_REQ_UNMOUNT_BOOT_ONLY).
    lib/path_join for every path built in session/ and apps.c.
    apps_mutex was held 264 ms during a 16 MiB install: apps_commit now
    hashes without it (2.8 ms); holders() fine (~200 us, 64 programs).
  - Agents (docs/AGENTS.md): an agent is a kernel principal (cred.agent,
    stamped at spawn, inherited, never root, never dropped or forged).
    Grants start at nothing: folders (read / write), judged on the VFS's
    resolved place, so `..`, links, renames, hard links, binds and mounts
    can't escape; network destinations through G7b's agent subject (no
    grant, no socket); timed grants; revocation at once, closing the
    files and sockets the grant covered. A system call gate keeps agents
    off the screen, input, clipboard, services, disks, session, accounts
    and power. Typed action records in a ring and a log per agent (each
    principal its own quota). `agents` list / make / grant / revoke /
    start / pause / resume / stop / remove / records. Item 3: reports in
    their own ring and file, budget per account; 4 old copies of every
    store log. security.records: no cost for programs that aren't agents.
  - Also: the Display font in its own file (older apps refused
    fonts.kfp); the net/inet threads' idle waits (the Legion's false
    "hung thread"); the RTL8168 without interrupts polled once a second
    without a link (it was 91 wake-ups a second); Files offers to eject
    a whole stick; the network fuzzers link again (shim behind G7b).
  Tests: each part's own runs on 4 and 1 CPU (158/158, 162/162,
  256/256, REPEAT=2), all 16 network fuzzers, agentgrant 10 minutes.
- [ ] G8b `src/input` (owner, 16 December 2026: input first; `src/shell`,
  `src/lib`, `src/test` after). Agreed with the owner (an outside review
  checked against the code, plus our own independent review):
  1. Ctrl+Alt+Backspace really takes the input back: the program it was
     taken from (and its children) can't grab it again until the person
     hands the foreground over; the console's Ctrl+C counts meanwhile.
  2. input_get_state_for: the snapshot and the owner check under one lock.
  3. No use of the revoked client's name after the lock (copied first).
  4. Pointer settings and the layout: not while the secure screen has the
     keyboard, only the foreground program or root, repeat changes
     rate-limited (the PS/2 keyboard loses keys on each command).
  5. A pending dead key is forgotten when the input changes owner; held
     keys' repeats are not delivered to a new owner (also Ctrl+Alt+
     Backspace's own); EXPOSE documented as "resync your key state".
  6. `secure` and `layout` read under the lock; tty's counter atomic.
  7. Readers and pollers woken only when there is newly something to
     read; poll_notify's cost per event measured, fixed if it shows;
     the console's pointer work skipped while the screen is lent.
  8. PS/2 Pause: only the true E1 1D 45 / E1 9D C5; anything else reset
     and read afresh. The tty's dropped input counted and shown.
  (The outside review's "screen scrolling in the interrupt" is not so:
  console_scroll only records the request.) AI (docs/AI.md 3.1): who has
  the keyboard as a machine-readable record (owner pid, agent, secure);
  a chord no program can intercept that pauses every agent; agents kept
  off the console's input and signal switch (or recorded). Tests: SMP
  stress (several CPUs reporting while clients grab, release, read,
  poll), owner switching while state is read, the scancode fuzzer for
  broken sequences, queue and tty pressure; bench `input` first.
  Done on `wip/g8b-input` (16 December 2026): Ctrl+Alt+Backspace bars the
  program and its children until a foreground hand-over (process_set_
  foreground or SPAWN_FOREGROUND only - not a terminal's, which a program
  can drive); Ctrl+C always interrupts meanwhile. One lock for
  input_get_state_for; the revoked name copied under it; `secure` and
  the layout read under it. SYS_INPUT_CONFIG: -EBUSY under the secure
  screen or a lock, root or the session person's foreground program,
  repeat changes rate-limited (-EAGAIN). A new owner starts clean (dead
  key forgotten, held keys' repeats and releases hidden); EXPOSE means
  resync. One wake-up per burst; poll_notify keeps per-bit sleeper
  counts; the console pointer skipped while a program has the input.
  PS/2 Pause only E1 1D 45 / E1 9D C5 (the fuzzer checks it; the old
  decoder fails it in 30 s). The tty drop counter. AI: the owner record
  (INPUT_CONFIG_GET_OWNER: pid, agent, secure/hold, barred);
  Ctrl+Alt+Pause pauses every agent and no program sees it; agents kept
  off console input, the console mode and terminals. Bench `input` (ns):
  key to grabber 1598 -> 1444, with 64 pollers 2551 -> 1446, motion 5088
  -> 930, state_for 183 -> 136, scancode 37.5 -> 19.0; nothing worse.
  Tests: input/console/secure set 106/106 on 1 and 4 CPUs (REPEAT=2;
  one rerun 105/106: K435, fails on the base too), agents/console/
  terminal 56/56 on both, desktop set 44/44, host tests, scancode fuzzer
  10 minutes. For the Legion: K438.
- [x] G8c `src/lib` (owner, 16 December 2026; `src/shell` and `src/test`
  are G8d). An outside review from before G1, checked against today's
  code: the random generator is already done (G4: ChaCha20 DRBG, READY,
  RDSEED, random_bytes_secure; G7 moved TCP and DNS onto it), the DNS
  expiry can't overflow (64-bit); the rest holds. Agreed plan:
  1. AES-256's software path made constant-time: the bitsliced S-box
     aes.c already has for AES-128, no lookup tables (and with them the
     table-building race); AES-NI stays the fast path.
  2. Atomics where volatile or mixed access is used: klog's
     stream_written, kprintf's pending pointer / scroll / parked flags.
  3. memmove compares addresses as integers; utf16_to_utf8 with a zero
     size writes nothing; DNS TTLs capped (RFC 2181: over 2^31 is 0;
     at most a day cached); aes_key_wrap and XTS refuse bad sizes
     loudly; time_from_unix clamps the year; the kernel's symbols sorted
     once at boot for crash reports.
  4. A short independent review of the rest of src/lib first.
  5. Tests: host tests with ASan/UBSan for string, unicode, format, time
     and dns; the kernel's and the programs' memcpy/memmove compared;
     an SMP stress of the log; a `lib` bench suite (copies small, medium,
     large, aligned and not; formatting; the log) before and after.
  AI (docs/AI.md 3.1): tamper-evident records - each security and agent
  action record carries a running SHA-256 chain, checked by `security
  verify`; the kernel log machine-readable (time, level, source as
  fields); every error code with a short plain explanation an agent can
  pass on.
  Done (wip/g8c-lib, merged with G8b and G3b): the fresh review's
  confirmed points fixed too - `%#o` printed one 0 too many with a
  precision or the 0 flag (found by the new host test against glibc);
  BLAKE2b left its block and state on the stack (key material, as the
  random generator hashes its key); XTS with AES-NI kept preemption off
  for a whole request (now given back every 64 units); G8's report
  budget kept a period's leftover after a refill (one extra report
  after a long pause; failed on 1 CPU); console_catch_up's full fence;
  the panic flag and the crash report's klog counters atomic. Items 1-3
  as agreed (no S-box table left; XTS four blocks bitsliced; key wrap
  and XTS refuse bad sizes with -EINVAL and the caller logged; crypt.c
  checks them); DNS TTLs were already capped (host tests added). AI:
  every security-store log line ends with a running SHA-256 link
  (lib/log_chain.c), continued across rotation, an interrupted write
  attested by the next writer; `security verify [--report]` says
  intact, broken (first broken link) or restarted; HWINFO_LOG_ENTRIES
  (op 19) gives the kernel log as records; error_explain() a sentence
  per code. Bench `lib` (ns): symbol lookup 151,100 -> 180, software
  AES-128 block 47,700 -> 36,200, software XTS 4 KiB 571k -> 2.76M
  (the constant-time cost; the Legion uses AES-NI: K441); ksnprintf and
  random bytes within QEMU layout noise (K445). Tests: 14 new KTESTs
  (an SMP log-stream stress among them), the lib sets on 4 and 1 CPUs
  (REPEAT=2), host tests under ASan/UBSan (string, unicode, format vs
  glibc, time vs gmtime_r, dns, log_chain, the error codes), a new
  fuzzer netfuzz-logchain and five more fuzzers 10 minutes each. For
  the Legion: K446.
- [x] G3b `src/boot` follow-up (owner's items 1-2 of a fresh boot
  review, 16 December 2026): the contained stages start each disk
  controller driver (ahci, nvme) and each network adapter in a worker
  of its own, side by side, each with its own deadline
  (boot_stage_run_workers). A hung controller holds up neither the boot
  nor the others; one that ends late is recorded as finished late and
  kept. Netdev registration, wifi_attach and the block list order (SATA
  before NVMe, so /diskN names don't depend on who answers first) were
  made safe for this. Every stage's and worker's start, end, deadline
  and outcome (in time / overran / abandoned / finished late /
  recovery) are a versioned record, SYS_HWINFO HWINFO_BOOT_STAGES (op
  18, v1; the problem text root only), shown by `boot`. Tests: 4 new
  KTESTs, a sysmon self-test group, boot-stage-test stall-ahci and
  stall-net0 (13/13); boot/storage/net KTESTs 420/420 on 4 CPUs, 1 CPU
  and with the IOMMU (REPEAT=2); early fault; host tests. NVMe ready
  about 0.5 s sooner in QEMU; the total boot time unchanged within
  noise. Debt K447-K449.
- [x] G1b `src/mm` follow-up (owner, 16 December 2026): the outside
  review checked against the code, all three points true. 1. DMA records
  have a state (mapping / active / unmapping), stay listed until their
  IOMMU call returns and clash in every state; an unmap matches the
  exact device address and only an active record (dma_is_mapped;
  dma_set_test_hook for the tests). 2. KTESTs:
  dma_records_stay_listed_while_their_iommu_call_runs (fails on the old
  order), vmm_no_cpu_sees_a_freed_frame_through_a_stale_translation
  (free, access, purge, allocate on 4 CPUs),
  page_cache_a_volume_unmounted_while_every_cache_syncs,
  mm_cpu_cache_pressure_takes_deferred_frees_and_remote_caches_together.
  3. Per-CPU cache counters (PMM and heap: hits, misses, refills,
  drains) in pmm_stats/kheap_stats and `mem` (app interface unchanged),
  with a KTEST. Targeted KTESTs 70/70 on 4 CPUs (REPEAT=2), IOMMU
  100/100, host tests; on 1 CPU an existing cache test fails now and
  then (K450). mm+sched bench (bench_ab, 5 boots each): 8 better, 0
  worse, 67 same (the better ones most likely layout, K445). Debt
  K450-K454.
- [x] G2b `src/sched` follow-up (owner, 16 December 2026; with G1b): 1.
  rgroup_commit re-reads the limit on every try; a limit binds commits
  that start after it (rgroup.h). 2. rgroup_charge re-reads the cap
  under g->lock (the old read throttled an uncapped group 11-19 times in
  300 rounds of the new test). 3. Stride: a joining level joins at
  rq_pass_now, the running thread's use counted up to its last tick, so
  there is no newcomer burst (the review's ~1 s was the lone run times
  w_new/w_run: up to 2 s for a HIGH newcomer). An IDLE newcomer beside a
  lone LOW thread gets 19-23% in its first 200 ms; the old code gave 25%
  to over 45%. Tests: rgroup_limits_changed_while_cpus_charge_and_commit,
  a_level_joining_after_a_long_lone_run_gets_its_share_at_once. (The
  review's "kernel-thread CPU time stale" is not so: that snapshot is of
  blocked threads.)
- [x] G2c `src/sync` follow-up (owner, 16 December 2026): a fresh
  outside review ("harden, don't redesign"); every point checked against
  the code, all true. 1. `spinlock_timeout=N` (whole seconds, 1-300; any
  other value refused with a log line, 5 s kept; boot_cmdline_value in
  boot_input.c); the deadlock report gives time waited, spins and holder
  ("holder not recorded (changing hands)" for 0) and names one CPU, held
  by this very CPU (now reported at once), multi-CPU timeout and stuck
  clock apart (`spinlock_stuck_describe`, tested). 2. Semaphore fairness
  documented (barging allowed; no FIFO; a fair one only when needed). 3.
  Tests on 1, 2 and 4 CPUs: a requeue storm across buckets (woken exactly
  once), a shared object destroyed under futex sleepers in two programs
  (nothing leaked), mutex FIFO under newcomers, semaphore longest wait
  (4-5 ms on 4 CPUs, 140-290 ms on 2, 320-400 ms on 1: K455), a 3 s SMP
  stress of all four. 4. Per-CPU lock counters on slow paths only
  (`sync/sync_stats.h`, `cpus locks`, sched.parallel values; waits timed
  1 in 16). MUTEX_SPIN_NS kept: 96-98 % of spins take the mutex after
  1.7-2.2 us on average, 0.06 % hit the 50 us budget. Already there: a
  futex in shared memory between two programs at different addresses
  (K42), the mutex FIFO handoff test, the sched_locks/sched_futex
  benches. Bench `sched`, 5 boots a side: 0 better, 1 worse
  (round_trip_two_threads, not on G2c's paths: K456), 35 same. Targeted
  KTESTs 44/44 on 1, 2 and 4 CPUs (REPEAT=2), host tests. Debt
  K455-K460.
- [x] G4b `src/abi` follow-up (owner, 16 December 2026; after G2c): a
  fresh outside review ("don't redesign"), checked against the code.
  True and fixed at once: abi/thread.h still said a futex is private to
  its program even in shared memory, which K42 changed (abi/memory.h
  was right); the comment now says which futex an address names. True,
  to do: 1. clear_id_at_exit (syscall_thread.c) skips the futex wake
  silently when the clear-ID word can't be written (unmapped or made
  read-only before the thread ends), so a joiner can wait for good:
  wake the sleepers anyway, log it once per program, document it in
  abi/thread.h, and test both cases plus the normal join. 2. The
  reserved-fields rule (APPS-SDK.md "Reserved fields and unused
  arguments") checked for every operation by a table-driven KTEST that
  passes a non-zero unused argument or reserved field to each and wants
  -EINVAL; unknown flag bits refused everywhere. 3. abi_probe_test grown
  into a compatibility suite: every v1 system call and operation family,
  their main error cases, reserved fields; and a few small v1 programs
  kept as prebuilt test binaries (made by a script from a pinned source,
  not committed as binaries) run on every new kernel. 4. APPS-SDK.md
  section 1 says in words that a field's or call's meaning never
  changes within a version, and gives hwinfo.h's "growing without
  breaking" rule (header size and version, append only, smaller
  structures get the start) as the rule for every structure that grows.
  5. MUSL.md: a table of what is Linux behaviour, Linux-like with
  Kovalen's meaning (EAGAIN/ETIMEDOUT, restarts, sockets, files), and
  Kovalen's own. Already there (the review's own suggestions): the
  version policy (APPS-SDK.md section 1: lock, N-1 kept until
  KOVALEN_NOTE_ABI_MIN), hwinfo's size/version rule, the reserved-field
  rule itself.
  Done (wip/g4b-g3c): all five true. 1. An unwritable clear-ID word
  (unmapped or read-only) still wakes its joiner, logged once per
  program; threadtest clearid, KTEST
  an_unwritable_clear_id_word_still_wakes_its_joiner (the old code slept
  to the 5 s timeout). 2. `abiprobe reserved`: 89 rows, 79 with a
  control call that must not be refused; it found two handlers that
  didn't refuse: NET_WIFI_CONNECT's reserved[] and DISK_KEEP_START's
  reserved (fixed). 3. abiprobe covers every v1 family and its main
  errors; tests/abi-v1 holds two old-style programs from a hand-written
  v1 header, pinned by SHA-256 and built at test time
  (abi_v1_old_binaries_still_run). 4. APPS-SDK.md: meaning frozen within
  a version; the growing rule for every structure. 5. MUSL.md 5.7: 28
  rows, each checked in the code. Targeted KTESTs 26/26 on 1 and 4 CPUs
  (REPEAT=2), host tests, fuzz-net. Debt K461-K466.
- [x] G3c `src/boot` follow-up (owner, 16 December 2026; after G4b): a
  fresh outside review of Development (before G3b), checked against
  today's code ("don't rewrite"). 1. True: boot_info_collect_efi_runtime
  checks the EFI map's size (at most 4096 entries of at most 4 KiB) but
  not where it is: physical_map is not checked against the processor's
  physical address limit, nor physical_map + map_size for wrapping,
  before the direct-map read or vmm_map_physical. A pure helper checks
  address and length first (tests near UINT64_MAX, above the limit,
  across it). 2. Mostly done by G3b: boot_stage_run_workers' records say
  the argument must outlive the call (static), and a hung worker that
  finishes late is tested. Add: an assertion that refuses an argument
  on a kernel stack. 3. True: boot_policy_takes_weakening does not
  normalise `built` as boot_policy_choose does, and both treat an
  unknown policy as development (fail open). Unknown becomes release in
  both (fail closed), with a test; the `ignored` pointers documented as
  required. 4. True: boot_screen.h needs <stddef.h> for size_t. 5.
  bootcheck says "the boot files in memory" but not plainly that the
  kernel's own image and the stick are not read again: one line says
  so. 6. True: a map size that is not a whole number of descriptors is
  read without a word: the leftover bytes counted and reported in the
  EFI line. 7. Already so: pure tests (boot_input, boot_policy), QEMU
  boot tests (boot-policy, boot-stages, recovery, early fault) and the
  Legion checks are the three kinds the review asks for.
  Done (wip/g4b-g3c): items 1-6 true. boot_efi_map_problem (the CPUID
  physical limit, checked by subtraction; KTEST and the boot fuzzer); a
  KASSERT refuses a worker argument on the caller's stack
  (boot_stage_on_stack, tested); an unknown policy is release in every
  policy function; <stddef.h>; the bootcheck line; efi_map_leftover
  logged. docs/SECURE_BOOT.md updated. boot_/efi_ KTESTs 112/112 on 1
  and 4 CPUs (REPEAT=2); boot-policy 18/18, boot-stage 13/13, early
  fault, recovery, fuzz-boot. Legion: the boot log shows no new "UEFI
  memory map" warning. Debt K467.
- [x] G4c the random generator's event credit (owner, 16 December
  2026: "a crucial feature for security"; a remark from the reviews).
  True: keyboard and mouse events were credited one bit per four
  whatever they looked like, so a held key, a steady slide or a scripted
  USB device sending on a timer counted like a person typing - on a
  machine without a CPU source it trusts, a device could make the
  generator READY with nothing unpredictable in it. Now every event is
  still mixed in, but credit is earned (lib/entropy_health.c, pure,
  host-tested): a quarter bit only for an event that is not the same
  value again, whose timing is not stuck (zero gap, same gap, same step)
  and not regular (the smallest of the first three differences of the
  arrival times under a microsecond, Linux's add_timer_randomness idea),
  from a source passing NIST SP 800-90B's continuous health tests
  (Repetition Count, cutoff 21; Adaptive Proportion, 311 in 512; both at
  H = 1 bit, alpha 2^-20, on the low byte of each gap; a failure stops
  the source's credit until a whole clean window has passed, logged up
  to 8 times per source), within a per-source rate cap (keyboard 4,
  pointer 8 bits a second). Each source has its own history, so one
  can't vouch for another. The boot's jitter runs the same health tests.
  CPU words of all zeros or all ones (a failing RDRAND with the carry
  set) are mixed in, never counted. New `random` command: ready or not,
  each source's events by verdict, health failures. Tests: host
  (ASan/UBSan: a person typing earns, a held key, a timer, a drifting
  timer, sub-microsecond jitter earn nothing, a 10 kHz flood stays
  under its cap, both health tests trip at their cutoffs and recover
  only after a clean window, random bytes pass 100 windows); KTEST
  random_events_earn_credit_only_when_irregular through the real path.
  Seeding on the Legion is unchanged (RDSEED); with
  random.trust_cpu=off and no jitter, readiness from input alone now
  takes at least 32 s of mouse use (21 s with the keyboard too: the
  caps) instead of about 8 s of mouse movement - the price of not being
  fooled.
- [x] Your own randomness (owner, 16 December 2026: "I've never seen any
  OS do this"; wip/random-training): people can see and add to their
  keys' randomness. HWINFO_RANDOM (op 20: ready, bits by origin, each
  input source's verdicts, health and cap, the seed's state; counts
  only; exact for root and the person at the computer, at most 1 s old
  for others and agents, so nobody times another's typing) and
  SECURITY_RANDOM_FOLD (18: fold the pool into a new key at once; the
  person at the computer or root, once a second for the system, never
  an agent - refused with an action record). The login and lock screens
  show a quiet line and bar to 256 bits only while the generator is not
  ready. Settings > Security "Your own randomness": where readiness came
  from, the saved seed, and "Add my randomness" - a training area (the
  pointer's trail; keys swallowed, never kept) with bits earned, time
  left from the caps and each source's health; Done or the goal folds in
  ("A new key was made from your input"). A saved seed (random-seed and
  its ledger random-seed.used in the security store, BLAKE2b-checked):
  replaced before use, counted (256 bits) only when whole, from a clean
  shutdown or periodic save while ready, from this machine, newer than
  the ledger, and both replacements written; else mixed in only. Saved
  every 30 minutes and at shutdown; never on a read-only volume. New
  boot option random.trust_jitter=off. accountk asks again for random
  bytes for up to 8 s instead of stopping (K470; since then 4 s, and
  then "not yet", ENOTREADY). Older lib review's
  test ideas: a concurrency stress of the generator (1/2/4 CPUs) and
  CPU-source failure injection (failing reads, all-zero/all-one words,
  a repeated value, readiness and -EAGAIN). Tests: KTESTs for every seed
  case, the fold, the agent rule, HWINFO_RANDOM; login and Settings
  self-tests with golden images (pixel hashes); seed host tests; fuzz
  target boot-seed. Targeted 56/56 on 1 and 4 CPUs (REPEAT=2). Legion:
  train for real (QEMU's mouse earns only 1-1.5 bits/s; the 256-bit
  auto-fold is untested there), Settings shows RDSEED, the seed counted
  after a clean restart and not on another computer.
- [ ] G8d `src/shell`, `src/test`, and **the shell out of the kernel**
  (owner, 21 December 2026). Today every Terminal tab runs the kernel's
  shell (`terminal_open`), so every typed command is read and run in
  kernel mode (`src/shell`, about 12,700 lines). The shell becomes an
  ordinary program; the Terminal and the console start it. The commands
  move with it, onto the system calls and services that already exist
  (or a narrow, documented new call where one is missing, with its
  permission check). The disk tools it reaches (ext4 format, check and
  grow, partitioning, disk images: `ext4_mkfs.c`, `ext4_fsck.c`,
  `ext4_grow.c`, `diskman.c`, the image commands) move to `diskk` or
  user tools. The rescue console keeps working when `initk` can't start
  or a critical service fails: a small static rescue shell in the boot
  image, started by the kernel, with root's password still checked (the
  kernel's fallback when `accountk` is down). Nothing is removed until
  the new path passes the same tests (the shell's KTESTs become host
  tests and a `--selftest`; `syscalltest`, the end-to-end scripts and
  the rescue console tests run against the new shell). Measured: kernel
  size and boot time before and after. Not a speed-up: the gain is a
  smaller kernel and no typed input in kernel mode. Small follow-ups
  for `netk` (firewall file parsing, Wi-Fi scan and join) are listed
  separately when G8d is planned.

  **The plan (owner's decisions, 21 December 2026).** Inventory: 92
  commands (plus 6 aliases); about 30 already only start a program in
  /bin, about 66 can move on today's system calls, about 24 need a new
  narrow call (often for one subcommand or the root case).
  - The shell program is **`kosh`** (`/bin/kosh`). Its syntax stays
    **small**: pipes, `<` `>` `>>`, `;` `&&` `||`, quotes, `$NAME`
    variables and `&`; no loops or functions (Lua is there for
    scripts). The parser is fuzzed (closes K71) and the pipe and
    redirection syntax closes K97.
  - The commands become **small programs** in /bin, one per command,
    each with `--selftest`, and `--json` for a versioned record an
    agent can read (docs/AI.md 3.1).
  - The **rescue console stays in the kernel** (owner's choice over the
    static rescue program described above): small, root-only, on the
    serial line and the screen, needing no service and no AI
    (docs/AI.md section 8). It keeps only what repairs a machine: log
    and crashes, disks, mount and unmount, fsck, passwd and users,
    service, bootcheck, memtest, reboot and shutdown. Its commands keep
    the full shell's names. Its parser is fuzzed.
  - Stages: (1) `kosh` itself (line editor from `lib/line_edit.c`, the
    same prompt and OSC codes the Terminal reads, completion, history,
    jobs, Ctrl+C); (2) the Terminal and console login start `kosh`, a
    foreground call for a terminal's owner, `desktop` as an exit code;
    (3) the ~66 ready commands as programs; (4) the new calls, area by
    area: accounts (run as another account after its password, for su
    and sudo, rate-limited; root sets a password; create and delete
    accounts, so Settings drops its hidden shell), encrypted homes,
    disks (exFAT/ext4 check and format, mount at a path, raw sector
    read for `image`, the mount list for `df`), diagnostics (profile,
    memory map, allocator check, AML tree, boot-file recheck); (5) the
    kernel shell cut down to the rescue console; (6) the shell's
    KTESTs become host tests and self-tests, then `src/shell` loses
    everything else. Kernel size and boot time measured before and after.
  - AI: `kosh` gets no trust of its own; every rule is in the system
    calls, so an agent's command is checked like the person's, plus
    docs/AGENTS.md (no disks, accounts, power, the person's terminal,
    no su or sudo). Refusals name the rule. Acting commands (format,
    mount, kill, install, users) take `--preview` and leave an action
    record.
  - **Progress (21 December 2026, wip/shell-out).** Stage 1: `kosh`
    (user/programs/kosh), its parser with a host test and a fuzzer
    (K71), and the kernel's job-control calls. Stage 3 begun: one small
    program per command in `user/commands/`, sharing `user/lib/command.c`
    (`--help`, `--json` version 1 with an `errors` list and `ok`,
    `--preview` for acting commands, `--selftest`; exit 0 done, 1
    failed, 2 usage; refusals say why, ported from the kernel shell's
    reasons). Owner's choice (21 December 2026): one ELF per command,
    so `BOOT_MAX_MODULES` went from 256 to 512 (and the memory-region
    table from 512 to 1024 to stay twice as large); each command is
    about 70 KB of code on the stick (debug info is stripped). Moved so
    far (42): pwd, echo, ls, cat, touch, mkdir, rmdir, rm, cp, mv, ln,
    readlink, chmod, chown, du, clear, sleep, sync, clip; ps, kill,
    nice, suspend, resume, programs; whoami, id, uptime, date, timezone,
    info, cpus, mem, random; battery, sensors, power, lspci, keymap,
    input; reboot, shutdown (initk decides). The commands that only
    started a program are names in `kosh`: the network ones, firewall,
    security, agents, volume, startup, kondensar, config and service
    are programs already; `install`, `uninstall` and `apps` run
    Kondensar's, `search` prints the Search app's answers, and `hw` and
    `boot` print the System Monitor's report (kosh/run.c). KTESTs
    (`src/proc/commands_test.c`) run every self-test and the shared
    option rules: 67/67 pass in QEMU (with kosh and the layout test).
    The keyboard layouts are listed once for Settings and `keymap`
    (user/include/keyboard_layouts.h; a KTEST keeps it equal to the
    kernel's table).
    Left in the kernel shell for now, each refused cleanly by its
    program ("type it in the kernel's console"): `mem map`/`mem check`,
    `cpus tlb`/`cpus locks` (stage 4's diagnostics calls), `battery
    simulate` (a test fixture of the kernel, kept there on purpose); the
    others moved in stage 4 (below).
  - Stage 4 (owner's order, 21 December 2026: the session and accounts
    first, then homes, diagnostics, disks last), **done** on
    wip/shell-out (22 December 2026) except the raw sector read for
    `image`, which waits for the owner's choice (K491):
    - `lock` and `logout` as programs. LOGIN_LOCK and LOGIN_LOGOUT now
      also take the person logged in from a program at the keyboard
      (`process_at_keyboard`: in a terminal, the terminal's job in front
      in the window in front; otherwise the screen's foreground); one in
      the background is refused, and agents always are. KTESTs in session/lock_logout_test.c.
    - `su` and `sudo` on a new narrow call, PROCESS_SPAWN_AS
      (abi/process.h; owner's choice): one program as account NAME
      after NAME's password, checked as at the login screen (its
      waits); the built-in password opens nothing (-ENOKEY, said only
      after the right password); never service accounts; never agents
      (gate and call); only from a program at the keyboard
      (`process_at_keyboard`; a desktop program without a terminal is
      refused, since every desktop app counts as the screen's
      foreground); root types none. Honest limit: a program at the
      keyboard can still try passwords, bounded by accountk's waits and
      logged. The credentials come from
      the password check, the request is copied once and the password
      wiped; the child gets the account's own environment and the
      caller's folder only if the account may enter it. Every start and
      refusal is a "run as" security event. `sudo PROGRAM ...` runs it
      as root (refuses kosh's own commands, su and sudo); `su [NAME]`
      starts kosh as NAME and `exit` comes back. A program asks "may I?"
      (request at 0) before any password prompt. A start that fails
      after the right password is logged and reported as -ENOEXEC (or
      -EUNTRUSTED), never as a wrong password; program names in the log
      have control characters replaced. KTESTs: session/run_as_test.c
      with user/programs/runastest, and termtest's `su` (kosh -> su ->
      kosh -> exit in a terminal window). Not directly tested: the
      -EACCES/-EPERM -> -ENOEXEC mapping, the encrypted-home -ENOKEY.
    - The keyboard's hand-over is a stack now (proc/handover.h, 16
      deep) for a terminal and for the screen: with one "handed by",
      kosh -> su -> kosh left nobody with the keyboard after `exit`.
      KTESTs in proc/handover_test.c.
    - Reviewed by a fresh agent (security): the foreground gate, the
      two meanings of -ENOKEY, mislabelled spawn failures and log
      injection were true and are fixed. `su root` never offers the
      recovery key when the store is locked (owner, 21 December 2026):
      that stays with the login screen and the rescue console.
    - SYS_ACCOUNT (95, session/account_sys.c): root's create (with the
      home), delete (home kept as NAME.old or deleted; root and the
      account logged in refused) and set-password, plus a status read
      for anyone (root's built-in password flag for root only). Never
      for agents. `users [list|create|delete]` and `passwd [NAME]` (own:
      LOGIN_PASSWORD; root: anyone's) on it; passwords are typed twice
      at the keyboard without echo (command_read_password: never an
      argument, a pipe or a file; ENOTTY added).
    - Settings > Users no longer drives a hidden kernel shell: the page
      and `settings --create-account/--delete-account` (the root
      dialog's) call SYS_ACCOUNT and LOGIN_PASSWORD on a thread.
      Settings still uses the hidden shell for apps and About (later).
    - `homes` as a program (user/commands/homes.c) on five new SYS_DISK
      ops (abi/disk.h DISK_HOMES_*; session/homes_sys.c): STATUS,
      SETUP (a named partition, in keepfiles' background job and
      followed with DISK_KEEP_STATUS, the recovery key handed over
      once), RECOVERY (a new key with root's password; the answer's
      place is written before the key changes), RELEASE and ATTACH. Root
      only, never an agent (refused by name and by the agent gate).
      `homes stick ...` uses the DISK_KEEP_* calls the Keep files window
      uses. A partition is confirmed by typing its name at the keyboard
      (command_confirm; never from a pipe). KTESTs in
      session/vault_test.c (homes_calls_*) and the program's selftest.
      The kernel shell's `homes` stays until stage 5 (its tests too).
    - Diagnostics and disks (21 December 2026): `log` and `crashes`
      (LOG_PREVIOUS_PATH), `profile` (STATS_PROFILE), `selftest`,
      `bootcheck` (HWINFO_BOOT_CHECK: the boot files hashed again, root
      only), `memtest` (STATS_MEMTEST: one pattern over a slice of free
      memory per call, mm/memtest.c shared with the rescue console;
      Ctrl+C stops between calls), `mem map`/`mem check`
      (STATS_MEMORY_MAP/_CHECK), `cpus tlb`/`cpus locks` (STATS_REPORT),
      `acpi` (STATS_ACPI_REPORT; the text from drivers/acpi/acpi_report.c,
      shared with the rescue console), `power report` (only HWINFO
      answers; HWINFO_ENERGY's index HWINFO_ENERGY_FRESH_BATTERY asks
      for a battery reading, rate-limited by the driver), `df`, `mount`,
      `umount`, `eject` (VOLUME_MOUNTS, _MOUNT_AT, _UNMOUNT), `disk`
      (the partition editor on the Disks app's SYS_DISK jobs; typed-back
      names at the keyboard only, `--preview`, `--json` for list, show
      and jobs) and `fsck` (a mount path or device, run as `disk check`).
      The disk manager's check now covers exFAT (repaired unmounted,
      mounted again after) and ext4 (checked while mounted, not
      repaired); DISK_REQ_EXT4 formats ext4. Every diagnostic call is
      root's and refuses agents (-EACCES). Each program has its
      self-test in `commands_test.c`; new KTESTs for boot check, memtest
      and the disk manager's exFAT/ext4 paths.
    Reviewed by a fresh agent (security, 22 December 2026), every claim
    checked against the code: VOLUME_UNMOUNT's doc said the device is
    not marked ejected while the code (on purpose, as the shell's
    `umount`) marks it: the doc is fixed; SYS_ACCOUNT ignored its fifth
    register and cut the op to 32 bits: both refused now, with
    `abiprobe reserved` rows; DISK_HOMES_RECOVERY/ATTACH left a part-
    copied password on the stack when the copy faulted: wiped now; the
    ACCOUNT_DELETE race with a login is K496; the idle-time leak K473
    leaves is K494. True and accepted for root: memtest takes all free
    memory but its reserve, the allocator check holds every lock, an
    ext4 check may take about 150 MiB of kernel heap (each bounded and
    refused cleanly). Noted for the owner: a person's `su` may send
    SIGKILL to the root program it started (as Ctrl+C does on Unix).
    Left in the rescue console for now: `image` and `recover` (K491).
    The kernel shell's copies stay until stage 5 cuts it down.
    Not yet wired: the Terminal and console still start the kernel shell
    (stage 2), so these programs run from `kosh` or by path.
- [ ] G9 `user/lib`, `user/gfx`, `user/wm`, `user/look`, `user/musl`
- [ ] G10 the services (initk, securityk, sessionk, netk, accountk, diskk) and the desktop
- [ ] G11 the apps and programs in `user/programs`
- [ ] G12 `tools`, `tests`, the build: warnings, sanitizers, fuzzers, test coverage

### The toolkit (TK0-TK10)

Kovalen's one toolkit for every app, designed in docs/TOOLKIT.md
(December 2026, agreed in principle with the owner): declarative
(state, view, update) on a retained element tree; a plain C interface
with rules that keep it stable and callable from C#, Rust and Lua;
the look in one theme of named tokens; the system owns Open/Save,
password fields and root prompts; keyboard, scaling and an
accessibility tree from the first version. One toolkit only: programs
ported with their own interface (egui) run as ported apps, never as
system apps or in the SDK. C# later through .NET NativeAOT for
linux-musl-x64 (no JIT: W^X, K92). Closes K15.

- [x] TK0 Design reviewed (owner, December 2026): Kovalen UI; static until 1.0, then shared; light theme in TK2; before the Rust step; keep today's look (reference apps amended December 2026: Task Manager, Paint, System Monitor, Disks, Files, Notepad, Music, Calculator, Calendar, Photos, Settings, Search; conflicts decided with the owner); full styling for app developers; ready for an IDE
- [ ] TK1 Reference images of today's apps; the dark theme measured from them. Core: element tree, diff by id, layout, events, focus, theme tokens, headless rendering. **So far (16 December 2026, wip/kui-tk1):** reference hashes for Calculator, Calendar and Disks (user/include/golden.h; the other nine apps before they move); the default look of every control and size decided by the owner from rendered sheets, eight batches and about 50 controls (docs/DEFAULT_LOOK.md, tools/look_sheets.c), complete on 16 December 2026; the theme files: res/themes/dark.theme (the decided look, equal to the built-in theme) and res/themes/light.theme (light colours chosen to keep WCAG AA; approved by the owner on 16 December 2026), the token list (user/kui/tokens.h, 96 tokens, six button faces added with the core) and a strict reader (user/kui/theme.c) with host checks (kui-host-test) and a fuzzer (fuzz-kui-theme). **The core** (user/kui/kui.h; TOOLKIT.md section 5 has the C spelling): the element tree described each frame, ids by key or place, the diff by id (only changed elements are redrawn; input that changes hover, press, focus or scroll redraws without a rebuild), layout (row, column, stack, grid, scroll; fit, fixed, grow by weight; padding, gaps, alignment, min/max; points times the scale), input (pointer, wheel, Tab order, Enter/Space, scrolling keys), the decided button and focus ring drawn from tokens, headless rendering, limits (elements, depth, text space: refused cleanly, the frame still drawn), and the AI groundwork: the meaning tree as versioned text (C1, `kui_meaning`), messages that say who acted (C2: person, program or agent) and `kui_act` with its refusals. C3 (the undo hook) moves to TK3 with update(); C5 is the agent tokens. Tests: tests/host/kui_core_test.c (layout to the pixel, the diff's promise that painting the damage equals painting everything, input, actions, limits, the meaning text, four golden images of a sample window in both themes at 100% and 150%), the fuzzer fuzz-kui-tree (random frames, events and actions, the same promise checked after each), and the kernel test the_toolkit_draws_its_sample_as_on_the_host (kuitest: the same four hashes drawn on Kovalen). The fuzzer found a bug in user/gfx: gfx_draw_line cut lines at the clip, so a line redrawn in part landed on other pixels (seams in partial redraws); it now cuts at the surface's edge (pixels of lines inside the surface unchanged), with a test. Left for TK2 on purpose: the other elements, scroll bar dragging and horizontal scrolling, text shrinking in rows (use GROW for text that should wrap)
- [ ] TK2 The first elements, each with keyboard use, an accessibility role and golden images; styling (app themes, style classes, per-element properties, templates that replace a control's look, custom painters); the light theme **So far (16 December 2026, wip/kui-tk1): TK2a, the control framework.** Templates are trees of elements (the owner chose WPF's way, option B): a control keeps its behaviour in C (pointer, keys, messages with the new value, the meaning tree, the focus ring, which an app can't hide) and the toolkit puts its template's parts under it each frame (user/kui/templates.c; kui.h "templates"). Parts change look by state through setters (hover, pressed, focused, disabled, checked; looks only, never places, so a state change redraws without a layout) and take the control's own style where they bind it. Styling: per-element setters, style classes (kui_class_add), the program's own templates (kui_template_add, checked and copied), theme-token sizes (KUI_SIZED). The button became a template and draws the same pixels (100% unchanged; at 150% one pixel more of a letter's soft edge, which TK1 cut off); new controls: check box, switch, radio (the decided batch-1 look, three switch tokens added to both themes). Tests: host tests (built-in templates checked, a controls scene's golden images in both themes and at 150%, toggling by pointer, keyboard and agent, the class's look by state, 25 refusals of bad classes, templates and setters), the fuzzer with controls, classes and templates (it found two places where drawing reached outside an element's damage area - a letter's soft edge and a check mark in a thin box - both fixed with tests), and kuitest on Kovalen (7 pictures, passed in QEMU). **TK2b, the simple controls:** link, badge (a count; info, warning, error, question), separator, progress bar (fill by value, warning and danger colours at the program's levels), slider (drag, arrow keys, an agent's `kui_act_value`), segmented control (arrow keys choose), busy spinner (its arc turned by .value; kui_run will move it in TK3, and "reduce motion" stills it in TK9), icon button (a mark or an image), image (scaled to fit), info bar (Calendar's banner, the band a mix of two tokens so it follows the theme). The framework grew parts that follow the control's value (KUI_FILL_VALUE, KUI_FILL_POSITION), level states (warning, danger), mixed colours (KUI_V_MIX), parts that show fixed text, the control's mark or image, and eight tokens (track, slider and progress tracks, knob, link) in both themes. A fix found by the tests: `.variant` above 3 was reset to 0, so the question badge and icon button showed the wrong template (a test checks their sizes now). Left out on purpose and placed: the spin box moves to TK2c with the text box it is made of; the segmented control's hairlines between unchosen parts and an image's rounded corners (DEFAULT_LOOK says "an app may set a radius") come with TK2f. Tests: a third scene's golden images (dark, light, 150%), the slider by pointer, keys and agent, segments by arrows, refusals, the meaning tree's values; the fuzzer with every new kind and wild value ranges; kuitest on Kovalen. **TK2c, text:** the text box (and search: a magnifier, Esc clears), the password box, the text area and the spin box, in the decided look (an "editor" template part draws the text, the selection and the caret). The program owns the text: each edit sends the new text; the toolkit keeps the caret, the selection, the scroll and its own copy while edit messages are on their way, so typing faster than the program draws loses nothing, and once they are taken the program's text has the last word. Editing follows look/edit.c's rules (rewritten in the toolkit, which also builds for the host and musl): characters by UTF-8, Shift selects, Home/End, Backspace/Delete, Ctrl+A/C/X/V through the platform's clipboard (struct kui_clipboard; kui_run wires Kovalen's in TK3), a pasted second line left out of a one-line box, .max_length cut at a character. The password box is the system's (TOOLKIT.md section 9): never restyled, never in the meaning tree's text, never copied or cut, never typed by an agent, its bytes wiped whenever given up; its eye shows it only while held. Agents type into text boxes with kui_act_text (refusals: a password, disabled, newlines in one line, broken UTF-8, too long). Bugs the tests found and fixed, each with a test that fails without the fix: editor text drawn without a colour (invisible); a queued message's text pointing into a buffer that later moved (now filled in when taken); an agent's text not redrawn until the next frame (the fuzzer). Not in TK2c, on purpose: undo inside a box (with C3, TK3), the caret's blinking (timers, TK3), word-by-word moves and double-click selection (TK2f), wrapping in the text area (it scrolls sideways; Notepad keeps its own editor until TK7). Tests: the text scene's golden images (dark, light, 150%), typing, selecting, clipboard, limits, Enter, Esc, the password's rules, the spin box by keys, typing and chevrons, the text area's lines, agents; the fuzzer with typed bytes, Ctrl keys, a clipboard and agents' text; kuitest on Kovalen. **TK2d, lists:** the list (rows), the table (column headers that sort, with a chevron), the tree (fold chevrons, 18-point indents), the data grid (lines between all cells, the current cell outlined in the accent, the chosen row's faint face; a cell being edited is the program's text box in it) and the icon grid (104 x 100 tiles that wrap), in the decided look (rows A1, header A, tree A, data grid B, tiles A; one new token, row-chosen). A list holds .count items but its program describes only those in sight: kui_list() returns the range from the last frame's scroll and size, items are a fixed height, and a scroll asks for a new frame (KUI_REBUILD). Lists scroll past the pixel limit (to 2^30 pixels, about 38 million rows; a test goes to the end of five million). The list is one Tab stop; arrows, Page Up/Down, Home/End choose (and scroll), Enter activates, Left/Right fold in a tree (the program decides what folding means); clicks choose and give the list the keys; agents choose with kui_act_value. Bugs found and fixed, each with a test that fails without the fix: an item relying on its list's message sent nothing when clicked; a scroll bar narrower than its scroller was drawn outside it (left behind when it went; the fuzzer). The fuzzer's own harness read typed text past its input (an initializer's order isn't fixed in C), which made one case unrepeatable; found with valgrind, fixed, and the corpus is clean under valgrind. Not in TK2d, on purpose: several items chosen at once and double-click (with timers, TK3), columns resized by dragging (TK2f), items of different heights. Tests: the lists scene's golden images (dark, light, 150%), the range, clicks, keys, the wheel, headers, the tree, cells, tiles, agents, five million rows; the fuzzer with lists of any count (to billions) and items in and out of range; kuitest on Kovalen (16 pictures). **TK2e, pop-ups and bars:** layers (pop-ups above the window: a menu, a drop-down's list, a tooltip, a dialog), placed by an anchor element (below, flipped above when there is no room; beside, for a submenu; over; at a point; centred) and kept inside the window; menu items (a shortcut on the right, a tick, a submenu chevron, disabled), the menu bar's titles, the drop-down (its list marks the chosen row with an accent bar), tabs (plain, and page tabs that join the page under them), the sidebar's navigation items, and the bars (menu bar, tool bar with its line, status bar), in the decided look (batches 3, 4 and 9; four new tokens in both themes: the dim behind a dialog, the flyout and dialog shadows, the chosen tab). The program keeps whether a pop-up is open: a click outside it, or Esc, sends KUI_WHAT_CLOSE (and the click goes no further), and the program leaves the layer out of its next frame. A new pop-up takes the keys (a drop-down's list on its chosen row, a menu on its first item) and gives them back where they came from when it goes; a dialog is modal (the page behind is dimmed and takes no clicks, Tab stays inside it). Keys: arrows move in menus, tabs and the sidebar; Down opens a menu title, Right a submenu, Left asks to close it. The meaning tree lists pop-ups under the window with their roles (menu, listbox, tooltip, dialog; menuitem, menutitle, dropdown, tab, navitem). Bugs found and fixed, each with a test that fails without the fix: a menu gave the keys to its ticked item instead of its first; a pop-up's items were all placed on one spot (a layer is a column now), and they didn't span the menu, so the hover band was short and a submenu opened over its menu; a change of scale (or theme) between frames redrew the last frame at the new size but kept each element's old area, so a pop-up closed afterwards left the rest of its shadow behind (the fuzzer; the frame is now laid out again at once); a grid cell with no height drew its line a pixel above itself (the fuzzer, from TK2d; its lines are clipped to the cell now). Tests: the shell scene's golden images (menu with a submenu, dark, light and 150%; the dialog, dark and light; the open drop-down with a tooltip), clicks outside, Esc, keys in menus, tabs and the sidebar, the dialog's modality and focus, focus coming back, the meaning tree; the fuzzer with layers of every style and placement (anchors there or not, points near +/-2^31) and every new control; kuitest on Kovalen (22 pictures). Not in TK2e, on purpose: a tooltip shown after a pause (timers, TK3: the program shows one today); menus opened by hovering a title or an item (TK3, with timers); type-to-find in a list. **TK2f, layout and feedback** (TK2f was split in two to keep each step reviewable; the calendar, the date and time pickers, the colour picker, word-by-word moves and column resizing are TK2g): the card (look_card), the group box (its title above as a caption in capitals, then a card), the expander (System Monitor's groups: a header with the chevron and the label, bold, the content indented under it; the program keeps whether it is open, and the block runs only then), the splitter (a 1-point line; under the pointer and while dragged a hover pill with a three-dot grip; its value is the size of the pane before it in points, dragged from where it was taken, keyed by 10 points, Home and End, set by agents; kept in .min-.max or the parent's room), the breadcrumb (B: bare crumbs, a chevron between, the last bold; the room after them asks the program to show a text box for the path), the empty page (Files': a big grey sign a third of the way down, the title and a hint; one new token, empty-glyph, in both themes) and the notification toast (a layer in the window's bottom-right corner, 10-point corners, the sign, the title, the time and the body; a click sends it away; it takes neither the keyboard nor Esc, and clicks elsewhere leave it). Two items from TK2b are done too: the segmented control's hairline between two unchosen parts, and rounded corners for images (.radius, soft-edged, any size up to half the picture; each corner row is drawn over a copy of what was under it and mixed back by coverage, so no memory is taken). Problems found in the pictures while building it and fixed before the commit (the golden images now hold them): a check mark in a big box drew thicker with the new big-sign rule (only signs of 32 points and up draw thicker, and the check keeps its size); a 150% round picture was cut by a 32-pixel corner limit (now drawn a row at a time, up to 256 pixels). Not in TK2f, on purpose: the splitter's pointer shape and Ctrl+L for the path wait for the window wiring (kui_run, TK3). Tests: the layout scene's golden images (dark, light, 150%; an empty page, dark and light), the splitter by pointer (taken anywhere, nothing sent until it moves, kept in range), keys and an agent, crumbs and the room beside them, expanders by pointer and Enter, the segment hairline moving, a rounded picture's corner, curve and middle pixels, the toast's place, size and rules, the meaning tree (separator, crumb, status, the group's caption), a group caption cut at a UTF-8 character's start; the fuzzer with every new kind, the containers and a path past its 64-crumb limit; kuitest on Kovalen (27 pictures). Next: TK2g. **TK2g, choosing values:** the calendar (A, the taskbar's: the month bold with < >, weekday initials with the weekend fainter, six weeks of 38 x 30 days from Monday; today a solid accent circle, the chosen day a faint one, other months' days grey, a dot under days with events; one Tab stop: arrows move a day or a week, Page Up/Down a month, Home/End the month's ends, and the chosen day is ringed while the keys move it; agents choose with kui_act_value), the date picker (A: the text box for YYYY-MM-DD and a calendar button; the program opens the calendar in a new flyout layer anchored on the picker, which kui_date_picker returns), the time picker (A: a spin box variant shown and typed as 24-hour "14:30", also "1430" and "9"; impossible times are refused), the colour picker (B: round swatches, the chosen one ringed with a gap, arrows between them, "More colours..." asks the program; the system colour dialog comes with TK5), word-by-word moves in text boxes (Ctrl+arrows, with Shift to choose, Ctrl+Backspace/Delete; a password moves to its ends, so its words don't show) and column resizing (the splitter now sizes the element before it, so between two table headers it sizes a column). Dates are YYYYMMDD numbers with helpers for programs (kui_date_add_days, _add_months, _parse, _format; date.c, Hinnant's public-domain day-number algorithms, years 1-9999). A pop-up placed ABOVE now goes below when there is no room, as BELOW goes above. Bugs found and fixed, each with a test that fails without the fix: a control given a width or height smaller than its template drew its template's size over its neighbours (a text box is 200 points wide and a text area at least 100 tall unless told otherwise; the text scene's read-only box, given 160, had drawn 200, and its text area, given 90, 100, since TK2c: its golden images changed); the variant limit of 4 reset a toast (5) and a day's bits (up to 15) to 0 (now per kind). The fuzzer's own harness overflowed a signed shift in the new cases (fixed there). Not in TK2g, on purpose: the taskbar calendar's year and decade views and week numbers (with the desktop's calendar, TK7), Home for today in the calendar (the program knows today; Home/End go to the month's ends). Tests: the choosing scene's golden images (dark, light, 150%; the date pop-up, dark and light), the date helpers (month ends, leap years, 1900 and 2000, the range's ends, parsing), the grid's days and sizes, clicks and every calendar key, the month buttons, agents, times typed and refused, swatches by pointer and keys, word moves and deletes, the column splitter, the pop-up's place and keys, the meaning tree, a bad month and year 1; the fuzzer with months of any value, pickers, swatches, days, time boxes and calendars with anything in them; kuitest on Kovalen (32 pictures). Next: TK3 (kui_run, timers, the undo hook, multi-select, double-click). Templates in text form come with the layout files (TK3b).
- [ ] TK3 The declarative C API (`kui_run`, view/update, `kui_post`, timers) **So far (16 December 2026, wip/kui-tk1): done, but not yet booted on the Legion.** An app is a state, a view and an update (user/kui/app.c; TOOLKIT.md section 5 shows it as built): each message - from an element, a timer or `kui_post` - goes to update, and the view is described again only when something changed, so an idle app costs nothing. Timers (`kui_timer_start`/`_stop`, up to 32; a repeating one that falls behind fires once, not in a burst). `kui_post` from any thread (a ring of 256 under a short spin lock, then a wake: kui_run writes a byte into a pipe its loop watches; standalone, without a desktop, the loop looks every 50 ms). **The undo hook (C3):** update calls `kui_undoable` and the toolkit keeps the plain-data state as it was before that message; Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z (or `kui_undo`/`kui_redo`, also from an Undo button's update) move through the steps; typing into one text box is one step; at most 100 steps and 32 MB; each step keeps who acted and the agent's id (`kui_undo_peek`), so an agent's changes can be shown and taken back (docs/AI.md "undo and recovery"). `kui_run` (user/kui/run/kovalen.c, Kovalen only): the window, keys turned into characters in the person's layout and into shortcuts, the pointer and the wheel, the window's focus, the session's clipboard (from TK2c's hook), the pointer's shape (an I-beam over text, resize arrows over a splitter: `kui_cursor`), and the X (the app's close message, or quitting). The core gained time (`kui_tick`): the caret blinks while a text box has the keys and rests after 10 seconds without input (an idle screen wakes no one), spinners turn once a second at the screen's pace, and events carry their time, so a double-click activates a list's item and chooses a word in a text box (TK2c's deferred item). The first apps: `kuicounter` (a counter with undo, redo and a timer) and `kuitodo` (a to-do list: type, Enter, tick off, delete, clear, undo), each with `--selftest`. Fixed before the commit: the counter's self-test expected a late repeating timer to catch up in a burst (by design it fires once). Not in TK3, on purpose, now **TK3c**: several items chosen at once in a list, a tooltip after a pause, menus that open on hover, window shortcuts (Ctrl+L for a path, the menu bar's Alt keys); the system theme and scale settings are debt K481. Tests: host tests (both apps' self-tests; frames only when needed; timers early, due, late, stopped, too many, bad; 800 posts from four threads in order, wakes, a full queue; undo by keys and calls, an agent's step, the redo list cleared, the 100-step limit, an Undo button's message no step; typing as one step; Enter and double-click in the to-do list, slow clicks not a double; the caret's blink, its rest after 10 s, spinners, the pointer's shape, a double-clicked word), the fuzzer with event times and ticks (it checks the toolkit never sleeps past a blink), and on Kovalen: `kuicounter --selftest`, `kuitodo --selftest`, and **the app in a real window** - the kernel test starts the desktop and `kuitodo --window-test`, presses Tab, M, I, L, K, Enter and Ctrl+Z as the keyboard driver would, and the app exits 0 once its view saw the item added and the Add undone (the_toolkit_runs_an_app_in_a_window). Next: TK3b (the catalogue and layout files) or TK3c.
- [ ] TK3b The element catalogue and layout files (for a designer), fuzzed **So far (16 December 2026, wip/kui-tk1): done, but not yet booted on the Legion.** The catalogue (user/kui/catalog.c, `kui_catalog`): the 41 kinds and the 18 conveniences built from them (slot, card, group, expander, dialog, menu, separators, bars, tab page, segmented, empty page, info bar, time picker), and 56 properties (type, range, default, whether a file may bind it; five only for a template's parts), each element's variants, message, states and meaning-tree role. docs/KUI_CATALOG.md is generated from it (`make kui-catalog-doc`). The headers stay hand-written and the tests hold them to the catalogue; the bindings (TK6, TK10) will be generated from it. Layout files are XML, XAML's way (the owner chose B of three formats shown side by side). They hold a view, style classes and templates in text form (the PLAN's TK2g note): `kui_layout_load` checks everything with the line and the reason. xml.c reads only a strict part of XML: UTF-8 checked, no DTD or entity definitions, the five entities and `&#N;` only, no CDATA, no processing instructions, no namespaces, one root, no mixed text. Limits: 1 MiB, 8192 elements, 64 attributes, 4096-byte values, nesting 48 in a view, 256 message names, 256 anchors. Our own parser rather than expat: xml.c says why, and the fuzzer covers it. `kui_layout_save` writes one canonical form, a fixed point. `kui_template_save` writes any template, built-in ones too, so a designer starts from the real look. `kui_layout_install` adds the file's classes and templates to a ui, and `kui_layout_view` describes the view in a frame. `{name}` binds a text, number or true/false property to the program's state, clamped to the property's range. Messages are names the program maps. `<slot key>` takes the program's code (a list, a picture, a painter: what a file can't hold). Anchors name an earlier element's key. What is missing at view time (a message, a value, an installed template) is reported (-ENOENT, -EINVAL) and the rest is still described. The counter example also exists as a layout file: `kuicounter --layout` runs it, and `--selftest` runs both versions and checks the file is already canonical. Tests: the host tests check the catalogue against the code (one entry per kind; control, input and checkable traits as style.c; roles as meaning.c; each enum's words) and against docs/KUI_CATALOG.md. The counter's file draws exactly the C view's pixels with the same meaning tree, in three states, at 100% and 150%. All 41 built-in templates survive save and load field for field, and save to the same bytes again. A file with every element a file may hold loads, saves to a fixed point, and is described with no error (the slot filled once, the shut expander's content left out, the menu under its anchor, a field's message carrying the program's number). Missing messages, templates and bindings are reported. 104 bad files are refused with their line and reason (encoding, XML, structure, values, names, bindings, classes, setters, templates, limits), and every prefix of a good file is refused cleanly. A new fuzzer, fuzz-kui-layout: a refusal must give a message; an accepted file must save to a fixed point and be described and drawn twice without fault. Review: an independent review by a fresh agent (the folder's own owner review is still to come). It found no memory-safety problem; it checked the pool's bound, the stacks and the slots, and ran 6.3 million mutated files under ASan. Each of its points, checked against the code: (a) true: a bound label on an element that holds elements was saved as content, so the saved file no longer loaded; it is now saved as text="{name}". (b) true: 40 nested groups loaded but were too deep for kui (a group or an expander opens two levels); the load now counts kui's levels, up to 56, leaving 8 for the program, and refuses more than 16 pop-ups. (c) true: a key like kui-title clashed with the toolkit's own; keys starting kui- are now refused. (d) true: pop-ups are the window's children, so their keys clash with the view's root and the other pop-ups, not with the siblings written beside them; the check follows that now. (e) true: template parts took properties their element doesn't have (text on a row); a part now takes only its element's own properties and the part ones, and the built-in templates showed that text, box, mark and editor parts need pad, which the catalogue now lists. (f) true: markup inside <?xml ...?> was let through; now refused. (g) true but harmless: white space written as &#13; or &#9; at a text's ends is trimmed like any other (documented; text="..." keeps it). (h) true: a failed kui_layout_install leaked its template list on a retry; it is freed now, and kui.h says what a failure leaves behind. Each fix has a test that fails without it, and the fuzzer now also traps when kui_end fails on a loaded file for anything but a class the file doesn't define. Fuzzing: 4 x 5 minutes before the review (15.7 million runs) and 4 x 5 minutes after, with no crash; valgrind is clean over the corpus (452 files). On Kovalen in QEMU: the 5 toolkit kernel tests pass (the counter's self-test runs both versions). Next: TK3c, or TK4 (Calculator, Calendar and Disks on the toolkit).
- [ ] TK3c What TK3 left for later: several items chosen at once, tooltips after a pause, menus that open under the pointer, window shortcuts and the menu bar's Alt keys **So far (17 December 2026, wip/kui-tk1): done, but not yet booted on the Legion.** TOOLKIT.md section 5, "Added in TK3c", describes each part. A list with `KUI_MULTI` takes Ctrl, Shift, Ctrl+Shift, Space and Ctrl+A. The program keeps the choice and the current item (ringed); messages say TOGGLE, RANGE (`.value`-`.last`), RANGE_ADD, ALL or CURRENT; agents use `kui_act_choose`. `.tooltip`: the toolkit adds the tip itself after 500 ms (`kui_tick_did`: KUI_REBUILD), below the element, in the decided look (bold, with the element's shortcut under it). Menus: another bar title opens under the pointer while a menu is open; a submenu opens after 400 ms, and resting on another item closes it. Keys: `.shortcut` and the new `kui_command` (no look; role command in the meaning tree, which also gains `tip=` and `shortcut=` at the end of a line and the state `multiple`); a dialog keeps the window's shortcuts out; the focused element keeps its own keys; the breadcrumb's path box takes Ctrl+L; `kui_shortcut_name`/`_parse`. Access keys, as the owner chose (option A, Windows' way): `&` marks the letter, underlined only while Alt is held or the menus are used by keys. Alt+letter, F10, Alt alone, letters on the bar and in a menu (several with one letter take turns). kui_run sends F1-F12, the modifiers' changes, and left Alt pressed and let go alone (right Alt stays AltGr). Layout files gained `tooltip`, `shortcut` (`Ctrl+L`), `multi` and the `<command>` element. The to-do example has a Delete command and a tooltip. Tests: host tests for each part. Several at once: clicks with each modifier, every key, the ring, the meaning tree, agents and their refusals, a list of one still ignoring modifiers. Tooltips: not before 500 ms, the tick's wait, the place, the next one at once, a disabled element's tip, hidden by a press and not back while the pointer stays, through the app loop. Menus: the bar under the pointer, a closed bar staying shut, a submenu at 400 ms and closed from another item. Keys: commands, F5, Ctrl+L, disabled ones, unknown keys left to the program, a text box keeping its keys, a dialog keeping the window's out, an agent pressing a command, names and parsing with their refusals. Access keys: names without the marks, Alt held underlining only the bar (painting the damage equals painting everything), Alt+E, F10 there and back, Alt alone, a letter on the bar, Esc, letters in a menu with turns. Pictures were checked by eye: the menu opened by keys with its letters underlined, and a tooltip. The tree fuzzer gained modifiers events, F keys, Alt alone, tooltips, shortcuts (bad ones too), commands, marked labels and `kui_act_choose`. Six new layout refusals. On Kovalen: the toolkit's kernel tests (the to-do self-test presses Delete and waits for a tooltip).
- [ ] TK4 Calculator, then Calendar and Disks moved over, matching their reference images **So far (17 December 2026, wip/kui-tk1): the Calculator.** It draws through the toolkit (user/programs/calc/view.c, its view and update; main.c starts kui_run_app). Its three reference pictures (standard, expression, history) come out the same, pixel for pixel, as before the move, so no difference needed accepting. Calculator code went from 1,168 lines (ui.c, ui.h, main.c) to 980. The keys are kui buttons with the calculator's own templates: faces by state, a "flashing" twin for a key typed, labels sized to the key. √x and ⌫ are custom controls drawing their signs; the display, history entries, the bin and the standalone close button are painters. What the move gave it: Tab reaches every key, agents see every key and the display in the meaning tree, and its shortcuts are commands (Copy, Paste, the memory keys, Clear history). The toolkit gained what this needed: `.font_size` (the token's style at any size: TOOLKIT.md 6b), painters given their element's state (`paint_state`: hover, pressed), `kui_frame_points`, the app's `keys_msg` (keys no element used: KUI_WHAT_KEY, KUI_WHAT_TEXT), its `setup` hook (templates, classes, layout files before the first frame), and GROW room shared by edges, so leftover pixels are spread (the lists scene's 100% pictures moved by a pixel: hashes updated, the difference checked by eye). Behaviour changes, each small: the keypad types digits only with Num Lock on (kui_run has no keypad keys yet), and Shift+Insert / Ctrl+Insert no longer paste and copy (Ctrl+V / Ctrl+C do). Tests: the Calculator's self-test gained a window test (buttons, typing, the flash and its timer, √x by an agent, disabled keys refusing, Ctrl+M flashing MS, a history entry recalled, Ctrl+Shift+D, the meaning tree), and passes on the host under ASan (22,761 checks); kui host tests for each new piece (sizes at 100% and 150%, the state painter redrawn hot and pressed, the edge sharing against the calculator's formula, keys to the app, setup and its error). **Calendar (21 December 2026):** its tool bar, search box, banner and dialogs are kui controls; the body (month, week and day views, search results) is one custom element that draws as before (views.c) and follows the pointer itself with the new `KUI_TRACK` (hover, press with double-clicks, drag, release, wheel: TOOLKIT.md section 6), so moving an event by dragging and double-clicking to create one work as before. field.c, Calendar's own text box, is gone: the editor's boxes are kui text boxes (selection, clipboard, undo come with them). App code went from 2,111 lines to 1,943. The month, week and day pictures are the old ones pixel for pixel except the tool bar's search box and chevrons; the editor's layout is the old one. The differences the owner accepted on 21 December 2026, shown side by side: the decided text box (B: lighter face, a bottom accent line when focused), the decided colour picker (B: swatches 30 apart, not 34) and the toolkit's 16-point chevrons. The move found a toolkit bug: dialogs lacked look_dialog's faint edge (dialog look A); the new `dialog-border` token draws it (dark #606060A0, light #0000001F), and the two shell-dialog sample hashes changed by it. Calendar's tabs use its own copy of the tab template without the side padding, so "Month" fits the 60-point tab as before. The `setup` hook now gets the app (for timers: Calendar's two-second poll). Tests: kui host tests for KUI_TRACK (hover and leave, one click and a double-click and a third press, drag outside the element, release elsewhere, focus lost mid-press, the wheel held to 100 lines, an element removed while held, the flag dropped without a message or on a button); the layout catalogue lists `track` (custom elements only; refused on a row); the tree fuzzer now sets every flag bit and one undefined: 5 minutes (317,616 runs) and the quick run of all three kui fuzzers, no crash. Calendar's self-test gained a window test (tool bar, tabs, keys, Ctrl+N typed and saved to a real file and read back, problems moving the keys to the right box, Ctrl+F and the search, the body's wheel, click, double-click, a drag moving an event a day and two hours, a click opening it, the close button); it found two path bugs (Ctrl+F and / didn't reach the search box; a problem in the end time didn't focus its box), both fixed. On Kovalen in QEMU: `the_calendar_app` 2/2 (380 checks). **Disks (started 21 December 2026):** the owner chose to add two controls to the toolkit, the partition map as a share bar and the tool button (icon and text), and to keep the sidebar's disk items and the banners as Disks' own templates (TOOLKIT.md section 6). The toolkit also gained menus by right-click, the Menu key and Shift+F10 (`KUI_WHAT_MENU`, `KUI_ACT_MENU`), and a gap between a list's items (`.gap`, for the sidebar's disk items). Tests: kui host tests for the share bar's widths (Disks' old map tests moved over: proportions, the minimum, too many for the minimum, 2^40 and 2^64 sizes, the remainder, 150%), its input (click, keys, agents, disabled, no message), its meaning tree and pixels (bands, outline, accent, hatching, hover, placeholder), the menu message from each source, the list gap (height, scrolling, paging, reveal), and the tool button (width, tinted icon, disabled, label untinted). They found a share-width overflow with the largest sizes (fixed: one shift for all). The tree fuzzer (5 minutes, 311,767 runs, and 2 more minutes after the list gap; the layout fuzzer 5 minutes, 2.8 million runs; no crash) now builds share bars, tool buttons, right-clicks, the Menu key and the menu action; it found a share squeezed to nothing that still painted its top band (fixed in layout and paint; the input is now a permanent seed). **The move (21 December 2026):** Disks draws through kui (user/programs/disks/view.c, the view; main.c, the update and the kernel's side). The tool bar is tool buttons (a refused action is disabled, and its tooltip says why); the sidebar is a list of Disks' own disk items; the map is a share bar; the table is a list of rows drawn by a painter; the menu is a kui menu with Disks' icons (its own copy of the menu item template, an image in place of the tick); the dialogs are kui dialogs with kui text boxes, a drop-down, switches and buttons, placed where the old ones were (the body 56 points below the top). App code went from 3,378 lines to 3,277. The two reference pictures are the old ones except two differences the owner accepted on 21 December 2026, shown side by side: the focus ring on the selected disk shows only after keyboard use (kui's rule), and the selected partition row is kui's selected row (blue) where the old app greyed it while the table didn't have the keys; the disabled tool buttons differ by one colour level, which can't be seen. Behaviour changes: tooltips replace the status bar's hint for a refused action; Tab reaches the tool buttons, the disk list, the map and the table; a field refuses anything but plain ASCII with a message (as the old app took only ASCII keys); the banners keep their fixed colours in the light theme. Tests: Disks' self-test gained a window test (the table's keys, a click on the map, a refused and an allowed tool button, Create's dialog closed by Cancel and by Esc, Ctrl+N, F2 and a refused non-ASCII edit, Del with the name to type holding OK back, OK sending the request, the menu by Shift+F10 and by right-click and Check from it, another disk from the list, the close button, and the dialog's geometry). Its disks are made up with names no disk has, so every request is refused by the kernel ("There is no disk", or -EPERM as a user), and when a job ends and the real disks are read again the test puts its made-up ones back before the next step. On Kovalen in QEMU: `disks_program_passes_its_selftest` passes as root (240 checks, with the scratch-disk session) and as a user (211). Next: the owner boots the TK1-TK4 stage on the Legion.
- [ ] TK5 The system file chooser and root dialog; Notepad and Paint use them **The plan (owner's choices, 21 December 2026).** Four steps, each reviewed and tested on its own. **TK5a, the file chooser:** an app asks the desktop over the window protocol it already speaks (WM_CHOOSE, with the start folder or suggested path sent before it in pieces: a path is up to 256 bytes and a message 256 in all). The desktop starts `/bin/portalk` as the person for that one request (no global service, no new port name: several people can be logged in); the portal draws the chooser with kui and answers the desktop by its pid, which the desktop trusts only for portal processes it started itself from /bin. The app gets back the path and an open handle (Open: READ; a folder: READ; Save: WRITE only, on the safe-save temporary file); it writes the file, closes the handle, then asks the desktop to finish, and the portal syncs and replaces the file (SAFE_SAVING.md unchanged; no new kernel call). The portal's windows carry a system mark drawn by the desktop, which no program can draw (its look is the owner's choice, from pictures). If the app goes away, a pending save is abandoned and its temporary file removed; if the portal dies, the app hears -EPIPE. `wm_choose`/`wm_save_finish` for any program, `kui_choose` for kui apps. Today apps keep their user's full file access (per-app rights are ROADMAP's "apps from strangers"); the chooser is the one road they will keep when that comes. **TK5b, agent requests** (K429): an agent asks for something its grants don't cover; a system dialog asks the person; GRANTED or DENIED is recorded; `[agents] requests = never` refuses at once and says so. **TK5c, the root dialog:** a new LOGIN operation only `/bin/portalk` may use: it checks root's password through accountk (with the usual wait after wrong tries) and starts one named /bin program as root, logged in the security log; Settings' install, users and passwd move to it, and typing a password into a hidden terminal ends. **TK5d:** Notepad and Paint open and save through the chooser (done, below). **TK5a done (21 December 2026, wip/kui-tk5):** the protocol (wm/protocol.h "THE SYSTEM FILE CHOOSER", requests 25-31, events 127-130), `wm_choose`/`wm_save_finish`, `kui_choose`/`kui_save_finish`, the desktop's go-between (desktop/portal.c: tickets, the portal checked by pid, parent and path, answers relayed with READ or WRITE only, never TRANSFER) and /bin/portalk (a kui app: places, breadcrumb and typed path, types filter, Save's name and replace question, the last folder per program). The request and answer checks are one pure file for both sides (user/wm/choose.c), fuzzed (fuzz-kui-choose). The system mark is option A (an accent strip and a "System" badge), the owner's choice on 21 December 2026 from pictures taken in Notepad (A; B a tinted header with a shield; C an accent outline with a shield badge). An independent review found no forgery or rights problem; its confirmed points were fixed with tests: a portal's last answer could lose to a false -EPIPE (answers now wait ENDED_GRACE_MS), a busy program could lose its answer (answers have reserved backlog room), a Save whose portal died held its ticket (the program hears SAVED -EPIPE; tested by killing the portal mid-save), one program could push out another's start path (per-program slots), and the chooser now names the program as well as its window title (tested through the window list). Two points are debt: K484 (the mark can be imitated by a full-screen window; matters for TK5c) and K485 (a temporary file left when a portal is stopped right after Save). Tests: portalk's self-test (76 checks, 3 golden images), the desktop's KTESTs (19/19, with the chooser end to end and its hostile-request test), the kui host checks and fuzzers. **TK5d, Notepad (21 December 2026):** Open and Save as go through the chooser (Ctrl+O, Ctrl+Shift+S, and Save on a new document), starting in the document's folder (or the last one used) with its name; without a desktop the typed-path dialogs stay. Notepad loads from the read-only handle it is given (doc_load_handle) and writes the Save handle, closes it, then asks for the commit; the saved state is the one written (doc_mark_written), not the one when the answer comes, so text typed meanwhile stays modified. Tests: Notepad's self-test ("chooser save"), the KTEST `notepad_saves_and_opens_through_the_file_chooser` (keys into a real desktop: a new file saved, then another opened and saved), and tests/chooser-shots.sh takes pictures of the chooser and its mark. **Paint too (21 December 2026):** Open (BMP, PNG, JPEG, GIF) and Save as through the chooser; the picture is read from the handle (picture_load_handle) and written as BMP into it (picture_write); a name the person types without .bmp is refused before anything is written (Paint has no PNG or JPEG encoder), and the history marks the written state (history_mark_written) as Notepad does. Both apps remember which document or picture a save was for: one opened or made new before the portal's answer keeps its own name, and what waited for the save is dropped (found in our own read; it can't be forced from a test, the window being a few milliseconds). Tests: Paint's self-test (the written state, the handle round trip and an empty file), the KTEST `paint_saves_and_opens_through_the_file_chooser` (a new picture saved, then a.bmp opened and saved with Paint's own header); the desktop's KTESTs 18/18 and both apps' chooser tests twice. This step's review was our own careful read (app code, no new rights). **TK5b, agent requests (21 December 2026; K429's approvals, docs/AGENTS.md 2.4):** an agent asks its person for one grant with a reason (SYS_SECURITY `AGENT_ASK` 76; asking grants nothing; one question per agent at a time, -EBUSY; 30 s quiet after a denial, -EAGAIN). The question waits in the kernel until the person answers (`AGENT_ANSWER` 78: only the owner or root, never an agent; ALLOW makes the grant as `agents grant` would, the folder resolved as the one answering, for the time the person chose; DENY, or DENY_SETTING for the desktop answering for `[agents] requests = never`), until 2 minutes pass (lazy expiry, -ETIMEDOUT) or until the agent is stopped (withdrawn). `AGENT_QUESTIONS` 77 lists what the caller may see. Each question is an `asked` and an `answered` record with the approval field set (required, granted, denied); a grant made by an answer is recorded with approval granted. The desktop reads its person's questions every REAP_MS and starts `/bin/portalk agent ID` (at most two at once; each question shown once; a window whose question ended is closed), centred and with the system mark; the dialog reads the question from the kernel itself, shows the agent, what it wants in plain words, its reason as its own unchecked words, and the time (what it asked, 10 minutes, 1 hour, 1 day, until taken back: never preselected); Allow is live after 1 s, closing denies, and messages that are not the person's own input (kui agent or program actions) are ignored. `agents ask`, `agents questions`, `agents answer ID allow [for T] | deny`. Tests: three kernel tests (`agent_asks_and_only_its_person_answers`, `agent_denied_question_keeps_it_quiet`, `agent_question_expires_or_is_withdrawn`; agents 14/14), portalk's self-test (the dialog's rules and two golden images, 113 checks), and `desktop_shows_an_agents_question_and_the_person_answers` (a real desktop as ktuser: allow with keys gives the grant, deny gives nothing, never answers without a window). An independent review (a fresh agent) found, all checked against the code: (1, true, serious) the person saw the path the agent wrote while the grant took the folder it resolves to, so an agent with a write grant could make a link lead to the whole home: an answer now refuses any path that isn't the folder's real one (-EXDEV, the question denied saying why), and a long path wraps whole in a taller window; (2, true) the folder was resolved under the control mutex, so a slow disk could hold up a stop: it is now made ready outside every lock and the question checked again after; (3, true) a grant that couldn't be made left the question waiting unseen: it now ends denied at once, and the desktop keeps its windows when it can't read the questions; (4, true) the quiet time didn't grow and didn't follow an unanswered question: it now doubles for each question in a row not granted (30 s up to 32 min) and a grant starts it over; (6, true but harmless today: the text renderer has no bidirectional layout) the reason now refuses the Unicode marks that turn text around. (5, true) Allow goes live 1 s after the program starts, not after its window is on the screen: K486. The dialog's look (pictures in both themes) was approved by the owner on 21 December 2026. Each fix has a test (`agent_question_names_the_folder_it_gets`, the back-off and the reason checks in the others); agents 15/15. **TK5c, the root dialog (21 December 2026; owner's choices: a portal window with guards, the kernel's short list, the person's own password by a kernel call):** a program asks the desktop for one of four root jobs (`wm_ask_root`, WM_CHOOSE mode WM_CHOOSE_ROOT 4 with `action`/`option` fields: install a .kapp the person can read, remove an app [and everyone's data], create an account, delete an account [and its home]); the desktop starts `/bin/portalk root ...`, centred, with the system mark; the dialog (portalk rootask.c) shows who asks and what, takes root's password (and a new account's twice, at most 71 characters: what Settings' job reads), and calls `SYS_LOGIN LOGIN_ROOT_RUN` (9, `struct login_root_run`). The kernel (session/rootrun.c) accepts it only from /bin/portalk whose parent is the session's desktop, running as the logged-in person, not an agent; checks root's password through accountk (its waits; -ENOKEY for root's built-in password); checks the request against its own list (`settings --install-app PATH --no-window`, `--uninstall-app NAME [--delete-data]`, `--create-account NAME` with the password on standard input, `--delete-account NAME [--delete-home]`; names by the kernel's own rules, a path absolute, without control characters or the marks that turn text around) and starts it as root with the dialog's pipes; refusals, wrong passwords and starts are "root dialog" security events. The program hears a status only (0, -ECANCELED, -EIO, -EBUSY, -EINVAL, -EPIPE). **K484's guards:** one root dialog at a time; while it shows no window stays or goes full screen, every activation goes to it, all keys reach it (Alt+F4 closes it), presses outside it do nothing; only the person's own input counts in it; Esc and the X cancel; a running job can't be cancelled half way. **Settings** asks it for Install (the install window), Uninstall, Add Account and Remove Account when not root (root still runs them directly), and a person changes their own password with `SYS_LOGIN LOGIN_PASSWORD` (10: old, then new; the owner chose "use LOGIN_CHANGE", which is the login screen's forced change only, so this is its sibling with the same `account_change_password`): no password is typed into a hidden terminal any more. **Found on the way:** the kui runner never typed a space into a text box (Space came only as a key): kui's text boxes now type it (edit.c; host check). Tests: rootrun's three KTESTs (who may call, the list, strings that must end inside), portalk's self-test (the dialog's rules, a real kui field typed into after a wrong password, three golden images; the look approved by the owner on 21 December 2026), `desktop_root_dialog_creates_and_deletes_an_account_with_roots_password` (a real desktop as ktuser: the built-in password refused, Esc cancels, a wrong password refused and the right one creates the account, then deletes it; a second ask while one is open is -EBUSY), agenttest (an agent gets -EACCES for both calls), the related KTESTs 72/72, kui host checks, `make host-tests` and the kui fuzzers (fuzz-kui-choose reads the root rules a second way). **Its independent review** (a fresh agent; every point checked against the code): (1, true) typing meant for another window could land in the dialog the moment it appeared: the fields and OK are live only ROOTASK_ARM_MS (800 ms) after the dialog starts, and what was typed before is wiped (the same start-time caveat as K486); (2, true) an install shows a path, and the file could change between the person's look and root's read: K487; (3, wrong) "agents can ask for the dialog": an agent can't look up the desktop's port and the agent lot refuses all of SYS_LOGIN (-EACCES; agenttest); (4, true) a program could put the dialog back as fast as the person closed it: after a dialog ends without the work done (cancelled, refused, died, or the program quit) the same program (by the kernel's name for it) waits 2 s, doubling to 2 minutes, and hears -EAGAIN meanwhile; done work starts it over (portal.c ROOT_QUIET); (5, true) a program of the person's could close, hide or activate the dialog through the window list: refused (-EPERM, winlist.c); (6, true) the kernel trusts any portalk the desktop started, not only the one it started for this dialog: K488; (7, true) the kernel started bare "settings", which could find an installed app first: it starts /bin/settings; (8, true) a window title could pose as another program in "who asks": for root work the program's own name comes first, "evil (Settings)"; (9, true) the path check missed some invisible marks: it now decodes the UTF-8 (broken UTF-8 refused) and refuses C0/C1 controls, U+2000-200F, U+2028-202F, U+205F-206F, U+061C and U+FEFF; (10, true but harmless) wrong root passwords make everyone wait (accountk's waits are global by design); (11a, wrong) "the person can stop a root job by its resource group": process_rgroup_kill checks the caller's rights; (11b, true) pipe buffers (a new account's password passes one) were freed without wiping: they are wiped. Tests for the fixes: portalk's self-test (nothing counts before the dialog is armed), `wmtest root` in the desktop KTEST (after a cancel an ask at once is -EAGAIN, a later one is shown; the dialog can't be closed, minimized or activated by a program), rootrun's KTEST (the new marks and broken UTF-8). After the fixes: the related KTESTs (root dialog, desktop, chooser, agents, apps, Settings, wm) 56/56, portalk's self-test 197 checks, kui host checks and fuzzers; the full `make test` has not run for TK5 yet.
- [ ] TK6 Lua binding, `kui-lua`, samples, an app template **So far (21 December 2026, wip/kui-tk5): done, but not yet booted on the Legion.** The owner's choices: each Lua app's .kapp carries the runner as the app's own program next to main.lua (so the app hash rule, `network = no`, the firewall's per-app rules and agents' records apply unchanged), and element and property names are the layout files' (`ui:button("Add", { key = "add", msg = "add" })`), messages by name. The binding (user/musl/kuilua/binding.c, kuilua.h) turns each `ui:NAME(...)` into kui_element (new in kui: an element by its catalogue name, checked by the layout files' own code), so a Lua view is checked and drawn exactly as a C one; the host test compares the Lua counter with the C counter pixel for pixel. State, view, update as in C; msg.name, value, text, place (a list's item, from 1), source and agent; ctl:timer, stop_timer, quit, undoable, undo, redo. Undo works by generations: kui keeps an 8-byte number as the state, the binding a copy of the Lua table per generation, and kui_undo_states (new) tells it which kui still holds. The runner (main.c): run under any path but /bin/kui-lua it runs only main.lua from its own folder, in that folder (chdir), with --selftest [--golden-out DIR] as its only arguments; /bin/kui-lua runs a developer's script with no app's identity. Limits: text chunks only (load, loadfile, dofile wrapped), no debug library, no C modules (require reads FOLDER/a/b.lua, names checked), 64 MiB heap, 3 s a call (30 s for a self-test), 1024 message names; a failure shows "This app stopped working" with the reason and Quit. Samples apps/lua-counter (49 lines: the "50-line app" this step asked for, installed as a .kapp and run by the kernel test) and apps/lua-todo (agent-made items marked, undo), and apps/lua-template (a commented starting point, 81 lines). `make kapps` packs them with tools/make_kapp.py --runner and the Lua and musl notices; docs/APPS-SDK.md "Apps in Lua" says how. New fuzzer fuzz-kui-element (kui_element: refusals add nothing and give a reason, depth, close, restart). Review: an independent review by a fresh agent (no owner review yet). Its points, each checked against the code: (1) true: a pad of four 20-digit numbers overran a 48-byte buffer on the stack; now 96 bytes and every write checked. (2) true: copying a state about 10 tables deep overflowed Lua's stack (no lua_checkstack); now checked at each level. (3) true: many Lua calls that allocate ran unprotected, so running out of memory aborted the runner, and in a self-test an error jumped over kui's frames; now every way in (init, view, update, self-test, loading) runs as one C function under lua_pcall. (4) true: a script's pcall around an element whose children failed left it open, so kui refused the frame with no failure page; children now run protected, the element closes, then the error goes on; a view that leaves one open fails. (5) true: the oldest kept copies were dropped past 256 even when kui still held them (dead redo states took their places): "no longer kept" after many step-and-undo rounds; the binding now keeps exactly what kui_undo_states lists. (6) true: an update inside the self-test cleared the hook and the deadline, so an endless self-test never ended; nested calls now keep the sooner deadline and give the hook back. The limit can't stop one long call into C (a pattern that backtracks): documented in kuilua.h. (7) true: a t kept by the script re-entered kui from view or update; t now acts only from app.selftest's own lines, ctl only in init and update. (8) true (hardening): an app whose program was named kui-lua ran as the developer's runner; only the exact path /bin/kui-lua is that now, and make_kapp refuses the name; relative loadfile, dofile and io.open resolved against the caller's folder, now the app's own. A nit, true but harmless: kui_element_close closes the newest open container whoever opened it; the binding pairs every open with its close. Each fix has a test (tests/host/kuilua_test.c, built from the reviewer's reproducers), run under ASan and UBSan. Tests: make kuilua-host-test (3 samples with golden hashes, the counter against C, the hostile scripts, undo through 300 steps, the review's cases, make_kapp's refusal), kui-host-test, fuzz-kui-element (42,670 runs in 60 s before the review, 72,772 in 120 s by the reviewer, 32,000 after; no crash), and the kernel test lua_apps_install_from_kapp_and_pass_their_selftests (the three apps installed from .kapp files, runner and notices present, self-tests run installed - the template's checks that it runs in its own folder - a script given to an app's program refused, a changed main.lua refused by the hash rule, /bin/kui-lua running a developer's script). Not run yet: the full make test. **On the Legion (owner, 21 December 2026, signed ISO from 0036c55):** it boots with Secure Boot; the settings of K481 work (themes, window size, text size, accessibility, region); Calendar, Calculator and Disks on kui work and look right; the Video Player's new speed keys work. The file chooser works in Notepad and Paint (TK5a, TK5b). The root dialog works: as a second, ordinary account, installing an app asked for root's password in it (TK5c). The three Lua sample apps install from their .kapp files and run (TK6). **Found by the full make test (21 December 2026):** the 64 MiB test disk was full (the golden pictures the toolkit's self-tests save, 63 MiB by now, and the kondensar tests' extracted folders, never deleted), so many tests failed for want of room; the disk is 256 MiB now (tests/run-tests.sh; the partition size had been written down separately and now follows the image), the kondensar tests delete the last test's folder, and their "no room" archive is 400 MiB. The suite also outgrew the 900 s hang guard without KVM (test 840 of 1297 at 900 s): 1500 s. Open: K489, K490.
- [ ] TK7 Every other app moved; `look` becomes kui's renderer only (after TK8, by the owner's order of 22 December 2026) **So far (23 December 2026, wip/kui-tk8): kui 1.1, the first of TOOLKIT.md 6d's additions**: the title while running, bringing the window to the front, watching the program's own handles (one message per watch), tray icons with their menus, the summon message, and an element's pointer shape (`.cursor`; not in layout files yet, K532). Host tests (`test_window_asks`) check each, headless, and the 1.0 record still holds. Several windows and drag and drop came in 1.1 (below); the document element is the owner's "later" (K575); the opening animation never was (Photos before its move had none: it paced its zoom by the screen, which it does again with 1.2's `kui_frames`, below). Then the apps, one at a time. **Kondensar moved (23 December 2026)**: its reference pictures first (three scenes, drawn headless by its old code from a tar written byte by byte), then the window on kui (ui.c the view, main.c the update): the tree a several-at-once list with chevrons, the sheets kui dialogs, the job's pipe watched with `kui_watch` (a 100 ms timer without it), Open through the system file chooser (typed when there is no desktop), Extract to with a Choose... button for a folder. The empty window draws pixel for pixel as before, and so does the message sheet's box; what differs is kui's own decided look - the chosen row (the darker row colour and the rounded focus ring) and the smaller chevron - **accepted by the owner (23 December 2026): kui's look stays**. **Terminal's reference pictures (23 December 2026):** four scenes drawn headless by its current code (two tabs with history, colours and a selection; the find bar with a match; the right-click menu; Preferences), from fixed bytes without shells, 720x540; hashes in terminal/selftest.c, saved with `--golden-out` by the kernel test. **Terminal moved (23 December 2026)**: ui.c the view (the text and scroll bar custom painters, the text with `KUI_RAW_KEYS` and `KUI_TELL_SIZE` and only the changed rows damaged through `kui_props.changed`; the tabs as painters with a + icon button; the find bar, the menu and Preferences in kui's own controls), main.c the update (every shortcut, raw keys to the shell, each shell watched with `kui_watch`, timers for the blink, the bell's flash, notices, autoscroll and the find's re-search); chrome.c, menu.c and dialog.c are gone. kui 1.1 grew for it: `KUI_MARK_PLUS`, pointer modifiers and `KUI_WHAT_MIDDLE`, `KUI_TELL_SIZE`, `kui_key_of_event`, no focus ring on a raw-keys element. Compared side by side with the reference pictures: the text, the tabs and the scroll bar draw as before; the find bar, the menu (access-key underlines, the hovered row) and Preferences (segmented controls, kui's focus ring on the chosen scheme) are kui's decided look - **accepted by the owner (23 December 2026): kui's look stays**. A new window self-test drives a real shell through raw key events (`echo`, then `exit` closes the window), the find bar's keys and focus, Esc, menus and Preferences: terminal selftest 190/190 and the 9 Terminal kernel tests 9/9 in QEMU. Open: K533 (the text doesn't follow the window's scale). **Search's reference pictures (23 December 2026):** five scenes drawn headless by its current code from a made-up index of 16 entries (results for "report" with a chosen and a hovered row, the right-click menu, nothing found, and the settings window's General and Folders pages), the index two hours old by the clock so the status line holds; hashes in search/selftest.c, saved with `--golden-out` by the kernel test (171/171 in QEMU, the same hashes in two runs). **Several windows (23 December 2026, the owner's choice for Search's settings):** kui 1.1 lets one app open up to four more windows (`kui_window_open`/`_close`/`_ui`/`_set_title`/`_to_front`), each its own elements and view from the one state, with one update (`kui_msg.window` says which), and can hide its main window (`kui_app_show`) to live in the tray, `KUI_WHAT_MINIMIZE` telling it when the person minimized it; keys no element of any window used reach `keys_msg` with `.window`. Also for Search: a list item chosen by `kui_act_value` comes into sight, a splitter's double-click sends `KUI_WHAT_ACTIVATE`, a text control's message carries its key's modifiers (Ctrl+Enter), and Ctrl+C in a box with nothing chosen (or with Shift) is the program's. Host tests `test_several_windows`, `test_search_needs`. **Search moved (23 December 2026)**: ui.c the view (the box, the column headers with splitters that size and fit the columns, the results a kui list whose name cell is a custom painter - the icon and the matched part behind the accent - the status bar with the gear), main.c the update (every key and shortcut, the menu, sorting, a one-shot timer that looks at the indexing worker, the tray through `kui_tray_*`, Ctrl+Space through the summon message), options.c the settings window as a second kui window, tray.c through kui. The index walked live is still read under the worker's lock, for one update or one view. Compared side by side with the reference pictures: the rows, columns, icons, matches and status bar draw as before; the search box (kui's search field with its magnifier), the chosen row while the box has the keys (dimmer), the menu's access-key underlines, the header's sort mark and Size's title (left, not right) are kui's decided look. **Accepted by the owner (23 December 2026): kui's look stays.** A new window self-test (typing, the keys from the box, Enter and Ctrl+Enter, Ctrl+Shift+C, sorting, the splitters, the menu, the settings window and its keys, minimizing, typing while the list has the keys, Esc): A folder list's box takes the keys when its page opens, as before (a one-shot timer after the frame). Search self-test 172/172 and the kernel test 3/3 in QEMU, the same hashes in two runs. New window self-test (Open, the chevron, one/range/toggle/all/Esc/Left/Right, Extract with its dry run, Test, Create with its fields, format and level, Esc on a dialog, the X): kondensar-app's self-test 161/161 in QEMU **Task Manager's reference pictures (23 December 2026):** five scenes drawn headless by its old code (Processes with the groups and the kernel's threads, the process menu, CPU, Memory, Services), the hashes in its self-test, the same in two runs. **Task Manager moved (23 December 2026)**: view.c the window (the top bar with the search field; the rail as kui sidebar items, each page's icon through an app template; the page header with End task; the message line as an info bar; the menus as kui menu layers with one submenu level), processes.c, performance.c, services.c, startup_page.c and settings_page.c each page's view and update, dialogs.c the End, service, Properties and Add-a-startup-app dialogs, main.c the update (every key, the sample at the update speed and the one-off sample after an action as kui timers, initk's services list as a kui task instead of a detached thread polled every 250 ms). menu.c and the use of look are gone. Every key is kept; Tab is kui's focus now, so Ctrl+Tab, Ctrl+Shift+Tab and Ctrl+1..5 switch pages; F5, Ctrl+F, Ctrl+Q and Alt+Enter are window commands in the meaning tree. The End and Stop buttons of the confirmations are KUI_PERSON_ONLY. kui 1.1 got KUI_ASKS_MENU (a control that asks for a menu: the column headings' right-click) and KUI_KEY_INSERT. Fixed on the way: the Startup apps list did not scroll; Properties' text was built in shared statics; the services thread read the uid from another thread; initk's count was not bounded by the buffer; a startup switch without the settings file failed without a word. In scenes nothing reaches the system: what an action would do is written to a log the self-test reads. Compared side by side with the reference pictures: layout, columns, rows, numbers, graphs, cards, menus and the Services page draw as before; kui's decided look: the resource colours (CPU cyan, disk amber, network green, disk cache amber), the column headings (Sans 11, left-aligned, no separators, the sort chevron beside the label), the menu's access-key underlines and End process no longer red, the smaller magnifier, kui's tabs. New window self-test (the rail, the table's keys and clicks, sorting, the column menu by a person and by an agent, the process menu by keyboard and right-click, End with its confirmation and an agent's press refused, Properties, typing to search, ending itself, Performance's cards, Services, Startup apps, Settings, Ctrl+Q): taskmgr's self-test 646/646 in QEMU, the same hashes in two runs. **Task Manager's features (23 December 2026)**, measured against Windows 11's Task Manager: Disk and Network columns (each program's file and socket traffic per second, K14's counters; another account's is not told, so "-"; sortable, tinted when busy; off by default because they cost one STATS_PROCESS call per program per sample, asked only while one shows - measured in the self-test, ten whole samples each way: 0.3-1.8 ms a sample in QEMU with its 2 programs, the difference inside the noise; a busy machine's cost is still to be measured on the Legion); Run new task (Ctrl+N or the header's button: a program and its arguments, parsed as a startup app's command line, checked by security_check_exec, started as the person; its Run button and Enter are the person's own, an agent can fill in the box but not start it); `taskmgr --json` (format `kovalen.taskmgr/1`: processors, memory, every program with its group, state, CPU, memory, priority and traffic - null where the kernel doesn't tell - disks and adapters; a document that wouldn't fit is refused whole), its string writer fuzzed (tools/fuzz/taskmgr, `make fuzz-taskmgr-quick` in `make test`; 13.1 million runs in 60 s, no failure). The startup library's refusal for a system program no longer says "at login" (it serves Run too). Not possible honestly yet, as debt: GPU (K534), Users (K535), App history and power use (K536), Efficiency mode (K537), resizing columns by dragging (K538), Run as root (K539), dump files (K540). Two new pictures (traffic: Disk and Network sorted by Network; run: the box with a command typed); Processes and the menu scene change only by the Run new task button. taskmgr's self-test 746/746 in QEMU, the same hashes in two runs. **The owner kept the new features (23 December 2026):** Run new task in Task Manager, Music's Playlists page with Save as playlist, and the tray menu; Files and Notepad are next. **Settings moved (23 December 2026)**, matured as the owner asked ("mature apps, not ports"): the sidebar is a tree in one table (categories.c, docs/SETTINGS.md; decided with the owner: Network > Wi-Fi, Ethernet; Devices > Keyboard, Mouse & Touchpad; Display; Sound; Notifications; Personalisation > Wallpaper; Apps > Startup apps; Accounts > Sign-in & Lock; Time & Language > Region; Accessibility; Privacy & Security > Firewall, AI and agents; Power & Battery; Storage; About > Software, Hardware), with stable keys (`network/wifi`) and the old keys as aliases, and it scrolls (the owner's request: a short window cut it off). One search covers every page and sub-page and lands on the row. Every page is described with kui through shared parts (parts.c); the install window is a kui app of its own. New: Devices (input and USB devices), Ethernet, Firewall as a page of its own (with the recently blocked connections and an Allow a Port dialog), Startup apps (the Task Manager's list, with the same checks: startup_check and the execution control before it is written), Software and Hardware, Pause/Resume All agents and "Agents may ask you", Browse... for a wallpaper (the system file chooser), the date and the time zone chosen in a calendar and a list, a search box over the installed apps, Accounts' avatars; passwords only in kui's system password box (the "show" switches are gone: the box's eye shows it while held) and wiped on submit, close, refusal and leaving. **Person-only pages (TK8a):** an agent can read every page, but the ones that widen what agents may do or weaken the defences (AI and agents, Firewall, Privacy & Security, Accounts, Sign-in & Lock, Apps, Startup apps, Network, Wi-Fi) are `KUI_PERSON_ONLY`, their dialogs too. Fixed on the way: Power read a C-state past the kernel's count (now bounded by `HWINFO_CSTATES_MAX`), the USB list trusted the kernel's count over the bytes it returned. The self-test drives the real window headless: every page's search anchors exist and are laid out (in any state: no Wi-Fi card, not root), the old keys open the new pages, an agent is refused on person-only pages and not elsewhere, and the six reference scenes and three randomness pictures are new golden images, compared side by side with the old look's pictures. Open: K545. **Music moved (23 December 2026)**: ui.c the view (the side bar with the search field, the views and the library folders; the header with Play all/Shuffle or Clear queue; the songs a kui list with sortable column headers, its rows drawn by kui and the playing mark and the drag grip as custom painters; albums and artists a tile list whose covers are custom painters loaded two per frame on a 30 ms timer; the bar with the cover, the transport buttons, the seek and volume sliders, mute and the visualiser as custom painters), main.c the update (every key and shortcut as before, the menus, sorting, dragging a queue row, the tray icon through `kui_tray_set`, the seek sent 200 ms after the last move, the window size kept in points), commands.c the commands, art.c the icons, covers and painters, dialogs.c Properties and Library folders as kui dialogs; view.c is gone. Waits are kui timers: 40 ms while playing (250 paused, 50 while scanning; a scan works 8 ms a slice while playing, 30 otherwise), housekeeping every 2 s, the message's 6 s. SIGTERM only sets a flag; housekeeping quits and the state is saved after `kui_run_app` returns. kui 1.1 grew for it: `KUI_ARROWS_OUT` (a list leaves the plain arrows and Space to the program: Music's Left/Right seek, Up/Down move the chosen row its own way), tiles keep their gap across (it was ignored), and a nav item keeps its `.detail` (the queue's count). Compared side by side with the reference pictures (cmp-music-*.png given to the owner): the rows, columns, tiles, covers, nav, bar and dialogs draw where they did; what differs is kui's decided look - the search field with its magnifier, the header's sort mark, the chosen row and the chosen tile (the whole tile, not a small rounded box), the slider thumbs, the menu's access-key underlines and that a menu opened by keys starts on its first item, the message as kui's info bar with its x (14 px taller than the old outlined card, so it pushes the tiles down while shown), the folder rows with Remove inside, the path box's focus line - plus a new Browse... button beside the path (the system folder chooser; greyed without the desktop). A queue row dragged past the list's edge no longer scrolls it (Alt+Up/Down and the menu still move it anywhere). A new window self-test drives the app headless through its events: playing two real WAV files to a fake sound card, every key, sorting, search typed by an agent through `kui_act_text`, the selection keys, volume, mute, shuffle, repeat, play/seek/next/previous/pause, the tray, an agent's press of Play, dragging a queue row, Alt+Up, Delete, the Menu key and Properties, Alt+Enter, the folders dialog's refusal of a missing folder, and the window's X: music selftest 112383 checks (window 76, pictures 10) and the 4 Music kernel tests 4/4 in QEMU, twice, the same hashes in both runs. **Music matured (23 December 2026, after the move; the owner's order to bring the apps up to today's media players):** the tray icon's own menu (Pause/Play in bold - what a left click does -, Next, Previous, Show Music, Quit Music); Undo for Clear queue (a button beside it and Ctrl+Z: the songs, both orders, the song and its place, playing again if it was; gone once the queue changes); playlists - a sixth page, Playlists (Ctrl+6), as tiles with the first song's cover; New playlist, Save as playlist on the Queue page, Add to playlist... in every song's, album's and artist's menu, Rename (F2 or the menu), Delete (Del or the menu; it asks, and its Delete is `KUI_PERSON_ONLY`, so an agent can ask but only the person answers), reordering by dragging, Alt+Up/Down and the menu, removing with Del; songs whose files are gone are kept in the list and counted in its header. The lists live in /config/music-playlists.txt (playlist.c), saved with `file_save_atomic` at every change; the reader trusts nothing (8 MiB, 100 lists, 5000 songs a list, 63-byte names without control characters, absolute paths, a line's length) and skips and counts what breaks a rule, saying so. The queue is kept there at exit and comes back when its song is the one to resume. Bugs fixed: the tray tooltip's UTF-8 trim looked at the NUL and could leave half a character; Library folders' path box didn't take the keys when the dialog opened (it did before kui). **For the owner's approval:** the sidebar's sixth item moves LIBRARY and its folders 36 points down in every picture, and the Queue page's header has Save as playlist (and Undo after a clear) beside Clear queue. Not there (debt): media keys and a system now-playing (K541), dropping files (K542), tag editing, M3U, an equaliser, a sleep timer (K543). Tests: a playlists self-test (edits and limits, the file round trip, a save cut by a power failure, damaged lines, damaged copies), the window self-test grown to 145 checks (tray menu, undo, every playlist path including the agent's refused Delete, the queue kept and restored); music selftest 113620 checks and the 4 Music kernel tests 4/4 in QEMU, twice, the same hashes. **System Monitor moved (23 December 2026, matured with it):** every page is a kui view (view.c and the ten view_*.c; the sampler, model, diagnose and report code unchanged). Reference pictures of the old code first (41a8cdd), then the same six pages drawn by kui from scene.c's made-up machine and compared side by side; four new pictures (Firmware, Diagnostics, Events with two sensor events and a watchdog report, Drivers). What changed for the person: the rail scrolls in a short window and folds to icons (the hamburger; kept in view.navigation); pages move with Ctrl+Tab / Ctrl+Shift+Tab (Tab is the keyboard's place now, as everywhere in kui); every list (sensors, devices, services, events) is a kui list with Up/Down, Page Up/Down, Home/End and kui keeping the selection in view; new: a sensor filter (Ctrl+F; matching groups open, empty ones hide), the amber band as a spin box (typed or stepped, 1-50 %), the sensor graph's "N min of history" kept, Ctrl+C copies what is selected (a sensor's values, a device's details, a service's state, the diagnostics) and Ctrl+Shift+C the report, the status counts in brief in a middling window, the theme, scale, text size and temperature unit followed while running (K483), the window's size kept in points. For programs and agents: `sysmon --json` (json.c) - the verdict, every finding, every sensor (stable key, unit, status, value/min/max/average in milli-units, the range and its source), the drivers and the services, in the /bin commands' JSON shape (command.h), a part the kernel can't give is null with the reason; every control is named for the meaning tree and `kui_act`. Bugs fixed on the way: the refresh rate's and a group chevron's messages carried the toolkit's value (1, or the new state) where the code read an index - each now has its own message range (MSG_RATE_0, MSG_GROUP_0), found by the new window test; the devices page's cached rows outlived a scene (devices_forget). Tests: a window self-test (26 checks: an agent opens a page from the rail, the rate segment, a group folded and opened by its chevron, the amber band's limits, the filter, the device search typed by an agent with the keyboard already there, Ctrl+C on three pages), the 10 pictures; the 5 System Monitor kernel tests 5/5 in QEMU (with the new the_sysmon_app_gives_json). The owner approved the look from the side-by-side pictures (23 December 2026). Not there yet (debt): K566, K567. **The desktop's dialogs moved (23 December 2026, matured with it):** the message box, the Run box, About Kovalen, the power button's "Shut down?" question and a copy's progress box (user/programs/desktop/dialogs.c) were drawn by hand; each is now a headless kui app (`kui_app_create`) whose frames the desktop paints into the window's own surface and whose input it translates from its input events (kui_run's steps, without a client). They follow the person's theme, accent and text size, take Tab between the controls, Enter on the focused button (the first button has the keys; the Run box's field), Esc, and have a meaning tree. Reference pictures of the old code first (six scenes, `desktop --selftest dialogs`), then the same scenes drawn by kui and compared side by side, plus a light-theme message and the plain fallback. Low memory: a dialog's state still comes from the fixed pool and its kui app is small (256 elements, 16 KiB of text); when even that can't be had, a message, the question and a progress box are drawn plainly as before, and the Run and About boxes say memory is short. Matured: the Run box remembers the last 16 commands (desktop.conf [run] history, read as outside data), opens with the last one chosen whole, Up/Down walks them, and its refusals say why (too many words, a quote not closed, the start's error); `program_launch` now keeps a name in double quotes whole ("My notes.txt") and refuses more than 8 words or an unclosed quote instead of cutting silently; About shows the kernel's name and build and Secure Boot (HWINFO_SYSTEM) instead of the stale "Version 0.1-dev (stage 8)" and the outdated "written to learn" line, and has Copy details (every fact, for a bug report or an assistant); Ctrl+C copies a message box's title and text. Shut down, Restart and Run's OK are `KUI_PERSON_ONLY`, and the update refuses an agent's press of them again. Tests: a dialogs self-test (Enter/Esc/Ctrl+C on a message, the question's agent refusals, Esc cancelling the shutdown exactly once, Restart by the pointer, the question closed quietly by the desktop, Run's typing, refusals, history and its limits, one Run box only, Copy details, a progress box's text, the plain fallback) and the 8 pictures, in the new kernel test desktop_dialogs_pass_their_selftest; the 23 desktop kernel tests 23/23 in QEMU. The owner approved the look from the side-by-side pictures (23 December 2026). A fresh agent reviewed the change (no crash, no agent path to Shut down or Restart) and its findings were checked and fixed with tests: the Run history could outgrow one settings line and stop being saved (the oldest are now left out of the file); the fixed heights didn't grow with the text size (they grow now; the 100 % pictures are unchanged); an open dialog didn't follow a change of theme (dialogs_choices_changed); refusals named a quoted program by its first word and called any -EINVAL an open quote (now: at most 8 words, a quote not closed, no program name, each said; command_split returns -ENOENT for no name); and, failing closed, an agent can no longer type into the Run box nor press the question's Cancel (stopping a shutdown is the person's answer). Not there yet (debt): K568, K569. **Notepad moved (23 December 2026, wip/kui-tk7-d)**: the window is a kui view (`ui.c`: menu bar, find bar, the text, status bar, dialogs, a right-click menu) with `notepad_update` taking every message; the text stays Notepad's own (gap buffer, line index, column cache: files up to 1 GiB) and is one custom element (`KUI_RAW_KEYS | KUI_TRACK | KUI_TELL_SIZE`) painted by `view.c`, which repaints only the rows that changed (TOOLKIT.md 6d addition 6, a document element, waits for the owner's design: K561). Kept: every key, menu and dialog, safe saving, the recovery file, the file watch, the system file chooser (typed dialogs without a desktop), Alt+letter menus and F10. New: Left/Right go from menu to menu; a context menu (right click, Shift+F10, the menu key); Edit > Time/date (F5); View > Status bar (saved); the status bar also shows the encoding and groups digits; the find bar's text is all selected when it opens again, and Go to line's number too (kui 1.1: `kui_text_select`); Ctrl+wheel zooms, a sideways wheel scrolls sideways (kui 1.1: the wheel's own modifiers and `KUI_WHEEL_SIDEWAYS`; Left/Right in a menu bar's menu open the next one); dialog buttons as wide as their label; `notepad --json` (kovalen.notepad/1: settings, recent files, unsaved texts left behind; read only). Agents (docs/AI.md 3.1; ui.c's header lists exactly what): every control is named; the meaning tree has a "Text shown" summary (the caret, the selection, the rows on screen); an agent may find, go to a line, select, change the text only with the find bar's Replace and Replace all (each one Ctrl+Z step, and the status line says "An agent replaced N matches"), and change view-only settings (word wrap, zoom, status bar); everything else is `KUI_PERSON_ONLY` (refused with -EACCES, and refused again by `execute` and the dialog handlers if a message gets past kui): New, Open, Save, Save as, Reload, Exit, recent files, Cut, Copy, Paste, Undo and Redo (they could take back the person's typing until nothing looked unsaved), Delete, Indent/Unindent, Time/date, line endings and the byte order mark, the typing settings, and every "save the changes?" question. A dialog's message counts only if it names the dialog open now, so a stale one can't answer a newer question. The window's X closes a notice or Go to line first, then Notepad; a question about unsaved work stays, as before kui. kui 1.1's `KUI_SIDEWAYS_WHEEL` (bit 12; Files' flag is bit 11, so `KUI_FLAGS_KNOWN` is 0x17FF here) keeps a sideways wheel from 1.0 programs' tracked elements (Terminal, Music's volume, Calendar's months), which would have read it as up and down. Format > Font (the owner's request, 23 December 2026, today's fonts only): a kui dialog with family (Mono; Sans shown unavailable, K560), style (Regular; Bold unavailable: no bold Mono in the pack), the pack's real sizes 12-24, word wrap and a preview; saved as [font] size (read clamped to 8-72, then the nearest real size), the zoom stays on top of it as steps (Ctrl+0 goes back to the font's size); Word wrap moved from View to Format beside it; agents may use it (view only); a golden picture of the dialog. **Approved by the owner (23 December 2026):** Notepad's kui look and its additions: the encoding ("UTF-8") always in the status bar at 640 points and wider; "…" on menu items that ask more (Open…, Save as…, Find…, Replace…, Go to line…); the context menu; Edit > Time/date and View > Status bar; Save / Don't save / Cancel in that order, with kui's dialog look (the title above the badge). Not there (debt): tabs (K556), restoring the last session (K557), a spelling check (K558), encodings other than UTF-8 (K559), a choice of font (K560). Tests: the window self-test (keys, clicks, the wheel, menus, the find bar, Replace all by an agent, Go to line, the context menu, Time/date, the status bar, the unsaved-changes question and the agent's refused answer, Save as through the chooser, a stale chooser answer, `--json` and its escaping), the window with a 5 MB file (open and paint 35 ms, the first key in its middle 3 ms, 200 keys each painted 66 ms, 50 pages 16 ms in QEMU), seven golden pictures (text, menu, find, save, wrap, context, go-to); host test `test_notepad_needs` for the kui additions. **Files moved (23 December 2026, wip/kui-tk7-c).** Files describes its whole window with kui (view.c: the sidebar of places and drives, the tool bar with back, forward, up, the breadcrumb that becomes a typeable path box on Ctrl+L or a click, search, the list and icon views, the Computer page's drive cards, the status bar; update.c answers every message; commands.c holds the commands, one list for menus, keys and agents). Every key, menu, dialog and behaviour of the old window is kept; `look` is gone from it. The folder reader, copies and moves, the count before a delete, ejecting and Properties' folder count are kui tasks; the drive watch, progress and the status line are kui timers (no threads or polling of its own). Drag and drop goes through kui (new in 1.1: `KUI_DRAG_ITEMS`, bit 11, `kui_drag_start`, `kui_drag_answer`, `kui_accept_drops` and `KUI_WHAT_DROP`), with `kui_text_select`, `kui_focus_soon`, `kui_list_reveal` and the mouse's back and forward buttons (`KUI_KEY_BACK`, `KUI_KEY_FORWARD`); TOOLKIT.md 6d. Every control is named in the meaning tree. What is the person's alone is `KUI_PERSON_ONLY`, and the window refuses it from an agent with the rule that decided: Delete, Move to Trash, Empty Trash, Open terminal, Install app, opening a program, pasting into another account's home, and in Properties every permission box, Apply and an OK that would change them; the delete question's buttons too. Properties is a kui window of its own (its folder count a task over a queue, no longer recursion on the window's thread). Tests: the window self-test drives the real window headless by clicks, keys and agent actions, including every agent refusal (458 checks in QEMU; the_file_explorer 3/3). New golden pictures: list, icons, menu, the Computer page and Properties; the differences from the old look are kui's decided ones (the chosen place an accent pill, a plain breadcrumb, caption-sized column headings, taller rows, kui's check boxes, drive bars and menus; a read-only volume's bar grey). **The owner approved Files' look (23 December 2026)**, with the five items beyond kui's agreed look: the breadcrumb that becomes a box, the accent pill for the chosen place in the sidebar, the grey bar of a read-only volume, Undo at the top of the folder's menu, and danger items in red. **A fresh security review's findings, fixed (23 December 2026), each with a test that would have caught it:** (1) Delete's count read paths that Move to Trash, Empty Trash, a drop on the Trash or Undo could free meanwhile (a use after free, then a NULL read): the count owns its paths now, and other Trash work waits for it, said (self-test: each of the four during a count, then the count's question). (2) An agent could run a program by Enter (the list's ACTIVATE) or a fresh selection, and any ELF file runs as itself whatever its name: open_file refuses an agent's open of anything that runs itself, and Open is person-only by the file's contents too (self-test: a disguised notes.txt and /bin/hello). (3) A case-only rename skipped the "name taken" check, and on ext4 (which tells case apart) rename replaced the other file; so did undoing one: the folder's own list decides now (kernel test files_app_case_only_rename_on_ext4_replaces_nothing on a fresh ext4 volume; it fails with the old check). (4) kui let an agent act on elements behind an open dialog or menu, so it could queue a paste behind a question that then ran in another folder: kui refuses that now (kui.h AGENTS IN A WINDOW, TOOLKIT.md; host test), and Files keeps who asked for a pending paste and the folder it was asked in (self-test: an agent's Paste behind the delete question). (5) The commands' JSON writer copied bytes that aren't UTF-8 into the output: user/lib/json_text.c writes \ufffd for every invalid form (host test in lib_test, 20000 random names). (6) Undo acted on whatever had the name at undo time: each record keeps the item's kind, creation time, size and time (struct file_info has no file number) and refuses when they differ (self-test: a copy replaced by another file, then Ctrl+Z). And a drop on the Trash with a path too long left it out silently: refused whole now. **Matured (Windows 11's File Explorer as the yardstick):** Undo (Ctrl+Z, and "Undo rename / move / copy / move to Trash / new item" at the top of the folder's menu): the last 8 changes of the window, newest first; a rename is renamed back, a move moved back under the old names, a move to the Trash restored, a copy or a new item moved to the Trash (an undo never deletes for good); each thing is looked for again and what isn't there is reported; an agent may undo what takes nothing away, an undo that moves to the Trash is the person's. `files --json [FOLDER]` gives a folder's items (name, kind, type, size, time, hidden, read-only) and its volume's room as command.h's versioned JSON, with no window: hostile names escaped, at most 100000 items then `truncated`. Already there and kept: a typeable path (Ctrl+L), search in the folder, sorting, Recent and Starred, multi-select work with progress and Esc. **Bugs fixed while reading:** a selection with a path too long was cut short without a word (now refused, said); a drop overwrote the clipboard's copy of what was cut, so a later paste moved the wrong things (the transfer has its own record now); a drop with a path too long left that one out silently (now refused as a whole); dropping onto a drive in the sidebar never matched its place's id; Properties counted a folder by recursion on the window's thread (a deep tree could overflow the stack, a big one froze the window: now a queue in a task, at most 200000 folders waiting); the Recent list's reader kept large buffers on the stack; the set of names (stars, recent) could grow without bound (capped). Not done, written down: tabs (K546), a details pane (K547), group by (K548), a Replace / Skip / Keep both question (K549; pasting never overwrites), Redo and a lasting undo (K550), more for agents in `--json` (K551), opening several at once (K552). Tests: 482 checks in the self-test (Undo of each kind by the person and an agent, the agent's refusals, `--json` run as a program with a hostile name), the_file_explorer 3/3 in QEMU. **kui 1.2 (23 December 2026, for the Video Player)**: `kui_frames` (a message before each frame the desktop composes, with the time it reaches the screen: pictures paced by the screen, not a timer), `kui_full_screen` (a refusal takes the ask back) and `KUI_CURSOR_NONE`; host checks in kui_core_test.c, TOOLKIT.md 6d. The Video Player (Kovalen-apps `wip/video-kui`) is the first user. **Photos moved (23 December 2026, wip/kui-tk7-photos):** the window is kui now: the toolbar, the right-click menu, a menu bar (File, Edit, View, Go; on by default, View > Menu bar hides it), the info pane, the filmstrip, the all-photos grid (a kui tile list), the Move to Trash dialog and the slideshow's controls; the picture is a custom element (KUI_TRACK, wheel, drag). The decoders, the helper processes, the cache, the drawing and GIF animation are kept, and decoding stays off the window's thread. Every key and mouse binding is kept (listed at the top of main.c); new: V flips vertically, Ctrl+Shift+C copies the file path, Ctrl+F searches the grid, the Menu key opens the menu, a sideways wheel pans. New features: search and six sort orders in the grid (kept in imgview.conf), slideshow controls (previous, pause, next, stop), copy file path, flip vertically, Ctrl+= / Ctrl+- zoom. Every command has a name, a key and an accessible name; agents may view and move between pictures, but deleting, saving a turn and setting the background are KUI_PERSON_ONLY, refused in the window and again in the app. Moving to the Trash now uses fileops' trash (the same records as Files) instead of a private copy. **Bugs fixed:** sorting by name descending didn't flip, and date/size ties weren't A to Z (now a stable merge sort that refuses a bad key and keeps the order when memory runs out). Tests: the self-test 32133 checks (14 golden pictures, dark and light, of a picture, Info, the grid, the menu, the dialog, the menu bar and the slideshow; the sort orders; a helper killed mid-decode; the window by keys and by an agent, with its refusals), imgview 4/4 in QEMU, `make kui-host-test` and `make host-tests` passed. **Owner's decisions (23 December 2026):** the area around the picture follows the theme (light in the light theme); the menu bar is on by default in a normal window (with the Kovalen Look, maximized, its menus go to the taskbar through the runner, as for other kui apps); everything else is approved as shown (the grid's search and sort, the floating slideshow controls, which follow the theme, and kui's slider, menu highlight and smaller Info close button). **Paint moved (23 December 2026)**, matured as the owner asked: ui.c the view (the menu bar - File with the recent files, Edit, View, Image; Undo and Redo name their step -, the ribbon in today's layout on Paint's own kui templates, folding its groups into one button each when narrow, the canvas a `KUI_TRACK` + `KUI_RAW_KEYS` custom element that hands kui only the damaged rectangles, a hidden "Picture" group telling agents the name, size, zoom, tool, colours and selection, the status bar with kui's slider, every dialog a kui dialog: Properties, Resize and skew, Edit colours, the questions), main.c the update (every shortcut as before, the pointer, the airbrush's timer, Open/Save as/Paste from through `kui_choose`, a dropped picture opens through `kui_accept_drops`); icons.c the pictograms; chrome.c, toolbar.c and dialogs.c are gone, the picture core is unchanged. New: Paste from (a picture file as a selection), drag and drop, a right-click menu on the picture, the palette sets the chosen colour slot (Colour 1 or 2, as Windows 11; a right-click sets colour 2), X swaps the colours, the window's size and view remembered. **Agents** (docs/AGENTS.md): every control named; New, Open, Save, Save as, Paste from, Exit, Undo/Redo, the clipboard, Delete and the unsaved-changes question are `KUI_PERSON_ONLY`; what an agent may do (rotate, resize, tools, colours, properties) is one undo step and said in the status bar ("An agent rotated the picture (Ctrl+Z undoes it)"). Fixed on the way: chooser handles were left open in scenes. kui gaps, written down: a segment under an app template still draws kui's hairline (K572; Paint uses radios); the palette can't fold, so a window under about 830 points clips it (K573, as before). Compared side by side with the old look's pictures: the ribbon, canvas, menus and dialogs draw where they did; what differs ("Colour 1" on one line, the save question's "?" under its title, the menus' access-key underlines, smaller chevrons, the status bar's separators) is kui's look - **approved by the owner as shown (23 December 2026)**. **kui 1.3 (23 December 2026, the owner's decision)**: kui followed only the left button on a custom element, so Paint on kui had lost right-drag painting and middle-drag panning; `KUI_ALL_BUTTONS` (with `KUI_TRACK`) now gives the right and middle buttons' press, drag and release, `kui_msg.button` saying which, the first button owning the drag, and a right-click that didn't move still asking for the menu after its release (TOOLKIT.md "Built in 1.3"; host checks `test_all_buttons`; the tree fuzzer sets 1.1-1.3's flags, 60 s without a failure). Paint's canvas uses it: a right-drag draws in colour 2 with the pencil, brushes and shapes, fills, picks and zooms out; the selection and text tools' right-click opens the picture's menu; a middle-drag pans. Tests: a window self-test driven headless by keys, clicks and an agent (a stroke and Ctrl+Z, tools, swatches and slots, zoom, menus by keys, the agent's refusals and allowed actions, Resize's and Properties' errors, Edit colours' hex, the unsaved question, the chooser refused, failed, cancelled, a hostile file, a .png name refused, a good Save as, a stale answer ignored, Paste from, a dropped picture and a refused one, full screen, Exit; kui 1.3: a right-drag pencil stroke and rectangle in colour 2 with no menu, the selection tool's right-click menu, a middle-drag pan) and ten golden pictures (main dark and light, the Image menu, the text tool, Resize, Properties, Edit colours, the save question dark and light, narrow): paint selftest 440730 checks and the Paint kernel tests 5/5 in QEMU, paint_saves_and_opens_through_the_file_chooser 1/1, safe_save_paint 1/1, the Notepad tests 4/4, `make kui-host-test` passed. **TK7 finished in code (23 December 2026, wip/kui-tk7-finish)**: no app draws look's controls any more. (1) **Keep your files** (keepfiles, the last app on look's buttons, field and slider) moved: its ten screens' reference pictures first, drawn headless by the old code (`keepfiles --selftest --golden-out`, new kernel tests in src/proc/keepfiles_test.c), then the window on kui (user/programs/keepfiles/: keepfiles.h, main.c, ui.c, selftest.c), compared side by side (the same layout and colours; kui's status badge is a rounded square at 36 points where look's was round, K577; the card's inset is kui's 12 points). For the person only (docs/AGENTS.md): the whole window `KUI_PERSON_ONLY`, the update drops every message that is not the person's (its poll timer: the program's), root's password in kui's system password box (never in the meaning tree, no agent types it, wiped by kui) and wiped from the program as soon as the kernel has it, the recovery key drawn by a painter (in no meaning tree) and wiped once written down, state never copied for undo. Matured: Start is disabled until a password is typed; the kernel's refusals said in words (wrong password, too many tries, a setup running, read-only stick, not root); the X while working or while the key shows now says why the window stays (it was ignored without a word: a bug); the body scrolls, so a larger text size fits; each screen puts the keyboard on its main control. Self-test against a made-up kernel (nothing asks the real one): ten golden pictures, and the whole way from the offer to the key and Close as the person, an agent refused at every control and message, Not now, Don't ask again (also when the stick can't note it), Cancel/Esc/X, a partition already there, Back, a failure and Try again, the declined offer asked again, a partition in use, a setup already running. (2) **kui 1.4: `struct kui_scrollbar`** for a custom element that scrolls itself (TOOLKIT.md "Built in 1.4"; docs/APPS-SDK.md): at rest exactly kui's scroll containers' bar (one shared function places the thumb; a host check compares the pixels at 100% and 150%), with the pointer near DEFAULT_LOOK batch 2 B. Paint's two bars and Terminal's scroll back use it; their window self-tests now drive the bars (a page, the thumb dragged to both ends, the up). Paint's ten pictures are unchanged (none shows a bar); Terminal's four changed: its bar is kui's 4 pixels at rest instead of look's 6. Host checks `test_scrollbar`; the tree fuzzer paints bars with wild 64-bit numbers and gives every message to one. (3) Calendar and Disks no longer measure with look_button_width: their dialog and banner buttons are kui's FIT width, Calendar's tool bar measures with kui's body font; their pictures are unchanged. (4) Photos' zoom is paced by the screen again (1.2's `kui_frames`, PM_FRAME; the timer stays as the fallback), with a self-test check (frames asked for while it moves, one step a frame, a made-up agent frame ignored, none when still or cut short by Fit). (5) What of look no app uses any more: K576. The desktop keeps look_edit for its rename field (K568) and its own menu bar (klook_menubar), as it is not a kui app. Tests: `make kui-host-test` passed, `make fuzz-kui-quick` passed and 60 s of the tree fuzzer without a failure; the kernel tests of keepfiles, Paint, Terminal, Calendar, Disks and Photos in QEMU (see the commits). Owner's answers (23 December 2026): Terminal's bar stays kui's 4 pixels, as every kui list; keepfiles keeps the notice on the X, has no "I've written it down" check box and no Copy button for the key, and kui's 12-point card inset is fine; the badge is round at any size (K577). A fresh agent's security review of keepfiles found no way for an agent to the password, the key or the setup, and eight smaller points, all fixed with tests: the working screen is followed whatever leads there (Try again or Ask at login again finding a setup another program started left it stuck), and can be closed if it can't be followed; a finished setup whose key another program took ends on Done with how to make a new key, not a blank key; a key left waiting is read only once the window is open; the kernel says "wait" (-EAGAIN) and "no answer" (-EIO) apart from a wrong password (`keepfiles_password_answer`); keepfiles_choose, _start and _status refuse an agent's cred themselves, as keepfiles_setup_partition did; Try again clears the failed try's steps; a stick that changed is said in words and looked at again; the kernel's strings are ended with a NUL. The Legion check (keepfiles at root's login, Paint's and Terminal's bars) closes it.
- [ ] TK8 API 1.0, the SDK, the designer's tools and the shared library, in four steps. **The order (owner, 22 December 2026): TK8 comes before TK7**; the apps still on their own drawing move later. So that freezing first doesn't lock out what those apps need:
  - [ ] TK8s Stabilisation, before anything else in TK8 (owner, 22 December 2026, after an outside review of kui): fix K522-K525, each with a test that would have caught it; allocation-failure tests across kui (every malloc made to fail in turn, the UI left as it was or failing cleanly); kui benchmarks in docs/BENCHMARKS.md (frame building, a large list, partial repaint, text-heavy views, custom painting and image drawing at 100% and 200%), measured before and after; a fresh agent's independent review of `user/kui` (the second of the folder's two reviews), aimed at how `core.c`, `layout.c` and `paint.c` keep state, invalidate and repaint. **So far (22 December 2026, wip/kui-tk8):** K522-K525 fixed, each with a host test that fails on the old code; `tests/host/kui_alloc_test.c` refuses each of kui's 72 allocations in four scenarios in turn (no crash or leak under ASan/LSan, errors reported, the ui usable after); the benchmarks (`user/programs/kui_bench.h`: `make kui-bench` on the build machine and `kuibench` on Kovalen, docs/BENCHMARKS.md "The toolkit"), before/after the same. Left: the fresh agent's review (the owner asked for no agents in this session) and `kuibench` run on the Legion
  - [x] TK8a The remaining apps checked on paper (Settings, Search, Task Manager, System Monitor, Music, Photos, Files, Notepad, Paint, Terminal, Kondensar, the desktop's dialogs): every control, behaviour and message each needs, listed against kui; what is missing is added before the freeze; **(on paper, 22 December 2026: TOOLKIT.md 6d. No app needs an existing call changed, so nothing blocks the freeze; eight additions found for later steps - a title while running, several windows, tray icons, drag and drop, waking on the program's own handles, a document element for big texts (design to the owner), bringing a window to the front and its opening animation, a pointer shape per custom element)** also, for the IDE (owner, 22 December 2026, after a second outside review): the catalogue complete for a designer - every message an element can send, with what it carries (today one per element), designer hints per property (a category, the kind of editor), read-only and derived flags **(done, 22 December 2026: `kui_catalog_hints` - section, editor, state/derived/data flags - and `kui_catalog_messages` - every element's messages with their payload; KUI_CATALOG.md shows both; host tests check them, and 15 input elements pressed alone send only what is listed; four wrong old descriptions fixed. "Read-only": nothing a file gives is; kui's own state is read from the meaning tree)**; the lifetime and ownership rules written down (who owns a `kui_ui`, a layout, an element's id, and when each stops being valid) **(done: TOOLKIT.md 7a; it found K528)**; a task helper on top of `kui_post` (work on a worker thread, cancel, the result or error back as a message; after K524) **(done, 22 December 2026: `kui_task_start`/`_cancel`/`_cancelled`, `KUI_WHAT_TASK`, 16 at once, quitting cancels and waits; kui_run ends the tasks before it closes the wake pipe; host test `test_tasks`, also clean under ThreadSanitizer; not for Lua yet)**; the agent controls in the API before it is frozen, so the AI layer can come later without breaking it (owner, 22 December 2026: "if we need some code for it now, so we can support it later") **(done, 22 December 2026: each window's agent switch - on, paused (-EAGAIN), off (-EACCES) - that only the program or the desktop sets; `KUI_PERSON_ONLY` (and `person-only` in layout files and the catalogue) for an element and everything inside it; `kui_refusal`, the words for which rule refused the last `kui_act*`, also what kui-lua's test calls return; `kui_set_agent_watch`, told of every agent action done or refused (the length typed, never the text); the meaning tree's `agents=` and `for=person`; a task started for an agent's message comes back as the agent's; the app's tick takes messages `kui_act` queued between events. Host test `test_agents`. Still to come with the AI layer: the transport that lets an agent outside the program reach a window (through the desktop, with the agent's identity checked by the kernel), the desktop's pause/stop control and "an agent is acting" mark, and the watcher wired to the action records)**; then API 1.0 frozen (TOOLKIT.md section 7's rules: only additions from then on). **Frozen by the owner on 23 December 2026: `tests/host/kui_api_1_0.c` records the 1.0 interface (140 functions, 9 typedefs, 468 constants, 32 structs) as compile-time checks, written by `tools/kui_api_freeze.py` and compiled by `make kui-host-test`, which also proves that three forbidden changes are caught and two additions allowed (TOOLKIT.md 7b). New: `KUI_VERSION_MINOR` and `kui_version_minor()`, raised by each 1.x addition. The agent parts listed above (the transport, the desktop's pause/stop and the action records) are additions and stay open.**
  - [ ] TK8b The SDK: headers, libraries, `.kapp` packaging, docs, samples, an app template for C and Lua (`make app-sdk`, docs/APPS-SDK.md); done when a person outside the project builds and installs an app from the docs alone. The milestone: a complete sample app made only with kui (a contact manager: lists, a dialog, background loading through the task helper, saving, themes, keyboard use), built, packaged and run through the SDK, with no special cases **So far (22 December 2026, wip/kui-tk8): the sample and the C template are done; not yet on the Legion. The owner approved the window's layout (list left, details card right) on 23 December 2026.** Contacts (apps/contacts): a list of people found by typing, added and changed in a dialog, deleted after a confirmation; the file (/config/contacts.list) read by a kui task and saved by another, one save at a time, with file_save_atomic; a file it can't read is shown in a red bar and never saved over; Ctrl+N, Del, Enter and Esc; agents may find, add and change, and the status bar says when one did, while every Delete is KUI_PERSON_ONLY. Its Makefile includes only build/app-sdk.mk, and Kovalen's GNUmakefile calls it the same way; apps/c-template is the smallest app to copy, built the same way. The bridge now carries golden.c, so an SDK app's self-test checks reference pictures. Tests: the model's reader under a fuzzer (tools/fuzz/kui/fuzz_contacts.c: refused whole, or written and read back to the same list and bytes; in fuzz-kui-quick); the app's own self-test (99 checks: the model, the window headless, four pictures in the dark and light themes) on the build machine under ASan/UBSan (make contacts-host-test) and on Kovalen after installing the package (KTEST the_c_samples_install_from_kapp_and_pass_their_selftests, which also runs the template's), the same hashes on both. Left for TK8b: a person outside the project building from docs/APPS-SDK.md alone (the owner, or a fresh agent once agents are allowed again).
  - [ ] TK8c The inspector and headless preview a designer needs (TOOLKIT.md section 6c). A rule: the preview never runs an app's own code - custom painters and slots show placeholders - so opening a project in the designer can't open files, reach the network or start work **So far (22 December 2026, wip/kui-tk8): done for the toolkit's part; not yet on the Legion.** `kui_layout_preview` draws a layout file in a theme, at a scale and size, with the designer's samples for its bound values; no app code runs (no app exists: messages go nowhere, slots are placeholders). `kui_inspect` gives one element's facts and properties as versioned text, off unless `kui_set_inspect` turns it on, a password's text hidden. `build/host/kui-preview` renders a file to a BMP. Tests: the counter's file previewed draws the C counter's pixels exactly; missing samples are named; bad options refused; a slot's placeholder; the inspector off, on, a missing element, a password box; the layout fuzzer previews every file it takes (974,520 runs in 60 s, clean). Left: K530 (the person's switch for installed apps, and the IDE's way to inspect another program's window).
  - [x] TK8d kui as a shared system library: the kernel refuses every program that needs a dynamic linker today (`src/proc/elf.c`), so this needs a loader and its security design (how a library is checked before it is loaded, W^X while relocating, the app hash rule). The options go to the owner first, one of them: kui stays static at 1.0 and becomes shared later **The options are written (22 December 2026): TOOLKIT.md section 11a (A static at 1.0, B a user-space loader, C a shared kui page set; recommended A now, B later).** **The owner's choice (23 December 2026): A, kui stays static at 1.0.** A user-space loader (option B) comes later as its own step, with its own security review, when a second shared library is wanted (C#'s runtime, TK10, is the likely first).
- [ ] TK9 Accessibility service, high-contrast theme, text scaling. **The owner (23 December 2026): one high-contrast theme, "High contrast black" (pure black, white text, cyan selection, yellow focus and links, green for disabled; chosen from three drawn by kui); no speech yet** - the screen reader shows what it would say in an on-screen caption; a speech engine comes later (its own step, a permissive C engine) **Part 1 (23 December 2026, wip/kui-tk9): high contrast and text scaling; kui 1.5.** The owner chose one theme, "High contrast black" (A of three drawn candidates), with the draft's faults fixed. res/themes/high-contrast.theme, also built into kui (`kui_theme_builtin_high_contrast`); `contrast = high` in a theme file and `struct kui_theme.flags` mark it. Its colours are in docs/DEFAULT_LOOK.md "High contrast": black, white text and edges, cyan #1AEBFF selection with black text, a yellow #FFFF00 focus ring and links, green #3FF23F for disabled, eight resource colours each over 8:1 and far apart, no shadows. The person turns it on in Settings > Accessibility > High contrast (`[accessibility] high_contrast`, the first reserved byte of `system_choices`, `kui_choices.high_contrast` at the struct's end; 1.0's 36-byte struct still taken). The switch is person-only (docs/AI.md 3.1; the owner: only it, the page's other choices stay open to agents). While it is on, kui uses that theme whatever the app or the dark/light choice says, and forces colours: literal colours give way to the role's token; a control that lost its face gets an edge; a disabled control is a green outline with green text; text keeps 7:1 and marks 3:1 on their composited ground (else black or white, whichever reads); chosen text in a box is redrawn black on cyan; images, swatches and `KUI_CONTENT_COLORS` keep theirs. The focus ring always shows, also on NO_RING parts; `kui_high_contrast()` tells custom painters; the meaning tree says ` contrast=high` (docs/TOOLKIT.md "Built in 1.5"). The desktop follows (shelllook.c): the Pantheon panel, every drop-down, the title bars and the desktop's dialogs; its faint see-through tints become solid (`shell_tint`, `shell_line`, `shell_track`); other months' days in the calendar are the disabled green. Tests: kui_core_test (forced colours, the ring, choices old and new, follow, 11 high-contrast pictures), kui_test (the file equals the built-in theme; every text pair 7:1, every edge and mark 3:1; distinct resources), the tree fuzzer toggling it (440,620 runs in 5 minutes, clean), kuitest on Kovalen (43 pictures), the desktop shell scene in high contrast (9 pictures), Settings' Accessibility page in high contrast and its agent gates (refused on High contrast, allowed on the others), Task Manager's processes in high contrast (its CPU and memory heat colours give way, as Windows' do). Found on the way and fixed: `make test-one` with a KTEST longer than the kernel's 255-character command line ran all 1476 tests (the kernel drops the cut word); it now refuses. Text at 150%: every kui app's self-test scenes were drawn at 150% text and in high contrast and looked at; Calendar's day numbers (cut to "...") and Notepad's selected text (white on cyan) were fixed; the rest is K583 (fixed widths cut words) and K582. **Apps built before TK9 need a rebuild:** their kui checks `system_choices`' reserved bytes are zero, so while high contrast is on (the first reserved byte) they refuse the whole WM_EV_SETTINGS and stop following every setting (theme, accent, text size) until it is off; every Kovalen-apps app needs a rebuild against this kui. **The fresh review (23 December 2026), each fix with a test:** Disks lost its partition colours (a share's colour is now content, like a swatch; the Delete tool's danger colour and the banners' edges are tokens; Disks has a high-contrast picture); `kui_set_theme` let an app's own `contrast = high` theme replace High contrast black - now, while the person has it on, kui uses only High contrast black's colours (an app's theme keeps its sizes and fonts), turned on and off at once by `kui_set_choices`, and the meaning tree's ` contrast=high` means the person's choice; the desktop's states all looked alike in high contrast (one solid face for every faint tint) - each now has its own token (`shell_state_face`: rest none with an edge on buttons, hover, pressed; a chosen day cyan with black digits, today a cyan ring; the chosen network and window-list mode a white edge; no grey avatar discs or groove shade; week numbers and weekend initials white, green being "not available"; a 10th high-contrast shell picture shows the calendar's states); the caret on the cyan selection is black; layout files and Lua take `content-colors` (the 65th property, past 1.0's 64-bit catalogue mask: kui's own property sets are two words, `kui_catalog_has` answers for it); the cost was measured (`kui_bench --contrast`: a frame took 38-57% longer under high contrast; layout no longer works out forced colours for fonts, and the diff and paint keep each container's ground for the pass, so it is now 3-15% longer, paint unchanged). Left: K482 (the Classic layout and the lock screen), K580-K583. No speech (owner, 23 December 2026); the screen-reader service is part 2.
- [ ] TK10 C#: NativeAOT on Kovalen's musl, then the `Kovalen.Kui` binding. **The owner (23 December 2026): the .NET SDK (MIT) may be used on the build machine** for NativeAOT, fetched and pinned by SHA-256 like the other sources; nothing of it ships in the ISO but each app's own compiled program **So far (24 December 2026, wip/csharp-tk10; not merged, not on the Legion):** stage 1 and stage 2 work in QEMU. docs/CSHARP.md has it all. *Building:* the .NET 10 SDK (10.0.405, runtime 10.0.16) and the NativeAOT packages are fetched and pinned (`tools/fetch_dotnet.sh`: SHA-256 for the SDK, version and SHA-512 for each package, restored offline into build/, nothing committed, nothing shipped); `tools/kovalen-dotnet` isolates the SDK; `user/csharp/Kovalen.props` sets NativeAOT for linux-musl-x64, static at a fixed address, InvariantGlobalization, and bakes in the GC's settings (1 GiB region range, 1 MiB regions, workstation GC); `tools/kovalen-dotnet-link` links against Kovalen's musl and refuses PIE, shared, other targets and linkers. Two runtime objects are replaced at link time, each checked to be the one known or the link is refused: the stack-guard cookie moved to writable data (Kovalen refuses mprotect on a program's image; K648), and minipal's random bytes read getrandom instead of a missing /dev/urandom (which had seeded string hashing and Random.Shared from the time in seconds; K649). `tools/csharp_check_program.sh` checks every program after the link (the Rust checks: Kovalen's musl, static, no PT_INTERP, no W+X, no raw system call outside musl; then NativeAOT code and the Kovalen.props mark); `make csharp-check-test` proves each refusal. *Kernel change K640 (reviewed by a fresh agent, see below):* a private anonymous MEMORY_NONE mapping is promised only when made usable (the GC's 1 GiB reservation was refused before); still no overcommit. *What works (cstests, one KTEST per part):* threads and the pool, locks and channels, time, random, files, the console, exceptions with hardware faults, the GC (collections, finalizers, large and pinned objects, OutOfMemoryException), arguments and environment, exit codes, crashes with a clear end (unhandled exceptions and FailFast: .NET's report and SIGABRT; a stack overflow: the kernel's crash report), the crypto classes' clear refusal (no OpenSSL, K644), and hostile files and GC settings. *Stage 2:* `Kovalen.Kui`, generated from kui's catalogue by `tools/kui_cs_binding.c` (`make kui-cs-binding-test`, in host-tests, holds the committed Kui.g.cs to it), calls kui's C API through DirectPInvoke, statically linked; `cscounter --selftest` draws exactly the C counter's pixels (0e2f3cd5865185c9) with the same meaning tree in four states, and checks agent presses, refusals, a long undo history and every element. Undo by generation numbers; writing it found the same history bug in the Lua binding (K641, fixed). *Tests (24 December 2026):* the C# and memory KTESTs (`memory_reserved`, `memory_on_touch`, `a_csharp`, `csharp`: 25 tests) with REPEAT=2: 50/50 on 1 CPU and 50/50 on 4 CPUs (after the review of 13fa82c, 30 tests: 60/60 on each); `make csharp-check-test`, `make kui-cs-binding-test`, `make kuilua-host-test` and `make host-tests` pass; one earlier run saw `memory_on_touch_a_refused_touch_ends_only_that_program` 5 pages off at its end (on_touch_test.c:413), not seen in the four runs since. The full `make test` came after the merge (below). *Measured (QEMU, no KVM, 4 CPUs):* start to exit cshello 363 ms, rusthello 62 ms, muslhello 24 ms (K650); cshello 2.06 MB on the image (rusthello 0.62 MB, muslhello 0.16 MB). *Open:* K642 (C# in the app SDK), K643-K651, K653, K654. *Review of 13fa82c (a fresh agent; 24 December 2026), each item checked against the code:* K640's accounting right. (1) true: the link wrapper never checked that both replacements happened; it now refuses a link without both archives by path (and `-l` forms, response files), checks the rewritten object and the linked program. (2) true: the cookie was upstream's tick count and now writable; it is now 8 bytes from getrandom, set before managed code. (3) done: KASSERTs of the reservation invariant in populate and process_protect. (4) measured, K651. (5) tests added: many reservations up to the mapped limit, the region cap during a commit, MEMORY_ON_TOUCH with no access, two threads protecting overlapping ranges, region counts back to their start. (6) true: the check's gaps are documented as a lint, and PT_GNU_STACK is checked. *Merged with Development (Helium-839, 24 December 2026), then the full `make test`:* the three C# programs (10.7 MB) on the test image showed two things. (a) Fixed: the bootloader's memory map grew past the physical allocator's 256-region table (176 files), and one usable page was left out (`pmm_bitmap_matches_counters_through_alloc_and_free` caught it, `lost_pages == 0`); PMM_MAX_REGIONS is now 1024, as many as the boot side keeps, held to it by a static assertion in kernel.c. (b) Open (K652): the files stay in RAM, so the test machine boots with 177 MiB free instead of 188, and `notepad_editing_core_passes_its_self_test` fails its 50 MB save (selftest.c:1790) in the full plain run, twice; alone, or after the tests just before it, it passes, and the full plain run without the C# programs passes it. (c) Fixed: the shared test helper `ktest_run_waiting_for_randomness` (src/proc/musl_test.c) returned at a failed check while the generator was still made unready, so one missing program failed about 40 later tests that need random bytes (accounts, the vault, disk encryption) in the run without the C# programs; it now gives the generator back before any check. (d) Fixed: tests/early-fault-test.sh ran QEMU for a fixed 12 s, and with the larger test image the report came after about 10.9 s under UEFI without KVM (failed 3 times, once with a QEMU that ignored SIGTERM and held the run for 40 minutes); it now stops QEMU as soon as the whole report is in the log, waits at most 90 s, and kills a QEMU that ignores SIGTERM (BIOS 10 s, UEFI 12 s). *Full `make test` on 12f50fe (24 December 2026, `make -k`, then the parts it held back):* plain kernel 1530/1532 (Notepad's 50 MB save, K652; `thermal_hwinfo_answers_for_everyone` once, K653), IOMMU 616/616, no-AML 228/228, host checks and the C#, Rust and binding checks, all 41 quick fuzzers, Secure Boot, boot policy 18/18, boot stages 13/13, recovery, boot menu, GPT stick, secure screen, hardware faults, service kill, scrollback and battery all passed; the early-fault test failed as in (d), and passed after its fix. (e) The owner's decision on K652: the C# test programs moved to an image of their own (`make test-csharp`; the usual images leave the C# tests out with `ktest.not=csharp`); the draw-down itself is K654. *Full `make test` on 2d507a5 (24 December 2026) passed:* plain kernel 1518/1518 (16 C# tests left out by `ktest.not=csharp`; Notepad's self-test passed with 188 MiB free after boot), IOMMU 616/616, no-AML 228/228, C# image (`make test-csharp`) 18/18, host checks and the C#, Rust and binding checks, all 41 quick fuzzers, Secure Boot, boot policy 18/18, boot stages 13/13, recovery, boot menu, GPT stick, secure screen, hardware faults, service kill, scrollback, battery and the early-fault test (BIOS 9 s, UEFI 11 s); run once. Before it, `make test-csharp` passed 18/18 on 1 CPU and on 4. The run on d156030 had failed `the_sysmon_app_writes_a_report`, which checks the end of the test menu's boot options; `ktest.not=csharp` now comes right after `selftest` (2d507a5).
- [ ] **The owner's Legion report on Music and the sound (24 December 2026, wip/music-volume; not merged, not yet on the Legion).** (1) *Scrolling in Music's other views:* over Albums, Artists, Folders and Playlists every tile carried a full-size tracked overlay that kui sent the wheel to, and Music dropped it, so the wheel scrolled only over the gaps; the Queue's (and an open playlist's) drag grip covered the whole row the same way. The overlay is gone; the grip has the new `KUI_WHEEL_PASSES`. kui's own scroll bars were only drawn: they now drag, page and light up (kui 1.6, docs/TOOLKIT.md "Built in 1.6"), a list falling short after a resize or a scale change is described again, and the meaning tree gives a list's ` scroll=Y/MAX`. In tiles PgUp/PgDn counted the list's padding as a column and Shift+Up/Down moved by one tile: both fixed. (2) *A click selects, a double click or Enter opens*, in Albums, Artists, Folders and Playlists (the overlay opened on a single click); agents keep the open action by name (`kui_act_choose` ACTIVATE) and the menu. (3) *The panel's sound flyout* (desktop/volume.c): under the master a foldable "Apps" line (kept in the desktop's settings, `sound.apps_open`) and a row per program with sound streams, playing or paused, with its Applications name and icon, its speaker (a click mutes that app alone: a cross, a grey slider, "Muted"), slider and percentage; four rows in sight, then it scrolls (wheel, a bar that drags and pages, the keys); "No apps are making sound" when none; Tab reaches every part with a ring (yellow in high contrast); no extra mute box (owner: the speaker does it). Settings > Sound's card follows: "Apps", every program (it showed 8), not the kernel's own tests, "Paused"/"Playing". (4) *Music's volume is Music's own* (AUDIO_PROGRAM_VOLUME on its pid, as the video player's `audio_stream_volume`): it changed the master before, so the slider and M turned all the sound down; now the master stays, and the flyout's Music row and Music's slider follow each other. No other app in this repository changes the master (only Settings > Sound, the panel and the `volume` command, as they should). Open: K680-K683; K684 decided by the owner: only apps using sound; the shell is drawn at 100% (K482), so the flyout has no 150% picture.
- [ ] **The login screen's first stage (owner, 25 December 2026, wip/login-welcome; not merged, not on the Legion).** The login screen now starts with the desktop picture, sharp, a small "Log in" button centred low (the owner's option 1) and, in the bottom-right corner, a row like Windows 11's, its items 50 pixels at 100 % (the owner asked for them about 25 % larger than first drawn, spacing with them): Keyboard layout (its short name, "US"), Network (the panel's icons), Accessibility and Power, white, without backgrounds; nothing else in the lower part. Log in (click, Enter, or Space with the focus on it) opens today's sign-in over the same picture blurred exactly as the lock screen's - one code for both (`user/programs/login/backdrop.c`, moved out of secure.c; the blur is pixel-identical to before, a host check pins it), made once when the sign-in opens, never per frame. Esc in the empty name field, or LOGIN_IDLE_MS (the lock screen's 30 s) without a key, click or mouse movement, goes back, and everything typed is wiped. On the first stage no field exists: keys other than the row's are dropped, so a password typed blind goes nowhere (a self-test and secure-screen-test.sh check it). Keyboard only: Tab, Shift+Tab, Left and Right move through Log in and the four items, Enter or Space opens a menu, Up and Down move, Esc closes; the focus ring shows on any key, a click hides it. The menus: **Keyboard layout** lists the kernel's layouts and switches - the kernel lets the session's own login screen do it while nobody is logged in (K770, the owner's choice; any other copy is refused and shows the kernel's reason), and a login puts the layout back before the desktop sets the person's own; **Network** is read-only status (wired or Wi-Fi, address, speed; NET_STATUS and NET_WIFI_STATUS are anyone's to read), because joining a network needs root or the person logged in; **Accessibility** has High contrast (kui's High contrast black tokens) and Text size 100/125/150 %, for this login screen only, in memory, both stages, until someone logs in - nobody's saved settings are read or changed (K771, later); **Power** has Restart and Shut down through the same do_power() and initk gate as the sign-in's buttons; Kovalen has no sleep, so there is none (K772). The row's icons are the panel's (moved to `user/look/glyphs.c`, shared by the desktop's panel and the login screen; drawn the same at the panel's scale 1, 1.25 times larger in the row); the accessibility icon is new and Kovalen's own (a figure in a ring); the layout is its short name in text, as Windows 11 shows it. The randomness line, the version, the in-memory notice and the sign-in's Restart/Shut down buttons stay on the sign-in stage, unchanged. Every item and menu row has a name and state in a kui-format meaning tree (`login_welcome_meaning`); no channel reads it from the login screen yet (K773). The desktop picture is /res/wallpaper.png, the lock screen's; /res/login.png is removed (K774). Tests: the login host check (`make login-host-test`: 948 checks - golden images normal, focus ring, high contrast; the button and row placed and found at 7 screen sizes and 3 text sizes; every menu row found; names and meaning text, quoting; the blur pinned), `login --selftest` (first-stage golden images; driven without a window: blind typing goes nowhere, Tab order and wrap, each menu by keys and clicks, high contrast and 150 % taking effect, the layout switched or refused as the kernel's rule says for that run, a power choice refused when not allowed, Enter/Space/keypad Enter/click into the sign-in, Esc and the exact time-out back) run as root and as `nobody` (two KTESTs), and every end-to-end script that logs in presses Enter on the first stage first (secure-screen-test.sh also checks the first stage shows no version in the corner and the sign-in does, and switches the layout to UK from the real login screen's menu before logging in, expecting the kernel to put US back at the login). Run for this step: the login host check, the login, input-rule, session, secure-screen and lock KTESTs and the desktop shell scene twice; secure-screen-test twice; service-kill, battery and hw-fault tests twice (before K770); gpt-stick-test and the *-shots scripts once. A fresh security review found no high or medium issues; its low ones are K775-K777 (fixed) and K778 (open). Pictures by the real renderer: `make login-shots` (build/golden/login-*.png).

### Real hardware checkpoints

At the end of every stage the owner boots the ISO on the Legion 5 and
reports what works. A stage is not finished on QEMU alone.

---

## 4. The kernel debt register

Every limit found while building something above the kernel goes here,
with who found it. The audit in v0.2 verifies each item and adds what it
finds. Items marked *reported* came from an agent's report and still need
confirming.

| Id | Debt | Found by | Plan |
|---|---|---|---|
| K1 | ~~No threads inside a user program~~ **Done in v0.2:** `SYS_THREAD`, `SYS_FUTEX`; per-thread FS base (TLS) and FPU state; an exit group ends every thread on exit, kill or crash (the crash report names the thread); thread handles for join and `SYS_HANDLE_WAIT`; limits 256 per program, 2048 in all; the user library has threads, TLS, mutex, condition variable and once, and a locked malloc. Apps still have to be changed to use them | Music, Photos, Disks | done (v0.2) |
| K2 | ~~No pipes (`a \| b` in the shell)~~ **Done in v0.3:** `SYS_PIPE` (75): a pipe is two handles (kernel object type 9), a 64 KiB ring; writes of up to 4096 bytes are atomic; the end of the stream when every write end is closed; -EPIPE and SIGPIPE with no reader; non-blocking ends; `SYS_HANDLE_WAIT` (readable / writable / hung up); read and written with `SYS_FILE_READ`/`WRITE`. `PIPE_SPAWN` starts a child with pipe ends or files as its standard input, output and error (console reads and writes go to them; children inherit them). KTESTs in `src/proc/signal_test.c`, checks in `pipetest`. The shell's `\|` syntax waits for the user-space shell (K97) | design | done (v0.3) |
| K3 | ~~No way to ask a program to stop politely (signals or a message)~~ **Done in v0.3:** `SYS_SIGNAL` (76): per-process actions, per-thread masks, pending sets per process and per thread; HUP, INT, QUIT, KILL, USR1, USR2, PIPE, ALRM, TERM, CHLD (default: end the program; CHLD ignored; KILL can't be caught or blocked). A handler runs on the thread's stack with the full register and FPU state saved in a frame there; `SIGNAL_RETURN` puts all of it back. A wait that accepts signals ends with -EINTR, or the call is made again when the handler asked (`SIGNAL_RESTART`) or nothing was delivered. `process_end` (Task Manager's End, `SYS_PROCESS_END`) is a polite stop: SIGTERM, and a kill 5 s later if the program is still there; a program without a SIGTERM handler ends at once, as before. Ctrl+C in a shell sends SIGINT to the job (the third press kills). Same user or root; the protected service can't be signalled. KTESTs in `src/proc/signal_test.c`, checks in `signaltest`, `termtest`, `syscalltest`. Limits: K95-K98 (K95, K96, K98 done) | Task Manager | done (v0.3) |
| K4 | Scheduler: ~~no priorities, no suspend~~ (**done in v0.2:** four levels with stride scheduling 1:4:16:32 so none starves, `SYS_SCHED`, Task Manager column and menu); ~~still one run queue set and one lock for all CPUs~~ **Done in v0.3:** one run queue and lock per CPU (`src/sched/sched.c`, top comment: lock order caller's lock -> `wait_lock` -> run queue lock(s), a second run queue lock only ever tried; then `threads_lock` alone). New threads go to an idle CPU or the least loaded; woken ones to their previous CPU if idle, else an idle one, else the lighter of previous and this; idle CPUs steal; every 8 ticks a CPU pulls one thread from the busiest when that evens the weighted load, and any waiting thread from a CPU whose tick has not come for 30 ms; an IPI wakes an idle CPU. Stride passes are charged with the CPU time used, not per turn. KTESTs `every_cpu_runs_threads_and_levels_share_by_weight`, `idle_cpus_steal_and_busy_cpus_balance`, `wake_sleep_migrate_and_interrupt_lose_no_wakeup_and_no_memory` (`src/sched/sched_cpu_test.c`), run with TEST_SMP=4 too. What remains: K100, K101 | Task Manager, ROADMAP limits | done (v0.3) |
| K5 | ~~No demand paging, copy-on-write or page cache~~ **Done in v0.3 Foundation:** every program region only reserves addresses; a zeroed page is given at first touch (`mm/fault.c`). Memory that may need RAM later is promised when mapped and a map is refused (-ENOMEM) if all promises could not be kept (`mm/user_memory.c`); if RAM is gone at a first touch anyway, only that program is ended (`EXIT_OUT_OF_MEMORY`, a log line). A fault the kernel takes with a spinlock held, interrupts off or preemption off is refused and the copy fails with -EFAULT (futex.c reads under its lock with `copy_from_user_atomic` and retries). `SYS_MEMORY` (78) maps files read-only, private (copy-on-write) or shared-writable through one bounded page cache per file (`mm/page_cache.c`) that `read`/`write` share while it exists; shared pages are written back through the file system's ordinary write path on sync, unmap, close and `vfs_sync_all`; clean pages are evicted under pressure. Partial unmap, protection changes, `DONT_NEED`. KTESTs in `src/proc/memory_test.c`, `maptest`. What is left: K90-K94 | README "never got" | done (v0.3) |
| K6 | ~~The kernel half never frees page tables~~ Confirmed, **fixed in v0.2:** empty level-1 tables of the kernel area are freed (the upper levels stay: every address space shares them); a KTEST ends many processes and threads and checks every page and heap object comes back | Terminal | done (v0.2) |
| K7 | ~~A program can start only about 64 children~~ Confirmed (`PROCESS_MAX_CHILDREN` 64), **raised in v0.2** to all but 16 of the 256 processes the system allows (the total is bounded by `PROCESS_LIST_MAX`, so a task manager always gets the whole list) | Task Manager | done (v0.2) |
| K8 | ~~Sound from several programs is not mixed~~ **Done in v0.3:** a mixer in the kernel (`src/drivers/audio/mixer.c`, driven by `audio.c`). Programs open sound streams (handles, kernel object type 10; `SYS_AUDIO` operations 6-14): S16 or F32, mono or stereo, 8000-48000 Hz, a bounded ring of 10-2000 ms, volume 0-100 and mute, pause/resume, drain, flush with a fade, non-blocking writes (or `AUDIO_WRITE_WAIT`), `SYS_HANDLE_WAIT` reports writable; closing or ending fades out over 5 ms. Mixing is at 48 kHz: exact integer resampling with no drift (linear interpolation), per-stream x per-program x master gain on the volume-squared curve with a 5 ms glide, saturating sum. The mixer stays 15 ms ahead of the device (up to 60 ms after an underrun); underruns are counted and play silence, the played part of the device's buffer is silenced at once (never old sound). A per-stream clock (frames played, the time they were heard, latency) from the device's position (LPIB); a null output on the timer when there is no device. `AUDIO_PLAY`/`STOP`/`FADE_OUT`/`INFO` go through a default stream per program; Music plays through a stream of its own; the desktop's sound popup has a slider and mute per program. The refill trigger is `audio_refill_now()` (for an interrupt). KTESTs in `mixer_test.c` and `audio_test.c` (exact mixing at two rates, saturation, 60 s at 44.1 kHz without drift, the clock at the real rate on the device and the null output, underrun silence, a program ending mid-stream frees everything); `audiotest`, `syscalltest`, `fuzz` (silent streams only) | Sound, Music | done (v0.3) |
| K9 | ~~The window protocol has no window list or "activate window"~~ **Done in v0.3 Foundation:** the window protocol (`user/wm/protocol.h`) gained FRAME PACING - the desktop composes on a steady clock, at most one frame per refresh slot (the rate from the monitor's EDID, read by the kernel and reported in `display_info.refresh_mhz`; 60 Hz when unknown; `[display] refresh_hz` overrides), and a program that asks (`WM_FRAME`, `wm_window_animate`) gets one `WM_EV_FRAME` per composed frame with the frame number, the moment it reached the framebuffer, the period and the next frame's time; never while minimized, covered or locked - and a WINDOW LIST: `WM_LIST_WINDOWS` (id, title, program, app name, icon, pid, user, state, workspace; paged), `WM_WATCH_WINDOWS` change events (created, closed, title, activated, minimized, restored, maximized, unmaximized), `WM_WINDOW_ACTION` activate / minimize / restore / polite close. Rule: a program may see and act on a window of its own user, or anything as root. The panel's open-apps list, the taskbar and Alt+Tab read the same list (`desktop/winlist.c`). The kernel copies up to 32 rectangles as one downward sweep (a frame tears at most once). Statistics: Super+F, `desktop --stats`, `WM_GET_STATS`. KTESTs `src/proc/frames_test.c`, `wmtest frames / list / perm-*` | Task Manager | done (v0.3) |
| K10 | ~~`memcpy` is a bare `rep movsb`~~ Confirmed (kernel too), **fixed in v0.2:** 16-byte SSE moves in programs, `rep movsq` in the kernel, overlapping word moves for short sizes; a host test checks both against byte loops | Terminal | done (v0.2) |
| K11 | ~~The fuzz test's free-page check fails now and then~~ Root cause, **fixed in v0.2:** clean-up after a run is asynchronous (a fixed sleep raced it), the heap caches one empty slab per size, and kernel page tables were never freed (K6). `mm/leakcheck` waits for the threads to be gone, trims the caches and compares exactly | Terminal, several runs | done (v0.2) |
| K12 | The shell and the session manager live inside the kernel | design | **Decided (v0.2 audit): both move to user space, in v0.3** - the shell first, at the start of v0.3 once pipes (K2) and stop requests (K3) exist; the session manager after the security service (S4) can hold the password hashes. Until then: no new shell commands that reach kernel data except through the locked interfaces programs use. See "K12: the decision" below |
| K13 | ~~Programs are boot modules: nothing can be installed or removed; the app list is fixed in `apps.c`~~ **Done (December 2026):** apps are installed from `NAME.kapp` into `/InstalledApps` on the kept-files partition and run only while their folder hashes to the list (`src/security/apps.c`; "After Stage F", items 2-6) | design | done |
| K14 | ~~No per-program disk and network accounting~~ **Done:** every program counts the bytes through its file calls (`SYS_FILE_READ`/`WRITE` on files, not pipes) and its sockets (`SOCKET_SEND`/`RECV`); `process_details` gives them (four of its spare fields) to the program's own account or root only (`PROCESS_DETAIL_IO_HIDDEN` otherwise), and the Task Manager's Properties box shows "Files" and "Network". Counted at the system call, so it is what the program asked for, not disk blocks (the block cache is shared) | Task Manager | done |
| K15 | Every app had its own controls; `user/look` is only a start of a toolkit. **Planned (December 2026):** the toolkit, docs/TOOLKIT.md and "The toolkit (TK0-TK10)" | ROADMAP priority 5 | v0.3 |
| K16 | ~~Block devices have no reference count: `block_find`/`block_list` hand out bare pointers, safe only while the caller holds the storage lock or a claim~~ **Fixed in v0.2.1:** `block_get`/`block_get_all` take a reference, `block_put`/`block_put_all` give it back (`block_hold` adds one, `block_exists` checks a name); a partition's reference also counts on its disk. `block_unregister` takes the disk and its partitions off the list at once, then waits for the count to reach zero before the driver may free it; a partition removed by a rescan while referenced is freed by the last put. `storage_forget` unregisters outside the storage lock. Every caller converted (shell, storage, disk manager, USB disk, tests); KTESTs `block_unregister_waits_for_the_last_reference`, `block_rescan_defers_freeing_a_referenced_partition` | v0.2 audit (storage) | done (v0.2.1) |
| K17 | ~~FAT12 and FAT16 are refused (small USB sticks, camera cards); only FAT32, exFAT and NTFS are read~~ **Done:** the FAT driver reads and writes FAT16 and FAT12 too. The type follows the cluster count alone (Microsoft's rule: under 4085 FAT12, under 65525 FAT16; the boot sector's text is ignored), except that a FAT32-shaped boot sector stays FAT32 as before; 16-bit and packed 12-bit FAT entries (one can straddle two FAT sectors), their end-of-chain and bad values, the fixed root directory (full is `-ENOSPC`), FAT16's clean bit, the free space counted from the FAT (no FSInfo); both FAT copies kept alike; `fsck`, the Disks check and labels work on them; formatting and resizing stay FAT32 only. Mounting rules unchanged (a FAT12/16 volume is never the system disk). KTESTs in `src/fs/fat1216_test.c` on a stick `mkfs.fat` made (checked after by `fsck.fat`), a hand-made FAT12 and the exact cluster-count limits; FAT12 and FAT16 seeds for the FAT fuzzer | v0.2 audit (storage) | done |
| K18 | The xHCI transport itself (TRB rings, event lengths, port status changes) is not fuzzed: only the descriptors and the SCSI layer above it are. A malicious device controls the transfer lengths the controller reports | v0.2 audit (USB) | v0.3: a fake controller for the host harness |
| K19 | ~~xHCI `start()` failing (controller stuck in reset) leaks its register mapping and rings; the thread just ends~~ **Fixed in v0.2.1:** setup is `bring_up()` + `give_up()`: a failure before the controller had any ring address (DCBAAP/CRCR/ERSTBA) frees every page and the register mapping; after that the pages are kept on purpose (it may still write them, as in K67), the controller is told to stop, the mapping is dropped, and `xhci_controllers_leaked()` counts it. The thread frees its `struct xhci`. KTESTs on pretend registers (`xhci_given_up_before_its_rings_frees_its_pages`, `xhci_given_up_after_its_rings_keeps_its_pages`) | v0.2 audit (USB) | done (v0.2.1) |
| K20 | ~~A FAT or exFAT chain walk is bounded by the volume's cluster count, not by time: a crafted large stick with looping chains can keep a kernel thread busy for seconds per read~~ **Fixed in v0.2.1:** a chain is checked once, at open (exFAT: also when a folder is entered): it must end within ceil(size / cluster size) clusters, a directory within 2 MiB (FAT) or its size (exFAT, at most 256 MiB); a loop or a longer chain is -EIO, and `fsck` reports and cuts the same chains. A file opened to be emptied is not checked, so a damaged file can be replaced; extending a directory walks at most a directory's worth of clusters. KTESTs `fat_refuses_looping_and_overlong_chains_at_open`, `exfat_refuses_looping_and_overlong_chains_at_open`; `make fuzz-check-storage` passes | v0.2 audit (fuzzing) | done (v0.2.1) |
| K21 | Host fuzzing uses gcc's `trace-pc` coverage (hashed addresses, coarse) and a home-made driver: no corpus minimisation, no structure-aware mutation of directory entries, images capped at 8 MiB | v0.2 audit (fuzzing) | when clang's sanitizer runtime is installed: `make fuzz FUZZ_CC=clang`; larger sparse images |
| K22 | ~~Not read line by line in the v0.2 storage audit~~ **Done in v0.2:** every listed file read (`src/input`, `src/lib`, `src/boot`, `src/shell`, the PS/2, mouse, vmmouse, serial, RTC, timer, PCI, screen, ACPI, NVMe, AHCI and HD Audio drivers, `ramdisk.c`, `bootfs.c`, `ramfs.c`, `vfs.c`, the write paths of `fat.c`). Fixed: a cut-off kernel command line could turn a longer word into `nvme=rw` (a cut word is now dropped); ACPI read past a table's end in `_S5_`, had no RSDT fallback, cut the 64-bit PM1 addresses to 32 bits and re-read a table's length to unmap it (every length is now bounded, a new fuzzer `acpi`); NVMe doorbell stride outside the mapped registers, an overflowing block count, a deadline skipped by stale answers, an oversized MDTS shift; the PS/2 receive loop with no bound when the clock stops; input sums and `-INT32_MIN` overflowing; the line editor completing a word longer than its buffer (fuzzer `line_edit`); the AES tables published without ordering; a rename into itself through a bind mount (a loop of ramfs nodes); a private ramfs root creating a second entry of a hidden name; the RAM disk trusting its caller's range; HD Audio freeing DMA memory with bus mastering on. Threat 3: the shell's `kill` could end the security service and, like `shutdown`, `reboot` and `logout`, ignored the foreground rule `SYS_POWER` and `process_end` apply - a window in the background now may end only its own jobs. KTESTs for each; what is left is K70-K71 | v0.2 audit (storage) | done (v0.2) |
| K30 | ARP can be spoofed by anyone on the LAN: replies are believed (the stack refuses claims to our own address, broadcast/loopback senders, and warns when the gateway's MAC changes, but cannot tell who is right) | network audit (S6) | needs static entries or a choice in Settings; later |
| K31 | DHCP has no authentication: a rogue server that answers first wins (answers are sanity-checked, by `netk` since v0.3: host addresses, netmask, router on the subnet, lease at least 60 s; ACK/NAK only from the chosen server) | network audit (S6) | inherent in DHCP; a fixed address option would help - v0.3 |
| K32 | No 802.11w (protected management frames): anyone in radio range can forge a deauthentication and drop us off Wi-Fi (denial of service only; reconnects) | network audit (S6) | needs BIP/IGTK in the station and the AX201 driver; v0.3 |
| K33 | ~~No SYN cookies: when all 256 half-open slots are full the oldest half-open connection is dropped (any listener); a flood at line rate can still starve real handshakes~~ **Done (December 2026):** a SYN that finds no room - its listener's backlog, the system's 256 half-open slots, its address's share (K154), or no socket to be had - is answered with a SYN cookie and nothing is kept. The ISN carries the period (64 s, 5 bits), an index into eight MSS sizes (3 bits) and 24 bits of HMAC-SHA256 over the 4-tuple, the client's ISN and the period; each period has its own key from the kernel's random source and only the last two are kept, so a cookie is good for 64-128 s. The ACK is checked only while cookies were sent lately (else the usual reset); a proven client that then finds the queue full makes the oldest half-open connection give way. Lost under a cookie: window scaling (not offered in its SYN-ACK; windows stay under 64 KiB) and the exact MSS (rounded down); there is no SACK or timestamps to lose. Normal SYNs keep every option. `tcp.c` (SYN cookies), `tcp_send_syn_cookie` in `tcp_out.c`; KTESTs `tcp_syn_cookies_when_the_queue_is_full_and_a_real_client_still_connects`, `tcp_half_open_flood_on_one_port_does_not_lock_out_another` (fills all 256 slots, then completes a cookie handshake); the host fuzzer's listener has a backlog of 3 for its 4 peer ports, so cookies are fuzzed | network audit (S6) | done (v0.3) |
| K34 | 802.11 frames with the HT Control field (Order bit) are not parsed: they fail the CCMP check and are dropped. Safe, but a peer that sends them loses traffic | network audit (S6) | when 802.11n/ax data rates are used |
| K35 | ~~A forged handshake message 1 (it has no MIC) replaces the ANonce we remember, so a real repeat of message 3 for the old ANonce is ignored and the handshake times out and starts over~~ **Fixed in v0.2.1:** the station keeps the ANonce, SNonce and keys of the last two messages 1 and accepts a valid message 3 for either (its ANonce must match the key whose MIC checks out); keys are still installed only from a proven message 3 (KTEST `wifi_sim_ap_forged_msg1_mid_handshake_still_connects`) | network audit (S6) | done (v0.2.1) |
| K36 | ~~Not every TCP timer path has a kernel test: giving up orphaned zero-window connections (8 probes, minutes) is covered only by the host fuzzer's clock, not a KTEST~~ **Done (December 2026):** TCP reads time only through `tcp_now()`; a KTEST can freeze it (`tcp_test_clock_start`), move it (`tcp_test_clock_advance` steps to each timer that comes due, in order, so back-offs run as they would) and give the real clock back (`tcp_test_clock_stop`, which moves the timers still set to the same distance from uptime). The host fuzzer fakes `timer_uptime_ms` and reaches the same code. Nothing but tests calls these; the reset rate limit stays on real seconds. KTESTs `tcp_orphan_with_a_shut_window_is_given_up_on_the_test_clock` (8 probes answered with a shut window, then the reset), `tcp_connection_nobody_accepts_is_reset_when_idle`, and the cookie periods in the K33 test | network audit (S6) | done (v0.3) |
| K37 | The host fuzzers keep the stack's state between inputs (as the kernel does); a crash that needs earlier inputs may not replay from its file alone - rerun with the same -seed | network audit (S6) | fork per input when a crash won't replay |
| K38 | The Wi-Fi station's state machine (`src/net/wifi/wifi.c`: association, data frames, replay counters) is tested by the simulated access point (KTEST `wifi_sim_ap_*`) but not host-fuzzed: it needs a fake `wifi_hw`. The key handshake moved to `netk` in v0.3 and is host-fuzzed whole (target `eapol`) | network audit (S6) | v0.3 |
| K40 | Audit (v0.2): handle numbers from system calls were cut to 32 bits, so `0x100000003` named handle 3. **Fixed** in `src/proc` (`handle_from_user`); `src/net/socket.c` (`get_sock`) already refused numbers above `INT32_MAX` before its cast, checked at the v0.2 merge | core audit | done |
| K41 | Audit (v0.2): with threads, `SYS_CHDIR` in one thread could tear the working directory another thread was reading. Fixed: `cwd_lock`, `process_get_cwd`/`process_set_cwd`, tested by threadtest | core audit | done (v0.2) |
| K42 | ~~Futexes are private to a program: the same shared memory in two programs gives two futexes, so no cross-process locks in shared memory~~ **Done in v0.3 Foundation:** a futex in shared memory or a shared file mapping is keyed by (the object, the offset in it), with a reference held while in use; private memory keeps (address space, address). KTEST `a_futex_in_shared_memory_works_between_programs` (wake and timeout between two programs, through a shared file and through shared memory at different addresses) | K1 design | done (v0.3) |
| K43 | ~~`printf` and the console buffer are not locked: lines from several threads of one program can mix~~ **Done in v0.3:** `user/lib/stdio.c` takes a recursive futex lock for each printf, puts and putchar (one atomic instruction when nobody else prints) and another for the keyboard buffer; `stdio_lock`/`stdio_unlock` make one piece of several calls. A signal handler may print without deadlocking (the lock is recursive per thread, its depth counted before it is taken); what is async-signal-safe is listed in `stdio.c` and `kovalen.h`. Checked by `pipetest` (four threads printing into a pipe) | K1 | done (v0.3) |
| K44 | ~~A thread created by `SYS_THREAD` starts with no frame pointer chain, so a crash in it lists only the faulting function, not its callers~~ **Fixed in v0.2.1:** the thread start was already a clean chain end (rbp = 0, zero return address); the gap was GCC leaving the frame out of leaf functions even with `-fno-omit-frame-pointer`, so the leaf's caller was skipped. The crash report now takes the word at rsp as the return address when it follows a call to the crashed function (or an indirect call), and also logs the callers. KTEST `a_crash_in_a_thread_lists_its_callers`: a thread crashing two calls deep lists every caller up to `thread_start` and stops there | K1 | done (v0.2.1) |
| K45 | Suspend stops a program's threads only when they would next run program code: one blocked in a long kernel wait (a disk read) finishes that first | K4 design | acceptable; documented in abi/thread.h |
| K46 | ~~The clock counts timer interrupts, so every lost interrupt is lost time~~ (under emulation with 4 CPUs one run saw the RTC gain 14 s while the clock gained 7.2). **Fixed in v0.2:** uptime, deadlines and the wall clock are read from a counter: the invariant TSC (rate from CPUID 0x15 or the hypervisor, checked against a measurement, or measured against the HPET, PM timer or PIT with bracketed readings and a median; each CPU's TSC compared with the boot CPU's at start-up, a CPU that can't be compared moves the clock to a shared counter), else the HPET, else the PM timer, else counted ticks. The tick only wakes threads (now from every CPU) and ends slices. KTESTs in `drivers/timer_test.c` and `lib/time_test.c`; with interrupts held off on every CPU the clock keeps pace with the RTC (a tick count showed 705 ms of 4000) | core (v0.2 tests) | done (v0.2) |
| K50 | ~~The security store's guard was not called by the VFS~~ - **fixed in v0.2**: `vfs_open` (for writing), every name operation that changes something, and both sides of `vfs_rename` ask `security_store_guard`, root included; KTEST `security_store_guard_keeps_roots_programs_out` checks it through the VFS | S4 | done |
| K51 | ~~Password checks, the waits and `SYS_LOGIN` stay in the kernel~~ **Done (Foundation 2 item 3):** checks, the waits and every account change are `accountk`'s; the kernel asks it and keeps only the directory and credentials. No kernel fallback: without accountk nothing is checked (`-EHOSTDOWN`), except the development build's rescue console | S4 | done |
| K52 | ~~An allowed place is tied to its disk by the disk's NAME (`sata0p1`, `usb0`): another disk with the same name in the same slot counts as the same disk~~ **Done:** a place also keeps the volume's serial number (FAT, exFAT, NTFS boot sector; saved as `usb0@1A2B3C4D`), and another volume in that slot doesn't match. Places saved before keep matching by name until allowed again. A serial can be copied onto a forged stick, so this stops mix-ups, not a determined attacker (that needs S8/S9) | S3 | done |
| K53 | What the guard can't stop: root formatting or re-partitioning the system disk with the disk tools, and anyone with the disk in another computer (needs S8/S9) | S4 | later |
| K54 | ~~`SYS_SCHED` must refuse the protected process~~ - **fixed in v0.2**: changing its priority or suspending it is refused for everyone, root included (KTEST `security_service_is_protected_and_writes_the_store`) | S4 | done |
| K55 | Without a writable FAT32 system disk (the Legion: the NVMe holds Windows) the accounts live in memory, so root's forced password change happens at every boot. Confirmed on the Legion (v0.2 boot: "Homes: no FAT32 disk to keep them on") | S10 | with installation (v0.3) |
| K56 | ~~The waits after wrong passwords are kept in 64 buckets by a hash keyed at boot: two names in one bucket share a wait, and a right password for one clears the other's count~~ **Fixed in v0.2.1:** one entry per name (128, found by a keyed HMAC-SHA-256 digest so a mistyped password is not kept as text). An entry in a running wait or check is never evicted; otherwise one with no failures goes first, then the oldest failure, and its count is folded into the old keyed bucket, from which a new entry starts, so a flood of names can't reset a count. If every entry is waiting, the bucket is used as before (a right password there doesn't clear it). KTESTs `security_names_in_one_old_bucket_keep_separate_waits`, `security_a_flood_of_names_does_not_reset_a_wait` | S10 | done (v0.2.1) |
| K57 | ~~The desktop's lock screen does not show the countdown after wrong passwords~~ **Done in v0.2:** it asks `LOGIN_WAIT` after each wrong password and counts down "Wrong password - try again in 8 s", the arrow greyed and Enter ignored until then (checked live in QEMU) | S10 | done (v0.2) |
| K58 | ~~No automated test of a security service that stops answering~~ **Done in v0.2:** securityk's test modes `--test-stall` and `--test-crash` (only the kernel picks the protected copy's command line); KTEST `security_service_that_hangs_or_crashes_is_replaced_then_given_up` runs the keeper's own loop (`keep`) and checks the 5 s deadline, the stop, the kernel writing in its place, the restarts, giving up after three failures in a minute, then a healthy service again, stopped as at shutdown | S4 | done (v0.2) |
| K59 | A program in an allowed place is checked when it starts: one already running from a place that is disallowed later keeps running, and a file root makes writable for others later is checked only at its next start | S3 | v0.3 |
| K60 | ~~IOMMU interrupt remapping is off: a device could still forge an interrupt message (nothing uses MSI yet, so nothing breaks)~~ **Done in v0.3:** each translating unit gets a 256-entry remapping table (queued invalidation on, IRTA, SIRTP, a global IEC flush), and remapping (IRE) goes on only when the first device that can prove an interrupt sends its test interrupt through it ("trial"); if it does not arrive, remapping goes off for good and that device retries with plain messages. Entries are xAPIC or x2APIC (EIM) format, source-id checked (SVT 01), entry 0 never used; remappable MSI/MSI-X messages for every driver; refused interrupts logged ("IOMMU blocked an interrupt from ... remapping entry N: ..."), never fatal. Old-format interrupts are blocked (CFI 0) when the PIC reaches the boot CPU through LINT0, else let through (K110). Boot option `intremap=off`. KTESTs `iommu_remapping_*` (`iommu_test.c`), the edu device's remapped message, its entry, a refused interrupt and its recovery (`pci_msi_test.c`); `make test-iommu` runs with `intel-iommu,intremap=on` and fails without "Interrupt remapping: on" or with any refused interrupt but the test device's | S5 IOMMU | done (v0.3) |
| K61 | A device address is the physical address (identity mapping of each given buffer): a 32-bit-only device still needs memory below 4 GiB, and the device learns where its buffers are | S5 IOMMU | when a device needs it |
| K62 | IOMMU invalidation is the global kind (whole cache at once, waiting each time), so every map and unmap costs a few microseconds. **Partly v0.3:** a unit that remaps interrupts uses queued invalidation (descriptors and a wait descriptor, with time limits) for everything, as the spec requires; still global, and register-based on units without remapping | S5 IOMMU | if mapping shows up in profiles |
| K63 | An IOMMU unit is left off (devices keep reaching all memory) if it is on a PCI segment other than 0, guards a device behind a conventional PCI bridge, supports no page-table depth that covers all of memory, has neither pass-through nor large pages, or the firmware turned on interrupt remapping | S5 IOMMU | when a machine needs it |
| K64 | The graphics IOMMU unit is never turned on, and display devices (iGPU, NVIDIA GPU) keep reaching all memory: Kovalen has no GPU driver, and the firmware's framebuffer scan-out must not stop. **The GPU driver's order (decided December 2026, as Linux did it):** (1) a read-only probe of the Intel display engine on the Legion (which outputs are lit, the panel's timing, which GPU holds the picture), like `acpi backlight`; (2) modesetting on the Intel iGPU (UHD 630, Intel's public register manuals, Linux's i915 as the reference): take over from the firmware's framebuffer, page flips, vertical blank (K120), resolution and refresh rate; (3) other outputs (HDMI, external monitors); (4) much later, if ever, 3D. The NVIDIA dGPU only for rendering, if ever (its GSP firmware protocol: NVIDIA's open-gpu-kernel-modules). This entry is done with step 2 | S5 IOMMU | with a GPU driver |
| K65 | ~~IOMMU faults are found by a kernel thread polling every 100 ms (the fault interrupt needs MSI), so a fault is reported up to 0.1 s late~~ **Done in v0.3:** each translating unit's fault event registers (FEDATA/FEADDR, plain format: these messages are never remapped) send a vector from the run-time pool; the fault thread sleeps on it and still looks every 1000 ms as a safety net; if that safety look finds faults the interrupt did not announce twice, the interrupt is switched off and the thread polls every 100 ms as before (logged). No interrupt with `msi=off`. KTESTs: the DMA fault the edu device provokes and the refused remapped interrupt both arrive by the fault interrupt (`iommu_test.c`, `pci_msi_test.c`) | S5 IOMMU | done (v0.3) |
| K66 | ~~The NVMe driver polls but `pci_enable` clears INTx-disable~~ Confirmed (the IOMMU test layout logged "IRQ 10 keeps firing ... masked it": the NVMe and the AHCI share it), **fixed in v0.2:** `pci_enable` leaves INTx off for every device; a driver turns it on with `pci_intx()` only after its handler is registered (AHCI, e1000, RTL8168); the NVMe also masks its interrupts in the controller (INTMS). Every `pci_enable` caller checked. KTESTs check that every polled device has INTx off; the test script fails on any "keeps firing" line | S5 IOMMU | done (v0.2) |
| K67 | ~~AHCI's `free_port` frees port memory after "port won't stop"~~ Confirmed, **fixed in v0.2:** releasing a port stops it, then tries a port reset (COMRESET) and stops it again; a port that still won't stop keeps its DMA memory for good (counted, logged). Leaking was chosen over resetting the whole controller: an HBA reset stops every port, the boot disk's among them, to save a few KiB. Also fixed: the interrupt handler walked the port list while a failed port was being freed (now under a lock). A KTEST on fake registers checks both outcomes | S5 IOMMU | done (v0.2) |
| K70 | ~~FAT: a write that runs out of space can leave the first newly allocated cluster recorded only in the in-memory directory entry; if the volume is unmounted before the entry is written again, the cluster is lost~~ **Fixed in v0.2.1:** a failed write gives back the clusters it took but could not fill (`fit_chain`), and if the entry of a file that had no cluster can't be written, its new first cluster is freed too (`finish_write`, used by `fat_write` and `resize`). KTEST `fat_failed_write_leaves_no_cluster_behind` fills a volume, makes writes fail (out of space, and with the device refusing writes) and checks after a remount that free space adds up and `fsck` finds nothing lost | K22 audit | done (v0.2.1) |
| K71 | The kernel shell's line parser (`shell_split`, 25 lines) is reviewed but not fuzzed; the line editor in front of it is. It goes away with K12 (the shell moves to user space) | K22 audit | v0.3 (K12) |
| K80 | ~~CPU time is still counted in tick interrupts (`sched_local_tick`: each thread's `cpu_ticks`, each CPU's `ticks_charged`), so a virtual CPU that loses interrupts under-reports CPU time, and `sched_cpu_snapshot`'s busy % compares clock time with counted ticks~~ **Fixed in v0.3:** each switch charges the `timer_uptime_ns()` delta to the thread leaving and to its CPU's busy or idle time (a per-CPU seqcount lets readers add the running thread's share without a lock). Threads, processes (`process_cpu_time_ns`, ended threads included) and CPUs keep ns; `SYS_CPU_STATS`, `SYS_PROCESS_LIST`, Task Manager and `sched_cpu_snapshot` read them (their "ticks" are now ms of clock time, ABI unchanged). New `SYS_CLOCK` (77) gives the clocks to programs. KTEST `cpu_time_is_measured_with_the_clock` | K46 work | done (v0.3) |
| K81 | With no TSC and no HPET the clock is the ACPI PM timer: read under one lock and slow (about a microsecond, a VM exit under virtualization), and a 24-bit one loses whole 4.7 s laps if every CPU keeps interrupts off that long. (QEMU and KVM don't advertise an invariant TSC, so in virtual machines the clock is the HPET: one MMIO read per reading) | K46 work | acceptable; kvmclock or `+invtsc` would let VMs use the TSC |
| K82 | ~~Not yet checked on the Legion~~ **Checked (v0.2 boot, Legion 5 15IMH6):** the clock is the TSC, 2496.000 MHz from the 24 MHz crystal and CPUID ratio, within 35 ppm of the HPET. The 11 other threads' TSCs are about -4 032 841 600 counts (1.6 s) behind processor 0's, all within about 120 counts of each other: firmware starts them later. Each offset was measured (+/- 32 counts) and corrected in software | K46 work | done (v0.2) |
| K83 | ~~Each CPU's TSC is compared with the boot CPU's once, at start-up: a counter that firmware (SMM) changes later is not noticed. The Legion's 1.6 s offsets (K82) are corrected in software; writing IA32_TSC_ADJUST would make the counters themselves agree~~ **Fixed in v0.2.1:** where CPUID 7.0:EBX bit 1 shows IA32_TSC_ADJUST and there is no hypervisor, each starting CPU adds its measured offset to the register, measures again and keeps a software offset only for what remains (a write with no effect is undone). VMs and CPUs without it keep the software correction. Once a minute each CPU's TSC_ADJUST is compared with the value left there and put back (with a warning) if firmware changed it. KTESTs `tsc_adjust_is_written_only_on_real_hardware_that_has_it`, `tsc_adjust_arithmetic_with_the_legion_offsets`. Legion check pending: expect "Processor N: TSC set equal to processor 0's through TSC_ADJUST" for N = 1..11 | K46 work | done (v0.2.1); Legion confirmation pending |
| K84 | ~~`many_processes_and_threads_give_back_all_kernel_memory` lost heap objects between snapshots~~ - **fixed in v0.2**: the cause was TCP sockets left in TIME_WAIT by earlier tests ending (and freeing memory) in the middle of the measurement. `tcp_end_time_wait_for_tests()` (src/net/tcp.c) ends them before both snapshots, the way tcp_test.c's `abort_leftovers` does; the leak checks also count the heap's large-block register (audit II). Full `make test` passes with the IOMMU run | K46 test runs | done |
| K85 | ~~`ip_reassembly_is_bounded_and_times_out` raced the net thread~~ - **fixed in v0.2**: the test stamps its pieces relative to `timer_uptime_ms()`, so the net thread's `net_tick` no longer sees them as old; `ip_reassembly_expire` also never expires a slot stamped in the future | K46 test runs | done |
| K86 | ~~Wi-Fi (AX201): joining crashed the firmware in LINK_CONFIG; after a firmware error the card stays dead until reboot~~ LINK_CONFIG order fixed in v0.2 (confirmed on the Legion: it connects). **Fixed in v0.2.1:** a firmware error only marks the device; the wifi thread's next poll restarts it (the usual clean stop, contexts forgotten, wake, firmware load, start-up conversation) and the station reconnects; at most 3 restarts in 5 minutes, then off with a clear log line until Wi-Fi is switched off and on (KTESTs `iwl_restart_limit_is_three_in_five_minutes`, `iwl_firmware_restart_stops_cleanly_and_forgets_state`, `wifi_sim_ap_driver_restart_mid_handshake_reconnects`). The restart is not yet seen on the real card | v0.2 Legion boot | done (v0.2.1); confirm on the Legion |
| K90 | ~~Program images are still copied into each program's own pages when it starts (`elf.c` writes every segment): the text of two copies of a program is not shared, and a big program costs its whole size in RAM at once. Map `PT_LOAD` segments from the page cache (read-only text shared, data copy-on-write) where the file's offsets are page-aligned. Found in item 5 (December 2026): the images come through the trusted-place check (`exec_policy_load` reads the checked file into a buffer), so the mapping must keep that check true for the cached pages (a file must not change between the check and the mapping), and the `.bss` tail of a shared last page needs a zeroed private copy; `bench` gives the cost of a start to compare against~~ **Done (December 2026):** `elf_load_file` (`src/proc/elf_file.c`) maps the whole pages of every page-aligned segment from the file's page cache - text and constants are the same frames in every copy of a program (read-only, executable), data is copied on its first write - and gives each segment's last partial page and its `.bss` the program's own zeroed pages, so the file's bytes after a segment never show; anything not aligned is copied as before. The trusted-place check stays true: `exec_policy_open_image` checks the open file, then denies writing it (`vfs_deny_write`, a table by file like the page cache's) until the program's memory is gone - opening a running program's file for writing fails with the new `-ETXTBSY` (root included), and a file open for writing can't be run. KTESTs in `src/proc/image_test.c` | K5 | v0.3 |
| K91 | ~~A file has a page cache only while something maps it (or a read, write or futex is using it at that moment): plain `read`s of an unmapped file go to the file system each time, as before (only the block cache helps). Keep caches of recently read files too, evicted like clean mapped pages~~ **Done (December 2026):** every `read` of a file on a disk goes through its page cache (`src/mm/page_cache.c`), filled 32 pages per file system read; a cache nobody uses any more is kept IDLE (least recently used first, at most 128 files and an eighth of RAM), with its own read-only open checked to be the same file, so a file read again costs no file system read (20 reads of 1 MiB on FAT32: 67 ms before, 7 ms now). Writes and truncates find the cache under the file system's lock, so none misses one made at that moment; deleting or renaming a file drops its idle cache (a busy answer from the driver drops the volume's and tries again), and unmounting - an eject, a USB stick pulled out, the encrypted homes locked - or checking a volume drops all of its, their pages cleared (no plain text left in free memory); a volume that comes back starts empty. When RAM runs short idle pages go first, and the page allocator asks for clean unmapped pages before it says no (`pmm_set_shortage_handler`). Caches are told apart by `vfs_file_identity` (NTFS opens share one now). KTESTs in `src/fs/page_cache_test.c`, `vault_lock_drops_the_volume_page_cache` | K5 | v0.3 |
| K92 | `SYS_MEMORY` refuses `MEMORY_EXEC` (map and protect, -EPERM): an executable file mapping would go round execution control (S3), and anonymous executable memory is what a JIT needs. Allow it for files in allowed places, and anonymous W^X (never writable and executable at once) when the browser's JavaScript engine needs it | K5 | with the browser |
| K93 | ~~Memory made `MEMORY_NONE` keeps its pages mapped for the kernel: a system call given such an address still reads or writes it~~ **Done:** `copy_from_user` / `copy_to_user` refuse a range with a "no access" page (-EFAULT; maptest checks it through a pipe). Left: `copy_from_user_atomic` (the futex word, only compared) and `copy_string_from_user` (paths: a string can end before such a page, so it would need a page-by-page check as it copies) | K5 | mostly done |
| K94 | ~~`SYS_STATS` and the Task Manager don't show promised memory or the page cache~~ **Done:** `memory_stats` gains `promised` and `page_cache` (two of its spare fields); the Task Manager counts mapped files in the cache, shows both, and its "Committed" now includes what is promised. When a first touch finds no RAM, the biggest program (most private pages) the toucher's account could end itself is ended instead - root may end any, the protected security service never - and the touch retries as its RAM comes back; the toucher is ended only if it is the biggest or nothing came back (`process_pick_out_of_memory_victim`, `mm/fault.c`; KTEST `running_out_of_ram_ends_the_biggest_program_instead`) | K5 | done |
| K95 | ~~CPU exceptions (page fault, divide error, invalid opcode) do not become signals~~ **Done:** a fault in program code goes to a handler for SIGSEGV (#PF, #GP, #SS, #NP...), SIGFPE (#DE, #MF, #XM), SIGILL (#UD), SIGTRAP (#BP, #DB) or SIGBUS (#AC) when the thread has one and does not block it (`signal_fault`, proc/signal.c): `signal_info` says `SIGNAL_FROM_FAULT`, the exception number and the address; the context's rip is the faulting instruction. Default, ignored, blocked (a second fault inside the handler) or no room for the frame: the crash report and `EXIT_CRASHED` as before. signaltest checks a NULL read, a divide by zero, ud2, int3, and the two crash cases | K3 | done |
| K96 | ~~No alternate signal stack: a handler runs on the interrupted thread's own stack (about 750 bytes of frame plus the 128-byte red zone), so a stack overflow can't be handled~~ **Done:** `SIGNAL_ALTSTACK` (op 7 of `SYS_SIGNAL`, no new call number): set/read a thread's alternate stack (`struct signal_stack`, Linux's `stack_t` layout; `SIGNAL_STACK_DISABLE`, `SIGNAL_STACK_ONSTACK` when running on it; -ENOMEM below `SIGNAL_STACK_MIN` 2048, -EINVAL other flags or a range outside user space, -EFAULT, -EPERM from a handler running on it); a handler installed with `SIGNAL_ONSTACK` gets its frame at the top of it (`push_frame`, proc/signal.c). A signal arriving while a handler runs there goes further down the same stack (below the frame and red zone), never from its top again; a frame that doesn't fit above its base is "no room" as before; `SIGNAL_RETURN` puts the old rsp back. A new thread has none. signaltest checks the refusals, a nested handler below the running one with its locals intact, and a real stack overflow caught on it (the program continues and exits 0; without one, `EXIT_CRASHED(14)` as before); KTEST `a_handler_on_the_alternate_stack_catches_a_stack_overflow` | K3, K95 | done |
| K97 | The kernel shell has no `a \| b` or `<`/`>` syntax yet (pipes exist: `PIPE_SPAWN`); it comes with the user-space shell (K12). Ending by SIGTERM, SIGINT or SIGHUP still reports as "killed" (`EXIT_KILLED`, for compatibility); only the other signals have `EXIT_SIGNALED(n)` | K2, K3 | v0.3 user-space shell |
| K98 | ~~Signals are not queued: two of the same number before delivery are one (the first sender's info is kept). A futex wait restarted after a handler starts its whole timeout again~~ **Done:** every signal but SIGKILL is queued, as POSIX queues realtime ones: a second, third... delivery waits behind the pending bit with its own `signal_info`, oldest first, for the process or for one thread (proc/signal.c, "queuing"). Bounded: records come from a fixed pool of 512 (no allocation under the signal lock), at most `SIGNAL_QUEUE_PROCESS` (32) per program and `SIGNAL_QUEUE_USER` (128) per user of the receiving programs; when full, the signal merges with the pending one (never lost; the pending one keeps its info). Ignoring a signal throws its queue away; a thread's queued signals go when it ends, a program's when it exits. A restarted futex wait now waits until the deadline of the first call, like a sleep; that also fixed restarting itself - the handler's own first system call used to take the "restart" mark, so a restarted sleep started over too: a restart is now armed by the `SIGNAL_RETURN` back to the very `syscall` instruction and stack. Still: a relative `SYS_CLOCK` sleep restarted by `SIGNAL_RESTART` starts its whole duration again (without a restart it returns -EINTR with the time left in `*remaining`); `SYS_HANDLE_WAIT` and `SIGNAL_SUSPEND` are never restarted; a handler that itself sleeps and is interrupted while an outer restart is pending loses the outer one's deadline. KTESTs `queued_signals_keep_each_senders_info_in_order`, `signal_queues_are_capped_per_program_and_per_user`; signaltest: two SIGCHLDs with their own children, a full queue merging, a restarted 600 ms futex wait ending at about 600 ms | K3 | done |
| K99 | ~~Pipes take their 64 KiB from the kernel heap when made, up to 256 pipes in all (16 MiB): there is no per-user limit, so one user's programs could take every pipe~~ **Done:** an account may have at most 64 open pipes (`PIPE_MAX_PER_USER`; root only the total), KTEST `one_account_cannot_take_every_pipe`. Still: the 64 KiB is taken when the pipe is made, not as it fills | K2 | done |
| K100 | Waiting and waking still share one global lock, `wait_lock` (wait queues, blocked threads, sleep lists); only running and ready threads are per CPU. Fine for 12 threads; with many CPUs waking at once it would be the next contention point | K4 (v0.3) | when measurements show it |
| K101 | The stride shares 1:4:16:32 are exact among threads on one CPU; across CPUs the balancer evens weighted load, so shares are approximate (KTEST tolerance: high/normal 1.4-2.8, normal/low 2.5-6.5, low/idle 2-8). No CPU affinity yet | K4 (v0.3) | acceptable |
| K102 | Precise wake-ups use the local APIC timer in TSC-deadline mode where CPUID shows it (invariant TSC or a hypervisor), else one-shot; each mode is tested at start (it must fire within 50 ms) and a mode that loses events falls back to one-shot, then to the 1 ms tick (boot options `timer=nodeadline`, `timer=periodic`). QEMU (TCG) shows one-shot only. Legion check pending: expect "Wake-ups at their deadline on processor N (TSC deadline events)" for N = 0..11 and no "did not fire" warning | K80 work | Legion confirmation pending |
| K103 | ~~Every CPU keeps its 1 ms tick, idle ones too (preemption, CPU time sums, balancing and a safety net for lost events): no tickless idle, so an idle laptop wakes 12 000 times a second~~ **Done in QEMU (December 2026, with K203):** tickless idle; a busy CPU keeps its tick (K210) | K80 work | done (the Legion: K213) |
| K104 | ~~The wall clock could step forward by up to almost a second whenever the RTC was re-read (every 10 s), because our second boundaries followed the moment of reading~~ **Done:** an "rtc-align" thread finds the chip's second boundary (1 ms polling) soon after boot and again every minute; re-reads then fix only whole lost seconds and keep the anchor (KTEST `the_clock_lines_up_with_the_real_time_clock`). Left: one forward step of under a second at the first alignment, about a second into boot; millisecond accuracy beyond the timer's needs a time service (NTP) | K80 (SYS_CLOCK) | done |
| K105 | ~~Fans~~ (decided, December 2026: the fans are not read and never driven), the battery (charge, wear, rate) and the AC adapter are read through ACPI methods (`_BST`, `_BIF`/`_BIX`, `_PSR`, the EC's fan fields). **Step A done (December 2026): the AML interpreter runs** (ACPICA, see K177-K183), so `acpi eval` reads `_BST`/`_BIX`/`_PSR`/`_LID` and their Notify reaches the kernel. **Step B done for the battery and the AC adapter (December 2026, QEMU; the Legion K184):** the kernel's power service reads them (HWINFO_POWER) and the System Monitor shows charge, rate, time left, wear and cycles, Devices rows for the batteries, the charger and the lid, and a Diagnostics row (Attention when worn over 40 % or critical). **The fans: why not.** On the Legion 5 15IMH6 (BIOS G8CN17WW) the embedded controller runs them by itself: its ACPI has no PNP0C0B fan device and no `_FST`, so there is no speed for a read-only method to give; the speed sits only in EC registers whose layout is Lenovo's and undocumented, and the kernel never reads EC offsets itself (only the firmware's AML does). The System Monitor, `sensors` and the report say "controlled by the firmware" (and name a PNP0C0B device if a machine has one); a firmware that has one would be read through `_FST` then. Never written | System Monitor | done (not read) |
| K106 | The chipset (PCH) temperature is not read: on Comet Lake-H its thermal sensor sits behind a PCI function / MMIO BAR whose layout is chipset-specific and normally reached through ACPI; nothing is guessed | System Monitor | with K105 |
| K107 | AMD processors get no sensors yet (SMN/`Tctl` through the data fabric, AMD RAPL MSRs `0xC001029x`): SYS_HWINFO's plan reads Intel registers only and says "not supported on this processor yet (Intel only)" | System Monitor | when an AMD machine is tested |
| K108 | ~~Per-core rows are per logical processor: the two hyper-threads of a core repeat the same core temperature and C-state counters, and hybrid (P/E core) parts are not told apart~~ **Done (December 2026):** every processor finds its place with CPUID 0x1F, then 0x0B, then the legacy leaves 1 and 4 (`arch/x86_64/topology.c`), and its core type on hybrid parts (leaf 0x1A); the kernel logs "Processor layout: 4 cores in 1 package, 8 threads (CPUID leaf 0x0B)"; `HWINFO_CPU` gives each processor's package/core/thread and the counts of cores, packages and P-/E-cores (in reserved space: the size is the same); the System Monitor shows a Cores row and one temperature per physical core ("Core 2 temperature", P-/E-core); KTESTs in `topology_test.c` | System Monitor | v0.3 |
| K109 | ~~`SYS_NET` (net info) gives MAC addresses to every user~~ **Done:** the kernel blanks them for anyone but root (`NET_ADAPTER_MAC_HIDDEN`), as SYS_HWINFO does for serials; the Wi-Fi access point's BSSID is still shown to all (it names the network, not this machine). Still open: there is no light theme in the look library, so the System Monitor is dark only | System Monitor | v0.3 |
| K110 | Old-format ("compatibility") interrupts pass the IOMMU unchecked (CFI 1) on a machine whose 8259 PIC does not come in through the boot CPU's LINT0 (it would then come through the I/O APIC, whose messages pass the IOMMU and would be refused): there a device could still forge an old-format MSI. Logged at boot ("old-format interrupts passed"). Kovalen has no I/O APIC driver; with one, its entries would be remapped too and CFI could always be 0 | K60 (v0.3) | with an I/O APIC driver |
| K111 | The Intel Wi-Fi driver (iwl) still polls: its interrupt needs the card's interrupt cause table (ICT) or MSI-X causes (IVAR), a self-test the card can trigger, and a wake hook in wifi.c; `pci_msi_enable` already returns -EAGAIN for a device that can't prove an interrupt while remapping is undecided | v0.3 MSI work | **Done in code (G6):** MSI with the firmware's ALIVE as proof, polled otherwise; the safety poll 20/100 ms. The Legion check (`wifi log`: "iwl: interrupts by MSI") is open |
| K112 | Message interrupts use one vector per queue at most (NVMe: admin + one I/O queue; xHCI: interrupter 0; HDA, e1000e, RTL8168: one MSI) and MSI with several vectors is never used (it needs an aligned block). All vectors land on the least-loaded online CPU when allocated; no rebalancing, no affinity, and a vector stays on its CPU if that CPU is ever taken offline (Kovalen never does) | v0.3 MSI work | with multi-queue drivers |
| K113 | The audio layer still polls the stream position (LPIB) every few ms; only the HD Audio controller's command answers come by MSI. A buffer-completion interrupt (BDL IOC) belongs to audio.c's mixer (the same work as K118) | v0.3 MSI work | with the mixer (K8) |
| K114 | e1000e uses MSI, not MSI-X (82574 IVAR not programmed); the RTL8168's MSI is tested only by its own software interrupt (QEMU has no RTL8168): Legion confirmation pending ("Interrupts by MSI" under the Realtek line) | v0.3 MSI work | **Legion, 15 December 2026 (the G6 diagnostics):** neither the RTL8168H nor the AX201 sends its MSI. Both capabilities read back right (enabled, bus master on, remappable address, INTx quiet) and the IOMMU records no blocked interrupt, so the devices never send the message; on the RTL8168H even the status bit of its software interrupt is not set (the proof itself may not work on that chip). The devices that work use MSI-X (NVMe) or MSI (xHCI, HDA); Linux prefers MSI-X for both cards. Next: MSI-X for both (the AX201's cause-to-vector tables, as Linux's iwl_pcie_conf_msix_hw; the RTL8168H's table in its BAR) and a proof for the RTL8168H from a documented event, each tried on the Legion. Meanwhile both are polled; without a cable the RTL8168 only once a second (NETDEV_POLL_NO_IRQ_IDLE_MS) | open (Legion) |
| K115 | The mixer resamples by linear interpolation: exact in time (no drift) but with some aliasing and treble loss for 8-22 kHz sources; a short polyphase filter would sound cleaner | K8 work | acceptable; with a better resampler |
| K116 | ~~Per-program volume is in the desktop's sound popup only, and a program's volume is forgotten when it ends~~ **Done:** the Settings Sound page has a "Programs" card (a slider and a mute switch per program making sound); the kernel remembers a volume set for a program by its name and account (up to 32, the least recently set goes first; setting 100 and not muted forgets it) and gives it to the next program of that name. Until restart: kept in kernel memory, not on disk (KTEST `audio_remembers_a_program_volume_by_name_and_account`) | K8 work | done |
| K117 | The stream clock reads the HD Audio position register (LPIB), which some controllers update in FIFO-sized steps; the DMA position buffer would be finer. Legion check pending: Music's time display and `audiotest` clock checks on the real codec | K8 work | Legion confirmation pending |
| K118 | The mixer wakes on a 5 ms precise timer; the controller's buffer-complete interrupt (by MSI) is not wired to `audio_refill_now()` yet, so a heavily loaded system relies on the 15-60 ms lead | K8 work | with the MSI work (K60) |
| K119 | At most 32 programs with sound and 32 streams at once (8 per program); all mixing is in the kernel at 48 kHz stereo 16-bit (no 24-bit output, no surround) | K8 work | acceptable |
| K120 | No vertical-blank signal with a firmware framebuffer: frames are paced at the refresh rate but not synchronised to it, so a copy that meets the screen's read-out can still tear (once per frame at most, thanks to the downward sweep; rare for small changes, possible when a maximized window is dragged). The rate is the monitor's preferred EDID timing for the mode's size, trusting that the firmware set that timing; EDID extension blocks (DisplayID, where high-refresh panels put their fast modes) are not read. No page flipping either: the CPU copies each frame into the framebuffer in the present call | K9 | with a GPU driver (K64) |
| K121 | ~~The Task Manager doesn't use the window list yet~~ **Done:** its process menu has "Switch to" and "Close window" (the polite close, as the window's X) through `wm_list_windows` / `wm_window_control`, greyed out with "It has no window" for programs without one | K9 | done |
| K122 | The window list has no workspaces (`workspace` is always 0: Kovalen has one) and no icon pixels - only the icon's name in `/res` | K9 | with workspaces / app packages |
| K123 | ~~Window-list change events wait in the desktop's per-program backlog like every message; a watcher that reads nothing for long enough to fill it loses some, with no "you missed events" marker~~ **Done (December 2026):** when the desktop drops a `WM_EV_WINDOW_CHANGED` for a watcher whose backlog is full, it counts it, and as soon as the backlog has room queues ONE new `WM_EV_WINDOW_LIST_OVERFLOW` (125, with `lost`; an addition to protocol v1, which older programs ignore as any unknown event) - after what was waiting, before anything newer. The wm library turns it (and an overflow of its own event queue that drops a window-list event) into one `WM_EVENT_WINDOW_LIST` with `WM_CHANGE_LIST_AGAIN`, dropping the change events still queued, and the program calls `wm_list_windows` there. No program in the tree watches yet (the Task Manager lists every 500 ms; the panel, taskbar and Alt+Tab read the desktop's own stack), so only wmtest reacts. KTEST `desktop_tells_a_busy_watcher_to_list_again` (wmtest `list-flood`: through the library; `list-flood-raw`: by hand, exactly one marker, seen + lost covers every change, a list made then is right) | K9 | done |
| K125 | The watchdog polls once a second: a throttle shorter than that is seen only through its sticky log bit, and only the first time (the bit is never cleared - that would be an MSR write); machine-check banks are polled without CMCI, so two corrected errors in one bank within a second are one report (with OVER set), and a bank's last 4 reported STATUS values are remembered to report each once (a package bank read by every CPU is reported by the first). Thermal registers are Intel only (K107) | Watchdog | with MSR writes allowed (v0.4) |
| K126 | ~~Hung threads were left out of the watchdog by their wait queue's NAME (`idle_waits` in watchdog.c)~~ **Done (December 2026):** a wait says itself that it is idle - `wait_queue_wait_idle`, `semaphore_down_idle`, `WAIT_IDLE` (like Linux's TASK_IDLE): thread_join, the end of a process, the console and terminal reads, the disk and session workers, the display's revoke; the name list is gone, and the watchdog's test checks that an idle wait is never reported. (Still: a hang in a loop of timed waits is never seen) | Watchdog | with the next wait-queue change |
| K127 | ~~No hard-lockup detection~~ **Done:** a buddy check, as Linux's hardlockup buddy detector: each CPU, in its once-a-second watchdog sample, looks at the next ticking CPU's tick count; one that hasn't moved for `hard_s` (10 s, counted in the watcher's samples) has interrupts off, and is sent an NMI through the local APIC (the same IPI a panic uses - no performance counter or HPET programmed). The NMI only notes where it landed (`watchdog_nmi`: lock-free, the CPU found by its APIC ID, not GS) and returns - the paranoid NMI entry can return now, restoring GS only if it swapped it - and the watcher records "hard lockup: cpuN has not ticked for Ns (interrupts off), at function+offset". A report, not a panic: a false alarm costs a log line. Needs two CPUs (the Legion has 12 threads). `watchdog_notices_a_hard_lockup_and_finds_where` (runs with `TEST_SMP=4`; skipped on one CPU) | Watchdog | done |
| K128 | The watchdog only tells: no panic on a lockup (not until the detectors have earned trust), thresholds fixed in one table at build time (no boot option or setting), a ring of the last 64 events, at most 10 logged per kind and minute (the rest counted, with one "not logged" event); a storm is reported, the source never masked | Watchdog | when the Legion's logs show the thresholds are right |
| K129 | NVMe critical warnings are polled every 60 s through the health read (`nvme_describe`), whose admin command, if it ever times out, retires the disk (nvme.c); no Asynchronous Event Request for SMART changes. HWINFO_INTERRUPTS lists at most 64 sources, and the System Monitor's own storm check uses the watchdog's threshold for message vectors but its older 10,000/s for legacy lines | Watchdog | with NVMe AER / when a machine has more sources |
| K130 | Revocation and updates of the boot chain: shim, MokManager and their SBAT generation are pinned to Debian's shim 16.1 packages by hash (`tools/fetch_shim.sh`) and only change when someone updates the pins. When Microsoft or a Linux update revokes this shim (raising the firmware's `SbatLevel`, or a dbx update), the stick stops booting with Secure Boot on until a build with a newer shim. Limine's own SBAT generation is written by `pack_iso.sh` as 1 and never raised. Nothing tells the owner a newer shim exists. A leaked owner key can only be revoked by deleting it from MokList (mokutil from Linux), and old signed sticks stay bootable until then | S9 | when shim or Limine has a security fix |
| K131 | What Secure Boot doesn't stop at the keyboard. **Eased (December 2026):** (1) a release stick's menu has no editor - the build writes `editor_enabled: no` into its copy of `limine.conf`, so `e` (edit an entry, e.g. delete a `#hash`) and `b` (a blank entry) do nothing; (2) only release sticks are signed with the owner's key (GNUmakefile `signs_iso`; `SIGN_DEVELOPMENT=1` overrides): with Secure Boot on, shim refuses every development stick, whose editor and recovery options would weaken the boot; (3) a release kernel that started without a confirmed signature check (Secure Boot off, a BIOS, shim's checks not confirmed) logs a warning and the desktop shows it as a notification after login (`desktop/bootwarn.c`), so Secure Boot switched off in F2 doesn't go unnoticed; (4) docs/SECURE_BOOT.md has the owner set a firmware administrator password, so F2 itself is locked. `tests/boot-menu-test.sh` (`make test-boot-menu`) checks (1) and (3) by BIOS and UEFI. Still open: Limine 9 checks hashes only when present (Limine 12 makes them mandatory under Secure Boot); the warning comes from the kernel it warns about, so a changed kernel would stay quiet - only tamper evidence against Secure Boot switched off, not against a changed chain; the firmware password stops F2, not someone who opens the laptop (CMOS/flash) | S9 | with the move to Limine 12 |
| K132 | Limine's editor can't open any Kovalen entry: it stops with "Entry is too big to be edited" (4096-byte limit; the entries were 4.3-4.7 KB before S9 and about 17 KB with hashes), so README's recovery options (`reset-root-password`, `execpolicy=off`, `securityk=off`) and the gates can't be typed at the menu. Fix: fewer modules per entry (one archive of the programs, checked by its hash), or fixed menu entries for the recovery options - the second is a choice for the owner. Eased: the menu has a fixed rescue console entry (Boot hardening item 8); the weakening options stay out by the owner's decision | S9 (found by its tests) | with the move to Limine 12 or S8 |
| K133 | No measured boot: nothing is recorded in the TPM (no PCR extends by Limine or the kernel, no event log read), so neither the owner nor a future disk encryption (S8) can tie a key to "this exact boot chain ran". S8 is done without it: the volume key is wrapped by passwords only, not sealed to the TPM, so a changed boot chain (with Secure Boot off) can still ask for a password and keep it | S9 | later (TPM sealing as an extra slot kind) |
| K134 | The kernel trusts what Limine handed it: it re-checks every file against `hashes.b2`, but that list is only as trustworthy as Limine's check of it (the kernel can't verify the config or the list itself). Programs installed later onto the stick (outside the boot image) are not signed or checked - only S3's trusted places guard them. Secure Boot state is read through the firmware's runtime services: if they fault, the kernel says "unknown" (boot option `efivars=off` and a menu entry skip the call); a lying firmware is not detected | S9 | with app packages / S7 |
| K139 | ~~Early-boot faults are invisible~~ **Done:** on the Legion, reading the UEFI memory map faulted before the IDT existed (a black screen right after Limine). The map is now read after `vmm_init`, through fault-safe probes and, when the direct map leaves it out (the Legion), a mapping of its own. And kmain's first act is an early interrupt table (`idt_init_early`): a fault before `idt_init` prints its name, rip, error code, faulting address and registers on the serial port and on the screen (set up straight from Limine's answer if the kernel hadn't yet), then stops. `make test-early-fault` faults on purpose at the Legion's spot (boot option `selftest early_fault_test`) under BIOS and UEFI and checks the report | Legion black screen | done |
| K140 | ~~Shutdown is abrupt~~ **Done:** power-off and restart now go: the desktop fades the screen to black with "Shutting down..." (about 0.3 s), and the kernel keeps the same picture up (`draw_power_screen`, then `screen_set_quiet`: later messages go to the serial log only; a panic speaks again); every program gets SIGTERM at once and they share one 5 s grace before the stubborn are killed (`jobs_stop_all`; Music saves its place and fades its sound on it); the sound is faded and muted; the volumes are written and unmounted; each disk is told the power is going through the new `block_ops.shutdown` (`block_shutdown_all`): NVMe gets CC.SHN normal and waits for CSTS.SHST complete, USB disks get SYNCHRONIZE CACHE and START STOP UNIT (stop) - controller/SCSI commands, never media writes, so the `nvme=rw`/`usbdisk=rw` gates are untouched; Wi-Fi sends a deauthentication (up to 0.5 s). Checked in QEMU with its NVMe and SCSI traces. Left for later: apps with unsaved documents asking to save (needs a reply protocol, with the session) | Owner's report, December 2026 | done |
| K141 | Every service runs as root (`user = "root"` in `res/services/*.conf`): there are no service accounts - accounts are people's. It matters most for `netk`, which reads what strangers send: the kernel trusts netk no more than any program (only its `NET_SVC_*` channel, every request checked; review of Foundation 2 item 2), but code run through a bug in netk's DHCP or EAPOL parsing would still have root's files and processes. netk needs nothing of root's: its channel comes from the spawn flag, plus `SOCKET_RANDOM` and its standard output. Fix: service accounts (no password, no login, no home) and netk moved to one. **Done for netk (Foundation 2 item 3):** `accountk` publishes service account `netk` (uid 100) and netk runs as it. Then `accountk` (101) and `securityk` (102) with K142. Still root: `sessionk` (it starts each person's programs as them, which needs root's say-so over credentials) | review of Foundation 2 item 2 | netk, accountk, securityk done; sessionk open |
| K142 | ~~`accountk` and `securityk` run as root; a restarted accountk forgets the waits after wrong passwords~~ **Done (December 2026):** the service accounts are fixed in `abi/accountservice.h` (`netk` 100, `accountk` 101, `securityk` 102), in the kernel's directory from the first moment of the boot, and `PUBLISH` must carry exactly them. `accountk` runs as 101 (initk, and the kernel's own start for the rescue console and the tests); `securityk` as 102, and `Kovalen/System` on the system disk is its account's, 0700 (fat.c; the store guard takes a marked folder owned by root or securityk). The waits go to the kernel after every change (`ACCOUNT_SVC_KEEP`, about 10 KB, held unread) and back at the next accountk's start (`ACCOUNT_SVC_RECALL`). With it, the owner's security decisions: the rescue console never opens without a password, in any build (it stays locked when accountk can't run); a release kernel ignores `reset-root-password`, `test-keep-default-password` and `execpolicy=off` (`boot_weakening_option`). Still true: a takeover of accountk or securityk is a way to root (they decide passwords and write the accounts) - but only through the channels the kernel checks and logs. Tests: KTESTs `accounts_the_service_accounts_are_fixed`, accountk's and the store's owners, the FAT store owner; `accountk --selftest` (a restart keeps the waits; a foreign copy is refused); `servicetest` (KEEP/RECALL -EPERM); `recovery-test.sh` (`dev-no-accountk` stays locked; `release-rescue` changes the built-in password) | Foundation 2 item 3 | done |
| K143 | ~~Reading a big folder on a RAM volume (`/`, `/tmp`) is O(n^2): `ramfs_readdir` walks the folder's list from the start for every entry (the cookie is an index), and a name lookup walks it too. Files measured it (`files --selftest`, 5000 entries, QEMU without KVM): reading takes 400-510 ms, where sorting the same entries takes 17-20 ms and filtering them 1 ms~~ **Done (December 2026):** each name in a folder has a PLACE that only grows along its list, and the cookie is the place after the last entry read (not an index), so a removal never shifts the others: nothing is skipped or read twice, a name added (or renamed) while someone reads comes once, at the end. The folder remembers the entry read last (its cursor; when that entry goes, the one before it - no pointer is ever left dangling, so no generation count is needed) and the next read starts there: O(n) for the whole folder. Names are found by a hash table (FNV-1a) once a folder has 16 of them; it doubles with the folder, halves when three quarters empty and goes below 8, so the small folders of `/` and `/tmp` keep none. KTESTs `ramfs_readdir_reads_5000_names_once_in_linear_steps` (each name once, at most 2 steps per entry and ~5.4 per lookup, counted by `ramfs_steps`), `ramfs_readdir_while_names_come_and_go`, `ramfs_readdir_two_readers_take_turns`, `ramfs_lookup_after_rename_and_remove`; `files --selftest` reads its 2000 entries in 30 ms | Files review, December 2026 | done |
| K144 | ~~User programs can't write to the kernel log: `INIT_LOG` is process 1's, and a graphical program's console output goes to a screen nobody sees~~ **Done (December 2026):** `SYS_LOG` (87, `abi/log.h`, `proc/program_log.c`): `LOG_WRITE(level, text, length)` for every program, at `LOG_INFO`, `LOG_WARNING` or `LOG_PROBLEM` ([ INFO ], [ WARN ], [FAILED]: the last two are in `log problems` and the System Monitor's counts). The kernel writes the tag, `name[pid] uid N: `, from the process, never from the caller; the text is cut at 200 bytes, a `\0` ends it, and control characters, DEL, the C1 controls, the line separators, the bidirectional marks and overrides and malformed UTF-8 become `?`, so a line can't start another one or forge a tag. A token bucket per process: 20 lines at once, then one per 250 ms; a line over it is dropped (-EAGAIN) and counted, and "N lines dropped (more than 20 at once)" is said once, before the next line that gets through or at the program's end. `LOG_READ` (root) gives the last 64 lines with pid, group and uid (initk's per-service lines, K148). In the user library: `program_log(level, format, ...)` (one system call, safe in a signal handler). Files logs every problem there as a warning and its crash as a problem, and keeps its own file log (`/config/files.log`) for whoever isn't root. Tests: KTESTs `a_program_log_line_is_one_safe_line`, `the_program_log_bucket_gives_a_burst_then_a_steady_rate`, `a_program_logs_tagged_capped_and_rate_limited_lines` (`syscalltest log`: tag, cut, control characters, -EFAULT/-EINVAL, the dropped counts, [FAILED] counted), `a_program_log_line_carries_the_account_that_wrote_it`; `syscalltest`'s bad arguments. Left: the limit is per process, so a program that starts many copies of itself gets a bucket each (the kernel log's own ring still keeps the boot's lines); Files' copy thread and change notifications are K164 | Files review, December 2026 | done |
| K145 | ~~The Task Manager shows the kernel's threads as one line ("Kernel" at the top of Kovalen's group: CPU = busy minus the programs' share, threads = all minus the programs', memory = kernel heap + page tables), not one row each: kernel threads are not processes and `SYS_PROCESS_LIST` has no entry for them~~ **Done (December 2026):** `SYS_STATS` `STATS_THREADS` (`abi/stats.h`, `kernel_threads()` in the user library): one `kernel_thread_entry` per kernel thread - id, name, state (ready, running, waiting; `KERNEL_THREAD_IDLE_WAIT` for one waiting for work), the CPU it is on and its CPU time - taken under the scheduler's lock (`thread_kernel_snapshot`); not the processors' idle threads, not programs' threads. Anyone may list them (names and states are no secret); an account other than root gets CPU time rounded down to 100 ms (`KERNEL_THREAD_COARSE`), so it can't time the kernel's work finely. The Task Manager shows one row per thread under the "Kernel" line (name, CPU %, state, user "root"; the keyboard skips them), and the Kernel line's thread count is now exactly those rows (it used to count the idle threads); `taskmgr --kernel-threads` prints them. Tests: KTEST `kernel_threads_are_listed_one_row_each_with_names` (a named busy thread with its time, exact for root and coarse for a person, no idle thread, gone once joined, the CLI as both); `syscalltest`'s `STATS_THREADS` checks (-EFAULT, -EINVAL); the taskmgr selftest (the rows, their CPU % and state, the Kernel line) | Task Manager services/startup work, December 2026 | done; seen on the Legion (Helium-441) |
| K146 | ~~Startup apps have no "startup impact" (Windows' Low/Medium/High): the desktop records only when each started, its pid and the result (`last_start`, `last_result` in `startup.conf`)~~ **Done (December 2026):** the desktop measures each startup app over its first 10 s after the login, on a thread of its own: CPU time from the process list and bytes read from files from `SYS_PROCESS_DETAILS`, the latest reading inside the window (an app that ends early keeps what it used). `impact_cpu_ms`, `impact_read_bytes` and `impact` go into `startup.conf`. The thresholds are in `user/include/startup.h` and nowhere else (`startup_impact_rate`, Windows' figures): High above 1 s of CPU or 3 MB read, Medium from 300 ms or 300 KB, else Low; "Not measured" until a login measured it. The rating is worked out again from the numbers when the list is read; an enabled app that did not start loses its old reading, a disabled one keeps it. The Startup apps page has a "Startup impact" column and `startup` shows it; `desktop --run-startup --measure MS` measures plainly. Tests: taskmgr selftest (each boundary on made-up readings, the list read back, a non-number ignored); KTEST `startup_apps_get_an_impact_rating_from_their_first_seconds` (a busy `spin` is High, a sleeping one Low). Left: one login's reading, so it varies; work an app hands to a service (the window manager's drawing) is not counted | Task Manager services/startup work, December 2026 | done; seen on the Legion (Helium-441) |
| K147 | Startup apps are started from the person's desktop (`LOGIN_READY_FIRST`), so a login at the console (no desktop) starts none, and a person whose desktop never says ready gets none. Moving the list to `sessionk` would need it to start programs as the person outside the desktop - more of root's say-so in a service that is still root (K141). Also open: a system-wide list for every person (there is no `/res/defaults/startup.conf`, on purpose: a default list would run something in every session; it would need its own review) | Task Manager services/startup work, December 2026 | open |
| K148 | ~~The Task Manager's Services page has no "enable/disable at boot" (the services' `.conf` files are on the read-only `/res`; `INIT_MSG_START`/`STOP` change only this boot).~~ **Done (December 2026):** root's list `/home/root/Settings/services.conf` (`[boot]`, `NAME = false`; root's private home, like `disks.conf`), read by initk before it works out the boot: a service turned off there is left out like a boot option's (stopped, not failed, with whatever needs it). What the system needs can never be turned off: a critical or protected service, the account and session services, and everything those need, over and over (`find_required`); such a line is a warning and the service starts, so the rescue console and logging in always work. Every bad line (not a setting, above `[boot]`, another section, no such service, not true/false) is a warning with its line number and is skipped; a file that isn't text is ignored; a missing one is no problem: the list never stops a boot. `INIT_MSG_ENABLE`/`DISABLE` (root only; DISABLE refused for a required service) write the list with the settings library (atomic, merged), from the next boot on; `LIST`/`STATUS` carry `boot` (enabled, disabled, required). `service enable|disable NAME` and an "At boot" column; the Services page has an "At boot" column, an "Enable/Disable at boot" button and a row menu; `taskmgr --service enable|disable NAME`. Tests: `initk --selftest` (the required set, refusals, a broken list line by line, a binary one, the last line wins); taskmgr selftest; KTEST `initk_leaves_out_services_root_turned_off_at_boot_and_never_core_ones` (initk run three times: root disables, a person and a critical service are refused; the next start leaves it out with broken lines around it, each logged; enable again; a binary list ignored); `the_service_cli_*`. Where the list is decides when it counts (it lives where root's home does; `Kovalen/System`, the security store, is inside the encrypted homes too, so it would be no earlier): on a FAT32 system disk from the start of the boot; with encrypted homes **"disabled at boot" takes effect at the first login, not before** - initk looks once a second whether root's list came into reach (the volume of root's home changed, or the file appeared), reads it again and stops what it turns off and whatever needs that (`initk: NAME: stopped: disabled at boot in services.conf`), never a service the system needs or one it needs; with homes in memory a change lasts this boot only. STATUS's `boot_list` (`INIT_BOOT_LIST_*`) tells which, and `service enable|disable`, `service status` and the Task Manager say plainly when a change won't last past this boot or counts only once the encrypted homes open. initk waits at most 0.2 s for another program's lock on the list (`settings_set_lock_wait`), then answers `-EBUSY`. KTEST `initk_reads_roots_list_again_when_it_comes_into_reach` (the list appears while initk runs: the service and its dependant stop, a critical one and what it needs stay, no restart; a held lock is `-EBUSY` well within 2 s). Left: an unencrypted list readable before the first login was decided against (anyone with the stick could edit it). ~~No service log view (initk's lines are in the kernel log, mixed with everything else)~~ **The log part is done (December 2026):** `INIT_MSG_LOG NAME` (root only, `abi/init.h`): initk keeps each service's last 16 lines - its own about the service (state changes, signals, the service's output) and the lines the service's processes wrote with `SYS_LOG` (K144), told apart by their process group (`LOG_READ`, read on every pass of the loop and when asked) - numbered, one per answer, so lines that come meanwhile are neither skipped nor doubled. `service log NAME` prints them; the Task Manager's Services page shows the selected service's last 4 under its details (root, when the window is tall enough). Tests: KTEST `initk_keeps_each_services_last_lines_for_root` (initk's lines, the output, SYS_LOG lines of the first process and of a child, nothing of another service's, -ENOENT, an ordinary account refused); `the_service_cli_*`. Still open: lines a service writes while initk sleeps can leave the kernel's 64-line ring before initk reads them, when other programs log a lot in between | Task Manager services/startup work, December 2026 | done |
| K149 | No fixed (static) IP address: every adapter takes its address from DHCP. netk runs as `netk` (uid 100) and can't read a person's `/config`, and there is no request to hand it an address, mask, gateway and DNS from Settings. Fix: a root-only `NET_*` request (or a system-wide `/res`-like config netk reads) that netk applies instead of DHCP, with a Settings card. Settings > Network says "a fixed address can't be set by hand yet" | Settings growth, December 2026 | with system-wide settings |
| K150 | Custom DNS servers are per person, not per system: Settings > Network writes `[dns] mode = custom` / `servers` in the person's `network` settings domain and the resolver in each program (`dns_client.c`) asks them before DHCP's. Root's and other accounts' programs still use DHCP's servers; nothing checks that a custom server answers | Settings growth, December 2026 | with K149 (system-wide settings) |
| K151 | ~~The Wi-Fi radio switch (Settings, the flyout, `wifi off`) is not remembered: every boot starts with the radio on and joins saved networks~~ **Done (December 2026), the radio switch:** it is a system-wide setting kept in the root-only saved-networks file (`/home/root/Settings/wifi-networks`, a `radio off` line; older kernels skip it). `NET_WIFI_ENABLE` writes it, under the same `may_change_wifi` check as before (root or the person logged in), and the kernel's Wi-Fi station (`src/net/wifi/wifi.c`, which owns the radio) applies it as soon as it reads the file, before any saved network is joined, and to a card that arrives later; a switch made before the file is read wins over the file. Tested by KTEST `wifi_sim_ap_radio_off_is_kept_across_a_restart` (off, card detached and the station's memory dropped, file read again: back off, no authentication or association, scan refused; on again: the line goes and the saved network is joined). **Still open:** no airplane mode beyond it (no Bluetooth to switch off); saved networks have auto-join and a priority (`NET_WIFI_KNOWN_SET`) but no "only on this adapter" or metered flag | Settings growth, December 2026 | radio switch done; the rest with system-wide settings |
| K152 | Settings has no power page (screen-off and sleep timers: no display power management or suspend yet), no accent colour or theme (the desktop draws one palette), and no choice of sound output device (the one HDA codec output is used) | Settings growth, December 2026 | with ACPI sleep / a theme engine / a second sound device |
| K153 | ~~Limits per account that the second audit found missing (December 2026): shared memory objects have only the system-wide cap, not one per uid; the 16 terminals have no per-account share (one program can take them all); audio streams have no per-uid cap either. One account on this machine is the owner, so it is denial of service against yourself for now - it matters once programs from elsewhere run (app packages)~~ **Done (December 2026):** every account but root gets a share of each cap, the numbers in one place (`proc/account_limits.h`): shared memory a quarter of RAM (all of it together half, as before), terminals 8 of the 16 - and all accounts but root together 15, so root can always open one -, audio streams 16 of the 32 (AUDIO_PLAY's stream counts too; still 8 per program). Counted against the uid that made the thing and given back when it is freed (shm_destroy, terminal_destroy, the stream's free), so a closed handle, an exit, a crash all return it; the error is the system-wide cap's (-ENOMEM, -EAGAIN, -ENFILE). Root counts only in the system-wide caps, as for pipes (K99). A table of 32 accounts holding something at once. KTESTs `account_limits_count_each_account_and_never_root`, `shared_memory_one_account_takes_only_its_share`, `shared_memory_count_returns_when_a_program_ends`, `terminals_one_account_takes_only_its_share_and_root_keeps_one`, `audio_streams_one_account_takes_only_its_share` (`syscalltest hold KIND MAX HOW` as several accounts) | Audit 2 | v0.3, with app packages |
| K154 | ~~TCP keeps a full 256 KiB of buffers from the handshake on, with no limit per remote address and no idle timeout for connections nobody accepted: 128 half-open connections fill the 32 MiB pool. A SYN flood is charged to the listening account's quota, and when the quota is full the "oldest gives way" rule fails. Fix: small buffers until accepted, a per-remote cap, a timeout for unaccepted connections, SYN cookies~~ **Done (December 2026):** a listener's child gets 4 KiB each way when its handshake completes (`TCP_UNACCEPTED_BUFFER`; its SYN-ACK offers only that) and the socket's own sizes at accept (`sock_grow_buffers`, which keeps what came, out-of-order pieces included, and sends a window update; short of memory it stays small and the options say so); one remote address gets at most `TCP_PER_REMOTE_MAX` (16) children of a listener - more half-open ones get SYN cookies (so SYNs forged from a real client's address can't lock it out), more established ones nothing; loopback is not counted; a child nobody accepts is reset after 60 s without a segment (`TCP_UNACCEPTED_IDLE_MS`, timer `t_accept`); and a child counts against the listener's account only once accepted (`uid_charged`; accept says -ENOBUFS and resets it when the account is full), so a flood never fills the account and "oldest gives way" (now: a cookie, then a proven client before the oldest half-open one) can't fail for it. 512 unaccepted children cost 4 MiB, not the 32 MiB pool. SYN cookies: K33. KTESTs `tcp_child_buffers_are_small_until_accepted`, `tcp_one_address_gets_only_its_share_of_a_listener`, `tcp_connection_nobody_accepts_is_reset_when_idle` | Audit 2, network | done (v0.3); on the Legion (Helium-441): another device on the Wi-Fi browsed and downloaded files from `httpd 8080 /res` |
| K155 | ~~The boot options that weaken protection (`iommu=off`/`lax`, `intremap=off`, `securityk=off`, and the gates `nvme=rw`, `usbdisk=rw`) are honoured on a release stick too. The boot menu is behind Secure Boot and the stick's signature, so whoever can choose them can already choose a different stick; still, a release build could ignore all but the gates (which the owner uses on purpose). To decide with the owner~~ **Done (December 2026, decided with the owner):** a release kernel ignores `iommu=off`, `iommu=lax`, `intremap=off`, `securityk=off` (`securityd=off`, `service.securityk=off`) like `execpolicy=off` and `reset-root-password`, with one log line each (`Boot: 'iommu=off' ignored - a release build takes no boot option that weakens security`); the list is `boot_policy_weakening` (boot/boot_policy.c), checked through `boot_weakening_option`. initk and the System Monitor are shown the boot options without the ignored ones (`boot_options_in_effect`), so initk never turns securityk off on a release stick and nothing is reported as in effect that is not. A development kernel takes them all. The gates `nvme=rw` and `usbdisk=rw` are untouched and work on both builds. KTEST `boot_policy_release_ignores_the_options_that_weaken` | Audit 2, boot | v0.3 |
| K156 | ~~Small things the second audit left: AES uses table lookups (a cache-timing channel; only Wi-Fi's key unwrapping uses it, with keys that change per connection); a bind mount's "is it the root" check is case-sensitive while FAT is not (root only); `clock_realtime_ns` overflows in 2262 (root sets the clock). Each is noted where it is~~ **Done (December 2026):** (1) AES-128 (`lib/aes.c`: Wi-Fi's key unwrapping in netk and CCMP in the kernel) is constant-time: AES-NI when the processor has it (in the kernel inside `aes_ni_begin`/`aes_ni_end`, now shared with `aes_xts.c`), else a bitsliced S-box computed from its definition (GF(2^8) inverse as x^254 on 8 bit planes of the 16 bytes, then the affine map) with branch-free MixColumns - no table at all; the key schedule's SubWord too. KTESTs `aes128_fips197` (FIPS 197, SP 800-38A) and `aes_key_wrap_rfc3394` (RFC 3394 4.1, the 192- and 256-bit key data) run in software and with AES-NI, `aes128_software_and_aes_ni_agree`. AES-256 for disks keeps its whole-S-box read (K161). (2) The VFS asks the volume: `struct filesystem.ignore_case` (FAT, exFAT, NTFS) makes the bind-root check ignore ASCII case; KTEST `vfs_bind_root_on_fat_is_protected_in_any_case`. (3) The wall clock in ns is held at 2262-04-11 23:47:15 (`CLOCK_REALTIME_MAX_SECONDS`, `clock_realtime_second_ns`), and CLOCK_OP_SET and `rtc_set` check 2000-2099 in seconds before making a date - its 32-bit year had let a time 4 billion years away through as 2026; KTEST `wall_clock_stops_at_2262_and_far_dates_are_refused` | Audit 2 | when touched |
| K157 | ~~Encrypted homes: an account gets its key slot at its first login after `homes setup` (its password isn't known before), so until then only root's password and the recovery key open the volume after a restart - and, since the logout locks it (K158), after any logout~~ **Done (December 2026):** root setting an account's password (`passwd NAME`, Settings > Users) makes or re-wraps its key while the volume is open; `homes setup` and `homes` list the accounts without one ("These accounts can't open the encrypted homes yet: alice, bob. Set a new password for each with 'passwd alice' ..."); such an account logging in while it is locked is told "Your account has no key to the encrypted homes yet. Ask root to set your password again" (-ENOKEY) - only when its password is right by the accounts in memory, so a guesser learns nothing about names. Left: right after a restart, before anyone has opened the volume, the accounts in memory are the built-in ones, so such an account gets the plain "wrong password". KTEST `vault_account_without_a_key_gets_one_from_root` | S8 | v0.3 |
| K158 | ~~Encrypted homes: logging out doesn't close the volume (the key stays in memory until shutdown; the files stay protected by the private homes and permissions while Kovalen runs). Suspend doesn't close it either~~ **Done (December 2026):** the end of a session locks it (`vault_lock`, from `homes_session_end`): /home and /config into memory, the security store and the kernel's log written and detached as at shutdown (events wait in memory; the log keeper goes on with this boot's file at the next login instead of moving the logs along again), the ext4 synced and unmounted, the volume closed, its key schedules wiped and its cached plain text zeroed (`discard_disk_blocks`). A file still open there (a service's) keeps it open until the next logout, logged. Left: suspend (no suspend yet); heap blocks the ext4 driver freed are not cleared; accountk keeps the account table (names, salted hashes) as at boot. `homes release` (root) also locks it and forgets it until the next login, so its disk can be repartitioned while logged in. KTESTs `vault_logout_locks_the_volume`, `homes_release_lets_the_encrypted_disk_be_repartitioned` | S8 | v0.3 |
| K159 | Encrypted homes: the header's slot tags (SHA-256 of salt and name) let someone with the stick confirm a guessed account name; the volume's size and the FAT32 note show that there is one | S8 | accepted |
| K160 | Encrypted homes: the old FAT32 folders are overwritten before they are deleted, but a USB stick's flash may keep old copies of sectors (wear levelling) that only a lab reads; a setup on a fresh stick avoids it | S8 | accepted |
| K161 | The software AES (no AES-NI) uses a 256-byte S-box, read whole before each block so the cache shows little, but it is not strictly constant-time; every machine Kovalen targets has AES-NI | S8 | accepted |
| K162 | Encrypted homes: one volume per system, no resize, no change of cipher or of the iteration count of existing slots (a password change uses the current count); `reset-root-password` can't open a locked volume (it needs the recovery key). (Done, December 2026: after a recovery-key login root is reminded at every login until `passwd` - console, root shells, the desktop, the login screen, Settings > Users; KTEST `vault_recovery_key_login_reminds_root_until_changed`. And the disk around the volume can be repartitioned while root is logged in, after `homes release`.) | S8 | later |
| K163 | `homes release` keeps whatever is saved in /home or /config afterwards in memory only (gone at the next login or `homes attach`; it says so). The FAT32 path is tested end to end only (`make test-recovery`, case dev-homes-release: the test kernel's FAT32 disks belong to other tests). Programs holding files there are named by their open handles and mapped images; a file the kernel holds is refused without a name | Small fixes, December 2026 | when touched |
| K164 | Files (left from K144): ~~copy / move / delete still run on the window's thread in steps (progress, Esc cancels, 64 KiB at a time) - on a thread, browsing could go on during a long copy~~; and there are no change notifications from the kernel, so Files looks at the folder's modification time every 2 s **Done (December 2026), the first half:** a paste, a drop, Move to Trash, Delete for good, Restore and Empty Trash run as a JOB on a worker thread (`user/programs/files/jobs.c`, the engine alone, no drawing); the window goes on as usual - other folders can be opened, searched and sorted - while the status bar shows the job's progress every 100 ms (the copy's percentage: its sources are counted first on the worker, and a copy that can't fit is still refused before it writes anything). Esc on the list cancels (at the next file or 64 KiB); closing the window cancels and waits for the worker (a half-copied file is removed by it). ONE job at a time: a second paste, drop or delete while one runs is refused with a sentence in the status bar. What the threads share: the inputs are filled in before the start and only read after; the results are the worker's until it sets `finished` (release/acquire), and are read only after the thread is joined; while it runs only the progress (under a mutex) and the cancel flag are shared; failures are logged from the worker as they happen, so `files_log` (log.c) has a lock now. The starred list, the clipboard (what a Cut moved leaves it), the folder's reload with the pasted items selected, and the message box all happen on the window's thread when the job has ended (once no box or menu is open); the 2-second look at the folder is paused while a job runs. Deleted items are unstarred only if they are really gone now. Delete still counts what it would remove before it asks, on the window's thread (with progress and Esc). Tests: `files --selftest`'s new `test_jobs` (copy with its counted total and progress, a second copy renamed, a job cancelled before it began does nothing, a folder into itself refused, move, delete, Trash, restore, empty Trash, all through the worker), run by the KTEST `the_file_explorer_selftest_passes`. **Still open:** change notifications from the kernel (Files, and the desktop, K315, still look at the folder's modification time every 2 s) | Files review, December 2026 | open |
| K165 | Kondensar reads and writes only zip, tar, tar.gz and gzip: no 7z, xz / tar.xz, zstd / tar.zst, bzip2 / tar.bz2, rar (read), cpio, ISO images; in zip no bzip2, LZMA, Deflate64 or zstd methods (refused with a message) and no split or spanned archives. Each new format needs a reused decoder (section 7) and its own fuzz target | Kondensar step 1, December 2026 | when asked for |
| K166 | Kondensar never encrypts or decrypts: encrypted zip entries (ZipCrypto, WinZip AES) are refused with a message, and there is no password prompt. Doing it right needs AES-CTR and HMAC-SHA1 with PBKDF2 for WinZip AES (ZipCrypto is too weak to offer for writing) | Kondensar step 1 | with step 2 or later |
| K167 | ~~Kondensar is a program for the console run as `run kondensar ...` from the kernel shell: a bare `kondensar` needs an entry in the kernel shell's table (kept out of step 1: no kernel change). The user-space shell (K12) will find programs in /bin by itself~~ **Done (Kondensar step 2):** one line in the kernel shell's table and a three-line `cmd_kondensar` (`src/shell/jobs.c`) that hands the line to `run`, like `firewall` and `startup`; KTEST `shell_kondensar_runs_the_program` | Kondensar step 1 | step 2 |
| K168 | Kondensar keeps no times or permissions: extracted files get the time of extraction and 0644 / 0755 (no executable bit even where the archive has one - safe, but a script must be made executable by hand); created archives record times and 0644 / 0755, not the owner or the real mode. tar's sparse files are skipped, hard links are skipped rather than copied; `kz_add` rewrites a whole tar or tar.gz (zip entries are copied raw) | Kondensar step 1 | when asked for |
| K169 | Kondensar's library parses outside data inside the program that asked (the command, later the window), not a separate helper as section 7 rule 3 asks. The parsers are bounded and fuzzed, and the program runs as the person extracting, so a bug costs that program only; the window app (step 2) should run extraction in a helper process. Step 2 still runs the library in the window's own worker thread (a crash there ends the window, nothing more: it runs as the person extracting); the helper process, as Photos' decoder has, is left for later | Kondensar step 1 | later |
| K170 | Wi-Fi on the Legion (Helium-441, AX201): under load (httpd serving a phone, fetches) the firmware reported "16 beacons missed", the station left, and the firmware asserted on leaving - `SCD_QUEUE_CONFIG` remove (05.17), LMAC error 0x71 (Linux names it NMI_INTERRUPT_UMAC_FATAL), UMAC error 0x201002FD (not named in Linux) - three times in two minutes, each followed by a firmware restart. 5 minutes idle gave no drop. **Cause of the assert (fairly sure, not provable without the card):** the leave removed the station's TX queue with frames still in it - the deauthentication just queued and data retried to an AP that no longer answered. Linux (mvm/mld-sta.c `iwl_mvm_mld_rm_sta`, same command versions) waits for the queues to drain, sends TXPATH_FLUSH for all TIDs, waits until they are empty, and only then removes the queues (SCD_QUEUE_CONFIG remove: operation 1, station mask, TID - 15 for the management queue, as ours), the station, the MAC's association, the link, the PHY. **Fixed (December 2026):** the same order in `op_leave` (iwl_mvm.c): up to 200 ms for queued frames to go, TXPATH_FLUSH v2 (station 0, TID mask 0xFFFF; its answer's read pointers reclaim the ring, firmware 77 lists answer version 1), up to 500 ms more; a queue that still won't empty is never removed - the firmware is restarted instead (the station layer reconnects as after any restart); a firmware that dies on a command keeps its ring until the card is stopped (it was freed after a failed remove before). **Beacon loss, as Linux 6.12 judges it for this firmware:** lost only after 19 beacons in a row AND 4 with nothing at all heard from the AP (ours: 16 in a row, whatever was still heard); more than 8 with nothing heard is said once in the log; Linux on this "new TX API" firmware does not probe the AP first (it only reports the beacon loss), so neither do we. A scan while connected (the network flyout starts one when opened) now has Linux's "wild" timing, at most 120 TU off the AP's channel then 30 TU back (`max_out_of_time`/`suspend_time`); it had 0, an unassociated scan that stays away for seconds - 16 beacons are 1.6 s. **The polled path under load (K111):** the Wi-Fi thread handles at most 16 frames each way per round, then polls the card again at once (yielding) - a round had handled the whole 64-slot ring; the ring keeps its last 8 slots for frames that are not data, so beacons, deauthentications and the like are never dropped behind a burst; a round over 50 ms is said in the log ("one round of the Wi-Fi thread took N ms"). Rounds measured in QEMU (TCG, one processor) under a burst of 80 1500-byte CCMP frames per poll: 812 ms without the cap, 190 ms with it in software AES (one decryption 11-13 ms there), 1.8 ms with AES-NI (TEST_CPU=max). **CCMP cost (asked: did K156 make it slower?):** per 1500-byte frame, encrypted and decrypted, QEMU TCG: before K156 (table AES) 1.7 ms; K156 software (bitsliced, qemu64 without AES-NI) 22-25 ms; K156 AES-NI 0.97 ms; now with AES-NI 0.10 ms - CCMP does each frame as one `aes128_run` (one save of the SSE registers instead of ~190, and the key schedule with aeskeygenassist/aesimc instead of the bitsliced S-box), still constant-time. On the Legion (AES-NI) K156 cost little before and less now; the bitsliced path is 12x the old table one and matters only on a processor without AES-NI. The connect line now says "CCMP with AES-NI" or "in software". KTESTs `iwl_leave_flushes_then_removes_queue_then_station` (order and layouts with a stand-in firmware; the queue that won't empty; the firmware dying on the flush), `iwl_missed_beacons_thresholds_match_linux`, `iwl_scan_while_connected_returns_to_the_channel`, `wifi_sim_ap_load_keeps_rounds_short_and_beacons_in`, `aes128_run_matches_the_plain_functions`, `ccmp_cost_per_frame`. **To check on the Legion:** load again (httpd to a phone, fetch); `wifi log` should show no firmware error on a leave, at most "N frame(s) flushed"; whether beacons are still missed under load (the log now says "N beacons missed in a row, M since anything was heard" before any loss) and whether a scan (opening the flyout) preceded it; any "one round of the Wi-Fi thread took" line; the connect line should say "CCMP with AES-NI". Left: why the firmware misses beacons under load at all - all our data goes on the management queue (TID 15, one queue, a fixed 12 Mb/s, no aggregation), which may keep the radio busy; Linux uses a queue per TID. The bitsliced software AES could do two counter blocks per S-box pass  **Later on the Legion, same build (Helium-441):** over 20 minutes connected, httpd open 10 minutes with a phone loading the page dozens of times, the network flyout open about 10 minutes, several network changes - no beacon loss, no firmware error. The trigger was most likely that network at that moment (interference, or the AP switching channel or restarting its radio), not load; the real bugs were ours overreacting to it (leaving at 16 beacons, then the assert on leaving) | Legion, Helium-441 | fixed (v0.3); the trigger was probably the network |
| K171 | ~~Keeping files (persistence step 2): the stick stays read-only unless started with "Kovalen (allow writing to USB disks)" (`usbdisk=rw`), so after the setup the default entry opens the encrypted homes read-only, and the offer is not shown at login on a read-only stick~~ **Done (December 2026, owner's decision): the boot stick's own space.** With the normal entries (no `usbdisk=rw`) the stick Kovalen started from may be written from the first whole MiB after its boot partitions (K176's rounding) to its end, and nothing else. Decided in the kernel at the block layer for every write (`block_own_space`, block.c; `transfer` refuses the rest) and again by the USB driver next to the hardware (`block_driver_may_write`, msc.c): the disk must be read-only only by the boot gate (`boot_gate`: USB, not write-protected, no lost writes, 512-byte sectors), found by its GPT disk GUID with a good main GPT (`own_start`, bootdisk.c; not by an MBR id, not a CD), and no other registered disk may be marked as the boot disk (K173 twins, or an NVMe with a copy of the image: no exception for either). The one write below the own space: adding THE partition there through the disk manager (`DISK_OP_CREATE` without formatting, diskman.c `own_space_create`) - `bootdisk_check_own_table` accepts only the table on the disk with exactly one entry added in an empty slot, entirely in the own space, nothing after the boot partitions yet, the main GPT at sectors 1-14; `ptable_write` then writes the backup at the stick's end first, then sectors 1..14 in one command around the cache (`block_write_own_table`, only while `own_table_end` is open) - sector 0 never (the protective MBR keeps the image's 0xEE size, which GPT readers and `sgdisk -v` accept). A partition in the own space is writable (partition.c), so are the crypt volume on it and `homes setup` (`block_writable`). The offer shows at root's first login with the normal entry, the kept files are writable at every normal start, and the Done screen, Settings and `homes stick` no longer send anyone to the "allow writing" entry. Every other USB disk, the NVMe SSD and the boot partitions stay as before; release builds the same. KTESTs `bootdisk_own_space_is_writable_without_usbdisk_rw_and_nothing_else`, `keepfiles_sets_up_the_boot_stick_without_usbdisk_rw`; `make test-gpt-stick` PART keep runs every start with the normal entries. Left: a twin stick plugged in while the homes are open makes their writes fail until it is taken out (the exception is checked at every write); a second partition, or deleting it, still needs `usbdisk=rw` | Persistence step 2 | done (v0.3) |
| K172 | ~~The block cache, evicting to make room inside an encrypted volume's write (crypt_write -> block_write on the disk under it), could pick a dirty block of that same volume and write it back - entering crypt_write again: panic "mutex 'crypt volume' locked twice". Reachable by any vault user under cache pressure~~ **Fixed (December 2026):** block devices that write through the cache are `stacked` (crypt), and eviction for a plain disk skips their dirty blocks (the cache grows past its limit for a moment instead). Found by KTEST `keepfiles_offers_and_sets_up_only_the_boot_stick`; the vault, crypt, homes and block_cache KTESTs pass | Persistence step 2 | fixed (v0.3) |
| K173 | Keeping files: two sticks written from the same ISO carry the same GPT disk GUID, so both are marked as the boot stick and the offer refuses to choose ("Two sticks look like the one Kovalen started from"); remove one and restart. Since K171 neither gets the own-space exception either while both are plugged in (any disk with the same GUID counts, an NVMe too): a twin plugged in while the homes are open makes their writes fail until it is taken out. Telling them apart would need a per-stick id written at first start | Persistence step 2 | accepted |
| K174 | Keeping files: root types the password twice in a row (the forced change, then the setup) - the session doesn't hand the new password on, deliberately (it never leaves accountk). The partition gets the Linux data type GUID (Kovalen's own type later); "Don't ask again" lives on the stick, so a stick flashed again asks again, and on a CD nothing can be kept anyway | Persistence step 2 | accepted |
| K175 | Keeping files: the setup runs in a kernel thread; the window only polls. Closing the window (or logging out) during the setup doesn't stop it - it finishes, and its recovery key waits in kernel memory (once) for the next `keepfiles` window, opened from Settings > Storage; `homes recovery-key` makes a new one. Not at the next login: the offer is gone by then | Persistence step 2 | accepted |
| K176 | ~~`disk create` (and the Disks app) offered the free space after the ISO's last partition from its first whole MiB, which lies among the boot partitions when the image ends mid-MiB (the image's tail and first GPT backup): the disk manager refused it ("the new partition would start among them"), so nothing was harmed, but a stick couldn't take a partition at all. Seen when the ISO grew past 29 MiB~~ **Fixed (December 2026):** the disk manager's layout lists only the free space after the boot partitions, from the next whole MiB (`describe` in diskman.c); keepfiles uses the same rule. KTEST `keepfiles_offers_and_sets_up_only_the_boot_stick` checks it with an image that ends mid-MiB; `make test-gpt-stick` step 1 | Persistence step 2 | fixed (v0.3) |
| K177 | ACPICA's SCI is wired only on the 8259 PIC's lines (below 16): Kovalen has no I/O APIC driver, so an SCI on a GSI of 16 or more (none seen on the Legion or QEMU: line 9) is refused and AML events are then only found by the events thread's 500 ms EC poll. The line is set level-triggered in the ELCR, `\_PIC(0)` is evaluated (PIC mode) | ACPICA step A | with an I/O APIC driver |
| K178 | The EC driver (src/drivers/acpi/ec.c) handles one EC (ECDT, else the first PNP0C09; the DSDT's ports win when they differ), polled, one byte per transaction, no burst mode; its GPE only queues work, and the events thread also polls `SCI_EVT` every 500 ms in case the GPE is missed. Up to 8 `_Qxx` queries per pass. A step that waits longer than 500 ms fails the access (AML sees an error) and is counted. Enough for battery and lid events; slow for EC-heavy firmware (fan tables, keyboard backlight) | ACPICA step A | when something needs it |
| K179 | Power-off goes through ACPICA (`AcpiEnterSleepState(5)` with `\_S5_`'s values) without `AcpiEnterSleepStatePrep`, so `_PTS(5)` and `_GTS` are never run (no sleep methods at all, owner's decision). Linux does run `_PTS(5)`; a few firmwares need it to switch things off (USB charging, LEDs). The old FADT/`\_S5_` path stays as the fallback, and `acpi=noaml` uses only it | ACPICA step A | if a machine needs it |
| K180 | Hard limits on the firmware's code, each an error and a count, never a panic: a `While` loop ends after 5 s (`AcpiGbl_MaxLoopIterations`, which ACPICA measures in seconds), a wait "forever" (Acquire, a mutex, a semaphore) after 30 s, `Sleep` at most 2 s per call and `Stall` 255 us, an EC step 500 ms, a GPE that fires more than 500 times a second is switched off, the AML log is cut after 200 lines. A method that really needs longer fails | ACPICA step A | revisit on real hardware |
| K181 | ACPICA is not hardened against broken AML: the host fuzzer (`make fuzz-aml`, tools/fuzz/acpica) finds null-pointer reads in its parser and dispatcher within seconds - `AcpiDsBuildInternalPackageObj` (dspkginit.c:195, an expression in a package), `AcpiPsPeekOpcode` (psparse.c:90), `AcpiEvInitializeRegion` (evrgnini.c:623), `AcpiNsLookup` (nsaccess.c:370), and an `Operands[-1]` in `AcpiDsExecEndOp` (dswexec.c:443) - all while a malformed table loads. In the kernel a null read is a page fault and a panic, so firmware with broken AML can stop the boot; `acpi=noaml` is the way out. Real firmware is compiled by iasl or Microsoft's compiler and does not contain these; the import stays unchanged (no local patches). `make test` only replays the seed | ACPICA step A | report upstream; take the fixed release |
| K182 | `acpi=noaml` is reached only through the boot menu's entry *Kovalen (ACPI's AML interpreter off)*: Limine's editor can't open our entries (K132) | ACPICA step A | with K132 |
| K183 | ~~The power button is now an AML event: the fixed power-button event, or a Notify 0x80 on a PNP0C0C device, asks for a clean shutdown (`power_request`), as the panel's Shut down does; before step A the button did nothing until the firmware's 4-second hard off. No confirmation dialog yet~~ **Done (step B, December 2026):** the button goes to the kernel's power service, which asks first: the desktop shows "Shut down?" (Shut down / Restart / Cancel) and tells the kernel it is up (SYS_POWER_POLICY); without an answer the kernel shuts down cleanly after 60 s, a second press at once, and with no desktop to ask (console, login screen, a locked screen) after 3 s. KTEST `battery_power_button_asks_before_shutting_down` | ACPICA step A | done |
| K184 | **Legion data recorded (December 2026, the owner's `acpi devices` and `battery`):** BAT0 at \_SB.PCI0.LPCB.EC0.BAT0, ADP0, LID0, PWRB, EC0, IETM (INT3400) with SEN1-SEN7 (INT3403), WMI devices, the backlight at \_SB.PCI0.GFX0.DD1F; no `_TZ`, no PNP0C0B. SEN1.`_TMP` = 0xC3C (40.0 C). `_BCL` is a Package(103): 0x50, 0x32, then 0..100. The battery in mW units: 27.058 W at idle, 49.0 Wh left of 52.1 (design 60.0), 619 cycles, 16.27 V, warning level 5.213 Wh, low 0. Notifications seen: EC `_Q37`/`_Q38`, ADP0 0x80, BAT0 0x80/0x81, IETM 0x86, GZFD 0xE5, PEGP 0xD1/0xD2. So `_BIX` and `_BST` give sensible mW numbers and the EC raises the queries. Step B was checked only in QEMU, with the KTEST SSDT's battery, AC adapter and lid behind a simulated EC (src/drivers/acpi/ec_sim.c). On the Legion still to see: that its `_BIX` and `_BST` give sensible numbers (mW or mA, the rate's sign, a 0xFFFFFFFF rate while charging), that its EC raises the queries that Notify the battery when it charges and discharges (else only the 30 s poll sees it), that `_LID` and its Notify come when the lid closes, and that the fixed power button reaches the SCI | Battery (step B) | the next Legion boot |
| K185 | The low-battery levels are fixed (10 %, 5 %, 2 %; the firmware's own low level wins only when it is at most 10 % of the battery): Settings > Power shows them but can't change them. A worn battery's last per cent can go faster than a 30 s poll (10 s below 7 %), and the firmware's critical flag is trusted only when two readings 3 s apart agree | Battery (step B) | when the Legion shows it is needed |
| K186 | "Do nothing" for the lid holds only for the login in force when it was set, by that person or by root (the desktop hands [power] lid to the kernel at its start and when it changes; after logging out a closed lid shuts down again). At the login screen or the console the lid always shuts down. A lid closed while "Do nothing" is in force stays that way: changing the setting back, or logging out, does not shut down until the lid is opened and closed again | Battery (step B) | if it bothers |
| K187 | ~~The Classic layout's taskbar shows no battery icon (only the Pantheon panel has one); the warnings and the power button's question work in both~~ **Done (December 2026):** the taskbar has the battery left of its clock (taskbar.c, drawn by battery.c's `draw_battery_glyph`, the same as the panel's), with the summary as its tooltip; a click opens the panel's battery flyout, placed above the taskbar by the new `bar_flyout_rect` (layout.c). Tested with `tests/classic-shots.sh` (the KTEST SSDT, `battery simulate 60` / `60 ac`; tests/host/classic_taskbar_check.py finds the icon and the flyout in the pictures) and `tests/battery-test.sh` for the panel | Desktop | done |
| K188 | `battery simulate` (root's shell, for the end-to-end test and screenshots) works only with the KTEST SSDT's \_SB.KEC0 (`_HID` "KOV0C09"): it writes the simulated EC's registers and raises its queries; on real hardware it refuses (-ENOENT). The simulated EC stays attached until `battery simulate off` | Battery (step B) | - |
| K189 | Two batteries are added up by energy (the percentage of the sum, the time left from the summed rate), but only HWINFO_BATTERIES_MAX = 2 are read; a battery whose `_BST` fails keeps its last values (flagged) and is not taken out of the sum until `_STA` says it is gone | Battery (step B) | if a machine has three |
| K190 | ~~Search goes to the tray only in the Pantheon layout: the Classic taskbar has no tray, so there minimizing stays the usual kind (Ctrl+Space still brings it back)~~ **Done (December 2026):** the Classic taskbar has the tray's chevron (^, a dot under it when there are icons) left of the battery; it opens tray.c's flyout above the taskbar, so Search's `tray_available` is now true in both layouts (false only without the desktop). `tests/classic-shots.sh` minimizes Search into it, opens the flyout with Search's icon and brings Search back with Ctrl+Space (build/classic-shots/) | Search | done |
| K191 | Search's walk reads one directory entry per `dir_read` system call (there is no call that returns several); on a big disk the walk's time is mostly that. It is on its own thread and the window doesn't wait, but a first index of a full disk takes minutes in QEMU | Search | when a batch read call exists |
| K192 | The Path column (the folder each entry is in) sorts in the tree's order - folder by folder, each name compared without case, then by name within a folder - not as plain strings: what is in "/a/b" comes before what is in "/a/b-c" ('/' ends a name). It is what a file manager shows and costs no paths, but differs from `sort` on the printed paths | Search | accepted |
| K193 | Back from the tray, Search's window is a new window: its size is kept (the settings), its place on the screen is the desktop's choice, not where it was; a maximized window comes back unmaximized | Search | if it bothers |
| K194 | The index knows nothing between refreshes: there are no change notifications in Kovalen, so a file made, renamed or deleted after the last walk is found (or not) only after the next one (6 h by default, or F5) | Search | with file change notifications |
| K195 | The saved index keeps the names its owner could list when it was built: a folder that is closed to them later stays in their index (only theirs, in their private home) until the next refresh. A folder they could never open is never in it | Search | accepted |
| K196 | The thermal reader evaluates every sensor's `_TMP` every 2 s: on the Legion seven INT3403 `_TMP`s, each an EC read through AML (a few ms each under the EC's own lock). If that ever crowds the battery's EC reads or the EC's queries, the period goes up (HWINFO_THERMAL_POLL_MS); only `_TMP`, `_STR` and `_CRT` are run, never `_SCP`, `_PSV`, `_ACx` or a trip point | Thermal | the next Legion boot |
| K197 | INT3403 sensors are read whatever their `PTYP` (the DPTF participant type: a sensor, a charger, a fan or a power participant); a non-temperature participant that has a `_TMP` shows up as a temperature. The Legion's `_STR` names are unknown until it boots (the fallback is "Sensor N"). The newer Intel HIDs (INTC1043, INTC1046, INTC1062, INTC10A1) are accepted but untested | Thermal | when a machine shows it |
| K198 | Real brightness: the slider (panel pop-over and Settings) asks the kernel first (SYS_POWER_POLICY's POWER_POLICY_BACKLIGHT, src/drivers/backlight.c): the Comet Lake iGPU's PWM duty when the firmware left it safely running and the iGPU holds the picture, else the display's `_BCM` (run on the ACPI thread, given up if `_BQC` disagrees), else software dimming as before. Never below 5 %. `acpi backlight` shows the registers and which way is used. Confirmed on the Legion (helium-637, hybrid mode): the Intel PWM is used and dims the real backlight. Left: dGPU-only mode, restore the level at log-off, other GPUs | Backlight | on the Legion |
| K199 | HWINFO_FIRMWARE lists at most 48 devices and the last 32 firmware events (the kernel's own ring); both are readable by everyone: the paths and levels are the firmware's, and the events show only what HWINFO_POWER already shows (the charger, the lid, the button). The device list is rebuilt every 10 minutes, so a device that appears later (a dock) is listed late | Firmware view | accepted |
| K200 | The thermal reader's since-boot minimum and maximum are the kernel's (kept across the System Monitor's restarts); the power-draw graph is the System Monitor's own ten-minute history of the battery's rate, so it starts empty each time the monitor starts. A failing `_TMP` logs "ACPI: ..._TMP failed" at each try: after 4 s, 8 s, ... then once a minute | Thermal | if it bothers |
| K201 | Only the first processor's `_CST` is read and used for every processor (every processor is still told through `_OSC`/`_PDC`). Laptops list the same states for all; a machine whose processors differ would get the first one's | K step C | accepted |
| K202 | `_CST` entries that are I/O-port reads (SystemIO C2/C3, the pre-MWAIT way) are skipped, as are FFH entries that are not MWAIT hints: only MWAIT and HLT are used. Intel processors since Nehalem list FFH entries | K step C | accepted |
| K203 | ~~The scheduler's 1 ms tick still runs on idle processors, so no sleep is longer than 1 ms and deep states (C6-C10, whose target residency is hundreds of microseconds) are entered for short stretches only: the biggest saving left is a tickless idle~~ **Done in QEMU (December 2026; the Legion pending, K213):** an idle processor stops its tick and its timer is armed for its next real event (the front of its timer list, or its stretched tick once a second); the governor sees that time. In QEMU (4 processors, HLT idle) an idle processor's timer interrupts fell from about 1000 a second to 5-140 (median about 50), its average sleep from 1 ms to 7-150 ms. `nohz=off` keeps the tick. See "Tickless idle" under step C | K step C | done in QEMU |
| K204 | A `_CST` change notified by the firmware (Notify 0x81 on a processor, e.g. on charger events) is not re-read: the table is read once at boot | K step C | v0.4 |
| K205 | No bus-master activity check (PM1 BM_STS, ARB_DIS) before deep states: on MWAIT-capable Intel processors the hardware handles it and Kovalen does not write those registers | K step C | accepted |
| K206 | Without `_CST` (or with `acpi=noaml`) only C1 and C1E come from CPUID leaf 5: the deeper hints' latencies are not in CPUID, and a table of Intel's per-model values (as Linux's intel_idle has) is not kept | K step C | accepted |
| K207 | A profile chosen with the shell's `power` is not saved: the desktop hands its `[power]` settings to the kernel at the next login. Settings and the battery flyout save them | K step C | accepted |
| K208 | Not yet checked on the Legion: expect "CPU power: Speed Shift (HWP) ... performance 1-45" (or the firmware's numbers), "CPU idle: \\_SB.PR00._CST lists ..." and the first writes of 0x770/0x774/0x1B0 logged once each; then the discharge rate at idle, before (power management off) and after, per profile | K step C | Legion confirmation pending |
| K209 | A thread made ready on an idle processor is announced with the reschedule IPI, never by writing the line MWAIT monitors (which would save the interrupt): QEMU's MWAIT does not sleep with several processors (it returns at once) and KVM's is a no-op, so a monitor wake-up could not be tested here. The IPI costs a few microseconds on real hardware | Tickless | if the Legion's wake-up latency matters |
| K210 | Only idle processors are tickless: a busy one keeps its 1 ms tick (time slices, balancing), even with a single thread and nobody waiting ("full tickless" is not planned) | Tickless | accepted |
| K211 | Kernel threads that poll still wake an idle machine: each xHCI controller's port scan (4 a second; every 2 ms without its interrupt), the network poll (10 a second; 100 without interrupts), the audio mixer while stopped (10), the disk watcher (4), the thermal reader (0.5), the flusher (0.2); and every idle processor's stretched tick once a second (the lockup watchdog's heartbeat, TSC_ADJUST, the safety nets). In QEMU that is 5-140 timer interrupts a second per processor | Tickless | measure on the Legion (`power`), then lengthen what shows |
| K212 | Threads waiting in a busy processor's queue reach an idle processor (tick stopped) when the busy one's tick kicks it - within a millisecond, as before, not at once; and a processor stuck in the hypervisor is judged by its last tick or the last kick it was sent (balance_pull's STUCK test) | Tickless | accepted |
| K213 | Tickless idle not yet checked on the Legion: expect the boot line "Timer: tickless idle ...", `power` showing a handful of timer interrupts a second on idle processors and sleeps of tens of milliseconds, deeper C-states' share up; then the discharge rate at idle against the entry "Kovalen (power management off)" (now also `nohz=off`). **First Legion numbers (Helium-513, December 2026):** the boot line "Timer: tickless idle - an idle processor's tick waits for its next event, at most 1000 ms" and TSC deadline wake-ups are there; System Monitor's Power page (refreshing every second, so not fully idle) showed 25.143 W drawn at 42 %, against 27.058 W at idle before tickless (K184; other conditions, not a like-for-like measurement). Still to see: the Processors page's interrupt rates and C-state shares at idle, and the same idle reading with `nohz=off` | Tickless | Legion: partly confirmed |
| K214 | The profiler samples busy processors only; its idle share is the scheduler's measured idle time in 1 ms units (not samples), so `profile` can't say what an idle processor was doing when it woke (always the idle loop) | Tickless | accepted |
| K215 | ~~No AVX in user programs: the kernel saves only the SSE state (`fxsave`) and never sets XCR0, so a program that uses AVX/AVX2 gets an invalid-opcode fault; video decoders and Rust SIMD need it (see "Groundwork for video playback")~~ **Done:** `src/arch/x86_64/fpu.c` turns XSAVE on at boot on every processor (CR4.OSXSAVE; XCR0 = x87, SSE, AVX - and opmask/ZMM_Hi256/Hi16_ZMM only if all three exist - cut to CPUID 0Dh.0 EAX); save areas of CPUID 0Dh.0 EBX bytes, 64-byte aligned, from the kernel heap (1 KiB per program thread with AVX, 512 bytes without; given back when the thread ends); `xsaveopt` if CPUID 0Dh.1 has it, else `xsave`; `xrstor` to load. Saved and restored at every switch between program threads (and when one moves to another processor), for signal handlers (the frame holds the whole XSAVE image, described in its software bytes; SIGNAL_RETURN refuses a changed description, wrong size, XSTATE_BV bits outside XCR0, XCOMP_BV or reserved header bytes, and ends that program; the restore also sits behind an exception-table entry so the kernel never takes a #GP from it). New threads and programs start clean (MXCSR 0x1F80, x87 control word 0x37F, all registers zero). Without XSAVE, or with the boot option `noxsave`, `fxsave` as before (programs see OSXSAVE = 0). Boot line "CPU: XSAVE on (xsaveopt), state 832 bytes, XCR0 0x7, AVX AVX2; 1024 bytes per program thread"; HWINFO_CPU's new FPU fields; System Monitor and `hw` show "Vector registers". KTESTs `fpu_*` and `user/programs/avxtest` (built with -mavx2 for one file); `TEST_CPU=max` gives QEMU's software CPU with AVX2 | Platform | done |
| K216 | The test stick's Limine entry holds 127 of the 128 modules the kernel takes (`BOOT_MAX_MODULES`, with the four Wi-Fi firmware files; the font file took one of the last two): the next boot file needs the limit raised (`boot_info.h`, `verified_boot.c`'s tables, the check in `make_conf`) or files bundled as the fonts were | Fonts | **Done (checked December 2026):** `BOOT_MAX_MODULES` is 256 (raised for the musl programs); `verified_boot.c`'s tables and `BOOT_MAX_MEMORY_REGIONS` (twice it) follow the constant, and `make_conf` reads it from `boot_info.h` and refuses an entry with more (GNUmakefile, "more than N modules"). The test stick's entry now carries 162 modules, the release entries 128; `boot_info_test.c` checks the limit and fills a list to exactly 256 |
| K217 | Inter is not on this build machine: `res/fonts/fonts.kfp` was converted from the old generated C arrays, and `make_font.py pack` was checked to give the same bytes only for JetBrains Mono (all five sizes). Drawing Inter again needs the same Inter release and FreeType, else every Sans glyph may change: then check by eye (`tests/font-shots.sh`) and make the golden numbers again (`build/host/font_test FILE --print`) | Fonts | when a size or font is added |
| K218 | Without the font file every size of a style is the one built-in font (Sans 13 or Mono 14): headings shrink and Notepad's zoom does nothing; every graphical program logs the same warning once (a dozen lines in a boot) | Fonts | accepted (rescue only) |
| K219 | The built-in fonts (~40 KB) are still in each of the 19 graphical programs' files; the font file is mapped whole and checked whole at each program's first text (the glyph and Latin-1 tables, ~75 KB of its 417 KB, are read) | Fonts | accepted; measured in `gfxtest` |
| K220 | A signal frame holds the whole XSAVE image: 712 + 320 bytes with AVX, 712 + 2176 with AVX-512, plus up to 63 for alignment - more than SIGNAL_STACK_MIN (2048) on an AVX-512 processor, so an alternate stack of exactly the minimum size can't take a handler's frame there (the program is ended as for "no room"). The Legion (AVX2) is not affected. Raise SIGNAL_STACK_MIN, or report the real minimum through a call, if a program ever runs on AVX-512 with a small alternate stack | K215 | accepted |
| K221 | ~~XSAVE not yet checked on the Legion (i5-10500H: AVX2, no AVX-512): expect the boot line "CPU: XSAVE on (xsaveopt), state 832 bytes, XCR0 0x7, AVX AVX2; 1024 bytes per program thread", `hw` showing "Vectors: SSE, AVX, AVX2 (xsaveopt, 832-byte state, 1024 bytes a thread)", and no "damaged FPU image" warnings; the safe entry can add `noxsave` if a hang points at it~~ **Done (Helium-513, December 2026):** the Legion's `hw` shows "Vectors: SSE, AVX, AVX2 (xsaveopt, 832-byte state, 1024 bytes a thread)", as expected | K215 | done |
| K222 | The leak checks (`mm/leakcheck`) count only what a program that lives through the measurement can change on its own: the pages of page caches in use (`cache_pages`, leakcheck.h point 6, added after the fuzz test failed with 4 processors: accountk brought back a code page that reclaim had taken from it) are left out of the heap and page counts, and the heap's slab pages count as in use (point 7: the records live objects are counted one by one), so a page lost inside a cache that stays in use shows only in the page-cache tests (`memory_test.c`). Probably still not counted (not confirmed): a USER page table that reclaim frees when it unmaps the last page of a 2 MiB range of a live program (`vmm_unmap_if`) and that comes back only when the program touches it again - seen once in five 4-processor runs of `running_out_of_ram_at_first_touch_ends_only_that_program` (one page more free, heap equal - what a freed table would give; that test reclaims every mapped page itself, live programs' included). A per-space table count would let the snapshot count live programs' tables as in use | Fuzz SMP | open |
| K223 | ~~An installed app's whole folder is hashed at every start of its program (a 512 MiB app: seconds on a USB stick). Fine for small apps; cache the verdict per (inode, change count) while the volume stays attached, or hash files lazily as they are read (a Merkle tree, as fs-verity), if big apps come~~ **Done (December 2026):** a "yes" of the hash rule is kept per app (`src/security/apps.c`, THE VERDICT CACHE) with the change stamp of the app's folder and of every folder and file in it, each taken before anything of it is looked at or read, and kept only if all still hold after the hash. A stamp (`struct vfs_stamp`, `vfs_file_stamp`, fs/vfs.h) is the mount's serial (new at every mount and every check or repair through `vfs_with_filesystem`), the file's identity (ext4: inode number and generation; the RAM file system: a number never reused) and its change count: ext4 now counts every inode store in the inode's own `i_version` (as Linux's iversion; every change of a file, its data included, ends in one or fails the volume, and a failed volume gives no stamps), the RAM file system counts every change of an inode. The next start of the same install (NAME, GEN, program, hash) opens each path again without following links: the same file, the same count, the program the very file being started, nothing of the app open for writing (a shared mapping changes the page cache first) - else the whole app is hashed as before; a "no" is never kept. Counts belong to the file, not the path, so an edit through a hard link, a symbolic link, a bind mount or the mount path is seen; size and time are not used. Dropped at attach, detach, a reload of the list, the app's install, update or uninstall; 1 MiB budget, least recently used out. FAT, exFAT and NTFS keep no counts (apps live only on ext4). Threat model in apps.c. KTESTs `apps_second_start_of_an_unchanged_app_is_not_hashed` (hashes counted; a writer, chmod, chown, a second name, update, uninstall, reload), `apps_verdict_cache_on_ext4_sees_every_change_and_remount` (one byte changed with the size and the time put back: refused; edits through a link and a bind mount; a check; an unmount and mount: hashed again); the `apps_` tests unchanged and green | items 2-6 | done |
| K224 | The list holds at most 32 apps (the security store's 8 KiB file limit); `install` refuses the 33rd. Raise the store's limit or split the list if it is ever reached | items 2-6 | accepted |
| K225 | The hash rule covers what the kernel reads through the file system. Someone with the stick and the vault's key (root's password or the recovery key) can change the app and the list together, offline: the list is not signed. Sign the list with a key held in the TPM, or with the owner's key, later (item 4: "maybe later") | items 2-6 | accepted |
| K226 | ~~A refused app says "install it again" and which part changed only for the first difference found; there is no tool that lists every changed file~~ **Done (December 2026):** `apps check NAME` (anyone; `kondensar apps check`, the shell's `apps` passes it on) lists every changed, missing and added file - and a link, a hard link, a foreign owner or an unreadable entry - and says to install the app again (exit 8; 0 when it is as installed). The kernel keeps each app's manifest text at install in `/InstalledApps/.manifests/NAME` (root's, 0444, written before the list's commit point; deleted at uninstall; strays pruned at attach) and believes it only while its BLAKE2b equals the list's hash, else says only "changed, which file can't be told"; `SECURITY_APP_CHECK` (op 12) compares it with the folder as it is now. The refusal reads "... install it again ('apps check NAME' lists every change)"; `apps` shows the command next to a changed app. `apps_check_files` in `src/security/apps.c`; KTEST `apps_check_lists_every_changed_missing_and_added_file` (one file changed, one deleted, one added: all three listed; a forged record not believed) | items 2-6 | done |
| K227 | Data files an app reads at run time (its own pictures, `message.txt`) are covered only at the program's start: a file changed after the app started is read changed (it is root's and read-only, so only root or an offline edit can) | items 2-6 | accepted |
| K228 | ~~Files' *Install* opens a Terminal running `sudo install "FILE"` rather than a window of its own; a path with a double quote or a control character can't be installed this way (Terminal refuses it; `install` at the console still works)~~ **Done (December 2026):** Files' *Install* opens Settings' install window (`settings --install-app FILE`, `user/programs/settings/page_install.c`): the app's icon, title, name, version, description, size, file count and the version it replaces; root's password in its own field (asked through Settings' hidden shell and `sudo`, as Users and Apps do); a progress bar and the result, checked against the kernel's list. The path is passed as a program argument and handed to the root installer in a file only Settings can write (`/tmp`, made exclusive, 0600) - `install --path-file LIST --expect NAME --progress --yes`, a line of safe characters only - so any byte but NUL installs. The package reading is shared with Kondensar (`user/lib/apppackage.c`). Settings' hidden shell now types lines up to 159 bytes (it cut commands at a password's length). Settings selftest (the command, verdicts and progress); KTEST `apps_install_window_takes_any_file_name` (a path with double quotes, a semicolon, `$`, a tab, a newline and a control byte installs and updates; refusals come back; no path file left) | items 2-6 | done |
| K229 | ~~Programs get no environment~~ **Done in musl Phase 2:** `PROCESS_SPAWN_ENVIRONMENT` gives a child its environment; otherwise it inherits its parent's (same account) or gets its account's default (PATH, HOME, USER, LOGNAME, LANG); it arrives as `envp` (docs/MUSL.md section 4.3) | musl | done |
| K230 | ~~musl's futex waits time out in whole milliseconds; no requeue or bitset~~ **Done in musl Phase 2:** `FUTEX_WAIT_NS` (relative or absolute, monotonic or real-time, bitsets), `FUTEX_WAKE_MASK`, `FUTEX_REQUEUE` (docs/MUSL.md section 4.3) | musl | done |
| K231 | ~~In musl's user-space fd table `O_NONBLOCK` belongs to the fd, not to the open file~~ **Done (December 2026):** `F_SETFL` and `FIONBIO` change every descriptor naming the same handle, layer object or the console, as Linux's open file description does; muslfiles checks a dup'd pipe end both ways (docs/MUSL.md section 9, question 2) | musl | done |
| K232 | ~~A program's main stack is a fixed 256 KiB (`USER_STACK_PAGES`); musl reports it as `RLIMIT_STACK` and cannot raise it, so a port that needs more must run its work on a thread with a bigger stack~~ **Done (December 2026):** a program asks for its main stack's size in its file: the `PT_GNU_STACK` program header's size, which the GNU linker sets with `-z stack-size=N` (a port passes `-Wl,-z,stack-size=N` to `tools/kovalen-musl-gcc`; no source change, no new note layout or ABI version, and the loader reads one bounded number from the program header table it already checks - chosen over a field in the Kovalen mark for that). `proc/elf.c` gives 256 KiB for none or less, rounds others up to whole pages, and refuses a file asking for more than 64 MiB (`USER_STACK_MAX_PAGES`) with -ENOEXEC and a log line saying why. The stack is mapped at that size below the randomised top, promised at start like any private mapping (so it counts in the per-program limit, 256 MiB, and in what the machine can promise; there is no per-account limit on private memory to count it in, K153 covers shared memory, terminals and audio) and given RAM page by page as touched; nothing is mapped below it, so an overflow still faults at the bottom. The size reaches the program in the auxiliary vector (`AT_KOVALEN_STACK`, `abi/program.h`); musl's `getrlimit(RLIMIT_STACK)` reports it, `setrlimit` lowering it is accepted and reported (not enforced), raising it past the size is EPERM. KTESTs `the_main_stack_size_comes_from_pt_gnu_stack` (the sizes taken and refused) and `a_program_can_ask_for_a_bigger_main_stack` (`muslstack` linked for 8 MiB and `muslstack256` plainly: the limit, recursion to 64 KiB from the bottom survives, unbounded recursion faults just below the bottom; `muslstackhuge`, 128 MiB, refused by the kernel and by `posix_spawn`); docs/MUSL.md section 4.6 | musl | done |
| K233 | ~~The console as musl's fds 0-2 is 80x25 and has no termios~~ **Partly done in musl Phase 2:** `SYS_CONSOLE_INFO` gives the real size (`TIOCGWINSZ`) and `TCGETS` a canonical termios with echo; raw and no-echo modes are K235 | musl | done |
| K234 | No robust or priority-inheriting mutexes in musl programs: `pthread_mutexattr_setrobust` and `PTHREAD_PRIO_INHERIT` are ENOSYS (no kernel robust list, no PI futex ops); a thread dying with a robust mutex ends the program anyway on Kovalen. libc-test: pthread_robust, pthread_mutex_pi, pthread-robust-detach | musl | open |
| K235 | ~~The console has no raw or no-echo mode: `TCSETS` refuses settings without ICANON and ECHO (EINVAL), so ported editors and password prompts cannot read keys one by one or hide input (docs/MUSL.md section 5.5)~~ **Done (December 2026):** the console - the screen's and each terminal window's - has a mode kept by the kernel (`proc/console_mode.[ch]`, `SYS_CONSOLE_MODE` = 90): line mode (the kernel edits the line: Backspace, Ctrl+U, Ctrl+W, Ctrl+D), echo, Ctrl+C as an interrupt or the byte 3, Enter as `\r`, and VMIN/VTIME for raw reads; arrows and function keys stay escape sequences. The default is what the console always did (keys as typed, no echo, Ctrl+C an interrupt), so Kovalen's programs are unchanged. Only the foreground program may set it; the mode before is kept and put back when the program ends, crashes or is killed (`process_exit`), and the kernel shell resets it before every prompt. musl: TCGETS/TCSETS/TCSETSW/TCSETSF/TCFLSH map ICANON, ECHO, ISIG, ICRNL, VMIN, VTIME, and TCGETS reports what the console really does; a musl program gets line mode with echo at its first console read unless its parent set a mode (before this it silently got raw bytes without echo). Terminal app: plain Ctrl+V goes to a program that reads raw. KTESTs `console_*` (`console_mode_test.c`), `musl_raw_mode_*`, `musl_no_echo_*` (`muslterm`, keys injected), `a_terminal_reads_raw_and_no_echo_and_puts_the_mode_back` (`termtest rawmode`); libc-test has no termios cases (docs/MUSL.md section 4.5) | musl | done |
| K236 | Kovalen keeps no inode numbers and no settable file times: musl reports `st_ino` as a hash of the path (two hard links get two numbers), `st_atime` = `st_mtime`, and `utimensat`/`futimens` are ENOSYS (libc-test: utime). **Times done (wip/debt-fs6, December 2026):** `SYS_FILE_TIMES` (abi/file.h, FILE TIMES): GET/FGET give all four times with nanoseconds and which the file system keeps; SET/FSET set the access and modification times (UTIME_NOW/UTIME_OMIT), the change time moves to now. Owner or root for any time, a writer for "now" only (-EPERM/-EACCES as on Unix); the security store refuses (-EPERM, root included); read-only volumes -EROFS; a link's own times can't be set (-ELOOP; musl: EOPNOTSUPP). RAM file system and ext4 to the nanosecond (ext4 1901-2446), FAT32 (modified 2 s, accessed the day) and exFAT (modified 10 ms, accessed 2 s) 1980-2107, else -EINVAL; NTFS read-only. **Access times are never moved by reads** ("noatime": no write per read, less flash wear, no record behind the owner's back); a new file's access time is its creation time. musl: utimensat, futimens, utimes, futimesat, utime; stat's st_atim/st_mtim/st_ctim with nanoseconds. KTESTs `file_times_*` (src/fs/times_test.c: each file system, survival of an unmount and the checker, who may, links, read-only, the store); libc-test functional/utime passes and is off the expected failures. On the way: a path through a device (`/dev/null/x`) is -ENOTDIR as through a file, and exFAT's stat shows the odd second its 10 ms field holds. Not on the Legion; not run with the IOMMU or one-CPU variants. **Still open: `st_ino`** - it did not fall out: ramfs has an identity number, ext4 its inode number, but FAT/exFAT have none stable across a rename (the entry's place moves), so a real st_ino needs a per-fs `ino` in struct file_info with a documented rule for FAT/exFAT (the first cluster? none for empty files) - and named semaphores (K243) need it. **Fresh review (22 December 2026; wip/debt-fix7):** (a) true: FSET took the handle with no rights, so a handle given to read (the file chooser's) could set times as the owner. FSET now needs RIGHT_WRITE (-EPERM), and `vfs_fset_times` a file opened FILE_WRITE (-EBADF), "now" included; musl's futimens on a folder (no folder handle can write) sets it by its path; abi/file.h says so. (b) true but small: most older file calls ignore unused arguments (UNUSED3), a few newer ones require 0; SYS_FILE_TIMES now requires a5 = 0 (-EINVAL). (c) true: ext4 refused only immutable files; an append-only one now takes only "now" (-EPERM for an explicit time; a SET's `kept` tells the driver which times were explicit, vfs.h). KTEST `file_times_append_only_ext4_files_take_only_now` (a test hook, `ext4_test_set_append_only`, plays chattr +a). (d) true but harmless: `vfs_fset_times` judges the guard and an agent's grants by the name the file was opened by; Kovalen has no way from an open file to its current names, and judging by the old name only refuses more (a file moved out of the store, another file at the name) or lets through what the write handle could do anyway (writes through it are not judged again either). Written in vfs.c and abi/file.h. (e) true: musl's stat made two calls (two walks for fstatat). struct file_info has no size or version field, so it can't carry the nanoseconds without breaking its ABI; new ops FILE_TIMES_STAT / FILE_TIMES_FSTAT give `struct file_details` (file_info + file_times, 104 bytes) from one walk, and the driver's stat is not repeated for the times when it keeps none; musl uses them (two calls on a kernel without them). Measured (muslbench/libbench in QEMU, full run, the host loaded by another test run, so rough): stat of a /tmp file 41.8 us with musl vs 12.8 us with user/lib before, 18.1 vs 16.4 us after; fstat 3.6 vs 1.0 us before, 1.6 vs 1.3 us after. Tests: filetest (rights, a5, STAT/FSTAT against FILE_STAT and FGET), times_test (STAT details against stat and GET on every file system; read-only handles -EBADF); each fails with its fix taken out. | musl | in part |
| K237 | POSIX file semantics only approximated in musl: `fcntl` locks are per open file (like OFD locks), so closing another fd of the file does not drop them. **`pread`/`pwrite` done (December 2026):** the kernel's SYS_FILE_PREAD / SYS_FILE_PWRITE (93, 94; vfs_pwrite beside vfs_pread) read and write at an offset with the position untouched; muslfiles has two threads preading one fd while a third reads it in order. The app-interface check lets `SYS_COUNT` grow (tools/app_interface.py GROWS) | musl | open (locks) |
| K238 | ~~musl's signals: `sigqueue`'s value is not carried; `sigtimedwait` is built from catching actions and `SIGNAL_SUSPEND` and polls every 5 ms when it has a timeout; `kill(0, ...)` and `kill(-1, ...)` reach only the caller~~ **Done (December 2026):** five new `SYS_SIGNAL` operations (no new system call; `abi/signal.h`, docs/MUSL.md section 4.7). `SIGNAL_SEND_VALUE` / `SIGNAL_SEND_THREAD_VALUE` carry a 64-bit value: `signal_info` gets code `SIGNAL_FROM_QUEUE` and `.value`, and the layer gives `sigqueue` and `rt_tgsigqueueinfo` a `siginfo_t` with `SI_QUEUE`, `si_value`, and the kernel's `si_pid`/`si_uid`; each value is queued (K98) in order, and a thread's first pending one keeps its value in a queue record. `SIGNAL_WAIT` takes a signal of a set without delivering it: one sleep until one is pending (a process-wide one goes to the waiting thread first), another signal comes (EINTR) or a nanosecond deadline passes (EAGAIN), restarted to the same deadline if a wake needed nothing; `sigtimedwait`, `sigwaitinfo`, `sigwait` (and signalfd's reads) use it - no catching actions, no lock, no polling. With it, Linux's rule that a blocked signal is never ignored: a signal every thread blocks (or one waited for) is kept even if its action ignores it, and thrown away at delivery if still ignored, so a blocked `SIGCHLD` with its default action can be waited for; K280's order is unchanged. `kill(0)` (and `kill(-getpid())`) is `SIGNAL_SEND_TREE`: there are no process groups (K240), so the caller's group is taken to be the caller and every program it started that is still running (an orphan belongs to process 1 and leaves the tree), the caller last; `kill(-1)` is `SIGNAL_SEND_ALL`: every running program the caller may signal except process 1, the services (even for root: they are stopped through process 1) and the caller, ESRCH if none. Both check each program with `SIGNAL_SEND`'s rules (same user or root, never the protected security service, the foreground rule for non-descendants) and skip the refused ones silently, as Linux's `kill(-1)` does; `kill(-pid)` for another program stays ESRCH. Tests: `muslsignals` checks values (to the process and to a thread, in order, after a plain one), sigtimedwait/sigwaitinfo woken within 2 ms of the send (median of 9; 200-300 us measured), timeouts, EINTR, a blocked SIGCHLD waited for, `kill(0)`/`kill(-1)` with its own children; new KTESTs `musl_sigtimedwait_sleeps_once_until_its_deadline` (the waiter keeps one 10 s deadline and uses no CPU time for 300 ms, then a signal ends the wait at once) and `musl_kill_reaches_the_group_and_everyone_it_may` (as a user of its own in the foreground: `kill(0)` misses a program of that user it did not start, `kill(-1)` reaches it, another user's program is reached by neither). The 33 tests named `signal`, `sigchld`, `polite`, `alternate_stack`, `the_kernel_sends` and `musl` passed on 1 CPU and with `TEST_SMP=4` (the four K238/K280 ones 6 of 6 more times with 4 CPUs), libc-test unchanged (131 run, 18 expected failures: it has no sigqueue or sigtimedwait test, only its own runner uses sigtimedwait); the syscall fuzzer keeps the new operations harmless (signal 0, zero timeouts) | musl | done |
| K239 | musl's `poll`/`select` see the console in 20 ms slices when it is mixed with handles (up to 20 ms late)~~, and `ppoll`/`pselect` set the signal mask around the wait, not atomically with it~~ **Done (the mask):** `SYS_HANDLE_WAIT` takes a 4th argument, `struct handle_wait_signals` (abi/syscall.h): a mask the kernel sets in the same step as the wait begins (under the signal lock, as `SIGNAL_SUSPEND`) and puts back on return, or after the handler on EINTR; and a `watch` set of blocked signals that end the wait without being taken (for K245). `ppoll`, `pselect` and `epoll_pwait` pass their mask with each wait; `poll` with no descriptors now sleeps its timeout. Tested by signaltest (a signal sent before the wait ends it at once, the old mask back, a watched signal, refusals) and muslsignals (ppoll, pselect and epoll_pwait end at once for a signal sent before them). Left: the console. It is not a handle, and in line mode whether a read would wait depends on the line editor that runs only inside the read (proc/console_mode.c) - a real wake-up needs the console's input to become waitable (a design with the input and console owners); until then the mask's signals are looked at between its slices too After the review: an interrupted wait whose signal another thread took restores the mask itself (signal_deliver doesn't run then); muslsignals check_ppoll_mask_when_another_thread_takes_it. | musl | partly done |
| K240 | No fork, exec, process groups or sessions for musl programs: `fork`/`vfork` are ENOSYS, **a decided won't-do** (owner, musl Phase 2 review; libc-test: vfork, daemon-failure, fflush-exit, pthread_exit-dtor, raise-race); `execve` is spawn + wait + exit (the pid changes), **approved as a documented compromise**; a program is its own group and session; `WNOWAIT` is EINVAL; `posix_spawn` cannot leave a child without fds 0-2; thread affinity is not kept **Confirmed (owner, 22 December 2026):** still no fork, for security: a copy inherits every handle, secret and the agent identity, deadlocks on other threads' locks, and doubles the memory promised. A program that needs it is changed to `posix_spawn` when ported; only if a must-have one can't be, a narrow form may be considered for that program alone, as its own owner decision (single-threaded callers only, no handle passed unless marked, refused for agents) | musl | open |
| K241 | musl's timers (timer.c) follow the monotonic clock: an absolute `CLOCK_REALTIME` deadline is converted once, so a clock change afterwards is not followed; ~~overruns are not counted (`timer_getoverrun` says 0);~~ CPU-time interval timers are EINVAL. **Done (overruns):** a `timer_create` timer's signal goes with a value naming the timer (`SIGNAL_SEND_VALUE`: a magic, the slot, its generation); while it is out, further expirations are counted, not sent (POSIX); a handler or sigwait taking it gets `SI_TIMER`, `si_timerid`, `si_overrun` and the sigevent's `si_value` (no sigevent: the timer's id), and `timer_getoverrun` answers that count. A signal made ignored, taken without its value, or (process-wide) no longer pending frees the timer to send again, so it never falls silent. Tested by muslsignals (`check_timer_overruns`). Left: following a wall-clock step needs the kernel to say when it steps (`src/sched/clock.c`; its own absolute `CLOCK_REALTIME` sleeps don't follow one either, abi/clock.h), and CPU-time timers need per-thread CPU-time deadlines in the kernel | musl | partly done |
| K242 | No shell or Unix tools for ported programs: `system`, `popen`, `posix_spawnp("echo")`, `execl("/bin/sh")` fail with ENOENT (libc-test: popen, spawn, execle-env). Phase 3 may port one **Done in part (22 December 2026):** `/bin/sh` is kosh: the musl layer's spawn (`shell_path`, user/musl/overlay/src/kovalen/process.c) starts the exact path `/bin/sh` as `/bin/kosh` with the arguments as given, under the same spawn rules as any program (same account, same checks); `system`, `popen`, `execl("/bin/sh")` and `posix_spawnp("sh"/"echo")` work, and kosh's commands are programs in /bin. docs/MUSL.md 5.6b. Tests: `muslfiles` (KTEST `musl_files_pipes_sockets_and_spawn_work`) checks `system` (exit code, redirection, a missing program is 127, `&&`/`||`), `popen` reading and writing, `execle("/bin/sh")` with its own environment, `posix_spawnp` of `echo` and of `sh`; libc-test's `functional/spawn` passes now (taken off the expected failures; KTEST `musl_libc_test_has_no_unexpected_failures` passes). **Still open, needs the owner:** `functional/popen` (`read a ; test ... && kill -USR1`) and `regression/execle-env` (`[ ... ] || { ...; }`) use POSIX sh syntax that kosh does not have by the owner's decision (21 December 2026: no `[`/`test`, `read`, `{ }` groups): grow kosh, port a POSIX sh for ported programs, or keep them as expected failures **Owner (22 December 2026): as a mature system would.** Ported programs get a real POSIX `sh` (POSIX.1-2017 Shell Command Language: `[`/`test`, `read`, `{ }`, here-documents, functions, traps), as `/bin/sh`; `kosh` stays the people's shell with its small syntax. No maintained POSIX shell runs without `fork` (subshells, pipelines of built-ins and `$(...)` fork the shell itself; Kovalen has no fork by decision, K240), so `sh` is written for Kovalen's spawn model and shares `kosh`'s parts (a subshell is a new `sh` given the fragment). Checked against libc-test (`functional/popen`, `regression/execle-env`) and a POSIX conformance script set. Its own planned step, not a debt batch. | musl | partly done |
| K243 | No System V IPC (`msgget`, `semget`, `shmget`: ENOSYS; libc-test: ipc_msg, ipc_sem, ipc_shm): **a decided won't-do** (owner, musl Phase 2 review) - `shm_open` is the way. ~~No `/dev/shm`~~ **Done in musl Phase 3:** `/dev/shm`, a ramfs where files may be removed while open, so musl's `shm_open` works unchanged (docs/MUSL.md section 4.4); named semaphores still fail on `st_ino` (K236) | musl | accepted |
| K244 | ~~No `/dev/null`, `/dev/zero` or other device files~~ **Done in musl Phase 3:** a fixed device folder in the kernel (`src/fs/devfs.c`, `FILE_TYPE_DEVICE`) with `null`, `zero` and `shm`; libc-test's stat and syscall-sign-extend pass (docs/MUSL.md section 4.4) | musl | done |
| K245 | musl's event objects approximate Linux: ~~signalfd (nothing wakes a waiter when a blocked signal arrives) and an epoll inside a poll or epoll are looked at in 20 ms slices;~~ `EPOLLET` is reported level-triggered (more wake-ups); an epoll entry whose fd was closed or reused is dropped, where Linux keeps watching the open file while any duplicate lives (docs/MUSL.md section 5.6). **Done (the slices):** a poll or epoll holding a signalfd passes its set as `struct handle_wait_signals`' watch (K239's 4th argument of `SYS_HANDLE_WAIT`): a blocked signal of the set ends the wait at once without being taken; an epoll inside a poll or an epoll adds its members' wake-ups (handles, readiness pipes, signal sets, nested epolls, a few entries at a time) to the outer wait; poll.c looks at everything again after each wake-up, with a guard that falls back to slices if wake-ups twice lead to nothing. Tested by muslevents (poll on a signalfd woken by `kill` from another thread, `epoll_wait` on an epoll holding it woken by `pthread_kill`, poll on an epoll in an epoll woken by a pipe write, all with no timeout). Left: `EPOLLET` and dropped closed fds (true edges and open-file tracking need a kernel event object: an owner decision, docs/MUSL.md question 4), and an entry added to an epoll while someone waits on it is seen only at that wait's next wake-up; the console inside an epoll is still looked at in slices (K239) | musl | partly done |
| K246 | musl's `memfd_create` ~~is a file in `/dev/shm` removed at once: for a moment it can be seen there~~ **Done:** it is `SYS_FILE_OPEN("/dev/shm", FILE_UNNAMED \| FILE_READ \| FILE_WRITE)` (abi/file.h), a file the RAM file system makes with no name, created and opened in one step under its lock: never in the folder, owned by the caller, mode 0600, gone with its last open. Only where names of open files may go (`unnamed_files`; -EINVAL elsewhere), write and search on the folder needed; KTEST `dev_shm_makes_files_without_a_name`, muslevents. Left: its memory counts against `/dev/shm`'s ramfs, and file seals (`F_ADD_SEALS`, `F_GET_SEALS`) are EINVAL. Seals need the owner's decision: a seal the layer kept would bind only the program's own calls, so they mean new kernel rules (refused writes, resizes and writable shared mappings of that file, in the VFS and mm) for Linux programs that pass memfds; Kovalen's own shared memory (`SYS_SHM_CREATE`, `MEMORY_SHM_SIZE`) already gives a receiver a size it can trust | musl | partly done |
| K247 | The musl layer's small-mapping arena (`arena.c`): small anonymous mappings share 2 MiB chunks, so there is no guard page between them and a page touched after its `munmap` reads zeroes instead of faulting; each chunk is committed whole. Needed because the kernel keeps every mapping as its own region (no merging, a guard page after each) and allows 1024 per program. A kernel that merges neighbouring anonymous mappings would make it unnecessary (docs/MUSL.md section 9, question 2) **Owner's decision (25 December 2026):** option A (guard markers in the kernel's page tables through new MEMORY_ADVISE advice), as a task of its own later, with a fresh security review | musl | open |
| K248 | The musl benchmarks exist only under emulation (QEMU without KVM); re-measure on the Legion. Under emulation musl's large `memcpy` from a misaligned source is 4x slower than `user/lib`'s (`rep movsq` against SSE loops) and thread start + join costs 1.3-3x (docs/MUSL.md section 8.2) | musl | open |
| K249 | musl's POSIX timers (and timerfd) share one helper thread per program, 32 slots, woken by a futex with a nanosecond deadline: approved for now; revisit if video playback needs many precise timers (a kernel timer object) | musl | open |
| K330 | Under QEMU 8.2 with `-cpu max` (TCG, no KVM) dav1d's AVX2 `intra_pred_z2_w4_8bpc` gives wrong pixels (dav1d's checkasm, run in Kovalen on 1 CPU, fails that one function; SSSE3 passes) and avtest twice ended with a page fault in it (`vpgatherdq` 2 GiB below the stack), so `TEST_CPU=max` shows one wrong AV1 picture. The build machine's AVX2/AVX-512 runs agree and a plain gather test passes in Kovalen: QEMU's emulation, not Kovalen. Confirm on the Legion: `avtest --verify` on the clips (`build/video-clips/clips`, copied to a stick) (docs/MUSL.md section 8.5) | Video | open |
| K331 | avtest links FFmpeg (LGPL 2.1+) and dav1d statically: the ISO carries their notices, a source note with the exact tarballs and SHA-256s, and relinking steps, but not the sources. An ISO given to anyone else must come with `ffmpeg-9.1.tar.xz` and `dav1d-1.5.5.tar.xz` beside it (or a written offer); the build cannot do that for the owner | Video, licences | later (owner) **For the stick, settled by K332 (December 2026):** neither ISO given to anyone carries FFmpeg now (avtest is on the test ISO only); video.kapp carries the notices, SOURCE.txt and relinking steps, and the FFmpeg and dav1d tarballs still go beside a video.kapp given away |
| K332 | avtest (15.2 MB) is a boot module on both ISOs, read into memory at every boot; the media player should be an app loaded from the disk (`.kapp`), and avtest could then leave the stick's ISO | Video | **Done (December 2026):** the Video Player is video.kapp (Kovalen-apps), so avtest left `MUSL_SHIPPED`: it is on the test ISO only (`avtest_test.c` runs it there as before) and the stick no longer carries FFmpeg or dav1d. `kovalen.iso` went from about 47 MB to 32 MB, and 15 MB less is read into memory at every boot. The licence index keeps FFmpeg and dav1d as "not on the stick" entries pointing at the notices video.kapp installs (`/InstalledApps/video/licenses/`), like TinyCC; `tools/make_licenses.sh` now also removes a text it no longer makes. Checked: `licenses_check.py` (15 parts), the KTESTs licenses_index and avtest |
| K333 | Not checked to the bit: the `dvdsub` and `pgssub` decoders (the build machine's ffmpeg cannot make bitmap subtitles, so no clip), and float sound decoders (AAC, AC-3, E-AC-3, DTS, Opus, Vorbis, WMA v2), which round differently with each SIMD level and, for one WMA v2 frame, between musl's libm and glibc's: compared within rounding (same frames, sums within one per sample) **dvdsub/pgssub part done (22 December 2026, K340):** clips made from a hand-built PGS stream, checked to the bit by avtest; the float sound part stays. | Video | open |
| K250 | ~~Kondensar syncs once at the end of an extraction, not per file (a whole-volume sync per file would make a 10 000-file extraction crawl): a power cut during one can leave files just extracted short or empty under their names, and an overwritten file unreadable. A per-file `SYS_FILE_SYNC` (fsync) would let each file be whole or absent at the price of one sync each~~ **Done (December 2026):** `SYS_FILE_SYNC` (91, `file_sync(handle)` in kovalen.h; `vfs_file_sync`): one open file's or folder's mapped pages, data and what describes it on the disk, through a new `fsync` driver call - FAT: its FAT window and the block cache, without FSInfo; exFAT: the block cache, VolumeDirty left set (no two extra synced writes per file); ext4: the journal commit; RAM and read-only volumes: nothing. Any handle to the file; -EBADF for a pipe. Kondensar's extraction syncs each `.kzpart-N` file before its rename, and an old file moved aside on FAT/exFAT is deleted only after the folder is synced (`kzp_file_sync`, `kzp_sync_folder`; the host build fsyncs under `KZ_HOST_SYNC`); the sync at the end stays. musl's `fsync` and `fdatasync` use it, `syncfs` syncs the descriptor's file system. KTEST `safe_save_kondensar_extract_survives_power_cuts` (5 files over old ones and one new, FAT32, exFAT and ext4, 32 cuts each: every name whole old or whole new, the new one whole or absent); `filetest` and `muslfiles` check the call; `safe_save_kondensar_sync_cost` times the per-file syncs | Safe saving, step 2 | done |
| K251 | ~~The power-cut KTESTs cover Kondensar, Paint and Photos; Notepad, Music, Search, settings, calendar, securityk, the firewall's and the time zone's files got the same fixes by reading, checked by their own tests but not under power cuts. Their save code is not reachable from a KTEST without a mode like `--selftest save`~~ **Done (December 2026):** `--selftest save PATH N` in Notepad, Music, Search, the calendar and securityk (Paint and Photos had it), `settingstest save FOLDER N`, and the kernel's `firewall_store_write` and `clock_zone_write`: each saver's own save code, N choosing new content. KTESTs `safe_save_{notepad,music,search,settings,calendar,securityk,firewall,time_zone}_survives_power_cuts`, and Paint and Photos now on ext4 too: FAT32, exFAT and ext4, 32 even cuts plus cuts closing in on the write that changes the name; every time the whole old file or the whole new one | Safe saving, step 2 | done |
| K252 | ~~Savers on FAT and exFAT still rename twice (the old file aside, the new one in its place): a cut between the two writes of the directory can leave the name missing with the old file under its aside name, which only some savers' loaders recover (settings, calendar, Music, Search, securityk via the kernel). The power-cut tests found no such cut (their small folders keep both entries in one sector); step 1's `file_replace` closes it~~ **Done (December 2026):** `file_replace` (`SYS_FILE_REPLACE`, 92; `docs/SAFE_SAVING.md`): FAT rewrites the old name's entry in one sector write, exFAT the set's file and stream entries (new sets never start at a sector's last slot), ext4 one journal transaction; the savers use it through `user/lib/safesave.c` or `vfs_save_atomic` and no longer move the old file aside (Kondensar only on -ENOSYS). KTESTs `safe_save_replace_rules`, `safe_save_exfat_split_set_survives_power_cuts` and every saver's power-cut test | Safe saving, step 1 | done |
| K320 | ~~exFAT `file_replace` over an entry set made by another system whose file and stream entries lie in two sectors writes a new set, then deletes the old one: a power cut between the two leaves the name twice in the folder (both whole, the first one opens). `disk check` doesn't merge or report duplicate names~~ **Done:** the split set is first moved UNCHANGED (an exact copy where its head fits one sector, barrier, the original deleted, barrier), then the copy's head is rewritten in one sector write as for any set. A cut between copy and delete leaves the same set twice, byte for byte (both the old file, the same clusters); the volume is dirty, so it mounts read-only, and `disk check` (fsck_dir: a per-folder table keyed by name hash and checksum, candidates compared byte for byte) reports `duplicate_sets` and the repair drops the second copy without touching the clusters. Tested by `safe_save_exfat_split_set_cut_at_every_write` (a cut after every write request: old or new whole each time, then the check repairs to zero problems with the name once). Two DIFFERENT sets with one name (another system's damage) are still not detected After the review: the check's table of sets grows with the sets met (at most 16,384 per folder, 8 compares per key), not from the folder's size a hostile disk chooses (KTEST exfat_fsck_set_table_grows_with_the_folder). | Safe saving, step 1 | fixed |
| K321 | musl's `rename` over an existing file is still `SYS_RENAME` (EEXIST on FAT, exFAT and the RAM file system, where Linux replaces): it should use `file_replace` for a file target | musl, Safe saving | **Done (December 2026):** the musl layer's `__kv_renameat` (`user/musl/overlay/src/kovalen/file.c`) still tries `SYS_RENAME` first (ext4 replaces by itself); on EEXIST it looks at both names unfollowed: a file over a file goes through `SYS_FILE_REPLACE` (one step a power cut can't leave half done), a file over a folder EISDIR, a folder over a file ENOTDIR; folder over folder and a link on either side stay EEXIST. renameat/renameat2 follow; RENAME_NOREPLACE is now kept (EEXIST if the name is there, checked first), other flags EINVAL. Test: `muslfiles rename DIR` (file over file, the same name, the folder errors, renameat, renameat2 with and without RENAME_NOREPLACE), run by KTEST `musl_rename_replaces_an_existing_file` on the RAM file system and on FAT32 and exFAT RAM disks; the plain `muslfiles` run covers /tmp too |
| K253 | **Legion, Helium-513 (System Monitor report, 25 min up, on battery):** 25.8 W drawn from the battery while the processor package draws 2.8 W (cores 0.4 W, memory 0.76 W) - about 22 W go elsewhere. The two known parts: the backlight stays at 100 % (`_BQC`; the firmware's own level on battery is 50, Kovalen never writes it) and the NVIDIA GPU (01:00.0, 10de:25e2) is never powered down (no driver, no runtime D3). Both are power-management work the owner put off for later (no backlight or GPU power writes until then) | Power | later (owner) |
| K254 | ~~About 800 inter-processor interrupts a second at idle on the Legion, nearly all TLB shootdowns (736/s now, 1052/s average, peaks of 15 572/s) - each wakes a sleeping processor out of C10. User-space shootdowns go only to the CPUs that have the space loaded; kernel-half changes (`shared` in `tlb_invalidate_range`) go to every CPU. Find which mappings change that often at idle (System Monitor's 1 s refresh? the window manager's shared buffers? kernel temporary mappings?) and batch them, map them once, or flush lazily on the next switch~~ **Done (December 2026):** measured first: every invalidation now names its cause and each CPU counts them (to others, interrupts, notes, forced), and `vmm_free`/`vmm_unmap_physical` record who called them - `cpus tlb` prints it (`src/arch/x86_64/tlb.c`, `tlb_stats.h`). Under QEMU (4 CPUs, desktop logged in, System Monitor open, idle) nearly all of them were kernel-half frees of large heap blocks: `sys_hwinfo`'s answer buffer (System Monitor, every second), ACPI's interpreter (`AcpiPsParseAml`, one block per method run: battery, thermal) and `sys_cpu_stats`; window buffers and temporary mappings played no part. Two changes: (1) **lazy CPUs** - a CPU asleep in its idle thread gets a note (a compare-and-swap on its own word) instead of an interrupt, and flushes its whole TLB first thing in the interrupt that wakes it; the word is cleared only after a flush covered every note, so no change can be missed (tlb.h "LAZY CPUS" has the argument); changes that free page tables and "leave this space" requests still interrupt every holder; boot option `lazytlb=off` restores the old way. (2) The kernel heap **keeps up to 12 freed large blocks** (16 pages each, 64 in all) mapped and poisoned for reuse: no unmap, no shootdown; a write after the free is still caught, `kheap_trim` gives them back. Batching was not needed (an unmap already sends one interrupt per 64 pages), and user-half shootdowns already went only to the CPUs that have the space loaded. **Under QEMU, desktop idle, 4 CPUs:** before 26 shootdown interrupts/s and 37 interrupts/s from other CPUs (1866 kernel frees in 210 s); with lazy CPUs alone 0-3 and 10-13; with both **0 shootdowns/s and 6 interrupts/s** (39 kernel frees in 210 s, nearly all at boot). KTESTs `tlb_idle_cpus_are_not_woken_by_kernel_unmaps` (a kernel free every 2 ms: 863 → 12 shootdown interrupts/s, 3.00 → 0.04 CPUs interrupted per change; checks a bound where idle CPUs really sleep - QEMU's MWAIT with several CPUs never does), `tlb_kernel_unmap_stress_with_readers_on_other_cpus` (400 rounds, readers awake and asleep: 0 stale reads), `kheap_freed_large_blocks_are_kept_poisoned_and_reused`. **The Legion confirms it at its next boot** (System Monitor's IPI and shootdown rates; `cpus tlb` for what is left) | Tickless | done |
| K255 | System Monitor's clock range starts at the lowest ratio (800 MHz), and a processor measured at 799 MHz (the counters' rounding) is reported "out of range": 130 events in ten minutes on the Legion, all false. Allow a measuring tolerance below the lowest ratio (as for the top) **Done (December 2026, 5d1eac4):** the range allows 25 MHz below the lowest ratio; no more false events. | sysmon | done |
| K256 | The Legion's touchpad is not a PS/2 device but I2C HID (the Serial bus controllers 00:15.0/00:15.1, no driver), so ps2mouse finds nothing and the touchpad does not work (a USB mouse does). System Monitor rates it "Attention"; on a machine with I2C controllers it should say "Info: the touchpad is probably on I2C, which Kovalen has no driver for yet". An I2C (Intel LPSS DesignWare) + HID-over-I2C driver is a later item **Eased (December 2026, 5d1eac4):** no PS/2 mouse is now an Info note pointing at I2C, not Attention; the I2C HID touchpad driver itself is still to do. **Message done (22 December 2026, wip/debt-app6):** System Monitor's diagnosis looks for Intel's serial-IO I2C controllers in the PCI list (Intel, class 0x0C/0x80, at device 0x15 or 0x19.0-1) and, when it finds them, says "The touchpad is probably on I2C" (Info) with how many and where ("00:15.0, 00:15.1"); without them it says no PS/2 mouse answers and a USB mouse works (Info). `sysmon --selftest` checks both, and that a UART at 0x1E or another vendor's function is not counted. Open: the I2C (DesignWare) + HID-over-I2C driver. | Drivers | open |
| K257 | System Monitor report: the Devices section shows the battery "43 %, charging" and the AC adapter "plugged in" while the Power section (same report) shows 32 %, discharging, charger not plugged in - the devices list is the one read when System Monitor started. Read it again for the report. Also: the "Clock:" line is cut ("measured against the)"); and the PROCHOT seen once at +11 min 57 s came at the moment the charger was unplugged (the processors' Notify 0x80/0x81 and the battery's 0x81 at the same second): the embedded controller asserts it for about a second while the power source changes - harmless, and the report could say so **Done (December 2026, 5d1eac4):** the Devices section takes the battery and charger from the same sample as Power, and the Clock line uses a short form of how the TSC rate was found. | sysmon | done |
| K258 | On a charger change the firmware notifies every processor object (\_SB.PR00-PR19, Notify 0x80 "performance capabilities" and 0x81 "C-states changed"); Kovalen ignores them, so the C-state table (`_CST`) read at boot stays in use on battery and `_PPC` limits are not followed. Re-read `_CST` (and `_PPC`) on those notifications **_CST done (22 December 2026, wip/debt-app6):** Notify 0x80/0x81 to a processor object found at boot (aml.c's notify handler hands them to cstate.c, acpi_cstate_notify) is folded into one piece of work per burst on the notify worker; 0x81 reads the same processor's `_CST` again (or, with none at boot, looks again), filters it and installs it when it differs. A `_CST` that fails or lists nothing usable keeps the table in force (logged). For that, cpu_idle's tables can now be installed any number of times: each processor says when it reads the table (a flag from loading `active` to copying its chosen state, interrupts off, never across a sleep) and an install waits for that, at most 10 ms (then refused and logged); cpu_idle_report reads under the install lock; a flood of installs logs 4 tables a second and a count. Tests: the test SSDT's \\_SB.KCPU got SETM/SETP (its `_CST` by mode: charger, battery, broken, nothing usable; `_PPC`; each notifies like firmware); KTEST cpupm_cst_is_read_again_when_the_firmware_says_so (every mode, a burst of 6, `_PPC` 2 then 0, restored after) and cpupm_idle_tables_can_be_installed_again_and_again (400 installs while 3 other processors sleep on them; empty and over-long tables refused). Ran: cpupm_ 16/16 on 4 CPUs; cpupm_, aml_, acpi_ 36/36 on 1 CPU; battery_, thermal_, dgpu_, smp_, tlb_, cpupm_ 59/59 on 4 CPUs (QEMU has no MWAIT: the tables there are `hlt` only; the Legion's C6/C10 change is the owner's check). **Open, `_PPC`:** 0x80 reads `_PPC` and logs it when it changes (the boot logs whether the processor has `_PPC`/`_PSS`), but does not follow it. Following it needs no other MSR (HWP's maximum in 0x774 would carry the cap, mapped from `_PSS`'s frequency), but the firmware usually loads `_PSS`/`_PPC` only when _OSC/_PDC announce P-state support (Intel's EST bits), which Kovalen does not, by design (cstate.h: nothing about P-states); announcing it changes what the firmware loads and does on the Legion: the owner decides. The boot log on the Legion says whether `_PPC` is there at all. **Owner (22 December 2026): not now.** Kovalen keeps announcing no P-state support: announcing it and getting `_PPC` wrong (or not following it) could leave the firmware believing it limited the processor for heat or a weak charger when it didn't. The clock stays with HWP; `_PPC` is only logged. Revisit only by the owner's choice, and then as its own step: follow `_PPC` through HWP's top speed (0x774), a boot option to turn it off, and tests on the Legion **Fresh review (22 December 2026):** `readers_gone` may spin up to INSTALL_WAIT_NS (10 ms) with interrupts off under install_lock, and the idle report takes install_lock irqsave too. Checked: true but harmless - the reading window is under 1 us with interrupts off and never spans a sleep, so the bound is reached only by a processor frozen in it (a host-descheduled vCPU, an SMI), and an install happens only when the firmware says the C-states changed (a charger change); the install then refuses rather than hang. No change. | Power | later (owner) |
| K259 | ~~The user's stick now carries programs built from others' code - musl, Lua (MIT), zlib's minigzip (zlib license), SQLite's shell (public domain, no notice needed), TinyCC in `tcc.kapp` (LGPL 2.1: its notice, and where its source is, must go with the app), as Kondensar already carries miniz (MIT) and the fonts their own licences - but not their licence texts: the README credits them, the stick does not. MIT asks for its notice in copies of the software. Put the notices on the stick (`/res/licenses`, built from the fetched tarballs' own files) and list them in Settings → About~~ **Done (December 2026):** the build puts every third-party part's licence text on the stick as `/res/licenses` (boot modules hashed like every /res file, 12 files and 13 with Wi-Fi firmware, the firmware licence moved there from `/boot/firmware`): `tools/make_licenses.sh` takes them from the fetched tarballs' own files (musl's `COPYRIGHT`, zlib's `LICENSE`, the notice at the end of Lua's `lua.h`, SQLite's blessing from `sqlite3.c`), Limine's and shim's downloads (`tools/fetch_shim.sh` now keeps Debian's copyright file, SHA-256 checked) and the files kept in the tree (ACPICA, miniz, the fonts), with versions read from the fetch scripts; nothing of them is committed. `INDEX.txt` lists each part (name, version, licence, what of the stick it is in, where its source comes from, its text). `tcc.kapp` carries `licenses/COPYING.txt` (LGPL 2.1), `SOURCE.txt` (the commit and SHA-256 of `tools/fetch_tcc.sh`, built unchanged, what is done to the objects) and musl's `COPYRIGHT`. Settings > About > "Third-party licences" lists the parts from the index and opens each text in Notepad. Tests: `make host-tests` runs `tests/host/licenses_check.py` (every part listed with all fields, each text there and holding its licence, no stray file, the kapp's notices), the KTEST `licenses_index_lists_every_part`, `settings --selftest` (the index parser, and the stick's index read back) and the TinyCC KTEST (the notices installed) | musl | done |
| K260 | ~~Desktop icons have no saved places: the grid is sorted by name (folders first) and fills columns from the top left; a dragged icon can't be put somewhere else on the wallpaper, and icons beyond one screen of grid are not shown (Files shows them, from its Desktop place). Save positions per name (in the user's desktop.conf) and arrange the rest around them~~ **Done (December 2026):** the icons stand in cells of a grid over the work area (`user/programs/desktop/places.c`, pure functions; icons.c draws and moves them). The desktop's own icons dragged onto the wallpaper itself - not onto a folder icon or a window - move there instead of being moved as files: the pressed one to the cell under where it was let go (the grab's offset kept), the other selected ones at the same offset, or the nearest free cell where that is taken or off the grid (`places_move`); Ctrl still copies, as in Windows. Then every shown icon's cell is saved by name in the person's `desktop.conf`, section `[icons]`: `p<FNV-1a hash of the name> = "COLUMN,ROW,NAME"` (setting keys can't hold every file name; a name that doesn't match its value's never takes the place), names gone from the folder pruned; at most 300 entries and about 24 KiB, so the shared file stays well under the library's 64 KiB (icons past that are arranged, not saved). Arranging (`places_arrange`): saved places first (on the grid and free; two names on one cell: the first in name order), the rest in the free cells in name order; once anything is saved, icons with no entry are saved where they land, so new icons fill the gaps around the placed ones and stay. A rename keeps the place (`places_rename`). The wallpaper's menu has **Sort by name** (forgets them all) and **Align to grid** (the gaps close up column by column, the order kept). More icons than cells: the bottom right cell says "N more / open in Files" and opens ~/Desktop in Files. A smaller work area (another screen, the other layout; checked each tick and before drawing) puts icons whose cells are off it into free cells without touching what is saved, until the person moves something. The arrow keys now go to the nearest icon that way, Shift and Home/End follow the reading order of the cells. `desktop.conf`'s defaults document `[icons]`; `icons_settings_changed` rereads them when the file changes. Tests: `desktop --selftest places` (KTEST `desktop_icon_places_are_arranged_and_saved`: sorted grid, saved places and the rest around them, collisions, off a smaller grid and back, "N more", moving one and several onto taken and off-grid cells, Align, and a desktop.conf written and read back - odd and 200-byte names, only-new, pruning, rename, forget, damaged entries, the 300 limit); KTEST `desktop_icons_dragged_on_the_wallpaper_stay_there` (a real desktop as ktuser: an icon dragged with the test's pointer to cell (3,1) is saved there and its file is not moved, the other icon's cell is saved; a new file, then the second icon moved a cell down: the new one takes the free (0,0) and is saved) | Desktop | done |
| K315 | ~~Seen while testing K260: a file made in ~/Desktop by another program (here the KTEST, through the VFS) was not noticed by the desktop's look at the folder's modification time every 2 s within 8 s, with the test's home on the FAT32 test disk - probably FAT not changing a folder's time when an entry is made in it~~ **Done (December 2026):** confirmed: FAT and exFAT never changed a folder's time when a name was made, removed or renamed in it (only the entry's own time, and exFAT's when the folder grew a cluster); ext4 and the RAM file system did. Both now do, as Windows does (`dir_changed` in fat.c and exfat.c: create, mkdir, unlink, rmdir, rename - both folders - and replace), through the folder's open node when it has one so an open copy can't write the old time back; best effort after the change itself (a failed write is the volume's). A second cause: FAT keeps even seconds, so a change within the same two seconds as the reading left the time as it was, and the desktop and Files only read again when the time equalled the second of the reading. Their shared check is now fileops' `folder_time_unsure` (read again while the folder's time is within 2 s of the reading, once that second is over). A FAT root still has no time (no entry): a folder watched there is only seen to change at its next reading. Tests: KTEST `a_folders_time_changes_with_its_entries_on_every_file_system` (RAM, FAT32, exFAT, ext4: create, mkdir, rename, unlink, rmdir, replace and a move between folders each change their folders' times; failed for every folder on fat32 before the fix); `desktop_icons_dragged_on_the_wallpaper_stay_there` now waits for the desktop to notice the new file by itself within 8 s, without the drop that used to make it read the folder again (failed before the FAT fix, with the desktop's new check alone too); `files --selftest` checks `folder_time_unsure`. Change notifications remain K164 | Desktop | done |
| K261 | ~~One copy or move into the desktop at a time: a second drop or paste onto the wallpaper while one runs is refused with a message ("still going on"); the wallpaper refuses drops meanwhile.~~ Files does its copies in the window itself (the status bar, Esc), one window at a time. A shared, system-wide queue of file jobs with one progress window (as Windows has) would serve Files and the desktop both. **The desktop's part done (December 2026):** drops and pastes into the desktop are jobs of `user/programs/desktop/jobs.c`, each on its own worker thread, up to 4 at once (`JOBS_AT_ONCE`) and the rest waiting in order - none is refused, and the wallpaper takes drops while copies run. Each job gets its own small progress box with Cancel after 0.6 s (a waiting one says how many wait before it, and Cancel takes it off the list without touching anything; a running one stops at its next file); the boxes stand a step apart (dialogs.c, 12 dialogs now), and each says at its end what went wrong. Two jobs copying the same name into one folder at the same moment can both pick the same free name "x (2)": the second then fails on it ("already exists"), nothing is overwritten. `desktop --selftest jobs` (KTEST `desktop_copies_run_four_at_once_and_the_rest_wait`): six one-file copies with the workers held - four run, two wait; one cancelled while waiting is handed back first and never ran, one cancelled while running copies nothing; the fifth starts only after one of the four has ended; each is handed back once; then a copy under a taken name ("f1 (2).txt") and a move. Still open: Files' own copies, and the shared service | Desktop | open |
| K262 | Drag and drop carries files only (paths): no text, pictures or other formats between programs, and no drag from the desktop's menus or the taskbar. The protocol has room for a format field; add text first (Notepad), with the same "only the person's drag, only to their own user's windows" rules. ~~No drop onto the Trash (Files' sidebar and the desktop refuse it; Delete does it)~~ **The Trash part done (December 2026):** Files' sidebar Trash place takes a drop of files - always "move to the Trash", whatever Ctrl and Shift say (it answers WM_DRAG_MOVE) - and moves them with `trash_put` exactly as Delete does (`trash_delete_paths`, run once the event is handled; stars dropped, the same status line and report). Refused while the pointer is over it, and again at the drop, in Delete's words: the folders right under / ("volumes"), the Trash itself or a folder holding it, items in the Trash already (`trash_put_problem`, which `trash_put` now uses too), a read-only volume or a folder that can't be changed (`folder_write_problem`), a source that is gone, a source that allows no move; one refused item refuses the drop. The rules are fileops' `trash_drop_problem` / `trash_drop_decide` (drop.c). The desktop has no Trash icon, so nothing changed there. `files --selftest` (`test_trash_drops`) and `desktop --selftest` check them; KTEST `desktop_trash_drop_and_rename_box_rules_hold` runs `desktop --selftest trash-rename` (a real drag from `wmtest dnd-source` onto Files' Trash place was not added: the test can't know where Files lays out its sidebar) | Desktop | open |
| K263 | ~~A drag of the desktop's icons, or out of Files, is refused for more than 256 paths or 16 KiB of them (WM_DRAG_PATHS_MAX / WM_DRAG_BYTES_MAX); Files says so and points at Cut and Paste. Lift the limits by sending the list as shared memory once the kernel can say how big a shared-memory handle is (no such call today: a short mapping would crash the desktop reading it)~~ **Done (December 2026):** the kernel says how big shared memory is: `SYS_MEMORY` op `MEMORY_SHM_SIZE` (5; abi/memory.h; an addition to app interface v1, the lock check passes) - the object's whole pages, what `SYS_SHM_MAP` maps, for any handle to it whatever its rights; -EBADF for no handle or one to something else (`shm_size()` in kovalen.h). A list over 256 paths or 16 KiB goes as `WM_DRAG_START_SHARED` (protocol message 23, the same struct) with the list in READ shared memory; the desktop (dnd.c) asks its size before mapping (nothing attached, not shared memory, or shorter than announced: -EINVAL), copies it out at once (the source keeps a writable handle) and checks the copy as before. New caps for any drag: `WM_DRAG_SHARED_PATHS_MAX` 65536 paths, `WM_DRAG_SHARED_BYTES_MAX` 8 MiB (the desktop's own icon drags too); small drags still go in pieces. Files' messages name the new limits. Tests: syscalltest (sizes 10000 -> 12288, a received read-only handle, closed/out-of-range handles, a port, a folder, a pipe, non-zero arguments); `desktop_drags_files_between_windows` gains a fifth drag of 1000 paths (27 KB) through the library, dropped and checked path by path in the target, and dnd-raw's shared refusals (none attached, a port, one page for 40000 bytes, over the caps, a badly formed list) with the desktop going on. Still: a program built before K263 sees a big drag without its paths (its library refuses lists over the old limits); each window a big drag enters gets its own copy (up to 8 MiB), and a drop target's first decision stats every path | Desktop | done |
| K264 | ~~Renaming an icon in place on the desktop takes names up to 127 bytes (the desktop's text box), and the box has no selection or mouse caret placement: typing at once replaces the name but keeps the extension, then it edits like a one-line field. Longer names: Files' Rename~~ **Done (December 2026):** the rename box is the shared one-line field: Notepad's field editing, lifted into the look library (`user/look/edit.h`, `edit.c`: UTF-8 caret, Shift and Ctrl+A selection, typing over the selection, Ctrl+C / X / V) on a buffer the caller owns, drawn by `look_field` and clicked through `look_field_offset`, so a click lands where the text is drawn. Names up to FILE_NAME_MAX - 1 (255) bytes; the name without its extension starts selected (a folder's whole name), so typing still replaces the name and keeps the extension; a click places the caret, Shift+click and a drag with the button held select; Enter and a click elsewhere keep the name, Esc doesn't. `desktop --selftest` checks a 200-byte name (its stem selected, typing over it, Shift+Left, Right, Ctrl+A, Backspace), a 255-byte one (no 256th byte), a folder, clicks and drags, and renames between 200-byte names on disk. Files, Notepad and Settings still keep copies of the field editing: K300 | Desktop | done |
| K300 | ~~Four copies of the one-line field's editing: `look/edit.c` (the desktop's rename box) and Files' `widgets.c`, Notepad's `widgets.c` (where it came from) and Settings' `widgets.c`, each with its own struct. Move the three apps onto `look/edit.h` (Files after the Install menu work touching it is merged); Notepad's and Files' fields keep FILE_PATH_MAX buffers~~ **Done (December 2026):** the three copies and their `struct text_field`s are gone: every field of Files (path bar, search, dialogs), Notepad (dialogs, Find, Replace) and Settings is a `struct look_edit` on a buffer the app owns (FILE_PATH_MAX for Files and Notepad, 72 bytes for Settings). look/edit gained what the apps needed: `LOOK_EDIT_ON(buffer)` for a static field that works without init, `look_edit_set` (a new text, keeping buffer, limit and flags), `LOOK_EDIT_ASCII` (Settings: printable ASCII typed or pasted, as before) and `LOOK_EDIT_SECRET` (passwords: drawn as dots by `look_field`'s new `LOOK_SECRET`, clicks land by dot through `look_field_offset_flags`, Ctrl+C / X don't copy); bytes the text gives up are zeroed. Files keeps its own drawing (sticky scroll) and places clicks with the new `look_text_offset`. What the apps gain from the shared editing: Files' fields Ctrl+C / X / V and Ctrl+A by layout letter; Settings' fields a caret that moves (Left / Right / Home / End, Delete), Shift and mouse selection, the clipboard, and AltGr characters (`@` on a German keyboard); a typed ASCII dead-key accent (`^`) is kept rather than dropped. Settings' fields still take their keys when nothing changes (Backspace when empty), so Home / End no longer switch the page while typing. `desktop --selftest` checks a static path-long field, `look_edit_set`, ASCII and UTF-8 typing, a password not cut, clicks on dots and `look_text_offset`; `settings --selftest` checks its field keys and `field_clear`'s wipe | Desktop | done |
| K275 | Console modes (K235) left approximate: echo and line editing happen as the program reads, so keys typed ahead show when they are read, not when typed; a Tab erases as one cell; termios's other control characters (VERASE, VINTR, VEOL...) and IXON, IEXTEN (Ctrl+V literal), ECHONL, NOFLSH are accepted but not honoured (TCGETS reports the fixed ones); a background program's TCSETS waits for the foreground instead of a SIGTTOU stop; and a Kovalen program started by a musl program in line mode inherits it and gets edited, echoed lines (its own readline echoes again). See docs/MUSL.md section 4.5 | K235 | accepted |
| K280 | ~~`signals_give_back_all_kernel_memory` fails now and then with `TEST_SMP=4 TEST_CPU=max`: signaltest's queue check sees SIGCHLD 3 times instead of 2 (2 of 6 runs; also with `lazytlb=off` and the heap's kept blocks switched off, so not K254's doing). Probably a child of an earlier step ending late into the blocked window~~ **Done (December 2026):** a kernel bug, not the test: signaltest waits for every child it starts. `process_exit` made the child a zombie and woke its waiters under the process lock, but sent the parent's SIGCHLD only after letting go of it. On another processor the parent could collect the child, return from the wait, go on to the next step, install the queue check's handler and block SIGCHLD - and only then did the last step's child (`segvtwice`) land its SIGCHLD, a third one. Now `signal_child_ended_locked` queues SIGCHLD in the same hold of the lock, before the state turns zombie (which `process_has_ended` reads without the lock) and before any waiter is woken; the same for the SIGCHLD to process 1 when it adopts children that have already ended. So a returned wait means that child's SIGCHLD is already pending (`abi/signal.h`). New KTEST `a_childs_sigchld_is_sent_before_a_wait_for_it_returns` (`signaltest reaporder 200`: 200 rounds of block, spawn, wait, unblock, with exactly one SIGCHLD expected as the unblock returns): on the old kernel with 4 CPUs it failed 3 of 3 runs (a late SIGCHLD in round 155, 69, 186). Fixed: it and `signals_give_back_all_kernel_memory` passed 10 of 10 each with `TEST_SMP=4 TEST_CPU=max`, and all 14 tests named `signal` (musl's and process 1's among them) passed with it on 1 CPU | K254 testing | done |
| K281 | ~~ACPI's temporary mappings are made and unmapped each time (`AcpiOsReadMemory`/`WriteMemory` per access, operation regions declared inside methods per call): each unmap is a kernel-half shootdown. Under QEMU they happen only at boot; if `cpus tlb` on the Legion shows `AcpiOsUnmapMemory` callers at idle, keep the last few mappings for reuse as the heap does (K254)~~ **Done (December 2026):** `acpi_os.c` keeps the last 8 mappings ACPICA gave back (each up to 4 pages, 16 in all) and hands one back to a request for exactly the same first physical page, page count and cache type - so an uncached mapping is never reused as cached or the reverse, and device registers stay uncached. When full, the least recently used half is unmapped in one batch; `acpi_os_release_kept_mappings()` unmaps all on demand; boot option `acpikeep=off` keeps none, as before ("MAPPINGS KEPT FOR REUSE"). Only ranges nobody else can get are kept: a mapping that touches free RAM, the bootloader's memory (the page allocator takes it), the kernel or the framebuffer is unmapped at once, as before. The callers of `AcpiOsUnmapMemory` were checked: the table manager (ACPI memory and the BIOS area, never given away), the deactivation of SystemMemory regions and `AcpiOsReadMemory`/`WriteMemory` (wherever the AML or a register block says: hence the check). `acpi` now counts mappings made, reused and unmapped. The test SSDT gets `KTST.MRD4`/`MWR4` (a dword of physical memory through a region declared inside the method). **Under QEMU, 4 CPUs, desktop logged in, System Monitor open, 270 s:** with the plain test SSDT ACPI unmaps only at boot - 39 unmaps before, 0 after (42 mappings made → 7 made and 35 reused; kernel-device invalidations 95 → 56); with a firmware-like SSDT whose battery `_BST` and both `_TMP`s read a register through a region declared inside the method (as laptop firmware does, polled by the kernel), **319 unmaps (about 1 a second; `cpus tlb`: 249 from `AcpiEvSystemMemoryRegionSetup`) and 375 kernel-device invalidations, 361 of them told to other CPUs, before - 0 unmaps and 56 invalidations (all at boot, none ACPI's) after**, 314 mappings reused, no `AcpiOsUnmapMemory` caller left in `cpus tlb`. KTESTs `acpi_methods_run_repeatedly_unmap_a_bounded_number_of_times` (200 rounds of 3 AML methods and an `AcpiOsReadMemory` on the RSDP, the RSDT and the HPET, 4 CPUs: 800 unmaps, 800 invalidations, 2248 shootdown interrupts sent before; 3 made, 797 reused, 0 unmapped, 0 invalidations kept; a page of RAM written and read through AML is still unmapped each time, 2 a round; every reading right, checks a bound of 8 unmaps) and `acpi_kept_mappings_keep_their_cache_type` (the HPET mapped uncached, given back and reused uncached; a request while it is held gets its own; RAM mapped write-back and never kept). **The Legion confirms it at its next boot** (`acpi` for the mappings made, reused and unmapped, `cpus tlb` for any `AcpiOsUnmapMemory` caller left; `acpikeep=off` to compare) | K254 | done |
| K335 | Video frames still cross the desktop twice: a `WM_FLAG_FLIP` window's frame is copied into the desktop's back buffer, then the changed part to the framebuffer (`SYS_DISPLAY_PRESENT`), 8 MB each at 1080p; and nothing waits for the vertical blank (the GOP framebuffer has no such signal), so a fast-moving picture can tear. A full-screen flip window could be copied straight to the framebuffer (one copy, no back buffer), and page flipping needs a display driver. Do it only if K336's numbers say the two copies are too slow | Desktop, video | open |
| K336 | The frame speed is measured only under QEMU without KVM (`muslframes`: 43-70 frames/s at 1264x734, 30-34 scaled to 1080p, the emulated copies dominating). Run `muslframes 10` on the Legion at 1920x1080 and record the numbers in docs/MUSL.md 8.2; 60 frames/s with a frame budget left is the goal | Desktop, video | done **Measured on the Legion (December 2026):** `muslframes 10` at 1904x1014 on its 120 Hz panel: plain 120.0 frames/s (draw 0.99 ms, present 0.93 ms, desktop 2.21 ms, of which 0.84 ms to the screen, worst 2.26 ms), flip 116.8 frames/s (draw 1.33 ms, present 0.01 ms, desktop 2.92 ms, to the screen 0.67 ms, worst 14.21 ms once), 0 missed; scaled to 1920x1080 at most 421 (plain) and 319 (flip) frames/s. The frame path is far from limiting video; one 14 ms flip frame to watch. |
| K340 | The Video Player shows only text subtitles (SRT, ASS/SSA without their styling, mov_text, WebVTT, and an `.srt` beside the file): bitmap ones (PGS in Blu-ray rips, VobSub from DVDs) are decoded by nothing yet, and the player says "Picture subtitles (PGS, DVD) are not shown yet." Drawing them means decoding `pgssub`/`dvdsub` to an AVSubtitle's paletted rectangles and blending them scaled over the picture (K333: no test clip for either) **Done (22 December 2026, wip/debt-app6; Kovalen-apps video/src/bitmap.c):** `pgssub`/`dvdsub` subtitles are copied out of FFmpeg's paletted rectangles (checked: on their canvas, at most 4096x4096, 8 rectangles and 4 Mi pixels a subtitle, the list 64 subtitles and 32 MiB), each ends the one before (PGS has no end; an open one stops after 30 s), and they are drawn on the picture where the disc puts them, scaled with it bilinearly (cached per subtitle and picture size, blended premultiplied). Bitmap tracks are chosen like text ones (default/forced). Tests: `video --selftest` builds a PGS display set by hand, decodes it, checks the rectangle, a cut-short stream, the clearing set, the list's timing and bounds, hostile rectangles, and the drawing at 2x and between black bars; tests/make-video-clips.py now builds a PGS stream by hand and makes `h264-aac-pgs.mkv` (copied) and `h264-aac-dvdsub.mkv` (encoded by the build machine's ffmpeg), checked by avtest's references and by the player (shown at 0.5 s, gone at 1.2 s). Ran: `make test-video` 2/2; the avtest KTESTs 2/2. Not done: a subtitle that began before a seek's target is not shown until the next one (as with text); a forced-only PGS flag (per object) is not looked at. On the Legion with a real Blu-ray/DVD rip: the owner's check. | Video | done |
| K341 | No shared open dialog: the Video Player's "Open..." (Ctrl+O) asks for a file's whole path in a text field. Files is the comfortable way (double-click a video, or right-click, Open with: Video Player). When the system gets a file picker, the player should use it **Done (22 December 2026, wip/debt-app6; Kovalen-apps video/):** "Open..." and Ctrl+O ask the system file chooser (TK5a, wm_choose: Open, starting in the open film's folder, offering mkv mp4 m4v mov avi webm ts m2ts mts mpg mpeg ogv flv); the answer opens the film. Without a desktop, or when the chooser can't be shown, the typed-path field stays, with the reason. `video --selftest` checks the request with the desktop's own check (wm_choose_fields_ok) and the start folder. Left as it is, on purpose: the player closes the chooser's read handle and opens the chosen path, since FFmpeg reads by path and the `.srt` beside the film is found by path (reading through the handle alone matters once apps from strangers lose path access: ROADMAP "Apps from strangers"). Not tested with keys in the chooser (the app runner can't type): the owner's check on the desktop. | Video, desktop | done |
| K342 | MPEG-1 video in a `.mpg` (program stream) is not found: the FFmpeg build has no `mpegvideo` demuxer, which the program-stream demuxer uses to probe a stream, so the video is taken for MP3 sound (avtest's reference for `mpeg1-mp2.mpg` says the same) and the player plays the sound alone. Adding `mpegvideo` to `ffmpeg.mk`'s demuxers fixes it; it rebuilds FFmpeg and changes that reference | Video | open **Done (December 2026):** `mpegvideo` added to the demuxers in `user/musl/ffmpeg.mk` (both FFmpeg builds now also rebuild when `ffmpeg.mk` changes); `mpeg1-mp2.mpg` decodes its 50 pictures and its sound, avtest's references and the player's tests agree. |
| K343 | The pointer stays visible over the picture in full screen: the window protocol has no way to hide it over a window. The controls hide after 2 s; the pointer should too | Desktop, video | **Done (December 2026):** a seventh pointer shape, `WM_CURSOR_NONE` (6), set with the existing WM_SET_CURSOR: no pointer over the window's contents, while the frame, other windows, the panel and the taskbar keep theirs (no new message; an older desktop shows the arrow for 6). The Video Player (Kovalen-apps) hides the pointer with its controls in full screen after 2 s still, and moving the mouse brings both back. Checked: gfxtest's pointer shapes (each draws inside its own rectangle, none draws nothing, an unknown shape is the arrow) and the video app's self-test |
| K344 | The Video Player (`/bin/video`, 15.5 MB stripped, 17.6 MB as linked: FFmpeg and dav1d inside) is a boot module like avtest, in memory at every boot; both ISOs grow by that much (`kovalen.iso` 58.2 MB with both). With K332 it should become an app loaded from the disk (`.kapp`) **Fixed:** the player moved to the Kovalen-apps repository (`video/`) and is installed as an app (`install video.kapp`, read from the disk when started); Kovalen gives apps built elsewhere its SDK (`make app-sdk`, docs/APPS-SDK.md) and runs their kernel tests (EXTRA_KTESTS, TEST_KAPPS) | Video | fixed |
| K345 | The Video Player is measured only under QEMU without KVM (1 processor, no AVX2): 1080p H.264 decoded at 14 pictures/s, 8.4 with scaling to 1280x800 and presenting (scaling 80 ms a picture). Run on the Legion `video --bench FILE` on a 1080p film (and `--scaler fast`, `--window`) and record the numbers in docs/MUSL.md 3.1; 25-60 pictures/s with time to spare is the goal. If scaling is too slow there, `fast` or `point` are the fall-backs (Settings: `video.conf`, `[video] scaler`) | Video | open |
| K346 | Small Video Player limits: in an MPEG transport or program stream (no index) a seek looks for the first key frame and starts up to 16 s earlier, so a stream whose key frames are further apart lands late; resume places are kept by the file's whole path (a moved or renamed film starts over); Files and Search take `.ts` for a video, so a TypeScript source opens in the player (which says it is not a video) instead of Notepad **Mostly done (22 December 2026, wip/debt-app6):** a `.ts` is a film only when its first bytes are an MPEG transport stream (three sync bytes 0x47 at the 188- or Blu-ray 192-byte stride, with a control byte among them: user/fileops/mpegts.c); otherwise it is text and opens in Notepad. Files (kind_for, only for `.ts`: no other file is read for its kind) and Search use the same test; `files --selftest` checks streams, a TypeScript file with 'G' at the stride, an empty and a missing one. The player (Kovalen-apps, video/src/resume.c) keeps a place under the file's size and a hash of its first and last 64 KiB, so a moved, renamed or copied film goes on where it stopped; old path entries still match and are replaced; `video --selftest` checks a rename, another file of the same size, a missing file and a folder. Open: the seek in a stream without an index (MPEG-TS/PS) still lands up to 16 s early and then late when key frames are further apart (it needs a search by key frame with the demuxer's byte position, FFmpeg's AVSEEK_FLAG_BYTE, measured on real broadcast recordings). | Video | open |
| K347 | HEVC films decoded at 1-4 pictures/s on the Legion, flooding `Could not find ref with POC` / `Error constructing the frame RPS`, then `avtest: out of memory`: every program was capped at 256 MiB of private memory (`PROCESS_MEMORY_LIMIT_PAGES`) and 1024 mappings, and FFmpeg's HEVC decoder with one frame thread per processor (13 on the 12-thread Legion) needs more for a 1080p 10-bit film - each refused picture becomes a missing reference for the frames after it. QEMU gave avtest 5 threads, under the cap. Ruled out on the way: NTFS reads (a 60 MB film in about 7000 fragments with an attribute list reads back byte for byte at four read sizes), SIMD code (`--cpuflags 0` failed the same), thread wake-ups (muslbench: 1 us futex ping-pong) | Kernel, video | done **Fixed (December 2026):** the limit is `process_memory_limit_pages()`, half the RAM between 256 MiB and 8 GiB (8 GiB on the Legion), mappings 8192; QEMU's tests keep 256 MiB (256 MB machine). `avtest --threads N` to vary the decoder's threads; `TEST_MEM` in tests/run-tests.sh (`TEST_SMP=12 TEST_MEM=2G` reproduces the Legion's thread count). **Seen on the Legion (owner, 22 December 2026, signed ISO 6fd92ef):** a 1080p 10-bit HEVC film (1920x1040 yuv420p10le, 23.976 pictures/s) plays; `video --bench` with 13 frame threads decodes 223 pictures/s (9.3x real time), decode + scale + present 275 pictures/s (11.5x), scaling 2.62 ms a picture, 82 frames/s presented; no reference or memory errors |
| K348 | The Video Player takes a failed read or allocation for the end of the film (engine.c `reader_main`: an error that is not EOF, repeated, ends the reading), so running out of memory looked like playback stopping by itself after a minute (an AVI on the Legion, before K347). It should say why it stopped ("out of memory", "the disk could not be read") instead of ending quietly | Video | **Done (December 2026, Kovalen-apps):** the Video Player says why a film stopped before its end. The engine records the reason (out of memory, the disk could not be read, the file is damaged past what FFmpeg skips, the video or sound could not be decoded) with a sentence, and `engine_stopped()` returns it. The reader now stops with a reason after READ_ERRORS_MAX failed reads in a row, at once on an I/O error or a failed allocation, and when a decoder reports ENOMEM or fails 48 packets in a row. A NULL packet no longer makes the reader exit and hang the player. A stopped film ends the reading the same way as a real end, so what is queued still plays. The window shows the reason at the top left until playback resumes, and keeps the resume position. A real end behaves as before, and a seek clears the reason and tries again. Tested by `video --selftest` section 7: faults made on purpose (`engine_options.fault`: read error, allocation failure, decoder failure) on a WAV tone the test writes and on h264-aac-movtext.mp4 each report the right reason, and the real end reports none |
| K349 | Full screen in the Video Player showed only black on the Legion (1920x1080) while an AVI played; likely K347 too (the full-screen picture's buffers refused under the 256 MiB cap), and `video --bench`'s second pass, in full screen, stopped after 2 pictures in 0.02 s the same way. To check on the Legion once K347 is there; if it stays black, look at the full-screen path at the screen's own size (QEMU's tests use 1280x800). **Confirmed fixed on the Legion (10 December 2026, Helium-608, 15b621f, the player as video.kapp):** a double click on a playing film goes to full screen and the picture shows perfectly; it was K347's memory cap. The same boot played two AVIs and an MKV at once, each in its own window, at 11% of the processor spread over all 12 threads and 3% of the memory, for over 15 minutes | Video, desktop | fixed (K347) |
| K350 | Apps from other repositories needed a contract and a way to be tested that does not tie them to the kernel. **Done:** the app interface is versioned - v1 frozen in `src/abi/interface/v1.lock` (1,717 numbers, sizes and offsets read by the compiler; checked at every kernel build: additions only), `KOVALEN_NOTE_ABI_MIN`..`KOVALEN_NOTE_ABI` run, `requires` in app.conf checked by the installer against the program's Kovalen mark; apps are tested by their own `selftest` line, run installed on the desktop by a generic runner (`src/proc/app_selftest_test.c`) with a screen probe - no app code in Kovalen (docs/APPS-SDK.md sections 1 and 3) | Apps | fixed |
| K351 | Which build a machine runs was not plain: a stick flashed with an older build looked like a Wi-Fi bug (firmware missing) until the owner noticed. **Done:** the build is stamped with its commit (`tools/build_commit.sh`: the short hash, `+` after it when built with uncommitted changes) next to the kernel's name and build date. The login screen (above Restart / Shut down) and the lock screen show it in their bottom right corner, the way Windows shows its build in test mode: "Kovalen · Release" (or Development), "Kernel Helium-608", "Build 15b621f · 10 Dec 2026, 14:18 UTC" (`user/programs/login/version.c`, text from `src/lib/version_text.c`). The boot log's first line says the same ("Kovalen release, kernel Helium-608, commit 15b621f, built ..."), `info` and Settings > About show the commit, and `HWINFO_SYSTEM` version 5 carries it (`build_commit`). KTEST `version_text_lines_as_the_login_screen_shows_them`; tests/secure-screen-test.sh photographs the login and lock screens and checks the corner (`tests/host/version_corner_check.py`) and the boot log's first line | owner, Legion wrong-stick boot | done |
| K352 | The login screen's card covered the Kovalen logo in Glass Waves (it is in the picture, a quarter of the way down), and it showed faintly through the card. **Done:** the login screen has its own picture, `res/login.png` - Glass Waves with the logo moved up above the card, the sky behind it rebuilt (`tools/make_login_wallpaper.py`, run on res/wallpaper.png); the desktop and the lock screen keep Glass Waves, and Settings > Wallpaper does not offer it. Approved by the owner from a preview | owner | done |
| K353 | TinyCC (`tcc.kapp`) was built by Kovalen's own make rules (user/musl/musl.mk, tools/fetch_tcc.sh, apps/tcc/) although nothing of the OS uses it: it is not on the stick, and like the Video Player it is an app a user installs | Apps | **Done (December 2026):** TinyCC moved to Kovalen-apps (`tcc/`: its fetch script, Kovalen's start code and SOURCE.txt, built with `make app-sdk`'s musl, a self-test that compiles a C file). Kovalen keeps the KTEST tcc_installed_as_an_app_compiles_c_on_kovalen (exec policy on compiled programs, W^X refusing `tcc -run`), which now looks in Kovalen/extapps and runs when Kovalen-apps' `make test-tcc` brings the kapp; the licence index keeps TinyCC as a "not on the stick" entry, like FFmpeg; `licenses_check.py` no longer reads a tcc.kapp |
| K354 | `wifi_sim_ap_load_keeps_rounds_short_and_beacons_in` failed once in a full `make test` (11 December 2026): the longest Wi-Fi round under the burst took 277 ms against its limit of 20 frames' decryption + 50 ms (about 270 ms); three runs alone and the next full run gave 170-185 ms. A timing limit measured in QEMU without KVM, where the host's load stretches a round. Make it robust without hiding a real slowdown: compare rounds with the measured per-frame cost and the host's own pace (e.g. count frames handled per round, or repeat the burst and take the best round) | full test, 11 December 2026 | fixed (G7): the cause is the emulated processor's pace changing with host load (the same 16 decryptions took 194 then 292 ms); the test counts frames per round exactly and judges each round against the CCMP time measured in it; 3/3 under a load script |
| K355 | Kernel blocks (`vmm_alloc`/`vmm_free`: thread stacks, large heap blocks) don't scale across processors: every free unmaps at once and interrupts every other processor for its TLB. Measured (`mm.parallel/kernel_block_*`, QEMU without KVM, 4 CPUs): 280 000 a second from one thread, 17 000 from four together. Linux frees such areas lazily and flushes in batches (vmalloc's lazy purge); the kept large heap blocks (K254) already avoid most of it for the heap. Measure on the Legion first. **Fixed (debt pass after G4):** `vmm_free` marks a block's entries deferred (frame kept, not present) and invalidates only its own CPU's TLB; one purge per 64 blocks or 768 pages does a single shootdown, then frees frames and tables and reuses the addresses (vmm.c, "DEFERRED FREES"; Linux's lazy vmalloc purge does the same). Blocks over 256 pages and device unmaps stay immediate. Running out of address space or pages forces a purge (`vmm_alloc`, `vmm_map_physical`, `pmm_set_deferred_flush`); deferred frames count as free (`pmm_get_stats` `deferred_pages`). `mm.parallel/kernel_block_4_threads` 14.3k -> 132.1k ops/s, 2 threads 54.8k -> 222.9k (QEMU, 4 CPUs); 4 better, 0 worse, 33 same. Still to measure on the Legion | G1 benchmarks, December 2026 | fixed |
| K356 | The kernel heap and the page allocator each have one lock: from one thread to four, 64-byte allocations went from 1.16 to 0.73 million a second and single pages from 4.6 to 2.2 million (QEMU, 4 CPUs). Per-CPU caches (as Linux's SLUB and per-CPU page lists) would remove most of it. The outside review of src/mm (December 2026) asked for them; the owner's decision: measure on the Legion before changing the design. The poison checks stay on in every build. **Fixed (debt pass after G4):** per-CPU caches. Pages: 64 single pages a CPU, batches of 32; a second bitmap (`cached_map`, atomics only) marks a cached page so a double free is still caught on any CPU. Heap: per class up to 8 KiB of free slots (at most 32); a cached slot keeps `requested[]`=0 and is poisoned whole; `kfree` swaps `requested[]` atomically. Cached pages count as free, cached blocks as not live; both consistency checks walk every cache; running out empties every CPU's cache before an allocation fails. QEMU, 4 CPUs, 5+5 boots: kmalloc(64) from 4 threads 0.75 -> 4.59 M/s, pages from 4 threads 1.52 -> 6.56 M/s; 4 better, 0 worse, 33 same. Multi-page runs had higher medians (judged same): watch on the Legion. KTESTs `mm_cpu_cache_*` | G1 benchmarks, outside review | fixed |
| K357 | The page allocator is a bitmap, not a buddy allocator, and has no zones: a DMA_32BIT buffer relies on low memory being handed out first (dma.c checks and refuses otherwise). A run of pages is searched word by word with interrupts off: in 32 MiB of single-page holes, a 256-page search took 45 us typically and up to 130 us (QEMU; `mm.pmm/run_256_search_fragmented`). Runs are rare at run time (DMA set-up, symbol tables). The outside review asked for a buddy allocator; decided with the owner: only if measurements show the need | G1, outside review | when measured to matter |
| K358 | No quarantine mode in the heap (freed blocks held back from reuse for a while, to catch late use-after-free): asked for by the outside review as an optional debugging mode. Poisoning and its checks at every reuse stay on | outside review (G1) | later |
| K359 | `dma_alloc_coherent(NULL, ...)` (no device: the tests' pretend hardware) is a rule in dma.h, not enforced: a driver passing NULL by mistake gets memory no IOMMU mapping covers, so its device's DMA is refused when the IOMMU is on - safe, but found only by testing behind the IOMMU (`make test-iommu`). **Fixed (debt pass after G4):** a NULL device in `dma_alloc_coherent` / `dma_map_phys` is refused outside the kernel tests and benchmarks (`ktest_is_running`), with a log line naming the caller; every caller checked (only tests, `mm_bench` and the test-only `ahci_release_fake_port` pass NULL). KTEST in dma_test.c | G1 | fixed |
| K360 | `tickless_wakeup_from_another_cpu_is_quick` fails about 1 run in 10 with 4 CPUs under QEMU without KVM: it counts only rounds where the waiter is parked on another tickless CPU, and sometimes fewer than 3 of its 45 attempts qualify (measured December 2026: 8 of 10 runs passed before the G2 changes, 9 of 10 after). A test of timing on an emulator, like K354; make it place the waiter (a way to pin a kernel thread to a CPU) or accept fewer rounds. **Fixed (debt pass after G4):** cause measured: a woken thread goes back to its last CPU when idle, so a waiter that once landed on CPU 0 (always ticking) stayed there (43 of 45 attempts in one failing run). After a round that can't count, the waiter starts its successor (which starts on an idle CPU) and ends; up to 120 rounds or 40 s, judged on counted rounds only, checks unchanged. 30/30 on 4 CPUs (was 3 of 15 failing); still fails with the wake-up IPI removed (3/3) | G2 | fixed |
| K361 | Spinlocks are test-and-set: no order among waiters, so under heavy contention one CPU can be passed over again and again (measured: 1 thread 15 million lock-unlock pairs a second, 4 threads 8 million together, QEMU). The outside review of src/sync proposed a ticket lock; but a ticket lock stalls everyone when the next ticket's virtual CPU is not running (VMware, QEMU), which is why Linux moved to queued locks. An experiment with numbers from the Legion and from a virtual machine, not a change on principle | outside review (G2) | measured experiment |
| K362 | No contention statistics per lock (acquisitions, contended ones, longest wait) and no lock-order checker ("lockdep": record which lock is taken while holding which, report a cycle before it deadlocks). Both proposed by the outside review of src/sync. Counters must cost nothing on the uncontended path and must not grow every structure that embeds a spinlock (a table by lock name, filled only on the slow path); the checker belongs behind a development build option | outside review (G2) | later |
| K363 | Futexes: 64 hash buckets for every program, two buckets per cache line (false sharing between CPUs using different futexes), buckets set up on first use. The outside review asked for one bucket per cache line and more buckets; both need the futex benchmark with real programs (G4) before and after. **Fixed (debt pass after G4):** 256 buckets, one per 64-byte cache line (checked at compile time), top 8 bits of the hash, lazy set-up kept. `sched.futex wake_nobody_4_threads` 10.9M -> 17.7M ops/s; `futex_wake_200_sleepers` same within noise. New `futexmany` test checks exact wake counts with shared buckets. 256 chosen by reasoning (2048 threads: 8 a bucket at worst), not measured against other sizes | outside review (G2) | fixed |
| K364 | No "sync wake-up": a thread that wakes another and then waits at once (a request and its answer between two threads, a pipe) sends the woken thread to its previous CPU, which must leave its idle sleep (an IPI), instead of running it where the waker is about to stop. Measured (G2, QEMU, 5 boots each, alternated): once CPU 0 was really woken (the G2 fix), wake-to-run took 38 us instead of 23 us and 2 pairs of round trips ran 41 % slower - before, CPU 0 was never told and the waker's own CPU stole the thread by chance. Linux passes a "sync" hint with such wake-ups (WF_SYNC) and prefers the waker's CPU. Measure on the Legion, where leaving a C-state costs differently from QEMU | G2 benchmarks | **Done (G2, second pass):** `wait_queue_wake_one_sync` queues the woken thread on the waker's CPU; measured in sched.switch: a round trip between two threads 97 -> 3 us, wake-to-run 42 -> 1.2 us (QEMU, 5 boots). Callers adopt it where the pattern is (ports, pipes: G4) |
| K365 | `wifi_sim_ap_netk_ending_mid_handshake_is_not_a_wrong_password` fails 1 run in 10 (4 CPUs, QEMU; measured December 2026 the same before G2, after its first pass and after its second): when netk is killed in the middle of a handshake, the station sometimes reports "wrong password" instead of a time-out - the very thing the test guards against. A race in the station's handshake state against the service's end, not a timing limit | G2 full test run | G7 |
| K366 | Resource groups (`src/sched/rgroup.h`, December 2026: a memory limit and a CPU cap over a set of processes, docs/AI.md Stage 1) had no system call - done in G4: PROCESS_RGROUP_CREATE / _LIMITS / _STATS / _SPAWN / _KILL (abi/process.h, a handle per group, tested by syscalltest); still left: initk's service files can't name a group (G10); the Task Manager doesn't show groups (toolkit). Also left: an I/O share per group, and a cap that follows the power profile (battery saver) | resource groups | G4, G10, toolkit |
| K368 | While the firmware is asked about Secure Boot (src/boot/efi_vars.c), its runtime CODE regions - and runtime regions of types whose use isn't known - are mapped writable and executable, as before G3: real firmware writes inside its code regions, and what the Legion's firmware does there is not known. The descriptors' EFI_MEMORY_RO / EFI_MEMORY_XP attributes and the UEFI memory attributes table (EFI_MEMORY_ATTRIBUTES_TABLE, UEFI 2.6+) could map code read-only and executable and the rest NX; needs the table read through Limine (or the configuration table) and a check on the owner's Legion laptop that GetVariable still answers | G3 (boot) | when Secure Boot work resumes; needs the Legion |
| K369 | `tools/fuzz/net/fuzz.mk` declares `.SECONDARY:` with a list of its objects; GNU make then treats only those as secondary, not every file as the GNUmakefile's bare `.SECONDARY:` asks, so every build deletes intermediate files (build/user/bin/*, build/user/programs/*.o: the "rm build/user/bin/beep ..." line at the end of a build) and relinks them the next time. **Fixed (debt pass after G4):** a bare `.SECONDARY:`; a second `make` rebuilds nothing | G3 (boot), seen while building | fixed |
| K370 | `watchdog_notices_a_hard_lockup_and_finds_where` failed once in a full run (4 CPUs, QEMU, December 2026; the rerun and later runs passed): the NMI found the locked-up CPU in `post_and_wait` (waiting for a TLB shootdown) instead of the test's own loop. The test makes a CPU spin with interrupts off; a shootdown asked of it meanwhile is waited for by another CPU, which the hard-lockup NMI may then catch. Make the test tell the two apart, or keep shootdowns off the spinning CPU. **Fixed (debt pass after G4):** the spin with interrupts off did not answer other CPUs' TLB shootdowns: a real hang, and a third CPU waiting on the page-table lock could panic. The spin now answers them by polling (`smp_service_requests`). The test checks its own CPU's report, retries up to 3 times, and lifts the 10-a-minute log limit while it runs (repeats had matched an old event). Forced shootdown 6/6, 30 repeats passed | G3 full run | fixed |
| K371 | A boot or a kernel that hangs with interrupts off, or the watchdog thread itself stuck, is caught by nothing: boot stages are acted on (G3: contained device stages, a release's answer to a hung stage) only from the watchdog thread, which needs the scheduler and the timer. The chipset's TCO hardware watchdog (Intel PCH, the Legion's Comet Lake PCH-H) resets the machine when not fed: armed early in the boot with a long period, fed by the watchdog thread, the reset recorded so the next boot says why (and a boot option to keep it off). Agreed with the owner as option 3A of the boot watchdog | G3 (kernel.c), agreed | **Done in code (G6):** an HPET comparator's NMI every second checks every CPU, the watchdog thread and the boot stage; a release resets after 60 s; `nmiwd=off`; the TCO is probed read-only (arming it needs no new MSR, but stays for after the Legion's report); K390 for the rest. Needs the Legion |
| K372 | A shared file mapping whose write-back fails keeps its changed pages in the file's cache, retried by every sync, and the next MEMORY_SYNC or file sync reports -EIO (G4) - but when the file's last user is gone the cache is destroyed and pages that still can't be written are logged as lost. Keep such a cache (bounded, oldest first; refused unmount says so) until the disk takes them, and report at close too | G4 (abi review: unmap failure semantics) | **Resolved in G5:** page_cache_put keeps such a cache on a kept list (32 MiB system-wide, oldest dropped first, loudly), retried by every sync, -EIO from file sync and MEMORY_SYNC, its volume stays mounted (unmount -EBUSY, logged); dropped with file, KiB and reason only past the budget, at unplug or at power-off. KTESTs in src/fs/vfs_test.c |
| K373 | A process's mappings are a linear list (up to 8192): every page fault, overlap check and free-range search walks it (`process_memory.c`). A program that maps a lot (musl's malloc) pays O(n) per fault. A sorted array or a tree, measured first (proc.syscall map_touch_unmap, a many-mappings benchmark). **Fixed (debt pass after G4):** regions are also in an AVL tree keyed by start, links inside each region (no allocation, can't fail), with the largest free gap per subtree (`proc/region_tree.c`). Faults, overlap checks and the free-range search are O(log n); range operations start at the first region they touch; a whole-mapping unmap looks only inside its original range. `fault_advise_1000_maps` 72.8k -> 12.8k ns, `map_touch_unmap_1000_maps` 64.2k -> 20.2k ns. A region now takes a 256-byte slab slot (at most 2 MiB a process). Also fixed: unmapping whole regions no longer fails with -ENOMEM at the region cap | G4 review | fixed |
| K374 | `mm_stress_four_threads_take_and_give_back_every_kind_of_memory` failed once in 20 (4 CPUs, QEMU): 3 heap blocks more live after the test than before - something in the background allocated meanwhile (the test compares whole-kernel counts). See the G4 line for the A/B against the kernel before G4. **Cause found (debt pass after G4):** background AML, mostly "acpi thermal" (its 2 s poll, up to +3 live blocks), running across the stress window; also "acpi power", "firewall", "disk flusher". Both readings are now taken at rest (two readings agree before; up to 2 s to return after); leak checks unchanged. Why it began with G4 is not proven (85 runs without a failure) | G4 test runs | fixed |
| K375 | `finished_processes_give_back_all_their_memory` ended 1-3 heap blocks up (1 CPU, about 1 run in 2). **Cause found:** a new allocation record for leak tests (`mm/kheap_track.h`: while on, kmalloc records each block with its callers; off it is one branch) named it: a block cache record from `flusher_main -> vfs_sync_all -> fat_sync -> fsinfo_write -> block_read -> new_block`. The workload's crash reports go to the kernel log, the log keeper writes it to the FAT system disk, and the next sync reads FSInfo into the block cache, where it stays. Not a leak: the cache is bounded (max_blocks, hard cap 2x). `mm/leakcheck` now reads the cache's block count with its other counts (`disk_cache_blocks`, item 9) and offers the counts without it (`mem_settle_like_apart_from_disk_cache`) for tests without disk work of their own; the plain counts still include it. The process test uses them and prints the record's report on a mismatch. KTESTs `kheap_track_*`. Repro 6/6 after (3/4 failed before) | debt pass, December 2026 | fixed (G5) |
| K376 | The block cache has one global `cache_lock`, taken at least twice per 4 KiB read (get_block, put_block): cached reads go from ~400k/s on 1 thread to ~170k/s on 4, random reads ~110k/s to ~48k/s (QEMU, block bench, G5). Per-bucket locks for the hash, a per-CPU or batched LRU update **Done (G5 round 2, wip/g5-cache2).** | G5 benchmarks | G5 round 2 |
| K377 | An encrypted volume reads the disk under it 4 KiB at a time (256 commands per MiB instead of 16): the volume's read-ahead holds the single global staging buffer while crypt_read -> block_read(under) runs, so the inner read-ahead's trylock always fails. Free on a RAM disk, costly on NVMe/USB. A staging buffer per disk (or per nesting level) **Fixed for encrypted volumes by K378's direct I/O (G5 round 2); plain disks still share the one staging buffer.** **Done (G5 round 2, wip/g5-cache2).** | G5 benchmarks | G5 round 2 |
| K378 | Encrypted data is cached twice: each block read through a volume is kept plain (the volume's block) and encrypted (the disk's block under it), so the cache holds half as much for volumes. Read the data area of the disk under a volume past the cache **Done (G5 round 2, wip/g5-crypt2).** | G5 benchmarks | G5 round 2 |
| K379 | Two syncs at once lose clustering: the 5 s flusher and another block_sync meet at the single staging buffer and one writes block by block (a crypt write pass went from 128 to 1216 commands; 18-75 commands/MiB between boots) **Done (G5 round 2, wip/g5-cache2).** | G5 benchmarks | G5 round 2 |
| K380 | System Monitor's battery power graph scales from its lowest to its highest sample: a steady 25.4-25.8 W fills the whole height, and samples at the minimum are drawn at zero height (look like no data). Floor a little below the minimum and a minimum span (e.g. 2 W) | Legion, 15 December 2026 (release ISO 11c8e3a) | small, System Monitor |
| K381 | On battery the Legion draws ~25.6 W with 6 apps and a video open (backlight 100%); Windows idles at ~10-15 W. Likely the discrete NVIDIA GPU left powered (no runtime power-off) and package C-states not reached; measure per part (backlight, dGPU, CPU idle residency) | Legion, 15 December 2026 | G6: the power kit (`power report`, the Power page), `dgpu=off` and NVMe APST are in. Legion, 15 December 2026: 23.8 W idle with the NVIDIA GPU on, 11.3 W off, so it is off by default since G7 (`dgpu=on` keeps it). Still open: the package stays in PC2 (PC3-PC10 0%) and draws 4.4 W |
| K382 | FAT32 sequential write is ~5x slower than exFAT (54 vs 278 MiB/s, 64 MiB in 64 KiB calls, QEMU RAM disk, fs bench) | G5 fs benchmarks | G5 round 2 or later |
| K383 | Creating and looking up names on FAT and exFAT gets linearly slower as the folder grows (a create in a 10,000-entry exFAT folder takes 12 ms, a stat 4.1 ms): every lookup reads the whole folder. A per-folder name index (hash) kept while the folder is open | G5 fs benchmarks | later |
| K384 | ext4 stat costs ~17x ramfs even in a small folder (252 vs 14 us) | G5 fs benchmarks | later |
| K385 | FAT32 delete writes a barrier between removing the entry and freeing its clusters; deferring the frees to the next sync would remove the barrier's cost | G5 power-cut harness | later |
| K386 | exFAT fsck refuses to repair a volume with an entry set it doesn't understand (wrong SecondaryCount, missing name entry) and writes nothing; Windows chkdsk deletes such a set. Owner to decide | G5 FAT/exFAT pass | owner |
| K387 | `rgroup_cpu_cap_holds_the_group_to_its_share` allows 30% +-2 points; under host load (QEMU, agents building) it measured 32.3% once | G5 combined run | G6 or a debt pass |
| K388 | Overlapping writers on one 4 KiB block, one past the cache (block_write_direct) and one through it, can leave the other sectors of the direct write at their older contents: the cached writer read the block before the direct write landed, and the late pass skips dirty blocks. Not reachable today (only crypt uses the direct path, for whole blocks it owns); fix by merging per-sector or refusing a direct write over a dirty block | G5 round 2 review | later |
| K389 | No driver registers `iommu_on_stop` yet: a quarantined device's driver, or one behind a failed unit, is not told; it finds its DMA failing (time-outs, -EIO). Each DMA driver (NVMe, AHCI, xHCI, HDA, e1000, RTL8168, iwlwifi) should give up its device when told | G6 platform | a debt pass |
| K390 | The HPET NMI watchdog sends only by FSB (a chipset without FSB delivery would need an I/O APIC entry, K110); the reason for a watchdog reset reaches the serial port only, so the next boot can't say why (needs CMOS or the TCO's status once armed) | G6 platform (K371) | after the Legion's report |
| K391 | AML SystemMemory regions over the kernel's RAM are refused: if the Legion's firmware has one (an "is the kernel's memory" line), which method and address, and whether it needs an exception | G6 platform | the Legion |
| K392 | ACPI mappings of MMIO outside the memory map are no longer kept: firmware that polls such registers maps and unmaps each time (a TLB shootdown, K281). Measure on the Legion (`acpi` map counts) | G6 platform | the Legion |
| K393 | NVMe and AHCI run one command at a time through a 128 KiB bounce copy (~450 MiB/s on QEMU): queue depth above 1 and PRPs into page-cache pages without the copy, measured with drivers.nvme and an AI model load; AHCI: NCQ | G6 storage | measured, later |
| K394 | A USB disk command holds the xHCI lock for up to 20 s (keys still work; port scans and attach wait): per-device locking. `nvme_describe` can wait up to 60 s behind an admin command: a snapshot like xHCI's | G6 storage | a debt pass |
| K395 | `sata=rw` and `nvme.apst=off` have no boot menu entry (K132); AHCI recovers a port but not the whole controller (an HBA reset stops the boot disk) | G6 storage | owner to decide |
| K396 | The console flushes the screen once per kprintf: a burst of log lines still costs a full-screen copy per line (10k lines 46 -> 40 s); rate-limit the flush across calls | G6 netaudio | a debt pass |
| K397 | A lost PS/2 E0 prefix or E1 (Pause) byte still gives the plain twin key or a phantom Left Ctrl/Num Lock: inherent to PS/2, documented in keyboard.c and ps2_test.c | G6 netaudio | accepted |
| K398 | Power kit gaps: NVMe power state and idle residency (Get Features 0x02), PCIe L1 substates (extended config space; the kernel uses the 0xCF8 window), D-state residency (nothing enters D3 at run time but `dgpu=off`), dGPU power and load (no driver), Bluetooth (no driver), fan speed (K105), USB suspend and HDA node power states; group energy not visible to programs (PROCESS_RGROUP_STATS is frozen in v1) | G6 power | with each driver |
| K399 | Wi-Fi runs in CAM (no power save) and sends at a fixed 12 Mb/s; the sound thread wakes 10 times a second while idle (could be event-driven) | G6 power | Wi-Fi part done in G7 (power save, TLC rates; K406, K407; Legion check open); the sound thread open |
| K401 | ~~TCP never negotiates RFC 7323 timestamps, so there is no PAWS: old duplicates from the previous turn of the sequence space are possible above about 70 MB/s with our 30 s MSL; RTT is sampled once a window~~ **Done:** RFC 7323 timestamps (`src/net/tcp.c` TIMESTAMPS, `tcp_out.c`). Our SYN offers them, a SYN-ACK only when the peer's SYN did (a SYN cookie's never); a connection both agreed to sends them in every segment (RSTs too), TSval = TCP's ms clock plus a per-connection offset from the ISN's keyed hash (5.4: no uptime given away), TSecr = TS.Recent, and the 12 bytes come out of the MSS (path MTU too). Received options are hostile: only kind 8 of length exactly 10 counts (the first), anything malformed is none. PAWS (5.3 R1) drops an older TSval with a rate-limited ACK; a non-RST segment without one is dropped (3.2; both counted, `paws_dropped`, `ts_missing_dropped`); TS.Recent follows R3 (Last.ACK.sent), and stops counting after 24 days idle (5.5). RTT: every ACK of new data with a TSecr not in the future and under RTO_MAX old is a sample, weighted by Appendix G's expected samples (flight / 2 MSS); otherwise the timed segment as before. The tests' clock stop never takes a TSval back. KTEST `tcp_timestamps_and_paws_rfc7323` (offer, agree, echo, MSS 1448, PAWS with its ACK, missing and three malformed options dropped, 32-bit wrap, RTT 120 ms from TSecr, a future TSecr gives no sample, 24 days, the clock's stop, an RST without one; a passive open agrees only to a SYN that offered, and its last ACK needs one); the TCP fuzzer (`fuzz_tcp.c`, mode bits 2-3) sends timestamp options, absolute or relative to both clocks, with a new seed; review (fresh agent): a segment without a timestamp on a connection that agreed to them is dropped, as RFC 7323 section 3.2 says (some old middleboxes strip the option; if one turns up, accept them instead and note it) | G7 | done |
| K402 | `net.tcp` has no measurement over a real NIC (QEMU's user network has no TCP peer in the bench boots): add a host-side peer or measure on the Legion | G7 | open |
| K403 | `net_tools_end_to_end_with_the_host` can't repeat in one boot (its control port is in TIME_WAIT: -EADDRINUSE), and leaves its temporary firewall rules behind when that check fails. **Done:** the control listener sets REUSEADDR (as every server, user/lib/sockets.c); the conversation runs in its own function, so a failed check returns to a body that always closes the sockets, frees, and removes exactly the two rules it added (by id, never a same-shaped rule of someone else's), then checks the rule count is back where it was. tests/net-host.py serves round after round: after "DONE" it waits 20 s for another (a SIGTERM while waiting keeps the verdict of the rounds done). A second round found the host blocked by the guard as a scanner (K497): each round forgets the host's guard count first. `make test-one KTEST=net_tools_end_to_end_with_the_host REPEAT=2`: both rounds pass | G7 | fixed |
| K404 | firewall.conf has no checksum: syntax damage fails safe, but bit rot that still forms a valid rule can't be told apart **Done:** firewall.conf version 4 ends with `checksum = sha256 <64 hex>`, the SHA-256 of every byte before that line. A wrong, damaged, missing (a cut file) or doubled checksum, or text after it, is damage that may have cost a rule: it fails safe exactly as syntax damage in a rule does (valid-looking rules kept, on, no pings, strict, NET_FW_FORCED, the log). Older files (G7, versions 2 and 3) have none and are read as they are, then saved again as version 4; a checksum line in an older file is checked too. It tells rot from the written file, not which line rotted: a rule changed into another valid one stays loaded (fail safe as above) until root's next `firewall` change writes the file whole; a hand edit breaks it the same way (docs/SAFE_SAVING.md). KTEST `firewall_conf_checksum_tells_bit_rot_from_the_file_written` (one bit flipped at every byte of a written file: each seen; "tcp 22" rotted into "tcp 23" fails safe through the store; missing, after-text, twice, damaged values; older files); the fwconf fuzzer flips bits of every text it writes and has a version 4 seed **Owner, 22 December 2026:** keep it so - a hand edit breaks the checksum and the firewall stays in its safe mode (rules kept, strict) until root's next `firewall` change rewrites the file. | G7 | done |
| K405 | Later pieces of a datagram refused for its options start a new slot and wait out the 30 s timeout (bounded; could be remembered). **Done:** a refused datagram (source, destination, id, protocol) is remembered in a fixed table of 8 for IP_REASSEMBLY_TIMEOUT, the entry that ends first replaced; its later pieces are dropped at once - no slot, no 64 KiB buffer - and counted (`reassembly_refused_pieces`); an entry a clock going back would stretch is forgotten. KTEST `ip_reassembly_drops_the_rest_of_a_refused_datagram_at_once` (dropped, counted, another datagram untouched, forgotten after the timeout, the ninth refusal pushes out the first) | G7 | fixed |
| K406 | Wi-Fi power save is the basic mode only: no beacon filtering (the card still wakes the host about 10 times a second), no U-APSD, no low-power receive; the `wifi` thread wakes about 10/s while connected | G7 | open |
| K407 | Wi-Fi has no 802.11n/ac/ax (HT/VHT/HE) rates (54 Mb/s at most); TLC versions 5 and 7+ fall back to 12 Mb/s; the link speed reported is a constant 54 | G7 | open |
| K408 | Undeclared apps keep the network (owner, G7): decide when they are refused; Kovalen-apps' apps need `network =` lines (games, tcc, video player) | G7 | open |
| K409 | The connection log keeps one record per socket (an unconnected UDP socket names only its last peer), no DNS names, and TCP's end time includes TIME_WAIT; `net status`, the log and the off switch have no System Monitor, Settings or tray UI yet (toolkit); the off switch is not kept across a restart **Done, the switch kept (22 December 2026):** root's choice is saved in `/home/root/Settings/network-switch` (`NETACCESS_STORE_PATH`, src/net/netaccess.h): one line `network = on` or `off` among comments, written whole with `vfs_save_atomic` (mode 0600) by the firewall's thread, which also reads it where it reads the rules (the same folder, the same moments: when /home is there, again when it moves; src/net/firewall.c). A missing file is on; a damaged or too-large one is off (failing safe, with a warning) until root switches; another read error is retried. A choice root makes in this boot before the file is read stands and is written. Until the file is read at boot the network is on, as the firewall's rules are not in force before theirs (the same window; said in netaccess.h). docs/SAFE_SAVING.md, SERVICES.md, AI.md P5. KTEST `network_off_switch_is_kept_across_a_restart` (the parser's good and bad lines; off saved and read back, directly and through the firewall's restart hook; on saved; damaged is off and root's on writes it whole; missing is on; root's choice before the read stands and is written). **Not done, findings:** per-datagram peers for an unconnected UDP socket are not cheap within the record: `net_conn_record` is ABI (144 bytes, 16 reserved), one record per socket, and the socket keeps only a 4-peer table (`UDP_PEERS`); a record per peer needs the owner's choice of format (one record per peer with its own counts, how many per socket, and how a datagram flood is kept from filling the log ring). **Still open:** that; DNS names; TCP's end time includes TIME_WAIT; the UI parts (toolkit) **Owner (22 December 2026): as a mature system would.** The plan: one record per (socket, peer) for unconnected UDP, in a new record version (`net_conn_record` v2; v1 stays for older callers, as NET_FW_REPORT did), bounded against floods: at most 64 peers kept per socket, then one "other peers" record that counts the rest (datagrams, bytes, first and last time), and the log's existing size limit on top. Next in a debt batch. | G7 | open |
| K410 | `SOCKET_LIST` (netstat) shows every account's sockets to anyone, unlike the connection log; and no host check that `SYS_NET` op numbers in `abi/net.h` and `abi/netservice.h` never collide (G7 found a near miss). **Done:** SOCKET_LIST follows NET_CONN_LOG's rule (`sock_list_visible`): root sees every socket, another account only its own account's; an agent may not ask at all, as for the connection log (the gate refuses `SOCKET_LIST`, recorded as "other programs' connections"; docs/AGENTS.md). `netstat` says when the list is only the caller's account's; System Monitor doesn't use the call. KTEST `socket_list_shows_others_only_their_own_accounts_sockets`, sockettest checks every entry it sees is its own account's, `agent_calls_outside_its_lot_are_refused` checks the gate. Host check `net-ops-host-test` (tests/host/net_ops_test.c): every SYS_NET operation of both headers pinned to its number, none shared, each inside its part's band of `net_syscall`, bands apart; a new operation in a header's operation block fails until pinned there After the review: SYS_SOCKET has its own case in the agent gate (the op compare once refused every agent call whose first argument was 14). | G7 | fixed |
| K411 | ~~Over its cap an app's TCP download already under way goes on (receives are never dropped); closing its receive window would pause it without losing data~~ **Done:** the window a connection offers no longer grows while its app is over its cap and the peer is another machine (`netlog_receive_paused`, checked in `tcp_receive_window` and before a window update after a read; one load when the app has no cap; apps_lock is a leaf under inet_lock). RFC 9293 forbids taking back a window already offered, so the download pauses once the peer has filled it (at most the receive buffer more); every byte that came is kept and read. The peer's zero-window probes are answered "shut"; when the hour starts over or root lifts the cap, the next probe's answer or the program's next read offers the room again (netlog.h THE CAP). UDP has no window: still counted, never dropped. KTEST `tcp_an_app_over_its_cap_has_its_download_paused_by_the_window` (the program reads at once, the window still closes; nothing lost, in order; a probe sees 0, after the hour a probe sees room and data flows); without the fix the window reopens on every read and the test sees it never shut | G7b guard | done |
| K412 | Per-app network caps last only for the boot: keep them in firewall.conf **Done:** firewall.conf version 3 keeps them: `caps = N` (before `rules`, so a cut before it loses the rule lines too and shows) and `cap = ["mail 50000000", ...]` lines (16 a line, within 1,024 bytes; at most every app and the system, 65). NET_APP_CAP goes through `firewall_app_cap`, which sets the cap and marks the file unsaved under the firewall's lock (fw_lock, then netlog's apps_lock); the load hands the file's caps to `netlog_caps_replace` (a cap that stays the same keeps its hour), the save asks `netlog_caps_get`. A damaged cap entry (below 4,096, a bad name, a leading zero, past 64 bits, an app twice), a wrong or missing count, or too many: a problem (forced on, no pings) but not a rule's (no strict). A version 2 file is read clean and saved again as version 3. App names for a cap are now exactly the installer's (`apps_name_ok`; before: any printable name without '/'). KTESTs `firewall_conf_keeps_each_apps_cap`, `firewall_app_caps_are_kept_across_a_reload`, caps added to the cut and 256-longest tests; the fwconf fuzzer checks caps (valid, round trip, cuts) with a version 3 seed | G7b guard | done |
| K413 | The guard has no root switch and no allow-list (a monitoring host that scans on purpose); its thresholds are fixed at build time **Done:** `NET_GUARD_SET` (SYS_NET 99; abi/net.h `struct net_guard_change`): root switches the guard on or off (off lifts every block and counts nothing - no scans, no floods) and keeps an allow-list of up to `NET_GUARD_ALLOW_MAX` (16) networks (ADDRESS/BITS, 1-32 bits, no host bits, never 127/8 or 0) whose sources are never counted, so never blocked (adding one lifts the blocks in it). An agent's program is refused with EPERM even as root, and the refusal is audited (fwguard.h ROOT'S SETTINGS; SYS_NET's agent filter refuses op 99 before it, too); a person who is not root: EPERM, audited as other firewall changes. Kept in firewall.conf version 5 (`guard = true|false`, `guard_allow = [...]`, under the version 4 checksum): a damaged file keeps the guard ON and only valid, unrepeated entries; a version 5 file without `guard` is damaged; older files read as on, no list, and are saved again as version 5. `NET_GUARD_STATUS` version 3 (272 bytes; a 128-byte caller still gets version 2) says off and lists the allow-list and how many packets it let pass; `firewall guard [on|off|allow ADDR[/BITS]|remove ADDR[/BITS]]`, `net guard`. The thresholds stay fixed: K502. KTESTs `fwguard_root_switch_and_allow_list` (off, on, the list's limits and errors, a user's and a root agent's EPERM, EFAULT), `fwguard_settings_are_kept_in_firewall_conf_across_a_reload`; the firewall.conf fuzzer checks the guard round trip and that a cut file never turns it off; net_ops_test pins op 99 | G7b guard | fixed |
| K414 | Spoofed probes can get an address blocked (inherent to scan blocking; new traffic only, at most 1 hour) | G7b guard | accepted |
| K415 | nmap -T0 (one probe every 5 minutes) is not detected | G7b guard | accepted |
| K416 | The guard reads the clock once per new packet (~1 us on QEMU's HPET): measure on the Legion's TSC | G7b guard | open (Legion) |
| K417 | NET_REPORT does not carry the guard's counters (NET_GUARD_STATUS does): a NET_REPORT v2 if wanted **Done:** NET_REPORT version 2 (616 bytes) adds the guard's counters at the end (blocked now, tracked, blocks, scans, floods, dropped blocked and limited, untracked), read the same way as NET_GUARD_STATUS; a caller passing version 1's 560 bytes gets version 1 and nothing past its struct, and a size between the two is told version 1 (`netaccess_report`); `net status` prints `guard.*` lines from version 2. NET_REPORT is not in the frozen v1 interface (v1.lock), so abiprobe has nothing on it. KTEST `net_report_version_2_carries_the_guards_counters_and_version_1_still_works` | G7b guard | done |
| K418 | The Settings Network page knows only G7's allow-in rules: no profiles, blocks, app rules or explain (toolkit) | G7b rules | open (toolkit) |
| K419 | A damaged firewall.conf can lose block rules: flagged (FORCED, audit, strict on) but not recovered; a last-good copy could restore them **Done:** the firewall thread writes `firewall.conf.last-good` (`FIREWALL_GOOD_PATH`) with `vfs_save_atomic` right after every save of firewall.conf, the same text, only ever from the rules in memory (a failed copy retries the whole save; a clean file without a copy - an upgrade - is saved again to make one). When firewall.conf is damaged (bit rot, a cut entry, or a hand edit: the owner, K404) and the copy reads whole, every block rule of the copy the file lacks is added back (`firewall_restore_blocks`: block rules only - an allow rule, option or network from the copy could open what root closed since; no duplicates; the rule limit kept and what didn't fit said). The firewall stays in the fail-safe mode (FORCED, strict, no pings) and says so: `NET_FW_RESTORED` in NET_FW_STATUS/REPORT, `firewall` and `firewall report` (`restored=`), the log and the audit record (how many, or that the copy is missing or damaged too); root's next change writes both files whole and ends it. A missing file is not damage. A power cut between the two writes leaves the copy one save older: at worst a block rule root had just removed comes back after damage (more closed, never more open). docs/SAFE_SAVING.md, firewall_conf.c FAILING SAFE. KTESTs `firewall_restore_blocks_gives_back_only_block_rules` and `firewall_damaged_conf_gets_its_block_rules_back_from_the_last_good_copy` (a damaged entry and a hand edit each get the rule back, forced and strict; a damaged copy gives nothing; root's change clears it and rewrites both) | G7b rules | fixed **Review (22 Dec 2026):** a damaged file plus an unreadable (not missing) last good copy let the next save write the copy from the damaged rules; such a copy is now not written over for the boot (`keep_good`; KTEST firewall_an_unreadable_last_good_copy_is_never_written_over). Across a reboot: K511. |
| K420 | Changing an app's outgoing list doesn't cut its existing flows (block rules do end TCP connections) **Done:** a TCP socket remembers who its connect was checked for (`out_by`: a program - its app's list - or an agent, set under `inet_lock` with the connect). When an app's list changes - an allow rule out/both about it added (its first makes a list where everything was allowed), removed, or a timed one ended - the firewall judges each of that app's TCP connections started here again as at connect (`decide_out_locked`, the profile now) and ends those the list now refuses with `-EACCES` and a reset, as a new block rule does (`end_unlisted_connections`; the log line says so). Left alone, as for block rules: loopback, listeners' children, agents' connections (their own rules and grants decide), and connected UDP sockets (their datagrams meet block rules only; a new list applies at their next connect). firewall.h "out". KTEST `firewall_an_apps_new_list_ends_the_connections_it_refuses` (a list that still allows it: kept; the allowing rule removed: ended, EACCES, a reset; another app untouched until its own first rule; a timed rule's end on the test clock) | G7b rules | fixed **Review (22 Dec 2026):** a list change between the connect's check and the socket's start missed the connection; the connect now judges itself again when the rules' change count moved (KTEST firewall_a_list_made_while_connecting_still_refuses_the_connection). |
| K421 | The outgoing check walks every outgoing rule (~11.6 us at 256 under QEMU, per connect): index by app **Done:** `decide_out_locked` looks only at what can matter: the block rules about any program for any protocol with a peer ("block both with ADDRESS") by a binary search per prefix length (`out_peer`, as the inbound blocked list), the other block rules about any program in turn (`out_any`), and only the caller's own app's and agent's rules, block or allow, found by a binary search of an index sorted by (kind, name hash, rule) (`out_subject`); allow rules about any program decide nothing out and are in none. The same answer and the same deciding rule as the walk (the oldest matching block, else the oldest matching allow); the subject compared once (`target_fits`). The indexes are rebuilt with the others at a change of the rules. KTEST `firewall_outgoing_index_agrees_with_every_rule` (256 random rules - in, out and both, block and allow, about any program, five apps and three agents - against a plain walk, 12,000 connects for apps, agents and system programs, both answers common). `tools/bench_ab.sh` 5 boots a side: `outgoing_app_256_rules` 12.0k -> 6.1k ns (better: every boot); the rest is the app's own 64 rules and the clock reading; `allows_*` 5-13 % better (smaller `fw`), the others the same | G7b rules | fixed |
| K422 | The profile is per machine, not per adapter (Home only when every network is Home). **Done (22 December 2026, the owner chose option (a): fully per adapter):** each adapter has its own profile, from the network on it (Home only when that network is one root marked Home; Public with none, while it changes or while its gateway's MAC isn't learned). What comes in is judged by the adapter it came in on: ip.c hands `tcp_input`/`udp_input` the receiving netdev's index, and `firewall_allows_in`, `_peer_blocked`, `_allows_ping` and the guard take it. What goes out is judged by the adapter the route leaves on (`ip_route_on`; `firewall_outgoing` looks it up before `fw_lock`). A TCP connection remembers its adapter (`sock.fw_adapter`: its SYN's, or its connect's route; connected UDP too), so the change scans (`end_blocked_connections`, `end_unlisted_connections`), the connect's raced recheck and an agent's grant pass judge it by that adapter's profile. Where the adapter can't be known (loopback, `explain` about a peer with no route) the strictest of the adapters' profiles holds - the old per-machine profile - so it fails closed. `NET_FW_CHECK` answers SOME for a port open on some adapters only. "Another network" is per adapter: each guard entry remembers the adapter of its last packet, and an adapter on another network makes the guard forget only what came in on it (`fwguard_forget_adapter`); another adapter coming up is no move. The profile changes are logged and audited per adapter. ABI: `NET_FW_REPORT` version 2 (584 bytes) adds `adapter_count` and `adapters[NET_ADAPTERS_MAX]` (`struct net_fw_adapter_profile`: name, index, profile, since, network - hidden as `network` is); a `size` below version 2's header gets version 1 with its rules right after it, so older callers keep working; the header's `profile` is the strictest. `NET_FW_STATUS` has no profile and no version, so it is unchanged. `NET_FW_EXPLAIN` judges in the adapter's profile and names the adapter in `text`. The `firewall` program shows one line per adapter (`firewall`, `firewall network`, `firewall report`'s `adapter.N.*` lines) and marks one adapter's network with `firewall network home|public ADAPTER`; Settings' firewall note names each adapter's profile. Tests: KTESTs `firewall_each_adapter_is_judged_by_its_own_network` (the test link's two networks behind two pretend adapters, `ip_set_test_adapters`: Home and Public; a Home-only port answers a SYN on the Home adapter and drops one on the Public; an app's Home-only list reaches a peer behind the Home adapter and gets -EACCES behind the Public; explain and the report say each one's; a block rule for Public ends the connection on the Public adapter and keeps the Home one) and `firewall_a_network_change_on_one_adapter_leaves_the_others_guard_blocks`; the report's layout in `firewall_record_has_its_layout` and a version 1 caller in `nettest`. Review (fresh agent): a datagram put together from pieces was judged by the adapter of its last piece; now each reassembly keeps its first piece's adapter, and a piece on another adapter throws the datagram away and refuses its later pieces (`ip_reassemble_on`, `src/net/ip.c`; KTEST `ip_reassembly_refuses_pieces_from_two_adapters`). Not on the Legion yet (one adapter is up there at a time unless both Ethernet and Wi-Fi are connected) | G7b rules | fixed |
| K423 | NET_FW_CHECK / SOCKET_OPT_FIREWALL answer SOME for rules about an app, whatever the asking socket's app. **Done:** `firewall_check` takes the app and counts only the rules that hold for that app's socket (the ones the inbound decision looks at): another app's rule lets nobody in, so it doesn't count; one about this app counts as a rule for everyone does (ALLOWED, or BLOCKED for its block); rules about an agent are never inbound. SOCKET_OPT_FIREWALL answers for the socket's app, NET_FW_CHECK for the calling program's (abi/net.h, abi/socket.h). KTEST `firewall_check_answers_for_the_asking_app` (each answer, the system call and the socket option) | G7b rules | fixed |
| K424 | NET_FW_SUBJECT_AGENT gives -ENOSYS until G8's agent identities exist | G7b rules | open (G8) |
| K425 | The firewall thread still wakes every 5 s when idle. **Done:** it sleeps with no deadline until there is work: a change to save (as before, a kick), "/" mounted or /home moved (every mount, unmount and now every bind calls `block_changed`, whose hooks - now up to 4, `block_add_change_hook` - kick it), a failed load or save (tried again after FIREWALL_RETRY_MS, as before), or a timed rule's end on a machine with no adapter (adding one kicks it). KTEST `firewall_thread_sleeps_until_there_is_work`: no wake-up in 7 s idle, one on a mount change; docs/POWER.md | G7b rules | fixed |
| K426 | A first save of a store file cut before its rename can leave a short NAME.new, which is promoted at the next attach; for accounts that locks root until a recovery **Done:** the attach no longer makes a lone NAME.new the file: it is left for the file's reader, which reads it in NAME's place (as before) and settles it with `security_store_settle` - whole by the file's format, it becomes NAME; not, it is kept aside as NAME.unfinished-N (never read, never deleted) and the file is as before that save, none. The accounts: accountk judges (it parses and ends with the new end line `# end of the accounts`, which a prefix never has; older files lack it, which only matters for an unfinished save) through the new `ACCOUNT_SVC_STORE_SETTLE`, then reads again: a new disk (what is in memory is saved) or, with a damaged file aside, still locked - never "damaged" for a save nobody was told had worked. The execution policy and the apps list settle by their parsers. KTESTs `accounts_survive_a_power_cut_in_their_first_save` (a cut after every write of the first save: never locked), the store's power-cut tests (the lone NAME.new a prefix, settled) and `security_store_attach_finishes_or_undoes_a_cut_save`; accountk self-test `test_an_unfinished_first_save` | G8 accounts | done |
| K427 | A recovery after an accountk restart keeps only root: the whole lines are still in accounts.damaged-N (read them back) **Done:** when accountk starts with the file kept aside (-ESTALE: a restart of accountk or of the computer before any recovery), it reads the newest accounts.damaged-N back through the new `ACCOUNT_SVC_STORE_READ_ASIDE` (the highest N: set-aside takes the first free N and only the kernel writes the store; at most ACCOUNT_SVC_FILE_MAX bytes, wiped after) and salvages it like any damaged read - every line checked on its own, root's left out, a name or number twice kept neither time, and its next uid kept if its line is whole (K499: a recovery never gives a uid twice either). The log says how many accounts a recovery keeps and how many lines it can't; the recovery's log line and security event say "N kept, M not". If the file can't be read back, the recovery keeps root alone and says so; the file stays aside, untouched. KTEST `accounts_fail_closed_when_the_file_is_damaged_or_unreadable` (accountk restarted between the damage and the recovery: the person comes back); accountk self-test (`test_fail_closed`: kept and not kept after restarts, the uid after it, an aside that can't be read; `test_salvage` counts); fuzz-accounts | G8 accounts | fixed |
| K428 | Without encrypted homes the rescue console resets root's password with no proof (physical access, as deleting the file elsewhere): owner to confirm | G8 accounts | open (owner) |
| K429 | Agents: no named tool capabilities yet (ports, clipboard, screenshots; FR-07, FR-14); asking the person for a grant is done (TK5b, docs/AGENTS.md 2.4), asking before one operation waits for named tools (FR-06) | G8 agents | open (tools) |
| K430 | Agents last only the boot (registry and grants not saved; their logs are); revocation leaves memory-mapped files mapped; a block rule about an agent doesn't end its open connections; no in-rules for agents; no per-agent CPU/memory/energy budget (FR-13); SYS_FS_INFO shows any volume's free space; a folder grant names a path (a renamed folder loses it); no power-cut test of log rotation **Done (two parts, 22 December 2026):** (1) revocation ends mapped files: `close_mappings` in security/agents.c walks each of the agent's programs' file mappings (process_file_mappings / process_end_mapping in proc/process_memory.c; the program's own image left out) and unmaps, with a "closed" record, every one on a volume a taken folder grant was on unless the grants left cover its page cache's path (with write for a shared writable mapping) - failing closed, since the cache knows only its first reader's path (another link may be what the agent mapped), so a file the person handed it on that volume is unmapped too; the program's next touch faults. (2) `SYS_FS_INFO` (vfs_statfs) for an agent only through a place its folder grants cover or the boot image (-EACCES and a record otherwise, even on the same volume). docs/AGENTS.md says both. Tests: KTEST `agent_revocation_ends_mapped_files` (agenttest map: a mapping whose handle is closed stays while another grant on the same volume is taken back, ends with a record when its own goes); agenttest check (fs_info through its grant and /bin works, outside it -EACCES) in `agent_program_gets_only_its_lot`. **Done, the network part (22 December 2026):** a block rule about an agent ends the TCP connections its programs started, as one about an app ends the app's: `sock.out_agent` keeps the agent's name its connect was checked for (looked up before inet_lock), `end_blocked_connections` matches it, and a connect whose check raced the rule's adding is judged again by the block rules (`firewall_agent_blocked`). UDP was already checked per datagram. KTEST `firewall_a_block_rule_about_an_agent_ends_its_connections` (the blocked agent's connection ends with -EACCES and a reset, another agent's and a program's go on; a block added in the connect race refuses that connect and ends the other agent's open one). **Review (fresh agent, 22 December 2026):** a file map in flight could outlive a revocation (its handle taken before the close, its mapping added after the look at the mappings). Now an agent's program holds `agent_map_lock` (`src/proc/process.h`) from taking the handle to adding the mapping, and a revocation holds it from closing the handles to ending the mappings (`close_in`, `src/security/agents.c`); KTEST `agent_revocation_during_a_file_map_still_ends_the_mapping` holds a map there with a test hook (`memory_test_agent_map_hook`) while the grant is taken back. **Done, the power-cut test of log rotation (22 December 2026):** KTEST `agent_log_rotation_survives_power_cuts` (src/security/log_chain_test.c) fills an agent's log to the rotation with all four old copies there, then cuts the power after every write of the next 100 lines' rotation (the oldest copy deleted, each copy renamed one older, the log renamed `.old`, the lines in a new file) - the kernel's writer on FAT32, exFAT and ext4, and securityk (started by the test, protected) on ext4: after each cut, the volume's check, an unclean start of the store, then the chain checks with no break and no restart, nothing but the oldest copy is lost, the last line before the cut is there, an uncut run holds exactly the new state, and 10 more lines still check to the end (FAT32 29 cuts, exFAT 23, ext4 33 each). It found two real faults, fixed: (a) **FAT's rename** wrote the new entry and the old one's removal with no order on the disk: a cut that kept only the removal lost the file under both names, and one that kept the long name's removal without the short entry's left the file under its 8.3 alias; now `fat_rename` (src/fs/fat.c) syncs after the new entry and between the old short entry and its long-name slots (when in another sector), and the check (`repair_entry`) takes away a name whose clusters another entry already has from the first one - an interrupted rename - instead of leaving it as an empty file that never existed (this kept the existing save tests `firewall_save_survives_power_cuts_fat32` and `security_store_write_survives_power_cuts_fat32` passing; they failed with the barrier alone). (b) Both writers now sync after each step of the rotation (`append_locked` in src/security/store.c, `rotate` in user/programs/securityk.c), so steps can't land out of order. Not cut-tested: securityk on FAT32 or exFAT (FAT has no owners to give the test's store folder to its account; its rotation is the same steps as the kernel's). Tests: that KTEST and the `fat`, `power_cut`, `log_`, `security_store`, `security_service` and `cut_save` tests, 117/117. **Still open:** agents last only the boot (registry and grants not saved), no in-rules for agents, no per-agent CPU/memory/energy budget (FR-13), a folder grant names a path **Fresh review (22 December 2026; wip/debt-fix7):** (a) true: an empty file (first cluster 0) keeps both names after a cut rename - there are no clusters to tell them by; the comment (fat_rename) and docs/SAFE_SAVING.md now say so (nothing is lost; two empty files). (b) true: the check deleted any file entry whose first cluster was seen already, so a damaged directory chain run into a file's first cluster took the file's name away when the folder was walked first. Now the name goes only when an earlier FILE entry's chain starts at that same cluster (a cut rename); otherwise it is emptied, as before. A repair keeps one more bit per cluster for that; without the memory it empties, never deletes. KTEST `fat_fsck_takes_a_cut_renames_name_but_not_a_files_a_chain_ran_into` (with the old rule FILE.BIN is gone: fails); the power-cut tests (firewall_save_survives_power_cuts_fat32, security_store_write_survives_power_cuts_fat32, agent_log_rotation_survives_power_cuts) pass. | G8 agents | open |
| K431 | FAT32's name lookup reads a folder from its start (dir_lookup_named): deleting or creating n names in one folder costs n^2 entry reads (5,000 files ~5.5 s in QEMU); a per-volume hint would fix it **Done:** each FAT volume remembers, for its last 8 directories, where the last name found there starts (`fat_volume.hints`); the next lookup in that folder reads on from there to the end, then from the start up to it, so every entry is still read once and whole and a name is found exactly when a scan from the start finds it. A hint is forgotten when anything but a freed slot is written before it in its folder (a new run that might reach over it, an end marker, a changed entry) and when any cluster chain is cut or freed (as the single-slot cache is), so a directory's reused cluster never inherits one. Deleting a folder's names in their order (fs/tree.c, `rm -r`) now finds each at once: `bench_ab.sh` session.tree, 3 boots a side, FAT32 per file 1,000 329 -> 167 us, 5,000 1.29 ms -> 254 us (no longer growing with the folder; ext4 and FAT32 100 the same). KTESTs: `fat_lookup_hint_finds_exactly_what_a_scan_from_the_start_finds` (long and short names, deletes in and out of order, new long names into the holes before and over a hint, renames, a folder removed and made again, more folders than hints; every name and the listing checked against a model in several orders after each step), and `tree_delete_takes_5000_files_in_linear_time` checks FAT32's time now. Creating n new names in one folder still costs n^2: a create must read the whole folder to know the name is not there yet and to find free slots, which only a name index fixes (K383). Only a damaged folder holding one name twice may give the later entry where a scan from the start gave the earlier | G8 session | done **Full-test follow-up (22 Dec 2026):** the hint now keeps its place in the folder's cluster chain too (each lookup walked the chain from its first cluster: still 8.5-15 times for 5 times the files under the IOMMU, failing tree_delete_takes_5000_files_in_linear_time); now 4.0-9.8 times, 5 of 5 (Helium-835: 20-24 times, untimed). The rest: K521 |
| K432 | path_join not yet used in security/store.c (:80, :346) and service.c (:254); the logout's "programs still running, /tmp kept" path has no KTEST. **Fixed:** every store path (security_store_path, the folder/name builds, the attach's marker) and the service's log path go through path_join; a store whose path does not fit is not attached (no store: fail closed), a log path that does not fit leaves its lines waiting and tries again. KTESTs `security_store_refuses_paths_too_long_never_cuts_them` and `logout_keeps_tmp_while_a_program_of_the_session_still_runs` (a test-only seam, session_test_unstoppable, stands in for a program that does not end when told) | G8 session | fixed (debt pass, December 2026) |
| K433 | RTL8168H and AX201 don't send MSI on the Legion (K114): MSI-X for both, tried on the Legion | Legion | open (Legion) |
| K434 | Ctrl+Alt+Pause leaves no notice on the desktop (kernel and security log only): the desktop should watch SECURITY_EVENT_AGENT **Done:** not through SECURITY_EVENT_AGENT - the security log is root's (SECURITY_EVENTS) and the desktop runs as the person - but through a narrow new read, `AGENT_STOP_KEY` (abi/agent.h, the op number kept free at 79): the presses the kernel has handled, when the last was and how many agents it paused (a count over everyone's agents, never another person's names); for root and the person logged in, -EPERM for others and for agents. The `agents-stop` thread writes it with the round, under one lock. The desktop reads it every second (with the agents' questions) and shows "Agents paused" with the count and where to resume, for each new round after its start. KTEST agent_stop_key_pauses_every_agent checks the answer and who may read it; agenttest checks an agent gets -EPERM. Not checked on the Legion (K438) | G8b | done |
| K435 | mouse_reset_is_told_from_a_packet_by_the_silence_after_it fails repeated (REPEAT=10, 4 CPUs: 5/10 on the base): its restore after a detected reset depends on timing **Done:** the cause was the test's injection, not the restore: ps2_inject wrote each byte with 0xD3 at once, and 0xD2/0xD3 write into the output buffer whatever it holds (QEMU's 8042 keeps one pending byte beside it, and the next overwrites it). On 4 CPUs the interrupt is handled on the boot processor while the test injects from another, so AA 00 05 00 came as AA 00 (a false reset, line 161) or the AA or 00 of the real one was lost (line 170). ps2_inject now first waits, interrupts on and not under the lock, at most 100 ms, until the byte before was read (a real device never sends into a full buffer). Reproduced on the old code: REPEAT=10 TEST_SMP=4 5/10 (one failure at line 161, four at 170); with the fix 10/10 | G8b | done |
| K436 | SYS_INPUT_OPEN / SYS_INPUT_CONFIG refusals carry only an error number: a reason in words, as `firewall explain` gives **Done:** `SYS_INPUT_CONFIG(INPUT_CONFIG_EXPLAIN, struct input_explain *)` (abi/input.h, as NET_FW_EXPLAIN): the caller asks about INPUT_EXPLAIN_OPEN, _OPEN_SECURE or _CONFIGURE and gets the result the call would give now, a stable `INPUT_REASON_*` number (not the foreground, barred, not the secure screen, taken, secure screen or lock, nobody logged in, another account) and the words, from one table; the answer comes from the very checks the calls make (`input_open_check` and `input_may_configure` now give the number). `keymap`, Settings > Keyboard, the desktop and `inputtest` print the kernel's words on a refusal. Value errors (-EINVAL, -ENOENT, -EAGAIN) are their own reason; agents are refused by the agent gate first (its log has the rule). KTEST input_explain_names_the_rule_that_refuses, checks in input_ctrl_alt_backspace_bars_the_program_until_a_hand_over, abiprobe (the reserved field, the secure-screen answer) | G8b | done |
| K437 | The input barrier follows parent links (a re-parented child is not recognised; it isn't in the foreground either); INPUT_CONFIG_GET_OWNER is outside an agent's allowed calls **Done:** checked first: "it isn't in the foreground either" was wrong for one case - a barred program that handed the foreground to its child and ended left that child in front, re-parented to process 1, no longer descending from the barred pid: it could grab the input straight back. The rule now: the barrier covers the program's INPUT FAMILY (`proc/process.h`): SYS_INPUT_OPEN marks the program and everything it started (one pass over the pid-sorted process list, repeated only if an adopter started late) before it grabs, and checks again after the mark; children inherit the mark at spawn, re-parenting never changes it. A program that left the family before the grab can't be in front while the grab is held (the foreground moves only to the front program's own descendants, back to who handed it over, or by the kernel/session: the person's hand-over), so nothing that matters is missed; a process group (SPAWN_NEW_GROUP is anyone's) would not hold. GET_OWNER is allowed for agents with the state only: the flags, no other program's pid, agent or name, no console count (`owner_for_agent`; the agent gate's one new case). KTEST input_barrier_holds_for_a_child_that_outlived_the_barred_program (it checks the child no longer descends from the barred pid, the case the old rule let through; not run against the old code); agenttest checks the agent's record and that the rest of SYS_INPUT_CONFIG stays shut. Not covered: an input handle passed to another program over a port keeps the grab under the first program's pid (as before) | G8b | done **Review (22 Dec 2026):** a failed open (the input held by its parent) re-marked the child as its own family, so it escaped the barrier once re-parented. The mark is now pending until the grab's outcome (`input_family_pending`, `process_input_family_settle`), opens are serialised; tested in input_barrier_holds_for_a_child_that_outlived_the_barred_program. |
| K438 | Legion: which Fn key gives Pause/Break; Ctrl+Alt+Pause pausing agents; the Ctrl+Alt+Backspace barrier with the desktop; Pause decoding; the repeat-rate limit from Settings **Seen on the Legion (owner, 22 December 2026, signed ISO 6fd92ef):** Ctrl+Alt+Backspace works with the desktop; the repeat rate from Settings is followed (fast, normal and slow). Still open: which Fn key gives Pause/Break (on Lenovo usually Fn+P and Fn+B) and its decoding, and Ctrl+Alt+Pause pausing agents (no agent made there yet) | G8b | open (Legion) |
| K439 | The security store's log chain has no anchor off the disk: someone who can write the disk and recomputes the links, cuts lines off the end or drops the oldest copy is not caught. Next: the kernel keeps each log's last link per boot and `security verify` compares; a TPM-sealed key across boots. **Per boot done (wip/debt-fs6, December 2026):** the kernel keeps, per log, where its chain ended before this boot's first write and after each write (read back from the disk, whoever wrote: the kernel or securityk, also when securityk dies mid-write), the writes and rotations, and whether the end moved between two writes (`changed`: the next write can't launder a cut). `SECURITY_LOG_ANCHORS` (root only, never an agent) gives the records; `security verify` compares and says `anchor=match/cut/changed/dropped/missing/none/lost/busy` (a new `--report` field at the end; `cut`, `changed`, `dropped` and `missing` make the result broken). KTESTs: `security_verify_compares_the_logs_with_the_kernels_record` (a last line cut off, then written on; links recomputed from a forged start; a rotated copy deleted; the whole log deleted - each caught where the chain alone still checks; root only) and the service's own writes anchored in `security_service_is_protected_and_writes_the_store`. **Still open:** across boots (a TPM-sealed key or counter - needs the owner's TPM decision); a log past the kernel's 64-log table is checked by its links alone (said so). Not on the Legion; no fresh-agent security review was run in this session **Fresh review of 0585caf..c4fa5bc (22 December 2026; fixed on wip/debt-fix7), all four claims true:** (1) `security_service_ended` woke the kernel's log writer before the dead securityk's write was read back, so the writer's before compared the disk with a stale end: a false `changed` (BROKEN) after securityk died mid-write. Each write now has a token (`security_store_log_anchor_before` returns it, the after takes it): the before marks the log in flight; whichever comes first ends it - the next write's before takes what is on the disk as the dead write's end, the late after (its token no longer the log's) does nothing; the -EFAULT path of `security_service_wait` ends its write too. (2) A write begun and not ended was invisible to `security verify` (`writes` moved only at the end): its lines read as `cut`. New flag SECURITY_ANCHOR_BUSY (abi/security.h; the struct's size unchanged); verify checks again, 3 times 50 ms apart, while it is set or the count moved, then says `busy`. (3) An end that could not be read before a later write marked nothing: a cut in between was later a `match`. Now `lost` for the start, with a log line. (4) A start read from the newest old copy (the log itself missing or empty at the first write) is gone after SECURITY_LOG_KEEP rotations, one fewer than a start in the log itself: a false `dropped` at exactly 4. New flag SECURITY_ANCHOR_START_OLD; verify allows one rotation fewer. KTEST `security_verify_anchor_survives_a_dead_writer_busy_and_lost_ends`; each part was run with its fix taken out and failed (CHANGED 0x10; no BUSY; no LOST; `result=broken anchor=dropped`). **Full-test follow-up (22 December 2026):** the kernel knew the store by its path alone, so a different volume mounted where the store was inherited the old volume's records and its logs read as "changed" (three log tests failed in the full run, their RAM disks at one path). The record now belongs to the store's volume: the same mount attached again keeps it, a FAT/exFAT volume mounted again with the same serial keeps it, anything else starts over with a log line (`trust_attach`). A volume with no serial of its own (ext4, the RAM file system) mounted again starts over too, so on ext4 a store taken away and brought back within the boot is checked by its links alone: an ext4 volume id would close that. KTEST security_log_record_is_the_volumes_not_the_paths (fails without the fix) | G8c | in part |
| K440 | Up to 3 lines or 2 KiB added by hand at the very end of a log are attested by the next write as an interrupted write (verify names each such place). Tighten: attest only after an unclean shutdown **Done:** the writers attest stray bytes only where a write can have been cut (`security/store.c`, "WHICH STRAY BYTES ARE ATTESTED"): the first write to a log after a stop that was not clean, or after a write to that log failed or its writer died (securityk mid-request: -EPIPE) in this start. The kernel tells securityk per request (`SECURITY_REQUEST_ATTEST` or'd into APPEND's kind); its own writer judges the same way. A clean shutdown (`storage_shutdown` -> `security_logs_close`) stops handing out log lines, waits up to 2 s for a write the service is doing, and writes the store's `logs-closed` file unless one may still be cut or a log waits to be attested; the attach reads it and takes it away (synced) before any log is written. Its limit, said in log_chain.h, AGENTS.md and SAFE_SAVING.md: whoever can write the disk elsewhere can remove that file as they can recompute the chain. KTEST `security_logs_attest_cut_lines_only_after_an_unclean_stop` (a hand's line during a run, after a clean stop, after an unclean one, after a failed write; the close refused while a log waits or the service writes, the file written, appends refused after it, read and removed at the next attach); `security_logs_are_one_chain_through_rotation_and_power_cuts` updated (its power cut is now followed by a start after an unclean stop) | G8c | done |
| K441 | ~~Software AES-XTS is 2.9-4.8x slower (constant-time) under QEMU, so the crypt/vault tests run slower. Next: a smaller S-box circuit (Boyar-Peralta or Canright), or run those tests also with TEST_CPU=max~~ **Done (22 December 2026):** the bitsliced S-box is Boyar and Peralta's 113-gate circuit (32 AND, 77 XOR, 4 XNOR; "A depth-16 circuit for the AES S-box", 2011), written from the paper and credited in src/lib/aes.c, in place of the inversion by squarings and multiplications; the inverse S-box is the same circuit between two inverse affine maps (S^-1 = A^-1 . S . A^-1). Still constant-time: no table, no branch, no index from a secret. Checked on the host for all 256 bytes both ways (ASan/UBSan) and by the existing KTESTs: `aes_bitsliced_sbox_matches_its_definition` (exhaustive), the XTS and AES-128 known answers, software against AES-NI, key wrap; 11/11 and the crypt tests. `bench_ab.sh` 3 boots a side (median, ns): `aes_xts_4k_encrypt_software` 4.05M -> 338k (-92 %), `aes_xts_4k_decrypt_software` 4.14M -> 736k (-82 %), `aes128_block_software` 51.2k -> 9.4k (-82 %) - software XTS is now faster than the old table code was (571k/962k). Build machine, one 64-lane S-box: 458-491 ns -> 22-33 ns | G8c | done |
| K442 | The crc32 tables are built lazily: two first users can race (they write the same values). Build them at compile time or at boot | G8c | done (wip/debt-K442): compile-time constant tables in src/lib/crc32_table.h (CRC-32 and CRC-32C), used by src/lib/crc32.c and by user/gfx's gfx_crc32, which had its own lazy, non-atomic copy; constants rather than boot-time init because the code also runs in user programs, the musl bridge, host checks and fuzzers. Tests rebuild every entry from the polynomials: KTEST crc32_tables_match_their_polynomials (also CRC-32C's 0xE3069283) and lib_test's test_crc32 (CRC-32 "123456789" = 0xCBF43926, every split point); a corrupted entry fails 47 checks. `make host-tests` passes; `test-one KTEST=crc32,gpt,imgview_passes,kondensar_reads,ext4` 34/34. No crc32 benchmark exists; on the build machine 4 KiB takes the same (11.5 vs 11.5 us) |
| K443 | ~~kprintf_capture's state is unsynchronised~~ **Done:** one owner (the capturing thread's id, claimed by compare-and-swap; only the owner touches the buffer); a second start or a stranger's stop is refused (false), a thread that ends frees its capture; KTESTs `kprintf_capture_*` in `src/lib/kprintf_test.c` | G8c | done |
| K444 | Log records take their source from the message's "Name: " start; an explicit subsystem argument would be exact. The history holds 384 entries **Done:** `klog_from(level, source, format, ...)` (lib/klog.h): the record's source is exactly the one given (cut to 31 bytes) and its text exactly the message, while the screen, the serial port and `log` still show "source: message". The compatible path stays: `klog` keeps the "Name: " rule, so the kernel's many fixed "Timer: ..." lines are unchanged (no mechanical rewrite of every caller); each history entry now remembers how much of its text is the source's prefix, instead of klog_entries guessing it again. Converted where the rule could be wrong: the program log (SYS_LOG), whose tag holds a program's file name - a name with '(' or '+' or longer than a source had no source at all, and a program's own text could look like one. KTESTs klog_from_gives_the_record_its_source_exactly, and a_program_logs_tagged_capped_and_rate_limited_lines checks the records' source and text. The history still holds 384 entries (unchanged; enough for a boot and its later messages) | G8c | done |
| K445 | QEMU benchmarks are sensitive to code layout (kvformat crossing a page boundary moved ksnprintf by ~20%) | G8c | open |
| K446 | Legion: AES-NI XTS speed; `security verify` on the real store after the first G8c boot; the console fence's cost **`security verify` seen on the Legion (owner, 22 December 2026, signed ISO 6fd92ef):** on the real store, security.log intact (4 linked lines, 1 file) and in agreement with the kernel's record of the start (K439). Still to measure there: the AES-NI XTS speed and the console fence's cost (a benchmark boot) | G8c | open (Legion) |
| K447 | Network adapters started side by side are named in the order they register: two adapters of one kind can swap eth0/eth1 (or wlan0/wlan1) between boots. Name by PCI position among the adapters a driver claims **Done:** an adapter's N in ethN/wlanN is its place by PCI address (bus, slot, function) among the network cards of its kind that a driver claims by its IDs alone (`e1000_claims`, `rtl8168_claims`, `iwl_claims`, the probes' own first step now; `netdev_claims`), found from the adapter's location; a claimed card whose start failed keeps its number free, so a failing card never moves the next one's name (and its firewall profile) onto its own. An adapter that is no claimed card (a test's) gets the first free number past the claimed ones. The rule is a pure function (`netdev_pick_number`); KTEST `netdev_names_follow_the_pci_address_not_the_start_order` registers four cards in both orders, a failed card, numbers taken, and checks QEMU's e1000 is still eth0. Not seen on hardware with two cards of a kind (the Legion has one of each) | G3b | done |
| K448 | ~~A contained stage's warning repeats itself ("...; the boot goes on without it. The boot goes on (an optional stage)"), as before G3b; such a stage is also logged "over its deadline" by about 10 ms because the wait ends at the deadline~~ **Done:** the problem text says what happened and the class's line says once that the boot goes on (`boot_stage_problem_line`, `boot_stage_left_behind_problem`); workers' deadlines count from the stage's start, and a stage whose waits were cut is late only if its own work before them overran (`boot_stage_ended_late`), else logged "stopped waiting at its deadline". KTESTs in `src/boot/boot_stage_test.c` | G3b | done |
| K449 | Legion: the `boot` command's "Boot stages" section and the side-by-side start of the NVMe disk and the RTL8168/AX201 adapters **Seen on the Legion (owner, 22 December 2026, signed ISO 6fd92ef, Secure Boot on, 200 boot files verified):** `boot` shows every stage in time, the kernel ready 1514 ms after its first instruction; the storage workers side by side (ahci 1271 -> 1376 ms, nvme 1271 -> 1296 ms) and the network workers side by side (net0 00:14.3, the AX201, 1379 -> 1386 ms; net1 07:00.0, the RTL8168H, 1379 -> 1497 ms); IOMMU on, 2 units, 0 faults; TSC 2496 MHz, the HPET agreeing within 4 ppm | G3b | done |
| K450 | mm_cpu_cache_pages_in_another_cpus_cache_are_handed_out_before_failing fails now and then on 1 CPU in the G1b targeted set (second repeat): free pages end 38-48 above the start, with 52 deferred at the end and 0 at the start; not reproduced in subsets. Find what is counted free twice or released late  Looked at again (wip/debt-kern5c, 22 December 2026), not reproduced: KTEST=mm_cpu_cache REPEAT=10 (70/70) and KTEST=dma_,vmm_,page_cache_,mm_cpu_cache REPEAT=3 (the cache test 3/3) on 1 CPU, with every vmm_free in the test's window logged: the only one was the helper thread's own 4-page stack (finish_switch), deferred 0 at the start each time. So nothing in the test itself counts a page twice; the 52 deferred pages of the failure were freed in the window by something else that had them before it (a kernel block freed through vmm_free, or a program's pages). K510 found one such thing (an ended program's sound, now waited for in mem_snapshot_now); this test counts free pages itself and waits only for the firewall. Not changed without a reproduction: next time it fails, log the vmm_free callers in the window (the patch used is easy to remake: a ring of callers in vmm_free, printed by the test). Seen again (24 December 2026, wip/media-int, plain run on ec1bacd): `mm_stress_four_threads_take_and_give_back_every_kind_of_memory` (test 141) ended one kernel page table short (tables 7/6, free pages 44791/44791, deferred 0/0): a table freed in the window and its page taken by someone else at once; 3/3 when rerun **Fixed (25 December 2026, wip/debt-easy-e): test measurement, not a leak.** (1) mm_stress's "tables 7/6, free pages equal": the free-page count and the kernel-table census were read one after the other, and a kernel block freed by another thread in between (vmm_free, under kernel_space.lock) turned its page table from "table" into "freeable, counted as free" (vmm.c, WHAT EACH KVA TABLE HOLDS) after the free count was taken: the page was in neither count, exactly one table short with free pages equal. `vmm_kva_table_census` now takes the page allocator's statistics in the same hold of the kernel area's lock (the lock order vmm_free already uses); mm_stress and every leak snapshot (`mem_snapshot_now`) read both that way (leakcheck.h, 10.). (2) mm_cpu_cache's "free pages 38-48 above the start, 52 deferred": 52 = 13 four-page thread stacks freed by someone else in its window - the test counted raw free pages after only the firewall's save. It now counts at rest like the leak tests (`mem_snapshot_now` / `mem_settle_like_apart_from_disk_cache`: kernel tables, caches in use and slab pages as in use), and every snapshot first waits (at most 3 s) for programs being taken apart (`process_ending_count`: alive, but ending or killed) besides ended threads - `mem_wait_for_ended_work`, which mm_stress calls before both its counts (also K590's suspected cause; K590 not closed without its reproduction). Not reproduced before the change (as in the earlier look), so the proof is the code path; after: `test-one KTEST=mm_stress,mm_cpu_cache_pages_in_another REPEAT=10` 20/20 on 1 CPU and 20/20 on 4, and every test of the full run's order up to mm_stress (`ktest.until=mm_stress_four_threads...`) 141/141 on 1 CPU and 141/141 on 4 **Review fixes (25 December 2026, fresh review F2, F3):** `mem_settle_like` retried with `mem_snapshot_now` every 20 ms, and each call ran every wait again (the firewall, sound, programs being taken apart up to 3 s, ended threads), so a settle that never matched ran far over its time-out. The waits now run once per settle (in `mem_settle`); the retries read only the counts. New KTEST `mem_settle_like_waits_for_ended_work_once_and_keeps_its_time_out` (a 300 ms settle on counts that can't match: one wait; the old code ran it 16 times). When the wait for programs being taken apart runs out, the number still ending is now printed, as the comment said. `KTEST=rtc_,clock_,the_clock,mm_,leak,mem_settle,give_back REPEAT=2`: 152/152 on 1 CPU and 152/152 on 4 (the settle test 311-315 ms) | G1b | done |
| K451 | page_cache_a_volume_unmounted_while_every_cache_syncs hits the busy window only with several CPUs (0 refusals on 1 CPU); a sync hook would make it certain  **Done:** page_cache_set_sync_all_hook_for_tests(hook, fs): page_cache_sync_all calls the hook with how many of fs's caches it holds, after taking them and before syncing any. In every other round the test holds a mapping's reference on the file's cache (without one, write_mapped's last put writes the changes back at once and the cache is idle before any sync can take it), arms the hook, waits until the syncer holds the cache, then ends the mapping, closes the file and unmounts: -EBUSY every time, then the release and a clean unmount. New checks: 12 of 12 rounds held and refused. KTEST=page_cache_ REPEAT=3: 30/30 on 1 CPU (before: 0 refusals there) and on 4 CPUs | G1b | done |
| K452 | Size the PMM (64/32) and heap (8 KiB per class) CPU caches from the new counters, on the Legion under a desktop load **Judged on the Legion (owner, 22 December 2026, signed ISO 6fd92ef):** after a fresh start, pages 97.9 % / heap 99.3 % served; after 60 minutes of light use with 11 programs (desktop, video, files, sysmon, terminal), pages 97.8 % (1,374,030 hits, 30,884 misses; 30,884 refills, 28,556 drains), heap 99.5 % (2,646,848 hits, 13,376 misses; 13,376 refills, 10,037 drains); 235 MiB in use, peak 503 MiB, 0 heap failures. Verdict: the sizes stay (64/32 pages, 8 KiB a heap class): misses are about 2 % and 0.5 %, and drains stay below refills, so a bigger cache would only hold more idle memory per CPU. Look again if a heavier load (builds, many apps) shows pages below 95 % | G1b | done |
| K453 | The newcomer-fairness test is probabilistic against the old code (the old code passed it 1 run in 3 at the 30% bound) **Done (wip/debt-fs6):** the stride rule is now three pure functions that sched.c's run queues use (`sched_stride_charge`, `sched_join_pass` - what rq_pass_now computes - and `sched_stride_pick` - rq_pop's choice; sched_internal.h), and the new KTEST `a_level_joining_after_a_lone_run_joins_at_the_running_levels_time` runs them on a model queue: LOW alone for 1.5 s, then IDLE joins and they share 10 ms slices for 200 ms. IDLE must join at LOW's pass plus its capped run and get exactly 4 of the 20 slices; the old rule (join at the last turn's pass) gives it all 20, every time. Also: nothing running joins at the last turn's pass, the cap, the pick's tie rule. The live timing test stays as the end-to-end check | G2b | done |
| K454 | Legion: the DMA record states behind the real VT-d (NVMe, AHCI, Wi-Fi), the `mem` "CPU caches" lines **Seen on the Legion (owner, 22 December 2026, signed ISO 6fd92ef):** `mem` "CPU caches": pages 97.9 % served (331,138 hits, 6,966 misses; 6,966 refills, 5,246 drains), heap 99.3 % (839,788 hits, 5,587 misses; 5,587 refills, 2,521 drains); heap 0 failures, 0 bytes broken, 202 MiB in use of 15 GiB with the desktop, a terminal and the video player. The DMA records behind the real VT-d: NVMe, AHCI and the AX201 started with the IOMMU on (2 units) and 0 faults (`boot`), and the video played from disk; Wi-Fi traffic itself was not part of the check | G1b | done |
| K455 | Semaphore barging: longest wait 320-400 ms on 1 CPU and 140-290 ms on 2 (six threads, two permits, QEMU); turns per thread differ up to 7x on 1 CPU. Measure on the Legion; make a fair (handoff) semaphore if a user shows the need **Fixed (25 December 2026, wip/debt-easy-e): permits are handed out in arrival order.** Not a design choice that had to stay: semaphore.h said "make one when something needs it", and ACPICA's semaphores (AML `Acquire`/`Wait` with time-outs, several threads) can be overtaken without bound by barging; every other user signals one waiter, where handing off changes nothing. `semaphore_up` with waiters now takes the longest waiter out of the line, marks it `handed` and wakes it (no permit counted, so nobody can take it first; Linux's semaphore does the same); each waiter sleeps on its own wait queue on its stack (as mutex.c and futex.c); a timed wait that runs out leaves the line unless the permit was handed to it at that moment (then it keeps it). The fast paths are unchanged (one lock, one store). New KTEST `semaphore_permits_go_to_waiters_in_arrival_order` (four waiters lined up, a fifth timed one leaves the line; a trydown right after an up must find nothing; each permit goes to the next in line) and `semaphore_longest_wait_under_sustained_arrivals_is_bounded` now also checks turns per thread within 2x. Before (old semaphore, 1 CPU): longest wait 297 ms, turns 3037-6826, a trydown took the handed permit and the waiters came back 0 3 1 2 - both tests fail. After: 1 CPU longest 1.2-5.9 ms, turns 3501-3957; 4 CPUs longest 5.3-15.4 ms (was 4-5 ms), turns 1034-1349. `test-one KTEST=sync_,semaphore,mutex,acpi_,tickless REPEAT=2` 74/74 on 1 CPU and 74/74 on 4. `bench_ab.sh` 5 boots a side, KBENCH=sched_locks,drivers_power: 1 better, 0 worse, 12 the same (semaphore_uncontended 254 -> 210 ns, wake_pair 68.3k -> 43.1k ns within the noise). Reviewed by a fresh agent (25 December 2026): correct | G2c | done |
| K456 | sched.switch round_trip_two_threads came out "worse" in the G2c A/B (53.8k -> 63.5k ns) with no G2c code on that path; run an A/A and measure again  **Done:** no fault found, nothing changed. A/A (22 December 2026): one sched bench ISO (KBENCH=sched, 09c1a02 plus this branch's work, none of it on the scheduler) against itself, `tools/bench_ab.sh` 5 boots a side, each boot under the QEMU lock, on a host also running another worktree's full `make test` (so the absolute numbers are not valid, only the spread): round_trip_two_threads 52.5k vs 81.8k ns (+56 %, ranges 4.3k-82.8k and 21.1k-84.9k) for the same kernel, against the G2c A/B's 53.8k -> 63.5k (+18 %). The case wakes a thread on another CPU out of its idle sleep (K364), so it measures QEMU's cross-vCPU timing more than the code; its _sync twin was 3.1k against 3.1k. bench_compare: 0 better, 0 worse, 36 the same | G2c | done |
| K457 | Legion: `cpus locks` under a desktop load, and MUTEX_SPIN_NS judged there (on QEMU spins succeed after about 2 us; 0.06 % hit the 50 us budget) **Seen on the Legion (owner, 22 December 2026, signed ISO 6fd92ef, desktop, terminal and video):** mutexes 386,791 spins, 362,219 (93.6 %) took the lock while spinning, 1,657 ns on average, 5,083 (1.3 %) out of budget, 24,572 slept, 3,620 handed over; spinlocks 634,042 contended, 826 ns on average; futexes 2,188,511 waits, 370,749 beside another futex's waiter, longest bucket 4. Verdict: MUTEX_SPIN_NS stays 50 us (spins succeed after about 1.7 us; 1.3 % reach the budget, so a longer one buys little and a shorter one would put the 93.6 % to sleep). One longest spinlock wait of 4.35 ms since boot is followed up in K527 | G2c | done |
| K527 | The Legion's `cpus locks` shows one spinlock wait of 4.35 ms since boot (owner, 22 December 2026; the average is 826 ns). A wait that long holds a CPU, often with interrupts off. Record which lock and which caller made the longest wait (and the longest hold) in sync_stats, show it in `cpus locks`, then fix the holder or move its work out of the lock; a KTEST for the record | G2c (K457) | open |
| K528 | A layout file installs into one ui only: `kui_layout_install` keeps the template ids in the layout and refuses a second install (`-EINVAL`), even after the first ui is destroyed (it then points at freed memory, never read). A designer showing one file in several previews, or an app that opens a window twice, needs it in any number of uis. Fix: `kui_layout_view` finds the file's templates by name in the ui it describes into (a small table per ui), so install only adds classes and templates (all or nothing, K523) and the layout holds no ui. The call's shape stays, so it can land after the freeze | TK8a | **done** (22 December 2026: each ui keeps the files installed in it by serial, with their first template id; install is all or nothing and refuses the same file twice in one ui with -EEXIST; up to KUI_MAX_LAYOUTS (32) files a ui; the layout holds no ui. Host test `test_install_many`: one file in two uis with different template ids, a reloaded file told apart, the limit) |
| K529 | A stale build: on wip/kui-tk8, after kui's headers changed several times, `make test-one KTEST=lua_apps_install_from_kapp_and_pass_their_selftests` failed with a wrong picture (lua-counter's hash 4087395199791f25) - also with kui put back to e985eda, and with kui put back to Development's a8cc2fd kui-lua crashed; Development itself passed, and after deleting build/musl/kovalen, build/musl/bin/kui-lua and the Lua .kapp files the branch passed (22 December 2026). Some step of the musl bridge -> kui-lua -> .kapp -> test disk chain is not rebuilt when it should be; the .d files and the rules looked right on a first read. Find it (make -d after touching kui/internal.h), fix the rule, and add a check that the runner in each Lua .kapp is the current build/kapps/kui-lua. Ruled out on a read (22 December 2026, later): the test disk (tests/run-tests.sh makes it fresh each run), the bridge's header dependencies (-MMD .d files, included), and kui-lua's rule (it depends on the bridge library, so a header change that rebuilds the library rebuilds and relinks it). `make -n` misleads here: libc.a's rule is FORCE'd, so a dry run shows everything rebuilt when a real run rebuilds nothing. Next: reproduce with a real run after changing one kui header **Fixed (23 December 2026):** the cause was the bridge's dependency files, which listed no Kovalen header at all: KOVALEN_MUSL_CFLAGS finds them through `-idirafter`, which makes them system headers to gcc, and `-MMD` leaves system headers out. So a kui header change rebuilt nothing in the bridge, and kui-lua was linked from objects built against the old header (a wrong picture, or a crash when a struct had moved). The bridge now uses `-MD` (user/musl/musl.mk), and the library is made only when kui's core.d lists kui/kui.h, the guard against it coming back. Checked: after touching user/kui/internal.h a real build rebuilt core.o, relinked kui-lua and repacked lua-counter.kapp. The runner check asked for above is not needed: make_kapp.py copies build/kapps/kui-lua whenever the package is made, and what was stale was the runner itself | TK8a | fixed |
| K530 | The inspector (TK8c) is the program's own switch today (`kui_set_inspect`): TOOLKIT.md 6c wants it off for installed apps unless the person turns it on, and an IDE must reach another program's window to inspect it. Needs a person's switch (Settings, per app, like the agent switch) and a transport through the desktop with the caller's identity checked by the kernel - the same path the agent transport needs (TK8a). Until then nothing outside the program can inspect it | TK8c | open |
| K531 | kui can grow only while it is static (TOOLKIT.md 7b): its readers ask for the size of every struct they were built with (`size < sizeof` refuses a smaller one), and `kui_part` holds a `kui_props` by value in a template's array, so a program built against 1.0 would not work with a shared 1.1 kui whose `kui_props` grew (1.1 added `.cursor`). Before kui is shared (TK8d's option B): readers take any size from 1.0's up and treat missing fields as zero, and `kui_template` gets a `part_size`. Also `struct kui_theme`: it has no size field, and 1.5 (TK9) appended `flags` after its arrays (its arrays had grown before), so a program built against an older kui passes a shorter theme to `kui_set_theme`; a shared kui needs a theme size (or a `kui_theme_v2`) first | TK8d | open |
| K532 | ~~The catalogue's property mask is 64 bits in a frozen struct (`kui_cat_element.props`), and 63 properties use it, so 1.1's `cursor` (an element's pointer shape) is in the C interface only, not in layout files, the catalogue or the Lua binding. Needs a call that reads an element's properties without the mask (`kui_catalog_element_has(element, property)`), then `cursor` and later properties in layout files~~ **Done (23 December 2026):** `cursor` is the 64th property (after the part-only ones, so no property's bit moved): layout files read and save it (`cursor="resize-lr"`), the catalogue lists it for every element (KUI_CATALOG.md), and the Lua binding takes it through the files' own code. New 1.1 call `kui_catalog_has(element, property)` reads an element's properties without the frozen mask, so a 65th property needs no new interface. Found on the way: two shifts by 64 once there were 64 properties (the part-property mask in layoutfile.c and a host test), caught by UBSan; now `KUI__ALL_PROPS`. A cursor shows only over an element that takes the pointer (written in kui.h and the catalogue). Tests: `test_cursor_in_files` (read, saved byte for byte, shown, an unknown shape refused; the call agrees with the mask for every element and property), kui-lua's "bad cursor" | TK7 | done |
| K533 | Terminal's text doesn't follow the window's scale (Settings > Appearance): the Mono font has only 14 and 16 points, drawn 1:1 in pixels, so at 150% the find bar, menu and dialogs grow and the text stays the same size - as before the move to kui. Needs Mono at more sizes (or a scaled outline font) and the grid measured in pixels from the scaled size | TK7 | open |
| K534 | Task Manager has no GPU column and no GPU card on Performance (Windows 11 shows both): the kernel keeps no GPU engine or video-memory counters for the Intel display it drives, and the NVIDIA GPU is off by default. Needs a per-engine busy counter and the memory the display holds (SYS_STATS), and a per-program share when programs submit GPU work | TK7 | open |
| K535 | Task Manager has no Users page (Windows 11: each signed-in account's CPU, memory, disk and network, sign out, switch to): sessionk runs one session at a time, so there is no second signed-in person to list or sign out. The per-account sums are in the process table already (uid); the page comes with more than one session | TK7 | open |
| K536 | Task Manager has no App history and no Power usage column (Windows 11: each app's CPU time and network over weeks; the energy it costs): the kernel keeps no accounting that outlives a program and no per-program energy estimate (only the package's RAPL, docs/POWER.md). Needs a per-app ledger kept across runs (a service, safe saving) and an energy model | TK7 | open |
| K537 | Task Manager has no Efficiency mode (Windows 11's EcoQoS: a program that runs slower to save power, its CPU kept at low clocks): the scheduler has priorities (Set priority works) but no hint that moves a program to E-cores or holds its clock. Needs a scheduler class for it, then the menu item | TK7 | open |
| K538 | Task Manager's columns can't be resized by dragging the headings' edges, only chosen (columns_layout gives each its width; Search does have splitters). Needs widths kept per column in taskmgr.conf, kui header splitters, and columns_layout taking the person's widths before it shares what is left | TK7 | **done** (25 December 2026): a kui splitter on each edge between two headings (Search's look; half its 8-point strip from each heading, so the cells keep their places): dragging (or an agent's value) sizes the column before it within 40-1200 points (Name 150-1200), a double-click gives it its usual width again, Reset columns forgets every width. `columns_layout` takes the person's widths first; Name still takes what is left, the columns not sized share any extra, the table still ends at the right edge. Kept in taskmgr.conf as `processes.widths = [cpu:90, name:240]` (only when changed; bad words ignored). Self-test: the layout with sized columns, the words both ways, a pointer drag (Memory's cells move), an agent's value, the minimum, the double-click. The Processes pictures changed (the splitters' lines between headings): the owner approved the lines between headings (25 December 2026). Windows fits a column to its contents on a double-click; here it is the usual width (K750) |
| K539 | Run new task starts a program only as the person (Windows 11's box has "Create this task with administrative privileges"): starting one as root needs the root dialog (TK5) to approve a PROCESS_SPAWN_AS for a program the person typed. Left out on purpose until that path is reviewed: never a way round the root dialog | TK7 | **done** (25 December 2026; owner: option A with B's limits): Run new task has "Create this task with administrative privileges" (the person's only), sent through the system's root dialog (`WM_ROOT_RUN_PROGRAM`). The root-dialog call has a version 2 (`struct login_root_run2`; version 1 works as before, and version 2's list job is version 1's list) with the job "run this program as root". portalk shows the exact program path and each argument before the password. Only a program of the boot image's /bin, not the session's or the services' own: checked as text in Task Manager, portalk and the kernel (`login_root_program_ok`), and by the kernel on the file it opens (`SPAWN_BOOT_IMAGE`: bootfs, read-only, /bin/NAME), so no installed .kapp, nothing outside /bin, no link or `..` trick. The kernel starts it as root, detached (nobody's child, own group, no standard handles), working folder /, root's own minimal environment; the dialog answers "started" and doesn't wait. A security log entry for each start and each refusal, the rule named (a line portalk refuses before asking is sent to the kernel without a password, which refuses and logs it). Agents never ask for it (their lot has no SYS_LOGIN; session.c's own check), and kui's `agent_gate` refuses every agent action in an on-screen window of a root program (the one place: agents have no desktop connection, and WM_WINDOW_ACTION is same-account or root). Fresh security review (25 December 2026), fixed with tests: the dialog's text is sized for the longest line and a line over 12 drawn lines (or too long for the text) is refused, never shown cut; each argument is shown in quotes; the kernel's "shown as it is" check is shared (`login_root_text_shown_ok`), so portalk names the right rule; a start is logged whole (every argument, in 40-byte parts); the started program gets no terminal (`SPAWN_NO_TERMINAL`). Owner (25 December 2026): first "block interpreters", then a short allow-list instead of a block-list: only taskmgr, settings, files, disks, sysmon, service, power, reboot and shutdown run as administrator; everything else is refused with the allow-list's own rule (the session's and services' own programs keep their never-rule). Arguments: no `--selftest...`/`--golden-out...`, none of Settings' app and account switches (the dialog's own jobs), no `sysmon --report FILE` or `power report [SECONDS] FILE` (they write the named file); no command that only prints (`--json`, `--print`, `--help`, `--preview`, `service` list/status/log, `power` alone or `power report`): a root task has no output, so these are refused up front saying so, and when a command-line tool (service, power, reboot, shutdown) is started the dialog and Task Manager say "Its output isn't shown here; to see it, use sudo in a terminal."; Files' FOLDER and --properties only open windows, taskmgr's and service's switches name services initk checks. One table in abi/syscall.h (`login_root_program_rule`, `login_root_arguments_rule`), the same words in the kernel, portalk and Task Manager. Tests: KTESTs root_dialog_v2_* (text rule, list job = version 1, detached start, a file not on the boot image, no terminal, the whole command line logged, the allow-list and the argument rules), the version-1 root_dialog tests unchanged, desktop_root_dialog_runs_a_system_program_as_root (allowed /bin/spin; a path trick and an installed app refused), agent_program_gets_only_its_lot (both version-2 jobs refused); the kui host test (agents refused in a root window); portalk's and Task Manager's self-tests. **Final fresh review (25 December 2026; owner chose the strict fix), each finding checked and fixed with a test:** (1, true, high) a root task's children escaped the allow-list (Task Manager's plain Run new task and Startup page, Files' running programs, Open with, Open terminal here, Compress, Settings' licence viewer and Keep your files): the kernel now marks the dialog's program `root_task` (`SPAWN_ROOT_TASK`), every descendant inherits it and can't drop it, and in every spawn path a marked process may start only the boot image's own /bin programs on the allow-list under the argument rules (`root_task_spawn_check` in proc/process.c; self-starts like `files FOLDER` and `files --properties` pass); each refusal is logged whole with its rule. A program reads its own mark (`PROCESS_DETAIL_ROOT_TASK`, `process_is_root_task`), and Task Manager (Run new task, Add a startup app), Files (opening programs and other programs' files, Open with, Open terminal here, Compress, Extract, Install) and Settings (licence viewer, Keep your files; now started by full /bin path, as are Disks and Task Manager) switch those off with "not available in a program run as administrator; use sudo in a terminal". KTESTs root_task_children_keep_to_the_allow_list (kosh refused and logged, Files allowed and marked, its child marked and held too) and root_task_mark_leaves_ordinary_root_alone; the three apps' self-tests. (2, true, low-medium) refusals logged in part: every refusal (rule, wrong password, a file not on the boot image, the list job) is now logged like a start - the rule, the program and each argument in 40-byte parts (`security_log_command`, `rootrun_log_refusal`); portalk hands every up-front refusal to the kernel as `LOGIN_ROOT_JOB_REFUSED` (no password, never a try, never a start; the kernel logs it with its own rule or the dialog's), and Task Manager no longer refuses by the dialog's rules itself: a command the dialog will refuse goes to it, so the refusal is shown there and logged (only lines Run can't read, an empty line, a dialog already asking and a line too long to send stay in Task Manager). KTEST root_dialog_refusals_are_logged_whole; desktop_root_dialog_runs_a_system_program_as_root now also refuses `/bin/files --selftest` and checks each refusal is logged whole and never as a password try. (3, true, low) a person's drag reached a root window (confused deputy): the desktop delivers a drag only to windows of the source's own account (`wm_drag_may_see`; root no longer sees every drag), and Files run as root refuses any drop but its own drags, saying why; the desktop's and Files' self-tests check both. Clipboard (the same confused deputy): the kernel already keeps the clipboard to the person logged in (`clipboard_may_use`: root in a person's session gets -EPERM), and Files run as root now also pastes only a clip root itself set (`paste_refused_as_root`: clipboard_info's owner and sequence, checked after reading), saying why; Files' self-test checks it. Writing as root stays a known property of these tools: see K751. Short final review (25 December 2026): the kernel gate holds; two log items fixed with tests. (a) A refusal could flood the 128-entry security ring: a logged command line now keeps to about 400 bytes (`SECURITY_LOG_COMMAND_PARTS`, 10 parts of 40), then one event with the line's whole length and one with its SHA-256 (`security_command_hash`: the program and each argument with its NUL), for starts and refusals alike; and a root task's refused starts are logged whole only for its first 4, then one count per 16 (`root_task_refusals`). KTESTs root_dialog_long_refusal_stays_within_the_log_cap, root_task_refusal_loop_keeps_the_log (50 refusals don't push out the start). (b) The REFUSED job now uses up the dialog's naming like a start (`rootrun_refused_job`), so the same portalk can't report or ask again; KTEST root_dialog_refused_job_uses_up_the_naming |
| K540 | Task Manager can't write a dump of a program (Windows 11's "Create dump file"): the kernel has no call that copies another program's memory out, and adding one is new attack surface (another account's memory, secrets). Needs a design and security review first | TK7 | open |
| K541 | Media keys and a system "now playing": `src/abi/input.h` has no consumer-control keys (HID usage page 0x0C: play/pause, next, previous, stop, volume, mute; the Legion's Fn keys as PS/2 E0 scancodes), and the desktop has no media session that would route them to the app playing or show its controls (lock screen, a flyout). Music answers Space, Ctrl+Left/Right, M and Up/Down in its window and has its tray menu (Play/Pause, Next, Previous, Show, Quit). Needs: the key codes in the input ABI and both keyboard paths, a desktop media session (one owner at a time, its title and state, the person's choice), then Music as its first user | TK7 | done in part (December 2026): the key codes and both keyboard paths. `abi/input.h` gains KEY_MEDIA_PLAY_PAUSE, KEY_MEDIA_NEXT, KEY_MEDIA_PREVIOUS, KEY_MEDIA_STOP, KEY_VOLUME_MUTE, KEY_VOLUME_UP and KEY_VOLUME_DOWN after v1's frozen KEY_COUNT (106 stays, as AUDIO_OP_COUNT did; the end is KEY_CODE_END); PS/2 set 1 E0 10/19/20/22/24/2E/30 (`input/scancode.c`); USB HID's consumer page 0x0C, as an array or as one-bit fields, bounded (`drivers/usb/hid.c`, `hid_consumer_to_key`); the names in `key_names.c`. The hub gives them only to a reader that opened with the new `INPUT_OPEN_MEDIA_KEYS` (the desktop does; a v1 program that sized a table by KEY_COUNT never sees one; the secure screen doesn't ask, as nothing there uses them yet), and the desktop never passes them to a window: Volume Up/Down move the master 5 % a press and repeat, Mute mutes and unmutes it, as the panel's speaker does. A consumer array's values index its listed usages when it lists them (Usage, Usage, ...), a range otherwise; a held USB Volume Up/Down repeats on the hub's timing as PS/2's does (fresh review, 25 December 2026). Tests: `scancode_decoder_*` (the E0 media codes, plain 22/30 still G/B), `hid_parses_media_keys_as_bits` and the NKRO test (an array of usages, release, AC Home ignored, a short report, a huge array bounded), `hid_media_arrays_index_their_listed_usages`, `hid_media_arrays_reach_a_long_lists_last_usages` (20 listed usages; the list holds all 64 the parser keeps, second review), `hid_volume_keys_repeat_when_held`, `input_hub_delivers_merges_and_limits` (not to a reader that didn't ask; press, repeat, release; past the end dropped), the shell scene's sound flyout checks (the volume keys, a held Mute, the track keys not the volume's). The media session is K761 (owner, 25 December 2026: designed later as its own small task; until then the track keys do nothing). While a program that didn't ask for them holds the input (a full-screen game), Volume and Mute do nothing: K762. Open: not yet on the Legion (its Fn keys' codes to check) |
| K542 | Dropping files on Music (to play or queue them) waits for kui's drag and drop (TK7 "still to come"); today they are opened from Files or the command line (`music FILE...`). **Done (25 December 2026, wip/debt-easy-b), the owner's choice (option A of three, 25 December 2026):** a drop anywhere plays the files at once, as `music FILE...` does (they become the queue, in order); on the Queue page they are added at the queue's end, and in an open playlist at its end (saved as any playlist change). Also the owner's: at most 1000 files a drop (`MUSIC_DROP_MAX`; more is refused whole, with the count); only MP3, FLAC and WAV, by the name and then by what the file is (`song_can_play`), any other refused with a message naming the file while the rest still go in; a folder is refused with a clear message (not opened whole: a later step, if the owner wants it); only a drag whose source allows a copy. No look of its own: as Paint does, the answer to the desktop (`kui_drag_answer`) and a line in the message strip ("Drop to play 2 files.", "... to the queue.", "... to NAME."), gone when the drag leaves. main.c (`on_drop`, `drop_files`; `music FILE...` and a drop share `take_file` and `play_opened`), listcmds.c `playlist_fill_open`, music.h. Music's self-test `drops`: play, queue, a playlist, a refused kind (by name, and a file named .mp3 that isn't one), a folder, 1001 refused and 1000 taken, a move-only drag, the hint and its leaving The owner (25 December 2026): no drop highlight; the hint line in the message strip is enough | TK7 | done |
| K543 | Music features not there yet: editing a song's tags and cover (needs tag writers for ID3v2, FLAC and WAV with safe saving), importing and exporting M3U/M3U8 playlists, an equaliser, a sleep timer, and the shuffled queue's original order across runs (the saved queue keeps the order it was in) | TK7 | open |
| K545 | Settings' pages are one static table (categories.c): an app from Kovalen-apps can't add a page of its own settings under Apps (`apps/APPNAME`). Needs the owner's design first: who may add a page, what it may describe (kui layout files, the app's own settings domain only), how it is kept from imitating a system page or reaching another app's settings, and the search over it | TK7 | open |
| K546 | Files has no tabs (Windows 11's File Explorer has them). It is one folder per window today (Open in new window); tabs need a strip of their own, each tab its own history, selection and folder task, and the window's state split per tab: a larger change than TK7's move, left out on purpose rather than half done | TK7 Files | open |
| K547 | Files has no details pane (Alt+Shift+P: a picture's preview, a file's size, dates, owner and permissions beside the list). Properties has the same facts today; the pane needs previews (pictures through Photos' decoders, text's first lines) read as tasks, bounded in size | TK7 Files | open |
| K548 | Files sorts but doesn't group (Windows' Group by: name's first letter, date as Today / Earlier this week, type, size bands). kui's list has no group headers yet; it needs a header row kind that keyboard and the meaning tree skip properly | TK7 Files | open |
| K549 | Pasting never overwrites: a name that is taken gets "(2)" (free_destination), so there is no Replace / Skip / Keep both question as in Windows. On purpose for now: Replace deletes the old file, which must be the person's choice (`KUI_PERSON_ONLY`) and must be safe against power cuts (replace in one step, docs/SAFE_SAVING.md). Needs the question asked from the worker mid-job (a task that waits for the window's answer) | TK7 Files | open |
| K550 | Undo in Files keeps the last 8 changes of one window, 4096 things each, while it is open: no Redo (Ctrl+Y), no undo across windows or after a restart, and a move whose items came from several folders (Recent, Starred) is not offered. A shared, saved undo log would be the system's (with the agents' action records, docs/AGENTS.md) | TK7 Files | **done in part** (25 December 2026): **Redo** (Ctrl+Y, "Redo ..." under "Undo ..." in the folder's menu, an agent's command `Redo`): an undo is recorded as a change itself and that record is what Redo runs (undoing a copy moves it to the Trash, redoing it restores it); any new change empties the redo list, as Windows does; a redo that moves things to the Trash is the person's, as such an undo is. **A move from several folders** (Recent, Starred) is offered too: records keep a folder per item when they differ, and the undo's transfer job takes a folder per item (`file_job.dests`). **A restore from the Trash** is recorded, so it can be undone (moved to the Trash again; the job keeps where each one went, `file_job.restored`). Self-test: Redo of a rename, a new folder, a move to the Trash (an agent refused, the person's Ctrl+Y) and a two-folder move undone, redone and undone again. **Left, on purpose:** undo across windows and after a restart - a shared, saved undo log is the system's, with the agents' action records (docs/AGENTS.md): a design for the owner, not Files alone |
| K551 | ~~`files --json` lists one folder; an agent can't ask Files for its Trash with each item's origin, the starred and recent lists, or search a tree. Add them as keys of version 1 (only added, never changed) when an agent needs them~~ **Done (25 December 2026, wip/debt-easy-d)**: `files --json --trash [TRASH]` (each item's "origin", null for a damaged note; no Trash yet is an empty one), `--starred` / `--recent` ("path" per item, gone paths left out, Recent with Notepad's after Files' own; `--settings DIR` for another settings folder), `--search TEXT [FOLDER]` (the tree, any case, links listed never followed, at most 64 deep and 100000 folders, "searched"/"unreadable"/"truncated" said); every output now says "view"; nothing else changed. main.c's Recent merge shared with the window (`files_saved_paths`). `files --selftest` checks each view, a damaged Trash note, a missing Trash, the plain view's keys and five wrong calls; docs/AI.md, README | TK7 Files | done |
| K552 | Open with several items selected opens only the focused one (Windows opens each). Opening many at once needs a limit and a question (starting 200 programs by accident), and an agent's Open of several programs is the person's anyway | TK7 Files | **done** (25 December 2026): Open (Enter, a double-click, the menu) with several selected opens each - a file with what suits it, a folder in a new Files window. More than 15 (OPEN_MANY_ASK, Windows' number) asks "Open N items?" first, and only the person may say yes (`dialog_ask_person`: the first button KUI_PERSON_ONLY, not red); more than Files keeps track of (MAX_CHILDREN, now 64) is refused before anything starts, saying how many it can open; a program among them refuses an agent's Open as a whole (checked as it runs, and marked for kui by a cached look over the selection); nothing opens in the Trash, and without the desktop only the focused one does. Self-test: three opened by an agent, an agent refused with a disguised program among them, 17 asked (an agent's yes refused, Cancel, the person's yes), 66 refused. Security review (25 December 2026): an agent's list keeps who asked, and each item is checked again as it opens as that asker, so a file swapped for a program while the person reads the question is never run, even after the person's yes (self-test: an agent's 17 with one swapped, 16 opened) |
| K556 | Notepad has one document per window; Windows 11's Notepad has tabs. Tabs need a kui tab strip with close buttons and reordering by dragging (kui's drag and drop is TK7 "still to come"), and Notepad's document, undo, recovery file and file watch made per tab. Today a second file opens in a second Notepad | TK7 | open |
| K557 | Notepad doesn't bring back the documents and unsaved texts of the last session by itself (Windows 11 does); it offers recovery files after a crash only. Depends on K556 (a session is a set of tabs) and on where unsaved text may be kept (the recovery folder is the person's, /config) | TK7 | open |
| K558 | No spelling check in Notepad: no dictionary library with a fitting licence is ported (Hunspell is MPL/LGPL/GPL tri-licensed; its dictionaries vary), and kui's text has no squiggle underline. Needs a library choice (PLAN.md section 7) and a kui text decoration | TK7 | open |
| K559 | ~~Notepad reads and writes UTF-8 only (with or without a byte order mark; other bytes kept exactly and shown as boxes). Windows 11 opens and saves UTF-16 LE/BE and ANSI (Windows-1252) too. Needs the decoders, an "Encoding" choice in Save as and the status bar, and a check that a round trip keeps every byte~~ **Done in part (25 December 2026, wip/debt-easy-d)**: `notepad/encoding.c` detects (byte order marks; UTF-16 without one only when every sign agrees; Windows-1252 when not UTF-8 and without one multi-byte character), decodes and encodes UTF-8, UTF-8 with BOM, UTF-16 LE/BE and Windows-1252; every file opened saves back byte for byte (lone surrogates, 1252's five undefined bytes and UTF-16 without its mark included; chosen from the menu, UTF-16 is written with its mark); detection stops early on plain text and skips ASCII eight bytes at a time (the self-test's 50 MB load: 3.8-5.9 s with the first version of the detection, 1.2 s now, in QEMU; Development's own time not measured); text an encoding can't hold is refused at save with its line and character, the file unchanged. The encoding is in the status bar and chosen in the Format menu (five items in place of "Byte order mark", the person's); recovery files keep it. Tests: `notepad_encoding_test` (2052 checks), the fuzzer `fuzz-notepad` (round trip and refusal place on any bytes, pieces cut anywhere), `notepad --selftest` (round trips of each encoding, conversions with CRLF, refusals, a 100 KB UTF-16 BE file across the save's blocks). **Open: the choice inside the Save as dialog** - the system file chooser (kui_choose, API 1.0) has no place for an app's option; adding one changes the system dialog's look and the portal's contract, so it waits for the owner **Owner's decision (25 December 2026):** the encoding is chosen in Notepad's Format menu; the system Save as dialog (kui_choose, API 1.0) gets no app option, so no Encoding choice inside it. Done | TK7 | done |
| K560 | Notepad's Format > Font (23 December 2026, the owner's request) offers the font pack's real Mono sizes (12, 14, 16, 20, 24) with a preview and word wrap; Sans (Inter) and bold are shown unavailable, because the editor lays text out in columns of one width (columns.c, view.c: the caret, wrapping, the 10 MB-line checkpoints and Ln/Col all count cells) and the pack has no bold Mono. Left: a proportional layout for the editor (pixel widths in the column cache, kept as fast) so Sans and SemiBold can be chosen, then new open-licensed families (a serif, a programming mono with bold and italic; the owner: a later step) | TK7 | open |
| K561 | Notepad's text is one kui custom element: the meaning tree has a "Text shown" summary (the caret, the selection and the rows on screen), not a text element with ranges an agent or a screen reader could walk or select in. TOOLKIT.md 6d addition 6 (a document text element for big texts) needs the owner's design first | TK8a | open |
| K566 | `kui_act_value` takes sliders, splitters, lists, calendars and share bars but not a spin box (KUI_SPINBOX): an agent can't set System Monitor's amber band (or any spin box) by value, only a person can type or step it. Add the spin box to kui_act_value (clamped to .min-.max in .step, as a slider) in a kui 1.x step. **Done (25 December 2026, wip/debt-easy-b):** the row held (kui_act_value answered `-ENOSYS` for a spin box, and System Monitor's self-test handed the page a made-up message). `kui_act_value` now takes a spin box as if the value were typed and Enter pressed (edit.c `kui__spin_set`, sharing `spin_send` with the keys): clamped to .min-.max (a time picker to 00:00-23:59) and, unlike the row's guess, not moved onto .step, because a person's typed value isn't either and an agent should do what a person can; the message carries the caller's source and agent (the keys' path still says PERSON); refusals as a slider's (disabled, no .msg, person-only and the agent gates, past 32 bits, a full queue `-ENOSPC`). The meaning tree says `actions=set,step` for a spin box (was `step`). kui.h, meaning.c and docs/TOOLKIT.md ("Built in 1.7"). Tests: kui_core_test (the sample's Copies box: clamped both ways, the agent's message, drawn at once, the meaning line; `test_spin_box_value`: not snapped to a step, the program's source, a time picker kept to a day, disabled, no message, person-only, a full queue; 10 checks fail without the fix), System Monitor's self-test sets the amber band by `kui_act_value` (30, then 80 kept to 50, the meaning line) | TK7 (System Monitor) | done |
| K567 | System Monitor features not there yet (Windows 11's Performance Monitor, HWiNFO): logging chosen sensors to a CSV file over time, a notification when a sensor leaves its range while the window is closed (needs a background part and the desktop's notifications), limits a person sets per sensor, sensors pinned to the Summary or the tray | TK7 (System Monitor) | **done in part** (25 December 2026): **logging chosen sensors to a CSV file** (sensorlog.c): "Log this sensor" in a sensor's panel (at most 16, kept as `log.sensors`), "Log N" / "Stop log" in the Sensors toolbar (and an agent's command): one row per sample to ~/Documents/sysmon-log-YYYYMMDD-HHMMSS.csv, columns named by device, name and unit, values in the sensor's unit (°C always), an empty field without a reading, quoted CSV and never a formula; kept in memory up to 2 MB and saved with file_save_atomic by a kui task every 15 s, at Stop and when the window closes, so a power cut leaves whole rows; at the limit it stops and says so. Self-test: the columns and quoting, a row, one row per sample, the limit, a save read back, the window's controls. **Left:** a notification while the window is closed (needs a background part and the desktop's notifications), limits a person sets per sensor and sensors pinned to the Summary or the tray (what they look like and do is the owner's choice); logging runs only while the window is open |
| K568 | The desktop's in-place rename field (icons.c) still uses look_edit, not kui: it is drawn on the wallpaper, not in a window of its own, so it needs a kui_ui painted into the icon's cell (the dialogs' way, dialogs.c) | TK7 (desktop dialogs) | open |
| K569 | The Run box has no Browse... (the desktop can't yet ask portalk's file chooser for itself; it is the go-between for everyone else's). ~~No completion of program names as you type~~ done by the Run box redesign (25 December 2026: Best match, /bin's programs and paths as you type) | TK7 (desktop dialogs) | in part |
| K570 | **Kovalen Look** (the owner's design, 23 December 2026; shell stage 5, after the panel's items and position): a panel option, with the panel at the top only (greyed out otherwise). When a kui window is maximized and focused, its title bar is hidden; its menu bar's titles (File, Edit ...) move into the panel after the open-apps button, and small minimize / maximize / close buttons sit at the panel's right, before the tray; titles that don't fit go into a "⋯" menu. Owner's answers: maximized windows only (a normal window keeps its own title bar and menu bar); restore by double-clicking the panel's empty part and by dragging down from the app's name, both; while a window is in this mode the panel's "Applications" text becomes the app's name, and goes back to "Applications" when it leaves it (it also says whose menus are shown - an app can't pass its menus off as the system's). Design: kui's runtime tells the desktop the menu titles (id, text, enabled) when a window enters the mode and when they change; the panel draws them in the shell's theme; a click tells the app to open that menu at x, and the app draws its own kui menu at the top of its maximized window, right under the panel (ticks, submenus, shortcuts unchanged); the "⋯" menu opens the hidden titles as submenus; Alt and F10 open the panel's menus; kui hides the in-window menu bar meanwhile. Limits: only the focused maximized window; the title count and length capped; the panel's own items never covered; agents keep using kui_act as now. Apps not on kui (Paint, Photos) keep their menu bar in the window. Estimate 2,500-3,500 lines with tests. **Built (23 December 2026, wip/kui-tk8):** protocol WM_MENUBAR (32; up to 10 titles of 19 bytes, flags enabled/open/focused, the access key's byte) and WM_EV_MENUBAR (131; each title's menu x and the menus' top) / WM_EV_MENU_OPEN (132; a title, or -1 to close), wm_window_set_menubar (sent only on a change); kui's runner publishes the bar's titles after each paint and hosts the bar (kui__menubar, kui__menubar_host: the bar takes no room; kui__menubar_open: the person's press, the focus left alone; a hosted title's menu hangs at the panel's x and top); the desktop's klook.c (the window: the topmost one shown, maximized, not full screen, with a menu bar; titles after the start zone; the centre zone's items (the clock, by default) step aside while an app is in the look, so the middle is all the menus' (owner, 23 December 2026); small touching buttons before the end zone; overflow under "...", a desktop menu; the app's name on the Applications button; texts cleaned of control bytes, cut to fit; a click elsewhere on the panel closes the app's menu; moving along the titles with a menu open switches menus; double-click on an empty part restores; dragging the name down takes the window off as a title bar would); `[panel] kovalen_look` with Settings > Panel > "Kovalen Look" (person-only, greyed unless at the top); `panel --json` gives kovalen_look and kovalen_look_in_use. Differences from the plan: the "..." menu opens a title's own menu (not submenus); with an auto-hiding panel the menus hang below where it comes out. Tests: kui host test (titles, hosting, the person's press, placement, close, F10 focus, refusals), the shell scene's 4 pictures (stand-in kui app: shell-look, -file, -view light, -more), Settings' person-only gate, the panel command's keys. The owner approved the look (23 December 2026). Only the window's first menu bar goes to the panel (owner, 23 December 2026, for large apps with two or three bars): the others stay in the window, keep their room and open their menus there (kui host test with two bars). An app with no menu bar merges too (owner, 23 December 2026: a game or a viewer maximized loses its title bar, its name and window buttons go to the panel, the clock stays in the centre); the desktop's own windows never enter (shell scene shot shell-look-none and its checks); the owner approved the picture, 23 December 2026). **On the Legion (owner, 23 December 2026, signed ISO cef9270):** the look with the panel at the top and maximized apps with menus works; the window buttons are right as they are. Not yet: a test with real Notepad on a desktop; on the Legion, an app with no menu bar | Shell | built, approved; checked on the Legion (apps with menus) |
| K572 | A `KUI_SEGMENT` drawn by an app's own template still gets kui's hairline between two unchosen neighbours (paint.c `segment_hairline`), so the template doesn't own its whole look. Paint's ribbon uses `KUI_RADIO` (the same keys and messages) to avoid it. Fix in kui: no hairline when the control has an app template. **Done (25 December 2026, wip/debt-easy-b):** the row held (paint.c `segment_hairline` looked only at kind and chosen). It now draws the hairline only when both segments of the pair are drawn by the built-in template: if either has a valid app template (`.template_id`, or `template=` in a file) that template owns the edge. Built-in segments are unchanged, so every picture (kui_core_test's and the apps') is the same; no app has a templated segment today, and Paint's ribbon stays on `KUI_RADIO` (moving it would change its pictures for nothing). docs/TOOLKIT.md ("Built in 1.7"), docs/DEFAULT_LOOK.md. Host test: kui_core_test `test_segment_template_owns_hairline` (built-in: the hairline; all templated, and only the left neighbour templated: none; fails without the fix) | TK7 | done |
| K573 | ~~Paint's Colours group can't fold: under about 830 points wide every other group is one button and the palette and Edit colours are clipped at the window's right (as before the move). A Colours drop-down (the palette in a menu) would fix it~~ Fixed (25 December 2026, wip/menus): the Colours group folds last, into a Colours button whose drop-down holds Colour 1 and 2, the palette and custom colours (Tab reaches them; a pick closes the menu) and Edit colours. Paint's self-test `test_colours_fold` at 560 points. | TK7 | fixed |
| K574 | ~~vmm_alloc_rolls_back_when_memory_runs_out compares the whole kernel's address-space counts (kva_used_pages, kva_allocations) before and after, so anything else that allocates or frees kernel address space meanwhile breaks it. Run alone right after boot it fails every time, on Development a8cc2fd too (1999 pages against 2137: 138 freed by someone else while the test takes nearly all RAM); in the full run on wip/kui-tk8 aef90bf it was 2 more (2140 against 2138, a thread's stack). It passed in Development's own full runs. Find what frees at that moment and make the check count only the test's own vmm_alloc~~ **Done (wip/debt-easy-a):** what freed at that moment was the batched flush of freed kernel blocks (vmm.c "DEFERRED FREES"): the page allocator asks for it before it fails anyone, so the drain itself ran it and kva_used_pages fell by the deferred pages. The test now measures LIVE address space (kva_used_pages minus kva_deferred_pages, and kva_allocations) around the failed vmm_alloc alone, after the drain; another thread may still take or free a block in that moment, so it tries up to 5 times and needs one exact match (a broken rollback leaves 65 pages and a block on every try: checked by removing the rollback's kva_block_release, it failed all 5). The old test failed alone after boot (2008 against 2146); the new one passed 2/2 | G1 | done |
| K575 | kui has no document element (TOOLKIT.md 6d: a text editor for documents bigger than the 256 KiB a text box holds, with the program's own model). Notepad edits up to 1 GiB with its own custom element, so nothing needs it today. **The owner (23 December 2026): later** - design it together when the Kovalen IDE or a second editor needs it | TK7 | open |
| K576 | `look` is not yet kui's renderer only: its control drawers (look_button, _button_width, _field, _field_offset, _slider, _slider_value_at, _switch, _tab, _menu, _menu_bar, _menu_item, _menu_title, _menu_separator, _flyout, _flyout_extent, _nav_item, _scrollbar_draw/_hit/_thumb/_position_at, _dialog, _dim, _check, _chevron, _focus_ring, _hover, _separator, _separator_v) are used by no app and not by kui, only by tools/look_sheets.c (DEFAULT_LOOK's sheets). Still used: look_badge (Disks' and Photos' painters), look_font (Kondensar, the desktop, muslwindow), look_card (muslwindow), look_edit_* with look_field_offset_flags and look_text_offset (the desktop's rename field, K568; muslwindow), and the LOOK_ constants in several apps. To finish: those uses on kui (kui_theme_font, kui's badge drawn for a painter), the sheets drawn by kui, then the drawers deleted | TK7 | open |
| K577 | kui's status badge (info, warning, error, question) was round only at its own 20 points (a fixed 10-point radius and a 16-point sign): larger, as in Notepad's and Paint's dialogs (40) and Keep your files (36), it was a rounded square with a small sign, where DEFAULT_LOOK batch 2 says round badges. **Owner (23 December 2026): round at any size, the sign scaled.** Fixed in kui's template and style, no API change: the badge's radius is past any half (the drawing clamps it, a circle; a wide badge a pill), its sign half the badge's height, never under the subtitle's 16 (so 20 points looks as before, 40 as look_badge drew it); host check `test_badge_round`; the pictures of keepfiles, Notepad's and Paint's dialogs updated after a look | TK7 | done |
| K580 | The lock and login screens (user/programs/login) don't follow high contrast: login draws before anyone's settings are read, and the lock screen is the secure session's program, which doesn't read the locked person's `system` settings. **Decided (owner, 23 December 2026):** the lock screen follows the LOCKED ACCOUNT's high-contrast choice; the login screen stays as it is. Not built yet: it touches the secure screen, so it is its own step | TK9 | open (decided) |
| K581 | The Classic layout (taskbar, start menu, its calendar and pop-ups, the desktop's push buttons: ui.c `draw_dark_glass`, `draw_glass_hover`, `draw_selection`, `draw_button`) keeps its fixed Windows 7 colours in high contrast; only the Pantheon layout follows (K482). Its pictures are needed first: the shell scene draws only Pantheon | TK9 | open |
| K582 | Custom painters not yet high-contrast aware (`kui_high_contrast`, TOOLKIT.md 1.5): Terminal's grid keeps its own grey ground and palette (ANSI colours are content, the ground and selection are not); Calendar's event chips keep white text on the event's colour (about 4:1, under 7:1). Notepad's selected text was fixed in TK9 (black on cyan). Paint's and System Monitor's scenes were not seen in high contrast (their self-tests set their own look after the app starts). The review's check of literal colours that are content (23 December 2026): Disks' partition colours were lost (fixed: a share's colour is content, and the Delete tool and banner edges use tokens); Paint's colour wells are swatches (kept); Calendar's event colours are in its custom-painted chips (kept, the text contrast above); System Monitor's graphs and charts (summary, power, thermal, sensors, diagnostics) are custom painters that keep their series colours but also their grounds and grid lines - open here; its status pills (a token's tint, the word inside says it) and Task Manager's heat colours give way to the window, as Windows' do; Calculator's key faces and Photos' backdrops are decoration and give way | TK9 | done (December 2026): Terminal, System Monitor's graphs and Paint's workspace follow high contrast with the theme's tokens, no new colours. Terminal: the grid's ground WINDOW, text and cursor TEXT, the selection TEXT_SELECTION with ON_ACCENT letters, find marks HOVER and FOCUS_RING; the 16 ANSI colours stay (content) (`terminal/scheme.c` `scheme_for_contrast`, switched in the view only when the setting changes). System Monitor: a graph's edge is CARD_BORDER and the see-through band and fill under the line are left out; the series colours stay. Paint: the workspace ground WINDOW, the canvas edge CARD_BORDER, the ink TEXT; the pixel grid stays a grey overlay (it lies on the picture). Tests: Terminal's self-test (tokens, 7:1, a high-contrast scene: black ground, no Pantheon grey, black letters on the cyan selection), System Monitor's `high contrast graph`, Paint's high-contrast workspace check. Calendar's event chips (owner's choice, option B, 25 December 2026): in high contrast only, an all-day chip has the window's ground, an edge and a dot in the event's colour and the theme's text (21:1); black text on the event colours was only 5.9-8.8:1 (blue, red and violet under 7:1). The normal themes are unchanged. Test: the Calendar self-test's `high contrast chips` (the chip's ground is the window's in high contrast, its colour in the dark theme) and the new golden month-contrast picture (looked at). **Done** (25 December 2026). |
| K583 | ~~At 150% text (Settings > Accessibility > Text size) the windows keep their 100% layout, as designed, but fixed widths cut words: Task Manager's "Run new task" (no ellipsis) and its numbers, Music's "Play all" and search hint, Calendar's toolbar ("T...", "Mo...", "+ Ne..."; Today and New event fixed by TK7's kui-measured buttons, its 150% picture updated at the merge; the Month tab still cut), Kondensar's Packed and Modified columns run together, Photos' title is cut at the top. Widths from `look_button_width` are measured at 100% text; they should be measured at the window's text size (or be FIT). Calendar's day numbers turned into "..." and were fixed in TK9. Terminal: K533~~ **Done (25 December 2026, wip/debt-easy-d)**: `user/include/kui_textgrow.h` (`kui_text_grown`: a fixed width plus what its words grew at the window's text size; exactly the fixed width at 100%, so every 100% picture is unchanged). Task Manager: Run new task, End task, the page title and the speed choice grow; the columns are laid out for the text size (`columns_layout_sized`: each column's width and the name's bounds scaled; a narrow window drops columns sooner). Music: Play all, Shuffle, New playlist, Undo, Save as playlist and Clear queue grow; the sidebar is as wide as its search hint needs; the song columns' widths and the widths at which Year and Format show are scaled (`columns_for_sized`). Calendar: the view tabs grow by "Month"; the search box gives the month's name room down to what its own hint needs. Kondensar: Size and Packed are as wide as "1023.9 MB", Modified as a date, measured in the window's font. Photos: the title block and the photo and grid bars are as tall as their two lines at that size. New 150% pictures, each looked at: Task Manager processes, Music songs, Kondensar's archive, Photos (dark and light), Calendar's month (updated). Tests: those pictures, `columns_layout_sized` and `columns_for_sized` unit checks, Task Manager's window check at 150% and 100% (Run new task wider than its words; 100% widths as before). Terminal stays K533 | TK9 | done |
| K584 | Rust's standard library seeds every `HashMap` with `getrandom(GRND_INSECURE)` and panics on `EAGAIN`; the musl layer answered `EAGAIN` for `GRND_INSECURE` while the generator was not seeded (K466), so a Rust program started that early would panic at its first HashMap (Rust step 1) **Done:** `GRND_INSECURE` now waits like a plain `getrandom` (time.c; Linux never fails it, and Kovalen still gives no unseeded bytes); with `GRND_NONBLOCK` it says `EAGAIN`. KTESTs `musl_getrandom_waits_for_an_unseeded_generator` (a new `muslhello random-wait-insecure` mode, and `GRND_NONBLOCK|GRND_INSECURE` gives `EAGAIN`) and `rust_hashmap_waits_for_an_unseeded_generator` | Rust step 1 | done |
| K585 | The musl layer's small-mapping arena (arena.c) passed `mprotect` to the kernel but forgot it: a page a program made `PROT_NONE` inside a small mapping and then unmapped came back from the next small `mmap` still `PROT_NONE`, and malloc faulted writing to it (`alloc_slot`). Rust's std guards every thread's signal stack this way, so Rust programs crashed after their first threads ended (found by rusttests) **Done:** the arena remembers which of its pages an `mprotect` touched and makes them read and write again when they are unmapped (and before handing them out); the kernel merges the pieces again. muslevents' arena check gained 600 rounds of guard-then-unmap (more than the 1024 regions a program may have, so pieces that were not merged would show) and a read-only-and-back page (KTEST `musl_eventfd_timerfd_signalfd_epoll_memfd_and_shm_work`); every rusttests part runs threads | Rust step 1 | done |
| K586 | ~~Kovalen promises a mapping's memory when it is made (no overcommit), and Rust's std gives every thread a 2 MiB stack: on the 256 MiB test machine a program got about 80 such threads~~ **Done (owner's choice of 23 December 2026: stacks promised on touch):** `MEMORY_ON_TOUCH` (abi/memory.h, append-only flag 1 << 5; private anonymous only, else -EINVAL): such a region is not charged; populate() promises each page with the same user_memory_commit (the program's, its resource group's and the machine's limits) when it gets RAM, release_pages() takes back exactly the promises of the pages that had RAM, and process_free_all_memory the rest in one sum (`touch_committed_pages`); all under the memory lock, so two threads touching one page promise it once. A refused promise fails the fault with -EDQUOT and mm/fault.c ends only that program (EXIT_OUT_OF_MEMORY and a log line naming the cause, also when the kernel touched the page for a system call: `kill_exit_code`); no other program is chosen for a refused promise (a promise given whose page then finds no RAM goes the ordinary out-of-memory way, K94, which may end the biggest program). musl: MAP_STACK on private anonymous memory becomes the flag (MAP_NORESERVE does not: everything else stays no-overcommit); `pthread_create` maps stacks with MAP_STACK and maps the top (TLS, thread structure, the start arguments it writes, checked) again as promised memory, so a thread that can't have those still fails at creation with EAGAIN (user/musl/patches/, the first patch to musl). Rust: 250 default-stack threads at once (the 256-thread cap is the limit now) and 2,000 in rounds, where 81 fit before. Tests: src/proc/on_touch_test.c (4 KTESTs: only touched pages promised, guard page, DONT_NEED, splits, the process end; the group's limit and the machine's RAM taken away at a touch; four threads touching the same 512 pages; a program ended at its own touch and at a system call's), maptest on-touch modes, syscalltest's refusal, rusttests threads | Rust step 1 | done |
| K587 | std features that read `/proc`, which Kovalen does not have: `std::env::current_exe` (`/proc/self/exe`: an error), thread names (`pthread_setname_np` writes `/proc/self/task/N/comm`: the name never reaches the kernel or Task Manager), backtrace symbols (`RUST_BACKTRACE`, the program's own file through `/proc/self/exe`). Fixed in the musl layer, not a `/proc` (24 December 2026, wip/rust-ground): `readlink("/proc/self/exe")` answered from `AT_EXECFN`; `THREAD_SET_NAME` / `THREAD_GET_NAME` (own program's threads only) under `prctl(PR_SET_NAME)` and `pthread_{set,get}name_np`; backtraces named. KTEST `rust_finds_its_own_file_and_names_its_threads`, threadtest | Rust step 1 | closed |
| K588 | A Rust program starts slower than a C one on the same musl: `rusthello quiet` 52.8 ms against `muslhello quiet` 19.2 ms, started and waited for (`make bench KBENCH=rust`, QEMU without KVM, 4 CPUs; the median of 21). Not broken down yet: std's own set-up (poll on fds 0-2, two `sigaction`s, the signal stack's `mmap` + `mprotect` + `sigaltstack`) is a few system calls, so most is likely the bigger file (620 KB against 156 KB: more pages faulted in from the page cache) and Rust's start-up code. Measure on the Legion, then break it down with `profile` before changing anything **Fixed in part (25 December 2026, wip/debt-easy-e), measured:** with timestamps in the kernel (4 CPUs, QEMU without KVM) the spawn is about 1 ms, the program's own run 4-5 ms (C) against 11-12 ms (Rust: 51 page faults against 18, 28 system calls against 9; std's set-up is not where the time goes), and most of the rest was the program's end: the boot file system has no device, so a file's page cache is destroyed when its last user goes, and destroy wipes every page with `secure_zero` - a volatile byte loop, 12 times memset's time (256 KiB: 1,182 us against 101 us). `secure_zero` is now memset plus an empty asm with a "memory" clobber (how explicit_bzero is built), so the stores can't be dropped. New KTEST `secure_zero_clears_exactly_its_range_about_as_fast_as_memset` (every byte and none outside, odd sizes and alignments; within 4x memset: the old loop fails it). `bench_ab.sh` KBENCH=proc_rust_start, 5 boots a side: `muslhello` 22.7 -> 7.7 ms, `rusthello` 64.8 -> 24.3 ms (2 better, 0 worse). What is left of the gap under QEMU is mostly the emulator: the first write to a page the program ran code from makes QEMU drop its translated code (a page's first wipe 60-1,900 us, a second wipe of the same page 2-3 us), and the Rust file has 43 such pages against 18. Open, not chosen here: (a) keep the boot file system's caches idle like a disk's (no wipe and no re-read at each program's end, at the cost of memory the reclaimer gives back, K654), or (b) skip the wipe for clean pages of a file anyone may read; both are memory/security choices for the owner. Measure on the Legion (`make bench KBENCH=proc_rust_start`) before more **Owner's decision (25 December 2026):** measure on the Legion first (`make bench KBENCH=proc_rust_start`) before choosing (a) or (b) | Rust step 1 | in part |
| K589 | The wall clock steps by about half a second now and then in QEMU: `rusttests time` saw `Instant` 200 ms against `SystemTime` 752 ms over one 200 ms sleep (23 December 2026, 1 CPU, TCG). Most likely the rtc-align thread (src/drivers/rtc.c, K104) re-anchoring the wall clock to the RTC's second each minute after the tick clock drifted from QEMU's host-time RTC (no -rtc option: clock=host). The test now needs agreement in one of three tries and prints each disagreement. Check on the Legion how far the tick clock drifts per minute (the log of the re-anchor); if it is more than a few ms, slew the wall clock instead of stepping it **Fixed (25 December 2026, wip/debt-easy-e).** Ours, not QEMU's: measured, the timer drifts about 1 ms a minute against QEMU's chip (re-anchor moves of -1..+1 ms over seven passes, HPET clock, 1 CPU), so slewing is not needed; the half second came from rtc-align anchoring at a LATE LOOK: its 1 ms sleeps can end hundreds of ms late on a busy machine, the chip's second change was seen at the end of that gap, the anchor landed that late (the wall clock stood still) and the next minute's good look stepped it forward by the same amount. Now a change seen after a gap of more than 5 ms between two looks is not used (drivers/rtc.c, A LATE LOOK IS NOT A BOUNDARY): the watch goes on to the next boundary, and the old anchor stays if no tight pair comes. Each re-anchor's move against the old anchor's prediction is kept (`rtc_align_report`) and a move over 5 ms is logged ("the timer drifted N ms"), so the Legion's drift shows in the log. KTEST `rtc_alignment_does_not_anchor_at_a_late_look` (one look made 500 ms late across the predicted boundary): without the fix "moved 472 ms" and fails (the next pass then logged -472 ms); with it moved 0-1 ms, 1 late look set aside. `test-one KTEST=rtc_,clock_,the_clock REPEAT=2` 42/42 on 1 CPU and on 4. Left as it was: the one step at boot when the first alignment moves the second boundary found by rtc_init's random-phase read (once, about 1 s after boot, before any program runs) **Review fix (25 December 2026, fresh review F1):** the gap was measured between the looks' starts and the anchor taken after the read, so a read that waited on the chip's update flag (~2 ms) or was preempted inside rtc_read could still anchor late. Each look is now bracketed: the gap runs from the start of the last look that saw the old second to the end of the read that saw the new one, and the anchor is that end. The KTEST's delay now comes after the chip is read; the old check fails it ("drifted 476 ms", 4 CPUs). With the fix, `KTEST=rtc_,clock_,the_clock,mm_,leak,mem_settle,give_back REPEAT=2` passes 152/152 on 1 CPU and 152/152 on 4. Seen in the same runs and in the earlier ones: on QEMU under load (after the 4.9 s audio test) the timer itself falls behind the chip by 60-970 ms between two re-anchors, which the re-anchor corrects as a step: K742 | Rust step 1 | done |
| K590 | `mm_stress_four_threads_take_and_give_back_every_kind_of_memory` failed in the second repetition of a targeted set, on 1 CPU and on 4 (23 December 2026, wip/rust-step1): one page MORE free after the test than before (45868/45869, 45807/45808; heap blocks equal). Both times it ran right after `security_code_written_into_memory_never_runs`, whose program crashes: most likely a page of that ended program freed after mm_stress's first reading (the readings are taken at rest since K374, but nothing waits for an ended program's memory). Alone it passed 3/3. Make the reading wait until no program is being taken apart, then check it is gone **Done:** the guess in this row was wrong. Reproduced every time with the set above (`KTEST=memory,maptest,rust_,a_rust,musl,system_calls_reject,running_out,commit_accounting,bad_accesses,a_fault_under REPEAT=2`, 1 CPU and 4: one page more free in the second repetition, 3 of 3 runs); waiting for ended threads first (as mem_snapshot_now does) changed nothing (0 ended threads before and after). A page trace (every page freed in the test's window that was taken before it, every page taken in it and still held at the end) showed the cause: the heap's large-block registry. kmalloc rebuilds that table when it fills with live and deleted records, sized for the blocks live at that moment (registry_make_room); during the test, with the stress threads' large blocks live, a 3-page table was rebuilt as 2 pages: one page more free, nothing lost. mem_snapshot_now already counts `registry_pages` with the free pages; mm_stress did not. Now it does, and prints the registry's pages when the counts differ (`src/mm/mm_stress_test.c`). After it: that set REPEAT=2 twice on 1 CPU and once on 4, 218/218 each; KTEST=mm_stress REPEAT=10 on 4 CPUs and on 1, 10/10 each | Rust step 1 tests | done |
| K591 | ~~`pmm_survives_running_out_of_memory` returned from a failed check while holding every free page (KCHECK returns): on 4 CPUs a background allocation made its exact count one short, and every later test failed for want of memory, one with a NULL thread in `threads_give_back_all_their_memory` crashing the test kernel (23 December 2026, wip/rust-step1). **Fixed there:** it gives everything back before checking, and allows 8 pages of background activity. Open: `threads_give_back_all_their_memory` and others call thread_join on a thread_create that can fail (a NULL check each)~~ **Done (wip/debt-easy-a):** the pmm test gives every page back before any check (as fixed on wip/rust-step1; checked again). Every kernel test that joins a thread_create was scanned (110 calls, a script looking for a NULL check before thread_join): two had none. `threads_give_back_all_their_memory` joined its warm-up thread unchecked (thread_join(NULL) panics): now checked and the test stops. `semaphores_pass_items_between_threads_in_order` joined only the threads it got, but a consumer without its producer (or the other way round) waited forever: it now stops without a consumer and produces itself without a producer thread; the new `semaphores_pass_items_when_this_thread_is_the_producer` runs that path. A thread_create failure itself is not injected (thread_create_fails_cleanly_without_memory covers it); tests 2/2 | Rust step 1 tests | done |
| K610 | egui on Kovalen (Rust step 4's second half): egui with a processor renderer (its shapes and text drawn into the softbuffer picture) over the winit back end, with a demo and a golden test; the way to WordCraft. Not started: the winit/softbuffer back end came first (docs/RUST.md section 8) | Rust step 4 | open (next) |
| K611 | The flat window interface (`user/wm/wm_flat.h`) and so winit's back end have no clipboard, drag and drop or IME yet (winit has no clipboard of its own; egui and WordCraft need ours): add them over `wm.h`'s clipboard and drag calls, each with a test. Done (24 December 2026, wip/rust-ground): flat interface version 3 with the clipboard, drag and drop, the file chooser and the system-wide choices; kovalen-window and winit's file drop over them; tested by `rustwindow`. IME: Kovalen has none (K701) | Rust step 4 | closed |
| K655 | ~~An installed app's command can't be typed directly in the Terminal: on the Legion (owner, 24 December 2026) `wordcraft-cli --version` answered "Unknown command" and worked only as `run wordcraft-cli --version`. kosh should find installed apps' commands by name, as it finds /bin, with the same checks `run` makes; also check that a quoted path with spaces reaches the program as one argument~~ **Done (24 December 2026, wip/ground-sys):** the Terminal runs the kernel shell, whose unknown command names were refused before the spawn was asked: now a name that is not one of its commands is started as a program through `run`'s own path (`src/shell/jobs.c` `jobs_run_typed`: the same spawn, so the same checks - /bin first, then the installed apps, the file's permissions, the hash rule, the network line), quietly (no "Started" line; the end line only for a non-zero exit), and Tab completes app names. kosh (`user/programs/kosh/run.c`) already reached apps through the spawn; now it says which app a /bin program hides, refuses a kosh word (`install`, `apps`, `hw`, ...) that is also an app's name with a message naming both (exit 2), names the hash rule when it refuses an app (126), and completes app names. Order: shell built-ins, then kosh words, then /bin, then apps; the installer now refuses kosh's names as well as /bin's (`src/security/shell_names.h`, `apps_begin` -EEXIST). Quoting: kosh already kept a quoted path with spaces as one argument; the kernel shell's `shell_split` handled only whole double-quoted words and is rewritten: single quotes, double quotes with `\"` and `\\`, a backslash outside quotes, quotes inside a word (`--out="a b"`), an unclosed quote refused; `run` tells a quoted `"&"` from a trailing `&`. KTESTs `apps_command_typed_by_name_runs_with_the_hash_rule` (both shells: an app by name with a quoted argument, a missing name 127, a changed byte refused by the hash rule, a file without x, a /bin program and a kosh word against same-named apps), `shell_split_keeps_quoted_words_together`, `shell_run_tells_a_quoted_ampersand_from_the_background`; kosh's self-test (quoted paths with spaces, the reserved names) | shell / apps | done |
| K656 | Legion results to keep (owner, 24 December 2026, Helium-839 ISO): the Kovalen Look with the taskbar on top and apps without menus works "exactly as envisioned"; 4 hours of continuous video on mains power with every limited sensor value in the green and the laptop warm, not hot (no battery figure: it was charging; measure the draw unplugged with `power report`) | Legion | open (battery figure) |
| K612 | Rust windows on the Legion (owner, 24 December 2026: glowmoth.kapp installed and runs smoothly, about 3.4% of the processor; the smoothness part is answered). Still to measure the frame pacing (frame callbacks against the 250 ms fallback) and `kvw_present`'s copy per frame at the panel's size before changing anything | Rust step 4 | open (owner) |
| K613 | Building glowmoth (Kovalen-apps, since 24 December 2026) fetches its crates.io dependencies (`kovalen-cargo fetch --locked`; pinned by SHA-256 in its Cargo.lock) and `make rust-sdk` the three patched crates (`tools/fetch_rust_crates.sh`, cached in `external/rust-crates/`) when the caches lack them: a machine with no network builds them only with warm caches. Kovalen's own test images no longer fetch anything for Rust (rusthello has no dependencies, and only a crate that names the patched crates depends on them). Vendor them into `external/` (`cargo vendor`, checked) if offline builds are wanted | Rust step 4 | open |
| K614 | The waiter's starvation fix (kovalen-window: a waiter told to let go polls once first; a thread calling the library nonstop yields to a pending waiter) has a test that runs the case - a thread calling the library nonstop through the whole played part of glowmoth's self-test - but undoing the fix did not make it fail in QEMU on 1 or 4 CPUs (Kovalen's futex hand-off kept the waiter fed). A test that forces the interleaving (a host build of kovalen-window over a fake C library, or a hook that holds `WANT` up) would show it | Rust step 4 | open |
| K620 | `wordcraft-cli` links `option-ext` 0.2.0, licensed MPL-2.0 (through `dirs` 7, which craft-ai-agents uses for the user's folders; Rust step 3). MPL-2.0 is file-level copyleft: linking the unchanged file into an MIT program is allowed if that file's source stays available (as the MPL-2.0 Mozilla roots are already carried, `/res/certs`). Only on the WordCraft test image today; `tools/rust_licence_check.py` reports it at each build. Options for the owner: accept MPL-2.0 for unchanged crates (with the source named in the notices), or replace the crate with a [patch] of our own (91 lines with its documentation) before anything that ships links it | Rust step 3 | closed: owner accepted it unchanged, 24 December 2026 (the MPL-2.0 file's source stays available, as with the Mozilla roots) |
| K621 | `wordcraft-cli` is 74 MB as shipped (60.5 MB without symbols: 45.5 MB code): the command line links all of WordCraft's engine - the MCP server, Zotero, the network client for downloadable fonts (`ureq`, `rustls`, `ring`), every picture codec, ICU, 19 fonts. Since 24 December 2026 it is a `.kapp` (Kovalen-apps' wordcraft.kapp, 27,977,940 bytes; pages from the page cache, not boot RAM). The size now costs at install and at the first start: installing takes 5.7-6.5 s, and the first start after an install or a boot hashes the whole app (the hash rule) - `--version` 1.16-1.18 s against 0.16-0.17 s when the verdict cache answers (QEMU without KVM, 1 CPU); on the Legion (owner, 24 December 2026) installing took about 5 s, `wordcraft-cli info` and `text` read a real two-page .docx correctly (layout 107 ms by its own `layoutMs`); the first start is not timed there yet. Ask upstream about features to leave the network and MCP parts out of a converter-only build; measure the first start on the Legion from a USB stick before deciding on more (a kept verdict across boots would need a trusted stamp) **Hashing faster (24 December 2026, wip/ground-sys):** the security of the hash rule is unchanged - the whole app is still hashed at the first start - but it costs less: BLAKE2b's compression is written out round by round (`src/lib/blake2b.c`: the sixteen state words in registers, constant message indices; the same digests, RFC 7693's answers; the working state now wiped by a stack burn after each use, which also covers spills the old wipe missed), about twice as fast on a host core (381 to 730 MB/s, the same digest, kernel flags; compress's stack 296 bytes instead of 400), and the hash reads 128 KiB at a time instead of 16 KiB (the page cache's longest fill, so 8 times fewer device requests cold). Measured with `wordcraft_cli_answers_version_and_usage_errors` (QEMU without KVM, 1 CPU, 3 runs each, back to back on the same host): `--version` the first time 1287-1379 ms before, 1068-1198 ms after; again 193-196 ms and 190-212 ms. So the hash itself went from about 1.13 s to about 0.92 s (-19%): under QEMU's emulation most of the time is not the compression (the host figure doubled); the Legion, with real cores and a USB stick, is still to be timed.  **What more would need the owner (options, not chosen):** (a) keep the verdict across boots in the security store, bound to the app's stamps (mount serial excluded: inode, generation, `i_version`) - no hashing at a boot's first start, but the homes volume is AES-XTS without authentication (block/crypt.h), so someone with the stick can change an app's ciphertext offline without any `i_version` moving: a changed program would run unchecked. Safe only with authenticated storage or a keyed, per-file check; (b) hash lazily: a Merkle tree of the app's files made at install (as fs-verity), each page checked against it when read into the page cache, the root hash in the list - the first start costs only the pages used (`--version`: a few MB of 74), the same guarantee, but a page cache and fault-path change in the kernel (new attack surface to review); (c) hash in parallel on several CPUs (BLAKE2bp is a different digest: every install hashed again; or per-file hashes in parallel, which changes the folder hash format) - the same work, shorter wall time on 4+ CPUs; (d) leave it: a few hundred ms at a boot's first start of a big app. Recommended next if needed: (b), after the Legion's USB-stick timing | Rust step 3 | open |
| K622 | Licences in `wordcraft-cli` outside PLAN.md section 7's list (MIT/BSD/ISC/zlib/Apache), all permissive and allowed by `tools/rust_licence_check.py` with the reason for each: Unicode-3.0 (ICU's crates and data; Rust's std has it too), BSL-1.0 (`xxhash-rust`), CC0-1.0 (`notify`), IJG (`jpeg-encoder`, with MIT OR Apache-2.0), CDLA-Permissive-2.0 (`webpki-roots`' CA list, data), Unlicense OR MIT, 0BSD and MIT-0 choices; the fonts are SIL OFL 1.1. The owner confirms the list (or names what to drop) | Rust step 3 | closed: owner accepted these licences, 24 December 2026 |
| K623 | What of `wordcraft-cli` is not tested on Kovalen: the MCP server, Zotero, `run` scripts, password-protected files, formats other than Markdown/.docx/text/JSON/PDF/PNG, the network (font downloads), system fonts (`fontconfig` is loaded with `dlopen`, which a static program cannot do: WordCraft falls back to its own fonts); hostile input beyond the seven broken files of `wordcraft_cli_refuses_broken_word_files_cleanly` (no ZIP bomb, no fuzzing of the .docx reader on Kovalen) | Rust step 3 | open |
| K624 | Opening a document in `wordcraft-cli` costs about 1.4 s more than starting it under QEMU without KVM (`--version` 150 ms, `text` of a 6-page .docx 1.6 s; 1 CPU). Not broken down: likely the 19 bundled fonts parsed into the font database and ICU's data at the first use. Measure on the Legion first, then `profile` | Rust step 3 | open |
| K625 | Since glowmoth moved to Kovalen-apps (24 December 2026), Kovalen's own `make test` runs no Rust window program: the flat interface (`user/wm/wm_flat.c`), the kovalen-window crate and the patched winit/softbuffer back ends are tested only by Kovalen-apps' `make test-glowmoth` (and the C window client by the musl window tests). A change to them must run that test; a small window test program of Kovalen's own on the test image (or a host test of wm_flat) would close it Closed (24 December 2026, wip/rust-ground): `rustwindow` and the KTEST `rust_window_crate_clipboard_limit_drags_and_chooser_work` test the flat interface and kovalen-window on the test image; winit's and softbuffer's back ends still only through glowmoth (K703) | Rust step 4 | closed |
| K640 | The kernel change TK10 needed: a private anonymous mapping made with no access (MEMORY_NONE) is no longer promised (committed) when it is made, only when pages of it are made readable or writable (SYS_MEMORY_PROTECT, all or nothing, -ENOMEM changes nothing); made inaccessible again they keep their promise, unmapping or mapping over gives it back; `populate()` refuses RAM to such a region before (`src/proc/process_memory.c`, "RESERVED, NOT YET USABLE"). Still no overcommit: every usable page is promised before it can be touched. .NET's GC reserves 1 GiB of address space this way and commits it piece by piece; before, every C# program was refused at start. Tests: `memory_reserved_none_promises_only_what_is_made_usable`, `memory_reserved_a_refused_commit_changes_nothing` (src/proc/reserve_test.c). **Reviewed** (24 December 2026) by a fresh independent agent: the accounting confirmed correct; its six findings were fixed in 18f4f28 (KASSERTs of the invariant in populate and process_protect, and four more KTESTs) | TK10 | closed: done and reviewed, 24 December 2026 |
| K641 | The Lua binding's undo history (user/musl/kuilua/binding.c) dropped a snapshot kui still needed: kui records a step after update returns, so a sweep inside update must keep the generation before it as well as the new one; after 256 undoable steps, 100 undos failed with "state N is no longer kept". Fixed (`snaps_sweep(k, also)`), with a long-history check in apps/lua-counter; the C# binding was written with the fix | TK10 | closed: fixed, 24 December 2026 |
| K642 | C# apps outside this repository: the app SDK (`make app-sdk`) does not carry Kovalen.props, the .NET fetch script, the link wrapper, its cookie file or Kovalen.Kui yet, and there is no C# app template or `.kapp` packaging rule; today C# programs build only inside this repository (`user/csharp/`) | TK10 | open |
| K643 | `Process.Start` does not work in C# (it needs fork/exec; Kovalen has no fork, K240): it throws. A Kovalen launch through PROCESS_SPAWN in .NET's System.Native would need a change of the runtime's source or a binding of our own | TK10 | open |
| K644 | No ICU and no OpenSSL for C# on Kovalen: every culture behaves as the invariant one (InvariantGlobalization), and the crypto classes - `RandomNumberGenerator` included - and `SslStream` end the program with "No usable version of libssl was found" (checked by `cstests crypto-refused`). Secure random bytes come from musl's `getrandom` (cstests' SystemRandom); TLS would come from kv_tls through a binding. Options later: a Kovalen.Crypto binding (getrandom, Mbed TLS), or a System.Security.Cryptography.Native shim over Mbed TLS | TK10 | open |
| K645 | Not tested in C# on Kovalen: sockets, `HttpClient`, `FileSystemWatcher` (Kovalen has no inotify), memory-mapped files, named pipes, `Console.ReadKey` and the terminal's size, the window mode of Kovalen.Kui apps (only the self-test path runs in the kernel tests) | TK10 | done in part (December 2026): `cstests sockets`, `http`, `mapped`, `pipes`, `watcher` (user/csharp/cstests/Io.cs; KTESTs `csharp_sockets_and_http_work_on_loopback`, `csharp_mapped_files_pipes_and_refusals_work`): TCP and UDP on 127.0.0.1, blocking and async, timeouts, a refused connection; `HttpClient` GET and POST (plain HTTP); a file mapped shared and read back from the file, a read-only view; 256 kB through an anonymous pipe. Refused cleanly, with an exception: IPv6 and Unix-domain sockets, named pipes, named mappings, `FileSystemWatcher` (no inotify; no made-up events), `Console.ReadKey` without a terminal; an anonymous `MemoryMappedFile` fails (K760). Found and fixed in musl's epoll (events.c, docs/MUSL.md 5.6; muslevents checks each): a member added while a thread waited was not seen (every .NET async socket call hung); `EPOLLET` was level-triggered (an idle connection: 1012 ms of CPU a second, now 2 ms); a closed descriptor stayed in the epoll (EEXIST for the next one); an EAGAIN that re-arms an edge-triggered entry wakes the waiter. Fresh review (25 December 2026), each fix checked by muslevents: `EPOLLET` also re-arms after a short read, receive, write or send and after any accept, as Linux reports new data or room (an nginx-style program stopping at a short read, or a listener taking one connection, waited for ever); a close takes only its own file's entries (another thread's descriptor opened with the same number meanwhile kept its new entry, or its ADD said EEXIST), and an ADD replaces an entry left for an earlier file; `fcntl`'s flags no longer drop an entry; a report after a wait goes only to the entry looked at (an ADD number); `epoll_ctl`, `epoll_wait`, a poll of an epoll and eventfd/timerfd/signalfd reads and writes hold the object, so a close by another thread no longer frees the interest list under them; a side's first re-arm only wakes the waiters (one wake-up per report, not per read). Second fresh review (25 December 2026): `sendmsg`/`recvmsg` with several buffers gather at most 64 KiB, and a transfer short of the program's own total now re-arms (a 200 KB `sendmsg` that sent 65536 waited for ever); a close no longer clears the descriptor's reported bits (the number may already be a new socket's, whose EAGAIN then woke nobody; a stale bit costs one spare wake-up); `epoll_ctl` reads the descriptor again under the epoll's lock and says EBADF if it was closed meanwhile (no entry for a closed file). muslevents checks the gathered transfers (`check_gathered_edges`). C# programs now relink when musl changes (`Kovalen.props`). Open: `Console.ReadKey` and the window size on a real terminal, the window mode of Kovalen.Kui apps |
| K646 | Nothing of TK10 has run on the Legion: start-up time, the GC under real memory pressure, the counter in a window. The owner boots a test image with the C# programs | TK10 | open |
| K647 | The C# test programs are on the test images only, so `/res/licenses` does not list .NET; the first C# program that ships must add .NET's LICENSE.TXT and THIRD-PARTY-NOTICES.TXT (MIT; the notices' parts are permissive) | TK10 | open |
| K648 | NativeAOT's stack-guard cookie stays writable on Kovalen: the runtime makes its read-only page writable with mprotect at start-up, which Kovalen refuses for a program's own image, so tools/kovalen-dotnet-link moves the cookie (and only it, checked before and after the rewrite and in the linked program) into writable data and answers that one call (tools/kovalen_dotnet_cookie.c). Its value is no longer upstream's millisecond tick count (guessable) but 8 bytes from getrandom, set before any managed code runs; the random KTEST checks two starts differ with high bits set. The cost is a writable cookie next to other globals. The alternative, a kernel call letting a program make one page of its own read-only data writable once at start, would need its own security design | TK10 | open |
| K649 | ~~Kovalen has no `/dev/urandom` (src/fs/devfs.c: null, zero, shm). .NET's minipal reads it and, without it, seeded `Random.Shared` and every string hash seed from the time in seconds (two C# programs started in the same second matched; the random KTEST caught it). C# programs now link tools/kovalen_dotnet_random.c (getrandom) in place of minipal's random.c.o, checked by the link wrapper. Open: other ports that open `/dev/urandom` (Python, some C libraries) need the same; the alternative is a /dev/urandom device reading the kernel's generator (waiting for its seed as getrandom does), a kernel change with its own review~~ **Done (wip/debt-easy-a):** `/dev/random` and `/dev/urandom` in devfs, the same device: a read waits until the generator is READY (lib/random.c `random_wait_ready`, an interruptible wait polling every 10 ms, so a signal or kill ends it with EINTR), outside devfs's lock (a new optional `fs_ops.read_wait`, called by vfs_pread_direct before it takes the file system's lock, so /dev/null and /dev/zero never wait with it), then gives up to 1 MiB per read, made 4 KiB per call to random_bytes_secure (never unseeded bytes: -EAGAIN if not ready). Mode 0444; an open for writing is -EACCES, -EPERM for root (Linux mixes writes into its pool; not here). Differences from Linux, documented in devfs.c and docs/MUSL.md 4.4: urandom waits for the seed, and O_NONBLOCK does not exist for files. KTESTs `dev_random_and_urandom_give_the_generators_bytes_and_take_none`, `dev_urandom_waits_for_an_unseeded_generator_outside_the_devfs_lock` (a stop ends one waiter's read with -EINTR; /dev/zero answers meanwhile), `musl_reading_dev_urandom_waits_for_an_unseeded_generator` (muslhello reads it as .NET's minipal does: O_RDONLY\|O_CLOEXEC, EINTR retried), and muslhello's plain run reads both; 2/2. C# programs keep the getrandom replacement (docs/CSHARP.md 2.4). A fresh security review found no way to unseeded bytes and three points, all true and fixed: (F1) vfs_read waited inside the open file's lock, so another thread or a program handed the same handle sat in an unkillable mutex until the seed came: read_wait now comes before that lock too (KTEST `dev_urandom_waiters_on_one_open_file_can_be_stopped`); (F2) every chunk of a read of up to 64 MiB held devfs's one lock and nothing looked for a signal: devfs reads take no lock now (`fs_ops.read_without_lock`, its devices keep no state), and the read and pread calls end a read of secret bytes at a signal or a kill with the bytes so far (KTESTs `dev_urandom_reads_without_the_devfs_lock`, `musl_a_signal_ends_a_long_read_of_dev_urandom`); (F3) the system calls' pooled and stack buffers kept the reader's bytes: cleared after each copy for files with `vfs_file.secret_reads` (KTEST `musl_dev_urandom_bytes_leave_nothing_in_the_kernels_buffers`). All four failed without their fixes. The optional wait queue on the move to READY was left out: nothing becomes ready by itself (events are folded only when someone asks, random_settle), so a waiter must poll anyway | TK10 | done |
| K650 | A C# program starts in about 363 ms under QEMU without KVM (cshello, nothing printed; muslhello 24 ms, rusthello 62 ms; docs/CSHARP.md section 8). Not broken down: likely the GC's start (the 1 GiB reservation, the first regions committed and touched), the runtime's threads and 2 MB of pages faulted in. Measure on the Legion first, then `profile` | TK10 | open |
| K651 | The GC gives memory back by mapping MEMORY_NONE over it (MEMORY_FIXED): each piece is a new mapping that never merges with the reservation around it, so a long-running C# program's region count could creep towards PROCESS_MAX_REGIONS (8192). Measured (24 December 2026, `csharp_gc_soak_keeps_its_regions_few`: 150 rounds of 16 MiB allocated and dropped, an aggressive decommitting collection every 5th, the region count sampled every 10 ms): at most 70-76 regions over four runs on 1 and 4 CPUs; the GC decommits at the same addresses again, replacing the earlier pieces. The test fails above 2048. If a real app grows past that: let a MEMORY_FIXED anonymous MEMORY_NONE piece inside one mapping keep that mapping's id, so alike pieces merge | TK10 | open: watch |
| K652 | The C# test programs (10.7 MB) on the test image left the 256 MiB test machine 177 MiB free after boot instead of 188 (boot files stay in RAM), and in the full plain run Notepad's 50 MB self-test then failed to save (`notepad_editing_core_passes_its_self_test`, selftest.c:1790; twice in a row on 4efc859 + the PMM fix); alone it passed, and the plain run without the C# programs passed it. **The owner's decision (24 December 2026): the C# test programs go on an image of their own**, as wordcraft-cli did; the 256 MiB machine stays for every other test. Done: build/kovalen-csharp.iso and `make test-csharp` (part of `make test`) run the C# tests; the usual images leave them out with `ktest.not=csharp` (src/test/ktest.c, tests/limine-test.conf), checked by src/test/ktest_test.c; `make test-one` and `make bench` pick the C# image when they need it (docs/CSHARP.md section 6) | TK10 | closed: owner's decision, done 24 December 2026 |
| K653 | `thermal_hwinfo_answers_for_everyone` (src/drivers/acpi/thermal_test.c:248) failed once in three full plain runs on wip/csharp-tk10 (24 December 2026): the backlight flags read 3, without HWINFO_BACKLIGHT_CURRENT. read_backlight_now (src/drivers/acpi/thermal.c) clears that flag after any failed `_BQC` evaluation, not only -EIO, so a passing failure (the interpreter busy or timed out under load) shows as no current level until the next read. 21/21 when rerun 3 times alone. Find the failing return code; if transient, keep the last good value with its age instead of clearing it **Done:** the failing code, from that run's serial log (wip/csharp-tk10 full2): `\_SB.KGFX.KLCD._BQC failed (AE_NO_MEMORY)` while `mm_cpu_cache_pages_in_another_cpus_cache_are_handed_out_before_failing` held every page (the zones' `_TMP` failed the same way). acpi_aml_evaluate, acpi_aml_eval_safe and acpi_aml_eval_safe_integers now answer -ENOMEM for AE_NO_MEMORY - from the evaluation (was -EIO; still logged and counted) and from AcpiGetHandle, which allocates the path's internal form (was -EINVAL, "bad path": the new test found this one) - `aml.c`, `aml.h`, and read_backlight_now keeps the last good level on -ENOMEM; -EIO (gives _BQC up, as before), a missing method or an answer that is no number still clear it. HWINFO_FIRMWARE's spare word is now `backlight_age_ms` (the level's age; `abi/hwinfo.h`), and `acpi backlight` and System Monitor say "(an older reading)" past two reads (20 s). New KTEST `thermal_backlight_level_outlasts_a_read_without_memory`, with `acpi_os_test_fail_allocations` (only the calling thread's ACPICA allocations fail) and `thermal_test_read_backlight`; before the AcpiGetHandle part it failed 20/20 (-EINVAL) and took `thermal_hwinfo_answers_for_everyone` down with it (flags 3: the original failure, on demand). KTEST=thermal_ REPEAT=10 on 4 CPUs and on 1: 90/90 each. (Correction: before this, the AE_NO_MEMORY came back as -EIO, which gave _BQC up until the next boot - not only for the next 10 s; 5c3fa67's message says it less exactly.) A fresh review of 5c3fa67 (25 December 2026), verdicts: (1) true - a _BCM that ACPICA could not run for want of memory still set bcm_failed, which nothing clears: firmware brightness given up until the next boot; now -ENOMEM puts the level back (compare-and-swap from none, so a newer request wins) for the next pass, without giving up (KTEST `thermal_backlight_set_short_of_memory_is_tried_again`, new hook `thermal_test_bcm_step`). (2) true - the allocation-failure hook was not gated: it now asserts a KTEST run, and the KTEST runner switches it off after every test and fails a test that left it on (`acpi_os_test_fail_allocations_left`; KTEST `acpi_allocation_failures_are_switched_off_after_a_test`). (3) true in part - an evaluation that runs short is logged, finding the object is not; either way `acpi eval` said "failed (see 'log problems')": now "ACPI is short of memory; try again" (KTEST `acpi_eval_says_when_acpi_is_short_of_memory`). (4) true - the wording, corrected here and in thermal.c's comment. Tests (1) and (3) failed with their fixes taken out | TK10 | done |
| K654 | Memory drawn down over the ~360 kernel tests before Notepad's, whose 50 MB self-test then failed its save into /tmp (selftest.c:1790). **Measured (24 December 2026, wip/media-int)** with the runner's new `ktest.mem=1` line after each test and `ktest.until=NAME` (src/test/ktest.c; `tools/ktest_mem.py` sums a log up; README "Testing"): before Notepad 117 MiB were free of 176 at the first test, the page cache held 22 MiB and the block cache 22 MiB of clean copies (Kondensar's archives, Task Manager's self-test), /tmp 12 MiB, the kernel heap 2.8 MiB more. Notepad needs about 61 MiB for the document (the text with its gap, 56 MiB, and the line index, 4.5 MiB; its save writes straight from the gap buffer, no copy) and 50 MiB for the new file in /tmp. **Causes, all fixed:** (1) a kernel bug: a ramfs write never asked the caches for room - /tmp said "full" at its 4 MiB reserve with 44 MiB of clean cache in RAM - and the block cache (an eighth of RAM, twice that at its hard cap) was never given back at all, to programs or the kernel either. Now mm/reclaim.c gives back the page cache's, then the block cache's clean pages (`block_cache_reclaim`, least recently used first, only trying its lock) for a program's page, a ramfs write (`can_take_pages`) and the page allocator's shortage handler; both count as takeable for promises and as free space in /tmp's statfs. KTESTs: `block_cache_gives_back_clean_blocks_and_keeps_dirty_ones`, `reclaim_gives_nothing_where_it_may_not_sleep`, `tmp_takes_clean_cache_blocks_when_ram_is_short` (src/mm/reclaim_test.c; the last one fails without the fix). (2) Tests left files in /tmp: the net tools' end-to-end test its 12 MiB of downloads, Kondensar's, Safe Save's and the app-package tests their output files and folders, abiprobe two files (its file was still open, so neither it nor a hard link to it could be deleted), Recorder and wmtest their folders (wmtest deleted its folder with file_delete), keepfiles two mount points, Notepad's self-test chosen.txt (a handle its scene left open). And musl's tmpfile() made /tmp/tmpfile_XXXXXX and unlinked it while open, which Kovalen refuses: libc-test left 18 files; tmpfile() now makes a nameless file in /dev/shm (user/musl/overlay/src/stdio/tmpfile.c; muslfiles checks it), and libc-test's own /tmp/testsuite-XXXXXX files, which a test unlinks while open or never (fflush-exit, no fork), are removed by libctest after each test. Each is fixed, and the runner now fails any test that ends with more file data or more names in /tmp than it began with, naming what is there. After the fixes 129 MiB are free before Notepad (plus 44 MiB of clean cache it can have), Notepad saves 50 MB in 246 ms, and a whole plain run ends with as much free as it started (179 972 KiB, start 179 740). Tests that take RAM away now drop both caches first (`mem_drop_caches`, leakcheck.h) and compare apart from the block cache, which refills (leakcheck.h, 9.); the AVX leak test too, its programs log. *Full `make test` on fade7ea (24 December 2026, `make -k`, then the parts it held back on b7b2ff8):* plain kernel 1570/1570 (Notepad's 50 MB save 216 ms; the page allocator and heap consistent after all tests), IOMMU 658/659 (`a_closing_camera_stream_races_the_switch_and_stop_safely`, xhci_test.c:1067 `raced > 0`: 200 streams closed and no ending met one being destroyed, so the race window was not hit that time; it passed alone behind the IOMMU, 8 hits), no-AML 271/271, C# image 18/18, host checks (the C# binding had stayed at kui 1.5 after the merged kui 1.6: regenerated in b7b2ff8), the C# and Rust checks, 53 quick fuzzers (the USB fuzzer did not link after the camera work, uvc_attach/uvc_detach missing: given empty ones in b7b2ff8, then it ran), Secure Boot, boot policy 18/18, boot stages 13/13, recovery, boot menu, GPT stick, secure screen, hardware faults, service kill, scrollback, battery and the early-fault test (BIOS 9 s, UEFI 11 s); run once. *Fresh review (24 December 2026)*: no deadlock, use-after-free or lost data found; three points fixed, each with a KTEST that fails without it: a program's page fault now waits for the block cache's lock instead of only trying it (`a_programs_reclaim_waits_for_the_block_cache_lock`), the block cache's walk is bounded and passes over blocks hit lately first (`block_reclaim_keeps_blocks_hit_lately`), and an evicted page cache page is wiped like a destroyed one - an encrypted volume's plain text (`page_cache_wipes_an_evicted_page`); the block.h comment that disks are waited for under the cache's lock was wrong and is fixed. The camera race test runs on until its window is hit (5/5 behind the IOMMU). | TK10 | closed |
| K660 | The Legion's built-in microphones are most likely a digital array on the processor's audio DSP (Intel SST / Sound Open Firmware; NHLT lists it), which Kovalen does not drive: only the headset jack (and a codec's analogue mic, where there is one) records. A DSP driver means SOF's firmware (signed by Intel, BSD-licensed), its IPC and topology, and the DMIC pipeline - a project of its own. `sudo audio report` on the Legion decides first | microphone | open |
| K661 | Agents never record: SYS_AUDIO is not in an agent's lot. A later agent feature that needs to hear (dictation for an assistant) would need a per-agent grant the person gives and the indicator shows - decide with the owner if wanted | microphone | open |
| K662 | Capture is 48 kHz 16-bit only (mono or stereo); a program wanting another rate or format converts it itself. Add resampling in the kernel's pump only if programs need it | microphone | done (December 2026): `audio_capture_config.rate` (a reserved word, 0 = 48000) takes any rate from 8000 to 48000; the pump runs each such stream's resampler (`drivers/audio/resample.c`: a Kaiser-windowed sinc, whole numbers, table from `tools/make_resample_table.py`), so nothing above the new half folds back; measured 4.1-4.6 ms per second of stereo on the build host (docs/AUDIO.md 4). Tests: KTESTs `resampler_*` (band passed, aliasing stopped by more than 60 dB, exact count and level, channels apart, cost), `capture_resamples_to_the_rate_asked`, bad rates in `capture_refuses_bad_configurations_and_no_device` and `mictest args`, `mictest tone` at 16 kHz and 44.1 kHz. 16-bit only still: a float format was not asked for |
| K663 | Without a desktop (a text console session) nobody can answer AUDIO_MIC_ASK: the question runs out after 120 s and the program is refused (root's programs still record). A console question (or `audio allow SUBJECT` for root) if wanted | microphone | open |
| K664 | Combo headset jacks on Realtek codecs often need vendor verbs (COEF) to switch the jack to headset-mic mode; the driver sets only the standard verbs. Check the Legion's report and a headset recording; add the codec's sequence (learned from its datasheet or read from Linux's patch_realtek.c, never copied) if it records silence | microphone | open |
| K665 | ~~The Recorder keeps a recording in memory (at most 30 minutes, 165 MiB) and writes it at Stop; stream long recordings to the disk as they are made (a WAV whose sizes are written last, with a safe save at the end)~~ **Done (25 December 2026, wip/debt-easy-d)**: a take streams into `file_save_begin`'s temporary file as it comes (no memory buffer; at most 12 h, the WAV limit), sizes written and synced every 10 s; Stop truncates to whole frames, writes the final sizes, syncs and renames (to a free name; a failure keeps the file, chosen and playable); a full disk stops the take and saves what was written whole; Record with nothing leaves no file; the next start finishes a crashed take (dead PID, the Recorder's own header) as "Recording N" or "(recovered)", deletes one shorter than a header, leaves other files. `recorder --selftest`'s `test_streaming`: the file growing and synced at 10 s (a WAV of 10 s mid-take), the take's name refused to Rename, Stop, cancel, a full disk mid-block, recovery (sizes, odd byte, samples read back, a taken name, a live PID and a foreign file left). Not tested: the 12-hour stop (a 4 GiB file); docs/AUDIO.md, docs/SAFE_SAVING.md | microphone | done |
| K666 | ~~The Recorder opens PCM WAV only (8/16/24-bit, 8-48 kHz, mono or stereo); no float, no compressed formats, no 96 kHz files (refused with the reader's words). Music's decoders could be shared later~~ **Done (25 December 2026, wip/debt-easy-d)**: one WAV reader for the Recorder and Music (`user/lib/wav.c`, `wav.h`): PCM 8/16/24/32-bit, IEEE float 32/64-bit, WAVE_FORMAT_EXTENSIBLE with either (GUID checked), the container from the block size; Music's lenient chunk walk kept, the Recorder's strict one. Files of 88.2-192 kHz play at a half or a quarter through a windowed-sinc low-pass (Kaiser, 63/127 taps, 0.001 dB to 20 kHz, -80 dB from 28 kHz; exact seeks), other rates refused with the rates that play; more than two channels refused in words. The Recorder plays from the file a block at a time (no 512 MiB limit) and Save as copies the file byte for byte. Tests: `wav_test` (2874 checks: every format, the filter's pass and stop bands, damaged heads), the fuzzer with float/extensible/high-rate seeds, `recorder --selftest` opening twelve formats (rate, length, level, zero crossings, a byte-identical Save as) and three refusals; docs/AUDIO.md section 5 | microphone | done |
| K667 | QEMU's HD Audio has no jack presence changes, so plugging and pulling a headset (recording moves between inputs) is tested only through the driver's test hooks; check it on the Legion | microphone | open |
| K668 | The microphone needs the Legion: `sudo audio report` (send it back), recording from a headset in the Recorder, the question window, the indicator's Stop, Settings' mute and Turn off | microphone | open |
| K669 | The microphone store's writes are paced (at most one a second, by the "microphone store" thread): a change reaches the disk within that second, and a power cut inside it loses that one change (the file is replaced whole, so the table before it stays). Write at once instead if the pacing is ever not needed (a per-account write budget, say) **Done** (owner's choice, 25 December 2026: the person's changes at once, and no write for a change that changes nothing). As it was, the first change after a quiet second was already written at once (by the thread); only a change within a second of the last write waited. Now (`security/device_access.c`, "WHEN IT IS WRITTEN") the person's own changes - an answer from the question window (devaccess_answer) and a change in Settings (devaccess_set with the new `by_person`) - are written in the call, before it returns, as a safe save (security_store_replace); pacing stays only for a program denying itself (mic_set_call / cam_set_call, `own`); denying what is denied already, or answering what is answered the same way, is never written. The camera's store is the same code and follows the same rule. KTESTs `mic_store_writes_the_persons_changes_at_once_and_paces_a_programs` (replaces mic_store_writes_are_paced) and `camera_store_writes_the_persons_changes_at_once`: the answer is in the file when the call returns, 20 self-denies make one write after the gap, a no-op makes none, a forget is in the file at once. docs/AUDIO.md section 3 and docs/CAMERA.md section 5 say so | microphone | done |
| K670 | ~~The question window and the indicator name an app by its installed name (`app:recorder` -> "recorder"), the identity the kernel checked, not the display name in its app.conf. Pass a verified display name from the app check (security/apps.c) if wanted~~ **Done (wip/debt-easy-a; the owner chose option B, 25 December 2026):** a new user library, `user/lib/app_catalog.c` (`app_catalog.h`), holds the Applications list: the built-in table (moved out of the desktop, Run... and About Kovalen kept in place) and the installed apps' app.conf (read as outside input: at most APPCONF_MAX bytes, parsed strictly, its name matching the kernel's list; a missing or broken one leaves the app named by its installed name). The question window (portalk's micask, microphone and camera) and the indicator (the desktop's pill) name a subject by `app_catalog_subject_name`: `bin:NAME` by the built-in title ("Recorder"); `app:NAME` by its app.conf title unless that title, trimmed and without case, is a built-in app's or another installed app's - then by NAME. The verified line ("The installed app \"NAME\"") stays, and the answer is still kept by subject. Tests in `portalk --selftest`: an installed app titled "Camera" (and "  cAMERA ") falls back to its name; two apps titled "Twin" and " twin " both do; a broken app.conf and a blank title do; bin: subjects show the title. **Fresh security review of 7abc226, all six points true and fixed with tests:** (1) app.conf allowed C1 controls, U+00A0 and other characters the fonts draw as nothing, so "Camera" plus a hidden character passed for "Camera" - the pill shows the name alone. appconf_parse now refuses a title or description that is not strict UTF-8 or has an invisible character (`appconf_invisible`: C0/C1, U+00A0, U+00AD, U+200B-U+200F, U+202A-U+202E, U+2060-U+206F, U+FEFF, odd spaces, fillers, variation selectors, tags; the fuzzer checks it with a decoder of its own, new seeds), and titles are compared by a visible skeleton (`user/lib/app_names.c`: what the fonts draw as nothing dropped, spaces collapsed, case folded); (2) the compare set now also holds the built-in programs, other installed apps' installed names (failed ones too), the system's own programs in /bin ("portalk", "desktop") and the system words ("kernel", "A program", "Kovalen", "Kovalen Security", "system", "root", "administrator"...); (3) the window's title names the subject too ("Microphone - Recorder", `micask_window_title`), never argv[0]; (4) icons: files over 1 MiB are not read and pictures over 256 x 256 not decoded; (5) startup.c's names are filled with atomic stores, [0] last with release (no NULL for a racing reader; no deterministic test for the race), and app_catalog_refresh is documented as not reentrant; (6) icons are kept by name and install, so a reinstalled app shows its new picture (the old one is kept, never freed: a window may hold it). Tests in `portalk --selftest`: 11 refused titles and descriptions, 18 lookalikes (incl. "Camera\xC2\x85", "Camera\xC2\xA0", a zero-width joiner, "portalk", "Kernel", another app's installed name), the window title, a reinstalled icon and an over-1-MiB icon. Left: lookalike letters from other scripts (Cyrillic "а" for Latin "a") still count as different - K730 | microphone | done |
| K671 | `kprintf_capture_keeps_one_owner_while_every_cpu_races_for_it` fails 3/3 on 4 CPUs in QEMU (TCG) on this host, on 4c12bc4 as on the microphone fixes: the helpers never win, because the main thread holds the capture over a slow serial print while the helpers' 3000 rounds each run out. The test (K443) needs its helpers to race while the main thread is not printing (a start barrier, or rounds bounded by time) **Done:** the code was right (one compare-and-swap owner); the test measured the emulator's speed. Reproduced on Development: 2 of 3 failed on 4 CPUs (helpers won 0, refused 12000). Now (`src/lib/kprintf_test.c`) the helpers race until the main thread says stop, and it says so only after its 200 rounds AND after the helpers have won at least 256 captures with the capture otherwise free (at most 10 s: a free capture nobody can take is then a real failure); each helper also stops after 60 s so nothing hangs. `won + refused` is checked against the rounds the helpers counted. KTEST=kprintf_capture REPEAT=10 on 4 CPUs and on 1: 20/20 each (the race test: helpers won about 11000-13000 captures on 4 CPUs, 324 on 1) | tests | done |
| K690 | The Camera app shows the picture only: no photos, no videos (owner, 24 December 2026: "No recording for the moment"). Taking a photo (a safe save of a JPEG or PNG into ~/Pictures) and recording video (needs an encoder: a licence-fitting one, PLAN.md section 7) when the owner asks | camera | open |
| K691 | A camera behind a USB hub is not attached: the xHCI driver reads devices on the root ports only, no external hubs for any device yet (`camera report`'s verdict says "a camera behind a USB hub is not read yet"). Laptop webcams normally sit on a root port; an external camera on a hub needs hub support first, then the hub's transaction translator in the slot context for full speed isochronous transfers | camera | open |
| K692 | One page (4096 bytes) per isochronous interval at most: a transfer descriptor is one TRB of one page. High speed tops out at 3x1024 = 3072 bytes a microframe, so every USB 2 camera fits; a SuperSpeed camera with more than 4 KiB an interval (bursts) is refused with -ENOSYS (the report says so). Multi-TRB TDs (a TD spanning pages with Normal TRBs chained) lift it. Also SuperSpeed: a broken camera on a USB 3 port keeps its port enabled (PED can't disable a USB 3 port; Linux leaves them too), so its light may stay on until it is unplugged; a USB 2 camera's port is turned off | camera | open |
| K693 | Cameras that stream on a bulk endpoint (allowed by UVC; a minority of webcams) are reported, not streamed: open says -ENOSYS. A bulk stream needs a ring of bulk IN transfers of dwMaxPayloadTransferSize and the same payload assembler | camera | open |
| K694 | The camera needs the Legion: `sudo camera report` first (send it back: the webcam's descriptors, formats and bus speed), then the Camera app's picture, the light going off at Turn camera off, the indicator's Stop, Settings' switch, the question window, and what the right-side camera switch (the e-shutter, which removes the camera from the bus) and a privacy shutter report do. Everything so far runs on a made-up camera on a pretend xHCI controller (QEMU has no USB video device) First run on the Legion (24 December 2026): the stream failed and its stop crashed the USB controller (fixed on wip/camera-fix, K715, K716); the next ISO is the next try | camera | open |
| K695 | One camera and one stream at a time: the first usable camera registered is the one opened; a second camera (a laptop's IR face camera on its own video function, an external webcam) is listed in the report but can't be chosen. CAMERA_OPEN could take a device index when a program needs it | camera | open |
| K696 | No camera controls (brightness, contrast, exposure, white balance, focus: the processing unit and camera terminal controls), no still-image capture method, and the UVC status interrupt endpoint is not read (button presses, control changes, a privacy shutter changing): the shutter is read with GET_CUR when asked, cached 1 s, one read at a time. The payload headers' PTS and SCR are checked and skipped, not used: a picture's time is when its last payload arrived (camera_frame.time_ns); a program syncing pictures to sound would want the camera's clock | camera | open |
| K697 | Motion JPEG pictures are decoded in the Camera app in full size each frame (user/gfx/jpeg.c, into the picture's own surface); at 1280x720 30 fps on the Legion that is real processor time. Measure it there (System Monitor), and decode at half size (scale_shift) when the window is smaller, or keep YUY2 where the bus allows (the default) | camera | open |
| K698 | CAMERA_LIST and CAMERA_INFO (and the microphone's AUDIO_CAPTURE_LIST and AUDIO_MIC_INFO) tell any program that is not an agent which program of which account uses the camera or microphone now: its pid, uid and program name. Same as the microphone (by design, for the indicator and `camera`/`audio` on a shared machine); a fresh review (24 December 2026) asked whether another account's users should be hidden from a person's programs (shown as "another account"). The owner decides | camera | open |
| K699 | Without a desktop (a text console session) nobody can answer CAMERA_ASK, as for the microphone (K663): the question runs out after 120 s and the program is refused; root's programs still get the camera. A console question (or `camera allow SUBJECT` for root) if wanted | camera | open |
| K720 | Names other than localhost don't resolve in musl programs (C and Rust alike, docs/MUSL.md 5.6c): musl finds no `/etc/resolv.conf`, asks a DNS server at 127.0.0.1 where nobody listens, and fails after about 5 s with `EAI_AGAIN`. Localhost names and `/config/hosts` work (0010 patch). Options: route musl's DNS step to Kovalen's `dns_client.c` in the layer (its servers from DHCP or the person's choice, random IDs from the kernel, its cache; one resolver for the whole system) - recommended; or write a `resolv.conf` musl reads from the network settings (two resolvers, musl's IDs from its own clock-seeded generator) **Fixed (wip/critical5):** the second option, made safe: patch 0011 has musl take its servers from Kovalen (`[dns]` of /config/network.conf when custom, else DHCP's via NET_DNS, the lease's domain as search domain; overlay/src/kovalen/dns.c), every query id from getrandom (not the clock), the kernel's random source ports, and no server known fails at once with EAI_AGAIN instead of asking 127.0.0.1. Routing to dns_client.c was left: it would put a second resolver's code and its cache into every musl program, and musl's own handles AAAA, search domains and TCP retries already; the shared cache is K806. Test: KTEST musl_resolver_asks_the_persons_name_servers_with_random_ids (`muslnet dns`: its own server on 127.0.0.1:53, ids all different, automatic mode no longer asks it) | musl / net | fixed |
| K721 | The kernel shell (the Terminal, the rescue console) now starts any name that is not one of its commands as a program (K655), so a typo reaches the spawn and its checks rather than "Unknown command" at once: the answer is the same message when nothing is found, and the spawn decides as for `run`. Have a fresh security agent review this together with the reserved names (`shell_names.h`), the new `shell_split` and kosh's app lookup before the merge. **Reviewed** (24 December 2026, a fresh agent; nothing critical or high, no way around a check). Verdicts: (1) true: `run prog a\ &` dropped the argument "a &" as if it were the background `&` - the background is now decided from the split words (`shell_split_plain`: a last plain word `&` only); (2) true, speed: the 128 KiB hash buffer was over the heap's kept-block limit (64 KiB), so every app file mapped, unmapped and shot down the TLB - a file smaller than 128 KiB now gets a buffer its own size; (3) true, low: an app could still take a kernel shell command's name (`run`, `format`, ...) - `apps_begin` refuses every one; (4) true but harmless: the kernel shell matches its command before quotes are parsed, so `"reboot"` reaches the spawn (same checks; left as it is). Its note on BLAKE2b: the 768-byte stack wipe covers the frames with today's compiler; the margin depends on frame sizes (watch it if the compiler changes). Each fix has a KTEST | shell | done |
| K700 | Thread names reach the kernel (K587) and show in crash reports, the kernel's thread list and the wake-up list, but Task Manager lists programs only: no per-thread view (names, CPU time per thread). Add one when a program with many threads needs it | Rust groundwork | open |
| K701 | Kovalen has no input method (IME): text comes as each key's character, with dead keys and AltGr applied by Kovalen's layouts, so languages that need composition (Chinese, Japanese, Korean) can't be typed in any app, and winit's `Ime` events never come. An IME belongs in the input layer and the desktop (a candidate window the system draws), then wm.h and the flat interface | Rust groundwork | open |
| K702 | The clipboard has no "it changed" notification: a program that shows whether Paste is possible polls `clipboard_sequence` (kovalen-window: `clipboard::sequence`). A WM_EV_CLIPBOARD from the desktop (or a kernel wait on the sequence) if apps need it | Rust groundwork | open |
| K703 | winit's file-drop mapping (`HoveredFile`, `DroppedFile`, `HoveredFileCancelled`) and the patched crates as a whole are run only by Kovalen-apps' glowmoth test, which drags nothing: `rustwindow` tests the kovalen-window drags under it. A winit test program on Kovalen's test image would need the patched crates there (K613: fetched) | Rust groundwork | open |
| K704 | A program's window budget (32 windows, 8 screens of pixels) is per program, and the desktop takes 24 programs: one account running many programs can still make the desktop hold up to 24 x 8 screens of buffers (about 1.6 GB at 1920 x 1080; the system's own windows keep 8 slots of their own since the review, so the chooser and the root dialog still open). Options for the owner: (a) one budget per account (uid) across its programs; (b) one budget for all programs together, with the person's own windows first; (c) per app (catalog identity), so one app's many processes share one. (a) is the simplest and closes the gap for an ordinary account  Closed (25 December 2026, wip/rust-ground; the owner chose (a)): `WM_ACCOUNT_SCREENS` 12 screens per uid beside the program's 8; KTEST `desktop_window_budget_is_shared_by_an_account` | Rust groundwork review | closed |
| K715 | The Legion's camera stream met a TRB Error (code 5) on 24 December 2026: the controller refused one of our Isoch TRBs, why is not known (the TRB and the endpoint context match xHCI 4.11.2.3, 6.2.3, 6.4.1.3 and Linux's xhci for high speed, 1020x3 bytes, interval 1). The stream now survives it (started again, 3 times in 10 s) and `camera report` shows the refused TRB word for word, the endpoint's state and every completion code's count. Owner: open the Camera app, then send `sudo camera report`'s "last stream" lines; the fix follows from them  25 December 2026, the owner's photo from the signed ISO (e68e54d): every stream's FIRST TRB (ring slot 0) is refused at once, all three restarts too - so it is the form, not a timing: `000 00000bf4 80024625` = 3060 bytes, SIA, TLBPC 2, TBC 0, BEI, IOC, ISP, Isoch. Now (VIDEO FORMS in xhci.c) a stream whose first transfer is refused is started again with form 1 (no BEI), then form 2 (no BEI, no ISP); the form that works is kept for the device, `camera report` says which, and the first refusal logs the error event and the endpoint context as the controller holds it. KTEST `a_usb_camera_whose_first_transfer_is_refused_tries_the_other_trb_forms`. Owner: open the Camera app on the next ISO and photograph the camera lines | camera, xHCI | open (Legion) |
| K716 | A camera that doesn't answer SET_INTERFACE 0 at the turn off (twice) may keep its light on: its endpoint is dropped first, so the controller is safe, and the report counts it ("alternate setting 0 refused"), but nothing turns the sensor off. If the Legion shows it, turn its USB 2 port off as for a broken camera (it comes back after a port reset) | camera | open |
| K710 | A USB disk that drops off its bus (the Legion, 24 December 2026: a camera fault made a host system error, the xHCI controller was reset, the boot stick came back as usb1 while usb0 - the system disk and the vault crypt0 on it - stayed dead: read errors every minute, the accounts unreadable, ext4 read-only, nothing could be saved) is a new disk, and everything mounted from the old one is lost | Legion, 24 December 2026 **Owner's decisions (25 December 2026):** a 30 s wait (REATTACH_MS); a disk without a USB serial number is taken back on the content check (twins refused as built); a re-attached system disk is written again without asking once the check passes | **Done in code (wip/usb-recover):** drivers/usb/msc.c "WHEN THE DISK GOES AWAY FOR A MOMENT". A USB disk in use (mounted, a volume on it) or holding unwritten data waits up to 30 s when its transport goes; its reads, writes and flushes wait (bounded), a command that met the loss is sent again once it is back. A USB disk that appears is taken for a waiting one only when the USB ids, serial number (read from its iSerialNumber string now), INQUIRY model, size, block size and write protection match AND its first 40 sectors (MBR, GPT header and entries) read back exactly as the driver last read or wrote them AND every clean block the cache holds of it (up to 16, block_sample_clean) reads back the same; then the existing block device gets the new transport (partitions, mounts, open files, the encrypted volume, kept writes carry on). Anything else - another stick, two waiting disks that look the same, another same-looking disk that dropped too (lost, or lost in the last REATTACH_MS + 8 s: TWINS), a write it took since the last flush that does not read back (it lost its power), a partition-table write the drop cut off - is refused with a log line and becomes a new disk; nothing is written to it. Serial numbers are compared whole (all of the string's UTF-16 units). While it waits, the flusher and the cache's room-making pass it by, and a shutdown does not wait for it. Not back in time: as before K710 (lost, unmounted when its files are closed), with a line that says so and what to do. KTESTs in src/drivers/usb/msc_reattach_test.c. **Owner to confirm:** the 30 s time-out (REATTACH_MS; a stick is back in ~1 s, a hard disk may need 20 s to spin up); that a disk without a USB serial number may be taken back on the content check alone (today: yes, unless a twin dropped too; the stricter choice: only when its first sectors hold a GPT with a disk GUID, or never); that a re-attached system disk is written again without asking (today: yes, after the check). **Open:** the Legion check (the camera bug is fixed on wip/camera-fix, so the drop must be provoked another way, or watched for) | in code; Legion open |
| K711 | A USB stick that lost its POWER during a controller reset (the port power is switched off and on again on controllers with port power control) may have dropped writes it held in its own cache since the last flush (at most a few seconds, the flusher's interval); after K710 takes it back, the file systems above would not know. **Done in part (two reviews, 24 December 2026):** the driver keeps the place and checksum of the first and last block of the last 32 write commands since the last successful flush and reads them back before a re-attach: one that is not there refuses the disk (it lost its cache). Writes that can no longer be checked (pushed out by newer ones, overwritten in part, or met by a failed write) are counted; if any are left, the disk is taken back with a LASTING error raised before any request goes on (block_mark_lost, the WHEN WRITES FAIL path: counted in lost_writes, read-only but readable, every sync and fsync of it and of a volume on it says -EIO until it is plugged in again) - a sync that waited through the drop, or the background flusher, can't swallow it. A bridge without SYNCHRONIZE CACHE treats each sync as its flush point (it has nothing to flush; its sync said 0 before K710 too). The whole content check ends after 10 s (CHECK_MS): a slow device is refused rather than hold the driver's list lock. **Inherent:** a clone of the disk plugged in while it waits - no unflushed writes to tell them apart, the same sampled content - is taken for it. **Owner to choose:** (a) today's: take it back with the lasting error - its data stays readable and copyable, but the system disk turns read-only (saves fail until a restart); (b) refuse any disk with unchecked writes since the last flush - lost as before K710 (unmounted when its files close). A fuller answer for (a): remember every range written since the last flush and write them again from the cache after a re-attach (direct writes of an encrypted volume are not cached on the disk below: they would need the volume's own blocks) **Owner's decisions (25 December 2026):** option (a), a disk back with writes that could not be checked is taken back with the lasting error (readable, read-only, every sync -EIO until replugged); a bridge without SYNCHRONIZE CACHE counts each sync as its flush point | K710 | in part; owner to choose |
| K712 | While a USB disk waits to come back (K710), the System Monitor, Task Manager and the volume list do not say so yet: they should show "waiting for the disk to come back (n s left)" and which programs wait for it. **Done (review, 24 December 2026):** the flag reaches the disk listings (DISK_WAITING in DISK_IO and the disk service's disk_info; block_io_info.waiting) and the Disks app shows "went away, waiting for it to come back"; the flusher, its file-system sync and the cache's room-making no longer wait for the disk (block_waiting); a shutdown no longer waits for it (block_set_shutting_down). **Open:** the other apps' display; the disk service's description of a waiting disk reads its partition table through the cache, which waits if those blocks were evicted | K710 | in part |
| K730 | ~~A title made of lookalike letters from another script ("Саmera" with Cyrillic С and а) passes for a built-in app's in the indicator pill, which shows only the name (the question window still has its verified line). Needs a confusables table (Unicode TR39 skeletons) in `user/lib/app_names.c`, or refusing mixed-script titles in appconf~~ Fixed (25 December 2026, wip/menus): user/lib/app_names.c `confusable` maps the Greek and Cyrillic letters that look Latin and the dotless i to Latin (a subset of Unicode TR39's confusables) before the comparison, so "Саmera", "Cαmеrа" and "САМЕRА" are refused as a built-in's name; a real Cyrillic title is shown as it is. Tests in portalk's self-test. | user/lib | fixed |
| K760 | The RAM file system refuses removing the name of a file that is still open (EBUSY; docs/MUSL.md `unlink`). POSIX programs make a temporary file and remove its name at once: .NET's anonymous `MemoryMappedFile` (`MemoryMappedFile.CreateNew(null, ...)`) does, so it fails with an IOException and leaves the file in /tmp (cstests `mapped` checks the refusal and removes the file). Fix: a removed-but-open file lives on, nameless, until its last handle and mapping go, as on Linux (memfd_create's nameless files show the way) **Fixed (wip/critical5):** /tmp is a ramfs with `ramfs_unlink_open`, as /dev/shm: a removed open or mapped file lives on, nameless, until its last handle (its pages still count against the ramfs limits); an open folder stays busy, and other RAM folders (/, homes in memory) keep the refusal. Tests: dev_shm_holds_shared_memory_by_name_for_everyone (/tmp: write after unlink, read back, the name free again, an open folder -EBUSY); cstests `mapped` now requires the anonymous MemoryMappedFile to work and leave nothing in /tmp (C# 20/20) | K645, src/fs | fixed |
| K761 | The media session (from K541): the track keys (play/pause, next, previous, stop) reach the desktop but do nothing - no app is told. Needs: which app gets them (one owner at a time, the last that played, the person's choice), its title and state for a flyout, lock-screen controls, then Music as its first user. Owner (25 December 2026): designed later as its own small task | TK7 | open |
| K762 | The volume keys while another program holds the input (from K541, second review): a program that opened the input without `INPUT_OPEN_MEDIA_KEYS` (a v1 full-screen game, inputtest, a standalone kui window) never gets the media keys, and the desktop, not holding the input then, doesn't either - Volume Up/Down and Mute do nothing until it lets go. A fallback in the hub that sets the master volume itself was not chosen (25 December 2026): it would tie the input hub to the audio driver and make a second place that decides the volume step and the mute state the sound flyout shows. Needs: the hub hands such keys to the desktop while another program holds the input (a narrow side channel for these three keys only), or the owner's choice of another way | TK7 | open |
| K770 | The login screen's Keyboard layout menu was refused: with nobody logged in only root could switch the layout, and the login screen runs as `nobody`. **Owner decided (25 December 2026): allow it. Done:** a narrow rule in the input gate (`input_may_set_layout` and `layout_check` in src/proc/syscall_input.c, `session_is_login_screen` in src/session/session.c): SET_LAYOUT only, for the program sessionk started as the login screen, as `nobody`, not an agent, in the foreground, while nobody is logged in and before it has logged anyone in; -EBUSY under the secure screen or a lock first, as before; the pointer and key repeat stay root's. `INPUT_EXPLAIN_SET_LAYOUT` (4) answers for it; `keymap`, Settings > Keyboard and the login screen ask it. When someone logs in at the login screen the kernel puts the layout back as it was when the round's first login screen started (`restore_login_layout`), and the desktop then sets the person's own. KTESTs (and secure-screen-test.sh end to end): `input_layout_rule_lets_only_the_login_screen_switch_before_login`, `only_the_login_screen_may_switch_the_layout_while_nobody_is_logged_in` (the login screen allowed; another `nobody` program in front refused; the login screen refused once someone is logged in, and when not in front; the layout put back at a login)  The test hooks (`session_test_login_pid`, `session_test_login_round`) are built into every kernel like the other `session_test_*` hooks: no guard exists for them to follow (a fresh review, 25 December 2026, asked)| login | fixed |
| K771 | The login screen's accessibility choices (high contrast, text size) hold only for that login screen, in memory: nobody is logged in, and `nobody` may write no settings. **Owner (25 December 2026): later** - a machine-wide "at the login screen" setting, set by root, that the login screen reads | login | open (later) |
| K772 | Kovalen has no sleep (suspend to RAM), so the login screen's Power menu has Restart and Shut down only. Add Sleep there when the kernel can suspend | login | open |
| K773 | The login screen's first stage makes a kui-format meaning tree (`login_welcome_meaning`, checked by tests) but no channel lets an agent or a reader read it from the login screen, as for the desktop's shell (K680) | login | open |
| K774 | /res/login.png (Glass Waves with the logo moved up for the old login card, K352) was no longer drawn once the login screen showed the desktop picture. **Owner decided (25 December 2026): remove it. Done:** the file, Settings > Wallpaper's special case for it, and tools/make_login_wallpaper.py's mode that made it (its `--avatar` mode, which makes res/login-k.png, stays and still makes the same picture) | login | fixed |
| K775 | Found by the fresh review of K770 (25 December 2026): the layout was put back only when someone logged in at the login screen, so a console login after a login screen that switched the layout and died kept that layout, and the stale record later overwrote the person's own at the next graphical login. **Done:** `login_commit` (the one place every login commits, the login screen's and the console's) puts the layout back and closes the round. KTEST: `only_the_login_screen_may_switch_the_layout_while_nobody_is_logged_in` opens a round, switches, commits through `login_commit`, and checks the layout came back and a second login changes nothing | login | fixed |
| K776 | Found by the same review: an Enter or Space held on the login screen's first stage opened the sign-in, and its repeats then typed spaces into the name or said "Type your user name." **Done:** the key that opened the sign-in has its repeats dropped until it is let go (main.c, `held_from_first`); `login --selftest` holds Space and Enter (5 repeats each: nothing typed, nothing said; let go and pressed again, Space types) | login | fixed |
| K777 | Found by the same review: a Wi-Fi network's name (anyone's to choose) with bidirectional controls, zero-width characters or invalid UTF-8 went into the login screen's network menu and meaning tree as it was. **Done:** `gfx_text_safe` (user/gfx/font.c, shared) replaces invalid UTF-8, controls (C0, DEL, C1), bidi controls (U+061C, U+200E-200F, U+202A-202E, U+2066-2069) and invisible characters (U+200B-200D, U+2060-2064, U+FEFF) with a visible U+FFFD; the login screen runs the network's name and the kernel's Wi-Fi words through it, its lines hold the longest name whole (LOGIN_WORDS_MAX), and the meaning tree never cuts a character in two. Host check: a hostile name (each kind) reaches neither the words nor the tree, the whole tree is valid UTF-8, and `gfx_text_safe`'s edge cases | login | fixed |
| K778 | Other places show or quote outside text without `gfx_text_safe` (K777): kui's meaning.c quotes bytes below 0x20 but passes bidi and invisible characters and invalid UTF-8 into the meaning tree; the desktop's network flyout and Settings > Network show Wi-Fi names as they come. Move them onto `gfx_text_safe` (meaning.c's output is a stable contract: its tests and the reader's expectations change with it) | kui, desktop | open |
| K780 | The Virtual Keyboard has no click sound: Kovalen has no simple path for a program's interface sounds: a program plays sound only through an audio stream of its own, too heavy to open for a 30 ms click. A system sound call (named sounds, mixed by the system, following the sound flyout's volume and mute) would serve the keyboard, notifications and dialogs | vkeyboard | open |
| K781 | No on-screen keyboard on the lock and login screens: they are separate programs on the kernel's secure screen, which the desktop's keyboard can't reach (and must not: the gate refuses while locked). A keyboard drawn by the lock and login programs themselves, inside the secure screen, is the way | vkeyboard | open |
| K782 | The on-screen Caps, Num and Scroll Lock are the on-screen keyboard's own (XORed with the hardware's): the hardware keyboard and its lights don't follow them, so a person using both sees two states. Changing the kernel's lock state needs a new, narrow call (the desktop only) | vkeyboard | open |
| K783 | A key typed with the Virtual Keyboard is never a desktop shortcut (the Windows key's menu, Alt+Tab, Super+R, Alt+F4) and never Ctrl+Alt+Del or the agents' stop key: by design, so no program can reach them by sending keys. A person who can't use a physical keyboard has the mouse for those today; whether a few (the Windows key's menu, Alt+Tab) should be allowed from the genuine keyboard is the owner's decision | vkeyboard | open (owner decides) |
| K784 | ~~The docked keyboard is not kept above other windows: maximized windows fit above it, but a floating window can be dragged over it (it comes back on top when clicked)~~ Fixed (25 December 2026, wip/menus): windows.c `top_slot` keeps docked windows at the top of the stack: a window raised, or opened, goes just under them; docking raises the keyboard. The shell scene checks a raised and a new window stay under the dock. | vkeyboard | fixed |
| K785 | No word suggestions (design C's strip): it needs a word list per language and a way to type a whole word as keys; left out | vkeyboard | open |
| K786 | The floating keyboard moves only by its title bar (not by its body), and the docked one has no handle to change its height: it is 38% of the screen, between 240 and 420 pixels | vkeyboard | open |
| K787 | The Virtual Keyboard needs the Legion: typing into Notepad and Files with the touchpad and a mouse, sticky keys, the dock with a maximized window, the number pad, hover to type, high contrast and 150% | vkeyboard | open (Legion) |
| K788 | ~~The keyboard looks at the layout every two seconds (SYS_INPUT_STATE): a layout change shows on its labels within two seconds, not at once. An event from the desktop (it hears the layout change) would make it immediate~~ Fixed (25 December 2026, wip/menus): the desktop tells the keyboard at once after it switches the layout (`vkeys_layout_changed`), and the keyboard reads the layout on every word from the desktop; the two-second look stays for changes made elsewhere. vkeyboard's self-test `test_layout_told`. | vkeyboard | fixed |
| K789 | No typing into system windows: while the file chooser, an agent's question or the root dialog is open the Virtual Keyboard types nothing, so a person who only has it can't type a file name in Open or Save, or a password. The file chooser's name field could accept it (portalk is a system program and could take the keyboard's keys with the same gate); the root dialog's password stays out until the threat (a stranger watching what is clicked) is weighed. The owner decides | vkeyboard | open (owner decides) |
| K790 | The Magnifier needs the Legion: the lens following the touchpad and a mouse at 1x-32x, its accent outline with each accent, Super+Esc, a lens at the screen's edges, and its cost while moving (the desktop's frame statistics, Super+F) | magnifier | open (Legion) |
| K791 | The Magnifier has only the lens: no full-screen magnifier (the whole screen zoomed, panning with the pointer) and no docked one (a strip at the top showing the area around the pointer), and no smoothing or colour inversion inside the lens. Each is the desktop's work on the frame it composes, as the lens is | magnifier | open |
| K792 | The zoom and the lens's size change only in the Magnifier's window: no keys that work anywhere (Super+Plus / Super+Minus) and no wheel with a modifier. The desktop has the keys; it would need the zoom steps and a way to tell the app what changed (WM_EV_MAGNIFIER does that already) | magnifier | open |
| K793 | The lens follows only the pointer, not the keyboard focus or the text caret: the desktop doesn't know where a program's caret is. A program could say so (a caret rectangle in the meaning tree, or a small message), which a screen reader (TK9 part 2) needs as well | magnifier, TK9 | open |
| K794 | No lens on the lock and login screens: they are separate programs on the kernel's secure screen, which the desktop can't draw over (as K781 for the on-screen keyboard). After an unlock the lens is back as it was | magnifier | open |
| K795 | ~~Snip can't copy a snip bigger than the clipboard holds (4 MB; a whole 1080p screen is 6.2 MB)~~ Fixed (owner, 25 December 2026: "the clipboard must handle big files also"; 64 MB per item chosen): CLIPBOARD_ITEM_LIMIT 64 MB per format and CLIPBOARD_TOTAL_LIMIT 128 MB per clip, added beside v1's frozen 4/8 MB (apps built before keep working); every blob alive counted, together at most a quarter of RAM, else -ENOMEM before allocating; sizes checked before anything is allocated. Files of any size already went by path. Tests: the kernel clipboard test (64 MB+1 and 128 MB+1 refused unallocated, 5 MB kept whole, the RAM cap refusing and giving room back), Snip's self-test (a whole 1080p screen copied, 192 MB refused) | snip, clipboard | fixed |
| K796 | Snip needs the Legion: Super+Shift+S from any app, the three ways with the touchpad and a mouse, a delay with a menu open, the accent outline, Copy into Paint, Save as PNG, and how long a whole-screen PNG takes to write | snip | open (Legion) |
| K797 | Snip's window way takes the window's rectangle from the frozen picture: whatever covered part of it is in the snip too (Windows does the same for a covered window), and a window that moved during the capture is cut where it was | snip | open |
| K798 | Snip has no pen, highlighter, crop or free-form shape (the owner chose snip, copy and save only), no snip history and no capture of the lock or login screens (the secure screen, as K794) | snip | open |
| K799 | A shortcut names a path: a target that is moved or renamed is not followed (Windows tracks link targets by an object id); opening it says it is broken and offers to delete it | shortcuts | open |
| K800 | ~~The file chooser (portalk) lists a shortcut as a file rather than following it~~ Fixed (25 December 2026, wip/menus): a shortcut stands for its target - a folder's opens that folder (and is the folder chosen in folder mode), a file's is the file chosen when its type fits, a broken one is not offered; in Save a shortcut to a file is refused with a message. portalk's self-test `test_shortcuts`. "Add to desktop" for apps moved to K805 | shortcuts | fixed |
| K805 | No "Add to desktop" for apps in the Applications menu: a shortcut names a path, and an installed app is started by its name (spawn finds it, its declared rights with it), so an app shortcut needs its own target kind in the shortcut format (the app's name, opened through the catalogue, drawn with its own icon) rather than a path to its program | shortcuts | open |
| K806 | musl programs and Kovalen's own resolver (dns_client.c) ask the same servers but share no cache: every musl program asks for itself, and a name looked up by one isn't known to the next. A system resolver service (a port both libraries ask) would give one cache and one place to see and limit lookups (docs/AI.md 3.1); measure first whether lookups cost enough to matter | musl / net | open |
| K801 | The right-click menus have no Share (the owner left it out with "Show more options", 25 December 2026): Kovalen has no share targets yet (mail, nearby devices, an app's own) | menus | later |
| K802 | Kovalen-apps' games declare no `category = games` yet, so they show under Accessories in Start and in the desktop's Open > until each app.conf gets the line (Kovalen-apps, next rebuild) | menus | open |
| K803 | ~~Files' tool row has no "Paste into this folder" for a selected folder (the desktop's has): Files pastes only into the folder shown; it needs a paste-into command with the same checks and undo~~ Fixed (25 December 2026, wip/menus): CMD_PASTE_INTO (the tool row's Paste into this folder for one selected folder): the same checks as Paste (not read-only, not the Trash, files on the clipboard, person-only like Paste) and the same undo; Files' self-test pastes a file into a folder as an agent would and finds it there. | menus | fixed |
| K804 | The new right-click menus need the Legion: the desktop's and Files' menus with the touchpad and a mouse, submenus at the screen's edges, the tool row's tooltips, Open > with installed apps, and high contrast | menus | open (Legion) |
| K680 | The desktop's shell (the panel and its flyouts) has no meaning tree, so an agent can't read or move the sound flyout's sliders as it can a kui window's: its parts have names and states (`volume_flyout_describe`: "Mute Music", "Music volume"), but only the shell's self-test reads them. An agent changes a program's volume today through AUDIO_PROGRAM_VOLUME or `volume app NAME N`, under the kernel's rule. Fix: the shell describes its open flyout as a kui window's meaning tree does (or the flyout moves to kui), with each part's actions | shell, docs/AI.md 3.1 | open |
| K681 | ~~Settings > Sound's Apps card names a program by its program name ("music", "calc"), while the panel's flyout shows the Applications list's name and icon ("Music", "Calculator"): the catalogue is the desktop's (apps.c), not shared. Fix: the app names and icons in a small library both use (installed apps' names from their .kapp too)~~ **Done (wip/debt-easy-a; the owner chose option A, 25 December 2026):** Settings > Sound's Apps card names each program with the call the flyout uses (`app_catalog_program_name`: "Music", "Calculator"; an unknown program by its own name) and shows the same icon, 16 points before the name (the icon loader moved from the desktop to `user/lib/app_icons.c`; a new `part_row_open_picture`). The startup apps' second copy of the names (user/lib/startup.c) now comes from the same table. Test: the Settings selftest shows fake programs on the Sound page and finds the rows "Music", "Calculator" and "mystery" (never "calc") | shell, Settings | done |
| K682 | Music's self-test scrolls and clicks Songs, Albums, Artists, Folders and the Queue, but not the Playlists page (the test library has no playlists): its tiles are drawn by the same code as Albums', with the same click and double-click rule, but the page itself isn't driven. Fix: the scene makes a few playlists and the scrolling and click steps take Playlists and an open playlist too. **Done (25 December 2026, wip/debt-easy-b):** the row held (`test_scrolling` covered five views; the only playlist test drove a one-tile page by keys). scenes.c `scene_playlists` makes 60 playlists through playlist.c's own calls (Mix 01 the whole library, the others three songs each); the scrolling steps now take the Playlists page and an open playlist (Mix 01) too, at 100% and 150%, by the wheel, the bar's thumb and track, and End; the click steps take Playlists with Artists and Folders (a click chooses, a double-click opens), then in the open Mix 05 a click chooses a row and plays nothing, its menu comes by `kui_act`, Backspace goes back to the tiles. Music's self-test: scrolling 232 checks, `make test-one KTEST=music_core_passes_its_self_test REPEAT=2` 2/2 | Music | done |
| K683 | `KUI_WHEEL_PASSES` (kui 1.6) can't be said in a layout file or from Lua (`wheel-passes`): only C programs have tracked elements today, so nothing needs it there yet. Add it to the catalogue when a layout file or a script gets tracked elements. **Done (25 December 2026, wip/debt-easy-b):** the row holds: `<custom>` is the only element with `track`, and it is not offered in files or to `kui_element` (Lua), so no file or script can make a tracked element yet. `wheel-passes` is now in the catalogue as the 66th property (past 1.0's mask, beside `content-colors`), on every element that takes `track`, a behaviour toggle for a designer; the layout reader and writer and the inspector read and write it, so `kui_inspect` shows `wheel-passes = true` for Music's queue grip, and the day `<custom>` reaches files or Lua (`wheel_passes`, the binding's `_` to `-`) it works with nothing more to add. Until then a file or a script is refused it by name, as for `track`. docs/TOOLKIT.md ("Built in 1.7") and docs/KUI_CATALOG.md (generated). Host tests: kui_layout_test `test_wheel_passes` (the catalogue, the hints, the inspector with and without the flag, the refusals in a file and in `kui_element`), kuilua_test (refused by name on a box); the generated C# binding (`make kui-cs-binding`) counts 66 properties | kui | done |
| K684 | Owner decided (24 December 2026): the sound flyout's Apps list shows only apps using sound (programs with streams, playing or paused), as built and as Windows does; open apps that never made a sound are not listed | shell | closed (owner decided) |
| K740 | ~~A `ktest=` (or `ktest.dirs=`, `ktest.not=`) value longer than its buffer in src/test/ktest.c (159 bytes for `ktest=`) is not used, and the run silently becomes the full run (seen 25 December 2026: a 163-byte `KTEST=` list ran all 1576 tests). `ktest_option_value` returns false for a value too long, as for a missing one. Refuse it loudly (say the option is too long and stop the run), or take a bigger buffer, with a KTEST~~ Fixed (25 December 2026, wip/menus): `ktest_option` tells absent, found, empty and too long apart; a too-long or empty `ktest`, `ktest.dirs`, `ktest.not` or `ktest.until` is refused with the reason and the run ends as failed (0 of 1 passed), and `make` refuses a `KTEST=` over 159 characters before booting. KTEST `ktest_options_too_long_or_empty_are_told_apart`. | debt-easy-e | fixed |
| K741 | Run as a group of their own (`make test-one KTEST=give_back,give_every,frees_every,frees_clean,ends_only,biggest,irq_vector_pool,leaks_noth,no_wakeup,page_cache,input_state_for`, 37 tests), some memory-count tests fail on `Development` (66141e5) as well as with K450: `memory_on_touch_a_refused_touch_ends_only_that_program` (on_touch_test.c:424, 5 pages fewer, one heap object more, on 1 and 4 CPUs), `a_shared_object_destroyed_under_its_futex_sleepers_frees_cleanly` (memory_test.c:465, 3 pages, 1 CPU), `page_caches_made_found_and_dropped_from_four_threads_stay_right` (memory_test.c:676, 3 pages, 4 CPUs, with K450 only once) and frames_test.c:370 (3 heap objects, 4 CPUs, Development). They pass in the full run's order. Something an earlier test of the full run sets up (a cache filled, a service's first allocation) is otherwise made during these tests and kept: find which, and make each test's count independent of the tests before it | debt-easy-e | open |
| K742 | On QEMU without KVM under load, the kernel's timer falls behind the real-time clock chip by 60-970 ms between two of rtc-align's minute re-anchors (seen 25 December 2026 after the 4.9 s `audio_stream_clock_runs_at_the_real_rate` test: "the timer drifted -973 ms from the chip's second"); each re-anchor then steps the wall clock forward by that much. Not a late look (K589 sets those aside); the emulator's timer loses time against the host's clock. Decide whether a re-anchor should slew the wall clock (as NTP does under 128 ms) instead of stepping it, and measure the drift on the Legion (`klog` lines "the timer drifted") before choosing | debt-easy-e | open |
| K750 | ~~A double-click on a Task Manager heading's edge gives the column its usual width (K538); Windows fits it to the widest cell shown. Fitting needs each column's cell text measured over the rows in view (processes.c's cell_text per row and the theme's font), as Search's content_width does~~ Fixed (25 December 2026, wip/menus): `processes_fit_width` measures the heading and each row's cell (the Name column with its indent and icon) over up to 512 rows, clamped to the column's limits; a double-click on an edge fits the column. Task Manager's self-test checks the fitted width. | TK7 (K538) | fixed |
| K751 | Programs run as administrator from the root dialog write as root. Root Files, Settings and Disks are interactive root tools the owner allowed knowingly (25 December 2026): the root-task mark limits what they may START (K539 final review), not what they may change, so a person who knows root's password can edit any file root may (bootfs stays read-only; NVMe stays gated). A known property, not a bug. The idea for later: a "protected system files" rule - system configuration and service files (/config's system domains, accounts, the firewall file, boot settings) changed only through their own tools or a second, explicit confirmation, even as root, with each change in the security log | K539 | open (a known property; owner to decide the rule) |
| K458 | The futex collision counter compares only a bucket's first and last waiter (a lower bound); the semaphore wait counters include event waits, not only contention. Split them by cause if a decision needs it **Done:** futexes exact: each bucket keeps a lead key and how many of its waiters have it (never 0 in a non-empty bucket), so "lands beside another futex's waiter" is two compares, O(1); when the lead's last waiter leaves and others remain, the first one's key leads and is counted (a walk only in a bucket that holds two futexes - the case the counter is for; the bucket still fills one cache line, 56 of 64 bytes). Semaphores named honestly and split: `sem_waits` is now "downs that slept until a permit came" (a semaphore can't tell a held permit from an event not yet signalled, and `cpus locks` says so), and timed downs that run out are counted apart (`sem_timeouts`) without their time, which had swamped the mean and the longest. KTESTs futex_collisions_are_counted_exactly (via `futex_collision_model`, the bucket rule checked against a walk after every step; A,B,A then A: 3, where the old compare said 2) and semaphore_timeouts_are_counted_apart_from_waits_for_a_permit. `bench_ab.sh` 5 boots a side, KBENCH=sched_futex,sched_locks,proc_syscall,sched_switch: 0 better, 0 worse, 24 the same within the noise (futex_wake_200_sleepers 1,270 -> 1,201 ns, semaphore_uncontended 270 -> 285 ns, wake_nobody 209 -> 209 ns) | G2c | done |
| K459 | The lock counters are not readable by programs (no HWINFO field); add one, as an append the app-interface check accepts, if System Monitor or an agent needs them. **Done (G8d stage 4):** STATS_REPORT_LOCKS hands root's programs the same lock report the console prints (`cpus locks`, `sync_stats_print`); root only and never an agent, since lock timing says much about what runs. A structured HWINFO field waits for a program that needs one | G2c | fixed |
| K460 | `spinlock_timeout=` has KTESTs for parsing and the report text, but no boot-level test that the option takes effect from the command line | G2c | fixed: every test image boots with `spinlock_timeout=6` (tests/limine-test.conf), and the KTEST spinlock_timeout_given_at_boot_is_the_limit_in_effect checks that the limit in effect is the one on the command line |
| K461 | ~~sys_hwinfo refuses a non-zero 5th register (a5), while APPS-SDK.md says registers past a call's arguments are ignored. Harmless (libraries pass 0); document it as an exception or ignore a5~~ **Done (December 2026): the doc was wrong, not HWINFO.** HWINFO was not the odd one out: `SYS_DISK`, `SYS_STATS`, `SYS_VOLUME` (a4, a5), `SYS_INPUT_CONFIG` (a3-a5), every operation of `SYS_AUDIO`, `SYS_LINK` and `SYS_POWER_POLICY`, `SYS_CLOCK`'s `CLOCK_OP_SET`/`_ZONE`/`_SET_ZONE` and `SECURITY_RANDOM_FOLD` refuse a non-zero register past an operation's arguments too (abi/hwinfo.h and abi/stats.h already said so), while the older calls (files, processes, `SYS_THREAD`, `SYS_MEMORY`'s last, ...) ignore them, and musl's thread start code relies on that. Making the refusing calls ignore would loosen v1 behaviour and checks; making the ignoring ones refuse would break musl. So both halves stay as they are, frozen for v1, and APPS-SDK.md "Reserved fields and unused arguments" now says: pass them as 0 (every library does), lists the calls that refuse, and says the rest ignore them and new calls refuse. `abiprobe reserved` gets 18 rows for those registers (HWINFO a5, DISK/STATS/VOLUME a4 and a5, INPUT_CONFIG_GET a3 and a5, every LINK operation's a5, AUDIO_INFO, POWER_POLICY, CLOCK_OP_ZONE, SECURITY_RANDOM_FOLD), each with its control where the mended call changes nothing; plain `abiprobe` checks that `SYS_GETPID` and `CLOCK_OP_GET` still ignore them | G4b | done |
| K462 | Reserved-rule table gaps: system-only calls (SYS_SESSION, SYS_INIT, service channels) are read, not tested: a test would have to run as the service itself, and their callers are ours (narrowed; was: 10 rows without a control call; SYS_DISPLAY_PRESENT frame.reserved, agent grants) **Done (part):** abiprobe reserved got controls for MEMORY_UNMAP c (a spare page to unmap), NET_FW_NETWORK_SET (forgetting a network never Home: -ENOENT, nothing written) and POWER_POLICY_BUTTON_SHOWN (-EALREADY with no question); a SYS_DISPLAY_PRESENT frame.reserved row with a control (the frame is checked before the handle: no display needed, mended -EBADF); KTEST agent_grants_refuse_reserved_fields (agent_grant_valid, the one check AGENT_GRANT and AGENT_ASK make, each reserved place with a control: a grant needs a person's account, which abiprobe hasn't). The 8 rows left without a control each say why where they stand: the mended call would change the system for good (the zone marked chosen and saved; the keep-files question answered for this boot, or the stick set up; Wi-Fi leaving its network; /tmp trusted; randomness folded in) or wait for ever (the console mode outside the foreground) | G4b | open |
| K463 | The old-binary check builds from a hand-written v1 header; a stronger check also builds the v1-era abiprobe from the commit where v1 was frozen (needs full git history in the test environment) | G4b | open |
| K464 | A clear-ID word in shared memory unmapped before its thread ends: the wake uses a private key and misses a sleeper keyed by the object, which waits for its timeout (documented). Remember the futex key at THREAD_SET_CLEAR_ID / CREATE_EX time **Done:** THREAD_CREATE_EX and THREAD_SET_CLEAR_ID remember the futex's name when the word is in shared memory (`futex_name_of`: the object and offset, no reference held - only compared, never followed; a sleeper's own key holds the object while there is someone to wake). At the thread's end the kernel wakes the futex the word names now, as before, and, when that is no longer the same object's word, the remembered one too (`futex_wake_name`). The one corner: an object freed and another allocated at its address could take one spare wake-up, which futex waiters expect (sync/futex.h). abi/thread.h says so. KTEST a_clear_id_word_in_unmapped_shared_memory_still_wakes_its_joiner (`threadtest clearidshared`: the joiner wakes with 0 well before its 5 s timeout) | G4b | done |
| K465 | A socket send after shutdown or reset gives -EPIPE but no SIGPIPE (Linux sends one unless MSG_NOSIGNAL); decide whether the musl layer matches Linux | G4b | open |
| K466 | musl's getrandom returns EAGAIN while the generator is not yet seeded, even without GRND_NONBLOCK (Linux blocks). **Done:** a plain getrandom tries again (each try a one-second kernel wait) until the generator is seeded; GRND_NONBLOCK and GRND_INSECURE get EAGAIN; a signal does not end the wait (user/musl/overlay/src/kovalen/time.c). KTEST musl_getrandom_waits_for_an_unseeded_generator | G4b | fixed |
| K467 | Only the EFI map check uses the CPUID physical limit; module locations, memory-map entries and runtime regions still use the 52-bit constant: one limit for all, measured on the Legion | G3c | fixed (wip/debt-K467): cpu_info_collect moved before boot_info_collect (CPUID only); boot_info.physical_limit (boot_physical_limit_of: 2^bits, 52 bits if CPUID says nothing or the impossible) is passed to every check, efi_vars included; KTESTs for 39 and 46 bits, fuzzer. Legion (owner): the boot log's "Physical address limit: 39 bits (the processor's own)" line, and no new "memory map entries ... past the processor's physical addresses", "boot file(s) ignored" or "UEFI memory map: ... runtime region(s) left out" warning |
| K468 | format.c sends characters to its emitter one at a time; a buffered emitter (chunks to the serial port and the screen) may speed heavy output - measure first (lib bench ksnprintf, kprintf to serial), mind stack use in interrupt context **Done (kept for ksnprintf, not for the console):** the engine hands out runs (`kvformat_runs`): the literal text up to the next '%' in one piece, a whole %s, a number's digits (now built in order from the buffer's end), padding from a constant 32-character string; ksnprintf copies a run with one memcpy. No buffer of its own, so no more stack in interrupt context than before; `kvformat` (one character at a time) stays for the console, the terminal and user space's printf. Measured: `bench_ab.sh` 5 boots a side, KBENCH=lib,drivers_screen: `ksnprintf_log_line` 3,469 -> 1,983 ns (best boot; per-boot medians 3,227-5,484 before, 2,038-3,587 after, four of five after-boots near 2,050 and one at 3,587 - QEMU's page layout, see docs/BENCHMARKS.md - so the compare tool calls it "same within the noise"); on the build machine (gcc -O2, best of 9 x 1M lines) 277 -> 184 and 270 -> 180 ns, -33 %. The console was left one character at a time: `kprintf_burst_10k_lines` 46.0 -> 45.0 s and `klog_line` 3.06 -> 2.99 ms are the serial port and the screen, not the formatting, and neither driver takes a piece at once (a chunked screen path is not worth a new driver call for <1 %); every other lib and screen result the same. Tests: lib_test format (200,000 random formats against the host's snprintf, now with literal text around them; the character path against the runs path; padding past 32; every cut size), the kernel's format_* tests | G8c (older lib review) | done |
| K469 | A long-running stress of src/lib together (formatting, log, string, crypto, random) for progressive degradation, as part of a soak run **Done (wip/debt-fs6):** `lib_soak_formatting_log_strings_crypto_and_random_dont_degrade` (src/lib/lib_soak_test.c): three threads repeat one round - ksnprintf against known text (and a cut buffer), memmove/strlcpy/strstr/strrchr checks, SHA-256 and BLAKE2b whole and in pieces, HMAC twice, AES-XTS there and back, ChaCha20 blocks, random_bytes, kmalloc/krealloc/kfree, and every 500 ms a klog line read back from the stream - checking every answer. The run is cut into 40 stretches; per stretch each worker adds up its round time and that of a YARDSTICK timed next to it (fixed register work, so a host slowing the machine slows both). Checked: no wrong answer; the median round/yardstick ratio of the last tenth at most twice the first tenth's; the most heap in use in the last tenth within 256 KiB of the first tenth's; and every heap object and page back (mem_settle_like). 4 s in `make test`; `make test-soak SOAK_SECONDS=N` (boot option `ktest.soak=N`, at most a day; default an hour) for the long run. First runs (QEMU, 1 CPU, 4 s): ~500 rounds a worker, 153-175 -> 190-219 yardsticks, heap 1796 -> 1801 KiB. Not run for an hour yet **Fixed (22 December 2026; wip/debt-fix7):** the test failed once in a combined run with other test threads and host builds (`mean round 1570 -> 2213 us, 6.898 -> 45.996 yardsticks`): the rounds were 1.4 times slower but the yardstick measured 4.7 times faster at the end, so the ratio broke. Cause: per stretch the SUMS of round and yardstick times were compared, and a sum is mostly the luck of preemption - a short (~50 us) yardstick and a long (~2 ms) round are hit by other threads' time slices differently, and more at the start while other work ran. Now each stretch keeps its FASTEST round and FASTEST yardstick (a preemption or stall never makes one faster, so the minimum is the work itself); the median of their ratio, last tenth against first, is checked as before (at most 2x). Runs: 16.06 -> 15.30 yardsticks (and the like for every worker) alongside 50 other tests; with a deliberate slowdown (an extra yardstick per 50 rounds, growing) it fails as it should: 18.5 -> 50.3. | G8c (older lib review) | done |
| K470 | accountk can't finish a login while the generator is not ready for more than 8 s (the new password's salt): answer "not yet" so the login screen says so, instead of failing **Done:** a new error, `ENOTREADY` (141, Kovalen's own; musl's programs see EAGAIN): accountk's random bytes (`k_random`) wait up to 4 s, then answer -ENOTREADY instead of stopping the service. Every request that needs the waits' key (made once, `throttle_prepare`, before any name is looked up) or a new password's salt (drawn before anything changes, also in a recovery) answers "not yet" and changes nothing; a delete and a reload need none. The login screen says "Not yet: the computer's random generator isn't ready. Move the mouse and type a little, then try again." (the forced change keeps the old password and asks for the new one again), the console the same. accountk self-test `test_not_ready_is_not_yet`; errno test | Randomness | done |
| K471 | The seed's freshness can't be proven against a restore of the whole disk image on the same machine (the ledger travels with it): an anchor off the disk (UEFI variable, TPM NV counter) | Randomness | open |
| K472 | ~~The seed's machine tie is weak where firmware gives no UUID or serials (QEMU, some boards): every such machine hashes the same~~ **Done (22 December 2026):** where the firmware names no machine (`firmware_names_machine`: no UUID other than all-0, all-FF or the well-known template, and no system or board serial that is not a placeholder like "To be filled by O.E.M." or "Default string"), the tie also hashes the machine's own devices (src/security/random_seed.c, `hash_devices`, tag "devices v1"): the wired network cards' MACs (unicast; sorted) and the NVMe and SATA disks' serials (noted by the drivers at identify, `random_seed_note_disk`: at most 16, placeholders and duplicates left out; sorted). Both are known before the store is attached, which is when the hash is taken (the storage and network boot steps run before step_mount_disks). Left out on purpose: Wi-Fi (its MAC may come after the hash: firmware load) and USB disks (plugged in and out, so the tie would follow a stick). A machine the firmware names hashes exactly as before (KTEST checks against the old computation), so its seed stays counted; a machine without names gets a new id once on upgrade, so its saved seed is not counted that one boot (it is still mixed in). KTEST `random_seed_machine_tie_uses_disks_and_macs_without_firmware_names` (the firmware's names and placeholders; two machines with different disk serials differ, the order doesn't matter, a MAC changes it, placeholders and duplicates are not noted, the firmware-named hash unchanged) | Randomness | done |
| K473 | HWINFO_INTERRUPTS gives anyone per-line IRQ counts, which can time keystrokes; make it coarse for others as HWINFO_RANDOM is | Randomness | fixed: for anyone but root every count (lines, sources, per-CPU ticks, IPIs, idle sleeps) is rounded down to 16 and the header has the new HWINFO_FLAG_COARSE; root exact; System Monitor says so; KTEST hwinfo_interrupts_is_exact_for_root_and_coarse_for_others |
| K474 | QEMU's PS/2 and mouse timing earn far less than a person: measure both sources' real rates on the Legion and tune the caps | Randomness | open (Legion) |
| K475 | The generator stress can't pin threads to CPUs (no affinity call): its spread is best-effort and printed | Randomness | open |
| K476 | ~~A seed file the volume won't read is left in place; set it aside as .damaged-N like the accounts~~ **Done:** when `random-seed` or its ledger `random-seed.used` is there but can't be read (a disk error, too big), `security/random_seed.c` keeps it aside as NAME.damaged-N with the accounts' helper (`security_store_set_aside`: renamed, never written over, owner and mode kept, the first free N of 1-16), logs one line (never the seed's bytes) and writes a fresh one, so the saves work again and the next start counts; before, every start went without a seed. An error that may pass (-EAGAIN, -EBUSY, -ETIMEDOUT, -EINTR, -ENOMEM: accountk's rule) is tried 4 times, 100 ms apart doubling, and one that lasts leaves the file in place; a failed set-aside (every N taken) is logged and the start goes on without a seed, as before. A ledger kept aside counts as none (the seed mixed in, not counted). A file that reads but doesn't parse is still refused and replaced (nothing in it is used, nothing to salvage). KTEST `random_seed_unreadable_is_kept_aside_and_replaced` (the store's read fault injection) | Randomness | done |
| K477 | TLS checks no revocation (no CRL, no OCSP, no OCSP stapling): a stolen server key with a revoked certificate is still accepted until the certificate expires. Mozilla's own answer for most cases is CRLite; for Kovalen, OCSP stapling (the server sends the proof, no extra connection) is the first step - Mbed TLS 3.6 has no client support for it, so it waits for Mbed TLS 4 or a small parser of our own, fuzzed (docs/TLS.md section 9) | TLS (G7c) | open |
| K478 | No TLS session resumption (tickets are not compiled in): every connection is a full handshake. Measure first (tlstest bench); add tickets only if a real app reconnects often | TLS (G7c) | open (measure) |
| K480 | `fetch` (older than G7c) names the saved file from the final, redirected URL, and truncates an existing file before the download starts (deleting it if the transfer fails): download to NAME.part and rename on success, and keep the name from the address the person typed  **Done:** the download goes to FILE.part, synced and put in FILE's place in one step (file_replace) only when whole and, with --sha256, right; a failure or a wrong hash deletes FILE.part and leaves FILE as it was; without FILE the name comes from the typed address. Checked in net_tools_end_to_end_with_the_host | fetch | fixed |
| K481 | Kovalen has no system-wide theme or scale setting: every app is dark at 100%, and kui_run starts the built-in dark theme at 100% unless the app asks otherwise (kui_app_def .theme, .scale). Needs a Settings > Appearance choice (dark/light, 100-200%) that kui_run reads and follows while running, and the desktop drawing at that scale too | TK3 | done (K481, wip/kui-tk5: the `system` settings domain, Settings > Appearance, Accessibility, Region and AI and agents, WM_EV_SETTINGS and WM_SET_SIZE, kui_run follows; TOOLKIT.md section 6). On the Legion (owner, 21 December 2026, signed ISO from 0036c55): light and dark switch, window size, text size, accessibility and regional settings work; the AI and agents page is there (no AI is connected yet, so it has nothing to show) |
| K482 | The desktop itself (panel, start panel, menus, notifications, lock screen) draws at 100% in the dark look whatever the person chose in Settings > Appearance; only kui windows follow the theme, accent and scale (the desktop already follows the week start and date format in its clock and calendar). The desktop needs its own scaled, themed drawing **In part (23 December 2026, wip/kui-tk8, shell stage 1): the theme and accent.** The Pantheon panel, every drop-down (Applications, open apps, calendar, power menu, notifications, network, sound, tray, battery) and the window title bars take every colour from the person's kui theme and accent (user/programs/desktop/shelllook.c: a headless kui app holds the theme; nine new tokens appended in tokens.h and both theme files: panel, panel-edge, panel-pill, title-bar(-away), window-edge(-away), window-shadow(-away)), and change at once when the person changes them; a future theme colours the shell by filling in those tokens. The dark pictures are pixel-identical to before; the owner approved the light look from side-by-side pictures (23 December 2026). Tests: `desktop --selftest shell` (shellscene.c) draws a fixed session on a fixed clock, the panel and each drop-down, dark and light: 18 golden pictures, kernel test desktop_shell_scene_draws_as_before. Left: the scale and text size; the Classic layout's taskbar and start menu; the lock screen; the panel's items, position, auto-hide, size and the gap to its drop-downs (shell stages 3-4) **Shell stage 2 (23 December 2026): the panel's items.** user/lib/panel_items.c (panel_items.h): the eleven items, three zones (start, centre, end), [panel] start/centre/end/hidden in desktop.conf, read forgivingly (unknown names skipped, a name twice counts once, an item named nowhere - a later widget - goes to its default zone; Applications can't be hidden); the panel lays itself out from it (a part with nothing to show keeps a zero-width place, so its drop-down still opens there) and each drop-down opens under its item (panel_anchor_x); Settings > Personalisation > Panel: earlier/later, Left/Centre/Right and Show per item, and Reset, every control KUI_PERSON_ONLY (agents read the page, the person changes it). Tests: host check panel-items-host-test (400,101 checks, 200,000 random values and edits keep every item exactly once), the shell scene's 3 new pictures (rearranged: open apps in the centre, the clock at the right with its calendar under it, the bell and sound hidden), the 18 earlier pictures pixel-identical, the Settings self-test's agent gates on the page and a picture of it; desktop 24/24, Settings 2/2 in QEMU. The owner approved the page and the rearranged panel from the pictures (23 December 2026). **Shell stage 3 (23 December 2026): the panel's shape.** [panel] position (top, bottom, left, right), height 28-500 / width 48-500 px, locked, autohide, gap 0-32 px (panel_shape_read in user/lib/panel_items.c, out-of-range values pulled in). At a side the items stand in a column (icons only below 160 px: nine-dot Applications, the open apps' icons stacked with their count, the clock stacked one short line under another - "15", the colon on its side (two dots across), "42", then "Wed", "23", "Dec" - so the panel stays narrow (owner, 23 December 2026); from 160 px each item as along the top). Every drop-down opens through panel_flyout(): beside a side panel, the gap off the panel (the calendar now 4 px like the rest, was 8); the window area follows the panel (all of the screen when it hides). Unlocked, the inner edge resizes it by dragging (resize cursor; saved on release); auto-hide leaves a 2 px sliver, comes out when the pointer touches the edge or a drop-down of its own is open, and goes 700 ms after the pointer leaves (no slide animation). The right-click menu has Lock the panel and Panel settings...; Settings > Personalisation > Panel has Position and size (person-only, agents refused, checked in the self-test). Tests: host check 400,117; the shell scene's 7 new pictures (bottom, left with launcher and calendar, right 200 px wide, 48 px tall, gap 0, hidden), the 3 calendar pictures re-recorded for the gap, the rest identical; desktop 24/24, Settings 2/2. The owner approved stage 3 from the pictures (23 December 2026). **Shell stage 4 (23 December 2026): the AI side.** Agents read, the person changes: `panel` (user/commands/panel.c, read only) prints the setup in words and `panel --json` (version 1: layout, position, height, width, size, locked, autohide, gap, every item's zone, place, shown, can_hide and needs_device, `changed_by` person, `change_in` the Settings page); a settings file it can't read is refused with the kernel's reason, never shown as the defaults. Changes stay the person's: Settings' Panel page person-only, the panel's menu and resize edge the person's pointer only. docs/AGENTS.md says so. Test: the_panel_command_passes_its_selftest (both forms run as programs, each item named once, arguments refused). Not on the Legion **High contrast (TK9, 23 December 2026, wip/kui-tk9):** the Pantheon panel, every drop-down, the title bars and the desktop's dialogs follow "High contrast black" (shelllook.c takes it through `kui_app_follow`; the faint see-through tints are solid there: `shell_tint`, `shell_line`, `shell_track`), 9 pictures in the shell scene. Left: the Classic layout and the lock and login screens (K580, K581). | K481 | in part |
| K483 | Apps not yet on kui stayed dark at 100%, whatever the person chose in Settings > Appearance. **Closed (owner, 23 December 2026):** every app is on kui now (TK7: Search, Settings, Task Manager, Music, System Monitor, Notepad, Files, Photos and Paint; the Video Player in Kovalen-apps), and each follows the theme, accent and scale while it runs | K481 | done |
| K484 | The system mark can be imitated: a full-screen window has no desktop-drawn frame, so a program can paint a fake framed window with the "System" badge, and a window opened after a chooser stacks above it and can cover part of it. Harmless for choosing files (the program gets only what the person picks), but it matters for the root dialog: TK5c must not rely on the mark alone (keep system windows on top while open, end full screen while one shows, or ask on the secure screen) (TK5a review) | TK5a | done for the root dialog (TK5c's guards: one at a time, no full screen, on top and focused, presses outside ignored, no program may close it); the file chooser still relies on the mark, harmless there |
| K485 | A Save's temporary file can be left behind: when the program goes while its portal is still asking, the desktop kills the portal, and if the person had just pressed Save, the temporary file `file_save_begin` made is not removed; the same if the desktop can't send a finish and later stops the portal. Fix: the portal sends its finish port before the person chooses, so the desktop can always say "drop" instead of killing; or safe-save leftovers are swept (TK5a review) **Done:** the first fix: a Save's portal sends its port (WM_PORTAL_PORT) before its window, and when the program goes while the chooser asks, the desktop sends "drop" to that port and asks the chooser to close instead of stopping it; the portal removes a temporary file the person's Save just made (finish_save). A finish the desktop couldn't send is tried again while the portal runs (portal_reap), so it is no longer stopped holding the file. Only a stuck portal, stopped after DONE_GRACE_MS, can still leave one, named as a safe save's leftover. KTEST `desktop_file_chooser_leaves_no_temporary_file_when_the_program_goes` (wmtest choose-gone: the program killed before any press and 0-40 ms after Enter: the portal ends by itself, nothing left) | TK5a | fixed |
| K486 | The agent question's Allow goes live ASKING_ARM_MS after portalk starts, not after its window is shown and active: on a loaded machine the delay can pass before the person sees it. kui needs a "window shown/active" message (WM_EV_FOCUS, WM_EV_PRESENTED) to start it from **Done:** kui's runner tells an app when its window is really in front of the person: a new `kui_app_def.shown_msg` (appended last; kui is a static library until TK8, so every app is built with the header it links) gets value 1 when the desktop has composed a frame after the first present (one frame callback, asked for once), the window is shown (WM_EVENT_VISIBLE) and it is the active one (WM_EVENT_FOCUS), and 0 when any of these stops; source PROGRAM, which no element or agent action sends. portalk's agent question starts its ASKING_ARM_MS timer only on "shown 1", goes dead again on "shown 0" (and the delay starts over), and takes the arm message only from the program with the id of the timer it started; the root dialog does the same with ROOTASK_ARM_MS (it starts over if the dialog leaves the front before it is armed; once armed it stays armed, the desktop keeping it in front, K484). The setup timers at start are gone. Tests: portalk's self-test (an arm with no timer, from an agent or the person, with another id or a stopped timer's id counts for nothing; leaving the front disarms and starts over; both dialogs), `desktop_shows_an_agents_question_and_the_person_answers` and `desktop_root_dialog_creates_and_deletes_an_account_with_roots_password` (the real runner arms them on a real desktop) | TK5b review | fixed |
| K487 | The root dialog's install is check-then-use: the person sees a path, root reads the file later, and a program that can write it may swap the package in between. Fix: the dialog reads the package itself (as the person), shows its name and version, and the kernel's request carries its SHA-256 and the expected name, which `settings --install-app` checks before installing (TK5c review, finding 2) **Done:** the dialog (portalk) reads the package itself, as the person, whole into memory (`kapp_image_load`, apppackage.h: one read to the end, at most KAPP_PACKAGE_MAX, a file that grows while read refused) and shows "Install the app "NAME" (TITLE), version V, from PATH"; a package it can't read or would refuse is said, Close only, and an install it didn't read is never asked. Its request carries `--expect=NAME --sha256=HEX` (64 lowercase hex), which the kernel's list now requires for an install (session/rootrun.c; without them, or malformed, -EPERM). `settings --install-app` reads the file once into memory, refuses it if its name or SHA-256 differs ("not the one that was shown", exit 5), and hands the installer `--expect` and `--sha256`; `kondensar install` too reads the bytes once into memory and checks the hash before it unpacks from that same image (kz_open_memory), so nothing is read twice from the file. Found on the way: the longer install command no longer fit the line Settings' shell job types (160 bytes: "name too long"); it is SHELL_COMMAND_MAX, 256, now, the window's command buffer the same size (the terminal takes 1024). Tests: rootrun's KTEST (the new form, missing, swapped, malformed name or hash, two options for another entry); `apps_install_window_takes_any_file_name` (another package's hash and another name refused, a malformed hash a usage error, the right one installs; the installer's own `--sha256`); portalk's self-test (no install without a read package, the shown text and request fields, a refused package, the image loader and hex helpers); Settings' self-test (the install command with `--sha256`) | TK5c review | done |
| K488 | The kernel accepts LOGIN_ROOT_RUN from any /bin/portalk the session's desktop started (a file chooser too), not only the one it started for that root dialog; the desktop is trusted, but a hijacked chooser portal could ask. Fix: the desktop registers the dialog's pid with the kernel (a one-shot token) when it starts it (TK5c review, finding 6) **Done:** a new `SYS_LOGIN LOGIN_ROOT_DIALOG` (11, the pid): only the session's desktop may call it, for its own /bin/portalk child running as the person (the same facts LOGIN_ROOT_RUN asks of its caller, checked on the child); the desktop calls it right after starting `portalk root ...` (before the dialog is armed), and if the kernel says no, the dialog is killed and the program hears -EPIPE. LOGIN_ROOT_RUN now also needs the caller to be that named pid, named by the desktop of now (a restarted desktop names its own): a chooser's or a question's portalk gets -EPERM and a "root dialog" security event. A started job uses the naming up (one job per dialog; a wrong password doesn't); pids are never reused, so a naming left by a dialog that ended can do nothing. KTEST `root_dialog_call_is_only_for_the_desktops_portalk` (each fact of the naming, and naming from no process refused), `wmtest root` in `desktop_root_dialog_creates_and_deletes_an_account_with_roots_password` (a person's program can't name itself or clear it: -EPERM; the real dialog, named, still creates and deletes the account) | TK5c review | fixed |
| K489 | The Lua binding offers what a layout file can hold, not more: no template by name, no style classes or templates defined by a script, no pictures (`image`), custom painters (`custom`) or the code editor (`editor`). A script that uses one is stopped with the reason. Needs a safe way to hand pictures (decoded by the system, with limits) and painters (a drawing list, not raw pixels) to a script, and templates by name once TK8 freezes their names **In part (23 December 2026):** templates by name and style classes are done: `app.styles = "look.xml"` installs a layout file's classes and templates in the window (checked at loading, with its line and reason), and `kui_element` takes `template` by name (one of the ui's templates, the last added first; a name it lacks is refused). Tests: kuilua_test `test_styles` (drawn and undrawn by a press; a missing, bad, path-like, non-.xml or folderless file refused; an unknown template refused). Still open: pictures, painters and the editor | TK6 | open |
| K490 | Every app written in Lua carries its own copy of the runner (about 1 MB: Lua, kui and the bridge, static like every musl program), so ten Lua apps hold ten copies. When kui becomes a shared system library (TK8), the runner shrinks to the binding, or the app hash rule learns to trust a system runner by its own hash | TK6 | open |
| K491 | `image` (copy a dying disk sector by sector, ddrescue map) and `recover` (copy files off a machine that doesn't start) are still only in the kernel shell: about 2,500 lines of data-rescue code that needs a raw uncached sector-read call (root only) for `image` and a read-back past the page cache for `recover`. Both fit the rescue console's purpose; the owner decides whether they stay there or move to /bin in stage 5 | G8d stage 4 | open |
| K492 | Kovalen can't make exFAT volumes (`disk format PART exfat` is refused with that reason; FAT32 and ext4 are offered). An exFAT formatter (boot region with its checksum, FAT, bitmap, upcase table) would let big USB drives hold files over 4 GiB  **Done:** `disk format PART exfat [LABEL]` (DISK_REQ_EXFAT; not with EXT4, only with FORMAT). src/fs/exfat_format.c, written from Microsoft's exFAT specification: Windows' cluster sizes (4 KiB under 256 MiB, 32 KiB under 32 GiB, then 128 KiB, doubled while there would be too many clusters), the FAT at sector 24 (1 MiB-aligned FAT and heap from 64 MiB on), the allocation bitmap, the spec's recommended compressed up-case table (its checksum checked), the root with label, bitmap and up-case entries, both boot regions with their checksums, a random serial, PartitionOffset, and a reformat keeps the OEM parameters. Cut-off safe: the old boot region cleared and flushed first, sector 0 the very last write after a flush, so a cut leaves no volume or the whole one. exfat_mkfs.c checks the device (read-only -EROFS, in use -EBUSY) and writes only through block_write, so the write gates (nvme, usbdisk=rw, sata=rw) are unchanged. Tests: host check exfat-format-host-test (11 sizes 1 MiB-300 GiB checked field by field and by the host's fsck.exfat, a cut after every write, OEM kept, refusals); KTESTs exfat_format_makes_a_volume_that_mounts_writes_and_checks_clean, exfat_format_cut_off_by_a_power_cut_leaves_no_half_made_volume and diskman_formats_exfat; KTEST=exfat_,diskman_ REPEAT=2 on 1 CPU all pass, host-tests pass. Not on the Legion; not on 4 CPUs | G8d stage 4 | done |
| K493 | The app test runner (src/proc/app_selftest_test.c) took only the first 8 packages in the test disk's extapps and passed over the rest without a word. **Fixed:** up to PACKAGES_MAX (64) packages, the list on the heap; the whole folder is read, and a package beyond the limit (or with a path too long) fails the test with its name in the log, never skipped; a folder that can't be read to its end fails too. KTEST `app_runner_counts_the_packages_it_cannot_test` | CLAUDE.md small debt | fixed (debt pass, December 2026) |
| K494 | HWINFO_INTERRUPTS' idle durations (cpu_idle[].sleep_us, tickless_us) and HWINFO_WAKEUPS' per-CPU counters stay exact for anyone: on an idle machine they step when a key press wakes a processor. Rounding does not hide that moment; a kept answer would (as HWINFO_RANDOM's), but System Monitor's rates come from its own clock, so the answer would need its own time stamp first **Done:** for anyone but root, HWINFO_INTERRUPTS' cpu_idle[] (ticks, sleeps, sleep_us, tickless_us and the STOPPED flag, as one sample) is a kept copy read at most once every HWINFO_IDLE_KEPT_MS (1 s), and the answer's version 4 field `idle_sampled_us` says when it was read (root: now); the counts in it stay rounded as K473's. HWINFO_WAKEUPS' cpus[] counts (timer interrupts, IPIs, shootdowns, lazy flushes, idle sleeps) are rounded down to 16 for anyone but root, with HWINFO_FLAG_COARSE (`proc/syscall_hwinfo.c`, `drivers/power/power_meter.c`). System Monitor takes the average idle sleep between two different kept copies (no "needs two samples" every other second); `power` and `power report` say when their counts are coarse. Callers checked: System Monitor (average sleep needs no clock; the timer rate comes from the live counts), `power`, `power report`, the kernel shell's `power report` (reads the kernel directly, exact). KTESTs hwinfo_idle_times_are_a_kept_copy_for_others_and_live_for_root, hwinfo_wakeups_processor_counts_are_coarse_for_others; sysmon's self-test takes version 4 and refuses 5. HWINFO_POWER's idle-state usage and residency (summed over the processors) are still live: K508 | K473 | done |
| K508 | HWINFO_POWER's processor part (cpu.idle_entries, each idle state's usage and residency_us, summed over the processors) is exact and live for anyone: as HWINFO_INTERRUPTS' cpu_idle[] before K494, the residency grows by a whole sleep when a key press ends it. Keep it the same way (a copy a second old) once the answer carries its own moment; System Monitor's idle-state shares then need that moment instead of its own clock **Done:** HWINFO_POWER version 3 appends `cpu_idle_sampled_us`; for anyone but root idle_entries and each state's usage and residency_us are one kept copy read at most once every HWINFO_IDLE_KEPT_MS (1 s), with cpu.flags HWINFO_CPUPM_IDLE_KEPT; root's are read now; a different idle table is read afresh at once; the rest of `cpu` stays live (`proc/syscall_hwinfo.c` power_keep_idle). System Monitor takes each state's share from the last different copy over the copies' own interval (`power_idle_moment_us`; an older kernel: its own clock), and `power` says how old its counts are (`kept`, `read_ms_ago` in JSON). Tests: KTEST cpupm_idle_counts_are_a_kept_copy_for_others_and_live_for_root (same copy and moment within the second, root live and later, the next copy never behind), the version checks in cpupm_profile_system_call_takes_only_profiles and battery_service_reads_the_test_ssdt, sysmon's self-test (the moment and a share over the copies' second) | K494 | done |
| K509 | The PS/2 mouse's reset thread slept in a plain uninterruptible wait with no deadline, so the watchdog reported it as a hung thread 120 s after every boot with a PS/2 mouse (seen in the kernel test log while testing K435) **Done:** it sleeps with wait_queue_wait_idle (K126), which the hung-thread check leaves out; checked in the kernel test log (no "hung thread: 'mouse'" line) | G8b | done |
| K510 | many_processes_and_threads_give_back_all_kernel_memory fails now and then right after abi_v1_reserved_fields_and_unused_arguments_are_refused: 2 heap objects FEWER after than before (1733 against 1735; thread count equal, so its retry doesn't apply), i.e. something the reserved probe started is freed late, during the measurement. Seen on wip/debt-kern5: KTEST=abi_v1,many_processes_and_threads REPEAT=10 on 1 CPU, 4/10 with the abiprobe from before K462 and 1/5 with K462's; without the reserved probe (abi_v1_programs,many_processes_and_threads) 10/10 pass. Not run on the base kernel. Find what is freed late (a log or audit record, a reaped process) and wait for it, or settle the count before measuring  **Done:** found with the heap tracker (K375) over the next test's window: the two blocks freed during it were the probe's AUDIO_PLAY stream (its 120 KiB ring, mixer_stream_init, and the stream record, own_stream). A program's sound outlives it on purpose: the audio thread closes an ended program's stream when it next looks (every 250 ms), the stream fades out, and only the pass after that frees it. Every memory snapshot now waits for that too (audio_test_settle in mem_snapshot_now: ended programs looked for at once, then until no stream is closing, at most 2 s), as it already did for the firewall's saves. KTEST=abi_v1_reserved,many_processes_and_threads REPEAT=10 on 1 CPU: 6 of 10 runs failed on the base kernel (2 heap objects fewer, every time the stream), 10 of 10 pass with the fix | G4b | done |
| K511 | ~~K419 review, the rest: after a damaged firewall.conf whose last good copy couldn't be read, the copy is kept only for that boot; after a reboot the (now whole) file's next save writes over it, and a block the damage cost is gone for good. Needs a mark on the disk (or a merge of the copy's blocks once it reads)~~ **Done:** both. While the copy is kept (`keep_good`), the firewall thread writes a mark, `/home/root/Settings/firewall.conf.keep-good` (`FIREWALL_KEEP_PATH`, `vfs_save_atomic`), BEFORE it writes firewall.conf whole; a load that finds the mark reads the copy even when the file is whole and, if the copy is whole, gives back its block rules (`firewall_restore_blocks`: never an allow rule, an option or a network), saves them in the file, writes the copy again and removes the mark (after the copy: a power cut between leaves a mark that merges nothing new). Still unreadable: the copy and the mark stay. A damaged or missing copy: nothing to keep, the mark goes. Root's changes made before the load keep the copy and its mark for a later load. Logged and audited (`src/net/firewall.c` store_load/store_save; docs/SAFE_SAVING.md). KTEST `firewall_an_unreadable_last_good_copy_is_never_written_over` extended: the mark is written; a reboot (`firewall_test_reboot`, which forgets what only memory held) with the copy still unreadable keeps copy and mark through root's changes; a reboot that reads it gives the block back into the whole file, once (root's removal after holds over the next reboot), and the mark is gone | G7b | done |
| K521 | FAT32 tree delete is still a little above linear (4.0-9.8 times for 5 times the files under the IOMMU, the limit 10): most likely each batch's listing reads the folder from its start over the slots of names already deleted (FAT keeps them as free slots; the RAM file system and ext4 don't). Measure, then let a listing go on from where the last batch ended **Done (wip/debt-fs6):** measured first (tree_delete_takes_5000_files_in_linear_time with the listing and the removals timed apart, QEMU, 1 CPU): FAT32's listing grew 7.3 times for 5 times the files (29 -> 215 ms), its removals 3 times. Three causes, each fixed: (1) each batch's listing read the folder from its start over the freed slots - now, on a file system whose listing keeps its place when names it gave are removed (`fs_ops.listing_keeps_place`: FAT, exFAT, ext4; not the RAM file system, where reading from the start costs nothing), tree.c keeps the listing open and reads the next batch on from where the last ended; a sweep that found names is always followed by one from the start, and only a pass from the start that finds nothing ends it, so nothing is left behind whatever a file system does; (2) every fat_readdir call walked the folder's cluster chain from its first cluster - the volume now remembers where the last listing stopped (`list_dir`/`list_pos`, forgotten as the slot cache is); (3) the single-slot cache held one folder, and each removal also writes the folder's own entry (its new time) in the folder above, so the next removal walked the chain from its start again - it holds two now. New KTEST `tree_delete_on_fat_reads_each_slot_a_few_times` counts instead of timing (`fat_steps`: slots scanned, chain links followed), 3,000 files: slots 105,372 -> 42,024 (limit 20 a file), chain steps 845,948 -> 1,681 (limit 2 a file). Times after (5,000 vs 1,000 files): 1 CPU FAT32 3.5, 4.1, 4.4 times (listing 13 -> 41 ms); 4 CPUs 6.5-6.9 times, where the RAM file system, whose work is linear, also shows 3.9-7.0 (the timing's own noise). ext4 shows 5.1-7.7 times (not looked into here; its counts were not measured). Tests: tree_delete, fat, exfat, ext4, powercut, homes_, vault_ 103/103 (1 CPU); tree_delete_takes 3/3 on 4 CPUs. Not run under the IOMMU | G5 / K431 | done |
| K522 | A password's text stays in kui's frame text buffer: `kui_password` copies it there (`kui_control_n`, `keep_text`), `kui_begin` only resets the buffer's start and `kui_destroy` frees it unwiped, so the root dialog's root password can stay in freed or reused memory (the edit buffer itself and portalk's own copies are wiped). Fix: note where secret text lies in the buffer and wipe those bytes at the next frame and at destroy (not the whole buffer each frame); tests for a password appearing and going, a failed frame and destroy (outside review, 22 December 2026) **Done (TK8s):** the frame notes the span its password boxes' text takes (`secret_lo`/`secret_hi`) and wipes it at the next `kui_begin` (also after a failed frame) and in `kui_destroy` before the free; only that span, not the whole buffer. Host test `test_password_wipe` (fails without the wipe: 4 checks) | TK8s | done |
| K523 | `kui_layout_install` is not all-or-nothing: classes and templates are added one by one, and a later failure leaves the earlier ones installed (kui has no removal for either). Fix: check and reserve everything first (names, limits, memory), then install in a step that can't fail (outside review) **Done (TK8s):** `kui_layout_install` checks the room first, then adds; any refusal on the way (a taken name, memory) gives up what this call added (`kui__style_truncate`) and the ui is as it was. Host test `test_install_all_or_nothing` (fails on the old code) | TK8s | done |
| K524 | `kui_app_tick` empties the post queue in one loop, so a thread that keeps posting can hold the app there and delay timers and input. Fix: at most 64 posts a tick, the rest on the next one (as timers are, one per tick) (outside review) **Done (TK8s):** at most KUI_POSTS_PER_TICK (64) posts a tick; with more waiting the tick returns 0 ms, so kui_run polls input and comes straight back. Host test `test_app_fairness` (a timer runs on the first of four ticks of 200 posts) | TK8s | done |
| K525 | `kui_app_event` takes an event's time as it is, so an old or out-of-order event moves the app's clock back; `kui_app_tick` lets it only move forward. Fix: the same forward-only rule in both (outside review) **Done (TK8s):** `kui_app_event` moves the clock only forward, as `kui_app_tick`. Host test in `test_app_fairness` (an event from the past doesn't make a timer fire late) | TK8s | done |
| K526 | The Legion's package never leaves PC2 (PC3-PC10 0 %) although the firmware allows PC10 (`package_cstate_limit` PC10, raw 0x1e008008): the biggest battery win left (K381). Measured there (owner, 22 December 2026, video playing, backlight 100 %): package 2.0 W, cores 0.45 W, DRAM 0.82 W, the whole laptop 14.8 W from the battery (so about 12.8 W outside the package, mostly the screen), PC2 72-77 %. Suspects, to measure one at a time: wake-ups (the audio thread about 197 a second while sound plays, the desktop 310-360, reschedule IPIs 70-90 a CPU), devices that hold the package awake (xHCI, the HDA controller, the integrated GPU 00:02.0 and other functions in D0 with ASPM off; the LPSS I2C at 00:15.x in D3), PCIe ASPM and L1 substates, and the display engine's self-refresh (PSR). Method: `power report` idle with nothing open, then each part switched off in turn (sound stopped, USB unplugged, Wi-Fi off), and the residency compared; then fixes with KTESTs where testable, and the Legion's numbers before and after | Power (K381) | open |
| K495 | vault_scan keeps a reference to the disk of the first ready encrypted volume it finds whenever /home is in memory and something is mounted (storage_mount -> homes_attach -> find_disk). A USB disk with a ready Kovalen volume plugged in then can't be removed cleanly ("waiting for 1 reference") until the vault lets it go; found in a full test run, where crypt_test's disk was held and the run hung (the test now has the vault let go first). Give the reference back when the disk goes, or take one only while it is used **Done:** the vault knows a found volume by its disk's name and volume id, never by a held reference (`session/vault.c`): each use (`found_get`: the password check that opens it, "has a key?") takes a reference, checks the disk under that name still holds a ready header with that id, and gives it back; `vault_scan` looks again only when a disk came or went (`block_generation`). A disk that went, or another under the same name, is forgotten. `vault_test_ignore_volumes` is kept, no longer for the hang but so crypt_test's volumes are never taken as the homes by later tests. KTEST `vault_never_keeps_a_reference_to_a_found_disk` (the disk's reference count unchanged after a scan and a use; it unplugs; a blank disk under the same name is not the homes) After the review: a disk that can't be read for a moment stays known and the login waits (-EAGAIN) instead of going on without the homes (KTEST vault_a_read_error_refuses_the_login_instead_of_skipping_the_homes). | G8d stage 4 | done |
| K496 | ACCOUNT_DELETE checks "not the person logged in" (session_user), then deletes the account and (with ACCOUNT_DELETE_HOME) its home, with no lock over the three: a login in between could have its home deleted under it. Root only and a narrow window; hold the session's login lock across the check and the delete (fresh review, G8d stage 4) **Done:** a login gate in `session/session.c` (a mutex): `session_delete_account` checks "not logged in", deletes the account and retires its home under it (SYS_ACCOUNT's ACCOUNT_DELETE and the kernel shell's `users delete` both use it), and every login commits under it (`login_commit`, the login screen's and the console's), only while the account still exists with the uid its password check gave - so a login whose password was checked before a delete is refused after it (logged, LOGIN_FAILED in the security log). Lock order: session_mutex, the gate, then the accounts store, the vault, homes and the file systems, none of which take either. KTEST `account_delete_and_a_login_of_it_never_overlap` (a hook inside the delete starts a login's commit and sees it wait, then be refused) | G8d stage 4 | done |
| K497 | The guard counts as probes the segments a peer sends to connections this machine just ended with a reset (they find no socket): a client that talks to one server a lot - the network test's second round in one boot, a package manager on one mirror - can get that server blocked as a scanner ("port scan (30 ports)"; seen with REPEAT=2 of `net_tools_end_to_end_with_the_host`, cause not yet proven segment by segment). Remember recently reset tuples (bounded) and don't count what arrives for them **Done:** tcp_abort tells the guard each connection this machine ends itself - a reset, or a connect given up in SYN_SENT (a late SYN-ACK finds no socket too) - for a peer on the network (`fwguard_tcp_ended`); a segment that finds no socket and belongs to exactly such a connection (both addresses, both ports) within `FWGUARD_ENDED_MS` (2 minutes) is a straggler, not shown to the probe count (`fwguard_tcp_after_end`); the firewall still decides it as before. A fixed ring of `FWGUARD_ENDED_SLOTS` (64), the oldest forgotten; only this machine's own ends fill it, so a sender can't make the guard overlook a probe except to the exact four-tuple it was just reset on. `NET_GUARD_STATUS` version 2 counts the stragglers (in what was `reserved2`; the size unchanged), `net guard` says it. The network test no longer forgets the host's count between rounds (fwguard.h STRAGGLERS). KTEST `fwguard_does_not_count_stragglers_of_connections_we_reset_as_probes` (thirty listeners each reset a half-open child, the client's FIN to each: no block, 30 stragglers; the same ports from another source port or address: a scan; forgotten after 2 minutes; the ring's bound; loopback never remembered). The network test now checks after each round that the host is not blocked and prints the guard's stragglers and scans; and its control listener lets go of a connection that is closed at once without a plan and takes the next (QEMU's user network handed it one of the helper's abandoned tries once: the first round's only failure in one of three REPEAT=2 runs, before any traffic; seen and let go again in the last run). `make test-one KTEST=net_tools_end_to_end_with_the_host REPEAT=2` without the reset: both rounds pass, the guard counting 27 stragglers after the first round and 52 after the second, 0 scans: segments that counted as probes before (the threshold is 30 ports in 15 minutes) | K403 | fixed |
| K498 | A lone whole `accounts.new` left by a build before G8 (no end line) is now judged unfinished and kept aside: the store counts as empty and root gets the built-in password. Likewise a first save of the accounts into new encrypted homes cut by a power cut ends as root/toor where it ended as "damaged, root locked" before K426. The rule "as before that save: none" is safe only for a truly first save: decide with the owner (review of debt batch 2) | Accounts (K426) | open |
| K499 | `login_commit` checks only the name and uid again; uids are "highest + 1", so deleting the newest account and making one of the same name in a login's window lets the login (checked against the old password) in as the new one. Needs root inside the window; a per-account creation number would close it (review of K496) **Done:** accountk never gives a uid twice: a new account gets the next uid, which only grows, kept in the accounts file as `# next-uid N` (a comment, so older builds read the file; a file without it starts from its highest uid + 1, as before; a malformed or second next-uid line refuses the file like any bad line). So the made-again account has another uid and `login_commit`'s uid check refuses the old login; a new person also never gets files a deleted one left. At the end of the people's numbers no account can be made (-ENOSPC, said in the log). KTEST `account_delete_and_a_login_of_it_never_overlap` (made again: a new uid, the old login refused); accountk self-test `test_uids_are_never_given_twice` (delete and make again, after a restart, an older file, the numbers used up, the bad lines); fuzz-accounts checks the next uid is past every uid and survives format and parse | Accounts (K496) | fixed **Review (22 Dec 2026):** a recovery whose next-uid line was lost could give out the uid of a refused or duplicated line; accounts_salvage now counts every account line's uid field (selftest test_salvage). |
| K500 | The kernel's own store readers (exec policy, apps list) pass `whole = parses` to `security_store_settle`: a lone NAME.new cut between two lines is promoted (both are allow-lists, so it fails closed). Settle also takes no writer lock against a save running at the same moment (load runs at attach, so unlikely) (review of K426) **Done:** both files end with an end line now (`# end of the execution policy`, `# end of the installed apps`; comments, so older builds read them) and a lone NAME.new is whole only if it parses and ends with it (a prefix never has it); `exec-policy` or `installed-apps` itself without it (saved before K500) still reads. The policy's load holds its change lock from the read to the settle (the apps' load already held apps_mutex), so no save slips in between; security.h says every reader must. A policy that doesn't fit its file is now refused (-EFBIG) instead of written cut. As K498 for the accounts: a lone whole `.new` an older build left (no end line) is kept aside too - for these two that fails closed (/bin only; apps installed again). KTESTs `security_policy_promotes_only_a_whole_first_save` and `apps_list_promotes_only_a_whole_first_save` (a prefix cut between two lines kept aside, a whole one promoted, an old file read, a save ends with the line); fuzz-applist checks that what is written is complete and no shorter prefix is | Security store (K426) | fixed |
| K501 | The login gate is held across accountk's answer and `homes_retire` (a whole home tree), and a login result waiting on it holds `session_mutex`: deleting an account while a login commits stalls every SYS_SESSION call until it ends. Rare (root deletes during a login); no deadlock found (review of K496) **Done:** the gate is now held only for checks: `session_delete_account` checks "not logged in" and names the account it deletes (`deleting`) under the gate, lets it go for accountk's answer and `homes_retire`, and takes it again to clear the name; `login_commit` refuses a login of the account being deleted at once (logged, LOGIN_FAILED "being deleted") instead of waiting, so a login result holding `session_mutex` never waits for a delete and other accounts' logins go on. Deletes run one at a time under a new `delete_mutex` (only another delete waits for it). K496's guarantees hold: no login commits while its account's delete runs, "not logged in" stays true until the home is gone, and K499's uid check still refuses an old login after the account is made again. KTEST `account_delete_and_a_login_of_it_never_overlap` now checks that the commit inside the delete is refused without waiting and that root's login commits during the delete | Session (K496) | done |
| K502 | The scan and flood guard's thresholds (20 ports in 10 s, 30 in 15 min, the token buckets' rates) and block lengths are fixed at build time (fwguard.h); root can only switch the guard off or allow-list a network (K413). Settable thresholds would need bounds that keep the guard meaningful, a firewall.conf version and a record field: worth it only when a real network shows the defaults wrong. Owner's decision (25 December 2026): keep the build-time values; open until a real network shows them wrong (then: bounds, a firewall.conf version and a record field, or named presets). Note for then: FWGUARD_SCAN_PORTS and FWGUARD_SLOW_PORTS also size each source's port list, so settable thresholds change the guard's memory layout, not only its policy | K413 | open |
| K479 | Only `fetch` and apps through the SDK use TLS; musl's own `getaddrinfo`/BSD-socket programs (a ported curl, say) would need kv_tls's BIO over a BSD socket - kv_tls_start takes a Kovalen socket handle today | TLS (G7c) | later |
| K400 | ~~A `ktest=` value over 159 characters is silently ignored and every test runs (`src/test/ktest.c`): refuse it with a message~~ Fixed with K740 (25 December 2026, wip/menus): refused with the reason, the run fails at once. | G6 | fixed |

**K12: the decision.** The shell and the session manager will move to
user space, in v0.3, the shell first. The reason is threat 3 more than
tidiness. Since the Terminal window (`SYS_TERMINAL_WRITE`), any program can
type into a kernel shell running as its user, so every parsing bug in
`src/shell` is a way from ring 3 into ring 0. The shell's commands also reach
kernel objects directly. The v0.2 audit found `format`, `mount` and `disks`
holding block-device pointers across a prompt and outside the storage lock,
which is exactly what a system call is never allowed to do. In user space
the shell would get the same checks as every program, and a crash would
cost one window. It does not move in v0.2 because it needs three things
first, each a sizeable piece of work: pipes (K2) and stop requests (K3) for
job control; system calls with permission checks for everything its
built-ins do today (disks, format, users, power, network); and, for the
session manager, the protected security service (S4), which keeps password
hashes out of an ordinary process. Moving it sooner would mean writing
those calls in a hurry, or opening wide ones. The order inside v0.3: the
shell first, as a normal program run by the Terminal and the console,
with its built-ins becoming system calls one by one. The kernel keeps a
small root-only rescue console on the serial line. The session manager
(login loop, logout cleanup) follows once S4 is in place; `user/programs/login.c`
is the start of it. Until then the rule in the K12 row applies.

---

## 5. Security

### Who we defend against (the threat model)

The planned human-AI environment (docs/AI.md, planning only) adds AI agents
as a new kind of untrusted program; its stages 1-3 extend this model.

In order of importance for one person's laptop:

1. **Someone on the same network.** New with TCP and Wi-Fi: until now an
   attacker had to sit at the keyboard. Every packet is hostile until
   checked; the code that reads packets runs in the kernel, so a bug
   there gives away the whole machine.
2. **A malicious file** - a USB stick, a downloaded picture or song.
   File systems are read in the kernel (strictest testing); file
   *contents* are read in apps (layer 4), where a bug costs one app.
3. **A malicious or buggy program** the user runs. It must not be able to
   read other accounts' files, change the system, or touch the hardware
   except through system calls that check its rights.
4. **Someone with the laptop in their hands.** Today they win: the disk is
   not encrypted. Answering this needs disk encryption and a verified boot
   chain (S8, S9: v0.3 Foundation, wave 3). S9 is done: with Secure Boot
   on, a changed boot stick is refused (`docs/SECURE_BOOT.md`). S8 is
   done in QEMU: after `homes setup`, the homes are encrypted.
5. **A malicious or broken device, or a driver bug that points a device
   at the wrong memory.** A device copies memory by itself (DMA) without
   asking the CPU, so before v0.2 one bad pointer handed to a disk or a
   Wi-Fi card - or a hostile Thunderbolt/USB4 device, or the Wi-Fi card's
   own firmware if someone breaks into it over the air - could overwrite
   any byte, the kernel included. With the IOMMU (S5) each device with a
   driver reaches only the buffers its driver gave it (`mm/dma.h`), and a
   device without a driver reaches nothing once the boot is over. What
   IOMMU fails closed (G6): a device with more than 32 refused accesses in
   a second is quarantined (bus mastering off for the rest of the boot),
   a unit that stops answering stops the DMA of every device behind it
   instead of switching translation off, and a device whose bus mastering
   is off at boot starts blocked. What remains: the graphics devices are
   not isolated (K64), old-format interrupts pass where the PIC is not on
   LINT0 (K110), devices behind a unit Kovalen leaves off (K63), drivers
   are not yet told when their device is stopped (K389), and machines
   without an IOMMU (VMware, plain QEMU) have no protection.
6. **The other operating system on the same laptop.** The Kovalen stick
   is also plugged into Windows, where malware could change the kernel
   or boot files on it, or copy the homes. Windows malware can't *run*
   on Kovalen (no foreign programs as they are - see the principles), so
   tampering with the stick is its way in. The answer is the same as for
   threat 4, verified boot and encryption (S8, S9), moved earlier for
   this reason.

**What v0.2 answers, threat by threat** (the exit check asks for an
answer to every item; "accepted" means the risk is known and written down):

| Threat | v0.2 answer | Still open |
|---|---|---|
| 1. Same network | Default-deny firewall for incoming connections; every network table and queue bounded; every packet parser fuzzed on the host in `make test` (S6, K30-K38) | Wi-Fi management-frame protection (K32); the parsers still run in the kernel |
| 2. Malicious file | Every file system and partition table, the HID and USB descriptor parsers and the ELF loader fuzzed on the host (S6); programs from a stick can't run (S3) | The xHCI transport (K18); file *contents* are read by apps, with no sandbox until S7 |
| 3. Malicious program | Kernel-checked homes and permissions; only trusted places run programs (S3); W^X, SMEP/SMAP, ASLR (S1, S2); the security service can't be ended, even by root, and is the only writer of the account store (S4); the system call fuzzer | App rights from the manifest (S7, after v0.3); K51-K53, K59 |
| 4. Laptop in someone's hands | Accepted for v0.2: password guessing is slowed by the kernel for every way in and root's well-known password must be changed (S10). Since v0.3 with Secure Boot on, a changed Kovalen stick is refused (S9). With `homes setup` (S8), the homes, accounts, settings and logs are AES-256-XTS encrypted; each password opens the volume through 600 000 PBKDF2 rounds | Without `homes setup`, the homes are readable as before. The key is not sealed to the TPM (K133), so with Secure Boot off a changed boot loader could ask for a password; weak passwords can be guessed offline (slowed by PBKDF2 only); K157-K163 |
| 5. Device / DMA | IOMMU: each device reaches only its driver's buffers, devices without a driver nothing (S5); a port or controller that won't stop keeps its memory (K67, K19) | Graphics not isolated (K64), old-format interrupts on some machines (K110), machines without an IOMMU; the Legion check (S5) |
| 6. The other system on the laptop | v0.3 (S9): with Secure Boot on, a kernel, program, boot loader or boot menu changed on the stick from Windows is refused at boot; with it off, the files are still hash-checked but a changed boot loader with a matching config is not noticed. With `homes setup` (S8) the homes, accounts, settings and logs on the stick are encrypted, so malware there reads only the volume's header and random bytes | Without `homes setup`, malware there can still read the homes; the boot partition stays readable (it holds nothing private); malware that waits for the owner to type a password into a changed boot chain (Secure Boot off) - K133; programs installed later on the stick are not signed (K134); the Legion check of S9 |

### Principles

- **Least privilege**: every program gets only the rights it needs; root
  is for administration, not for daily use.
- **Secure by default**: a new feature starts closed (the firewall denies
  incoming connections; a new system call refuses until its checks are
  written).
- **Defence in depth**: the CPU's protections, the kernel's checks and
  the layer rules each stop what the others miss.
- **Every input has a limit**: sizes, counts, queue lengths, time. No
  table or queue grows because someone outside asked it to.
- **No foreign programs as they are** (owner's decision, December 2026):
  Kovalen runs only programs built for Kovalen. Code from Linux, BSD or
  elsewhere is welcome as *source*, built here against our libraries -
  the musl layer that turns Linux system calls into ours lives inside the
  C library linked into those programs, never in the kernel. There is no
  kernel layer that runs downloaded Linux, Windows or macOS binaries
  unmodified, so malware written for those systems has nothing to run on.
  The ELF loader keeps refusing what is not a Kovalen program.

### The security track

| Id | Item | Status |
|---|---|---|
| S1 | CPU protections: SMEP, SMAP, UMIP, no-execute, stack protector, guard pages, a read-only kernel | ✅ |
| S2 | A system call fuzzer, permission checks on power, input, display; address space randomisation | ✅ |
| S3 | Execution control: only trusted places may hold runnable programs | ✅ v0.2: `/bin` and places root allows, tied to their disk, files there root's (src/security/policy.c); debts K52, K59 |
| S4 | A protected security service | ✅ v0.2: `securityk` is protected and the only writer of the store, enforced in the VFS for root too; a hanging or crashing service is tested (K58); still open: K51, K53 |
| S5 | IOMMU (VT-d): each device reaches only its own memory | ✅ in QEMU (q35 + intel-iommu, `make test`) and on the Legion (v0.2 boot: 1 unit translates; USB, both audio controllers, NVMe, Ethernet and Wi-Fi isolated, 16 devices without a driver blocked; the screen keeps reaching memory, K64). Debt K60-K65 |
| S6 | Network: default-deny firewall, bounded tables, host-side fuzzing of every parser of outside data (packets, file systems, USB descriptors) | ✅ v0.2. Network part: the default-deny firewall, limits on every table, `tools/fuzz/net` (K30-K38). Files and USB part: `tools/fuzz/storage` fuzzes FAT32 (and the FAT12/16 refusal), exFAT, NTFS, MBR/GPT, the HID descriptor parser, USB configuration descriptors with SCSI replies, and the ELF loader. It runs for a few seconds per target in `make test` and longer with `make fuzz`. Open: the xHCI transport (K18) |
| S7 | App rights from the manifest (network, sound, files outside home) enforced by the kernel - a sandbox | after v0.3 |
| S8 | Encryption of the system disk's homes and settings (`/home`, `/config` on the stick), keyed by the users' passwords, so the stick read in another computer shows nothing useful. Block-level (AES-XTS, AES-NI), with a random volume key wrapped by each password; the file system inside is **ext4** (owner's decision, December 2026: Unix owners and permissions, a journal, no 4 GB file limit, openly documented and checked against Linux's `e2fsck` in the tests) | ✅ in QEMU (Stage F step 5): `homes setup PARTITION`, AES-256-XTS with AES-NI or software, a two-copy header with 16 password slots and a recovery key, PBKDF2-SHA-256 600 000 rounds, opened by the login, locked at logout (K158), the key wiped at shutdown; tested with known-answer vectors, power cuts in slot changes and in the setup, and private homes on ext4. No TPM sealing (K133). Debt K157-K163; not yet tried on the Legion. Offered at root's first login on the boot stick (persistence step 2, K171-K175), set up and used with the normal boot entries: the stick's own space after its boot partitions is the one thing written without `usbdisk=rw` (K171) |
| S9 | A verified boot chain: UEFI Secure Boot with the owner's own enrolled key signing the boot loader, the loader checking the kernel's and its files' hashes (Limine's enrolled config with BLAKE2B hashes), the kernel checking the programs it loads from the boot image; a changed file means no boot, with a clear message | ✅ v0.3 in QEMU: Debian's shim 16.1 (Microsoft-signed, fetched and hash-checked at build time) starts Limine 9.6.7 with an added SBAT section, signed with the owner's MOK (`tools/secureboot/`). Limine's enrolled config lists every file's BLAKE2B hash, and the kernel checks each file again against `/boot/limine/hashes.b2` and leaves out any that doesn't match (`src/boot/verified_boot.c`). Secure Boot state is read only, through UEFI GetVariable (`src/boot/efi_vars.c`), and shown in the log and System Monitor (`HWINFO_SYSTEM` v2). `make test-secureboot`: signed boots, a changed kernel/program/config and an unsigned Limine are refused. Not yet checked on the Legion. Owner guide: `docs/SECURE_BOOT.md`; debt K130-K134 |
| S10 | A forced change of root's default password, and a delay after wrong passwords | ✅ v0.2: enforced in the kernel (src/security/throttle.c, src/session/session.c), the login and lock screens count the wait down (K57); debts K55, K56 |

Every change that adds kernel code reading outside data (a file system,
a packet, a device) states in its report which threat it is exposed to
and how it is tested.

**How S3, S4 and S10 answer threats 3 and 4.** Threat 3 (a malicious or
buggy program): it can't start a program it dropped in `/tmp`, a home or
on a stick (S3: checked on the open file, so a disk swapped in at an
allowed path is not trusted; a file an ordinary account made in an
allowed folder is refused too); code it writes into memory never runs
(W^X); it can't end the security service, even as root (S4); every
refusal is in the security log, which a program can add to but not
forge. Threat 4 (someone at the keyboard guessing): every wrong password
makes that name wait 1, 2, 4, 8, 16, then 30 s, enforced by the kernel
for every way in (login screen, console, `su`, `sudo`, `passwd`, the lock
screen), one check of a name at a time; root's well-known password must
be replaced at the first login. Tested by `src/security/security_test.c`,
`sectest` (as an ordinary account and as root) and `syscalltest`.

**Recovery (the owner is never locked out).** Boot options, typed at the
boot menu (`e`) before the kernel starts, never set by a program:
`reset-root-password` (root's password is `toor` again, to be changed at
the next login), `execpolicy=off` (programs run from anywhere this boot),
`securityk=off` (the kernel writes the store itself). Each is logged as a
recovery event. If root's new password can't be saved at the forced
change, root is let in with the old one that once, loudly.

### The network against threat 1 (S6)

What someone on the same network (wired or Wi-Fi) can reach, and what
stops them:

- **The firewall** (`src/net/firewall.c`, the `firewall` program, Settings
  > Network). On by default; nothing is allowed in until root allows a
  port ("tcp 80", "udp 5000-5010", "tcp 22 from 192.168.1.0/24"). Always
  let through: replies to our own traffic (an existing TCP connection,
  a connected UDP socket's peer, or an address and port an unconnected
  UDP socket sent to in the last 30 s), loopback, DHCP answers, and ICMP
  errors about our own packets. Pings are answered only if root turns
  that on. Drops are silent - no reset, no "port unreachable" - so a
  port scan learns nothing. Until `/home/root/Settings/firewall.conf`
  has been read at boot, everything new is denied. The file is written
  atomically (a new copy, then renamed) and a damaged file costs only
  its bad lines.
- **Limits on everything a stranger can make us keep:**

  | What | Limit | When it is reached |
  |---|---|---|
  | UDP datagrams queued per socket | the receive buffer's bytes and 256 datagrams; each counts at least 64 bytes against all sockets' memory | newest dropped |
  | Sockets per account | 256 (root exempt) | `-EMFILE` |
  | Half-open TCP connections | 256 for all listeners together | SYN cookies: nothing kept (K33) |
  | A listener's children from one address | 16 (loopback not counted) | half-open: cookies; established: SYN dropped |
  | Connections nobody accepted | 4 KiB buffers each way, reset after 60 s idle; the account counts them only once accepted | reset |
  | TCP resets sent | 100 a second in all | not sent |
  | ACKs for out-of-window segments | 20 a second per connection | not sent |
  | Orphaned connections with a closed window | 8 probes | aborted |
  | Ping answers | 100 a second | not answered |
  | ARP warnings in the log | one a minute | not logged |
  | Firewall rules / remembered drops | 64 / 32 (repeats folded) | `-ENOSPC` / oldest forgotten |

- **Checks on what we are told:** no packet "from" our own, a broadcast or
  a loopback address; ARP claims to our address refused; DHCP answers
  sanity-checked (by `netk` since v0.3, and the address it asks for
  checked again by the kernel); Wi-Fi: no key reinstallation (KRACK), message 1 never
  touches the keys in use, group EAPOL and A-MSDU frames dropped, and a
  network we know a password for is never joined open (an "evil twin").
- **How it is tested:** KTESTs for each rule above (`src/net/tcp_test.c`,
  `ip_test.c`, the simulated access point in `src/net/wifi/simap_test.c`),
  `nettest` for the system calls' checks, and host fuzzers for every
  parser of network input (`tools/fuzz/net`: Ethernet, ARP, IPv4 with
  fragments, ICMP, UDP, TCP segment sequences, DHCP, DNS, 802.11 beacons,
  EAPOL and netk's handshake, CCMP, what netk may ask the kernel,
  firewall.conf), a few seconds each in `make test` and minutes
  in `make fuzz`. What is still open is K30-K38.

---

## 6. How a piece of work is done

### Before starting

- Name the layer and the track. If it is layer 4 and the stage is K/S,
  it waits.
- Reserve any shared number (section 2).
- If it needs something the kernel lacks, that is a kernel item first, or
  a debt entry with the honest workaround.
- When several agents work at once, each brief lists the files and
  numbers it owns; two agents never own the same file. Each works in its
  own git worktree and the results are merged one at a time, with the
  full test run after each merge.

### Definition of done (for every change)

1. The ROADMAP quality rules: no stubs, every error handled, assertions,
   tests, `-Werror`, explained in plain English.
2. `make test` passes - twice for anything touching layer 0 or 1.
3. Layer 0/1 changes: new KTESTs, and for anything reading outside data,
   fuzzing.
4. New system calls: section 2's list.
5. The program table (section 1), the debt register and the ROADMAP are
   updated in the same change. The README's reading order gets a row for
   new code worth reading.
6. Live check in QEMU with a screenshot for anything visible.

### End of every stage

- An audit of what the stage changed in layers 0 and 1.
- The debt register reviewed: what was fixed, what was added, what moves
  to the next stage.
- The full test run twice, a live boot, the ISO to the owner, the
  real-hardware report.
- On the Legion, a System Monitor report (`sysmon --report`, or Save
  report) saved at idle after a few minutes, compared with the previous
  stage's: idle temperature, clocks, power, interrupt rates, throttling
  and log errors must not get worse without a reason we understand.
- This plan updated if the stage taught something.

---

### Versioning

The kernel's version is an element of the periodic table and a number:
**`Helium-830`**. It lives in one file, `kernel-version.txt` in the
repository's root (owner, 16 December 2026). It replaces the earlier
name made from `git rev-list --count`, which differed between full and
shallow clones.

- **One line per generation, newest first.** The first line is the
  kernel's version today. The lines below it are the generations before
  it, each with the last number it reached, kept as a record.
- **The number** rises by exactly 1 with every commit into `Development`
  (a merge of a `wip/` branch is one commit into Development, and its
  merge commit carries the bump). Work on `wip/` branches does not bump
  it. Helium-830 is the start; the next commit into Development makes it
  Helium-831.
- **The element** names the generation. It moves to the next element in
  order of atomic number (Hydrogen, Helium, Lithium, Beryllium, ...)
  only when the owner says so; nobody else changes it. Then the current
  line (say `Helium-912`) moves to the second row and the new generation
  goes on top (`Lithium-...`, with the number the owner gives). American
  spelling (Aluminum, Cesium, Sulfur), capitalized, never the chemical
  symbol.
- `tools/kernel_version.sh` reads the file for the build and refuses a
  missing or damaged one (a line that is not Element-Number, a name
  outside the 118 elements, a symbol, leading zeros, spaces, a Windows
  line end, an element listed twice), so the build stops rather than
  naming a kernel wrongly. `make host-tests` checks the reader on good
  and damaged files (`tests/host/kernel-version-test.sh`).
- One string, made by the build (`kovalen_kernel_name`,
  src/boot/build_info.c), is what the boot screen, the boot log, `info`,
  crash reports and Settings > About show.
- **The commit** is separate and unchanged: the short hash of the commit
  built from, with `+` when tracked files had uncommitted changes
  (`tools/build_commit.sh`), shown next to the version.
- The stage names (v0.2, v0.2.1, v0.3) stay the plan's milestones in this
  file and ROADMAP; they are not part of the kernel's name.

## 7. Reusing existing code

Kovalen writes its own **layers 0-2**: the kernel, the drivers, the
window system and desktop, the security service. That is the operating
system, the part that makes Kovalen what it is. **Above that, reuse is
the default** (the owner, again on 15 December 2026: "we don't have to
reinvent the wheel" - where a well-made library with a fitting licence
exists, port it). Codecs, picture formats, compression, cryptography, text
shaping, HTML and CSS, databases and mail protocols took others years
and are better tested than a fresh rewrite would be. Our apps still own
their windows and controls, so they look and behave like Kovalen; what
they reuse is the work behind the window.

Rules for every reused library:

1. **Licence.** Kovalen is MIT ([LICENSE](LICENSE)). Prefer MIT, BSD,
   ISC, zlib or Apache 2.0. LGPL only as a library that can be replaced
   (and our changes to it published). No GPL code linked into what we
   ship. Each library's licence goes into the README's credits.
2. **Fetched, not copied in.** Sources are downloaded at build time at a
   fixed version and checked by SHA-256, like the Wi-Fi firmware
   (`tools/fetch_firmware.sh`); the repository keeps only our patches
   and build files. Versions are updated when security fixes come out.
3. **Sandboxed when it reads outside data.** A decoder, a web engine, a
   mail parser runs in a helper process, the way Photos decodes
   pictures: a bug in someone else's code costs that helper, not the
   program and not the system (threats 1 and 2).
4. **Tested here.** Each port gets tests in `make test`; anything that
   parses outside data is also run under our host fuzzers.
5. **Ported once, through the platform.** Libraries reach the kernel
   only through the C library and our system calls, never around them.
   What a port needs that the kernel lacks (pipes, files mapped into
   memory, a BSD socket API, `posix_spawn`) becomes a kernel item or a
   debt row first (section 6), not a private workaround.
6. **Maintained, for anything security-critical.** Cryptography, TLS,
   parsers of network data: only a library that is actively maintained
   and publishes security advisories, and Kovalen follows them (a debt
   row when a fix is out and not yet taken). Small and auditable is
   preferred over feature-rich.
