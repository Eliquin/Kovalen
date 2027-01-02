# Audit 18 - independent review: `user/programs/paint` (Paint)

- Reviewer: fresh independent agent (has not seen the lead's plan or the
  other audit reports; PLAN.md debt rows were searched only after the
  findings were formed, to mark "already known").
- Branch: `wip/audit18` (= Development at Helium-856). Read-only review:
  nothing in the repository was changed.
- Method: the owner's audit command (docs/audit/OWNER_AUDIT_COMMAND.md),
  CLAUDE.md's quality bar ("Mature apps, not ports"), PLAN.md section 5,
  docs/AI.md 3.1, docs/SAFE_SAVING.md, docs/TOOLKIT.md (kui, chooser).
- Windows 11 counterpart: Paint (layers, transparency, selection, text,
  zoom, resize/crop, undo, PNG/JPEG/GIF/TIFF/HEIC save).
- Two host experiments in
  `/tmp/claude-0/s/442377381249/scratchpad/audit18/c-paint-work/`
  (`flood.c`: a host copy of the flood fill; `seldraw.c`: the inner loops
  of a floating-selection move). Nothing ran in QEMU (the lock is shared).

## Scope actually inspected

Read fully (line by line):
- `paint.h` (953), `image.c` (249), `fileio.c` (381), `history.c` (454),
  `raster.c` (720), `select.c` (290), `colors.c` (130), `main.c` (2896),
  `tools.c` (1645), `view.c` (511).
- `ui.c`: the header and agent rules, the ids, the menus and context
  menu, command flags, the canvas and its damage, the hidden "Picture"
  state group, the status bar, the message dialog, the colour square, hue
  bar and preview painters (about 60 % of its 1827 lines).
- `icons.c`: the set's memory handling (`icons_make`, `icon_image`,
  `icons_free`).
- `selftest.c`: `test_files`, `test_out_of_memory`, `test_speed`, the
  start of `test_window` and the agent checks (grep).

Skimmed:
- `ui.c`: the ribbon templates and layout (lines ~330-620, ~760-1230),
  the properties/resize/colours dialog layouts (~1520-1615, ~1690-1827).
- `icons.c`: the pictogram drawings (lines ~80-260: plain gfx calls on a
  fixed surface).
- `selftest.c`: the rest of the window test, the golden pictures.

