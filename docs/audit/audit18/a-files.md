# Audit 18, part A: `user/programs/files` (the file manager)

- Reviewer: independent fresh agent (has not seen the plan's debt rows or earlier audit reports while forming findings; PLAN.md checked only afterwards for "already known").
- Repository: /home/user/Kovalen, branch `wip/audit18`.
- Counterpart: Windows 11 File Explorer.
- Method: reading only. Nothing built or run (no QEMU per the brief; no host test exists for the window code). Every finding below is from reading the code; "likely" means the code path is clear but a runtime fact (what the kernel returns) was not observed.

## Scope actually inspected

Read fully: `files.h`, `main.c` (2492 lines), `commands.c` (3413), `update.c`, `view.c`, `loader.c`, `jobs.c`, `log.c`, `json.c`, `volumes.c`, `properties.c`, `dialog.c`, `menu.c`.

Skimmed: `widgets.c` (icon loading from /res, line-art glyphs; no per-file images), `scene.c`, `selftest.c` (structure, the big-folder test, the agent-refusal tests, the volumes tests; about a third read closely).

Supporting code read where Files depends on it: `user/lib/fileops/listing.c` (load, grow, sort, filter), `fileops.h`, `fileops/default_apps.c` (`opens_as_program`, `starts_like_program`), `fileops/path.c` (`name_problem`), `fileops/drop.c` (`volume_same`, `drop_decide`), `fileops/trash.c` (`home_folder`), `lib/clipboard.c`, `user/include/kovalen.h` (file calls and flags), `src/fs/vfs.c` 680-760 (protected links and planted files), `src/fs/devfs.c` (statfs), `kondensar-app/main.c` 1255-1290 (the list file), `user/kui/kui.h` (agents in a window).

Not inspected: transferk itself and the transfer batch library beyond the calls Files makes (audited as services); the kui internals behind `KUI_PERSON_ONLY`; the desktop's own drag code.

## Severity counts

| Critical | High | Medium | Low |
|---|---|---|---|
| 0 | 0 | 5 | 13 |

---

## Findings

### F1. Every frame hashes the whole selection, and a new selection reads every extensionless file on the UI thread
- Subsystem: window, person-only marks (K1458 path)
- Where: `main.c:1901-1935` `selection_runs_programs`; called from `commands.c:2902` (the CMD_OPEN person-only test) which `view.c` runs while building the toolbar/commands on every view, and from the menus.
- Description: on each view it walks all `app.list.count` items and FNV-hashes the name, size, time and kind of every selected one. When the hash changes (any new selection), it calls `opens_as_program` -> `starts_like_program` (`file_open` + 4-byte read + close) for each selected extensionless `KIND_FILE`, synchronously on the UI thread, until one is a program.
- Evidence: loop at 1910-1921 over the whole list; second loop at 1926 with the per-item open; no task, no cap.
- Failure scenario: a folder with 100 000 extensionless files (a build output, a mail store, a camera dump) on a USB stick; Ctrl+A. The first view after it does up to 100 000 opens and reads through USB bulk transfers on the UI thread: the window freezes for tens of seconds and the compositor shows it not responding. Even with a cached answer, each frame costs a walk of the 100 000 names (hashing a few MB per frame while the pointer moves).
- Severity: Medium. Confidence: confirmed by reading.
- Fix: keep the per-frame mark cheap: the mark only for one selected item (as today's single-item path), or "may run programs" computed by a kui task when the selection changes, with the count and hash kept incrementally in the selection code. The gate in `open_file` / `open_list_run` stays the real check.
- Verify: a selftest that makes 20 000 extensionless files on the test disk, selects all, and measures one view + the update under a deadline (e.g. < 50 ms), and counts `file_open` calls through a test hook (must be 0 on the UI thread).
- Dependencies: none. Status: new.

### F2. A drag over the window looks up every item's rectangle per pointer move
- Subsystem: drag and drop
- Where: `view.c:1154-1181` `view_target_at`.
- Description: the comment says "kui laid out only those, so a miss is cheap", but the loop still runs `for i < app.list.count` computing `view_item_id(i)` (two `kui_child_id` / `kui_key_n` hashes) and a `kui_rect_of` hash lookup for every item, on every drag-over event.
- Failure scenario: dragging a file from the desktop over a 100 000-item folder: 100 000 id hashes and table lookups per pointer event (hundreds per second) - visible drag lag and a busy CPU, the opposite of "fast by design".
- Severity: Medium (perf). Confidence: confirmed by reading.
- Fix: loop only over the visible range the view already knows (first/last shown row, or kui's list scroll offset), or ask kui for the hit element at (x, y).
- Verify: a selftest that fills 50 000 items and times 100 calls of `view_target_at` (deadline), or counts `kui_rect_of` calls through a hook (must be about the visible rows).
- Dependencies: none. Status: new.

### F3. Every return to the window re-reads the whole folder
- Subsystem: refresh
- Where: `update.c:489-500` (MSG_SHOWN).
- Description: focusing the window more than `REFRESH_ON_FOCUS_MS` after the last load calls `reload(NULL, 0)` unconditionally - the comment says "Cheap to check, so check", but it is a full read, not a check. The 2 s watch (`folder_changed_outside` / the folder time) already exists and is the cheap check.
- Failure scenario: a 100 000-entry folder on a USB stick or exFAT card; each Alt+Tab back to Files rereads it (seconds of I/O and 100 000 names re-sorted), the list flickers to "Loading", and the selection and scroll position are rebuilt each time.
- Severity: Medium (perf, maturity). Confidence: confirmed by reading.
- Fix: on focus, run the folder-time check (and starred/settings refresh); reload only when the folder changed or the time is unsure.
- Verify: selftest: load a folder, send MSG_SHOWN with value 1 after the refresh interval, assert no new load was started (`files_last_load` unchanged) when the folder's time did not change; and that one is started when it did.
- Dependencies: K164 (kernel change notifications) would remove the need. Status: new.

### F4. A change made while a long read runs is missed for good
- Subsystem: refresh
- Where: `main.c:819-826` `watch_remember`, called from `main.c:890` in `install_listing`, after the worker task finished.
- Description: the folder's modification time is taken when the finished listing is installed, not before the worker started reading. A file created or deleted during a read that takes seconds changes the folder time before `watch_remember` runs, so the stored time already includes the change and the watch never sees it. `folder_time_unsure` only covers changes within 2 s of the stored time.
- Failure scenario: open a 100 000-file folder on USB (read takes 10 s); at second 3 a program saves a new file there. The list shows the old state and never updates until the person reloads or something else changes the folder.
- Severity: Medium (correctness of what the person and agents see). Confidence: confirmed by reading.
- Fix: `file_stat` the folder on the worker before the first `dir_read`, put the time in `struct folder_read`, and remember that time.
- Verify: selftest with a read hook that creates a file mid-read (or a slow-read test volume); after install, one watch tick must start a reload.
- Dependencies: none. Status: new.

### F5. /dev (devfs) is shown as a "Local disk" drive
- Subsystem: drives, sidebar
- Where: `volumes.c:44-57` `volume_kind_of`; `volumes.c:354-373` `volumes_scan` adds every top-level folder that answers `fs_info`.
- Description: devfs answers statfs with type "devfs", an empty device and total 0 (`src/fs/devfs.c`). `volume_kind_of` falls through to `VOLUME_DISK`. So /dev is listed as a drive "Local disk" with "Size unknown", and because the same names get the folder added by sort order, and "/dev" sorts before "/disk", the real system disk becomes "Local disk (disk)".
- Failure scenario: every boot, the sidebar and This PC show a phantom drive; the person's real disk gets the suffixed name; an Eject or Properties on the phantom gives confusing errors; an agent reading `files --json` drives sees a disk that isn't one.
- Severity: Medium (honest state, maturity). Confidence: likely (code path clear; not observed at run time).
- Fix: only filesystems with a device (or known disk types: fat, exfat, ext4, ntfs) are disks; devfs and any other pseudo file system are hidden (or VOLUME_SYSTEM).
- Verify: extend `test_volumes` with `fake_fs("devfs", "", "")` at "/dev": it must not be a VOLUME_DISK and the real disk keeps the plain name.
- Dependencies: none. Status: new.

### F6. Volumes past 12 are dropped silently
- Where: `files.h:321` `MAX_VOLUMES 12`; `volumes.c:176-177` (`if (count >= max) return count;`); `volume_list` capped at 12 (`volumes.c:376-379`, `commands.c:2121-2124`).
- Description: RAM, /bin, /res, /dev (F5), the system disk, the ESP, Windows partitions, sticks and offline drives share 12 slots. A machine with a multi-partition disk plus two sticks reaches it; later ones are not listed, with no "N more" and no log line, and the drive-change signature is capped the same way, so changes past the cap go unnoticed.
- Severity: Low. Confidence: confirmed by reading.
- Fix: raise to 32 with heap storage, and say "and N more" when cut; log once.
- Verify: `test_volumes` adding 14 fake volumes expects all 14 (or a visible cut marker).
- Status: new.

### F7. Mounting a drive blocks the UI thread
- Where: `commands.c:2068-2080` `mount_drive` calls `volume_mount` directly (eject runs as a task).
- Failure scenario: a failing stick whose mount reads time out in the SCSI layer: the window freezes for the whole time-out.
- Severity: Low. Confidence: confirmed by reading.
- Fix: run mount as a kui task like eject, with a "Mounting..." status.
- Verify: a selftest with a test hook making `volume_mount` slow asserts the UI loop keeps stepping.
- Status: new.

### F8. A folder that crashes Files crashes it at every start
- Where: `log.c:245-250` (on_fault writes `files.recover` with the shown folder); main.c reopens it at the next start.
- Failure scenario: a hostile or corrupt folder (file system bug, a name that hits a toolkit bug) crashes Files; every later start opens the same folder and crashes again. No "crashed twice, open Home instead" guard.
- Severity: Low. Confidence: confirmed by reading.
- Fix: delete the note when reading it at start (reopen once), or count consecutive crashes in the note and fall back to Home at the second.
- Verify: `files_selftest_crash` extended: two crash notes in a row -> the next start opens Home.
- Status: new.

### F9. The crash path writes names unsanitised, and reads `activity` while the worker writes it
- Where: `log.c:230-245`.
- Description: `files_log` replaces control characters (selftest line 1240), but `on_fault` formats `shown_folder` and `activity` raw into the log file and the kernel log line. (The kernel's SYS_LOG replaces controls, so only the `/config/files.log` copy can be split.) `activity` is set from the worker thread without a lock; the fault handler may read it torn.
- Severity: Low. Confidence: confirmed by reading.
- Fix: run the same cleaner on both strings in the handler (it is signal-safe: a byte loop); keep `activity` in a fixed buffer written with a sequence counter.
- Verify: a crash test with a folder name containing `\n` checks the log holds one line.
- Status: new.

### F10. The Compress list file in /tmp: no exclusive create, newline names, left behind
- Where: `main.c:2150-2166`.
- Description: `/tmp/kondensar-list-PID-UPTIME.txt` is opened with `FILE_WRITE | FILE_CREATE | FILE_TRUNCATE`, not `FILE_EXCLUSIVE | FILE_NOFOLLOW`. The kernel's protected links/planted-file rules (vfs.c `may_follow`, `check_planted`) stop a takeover, so the outcome is a denial (Compress fails) by a program that guesses the name, not a write elsewhere. Paths are one per line, so a selected name containing `\n` (allowed by the file system, refused only by `name_problem` for new names) splits into two wrong paths in Kondensar's list. If Kondensar dies before reading, the list of the person's paths stays readable in /tmp.
- Severity: Low. Confidence: confirmed by reading.
- Fix: create with `FILE_EXCLUSIVE | FILE_NOFOLLOW` and a random name, mode 0600; use NUL separators (or refuse such names with a message); put the list in the person's own runtime folder.
- Verify: selftest plants the name first and expects a clean retry with another name; a name with `\n` is compressed as one path.
- Status: new.

### F11. New file: a file made by another program in the gap is recorded as "ours"
- Where: `commands.c:698-702` (`file_stat` then `file_open(FILE_WRITE | FILE_CREATE)`).
- Failure scenario: between the check and the create another program makes the same name; Files opens it, records it as new (undo entry), and Undo moves the other program's file to the Trash.
- Severity: Low. Confidence: confirmed by reading.
- Fix: `FILE_CREATE | FILE_EXCLUSIVE` and map -EEXIST to the existing message; drop the separate stat.
- Verify: selftest with the name made before the create (through a hook) expects "already a file" and no undo entry.
- Status: new.

### F12. Case-only rename and its undo read the whole folder on the UI thread
- Where: `commands.c:748` `name_taken_exactly` (full `listing_load`), used at 795 and 2677.
- Failure scenario: renaming `a.txt` to `A.txt` in a 100 000-file folder on USB freezes the window for the full read.
- Severity: Low. Confidence: confirmed by reading.
- Fix: scan with `dir_read` and stop at the first exact match without building a listing, or reuse `app.list` when it is fresh (and the folder time unchanged), or run as a task.
- Verify: time a case-only rename in a 20 000-file folder under a deadline.
- Status: new.

### F13. An extensionless program in the Trash can be run
- Where: `main.c:1696` (`if (cmd.runs_itself)` runs it, person-only) comes before `main.c:1708` (`if (app.in_trash)` "can't be opened").
- Description: shortcuts in the Trash are kept from running (1668, 1932), but a program file is run before the Trash check. The person's yes is still required, so it is not an agent hole; it contradicts the rule that items in the Trash aren't opened, and it runs a file from a trash folder whose notes may be foreign.
- Severity: Low. Confidence: confirmed by reading.
- Fix: test `app.in_trash` first.
- Verify: selftest puts a small ELF without extension in the Trash and opens it as the person: expects the "restore it first" message and no process spawned.
- Status: new.

### F14. `files --json` says "hidden" by the leading dot only
- Where: `json.c:109`; the window's `is_hidden` also uses `FILE_ATTR_HIDDEN`.
- Description: on FAT/exFAT/NTFS a hidden-attribute file is hidden in the window but `"hidden": false` in the machine-readable output: state that differs between what the person and an agent see (docs/AI.md 3.1 "honest machine-readable state").
- Severity: Low. Confidence: confirmed by reading.
- Fix: the same predicate in both (share `is_hidden`).
- Verify: json test on the FAT test disk with an attribute-hidden file expects `"hidden":true`.
- Status: new.

### F15. Two agent paths without the Trash gate: a drop on the Trash place, and eject/mount
- Where: `commands.c:2421-2468` `drop_on_the_trash` / `run_pending`; eject and mount actions.
- Description: every other Move-to-Trash route is `KUI_PERSON_ONLY` plus `agent_refused`. A drop has no agent source in kui today (drags come from the person's pointer), so this is defence in depth, not a hole. Eject and mount are not person-only: an agent may eject a stick the person is copying to (the job sees the volume go) - reversible, but the person is not asked. In a root Files kui refuses all agents (K539), so a root window can't be driven.
- Severity: Low. Confidence: speculative for the drop (no agent drag path found); confirmed by reading for eject.
- Fix: run `agent_refused` in `drop_on_the_trash`; make Eject person-only or ask while a job writes to that drive.
- Verify: selftest: an agent's press of Eject while a job targets the stick is refused with a reason.
- Status: new.

### F16. Idle wake-ups and per-frame system calls
- Where: `update.c:21` `WATCH_MS 2000` repeating timer (volume_list + file_stat every tick, also while minimised or stepped aside); per view: two `clipboard_info` calls (CMD_PASTE / CMD_PASTE_INTO enabled state), `identity` + `file_stat` via `home_folder` (CMD_SHORTCUT_DESKTOP); `load_places` on every navigation runs `volumes_scan` (statfs of every top-level folder) and `file_stat` of up to 32 starred paths on the UI thread - a starred path on a dead stick blocks navigation.
- Description: work per frame that could be cached; a fixed wake-up every 2 s for each open window (battery, K869 density). The Paste button's state is also stale: a clipboard change sends no message, so it updates only at the next frame for another reason.
- Severity: Low (perf). Confidence: confirmed by reading.
- Fix: cache clipboard state on WM clipboard events (or re-query at most once per second), cache the home folder, stop the watch while hidden, do the starred checks in a task.
- Verify: count system calls per idle frame through the selftest's syscall counter; expect 0 after the first.
- Dependencies: K164 (notifications) removes the polling. Status: the polling itself is known as K164; the per-frame calls are new.

### F17. Sniffing every `.ts` file and every shortcut during a listing
- Where: `fileops/listing.c` `kind_for` (opens each `.ts` to tell video from TypeScript), shortcut reading per entry.
- Description: on the worker, so no freeze, but a 100 000-file TypeScript source tree costs 100 000 opens before the list appears (10x the read).
- Severity: Low (perf). Confidence: confirmed by reading.
- Fix: defer the sniff to visible items (kind "unknown .ts" until shown) or decide by folder context.
- Verify: time the listing of 20 000 `.ts` files vs `.txt`; expect within 1.5x.
- Status: new.

### F18. The loader's climb and load limit
- Where: `loader.c` (climb on errors continues past -ENOMEM; `LOADS_MAX 8`).
- Description: climbing to a parent after -ENOMEM is pointless (the parent will fail too, or hide the real cause); eight reads stuck in `dir_read` on a dead device make every new navigation say "still busy" until the device's time-out.
- Severity: Low. Confidence: confirmed by reading.
- Fix: stop the climb at -ENOMEM/-EIO and say so; cancelled reads stuck in the kernel should not count against new reads of another volume.
- Verify: selftest with a read hook returning -ENOMEM expects the error shown, no climb.
- Status: new.

---

## Verified good (checked, no finding)

- Rename never replaces (kernel rename answers -EEXIST); case-only rename handled.
- Delete for good, Empty Trash, Move to Trash, Open terminal, install and run program: `KUI_PERSON_ONLY` on buttons, menu items and tool-row buttons, `agent_refused` in the handlers, and `dialog_ask_danger` with a person-only red button (`dialog.c`); the answers check `!app.agent`; the selftest covers agent refusals (selftest.c 1952-1985).
- `open_list_run` re-checks as the asker; a pending paste keeps its asker and folder; a root Files refuses foreign clipboard and drops; `selected_paths` refuses too-long paths instead of cutting them.
- Listing memory: 32-byte items plus one names block; sorting in memory; search is a filtered view borrowing names (measured in the selftest).
- `files --json`: names escaped, items capped at 100 000, search bounded.
- Properties: bounded count with a heap queue; chmod person-only with read-back; only FAT/ramfs modes editable.
- No thumbnail or preview decoding: icons come from five fixed /res bitmaps, so no hostile-image parser is reached from a folder's contents.

## Maturity (vs Windows 11 File Explorer)

Missing or weaker: recursive search in the window (only `files --json --search`), content search and an index; a "Show hidden items" toggle; thumbnails and a preview pane; tabs; a details pane; column choice and widths kept per folder; in-window Replace/Skip/Compare for conflicts (handed to Transfers); more than one job at a time from the window; editing ext4 permissions in Properties; native ZIP (goes to Kondensar); change notifications (K164). Good already: undo through transferk, Trash with restore, starred places, shortcuts, drives with eject, the machine-readable `--json`.

## Performance summary

Per-frame: F1 (selection walk), F16 (clipboard, home folder). Per drag event: F2. Per focus: F3. Idle: a 2 s timer per window (F16, K164). Copies: listing uses one names block, filtered views borrow - good. Memory for 100 000 entries: about 3.2 MB items plus the names - fine.

## AI partnership (docs/AI.md 3.1)

Good: named controls, person-only for destructive actions with kui's stated reason, the agent switch, `files --json`. Gaps: F14 (hidden differs), F5 (a phantom drive in the state), F15 (eject without the person), F4 (state can stay stale without any marker: the JSON/meaning tree has no "as of" time for the listing - add the listing's read time to the JSON so an agent can tell).

## Kovalen Server (K869)

A server needs Files mainly as `files --json` and the transfer service: F4 (stale state), F6 (more than 12 volumes is normal on a server), F16 (a wake-up per window per 2 s), and the 100 000-entry costs (F1-F3, F12, F17) matter more there.

## Verdict

Solid and careful on safety: destructive actions are the person's alone at every entry point found, inputs are bounded, and the heavy work (reads, jobs) is off the UI thread. The weak spots are large folders and slow media - several paths still do O(n) or blocking I/O on the UI thread or per frame (F1-F3, F7, F12) - plus stale state after long reads (F4) and the devfs phantom drive (F5). No critical or high findings.
