# Transfers: copying, moving and deleting files, system wide

This is the design. Nothing in it is built yet. The owner asked for it on
26 December 2026: "robust, rock solid, and with useful features... system
wide, not only contained within the files app". TeraCopy is the model for
how it behaves. The steps are listed in PLAN.md, "Transfers (TR1-TR6)".

## 1. What is wrong today

- **Two engines, both inside apps.** `user/fileops` copies the files.
  Files (`programs/files/jobs.c`, one job at a time) and the desktop
  (`programs/desktop/jobs.c`, several at once) each run their own jobs
  on that code. A job dies with the app that started it. A terminal
  command or another app can't join their queue, and two jobs can fight
  over the same USB stick.
- **No unattended copy.** A failure is written into the report and the
  copy carries on, which is good. But nothing can be retried or decided
  afterwards: the report keeps only 4 lines, and a conflict can't happen
  at all, because a copy never overwrites (it names the new file "x (2)").
  The person can't say "replace the older ones".
- **No resume.** If the power goes or the app closes, the job is lost.
  Files that were already copied stay where they are, and nothing records
  which ones they were.
- **Slow on purpose nowhere, fast on purpose nowhere.** Each file is
  copied in 64 KiB pieces, one read then one write, on one thread. Moving
  across volumes deletes the original after an error-free copy, but
  nothing checks the copy.
- **A half-written file has its real name while it is written.** It is
  removed after a failure, but a power cut leaves it behind, looking whole.

## 2. The owner's decisions (26 December 2026)

1. **A session service, `transferk`.** One runs for each logged-in
   person, as that person, with no extra rights. Files, the desktop,
   terminal commands, other apps and agents all hand their jobs to it.
   There is one queue. A job outlives the app that asked for it, and
   survives a crash or a restart (the journal, section 4).
2. **Verify: always for moves, opt-in for copies.** A move deletes an
   original only after its copy has been read back and matched. For
   copies, verifying is a checkbox, and a setting can make it the default.
3. **Being told: a panel badge and the job's window.** Nothing pops up
   while the person is away. When a job ends with problems set aside, the
   panel's Transfers item shows a badge. The job's window stays open and
   lists only the files that wait for a decision.

## 3. The one behaviour that matters most: never wait in the middle

The owner's example: 10,000 files are copied while the person is away,
and file 20 fails. The other 9,999 must be copied, and one file waits
for the person when they come back.

Every problem with one file is **set aside** (deferred) to the end of the
job, and the job goes on:

| Problem | What happens |
|---|---|
| A name already taken at the destination (a conflict) | Set aside, unless the job was started with a rule for conflicts: "keep both" (today's "x (2)"), "replace if older", "replace", or "skip". The default is "ask at the end". |
| A passing error: the disk dropped and came back, a time-out | Tried again 3 times, after 1, 4 and 16 s. If it still fails, it is set aside. |
| A lasting error: no permission, a file that can't be read, a name the destination's file system can't hold | Set aside at once, with the reason. |
| A problem with the **whole job**: the destination is full, or the disk is gone | The job **pauses**, because every file after this one would fail too. It says what is needed ("Free 1.2 GB on usb0"). It goes on by itself when the same disk comes back (diskk already recognises a returning disk), or when the person presses Resume. |

When everything else is done, the job is "waiting for you (N)". The window
lists the N files, each with its reason and the choices that fit it:
Replace, Keep both, Skip, Retry. A choice can be applied to every similar
file at once ("Replace all 12 older files"). A job that ends with
nothing set aside closes by itself and leaves a line in the history.

## 4. The engine

**Jobs and the journal.** A job is a list of sources, a destination, what
to do (copy, move, delete, move to the Trash) and its options. Each job
has a journal in `~/.config/transfers/` that records every file's state:
waiting, done, set aside (and why), or failed. The journal is written by
appending records, and synced at most once a second or every 64 files.
It is compacted with safe saving (docs/SAFE_SAVING.md). After a crash, a
file the journal calls done is trusted only if its size and time still
match (and, for a verified job, its checksum). A file that was being
copied is started again. The journal is hostile input when it is read
back (bounds, limits, a fuzzer).

**No half file under a real name.** A file is written as `.NAME.kpart`
in its destination folder. Only after its data is on the disk is it
renamed to its real name. The kernel's rename never replaces (-EEXIST),
so a name taken in the meantime becomes a conflict, never an overwrite.
"Replace" is the one place that replaces: it uses `SYS_FILE_REPLACE`,
which is atomic. The file's times and permissions are copied (where
the destination can keep them: FAT has no permissions, and NTFS stays
read-only). Links are copied as links, never followed.

