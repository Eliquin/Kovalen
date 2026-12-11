# Working on Kovalen with Claude

Read this first in every new session. It holds the working agreement with
the owner and where the project stands. The project's own record is
`PLAN.md` (every step and every debt item, K-numbers), `README.md` and
`docs/`. Read those before changing anything they cover.

## The project

Kovalen is an x86-64 operating system written from scratch: its own kernel,
services (initk, securityk, sessionk, netk, accountk, diskk), desktop and
apps, Secure Boot signed release sticks. The target machine is the owner's
**Lenovo Legion 5 15IMH6** (Secure Boot on). Apps built outside this repo
live in **Kovalen-apps** (`Eliquin/Kovalen-apps`), built against this repo's
app SDK (`make app-sdk`, `docs/APPS-SDK.md`) and installed as `.kapp` files.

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
- No ISOs, firmware, large binaries or keys in git. ISOs and `.kapp` files
  go to the owner as files. Keep only `kovalen-release.iso` and delete
  older ISOs.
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
  gates. NTFS stays read-only.
- MSR writes only to 0x770, 0x774 and 0x1B0. Service names end in `k`. No
  Linux ABI in the kernel.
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

- Kovalen `Development`: K353 moved TinyCC out to Kovalen-apps (`tcc/`).
  The full `make test` was skipped for it at the owner's word, so run one
  early in the next session. The previous full run (362/362, Secure Boot
  156/156) was on 89337bc.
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
