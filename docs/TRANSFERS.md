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
| A problem with the **whole job**: the destination is full, or the disk is gone | The job **pauses**, because every file after this one would fail too. It says what is needed ("Free 1.2 GB on usb0"). It goes on by itself when the same disk comes back, or when the destination has more room than when it paused (transferk looks every 3 s, with opens and volume questions only, so a job that stays paused doesn't flicker; a job the person paused never goes on by itself), or when the person presses Resume. The same disk is the same volume: type, label, size and serial number, whatever device name it comes back under (audit 16). |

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

**No half file under a real name.** A file is written as
`.kt-JOB-ITEM.kpart` in its destination folder (a name only this job
makes, so a stale one from a crash is known as its own and removed). Only after its data is on the disk is it
renamed to its real name. The kernel's rename never replaces (-EEXIST),
so a name taken in the meantime becomes a conflict, never an overwrite.
"Replace" is the one place that replaces: it uses `SYS_FILE_REPLACE`,
which is atomic. The file's times and permissions are copied (where
the destination can keep them: FAT has no permissions, and NTFS stays
read-only). The `.kpart` is private (0600, FILE_PRIVATE) from the step
that creates it and gets the source's mode only after its data is
written and synced; a folder the job makes is private (0700, from the
call that creates it: FILE_BENEATH_MKDIR with FILE_PRIVATE, K1459) while it
fills and gets its source folder's mode after its contents: a copy is
never readable by more accounts than the original, at any moment
(audit 16). Links are copied as links, never followed.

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
The read-back must come from the disk itself, not from Kovalen's caches
(that would only compare RAM with RAM): it opens the copy with
`FILE_FROM_MEDIA` (K4, section 11). It is the very file this copy wrote:
the copy stays open until the verify, and the read-back is opened with
`FILE_SAME_AS` that handle (K811), so a file put under the temporary
name by someone else is refused (-ESTALE, a passing error: the file is
copied again), never checked or placed in its place. (Kovalen also
keeps the name of an open file: while the copy is open, its name can't
be replaced or deleted, -EBUSY. The identity check doesn't rely on that
rule, and holds on any back end.) What it does not cover (the fresh
review): the copy is closed after the verify, since a file can't be
renamed while open, so between the verify and the rename into place
someone who may write the destination folder could still swap the
temporary name. That gives them nothing they lack: the same permission
lets them replace the file once it is placed. Once placed, a
file can of course be replaced by anyone who may write its folder;
that is the folder's permission, not a matter for the verify.

**Cancel and undo.** Cancelling a job asks whether to keep what is done
or to remove what this job made. The history keeps enough to undo a
finished job: a copy's new files are removed, and a move is moved back,
but only files that are unchanged since the job. (TR1's engine stops
cleanly on cancel and leaves no `.kpart` behind. transferk, TR2, keeps
what is done on cancel; the "remove what was made" choice and undo come
with TR5, where the history can prove a file is unchanged.)

**How the engine is built (TR1; `user/transfer/engine.h`).** The engine
is a library that never calls the system directly: every file call goes
through a table of functions (`struct te_fs`) that works relative to
open folder handles. On Kovalen the table is built on the confined calls
(K3), `FILE_FROM_MEDIA` (K4) and threads; in the host test it is an
in-memory disk that can fail any call. So every rule below is tested on
the host with ASan and UBSan, including a crash at every journal write
followed by a resume. Rules that the tests settled:
- An error is tried again only if it can pass (EIO, EAGAIN, EBUSY,
  ETIMEDOUT, ENOMEM, ESTALE): after 1, 4 and 16 seconds, while the other
  files go on; then the file is set aside. Other errors set it aside at
  once. A full or gone destination pauses the whole job.
- The breaker pauses the job after 8 different files failed at the
  destination with no success between. A file tried again counts once,
  so two files with a passing error don't stop a job.
- A decision "Skip" always wins, whatever the reason the file waited
  for (also a folder that could not be listed: its only choice).
- A move across volumes deletes a source only after the copy is synced,
  its folder synced, `done` synced, and the source unchanged since the
  copy. After a crash between `done` and `moved`, the source is deleted
  only if it is the same as the copy (the same checksum, the copy read
  from the disk; the same target for a link); otherwise it is kept and
  counted.
- After a crash, a file at the destination is the job's own only if the
  journal says the job tried that name (`try`), it has the same size
  and time (C2), and it has the same checksum as the source (for copies
  too: someone else's file of the same size and time is a conflict).
- A job never replaces what it made itself: two sources with one name
  (a.txt from two folders) make the second wait as "same name", where
  only Keep both or Skip are offered, and its source is never deleted.
- Replace with the Trash: the old file is first renamed, confined, to
  the job's hidden name `.kt-JOB-ITEM.old` in the same folder, checked
  against what the person decided on; then the new file takes the name,
  and only then is the hidden name given to the Trash (K1451: a failed
  rename puts the old file back and leaves nothing in the Trash without
  the job's record of it; a Trash that refuses puts both back). A Trash on another volume is not used (the old file is
  removed once the new one is in place), so a Replace on a USB stick
  never fills the home disk. A file changed at the last instant is put
  back and asked about again. A link is placed the same way.
- A move whose source can't be removed, or whose destination folder
  can't be synced, never fails the job: a passing error is tried again,
  a lasting one keeps the source and counts it once.
- A delete finishes when what remains is what the person skipped: the
  folders that hold it are kept.
- A source missing when the job starts waits alone ("no longer there");
  the other sources go on.
- A journal read back is checked for meaning as well as form: each
  source has one top item bearing its own name. A journal whose last
  line a power cut cut short is written whole before anything is added
  to it; so is the journal of a walk started again.
- Device files and other special files are not copied; they are
  counted and shown.

On Kovalen the table is `user/transfer/engine_kovalen.c`: every name
goes through SYS_FILE_BENEATH (K3; DETAILS gives the times to the
nanosecond that EXPECT compares), Replace is SYS_FILE_REPLACE with
NOFOLLOW and EXPECT (K2), the verify read-back opens the copy with
FILE_FROM_MEDIA (K4). A job's bases are opened once, as folders and
without following a link, with FILE_NO_LINKS: every confined lookup
through them refuses a symbolic link anywhere in the path (-ELOOP, as
Linux's RESOLVE_NO_SYMLINKS), so a link someone plants in a folder the
job reaches can't send a write elsewhere inside the base (the kernel's
tree delete opens its base the same way). Links the job copies are
read with lstat/readlink and made, never followed. The kernel test
`transfer_engine_works_on_ram_and_fat` runs `transfertest` on the RAM
file system and the FAT32 test disk.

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
  queues a job and, with `--wait`, follows it to the end (Ctrl+C cancels
  it); `delete --trash` moves to the Trash. `transfer list` and
  `transfer show [--files] ID` print the state, also as JSON (`--json`);
  `transfer pause|resume|cancel ID` act on a job; `transfer cancel
  --remove ID`, `transfer undo [--wait] ID` and `transfer sums ID` came
  in TR5 (section 15). `cp` and `mv` stay
  simple, plain commands that copy themselves (they also work in the
  rescue console, where there is no session and so no transferk).
- **Apps** use a small client library (`user/transfer/client.h`, TR2;
  in the SDK with TR4): start a job, watch it, decide, pause, cancel.
  The same calls are bound for Lua, C# and Rust like kui's.
- **Settings > Storage > Copying and moving** (TR4, TR6; section 16):
  what a taken name does, "Verify copies", and "Notify me when all
  transfers are done" (K821, below in section 16).

## 6. A home for people and AI (docs/AI.md 3.1)

- **Honest machine-readable state.** Every job, file and reason can be
  read as JSON (`transfer list --json`, the client library).
- **Narrow permissions.** An agent may ask for a job only for paths its
  grants cover (docs/AGENTS.md), and every agent's job waits for the
  person's yes before anything is done (section 16). Each agent's job
  is marked with the agent in the window. The person can pause or stop
  it; the agent can't resume what the person paused, and a job whose
  grants are taken back is held at once (K818). Action records in the
  kernel's agent log are later (K818's remainder).
- **Clear refusals.** A refused job or file says which rule refused it.
- **Undo** (section 4).

## 7. Security

- transferk runs as the person, so it can do nothing the person can't.
  The kernel's permission checks are the gate. There are no root jobs.
  Copying as root stays with the root dialog, and is a debt row if
  wanted.
