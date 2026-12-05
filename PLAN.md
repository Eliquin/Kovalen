# LearnOS Plan

This is how LearnOS is built from here on: what belongs where, who may
depend on whom, in what order the work is done, and what "done" means.
[ROADMAP.md](ROADMAP.md) is the list of work; this file is the set of
rules that decides how that list is ordered and how each item is built.

Why it exists: by December 2026 LearnOS had grown fast - a desktop, a
dozen apps, sound, networking - and the apps started to run ahead of the
kernel beneath them. Each app agent found something the kernel could not
do yet (threads inside a program, priorities, mixing sound, a list of
windows) and worked around it. Two agents picked the same system call
number. None of that is a disaster, but it is how operating systems turn
into a pile of patches. The operating system is the foundation everything
else stands on, so the foundation gets planned, not discovered.

---

## 1. The layers

Every piece of LearnOS belongs to exactly one layer. The layer decides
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
  |  SDK      liblearnos, gfx, wm, look, settings, calendar, the   |  the public contract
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

**Layer 3 - System apps.** The apps that come with LearnOS because you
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

### Where every program belongs today

| Layer | Programs |
|---|---|
| 1 (inside the kernel, but logically services) | drivers (including the Intel Wi-Fi driver `src/drivers/net/iwl` and the 802.11/WPA2 station `src/net/wifi`); the shell (`src/shell`), the session manager and login check (`src/session`) - see debt K12 |
| 2 System services | `desktop`, `login` |
| 3 System apps | `files`, `settings`, `terminal`, `disks`, `taskmgr`; command-line tools `config`, `ifconfig`, `ping`, `volume`, `notify`, `nslookup`, `fetch`, `nc`, `netstat`, `httpd`, `wifi`, `firewall` |
| 4 User apps | `paint`, `imgview` (Photos), `calendar`, `notepad`, `calc`, `play`, `beep`, `music` |
| Developer and test tools | `syscalltest`, `fuzz`, `crashme`, `spin`, `memtest`, `filetest`, `fputest`, `gfxtest`, `cliptest`, `inputtest`, `ipctest`, `ipcchild`, `nettest`, `permtest`, `settingstest`, `termtest`, `wmtest`, `sockettest`, `traydemo`, `audiotest`, `gfxdemo`, `hello`, `greet`, `args` |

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
| 61 | `SYS_AUDIO` | in use |
| 62 | `SYS_NET` | in use (Wi-Fi: operations 32-40) |
| 63 | `SYS_VOLUME` | in use |
| 64 | `SYS_DISK` | in use |
| 65 | `SYS_INPUT_CONFIG` | in use |
| 66 | `SYS_STATS` | in use |
| 67 | was reserved for Music, not needed (it added `AUDIO_FADE_OUT`, op 5 of `SYS_AUDIO`): released, never used | free |
| 68 | free (was reserved for Photos: not needed, it uses shared memory and files) | - |
| 69 | was reserved for Wi-Fi, not needed (Wi-Fi is ops 32-40 of `SYS_NET`): released, never used | free |
| 70 | `SYS_SOCKET` (TCP, UDP; sockets are handles) | in use |
| 71 | reserved: `SYS_THREAD` - threads inside a program (v0.2, K1) | in progress |
| 72 | reserved: `SYS_FUTEX` - waiting on a word in memory (v0.2, K1) | in progress |
| 73 | reserved: `SYS_SECURITY` - execution policy and the security service (v0.2, S3/S4/S10) | in progress |
| 74 | reserved: `SYS_SCHED` - priorities, suspend and resume (v0.2, K4) | in progress |
| 75+ | free - reserve here first | |

v0.2 also reserves: `SYS_NET` operations 48-63 for the firewall (S6);
kernel object type 8 for threads (K1), 9 for the security service (S4).

Every new system call comes with, in the same change: permission checks,
a `syscalltest` case for each bad argument, a `fuzz` entry (shaped so it
cannot end the test run), a KTEST, and a line in this table.

### Other shared names

