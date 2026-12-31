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

## Batch 2 (decided 16 December 2026)

All in the decided colours: Kovalen's accent `#2D7DD2` and look's focus
ring. Sheets: `look_sheets ... 2`.

| Control | Choice | What it means |
|---|---|---|
| List and table row | **A** (A1) | 30 px rows; hover: look's faint white pill; **selected: the accent at 70/255 (`#2D7DD2`, alpha 0x70), 5 px corners**; selected while the window is not focused: white at 0x20; the keyboard cursor on a row that is not selected: look's focus ring. Replaces the five other looks of today's apps (solid accent in Search, /A0 in Music, /B0 in Files, /60 and /50 in Paint, /A8 in Settings' nav) |
| Table column header | **A** | 28 px tall, Sans 11 in the third text grey (`LOOK_TEXT_3`), 10 px in; the sorted column's name white with a chevron; hover and pressed: look's pill; a separator line under the header. Where columns can be resized (Task Manager's Processes, K538), a 1 px line on each edge between two headings (the splitter's look; owner approved 25 December 2026) |
| Scroll bar | **B** | Argus's overlay bar, no arrows: 4 px thin at rest (white 0x5C), **6 px and a faint track (white 0x0A) when the pointer is near**, white 0x80 on the thumb, 0xA0 while dragging; round ends. Replaces look's 6/8 px bar and Task Manager's, Files' and Settings' own bars |
| Tabs | **A** | `look_tab`: the chosen tab is a lit pill (white 0x1C, 7 px corners) with bold text and a 24 x 3 accent bar under it; others secondary grey with look's hover pill; focus ring |
| Sidebar navigation | **A** | `look_nav_item`: "you are here" filled with the solid accent (pressed: the darker accent), 7 px corners, white text; others look's hover pill; focus ring. Settings' /A8 accent while focus is in the page and Files' white pill are replaced by this |

## Batch 3 (decided 16 December 2026): all A

Sheets: `look_sheets ... 3`.

| Control | Choice | What it means |
|---|---|---|
| Tool bar and status bar | **A** | Tool bar: a 48 px band of `LOOK_TOOLBAR` (`#262626`) with a dark line (black 0x60) under it, flat tool buttons (look's pill on hover). Status bar: 28 px of `LOOK_TOOLBAR` with a separator line above, Sans 11 in the secondary grey, 10 px in. Replaces the other heights and colours of today's apps (survey: 40-90 px bars; `LOOK_SIDEBAR`, `#2C2C2C` and `#202020` bands); the bar heights for every app are settled with batch 4 |
| Menus and context menus | **A** | `look_menu_bar` (30 px) and `look_menu`: a flyout with 8 px corners and a soft shadow, rows 28 px (`LOOK_MENU_ROW`), the hover pill white 0x22 inset 5 px, a check mark for ON, the shortcut right-aligned in the third grey, disabled grey; separators. A context menu is the same box |
| Tooltip | **A** | Task Manager's: a flyout (`look_flyout`, 6 px corners), the first line bold, the rest in the secondary grey, beside the pointer and flipped at the edges |
| Dialog | **A** | `look_dialog`: 12 px corners, `LOOK_DIALOG` (`#303030`), a deep shadow, the title Sans 16 bold 22 px in, the page behind dimmed (`look_dim`); buttons at the bottom right, the default (primary or danger) rightmost |
| Card | **A** | `look_card`: `LOOK_CARD` (`#333333`), 8 px corners, `LOOK_CARD_BORDER` edge. (The survey's 10 px cards in Files, Settings and Calculator become 8) |
| Progress bar | **A** | Settings' usage bar: 8 px tall, round ends, the track white 0x18, the fill the accent, `LOOK_WARNING` or `LOOK_DANGER` by level (the thresholds are a property of the control, so Settings' 75/90 % and Files' 85/95 % stay each app's choice) |
| Slider | **A** | `look_slider`: a 6 px track (white 0x30), the accent fill, a near-white knob with a soft shadow that grows under the pointer, the focus ring round the knob |

## Batch 4 (decided 16 December 2026): sizes, type, resource colours

Sheets: `look_sheets ... 4`.

**Window sizes: A, compact** (Task Manager's today), the same in every app:

| Measure | Size |
|---|---|
| Tool bar | 48 px (status bar 28 px, menu bar 30 px: batch 3) |
| Sidebar | 200 px wide; its items 36 px tall, 4 px apart, 8 px from its edges |
| Page margin | 12 px between the sidebar or window edge and the content |
| List and table rows | 28 px; column header 28 px |

The other widths and heights of today's apps (sidebars 190-250, margins
8-28, rows 22-30, bars 40-90) become these. Bigger content areas inside a
page (a chart, a calendar's hour) are an app's own, not these tokens.

**Text sizes: A.** Inter, six named sizes; nothing else is a token:

| Token | Font |
|---|---|
| caption | Sans 11 (hints, status bars, column headers) |
| body | Sans 13 (nearly everything) |
| strong | Sans 13 semibold |
| subtitle | Sans 16 semibold (dialog titles) |
| title | Sans 20 semibold (page titles) |
| display | Sans 28 semibold (big readouts, "42 %") |

Numbers in tables and readouts use fixed-width (tabular) digits, so
columns don't jitter (Argus's idea). Calendar's regular 20 and the other
unnamed sizes move to these tokens when their app moves (TK4, TK7);
Calculator's display keeps its own font (calc/display_font.c), which is
the app's content, not a token.

**One colour per resource: B (Argus's), the same in every app** (Task
Manager, System Monitor, and any app that shows these):

| Token | Colour |
|---|---|
| resource-cpu | `#46CFF4` cyan |
| resource-memory | `#9B8CFF` lavender |
| resource-disk | `#F4B446` amber |
| resource-network | `#4FD18B` green |
| resource-gpu | `#FF7AA8` rose |
| resource-temperature | `#FF8B66` coral |

Chosen by Argus to stay apart for red-green colour blindness. They replace
Task Manager's graph colours (CPU = the accent, memory `#A86BE0`, disk
`#4CC36E`, network `#E89A3C`).