Followed outside the folder only as far as needed: `user/gfx/image.c`
(`dec_output`, `gfx_image_decode`: the caller's allocator contract),
`user/gfx/bmp.h`/`bmp.c` (`gfx_bmp_decode` size check), `user/gfx/jpeg.c`
(EXIF orientation and `gfx_image_info` sizes), `user/lib/clipboard.c`
(`clipboard_has`, `clipboard_sequence`), `user/kui/app.c` (where
`keys_msg` messages come from: person only), `user/kui/kui.h` (agent
rules, `kui_choose`, `kui_save_finish`), `user/kui/run/kovalen.c` (the
chooser does not block the app's window), `docs/POWER.md` (shutdown
sends SIGTERM), `README.md` (/tmp is RAM, emptied at logout), Notepad's
recovery file (for comparison), Snip's PNG writer.

Not inspected: the gfx decoders themselves (PNG, JPEG, GIF, BMP parsing;
they have their own fuzzer `tools/fuzz/images` and belong to another
audit part), kui internals beyond the contracts named above, the kernel.

## Severity counts

| Critical | High | Medium | Low | Info |
|---|---|---|---|---|
| 0 | 0 | 6 | 9 | 2 |

Confirmed defects: M1, M2, M3, M4 (measured), M6, L2, L3, L4, L5, L7, L8,
L9. Design/maturity gaps and recommendations: M5, L1, L6, I1, I2.

---

## Findings

### M1 - Open (and Paste from) through the file chooser replaces a picture changed while the chooser was up, without asking

- Subsystem: Paint, File > Open / recent / Save-then-continue flow.
- Files: `user/programs/paint/main.c` `request()` (~929), `perform()`
  ACTION_OPEN (~946), `chosen()` (~2142-2160), `saved()` (~2232-2239).
- Description: the "save changes?" check runs once, in `request()`,
  before the chooser is asked. The system chooser is not modal to Paint
  (kui_choose just sends a request; `user/kui/run/kovalen.c` 476-500 keeps
  a slot and nothing blocks the app's input; TOOLKIT.md 5 describes the
  chooser as a separate portalk window). When the answer comes,
  `chosen()` calls `opened()` -> `take_picture()` -> `history_clear()`
  and frees the picture without looking at `history_modified()` again.
  The same holds for `saved()`: after a Save that came from "Save changes?
  - Save", it runs `perform(pending)` (New, Open, Exit) without re-checking
  what was drawn between the write and the SAVED answer.
- Evidence: `chosen()` lines ~2152-2159 (`opened(&next, path, ...)`, no
  modified check); `saved()` ~2236-2239 (`perform(next)` directly).
- Failure scenario: a saved picture is open; the person presses Ctrl+O
  (nothing unsaved, so the chooser opens at once), goes back to the Paint
  window (still live), draws for a minute, then picks a file in the
  chooser: the new drawing is discarded with no question and no undo
  (history cleared). Second scenario: close the window with unsaved
  changes, "Save", an Untitled picture gets the Save chooser; after
  choosing, a stroke made while "Saving..." is shown is lost when SAVED
  arrives and Exit runs.
- Severity: Medium (silent loss of the person's work; needs the person to
  keep working while the chooser is open, which the non-modal design
  allows). Confidence: confirmed by reading (no test run).
- Fix: in `chosen()` for CHOOSE_OPEN, and in `saved()` before
  `perform(next)`, if `history_modified()` became true after the request
  (keep the history position/"generation" at request time), go through
  `request()` again (ask "save changes?") instead of acting. Simpler
  alternative: treat the chooser as modal for the picture (refuse canvas
  input and commands that change the picture while `choose_request != 0`,
  with a status line saying why). Notepad has the same pattern
  (`user/programs/notepad/main.c` ~2444-2456): fix both together.
- Verify: a window self-test: open a chooser (scene_chooser), draw a
  stroke with `win_pointer`, answer the chooser with `win_chosen`; today
  the stroke vanishes and `history_modified` is false; with the fix the
  ASK_SAVE dialog appears. Same for Save -> stroke -> `win_saved` with a
  pending Exit.
- Dependencies: none. Status: open. Not found in PLAN.md.

### M2 - An agent's allowed Image commands can make the person's picture unrecoverable (undo history eviction)

- Subsystem: Paint undo history vs. agent permissions (docs/AI.md 3.1:
  the person in control of anything destructive).
- Files: `history.c` `push()` (~303-305), `history_replace_picture()`
  (~341-357), `make_room()` (~60-79); `main.c` `resize_answer()`,
  `properties_answer()`, `transform()`, `crop()` (agent paths,
  `agent_did`); `ui.c` header (the agent contract).
- Description: agents may crop, resize/skew, rotate, flip and change the
  canvas size; the design promise is "each is one undo step". But each
  size-changing step stores the whole previous picture, and `push()` then
  drops the oldest steps until the total is under HISTORY_MAX_BYTES
  (160 MiB). Nothing stops an agent's steps from evicting steps older
  than the agent's first action, including the one holding the person's
  original picture. Undo and Save are person-only, so the agent can't
  undo either.
- Evidence: `push()`: `while (h->count > HISTORY_MAX_STEPS || (h->bytes >
  HISTORY_MAX_BYTES && h->count > 1)) make_room(h);` - make_room drops
  step 0 first. `history_replace_picture()` charges the old picture's full
  size.
- Failure scenario: an Untitled 4000 x 3000 drawing (48 MB). An agent
  resizes it to 8000 x 4000 (allowed: 32 M pixels; step 1 keeps the 48 MB
  original), then rotates it (step 2 keeps the 128 MB enlarged one):
  176 MB > 160 MB, so step 1 - the person's original - is dropped. The
  person can now only undo to the (lossy) enlarged picture; the original
  exists nowhere. 100 cheap agent steps (e.g. flips) also push every
  earlier person step out (HISTORY_MAX_STEPS).
- Severity: Medium (irreversible change of the person's work by an agent
  through permitted commands). Confidence: confirmed by reading.
- Fix: mark steps with their source. An agent action that would need to
  evict a step it did not make is refused with a clear reason ("this
  would make your earlier changes impossible to undo; do it yourself or
  save first") and logged; or, at least, the step before the agent's
  first action in a run is pinned (never evicted while agent steps sit on
  top). Also name agent steps in the Undo menu ("Undo Rotate (agent)").
- Verify: self-test: a 4000 x 3000 picture, agent resize 200 % then agent
  rotate via `win_act` as KUI_SOURCE_AGENT; then person undo twice must
  give back the original pixels (today it can't: `history_can_undo`
  false after one undo).
- Dependencies: none (history only). Status: open. Not in PLAN.md.

### M3 - Unsaved pictures are lost on a crash, a shutdown or a logout; the "rescue" goes to RAM and to a console nobody sees

- Subsystem: Paint crash resilience (CLAUDE.md "Crash-resilient";
  docs/SAFE_SAVING.md covers the save, not the unsaved state).
- Files: `main.c` `rescue_unsaved()` (~2577-2592), `main()` (~2868-2876).
- Description: (a) no recovery file: a crash (or power cut) loses every
  change since the last save; Notepad, in the same tree, keeps
  `/config/notepad-recovery` and offers it back. (b) Shutdown sends every
  program SIGTERM then kills it (docs/POWER.md, "programs" phase); Paint
  has no SIGTERM handling, so the default action ends it with unsaved
  work and no question. Logout "ends every process of the person's
  session" (SERVICES.md 3). (c) `rescue_unsaved()` only runs when
  `kui_run_app` returns without Exit (the desktop went away), writes to
  `/tmp/paint-recovered-PID.bmp` - `/tmp` is a RAM file system emptied at
  logout (README "Logging out ... empties the clipboard and /tmp") and lost
  at power-off - and says so only with `printf` to the console, which a
  desktop user never sees. The comment "Unsaved changes are not thrown
  away" overstates what happens.
- Failure scenario: the person draws for an hour, the power policy shuts
  down on an empty battery (or the person signs out, or Paint hits an
  assertion in `swap_step`): the picture is gone; after a desktop crash
  the rescue file exists but nobody is told and it disappears at the next
  logout.
- Severity: Medium. Confidence: confirmed by reading (shutdown/logout
  behaviour from docs/POWER.md and SERVICES.md).
- Fix: reuse Notepad's recovery design (recovery.c): after a quiet
  period, write the picture (BMP or PNG, see M5) plus its path and
  history position into `/config/paint-recovery/PID.bmp` with the safe
  save, delete it on save/discard; offer it at the next start
  (`paint --json` like `notepad --json` for agents/tools). Handle SIGTERM
  by writing the recovery file (within the 5 s budget) instead of dying.
  Say where a rescue went in the next Paint window, not on the console.
- Verify: a KTEST like Notepad's: start paint with a scene, draw, kill
  with SIGKILL, start again -> the recovery is offered and matches; and
  SIGTERM -> a recovery file exists before exit.
- Dependencies: a recovery library exists for Notepad (reuse it). A
  system-wide "ask apps with unsaved work before shutdown/logout" is a
  larger separate item. Status: open. Not found in PLAN.md for Paint.

### M4 - Moving or transforming a large floating selection redoes the whole picture on every pointer move (measured 54 ms per move for 12 MP)

- Subsystem: Paint live previews (performance, "fast by design").
- Files: `tools.c` `redraw_live()` (~150-175), `select.c`
  `selection_draw()` (~223-255), `history.c` `history_restore_drawn()`.
- Description: each pointer move of DRAG_MOVE_SELECTION /
  DRAG_RESIZE_SELECTION (and each arrow-key nudge) restores every tile the
  last preview drew, refills the whole hole, then redraws every pixel of
  the floating selection with two 64-bit divisions per pixel
  (`sx = (x - rect.x) * pw / rect.w`, even when the selection is not
  scaled), touching the history row by row. For Select all on a big
  picture that is three full-picture passes per mouse event; then the
  union of old and new rect (the whole workspace) is repainted.
- Evidence (measured): `seldraw.c` in the work folder reproduces the
  restore + hole + draw loops for a 4000 x 3000 select-all moved by
  (5, 3): **54.3 ms per pointer move** on the host at -O2 (so < 20 moves a
  second before the repaint); an 8192 x 4096 picture is ~2.8x that. The
  first lift also copies the whole picture three times (lift, history
  tiles, hole).
- Failure scenario: Ctrl+A, then drag the picture on a 12-32 MP photo:
  the move visibly lags the pointer, CPU at 100 % for the drag.
- Severity: Medium (performance of a core editing action). Confidence:
  measured on the host (loops copied from the code; not measured on the
  Legion or in QEMU).
- Fix: (1) fast path when `rect.w == pixels.width && rect.h ==
  pixels.height`: `memcpy` runs (or a column table as `view_render_canvas`
  does) instead of per-pixel divisions; (2) better: don't draw the
  floating pixels into the picture while moving - composite them in
  `view_render_canvas` as an overlay (cost proportional to the visible
  window), and write them into the picture once, at commit; (3) restore
  only the tiles the new position no longer covers.
- Verify: extend `test_speed` ("big") with a select-all move of 10 steps,
  with a bound; measure before/after with the same test and on the Legion.
- Dependencies: none. Status: open. Not in PLAN.md.

### M5 - No way to save PNG (or any format with transparency); the refusal says "Kovalen has no PNG encoder", which is no longer true

- Subsystem: Paint file formats (maturity; honest messages).
- Files: `main.c` ~1474 and ~2092 (`"Kovalen has no PNG or JPEG encoder
  yet"`), `fileio.c` (BMP writer only), `save_command()`.
- Description: Paint opens BMP/PNG/JPEG/GIF but saves only 24/32-bit BMP.
  Every edited photo or screenshot becomes a BMP several times larger
  (a 12 MP JPEG of ~4 MB saves as a 36 MB BMP), and Paint refuses to
  overwrite the PNG it opened. The message telling the person why is
  false: a PNG writer is already in the tree and shipped (Snip saves PNG
  with `png_write_xrgb`, `user/lib/kondensar/kz_png.c`, PLAN.md Snip
  entry). Alpha is also always flattened on white at open
  (`image_flatten`), so a PNG with transparency loses it; Windows 11 Paint
  keeps transparency (and layers).
- Severity: Medium (maturity against the Windows 11 app, plus a false
  user-facing statement). Confidence: confirmed by reading.
- Fix: save PNG through `png_write_xrgb` (Save as type by extension;
  Save over an opened PNG allowed), keep BMP; correct the messages now.
  JPEG stays a documented refusal (no maintained encoder ported) - or a
  debt row. Transparency/layers: a separate design step (the core assumes
  opaque pixels everywhere: paint.h "THE PICTURE").
- Verify: self-test round trip: save PNG, load it back, same pixels; a
  power-cut save test like the BMP one; window test: opened PNG + Ctrl+S
  writes a PNG in place.
- Dependencies: kz_png's PNG writer (exists). Status: open.

### M6 - Skewing a free-form selection selects the new corners depending on colour 2's blue channel

- Subsystem: Paint selection transforms.
- Files: `tools.c` `tools_transform_selection()` (~790-825), `main.c`
  `resize_fn()` (~990-1005), `image.c` `image_skewed()`.
- Description: for a masked (free-form or inverted) selection, the mask is
  turned into a picture (selected = white, not = black) and sent through
  the same transform function with the same context. For Resize and skew
  the context's `fill` is colour 2, so the corners the skew adds to the
  MASK picture are filled with colour 2; the mask is then rebuilt as
  `(pixel & 0xFF) > 127`. With colour 2 white (the default) the new
  corners become selected and are dropped onto the picture as solid
  colour-2 triangles outside the lasso's shape; with a dark colour 2 they
  are not. The result depends on an unrelated colour's blue byte.
- Failure scenario: lasso a round shape, Ctrl+W, skew 30 degrees: two
  white wedges appear around the skewed shape (default colours); with
  colour 2 = navy they don't.
- Severity: Medium-low, rated Medium because it silently changes pixels
  outside what the person selected. Confidence: confirmed by reading (not
  run).
- Fix: transform the mask with its own context whose `fill` is 0
  (unselected), e.g. a `mask` flag in `struct resize_args`, or make
  `tools_transform_selection` pass a second context for the mask.
- Verify: self-test: lasso triangle, skew with colour 2 white and black;
  the mask's corner bytes must be 0 in both.
- Dependencies: none. Status: open.

### L1 - The history budget evicts older undo steps for a preview that may still be cancelled

- Files: `history.c` `save_tile()` (~195-197).
- Description: while a live step grows (a floating selection being moved,
  a big shape preview), `save_tile()` drops old steps as soon as
  `h->bytes + s->bytes > HISTORY_MAX_BYTES`. If the person then presses
  Esc (`history_cancel`), nothing was changed but the older undo steps are
  gone. Example: 8192 x 4096 picture, Ctrl+A and start a move: the lift
  saves every tile (~128 MB) and all earlier steps are evicted; Esc
  leaves an unchanged picture with no undo left.
- Severity: Low. Confidence: confirmed by reading.
- Fix: for live steps, allow the open step to exceed the budget
  temporarily and trim at `history_commit()` only (the memory is already
  spent on the floating copy anyway), or refuse the lift with a message
  when it would evict.
- Verify: history unit test: 3 steps, then a live step touching more
  than the budget, cancel -> the 3 steps are still undoable.
- Status: open.

### L2 - A new file named on the command line is saved as BMP data under any extension

- Files: `main.c` `main()` (~2845-2850), `save_command()` (~897-910).
- Description: `paint photo.png` for a missing file sets `app.path` and
  leaves `app_from_other_format` false, so Ctrl+S writes BMP bytes into
  `photo.png`. The typed Save as and the chooser both refuse a non-.bmp
  name (`has_bmp_extension`), this path doesn't.
- Severity: Low (a mislabelled file; gfx sniffs content so Paint reopens
  it, other systems may not). Confidence: confirmed by reading.
- Fix: in `main()`, treat a missing file without a `.bmp` extension like
  "from another format" (Save asks for a .bmp name), or once M5 lands,
  pick the encoder by extension and refuse unknown ones.
- Verify: self-test: scene with `app.path` = "x.png", Ctrl+S -> the Save
  as prompt, no file written.
- Status: open.

### L3 - "Not enough memory" reported for errors that are not memory

- Files: `main.c` `memory_problem()` (~1010-1022) used by `paste()`
  (~1198-1213) and others; `tools.c` `draw_text()` (~478-481),
  `check_target()`.
- Description: `memory_problem()` says "Not enough memory to paste." for
  any error other than -EFBIG: a corrupt BMP on the clipboard
  (`clipboard_get_picture` -> -EINVAL) or a clipboard read error (-EIO,
  -EACCES) is reported as a memory shortage. `draw_text()` sets
  `-ENOMEM` when the scaled text's scratch surface can't be made, which
  also happens when the text box is simply larger than a surface may be
  (a box dragged far past the picture at 12.5 % zoom), then
  "Not enough memory: part of this could not be drawn." Against AI.md 3.1
  "clear refusals that say which rule decided".
- Severity: Low. Confidence: confirmed by reading.
- Fix: map errors with `paint_error_text()` (add "The clipboard's picture
  is damaged." for -EINVAL); clamp the text box to the picture (as the
  marquee is) before making the scratch surface.
- Verify: self-test: put a truncated BMP on the (scene's) clipboard path
  and paste -> the status names a damaged picture.
- Status: open.

### L4 - Agents can dismiss Paint's error notices and press OK on a dialog the person is still typing in

- Files: `main.c` `dialog_message()` (~293-307: person_only only for
  ASK_SAVE and REPLACE), `paint_update()` MSG_DIALOG_BUTTON (~2491-2495),
  `properties_answer()` / `resize_answer()`.
- Description: a notice such as "Paint can't save garden.bmp. The disk is
  full. The file was not changed." is not person-only, so an agent can
  press its OK before the person reads it. Likewise an agent can press OK
  in the Properties or Resize dialog the person opened while a number is
  half typed ("10" of "1000"), shrinking the canvas (undoable, but see M2
  for the limits of undo).
- Severity: Low (AI partnership: the person should always see what
  happened to their files; destructive answers stay theirs).
  Confidence: confirmed by reading.
- Fix: make notices about the person's files (open/save failures)
  person-only; let an agent answer only dialogs the agent opened (record
  the opener's source in `struct dialog`).
- Verify: window self-test: a save failure notice, `win_act` as agent on
  its button -> -EACCES; a Properties dialog opened by the person, agent
  OK -> -EACCES.
- Status: open.

### L5 - The Paste button asks the kernel about the clipboard on every frame, and goes stale when idle (K702's "checked" note is wrong for Paint)

- Files: `ui.c` `big_command(ui, "Paste", CMD_PASTE, ...)` (~934) ->
  `command_flags()` -> `main.c` `command_enabled(CMD_PASTE)` ->
  `paste_available()` -> `clipboard_has()` and `own_clip_valid()` ->
  `clipboard_sequence()` (`user/lib/clipboard.c` 211-222: each is a
  `clipboard_info` system call).
- Description: the ribbon's Paste button is described every frame (every
  hover, every stroke segment), so Paint makes one or two clipboard system
  calls per frame; and while Paint is idle its Paste state doesn't follow
  a copy in another app. PLAN.md K702's note (30 December 2026) says Paint
  reads the clipboard "only when a menu opens" - not true for the ribbon.
- Severity: Low. Confidence: confirmed by reading. Partly known as K702.
- Fix: cache the clipboard state per frame burst (re-read on window
  activation, menu open, and at most every N ms), or the WM_EV_CLIPBOARD
  notification K702 proposes.
- Verify: count `clipboard_info` calls in a scene stroke of 100 moves
  (a counter in the scene) before/after.
- Status: open (correct K702's note).

### L6 - No reaction to memory pressure: up to 160 MiB of undo and a 128 MiB private clip are kept when RAM is short

- Files: `history.c` (HISTORY_MAX_BYTES), `main.c` `own_clip`.
- Description: Paint never handles SIGMEMORY (K835; `malloc_release()` /
  `malloc_release_soon()` exist in user/lib/malloc.c) although it holds
  the largest reclaimable memory of any desktop app: redo steps, old undo
  steps, and `own_clip` (a copy too big for the system clipboard, kept
  even after another program copied something, until Paint's next copy
  or exit).
- Severity: Low. Confidence: confirmed by reading.
- Fix: on SIGMEMORY set a flag; in the next update drop redo steps, then
  undo steps older than the last few (say so in the status line), free a
  stale `own_clip` (sequence changed) and call `malloc_release()`.
- Verify: a test that raises the flag and checks history bytes fall and
  `own_clip` is freed when stale.
- Status: open.

### L7 - No-op steps mark the picture as changed

- Files: `tools.c` `tools_delete_selection()` (~700-716), selection
  moves, `history.c` `history_commit()` (commits any step with saved
  tiles).
- Description: a live step commits whenever it saved tiles, even if the
  pixels end up identical: Paste then Delete (the floating pixels go, no
  hole) leaves an "Undo Paste" that does nothing and the title's "*";
  moving a selection and dropping it back in place does the same. The
  meaning tree then reports "(changed, not saved)" for an unchanged
  picture, and Close asks to save.
- Severity: Low. Confidence: confirmed by reading.
- Fix: at commit, drop saved tiles whose pixels equal the picture's
  (cheap: only the step's tiles), and commit nothing if none differ.
- Verify: window test: Ctrl+V, Delete -> `history_modified()` false and
  no undo step.
- Status: open.

### L8 - Saving over an opened 1/4/8/16-bit or RLE BMP silently rewrites it as 24-bit

- Files: `fileio.c` `picture_load_handle()` (~444-445 `*bits = ... 24`),
  `main.c` `save_command()`.
- Description: a paletted BMP (icons, pixel art) opened and saved with
  Ctrl+S is replaced by a 24-bit BMP, typically 3-8 times larger, with no
  note. Windows Paint warns about colour/format changes.
- Severity: Low. Confidence: confirmed by reading.
- Fix: keep the source bit depth when the picture still fits its palette,
  or ask once ("Saving as 24-bit will make the file larger").
- Status: open.

### L9 - Canvas growth fills with a different colour depending on how it was done

- Files: `main.c` `properties_answer()` (white), `paste_picture()`
  (colour 2), `tools.c` DRAG_CANVAS release (colour 2).
- Description: Properties fills the new area with white; the canvas
  handles and a big paste fill with colour 2. Inconsistent behaviour for
  one operation.
- Severity: Low. Confidence: confirmed by reading.
- Fix: one rule (Windows 11: white) for all three, documented.
- Status: open.

### I1 - Float-to-int conversions on extreme coordinates are unguarded

- Files: `raster.c` `row_range()` (~326-334) clamps `y1` only from above
  and `y0` only from below; `polygon_spans()` (~494-498) the same for
  `bottom`/`top`; `tools.c` `points_box()`.
- Description: `floor_i`/`ceil_i` cast floats to `int32_t`; a shape whose
  box lies entirely above or below the clip by more than 2^31 would be UB.
  Coordinates come from the pointer (bounded by the screen and zoom), so
  this is unreachable today; agents can't draw.
- Severity: Info. Confidence: speculative (unreachable now).
- Fix: clamp both ends in float (as `selection_set_lasso` already does).

### I2 - The colour square's pixel cache is never freed

- Files: `ui.c` `square_pixels` (~1621-1650).
- Description: kept for the process's life after the Edit colours dialog
  closes (up to ~3 MB at 400 % scale). Harmless; free it on dialog close
  or at exit for clean leak checks.
- Severity: Info.

---

## Things checked and found correct (no finding)

- Hostile picture files: size read from the headers and checked against
  Paint's limits before any pixels are made; the decoder allocates through
  Paint's allocator exactly once with the checked size (`picture_pixels`
  refuses a second or different request); an EXIF-rotated JPEG reports
  the rotated size in `gfx_image_info`, so the single allocation matches;
  the file size is bounded (PAINT_MAX_FILE) and read with short-read and
  shrink handling; every failure leaves the old picture untouched.
- Clipboard pictures: `gfx_bmp_info` first, `image_size_ok`, then
  `gfx_bmp_decode` checks the surface is large enough.
- width*height*bpp overflow: every size goes through `image_size_ok`
  (64-bit product, 8192 a side, 32 M pixels); BMP row buffer 64 KiB vs at
  most 32 KiB rows; `write_bmp` handles short writes and zero progress.
- Safe saving: `file_save_begin/commit/abort`, fail-injection at write,
  sync and replace, and the kernel power-cut test (K251). The chooser's
  save counts as saved the state written (`history_mark_written`).
- Flood fill: no recursion, bounded stack + row re-scan; measured with a
  host copy (`flood.c`): 8192 x 4096 random noise (10-38 % walls) at most
  1.23 s on the host, 8 re-scan passes; a white 4000 x 3000 picture
  0.05 s. Adequate; it is synchronous (no progress or cancel).
- Undo: tile swap is exact and cannot fail; a failed tile save in a live
  step draws nothing, in a normal step drops the whole history (so older
  steps can't undo into a mixed picture); an undo step that doesn't match
  the picture's size aborts loudly.
- Idle cost: no timers at rest (the airbrush timer only while spraying;
  focus retries bounded to 8); damage rectangles limit repaints.
- Agents cannot draw (the canvas takes only the person's raw pointer and
  keys; `keys_msg` messages are always PERSON in kui), cannot use files,
  clipboard, Undo/Redo, Delete or Exit (KUI_PERSON_ONLY plus
  `command_person_only` refused again in `command_from`), and cannot
  answer ASK_SAVE/REPLACE/typed-path dialogs.

## Feature maturity (against Windows 11 Paint)

Classification: **FUNCTIONAL BUT INCOMPLETE.** The core (pixels, undo,
selection, shapes, fill, text, zoom, resize/skew/rotate/flip, BMP save,
chooser, drops) is solid and well tested; what a mature editor has and
Paint lacks:

| Capability | Windows 11 Paint | Kovalen Paint | Essential? |
|---|---|---|---|
| Save PNG / JPEG / GIF / TIFF | yes | BMP only (M5) | PNG essential now (writer exists) |
| Transparency (alpha) | yes (with layers) | flattened on white | later, with layers |
| Layers | yes | no | later (core assumes opaque) |
| Crash recovery / autosave | no (Notepad yes) | no (M3) | essential on Kovalen's bar |
| Text: any font, bold/italic/underline | yes | 3 faces, 9 sizes | optional |
| Brush size | slider | 8 fixed sizes | optional |
| Anti-aliased shapes | yes (smooth) | crisp only, by design | optional (a switch) |
| Zoomed-out rendering | filtered | nearest pixel (aliasing at 12.5-50 %) | optional (mipmap exists in gfx) |
| Rulers, image DPI/units | yes | grid only | optional |
| Print, set as background, share | yes | no (no printing in Kovalen) | later / debt |
| Background removal, generative fill | yes (AI) | no | later: a natural AI-partnership feature, with the person approving |

## Performance summary

- Per-frame: the whole window is described on every message (kui model),
  including one or two clipboard system calls (L5); otherwise cheap.
- Strokes: a history lookup per span, a few hundred pixels repainted:
  fine.
- Large selections: M4 (54 ms per move for 12 MP, measured on the host).
- Memory for a large picture: picture (<= 128 MiB) + undo (<= 160 MiB) +
  while opening a new file the old picture and history stay alive beside
  the mapped file (<= 128 MiB) and the new picture: ~550 MiB peak at the
  limits; a select-all lift adds two picture-sized copies. No reaction to
  pressure (L6).
- Text at sizes > 28 allocates and frees a scratch surface on every
  keystroke (draw_text); minor.

## AI partnership (docs/AI.md 3.1)

- Named controls and a hidden "Picture" group with honest state (path,
  modified, size, zoom, tool, colours, selection): good.
- Missing from the machine-readable state: whether a live edit (floating
  selection, shape, text) is in progress, the undo/redo step names and
  whether undo still reaches the saved state, and whether a chooser
  request is pending.
- Agent actions are announced only in the status line, which the next
  message overwrites; undo steps don't say an agent made them (M2 fix).
- Destructive reach: M2 (eviction) and L4 (notices, half-typed dialogs).
- Future: "remove background", "describe this picture" and similar agent
  features should arrive as undoable steps with the person's approval,
  which needs M2's source-marked steps first.

## Kovalen Server (K869)

Paint itself has no place on a console-only server. The picture core
(image.c resize/rotate/flip/skew, the BMP/PNG writers, fileio's checked
loader) is independent of the window but compiled together with kui
through paint.h; splitting the core header from the UI header would let a
headless `image` command (convert, resize, thumbnail) reuse the tested
code on a server.

## Verdict

Paint's core is carefully written: every size is checked, hostile files
and clipboard data are handled, undo is memory-bounded and exact, saves
are power-cut safe, agents are kept away from the person's files and
drawing, and the self-test is broad (fail-injection, OOM, speed, window,
agents, goldens). No critical or high defect was found. The weak points
are at the edges of the person's work: a non-modal chooser that can
discard changes made meanwhile (M1), agent commands that can push the
person's original out of the undo history (M2), no protection of unsaved
work against crash, shutdown or logout (M3), and a slow path for big
selections (M4). As a Windows 11-class app it is functional but
incomplete; PNG saving (M5) is the cheapest large gain because the writer
already ships with Snip, and its refusal message is currently untrue.
