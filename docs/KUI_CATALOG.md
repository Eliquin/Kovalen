# The Kovalen UI catalogue

Every element a view can hold and every property it can be given, as the
toolkit's catalogue (user/kui/catalog.c, `kui_catalog`) lists them. This file
is generated from it (`make kui-catalog-doc`) and the host tests fail when the
two differ, so it is always the toolkit's own word. What the catalogue is for:
docs/TOOLKIT.md section 6c. Layout files: kui.h "layout files".

## Properties

A layout file writes each as an attribute; "bindable" ones may be
`{name}`, the program's value each frame.

| Property | Value | Default | Bindable | Section | What it is |
|---|---|---|---|---|---|
| `key` | name | - |  | identity | names the element among its siblings: its state (the pointer, the focus, a scroll) follows the name, not the place |
| `text` | text | - | yes | content; the person changes it | the label, or a text's words; a file may write it as the element's content |
| `title` | text | - | yes | content | a group's caption, a dialog's or an empty page's title |
| `hint` | text | - | yes | content | an empty page's line under its title |
| `variant` | one of: the element's variants | - |  | content | which built-in look a control has (the element's variants) |
| `disabled` | true or false | false | yes | behaviour | shown dimmed; takes no input; refuses agents' actions |
| `checked` | true or false | false | yes | value; the person changes it | on, chosen or open (what it means is the element's) |
| `open` | true or false | false | yes | value; the person changes it | an expander shows its content |
| `value` | whole number, -2147483648 to 2147483647 | 0 | yes | value; the person changes it | a control's number: a slider's position, a list's chosen index, a date |
| `min` | whole number, -2147483648 to 2147483647 | 0 | yes | value | the smallest value |
| `max` | whole number, -2147483648 to 2147483647 | 0 | yes | value | the largest value |
| `step` | whole number, -2147483648 to 2147483647 | 0 | yes | value | how far a key moves the value (0: the element's own) |
| `warn-at` | whole number, -2147483648 to 2147483647 | 0 | yes | value | a progress bar turns the warning colour from here (0: never) |
| `danger-at` | whole number, -2147483648 to 2147483647 | 0 | yes | value | ... and the danger colour from here |
| `msg` | name | - |  | behaviour | the message it sends (the program maps the name to its number) |
| `placeholder` | text | - | yes | content | shown grey while a text box is empty |
| `max-length` | whole number, 0 to 262144 | 0 |  | behaviour | bytes a text box takes (0: 4096; a text area 65536) |
| `detail` | text | - | yes | content | a menu item's shortcut, at its right |
| `mark` | one of: none check dot chevron-down chevron-right cross ring arc chevron-up search eye grip chevron-left calendar halo plus clock cut copy paste rename trash open list archive path properties shortcu | none |  | content | a drawn sign: a mark's, an icon button's, a navigation item's |
| `status` | one of: accent good warning danger | accent |  | content | an info bar's colour |
| `name` | text | - | yes | people and agents; left out: its label or text | its name in the meaning tree when its text isn't one (an icon button) |
| `classes` | text | - | yes | identity | style classes, space-separated; later ones win |
| `template` | name | - |  | identity; left out: the built-in template of its kind and variant | a template the file defines: the control's look instead of the built-in one |
| `width` | length | auto |  | layout; left out: its content's width | auto (as wide as the content), * or N* (a share of the room left), points, or a size token |
| `height` | length | auto |  | layout; left out: its content's height | the same, down |
| `min-width` | whole number, 0 to 65535 | 0 |  | layout | points |
| `max-width` | whole number, 0 to 65535 | 0 |  | layout | points; 0: no limit |
| `min-height` | whole number, 0 to 65535 | 0 |  | layout | points |
| `max-height` | whole number, 0 to 65535 | 0 |  | layout | points; 0: no limit |
| `pad` | edges | 0 |  | layout | room inside its edges, points: all; left-right,top-bottom; or left,top,right,bottom |
| `gap` | whole number, 0 to 65535 | 0 |  | layout | points between its children |
| `align-x` | one of: start center end | start |  | layout | where children sit across when there is room left |
| `align-y` | one of: start center end | start |  | layout | ... and down |
| `columns` | whole number, 0 to 255 | 0 |  | layout | a grid's columns (0 or 1: one) |
| `background` | colour | none |  | look; left out: its template's, or its classes' | its face |
| `border` | colour | none |  | look; left out: its template's, or its classes' | a 1-pixel edge |
| `color` | colour | none |  | look; left out: its template's, or its classes' | text and marks (none: the theme's text colour) |
| `radius` | whole number, 0 to 65535 | 0 |  | look; left out: its template's, or its classes' | rounded corners, points |
| `font` | one of: caption body strong subtitle title display mono | body |  | look; left out: its template's, or its classes' | a font token |
| `text-align` | one of: start center end | start |  | look | where text sits in its room |
| `wrap` | true or false | false |  | layout | text wraps to the width it is given |
| `clip` | true or false | false |  | layout | children are cut at its edge |
| `focusable` | true or false | false |  | behaviour | a custom element takes the keyboard |
| `level` | whole number, 0 to 255 | 0 | yes | content; the program's data | a tree item's depth: 18-point indents |
| `placement` | one of: below above right over at center corner | below |  | layout | where a pop-up goes: by its anchor, at a point, centred, in the corner |
| `anchor` | name | - |  | layout | the key of an element earlier in the file that a pop-up is placed by |
| `at-x` | whole number, -2147483648 to 2147483647 | 0 | yes | layout; the program's data | placement at: pixels in the window |
| `at-y` | whole number, -2147483648 to 2147483647 | 0 | yes | layout; the program's data | ... down |
| `count` | whole number, 0 to 4294967295 | 0 | yes | content; the program's data | a list's items |
| `item-height` | whole number, 0 to 65535 | 0 |  | layout; left out: the body font's line and padding | a list's rows, points (0: the row-height token; tiles 100) |
| `item-width` | whole number, 0 to 65535 | 0 |  | layout | a tile list's tiles (0: 104) |
| `tooltip` | text | - | yes | people and agents | shown after the pointer rests on it half a second (and read by agents) |
| `shortcut` | keys (Ctrl+S, F5) | - |  | people and agents | the window's keys that press it: Ctrl+S, F5, Delete |
| `multi` | true or false | false |  | behaviour | a list where several items can be chosen (Ctrl, Shift, Ctrl+A) |
| `font-size` | whole number, 0 to 200 | 0 |  | look; left out: the font token's size | points: the font's style at this size (0: the font token's size) |
| `track` | true or false | false |  | behaviour | a custom element with a msg gets its pointer: hover, press (double-clicks), drag, release, wheel |
| `share` | whole number, 0 to 9223372036854775807 | 0 | yes | content; the program's data | a share's size in its share bar, any unit (0 counts as 1) |
| `person-only` | true or false | false |  | people and agents | agents can't act on it, nor on anything inside it (the person's alone) |
| `source` (template parts) | one of: none label detail | none |  | parts | a text part shows the control's label or detail (or its own text=) |
| `part` (template parts) | any of: ring up down reveal no-ring | - |  | parts | what the part is to its control: the focus ring goes round it; pressing it steps up or down; holding it reveals a password; the template shows focus itself |
| `bind` (template parts) | any of: background border color radius font visible | - |  | parts | the control's own style properties that land on this part |
| `fill` (template parts) | one of: none value position | none |  | parts | follows the control's value: as wide as its share, or placed along |
| `show` (template parts) | any of: mark image | - |  | parts | shows the control's mark or image |
| `cursor` | one of: arrow text resize-lr resize-ud | arrow |  | look | the pointer's shape over it while it takes the pointer (a control, a list's item, a custom element with a msg); arrow: the toolkit's own |
| `content-colors` | true or false | false |  | look | its colours are its content (a colour sample, a chart's series): high contrast keeps them |
| `wheel-passes` | true or false | false |  | behaviour | a tracked element leaves the wheel to the list or scroll box around it (its presses and drags stay its own); only with track |

Lengths: `auto` (as big as the content), `*` or `N*` (a share of the room
left), points, or a size token. Edges: `N`, `X,Y` or `L,T,R,B` points.
Colours: a colour token, `#RRGGBB`, `#AARRGGBB` or `none`. Tokens:
docs/DEFAULT_LOOK.md and user/kui/tokens.h.

A template's `<set when="..." unless="..." PROPERTY="VALUE"/>` changes a
look by state (states: hot pressed focused disabled checked warning danger over empty away today outside marked weekend); it sets background, border, color (a token,
`#AARRGGBB`, `none`, `alpha(token, 0-255)` or `mix(a, b, 0-255)`), radius
(points or a size token), font, or visible.

## Elements

### row

Children side by side, left to right.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes; a template part
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `tooltip`, `person-only`, `cursor`, `content-colors`

### column

Children one under another.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes; a template part
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `tooltip`, `person-only`, `cursor`, `content-colors`

### stack

Children on top of each other, later ones on top.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes; a template part
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `tooltip`, `person-only`, `cursor`, `content-colors`

### grid

Children in equal columns, row by row.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes; a template part
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `columns`, `background`, `border`, `radius`, `clip`, `tooltip`, `person-only`, `cursor`, `content-colors`

### scroll

A column in a viewport that scrolls up and down.

- Role in the meaning tree: `scroll`
- Holds: elements
- In layout files: yes
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `tooltip`, `person-only`, `cursor`, `content-colors`

### text

A line of text, or with wrap a paragraph.

- Role in the meaning tree: `text`
- Holds: text (its label)
- In layout files: yes; a template part
- States: disabled
- Properties: `key`, `text`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `background`, `color`, `font`, `text-align`, `wrap`, `tooltip`, `font-size`, `person-only`, `cursor`, `content-colors`

### button

A push button; an icon button shows its mark.

- Role in the meaning tree: `button`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input
- Variants: normal primary danger flat icon tool
- Sends (its msg, with .what):
  - `PRESS`: a click, Space or Enter, its shortcut, an agent's press; .value its value
- States: hot pressed focused disabled away
- Properties: `key`, `text`, `variant`, `disabled`, `value`, `msg`, `mark`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### custom

Drawn by the program (a painter): put a slot in a file.

- Role in the meaning tree: `custom`
- Holds: nothing
- In layout files: no
- Sends (its msg, with .what):
  - `PRESS`: focusable: a click, Space or Enter; .x, .y the pointer, in it
  - `HOVER`: track: the pointer moved over it; .x, .y the pointer, in it
  - `LEAVE`: track: the pointer left it; .x, .y the pointer, in it
  - `DOWN`: track: the button went down on it; .last 1, or 2 for a double-click; .x, .y the pointer, in it
  - `DRAG`: track: moved with the button held; .x, .y the pointer, in it (may be outside)
  - `UP`: track: let go; .value 1 over it, 0 elsewhere or the window lost the keys; .x, .y the pointer, in it
  - `WHEEL`: track: the wheel over it; .value lines, + down; .x, .y the pointer, in it
  - `MENU`: track: a right-click, the Menu key, Shift+F10; .value 0; .x, .y where to put the menu, in the window
- States: hot pressed focused
- Properties: `key`, `disabled`, `msg`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `radius`, `focusable`, `tooltip`, `track`, `person-only`, `cursor`, `content-colors`, `wheel-passes`

### box

A decorated box with no children (a knob, a swatch's face).

- Role in the meaning tree: `decoration`
- Holds: nothing
- In layout files: yes; a template part
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `background`, `border`, `radius`, `tooltip`, `person-only`, `cursor`, `content-colors`

### mark

A small drawn sign, scaled to its room.

- Role in the meaning tree: `decoration`
- Holds: nothing
- In layout files: yes; a template part
- Properties: `key`, `disabled`, `value`, `mark`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `color`, `tooltip`, `person-only`, `cursor`, `content-colors`

### checkbox

A check box and its label.

- Role in the meaning tree: `checkbox`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click, Space; .value what it is to become: 1 checked, 0 not
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### switch

An on/off switch.

- Role in the meaning tree: `switch`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click, Space; .value what it is to become: 1 on, 0 off
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### radio

One choice of several.

- Role in the meaning tree: `radio`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click, Space; .value 1
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### image

A picture, scaled to fit (the program's pixels: put a slot in a file).

- Role in the meaning tree: `image`
- Holds: nothing
- In layout files: no; a template part
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `radius`, `tooltip`, `person-only`, `cursor`

### link

Text that acts.

- Role in the meaning tree: `link`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input
- Sends (its msg, with .what):
  - `PRESS`: a click, Enter; .value its value
- States: hot pressed focused disabled away
- Properties: `key`, `text`, `disabled`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### badge

A count in a pill, or a status sign.

- Role in the meaning tree: `badge`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it)
- Variants: count info warning error question
- Properties: `key`, `text`, `variant`, `disabled`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `font-size`, `person-only`, `cursor`, `content-colors`

### progress

A bar filled by its value.

- Role in the meaning tree: `progress`
- Holds: nothing
- In layout files: yes
- A control (a template draws it)
- States: warning danger
- Properties: `key`, `disabled`, `value`, `min`, `max`, `warn-at`, `danger-at`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `font-size`, `person-only`, `cursor`, `content-colors`

### slider

A value chosen along a track.

- Role in the meaning tree: `slider`
- Holds: nothing
- In layout files: yes
- A control (a template draws it); takes input
- Sends (its msg, with .what):
  - `PRESS`: dragged, clicked on the track, or keys; .value the new value, on a step
- States: hot pressed focused disabled away
- Properties: `key`, `disabled`, `value`, `min`, `max`, `step`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### segment

One part of a segmented control.

- Role in the meaning tree: `segment`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click, Space; .value 1
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### spinner

Busy: a turning arc.

- Role in the meaning tree: `busy`
- Holds: nothing
- In layout files: yes
- A control (a template draws it)
- Properties: `key`, `disabled`, `value`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `font-size`, `person-only`, `cursor`, `content-colors`

### field

A one-line text box (search: a magnifier, Esc clears; bare: no face or edge).

- Role in the meaning tree: `textbox`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input
- Variants: plain search bare
- Sends (its msg, with .what):
  - `PRESS`: each edit; Enter; .value KUI_EDIT_CHANGED, or KUI_EDIT_SUBMIT on Enter; .text the text (text_len bytes)
- States: hot focused disabled over empty away
- Properties: `key`, `text`, `variant`, `disabled`, `msg`, `placeholder`, `max-length`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### password

The system's password box: never restyled, never read by agents.

- Role in the meaning tree: `password`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input
- Sends (its msg, with .what):
  - `PRESS`: each edit; Enter (never an agent); .value KUI_EDIT_CHANGED, or KUI_EDIT_SUBMIT on Enter; .text the text (text_len bytes; wiped after the frame)
- States: hot focused disabled over empty away
- Properties: `key`, `text`, `disabled`, `msg`, `placeholder`, `max-length`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `tooltip`, `person-only`, `cursor`

### textarea

Several lines of text.

- Role in the meaning tree: `textarea`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input
- Sends (its msg, with .what):
  - `PRESS`: each edit; .value KUI_EDIT_CHANGED; .text the text (text_len bytes)
- States: hot focused disabled over empty away
- Properties: `key`, `text`, `disabled`, `msg`, `placeholder`, `max-length`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### spinbox

A number (or a time) typed or stepped.

- Role in the meaning tree: `spinbox`
- Holds: nothing
- In layout files: yes
- A control (a template draws it); takes input
- Variants: number time
- Sends (its msg, with .what):
  - `PRESS`: Enter, leaving it, Up or Down, a chevron; .value the new value
- States: hot focused disabled over empty away
- Properties: `key`, `variant`, `disabled`, `value`, `min`, `max`, `step`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### editor

A template part: draws its control's text, selection and caret.

- Role in the meaning tree: `group`
- Holds: nothing
- In layout files: no; a template part
- Properties: `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `background`, `border`, `color`, `radius`, `font`, `font-size`, `content-colors`

### list

Rows the program describes as they come into sight: put a slot in a file.

- Role in the meaning tree: `list`
- Holds: elements
- In layout files: no
- Variants: rows grid tiles
- Sends (its msg, with .what):
  - `PRESS`: a click, the arrow keys; .value the item chosen (and current)
  - `ACTIVATE`: Enter on the item, a double-click; .value the item
  - `EXPAND`: a tree: Right on a closed item; .value the item
  - `COLLAPSE`: a tree: Left on an open item; .value the item
  - `TOGGLE`: multi: Ctrl+click, Space; .value the item, in or out of the choice
  - `RANGE`: multi: Shift+click, Shift+arrows; .value where the range started; .last where it ends
  - `RANGE_ADD`: multi: Ctrl+Shift+click; .value where the range started; .last where it ends
  - `ALL`: multi: Ctrl+A; .value 0
  - `CURRENT`: multi: Ctrl+arrows; .value the new current item (the choice stays)
  - `MENU`: the Menu key, Shift+F10; .value the chosen item, -1 none; .x, .y where to put the menu, in the window
- States: focused
- Properties: `key`, `variant`, `disabled`, `value`, `msg`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `count`, `item-height`, `item-width`, `tooltip`, `multi`, `person-only`, `cursor`, `content-colors`

### item

A list's row or tile.

- Role in the meaning tree: `item`
- Holds: elements
- In layout files: no
- Not a template's; takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click (the list's message when it has none); .value its index
  - `MENU`: a right-click (the list's message); .value its index; .x, .y where to put the menu, in the window
- States: hot checked away
- Properties: `key`, `disabled`, `checked`, `value`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `level`, `tooltip`, `person-only`, `cursor`, `content-colors`

### header

A column header that sorts (checked: sorted by it).

- Role in the meaning tree: `columnheader`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Variants: ascending descending
- Sends (its msg, with .what):
  - `PRESS`: a click; .value the direction asked for: 1 descending, 0 ascending
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `variant`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### cell

A data grid's cell.

- Role in the meaning tree: `cell`
- Holds: elements
- In layout files: no
- Not a template's; takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click; .value its value
- States: checked
- Properties: `key`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `tooltip`, `person-only`, `cursor`, `content-colors`

### disclosure

A fold chevron (header: with its label, an expander's).

- Role in the meaning tree: `disclosure`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Variants: plain header
- Sends (its msg, with .what):
  - `PRESS`: a click, Space; .value what it is to become: 1 open, 0 shut
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `variant`, `disabled`, `checked`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### layer

A pop-up above everything: a menu, a list, a tooltip, a dialog.

- Role in the meaning tree: `menu`
- Holds: elements
- In layout files: yes
- Variants: menu list tooltip dialog flyout toast
- Sends (its msg, with .what):
  - `CLOSE`: Esc, a click outside it; a toast: a click on it
- Properties: `key`, `variant`, `disabled`, `msg`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `placement`, `anchor`, `at-x`, `at-y`, `tooltip`, `person-only`, `cursor`, `content-colors`

### menu-item

A menu's row.

- Role in the meaning tree: `menuitem`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Variants: plain submenu choice
- Sends (its msg, with .what):
  - `PRESS`: a click, Enter, its shortcut; .value its value
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `variant`, `disabled`, `checked`, `value`, `msg`, `detail`, `mark`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### menu-title

A menu bar's title (checked: its menu is open).

- Role in the meaning tree: `menutitle`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click, Alt and its letter; .value 1 open it, 0 close it
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### dropdown

A closed drop-down: its text is the value.

- Role in the meaning tree: `dropdown`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click, Space; .value 1 open its list, 0 close it
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### tab

A tab (page: joins the page under it).

- Role in the meaning tree: `tab`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Variants: plain page
- Sends (its msg, with .what):
  - `PRESS`: a click, the arrow keys; .value 1
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `variant`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### nav

A sidebar's item (checked: you are here).

- Role in the meaning tree: `navitem`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click; .value 1
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `disabled`, `checked`, `value`, `msg`, `mark`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### splitter

Between two panes: its value is the size of the one before it, points.

- Role in the meaning tree: `separator`
- Holds: nothing
- In layout files: yes
- A control (a template draws it); takes input
- Variants: columns rows
- Sends (its msg, with .what):
  - `PRESS`: dragged, or the arrow keys; .value the pane before it, in points
- States: hot pressed focused disabled away
- Properties: `key`, `variant`, `disabled`, `value`, `min`, `max`, `step`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### crumb

A breadcrumb's step.

- Role in the meaning tree: `crumb`
- Holds: text (its label)
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Variants: plain edit
- Sends (its msg, with .what):
  - `PRESS`: a click; .value its value (which step)
- States: hot pressed focused disabled checked away
- Properties: `key`, `text`, `variant`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### calendar

A month of days (code: kui_calendar; put a slot in a file).

- Role in the meaning tree: `calendar`
- Holds: elements
- In layout files: no
- Sends (its msg, with .what):
  - `PRESS`: the arrow keys, Page Up/Down; .value the date (kui_date)
- States: focused
- Properties: `key`, `disabled`, `value`, `min`, `msg`, `name`, `tooltip`, `person-only`, `cursor`

### day

A calendar's day.

- Role in the meaning tree: `day`
- Holds: nothing
- In layout files: no
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click (the calendar's message when it has none); .value its date (kui_date)
- States: hot pressed focused disabled checked away today outside marked weekend
- Properties: `key`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### swatch

A colour to choose.

- Role in the meaning tree: `swatch`
- Holds: nothing
- In layout files: yes
- A control (a template draws it); takes input; can be checked
- Sends (its msg, with .what):
  - `PRESS`: a click; .value its value
- States: hot pressed focused disabled checked away
- Properties: `key`, `disabled`, `checked`, `value`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`

### command

A command of the window: no look; its shortcut works whatever is open.

- Role in the meaning tree: `command`
- Holds: nothing
- In layout files: yes
- Sends (its msg, with .what):
  - `PRESS`: its shortcut, an agent's press; .value its value
- Properties: `key`, `disabled`, `value`, `msg`, `name`, `shortcut`

### sharebar

Shares side by side, each as wide as its share (at least item-width points, 0: 46): Disks' partition map.

- Role in the meaning tree: `sharebar`
- Holds: elements
- In layout files: yes
- Sends (its msg, with .what):
  - `PRESS`: a click on a share, the arrow keys; .value the share's place
  - `MENU`: the Menu key, Shift+F10; .value the chosen share's place, -1 none; .x, .y where to put the menu, in the window
- States: focused
- Properties: `key`, `disabled`, `value`, `msg`, `placeholder`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `gap`, `font`, `item-width`, `tooltip`, `person-only`, `cursor`

### share

One share of a share bar: its colour, how full (value of max), chosen; free: hatched.

- Role in the meaning tree: `share`
- Holds: elements
- In layout files: yes
- Not a template's; takes input; can be checked
- Variants: used free
- Sends (its msg, with .what):
  - `MENU`: a right-click (its bar's message); .value its place; .x, .y where to put the menu, in the window
- States: hot checked
- Properties: `key`, `variant`, `disabled`, `checked`, `value`, `max`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `align-x`, `align-y`, `color`, `tooltip`, `share`, `person-only`, `cursor`, `content-colors`

### slot

A column the program fills with code (the binding's slot, by its key).

- Role in the meaning tree: `group`
- Holds: nothing
- In layout files: yes
- Properties: `key`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `align-x`, `align-y`, `background`, `border`, `radius`, `clip`, `content-colors`

### card

A column on the card colour, 8-point corners, 12 points in.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `disabled`, `name`, `classes`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `gap`, `align-x`, `align-y`, `tooltip`, `person-only`, `cursor`

### group

A caption over a card.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `title`, `disabled`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `tooltip`, `person-only`, `cursor`

### expander

A header that shows or hides its content (the program keeps open).

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Sends (its msg, with .what):
  - `PRESS`: a click on its title, Space; .value what it is to become: 1 open, 0 shut
- Properties: `key`, `text`, `disabled`, `open`, `msg`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `tooltip`, `person-only`, `cursor`

### dialog

A modal pop-up in the window's middle: content, then a row of buttons.

- Role in the meaning tree: `dialog`
- Holds: elements
- In layout files: yes
- Sends (its msg, with .what):
  - `CLOSE`: Esc
- Properties: `key`, `title`, `disabled`, `msg`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `gap`, `tooltip`, `person-only`, `cursor`

### menu

A menu's pop-up (menu-items).

- Role in the meaning tree: `menu`
- Holds: elements
- In layout files: yes
- Sends (its msg, with .what):
  - `CLOSE`: Esc, a click outside it
- Properties: `key`, `disabled`, `msg`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `placement`, `anchor`, `at-x`, `at-y`, `tooltip`, `person-only`, `cursor`

### menu-separator

A menu's line between groups of items.

- Role in the meaning tree: `decoration`
- Holds: nothing
- In layout files: yes
- Properties: `key`

### separator

A 1-point line across.

- Role in the meaning tree: `decoration`
- Holds: nothing
- In layout files: yes
- Properties: `key`

### separator-v

A 1-point line down.

- Role in the meaning tree: `decoration`
- Holds: nothing
- In layout files: yes
- Properties: `key`

### menubar

A menu bar (menu-titles).

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `gap`

### toolbar

A tool bar's band (toolbar-line after it).

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `gap`

### toolbar-line

The dark line under a tool bar.

- Role in the meaning tree: `decoration`
- Holds: nothing
- In layout files: yes
- Properties: `key`

### statusbar

A status bar, a line above it.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `gap`

### tab-page

The card page tabs join.

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `disabled`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `pad`, `gap`, `tooltip`, `person-only`, `cursor`

### segmented

A segmented control's track (segments).

- Role in the meaning tree: `group`
- Holds: elements
- In layout files: yes
- Properties: `key`, `disabled`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `gap`, `tooltip`, `person-only`, `cursor`

### empty

An empty page: a big grey sign, its title and a hint.

- Role in the meaning tree: `group`
- Holds: nothing
- In layout files: yes
- Properties: `key`, `title`, `hint`, `disabled`, `mark`, `name`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `tooltip`, `person-only`, `cursor`

### infobar

A band of a status colour with a message and a close button.

- Role in the meaning tree: `status`
- Holds: text (its label)
- In layout files: yes
- Sends (its msg, with .what):
  - `PRESS`: its close button (close_msg); .value 0
- Properties: `key`, `text`, `msg`, `status`

### time-picker

A time typed or stepped as 24-hour 14:30.

- Role in the meaning tree: `spinbox`
- Holds: nothing
- In layout files: yes
- Sends (its msg, with .what):
  - `PRESS`: Enter, leaving it, Up or Down, a chevron; .value the new time, minutes after midnight
- States: hot focused disabled over empty away
- Properties: `key`, `disabled`, `value`, `min`, `max`, `step`, `msg`, `name`, `classes`, `template`, `width`, `height`, `min-width`, `max-width`, `min-height`, `max-height`, `background`, `border`, `color`, `radius`, `font`, `tooltip`, `shortcut`, `font-size`, `person-only`, `cursor`, `content-colors`
