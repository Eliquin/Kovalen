# The Magnifier

A lens that follows the pointer and shows what is under it larger: a
help for people who see poorly, and for anyone who wants to look at the
pixels. The owner's request (25 December 2026): "a simple magnifier
app. When activated it should create a rectangle to magnify the area
under the mouse ... a minimalistic app design ... a few settings, to
control the lens height and width and zoom level, from 0 to 32x ... an
on and off button ... the outline thin, and coloured as the system's
selected accent". The owner chose the design with a **2 px outline and
the zoom shown in the lens's corner**.

## What the person sees

- **The lens**: a rectangle centred on the pointer, kept on the screen
  at the edges, showing the area around the pointer magnified. Its
  outline is 2 px in the person's accent colour (Settings > Appearance;
  it changes at once with the accent), with the zoom ("4x", "1.5x") in a
  small accent label at the bottom right. The pointer is drawn over the
  lens at its real size, so the person always sees where it is.
- **The app** (`/bin/magnifier`, Applications > Magnifier): one switch
  ("Magnifier is on" / "off") and three sliders - the lens's width (100
  to 1200 pixels), height (60 to 900) and zoom. The zoom goes from 1x to
  32x in 16 steps: 1, 1.25, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10, 12, 16, 20,
  24 and 32x. (0x would show nothing, and 1x is already "no
  magnification", so the range starts at 1x.) Dark, light and high
  contrast themes and every text size, like every kui app.
- **Super+Esc** takes the lens away at once, wherever the keys are. The
  switch then shows "off", and a line says it was turned off with
  Super+Esc.
- **Keys that work anywhere while the lens is on** (K792): Super+Plus
  (Super+= or the number pad's +) and Super+Minus step the zoom up and
  down through the same 16 steps, and so does Super with the wheel;
  Super+Alt+Right / Left make the lens 50 pixels wider / narrower,
  Super+Alt+Down / Up 50 pixels taller / shorter, held to the sliders'
  ranges. Only the person's own keys and wheel (the desktop reads them
  from the kernel's input; nothing a program sends counts). They don't
  start the Magnifier: with the lens off they do nothing, and Win+Plus is
  no other shortcut on the desktop. The desktop tells the app with
  `WM_EV_MAGNIFIER` reason `WM_MAG_PERSON_KEYS` (6); the app moves its
  sliders and keeps the new values (`mag_person_keys`), so they survive
  a restart.
- The lens comes on when the app starts, and goes when it ends. The
  sizes and zoom are kept (`/config/magnifier.conf`, section `[lens]`)
  1.5 s after the last change and when the window closes, so a killed
  Magnifier loses nothing (audit 17 L15).
- After Super+Esc or a refusal the switch shows off, and turning it on
  again asks the desktop anew (audit 17 F1: kui sends an ask equal to
  the last one once the desktop has answered since). An ask kui refuses
  (no `kui_magnifier`, a value out of range) is said in the window
  instead of "Turning the lens on..." for ever.

## How it works

**The desktop draws the lens; no program reads the screen.** The app
sends only on/off, the view's size and the zoom (`WM_MAGNIFY`, kui 1.9
`kui_magnify`). The desktop (`user/programs/desktop/magnify.c`) draws
the lens as the last thing of every frame that needs it, from the
picture it has just composed:

1. Before the frame's damaged rectangles are drawn, it works out where
   the lens and its source (the area it magnifies, `ceil(size / zoom)`)
   are for the pointer now. If either moved, or a damaged rectangle
   touches them, it damages the old lens, the new lens and the source,
   so the scene under them is drawn fresh.
2. The scene is drawn as always, but without the pointer.
3. The source's pixels are copied out of the new frame, magnified into
   the lens (nearest pixel: a magnifier shows the pixels that are there,
   and the cost stays one read per lens pixel at any zoom; each source
   row is built once and copied to the rows that repeat it), the outline
   and label go on, and then the pointer.

A frame where nothing touched the lens leaves it as it is on the
screen: an idle lens costs nothing, a moving 400 x 250 lens well under a
millisecond. The copy of the source is kept by the desktop only while
the lens is on (at most 1200 x 900 pixels, 4.3 MB, at 1x; 100 x 63 at
the default 4x).

The pure part - placing the lens and drawing it - is `lens.c`, tested
on the host with the sanitizers (`tests/host/lens_test.c`).

## Who may turn it on

The desktop takes `WM_MAGNIFY` only from the system's Magnifier:
`/bin/magnifier` from the boot image, started by this desktop (its
child: the Applications menu, Run), run as the person the desktop runs
as - not another account (root, on a person's desktop), not an agent;
on root's own desktop the person is root (owner, 25 December 2026).
These are the same
rules 1 and 2 as the Virtual Keyboard's (docs/VKEYBOARD.md), asked of
the kernel at every request. Anyone else is answered with the rule, in
words ("only the system's Magnifier, started from the desktop, may show
the lens"). Sizes and zooms out of range are refused, never adjusted.

The lens shows only what the person already sees, so it gives nothing
away; the rules are there so that no other program - and no agent - can
put a lens in the person's way.

## People and AI (docs/AI.md 3.1)

- Every control in the app has a stable key and a name with its value
  in words ("Lens width, 400 pixels", "Zoom, 4x"); the first line says
  honestly whether the lens is shown, and a refusal says which rule
  decided.
- Turning the lens on is the person's alone (`KUI_PERSON_ONLY`, and
  checked again in the app); an agent may turn it off and change the
  sizes ("make the lens bigger").
- An agent has no screen: it can't send `WM_MAGNIFY` itself, and the
  desktop refuses an agent's process.
- The person can always stop it: the switch, closing the app, or
  Super+Esc anywhere.

## The protocol

`wm/protocol.h`, "THE MAGNIFIER": `WM_MAGNIFY` (36, `struct
wm_magnify`: on, width, height, zoom_pct) and `WM_EV_MAGNIFIER` (134,
`struct wm_ev_magnifier`: on, reason, the sizes, the reason in words),
sent as the answer to each request and by itself when Super+Esc takes
the lens away. The library: `wm_magnify()` and `WM_EVENT_MAGNIFIER`
(`struct wm_magnifier_info`). kui 1.9: `kui_magnifier(app, msg)`,
`kui_magnify(app, on, w, h, zoom)`, `KUI_WHAT_MAGNIFIER` (33).

## Tests

- `magnifier --selftest` (KTEST `the_magnifier_passes_its_selftest`):
  the zoom steps and their words, what is asked of the desktop and only
  when it changes, the desktop's answers, an agent refused turning the
  lens on but allowed off and the sizes, a faked answer from an agent
  ignored, the settings kept and held to range, the person's keys
  adopted without a new request (K792), "on" after Super+Esc and after
  a refusal asked anew (audit 17 F1), a refused ask said and the sizes
  kept a moment after a change (L15), and six golden images
  (on, light, high contrast, 150%, turned off by Super+Esc, refused).
- `make lens-host-test`: the lens's placing at every edge and corner and
  for every size and zoom, the magnified picture at 1x, 2x and 32x, the
  outline, the clip, the label's words.
- KTEST `desktop_shows_the_magnifiers_lens_and_refuses_everyone_else`:
  on the real desktop, a stranger and an agent refused with nothing on
  the screen; the real Magnifier started from the Run box shows the
  accent outline around the pointer in the framebuffer, follows it,
  goes with Super+Esc, and goes when the program ends; Super+Alt+arrows
  resize the outline on the screen, Super+=, Super+- and the number
  pad's + change the zoom, and the app keeps all three in its settings
  (K792).

## Not done (PLAN.md)

K790-K794: the Legion check, other kinds of magnifier (full screen,
docked, smoothing, colour inversion), following the keyboard focus, and the lock and login screens.