| resource-sound | `#E6E600` yellow |
|---|---|
| resource-battery | `#C6F68D` light lime |

Sound and the battery have no Argus colour; the owner asked for ones that
colour-blind people can tell apart too (16 December 2026). They were
chosen by measurement: candidates simulated for protanopia, deuteranopia
(Viénot/Machado) and tritanopia, distances in CIELAB; these two stay at
least 17.7 from every other resource colour and the accent in all four
views (the six Argus colours themselves come within 14 of each other),
and light enough to read on the window colour.

## What comes next

Every control and size above becomes a token in the dark theme file and a
template of the toolkit's built-in controls (TK1-TK2). When an app moves to
the toolkit (TK4, TK7), its windows change to this look; the difference
from its reference picture (golden.h) is shown to the owner and accepted,
app by app. The light theme (TK2) keeps every shape and size and changes
only the colours.

Done so far (16 December 2026): the theme files `res/themes/dark.theme`
(these decisions) and `res/themes/light.theme` (the owner approved its
colours from `look/themes-dark-light.png`); the toolkit's core draws the
decided button faces, focus ring and thin scroll bar from them. The
button faces (normal, hover, pressed; danger and its hover and pressed)
were look.c constants and became tokens (`color.button...`) with the
core, so the light theme can give them its own values.

## Batch 5 (decided 16 December 2026): choosing values

Sheets: `look_sheets ... 5`. The drop-down, spin box and time picker
don't exist as controls today; their A is made from today's parts.

| Control | Choice | What it means |
|---|---|---|
| Drop-down list, closed | **A** | look's button face (30 px, 7 px corners) with the value at the left and a chevron at the right; hover, focus ring and disabled as the button |
| Drop-down list, open | **B** | Fluent's: the list opens **over** the field, the chosen item where the field was, rows 32 px with 4 px hover pills inset 4 px, **the chosen item marked by a 3 x 14 accent bar** at its left; 8 px corners and a soft shadow. (Unlike menus, batch 3, which keep look's 28 px rows and check marks: a menu runs commands, a drop-down chooses a value) |
| Spin box | **A** | a text box with small up and down chevrons stacked at its right end; hover lights the half under the pointer; the decided text box's focus |
| Calendar (month) | **A** | the taskbar's calendar (desktop/calendar.c): month title bold with < > arrows, weekday initials Sans 11 (weekend fainter), cells 38 x 30; **today a solid accent circle (28 px) with bold white text; the chosen day a white 0x30 circle; hover white 0x18**; days outside the month in the third grey; a 2 px accent dot under days with events; in a flyout (10 px corners) when it pops up |
| Date picker | **A** | a text box (the decided one) holding the date as YYYY-MM-DD, with a calendar button at the right that opens the calendar above |
| Time picker | **A** (with the date picker) | a box with the time in 24 hours ("14:30") and the spin box's arrows |
| Colour picker | **B** | round swatches (20 px), a faint white edge; **the chosen one ringed in white (2 px, a gap)**, the hovered one a faint ring; a "More colours..." button opens the full picker |
| Segmented control | **A** | Settings' (settings/widgets.c ui_segmented): a dark track (black 0x38, 8 px corners, a field edge), the chosen part a solid accent pill (6 px) with bold white text, others secondary grey with a hairline between them (only between built-in segments: an app's own segment template draws its own edges, K572); hover look's pill; focus ring on the chosen part |

