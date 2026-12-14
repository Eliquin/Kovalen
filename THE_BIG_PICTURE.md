# The Big Picture

What a complete operating system needs, layer by layer, and where Kovalen
stands on each item. The list started from an outline the owner brought
in (December 2026); items marked *(added)* were added for Kovalen.

Status marks, after each item in small text:

- ✅ done, with where it lives
- 🟡 partly done: what is missing, with its debt number in [PLAN.md](PLAN.md)
- ⬜ not started, and when it is planned
- ➖ not planned on purpose, and why

Update this file whenever a feature lands. The details live in
[PLAN.md](PLAN.md) (order, debt K-numbers) and [ROADMAP.md](ROADMAP.md)
(what was built in each stage).

<sub>Last updated: 11 December 2026. Done: Foundation 2 (services out of the kernel), Stage F (ext4, encrypted homes - both checked on the Legion), keeping files on the boot stick (K171), power step K: ACPICA, the battery, AC, lid and power button (checked on the Legion), idle states, Speed Shift and power profiles, tickless idle (in QEMU, the Legion pending), the real backlight (K198, checked on the Legion); fonts as files; musl; video playback on FFmpeg and dav1d; apps outside the system (Kovalen-apps: the Video Player, the Tiny C Compiler and ten games, each a `.kapp` with its own self-test). Next, in the order agreed with the owner: **the gardening pass** (PLAN.md G1-G12), then **the toolkit, Kovalen UI** (docs/TOOLKIT.md, TK1 first), then Rust programs cross-compiled, `wordcraft-cli`, WordCraft's desktop app.</sub>

---

## The layers

**Layer 0: Hardware and firmware**
CPU · RAM · PCIe · USB · Storage · GPU · ACPI · Network devices

<sub>Target hardware: Lenovo Legion 5 15IMH6 (i5-10500H), QEMU q35 and VMware. The firmware is used through Limine (BIOS and UEFI). ACPI tables are read and ACPI's AML methods run (ACPICA); battery, AC and lid are read through them from v0.4 step B.</sub>

**Layer 1: Kernel**
Processes · Memory · Scheduler · IPC · Security · VFS · Drivers

<sub>🟡 All seven exist, hardened by the v0.3 Foundation stage for heavy programs (its exit check is complete). Programs can't use AVX yet (K215: the kernel saves only the SSE state), which the video and Rust work need.</sub>

**Layer 2: System libraries and APIs**
C library · File API · Process API · Graphics API · Networking API

<sub>🟡 The SDK (`user/lib`, `user/gfx`, `user/wm`, `user/look`) covers files, processes, threads, graphics, windows, sockets, settings and sound. Beside it, musl is ported (docs/MUSL.md): a full C library whose Linux system calls become Kovalen's inside the library, with threads, signals, sockets and Kovalen's windows and sound (`libkovalen-musl.a`); Lua, SQLite, FFmpeg and TinyCC run on it. Apps built outside the system use `make app-sdk` (docs/APPS-SDK.md). Missing: the toolkit (next) and a frozen SDK (TK8).</sub>

**Layer 3: System services and user applications**
Login · Service manager · Network manager · Audio · Printing

<sub>🟡 Login, the session manager (`sessionk`), the service manager (`initk`, process 1), the security, account, network and disk services (`securityk`, `accountk`, `netk`, `diskk`) and the sound mixer exist. No printing.</sub>

**Layer 4: Desktop environment / User interface**
Window manager · Desktop · Terminal · Settings

<sub>✅ The Pantheon-style desktop with a compositing window manager, the Terminal, Settings, Files, the System Monitor and about 15 more apps.</sub>

---

## A. Boot process and hardware discovery

An OS must start reliably on a machine and discover what hardware is
available.

- BIOS/UEFI boot support.
  <sub>✅ Through the Limine bootloader, both BIOS and UEFI, from a USB stick or an ISO.</sub>
- CPU identification and feature detection.
  <sub>✅ CPUID: vendor, model, features (SMEP, SMAP, UMIP, x2APIC, invariant TSC, AVX/AVX2/AVX-512, XSAVE, ...); shown in the System Monitor, with the vector registers programs may use (`hw`).</sub>
- RAM detection and memory-map interpretation.
  <sub>✅ From the bootloader's memory map; SMBIOS memory modules in the System Monitor.</sub>
- PCI/PCIe device enumeration.
  <sub>✅ `src/drivers/pci.c`; capabilities, MSI/MSI-X.</sub>
- USB controller and device enumeration.
  <sub>🟡 xHCI (USB 3) with keyboards, mice and disks. No USB hubs yet, so a device behind a dock or hub isn't seen. EHCI/UHCI (old USB 2/1 controllers) aren't supported.</sub>
- ACPI table discovery and interpretation.
  <sub>✅ Tables are found and read (MADT, FADT, DMAR, HPET, MCFG, ...); clean power-off (through ACPICA, the old path as fallback). ACPICA 20260930 runs the firmware's AML: SCI and GPEs, Notify, the embedded controller, `_OSI` as Linux answers. Boot option `acpi=noaml` turns it off. The battery, AC and lid services on top of it are step B (debt K105).</sub>
- Interrupt controller initialization (PIC/APIC).
  <sub>✅ Local APIC on every CPU (xAPIC or x2APIC), the PIC for the old lines, MSI/MSI-X for devices, IOMMU interrupt remapping. 🟡 No I/O APIC driver (debt K110).</sub>