The same rule applies to anything two pieces of work could both invent:
kernel object types (`src/proc/object.h`), `SYS_NET` operations
(`src/abi/net.h`), window protocol message numbers (`user/wm/protocol.h`), clipboard formats
(`src/abi/clipboard.h`), settings domains and file names in `/config`,
panel parts and popup kinds in the desktop, tray ids (each program's own,
0 to `WM_TRAY_PER_PROGRAM` - 1). Before adding one, look in
the file that defines them; when several agents work at once, the brief
for each says which numbers it may take.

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
simulation, waiting for the real card) ✅. *No new apps start after these until
v0.2 is done.*

**v0.2 - Foundations and security** (in progress, December 2026; tracks K and S)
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
   library (K10), the flaky fuzz check (K11).
6. **Exit check**: the debt register's "must fix in v0.2" items are
   closed; `make test` passes twice in a row with no flaky checks; the
   threat model has an answer for every item; it boots and works on the
   Legion.

**v0.3 - The platform** (tracks K and A)
Pipes and a way to tell a program to stop (K2, K3); a sound mixer
service (K8); a window list in the window protocol (K9); one shared
widget toolkit in the SDK, used by every system app; **app packages and
installation**: user apps move to `/apps/<name>/` with a manifest (name,
icon, version, which rights it asks for - network, sound, files outside
home), the desktop's app list is built from the manifests instead of the
fixed list in `apps.c`, and apps can be installed and removed; developer
tools move to `/system/tests`.

