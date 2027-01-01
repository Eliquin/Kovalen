# Snip

Take a picture of a part of the screen, then copy it or save it. The
owner's request (25 December 2026): "a simple snipping tool. Similar to
what windows 11 has, nothing fancy". Of the design pictures the owner
chose **snip, copy and save only**: no pen, highlighter, eraser or crop.
The app is called Snip (`/bin/snip`), not by Windows' name, under the
project's rule on trademarked names.

## What the person sees

- **Super+Shift+S**, anywhere on the desktop: Snip starts (or, if it is
  running, it comes to the front) and the screen freezes at once.
- **The capture**: the frozen screen dimmed to half its brightness, the
  pointer and Snip's own window left out. A small bar at the top centre
  holds the three ways - **Rectangle**, **Window**, **Whole screen** -
  and **X**; the chosen way is outlined in the person's accent. A hint
  under it says what to do.
  - Rectangle: drag; the part shows clear with a 2 px accent outline
    and its size ("640 x 360"). Letting go takes it (at least 2 x 2).
  - Window: the window under the pointer is outlined; a click takes it.
  - Whole screen: a click takes the whole screen.
  - **Esc** or X ends the capture with nothing taken. Every other key
    and click belongs to the capture while it is up; Super+L still
    locks, and locking ends the capture.
- **The app** (Applications > Snip, kui): **New** (Ctrl+N), the way
  (segmented), a delay (none, 3, 5 or 10 seconds: time to open a menu
  first), **Copy** (Ctrl+C) and **Save** (Ctrl+S). The snip is shown at
  its own size (smaller if the window is), with its size in the status
  bar. A snip is copied to the clipboard as soon as it is taken, as in
  Windows. Save asks with the system's Save dialog and writes a PNG.
  The way and delay are remembered (`/config/snip.conf`).

## How it works

The desktop takes the picture, not the app: no program can read the
screen. `user/programs/desktop/snip.c`:

1. Snip sends `WM_SNIP` (way, delay). The desktop checks who sent it
   (below), and after the delay composes the scene once more into a
   surface of its own (`compose_scene`), leaving out the pointer and
   every window of the program that asked. Open menus are closed first.
2. While choosing, `compose_frame` draws the frozen picture dimmed (a
   shift per pixel, only in the damaged rectangles), the clear part,
   the bar and the hint. The live windows keep running underneath and
   are not shown.
3. The chosen part is copied into new shared memory and sent with
   `WM_EV_SNIP`, the handle **read-only**; the desktop's own copy is
   freed. The app checks the size against the mapping before reading
   (`wm.c`), copies the pixels and lets the mapping go.

Copy puts a 24-bit BMP on the clipboard, which holds up to 64 MB per
item (`CLIPBOARD_ITEM_LIMIT`; a 4K screen is 25 MB). If the machine
hasn't the memory free, Snip says so and Save still keeps it. Save writes a PNG with miniz, already in the tree for
Kondensar (`png_write_xrgb`, user/lib/kondensar/kz_png.c), written in
full and synced.

## Who may snip

The desktop listens to `WM_SNIP` only from:

1. the system's `/bin/snip` (a system program), started by this desktop
   (the Magnifier's and the on-screen keyboard's rule);
2. run as the desktop's own account (root only on root's own desktop,
   owner, 25 December 2026), not an agent (`PROCESS_DETAIL_AGENT`);
3. one capture at a time, never while the screen is locked or locking,
   never while the root dialog is up (it would freeze a password field);
4. a way and delay in range.

Anything else is answered `WM_SNIP_NOT_SNIP`, `NOT_PERSON`, `BUSY`,
`LOCKED` or `BAD_REQUEST`, with a line saying which rule decided. The
picture comes only from the person's own drag or click during the
capture; a program can't choose a rectangle. When Snip ends, its
capture ends.

## People and AI (docs/AI.md 3.1)

- **The person in control**: taking a snip (New, Ctrl+N, Super+Shift+S)
  is person-only (`KUI_PERSON_ONLY`, and the summon comes only from the
  desktop's key). An agent can't start a capture, and the desktop also
  refuses an agent's Snip outright.
- **Open to agents**: the way, the delay, Copy and Save (through the
  system Save dialog, which the person answers) - nothing that reads
  the screen.
- **Honest state**: every control is named with its value; the picture
  is named "The snip, W by H pixels"; the status line says what
  happened and why not ("No snip: the screen is locked.").
- A faked answer (a `WM_EV_SNIP` not from the desktop, or of the wrong
  size) is ignored.
- **Never stuck** (audit 17 L3): when the ask can't reach the desktop
  (kui says so at once: `KUI_WHAT_SNIP` with `.raw` NULL and the error)
  or no answer comes within the delay plus 120 s (the desktop restarted),
  "taking" ends with the reason and New works again; a late answer is
  still taken. The clipboard's limit in the notices comes from
  `CLIPBOARD_ITEM_LIMIT` (64 MB), never a stale number (L4).

## The protocol

`user/wm/protocol.h` "SNIP": `WM_SNIP` (37, `struct wm_snip`: mode,
delay_s), `WM_EV_SNIP` (135, `struct wm_ev_snip`: result, mode, width,
height, text; the picture's shared memory as the message's handle).
`wm_snip()` / `WM_EVENT_SNIP` in wm.h; in kui 1.9 `kui_snipper` and
`kui_snip` (docs/TOOLKIT.md). Super+Shift+S with Snip running sends it
`WM_EV_SUMMON`.

## Tests

- `snip --selftest` (KTEST `snip_passes_its_selftest`, 86 checks): the
  model (ways, delays, settings), the answers and their lines, Copy's
  BMP decoded back to the same pixels, a whole 1920 x 1080 snip
  copied, one over 64 MB refused, the PNG decoded back to the same pixels, agents
  refused New, a faked answer ignored, an unsent ask and a missing
  answer ending "taking" (audit 17 L3), the clipboard's limit in words
  from `CLIPBOARD_ITEM_LIMIT` (L4), and five golden images (empty,
  a snip, light, high contrast, a refusal). `snip_refuses_unknown_arguments`.
- KTEST `desktop_lets_the_person_snip_and_refuses_everyone_else`, on the
  real desktop and framebuffer: `wmtest snip-stranger` refused as the
  user and as an agent; Super+Shift+S dims the screen to exactly half;
  Esc takes nothing and the screen comes back; the key again summons
  the same Snip (one process) and its window is not in the picture; a
  drag from (300, 300) to (500, 400) puts exactly a 201 x 101 BMP on the
  clipboard; killing Snip ends its capture.

## Not done (PLAN.md)

K795 (fixed: the clipboard's limit raised to 64 MB), K796 (the
Legion), K797 (a covered window is snipped as seen), K798 (no pen, crop,
free-form or history; the owner's choice).
