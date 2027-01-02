# Audit 18 - independent review D: Photos (imgview), Kondensar (CLI), Kondensar (window)

Reviewer: a fresh agent that had not seen the plan or earlier audit reports
(PLAN.md debt rows were read only after the findings were formed, to mark
"already known"). Repository /home/user/Kovalen, branch wip/audit18
(= Development at Helium-856). Read-only review: nothing in the repository
was changed. One host reproduction was built in
/tmp/claude-0/s/442377381249/scratchpad/audit18/d-imgview-work (tree_hang.c,
see H1). No QEMU run.

## Scope inspected

Read fully:
- user/programs/imgview: photos.h, worker.c, loader.c, folder.c, main.c,
  actions.c, anim.c, render.c, view.c, ui.c.
- user/programs/kondensar: main.c, install.c.
- user/programs/kondensar-app: kzapp.h, job.c, core.c, main.c.
- Supporting: docs/audit/OWNER_AUDIT_COMMAND.md, PLAN.md section 5,
  docs/AI.md 3.1, user/lib/safesave.c (file_save_atomic / file_save_begin),
  user/gfx/system.c (gfx_file_read_all, gfx_image_save), user/gfx/image.h
  (decode limits), kui's agent section (KUI_SOURCE_AGENT, KUI_PERSON_ONLY).

Skimmed:
- imgview/selftest.c (test list, the agent and save tests), testdata.c,
  scene.c header; kondensar-app/ui.c (names, buttons, person-only use);
  docs/SAFE_SAVING.md (first part and headings); user/gfx/image.c,
  jpeg.c (decode entry); tools/fuzz/images/fuzz_images.c header;
  user/lib/kondensar (kz_internal.h limits, the extraction's comments,
  kz_name_check).

Not inspected:
- imgview/synth.c, most of imgview/selftest.c, kondensar-app/selftest.c,
  kondensar/kapp.h; the gfx decoders' bodies (fuzzed; audit 15 domain);
  the kondensar library's parsers in depth (audit 14 domain); user/fileops,
  user/transfer beyond the calls Photos makes.

## Severity counts

| Severity | Count |
|----------|-------|
| Critical | 0 |
| High     | 2 |
| Medium   | 7 |
| Low      | 12 |

---

## High

### H1. A hostile archive hangs Kondensar's window forever (folder index full)
- Subsystem: kondensar-app, tree building.
- File: user/programs/kondensar-app/core.c, tree_build (~line 450-520),
  index_find (line 417-431).
- Description: the open-addressing folder index is sized from the ENTRY
  count (`slots` >= count*4+64, minimum 64), but one entry can create one
  folder node per path component, and names may be up to KZ_NAME_MAX
  (64 KiB). When more folders are created than there are slots, every slot
  is taken and index_find's `for (;;)` probe never finds an empty slot: an
  endless loop at 100% CPU on the window thread.
- Evidence: reproduced on the host by compiling core.c's tree code
  unchanged with one entry `a/a/a/...(200 times).../f.txt` (a 406-byte
  name): `HANG: tree_build did not finish in 5 s` (exit 3). Any archive
  whose implied folders exceed 4*entries+64 does the same (e.g. 10 entries,
  each 20 folders deep with distinct names).
- Failure scenario: a person downloads a zip and double-clicks it, or
  picks "Extract here" in Files: the window never draws, the dry run never
  starts, the process spins until killed. Under Extract here the window is
  small and the person may not know what hangs.
- Severity: High (trivial, untrusted input, hangs the app; a denial of
  service on the everyday open path). Confidence: confirmed by host
  reproduction.
- Fix: size the index from the number of path components (count '/'
  across all names first), or grow the table (rehash) when load passes
  1/2; also a guard in index_find that stops after `mask+1` probes and
  returns an error ("damaged archive").
- How to verify: a core host test / selftest building a tree from one
  entry with 300 components and from 10 entries x 40 distinct folders;
  without the fix it never returns (guard with an alarm). Add such names to
  the kondensar fuzzer's corpus and drive tree_build from it.
- Dependencies: none. Status: new (not found in PLAN.md).

### H2. `kondensar uninstall --delete-data` deletes as root by path names under people's homes (swap race)
- Subsystem: kondensar CLI, app install/uninstall.
- File: user/programs/kondensar/install.c, delete_tree (line 377),
  delete_data (line 408), the report near line 457.