- Timer discovery and initialization.
  <sub>✅ TSC (calibrated from CPUID or against the HPET / PM timer), HPET, ACPI PM timer, LAPIC timer with TSC-deadline wake-ups. Boot option `clock=` forces one.</sub>
- Storage controller discovery.
  <sub>✅ AHCI (SATA), NVMe, USB mass storage.</sub>
- Device identification and resource allocation.
  <sub>✅ A driver registry: every driver and the devices it claims, shown by `hw drivers` and the System Monitor; MSI vectors come from a shared pool.</sub>

> Discovering a device is not the same as supporting it. Kovalen lists
> every PCI and USB device in the System Monitor and says which have a
> driver ("needs a driver" for the rest).

## B. CPU and multiprocessor management

- Single-core operation.
  <sub>✅ Tested with 1 CPU in QEMU.</sub>
- SMP support (multiple logical processors).
  <sub>✅ All 12 threads of the Legion's i5-10500H; `TEST_SMP=4` in the tests.</sub>
- CPU topology detection.
  <sub>✅ Cores, hyper-threads and hybrid (P/E) cores are told apart (K108).</sub>
- Per-CPU data structures.
  <sub>✅ Through the GS register (`swapgs`), per-CPU GDT/TSS.</sub>
- Per-CPU scheduling.
  <sub>✅ v0.3: one run queue and lock per CPU.</sub>
- Thread migration and work stealing.
  <sub>✅ v0.3: idle CPUs steal work, plus periodic load balancing.</sub>
- Inter-processor interrupts (IPIs).
  <sub>✅ Wake-ups, TLB shootdowns, panic stop.</sub>
- CPU synchronization.
  <sub>✅ Spinlocks (interrupt-safe), mutexes, wait queues, futexes.</sub>
- TLB shootdowns.
  <sub>✅</sub>
- CPU startup and shutdown.
  <sub>🟡 Startup via Limine's MP protocol. CPUs are never taken offline.</sub>
- CPU affinity.
  <sub>⬜ Not yet (debt K101).</sub>
- Idle CPU handling.
  <sub>✅ in QEMU, the Legion pending: idle CPUs sleep in MWAIT C-states (or `hlt`) and stop their 1 ms tick (tickless idle): the timer is armed for the next real event, at most a second away; see K.</sub>
- CPU frequency and power-state management.
  <sub>✅ in QEMU, the Legion pending: Speed Shift (HWP) and power profiles, see K.</sub>
- Processor hotplugging.
  <sub>➖ Not needed on a laptop.</sub>

## C. Memory management

- Physical memory manager.
  <sub>✅ `src/mm/pmm.c`.</sub>
- Virtual memory manager.
  <sub>✅ `src/mm/vmm.c`, 4-level paging.</sub>
- Kernel heap.
  <sub>✅ Slab heap (`src/mm/kheap.c`) with exact leak checks in the tests.</sub>
- User-space address spaces.
  <sub>✅ One per process, with ASLR.</sub>
- Memory protection.
  <sub>✅ NX, read-only kernel, SMEP/SMAP/UMIP, guard pages, a stack protector.</sub>
- Demand paging.
  <sub>✅ v0.3: a page is given at first touch (`src/mm/fault.c`).</sub>
- Copy-on-write.
  <sub>✅ v0.3, for private mappings.</sub>
- Page-fault handling.
  <sub>✅ Lazy pages, copy-on-write, file pages, and crash reports for real faults.</sub>
- Memory mapping.
  <sub>✅ `SYS_MEMORY` (78): map, unmap, protect, sync, "don't need", fixed addresses.</sub>
- Shared memory.
  <sub>✅ Shared memory objects (`src/proc/shm.c`) and shared mappings.</sub>
- Memory reclamation.
  <sub>🟡 Clean file pages can be dropped; there is no swap, so anonymous memory stays.</sub>
- Memory-mapped files.
  <sub>✅ v0.3, through a page cache; program images are mapped from it too (K90).</sub>
- Swap/pagefile support.
  <sub>⬜ Not planned before v1.</sub>
- Memory pressure management.
  <sub>🟡 Memory is promised at map time (commit accounting), so a program gets an error instead of the system running out later.</sub>
- Out-of-memory handling.
  <sub>🟡 Refused maps and allocation errors; no OOM killer is needed because nothing is over-promised.</sub>
- Memory accounting per process.
  <sub>✅ Shown in the Task Manager and System Monitor.</sub>
- Shared libraries and their mappings.
  <sub>⬜ Programs are linked statically; dynamic linking is planned with the musl work.</sub>
- More comprehensive memory protection tests.
  <sub>✅ Bypass tests, a syscall fuzzer, leak checks in every round. The exit-check stress program (1 GB maps, 8 threads in 2 processes) is still to come.</sub>

## D. Processes, threads and execution

- Process creation and termination.
  <sub>✅</sub>
- Thread creation and termination.
  <sub>✅ `SYS_THREAD` (v0.2): join, detach, thread-local storage.</sub>
- Context switching.
  <sub>✅ With lazy-safe FPU state: the full XSAVE state (x87, SSE, AVX/AVX2, AVX-512 where present; `xsaveopt` when the processor has it) per thread, `fxsave` without XSAVE or with `noxsave`. Programs may use AVX2.</sub>
