# Working on Kovalen with Claude

Read this first in every new session. It holds the working agreement with
the owner and where the project stands. The project's own record is
`PLAN.md` (every step and every debt item, K-numbers), `README.md` and
`docs/`. Read those before changing anything they cover.

## The project

Kovalen is not a learning project any more (owner, 15 December 2026): it
is meant to become a full operating system for the future, built for a
partnership between people and AI. It is an x86-64 operating system
written from scratch: its own kernel,
services (initk, securityk, sessionk, netk, accountk, diskk), desktop and
apps, Secure Boot signed release sticks. The target machine is the owner's
**Lenovo Legion 5 15IMH6** (Secure Boot on). Apps built outside this repo
live in **Kovalen-apps** (`Eliquin/Kovalen-apps`), built against this repo's
app SDK (`make app-sdk`, `docs/APPS-SDK.md`) and installed as `.kapp` files.

## The quality bar (non-negotiable)

The owner set this bar from the start, and it does not drop in a new
session: **professional, production-quality work only.** Kovalen is
becoming a full operating system on real hardware, not a demo. The written
rules are ROADMAP.md "Quality rules" and PLAN.md section 6 ("Definition of
done"). In practice:

- **No stubs, no demo code, no placeholders, no "TODO later" paths.** A
  feature is either complete, error cases included, or it is left out on
  purpose and refused cleanly with a clear message. Anything left for later
  is written down as a debt row in PLAN.md (K-number), never hidden in code.
- **Every error is handled.** Every call that can fail is checked. Input
  from a disk, a device, the network, a file or a user program is hostile:
  check its bounds and sizes, set limits, add time-outs. It must never crash
  the kernel or a service. Assertions guard internal assumptions and fail
  loudly.
- **Crash-resilient.** A save survives a power cut (docs/SAFE_SAVING.md).
  A service can be killed and restarted (initk). A faulting device is shut
  off cleanly, and the rest keeps running. Fault-injection tests prove it.
- **Fast by design.** Choose data structures for their real cost. Don't
  copy where a mapping or a shared buffer will do, and don't add
  per-frame or per-packet work that isn't needed. Measure before and after
  (the repo has benchmarks, a profiler and `muslframes`), and never trade
  correctness for speed.
- **Tested like it matters.** New kernel or driver code gets KTESTs. Code
  that reads outside data gets a fuzzer. Apps get a `--selftest`, plus
  golden images for anything visual. Host checks build with
  `-Wall -Wextra -Werror` and ASan/UBSan. `make test` passes, twice for
  layer 0/1 changes. Nothing is "done" on QEMU alone when the hardware
  matters: the owner checks it on the Legion.
- **Reuse well-made libraries.** Above the OS's own layers, port a
  maintained library with a fitting licence instead of writing it again
  (PLAN.md section 7: MIT/BSD/ISC/zlib/Apache, fetched by SHA-256, never
  GPL in what ships, maintained with advisories for anything security-
  critical; owner, 15 December 2026).
- **Security first.** Read PLAN.md section 5 (the threat model). Least
  privilege, W^X, no new kernel attack surface without a reason, and
  permission checks on every system call. Never weaken a gate to make
  something work.
- **Explained.** Every file starts with what it does and why; tricky lines
  get comments. Docs, PLAN.md and ROADMAP.md change in the same commit as
  the code.
- **Honest reporting.** Say what was tested and what wasn't. Report a
  failing test with its output. Never claim something works without
  having run it.
- **Two independent eyes per folder** (owner, 16 December 2026). Each
  folder's review uses the owner's outside review AND an independent
  review by a fresh agent that hasn't seen our plan (always for
  security-sensitive or concurrency-heavy code; for the rest, our own
  careful read may do - say which). Every claim from either is checked
  against the code before anything changes, with a plain verdict: true,
  true but harmless, already fixed, or wrong (reviews are right most of
  the time, but about 1-2 points in 6-8 were wrong or stale). Every
  confirmed fix gets a test that would have caught it. When an outside
  review would help and none was given, ask the owner for one.
- **Mature apps, not ports** (owner, 23 December 2026). Moving an app
  to kui also matures it: fix bugs and poor code, optimise, and add the
  features and code quality of the matching modern Windows 11 app, as far
  as Kovalen can honestly provide them (what it can't becomes a debt row,
  never a fake). Each app is built with the AI integration in mind
  (docs/AI.md 3.1): named controls, honest machine-readable state, the
  person in control of anything destructive. Enterprise level, built for
  production.
- **Review before merging.** For larger work, review the diff for
  correctness bugs before it goes to `Development` (the `/code-review`
  and `/security-review` skills help). Fix what the review finds.

## The standard for all work: a home for people and AI

Kovalen is meant as a partnership between people and AI (the name comes
from the covalent bond). The owner made docs/AI.md section 3.1 the
standard for every change, not only AI work: honest machine-readable
state, clear refusals that say which rule decided, stable documented
contracts, narrow explicit permissions, undo and recovery, and the person
always able to see, limit, pause and stop what an agent does. When a
folder is reviewed (G1-G12) or a feature is planned, include what it
needs for this, and say so in the plan.

## What to read, and the knowledge this project needs

In the repo, in this order: `README.md` (reading order of the code),
`PLAN.md` (layers, contracts, stages, debt, security, sections 6-7),
`docs/SERVICES.md`, `docs/MUSL.md`, `docs/APPS-SDK.md`, `docs/TOOLKIT.md`,
`docs/SAFE_SAVING.md`, `docs/SECURE_BOOT.md`, `WIFI_TESTING.md`. Before
writing new code, read the code it sits next to and follow its style.

Outside references, used as the source of truth rather than memory:
- Intel SDM (x86-64, paging, APIC, MSRs, XSAVE); Intel's Comet Lake
  graphics PRMs (the backlight, the display).
- The ACPI and UEFI specifications; ACPICA's documentation.
- The NVMe, xHCI and USB mass storage, AHCI and PCI Express specs; Intel
  HD Audio; IEEE 802.11 and the iwlwifi firmware interface.
- The RFCs for TCP/IP, DHCP, DNS and WPA2 (802.11i).
- The ext4, exFAT, FAT and NTFS on-disk format documents.
- musl's source and its manual, for the C library contract.
- For the toolkit: the design notes of retained, declarative UI toolkits
  (Elm's model-view-update, SwiftUI, Flutter's element tree, React's
  reconciliation), the WAI-ARIA roles for accessibility, and Kovalen's
  own `user/look` and today's apps (the reference look).
