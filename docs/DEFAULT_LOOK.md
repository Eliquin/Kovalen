# The default look of Kovalen's controls

The default template every app follows (owner, 16 December 2026): how each
control looks by default, decided by the owner control by control from
rendered options. The toolkit's built-in controls draw exactly this
(docs/TOOLKIT.md sections 6a and 6b); an app or, later, the Kovalen IDE
changes it through the exposed properties and themes, never by forking a
control.

**How a choice is made.** `tools/look_sheets.c` (a host program, built and
run as below) draws each control with Kovalen's own `gfx` and `look` code
in every state (normal, hover, pressed, focused, disabled, on), one row
per option:

- **A** - today's Kovalen look (`user/look`, or what today's apps draw
  where `look` has no control yet).
- **B** - the Argus look (Windows 11 "Fluent" dark), remade in our own
  code from its published design values only. Argus is AGPL-3.0: no code,
  icon, picture or font of it is used (TOOLKIT.md section 12, point 7).

The owner picks per control; the choice is written here, then becomes the
theme's tokens and the control's template in TK2. Where today's apps
disagreed (docs: the theme survey of TK1), the chosen look replaces all
of them.

    gcc ... tools/look_sheets.c (see its top comment) -> build/host/look_sheets
    build/host/look_sheets res/fonts/fonts.kfp build/look-sheets 1
    python3 tools/golden_png.py build/look-sheets

## Batch 1 (decided 16 December 2026)

| Control | Choice | What it means |
|---|---|---|
| Button (normal, primary, danger) | **A** | `look_button`: 30 px tall, 7 px corners, a faint white face with a hairline edge; primary filled with the accent, danger red (white text on both); hover lighter, pressed darker; the focus ring around it; disabled dimmed |
| Text box (one line) | **B** | 32 px tall, 4 px corners, a faint white face (6 %) with a 1 px edge and a stronger bottom hairline; hover a step lighter; **focused: the face darkens and a 2 px accent line runs along the bottom** (no full ring); placeholder grey; disabled dimmed |
| Check box | **B** | 20 px square, 4 px corners; off: a 1 px outline on a faint face; on: filled with the accent and a check mark; hover a step lighter |
| Radio button | **A** | Task Manager's: an 18 px circle, outline when off; on: accent with a white dot |
| Switch | **A** | `look_switch`: 40 x 22 pill, a white knob; on: accent |

**One accent and one focus ring (decided 16 December 2026: Kovalen's
colours).** A window has one accent colour and one keyboard-focus style,
for every control: Kovalen's blue `#2D7DD2` (`LOOK_ACCENT`, hover
`#3B8BE0`, pressed `#256CB8`) with white marks and text on it, and look's
blue focus ring. The B text box and check box keep Argus's shapes but take
these colours (sheet `1-decided`, bottom rows): the text box's focused
bottom line and the checked box are `#2D7DD2`, the check mark white.
Argus's `#4CC2FF`, its dark marks and its white ring are not used.