- Scheduling and priorities.
  <sub>✅ Four priority levels with stride scheduling (none starves); precise sleeps with deadlines.</sub>
- Process isolation.
  <sub>✅ Own address space, own handles, private homes enforced by the kernel.</sub>
- User-mode execution.
  <sub>✅ Ring 3 with `syscall`/`sysret`.</sub>
- System calls.
  <sub>✅ About 80, checked and fuzzed; the table is in PLAN.md.</sub>
- Signals or equivalent asynchronous notifications.
  <sub>✅ v0.3 (`SYS_SIGNAL`): handlers, masks, restart. 🟡 CPU exceptions don't become signals yet (debt K95).</sub>
- Process waiting and exit codes.
  <sub>✅</sub>
- Thread synchronization.
  <sub>✅ Futexes, also between processes in shared memory.</sub>
- IPC (inter-process communication).
  <sub>✅ v0.3 made it a subsystem of its own (wave 1).</sub>

IPC mechanisms:

- Pipes.
  <sub>✅ v0.3 (`SYS_PIPE`).</sub>
- Named pipes.
  <sub>⬜</sub>
- Shared memory.
  <sub>✅</sub>
- Message queues.
  <sub>✅ Message ports (`src/proc/port.c`); the window protocol runs on them.</sub>
- Signals.
  <sub>✅</sub>
- Sockets.
  <sub>🟡 Network sockets (TCP, UDP). No local (Unix-domain) sockets.</sub>
- Events and synchronization objects.
  <sub>✅ Handles you can wait on (several at once, with a timeout).</sub>

## E. Device drivers and hardware abstraction

| Device category | Examples | Kovalen |
|---|---|---|
| Storage | SATA, NVMe, USB storage | ✅ AHCI, NVMe (read-only unless `nvme=rw`), USB mass storage (read-only unless `usbdisk=rw`) |
| Input | USB keyboard, mouse, touchpad | 🟡 PS/2 and USB keyboard and mouse; ⬜ the Legion's touchpad (I2C-HID) |
| Graphics | Framebuffer, GPU | 🟡 Framebuffer only; no GPU driver |
| Network | Ethernet, Wi-Fi | 🟡 e1000, e1000e, RTL8168; Intel Wi-Fi (iwl, AX201) works on the Legion; the drops once seen there were fixed (K170) |
| Audio | HDA, USB audio | 🟡 HD Audio with a mixer; ⬜ USB audio |
| System | ACPI, thermal sensors, battery | ✅ ACPI with AML (ACPICA), battery, AC, lid, power button, the firmware's thermal sensors, CPU temperature, power, clocks, SMBIOS, NVMe health; ➖ fans (the firmware's) |
| Buses | PCIe, USB, I²C, SPI | 🟡 PCIe and USB (no hubs); ⬜ I²C, SPI |
| Other | Bluetooth, cameras, printers | ⬜ none |

A good driver architecture should provide:

- Device enumeration.
  <sub>✅ PCI and USB.</sub>
- Device identification.
  <sub>✅ With names for known vendors and classes.</sub>
- Driver matching.
  <sub>🟡 Each driver scans for its devices at boot and registers what it claims (the driver registry); there is no device tree.</sub>
- Resource allocation.
  <sub>🟡 BARs as the firmware set them; vectors from the pool.</sub>
- Interrupt registration.
  <sub>✅ v0.3: a vector pool, MSI/MSI-X with a proof that it works and a fallback.</sub>
- DMA management.
  <sub>✅ `src/mm/dma.c`, with IOMMU isolation: each device reaches only its own buffers.</sub>
- Device lifecycle management.
  <sub>🟡 USB devices come and go; PCI devices are fixed at boot. No hot-plug of PCI, no driver unloading.</sub>
- Error recovery.
  <sub>🟡 Controller resets and timeouts in AHCI, xHCI and NVMe; a dead device is set aside, never a crash.</sub>
- Driver logging and diagnostics.
  <sub>✅ One clear boot-log line per device; counts per interrupt; the System Monitor.</sub>

Hardware compatibility target: the Legion 5 15IMH6, QEMU q35 and VMware.
<sub>✅ Set in README and PLAN.md; `tests/hw-matrix.sh` boots many configurations, with missing devices too.</sub>

## F. Storage and filesystem management

The four layers:

1. Block-device layer.
   <sub>✅ `src/block/` with a block cache.</sub>
2. Partition manager (GPT and MBR).
   <sub>✅ Reads, creates, deletes and resizes partitions (the `disk` command and the Disks app); FAT32 grows and shrinks, ext4 grows. The boot stick's boot partitions are never changed.</sub>
3. VFS.
   <sub>✅ `src/fs/vfs.c`, with mounts and permissions.</sub>
4. Filesystem implementations.
   <sub>See the table.</sub>

