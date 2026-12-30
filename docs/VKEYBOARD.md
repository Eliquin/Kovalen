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

**Opening it.** Applications > Virtual Keyboard, Run (`vkeyboard`,
`vkeyboard --dock`, `vkeyboard --float`), or Settings > Accessibility >
Typing > Virtual keyboard > Open. A second click shows the keyboard that
is open; there is one at a time, and only one is ever being started.

**The window.** A status line, then the keys:

- **"Types into *Notepad*"** with a green dot: where the next key goes
  (the window that had the keys; clicking the keyboard never takes them
  away). **"Keys off: ..."** with an amber dot says why nothing would
  be typed: no window has the keys, the desktop's own window or a system
  window has them, a program run as root or as another account has
  them, the system's password dialog is open, the screen is locked, the
  pointer left the keyboard, or the keyboard just appeared or moved. The small box beside it is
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
  While hover to type is on the strip always says **"Hover to type is
  on"**. It never comes on by itself: if it was on last time, the
  keyboard starts with it off and a **Hover to type?** button in the
  strip; the person's click there (or on the Options switch) turns it
  on. Any program of the person's can write their settings file, so the
  file alone can't make resting the pointer type.
- The window can be resized; the keys grow and shrink with it and keep
  about their shape.
- **Moving it by its body and sizing the dock** (K786): floating, the
  keyboard moves by its title bar as before and also by a grip (six
  dots at the strip's left) or any gap between the keys: a press there
  and a drag move the window as the title bar would (kui 1.13's
  `kui_begin_move`); a press on a key still types, and a drag that starts
  on a key never moves the window. Docked, a bar on the top edge
  ("Keyboard height, N points", the up-down pointer) drags the dock's
  height between 240 and 420 pixels; the height is kept
  (`[board] dock_height`) and used the next time it docks. Only the
  person's own left button does either; an agent's or a program's press
  is refused. It follows the theme (dark, light, high contrast),
  the scale and the text size.

What is kept (`vkeyboard.conf` in the person's settings): the number
pad, docked or not, sticky keys, hover on (as an offer, above) and its
time, repeat, the floating window's size and the docked height.

**Caps Lock, Num Lock and Scroll Lock** on the screen are the on-screen
keyboard's own: turned on there, they change what its keys type and show
their light, but not the hardware keyboard's (PLAN.md K782).

## 2. Who may type with it (the desktop's gate)

The keyboard types into other programs' windows, so the desktop decides
each key. It types a key only when all of these hold (protocol.h has
the exact rules; `vkeys.c` implements them):

1. the sender is the system's own `/bin/vkeyboard` from the boot image,
   started by this desktop (its child: the Applications menu, Run,
   Settings' button through `WM_KEYBOARD_START`). Started any other way -
   from a terminal, by another program - it can't even open its window
   (only the genuine keyboard may have a no-focus window, below);
2. it runs as the logged-in person's account (on root's own desktop
   that is root; owner, 25 December 2026), not as an agent;
3. the key comes through its own shown no-focus window;
4. the person's real pointer is on that window, or left it less than
   750 ms ago: no program and no agent can move the hardware's pointer,
   so a key exists only because a person clicked or hovered there; and
   the keyboard has stayed as it is for 500 ms - not just shown, raised,
   moved, docked, or uncovered by a window over it closing - so no
   program can bring it up under a click the person meant for something
   else;
5. a window of a program of the person's own account has the keys:
   never a program run as root (`sudo files`) or as another account
   (`su`) on a person's desktop (on root's own desktop, root's programs
   are the person's), never the desktop's own windows, never a system window (the
   file chooser, an agent's question), never while the system's root
   dialog is open, never while the screen is locked;
6. at most 32 keys at once, then 40 a second.

A refused key is answered with the rule, in words, and the keyboard
shows it ("Keys off: the system's password dialog is open"). Keys it
holds are let go - released to the window that got them - when the keys
move to another window, when a rule stops holding, and when the keyboard
closes or dies; the dock goes with it (and while the docked keyboard is
minimized its strip is given back to the other windows).

**The no-focus window.** A window that takes clicks without taking the
keys is what a fake keyboard would need to catch what a person types,
so only the genuine keyboard (rules 1 and 2) may open one: anyone else's
`WM_CREATE` with `WM_FLAG_NO_FOCUS` fails with -EPERM.

**Starting it.** `WM_KEYBOARD_START` (Settings' button) is taken only
when the person asked through that program: it runs as the person (not
root, a root task, another account or an agent), it owns the window that
has the keys, and the person pressed a key or a button in the last two
seconds; and at most one start a second. So a program in the background,
or an agent working a program's controls, can't pop the keyboard up -
nor bring back one the person closed. A refused start is written to the
desktop's log with the rule. The desktop's own ways (the Applications
menu, Run, a program icon) start it the same way without those two
rules; however it is asked, while one started earlier still runs
without its window, no other is started.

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
  hover to type from the file only offered, turned on only by the
  person's click (not an agent's, not the program's own), and "Hover to
  type is on" shown while on; a drag on the grip asks to move the
  window once, a drag from a key never, an agent's press refused; the
  dock's edge dragged makes it shorter, held to 240, kept and used again
  (K786);
  seven golden images (normal with the number pad, Shift held, Caps
  Lock, docked, high contrast, light, 150%).
- `make vkeyboard-host-test` (in `make host-tests`): the boards'
  geometry and hit-testing against a copy of kui's layout rule, every
  layout's labels, every click sequence of the key engine.
- The kernel test `desktop_types_the_virtual_keyboards_keys_and_refuses_everyone_else`:
  the real desktop and keyboard with the kernel's pointer - starts from a
  background program, an agent and root start nothing, the person's
  program right after their key press starts it; a click on the docked
  space bar types a space into a test window, which keeps the focus; a
  click right after the keyboard is raised types nothing, a moment later
  it types; minimized, the dock's strip is given back, shown again it is
  kept again; a stranger is refused a no-focus window and its keys, an
  agent is refused; nothing is typed while a window of root's, the
  desktop's Run box or the root dialog has the keys; the dock is given
  back when the keyboard is killed. `process_details_say_which_processes_run_for_an_agent`
  and `keymap_levels_give_each_keys_printed_characters` test the two
  kernel-side pieces.
- kui 1.8's calls: `test_keyboard_asks` in kui_core_test.c; kui 1.13's
  `test_begin_move`.
- The kernel test `desktop_moves_a_window_by_its_body_only_while_the_person_holds_it`
  (K786): `wmtest move-body` asks to be moved with no press (nothing
  moves), then on the kernel pointer's press in its contents; the drag
  moves it by exactly the pointer's distance.

## 5. Not yet

PLAN.md K780-K789: no click sound (K780), no keyboard on the lock and
login screens (K781), the on-screen locks are its own (K782), no desktop
shortcuts from it (K783), the docked keyboard is not kept on top (K784),
no word suggestions (K785), the Legion check (K787), the layout polled every two seconds
(K788), and no typing into system windows such as the file chooser
(K789).
