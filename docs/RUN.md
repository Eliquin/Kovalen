# The Run box

The desktop's Run box (Super+R, or Run in the Start menu) starts a
program, opens a folder or a file. It is part of the desktop
(`user/programs/desktop/dialogs.c`), drawn with kui.

## What it looks like

A narrow box, 460 points wide: the Run icon, the field ("Type a program,
folder or file to open") and the accent **Run** button. It is a *bare*
window (`struct window`'s `bare`, `windows.c`): no title bar or border;
it draws its own rounded edge, its corners are see-through and take no
clicks, and the desktop draws a soft shadow under the box and the card.

The field is bare (kui 1.12 `KUI_FIELD_BARE`; owner, 29 December 2026:
"the textbox is like not there, but it really is"): no face, edge or
focus line of its own, at rest or focused - its text, placeholder, caret
and selection sit on the box's own ground, and a click anywhere in it
gives it the keys. In high contrast it keeps only the yellow focus ring
while it has the keys (TK9: the focus ring always shows there).

Holding the box's body - anywhere but the field and the button - and
dragging moves it, as a title bar would (`window_ops.grab`). The card
closes for the move; the next key opens it again.

## The card of suggestions

Up or Down, or typing, opens a card under the box. When the box is too
near the bottom of the screen for it, the card opens above the box
instead (whichever side has more room; fewer rows when neither has room
for all). The box itself never moves for the card. At most ten rows are
in sight; more scroll.

- **Nothing typed:** *Recent*, the last five commands run (each with a
  clock and what it is: App, App + file, Folder, File, Command), then
  *Apps*, the catalogue's apps by program and name.
- **Typing:** *Best match*, then *Apps and commands*: commands run
  before, apps by program or name, /bin's commands, folders of `/` that
  start with what was typed, and for a typed path (`/home/an`) what its
  folder holds that starts with the rest. At most 256 entries of a folder
  are read per key; hidden ones are left out.

Down is the next row and Up the one before, whichever side the card is
on; from the field, the key toward the card enters it at the row
nearest the box, and leaving the card on that side gives the field back.
Enter runs the highlighted row, or the field's text when no row is
highlighted. The best match is highlighted only when it completes what
was typed, so Enter never drops words the person typed. A click on a row
runs it. Esc closes the card, then the box.

## What it runs

The command is split into words (at most 8, quotes for spaces) and
started as before (`program_launch`). A lone absolute path is opened as
the desktop opens an icon: a folder in Files, a file with what opens its
kind (`open_program_for`; a program file runs). A refusal is said in the
card, in the danger colour. Started commands go to the top of the
history (`[run] history` in the desktop's settings, 16 kept).

## People and agents

The field, the Run button and every row are `KUI_PERSON_ONLY`: an agent
can read the box and its suggestions but cannot type a command, press
Run or pick a row, and the update checks the source again.

## Tests

`desktop --selftest dialogs`: the box alone, the card below and above,
the keys, filtering, paths, refusals, agents, moving, 200 % text; six
reference pictures (`run`, `run-list`, `run-above`, `run-typing`,
`run-light`, `run-contrast`).