| Filesystem | Priority | Kovalen |
|---|---|---|
| FAT32 | High | ✅ Read and write, format, fsck, grow and shrink; checked against Linux's `mkfs.fat` / `fsck.fat` |
| FAT16 | Medium | ✅ With the FAT driver |
| ISO 9660 | Medium | ➖ Limine reads the ISO; Kovalen itself doesn't need to |
| ext2 | High | 🟡 Read by the ext4 driver (block-mapped files) |
| ext4 | High | ✅ **Kovalen's home file system** (owner's decision). Read: ext4 as `mkfs.ext4` makes it, older ext4, ext2/ext3. Written through its jbd2 journal (crash-safe; replayed at mount), folder indexes (htree) kept, `format --ext4`, `disk grow`, `fsck` (checks only); checked against Linux's `e2fsck` and hundreds of simulated power cuts. `homes setup` puts the homes, accounts and logs on ext4 inside the S8 encryption. ext2/ext3 and rare features stay read-only, with the reason shown |
| NTFS | Later | 🟡 Read-only (compression, sparse files). ➖ Writing is not planned (owner's decision): risky, and its permission model doesn't fit |
| exFAT | Medium | ✅ Read and written (files over 4 GB), repaired by `fsck`; for swapping files with Windows |
| Kovalen's own native file system *(added)* | ➖ | Not planned while ext4 serves |

Features:

- File and directory creation, reading and writing, deletion and renaming.
  <sub>✅ On FAT32, exFAT, ext4 and the RAM file system.</sub>
- Directory traversal.
  <sub>✅</sub>
- File metadata.
  <sub>✅ Owner, permissions, sizes, times (owner and permissions kept in a side store on FAT).</sub>
- File locking.
  <sub>✅ Advisory locks (`SYS_LOCK`): shared and exclusive, whole files or byte ranges, held by an open file as Linux's OFD locks and flock() are (not classic POSIX locks); try, wait with a timeout (Ctrl+C ends it), ask who holds one; deadlocks found; capped per program and in all. On every file system, read-only ones included (shared locks). What musl's `fcntl` locks and SQLite need.</sub>
- Symbolic links.
  <sub>✅ Symbolic and hard links in the RAM file system and on ext4 (read and written); the VFS follows them. FAT has none.</sub>
- Mount and unmount operations.
  <sub>✅ Root-only `mount` / `umount`, the disk manager.</sub>
- Disk caching.
  <sub>✅ Block cache and page cache.</sub>
- Filesystem consistency checking.
  <sub>✅ `fsck` for FAT32 (check, or repair), exFAT (repair) and ext4 (check only; repairs are Linux's `e2fsck`).</sub>
- Crash recovery or journaling for the native writable filesystem.
  <sub>✅ ext4's journal: every change is a transaction, replayed after a crash. FAT writes are ordered so a crash loses as little as possible.</sub>

## G. Security, users and permissions

User management:

- Root/administrator account.
  <sub>✅</sub>
- Normal user accounts.
  <sub>✅</sub>
- Guest or restricted accounts.
  <sub>⬜</sub>
- User IDs (UID).
  <sub>✅</sub>
- Group IDs (GID).
  <sub>🟡 Credentials carry a group; group management is minimal.</sub>
- Authentication.
  <sub>✅ PBKDF2-SHA-256 password hashes, throttled guessing, checked by the account service (`accountk`).</sub>
- Password management.
  <sub>✅ Forced change on first login; `reset-root-password` recovery option.</sub>
- Login and logout.
  <sub>✅</sub>
- Session management.
  <sub>✅ `src/session/`.</sub>

File permissions:

- Read, write, execute; owner, group, others; directory permissions.
  <sub>✅ Unix-style, enforced by the kernel; private homes.</sub>
- Permission inheritance or default ACLs.
  <sub>⬜</sub>

Eventually:

- ACLs.
  <sub>⬜</sub>
- Privilege elevation.
  <sub>🟡 Log in as root; no `sudo`-style elevation for one task.</sub>
- Capabilities.
  <sub>🟡 Handles act as capabilities for kernel objects; no fine-grained privileges for root.</sub>
- Process credentials.
  <sub>✅ `src/proc/cred.c`.</sub>
- Secure credential storage.
  <sub>✅ The account store is root-only and hashed, and with `homes setup` inside the encrypted volume (S8).</sub>
- Sandboxing.
  <sub>⬜</sub>
- Resource limits.
  <sub>⬜</sub>

Kernel hardening and platform security *(added)*:

- Exploit mitigations: SMEP, SMAP, UMIP, NX, ASLR, stack protector, guard pages, read-only kernel.
  <sub>✅ v0.2.</sub>
- IOMMU (VT-d) DMA isolation and interrupt remapping.
  <sub>✅ v0.2 / v0.3; checked on the Legion.</sub>
- A protected security service with an event log.
  <sub>✅ `securityk`, kept safe from root.</sub>
- Execution control (only approved programs run).
  <sub>🟡 Exists; boot option `execpolicy=off` turns it off.</sub>
- Verified boot (Secure Boot with the owner's own key, hash-checked boot files).
  <sub>✅ S9 (v0.3): Microsoft-signed shim → Limine signed with the owner's key → every file checked by its BLAKE2B hash, and again by the kernel; tested in QEMU with tampering cases; boots on the Legion with Secure Boot on (Helium-441). 🟡 Debt K130, K132-K134.</sub>
- Encryption of homes and settings on the stick.
  <sub>✅ S8 in QEMU: `homes setup PARTITION` - AES-256-XTS (AES-NI or software), ext4 inside, a random volume key wrapped by each account's password (PBKDF2-SHA-256, 600 000 rounds) and a recovery key, opened by the login, wiped at shutdown. 🟡 Not yet on the Legion; no TPM sealing (K133); debt K157-K162.</sub>
- Never run foreign (Windows, Linux) programs as they are.
  <sub>✅ A principle in PLAN.md: Linux programs only ever get rebuilt from source.</sub>

> Login and sessions live in user space (`login`, the session manager);
> the kernel enforces identities, permissions and private homes. The
> account store is kept by the account service (`accountk`), which the
> kernel asks through its account channel.

## H. Networking

1. Ethernet driver.
   <sub>✅ e1000, e1000e, RTL8168.</sub>
2. Network interface abstraction.
   <sub>✅ `src/drivers/net/netdev.c`.</sub>
3. ARP.
   <sub>✅</sub>
4. IPv4.
   <sub>✅</sub>
5. ICMP.
   <sub>✅ `ping`.</sub>
6. DHCP.
   <sub>✅ In the network service (`netk`), with the WPA handshake.</sub>
7. UDP.
   <sub>✅</sub>
8. TCP.
   <sub>✅ Tested end to end; `httpd`, `fetch`, `nc`.</sub>
9. DNS.
   <sub>✅ `nslookup`, A and AAAA records.</sub>
10. IPv6.
    <sub>⬜ Planned.</sub>
11. TLS support through a suitable library.
    <sub>⬜ mbedTLS, after musl, so `fetch` and the browser can use https.</sub>

Eventually:

- Wi-Fi.
  <sub>🟡 The Intel AX201 driver and WPA2 (CCMP, 4-way handshake): connects on the Legion and served a phone over Wi-Fi; a drop seen there once (lost beacons, then a firmware assert on leaving) was fixed in v0.3 and not seen again in 20 minutes of load (K170). The driver still polls (K111).</sub>
- Network configuration.
  <sub>✅ `ifconfig`, Settings.</sub>
- Routing.
  <sub>🟡 A default gateway; no routing table beyond that.</sub>
- Firewall.
  <sub>✅ `src/net/firewall.c` and the `firewall` tool.</sub>
- Network interface management.
  <sub>✅</sub>
- VPN support.
  <sub>⬜</sub>

## I. System services and service management

| Service | Responsibility | Kovalen |
|---|---|---|
| Init / service manager | Starts and supervises services | ✅ `initk`, process 1: service files, dependency order, restart limits, start deadlines, critical services to the rescue console, the `service` command, ordered shutdown (`docs/SERVICES.md`) |
| Login manager | Authentication and sessions | ✅ `login` and `sessionk`, a service; the kernel keeps the password check, S10 and private homes |
| Device manager | Device discovery and events | 🟡 The disk manager (`diskman`) for disks; nothing general |
| Network manager | Configures connections | ✅ The network service `netk`: DHCP, the WPA handshake, saved networks |
| Time service | System time | 🟡 RTC and a precise clock; no network time (NTP) |
| Logging service | Collects system logs | ✅ Kernel log kept on the system disk across boots (`log previous`), a tagged line per program (`SYS_LOG`), each service's last lines in `initk`, security events |
| Watchdog service | Monitors health | 🟡 Kernel watchdog done (v0.3 item 7); `initk` supervises every service (crashes, restarts, start deadlines) and `sessionk` the desktop; no health checks of a running service yet |
| Power manager | Sleep, shutdown, power policy | ✅ The kernel's power service: battery warnings and the shutdown at 2 %, the lid and power button, power profiles; shutdown and restart through `initk`. ➖ No sleep, by the owner's decision |
| Filesystem manager | Mounts and monitors file systems | ✅ The disk service `diskk` decides what is mounted where; the kernel's disk manager does the work |

> A kernel watchdog and a user-space watchdog service are not the same
> thing. Kovalen's v0.3 watchdog is the kernel kind: it detects and logs
> (throttling, machine-check errors, stuck CPUs or threads, interrupt
> storms, SSD warnings). `initk` supervises and restarts the services.

- A proper init system / service manager.
  <sub>✅ `initk`, process 1 (Foundation 2; `docs/SERVICES.md`).</sub>
- The kernel provides mechanisms; services provide policy.
  <sub>✅ A rule in PLAN.md (layer rule 7). DHCP and the WPA handshake (`netk`), the account store (`accountk`) and the disk rules (`diskk`) moved out in Foundation 2. 🟡 The shell, `recover` and `image` still run in the kernel (a later move, after the outside review).</sub>

## J. Graphics, input and desktop environment

Graphics:

- Framebuffer support.
  <sub>✅</sub>
- Graphics abstraction.
  <sub>✅ `user/gfx` (surfaces, blending, anti-aliased lines and fonts, images).</sub>
- Fonts and text rendering *(added)*.
  <sub>✅ Inter and JetBrains Mono, pre-drawn with FreeType at build time into one versioned font file (`/res/fonts/fonts.kfp`), mapped from the page cache and shared by every program, checked strictly before use (fuzzed), hash checked at boot; two small built-in fonts when it can't be used. 🟡 No run-time rasteriser: new sizes are drawn on the build machine; no kerning, Latin-1 and symbols only.</sub>
- 2D drawing.
  <sub>✅</sub>
- Window management.
  <sub>✅</sub>
- Window composition.
  <sub>✅ A compositor with frame pacing at the screen's refresh rate (v0.3).</sub>
- Display resolution management.
  <sub>🟡 The resolution the firmware set; it can't be changed without a GPU driver.</sub>
- Multiple monitor support.
  <sub>⬜ Needs a GPU driver.</sub>
- Hardware acceleration.
  <sub>⬜ Later; the framebuffer desktop is the milestone for now.</sub>

Input:

- Keyboard.
  <sub>✅ PS/2 and USB, keyboard layouts.</sub>
- Mouse.
  <sub>✅ PS/2, USB, the VMware/QEMU absolute pointer.</sub>
- Touchpad.
  <sub>⬜ I2C-HID; on the to-do list because the Legion needs a USB mouse today.</sub>
- Touchscreen.
  <sub>➖ The Legion has none.</sub>
- Input event system.
  <sub>✅</sub>

Desktop:

- Window manager.
  <sub>✅ Snapping, Alt+Tab, Super+F, window list.</sub>
- Desktop shell.
  <sub>✅</sub>
- Taskbar or panel.
  <sub>✅ The top panel (Pantheon style).</sub>
- Application launcher.
  <sub>✅</sub>
- Window decorations.
  <sub>✅</sub>
- Desktop settings.
  <sub>✅ The Settings app.</sub>
- Login screen.
  <sub>✅</sub>
- Notifications *(added)*.
  <sub>✅ Toasts, the panel's bell, Do Not Disturb.</sub>
- Accessibility *(added)* (screen reader, high contrast, larger text).
  <sub>🟡 ⬜ Not started.</sub>
- Languages and translations *(added)*.
  <sub>⬜ English only.</sub>

## K. Power management and hardware monitoring

- ACPI support.
  <sub>✅ Tables yes, AML yes: ACPICA 20260930 (vendored unchanged), with Kovalen's OS layer, SCI/GPE and Notify handling, an embedded-controller driver (ECDT or PNP0C09, polled, no burst mode), `_OSI` answered as Linux does, power-off through `\_S5_`. Hard limits on loops and waits; AML errors are logged, never a panic; `acpi=noaml` turns it off. Root's `acpi` command shows the namespace, evaluates a short read-only list of methods and the recent events. No sleep methods are ever run.</sub>
- Battery monitoring.
  <sub>✅ in QEMU and on the Legion (Helium-479: the tray icon, the flyout and `battery` show its Celxpert battery, 52.1 of 60 Wh, 619 cycles; the low-battery warnings not seen there yet). The kernel's power service ("acpi power") reads `_BST` and `_BIX` (or `_BIF`) of every PNP0C0A battery: charge, charging or not, time left, design and full capacity, wear, cycles; mW and mA units, unknown values, a rate of 0. Read again on Notify 0x80/0x81, EC queries and a poll (30 s on battery, 2 min otherwise). Warnings at 10 % and 5 %, a clean shutdown at 2 % (or the firmware's critical level), decided in the kernel, so killing the desktop stops none of it. A tray icon and flyout, the System Monitor's values and Diagnostics row, Settings > Power, the `battery` command.</sub>
- AC adapter detection.
  <sub>✅ in QEMU: `_PSR` of every ACPI0003, read again on its Notify; plugging in cancels the low-battery warnings. On the Legion the charger's events arrive (EC queries _Q37/_Q38, then Notify).</sub>
- CPU frequency scaling.
  <sub>✅ in QEMU, the Legion pending: Intel's Speed Shift (HWP) switched on on every processor (or used as the firmware left it) and its request built from the processor's capabilities and the power profile, plus the energy-performance hint. Exactly three registers may be written (IA32_PM_ENABLE, IA32_HWP_REQUEST, IA32_ENERGY_PERF_BIAS: the owner's approval, December 2026), all through one checked, #GP-safe function; no power limits, voltages, turbo ratios or legacy P-states. The `power` command shows each processor's effective clock; `nohwp` writes nothing.</sub>
- CPU idle states.
  <sub>✅ in QEMU, the Legion pending: MWAIT C-states from the firmware's `_CST` (after telling the processors through `_OSC`/`_PDC`), else CPUID leaf 5, else `hlt`; deep states only where the local APIC timer keeps running (ARAT); a menu governor; every state's use and residency counted (`power`, System Monitor). `idle=halt` for `hlt` only. **Tickless idle** (in QEMU, the Legion pending): an idle processor stops its 1 ms tick and its timer is armed for its next event (its sleepers' deadlines, or once a second), so the governor sees long sleeps and picks deep states; wake-ups from other processors come by IPI, a new profile reaches idle processors at once, time and CPU-time accounting stay exact. In QEMU an idle processor's timer interrupts fell from about 1000 a second to 5-140, its average sleep from 1 ms to 7-150 ms. `nohz=off` keeps the tick; `power` and the System Monitor show each processor's timer interrupts a second and average sleep.</sub>
- Thermal monitoring.
  <sub>✅ CPU package and per-core temperatures (read-only MSRs), throttle flags, NVMe temperatures; the firmware's own sensors - ACPI thermal zones and Intel's INT3403 sensors (the Legion has seven) - read by the kernel every 2 s through `_TMP` (HWINFO_THERMAL: named from `_STR`, since-boot range, impossible values refused). The System Monitor's Thermal page, the `sensors` command, `hw thermal`.</sub>
- Fan management where supported.
  <sub>➖ Not done, by decision: the fans stay under the firmware's control and are never driven. On the Legion the EC runs them alone - no PNP0C0B fan device, no `_FST` - so there is no speed to read without guessing EC registers; Kovalen says "controlled by the firmware" (PLAN.md K105).</sub>
- Sleep/suspend.
  <sub>➖ Not planned (owner's decision, December 2026): a sleeping machine keeps the encryption key in memory; closing the lid shuts down instead.</sub>
- Resume.
  <sub>➖ Not planned, as sleep.</sub>
- Shutdown and reboot.
  <sub>✅ Clean ACPI power-off and restart, writing every disk first.</sub>
- Power profiles.
  <sub>✅ in QEMU: Power saver, Balanced (default) and Performance, chosen in Settings > Power, the battery flyout or `power`; "Use Power saver on battery" (on by default) follows the charger. Saved in desktop.conf and handed to the kernel; programs only choose a profile, never a register.</sub>
- Screen brightness *(added)*.
  <sub>✅ on the Legion (helium-637, hybrid mode): the slider (panel pop-over, Settings > Display) sets the real backlight - the Intel GPU's PWM duty when the firmware left it running, else the display's `_BCM`, else software dimming; never below 5 %; `acpi backlight` says which way is used; System Monitor > Power shows the levels. Left (PLAN.md K198): the dGPU-only mode, restoring the level at log-off, other GPUs.</sub>
- The lid *(added)*.
  <sub>✅ in QEMU: closing it shuts Kovalen down cleanly when it is still closed 2 s after the Notify, by the same path as `shutdown`; Settings > Power can choose "Do nothing" for the person logged in. It never sleeps. Both checked on the Legion (Helium-479), and the power button's dialog.</sub>

> A laptop OS that only works while plugged in isn't finished, so this
> came right after the Foundation stage: ACPICA (step A), the battery, AC
> and lid (step B, checked on the Legion), idle states, Speed Shift,
> power profiles and tickless idle (step C, in QEMU; the Legion's numbers
> pending), then the real backlight (K198: the Intel GPU's own PWM
> register or the firmware's `_BCM`, never an MSR). Fans and thermal
> writes are forbidden, and so are sleep and resume.

## L. System diagnostics and reliability

- Kernel panic handling.
  <sub>✅ Every CPU stops; a report with function names.</sub>
- Crash dumps.
  <sub>🟡 Crash reports (registers, call stack with names, the thread) on screen and in the log; no full memory dump.</sub>
- Persistent logging.
  <sub>✅ The log is kept on the system disk (inside the encrypted volume with `homes setup`); `log previous` shows the last boot's.</sub>
- System event logs.
  <sub>✅ Security events (`securityk`), the watchdog's events, ACPI events (`acpi events`) and `log problems`; the kernel log is kept across reboots.</sub>
- Hardware health reporting.
  <sub>✅ The System Monitor, with a Healthy / Attention / Problem verdict.</sub>
- Memory diagnostics.
  <sub>🟡 `memtest`, and the kernel's own leak checks in the tests.</sub>
- Disk health monitoring where available.
  <sub>✅ NVMe SMART / health in the System Monitor. ⬜ SATA SMART.</sub>
- Process monitoring.
  <sub>✅ The Task Manager.</sub>
- System information like Windows' msinfo32 *(added)*.
  <sub>✅ The System Monitor: Summary, Devices, Drivers, the services, the boot options explained, and a report to save.</sub>
- Resource usage reporting.
  <sub>✅ Task Manager and System Monitor; saved text reports.</sub>
- Service supervision.
  <sub>✅ `initk` supervises every service: crashes, restarts within limits, start deadlines, critical services to the rescue console; `service log` shows a service's last lines.</sub>
- Recovery mode.
  <sub>✅ The rescue entry of every stick opens the rescue console (root's password always): `recover` copies files off a computer that won't start (progress, cancel, verify, resume), `image` copies a dying disk, `fsck`, `crashes`, `config check/reset`, `memtest`, `selftest`, `help recovery`. Development sticks also take recovery boot options.</sub>
- Safe boot mode.
  <sub>🟡 Boot options switch off newer features one by one (`msi=off`, `intremap=off`, `timer=periodic`, `clock=...`).</sub>
- Filesystem checking.
  <sub>✅ `fsck` checks and repairs FAT and exFAT; checks ext4 (repairs are Linux's `e2fsck`).</sub>
- Kernel and service watchdogs.
  <sub>🟡 Kernel watchdog ✅ (v0.3): throttling, corrected machine checks, soft lockups, hung threads, interrupt storms, SSD warnings, hard lockups (a CPU with interrupts off for 10 s, seen by the others); read-only, log only. `initk` watches services. ⬜ No health checks of a running service.</sub>

## M. Testing and quality *(added)*

- Automated kernel tests on every change.
  <sub>✅ 834 KTESTs in QEMU (351 of them again behind the IOMMU), then the stick, Secure Boot, boot policy, recovery, hardware-fault and battery tests: the full `make test` before every push.</sub>
- Fuzzing.
  <sub>✅ A system-call fuzzer, host fuzzers for the parsers (FAT, NTFS, exFAT, ext4, archives, ACPI tables, SMBIOS, USB, the network, Search's index, ...).</sub>
- A hardware matrix.
  <sub>✅ `tests/hw-matrix.sh`: BIOS/UEFI, 1-4 CPUs, missing devices, IOMMU setups.</sub>
- Exact leak checks.
  <sub>✅ Heap objects, pages and threads compared after each round.</sub>
- Tests on the real laptop.
  <sub>🟡 By hand on the Legion after each release (photos of `log problems`, `acpi devices`, `battery`, System Monitor reports); `bench`, `memtest`, `selftest` and `stress` pass there.</sub>
- A stress test for the whole Foundation.
  <sub>✅ `stress` (the v0.3 exit check): passed on the Legion (Helium-358).</sub>

## N. Developer and application environment

- Stable system-call ABI.
  <sub>🟡 Numbered and versioned (PLAN.md), with versioned answers; not frozen yet.</sub>
- User-space runtime.
  <sub>✅ `crt0`, threads, signals, `malloc`.</sub>
- Standard library.
  <sub>🟡 Kovalen's own small one; ⬜ musl is next (step 2 of the agreed order), keeping musl's interface exactly, with threads, clocks, `mmap`, files and sockets real, not stubs.</sub>
- Executable loader.
  <sub>✅ ELF64, static.</sub>
- Dynamic linker.
  <sub>⬜ With musl.</sub>
- Development headers.
  <sub>✅ The SDK headers (`user/include`, `user/gfx`, `user/wm`, `user/look`).</sub>
- Compiler/toolchain.
  <sub>🟡 Programs are built on Linux with GCC; apps outside the system against Kovalen's app SDK (`make app-sdk`, docs/APPS-SDK.md). A C compiler runs on Kovalen itself: TinyCC with musl, the `tcc.kapp` app (Kovalen-apps). ⬜ Rust programs cross-compiled on a PC against Kovalen's musl (after the toolkit), first `wordcraft-cli`.</sub>
- Debugging tools.
  <sub>🟡 Crash reports with names, the serial log; ⬜ no debugger.</sub>
- Basic command-line utilities.
  <sub>✅ The shell with `ls`, `cp`, `mv`, `rm`, `chmod`, `chown`, `mount`, `fsck`, `ping`, `ifconfig`, ...</sub>
- Application packaging format.
  <sub>⬜ Planned: one self-contained folder per app, installed by root, every file hashed and checked before it runs (PLAN.md).</sub>

> Kovalen's API is POSIX-inspired but not POSIX. musl will translate
> POSIX calls into Kovalen's own inside each rebuilt program, never in
> the kernel.

## O. Applications *(added)*

<sub>Later, planning only: a human-AI environment with AI agents as permission-bound user-space programs (docs/AI.md).</sub>

- Everyday apps.
  <sub>✅ Files, Terminal, Notepad, Calculator, Calendar, Paint, Photos, Music, Settings, Task Manager, System Monitor, Disks, Search, Kondensar (zip, tar, gzip archives). Installed apart from Kovalen-apps: the Video Player, the Tiny C Compiler (`tcc`, C programs compiled on Kovalen itself) and ten original games (Snake, Space Invaders, Tetris, Breakout, Kovi's Quest, Chomp, Lights Out, 2048, Tank Fort, Paddle Rally).</sub>
- Desktop search *(added)*.
  <sub>✅ Search: names as you type over a saved index in the person's private home (`~/.search`), refreshed in the background on a schedule, Ctrl+Space from anywhere, a tray icon. Names only, no file contents; no change notifications, so new files show after the next refresh.</sub>
- Media player (video).
  <sub>✅ The Video Player, `video.kapp` (Kovalen-apps): FFmpeg 9.1 and dav1d 1.5.5 built unchanged with musl, decoded on the processor (AVX2), the picture kept in step with the sound, subtitles, seeking, full screen; Files opens videos in it. 1080p is the target; the Legion's numbers are still to take (`avtest --bench`). Hardware decoding needs a GPU driver, far off.</sub>
- Web browser.
  <sub>⬜ Needs musl, TLS and the Foundation.</sub>
- A widget toolkit shared by every app.
  <sub>🟡 `user/look` holds the look; the toolkit, Kovalen UI (docs/TOOLKIT.md; TK0 design agreed, TK1 next), is the next step of the agreed order. Its look is taken from Task Manager, Paint, System Monitor, Disks, Files, Notepad, Music, Calculator, Calendar, Photos, Settings and Search; conflicts between them are decided with the owner.</sub>

## P. Installation and updates *(added)*

- Runs from a USB stick without touching the internal disk.
  <sub>✅ The Windows NVMe is read-only unless `nvme=rw` is given.</sub>
- Installing to a disk.
  <sub>⬜ Not planned yet. ext4, which it needs, is done; the Windows NVMe stays read-only.</sub>
- Installing apps.
  <sub>✅ `install NAME.kapp` (root only, confirmed) puts one self-contained folder per app in `/InstalledApps`, on the boot stick's kept-files partition; the folder's hash goes into root's list in the security store, and the kernel checks it at every start of the app's program, through the very file it runs - a changed or added file and it is refused ("install it again"). Updates and `uninstall` the same way, safe against a power cut; found by `run NAME`, the Start menu and *Install* in Files. Not signed with the owner's key yet (K225).</sub>
- Updating the system.
  <sub>⬜ Today: write a new ISO to the stick.</sub>
- Signed updates.
  <sub>🟡 Every build is signed with the owner's key; no update mechanism yet.</sub>
