# Kovalen system audit: the master record

What this is: the overall assessment of Kovalen from the full engineering
audit the owner started on 28 December 2026. It holds the map of the code,
the order the folders are audited in, the checklist of what has been read,
each folder's verdict, and the cross-cutting weaknesses. The detail lives in
the five files beside it:

| File | Holds |
| --- | --- |
| BUGS_AND_RISKS.md | every finding, with its evidence, severity, verdict and status |
| PERFORMANCE.md | measured costs, before/after numbers, optimisation work |
| FEATURE_COMPLETENESS.md | each component against a mature implementation of its kind |
| ROADMAP.md | the order of the audit's follow-up work, by dependency |
| CHANGELOG.md | every change made by the audit, with its tests |

The debt register stays PLAN.md section 4: a finding that is not fixed on
the spot becomes a K-row there, and these files point to it. The project's
own ROADMAP.md and PLAN.md remain the record of the project; this folder is
the audit's.

## How a folder is audited

1. Read by the lead (the main session), in full.
2. Four independent reviews by fresh agents that have not seen PLAN.md or
   docs/: correctness and memory safety; concurrency and interrupts;
   security and hostile input; maturity against mature systems plus
   performance.
   Every reviewer's brief carries the owner's whole audit command and its
   additional requirement, word for word (OWNER_AUDIT_COMMAND.md; owner, 30
   December 2026): feature maturity per feature (COMPLETE ... PLACEHOLDER)
   judged on invalid input, exhaustion, concurrency, failures, cleanup and
   tests; each finding with subsystem, functions, consequences,
   dependencies and verification; power and idle cost on the Legion;
   architecture; missing capabilities against mature implementations;
   human-AI readiness; performance baselines. Not a quick bug hunt.
3. Every claim checked against the code. Verdicts: **confirmed**, **true but
   harmless**, **already fixed**, **wrong**. Unconfirmed ideas stay marked as
   hypotheses.
   Each folder is also read for a server (owner, 28 December 2026; K869):
   what it needs to run with no desktop, unattended, administered from
   afar - headless start, serial console, restarts, logs, limits.
4. The owner reviews the confirmed findings and chooses what is fixed now.
5. Each fix gets a test that fails without it; speed work is measured before
   and after (`make bench`, `tools/bench_ab.sh`).
6. Tests on QEMU are reported as QEMU; hardware behaviour stays open until
   the owner checks it on the Legion.

## The map (28 December 2026, Development d790b6d)

Lines are C, headers and assembly, tests included.

| Tree | Files | Lines | What it is |
| --- | ---: | ---: | --- |
| src/ | 1 129 | 457 000 | the kernel |
| user/ | 720 | 347 000 | musl port, kui, window manager, desktop, apps, commands, Rust and C# |
| tools/ | 81 | 18 000 | build and test tools, signing, benchmarks |
| tests/ | 37 | 25 000 | host tests and end-to-end scripts |

The kernel, by folder:

| Folder | Files | Lines | Depends on |
| --- | ---: | ---: | --- |
| mm | 36 | 14 200 | arch, sync, lib |
| sync | 14 | 3 171 | arch, sched |
| sched | 20 | 7 162 | arch, sync, mm |
| arch | 49 | 9 621 | lib |
| boot (+ kernel.c) | 25 | 7 703 | everything it starts |
| lib | 80 | 14 883 | none |
| abi | 29 | 11 366 | proc, mm, security |
| proc | 146 | 43 654 | mm, sched, fs, security |
| security | 24 | 16 959 | fs, lib |
| session | 25 | 12 491 | security, proc |
| block | 15 | 11 526 | drivers, mm |
| fs | 70 | 49 534 | block, mm, security |
| drivers | 368 | 180 818 | arch, mm, sync, block, net |
| net | 48 | 32 188 | drivers, mm, security |
| input | 11 | 4 847 | drivers |
| shell | 61 | 15 787 | proc, fs (now the rescue console) |
| test | 9 | 2 101 | the KTEST runner |

## The order (owner: lowest kernel layers first)

The checklist. A folder is ticked only when all four reviews and the lead's
read are done and its findings have verdicts.

