# Audit 18, independent review B: `user/programs/notepad`

- Reviewer: a fresh agent that has not seen the plan (read-only review, following docs/audit/OWNER_AUDIT_COMMAND.md)
- Repository: /home/user/Kovalen, branch `wip/audit18` at e03d2f7
- Part: `user/programs/notepad` (about 12,900 lines). Measured against Windows 11 Notepad and docs/AI.md 3.1.
- Method: every source file read in full. Calls were followed into user/lib/safesave.c, the shutdown path (docs/POWER.md and the desktop's power_action) and music/main.c, which is the pattern for a SIGTERM handler. Findings were formed before PLAN.md or docs/audit were opened. After that, those were checked only to mark findings as already known.
- Nothing was built or run. No QEMU (the brief forbids it). Every finding is confirmed by reading the code unless it says otherwise.

## Scope actually inspected

**Read fully:**
- notepad.h (968)
- main.c (3289)
- document.c (982)
- buffer.c (451)
- columns.c (617)
- search.c (393)
- encoding.c and encoding.h (558)
- fileio.c (592)
- recovery.c (448)
- view.c (869)
- ui.c (873)
- widgets.c (62)
- docs/audit/OWNER_AUDIT_COMMAND.md
- docs/AI.md 3.1

**Skimmed:**
- selftest.c (2798): the list of tests, plus test_disk and test_recovery in full. The test list is utf8, buffer_random, editing, chooser_save, undo, clipboard, encodings, files, safe_save, limits, out_of_memory, scans, column_cache, widest, wrap, find, replace, indent, formats, disk, recovery, big_file, long_line, replace_speed, window, window_speed, pictures.
- user/lib/safesave.c, lines 1-200: make_temp, begin and commit.
- docs/SAFE_SAVING.md, lines 1-200.
- docs/POWER.md: the shutdown section.
- PLAN.md section 5: only part of it was seen.
- user/programs/desktop/dialogs.c: the power_action area only.
- music/main.c: only its SIGTERM handler.

**Not inspected:**
- docs/TOOLKIT.md
- kui internals beyond the calls Notepad makes: the custom element, the meaning tree API, kui_choose and kui_save_finish
- the portal and file chooser implementation
- the kernel's file_replace
- the host test notepad_encoding_test and the fuzzer fuzz-notepad
- the golden images

## Severity counts

| Critical | High | Medium | Low | Info |
|---|---|---|---|---|
| 0 | 1 | 3 | 17 | 2 |

## Maturity

**FUNCTIONAL BUT INCOMPLETE.** Against Windows 11 Notepad, the core is strong and in places beyond it:
- a gap buffer with a gapped line index, up to 1 GiB
- checkpoints for 10 MB lines
- byte-exact round trips in UTF-8 (with or without BOM), UTF-16 LE/BE and Windows-1252
- LF/CRLF/CR/mixed line endings kept as they are
- honest binary and read-only handling
- safe saving through safesave.c (an exclusive, nofollow, private temp file, then sync and file_replace)
- crash recovery files written in slices
- bounded undo (64 MiB, always keeping the newest record)
- find and replace with case folding and whole words
- a status bar, Go to, word wrap, font sizes and a `--json` state

What it lacks against Windows 11:
- tabs (K556)
- session restore (K557)
- spell check (K558)
- a proportional font (K560)
- a walkable text element for agents (K561)
- regular expressions
- printing

The one real gap in robustness is that unsaved text is not protected at shutdown or when the program is ended (H1).

---

## High

### H1: Shutdown or End task kills Notepad with no prompt, and up to about 15 s of typing is lost

- **Subsystem:** the app's lifecycle, shutdown and unsaved work
- **Where:** main.c 3271-3274 (kui_run_app), main.c 2797 (rescue_unsaved), main.c 121-122 (RECOVERY_IDLE_MS 1500, RECOVERY_EVERY_MS 15000). Notepad never calls `signal_handle(SIGTERM, ...)`.
- **Description:** The shutdown state machine (docs/POWER.md) sends SIGTERM to every program and kills it 5+2 s later. SIGTERM's default action ends the program (abi/signal.h). Notepad installs no handler. rescue_unsaved runs only when kui_run_app returns (the window closed from outside), so SIGTERM never reaches it. Music, by contrast, installs `on_sigterm` (music/main.c:1174, 1203). The desktop's power_action (desktop/dialogs.c, near line 2083) asks no window about unsaved work.
- **Evidence:** a grep for `signal_handle` and `SIGTERM` in user/programs/notepad finds nothing. The recovery write is scheduled only after 1.5 s idle and at most every 15 s (main.c 356-357).
- **Failure scenario:** The person types for 10 s, then chooses Restart or Shut down (or Task Manager's End). Notepad dies at once, and no "Save changes?" appears. What the last recovery file holds depends on timing. If the person typed continuously for under 15 s since the last write, or never paused 1.5 s, that text is gone. An untitled document that never reached a recovery write is lost entirely. Windows 11 Notepad keeps every tab's unsaved text across a restart.
- **Severity:** High, because it is silent data loss on an ordinary action. **Confidence:** confirmed by reading.
- **Fix:**
  - Install a SIGTERM handler that only sets a flag. On the next loop turn, cancel any running recovery job and write the recovery file synchronously (recovery_write), which is well inside the 5 s budget for normal sizes.
  - If that fails, say so in the log line.
  - Longer term (docs/POWER.md claims): hold a power claim while the document is modified, so the shutdown screen can show "Notepad has unsaved changes" with Save, Don't save and Cancel. This is the r3 F2 step.
- **Verify:**
  - A kernel test starts Notepad with a modified document, sends SIGTERM, and checks that a complete recovery file with the typed text exists after exit. Without the fix there is no file, or a stale one.
  - A second test does the same through the shutdown state machine.
- **Dependencies:** the desktop's shutdown protocol, for the prompt part.
- **Status:** the shutdown prompt is already known (audit 15 r3 F2, docs/audit/BUGS_AND_RISKS.md:695, "its own step"). Notepad's missing SIGTERM flush is not recorded separately and can be fixed now, independently.

---

## Medium

### M1: Save overwrites another program's change without asking

- **Subsystem:** file I/O and concurrency with other writers
- **Where:** main.c:877 (save_command) and main.c:752 (save_to). fileio.c doc_save has no call to `doc_disk_check`. The check runs only from the 2 s poll (main.c 2344-2346) while the window is active.
- **Description:** A change on disk is noticed only by the poll, and only while Notepad's window is active and no dialog is open (main.c:1253). Save never checks. The window misses it in these cases:
  - a change made while Notepad is inactive or behind another window, which is exactly when another program writes
  - a change within the last 2 s
  - a change made while a dialog was open
  - a change the person answered "keep mine" to earlier and which then changed again
  - a file recreated after DISK_GONE (see M2)

  In each case Ctrl+S replaces the other program's version silently.
- **Evidence:** test_disk (selftest.c:1567) covers doc_disk_check only as a function. Nothing checks the path from Save to a check. The mtime is compared in whole seconds (fileio.c:251ff), so two writes in the same second with the same size are not seen at all.
- **Failure scenario:** The person edits config.txt in Notepad, switches to a terminal and runs a tool that rewrites config.txt, then clicks back and presses Ctrl+S straight away. The tool's output is lost, and there is no undo.
- **Severity:** Medium. **Confidence:** confirmed by reading.
- **Fix:**
  - In save_command, call doc_disk_check before save_to when `disk.known` is set. On DISK_CHANGED, ask "X was changed by another program. Overwrite, Reload or Cancel". The person answers, because the action is destructive, so make it KUI_PERSON_ONLY.
  - Use nanosecond mtimes if file_info has them, or add the file's identity or generation.
- **Verify:** a selftest that loads a file, modifies the document, rewrites the file through put_file, then calls save_command through the window harness, and expects the dialog and the file unchanged. It fails today.
- **Status:** not found in PLAN.md.

### M2: After "deleted or moved", a file recreated at the same path is never noticed

- **Where:** main.c:1261 (`app.doc.disk.known = false`). main.c:2309 and 2344 poll only while `disk.known` is set.
- **Description:** DISK_GONE turns the watch off for good. An editor that deletes and rewrites a file (the way many save), or a `mv new old`, brings a new file back at the path. Notepad never looks again. Reload is disabled too (main.c:1612), and the next Save overwrites the new file silently.
- **Failure scenario:** Another tool saves by unlink plus create. Notepad says "deleted or moved... Save to write it again". The person saves, and the other tool's new contents are gone.
- **Severity:** Medium. **Confidence:** confirmed by reading.
- **Fix:** keep polling after DISK_GONE, and keep a "gone" state. When the path exists again, treat it as DISK_CHANGED, so M1's save-time check covers it.
- **Verify:** a selftest that deletes, recreates, then saves through the window, and expects the overwrite question.
- **Status:** not found in PLAN.md.

### M3: Text restored from a recovery file can overwrite a later version of the original file

- **Where:** recovery.c, around line 352 (recovery_load: doc_replace_text, path, format, `save_point_lost = true`). main.c:1078 (offer_recovery). The recovery header (recovery.c:109) records path, eol, bom and encoding, but not the original file's size or mtime at the time of the crash.
- **Description:** After a restore, `disk.known` is not set from the state the original had at crash time, so nothing tells the person that the file on disk has moved on since. The first Ctrl+S writes the restored text over it.
- **Failure scenario:** Notepad crashes with edits to report.txt. The person then edits report.txt in another program and saves. The next Notepad start offers the recovery, the person accepts and saves, and the other program's work is lost.
- **Severity:** Medium. **Confidence:** confirmed by reading.
- **Fix:**
  - Write the original file's size and mtime (or identity) into the header.
  - On restore, compare them with the current file. If it changed, say "report.txt changed after Notepad stopped" and make Save ask, as in M1.
- **Verify:** a selftest that writes a recovery file, changes the original, restores, saves through the window, and expects the question.

---

## Low

### L1: A read-only folder is reported as "the file may be read-only"
- **Where:** fileio.c:551-552.
- **Description:** file_save_begin returns -EACCES when it can't create the temp file in a folder that isn't writable. This code maps that to EPERM, whose text is "That is not allowed (the file may be read-only)." (fileio.c:71). For a writable file in a read-only folder the message is wrong. It should say that the folder can't be written and that Save as is the way out. Confirmed.
- **Fix:** tell apart the "file" case and the "folder" case: stat the folder, or have safesave return which step failed.
- **Verify:** a selftest with a writable file in a folder made 0555 that checks the detail text.

### L2: notepad.h describes the old save procedure
- **Where:** notepad.h:541-552.
- **Description:** The comment says the old file is moved aside to a backup name and the backup is deleted. The code uses file_save_begin and file_save_commit with file_replace. The quality bar asks for correct explanations, and docs must match the code. Confirmed.
- **Fix:** rewrite the comment to follow docs/SAFE_SAVING.md.

### L3: The disk check compares whole-second mtimes and the size
- **Where:** fileio.c:244-260.
- **Description:** A same-size rewrite within the same second is invisible. This is part of M1's cause. Confirmed.

### L4: The recovery file is not made private or nofollow, and its header breaks on a path with '\n'
- **Where:** recovery.c:100 (`FILE_WRITE | FILE_CREATE | FILE_TRUNCATE`) and recovery.c:109 (`path=%s\n`).
- **Description:** The folder, /config/notepad-recovery, belongs to the account of the current session, so the exposure is small. Still, the temp file is created with the default mode and follows a link planted at the name. Unsaved text can be sensitive, and safesave.c's make_temp already uses FILE_EXCLUSIVE|FILE_NOFOLLOW|FILE_PRIVATE. A file name containing a newline splits the header, and the recovery file is then rejected as garbage, so the text is lost. Confirmed.
- **Fix:**
  - Create the file with FILE_EXCLUSIVE|FILE_NOFOLLOW|FILE_PRIVATE.
  - Escape the path, or write it with its length in front.
- **Verify:** a selftest that recovers a document whose path contains '\n', and one that plants a link at the temp name.

### L5: Recovery write failures are silent
- **Where:** main.c, the recovery job's step result (the idle path near main.c:2303).
- **Description:** If /config is full or read-only, every recovery attempt fails without a status line. The person believes their text is protected when it isn't. Windows 11 shows nothing either, but its session store rarely fails. Confirmed by reading: failures are only logged or dropped.
- **Fix:** after N failures in a row, show a status line that stays until the next success ("Unsaved text can't be kept for recovery: disk full"), and put the state in `--json`.

### L6: The last-resort rescue goes to /tmp, mode 0644, on RAM
- **Where:** main.c:2811.
- **Description:** The fallback `/tmp/notepad-recovered-PID.txt` is readable by other accounts (the mode comes from doc_save's default) and disappears at shutdown. That is the very moment it is most needed (see H1). Confirmed.
- **Fix:**
  - Make the file private.
  - Prefer the person's home (a "Recovered" file next to Documents) before /tmp.
  - Tell the person where it went, in a dialog at the next start, not only on stdout.

### L7: doc_replace_text keeps read_only, binary, file_read_only and encode_bad from the previous document
- **Where:** document.c:764-789; recovery.c:352.
- **Description:** recovery_load relies on doc_replace_text, which resets undo, the save point and the format flag, but not these flags. Today offer_recovery runs only at start, on an empty document, so the effect is harmless in practice. A later caller (for example, recovery offered from a menu while a read-only file is open) would restore text that can't be edited or saved. Verdict: true but harmless today.
- **Fix:** reset the flags in doc_replace_text, or set them explicitly in recovery_load, as doc_load_handle does.

### L8: Two Notepads can restore the same recovery file, and "running" is decided by pid only
- **Where:** recovery.c (notepad_running and recovery_find).
- **Description:** Two windows started at the same time after a crash both offer and load the orphan file, giving two diverging copies. A pid reused by an unrelated program hides an orphan until that program exits. Likely; the race was not tested.
- **Fix:** claim the orphan by renaming it to one's own name before loading (the rename is atomic), and compare the program name as well as the pid.

### L9: Turkish İ folds to ı
- **Where:** search.c:35-36.
- **Description:** `c | 1` maps U+0130 İ to U+0131 ı, so a case-insensitive "İ" matches "ı" but not "i". The final sigma ς is not folded with σ. Minor correctness. Confirmed.
- **Fix:** special-case 0x130 and 0x131 (fold both to themselves, as Windows' invariant culture does), and fold 0x3C2 to 0x3C3.

### L10: The meaning tree's "Text shown" takes the first 400 bytes of each row
- **Where:** ui.c:65 (SHOWN_TEXT_MAX 400) and ui.c:541ff.
- **Description:** The cut falls on a byte count, so it can split a UTF-8 character and hand agents or screen readers invalid UTF-8. It also shows the start of each row, not the part that is on screen when the view is scrolled sideways. That is not "honest machine-readable state" of what the person sees. Confirmed.
- **Fix:** cut on a character boundary, and start at the first visible column (columns.c already maps columns to bytes).
- **Status:** related to K561 (a walkable text element), which is not the same issue.

### L11: An agent can read the whole document
- **Where:** ui.c (agents may use Find, Go to, Select and the view settings) and main.c execute.
- **Description:** Through Go to or Find followed by reading "Text shown", an agent can page through every line, so the summary's "what the person sees" scope is not a limit. This may be intended, since the agent acts for the person. If so, docs/AGENTS.md and the grant should say that opening a document in Notepad shares all of it with an agent that has the window. Otherwise, reading should need a grant. Confirmed by reading.
- **Fix:** an owner decision: document it, or limit reading to the visible rows and require a grant to move the view.

### L12: The notice of an agent's change disappears with the next command
- **Where:** main.c (agent_changed sets a transient status).
- **Description:** docs/AI.md 3.1 asks that the person always see what an agent did. A Replace all by an agent is announced in a status line that the next keystroke clears. The change is undoable, which is good, but nothing lasting shows it. Confirmed.
- **Fix:** keep the notice until dismissed, or until the person's next edit, with "Undo agent's change" on it.

### L13: writable() probes the path, not the handle the chooser gave
- **Where:** fileio.c:230-237.
- **Description:** After a chooser load by handle, write access is probed by opening the path again. If the path is swapped meanwhile, the read-only flag describes a different file. This is cosmetic, because the save itself goes through safesave with nofollow and exclusive. Likely; not exploitable for writes.

### L14 (performance): A huge replace-all or line-ending change needs about 3x the document's memory
- **Where:** document.c (undo keeps the removed span plus the inserted block) and search.c (replace all in two passes).
- **Description:** For a document near the 1 GiB limit, the operation needs about 3 GiB or it fails. It does fail cleanly (test_out_of_memory covers ENOMEM). But undo is not trimmed: a single record larger than UNDO_MAX_BYTES is still kept, because the newest record is always kept.
- **Fix:** past a threshold, ask "This change can't be undone. Continue?" (the person decides) and drop undo. Or store the removed span as a reference to a read-only mapping of the original.

### L15 (performance): Recovery rewrites the whole document every 15 s of editing
- **Where:** main.c:121-122 and recovery.c (4 MB slices).
- **Description:** For a 500 MB document, each pause rewrites 500 MB to /config. That costs flash wear, battery, and `/config` space twice over (.new plus the old file). Confirmed.
- **Fix:** past a size (for example 16 MB), keep recovery as a journal of undo records appended to a base copy, or write less often and say so.

### L16 (performance): Opening or reloading up to 1 GiB runs synchronously, with no progress or cancel
- **Where:** fileio.c (read_all grows to 2*doc_max+3 and reads in one go) and main.c check_disk (the automatic reload of an unmodified document).
- **Description:** The window freezes for the whole read. An automatic reload triggered by another program's write freezes it with no action by the person at all. Windows 11 Notepad shows progress.
- **Fix:** read in slices on the idle path, as recovery already does, with a progress bar and Cancel.

### L17 (performance): Per-frame and per-glyph costs in painting
- **Where:** view.c in_match (a linear search over up to 512 matches for each painted character), one gfx_draw_text_n call per glyph, view_layout calling all_visible twice per message in wrap mode, and ui.c copying up to 128 x 400 bytes into the meaning tree every frame.
- **Description:** This is bounded, but it is work on every frame that grows with what is on screen. The self-test's timings pass in QEMU. Nothing was measured on the Legion.
- **Fix:**
  - Binary search, or walk matches with a cursor in row order.
  - Draw runs of glyphs.
  - Build the meaning tree only when the generation or view changes.
- **Verify:** `make bench` or muslframes before and after.

---

## Info

- **I1:** The disk poll wakes the program every 2 s while the window is active (main.c:2344). This is acceptable. A file-change notification, if the kernel gets one, would remove it. Server note (K869): a headless `notepad --json` and `--save-only` path exists (selftest.c:2775), which suits a server without a display. Nothing in Notepad assumes a desktop beyond kui.
- **I2:** What is done well, and should be kept:
  - encoding detection and byte-exact round trips (the encode refusal gives the line and character)
  - safe saving through safesave, with permissions kept (test_disk)
  - the recovery job written in slices, where an edit cancels the job and the old file stays whole (test_recovery)
  - person-only commands re-checked in execute, and person-only dialog answers refused for agents
  - the long-line checkpoints
  - honest binary and read-only handling

## AI partnership (docs/AI.md 3.1)

- The controls are named, commands carry person-only marks, and destructive answers are refused from agents. Good.
- The gaps are L10 (the shown text isn't what is shown), L11 (the real read scope isn't written down) and L12 (the notice of an agent's change doesn't last).
- `--json` gives machine-readable state. Recovery health (L5) and the disk-change state (M1, M2) should be added to it.

## Verdict

Notepad's editing core, encodings and safe saving are production-quality and well tested. H1 is a real silent data loss on shutdown or End task, with a cheap local fix (a SIGTERM flush) that is independent of the desktop's shutdown prompt. M1-M3 are one class of problem: Notepad can overwrite another writer's newer file without asking. Each needs a check at save time and a person-only question. Classification: **FUNCTIONAL BUT INCOMPLETE**. It becomes COMPLETE for its scope once H1 and M1-M3 are fixed with tests. The Windows 11 gaps are known debt (K556-K561).