- Requests come over a port. The kernel records each message's sender:
  its pid, account and agent (K1, `SYS_PORT_RECEIVE_WHO`), taken when the
  message is sent, so a program can't claim to be someone else. transferk
  serves only its own account; an agent of the person may look, ask
  for a job (which waits for the person's yes) and control its own
  jobs (TR6, section 16). Its port is never published by name: the
  desktop hands it out (section 12).
- Paths are canonicalised (`path_resolve`). A folder is never copied into
  itself. A volume is never moved. Every `paste_problem` rule stays.
- The protocol and the journal get fuzzers. TR2 is reviewed by a fresh
  agent (security and concurrency).
- **Sealed journals (K814).** The journals sit in the person's settings
  folder, which their programs - and an agent with a write grant there -
  can write. Every journal write ends with a seal line, an HMAC-SHA-256
  under a key only transferk holds, so a journal planted or edited by
  anything else is refused at start (section 12).
- **Undo acts only on the file it checked (K820).** An undo's removal or
  move back carries what the check saw (size and modified time to the
  nanosecond) to the kernel, which judges it under the volume's lock with
  the change itself (`FILE_BENEATH_UNLINK`/`RENAME` with an expectation);
  a move's source is deleted the same way. A file written after the check
  is kept and reported as changed.

## 8. Tests

- Host tests for the engine: the journal, deferral, the conflict rules,
  retry timing, the pipeline. They build with ASan and UBSan.
  `make transfer-host-test` (journal and rules) and
  `make transfer-engine-host-test` (the engine on an in-memory disk:
  copies, moves on one volume and across two, deletes, every decision,
  retries and their timing, pauses for a full or gone disk and the
  breaker, a file changing while copied, verify catching a bad copy,
  case-blind and FAT names, a folder that can't be listed, cancel, the
  reader thread, 2,000 files with a conflict at file 20, and a crash at
  every journal write of a copy and of a move, each resumed to the same
  end).
- KTESTs and fault injection:
  - pull the USB stick in the middle, and see it come back and resume;
  - fill the disk;
  - kill transferk in the middle, and see it resume from the journal;
  - a file that can't be read (set aside, the rest done);
  - 10,000 files with conflicts at file 20.
- The window: `--selftest` and golden images. Benchmarks before and after.
- The Legion: the owner copies a large folder to and from a USB stick,
  pulls the stick, and checks the resume.

**What TR1 has (26 December 2026).** `make transfer-host-test` (the
journal and the rules) and `make transfer-engine-host-test` (the engine
on the in-memory disk, 738 checks) with ASan and UBSan; KTEST
`transfer_engine_works_on_ram_and_fat`; two fuzzers
(`make fuzz-transfer`, `fuzz-transfer-quick` in `make test`): the
journal reader, and the engine resuming a hostile journal with a fault,
checked never to act outside its job. The second found a real bug at
once: an -ENODEV from asking a root's volume was taken for "another
volume", and the job went on with an unopened root and an unset volume
name (fixed; test `test_root_without_volume`). After the fix, a million
runs in ten minutes found nothing. The benchmark `fs.transfer`
(docs/BENCHMARKS.md): a big file goes faster through the engine than
through a plain loop (the reader thread overlaps reading and writing);
verify costs BLAKE2b twice; small files cost 3.7 times a plain loop's
time on QEMU (K813).

## 9. What Kovalen can't honestly offer yet

- Copying inside the disk without reading the data into memory (copy
  offload, reflinks): none of Kovalen's file systems has it.
- Writing to NTFS: it stays read-only by rule.
- Copies across the network: not until there is a network file system.

## 10. The independent review (26 December 2026), and what changed

A fresh agent reviewed sections 1-9 and journal.c/policy.c against the
code. Each finding was checked against the code; all were true. Each
row below changes the design as written above. Where it disagrees with
an earlier section, this section wins. Rows that need a kernel change
go to the owner first (section 11).

| # | Finding | The fix (now the design) |
|---|---|---|
| C1 | A move could delete its source before the copy's rename was on the disk | The order for every file of a move: data synced -> renamed -> the destination folder synced -> `done` in the journal, synced -> verified -> the source deleted -> `moved` in the journal. A `.kpart` whose source is gone is never deleted: it is offered to the person |
| C2 | A resume could take any file of the same size and time as "ours" | Ownership is proved by name, not by time: a `try ID` record is synced before each rename, and only a name the job tried can be found as its own. A move never deletes a source on a "found" file without comparing checksums |
| C3 | An agent's job would run with the person's full rights (transferk is not the agent) | An agent's job runs in a worker started as that agent (`AGENT_SPAWN`), so the kernel judges every path against the agent's grants. The kernel must also say who sent a request: its port messages get the sender's uid and agent id (kernel request K1) |
| C4 | A journal anyone can write would be carried out as an order | Journals live in transferk's own guarded folder (like the security store's guard), never in `~/.config`. The `job` record names who asked (the person or an agent). A resumed job's requester is checked again; a resumed delete job asks the person first |
| C5 | Same-folder copies, and `Readme`/`README` copied to FAT/exFAT, conflict with the job's own files; with Replace or a move, data is lost | Nothing the job made itself is ever replaced. A copy into its own folder is named "x - Copy" as today. For a case-blind destination the walk folds names, and a pair that would collide is set aside as "the same name on this disk" before anything is copied |
| I1 | `.NAME.kpart` breaks on long names and collides between jobs | The temporary name is `.kt-JOB-ID.kpart` (fixed length), opened with FILE_CREATE \| FILE_EXCLUSIVE |
| I2 | FAT keeps times in 2 s steps (1980-2107), so a copy's time never matches an odd-second source | Times are compared at the destination's precision (2 s on FAT, as robocopy /FFT does). A time that can't be set is a warning, not a failure. Ownership comes from C2, not from times |
| I3 | A pulled stick would set thousands of files aside one by one, or retry each for 21 s | After any error, the job's source and destination roots are probed (stat, `fs_info`, and the volume's identity kept in the job record). A root gone, read-only, or another volume pauses the whole job. A breaker pauses it after 8 destination failures in a row. A job never resumes onto a different volume |
| I4 | Writes a stick took just before a drop can be lost (K711) | After a drop on the destination, the files done in the minute before it are compared by checksum (their sources still exist) |
| I5 | Replace follows a link at the destination, and lstat-then-replace races | A link at the destination is never replaced through: it is removed - only while it is still that link, judged with the removal (FILE_UNLINK_LINK, K1453) - then the new file is renamed into place, never replacing. Each decision keeps the size and time it was made on, and they are checked again just before the replace. Kernel requests K2 (a no-follow replace) and K3 (a confined lookup for user space, like the kernel's `vfs_open_beneath`) |
| I6 | "Replace all similar" would also replace newer files | A choice for many files is applied as a rule, judged file by file with a fresh lstat ("replace the older ones" replaces only older ones) |
| I7 | A file that changes while it is copied would be moved anyway | Size and time before and after each file. If they changed, the file is tried again; a move never deletes such a source |
| I8 | TR4 would put Files' moves on transferk before verify exists (TR5) | Verify moves into TR1/TR2. Until it is there, cross-volume moves keep today's behaviour |
| I9 | Any program could publish the port name `transferk` first; a port message holds 256 bytes | The name is reserved for the program started from /bin/transferk by sessionk. Requests too big for a message travel in shared memory or an attached handle. The engine never waits on a slow client |
| I10 | Each FAT rename costs one or two whole-device syncs | Measured in TR1. If it is the bottleneck, FAT gets a batched rename (all new entries, one barrier, then the old ones freed) |
| I11 | A big file restarts from 0 after an interruption | A big file's `.kpart` is kept with a synced offset in the journal. On resume its tail is checked against the source, and the copy goes on from there (as robocopy /Z and rsync --partial do) |

Minor points, now part of the design:
- **Memory:** only running jobs are in memory. Compaction is streamed, and a journal's size is capped.
- **Pre-checks during the walk:** free space, FAT's 4 GiB limit, the length of destination paths, and names FAT can't hold (`:*?"<>|`, a trailing dot or space; "Rename" becomes a choice for them).
- **Undo for Replace:** the replaced file goes to the Trash (an owner choice, section 11).
- **A Trash op** is added to the job ops.
- **Logout:** transferk pauses its jobs cleanly within logout's 3 s.
- **One owner thread:** one thread owns a job's state; other threads send it requests.
- **Verify** reads past the block cache as well as the page cache.
- **"Same disk"** means the physical disk of either the source or the destination.
- **Hard links** inside a job are kept as hard links where the destination allows them.
- **Unicode:** names are compared byte for byte (no normalisation; this is written down so it is a known rule).

## 10b. The fresh security review of the engine (26 December 2026)

A fresh agent that hadn't seen the design reviewed engine.c,
pipeline.c, journal.c and engine_kovalen.c. Each claim was checked
against the code:

- C-1, a link inside a base followed in the middle of a path: **true.**
  FILE_NO_LINKS (above); KTEST
  `beneath_with_no_links_never_follows_a_link`.
- C-2, the job replacing its own output when two sources share a
  name: **true.** An index of the destination names the job placed;
  such a name waits as "same name".
- I-1, the Trash given a path, and a USB stick's old files moved to the
  home disk: **true.** The hidden `.old` name and its check; kv_trash
  takes only that name and refuses another volume (-EXDEV).
- I-2, a link's Replace unchecked: **true.** Links are placed like files.
- I-3, I-7, a move's last steps failing the job or deleting the source
  of a link first: **true.** Tried again or kept and counted.
- I-4, a delete with a skipped child never finishing: **true.**
- I-5, waiting files counted in the free space needed: **true.**
- I-6, a same-volume move with no `try` record: **true.** Written and
  synced before the rename; the crash test now runs on one volume too.
- I-8, a hostile journal's top names: **true.** Checked in te_open.
- I-9, records appended to a cut last line: **true.** Rewritten whole.
- I-10, the doc behind the code: **true.** This section.
- Minor ones, all true and fixed with tests: a pause needing two
  resumes; `try` written after `aside` by tj_write_all; a missing
  source pausing the whole job; a vanished name tried forever; a source
  swapped for a device read; error numbers above 4095; the temporary
  name's length; a moved folder counted twice; stale base entries; left
  `.kpart` files of a resumed job (removed when it finishes). Debt
  (needs file identity in the kernel): the verify read the copy back
  by name, not by the handle it wrote (K811, fixed with `FILE_SAME_AS`);
  and two identical sticks (same label and size) looked like one volume
  (K812, fixed: the volume's identity carries its serial number, the
  FAT/exFAT volume id or ext4 UUID's word that `VOLUME_LIST` reports).

Each fix has a host test (736 checks) and the kernel tests ran on 1 and
4 CPUs.

## 11. Kernel changes and choices for the owner

The fixes above need four small kernel changes. None goes in without the
owner's yes:

- **K1:** port messages carry the sender's uid and agent id.
- **K2:** `SYS_FILE_REPLACE` gets a no-follow flag.
- **K3:** a confined lookup for user space.
- **K4:** the verify read-back from the disk itself (the open point in
  section 4).

The owner also decides whether a replaced file goes to the Trash.

**Done so far:**

- **K1** (SYS_PORT_RECEIVE_WHO = 98, `struct port_message_who`): the
  kernel records the sender's uid and agent when a message is sent. It is
  a new call, so programs built for the 16-byte `port_message_info` keep
  working. The kernel's own messages say root and no agent.
- **K2** (SYS_FILE_REPLACE's third and fourth arguments; every library
  passed 0 there): `FILE_REPLACE_NOFOLLOW` refuses a link as the target
  (-ELOOP). `FILE_REPLACE_EXPECT` replaces only while the target still has
  the size and modified time, to the nanosecond, that the decision was made
  on (-ESTALE), checked under the volume's lock. The engine reads the time
  with `FILE_TIMES_FGET` on its own confined open of the target. EXPECT is
  only as fine as the format's clock: FAT keeps 2 seconds, exFAT 10 ms. On
  those, a file rewritten to the same size within one tick passes. A name
  replaced onto itself changes nothing but still gets these checks.
- **K3** (SYS_FILE_BENEATH = 99, abi/file.h "BENEATH"): open, stat,
  mkdir, delete, rename and replace with paths below an open folder,
  never out of it. These are the kernel's confined lookups, plus two new
  ones, mkdir and rename/replace (`vfs_mkdir_beneath`,
  `vfs_rename_beneath`). Each name is checked again under the volume's
  lock. A replace never follows a link at the target. The engine opens
  the destination folder once and does all its work below it.
  Three more ops followed for the engine (SYMLINK, READLINK, CHMOD), so
  that a link is copied as a link and a file's permissions are kept
  without a path call that could be redirected. chmod never follows a
  link at the last part (-ELOOP).
- **K811** (`FILE_SAME_AS`, abi/file.h BENEATH): `FILE_BENEATH_OPEN`
  with this flag takes in `b` the handle of an open file, and the file
  reached must be that very file - the same file system and the same
  file as file locks name it (`vfs_file_identity`: ext4's inode, the
  driver's node on FAT, exFAT and RAM) - else -ESTALE and nothing stays
  open. Only with the confined open; a plain open refuses the flag.
- **K4** (`FILE_FROM_MEDIA`, abi/file.h): an open for reading only whose
  reads skip the page cache, and whose file DATA comes from the disk itself
  (`block_read_file_data`, block.h). FAT, exFAT and ext4 call it at their
  data reads only. Their bookkeeping (FAT sectors, extent blocks, folders)
  still goes through the block cache, and exFAT does not keep a cluster it
  read this way. Another volume type on a disk refuses the flag (-ENOSYS);
  RAM file systems need nothing. Such an open is never mapped
  (`page_cache_get`: -EINVAL). This closes the open point under "Verify"
  above: the read-back comes from the disk itself.
  The first version sent ALL of the thread's block reads around the
  cache. The fresh review found that the drivers then kept the disk's
  older copy of their bookkeeping, and could write it back over newer
  changes. The KTESTs `file_from_media_never_disturbs_{exfat,fat32}_bookkeeping`
  blank the on-disk FAT while the cache holds it. Under the first version
  they fail; now they pass.

**The owner's answers (26 December 2026):** all four kernel changes, K1 to K4. Each gets its own tests and a fresh security review. A replaced file goes to the Trash, so Replace can be undone. On ext4 that is a hard link; elsewhere it is a move into the Trash.

## 12. transferk, the service (TR2)

transferk is the person's transfer service: one program per session,
started by the desktop, running as the person. It holds the queue,
runs each job's engine on a thread of its own, and answers programs over
a port. The code is in three parts:

- `user/transfer/service.c` (`service.h`): the queue, the jobs' states,
  who may ask what, and the handover between the main thread and the
  jobs' threads. It calls the system only through `struct ts_os` and each
  job's `struct te_fs`, so it is host-tested with fake ports
  (`make transfer-service-host-test`, ASan/UBSan and ThreadSanitizer).
- `user/programs/transferk/main.c`: the Kovalen side (ports, shared
  memory, the journal folder, disks, threads) and the message loop.
- `user/transfer/client.c` (`client.h`): what programs call. Every call
  waits for its answer and returns 0 or an errno; a refusal also gives
  its rule and words.

**Finding it.** No port name is published: names are first come, first
served, so a program that took the name first would receive everyone's
jobs. The desktop starts `/bin/transferk` as its child and keeps the port
transferk sends it (`WM_TRANSFER_PORT`), but only from the pid it
started. A program asks the desktop with `WM_TRANSFER_CONNECT` and gets
the port, SEND only, in `WM_EV_TRANSFER_PORT` (or -EAGAIN while
transferk is starting). If transferk ends, the desktop starts it again
(at once after a long run, else after 1, 2, 4 ... 60 seconds). At log
out the desktop stops it; its jobs wait in their journals for the next
session. transferk also watches the desktop's port in the same wait as
its own, and stops the moment the kernel reports it hung up (the
desktop ended, however it ended), so a crashed desktop's transferk
makes way for the next one's at once. (Until 27 December 2026 it pinged
every 2 seconds; the stray transferk that left behind for up to 2 s
showed in the full test's process and memory counts.) One
transferk per person: at start it looks at the process list, and if a
running transferk from the boot image of the same account has a lower
process id, it stops (exit 3). It holds no file open while idle: a lock
file held for life pinned /config, so Keep files could not move /home
and /config onto the encrypted volume (found by the full test, 27
December 2026; K822). Test mode (`--test-port`, its own `--config`
folder) keeps the folder lock `.lock`, and a second one there stops
(exit 3).

**Who may ask.** Every message is checked by who the kernel says sent it
(K1, `SYS_PORT_RECEIVE_WHO`), never by what the message says:

1. A program says hello first, with its port attached (the only way
   transferk can answer it). At most 32 programs at once; `tc_close`
   says goodbye (`TX_GOODBYE`), and when the table is full transferk
   sends each program "still there?" (`TX_EV_ALIVE`, ignored by
   programs): a program that ended without a word gives its place back.
2. Only the person's own account is served. Another account's hello is
   answered with `TX_RULE_NOT_YOURS` and its port dropped.
3. An agent of the person may look (hello, list, items, paths, watch)
   at its own jobs and those inside its folder grants (K1452), ask for a
   job and control its own (TR6, section 16).
4. Every message has its exact size and the version; anything else is
   `TX_RULE_BAD_MESSAGE`.

**A new job** (`TX_JOB_NEW`) carries its paths in shared memory: a count,
then the destination and the sources, each ended by a 0 byte. transferk
copies the memory before checking it, so the sender can't change it
meanwhile. Each path must be absolute and clean (no "." or "..", no
double slash), no source may be "/", and the destination may not be a
source or below one (`TX_RULE_INTO_ITSELF`). The job's journal is written
and synced BEFORE the program hears "made": from then on, the job survives
a crash of transferk or a power cut.

**The queue.** Jobs that share a disk (the device of the destination and
of each source, partitions of one disk counted as one) run one at a time,
in the order they came. Jobs on different disks run side by side. A job
is QUEUED, RUNNING, PAUSED, WAITING (only files that wait for the person
are left), or ended: FINISHED, CANCELLED, FAILED. A failed job's end is in
its journal too (`end 3 ERRNO`, K1455), so a restart lists it as failed
and never runs it again. Memory running short is not a failure: the job
pauses ("Out of memory", ENOMEM) and the person resumes it; a record lost
to it in memory is made good on resume by writing the journal whole
(safe saving), so the journal never has a hole. Ended jobs stay listed
(their summary only) until forgotten; past 32, the oldest go, with their
journals.

**Threads.** A running job's thread alone touches its journal and engine.
The main thread meets it only under one lock, through a snapshot of its
progress, a mirror of its waiting files (kept by the journal's change
hook) and an inbox of decisions that the engine takes at the start of its
next pass. The inbox holds at most the waiting files and 256 more; past
that a decision is refused (`TX_RULE_NOT_NOW`) until the pass has taken
them. Pause and cancel are the engine's own atomic requests, and both are
also kept under the lock: a request that comes while the thread is still
opening the job's folders (te_open sets the engine up afresh) is applied
when it is done. When a job is not running, the main thread owns it: a
decision for it is written to its journal and synced before the program
hears "made", and a job whose thread has just ended is reaped before a
request is answered, so the answer goes by what it really is.

**Restart.** At start, transferk reads every journal in
`/config/transfers/`. A job that hadn't ended resumes (queued again); one
the person paused (`N.paused` beside it) stays paused, and so does a
delete: a delete never goes on by itself after a restart, the person
resumes it (C4). A journal that is broken, has no sources, names another
job, has no `who` line, names another account or says an agent asked
(agents can't start jobs before TR6) is left alone and counted. A new
job never takes the number of any journal file there, loaded or not, so
nothing is appended to a file it didn't make. The folder is the person's
own settings folder, which their programs can write.

**Sealed journals (K814).** So that a journal there can't be planted or
edited by another program of the person's (an agent with a write grant
on Settings, above all), every write to a journal ends with a line
`seal <64 hex>`: HMAC-SHA-256, under the job's key, of every byte of the
journal before it except earlier seal lines. The job's key is
HMAC-SHA-256(program key, "Kovalen transferk journal 2\0" + scope +
"\0" + the job's number), so a journal can't be moved to another number,
and the scope - "real:/config/transfers", or "test:" and the folder for
`--config` and the selftest - keeps a test's journal from opening in the
real folder (review of K814). The program key
is the kernel's `PROCESS_PROGRAM_KEY`: HMAC-SHA-256 of a 32-byte secret
kept in the security store (`program-key`, made once, carried over from
the boot's own when the store first comes) with the account and the
program's path - given only to a program started from `/bin` (the
read-only boot image), never to an agent. Another program of the person
gets another key, or none. On reading, what follows the last good seal
(a write cut by a power cut) is dropped - also when the last seal itself
is bad but no seal follows it: a torn last write (a complete line whose
bytes didn't all reach the disk, as FAT's block order or delayed
allocation can leave) goes back to the seal before it, no worse than a
rollback. A bad seal with another seal after it, a journal with none,
or one whose first write is torn is refused and counted, and the file
left alone (a journal from before K814 too: its job is not resumed).
Before writing to a journal with such a tail, transferk cuts the tail
away (a safe replace). transferk keeps each job's last seal line as it
read or wrote it (its mark): a sealed append goes on only from that very
file - one put back to an older sealed copy while transferk runs is
refused, as is a file at a new job's number or a journal gone. A write
that reports an error may still have reached the disk whole (a USB or
ext4 error after the bytes): its seal line is kept as the mark's pending
one, and a file that ends with it is taken as transferk's own at the
next append; a reseal whose save reports an error is read back (K1457). The
program key can change during a session (the encrypted homes opened
under a session bring a store with a master of its own); transferk asks
for it again at most once a second while a job writes, and on a change
seals the journal afresh with the new key, so the next start opens it
(a save that fails keeps the old seal; it is tried again). A one-off
read error of the saved master is refused (asked again next time), never
taken for damage. What a seal can't stop across a restart: a journal
deleted, or replaced by an older sealed one of the same job, or a
finished job's sealed journal put back while its number is free (K900);
`N.paused` marks aren't sealed either (a mark removed resumes a paused
job, which runs as the person did ask it to).

**Cancel** stops the job between files and keeps what is done. Removing
what the job made, and undo, come with TR5.

### 12b. The fresh review of transferk (26 December 2026)

A fresh agent, not told the plan, reviewed the service, the client, the
desktop's part and the engine hooks for security and concurrency. 9
findings, checked against the code: 6 true, 1 true in part, 1 true and
harmless, 1 true and minor. All fixed with tests that fail without the
fix (host test 292 checks, ASan/UBSan and ThreadSanitizer):

1. A journal cut after its `job` line (no sources) crashed transferk at
   every start (NULL read). Now refused at load.
2. Journals are orders in a folder the person's programs write. True in
   part: a program of the person can delete their files anyway, but an
   agent's journal would go around TR6's grants. Journals without `who`
   or with an agent are refused; resumed deletes wait for the person; a
   guarded folder is K814.
3. Client places were never freed: after 32 programs, nothing more.
   Now `TX_GOODBYE`, and "still there?" probes when full.
4. A pause asked while te_open ran was lost (and at log out, the join
   waited for the whole job while the old transferk kept the lock).
   Now kept under the lock and applied after te_open.
5. A new job could take the number of a journal that didn't load and
   append to its file. Now the highest number of any file is skipped,
   and an existing file is never appended to.
6. The decision inbox had no limit. Now bounded (above).
7. The decision check passed the item's own kind as the destination's.
   Harmless (the engine refuses a file over a folder at placing). K815,
   fixed: the journal's aside record keeps what was found there (a 7th
   field, the kind; old 6-field records read as unknown), transferk and
   the window judge decisions by it (a folder in the way: Keep both or
   Skip, never Replace), and `TX_VERSION` 3 carries it.
8. A pause or cancel for a job whose thread had ended but wasn't reaped
   was answered as if it ran. Now reaped first.
9. Decisions for a job that wasn't running stayed in memory until it
   ran again. Now written and synced before the answer.

The service fuzzer, given real conversations and journals planted at
start as seeds, then found a copy from an empty list of waiting files
(a 0-byte memcpy from NULL, undefined behaviour; fixed, with a check).

## 13. The Transfers window and the panel item (TR3)

The owner chose the layout (option B with a queue for every file, drawn
as "B2", 26 December 2026): sections on the left (Running, Waiting for
you, Queued, History) with the chosen section's jobs under them; on the
right the chosen job's numbers, its Pause and Cancel, the set-aside
files grouped by reason with a decision "for all", and the job's files,
each with its own state and buttons. **The other files always go on.**
The owner approved the window as built (26 December 2026), with one
change from the drawing: the chosen section's jobs are listed in the
sidebar, under the sections.

**Per file** (the owner's words, 26 December 2026):

- **Stop**: the file being copied stops, its half-copy is removed, and
  it is set aside as "Stopped by you" (reason `TJ_REASON_STOPPED`,
  decisions Retry or Skip): Retry puts it back in the queue.
- **Skip**: the file is never copied (`done` with `TJ_DONE_SKIPPED |
  TJ_DONE_BY_YOU`, "Skipped by you"). For the file being copied it is a
  Stop that ends as skipped.
- **Undo**: takes back a Skip while the job hasn't ended (journal line
  `unskip ID`, files and links only).
- **Last**: a waiting file goes after all the others. It is in the
  job's journal (`later ID`, K816, 30 December 2026): a restarted
  transferk (a crash, a new session) sends it to the end again and the
  window shows it so. In a running job the record goes out with the
  next item's; for a job that doesn't run it is written and synced
  before the window hears "done".

Folders have no buttons (their files do). The filter shows All, Left to
do (not done) or Set aside. The buttons are refused ("still finding its
files") until the job has listed every file: a walk cut short is done
again and numbers the files afresh, so a choice for an old number would
land on another file; the choices queued for the old numbers are dropped
when a walk begins again.

**How Stop and Skip reach the worker.** The engine publishes the item it
is about to work on (`item_now`, sequentially consistent) and then reads
`actions_pending`; the service stores an action and then sets
`actions_pending` (also sequentially consistent) and reads `item_now`.
One of the two always sees the other: either the worker applies the
action at its next item, or the service sees that the file is the
current one and asks the engine to stop it (`te_request_stop`). After
publishing, the worker checks the file's state again, so a Skip that
lands between the two is never lost. Before publishing, the worker drops
any stop left over (one that came as the file ended, or for a Skip both
sides took): a stop is meant only for a file seen as current, so a file
put back by Undo or Retry is never stopped by an old one. A Stop and a Pause asked together
both hold (the file is set aside or skipped first, then the job pauses;
before stage 2's test this lost the Skip).

**What the window reads.** `TX_FILES` (agents may read it) returns up to
256 rows of the chosen filter from a row index (the window asks for the
rows in sight), with how many pass each filter (`TX_FILTER_ITEM`, K931:
one item by its number instead, `from` being the item); transferk keeps a
compact mirror of every job's files (size, parent, name, state, the Last
mark) for it. `TX_FILE_ACT` is the person's Stop, Skip, Last and Undo;
agents are refused (rule `TX_RULE_AGENT`). Every button in the window
that changes something is `KUI_PERSON_ONLY`, refused again in the
window's update for anything but the person, and a refusal shows
transferk's own words and rule. A press names its file, not its row
(audit 17 M2): a file's button carries the file's item number, a "for
all" button its reason, and the window looks the file up again when it
handles the press - refused with "press again" when the file is no
longer in sight or no longer offers that button (the rows are read again
every 250 ms while a job runs, and a refresh can come between the press
and its handling). The job's buttons act only on the job the window last
showed; Pause and Resume are separate messages, refused when the job is
no longer in that state; Cancel's "Keep what is done" goes only to the
job the question was about. The rows are keyed by item, so the keyboard
and an agent's ids follow the file. The window reads the job
list and the rows at most every 250 ms while a job runs and every 2 s
otherwise, woken by transferk's progress on its port (`kui_watch`).

**The panel item** ("transfers", before the bell; Settings > Panel can
move or hide it) is shown only while jobs are active, with a count badge
in the accent colour, amber while a job waits for the person (section 2,
decision 3); a click opens the window, or brings the one the desktop
started to the front. The desktop watches transferk with the new
`TX_WATCH_STATES` mode (a job's state changes only: no wake-up per
progress step) on a port of its own (transferk's events never crowd the
desktop's port) and never waits for an answer: HELLO and WATCH go out,
replies are read when the port is readable in the main loop's one
`handle_wait`. Turning a states watch on sends every job that hasn't
ended once, then the answer with how many were sent of how many; only
if none was lost are the jobs not heard of dropped. A new job always
gets a place in the desktop's list (when it is full, an ended job's).
The desktop turns the watch on again every 30 s while jobs are active
and every 5 minutes while none is, which puts right an event lost to a
full port. The list's rules are a pure file of their own
(user/programs/desktop/transfer_jobs.c, host-tested). A panel item missing from a saved order
(a panel arranged before TR3) goes before the item that follows it by
default, so Transfers lands before the bell, not past the desktop strip.

**Tests.** Engine host test (per-file actions on the in-memory disk,
with and without threads, crash replay, the between-items Skip, Last's
order, Undo's refusals); service host test (the list and filters,
paging by row, every refusal, an agent may read but not act, Stop/Skip
of the current file with a Pause, Last ordering, Retry, the states
watch); the service fuzzer with the two new requests; `transfers
--selftest` against a fake transferk (words, model, every button as a
person and as an agent, six golden pictures: dark, light, 150%, high
contrast, the set-aside filter, no service); the shell scene (the badge,
blue and amber); Settings' panel page; the panel items host test.

### 13b. The fresh review of TR3 (26 December 2026)

A fresh agent reviewed the three stages (security and concurrency). Every
claim was checked against the code; all true. Fixed, each with a test
that fails without the fix:

1. A stop was never cleared when it came too late: asked as the file
   ended, or for a Skip both sides took at the file's start, it stopped
   the file's next run (after an Undo the file was skipped again, the
   Undo lost; after a Retry it was set aside as stopped). Now dropped at
   each item's start (engine host test: a planted stale stop, Skip and
   Stop).
2. The desktop's list held at most 64 jobs and threw a new one away when
   full; with transferk dropping ended jobs without a word, and the
   desktop asking again only while jobs were active, a running job could
   stay off the panel. A watch's answer could also be lost to a full
   port, or come after a lost job message and make the list forget a
   live job. Now a new job always gets a place, the answer says how many
   jobs were sent of how many and the list forgets only when none was
   lost, a states watch is told only of jobs that haven't ended, and the
   watch is turned on again while idle too (transfer_jobs host test;
   service host test with a full port).
3. Per-file choices made while a job was still listing its files were
   kept by item number; a walk cut short and done again numbers them
   afresh, so a Skip could land on another file. Now refused until the
   walk is done, and queued choices dropped when a walk begins again
   (service host test: a planted journal cut during its walk).
4. (Minor.) A move's last steps took a stop of the file for a pause of
   the job. Now only the job's cancel or pause end them there; a stop
   that comes after the copy is whole changes nothing (engine host test:
   a stop as the source is deleted).
5. (Minor, not changed.) TX_FILES scans every item under the lock for
   its page; a program of the person can slow its own transfers with it.
   Noted with K817's per-job record.

## 14. Files, the desktop and the `transfer` command on transferk (TR4)

The owner's decision (26 December 2026): **a paste or drop whose name is
taken asks at the end** - the clashing files are set aside, the rest is
copied, and Files says how many wait; Replace (the old file to the
Trash), Keep both and Skip are chosen per file, in Files or the
Transfers window. (Today's silent "x (2)" stays only where it is the
rule: the Trash, Restore, and a copy into its own folder, "x - Copy".)

**A setting since** (owner, 26 December 2026): the person chooses, in
Settings > Storage > "When a name is taken" (`[files] name_clash` in the
`system` settings domain, user/include/system_prefs.h): **Ask me** (the
default: as above) or **Rename** (the copy gets "name (2)", "name (3)"
... at once, transferk's "keep both"). Files reads it at each paste or
drop; the desktop will in step 4.

**What transferk gains for it.** Files' own engine does five things;
transferk did three (copy, move, delete). The Trash ones become flags on
those ops, so they get the engine's journal, resume, verify and fault
handling instead of a second engine:

- `TJ_TRASH` on a **move** (Move to Trash): the destination is the
  person's Trash (`~/.Trash/files`, the freedesktop layout trash.c
  keeps); a taken name always keeps both. Before a top item is placed,
  its note (`info/NAME.trashinfo`: where it came from, when) is written
  whole and synced, so the item is never in the Trash without one; a
  note left by a failure is stale and harmless (its name is free in
  `files/`, so the next item of that name writes over it, and Empty
  Trash sweeps it). From another volume the move is the engine's copy,
  verified, then the original deleted - as any move.
- `TJ_RESTORE` on a **move** (Restore): the sources are in the Trash,
  the destination is the folder they came from (made again if it is
  gone, by transferk, as the person), and each source goes back under
  its old name (`as INDEX NAME`, a new journal record after the
  sources; a taken name keeps both). After a top item is moved its note
  is removed. Files starts one job per folder of origin.
- `TJ_TRASH` on a **delete** (Empty Trash, and deleting inside the
  Trash): after each top item is deleted its note is removed; at the end
  notes without their file are swept.

transferk accepts these flags only with the person's own Trash, so a
program can't use them to write notes elsewhere or to pass a move out of
some other folder off as a "restore" (`trash_rules` in service.c; struct
tx_paths in protocol.h):

- a `TJ_TRASH` move gives the destination as `""` and transferk puts in
  the person's Trash; no source may be the Trash, in it, or above it;
- a `TJ_RESTORE` move's sources are each directly in the Trash's
  `files/`, its destination is not in the Trash, and it is `named`:
  each name to restore as (after the sources in the shared paths:
  `count` names, "" for its own) is a plain file name;
- a `TJ_TRASH` delete's sources are each directly in `files/`;
- only these three: not a copy, not both flags, the moves with "keep
  both". Anything else is refused with `TX_RULE_TRASH` and the reason in
  words; an account without a Trash gets `-ENOENT`, `TX_RULE_TRASH`.

transferk learns the Trash at start (`ts_init`'s `trash_files`, from
trash.c's `trash_folder`); the folder above `files/` (with `info/`) is
"the Trash" for these rules.

**Names for any copy or move** (step 3): `tx_job_new.named` (a byte that
was reserved) says `count` names follow the sources, for a copy or a move
too, not only a Restore: an Undo moves things back under their old names,
and a copy into its own folder is "x - Copy". A name that isn't a plain
file name is refused (`TX_RULE_BAD_PATH`), names on a delete or a Restore
without them are malformed (`TX_RULE_BAD_MESSAGE`).

**What Files needs back.** Undo needs each pasted or trashed item's final
name: `TX_FILES` gains `TX_FILTER_TOPS`: the job's top items, each
record's `name` its name at the destination (a kept-both "x (2)" too)
and `top` the source it came from. It answers while the job runs (the
mirror keeps a top item's destination name when it differs) and after
it has ended: at the end the top items are kept (`tops_keep`, at most
4,096, in a compact list), and for a job read back already ended they
are taken from its journal, so Undo works after a restart of transferk
too. The other filters still answer only while the job runs.

**Folder handles.** The engine held two open folder handles per source
(its folder, and for a move on one volume the folder above it and the
destination). A Kovalen program has 128 handles, so a paste of a few
hundred selected files would have failed with `EMFILE`. Now sources in
one folder share their folder's handles and rename plan (`base_owner`),
and a job's sources may come from at most `TX_SOURCE_FOLDERS_MAX` (8)
folders (more: `-E2BIG`, `TX_RULE_FOLDERS`; the client library splits a
longer list by folder in step 5). Files and the desktop always give one
folder's selection.

**The steps** (each with tests; a fresh review at the end):

1. The engine and the journal: the flags, `as`, the notes (host tests
   with crashes at every step; the Kovalen backend; KTEST).
2. transferk and the protocol: the flags' rules, the person's Trash,
   Restore's folders, `TX_FILTER_TOPS`; client calls. **Done**
   (26 December 2026): the rules above; Restore makes the folders it
   goes back to (one by one from the deepest that is there; a file in
   the way pauses the job with `ENOTDIR`); `tc_job_new_named`; shared
   folder handles. Tests: service host test 482 checks (each Trash rule,
   the three jobs end to end with their notes, the top items live, after
   the end, after a restart and paged, 300 sources in one folder, 8
   folders mixed, 9 refused; each fix failing its test when switched
   off), the service fuzzer with a Trash seed and the Trash in its
   world, transferk's self-test running the three jobs on Kovalen.
3. Files on transferk: its jobs.c replaced; the status bar follows the
   job; "N wait for you" opens the Transfers window; Undo from the top
   items; its self-test against a real transferk in the KTEST. **Done**
   (26 December 2026). Files' jobs.c is now transferk's client: it
   checks first what Files always checked (into itself, onto itself;
   whether a copy fits), splits the work into one transferk job per
   source folder (and per destination, for an Undo; `TJ_SOURCES_MAX`
   sources each), follows each (its progress in the status bar; Esc
   sends `TX_CANCEL`) until it ends, waits or pauses, and reads its top
   items into the results Undo and the selection always used. A job that
   waits for the person or paused: the status bar says "N wait for you
   in Transfers" (or why it paused), the Transfers window opens (the
   desktop's `WM_TRANSFER_SHOW`: the window it starts and trusts), and
   Undo records nothing for it (what it did isn't settled). Without
   transferk nothing is done and the job says so; there is no second
   engine. The name-clash setting above. `transferk --trash DIR` (with
   `--test-port` only) gives a test its own Trash; Files' self-test
   starts its own transferk with its journals and Trash in the test's
   tree and runs every job through it (copy, "ask" leaving 2 waiting and
   the old file untouched, "rename", "x - Copy", move, delete, Trash,
   Restore into a folder made again, delete in the Trash with its note,
   Empty Trash, no transferk), plus the window tests.
4. The desktop's drops and pastes on transferk; its jobs.c removed.
   **Done** (26 December 2026). The split-and-follow logic Files had is
   now a library, `user/transfer/batch.c` (`tb_run`: any list of items,
   each with its own op, rule, flags, destination and name, sorted into
   groups of one folder and one destination, run as transferk jobs of
   `TJ_SOURCES_MAX`, followed until each ends, waits or pauses, and where
   every item went read back; `tb_free_name` for "x - Copy" and the
   "rename" setting's "x (2)"). Files and the desktop both use it; step
   5's command and the SDK will too. The desktop's jobs.c keeps its queue
   and progress boxes, but its workers are transferk clients now (one job
   at a time: all of them write to the desktop's disk, where transferk
   runs one at a time anyway); files that wait for the person (a taken
   name, with "ask") are said and the Transfers window opens; the setting
   is read when the job is made. (Delete on the desktop first stayed a
   rename into the Trash on the spot; the review in 14b moved it onto
   transferk too.) Found by the desktop's self-test: transferk knew a
   program by its process only, so a second connection from the same
   program (a copy's worker beside the panel's watch) replaced the first.
   The header now carries the program's connection number
   (`tx_header.conn`, protocol version 2; the client library numbers its
   connections, the desktop's own watch is 0); transferk keys clients by
   process and connection. Tests: service host test 495 checks (two
   connections of one program each answered, a goodbye ending only its
   own; failing when keyed by process only), the desktop's self-test
   against its own transferk (one at a time, "ask" waiting, "rename",
   "x - Copy", a move, no transferk), Files' self-test on the library.
5. The `transfer` command (`copy|move|delete|list|show`, `--wait`,
   `--json`, `--verify`, `--conflicts=`), and the client library in the
   app SDK. **Done** (26 December 2026). `user/commands/transfer.c`:
   `copy`, `move`, `delete [--trash]` through the batch library (without
   `--wait` the jobs are handed over and the command returns, with
   `--wait` followed, a progress line in a terminal, Ctrl+C cancelling
   the job); `list`, `show [--files] ID` (what waits, with its reason in
   words; every file with `--files`) and `pause|resume|cancel ID`. A name
   that is taken follows `--conflicts=` or else the person's setting.
   Options that don't fit the action are refused (exit 2), not ignored;
   paths are checked first (a missing source, a destination that isn't a
   folder, a folder into itself, a move into its own folder); refusals
   come back with transferk's words. `--json` gives jobs, files, reasons
   and each item's result (`landed`). The batch library gained
   `queue_only` and `on_job` for this. The SDK: the bridge
   (`libkovalen-musl.a`) now holds `transfer/client.c`, `batch.c` and
   fileops' `path.c` and `free_name.c` (free_destination moved out of
   fileops.c, so the bridge needs nothing more of fileops);
   docs/APPS-SDK.md section 2 shows the use. Tests: the command's
   self-test against a transferk of its own (copy, keep-both, ask
   waiting with `show`, `show --json --files`, `list --json`, cancel and
   cancel twice refused, a queued copy landing, move, delete, Trash, the
   wrong paths and options, no transferk), KTESTs on 1 and 4 CPUs; a
   musl program calling `tc_connect`, `tb_run` and `tb_free_name` links
   against the bridge (checked by hand).

### 14b. The fresh review of TR4 (26 December 2026)

A fresh agent, not told the plan, reviewed TR4 (cc2098c to 467fe05:
engine, service, client, batch library, Files, the desktop, the command)
for correctness, security and concurrency. No outside review was given.
Each finding was checked against the code; all nine were true, and each
fix has a test that fails without it.

1. **Ctrl+C didn't cancel a `--wait` job.** The client's wait took the
   signal's `-EINTR` for "transferk is gone", so the command ended and
   the job ran on. True. The client's calls now wait through a signal,
   `tc_wait` returns `-EINTR`, and the batch library looks at its
   `cancelled` callback then. Test: the command's self-test copies 1,500
   files as a separate process, sends SIGINT once the job runs, and
   expects exit 1 and the job cancelled.
2. **One program could take all 32 client places.** True. A program
   has at most 8 connections (`TX_CONNS_PER_PROGRAM`), an agent's at
   most 2 (`TX_CONNS_PER_AGENT`); at the limit transferk first probes
   that program's places (`TX_EV_ALIVE`) and frees the dead, then
   refuses with `TX_RULE_TOO_MANY`. Test: service host test. (Audit 16
   added: one agent's programs together at most `TX_CONNS_AGENT_ALL`
   (4), every agent's together `TX_CONNS_AGENTS` (8), and a program of
   the person's that finds the table full takes the oldest agent's
   place.)
3. **Two writers in the Trash.** The desktop's Delete and Photos' Delete
   used fileops' `trash_put`, beside transferk's Trash jobs; both could
   pick one free name, and `trash_put`'s rename replaces, so an item in
   the Trash could be lost. Files' own tidy on an empty Trash could also
   remove the note of an item transferk was moving in. True, and worse
   than reported. The Trash now has one writer: the desktop's Delete is
   a job of its queue (`jobs_add_trash`, started at once), Photos' Delete
   a transferk job followed for at most 2 s (later: "is going to the
   Trash", Transfers has it), and Files no longer tidies by itself
   (transferk does after each delete in the Trash). So that a Delete
   doesn't wait behind a long copy, transferk runs the Trash's jobs
   (`TJ_TRASH`, `TJ_RESTORE`) beside the copies on their disk, one at a
   time among themselves. `trash_put` and its kin are for transferk's
   engine and the tests now (fileops.h says so). Tests: service host
   test (a Trash job ends beside a held copy; a second Trash job waits
   for the first; each half failing when its rule is switched off), the
   desktop's self-test (Delete starts beside a running copy and ahead of
   a waiting one, and lands in its transferk's Trash), Photos' self-test
   (no transferk: nothing moves, and it says why; with one: in its
   Trash).
4. **Journals skipped the rules when loaded.** A planted journal could
   carry a job the protocol would refuse. True. `journal_rules_ok` checks
   on load what a new job is checked for (sources, the Trash flags and
   their Trash, folders, into itself); one that fails is refused and
   counted. Test: four planted journals refused, a real Trash move kept.
5. **A plain job could write into the Trash.** True. Only Move to Trash
   puts things there (`TX_RULE_TRASH`, "Only Move to Trash puts things in
   the Trash."). Test: service host test.
6. **A version 1 client got silence.** True. Every protocol version
   keeps type, version and request as its first 8 bytes; a hello of
   another version is answered `EPROTO`, "Another protocol version."
   Test: an 8-byte v1 hello answered, a 6-byte one refused.
7. **An agent could open the Transfers window.** True, a nuisance. The
   desktop reads each message's sender agent (`port_receive_who`) and
   ignores `WM_TRANSFER_SHOW` from an agent. Test: the desktop's
   self-test (`transfers_show_allowed`).
8. **`transfer delete` of an item in the Trash left its note.** True,
   harmless. A delete in the Trash's files folder is an erase
   (`TJ_TRASH`, as Files does), so the note goes; `--trash-at=DIR` names
   a test transferk's Trash. Test: the command's self-test.
9. **A job forgotten before its end was read stopped the batch** as if
   transferk had gone. True, unlikely (32 ended jobs are kept). The
   batch notes it and goes on. Checked by reading.

### 14c. The desktop's copy box (29 December 2026)

The owner asked for more in the box a copy, move or Delete on the
desktop shows (icons.c `job_info`, dialogs.c `view_progress`):

- **The action and the item worked on**: "Copying report.pdf", "Moving
  ...", "Moving to the Trash ...". The name is transferk's: the batch
  library's `on_current` (batch.c `tb_current_name`) looks up the item
  `tx_progress.current` names with `TX_FILES` when it changes, at most
  four times a second, on the worker's own connection: by its number
  (`TX_FILTER_ITEM`, one record, K931, 30 December 2026), so the name is
  found whatever comes before it in the list (until then it read
  `TX_FILTER_LEFT`'s first page, which more than 256 open folders or
  files the person sent to the end could fill). While transferk still
  lists the items, or can't name it, the box says the first item given
  "and the rest" - what the person picked, not a guess. Names are
  outside text: the box shows them through `gfx_text_safe` (controls,
  direction and invisible characters become U+FFFD) and kui cuts a long
  line with "..."; the meaning tree has the whole line.
- **A bar**: by bytes once transferk's totals are whole (`counted`: an
  item is being worked on or done, so its walk is over), by items when
  there are no bytes; before that it is empty and named "Progress: not
  known yet" - never a made-up share. One desktop job can be more than
  one transferk job (one per group, batch.c); the counts then grow when
  the next job starts.
- **"3 of 12 items - 1.2 MB of 4.0 MB"** under it, and Cancel as before.
- **A small Transfers button** right of the bar: the panel's Transfers
  mark (kui 1.12 `KUI_MARK_TRANSFERS`; the panel itself draws it with
  `kui_mark_draw` since K932, one drawing), named and with the tooltip "Open
  Transfers", reachable with Tab; it opens the Transfers window as the
  panel's item does. Person-only, as `WM_TRANSFER_SHOW` (14b, 7).
- A Delete's box is titled "Moving to the Trash" (it said "Moving to the
  desktop").

Files shows its progress in its status bar, not in this box; since K930
(audit 18, 2 January 2027) its batch takes the same `on_current`, so the
line says "Copying report.pdf" too (the job's title only until transferk
can name the item; names with control characters made safe). Tests: the dialogs' self-test (the meaning tree,
the bar's value, the button's place, pointer and keys, an agent refused,
names made safe, Ctrl+C) and pictures (dark, light, high contrast, a long
name, waiting); the icons' self-test (`selftest_job_box`: every line and
share for known progress) and a folder of 1,500 small files copied
against the test's transferk (about a second in QEMU), every name seen
being one of its items and the totals whole. A copy shorter than about
half a second may end before its first name is looked up; its box (600
ms) wouldn't have shown either.

## 15. History, undo and checksum lists (TR5)

Verify itself came earlier: the design review moved it into TR1 and TR2
(I8), and K4 gave the read-back from the disk itself. Copies and moves
already hash every file while reading it (the pipeline's reader thread,
no extra pass), and a move or a verified copy reads the copy back from
the disk and compares. TR5 keeps what that proves and builds on it.

**The owner's answers (26 December 2026):** the history keeps 32 ended
jobs, as today (each with its whole journal: what it made can be
undone and checked later); undo never touches a file changed since the
job: it does the rest and lists what it left; checksum lists are written
in the b2sum format (BLAKE2b-512, "HASH  path" per line), so Linux's
`b2sum -c` and common Windows tools can check them too.

**What the journal keeps.** Two new records:

- `sum ID HEX` - the BLAKE2b-512 of a file the job placed (copied,
  moved by a copy, or found whole on a resume), as it was read. A move
  by one rename on the same volume doesn't read the file, so it has no
  sum; its undo is a rename back, which can't change the data either,
  and the file is compared by size and time instead.
- `old ID NAME` - a file this job replaced went to the Trash under NAME
  (the Trash gives a free name), so undo can put it back. The Trash now
  names it, and notes it as coming from, its real name (`trash_put_as`):
  before, it was named and noted by the job's hidden name
  `.kt-JOB-ITEM.old`, so Files' Restore would have put it back under
  that name.
- `left ID REASON ERROR` - only in an undo job: the item was left as it
  is, and why (`TJ_REASON_CHANGED`, `TJ_REASON_GONE`, a conflict for a
  taken name, an error). It is done (skipped), never set aside: an undo
  doesn't wait for the person.

**Undo** (a finished or cancelled job, once): transferk makes the undo
job from the ended job's journal, and the original is marked undone.

- A copy: every file it made is deleted if it is still what the job
  made (its size and checksum, read from the disk). A file it replaced
  is put back from the Trash after its replacement is deleted. Folders
  it made are removed once empty.
- A move: every item goes back to where it came from, under its old
  name, if it is unchanged and the old name is free; folders made again,
  the folder it came from too if it was deleted since (K1456: only the
  person asks for an undo; the folders are made through the job's own
  confined file access, and only on the volume the items came from - on
  another, or with that disk gone, the undo waits, "a folder or disk of
  this job isn't there"). A file a move across disks copied but whose source it never deleted
  (stopped or cancelled in between, or the source couldn't go) is still
  in the undo (K819): if its old place holds a file byte for byte what
  was copied (the job's sum), the copy is removed - checked as a copy's
  undo checks it, and deleted as a move deletes its source - and the
  original stays; the original is looked at once more (kind, size and
  time) just before the copy goes, and if it changed meanwhile the copy
  stays. An original changed since, or a copy changed since:
  both stay, and the item is listed as left.
- A Move to Trash: a Restore of what it put there.
- A delete for good can't be undone, and Empty Trash neither: refused,
  with the rule.

A file that changed since the job (`TJ_REASON_CHANGED`), a name that is
taken, a file that is gone: left as it is and listed in the undo job,
never set aside to wait (the owner's answer).

How the engine checks (step 1, `TJ_UNDO`; user/transfer/engine.c
`undo_unchanged`): before deleting a file an undo of a copy is about to
remove, it reads the file from the disk itself (as verify does, K4) and
compares its size and checksum with the job's `sum`; a file without a
sum (a link, or a file a same-volume move renamed) is compared by kind,
size and time. A move back by rename checks the same way first. A move
back across volumes doesn't read the file twice: the copy compares the
checksum of what it read with the `sum` and throws its copy away on a
difference, so the original stays where it is. A folder the undo of a
copy would remove that has something new in it is left (changed), with
what is in it. A top folder that a same-volume move renamed in one step
goes back in one step, with what is in it: its files were never read,
and nothing in it was made by anyone but the person (a file the person
put in it since goes back with it; that is a rename of their own
folder, not a loss).

**How transferk undoes** (step 2; user/transfer/undo.c plans,
service.c queues):

- `TX_UNDO` (a job id) reads the ended job's journal, plans the undo and
  queues it, all or nothing: a copy is one `TJ_DELETE|TJ_UNDO` job; a
  move is one `TJ_MOVE|TJ_UNDO` job per folder its sources came from
  (the job's destination becomes the undo's source, the old folder its
  destination, each item under its old name); a Move to Trash is a
  Restore per original folder. The original journal then gets `undone
  JOB`, the undo's journal `undoes JOB`; both survive a restart, and
  `tx_job_record.undone_by`/`undoes` and the `TX_HISTORY_*` bits say so.
  Refused, with `TX_RULE_UNDO` and the reason in words: a job not ended
  (`TX_RULE_NOT_NOW`), an undo, a job already undone, a delete for good
  or Empty Trash, a Restore, a job that made or moved nothing. Programs
  can't build an undo job themselves (`TJ_UNDO` in `TX_JOB_NEW` is
  refused); agents can't ask yet (TR6).
- Only what the job did is undone: a copy's delete acts on files it
  made or replaced (a file it found whole on a resume only if this job
  tried it); everything else is marked skipped in the undo before it
  starts. A folder that was already there when a move merged into it
  is marked `keep ID`: the undo never renames it whole or removes it.
  A folder the undo would remove that holds anything it didn't make is
  left with `TJ_REASON_NOT_EMPTY` ("Undo left this folder: it holds
  things the job didn't make").
- The put-back: when an undo of a copy ends, the files it replaced and
  that the undo did delete (their replacements unchanged) come back
  from the Trash by a Restore job (per folder) under their own names; a
  replacement the undo left (it changed) keeps the old file in the
  Trash, and nothing is lost. The undo's own `undone` record marks the
  put-back as made, so a transferk restart between the two makes it
  once, at the next start. If the Restore can't be queued, the undo
  says the old files are still in the Trash.
- `TX_LEFT` (an ended undo, an item cursor) pages what it left as it
  was, each with where it is, its kind and reason (`tx_item_record`);
  `tx_job_record.items_left` counts them (step 3).
- `TX_SUMS` (a job id, an item cursor) pages an ended job's checksums
  (`tx_sum_record`: item, BLAKE2b-512, path below the destination), 32
  a call, from the journal; one job's are cached until another is asked
  for or the job goes.

**Cancel with a choice.** Cancel keeps what is done (today); "Cancel and
remove what this job made" (`TX_CANCEL_REMOVE`) cancels, then undoes the
job once it has stopped; on a job that has ended it is `TX_UNDO`. The
wish is held in memory: if transferk itself dies while the job is still
stopping, the job comes back cancelled and the person asks for the undo
again (the window offers it, step 3).

**Checksum lists.** "Save checksums" writes an ended job's sums as a
b2sum list beside the copy (or where the person chooses); `transfer sums
ID` prints one. Checking a folder against a list is a job of its own
(`TJ_CHECK`, step 4 below): each file read from the disk, the ones that
differ or are missing listed, with progress and pause like any other job.

**The steps** (each with tests; a fresh review at the end):

1. The journal and the engine: `sum` and `old`, `TJ_UNDO` (each file
   compared before it is deleted or moved back; changed ones left).
   Done: the journal's records and their limits (host test, hostile
   records refused), every copy hashes (it costs nothing: the reader
   thread hashed for verify already), the Trash gets the real name, the
   undo checks; host tests for each (each fails without its part), the
   fuzzers' seeds have undo journals, and the in-OS engine test checks
   the Trash's name and note.
2. transferk: `TX_UNDO`, cancel-and-remove, the undone mark, `TX_SUMS`.
   Done: see "How transferk undoes" below. Host tests for the planner
   (every kind and refusal), the journal's new records (hostile ones
   refused), the service (undo, the marks across a restart, refusals,
   cancel-and-remove of a running and an ended job, checksums, the
   put-back, also when a restart came between); each fails without its
   part. The journal fuzzer plans and builds the undo of every journal
   it accepts. In-OS transfer tests on 1 and 4 CPUs.
3. The Transfers window and the `transfer` command: Undo, the cancel
   choice, Save checksums, `transfer undo`, `transfer sums`.
   Done, with the owner's choices (26 December 2026): Cancel asks (Keep
   what is done / Remove what it made / Go on); Undo first says what
   will happen and waits for "Undo copy" (or move) or Keep; Save
   checksums uses the system Save dialog, opened in the job's
   destination with "<title>.b2sum" suggested. An ended undo lists what
   it left and why (`TX_LEFT`, new: an ended job keeps only its summary,
   so the list is read from its journal; `items_left` in the job record
   counts them). Undo jobs read "Undoing 9 items" / "Undone: 9 items",
   "Undoes job 8"; an undone job says "undone by job N". The command:
   `transfer undo [--wait] ID` (with --wait it follows the undo and the
   put-back, lists what was left and exits 1 if anything was; Ctrl+C
   stops following, never the undo: an undo cut in half can't be undone
   again), `transfer cancel --remove ID`, `transfer sums ID` (a b2sum
   list on standard output; --json gives item, path and hash), and
   `list`/`show` say undoable, undone by, undoes. The b2sum lines are
   user/transfer/sumlist.c (escaped as GNU b2sum does for a backslash,
   newline or carriage return); checked against GNU `b2sum -c` on the
   host, escaped names included. Tests: host (lines, TX_LEFT and the
   count across a restart), the window's self-test (157 checks: the
   questions, nothing sent before a choice, agents refused, the left
   list, the list written across pages, a failed write, none), the
   command's self-test (sums match BLAKE2b, an undo leaving a changed
   copy exits 1 and lists it, undo twice refused, cancel --remove of an
   ended job, a delete has no undo or sums); five mutations caught.
4. Checking against a list: `TJ_CHECK`, the window's "Check a folder",
   `transfer check`.
   Done (decisions made while the owner was away, 26 December 2026, as
   fits the rest): a check is a job of its own, op `TJ_CHECK`, whose
   one source is the folder and whose destination is the list file; it
   takes no flags, no rule and no names, and is never undoable (it
   changes nothing; `TX_UNDO` and cancel-and-remove are refused with
   "A check changes nothing"). The list may sit inside the folder it
   checks (the into-itself rule is for writes). The engine reads the
   list in chunks, line by line (a line at most 1024 bytes), in GNU
   b2sum's forms: `HEX  NAME`, `HEX *NAME`, the tagged `BLAKE2b (NAME)
   = HEX` (or `BLAKE2b-512`), the escaped form with a leading
   backslash, Windows line ends, a leading `./`. The list is strict: a
   line it can't read, a name that leaves the folder (`..`, absolute),
   another BLAKE2b length, a file named twice with different sums or a
   name used for a file and a folder pause the job with "Line N of the
   checksum list ..." - a list that is half read would report files as
   missing that were never looked for. The same line twice is fine. A
   list without files, a missing list or folder, or a file given as the
   folder pause it too. Each file is then read from the disk (never a
   cache) with progress and pause: a match is done ("as the list
   says"), a different sum (or a folder where the list has a file) is
   left with the new reason `TJ_REASON_DIFFERS`, a missing file left
   with `TJ_REASON_GONE`; a read error is set aside like any job's
   (Retry / Skip). What it left is `TX_LEFT`'s list, as for an undo.
   The window: "Check a folder..." sits in History's sidebar (the
   Running look and its golden images stay as approved), opens the
   system Open dialog for a `.b2sum` list and checks the list's folder
   (the way `b2sum -c` reads names beside the list); the job reads
   "Checking photos against the list photos.b2sum", its files "As the
   list says", "Not as the list says" or "Missing", and the ended job
   lists those that weren't. The command: `transfer check [--wait] LIST
   [FOLDER]` (FOLDER defaults to the list's folder; --preview; with
   --wait it prints "Checked F against L: X of Y items as the list
   says", lists the others and exits 1 if any differ, are missing or
   wait; Ctrl+C cancels the check, which changes nothing). Tests: host
   (the parser's forms and hostile lines, the journal's check rules and
   hostile check journals, the engine on memfs and with threads: rules,
   results, replay, a refused read set aside and retried, bad, too long
   and contradictory lines, no files, a crash at every journal write;
   the service: rules, refusals, `TX_LEFT`, a restart, a bad list), the
   window's self-test (the button, the Open dialog, the job line, the
   left list) and the command's (a wrong line exits 1 listing it, a
   right list exits 0, a missing folder, usage), a new fuzzer
   `fuzz-transfer-sumlist` (each line parsed and round-tripped, the
   whole a check job's list on the in-memory disk: it ends, closes
   every handle and changes nothing), the journal fuzzer with check
   rules; fourteen mutations caught.
5. A fresh review.
   Done (26 December 2026): a fresh agent that hadn't seen the plan
   read steps 1-4 (journal, engine, undo.c, the service, the window).
   Each claim was checked against the code:

   | # | Claim | Verdict | What changed |
   |---|-------|---------|--------------|
   | 1 | Reading the journals at start can add a 65th job (an ended undo put back) past the table | True (UBSan showed the write past `jobs[64]`) | The ended job is placed in the table before its put-back starts; a host test plants 63 journals beside it and checks the table stays at 64 |
   | 2 | The undo of a move renames a folder back whole, so a file changed inside it since goes back unchecked | True | An undo moves folders back by their files, each checked; a folder that keeps something new stays (a kept source). Host test: a folder moved whole, a file in it changed and one added |
   | 3 | The put-back planner allocates a 256-byte key per item and `tj_old_name` scans: a big job is 256 MiB and quadratic | True | One key per member, a merge sort, and old names found by a flag per item and a binary search (sorted once after a replay, a heap sort in place). Host test: 200 000 replaced files given in the worst order read back and found in under 20 s (over 20 s before) |
   | 4 | `tu_item_path` stops at 64 levels, but a job may have 128: the deepest files drop silently out of checksum lists and put-backs | True | The chain is as deep as the journal allows (`TJ_DEPTH_MAX`, shared now); a deeper one is refused loudly. Host test at 120 levels |
   | 5 | Cancel-and-remove of a move across disks leaves a copy made just before the cancel | True, narrow: only a file between its copy and the deletion of its source, or a source that couldn't be deleted | Fixed (K819): the undo of a move also takes those copies, and removes each, checked, while its original is still there as copied |
   | 6 | An undo across disks of a file with no checksum (made before sums) moves it back unchecked | True | Without a sum, the size and time are checked; a changed file is left as CHANGED. Host test |
   | 7 | Between the check and the delete or move back, a program can still change the file | True, low: the same window as any check-then-act on a file system without file identity | Fixed (K820): the kernel judges the checked size and time with the removal or rename itself |
   | 8 | An agent reading `TX_SUMS` / `TX_LEFT` of a big job costs the service time | True but harmless: both are paged (`TX_ITEMS_PER_CALL`) and read-only | Noted here |
   | 9 | The window's Undo and "Remove what it made" act on the job chosen when pressed, which may not be the one the question was about | True | They act only on the job asked about; otherwise "the question was about another job. Ask again." (`-ESTALE`). Window self-test |
   | 10 | The `undone` mark on a job is kept in memory only | True but harmless: the undo's own journal names the job it undoes, so a restart finds it again | Noted here |

   Every fix has a test that fails without it (mutation-checked).


## 16. Agents' jobs and the settings (TR6)

Decided while the owner was away (26 December 2026), as fits
docs/AI.md 3.1 and docs/AGENTS.md: an agent asks, the person decides.

**Reachable when tools come.** Today the kernel refuses an agent's
`port_lookup` (docs/AGENTS.md section 8: a service's port is a named
tool, K429), so no agent process can reach transferk yet: the desktop
hands out transferk's port, and an agent can't reach the desktop.
What follows is the service's side, complete and tested, ready for the
day an agent is granted the transfer tool. It fails closed until then.

**What an agent may ask.** A copy, move, delete or check
(`TX_JOB_NEW` from a process the kernel marks as an agent,
`SYS_PORT_RECEIVE_WHO`). Refused at once, each with its rule:
- the Trash and Restore flags: the Trash is the person's
  (`TX_RULE_AGENT`);
- the person's setting `[agents] requests = never` (Settings > AI and
  agents; `TX_RULE_AGENT`);
- more than 4 jobs of one agent, or 16 of all agents together, waiting
  for the person (`TX_RULE_TOO_MANY`); the rest of the 64-job table stays
  the person's, and an agent's ask never pushes the person's history (and
  its undo) out of it;
- an agent that isn't one of the person's, running
  (`AGENT_LIST` must show it `AGENT_STATE_ACTIVE`; `TX_RULE_GRANTS`);
- a path its folder grants don't cover (`TX_RULE_GRANTS`). transferk
  reads the agent's FOLDER grants (`AGENT_GRANTS`): every source needs
  read; a move's or delete's sources need write; the destination needs
  write; a check's list needs read. A grant covers its folder and what
  is beneath it ("/" covers all; "/a/src" doesn't cover "/a/srcx").
  Each path is looked up from the grant as the kernel judges a grant:
  transferk opens the granted folder with FILE_NO_LINKS and looks the
  path up beneath it, so no link and no other disk mounted inside the
  grant may be on the way (each source's folder and a source that is
  another disk's top, the destination, the list's folder). A grant that
  has run out (a timed one the kernel hasn't removed yet) counts for
  nothing.

**What an agent sees** (K1452, the owner's rule, 31 December 2026). A
job's title, paths and file names are the person's. An agent sees the
jobs it asked for itself (not one read back after a restart: agent
numbers come again after a boot) and, of the others, only those whose
every path - each source and the destination (a check's list; a delete
has none) - is inside its read grants, each looked up from the grant
as the kernel judges a grant (no link, no other disk on the way). Every
other job is left out of its list (`TX_LIST`) and its watch
(`TX_WATCH`: its events, and the counts its answer gives), and asking
about one by number (`TX_ITEMS`, `TX_PATHS`, `TX_FILES`, `TX_SUMS`,
`TX_LEFT`, pause, resume, cancel) is refused with `TX_RULE_GRANTS`:
"That job is outside the agent's folder grants...". An agent that isn't
running sees only its own. The grants are read afresh for each request
and each tick (a grant taken back counts from the next one); a job keeps
its verdict for the grant set it was judged under (its paths never
change), so the lookups run once per job and grant set. The person's
programs see every job, as before. Host test
`test_agent_sees_only_its_share`; transferk --selftest.

**The person's yes.** An accepted request becomes a job in the new
state `TX_ASKING`: nothing is done, no journal is written, the panel
counts it and the Transfers window shows "An agent asks to copy ..."
with Allow and Deny (person-only controls, `KUI_PERSON_ONLY`). The
answers are the new requests `TX_ALLOW` and `TX_DENY`, which only the
person (not an agent) may send:
- Allow checks the grants again (one may have been taken away since),
  then writes and syncs the journal and queues the job. If they no
  longer cover it, the job ends "Not started: ..." with the reason.
- Deny ends it "You said no." Nothing was done, so it can't be undone.
- The agent may withdraw its own asking job (`TX_CANCEL`): "The agent
  withdrew it."
Asking jobs are kept in memory only: a restart forgets them, and the
agent asks again.

**After the yes.** The job runs with the person's rights (transferk is
the person's), marked with the agent everywhere it is shown. The agent
may pause, resume and cancel its own jobs, never another's and never
the person's; its resume checks its grants again. Forgetting a job is
the person's: what an agent did stays on record, with its undo, until
the person forgets it. What the person paused, the agent can't resume.
Every few seconds transferk holds (pauses) the running or queued jobs
of an agent that is no longer running (stopped, or no longer the
person's); only the person resumes those. At the same ticks it checks
each running or queued agent's job against the agent's grants as they
are now, by name (K818): a grant taken back or narrowed to reading holds
the job at its next file, and only the person resumes it. A journal of an agent's job read back after
a restart loads paused ("an agent's job waits for you after a
restart"), and no agent may control it, or an ended one, any more
(agent numbers come again after a boot). If a file with an asking job's
number appears in the transfers folder before the yes, Allow refuses
and leaves the file alone.

**What is left for later.** transferk checks the paths when the agent
asks, at the yes and a few times a second while the job runs (by name:
a link or another disk put on the way after the yes isn't judged again
until a resume), then works as the person; a file being copied when a
grant goes is finished. The stronger form
- the worker acting as the agent, so the kernel judges every path as
it does for the agent itself - needs handles passed between processes
(K818). transferk doesn't write the kernel's action records yet (a
reviewed kernel call is needed, K818); the job's own record keeps the
agent, and the window and `transfer list --json` show it.

**The fresh review of TR6** (26 December 2026; a fresh agent that hadn't
seen the plan; each claim checked against the code):

| # | Claim | Verdict | What changed |
|---|-------|---------|--------------|
| 1 | Grants were checked by name, but the kernel's grant covers one file system: a disk mounted inside a granted folder passed | True | Paths are looked up beneath the granted folder (FILE_NO_LINKS, the kernel refuses a mount point on the way); host test with a disk mounted inside the grant |
| 2 | An agent asking and withdrawing again and again pushed the person's ended jobs, and their undo, out of the table; asking jobs of many agents could fill it | True | An agent's ask never removes the person's jobs (only never-started asks go first); 16 asks of all agents at most; host tests (a full table; four agents) |
| 3 | An ended agent job read back after a restart wasn't marked, so a new agent with the same number could act on it | True | Ended ones are marked too; host test |
| 4 | An agent could forget its own ended jobs, removing the only record of what it did and the person's undo | True (a design point) | Forget is the person's; host test |
| 5 | A timed grant that had run out still counted until the kernel's next round | True | transferk skips it (built; no host test: it is transferk's own code) |
| 6 | An agent's resume checked nothing | True | Its grants are checked again; host test |
| 7 | A file with an asking job's number, made before the yes, was appended to (and removed on an error); the hold paused a stopping job again each tick | True, low; the second harmless (pausing is idempotent) | Allow refuses and leaves the file; host test |

Each fix but 5 has a test that fails without it (mutation-checked).

**Settings.** Settings > Storage > Copying and moving has:
- "When a name is taken": ask or rename (`[files] name_clash`, TR4);
- "Verify copies" (`[files] verify_copies`, off by default, the
  owner's TR5 choice "moves always, copies opt-in"): Files and the
  desktop read each copy back and compare its BLAKE2b with the
  original's. The `transfer` command keeps its own `--verify`, so a
  script does the same on every machine.
- "Notify me when all transfers are done" (`[files] notify_done`, off
  by default: section 2, decision 3, "nothing pops up while the person
  is away"; K821, 30 December 2026, now that the desktop has its
  notifications and the bell's list): the desktop, which already
  watches every job's state for the panel (TX_WATCH_STATES), posts its
  own notification once no job is active any more and one was, or ended,
  since the last time none was: "3 transfers finished." or "2 finished,
  1 failed. Open Transfers to see why." (transfer_jobs.c
  `tjobs_all_done`, `tjobs_done_text`; a job whose last word was lost
  and that a complete watch no longer lists counts as "ended"). A job
  paused, waiting for the person or asking for a yes is still active:
  the badge shows those. Do Not Disturb keeps it in the bell's list.
  transferk ending clears the panel's list without a notification.

**Tests.** Host: the service's agent rules (68 checks: grants, write
rights, links on the destination and on a source, a prefix that isn't
a folder, the setting, the 4-job limit, Allow and Deny by the person
only, a grant taken away before the yes, withdraw, the person's pause,
the hold, ownership, a restart, and the review's points); twenty
mutations caught (the person's
pause, ownership, the reloaded mark, the re-check at Allow, the limit,
the hold, the setting, the Trash flag, source and destination grants,
the write right, a source's links). The window's self-test (Allow and
Deny refused to an agent, sent for the person, a refusal's rule shown,
a job that doesn't ask). Settings' self-test (the setting written and
read back); Files' self-test (a verified copy: transferk's record of
it has `TJ_VERIFY`). Not run in the OS: an agent process asking
transferk end to end (no agent can reach it yet, above); the rules are the service library's, tested on
the host with a fake system, and transferk's hooks (AGENT_LIST,
AGENT_GRANTS, the links check, the setting) are new code that only the
build checks.

## 17. The Trash's auto-delete (29 December 2026)

Settings > Storage > Trash offers "Delete items in the Trash after": never
(the default), 1 hour, 24 hours, 7 days or 30 days (`[files]
trash_auto_delete` in the system domain, system_prefs.h). transferk, the
Trash's only writer, carries it out, so a deletion is a job like any
other: journaled before it starts, shown in Transfers and recorded in the
history. Its job carries TJ_SWEEP (transferk's own; a program asking for
it is refused): a restart drops it unfinished (fresh review: it came back
paused, as any delete does, held up every later sweep without a word,
and resumed at last it could have deleted a newer item of the same
name). What it deleted is gone; the rest is judged by its date again at
the next look.

- **When.** transferk looks 30 seconds after it starts (SWEEP_FIRST_MS)
  and then every 5 minutes (SWEEP_EVERY_MS), reading the choice afresh
  each time, so a change counts at the next look and nothing is kept
  running while the choice is "never".
- **What.** `trash_expired` (fileops/trash.c) reads each note in
  `info/` (at most TRASH_SWEEP_NOTES_MAX = 4096 per look, each look going
  on where the last one stopped and back to the top after the folder's
  end - notes that never expire can't keep the rest from being reached,
  a fresh review's point; a note larger than a path and its keys is
  skipped): an item is old enough when its
  `DeletionDate` (exactly `YYYY-MM-DDTHH:MM:SS`, the clock's time as
  trash_note writes it) is at least the chosen age before now, and its
  file in `files/` exists. A note with no date, a date before 2020 (the
  clock was not set: trash_note writes 1970 then) or a date in the future
  is never deleted by age - only Empty Trash or a delete by hand removes
  such an item. Without a known clock, transferk doesn't look at all.
- **How.** At most SWEEP_ITEMS_MAX = 256 items per look go into one job:
  `ts_trash_expire` (service.c) makes a TJ_DELETE job with the TRASH flag
  for the person's uid - the same rules as a delete from Files' Trash
  view (each source must be directly in the Trash's files/, its note goes
  with it). It is refused with -EBUSY while another Trash job (a restore,
  an Empty Trash) is queued or running: the next look tries again. The
  log says "auto-delete: N items older than the Trash's limit (job J)".
- **Tests.** transfer_service_test (host: test_trash_expire, the -EBUSY
  rule, TJ_SWEEP refused from a program and dropped at a restart, each
  mutation-checked), transferk --selftest (the dates and ages: 30
  days, 1 hour, never, the unknown and malformed dates kept; two notes a
  look reach every old item), and the
  Settings self-test (the page's choice, Empty Trash through a transferk
  of its own).

### 17a. When the disk is low, and a size limit (K895, 30 December 2026)

Two more choices on the same page, as Windows' Storage Sense ("when disk
space is low") and the Recycle Bin's maximum size: "Empty when free space
is under" never (the default), 5, 10 or 20 per cent (`[files]
trash_when_low`), and "Keep the Trash under" no limit (the default), 1,
5, 10 or 50 GB (`[files] trash_max_size`). Both are person-only, like
the age (an agent can read them, not change them: each deletes files for
good). Nothing changes for a person who doesn't choose them.

- **When.** At the age rule's looks (30 s after start, then every 5
  minutes), after it; the choices are read afresh each time. After a
  limit's job the next look comes in 30 s (SWEEP_AGAIN_MS): a job may not
  have freed enough (another job of the Trash's was waiting, an item's
  size was not all counted, hard links).
- **How much.** The shortfall (`limits_shortfall`, transferk): for "low",
  the chosen share of the Trash's volume (fs_info) less its free space;
  for the size, the Trash's bytes (`trash_tree_bytes` over files/, at
  most 1 000 000 entries; a Trash that couldn't all be counted is judged
  by what was - at least that big - so nothing goes on a guess) less the
  limit. The larger of the two.
- **What.** `trash_oldest` (fileops/trash.c) reads up to 16 384 notes a
  look (LIMIT_NOTES_MAX) and keeps the 256 oldest, oldest first (ties by
  name). Only items with a known date (the age rule's: dated, 2020 or
  later, not ahead of the clock) whose file is there: an item whose age
  is unknown is never chosen, by any rule. Taken in that order, each
  item's bytes counted (`trash_tree_bytes`, at most 100 000 entries; an
  item not all counted ends the look after it), until they cover the
  shortfall. With more notes than a look reads, the oldest of those read
  go first, and the log says so.
- **The job and the log.** The same TJ_SWEEP Empty-Trash job as the age
  rule's (journaled, in Transfers, dropped at a restart, -EBUSY while
  another Trash job waits). Before it, the log names the rule and every
  item with its date in the Trash and its size ("auto-delete (free space
  under 10%): 2 items, 5000 bytes, oldest first (job J)" and a line per
  item).
- **Tests.** transferk --selftest: `trash_oldest` (the oldest three in
  order, no undated item, "more notes than read" said), `trash_tree_bytes`
  (a folder's bytes; a walk past its budget says so), both limits off
  (nothing), over the size (the two oldest go, notes too), enough free
  space (nothing), low on space (the oldest left goes), no space at all
  (every dated item goes, the undated two stay), nothing dated left
  (nothing). Settings' self-test: the choices written and read back,
  hand-edited values read as off, out-of-range ones refused, both rows
  refusing an agent, and the page's picture (golden "trash").

## 18. Audit 16 (31 December 2026)

A fresh review of transferk, user/transfer and user/fileops (seven medium
and fourteen low findings, none critical or high) and the shell review's
cp/mv permissions point. Every point was checked against the code first;
all seven mediums were true (M7 needs the owner: K1452). Fixed with tests
(PLAN.md K1450):

- **Permissions, and private while written.** The engine's `.kpart`, and
  every copy fileops makes (Files, the desktop, `cp -r`, `mv` of a folder,
  the Trash across volumes), is created private (FILE_PRIVATE, 0600) and
  gets the source's permission bits only after its data is in; folders
  are 0700 from their create on (FILE_PRIVATE, K1459) while they fill and get the source folder's mode after their
  contents. `cp` and `mv` of one file give a new file the source's bits
  (an existing one keeps its own). Before, every copy was 0644 and every
  folder the default: a 0600 file moved to another disk became readable
  by every account. From FAT, exFAT or NTFS, which keep no modes (every
  file there says 0755 or 0444, from where it is), copies get the
  ordinary 0644 and 0755. FAT12 and FAT16 follow FAT32's rules in the
  engine (they had been taken for a volume with links and modes).
- **Jobs that go on by themselves.** A job paused because its disk went
  away goes on once the same volume is back; one paused for a full disk
  once there is more room (section 3). Its engine is closed at such a
  pause, so the next run opens its folders afresh.
- **The same stick under another name.** With a serial number, the
  volume id leaves the device name out ("*"); ids recorded before still
  match (te_volume_match).
- **A delete job's busy folder** is tried again on time (it used to end
  "waiting for you (0)").
- **Agents' connections** are capped per agent and for all agents; the
  person's programs always get in.
- **A job that can never run** (a move onto its own folder, from a
  journal) ends FAILED with that reason.
- Smaller: a part-copy of an incomplete move is removed (only what the
  move made); a cross-volume move syncs each file before the original is
  deleted; copies open their source without following a link; the
  Trash's size walk opens folders beneath their parent; long names get a
  shortened " - Copy" name; volume_same no longer compares free space.

Left as debt rows: K1451 (a Replace's failed rename after the Trash),
K1452 (what agents may list; since done: section 16, "What an agent
sees"), K1453 (a link replaced
by a plain unlink: needs a kernel call), K1454, K1455, K1456, K1457,
K1458 (a program under a picture's name), K1459 (a private folder made
in one step; folder times).