- [x] 1. src/mm
- [x] 2. src/sync, src/sched
- [x] 3. src/arch
- [x] 4. src/boot, src/kernel.c
- [x] 5. src/lib
- [x] 6. src/abi
- [x] 7. src/proc
- [x] 8. src/security, src/session
- [x] 9. src/block, src/fs
- [x] 10. src/drivers (in four parts: storage and USB; network, Wi-Fi and audio; ACPI, PCI, IOMMU and power; display and input)
- [x] 11. src/net
- [x] 12. src/input
- [x] 13. src/shell, src/test
- [x] 14. user/musl, user/lib, user/rust, user/csharp, user/include, user/user.ld (the language platforms, ~85 000 lines)
- [x] 15. user/kui, user/wm, user/look, user/gfx and user/programs/desktop (toolkit and desktop, ~70 000)
- [x] 16. the services and the shell: user/programs initk, accountk, sessionk, netk, diskk, portalk, transferk, keepfiles, login, kosh; user/commands, user/transfer, user/fileops (~50 000)
- [x] 17. the system apps: user/programs settings, taskmgr, sysmon, search, terminal, disks, transfers, vkeyboard, magnifier, snip (~85 000)
- [ ] 18. the everyday apps, part 1: user/programs files, notepad, paint, imgview, kondensar, kondensar-app (~60 000)
- [ ] 19. the everyday apps, part 2: user/programs music, calc, calendar, recorder, cameraapp, avxtest and the test programs in user/programs/*.c (~70 000)
- [ ] 20. tools/, tests/, the build system

The whole of `user/` is covered (owner, 30 December 2026: "I like to be
thorough"); user/programs (about 249 000 lines) is split by kind so each
round's four reviewers can read their part in full.

## Verdicts by folder

(filled in as each folder is finished; folders 1-5 are in BUGS_AND_RISKS.md
and PLAN.md's K-rows of their audits)

- **6. src/abi** (29 December 2026, K888/K889): four fresh reviews, round 1
  fixed and reviewed again (agents' hard links, a file parked in a port
  past a revocation, hidden home names in FAT listings, a terminal's lost
  keys, ops and flags cut to 32 bits, the app interface checker's gaps);
  the rest in K888's open items. FUNCTIONAL BUT INCOMPLETE: the contract
  is frozen and checked (v1.lock .. v1.3.lock, abiprobe, old binaries).
- **14. user/musl, user/lib, user/rust, user/csharp, user/include,
  user/user.ld** (31 December 2026, K1230-K1263): five fresh reviews
  (musl and sockets; the user libraries; the language platforms; across
  them; a second library pass) and a fresh review of the fixes, every
  claim checked against the code. Confirmed and fixed with tests, each
  mutation-checked: the settings library following links at its files
  and temporaries, musl's socket and signal gaps (r1 M1-M9: execve
  closing close-on-exec descriptors, limits refused when they can't be
  kept, select/sendmsg/signal races), the hosts file's limits, Kondensar's
  archive modes (K1250), the held file's rights (F1), the timer helper's
  canary, the C# GC range per machine; the app interface additions frozen
  as v1.7 (K1251, 687 entries). The owner decided: the video player's
  legacy decoders go (K1164, in Kovalen-apps), shared libraries are their
  own stage after K1160 (K1162). The rest are debt rows K1231-K1263 and
  K1300-K1303. FUNCTIONAL BUT INCOMPLETE: programs link statically and
  load at a fixed address until K1162.
- **15. user/kui, user/wm, user/look, user/gfx, user/programs/desktop**
  (31 December 2026, K1340-K1364, K1390, K1400; BUGS_AND_RISKS.md section
  15): four fresh reviews (kui; wm and gfx; the desktop; across them), 55
  findings, all checked against the code. Confirmed and fixed with tests,
  each mutation-checked: kui F1-F12 (a password box without a name gave
  its text to the meaning tree; undo mixed an agent's typing with the
  person's; a quadratic click), the desktop's trust boundary (WM_LOCK from
  any program, agents' requests unchecked, no reserved client places,
  programs closing system windows, unsafe titles, dropped release events),
  and pictures and the main loop (a 5.7 KB JPEG asking 3.1 GB, a null
  write past 16384 pixels, the wallpaper and settings saves on the main
  thread, idle wake-ups 24 -> 10 in 10 s); the island redraw rects (K1390,
  found by the owner on the Legion). The high r3 F1 (no trusted path for
  the root password) is decided by the owner: the prompt moves to the
  secure screen (K1400, in progress). r3 F2 (shutdown asking about unsaved
  work) and r4 X1 (apps surviving a desktop restart) are their own steps.
  The rest are debt rows K1341-K1344, K1350-K1353, K1360-K1364.
  FUNCTIONAL BUT INCOMPLETE until K1400 lands.
- **16. the services and the shell: initk, accountk, sessionk, netk,
  diskk, portalk, transferk, keepfiles, login, kosh, user/commands,
  user/transfer, user/fileops** (31 December 2026 - 1 January 2027,
  K1430-K1459, K1530; BUGS_AND_RISKS.md section 16): four fresh reviews
  (the core services; the trust surfaces; Transfers; kosh and the
  commands), 3 high, 20 medium and about 40 low findings, all checked
  against the code, then a fresh review of the fixes (1 medium, 5 low,
  all confirmed and fixed or written down). Confirmed and fixed with
  tests, each mutation-checked: one oversized message wedging process 1
  (r1 H1), AltGr unusable on the login and secure screens (r2 R2-1),
  `mv` across volumes deleting the destination when the source stayed
  (r4 H1); agents acting with the person's rights through initk, the
  desktop's out-of-memory kill ending the session, per-serial disk rules
  widening [all], PBKDF2 at 30 000 rounds (now 200 000, upgraded at
  login, 8 characters and a deny list for new passwords), no watchdog or
  service limits (now `watchdog`, memory/processes/files/CPU limits with
  END ON LIMIT), private files made world-readable by copies, delete and
  paused jobs stuck for ever, agents filling transferk or seeing every
  job, swallowed write errors, `mkdir -p`, invalid JSON, the recovery key
  on serial. The rest are debt rows (K1433-K1459 open parts, K1529,
  K1531, K1532, K1540). FUNCTIONAL BUT INCOMPLETE: services have limits
  but none is set until measured on the Legion (K1529); a reply to a
  port a request carries is still sent as process 1 (K1532).
- **17. the system apps: settings, taskmgr, sysmon, search, terminal,
  disks, transfers, vkeyboard, magnifier, snip** (1 January 2027,
  K1601-K1706; BUGS_AND_RISKS.md section 17): four fresh reviews (Settings;
  Task Manager; System Monitor; the tools), then two fresh reviews of the
  fixes (review17r, review17r2). 91 rows, 60 fixed with tests (each
  mutation-checked), 31 written down. The ones that mattered: the Magnifier
  unable to turn back on, terminal pastes cut at 1 KB and not treated as
  hostile, Search letting an agent choose what to list, Task Manager acting
  on an agent's queued text, Transfers' buttons not bound to their job, the
  kernel's `.search` rule beaten by a FAT 8.3 alias (K1691), and from the
  fix reviews an agent's program taking its parent's redirected handles
  through AGENT_SPAWN (K1704), handle checks judging a moved file at its old
  path (K1705) and a second name for a private file (K1706). In the same
  round the owner's outside reviews of the kernel folders: BLOCK-01 (an
  encrypted volume's close ignored a refused flush, K1747), the boot
  worker run inline when no thread could be made (K1763), MM-01 (compressed
  handles' 8-bit generation wrapping, K1771) and SYNC-01 (a ticket drawn
  before interrupts went off, K1791) fixed; the rest written down
  (K1740-K1794). FUNCTIONAL BUT INCOMPLETE: kui's meaning tree doesn't know
  who reads it (K1700).
- **7. src/proc** (29 December 2026, K960-K979; BUGS_AND_RISKS.md section
  7): four fresh reviews, 39 claims (23 once duplicates are merged), all
  checked against the code: 15 confirmed and fixed with tests (one
  critical: an agent could panic the machine and wedge every revocation
  through a leaked lock, K960), 5 true and written down as debt (K975,
  K976 and the maturity rows K977-K979), 3 true but harmless or intended,
  none wrong. FUNCTIONAL BUT INCOMPLETE: sound for a desktop; servers and a
  POSIX shell need K977-K979.
- **8. src/security, src/session** (30 December 2026, K980-K999;
  BUGS_AND_RISKS.md section 8): four fresh reviews, 50 claims (33 once
  duplicates are merged), all checked against the code: 17 confirmed and
  fixed with tests (one high: an agent's programs resumed each other
  through SCHED_RESUME, so the person's pause and stop key did not hold,
  K980), 1 already fixed (K960), 10 true and written down as debt
  (K995-K999, with the server's needs), 4 true but harmless, 1 wrong.
  FUNCTIONAL BUT INCOMPLETE: sound for one person's desktop; shared
  machines and servers need K995 and K997.
- **9. src/block, src/fs** (30 December 2026, K1000-K1019; BUGS_AND_RISKS.md
  section 9): four fresh reviews, 41 claims (39 once duplicates are merged),
  all checked against the code: 22 confirmed and fixed with tests (two
  high: a journal replay or an inode's attributes overflowing the heap
  from a hostile stick, K1000/K1001; one high denial of service: the
  machine-wide 256-entry write-access table, K1004), 18 true and written
  down as debt (K1016-K1019, the maturity rows), 1 true but not reachable
  (K1016 d), none wrong. FUNCTIONAL BUT INCOMPLETE: safe on hostile disks
  and power cuts; speed and server features are K1017-K1019.
- **10-12. src/drivers, src/net, src/input** (30 December 2026, K1049-K1078;
  BUGS_AND_RISKS.md section 10-12): eight fresh reviews (storage and USB;
  network cards, Wi-Fi and audio; ACPI, PCI, IOMMU and power; input and
  console; network correctness; network security; driver concurrency;
  hostile devices), each covering the owner's full request (maturity per
  feature, power and idle, architecture, missing capabilities, human-AI
  readiness, baselines). All claims checked against the code: 2 high and
  17 medium confirmed and fixed with tests that fail without them (the
  high ones: an NVMe health query in the watchdog round could make the
  HPET NMI watchdog reset the machine, K1049; ACPICA's own locks cut after
  30 s, letting two threads into the interpreter, K1053); 3 plausible and
  written down for hardware to decide (K1069); the lows true and written
  down (K1070-K1072); 1 wrong (the UVC overflow, withdrawn by its
  reviewer). A fresh review of the fixes found 9 more (2 medium: AML's
  partial PCI writes clearing status bits, root's socket reserve
  bypassable; 7 low): 8 confirmed and fixed with tests, 1 in part (an
  AHCI port's loss does not fail the whole driver). No device, radio,
  packet or picture can corrupt memory, hang the kernel or get past a
  permission. FUNCTIONAL BUT INCOMPLETE (K1073-K1075): sound for this
  laptop; docks, IPv6, WPA3/PMF and server load are missing.

## Cross-cutting weaknesses

(filled in as patterns show across folders)