- Linux and BSD source may be read to understand hardware behaviour,
  **never copied**: Kovalen is MIT, and no GPL code goes in (PLAN.md
  section 7). Credit what was learned in comments ("Linux does X in
  file Y; we do the same because ...").

The skills this needs: systems programming in C (freestanding kernel and
user space), x86-64, concurrency and SMP, drivers, file systems,
networking, security engineering, graphics and UI architecture, test
engineering (fuzzing, fault injection, golden images), and the
discipline to measure performance. When unsure, look it up in the spec
or the code. Don't guess.

## Next phase: the toolkit (Kovalen UI, `kui`)

The design is agreed (TK0 done). **Read `docs/TOOLKIT.md` in full before
starting**, especially section 11 (the plan) and section 12 (the owner's
answers). The steps are listed in `PLAN.md` under "The toolkit (TK0-TK10)".
In short:

- Declarative (state, view, update) on a retained element tree, with a diff
  by id; a plain C interface kept stable and bindable from Lua, C# and Rust.
  The look comes from one theme of named tokens. The system owns Open/Save,
  password fields and root prompts. Keyboard use, scaling and an
  accessibility tree are there from the first version. Closes K15.
- Owner's answers: the name is Kovalen UI (`kui`). It is a static library
  until TK8 (API 1.0), then a shared system library. The light theme comes
  in TK2, next to the dark one. The toolkit comes before the Rust step.
- Owner's requirements: **keep today's look**. Task Manager, Paint, System
  Monitor, Disks, Files, Notepad, Music, Calculator, Calendar, Photos,
  Settings and Search are the reference, and their golden images come
  first (TK1, section 6a). **Where these apps conflict, or anything about
  the look or the toolkit is open, ask the owner and decide together.**
  Show the options, side by side as images where that helps. Don't
  choose alone. **Developers can
  restyle everything** (app themes, style classes, per-element properties,
  templates, custom painters; section 6b). Keep the door open for a
  Visual-Studio-like Kovalen IDE later (section 6c: catalogue, layout
  files, inspector).
- Order: TK1-TK4 are one stage (core, first elements and styling, the C
  API, catalogue and layout files, then Calculator, Calendar and Disks
  moved over). TK5-TK7 are the next stage (file chooser and root dialog,
  Lua binding, every app moved). TK8-TK10 come after (API 1.0 and SDK,
  accessibility, C#).
- Each stage ends with the owner booting the ISO on the Legion and
  reporting. A stage is not finished on QEMU alone.

## Repositories and branches

- **Kovalen**: `Eliquin/Kovalen`. Work goes to `wip/...` branches and
  reaches **`Development`** only after a combined full `make test` passes.
  The owner may waive the full test for a small change, as they did for
  K353; only they decide that.
- Never push to the `learnos` remote (`Eliquin/learnos`).
- **Kovalen-apps**: its default branch is `Development`. Push with
  `git -c push.negotiate=true push origin BRANCH`. Fetch Development
  explicitly: `git fetch origin Development:refs/remotes/origin/Development`.
  The `kovalen` submodule points at the Kovalen commit the apps build
  against. `external/` is ignored and holds fetched tarballs.
- `limine`, `shim`, `external` and `firmware` are fetched or linked, never
  committed. The sources of musl, libc-test, Lua, zlib, SQLite, TinyCC,
  FFmpeg and dav1d are never committed either; fetch scripts check them by
  SHA-256.
- **The kernel version** is the first line of `kernel-version.txt`
  (PLAN.md "Versioning"). Every commit into `Development` raises its
  number by 1, in that commit (for a merge, in the merge commit). The
  element changes only when the owner says so: the old line moves down,
  the new generation goes on top. The commit hash rules stay as they are.
- No ISOs, firmware, large binaries or keys in git. ISOs and `.kapp` files
  go to the owner as files. Keep only `kovalen-release.iso` and delete
  older ISOs. **ISOs are sent compressed** (owner, 26 December 2026: it
  saves their download): `xz -T0 -9 -k kovalen-release.iso` gives
  `kovalen-release.iso.xz` (57 MB -> about 10 MB); send the `.xz` with
  the SHA-256 of both files. The owner unpacks it (7-Zip) or writes it
  with a tool that reads `.xz` itself.
- **The Secure Boot signing key** (`kovalen-mok.key` / `.crt`) belongs to
  the owner. Never commit it, print it or paste it in chat. If a session
  doesn't have it, ask the owner. Release build:
  `make release KOVALEN_SIGNING_KEY=... KOVALEN_SIGNING_CERT=...`.

## Rules for running things

- Every QEMU run goes under `flock /tmp/kovalen-qemu.lock`, one at a time.
- Tests: `make test` (the full routine, about an hour);
  `make test-one KTEST=name` for one kernel test; `make host-tests`.
  `[FAILED] Wi-Fi` lines in the log are expected fault injection.
- In Kovalen-apps: `make APP`, `make test-APP`; `make test-tcc` also runs
  the kernel test `tcc_installed_as_an_app_compiles_c_on_kovalen`.
- No `rm -rf` (use `find ... -delete`). Don't grep the whole tree (narrow
  the paths). No foreground `sleep`.
- **Never write to NVMe media.** Never weaken the `nvme=rw` / `usbdisk=rw`
  / `sata=rw` gates (SATA gated in G6). NTFS stays read-only.
- Power and platform MSR writes only to 0x770, 0x774 and 0x1B0. The
  architectural timer and interrupt-controller MSRs the kernel already
  writes (TSC deadline 0x6E0, x2APIC 0x800-0x8FF) are allowed (owner, 15
  December 2026). Also allowed (owner, 29 December 2026, K870/K871):
  IA32_PAT 0x277 (cache types, once at boot), IA32_TSC_ADJUST 0x3B (the
  CPUs' time counters kept in step), the architectural CPU set-up (EFER,
  STAR, LSTAR, FMASK, FS/GS/KERNEL_GS base), and the speculation controls
  SPEC_CTRL 0x48 and PRED_CMD 0x49 (with their cost measured); no others
  (no performance counters). Reading an MSR is not covered by this rule.
  Service names end in `k`. No Linux ABI in the kernel.
- If a permission check refuses something, ask the owner. Don't route
  around it.

## Working with the owner

- The owner is often short of tokens. Work directly, use few agents, keep
  replies short and plain.
- Games and apps must be **original**: no recreations of existing games,
  and trademarked names get renamed (for example Pac-Man became "Chomp"
  and Pong became "Paddle Rally").
- Check the right branch before stating what the code does. (Once the
  wrong branch led to the claim that brightness was software-only. The
  real backlight, K198, is on `Development`.)
- Every commit message ends with the attribution lines the session gives.
  No model names anywhere else.

## Where things stand (December 2026)

- **The gardening pass** (PLAN.md G1-G12, owner, 14 December 2026) runs
  before the toolkit: each folder gets a benchmark suite first
  (docs/BENCHMARKS.md: `make bench`, `tools/bench_ab.sh`,
  `tools/bench_compare.py`), then a read, its outside review's agreed
  items, fixes with tests, and a before/after measurement. Done and on
  `Development` (full `make test` passed on 4562114: 980/980, IOMMU
  362/362, one-CPU 156/156, Secure Boot and every end-to-end test; run
  once, the owner waived the second run): G1 (mm), G2 (sched, sync),
  resource groups, G3 (boot, kernel.c with contained stages and the hang
  answer, arch), G4 (abi, proc; new random generator), and a debt pass
  (K355, K356, K359, K360, K363, K369, K370, K373, K374). G5 (`src/block`
  and `src/fs`, two rounds; K372, K375-K379 fixed) is on `Development`
  too: full `make test` on a37b946/376625e: 1056/1056, IOMMU 436/436,
  one-CPU 156/156, every end-to-end test (the hw-fault script was updated
  for G5's kept writes and rerun with the parts after it); run once, the
  owner waived the second run. Open from G5: K382-K388. G6
  (`src/drivers`: storage/USB, Wi-Fi/NICs/audio/input, ACPI/IOMMU/PCI
  with `dgpu=off` and the HPET NMI watchdog (K371), and the power kit,
  docs/POWER.md) is on `Development` too: full `make test` on
  7a82bfc: 1121/1121, IOMMU 501/501, no-AML 221/221, every end-to-end
  test and all 21 fuzzers; run once, the owner waived the second run.
  The test host needs exfatprogs, exfat-fuse, ntfs-3g, gdisk and attr
  (a container restart loses them; without exfat-fuse the test disk's
  exFAT is silently empty). Open from G6: K389-K400. The Legion checks
  in PLAN.md's G6 entry (Wi-Fi MSI, APST, `dgpu=off`, `power report`)
  are open. G7 (`src/net`: TCP and sockets; IPv4, ARP, DNS and the
  firewall file; Wi-Fi and netk; the net thread's sleep and the AI
  parts) is on `Development` too, with the login screen redesign (one
  field, the lock screen's style), the lock clock font and the NVIDIA
  GPU off by default: full `make test` 1160/1160, IOMMU 537/537, no-AML
  223/223, every end-to-end test and all 36 fuzzers; run once, the owner
  waived the second run. Open from G7: K401-K410. G7b (the firewall:
  profiles, rules per program and app, scan and flood guard, block and
  timed rules, explain, audit) and G8 (`src/security` and `src/session`:
  accounts fail closed, safe store writes, tree deletion, and the AI
  foundations - agent identity, grants, action records, docs/AGENTS.md)
  are on `Development` too: full `make test` on 16 December 2026,
  1215/1215, IOMMU 567/567, no-AML 224/224, every end-to-end test, all
  43 fuzzers; run once, as the owner asked. Open: K411-K433 (K428 needs
  the owner: the rescue console's root reset without encrypted homes;
  K433: the Legion's Wi-Fi/Ethernet MSI, MSI-X next).
- **Helium-831** (16 December 2026, merged to `Development`): G8b
  (`src/input`), G8c (`src/lib`), the follow-ups from fresh outside
  reviews G1b (mm), G2b (sched), G2c (sync), G3b and G3c (boot), G4b
  (abi), G4c (random: input events earn credit, NIST health tests), "your
  own randomness" (Settings > Security training, the login line while
  not ready, the saved seed) and the kernel version file. Tests: the
  full `make test` ran once on 0755a9c: the plain kernel tests 1274/1276
  (a test flaw in the new stale-translation test, fixed in f35e058, and
  the known mm_stress page count, K450; both passed 3/3 when rerun). The
  run stopped there, so the IOMMU, no-AML, host and end-to-end parts did
  NOT run in this round; the owner chose to rerun only the failed tests
  and merge. Each part had targeted tests on 1 and 4 CPUs. The owner
  booted the signed ISO (0755a9c) on the Legion: it boots; Settings shows
  RDSEED. Open: K434-K476; the Legion checks in PLAN.md. Next (owner,
  16 December 2026): G7c, TLS with Mbed TLS, in a new session. Then G8d
  (`src/shell`, `src/test`). The K355/K356 and G5 speed-ups still need
  measuring on the Legion.
- **G7c, TLS** (16 December 2026, merged as Helium-832; docs/TLS.md):
  Mbed TLS 3.6.8 and Mozilla's roots, both SHA-256 pinned; kv_tls in user
  space; `fetch https://`; tests, 4 fuzzers. Full `make test` ran to the
  release image (kernel 1276/1276, IOMMU 568/568, host checks); the
  Secure Boot test and later checks did NOT run (owner waived). The
  owner got a signed release image of 218db20 (signature checked with
  sbverify; not booted with Secure Boot on before sending).
  Open: K477-K480; the Legion checks in PLAN.md's G7c entry.
- **Helium-834** (21 December 2026, merged to `Development` from
  wip/kui-tk5): TK2-TK4 (kui core, styling, the C API, catalogue and
  layout files; Calculator, Calendar and Disks moved over), K481 (the
  system-wide settings), TK5 (the file chooser and the root dialog) and
  TK6 (Lua apps: kui-lua, samples, template). Full `make test` on
  a6ca70e: 1297/1297, IOMMU 568/568, no-AML 224/224, Secure Boot and
  every end-to-end test, 38 fuzzers; run once. The test disk is 256 MiB
  and the hang guard 1500 s now. The owner booted the signed ISO (0036c55)
  on the Legion: settings, themes, Calendar, Calculator, Disks, the file
  chooser, the root dialog and the Lua apps all work. Next: TK7 (every
  other app moved to kui), which ends the stage.
- **Helium-835** (22 December 2026, merged to `Development` from
  wip/shell-out): G8d stages 1-4 (the shell `kosh` and the commands as
  programs in /bin; su/sudo on PROCESS_SPAWN_AS; accounts, homes,
  diagnostics and disks on narrow root-only calls, reviewed by a fresh
  agent) and the debt items K432, K442, K443, K448, K459, K460, K461,
  K466, K467, K473, K476, K480 and the app test's package limit (K493).
  Tests on 7793775: the plain kernel tests 1007 in the first full run
  plus the remaining folders 436/436 (owner: rerun only what failed or
  didn't run), IOMMU 572/572, no-AML 225/225, host checks, Secure Boot,
  boot policy 18/18, boot stages 13/13, every end-to-end test, the
  quick fuzzers. The hang guard is 2100 s now (1398 tests). Not on the
  Legion yet. Open: K491 (image/recover: the owner decides), K492, K494,
  K495, K496. Next: G8d stage 5 (the kernel shell cut down to the
  rescue console).
- **Helium-836** (22 December 2026, merged to `Development` from
  wip/debt-batch2): 35 debt items in three batches, each reviewed by a
  fresh security agent and its findings fixed with tests: K403, K404
  (owner: keep the safe mode), K405, K410, K412, K413, K417, K419-K421,
  K423, K425-K427, K431, K434-K437, K444, K447, K458, K464, K468, K470,
  K485, K486, K488, K494-K497, K499, K500, K509, K320; in part K239,
  K241, K245, K246, K462. Tests on 09c1a02: plain kernel 1437/1437,
  IOMMU 594/595 (the FAT32 tree-delete timing: fixed in d0d193a, 5/5
  and the FAT tests 55/55), no-AML 228/228, host checks, Secure Boot,
  boot policy 18/18, boot stages 13/13 after a stale K447 expectation
  was fixed, every end-to-end test, all quick fuzzers; the owner asked
  to rerun only what failed. Apps in Kovalen-apps need a rebuild
  (kui_app_def grew, K486). Not on the Legion yet. Open: K498 (owner
  decides), K501, K502, K508, K510, K511, K521; K491 and K465 wait for
  the owner. Next: the batch on wip/debt-net5c, -sec5c, -kern5c.
- **Helium-837** (22 December 2026, merged to `Development` from
  wip/debt-batch4): debt batches 3 and 4 (K236 file times, K242 /bin/sh,
  K256, K258 `_CST` re-read, K340, K341, K346, K401, K409 the network
  switch kept, K411, K422 option A, K430 FAT power cuts, K439 the
  kernel's log anchor, K441 constant-time AES, K453, K469 soak, K472,
  K487, K492, K501, K508, K510, K511, K521 and more), each batch reviewed
  by a fresh security agent and its findings fixed with tests. Owner
  decisions recorded: no fork (K240), a real POSIX sh later (K242), UDP
  per-peer records next (K409), `_PPC` later (K258); TK7 skipped, TK8
  split into TK8s (stabilisation, K522-K525), TK8a-d. Tests on
  ab9eb11/1146495: plain kernel 1469/1469, IOMMU 615/615; the network
  fuzzer's link failed (K409's calls missing from its shim, fixed in
  1146495), then every part from the host checks on passed: Secure Boot,
  boot policy 18/18, boot stages 13/13, every end-to-end test, the quick
  fuzzers, no-AML 228/228 (owner: rerun only what failed or didn't run).
  Legion (owner, ISO 6fd92ef): K336, K347, K449, K452, K454, K457 closed;
  K438 and K446 in part; new K526 (package stays in PC2) and K527 (a 4.35
  ms spinlock wait). Kovalen-apps `wip/debt-app6` (video player) is not
  merged there yet; apps need a rebuild.
- **Helium-838** (23 December 2026, merged to `Development` from
  wip/kui-tk8): the toolkit's core stage finished. Every app on kui (TK7:
  Settings, System Monitor, Task Manager, Files, Notepad, Paint, Photos,
  Music, Terminal, Kondensar, keepfiles and the rest, matured as the owner
  asked); TK8s and TK8a-d (API 1.0 frozen, kui static); kui 1.1-1.5 (1.3
  right/middle drags, 1.4 scroll bar, 1.5 high contrast); the Kovalen Look
  (K570, with and without a menu bar; owner on the Legion: works); TK9
  part 1 (High contrast black, owner's choices; only its switch is
  person-only); K483 closed; the Music and file-chooser sidebar fix.
  keepfiles and TK9 each reviewed by a fresh agent, findings fixed with
  tests. Tests: full `make test` passed on cef9270 (plain 1476/1476, IOMMU
  616/616, no-AML 228/228, host checks, 41 fuzzers, Secure Boot and every
  end-to-end test; test disk 512 MiB now); after it only targeted tests
  (twice each) on the later work - the owner waived the full run for this
  merge. Not on the Legion yet after cef9270. Every Kovalen-apps app needs
  a rebuild (apps built before TK9 stop following settings while high
  contrast is on). Open: K572-K583 (K580 decided: the lock screen follows
  the locked account's high contrast), K574, K575 (later). Next (owner):
  Rust step 1 (wip/rust-step1), beside TK9 part 2 (caption reader, no
  speech); then TK10 (C#, built on a PC with the .NET SDK); then the
  Redox survey.
- **Helium-839** (24 December 2026, merged to `Development` from
  wip/rust-steps): Rust on Kovalen (stock musl std linked to Kovalen's musl,
  winit/softbuffer patched, `make rust-sdk`, K586 stacks on touch);
  glowmoth and wordcraft-cli are Kovalen-apps `.kapp` apps, not in the ISO.
  Full `make test` on a45d822 passed (1510/1510, IOMMU 616/616, host 228/228,
  fuzzers). Owner on the Legion: glowmoth smooth (3.4% CPU), wordcraft-cli
  reads real .docx, the Kovalen Look works, 4 h video soak in the green.
  Open: K655 (`run` needed for app commands), K656.
- **Helium-840** (24 December 2026, merged to `Development` from
  wip/csharp-tk10): TK10, C# by .NET NativeAOT on Kovalen's musl
  (docs/CSHARP.md), the generated `Kovalen.Kui` binding, K640 (reserved
  no-access memory charged when made usable; fresh review, fixes), the
  pmm region table (1024), the C# test programs on an image of their own
  (`make test-csharp`, `ktest.not=csharp`). Full `make test` on 2d507a5
  passed: 1518/1518, IOMMU 616/616, no-AML 228/228, C# 18/18, 41 fuzzers,
  every end-to-end test; run once. Not on the Legion. Open: K642-K654.
  Next: microphone + camera + Music/flyout (wip/mic-recorder, wip/camera,
  wip/music-volume) after one combined full `make test`.
- **Helium-841** (24 December 2026, merged to `Development` from
  wip/media-int): the microphone (HDA capture, privacy store, Recorder),
  the camera (xHCI isochronous, UVC, SYS_CAMERA, the Camera app: on/off,
  no recording), Music (scrolling, click selects, its own volume), the
  sound flyout's Apps list (only apps with sound), kui 1.6, and K654: the
  caches' clean pages are given back when RAM is short (mm/reclaim.c,
  reviewed by a fresh agent, three fixes with tests) and tests leave /tmp
  empty. Full `make test` on fade7ea/b7b2ff8 passed all parts but one
  camera timing test (fixed); on the final code plain kernel 1572/1573
  (K450's mm_stress flake, 3/3 rerun) and IOMMU 660/660. Not on the
  Legion yet: `sudo audio report`, `sudo camera report`, the Camera app,
  Music and the flyout to check. Open: K669-K671, K680-K683, K690-K699
  (K698 needs the owner).
- **Helium-842** (26 December 2026, merged to `Development` from
  wip/menus, which holds wip/int-842, wip/magnifier, wip/shortcuts and
  wip/run-redesign): the groundwork and debt batches A-G, the camera fix
  (K715) and the USB gap, the login welcome, the Virtual Keyboard, the
  Magnifier, Snip (copy and save; root's desktop tools), the clipboard at
  64 MB per item (K795), shortcut files (Files' commands, the desktop),
  the Run box redesign, the right-click menus redesigned (tool row, Open >
  with the app categories, Settings; kui 1.11 marks; app.conf `category`)
  and ten more debt rows (K400, K740, K803, K730, K750, K800, K784, K788,
  K573; K805 split out). Tests on 0034555/4b4e4bd: plain kernel
  1657/1657, IOMMU 698/698; the host checks stopped at the stale C#
  binding (regenerated in 4b4e4bd), then every part after them passed:
  host checks, Secure Boot, boot policy 18/18, boot stages 13/13,
  recovery, boot menu, GPT stick, secure screen, hardware faults, service
  kill, scrollback, battery, Rust and C# checks, the quick fuzzers,
  no-AML 304/304 and C# 20/20 (the owner's rule: rerun only what failed
  or didn't run). Not on the Legion yet: the camera, root's Snip, the
  shortcuts, the Run box and the menus (K804). Kovalen-apps games need
  `category = games` (K802). Open: K801, K802, K804, K805 and the rest
  in PLAN.md.
- **Helium-843** (27 December 2026, merged to `Development` from
  wip/critical5): Transfers TR1-TR6 (docs/TRANSFERS.md: the engine and
  journal, the person's transferk service with its protocol and client
  library, the Transfers window and panel item with per-file Stop, Skip
  and Undo, Files and the desktop's drops, pastes and Trash on transferk,
  the `transfer` command, undo, cancel-and-remove, b2sum checksums and
  checks, agents' transfer jobs with the person's yes; kernel parts K1-K4:
  port senders, confined lookups, FILE_FROM_MEDIA), each step with a
  fresh review fixed with tests, and debt K18, K30, K222, K234, K237,
  K409, K462, K527 (in part), K712, K715, K716, K720, K741, K778. K760 was
  reverted and reopened (lock files rely on an open file's name staying).
  After the full runs: transferk ends with the desktop at once, holds no
  file open (Keep files could not move /config, K822), one per person;
  the root dialog's refusal waits for its window; two fuzzer shims fixed.
  Tests: six full `make test` runs on the way; together they passed every
  part (run 5 on cdd36a6: plain 1692/1692, IOMMU 724/724, host checks,
  Secure Boot, boot policy, boot stages, recovery, boot menu, GPT stick,
  secure screen, hw faults, service kill, scrollback, battery; run 6 on
  3196e6a: plain 1690/1692, the two (the syscall fuzz test's settle and a
  block cache stress heap count) passed 4/4 on 1 and 4 CPUs; then Rust and
  C# checks, early fault, no-AML 311/311, C# 20/20 and all quick fuzzers).
  No single clean full run: the owner chose to rerun only what failed.
  Not on the Legion yet: Transfers, the camera fix. Open: K760, K818-K822
  (K822 important: Keep files when /config is busy) and the rest in
  PLAN.md. Lesson: a full `make test` after each debt batch and TR step.
- **Helium-844** (27 December 2026, on `Development`, 71e8a1d): only the
  kernel version fix (the Helium-843 merge had left two lines in
  kernel-version.txt, which broke the release build). The owner got the
  signed release ISO of 71e8a1d.
- **Helium-845** (27 December 2026, merged to `Development` from
  wip/debt-crit6): the critical debt batch K822 (the accounts on /vault
  while /home waits), K498 (fail closed, owner: a cut first save locks
  root until a recovery), K811 (FILE_SAME_AS: the Transfers verify reads
  the very file it wrote) and K819 (a move's undo removes, checked, the
  copies whose source stayed); a fresh agent reviewed them, its three
  findings fixed with tests. Full `make test` on fdeb4a5: plain kernel
  1692/1693 - the system-call fuzz test's occasional hang, K823, seen on
  Development 71e8a1d too; reruns 5/6 - then every other part passed
  (IOMMU 724/724, no-AML 311/311, C# 20/20, host checks, Secure Boot,
  boot policy 18/18, boot stages 13/13, every end-to-end test). The owner
  chose to merge. Not on the Legion yet. Open: K823.
- **Helium-846** (28 December 2026, merged to `Development` from
  wip/audit-mm): the audit of `src/mm` (docs/audit/), the mm debt
  K824-K838, K835 (memory bands, SIGMEMORY), K845 (accessed bits) and K851
  (compressed memory, docs/COMPRESSED_MEMORY.md; `make test-mm-soak`).
  Full `make test` on 529f751: plain 1743/1745 (two tests assumed pid 1
  lives, fixed), then every part passed or passed on rerun. Not on the
  Legion yet. Open: K852-K855. Next: audit 2 (src/sync, src/sched) - four
  reviews done, findings K856-K868 (K856 and K857 high); the owner's
  Kovalen Server idea is K869, and each folder's audit notes what a
  server needs.
- **Helium-847** (29 December 2026, merged to `Development` from
  wip/audit-sync): audit 2 (`src/sync`, `src/sched`) round 1 and the
  outside mm review: K854 (compressed pool metadata checked, slots wiped by
  class), K855 (the partial last bitmap word), K856 (futex requeue onto
  itself), K857 (a restart deadline kept with its call), K858 (no group of
  one's own from inside a group), K859 (agents only lower priorities), K860
  (the zone saved before the RTC moves; refused when it can't be saved),
  K868 in part. Every fix mutation-checked; a fresh agent reviewed them,
  its confirmed points fixed with tests. Full `make test` on b64505b passed
  in one run: plain 1748/1748, IOMMU 724/724, no-AML 311/311, C# 20/20,
  Secure Boot, every end-to-end test, the fuzzers. Not on the Legion yet.
  Open: K859/K860 remainders, K861-K867, K868 rest. Next: audit 3
  (`src/arch`) - four reviews done (x2APIC IPI fence, the panicking CPU
  halted by NMI, #DF from ring 3, the 0x80 syscall marker, no mitigations;
  owner questions: MSRs PAT and TSC_ADJUST, mitigation MSRs).
- **Helium-848** (29 December 2026, merged to `Development` from
  wip/audit-arch): audit 3 (`src/arch`) round 1 and K870 (owner: keep PAT,
  TSC_ADJUST and the set-up MSRs; allow SPEC_CTRL and PRED_CMD): enhanced
  IBRS, IBPB when the account or agent changes, VERW on every return to
  a program (the NMI path too) where MDS/TAA apply, lfence after swapgs,
  masked table indexes, the gaps logged and in hwinfo; K877 (the
  compressed pool's bookkeeping in kernel descriptors, handles with a
  generation: a scribbled pool page ends only its program; faster loads);
  the camera race test made deterministic. Fresh reviews of K870 and K877,
  findings fixed with tests; every fix mutation-checked. Tests: full
  `make test` on d45713c passed all parts but the camera race test (fixed);
  on the final 8a8395a the kernel parts again: plain 1759/1759, IOMMU
  724/724, no-AML 311/311, C# 20/20 (owner's rule: rerun what failed).
  Not on the Legion yet: K870's cost and gap flags. Open: K871-K876,
  the outside arch and sync reviews' fixes (next branch).
- **Helium-849** (29 December 2026, merged to `Development` from
  wip/debt50): audits 4-6 (`src/boot` and kernel.c, `src/lib`, `src/abi`)
  round 1 and the outside arch/sync reviews (K878-K889); a staleness sweep
  of the debt list (docs/audit/DEBT_SWEEP_2026-12-29.md); 49 debt items in
  three batches by agents (A: agent security - incoming traffic bound to
  grants, revocation rechecked at every install, an allow-list of handle
  kinds, reasons refused when a person can't see them, agents' own process
  limits; B: arch and sched - the iretq fault fixup, guarded IST and two
  NMI stacks with the exit stretch covered, IPI and MSI vector fixes, CR4,
  futex keys, kicks, batched page-table freeing; C: lib, boot, abi - nested
  crashes, PBKDF2/XTS checks, stack scrubbing, the program note's minor
  version, v1.2.lock, the memory map trimmed), each batch reviewed by a
  fresh agent and its findings fixed with tests; the account usage table's
  slot reuse (found by the full run: every later start failed) and the
  grant-expiry thread's idle wait; the Video Player's codecs (K890: Windows
  Media, RealMedia, studio and lossless formats, ten subtitle formats) and
  kui's window title and hidden pointer (K891); the Redox survey and K630,
  K631. Tests: full `make test` on 0bc8783 failed in the plain kernel tests
  (the slot bug: 10 tests, one crash); after the fix the 10 passed and every
  later part passed (IOMMU 725/725, host checks, Secure Boot, boot policy,
  boot stages, recovery, boot menu, GPT stick, secure screen, hw faults,
  service kill, scrollback, battery, Rust and C# checks, the quick fuzzers,
  early fault, no-AML 312/312, C# 20/20; owner's rule: rerun what failed or
  didn't run); with the codecs and kui fixes merged, the kui and window
  tests 35/35 on 1 CPU and 34/35 on 4 (the su-in-a-terminal flake, K889).
  Not on the Legion yet. Kovalen-apps `wip/video-mature` goes to its
  Development with this. Open: K878-K892 remainders, K892 (kosh flake).
- **Helium-850** (30 December 2026, merged to `Development` from
  wip/int-850, which holds wip/debt51, wip/audit-proc, wip/kcalc,
  wip/audit-sec, wip/audit-fs and wip/hwfix): the Settings upgrade (owner
  on the Legion: approved), the copy box and Run box, debt batches A-C,
  K934, the full-test fixes K935-K939; KCalculator (a scientific
  calculator beside Calculator, Basic and Scientific views; libbf pinned,
  K940-K950; becomes the default later, K950); audits 7-9 (`src/proc`;
  `src/security` and `src/session`; `src/block` and `src/fs`) round 1,
  K960-K1019 (each with four reviews and a fresh review, findings fixed
  with tests); K1022 (a system disk that refuses writes at boot refuses
  account changes as unsaved, never memory-only - found by the hw-fault
  test); K1040 (a race test's sizing); app interface v1.3 (86 entries).
  Tests: full `make test` on f6b188a and later: plain 1907/1910 (two
  golden hashes and the suspend selftest, fixed, reruns 4/4 on 1 and 4
  CPUs), IOMMU 748/748, host checks, Secure Boot, boot policy 19/19, boot
  stages 14/14, recovery, boot menu, GPT stick, secure screen, hw faults
  (the dying case failed: K1022, fixed, all three cases pass), service
  kill, scrollback, battery, Rust and C# checks, the fuzzers, early
  fault, no-AML 313/313, C# 20/20 (owner's rule: rerun what failed). Not
  on the Legion yet. Kovalen-apps needs a rebuild; its wip/video-view
  (view toggles, double-click, resume at a keyframe) goes with this.
  Open: K1020, K1021, the USB twin flake (K937), K997.
- **Helium-851** (30 December 2026, merged to `Development` from
  wip/int-851): desktop icon settings (size, margins, gap, auto arrange or
  free placement; K1023-K1029) and Start menu settings (a switch per
  top-right button, icon spacing, a snug window, a maximum height with
  scrolling; K1030-K1039, K1043), owner: both looks "keep as built";
  debt batches 52a-c and 53a-d (K976 the login screen's sound and power
  rule, K816, K821, K931-K933, K941, K945, K946 (KCalculator history kept
  after closing: off, owner), K948, K193 windows reopen where they closed,
  K792, K786 (kui 1.13, app interface v1.4 lock), K465 SIGPIPE, K418 the
  firewall page's other rules, K920, K895, K37, K463, K41, K71, K207,
  K224, K387 and more); K1040, K1042 (the Storage switches), K1044 (the
  firewall example), the boot-path fuzzer's check fixed. Tests: full
  `make test` on 72a5a92: plain 1920/1920, IOMMU 750/750, host checks,
  Secure Boot and every end-to-end test; it stopped at the boot-path
  fuzzer (the fuzzer's own stale check, fixed and mutation-checked), then
  every part after it passed (the fuzzers, Rust and C# checks, early
  fault, no-AML 315/315, C# 20/20; owner's rule: rerun what didn't run).
  The fix branch (K1042-K1044) after it: host checks and the Settings and
  desktop tests 41/41 on 1 and 4 CPUs. The owner checked ISO 72a5a92 on
  the Legion: K787, K790, K796, K804, K1029, K208, K213, K117, K694, K668,
  K664, K667, K438, K474, K392, K345 closed; K527 traced to the boot log.
  Kovalen-apps needs a rebuild (ABI minor 4). Open: K1041, K1045-K1047,
  K817, K799, K548, K702.
- **Helium-852** (30 December 2026, merged to `Development` from
  wip/audit-drv): audits 10-12 (`src/drivers`, `src/net`, `src/input`), eight
  fresh reviews over the owner's full audit request; 2 high and 17 medium
  findings fixed with tests (K1049-K1068; the high ones: the NVMe health
  query against the NMI watchdog, ACPICA's own locks cut at 30 s), a fresh
  review of the fixes (8 more fixed, 1 wrong in part), K1069-K1075 written
  down; the Files empty-folder right-click (K1077), the battery graph's
  0-to-peak scale (K380), the owner's Wi-Fi rule (5 tries, 3 minutes apart,
  then disconnect); app interface v1.5 (PROCESS_SPAWN_BACKGROUND is bit 9:
  the v1-era probe checks bit 8). Legion results recorded (K102, K391, K258,
  K196, K83, K697, K184, K185 closed). Tests: full `make test` - plain
  kernel 1967/1969 on 984d4d2-era code (the two spawn-flag failures, fixed,
  8/8 on 1 and 4 CPUs), then every later part on 68586aa/c2b30bb: IOMMU
  787/787, host checks, Secure Boot, boot policy 19/19, boot stages 14/14,
  recovery, boot menu, GPT stick, secure screen, hw faults, service kill,
  scrollback, battery, Rust and C# checks, no-AML 338/338, C# 20/20, early
  fault (owner's rule: rerun what failed or didn't run). Not on the Legion
  yet. Kovalen-apps needs a rebuild (ABI minor 5). Open: K1069-K1079; the
  Wi-Fi's first retry after 1 s kept (owner).
- **Helium-853** (31 December 2026, merged to `Development` from
  wip/int-853): debt batch 54 (shutdown screen a fixed 2 s, owner); audit
  13 (`src/shell`, `src/test`; four reviews, the owner's choices: terminals
  run kosh, shutdown safety, recover and image now): terminals start
  /bin/kosh as the opener's child, the kernel shell is only the rescue
  console; the shutdown state machine (docs/POWER.md: claims, phases, power
  holds, deadlines, a watched switch-off, urgent beats restart); recover
  and image without links; the honest test harness (no-match fails,
  per-test watchdog, leftovers put back, KSKIP); the security log's admin
  records (no secrets), rm never crossing a mount, safe names in ls, the
  recovery key screen-only, cp/mv/echo safe saving, format and disk jobs
  bound to their disk, a release kernel without test code; the remaining
  audit 10-12 lows (HPET flush, CPU count, SATA hot-plug, IOMMU, network);
  the flake fixes K1140-K1142 and the battery scripts on a test-only sim
  kernel; three fresh reviews of all of it, their confirmed points fixed
  with tests (two highs: passwords via sudo in the security log, the key on
  serial); app interface v1.6 (CONSOLE_MODE_GIVE_BACK,
  CONSOLE_WRITE_SCREEN_ONLY, CONSOLE_WRITE_FLAGS, DISK_PLUG). Every fix
  mutation-checked. Tests: full `make test` on a567942: plain
  kernel 2071/2072 (a new SATA test's expectation, fixed, 20/20 on 1 and 4
  CPUs), then every later part: IOMMU 823/823, host checks, Secure Boot,
  boot policy 19/19, boot stages 14/14, recovery, boot menu, GPT stick,
  secure screen, hw faults, service kill, scrollback, battery, harness,
  early fault, Rust and C# checks; the USB fuzzer's link (stand-ins added)
  and no-AML (a PS/2 back-off that couldn't be cut short, fixed with a
  test; a SATA test's race, fixed) failed and passed on rerun: all fuzzers,
  no-AML 363/363, C# 20/20 (owner's rule: rerun what failed). 8 tests
  skipped (Rust game, WordCraft: not in this image). Not on the Legion.
  Kovalen-apps needs a rebuild (ABI minor 6). Open: K1069, K1072 rest,
  K1171-K1175, K1181, K1184-K1188, K1190-K1201, K1212, K1216-K1221.
  Next (owner): audits 14-20, then K1161 (AI security), then K1160 (Qwen).
- **Helium-854** (31 December 2026, merged to `Development` from
  wip/int-854): audit 14 (`user/musl`, `user/lib`, the language
  platforms; K1230-K1263, app interface v1.7, 687 entries) and audit 15
  (kui, wm, gfx, the desktop; K1340-K1364: kui F1-F12, the desktop's
  trust boundary, picture budgets, idle wake-ups) ticked; the owner's
  Legion finds fixed: Files hanging with a second stick (K1380: one SCSI
  command at a time per stick), the island bleed (K1390), the Windows ESP
  mounted at /disk (K1410: the system disk by the boot disk's identity);
  islands step 3 (the media island, kui 1.14); the root password on the
  secure screen after Ctrl+Alt+Del and new account passwords there too
  (K1400-K1403, owner); the lock and welcome redesign (K1420: blurred,
  the day word, hours and minutes, the larger calendar; owner: "perfect
  look"). Tests: full `make test` on dfd1b52: plain 2137/2138 (a stale
  HWINFO_POWER version, fixed), then every later part on 861d7a8 and later: IOMMU
  849/849, host checks, Secure Boot, boot policy 19/19, boot stages
  14/14, recovery, boot menu, GPT stick (its usb0 assumption fixed, the
  naming race is K1425), secure screen, hw faults, service kill,
  scrollback, battery, the fuzzers (two storage fuzzers' stand-ins
  fixed), Rust and C# checks, early fault, harness, no-AML 378/378, C#
  21/21 (owner's rule: rerun what failed or didn't run). The signed ISO
  of d66f2db went to the owner; not on the Legion after it. Kovalen-apps
  needs a rebuild (ABI minor 7). Open: K1341-K1344, K1350-K1353,
  K1360-K1364, K1370-K1377, K1381, K1402, K1403, K1411, K1412,
  K1421-K1425. Next: audit 16's fixes (wip/audit16-a/b/c), 50 easy
  findings of audits 14-16, then audits 17-20.
- **Helium-855** (1 January 2027, merged to `Development` from
  wip/int-855): the fixes for audit 16 (the services and the shell;
  folder 16 ticked in docs/audit/MASTER_AUDIT.md) and 50 of the easiest
  open findings from audits 14-16, done by agents in batches D-N, with the
  owner's decisions taken for them (the password rule of 8 characters and
  a deny list, agents see only their own transfer jobs, no version and no
  media controls on the lock screen, USB names in port order, too-small
  signal stacks refused, undo remakes folders on the same volume only,
  disk rules bound to a disk's full identity, service limits through
  resource groups, all of Latin Extended-A in the fonts with Polish and
  Romanian layouts). Fresh reviews of the batch and of agents M and N,
  their points fixed with tests (K1530, K1541: release objects read their
  header dependencies, K1542); K1560, the random system-call test's crash
  (a parent ending while a terminal's shell collected itself: orphans are
  let go at the hand-off); app interface v1.8 (83 entries, ABI minor 8).
  Tests: the first full `make test` crashed in the system-call fuzz test
  (K1560); after the fix plain kernel 2167/2169 (two stale tests: the
  media island's Next moved by K1371, a firewall drop count; fixed, 8/8 on
  1 and 4 CPUs), then every later part: IOMMU 855/855, host checks, Secure
  Boot, boot policy 19/19, boot stages 14/14, recovery, boot menu, GPT
  stick, secure screen (its check still wanted the version on the lock
  screen: fixed, passed), hw faults, service kill, scrollback, battery,
  the fuzzers, Rust and C# checks, early fault, no-AML 379/379, C# 21/21,
  harness (owner's rule: rerun what failed or didn't run). Not on the
  Legion yet. Kovalen-apps needs a rebuild (ABI minor 8). Open: K1421,
  K1423, K1529, K1531, K1532, K1555 and the rest in PLAN.md. Next:
  audits 17-20, then K1161, K1160, K1162.
- **Helium-856** (2 January 2027, merged to `Development` from
  wip/audit17): audit 17 (the system apps; four fresh reviews and two of
  the fixes: K1601-K1706, agents' redirected handles through AGENT_SPAWN
  K1704, moved files K1705, private-folder links K1706, the FAT `.search`
  alias K1691), the app interface's rules checked by
  tools/syscall_contract.py (K1713), the camera and memory contract tests
  (K1711, K1712), the owner's outside reviews of every kernel folder with
  the confirmed bugs fixed: BLOCK-01 (K1747), the boot worker (K1763),
  MM-01 (K1771: compressed handles' generation 19 bits, never wraps),
  SYNC-01 (K1791: no spinlock ticket before interrupts are off; bench in
  QEMU: spinlock rows the same, semaphore_uncontended +36 %, to measure on
  the Legion, K1792), ARCH-01/05 (K1732/K1733); the rest debt rows
  K1740-K1794. Tests: full `make test` on 454a79c: plain 2193/2193, IOMMU,
  host checks, Secure Boot, boot policy 19/19, boot stages 14/14,
  recovery, boot menu, GPT stick, secure screen, hw faults, service kill,
  scrollback, battery, Rust and C# checks, early fault, harness, no-AML
  381/381, C# 21/21 and the fuzzers - the storage fuzzers failed to link
  (the USB fuzzer's stand-in for the spinlock slow path, fixed in a4993e2)
  and passed on rerun (owner's rule: rerun what failed). Not on the Legion
  yet. Kovalen-apps needs a rebuild (ABI minor 8). Open: K1792 (Legion),
  K1738, K1739, K1700 and the rest in PLAN.md. wip/shell-mature (--json,
  `status`, help by group, `find`; K1785-K1790) waits for the owner.
- **Earlier: the toolkit** (branch wip/kui-tk1). TK1 so far: reference
  hashes for Calculator, Calendar and Disks (user/include/golden.h); the
  default look of every control decided by the owner (docs/
  DEFAULT_LOOK.md, all nine batches; tools/look_sheets.c draws the
  sheets); the dark and light theme files (res/themes; light colours
  approved 16 December 2026); and the core (user/kui: tree, diff,
  layout, input, meaning tree, kui_act) with host tests, two fuzzers
  and the kernel test the_toolkit_draws_its_sample_as_on_the_host.
  PLAN.md's TK1 entry has the details and what is left for TK2.
- **K481, the system-wide settings** (wip/kui-tk5, December 2026): the
  `system` settings domain (theme, accent, scale, text size, motion,
  focus ring, week start, date format, temperature, agent requests),
  Settings > Appearance, Accessibility, Region and AI and agents, and
  WM_EV_SETTINGS / WM_SET_SIZE; kui apps follow while running. Next, in
  the owner's order: TK5 (portal service, file chooser and root dialog
  as system windows, agent requests), then TK6 (Lua). Open: K482, K483.
- docs/AI.md (the owner's human-AI plan) is planning only; its Stage 1
  assessment is filled in folder by folder during the pass.

- Kovalen `Development`: K353 moved TinyCC out to Kovalen-apps (`tcc/`).
  A full `make test` passed on ad9f695 (11 December 2026): 928/928,
  362/362, Secure Boot 156/156, every end-to-end test. One earlier run
  failed a Wi-Fi timing test under host load (K354, open).
- The owner has the release ISO built from 89337bc but hasn't reported on
  it yet: the battery graph without stale 0 W samples, and the "Display
  backlight" card in System Monitor.
- Kovalen-apps `Development` has the video player, the Tiny C Compiler and
  the games: Snake, Space Invaders, Tetris, Breakout, Kovi's Quest, Chomp,
  Lights Out, 2048, Tank Fort and Paddle Rally. All pass their self-tests
  in QEMU, and the owner reports the games work on the Legion.
- Small debt: Kovalen's app test (`src/proc/app_selftest_test.c`) checks
  only the first 8 packages it finds and passes over the rest without a
  word. Raise the limit, or fail when there are more than it can check.
- Open: Kondensar archive app; the K-items marked open in `PLAN.md`.