- Description: uninstall runs with root's rights and walks each
  /home/NAME/AppData/APP tree, a tree the account itself owns and can
  change, by building full path strings and deleting with FILE_NOFOLLOW.
  NOFOLLOW protects only the last component. Between reading a folder's
  entries and deleting "…/sub/entry", the owner can replace `sub` with a
  link to any folder (e.g. /config, another person's home): root then
  deletes files there. The walk also stops silently at 64 homes, depth 32,
  locked or unmounted homes, yet the summary says "Everyone's data ... is
  deleted".
- Evidence: delete_tree recurses with snprintf'd paths and calls
  file_delete/dir_delete on them; no handle to the base folder is kept,
  although confined lookups beneath a handle exist (K3, file_*_beneath).
- Failure scenario: a user with an installed app runs a loop that swaps
  ~/AppData/APP/x between a folder with many entries and a link to
  /home/other; the administrator uninstalls with --delete-data; files of
  the other account (or system files) disappear.
- Severity: High (root deletion outside the target, reached by an
  ordinary account). Confidence: likely (race window real by reading; not
  timed).
- Fix: open each home's AppData/APP once and delete beneath that handle
  (file_*_beneath, refusing links at every step), or reuse the fileops safe
  tree delete if it is handle-based; count what was skipped (locked homes,
  limits) and report it instead of "deleted".
- How to verify: a selftest hook that swaps an intermediate folder for a
  link between the read and the delete (deterministic); assert nothing
  outside the tree is removed and the report names the refusal.
- Dependencies: K3 confined lookups. Status: new.

---

## Medium

### M1. Photos' Delete dialog acts on whatever picture is current when it is confirmed
- Subsystem: imgview, delete.
- File: user/programs/imgview/main.c, command_delete (line 616),
  delete_confirmed (line 498), on_tick (line 1154-1191).
- Description: the dialog text names app.path at opening, but nothing
  records the target. delete_confirmed deletes app.path / app.current at
  confirm time. on_tick keeps advancing a slideshow (go(next)) while a
  dialog is open: it has no dialog check.
- Failure scenario: during a slideshow the person presses Delete; the
  dialog says "A.jpg will be moved to the Trash"; 4 s later the slideshow
  moves to B.jpg behind the dialog; the person presses "Move to the
  Trash" and B.jpg is trashed - or, on a volume without Trash, "deleted for
  good".
- Severity: Medium (wrong file deleted, possibly permanently).
  Confidence: confirmed by reading that the tick runs on under the dialog
  and that confirm uses the current path; the Delete shortcut's reach in
  slideshow mode is likely (the command is enabled whenever one picture is
  shown).
- Fix: store the dialog's target path (and folder generation) when it
  opens; pause the slideshow and timers while any dialog is open; on
  confirm, refuse if the target is no longer the same file.
- How to verify: a scene test: slideshow on, open Delete on A, advance the
  clock past slideshow_seconds, confirm; assert A is trashed and B is
  still there (fails today).
- Status: new.

### M2. Saving a rotation loses the picture's permissions and owner, and overwrites "X.photos~"
- Subsystem: imgview, save rotation.
- File: user/programs/imgview/actions.c, action_save_turn (line ~424-491;
  temp at 455, gfx_image_save at 456, file_replace at 471).
- Description: it writes "TARGET.photos~" with gfx_image_save - which is
  itself a safe atomic save (file_save_atomic) - and then file_replace's
  the temp over the target. Because the temp did not exist, it is created
  0644 and owned by the saver; the target's own mode/owner, which
  file_save_atomic would have kept, are lost. A private 0600 photo becomes
  0644 (readable by every account); root saving makes it root's. An
  existing file named "X.bmp.photos~" is silently replaced. A read-only
  picture is overwritten. The work is also saved twice.
- Failure scenario: a person keeps ~/Pictures/id-card.bmp at 0600, rotates
  and saves it: it is now world-readable.
- Severity: Medium (privacy loss on an everyday action). Confidence:
  confirmed by reading.
- Fix: call gfx_image_save(target, ...) directly (it is already power-cut
  safe, keeps mode and owner, and refuses read-only files); drop the
  temp and file_replace.
- How to verify: a selftest: a 0600 BMP, save a rotation, assert mode is
  still 0600 and an existing "X.bmp.photos~" is untouched.
- Status: new.

### M3. No deadline for a running decode job: one hanging picture stalls every preview and thumbnail
- Subsystem: imgview, loader/worker.
- File: user/programs/imgview/loader.c, loader_tick (~985), send_cancel
  (365), the cancel patience (CANCEL_PATIENCE_MS 1500).
- Description: only cancelled jobs are killed after the patience. An
  active, wanted job has no time limit; thumbnail jobs are cancelled only
  on folder change or removal. A picture that makes a decoder spin (a
  decoder bug, or a huge progressive JPEG on a slow stick) holds a helper
  indefinitely; with two helpers, two such files stall the grid and the
  previews. While any job is active the window also wakes every 100 ms.
- Failure scenario: a folder of camera pictures with two crafted files:
  the grid shows spinners forever; the person's CPU stays busy.
- Severity: Medium (availability, power). Confidence: confirmed by
  reading.
- Fix: a per-job deadline scaled from the header's pixel count and the
  file size; at the deadline kill and restart the helper and mark the
  entry failed with a reason ("took too long"); tick only when a deadline
  is near.
- How to verify: a selftest with a worker stand-in that never answers a
  given job; assert the entry becomes FAILED within the deadline and other
  thumbnails finish.
- Status: new.

### M4. Animated GIFs are decoded inside the window, past the helper crash wall
- Subsystem: imgview, animation and fallback.
- File: user/programs/imgview/anim.c (anim_start), loader.c decode_here
  fallback (~700).
- Description: helpers exist so a hostile picture cannot crash or take
  over the window, but animated GIFs (up to 16 MB / 4 MP) are read again
  and decoded frame by frame in the window process, and the re-read of up
  to 16 MB happens synchronously on the UI thread. decode_here (used when
  helpers can't run) decodes in-window after make_room(64 MB) whatever the
  real size.
- Failure scenario: a decoder bug in the GIF player is reached from any
  GIF in a folder being browsed; the window process (with the person's
  rights and Photos' open files) runs the attacker's bytes. A 16 MB GIF on
  a slow stick freezes the window while it is read.
- Severity: Medium (defence in depth; the decoders are fuzzed, which
  lowers likelihood). Confidence: confirmed by reading.
- Fix: play GIFs from the helper (frames composited into the shared
  block, a frame index in the header), or at least read and parse in a
  worker thread; make_room from the header's real size.
- How to verify: a test that kills the helper mid-GIF and asserts the
  window lives; a timing test that the window answers input while a large
  GIF loads.
- Status: related to K169 (parsing in-process, Kondensar) and K1360
  (desktop pictures in-process); not this instance.

### M5. Kondensar's CLI prints archive names raw to the terminal
- Subsystem: kondensar CLI.
- File: user/programs/kondensar/main.c, cmd_list (519, 534, 544),
  on_progress (262, 270), on_report (281), the overwrite prompt (291).
- Description: entry names and link targets from the archive go to printf
  unchanged. The library refuses "..", absolute names and drive letters,
  but not control characters, so ESC and C1 sequences reach the terminal.
  Other commands pass names through safe_text/safe_name (user/lib/
  command.c); Kondensar does not.
- Failure scenario: a zip whose names contain cursor-movement and erase
  sequences makes `kondensar list` hide entries (a link, an executable) or
  print a fake "test: all files fine" line; the overwrite prompt can be
  made to show a different file name than the one overwritten.
- Severity: Medium. Confidence: confirmed by reading.
- Fix: print every archive-derived string through safe_name/safe_text.
- How to verify: a selftest listing an archive with "\x1b[2K" and "\x9b"
  in names; assert the output holds no byte < 0x20 other than '\n' and no
  C1.
- Status: new for Kondensar (the same class was fixed for the other
  commands).

### M6. Agents can extract over the person's files and replace archives in Kondensar's window
- Subsystem: kondensar-app, AI partnership.
- File: user/programs/kondensar-app/ui.c (no KUI_PERSON_ONLY anywhere),
  main.c sheet_choose (SHEET_EXISTS: Overwrite, "for every file"; the
  FOR_REPLACE sheet; SHEET_DRY_RUN's Extract).
- Description: every button is reachable by an agent through kui_act:
  Extract, Overwrite with "do the same for every file", and "Replace the
  archive". An overwrite replaces the person's file for good (no Trash,
  no undo). AI.md 3.1 asks that the person stay in control of anything
  destructive; Photos marks Delete person-only, Kondensar marks nothing.
- Failure scenario: an agent asked to "unpack the update" answers
  Overwrite-all and replaces the person's edited documents with the
  archive's older copies.
- Severity: Medium. Confidence: confirmed by reading.
- Fix: mark Overwrite, Overwrite-all and Replace person-only (Skip and
  Rename stay open); or route an agent's overwrite through the person's
  yes (the Transfers pattern) and keep the old file in the Trash.
- How to verify: a selftest pressing Overwrite with KUI_SOURCE_AGENT
  expects -EACCES and the file unchanged.
- Status: new.

### M7. Photos re-decodes every picture for thumbnails on every folder open; no embedded or kept thumbnails; no folder watching
- Subsystem: imgview, performance and maturity.
- File: user/programs/imgview/loader.c (thumbnail jobs, thumbs budget =
  budget/6), folder.c (one read, no watch).
- Description: thumbnails come from full decodes of whole files (read
  whole up to 256 MB). The thumbnail budget (about 32 MB at the cap,
  ~300 thumbnails) means scrolling back re-decodes. EXIF embedded
  thumbnails are not used, and there is no kept thumbnail cache, so a
  folder of 2 000 camera JPEGs costs 2 000 full decodes on every visit.
  New or removed files do not appear until the folder is opened again.
  Windows Photos uses the system's thumbnail cache, embedded previews and
  folder change notices.
- Severity: Medium (performance on real folders, battery; maturity).
  Confidence: confirmed by reading (costs not measured).
- Fix: use the JPEG's EXIF thumbnail when it is large enough; a per-
  account thumbnail cache (safe-saved, keyed by path+size+mtime, private
  mode); a folder watch or a cheap re-scan on focus.
- How to verify: a benchmark opening a 500-picture folder twice; the
  second open should decode no full files.
- Status: new (K547 mentions previews for Files' pane, not this).

---

## Low

### L1. Helpers run with the person's full rights and no memory cap
- imgview/worker.c, loader.c helper spawn. Helpers could be placed in a
  resource group (rgroup_spawn) with a memory limit and a background
  memory band; a real sandbox is S7. Confirmed by reading. Fix: spawn in a
  group capped at the decode budget; test: a helper exceeding it is ended
  and the entry marked failed.

### L2. Pictures with level 0 over 48 MB double the peak memory
- imgview/worker.c: the decoder makes its own surface, then copies into
  the banded blocks; no max_memory is passed, so a 32 MP picture needs
  ~128 MB x2 plus the 256 MB file buffer plus mipmaps. Fix: decode
  straight into the bands (row callback), pass max_memory from the cache
  budget. Verify with the profiler's peak on a 32 MP file. Confirmed by
  reading.

### L3. Agents change the person's saved settings, the clipboard, and start programs
- imgview/main.c: CMD_WHEEL_MODE, CMD_MENUBAR, CMD_INFO/CMD_FILMSTRIP
  (toggle_pref), PM_SORT_PICK all call settings_save_prefs; CMD_COPY and
  CMD_COPY_PATH replace the clipboard; Open in Paint / Files spawn
  programs. photos.h says the person's settings are "never an agent's".
  Failure reasons are only painted (the picture element's name says it
  can't be shown, not why). Fix: do not save prefs on agent-sourced
  commands (apply for the session only); put the failure reason in the
  element's name. Confirmed by reading.

### L4. Kondensar's window hangs if its work thread can't start
- kondensar-app/job.c line 181-187: on thread_create failure run(j) is
  called on the window thread; a question (file exists) then waits on a
  condition nobody answers, and Cancel is unreachable. Fix: fail the job
  with "couldn't start" instead. Test: a thread_create failure hook.
  Confirmed by reading.

### L5. `kondensar pack` packs only the first 256 top-level entries, silently
- kondensar/install.c cmd_pack; the package may be incomplete, and an
  earlier .kapp in the folder is packed too. Fix: read all, refuse over a
  limit with a message, exclude the output file. Confirmed by reading.

### L6. Photos' folder read stops silently
- imgview/folder.c line 234: at FOLDER_MAX_FILES (20 000) or on a
  dir_read error the list just ends; the person is not told. Fix: a
  status line "showing the first 20 000" / "the folder couldn't be read
  whole". Confirmed by reading.

### L7. A new or renamed file is inserted by name under date or size sort
- imgview/folder.c folder_insert_entry. The grid order is then wrong
  until the next sort. Confirmed by reading.

### L8. Slideshow shuffle repeats pictures
- main.c line 1181: `next = now * 2654435761 % count` is a hash of the
  time, not a permutation; some pictures repeat, some never show. Fix: a
  shuffled order made at start (Fisher-Yates with the random generator).

### L9. Move to Trash polls on the UI thread for up to 2 s
- imgview/actions.c line 342-355: tc_list / tc_wait(20 ms) loop in the
  window thread; the window freezes on a slow volume. Fix: answer from
  the Transfers event asynchronously.

### L10. The kondensar library's "Kovalen has no openat()" is stale
- user/lib/kondensar (extraction comment): K3 confined lookups exist now
  and would close the folder-swap window during extraction (a target
  folder replaced by a link by another program of the same account).
  Library is audit 14's domain; noted only. Likely.

### L11. Test hooks stay in release binaries
- imgview `--selftest save PATH N` writer and photos_save_fail_step;
  kondensar `--test-cancel-after`. They run with the caller's rights, so
  harmless today, but release builds should drop them (the kernel already
  does, audit 13). Confirmed by reading.

### L12. Small parsing and rendering nits
- kondensar main.c parse accepts suffixes like "16K" for --max-entries
  without saying; render_surface mallocs a row table on every GIF frame
  (imgview/render.c); saving a rotation of a non-BMP writes a new,
  possibly huge BMP and loses palette/RLE/V5 metadata (no JPEG/PNG
  encoder, no lossless JPEG rotate). Confirmed by reading.

---

## Verified as fine (checked, no finding)
- The loader checks every header field from a helper against its own
  layout before reading pixels; a helper can only change pixels after
  DONE (harmless).
- Photos' Delete is person-only twice (the command and the dialog); an
  agent gets -EACCES (selftest line 1446-1463 proves it). Agents cannot
  send keys, so Enter on the dialog is the person's.
- View and render arithmetic clamps zoom, pan and sizes.
- Kondensar's extraction: plan first, nothing written before the person
  saw the dry run, .kzpart temp files created exclusive and NOFOLLOW, CRC
  checked, per-file sync, file_replace on overwrite, cancel removes
  half-written files; "..", absolute names and drive letters refused;
  encrypted entries refused (K166); the --compress-list file is deleted
  only when it is Files' own /tmp/kondensar-list-* file.

## Maturity (vs Windows 11)
- Photos: FUNCTIONAL BUT INCOMPLETE. Good: helper decoding, mipmaps,
  filmstrip, info pane with EXIF, slideshow, Trash. Missing versus Windows
  Photos: kept thumbnails and embedded previews (M7), folder watching,
  lossless rotation and saving in the original format, editing (crop,
  adjust), multi-select and batch actions, favourites/albums, video.
- Kondensar window: COMPLETE for zip/tar/gz with a careful dry run;
  FRAGILE on hostile names (H1). Versus Explorer/7-Zip: no 7z/xz/zstd/rar
  (K165), no encryption (K166), no drag out of the archive, no open-an-
  entry-in-place, no progress per entry with ETA.
- Kondensar CLI: COMPLETE for its formats; uninstall --delete-data
  FRAGILE (H2).

## Performance
- M3 (100 ms wake-ups while jobs run, stalls), M7 (full decodes for
  thumbnails on each visit), L2 (double peak), L9 and M4's synchronous
  reads on the UI thread. None measured here; each fix names a benchmark.

## AI partnership (AI.md 3.1)
- Photos: good base (Delete person-only, named controls, honest states),
  but agents change saved settings (L3) and failure reasons are not in the
  machine-readable tree.
- Kondensar window: no person-only gate on destructive answers (M6). The
  dry-run summary is a good, honest machine-readable plan; expose it as
  the list's names (it is) and keep it.

## Kovalen Server (K869)
- Kondensar CLI is what a server uses: H2 (root deletion by path) and M5
  (log/terminal injection through names) matter more there. Photos has no
  server role.

## Verdict
Photos is well built around its helper wall and person-only delete, but
has a real wrong-file delete (M1) and a permissions loss on save (M2).
Kondensar's extraction path is careful; its window hangs on a crafted
archive (H1, reproduced), and the CLI's data deletion as root is exposed
to a link-swap race (H2). Fix H1, H2, M1, M2 first; each has a test that
fails today.
