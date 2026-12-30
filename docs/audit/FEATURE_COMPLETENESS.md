# Feature completeness against mature implementations

Each component is judged against what a mature implementation of its kind
provides (Linux, the BSDs, XNU, Windows NT for the kernel; the established
apps of each kind for user space), not only against Kovalen's own plans.
For each: its purpose, the capabilities a mature one has, what Kovalen has,
the gaps marked ESSENTIAL or OPTIONAL with their reason and dependencies,
and the maturity class: COMPLETE, FUNCTIONAL BUT INCOMPLETE, PARTIALLY
IMPLEMENTED, FRAGILE, EXPERIMENTAL or PLACEHOLDER. Gaps proposed for work
become K-rows in PLAN.md; the owner chooses what is built.

## 1. src/mm: memory management (28 December 2026)

Purpose: give the kernel and programs memory safely and quickly, keep
files cached, and stay correct when RAM runs out. Judged against Linux,
FreeBSD, XNU and NT. Source: the maturity review (independent of PLAN.md),
checked by the lead.

| Capability of a mature mm | Kovalen | Gap | E/O |
| --- | --- | --- | --- |
| Physical allocator with watermarks, zones, contiguity | bitmap + per-CPU stashes, double-free detection | no watermarks (reserve checked by callers, expensive: MM-5); no DMA32 zone (MM-9); no buddy or free-run index | watermarks E; zone E-low; buddy O |
| Page tables, W^X, NX, PAT, guard pages | complete; W^X refused in both halves | no PCID; per-page range walks (MM-7) | PCID O |
| Demand paging | yes | faults serialised per process, the lock held over disk reads; no fault-around or read-ahead on file faults; no shared zero page | E (fault locking, read-ahead) |
| Copy-on-write | private file mappings | no anonymous CoW (no fork, owner's decision K240) | by design |
| Shared memory | shm objects, coherent shared file maps | allocated and zeroed in full at creation; no resize or seals | lazy shm E-medium; seals O |
| File page cache | per-file hash and LRU, idle caches, wipe on evict | 16 MiB per file and 1/4 of RAM in all; no global aging (accessed bit unread); likely double-cached with the block cache | E |
| Reclaim | direct reclaim of clean cache and pools | no background reclaimer, no aging, no anonymous reclaim | background reclaim E |
| Swap / compressed memory | none | strict commit keeps it correct without | O (compressed memory the useful variant) |
| Huge pages | kernel direct map only | no user or transparent huge pages | O |
| Overcommit policy | strict commit, on-touch and reserve variants | snapshot check by design | complete |
| Out-of-memory handling | kills the biggest same-account program | no priorities (compositor = app); no reaper; process 1 panics (MM-4); page tables not counted (MM-3) | priorities E |
| Per-process limits and accounting | commit cap, region cap, resource groups | no fault counters, no PSS/USS; page tables uncharged (MM-3) | E (observability) |
| ASLR | stack and map base | no PIE (fixed program image), no KASLR | PIE E (security) |
| Memory-pressure signal to programs | none | apps cannot drop caches before the kill | E for a desktop |
| Kernel heap | 7 power-of-two classes, per-CPU, sealed headers | nothing between 1 KiB and a page-plus-guard block; poison checks always on | classes to 8 KiB E (speed) |
| DMA | coherent buffers, IOMMU, audited records | no streaming scatter-gather (NVMe bounces); one global record list | E (I/O speed) |
| Debugging | poison, seals, leak tracking, memtest | no KASAN-like shadow, no race detector | O |
| JIT support | none (no executable user mappings) | browsers and JIT runtimes need a policy-gated dual mapping | O, later |

Maturity classes:
- Physical allocator: FUNCTIONAL BUT INCOMPLETE (correct and hardened; no
  watermarks or zones; statistics misused on the hot path).
- Page tables: COMPLETE for correctness; slow range operations.
- Kernel area (`vmm_alloc`): FUNCTIONAL BUT INCOMPLETE (1 GiB fixed, linear
  search).
- Kernel heap: FUNCTIONAL BUT INCOMPLETE (no mid-size classes).
- Demand paging and faults: FUNCTIONAL BUT INCOMPLETE (serialised, no
  read-ahead), FRAGILE under memory pressure until MM-1 is fixed.
- Shared file mappings: FRAGILE until MM-2 is fixed.
- Page cache: FRAGILE for performance (cliffs at 16 MiB per file).
- Reclaim: PARTIALLY IMPLEMENTED.
- Commit accounting: COMPLETE by design, but page tables escape it (MM-3).
- Out-of-memory handling: FUNCTIONAL BUT INCOMPLETE.
- ASLR: PARTIALLY IMPLEMENTED.
- W^X: COMPLETE.
- DMA: FUNCTIONAL BUT INCOMPLETE.
- Leak checking, memtest: COMPLETE.

More complex than needed: the deferred-free machinery for the kernel area
exists mostly because every heap block over 1 KiB goes through
`vmm_alloc`; slab classes to 8 KiB would remove most of that traffic. Two
caches (block and page) each with its own reclaim, budget and wiping.

## 7. src/proc: processes, threads, handles, ports, signals (29 December 2026)

Purpose: run programs as isolated processes with threads, give them
handles to kernel objects, let them talk (ports, pipes, shared memory)
and be stopped, all behind the permission checks. Judged against Linux,
FreeBSD and NT. Source: the maturity review (independent of PLAN.md),
checked by the lead.

| Capability of a mature process layer | Kovalen | Gap | E/O |
| --- | --- | --- | --- |
| Process creation | spawn (no fork, owner's decision K240), image from the page cache, two-phase thread start | no exec in place, no `#!` (K979) | `#!` E; exec O |
| Pids | 64-bit, never reused (no pid-reuse race) | none | complete |
| Limits | per account and agent counts (K861) | fixed and small: 256 processes, 128 handles, 32 arguments (K977) | E for servers and builds |
| Handles | generation-checked, rights, close callbacks outside the lock | fixed 128-slot table, linear scan (K977) | E |
| Signals | POSIX-like, queues with values, alternate stack, restart | no stop/continue signals, no groups (K979) | E for a shell |
| Job control | one foreground pid per console with a hand-over stack | no process groups or sessions (K979) | E for a POSIX sh |
| IPC | ports (kernel-stamped sender), pipes, shm, futexes | no synchronous call/reply, three copies per message (K978) | E (desktop RPC speed) |
| Accounting | total CPU, private and shared memory, I/O bytes | no user/kernel split, peak RSS, faults, rusage (K979) | E (observability) |
| Crash handling | kernel log report, one "last crash" | no crash record service, no dumps, no debugger (K979) | E |
| Scaling | one global irq-off lock | per-process locks, pid index (K978) | E for 12+ threads |
| AI and people (docs/AI.md 3.1) | agents' calls allow-listed, handles checked at receive, revocation reaches tables and queues; the person's foreground protected (K964); other accounts see names, not arguments (K965) | su's "window in front" (K975) | - |

Maturity class: FUNCTIONAL BUT INCOMPLETE - sound and well checked for a
desktop, with the server and POSIX-shell gaps above.

## 8. src/security, src/session: accounts, logins, the vault, agents, policy (30 December 2026)

Purpose: decide who may log in and what each account, app and agent may
do; keep the homes encrypted; hold the screen while locked. Judged against
Windows (UAC, Hello, BitLocker), macOS (TCC, FileVault) and Linux (PAM,
polkit, LUKS). Source: the maturity review (independent of PLAN.md),
checked by the lead.

| Capability of a mature security layer | Kovalen | Gap | E/O |
| --- | --- | --- | --- |
| Administrators | root and its one password (root dialog, su, sudo) | no groups or admin role, no per-admin record (K995) | E for shared machines and servers |
| Passwords | PBKDF2-SHA256: 600k rounds for the vault, 30k for accounts; per-name waits | 4-character minimum, 30k rounds, no Argon2 (K997) | E |
| Second factor | none | TOTP, FIDO2 (K995) | E for servers |
| Disk encryption | AES-256-XTS homes, 16 slots, a recovery key, setup and release | no TPM, no unattended unlock, no key rotation (K997) | E for servers |
| App permissions | network, microphone, camera per app; trusted program places | files open to every app of the person; per /bin program consent (K998) | E |
| Sessions | one local seat, lock screen, secure screen | no remote login, no idle lock, no session table (K995) | E for servers |
| Audit trail | hash-chained security log, agents' records | stays on the box, bounded ring (K995) | E for servers |
| AI and people (docs/AI.md 3.1) | agents with grants, asks, records and revocation reaching tables and queues; the person's pause is a kernel hold (K980) the agent can't lift or stall (K991); expiry never missed (K981); handles passed at start rechecked (K990); asked folders shown honestly (K988) | per-agent success records optional (K995) | - |
## 9. src/block, src/fs: block layer and file systems (30 December 2026)

| Area | Has | Missing (debt) | Need |
| --- | --- | --- | --- |
| ext4 | read/write, extents, jbd2 journal with replay, csums, inline data, grow, checker; now a system zone (K1002) and a replay that can't change the shape (K1000) | delayed allocation, async commit, fast commit, user xattrs, quotas (K1019) | E |
| FAT12/16/32, exFAT | read/write, power-cut-safe orders (K430, K1008), checkers and repair; the system disk's reserve (K1011) | rights per person on removable volumes (K1016 a); allocation in runs (K1019) | E |
| NTFS | read-only (owner's rule) | writing (on purpose) | O |
| ramfs (/tmp, /dev/shm) | sticky, protected links and regular files (K1014), size limits per account (K1012) | files past 4 GiB (K1019) | complete for a desktop |
| VFS | rights on every call, fail closed (K1005), agents' grants (K1010), write access for running images without a shared limit (K1004), private creation (K1013) | dentry cache, per-volume lock split, FILE_PATH_MAX 256, batched listings (K1017); change notification, fallocate, SEEK_HOLE (K1019) | E for servers and IDEs |
| Block layer | one cache, read-ahead, write-back with retries, direct writes for the crypt layer, the nvme/usbdisk/sata gates | asynchronous queues, per-file read-ahead, dirty limits, TRIM, double caching (K1018) | E |
| AI and people (docs/AI.md 3.1) | agents reach files only through grants; drives' eject/mount are the person's; serials not given to agents; refusals say the rule | change notification so agents and the person see changes as they happen (K1019); snapshots as the strongest undo (K1019) | E |

Maturity class: FUNCTIONAL BUT INCOMPLETE - safe on hostile disks and
power cuts after this round; the speed and server gaps are K1017-K1019.
## 10-12. src/drivers, src/net, src/input (30 December 2026)

Graded by the eight fresh reviews of audits 10-12 (97 features in all);
the lead checked the grades that rest on findings. Classes: C complete,
FI functional but incomplete, P partially implemented, F fragile, E
experimental, X placeholder or absent.

| Area | Complete | Not complete, and what finishing takes | Debt |
| --- | --- | --- | --- |
| NVMe | identify (fuzzed), orderly shutdown | FI: I/O at queue depth 1 through a bounce buffer, one I/O queue; no admin revive after "dead"; APST unmeasured. F: health query (K1049) | K1049, K1073 |
| AHCI | identify, shutdown when the disk answers | FI: slot 0, no NCQ, no MSI. F: error recovery without a gone state (K1051). X: hot-plug (not refused with a message either) | K1051, K1073 |
| xHCI and USB | bring-up, reset, restart; HID; UVC parsing; camera layer | FI: root ports only (no hubs: docks don't work), mass storage without UAS, UVC streaming. F: endpoint recovery (data toggle, K1069 a) | K1069, K1073 |
| Network cards | netdev core (restart limit, TX watchdog) | FI: e1000 and RTL8168 without interrupt moderation, offloads or MSI-X, a copy per frame; the Legion's RTL8168 receive/send paths never run in QEMU; old Realtek DMA (K1057) | K1057, K1073 |
| Wi-Fi (iwl) | the WPA2 handshakes (KRACK and replay defences in netk and the kernel) | FI: a/b/g only, one queue, software CCMP, RF-kill only logged, no stalled-TX restart (K1058). X: WPA3, PMF, 802.1X (refused cleanly). F: Wi-Fi system calls' privacy (K1064), deauth verdict (K1065) | K1058, K1064, K1065, K1074 |
| Audio (HD Audio) | codec parsing, mixer and playback, capture, resampler, microphone permissions | FI: controller (20 ms verb limit, polled every 5 ms, no D3 or jack events), NHLT parser without a fuzzer; no HDMI audio (on purpose) | K1070, K1073 |
| ACPI | table reading, AML memory guard, EC, S5 power-off, SMBIOS | F: the OS layer's locks (K1053), GPE storm protection (K1054). P: AML port and PCI access (K1056, no ECAM), SCI only through the 8259. FI: reset (K1052), notify ring shared with the power button | K1052-K1056, K1073 |
| PCI, MSI, IOMMU | MSI/MSI-X for today's drivers, DMAR parsing, fault handling and quarantine | FI: CF8 only (no ECAM, so no ASPM, AER or extended config), no rescan or hot-plug; VT-d display exemption too broad (K1055), drivers not told of a stop (K1050) | K1050, K1055, K1073 |
| Clocks and watchdogs | clock switching, tickless idle, backlight (Comet Lake) | F: HPET NMI watchdog (K1049, K1052, K1069 b). FI: RTC (no UTC setting), machine-check banks never cleared (owner's rule). P: serial (output only, COM1) | K1049, K1052, K1069, K1075 |
| Network stack | Ethernet glue, IPv4 receive and martian filter, TCP state machine with RFC 5961/6528/7323, SYN cookies, UDP bounds, loopback, the off switch, netlog | F: socket limits under connection churn and TIME_WAIT (K1059-K1061). FI: routing (no table, one MTU), path MTU, reassembly budget, ARP (K1063), global IP-ID (K1062), firewall strict mode for non-apps, agents' incoming judged at accept. P: address change handling (connections not ended); performance features (no SACK, ECN, modern congestion control, auto-tuning). Missing: IPv6, multicast, mDNS | K1059-K1063, K1071, K1074 |
| Input | event queues and overflow, SYS_INPUT_STATE gating, key repeat, VMware pointer | FI: input ownership (K1072 chord release), PS/2 (stuck for good), layouts (five, no Compose, no IME), the console's VT parser and translation. F: key state with two keyboards; console reads by background jobs (K1066) | K1066, K1072, K1075 |
| Kernel console | scrollback ring and keys, pointer drawing | F: the console lock's latency (K1067). Missing: serial console input (no login over serial, no serial way to pause agents) | K1067, K1075 |
| AI and people (docs/AI.md 3.1) | the microphone and camera as a model (permission per subject, revoke, indicator); Ctrl+Alt+Pause unblockable; agents' network grants and explained firewall refusals; machine-readable input owner | device states (present, degraded, dead, which gate and why) not exported; a refused write says -EROFS without the rule; camera/microphone subjects are programs, not agents; Wi-Fi connect/forget and writable USB disks not behind grants with the person's yes; a future agent input device must never count as the secure chords | K1073-K1075 |

Not reviewed in depth (so not graded): src/drivers/power/, driver_list.c
and platform_bench.c (skimmed); src/net firewall_conf.c, fwguard.c,
arppin.c and wpa_crypto.c (read only where another file called them).
They stay on the checklist for the follow-up round.