**v0.4 - The laptop** (track H)
Wi-Fi verified on the real card; the touchpad (I2C-HID); USB hubs;
power - battery, the lid, sleep (ACPI's AML interpreter); remembering the
volume; HDMI audio.

**v0.5 - The internet** (tracks K, S, A)
TLS (so HTTPS), certificate checks, a real HTTP client library in the
SDK, then the apps that need it.

Later, each its own stage: memory loaded on demand and shared until
written, a page cache (K5), finer scheduler locking (K4), disk
encryption and a verified boot chain (S8, S9), app sandboxing using the
manifests' rights (S7), writing to exFAT and NTFS.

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
| K1 | No threads inside a user program: apps decode music and images in their event loop | Music, Photos, Disks | v0.2 |
| K2 | No pipes (`a \| b` in the shell) | design | v0.3 |
| K3 | No way to ask a program to stop politely (signals or a message) | Task Manager | v0.3 |
| K4 | Scheduler: no priorities, no suspend; one run queue and one lock for all CPUs | Task Manager, ROADMAP limits | priorities v0.2; finer locking later |
| K5 | No demand paging, copy-on-write or page cache | README "never got" | later stage |
| K6 | The kernel half never frees page tables (*reported*) | Terminal | v0.2 |
| K7 | A program can start only about 64 children (*reported*) | Task Manager | v0.2 |
| K8 | Sound from several programs is not mixed | Sound, Music | v0.3 |
| K9 | The window protocol has no window list or "activate window" | Task Manager | v0.3 |
| K10 | The user library's `memcpy` is a bare `rep movsb`, slow under emulation (*reported*) | Terminal | v0.2 |
| K11 | The fuzz test's free-page check fails now and then, sensitive to memory layout | Terminal, several runs | v0.2 |
| K12 | The shell and the session manager live inside the kernel | design | decide in the v0.2 audit: move the shell to user space |
| K13 | Programs are boot modules: nothing can be installed or removed; the app list is fixed in `apps.c` | design | v0.3 |
| K14 | No per-program disk and network accounting | Task Manager | after K1 |
| K15 | Every app had its own controls; `user/look` is only a start of a toolkit | ROADMAP priority 5 | v0.3 |
| K30 | ARP can be spoofed by anyone on the LAN: replies are believed (the stack refuses claims to our own address, broadcast/loopback senders, and warns when the gateway's MAC changes, but cannot tell who is right) | network audit (S6) | needs static entries or a choice in Settings; later |
| K31 | DHCP has no authentication: a rogue server that answers first wins (answers are sanity-checked: host addresses, netmask, router on the subnet, lease at least 60 s; ACK/NAK only from the chosen server) | network audit (S6) | inherent in DHCP; a fixed address option would help - v0.3 |
| K32 | No 802.11w (protected management frames): anyone in radio range can forge a deauthentication and drop us off Wi-Fi (denial of service only; reconnects) | network audit (S6) | needs BIP/IGTK in the station and the AX201 driver; v0.3 |
| K33 | No SYN cookies: when all 256 half-open slots are full the oldest half-open connection is dropped (any listener); a flood at line rate can still starve real handshakes | network audit (S6) | later |
| K34 | 802.11 frames with the HT Control field (Order bit) are not parsed: they fail the CCMP check and are dropped. Safe, but a peer that sends them loses traffic | network audit (S6) | when 802.11n/ax data rates are used |
| K35 | A forged handshake message 1 (it has no MIC) replaces the ANonce we remember, so a real repeat of message 3 for the old ANonce is ignored and the handshake times out and starts over (denial of service only; keys are never installed from it) | network audit (S6) | remember the last two ANonces; v0.3 |
| K36 | Not every TCP timer path has a kernel test: giving up orphaned zero-window connections (8 probes, minutes) is covered only by the host fuzzer's clock, not a KTEST | network audit (S6) | a test clock for the kernel tests |
| K37 | The host fuzzers keep the stack's state between inputs (as the kernel does); a crash that needs earlier inputs may not replay from its file alone - rerun with the same -seed | network audit (S6) | fork per input when a crash won't replay |
| K38 | The Wi-Fi station's state machine (`src/net/wifi/wifi.c`: handshake, data frames, replay counters) is tested by the simulated access point (KTEST `wifi_sim_ap_*`) but not host-fuzzed: it needs a fake `wifi_hw` | network audit (S6) | v0.3 |

---

## 5. Security

### Who we defend against (the threat model)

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
   not encrypted and nothing checks what boots. Answering this needs disk
   encryption and a verified boot chain (later stage).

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

### The security track

| Id | Item | Status |
|---|---|---|
| S1 | CPU protections: SMEP, SMAP, UMIP, no-execute, stack protector, guard pages, a read-only kernel | ✅ |
| S2 | A system call fuzzer, permission checks on power, input, display; address space randomisation | ✅ |
| S3 | Execution control: only trusted places may hold runnable programs | v0.2 |
| S4 | A protected security service | v0.2 |
| S5 | IOMMU (VT-d): each device reaches only its own memory | v0.2 |
| S6 | Network: default-deny firewall, bounded tables, host-side fuzzing of every parser of outside data (packets, file systems, USB descriptors) | network part ✅ (firewall, limits, `tools/fuzz/net`; K30-K38); file systems and USB: v0.2 audit |
| S7 | App rights from the manifest (network, sound, files outside home) enforced by the kernel - a sandbox | after v0.3 |
| S8 | Disk encryption for `/home` and `/config` | later |
| S9 | A verified boot chain (Secure Boot) | later |
| S10 | A forced change of root's default password, and a delay after wrong passwords | v0.2 |

Every change that adds kernel code reading outside data (a file system,
a packet, a device) states in its report which threat it is exposed to
and how it is tested.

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
  | Half-open TCP connections | 256 for all listeners together | the oldest half-open one, of any listener, is dropped |
  | TCP resets sent | 100 a second in all | not sent |
  | ACKs for out-of-window segments | 20 a second per connection | not sent |
  | Orphaned connections with a closed window | 8 probes | aborted |
  | Ping answers | 100 a second | not answered |
  | ARP warnings in the log | one a minute | not logged |
  | Firewall rules / remembered drops | 64 / 32 (repeats folded) | `-ENOSPC` / oldest forgotten |

- **Checks on what we are told:** no packet "from" our own, a broadcast or
  a loopback address; ARP claims to our address refused; DHCP answers
  sanity-checked; Wi-Fi: no key reinstallation (KRACK), message 1 never
  touches the keys in use, group EAPOL and A-MSDU frames dropped, and a
  network we know a password for is never joined open (an "evil twin").
- **How it is tested:** KTESTs for each rule above (`src/net/tcp_test.c`,
  `ip_test.c`, the simulated access point in `src/net/wifi/simap_test.c`),
  `nettest` for the system calls' checks, and host fuzzers for every
  parser of network input (`tools/fuzz/net`: Ethernet, ARP, IPv4 with
  fragments, ICMP, UDP, TCP segment sequences, DHCP, DNS, 802.11 beacons,
  EAPOL, firewall.conf), a few seconds each in `make test` and minutes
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
- This plan updated if the stage taught something.