## Batch 6 (decided 16 December 2026): text and content

Sheets: `look_sheets ... 6`.

| Control | Choice | What it means |
|---|---|---|
| Multi-line text box | **A** | Notepad's editing area: `LOOK_EDITOR` (`#1E1E1E`), square, no edge; body text 13 px, 19 px lines; focus: look's focus ring around the area. (A one-line box stays the decided text box, batch 1) |
| Password box | **B** | the decided text box with one dot per character, and **an eye button at the right that shows the text only while held**. System-owned (TOOLKIT.md section 9): drawn and read by the toolkit, never in the accessibility tree, never copied out, wiped after use; an app can't restyle it |
| Search box | **A** | the decided text box with a magnifying glass at the **left** and the text after it; Esc clears (no clear button) |
| Label | **A** | body text in `LOOK_TEXT`; secondary text in `LOOK_TEXT_2` |
| Link | **A** | text in the light accent (`LOOK_ACCENT_HOVER`), **underlined under the pointer** (and a lighter blue); keyboard focus: the focus ring |
| Badge | **A** | a count: an accent pill (18 px tall, round ends, Sans 11 white); a status: look's round badges (`look_badge`: warning, error, info, question) |
| Image box | **A** | the picture with square corners and no edge, scaled to fit (an app may set a radius through its properties) |
| Separator | **A** | `look_separator`: a 1 px line in `LOOK_SEPARATOR` (grey 0x80 at 0x50) |
| Group box | **A** | a card (`look_card`, batch 3) with its title above it as a caption (Sans 11, the third grey, capitals) |

## Batch 7 (decided 16 December 2026): lists, trees and data

Sheets: `look_sheets ... 7`.

