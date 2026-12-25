# The Virtual Keyboard

A keyboard on the screen, clicked (or rested on) with the pointer, that
types into the window one is working in: Kovalen's answer to Windows'
On-Screen Keyboard, in Kovalen's look (the owner's choice of design A
with a Dock button, 25 December 2026). The app is
`user/programs/vkeyboard` (`/bin/vkeyboard`); the desktop's side, which
decides whether a key is typed, is `user/programs/desktop/vkeys.c`; the
window protocol's rules are in `user/wm/protocol.h`, "THE ON-SCREEN
KEYBOARD".

## 1. For the person

**Opening it.** Applications > Virtual Keyboard, or Settings >
Accessibility > Typing > Virtual keyboard > Open. A second click shows
the keyboard that is open; there is one at a time.

**The window.** A status line, then the keys:

- **"Types into *Notepad*"** with a green dot: where the next key goes
  (the window that had the keys; clicking the keyboard never takes them
  away). **"Keys off: ..."** with an amber dot says why nothing would
  be typed: no window has the keys, the desktop's own window or a system
  window has them, the system's password dialog is open, the screen is
  locked, or the pointer left the keyboard. The small box beside it is
  the keyboard layout (`us`, `de`, ...): the keys' labels are the
  layout's, and change within two seconds of a layout change.
- **Number pad** shows or hides the number pad (the window grows or
  shrinks for it). **Sticky keys**: on (the default), a click on Shift,
  Ctrl, Alt or the Windows key holds it for the next key only; a double
  click keeps it held until it is clicked again. Off: a modifier stays
  held until clicked again. A held key has a blue bar under its label,
  a longer one when it is kept.
- **Dock** puts the keyboard along the bottom of the screen, as wide as
  the screen and without a frame; maximized windows fit above it.
  **Float** makes it a window again. Docked, the board has no function
  key row (Fn turns the number row into F1-F12) and a smaller cluster.
- **Options**: *Hover to type* (rest the pointer on a key for the hover
  time, 0.5 to 3 seconds, and it is typed once, without a click; a ring
  fills on the key meanwhile) and *Repeat a key while it is held* (with
  the person's own repeat delay and rate from Settings > Keyboard).
- The window can be resized; the keys grow and shrink with it and keep
  about their shape. It follows the theme (dark, light, high contrast),
  the scale and the text size.

What is kept (`vkeyboard.conf` in the person's settings): the number
pad, docked or not, sticky keys, hover on and its time, repeat, and the
floating window's size.

**Caps Lock, Num Lock and Scroll Lock** on the screen are the on-screen
keyboard's own: turned on there, they change what its keys type and show
their light, but not the hardware keyboard's (PLAN.md K782).

## 2. Who may type with it (the desktop's gate)

The keyboard types into other programs' windows, so the desktop decides
each key. It types a key only when all of these hold (protocol.h has
the exact rules; `vkeys.c` implements them):

1. the sender is the system's own `/bin/vkeyboard` from the boot image,
   started by this desktop (its child: the Applications menu, Settings'
   button, `WM_KEYBOARD_START`). Started any other way - from a
   terminal, by another program - it opens, says "Keys off" and why,
   and types nothing;
2. it runs as the logged-in person, not as root and not as an agent;
3. the key comes through its own shown no-focus window;
4. the person's real pointer is on that window, or left it less than
   750 ms ago: no program and no agent can move the hardware's pointer,
   so a key exists only because a person clicked or hovered there;
5. a program's window has the keys: never the desktop's own windows,
   never a system window (the file chooser, an agent's question), never
   while the system's root dialog is open, never while the screen is
   locked;
6. at most 32 keys at once, then 40 a second.

A refused key is answered with the rule, in words, and the keyboard
shows it ("Keys off: the system's password dialog is open"). Keys it
holds are let go - released to the window that got them - when the keys
move to another window, when a rule stops holding, and when the keyboard
closes or dies; the dock goes with it.

The desktop works out each key's character itself, with the person's
layout and the kernel's own keymap (`src/input/keymap.c`, built into the
user library), dead accents included. Nothing goes through the kernel's
input: a key typed so is never a desktop shortcut, never Ctrl+Alt+Del
and never the agents' stop key; it reaches the active window and
nothing else, marked as the on-screen keyboard's
(`WM_INPUT_FROM_KEYBOARD`).

## 3. Agents

Agents can't drive it (docs/AGENTS.md 2.6): every key is person-only
(`KUI_PERSON_ONLY`), only the person's own pointer sends a key (not an
agent's action, not the program's own), and the desktop's rules 1, 2
and 4 hold besides. An agent can read the meaning tree: the status line
("Types into Notepad. Layout us." or "Keys off: ..."), every key's name
with its state ("Left Shift, held for the next key", "Caps Lock, on"),
and the toggles' states.

## 4. Tests

- `vkeyboard --selftest` (the kernel test
  `the_virtual_keyboard_passes_its_selftest`): every key where the
  toolkit puts it on both boards with and without the number pad at
  five sizes; clicks, sticky Shift, a double-click lock, Caps and Shift
  labels; "Types into" and "Keys off" with a refusal forgetting held
  keys; hover after its time and only once; repeat after the delay at
  the rate and not when off; dock, float and the number pad's resize;
  settings round trip and bad values refused; an agent's press refused;
  seven golden images (normal with the number pad, Shift held, Caps
  Lock, docked, high contrast, light, 150%).
- `make vkeyboard-host-test` (in `make host-tests`): the boards'
  geometry and hit-testing against a copy of kui's layout rule, every
  layout's labels, every click sequence of the key engine.
- The kernel test `desktop_types_the_virtual_keyboards_keys_and_refuses_everyone_else`:
  the real desktop and keyboard with the kernel's pointer - a click on
  the docked space bar types a space into a test window, which keeps the
  focus; a stranger and an agent are refused; nothing is typed while the
  desktop's Run box or the root dialog has the keys; the dock is given
  back when the keyboard is killed. `process_details_say_which_processes_run_for_an_agent`
  and `keymap_levels_give_each_keys_printed_characters` test the two
  kernel-side pieces.
- kui 1.8's calls: `test_keyboard_asks` in kui_core_test.c.

## 5. Not yet

PLAN.md K780-K789: no click sound (K780), no keyboard on the lock and
login screens (K781), the on-screen locks are its own (K782), no desktop
shortcuts from it (K783), the docked keyboard is not kept on top (K784),
no word suggestions (K785), no dragging by the board or dock handle
(K786), the Legion check (K787), the layout polled every two seconds
(K788), and no typing into system windows such as the file chooser
(K789).