**Fast.**
- A reader thread and a writer thread share a pipeline of 4 buffers of
  1 MiB each. Reading the next piece overlaps writing the last.
- Small files go through in batches: one sync for many files, not one
  sync per file. Each file still gets its real name only after its own
  data is synced.
- A move on the same volume is one rename.
- Jobs on the same physical disk run one at a time (two at once make a
  USB stick or a hard disk slower). Jobs on different disks run side by
  side.
- Measured before and after, with a benchmark suite: MB/s for large
  files, files per second for 10,000 small ones, on RAM, USB and SATA.
  The target is to keep up with the slower disk. Nothing is traded for
  speed: the sync and rename rules above stay.

**Verify.** The source's checksum is taken while it is read (no extra
reading). After the destination's file is synced, it is read back and
its checksum compared. The checksum is BLAKE2b (fast; the kernel already
uses it for the boot files; the reference code is CC0/Apache-2.0).
**Open point for TR5:** reading back through Kovalen's page cache would
only compare RAM with RAM. The read-back must come from the disk itself.
That needs either a way to drop one file's cached pages, or an uncached
read flag. Either is a small, new kernel surface, and it goes to the
owner with its reason before it is added.

**Cancel and undo.** Cancelling a job asks whether to keep what is done
or to remove what this job made. The history keeps enough to undo a
finished job: a copy's new files are removed, and a move is moved back,
but only files that are unchanged since the job.

## 5. Who uses it, and how

- **Files and the desktop** hand every paste, drop, delete and Trash
  operation to transferk. Their own job engines go away. Their status
  bar and progress boxes show transferk's state.
- **The Transfers window** (kui) lists the queue and the history.
  Jobs can be paused, resumed, cancelled and reordered. A job's details
  show its files, its speed and the time left. The panel item shows a
  badge for jobs that wait. The look is decided with the owner from drawn
  options, side by side, before it is built.
- **Commands.** `transfer copy|move|delete ... [--verify] [--conflicts=...]`
  queues a job and, with `--wait`, follows it to the end. `transfer list`
  and `transfer show ID` print the state, also as JSON (`--json`). `cp`
  and `mv` stay simple, plain commands that copy themselves.
- **Apps** use a small client library in the SDK (`transfer_client.h`):
  start a job, watch it, cancel it. The same calls are bound for Lua, C#
  and Rust like kui's.
- **Settings > Files > Transfers:** verify copies by default; the
  default rule for conflicts; "when all jobs are done: nothing / notify".

## 6. A home for people and AI (docs/AI.md 3.1)

- **Honest machine-readable state.** Every job, file and reason can be
  read as JSON (`transfer list --json`, the client library).
- **Narrow permissions.** An agent may queue a job only for paths its
  grants cover (docs/AGENTS.md). Anything that destroys or replaces
  (Replace, delete, the original of a move) needs the person's yes,
  unless a grant names it. Each agent's job is marked with the agent's
  name in the window. The person can pause or stop it, and it is in the
  action records.
- **Clear refusals.** A refused job or file says which rule refused it.
- **Undo** (section 4).

## 7. Security

- transferk runs as the person, so it can do nothing the person can't.
  The kernel's permission checks are the gate. There are no root jobs.
  Copying as root stays with the root dialog, and is a debt row if
  wanted.
- Requests come over a port. The kernel stamps each message with the
  sender's pid. transferk accepts a request only from a process of the
  same person, or from one of that person's agents within its grants.
  Today the message carries only the pid, so TR2 checks how the uid is
  read safely (a pid is never reused).
- Paths are canonicalised (`path_resolve`). A folder is never copied into
  itself. A volume is never moved. Every `paste_problem` rule stays.
- The protocol and the journal get fuzzers. TR2 is reviewed by a fresh
  agent (security and concurrency).

## 8. Tests

- Host tests for the engine: the journal, deferral, the conflict rules,
  retry timing, the pipeline. They build with ASan and UBSan.
- KTESTs and fault injection:
  - pull the USB stick in the middle, and see it come back and resume;
  - fill the disk;
  - kill transferk in the middle, and see it resume from the journal;
  - a file that can't be read (set aside, the rest done);
  - 10,000 files with conflicts at file 20.
- The window: `--selftest` and golden images. Benchmarks before and after.
- The Legion: the owner copies a large folder to and from a USB stick,
  pulls the stick, and checks the resume.

## 9. What Kovalen can't honestly offer yet

- Copying inside the disk without reading the data into memory (copy
  offload, reflinks): none of Kovalen's file systems has it.
- Writing to NTFS: it stays read-only by rule.
- Copies across the network: not until there is a network file system.