| Control | Choice | What it means |
|---|---|---|
| Tree view | **A** | the decided rows (28 px, selection accent /70, look's hover pill) with a chevron per folder - right when closed, down when open (System Monitor's sensors) - and 18 px of indent per level; no guide lines |
| Data grid (editable cells) | **B** | the decided header and rows **with 1 px grid lines between all cells** (white 0x12), the current cell outlined 2 px in the accent, the chosen row a faint white face (0x0C); a cell being edited becomes the decided text box inside the cell. (A read-only table stays the decided table without grid lines, batch 2) |
| Grid of icons or tiles | **A** | Files' icon view: tiles 104 x 100, the icon above its name; **the chosen tile filled with the accent at 0xB0, 8 px corners**; look's hover pill |
| Calendar app: month cells | **A** | the Calendar app's: cells with 1 px lines (grey 0x80 at 0x28), weekends tinted darker (black 0x22), today's number in an accent circle (bold), the chosen day a faint face with a 1 px accent outline (6 px corners), "+N more" when the chips don't fit |
| Calendar app: event chips | **B** | **every chip a tinted pill (the event's colour at 0x30, 0x70 for all-day) with a 3 px bar of the event's colour at its left**, the text white, Sans 11; timed chips show the time first. (Replaces A's solid all-day pill and dot for timed events) |
| Breadcrumb path | **B** | Fluent's bare crumbs: no field around them; each crumb a look-style hover pill (4 px), a chevron between them, the last one bold; clicking beside the crumbs (or Ctrl+L) turns the bar into the decided text box to type a path |
| Expander | **A** | System Monitor's groups: a bold header row with a chevron at the left (right closed, down open), look's hover pill on the header, the content indented under it; no card |

## Batch 8 (decided 16 December 2026): feedback and layout - all A

Sheets: `look_sheets ... 8`.

| Control | Choice | What it means |
|---|---|---|
| Line graph | **A** | Task Manager's: inside a card, the title and current value above, a 1 px frame and 4 grid lines (white 0x12), **the line (1.6 px) in its resource colour over a flat fill of that colour at 0x30** |
| Bar graph | **A** | square bars in the resource colour at 0xC0 (the one under the pointer full), a baseline (white 0x30), labels under the bars in Sans 11, the third grey |
| Busy spinner | **A** | a faint ring (white 0x20, 3 px) with a turning accent arc (3 px, about a third of the ring), 24 px by default; the text beside it says what it waits for; off when "reduce motion" is on (then the arc stands still) |
| Info bar | **A** | Calendar's banner: a full-width band of the status colour mixed into the window colour (`gfx_mix(colour, LOOK_WINDOW, 0x40)`: warning, danger, good or the accent for information), a separator above, the message in body text, a close button (x) at the right |
| Notification island (was the toast; K1310, owner's mock-ups of 31 December 2026) | **A** | the desktop's (desktop/notify.c, docs/NOTIFICATIONS.md): 60 px high, 320-480 wide, on the `island` token with an `island-edge` line, `radius-island` (18) corners and the flyout's soft shadow; the app's icon (32) at the left, the title bold, one line of the body in the secondary grey cut with "…", an X at the right; it slides in from the panel's edge over `motion.long` (none with reduce motion). The privacy island (microphone, camera) is the same surface with the `privacy-edge` red line, a dark red badge with the red dot or the green lens, bold text and a red Stop per row |
| Splitter | **A** | a 1 px separator line between the panes; under the pointer (and while dragged) look's hover pill around it with a three-dot grip; the pointer shape shows the direction |
| Empty page | **A** | Files' (files/view.c draw_empty_note): a big grey glyph (56 px, `#555558`) a third of the way down, a title in Sans 16 semibold, secondary grey, and a hint under it in the third grey; no button (the page's own tools do the work) |

## The whole template, in one line per batch

1. Buttons A, text box B, check box B, radio A, switch A; one accent
   (`#2D7DD2`) and look's focus ring for all.
2. List rows A (accent /70), column header A, scroll bar B (thin overlay),
   tabs A, sidebar A.
3. Bars, menus, tooltip, dialog, card, progress bar, slider: all A.
4. Window sizes A (compact: 48/200/36/12/28), text sizes A (six tokens),
   resource colours B (Argus's) with sound `#E6E600` and battery `#C6F68D`.
5. Drop-down A closed / B open list, spin box A, calendar A (the
   taskbar's), date and time pickers A, colour picker B, segmented A.
6. Multi-line A, password B (with the eye), search A, label/link/badge A,
   image box, separator, group box A.
7. Tree A, data grid B (grid lines when editable), icon grid A, calendar
   cells A with B's chips, breadcrumb B, expander A.
8. Graphs, spinner, info bar, toast, splitter, empty page: all A.
9. Status card and the "..." menu as they are; tab view B; open-file
   dialog A; choose-a-folder dialog A (the same layout); colour dialog A
   (Paint's).

## Batch 9 (decided 16 December 2026): the owner's additions

Sheets: `look_sheets ... 9`.

| Control | Choice | What it means |
|---|---|---|
| Status card | **as it is** | System Monitor's Diagnostics finding (sysmon/view_diagnostics.c): a card (`look_card`) with **a 4 px bar of the status colour down its left edge** (danger, warning, accent for information, good), a round mark in that colour at 0x40 with its symbol (!, i, a check), an area tag (a pill, white 0x14, Sans 11), the title bold and the detail in the secondary grey, wrapped |
| The "..." menu and right-click menu | **as it is** | Photos' (imgview/ui.c): the decided menu (batch 3, `look_menu`), opened from a flat "..." button (shown pressed while open) or at the pointer for a right-click |
| Tabbed control (tabs with their page) | **B** | browser-style: **the chosen tab the page's own colour (`#333333`, 6 px top corners) and open into the page**, its label bold; the others flat with a hover face (white 0x0F); each tab may have a close x; an optional "+" after the last; the page below, 6 px corners. (The plain tabs of batch 2, which switch a view without a page box, stay A) |
| Open-file dialog | **A** | system-owned (TOOLKIT.md section 9, TK5): a dialog with **places in a sidebar at the left** (the decided sidebar items), the path above the list as the decided breadcrumb, the list (decided header and rows, folders first), then a row with "Name" and the decided text box and a file-type drop-down, then Cancel and Open (primary) at the bottom right |
| Choose-a-folder dialog | **A** (changed from B, 16 December 2026) | the same layout as the open-file dialog, so the two match: places in the sidebar at the left, the path as the breadcrumb, **only folders listed**, the chosen folder's name at the bottom left, Cancel and Choose (primary) |
| Colour dialog | **A** | Paint's "Edit colours" (paint/ui.c, on kui since TK7): basic colours (a 5 x 4 grid) and custom colours, the saturation/value square with a vertical hue bar beside it, the new and old colour side by side under the square, Hex, and Hue/Sat/Val and Red/Grn/Blu fields; "Add to custom colours" at the bottom left, Cancel and OK at the right. (The inline colour picker of batch 5 keeps its round swatches, B, and opens this with "More colours...") |

## High contrast (decided 23 December 2026, TK9)

The owner chose **A, "High contrast black"**, from three drawn
candidates (A black, B dusk, C light), and asked for the draft's faults
to be fixed: resource colours strong, distinct and readable on black;
disabled things that read as disabled and stay legible. One theme ships
(res/themes/high-contrast.theme, compiled into kui too); the person
turns it on in Settings > Accessibility, and it wins over dark/light,
the accent and every app's own colours (docs/TOOLKIT.md "Built in 1.5").

| Role | Colour | Ratio (WCAG) |
|---|---|---|
| Ground (window, cards, dialogs, flyouts, panel, title bars) | `#000000` | - |
| Text, secondary and faint text | `#FFFFFF` | 21:1 |
| Edges, separators, field and box edges, grid lines | `#FFFFFF`, solid | 21:1 |
| Accent, chosen row, chosen tile, text selection, chosen tab | `#1AEBFF`, text on it `#000000` | 14.4:1 |
| Focus ring (always shown) and links | `#FFFF00` | 19.6:1 |
| Disabled: text and edge, on a black face | `#3FF23F` | 14:1 |
| Hover face / pressed face | `#063B40` / `#0A5A60` (opaque) | white on them 12.3:1 / 7.9:1 |
| Menu hover | `#1AEBFF`, black text | 14.4:1 |
| Tracks (slider, progress, switch off) | `#5C5C5C`; the cyan fill 4.6:1 on it, the white knob 6.7:1 | 3.1:1 |
| Danger | `#FF7070` (danger button: black text) | 7.8:1 |
| Warning / good | `#FFFF00` / `#FFFFFF` | 19.6:1 / 21:1 |
| Resources: CPU, memory, disk, network, GPU, temperature, sound, battery | `#00E5FF`, `#C08CFF`, `#FFB000`, `#4DFFA6`, `#FF66E0`, `#FF7A45`, `#FFFF00`, `#FFFFFF` | each over 8:1 |
| Window edge / away | `#FFFFFF` / `#3FF23F` | - |
| Shadows | none (clear) | - |
| Dim behind a dialog | black at 0xC0 (the only see-through colour) | - |

Sizes, fonts, corners and motion are the dark theme's. While it is on,
kui forces colours (an app's literal colours give way to the role's,
a control whose face went gets an edge, a disabled control is a green
outline with green text, text and marks keep at least 7:1 and 3:1 on
what is under them), and the focus ring always shows. Images and an
element's content colours (`KUI_CONTENT_COLORS`, colour swatches,
shares) are kept. The desktop gives each state its own solid face: at
rest none (a button has a white edge), under the pointer the hover face
(#063B40), held the pressed face (#0A5A60); a chosen calendar day is
cyan with black digits and today a cyan ring; a chosen network or
window-list mode has a white edge.

Decided with the owner (23 December 2026), all as first built: good is
white (green would read as disabled); warning stays the yellow of the
focus ring and links; faint text and placeholders are white like body
text (no grey under 7:1); the focus ring stays 2 points; the hover face
is solid dark cyan `#063B40` (not see-through); the inactive window edge
is the disabled green; the agent colour is yellow; in the desktop's
calendar, other months' days, week numbers and the weekend's letters
are the disabled green (as Windows' grey text in high contrast); Task
Manager's CPU and memory heat colours give way to the plain row.
