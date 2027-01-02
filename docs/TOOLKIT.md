# The Kovalen toolkit (design, December 2026)

Status: **design agreed with the owner (TK0 done, December 2026); not
started.** Name: **Kovalen UI**, `kui` in code. The owner's answers are
in section 12; two of them added sections 6a, 6b and 6c.
Plan steps: PLAN.md "The toolkit (TK0-TK10)". Debt it closes: K15
("every app has its own controls"), K300's follow-ups.

This document says what the toolkit is, why it is shaped this way, and
the order to build it in. It is written before any code so the choices
that are expensive to change later - the programming model, the C
interface, the security model, the languages - are made on purpose.

---

## 1. Why now

Kovalen has the lower layers of a graphical system:

| Layer | Kovalen | Windows | macOS | Linux |
|---|---|---|---|---|
| Show pixels, compose windows | kernel display API + `desktop` | DWM | WindowServer | Wayland compositor |
| Windows and input | `user/wm` (window protocol) | Win32 USER | (inside AppKit) | Wayland protocol |
| Drawing | `user/gfx` (shapes, images, fonts) | GDI / Direct2D | Core Graphics | Cairo / Skia |
| **Controls, layout, focus, theme** | **`user/look`: a start** | Win32 controls, WPF, WinUI | AppKit, SwiftUI | GTK, Qt |

The missing row is what apps are made of. Without it, each app builds
its own. Today Kovalen's 14 window apps hold about 130 000 lines, and a
large share of that is their own buttons, lists, scroll bars, menus,
text fields and layout arithmetic:

- the one-line text field existed four times until K300, and still
  exists in Calendar, Paint, Search and the Kondensar window;
- `user/look` only draws: it keeps no state, no focus and no layout, so
  every app re-implements hit testing, keyboard navigation and resizing;
- the apps look alike only because they copy the same palette.

Every new app adds to this. Apps by other people would make it
permanent. So the toolkit comes before many more apps, and before the
SDK and the App Store (ROADMAP "Later: apps from strangers").

## 2. What the others teach

- **Windows:** Win32 (1985), WinForms, WPF, UWP and WinUI all still
  ship, because apps depend on each one. Apps look different by the era
  they were written in. Lesson: **one toolkit, and never two
  generations side by side.**
- **macOS:** one official toolkit, AppKit, for 30 years, then SwiftUI
  built *on top of it*. Apps look and behave alike, and the system does
  the polish. Lesson: **the OS owns the toolkit and the look.**
- **Linux:** the display layer has no toolkit; GTK and Qt compete, and
  standards (themes, portals) try to make them cooperate. Lesson:
  **don't let toolkits compete.**
- **Android, SwiftUI, Flutter, React:** all moved to a *declarative*
  model - the screen is a function of the app's data; when the data
  changes the toolkit works out what to redraw. Apps are shorter and
  have fewer "the screen and the data disagree" bugs. Lesson: **start
  declarative; the others got there after decades.**
- **Electron:** every app carries its own browser engine (hundreds of
  MB, its own look). Lesson: **one shared toolkit in the system, not
  one per app.**
- **macOS sandbox, Flatpak portals, Android:** file access through a
  system-owned Open/Save dialog, so an app sees only what the person
  chose. All three added it late and old apps fight it. Lesson: **build
  it in from the first version.**

## 3. Principles

1. **One toolkit, owned by Kovalen.** System apps use it; the SDK
   offers only it. There is no second official toolkit, ever. A new
   generation of the API grows inside this one (versioned), it does not
   sit beside it.
2. **Declarative programming model**, on a retained tree of controls
   underneath (section 5).
3. **A plain C interface is the contract.** Everything else - Lua,
   Rust, C# - is a binding over it. The C rules (section 7) are chosen
   so that C# can call it directly.
4. **The look lives in one place**: a theme made of named tokens
   (colours, spacing, radii, type sizes). By default apps name tokens,
   not colours, so changing the theme changes every app. An app that
   wants its own look overrides tokens and properties for its own
   windows (section 6b); it never has to fork a control to do it.
9. **Today's apps are the reference look.** The default theme and
   controls reproduce what Task Manager, Paint, System Monitor, Disks,
   Files, Notepad, Music, Calculator, Calendar, Photos, Settings and
   Search look like now (section 6a); conflicts are decided with the
   owner.
10. **Everything a designer tool needs is exposed**: every element
    describes its own properties, so a future Kovalen IDE can list,
    edit and preview them (section 6c).
5. **Security is part of the toolkit**, not added later: the system
   owns file choosing, password fields and anything that grants rights
   (section 9).
6. **Built in from the first version**, because they are expensive to
   add afterwards: keyboard use of every control, focus order, scaling
   for high-resolution screens, Unicode text, an accessibility tree,
   right-to-left text later without an API change.
7. **Testable without a screen**: the toolkit renders into a surface,
   so every control has golden-image tests and every app a headless
   self-test, as Kovalen does today.
8. **Small and fast on a processor**: no GPU is needed (Kovalen has no
   GPU driver); redraw only what changed (`gfx` damage tracking).

## 4. The layers

```
  app (C, Lua, Rust, C#)
        |
  kui declarative API    view functions, state, messages      (TK3)
        |
  kui core               element tree, layout, input, focus,  (TK1-TK2)
                         theme, text, accessibility tree
        |
  user/gfx  user/wm  user/look (its drawing becomes kui's renderer)
        |
  kernel display, input, window protocol
```

The core is plain C with a small platform layer (window, surface,
events, clock, clipboard). It is built twice, as Kondensar already is:
against `user/lib` for Kovalen's own programs, and against musl for
ported programs and other languages. That is what lets Lua, Rust and C#
programs - which are musl programs - use the same toolkit. The layer
under it already is: `user/wm`, `user/gfx`, `user/look` and the sound
and settings parts of `user/lib` build into `libkovalen-musl.a`
(`make kovalen-musl`, docs/MUSL.md section 3.1); kui's musl build adds
its own sources to the same pattern.

## 5. The programming model

An app has three parts, as in the Elm architecture and SwiftUI/Compose:

- **state**: the app's own data (a struct it owns);
- **view**: a function that describes the screen for that state;
- **update**: what each message (a click, a key, a timer, a file read)
  does to the state.

The toolkit calls `view` whenever the state changed, compares the new
description with the previous one by element id, and changes only the
controls that differ (and redraws only their rectangles). The app never
keeps pointers to controls and never "sets the label's text": it changes
its state, and the label follows.

In C the view is written as nested calls, which read like the layout
they make:

```c
struct counter { int count; };
enum { MSG_ADD = 1, MSG_RESET };

static void view(kui_ui *ui, const struct counter *s)
{
    kui_column(ui, KUI_PAD(16) | KUI_GAP(8)) {
        kui_text(ui, KUI_ID("title"), "Clicks: %d", s->count);
        kui_row(ui, KUI_GAP(8)) {
            kui_button(ui, KUI_ID("add"), "Add one", MSG_ADD);
            kui_button(ui, KUI_ID("reset"), "Reset", MSG_RESET, KUI_DISABLED_IF(s->count == 0));
        }
    }
}

static void update(struct counter *s, const kui_msg *m)
{
    switch (m->id) {
    case MSG_ADD:   s->count++;   break;
    case MSG_RESET: s->count = 0; break;
    }
}

int main(void)
{
    struct counter s = { 0 };
    return kui_run("Counter", &s, view, update);
}
```

(`kui_column(...) { ... }` is a for-loop macro that opens and closes the
element; the exact spelling is decided in TK1 - see below.)

**The spelling, as built in TK1** (`user/kui/kui.h`). Properties are one
plain struct, `struct kui_props`, whose fields are all zero by default;
the C macros take them as designated fields, so a view reads like the
example and the binding layer (Lua, C#) sees only plain functions taking
a pointer to the struct:

```c
kui_column(ui, KUI_KEY("card"), .pad = KUI_EDGES(12), .gap = 6,
           .background = KUI_TOKEN(KUI_C_CARD), .radius = 8) {
    kui_textf(ui, KUI_P(KUI_KEY("count"), .font = KUI_FONT(KUI_F_TITLE)),
              "Clicks: %d", s->count);
    kui_row(ui, .gap = 8) {
        kui_button(ui, "Add one", KUI_KEY("add"), .msg = MSG_ADD);
        kui_button(ui, "Reset", KUI_KEY("reset"), .msg = MSG_RESET,
                   .flags = s->count == 0 ? KUI_DISABLED : 0);
    }
}
```

Sizes are `KUI_FIT` (the default), `KUI_FIXED(points)` or `KUI_GROW` /
`KUI_GROW_BY(weight)`; colours name a token (`KUI_TOKEN(KUI_C_...)`) or,
for an app's own look, a value (`KUI_ARGB(...)`). Ids are a key mixed
with the parent's id (`KUI_KEY("add")`, `KUI_KEY_N("row", i)` in lists);
without a key an element is known by its kind and place. The frame is
`kui_begin` ... `kui_end` (layout and the diff), then `kui_paint`
(only what changed); input goes to `kui_event`, and messages come back
from `kui_message`, each saying whether a person, the program or an
agent caused it. TK3 wraps this in `kui_run` with view and update.

**As built in TK3** (`user/kui/app.c`, `user/kui/run/kovalen.c`; the
examples are `user/programs/kui_examples.h`, run as `kuicounter` and
`kuitodo`). View and update take the state as `void *` (C has no
generics; the first line names its type), and the user pointer every
callback carries:

```c
struct counter { int32_t count; };
enum { MSG_ADD = 1, MSG_RESET };

static void view(kui_ui *ui, const void *state, void *user)
{
    const struct counter *s = state;
    kui_column(ui, .pad = KUI_EDGES(16), .gap = 8) {
        kui_textf(ui, KUI_P(KUI_KEY("count")), "Clicks: %d", (int)s->count);
        kui_button(ui, "Add one", KUI_KEY("add"), .msg = MSG_ADD);
        kui_button(ui, "Reset", KUI_KEY("reset"), .msg = MSG_RESET,
                   .flags = s->count == 0 ? KUI_DISABLED : 0);
    }
}

static void update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    struct counter *s = state;
    switch (m->msg) {
    case MSG_ADD:   s->count++;   kui_undoable(app); break;
    case MSG_RESET: s->count = 0; kui_undoable(app); break;
    }
}

int main(void)
{
    static struct counter s;
    return kui_run("Counter", &s, sizeof s, view, update);
}
```

`kui_undoable` is the undo hook (C3): the toolkit keeps the state as it
was before that message, and Ctrl+Z / Ctrl+Y move through the steps
(typing in one text box is one step; each step says who acted, so an
agent's work can be shown and taken back). **The state's size** (audit
15, r4 A3): with a `state_size`, kui copies the state before every
message - pointer moves and frames included - since it can't know in
advance whether update will call `kui_undoable`; keep it small (a budget
of 64 KiB: a copy of that is a few microseconds; today's apps hold a few
KiB). Big data the person doesn't undo (a picture, a file's bytes, a
list of thousands) belongs outside the state, in the program's own
memory, and `state_size` 0 copies nothing. Timers (`kui_timer_start`)
and `kui_post` (from any thread) arrive as messages like any other; a
tick takes at most 64 posts, so a busy thread can't keep input and timers
waiting (K524). **Tasks (TK8a).** Work that would hold the UI thread -
reading a folder, loading a picture, asking the network - goes to
`kui_task_start(app, msg, work, data)`: `work(data, task)` runs on a
worker thread (512 KiB of stack), touches only its own `data` (and may
call `kui_post`, for progress), and what it returns comes to update as
`msg` with `.what` `KUI_WHAT_TASK`, `.value` the result (or a negative
error) and `.last` the task's id. `kui_task_cancel` asks it to stop (the
work polls `kui_task_cancelled` and returns `-ECANCELED`); the message
still comes, which is when the program may free `data`. Up to 16 at once;
quitting cancels every task and waits for its worker, and no message comes
after that. Under `kui_run` the windows go first, then each task gets 5 s
(K1341): a task whose work still hasn't returned (blocked in I/O, never
asking `kui_task_cancelled`) is named in the log and the process ends there
with the program's exit code - `kui_run` does not return, since the worker
may still use the program's data. Lua apps have no tasks yet: a Lua state is one thread's, so a
script's work would need a state of its own (a later step). The
same app runs without a screen through `kui_app_create`, `kui_app_frame`,
`kui_app_event` and `kui_app_tick`: that is how the apps' `--selftest`s
and the host tests run it.

**Added in TK3c.**
- **Several at once.** A list with `KUI_MULTI` takes Ctrl+click and
  Space (one item in or out), Shift+click and Shift with the moving keys
  (a range from the anchor), Ctrl+Shift (a range added), Ctrl+A (all)
  and Ctrl with the moving keys (the current item moves alone). The
  program keeps the choice (`.checked` on items) and the current item
  (`.value`, ringed while the keys are used). The message says which
  (`KUI_WHAT_TOGGLE`, `_RANGE` with `.value`-`.last`, `_RANGE_ADD`,
  `_ALL`, `_CURRENT`). Agents do the same with `kui_act_choose`.
- **Tooltips.** `.tooltip` on any element. After the pointer rests half
  a second, the toolkit adds the tip to the frame itself, below the
  element, in the decided look: the text bold, the element's shortcut
  under it in the second grey. `kui_tick_did` says `KUI_REBUILD`, and
  the app loop describes the frame again. A press, a key or the wheel
  hides the tip until the pointer leaves the element; moving to the
  next element with a tip shows that one at once. Disabled elements show
  their tips too (they can say why).
- **Menus under the pointer.** While one of the menu bar's menus is
  open, pointing at another title opens that one. Resting 400 ms on a
  submenu's item opens the submenu; resting on another item of the menu
  closes the open submenu.
- **Window keys.** `.shortcut = KUI_SHORTCUT(mods, key)` presses an
  element from anywhere in the window, but only inside a dialog while
  one is open, and never what the focused element uses itself (a text
  box keeps Ctrl+A and Delete). `kui_command` describes a command with
  no look, so its keys work whatever menu is open, and agents find it
  in the meaning tree (role `command`, `shortcut="Ctrl+S"`). A
  breadcrumb's path box takes Ctrl+L. `kui_shortcut_name` and
  `kui_shortcut_parse` turn keys into "Ctrl+Shift+S" and back, for
  menus' `.detail` and layout files. Besides letters, function and named
  keys, the digit row and `=`, `+`, `-`, `,` can be shortcuts (audit 15:
  "Ctrl+1", "Ctrl+Plus", "Ctrl+Minus", "Ctrl+=", "Ctrl+,"); like a
  letter, each needs Ctrl or Alt.
- **Access keys** (the owner chose Windows' way). A menu title's or
  item's label marks its letter with `&` ("&File"; "&&" is a plain `&`;
  with no mark, the first letter or digit counts). The mark is never
  shown or read. The letter is underlined only while Alt is held
  (`KUI_EV_MODIFIERS`) or while the menus are used from the keyboard.
  Alt+letter opens that menu. F10, or Alt pressed and let go alone,
  gives the menu bar the keys; pressing it again, or Esc, gives them
  back. On the bar a letter opens its menu. In a menu a letter presses
  its item; when several items share the letter, the keys move between
  them.

The same app in Lua, through the binding (TK6, as built: the same
element and property names as a layout file, messages by name; the whole
app is apps/lua-counter/main.lua):

```lua
local app = { title = "Counter", width = 400, height = 300, undo = true }

function app.init() return { count = 0 } end

function app.view(ui, s)
  ui:column({ key = "counter", pad = 16, gap = 8 }, function()
    ui:text("Clicks: " .. s.count, { key = "count" })
    ui:row({ key = "buttons", gap = 8 }, function()
      ui:button("Add one", { key = "add", msg = "add" })
      ui:button("Reset", { key = "reset", msg = "reset", disabled = s.count == 0 })
    end)
  end)
end

function app.update(s, msg, ctl)
  if msg.name == "add" then s.count = s.count + 1; ctl:undoable()
  elseif msg.name == "reset" then s.count = 0; ctl:undoable() end
end

return app
```

And in C# (TK10; user/csharp/cscounter, docs/CSHARP.md section 7):

```csharp
sealed class Counter : App<CounterState> {
    protected override CounterState Init() => new();
    protected override void View(Ui ui, CounterState s) =>
        ui.Column(new ColumnProps { Key = "counter", Pad = 16, Gap = 8 }, () => {
            ui.Text(s.Count.ToString(), new TextProps { Key = "count" });
            ui.Row(new RowProps { Key = "buttons", Gap = 8 }, () => {
                ui.Button("Add one", new ButtonProps { Key = "add", Msg = "add" });
                ui.Button("Reset", new ButtonProps { Key = "reset", Msg = "reset", Disabled = s.Count == 0 });
            });
        });
    protected override void Update(CounterState s, Message m, Control ctl) {
        if (m.Name == "add") s.Count++;
        else if (m.Name == "reset") s.Count = 0;
    }
}
```

Big apps (Files, Notepad, Paint) need controls with their own drawing
and fast paths - a text editor of a million lines, an image canvas. The
model allows **custom elements**: an element that draws itself into its
rectangle with `gfx` and handles its own input, inside a declarative
window. Nothing forces a whole app through the diff. (TK4: a custom
element with a message and `KUI_TRACK` gets its pointer as messages -
hover, leave, a press with its click count, drag, release and the wheel,
in its own coordinates - so Calendar's body keeps its own drag and
double-click; the window losing the keys ends a press with "released
nowhere". Without a message, or on any other kind, the flag is dropped.)

**What Disks added (TK4c, owner's choice, 21 December 2026).** Two
controls and one behaviour; the rest of Disks (the sidebar's disk
items, the banners) are its own templates, and its menu items are a
copy of the built-in menu item template with an image part (the
action's icon) in place of the tick.
- **A share bar** (`kui_sharebar` with `kui_share` children): a row of
  parts sized by their `.share` (any 64-bit size, so a disk's sectors
  fit), each at least `.item_width` points (46 by default), all equal
  when even that doesn't fit; the pixels left over go to the widest.
  A share is `used` (its `.color`, a band on top and a band along the
  bottom showing `.value` of `.max`) or `free` (hatched). The chosen one
  (`.checked`) is outlined inside its edge, with an accent line while
  the bar has the keys. One Tab stop: Left/Right/Home/End choose, a
  click chooses and gives the bar the keys; the bar's message carries
  the place. With no shares it shows its `.placeholder` on free space.
  Agents choose with `kui_act_value` (refused past the shares). Tokens:
  `share-ground`, `share-free`, `share-line`, `share-line-hot`.
- **A tool button** (`KUI_BUTTON_TOOL`): flat, its icon (`.mark`, or a
  white shape as `.image`) and its label. The icon is drawn in the
  button's `.color` (none: the text colour; disabled: the disabled one),
  so a destructive action's icon can be red while its label stays white.
  Width: the label plus 40 points, as Disks' was.
- **Menus by right-click, the Menu key and Shift+F10**: a message with
  `KUI_WHAT_MENU`, at window coordinates. A list's item asks with the
  list's message and the item's value; a share with its bar's message and
  its place; a tracking custom element with its own. The keys on a
  focused list or bar ask about the chosen one, placed at its bottom
  left. Agents ask with `KUI_ACT_MENU`. The program opens the menu (a
  layer), so it decides what is in it.
- **A gap between a list's items** (`.gap` on a list): the sidebar's
  disk items sit 4 points apart. Scrolling, paging and revealing step by
  the item plus the gap; the list's natural height leaves out the last
  gap.

Code is the main way to write a view. Because the owner wants a
visual designer later (section 6c), the toolkit also gets a **layout
file** - a plain, versioned text description of an element tree with
its properties - that the designer saves and an app loads. It is a
second way in, never the only one: anything a layout file can say, the
C interface can say.

## 6. What the core provides

**Elements (first set, TK2):** text, label, button (normal, primary,
danger), icon button, check box, switch, radio group, one-line field
(`look_edit`, already shared), password field (system-owned, section 9),
multi-line text, slider, progress bar, spinner, list (virtualised:
millions of rows), table with columns, tree, tabs, menu bar and menus,
context menu, tool bar, status bar, scroll area, split view, card,
dialog and message box, tooltip, image, date and time pickers, colour
picker, custom element.

**Layout:** row, column, stack (on top of each other), grid, scroll;
each child can be fixed, fit its content, or take a share of the free
space; padding, gaps, alignment, min/max sizes. Units are *points*
scaled by the screen's scale factor, never raw pixels, so apps are
right on a high-resolution screen without changes.

**Input and focus:** pointer, keyboard, wheel; one focused element per
window; Tab/Shift+Tab order follows the layout; every element usable
from the keyboard; standard shortcuts (copy, paste, undo, select all,
find) handled by the toolkit where they mean the same everywhere;
drag and drop through the existing window protocol (`WM_DRAG_*`).

**Theme:** the tokens in `look.h` become a theme file
(`/res/themes/*.theme`): colours by role (window, surface, text,
secondary text, accent, danger...), spacing steps, radii, type scale,
motion durations. Dark is the default (today's look, section 6a); a
**light theme comes in TK2** next to it, and high contrast in TK9. They
are files, not code. How an app overrides the look for itself is
section 6b.

**The person's choices (K481, December 2026).** One settings domain,
`system` (`res/defaults/system.conf`, the person's changes in
`/config/system.conf`; read and checked by `user/include/system_prefs.h`),
holds what the whole system follows: the theme (dark, light, or
automatic by the hour), the accent (8 colours), the window scale
(100-200%), the text size (100/125/150%), reduce motion, the focus ring
after clicks too, the week's first day, the date format, the
temperature unit, and whether agents may ask for more (`[agents]
requests`, read from TK5). Settings has a page for each group
(Appearance, Accessibility, Region, AI and agents). The desktop reads
the file every 2 seconds, works out the automatic theme, and sends every
connected program `WM_EV_SETTINGS` with a 20-byte `struct
system_choices` when something changed (and once right after
`WM_EV_WELCOME`, so a first window is already drawn the person's way).
`kui_run` follows it while running: theme, accent, text size, scale (the
window is resized by `WM_SET_SIZE`), reduce motion and the focus ring;
an app that set its own `.theme` or `.scale` keeps them. Apps read the
rest with `kui_get_choices(ui)` (Calendar's week start and date format,
System Monitor's temperature unit). A width an app fixes in points at
100% text grows with the text size through `kui_text_grown()`
(`user/include/kui_textgrow.h`, K583): the width plus what its words
grew, exactly the fixed width at 100% (Task Manager's buttons and
columns, Music's buttons and sidebar, Calendar's view tabs, Kondensar's
columns; Photos' bars grow with their two lines). An app outside kui calls
`wm_system_choices()`, or `system_choices_load()` without a desktop.
Settings shows only what takes effect today; the rest is reserved in the
file's schema. Not yet following: the desktop's own panel and menus at
another scale or light (K482), and the apps not yet on kui (K483, TK7).

**Text:** the fonts in `/res/fonts`; UTF-8 everywhere in the API;
shaping and right-to-left later (HarfBuzz is in PLAN.md "Reusing
existing code") behind the same API; input methods later.

**Accessibility tree:** every element has a role, a name, a state and
actions. The toolkit keeps this tree and will expose it to a screen
reader through a system service later; building it from the start
costs little and is nearly impossible to add to apps afterwards.

**The meaning tree** (TK1, `kui_meaning`) is that tree as versioned
text, for screen readers, tests and AI agents alike (docs/AI.md 3.1:
honest machine-readable state):

```
kui-meaning 1 elements=6 width=400 height=300 scale=100 agents=on
group id=8c2c15e5a20f3ef7 at=0,0,400,300
  text id=1c02... name="Clicks: 3" at=16,16,80,24
  button id=77d1... name="Add one" state=focused actions=press,focus at=16,48,90,30
```

One line per element, indented by depth: role (group, scroll, text,
button, custom), id, name (quoted, escaped, at most 200 bytes: `\"` `\\`, controls and bytes that aren't UTF-8 as `\xNN`, bidirectional and invisible characters as `\uXXXX`, K778), state
(disabled, focused, hot, pressed), actions (press, focus), scroll
position, rectangle in pixels. Fields are only ever added at the end of
a line. What a line offers can be done with `kui_act(ui, id, action,
source, agent)`: a disabled element refuses (-EPERM), and the message it
sends says who acted, so an agent's click is never mistaken for the
person's.

**Agents in a window (TK8a).** The person keeps the hand (docs/AI.md
3.1), and kui enforces it in the window itself, before any app code
runs:

- Each window has an agent switch (`kui_set_agents`): on (the
  default), **paused** (every agent action refused with `-EAGAIN`, to
  try later) or **off** (`-EACCES`). The program and the desktop set
  it; no `kui_act*` call can.
- `KUI_PERSON_ONLY` (`person-only="true"` in a layout file) on an
  element or a container keeps agents off it and everything in it
  (`-EACCES`): a delete, a payment, a setting that widens what agents
  may do. A password box is the person's always.
- (1.1, from the Files review, 23 December 2026) An agent reaches only
  what the person could reach now (`-EACCES`, "the element is behind an
  open dialog or menu"): nothing behind an open dialog, nothing in the
  window behind an open menu, drop-down or flyout - only the pop-ups on
  top, as the pointer and keys reach them. Before, an agent could queue
  work behind a question (a paste) and have it run once the question
  closed, wherever the window was by then.
- `kui_refusal(ui)` gives the rule that refused the last `kui_act*` in
  words ("agents are paused in this window", "the element is for the
  person only", "the element is disabled", ...), so an agent can tell
  the person why instead of guessing.
- `kui_set_agent_watch` is told of every agent action, done or refused
  (the agent, the element, what it did, the result, the words; the
  length of a text typed, never the text): for the window's "an agent
  is acting" mark, the person's view of what agents did, and the action
  records.
- The meaning tree says it: `agents=on|paused|off` on its first line,
  `for=person` on each element agents can't act on.
- A task started while update handles an agent's message comes back as
  the agent's (`.source`, `.agent`), so its undo step says who; so do a
  timer started and a `kui_post` made there, and a post from such a
  task's work (audit 15).
- Undo keeps hands apart (audit 15): typing into one box is one step
  only while the same source and agent type; an agent's change to the
  box the person types in is a step of its own, and undone alone.
- A text message keeps its writer's text: a message of the person's
  still waiting when an agent writes the box gives the person's text,
  and the agent's gives the agent's (audit 15).

What comes with the AI layer, on top of this: the way an agent outside
the program reaches a window (through the desktop, its identity checked
by the kernel - docs/AGENTS.md), the desktop's pause and stop control,
and the watcher wired to the action records.

**The sample apps (TK8b).** `apps/contacts` (Contacts) is the whole
pattern in one real app, and `apps/c-template` the smallest one to copy;
both are built with the app SDK alone (docs/APPS-SDK.md "Apps in C on
Kovalen UI"). Contacts uses tasks for its file (read once, saved one
save at a time), a dialog, a list drawn only where it is seen, the
keyboard, and `KUI_PERSON_ONLY` on every way to delete; its self-test
runs the same on the build machine and on Kovalen, pictures included.

**Animation:** small and optional (state changes may fade or slide by
theme durations); never needed for correctness; off with "reduce
motion".

## 6a. The reference look: today's apps

The owner likes the look and feel of the apps as they are: **Task
Manager, Paint, System Monitor, Disks, Files, Notepad, Music,
Calculator, Calendar, Photos, Settings and Search** (the list amended
by the owner, December 2026). The toolkit keeps it; it does not invent
a new style.

**Conflicts are decided with the owner.** Where these apps differ from
each other (a colour, a spacing, a control's shape or behaviour), or
anything else about the look is open, the choice is not made alone:
the options are shown to the owner (side by side, as images where it
helps) and decided together, then written in the theme file.

- **Amended by the owner (16 December 2026): the default look is
  decided control by control** (docs/DEFAULT_LOOK.md). Today's apps
  disagreed on 25 points (TK1's survey), so instead of measuring one look
  from them, each control was drawn in today's look and an Argus-style
  look, and the owner chose; the result is the default template. The
  measuring below still gave the starting values and the conflicts.
- **The default theme is measured, not designed.** In TK1 the colours,
  spacing, radii, font sizes, row heights, hover and pressed states and
  focus rings are read out of these apps and `look.h` into the dark
  theme file. Where the apps differ from each other, the owner decides
  (above), and the choice is written down in the theme file's comments.
- **Golden images of today's apps are taken before any app moves.**
  Each app's self-test already renders its windows headless; those
  frames are kept as the reference.
- **An app moved to the toolkit must match its reference** (TK4, TK7):
  its windows are compared with the old frames, and every pixel
  difference is either zero or listed and accepted by the owner. Moving
  an app is not a redesign.
- The light theme (TK2) is the same design with light roles: same
  spacing, shapes and fonts, new colours.

## 6b. Styling: an app can give itself its own look

The defaults are the system look, but a developer may want an app that
looks different - its own colours, fonts, sizes, shapes. Everything
visual is a property that can be overridden, in four layers. Each layer
overrides the one before it:

1. **System theme**: the user's chosen theme (dark, light, high
   contrast). The defaults.
2. **App theme**: an app may ship a theme file in its `.kapp` that
   overrides any token - accent colour, window background, radii, the
   type scale, a font from the app's own files - for its own windows
   only. It can also add tokens of its own ("brand-green").
3. **Style classes**: a named set of properties ("big-call-to-action",
   "danger-outline") defined once in the app theme or in code and given
   to any element. Like CSS classes or WPF styles, without CSS's cascade puzzles:
   there are no selectors, an element lists the classes it has, and
   later classes win.
4. **Properties on one element**: set directly in the view, for example
   `KUI_STYLE(.background = KUI_COLOR(0x1e88e5), .radius = 12,
   .font = "Display", .font_size = 20)`.

**What can be styled**, for every element, documented per element:
colours (background, text, border, accent, icon), font family, size
and weight, padding, margins, minimum/maximum size, corner radius,
border width, shadow, opacity, background image, icon, and a separate
value for each **state** - normal, hover, pressed, focused, selected,
disabled, checked.

**Templates: replacing a control's look without code** (the idea the
owner likes in WPF). Every built-in control's look is itself a small
tree of elements - a button is a rounded box holding an icon and a
label - described in the same layout-file format as an app's windows.
An app can give any control a different **template**: a round button
with a glow, a slider drawn as a dial, a list row as a card. The
control's behaviour - clicking, dragging, keyboard use, focus,
accessibility - stays the toolkit's; only the tree it shows changes.
Templates are:
- made of the same elements and styles as everything else, so a
  designer can edit them visually, with no drawing code;
- given a **state**: the template names what changes on hover, press,
  focus, disable or check (WPF's triggers), and optional transitions
  between states use the theme's motion durations;
- placed in an app theme (for every button in the app), a style class
  or a single element.

**As built (TK2a, the owner chose templates as element trees):** a
template is a list of parts in tree order (`struct kui_part`: a row,
column, stack, grid, text, box or mark, with its properties, its setters
by state, and which of the control's style properties it takes). The
toolkit adds the parts under the control every frame; the control keeps
its behaviour, its place in the meaning tree and the focus ring. A
setter says "in these states, this property is this value" (background,
border, colour, radius, font, visible); it changes looks, never places.
A program styles with per-element setters, style classes
(`kui_class_add`) and its own templates (`kui_template_add`), all checked
when given. The built-in templates are in `user/kui/templates.c`.

This is why the built-in controls are themselves built from templates
from TK2 on: if the system's own controls use the mechanism, it is
complete and tested, not an add-on.

**Custom painters** remain for what a tree can't express: the app
draws the control itself with `gfx`, and the toolkit keeps its
behaviour. A cool-looking control stays a real control either way.

**Limits that protect the user** (and nothing else):
- The user's accessibility choices win over the app: high contrast,
  text scaling and "reduce motion" replace an app's colours, sizes and
  animations. An app can't hide the keyboard focus ring.
- System-owned surfaces - the file chooser, password fields, the root
  dialog, the secure screen - can't be restyled by an app (section 9):
  if any app could draw them, any app could fake them.
- An app's styles reach only its own windows, never another app's or
  the desktop.

## 6c. Ready for a designer: a Kovalen IDE later

The owner wants a development app later - like Visual Studio - in which
people build apps for Kovalen. The toolkit is shaped for it now, because
these are hard to add afterwards:

- **Every element describes itself.** A catalogue in the toolkit
  (`kui_catalog`) lists each element: its name, its properties with
  type, default, allowed range and whether it can change at run time,
  its events, its states and its accessibility role. The C headers,
  the documentation, the Lua/C# bindings and the designer's property
  panel are all generated from this one list, so they can't drift
  apart.
- **Layout files** (section 5): what the designer saves. Versioned,
  readable, diff-friendly text; loaded and checked by the toolkit like
  any other untrusted input (fuzzed).
- **Live preview**: the toolkit renders headless into a surface, so the
  designer shows a real preview of a layout, in any theme and at any
  scale, without running the app.
- **Inspector**: a running app can, when the developer allows it, show
  its element tree and each element's current properties and styles -
  like a web browser's developer tools. Off for installed apps unless
  the user turns it on.
- **Themes as editable files**: a designer can edit an app theme and
  see every window change at once.
- **Templates in the designer**: a developer opens a control's template,
  restyles or rebuilds it visually, and sees every use of it change -
  the freedom WPF gives, with the controls still doing their job.

The IDE itself is a later project (ROADMAP). The toolkit's part is the
catalogue, the layout files, the headless preview and the inspector:
steps TK3b and TK8.

**As built (TK3b).** The catalogue is `user/kui/catalog.c`
(`kui_catalog`, `kui_catalog_props`): every kind and every convenience
built from them (card, group, expander, tool bar ...), each with its
properties (type, range, default, bindable or not), variants, message,
states and meaning-tree role. `docs/KUI_CATALOG.md` is generated from it
(`make kui-catalog-doc`) and the host tests fail when the two differ, or
when the catalogue disagrees with the code (a kind's traits, its role,
the number of each enum's words). The C header stays written by hand;
the tests hold it to the catalogue. The Lua and C# bindings (TK6, TK10)
will be generated from it.

**Added for the designer (TK8a).** `kui_catalog_hints` gives each
property its section in a property panel (identity, content, value,
behaviour, layout, look, people and agents, template parts), the editor
that fits it (a number, a toggle, a length, a colour or token, a choice,
the program's message names, the templates, the classes, another
element ...), and three flags: **state** (the person changes it while the
app runs - checked, open, value, a text box's text: its message carries
the new value, the program keeps it), **derived** (left out, kui works it
out, and says from what: a name from the label, a look from the template)
and **data** (the program's at run time - a list's count, a share's size:
a designer previews a sample). Nothing a file gives is read-only; what
kui alone decides (rectangles, states, the focus) is not a property, and
an inspector reads it from `kui_meaning` and `kui_rect_of`.
`kui_catalog_messages` lists every message each element sends - its
`KUI_WHAT_`, what makes it happen, and what `.value`, `.text`, `.last`
and `.x`/`.y` carry - and KUI_CATALOG.md shows them. The host tests check
the lists against each other and press every input element a file can
hold alone, checking that what it sends is listed (it found four old
one-line descriptions that were wrong: a tab and a nav send 1, a menu
title 1 or 0, a header the direction).

**As built (TK8c): the preview and the inspector.**
`kui_layout_preview` draws a layout file headless, in a theme, at a
scale, into a surface of any size, **without running the app's code**:
there is no app - bound values come from the designer's samples (or stay
the file's own, and their names are reported as missing), messages go
nowhere, and every `<slot>` is drawn as a placeholder reading
"slot NAME". The file is installed into the preview's own ui, so one
file can be previewed any number of times. The host tests check that the
counter's file previewed with the C counter's values draws exactly the C
counter's pixels, and the layout fuzzer previews every file it takes.
`build/host/kui-preview FILE.xml OUT.bmp [--light] [--scale N]
[--size WxH] [--set NAME=VALUE]...` (`make kui-preview`) is the
designer's preview on the build machine until the IDE has its own.

`kui_inspect(ui, id)` gives one element of the last frame as versioned
text ("kui-inspect 1": the element, its id, rectangle, focus, classes,
then each property the catalogue gives it, written as a layout file
writes it, and its message number). It is **off** unless
`kui_set_inspect` turns it on - the program's switch, which no
`kui_act*` call can reach - and a password box's text is "(hidden)".
Not yet: the person's own switch for installed apps and the way for an
IDE to read another program's window (through the desktop, like the
agent transport): K530.

Layout files are XML, as the owner chose (XAML's way; the other options
were a block format and an indented one):

```xml
<?xml version="1.0" encoding="UTF-8"?>
<kui-layout version="1">
  <column key="counter" width="*" height="*" pad="24" gap="16" align-x="center" align-y="center">
    <text key="count" font="display">{count}</text>
    <row key="buttons" gap="8">
      <button key="add" variant="primary" msg="add">Add one</button>
      <button key="reset" disabled="{nothing}" msg="reset">Reset</button>
    </row>
  </column>
</kui-layout>
```

Attributes are the catalogue's properties. Sizes follow WPF: `auto`,
`*`, `2*`, points, or a size token. Colours are `#AARRGGBB` or tokens.
`{name}` binds a value to the program's state each frame. Messages are
names the program maps to its numbers. Anything that needs the
program's data (a list's rows, a picture, a painter) goes in a
`<slot key="...">` that the program fills with code. A file also holds
style classes (`<class>` with `<set when="hot" background="..."/>`) and
templates in text form: `<template>` holds a tree of parts with their
setters, the same parts as `struct kui_part`. Every built-in template
can be saved this way (`kui_template_save`), so a designer starts from
the real one. The host tests check that each built-in template survives
being saved and loaded, field for field.

`kui_layout_load` checks the whole file before any of it is used. It
reads only a strict part of XML: UTF-8, no DTD, no entities but the five
and `&#N;`, no CDATA, no namespaces. Every refusal gives the line and
the reason. `kui_layout_save` writes the one canonical form, and saving
a loaded file gives the same bytes back. `kui_layout_install` gives a
ui the file's classes and templates. `kui_layout_view` describes the
view into a frame, as a C view would. The counter's file draws exactly
the pixels of its C view (checked at 100% and 150%), and `kuicounter
--layout` runs it in a window. A parser of our own instead of expat:
xml.c says why.

## 6d. The remaining apps, on paper (TK8a)

Before API 1.0 is frozen, every app not yet on kui was checked against
it on paper (22 December 2026): what it draws today (its `look_*` calls)
and what it asks of the window system (its `wm_*` calls), against what
kui has. Freezing means only additions afterwards, so the question that
matters before the freeze is whether any app needs an *existing* call
changed. **None does**: every gap below is an addition (new calls, or new
fields at the end of a struct that has a `size`).

**The controls are all there.** Between them the apps draw buttons,
switches, check boxes, sliders, text fields, tabs, nav items, cards,
menus and menu bars, in-window dialogs, badges, separators, flyouts,
scroll bars and focus rings - each has a kui element with the decided
look (DEFAULT_LOOK.md). Tables (Task Manager, System Monitor) are a list
of rows with sortable headers and splitters; icon views (Files) a list
with `variant="tiles"`; graphs (System Monitor, Task Manager), the
canvas (Paint) and the terminal's character grid are custom elements
with painters (`track` for the pointer, `keys_msg` for keys).

| App | Lines | On kui it needs, beyond what is there |
|---|---|---|
| Settings | 14,400 | nothing new: nav, cards, switches, sliders, fields, swatches; `wm_lock_screen`, `wm_ask_root` and `wm_notify` are window-free calls it keeps |
| Search | 5,600 | **two windows** (the search and its options); a **tray icon and its menu**; **bringing its window to the front** |
| Task Manager | 10,000 | nothing new in kui (`wm_list_windows`, `wm_window_control` act on other windows) |
| System Monitor | 11,400 | nothing new: cards, graphs as painters, scrolling |
| Music | 12,200 | a **tray icon**; **its title changed** while it runs (the song) |
| Photos | (imgview) | **its title changed**; frames paced by the screen for its zoom (`wm_window_animate`, read here first as an "opening animation": the old Photos had none; 1.2's `kui_frames` paces the zoom again since TK7's end) |
| Files | 10,600 | **drag and drop** of files out of the window and into it (`wm_drag_start`, `wm_drag_answer`); renaming in place (a field in an item); its title |
| Notepad | 9,400 | **a document bigger than a text box holds**: kui's text controls keep at most 256 KiB, given by the program each frame; Notepad edits up to 1 GiB with its own model and 64 MiB of undo, wrapping, find and replace; its title |
| Paint | 9,800 | moved (23 December 2026): the canvas a custom element with `track`, raw keys and damaged rectangles (it scrolls itself); the ribbon on app templates; the chooser and drops through kui. Found: a templated segment kept kui's hairline (K572, fixed 25 December 2026: a template owns it); right- and middle-button drags came as kui 1.3; its scroll bars are kui 1.4's (`kui_scrollbar`) |
| Terminal | 4,700 | **waking on its own handles** (the shell's output: `wm_wait_event_any` with extra handles); its title; its grid as a painter with keys; its scroll bar is kui 1.4's (`kui_scrollbar`) |
| Kondensar | 1,400 | its title |
| Keep your files (keepfiles) | 740 | moved (23 December 2026, TK7's end): reference pictures of its ten screens first, then kui; the window KUI_PERSON_ONLY, root's password in kui's system password box, the recovery key drawn by a painter (in no meaning tree) |
| The desktop's dialogs | - | moved (23 December 2026): each dialog a headless kui app painted into the window's own surface (dialogs.c); the rename field on the wallpaper is still look_edit (K568) |

**Built in 1.1 (23 December 2026, TK7):** additions 1, 3, 5, 7's
bringing to the front and 8, plus the summon message. They are
`kui_set_title` / `kui_app_title`, `kui_bring_to_front`, `kui_watch` /
`kui_unwatch` (one message per watch, `KUI_WHAT_READY`, so a handle
that stays readable never spins the loop), `kui_tray_set` /
`kui_tray_menu` / `kui_tray_remove` (`KUI_WHAT_TRAY`,
`KUI_WHAT_TRAY_MENU`), `kui_app_def.summon_msg` (`KUI_WHAT_SUMMON`;
without it kui_run brings the window to the front itself) and
`kui_props.cursor`, an element's pointer shape. The app keeps each ask
and kui_run carries it out on its next turn, so a self-test checks them
headless (`kui_app_title`, `kui_app_watching`, `kui_app_tray`). None of
them is an element, so no agent action reaches them: only the
program's own code. `cursor` is in layout files, the catalogue and
the Lua binding too (K532: the 64th property). For Terminal, a custom
element can name the parts of it that changed (`kui_props.changed`,
pixels from its top-left; at most `KUI_CHANGED_MAX` a frame): when
nothing but its painter's version changed, kui damages only those parts
and calls the painter with each as the clip, so a line of output
redraws one row, not the whole text area. A program-only pointer, like
`painter`: not in layout files. And a focusable custom element can take
the keyboard raw (`KUI_RAW_KEYS`, the owner's choice, 23 December 2026):
while it has the keys and no menu or dialog does, kui_run hands every
platform key event to update untouched (`KUI_WHAT_RAW_KEY`,
`kui_msg.raw`; `kui_app_raw_key` for a self-test) - no Tab focus moves,
access keys, shortcuts or undo; the program offers its own keys out.
Only the person's keys: agents still act through kui_act. Such an
element draws no focus ring (its own cursor shows the focus), and
`kui_key_of_event` reads a raw event as kui would (the key, the
character, the modifiers; with Ctrl or Alt held also the digits, `=`,
`+`, `-` and `,`, for shortcuts like Ctrl+= ), so the program's own
shortcuts match kui's. Pointer
messages of a `KUI_TRACK` element carry the modifiers held
(`kui_msg.modifiers`: Terminal's Shift+click), the middle button on an
element with a message sends `KUI_WHAT_MIDDLE` (a tab closes so), and
`KUI_MARK_PLUS` draws a new tab's "+". A custom element with
`KUI_TELL_SIZE` hears its laid-out size (`KUI_WHAT_SIZE`, .value width
and .last height in pixels) when it is new or changes; kui_app_frame
takes that message at once and describes the frame again, so Terminal's
grid fits before anything is drawn. Opt-in, because 1.0 apps use a
custom element with a message as a button (Disks' close). For Music:
a list (one at a time) with `KUI_ARROWS_OUT` leaves the plain arrow
keys and Space to the program's `keys_msg` (its arrows seek and set the
volume, Space plays and pauses, as before kui); PgUp, PgDn, Home, End,
Enter, Shift+arrows and the pointer still work the list, and the flag
is dropped on any other element. Program-only: not in layout files. A
tiles list keeps its `.gap` across as well as down (Music's album
tiles stand 18 points apart; no 1.0 app set a gap on tiles), and a nav
item keeps its `.detail` for a template's DETAIL part (the queue's
length beside Music's Queue). For Files: a list with
`KUI_DRAG_ITEMS` (bit 11) drags its items - one pressed and moved 6
points with the button held sends `KUI_WHAT_DRAG` (.value the item, .x
.y where the press was, .modifiers at the press) and the press ends
there, so its release chooses nothing - and its empty room takes the
pointer: a click sends `KUI_WHAT_PRESS` with .value -1 (the list takes
the keys: Files clears its selection), a right-click `KUI_WHAT_MENU`
with .value -1 (the folder's own menu). The person's pointer only:
`kui_act` never drags. Program-only: not in layout files. Kovalen's
`kui_accept_drops`, `kui_drag_start` and `kui_drag_answer` (inside
`kui_run`, like `kui_choose`) carry the desktop's drag and drop: files
dragged over the main window come as `KUI_WHAT_DROP` (.last the phase
ENTER, OVER, LEAVE, DROP or DONE; .raw the desktop's `wm_drag_info`,
during the update only), the app answers ENTER and OVER with what a drop
would do, and a list's `KUI_WHAT_DRAG` starts a drag out with
`kui_drag_start`. An app that never asked has every drag refused at
once (before, the runner left them unanswered). `kui_text_select`
chooses part of a field's text, also for a field described in this
frame and not yet drawn (Files' rename box chooses the name without its
extension, as Windows does). `kui_focus_soon` gives an element the
keyboard now, or at the end of the first frame that has it (Ctrl+L asks
for Files' path box, which the next view describes), never past a menu
or a box that has the keyboard; `kui_list_reveal` brings a list's item
into sight at the end of the next frame (a folder read again keeps its
chosen item in view), and `kui_app_frame` describes that frame once more
so the items that came into sight are drawn at once. The mouse's side buttons come as keys,
`KUI_KEY_BACK` and `KUI_KEY_FORWARD` (Files goes back and forward with
them, as Explorer does). **Several
windows (addition 2; the owner chose it over making Search's settings a
dialog, 23 December 2026):** `kui_window_open` gives an app up to
`KUI_WINDOWS_MAX` (4) windows besides its main one, each with its own
elements and view, all from the app's one state and with its one
update, timers, tasks and undo (Ctrl+Z in any window). A message from
window n's elements says `.window = n`; numbers are never given twice
while the app runs; every update describes every window again. A window
closed from inside an update keeps its memory until the next tick, so
the message being handled stays good. The main window can be hidden
(`kui_app_show`) for an app that lives in the tray, and the person's
minimize comes as `kui_app_def.minimize_msg` (`KUI_WHAT_MINIMIZE`).
kui_run makes the desktop's windows match each turn and sends each
event to its own window; headless, `kui_window_frame` and
`kui_window_event` drive a window as kui_app_frame and kui_app_event do
the main one. Raw keys stay the main window's. For Search too: a list
item chosen by `kui_act_value` (the program's or an agent's) comes into
sight as the keys bring one; a double-click on a splitter sends
`KUI_WHAT_ACTIVATE` (fit the column); a text control's message sent by
a key carries its modifiers (Ctrl+Enter); and Ctrl+C or Ctrl+X in a
text box with nothing chosen, or with Shift, is left to the program
(Search copies the chosen file's path). For Settings: `kui_ask_root`
asks the system's root dialog for one of its root jobs (install or
uninstall an app, create or delete an account; wm/protocol.h "ROOT
WORK"), the person types root's password on the kernel's secure screen
(K1400), never in the app's window or any window, and the answer comes as the message with `KUI_WHAT_CHOSEN`,
`.x` `WM_CHOOSE_ROOT`, `.last` the request and `.value` the status alone;
`kui_reveal` scrolls the scroll areas around an element of the last
frame until it is in sight, the keyboard left where it was (a search
result's row). For Task Manager: a control
with a message and `KUI_ASKS_MENU` asks for a menu about itself as a
list's item does (`KUI_WHAT_MENU`, .value its .value, .x and .y in the
window) - by a right-click, the Menu key or Shift+F10 while it has the
keys, or `kui_act` MENU - so a right-click on a table's header opens the
column chooser; a container with a message and the flag asks too, for a
right-click on anything inside it that isn't a control itself (Files'
empty-folder column, K1077); and Insert is a key (`KUI_KEY_INSERT`, a shortcut too:
"add a startup app"). Opt-in and new: no 1.0 app's element asks. For
Notepad (its editor is a custom element with `KUI_RAW_KEYS`, `KUI_TRACK`
and `KUI_TELL_SIZE`, drawn by Notepad's own view; addition 6 stays the
owner's to design): `kui_text_select` puts a text control's selection
(the find bar and a prompt open with their text all selected, so typing
replaces it, as before kui); a `KUI_TRACK` element's wheel message
carries the wheel's own modifiers (it carried the last press's: Ctrl
zooms, Shift scrolls sideways), and a sideways wheel comes as
`KUI_EV_WHEEL` with `.button` `KUI_WHEEL_SIDEWAYS` (kui_run sends the
platform's `hwheel` so; `.last` of the message says it; kui's own boxes
scroll up and down only and leave it). Only an element that asks with
the flag `KUI_SIDEWAYS_WHEEL` (bit 12; Files' flag is bit 11) hears a
sideways wheel - a 1.0 program's tracked element (Terminal, Music's
volume, Calendar's months) never reads `.last`, so a sideways swipe must
not reach it as an up-and-down wheel; `KUI_EV_WHEEL`'s `.button` meant
nothing in 1.0, so `KUI_WHEEL_SIDEWAYS` is 0x100, not a button's number;
and Left or Right in a menu that
hangs from a menu bar's title presses the neighbouring title, so the
next menu opens in its place (a submenu's Right and Left are as
before). `kui_text_select` (one function since Files and Notepad met):
-EINVAL without a ui or id, -ENOSYS for an element of the last frame
that has no text; otherwise done at once when the control is drawn and
its text is in, or kept for the next `kui_end`; a range widens to whole
letters and keeps its direction, a bare caret inside a letter goes back
to its start. **Kovalen Look** (K570, no API: the runner and the
desktop do it, wm/protocol.h "KOVALEN LOOK"): every kui app's menu bar
(its `KUI_MENU_TITLE` row) is published to the desktop after each
paint; while the panel shows it, the row takes no room, a title the
panel clicks is pressed as the person's (the app's own handler opens
its menu, as for a click) and that menu hangs at the panel's x and
top. Only the window's first menu bar goes to the panel (owner, 23
December 2026): a large app's second or third bar (a pane's, a
document's) stays in the window as it is, keeps its room and opens its
menus under its own titles. An app with no menu bar merges too (owner, 23 December 2026): its title bar goes, its name and window buttons are in the panel, and the clock stays in the centre, as there are no titles to make room for. Keys, shortcuts, submenus and kui_act are unchanged. Drag and drop (4)
and more windows (2) came in 1.1 as well. Still to come: 6, the document
element (the owner's "later": K575). 7's opening animation was never
there: Photos before its move had none (it paced its zoom by the
screen, which it does again with 1.2's `kui_frames`).

**Built in 1.2 (23 December 2026, for the Video Player):** frames paced
by the screen and full screen. `kui_frames(app, msg)` asks for a
message before every frame the desktop composes (`KUI_WHAT_FRAME`,
source PROGRAM, `.value` the monotonic nanoseconds at which the frame
drawn now reaches the screen; 0 stops them; kui_run asks the desktop
with `wm_window_animate`, and a desktop that refuses sends none, so a
program keeps its own timer as the fallback, as the player's 40 ms tick
does; a hidden or minimized window gets no frames either).
`kui_full_screen(app, on)` asks for the whole screen; a desktop that
refuses takes the ask back, so `kui_app_full_screen` always says what
is so. `KUI_CURSOR_NONE` hides the pointer over an element (a film
playing). Each is the program's own call - not an element, so no agent
reaches it - and a self-test reads them back headless (`kui_app_frames`,
`kui_app_full_screen`). `kui_version_minor()` is 2.

**Built in 1.3 (23 December 2026, for Paint; the owner's decision):**
every mouse button on a drawing area. A `KUI_TRACK` custom element that
also sets `KUI_ALL_BUTTONS` gets the right and middle buttons as it gets
the left: `KUI_WHAT_DOWN`, `_DRAG` and `_UP`, with the new
`kui_msg.button` saying which (1 left, 2 middle, 3 right; it is set for
the left too, flag or not, and 0 on every other message) and
`.modifiers` the press's. The first button down owns the drag: another
pressed or let go while it is held sends nothing, and the window losing
the keys ends it with an UP (`.value` 0). A right press and release
within 6 points still asks for the element's menu (`KUI_WHAT_MENU`, in
the window), after the UP instead of at the press, so a program that
used the right button can let that menu pass; the Menu key, Shift+F10
and agents ask as before. The middle button's messages replace
`KUI_WHAT_MIDDLE` on such an element. Without the flag nothing changes,
and the flag means nothing without `KUI_TRACK`. Paint's canvas uses it:
a right-drag draws in colour 2, a middle-drag pans. Host checks in
kui_core_test.c (`test_all_buttons`: each button's press, drag and
release, a second button ignored, the right-click's menu after a click
and none after a drag, the focus lost mid-drag, and 1.1's behaviour
without the flag); the tree fuzzer now sets 1.1-1.3's flags too.
`kui_version_minor()` is 3.

**Built in 1.4 (23 December 2026, TK7: Paint and Terminal):** a scroll
bar for a custom element that scrolls itself. Paint's canvas and
Terminal's scroll back move their own pixels, so kui's scroll containers
can't hold them; they drew look's bar by hand. `struct kui_scrollbar`
(a leading `size`, so it may grow) says where the bar is in the
element (`rect`, pixels; `KUI_SCROLLBAR_ROOM`, 12 points, is the room
for one), which way (`across`) and the numbers in the program's own
units (`total`, `visible`, `position`, `page`: pixels for Paint, lines
for Terminal); `hot`, `dragging` and `grab` are kui's. Five calls work
on it: `kui_scrollbar_paint` draws it, `kui_scrollbar_pointer` takes the
element's `KUI_TRACK` messages (near or not, a press on the track pages,
the thumb dragged, the left button only) and says what it did
(`KUI_SCROLLBAR_USED`, `_MOVED`, `_REDRAW`), and `kui_scrollbar_thumb`,
`_hit` and `_position_at` give the arithmetic. At rest it is exactly the
bar kui's own scroll containers draw (the same function places the
thumb; a host check compares the pixels at 100% and 150%); with the
pointer near it is DEFAULT_LOOK's batch 2 B, which the containers don't
show yet: the 6-point pill on a faint track, brighter on the thumb and
brighter again dragged. Numbers up to 2^63 are safe (wild ones are
clamped, a wrong `size` does nothing), and nothing is drawn outside
`rect`. A helper, not an element: the bar is part of the custom
element's pixels and its meaning tree entry (agents scroll by the
element's own actions). Host checks in kui_core_test.c
(`test_scrollbar`); the tree fuzzer paints bars with wild numbers in
custom elements and gives every message to one. `kui_version_minor()`
is 4.

**Built in 1.5 (23 December 2026, TK9; the owner's choice of theme):**
high contrast. One theme, "High contrast black" (res/themes/
high-contrast.theme, built in as `kui_theme_builtin_high_contrast()`;
its colours and their WCAG ratios are in docs/DEFAULT_LOOK.md): a black
ground, white text, cyan #1AEBFF for what is chosen with black text on
it, a yellow #FFFF00 focus ring and links, green #3FF23F for what is
disabled, solid white edges, no shadows and no see-through fills. A
theme file says it is one with the new key `contrast = high` (or
`normal`, the default; given once); `struct kui_theme` grew a `flags`
field at its end (`KUI_THEME_HIGH_CONTRAST`; the struct's size was never
frozen, its arrays grow) and `kui_theme_is_high_contrast(t)` reads it.
The person turns it on in Settings > Accessibility (`[accessibility]
high_contrast` in the `system` domain, sent in `system_choices`' first
reserved byte), and kui takes it as `kui_choices.high_contrast`, a new
field at the struct's end: 1.0's 36-byte struct is still taken, as
"off". While it is on:

- **It wins.** kui draws with High contrast black's colours whatever
  the dark or light choice, the accent and the app's own theme say:
  `kui_set_choices` switches them in at once, and any theme set while it
  is on (`kui_set_theme`, even an app's own one that says `contrast =
  high`) keeps only its sizes, fonts and motion; when it goes off the
  program's last theme is back. `kui_get_theme` gives what is drawn.
  Text size and reduced motion still apply.
- **Forced colours.** An app's literal colours (`KUI_ARGB`, in props,
  classes, templates' part setters) give way to the role's token: text
  to `TEXT`, an edge to `CARD_BORDER`, a face to `WINDOW` (or
  `ROW_SELECTED` when checked); clear stays clear. Tokens resolve in the
  theme, so what a program named by meaning stays what it means. A
  control whose face gave way gets an edge, so it still reads as a
  control. A disabled control has no face, a green edge and green text.
  Text and marks are checked against the ground they are drawn on (the
  element's and its containers' faces, layers on the dialog or flyout
  colour): when they would fall under 7:1 (text) or 3:1 (marks) they
  take `TEXT` or `ON_ACCENT`, whichever reads better; chosen text in a
  text box is redrawn in black on cyan. Images are not recoloured.
  `KUI_CONTENT_COLORS` (new flag, bit 14) marks an element whose colours
  are its content - a colour swatch, a chart's own series - and keeps
  them (`content-colors="true"` in a layout file and `content_colors =
  true` in Lua: the catalogue's 65th property, past 1.0's 64-bit
  `kui_cat_element.props`, so read with `kui_catalog_has`; it goes with
  every element that has a colour property, not a template's parts); colour swatches and
  shares are exempt without it (a share's colour is its legend: Disks'
  partitions). In a text box the caret on the selection is black too.
- **The focus ring always shows**, after a click too (as
  `focus_always`), and on elements whose template said `NO_RING` (a
  list item, a tab): the ring is how a person who can't tell faces apart
  finds the focus.
- `kui_high_contrast(ui)` says it is on, for a custom painter that draws
  its own colours (it should then draw with the theme's tokens and solid
  edges, no shadows). The meaning tree's first line ends in
  ` contrast=high` while the person has it on (not for an app's own
  high-contrast theme: that is its look, not the person's setting), so
  an agent sees it too; an agent cannot turn it on
  or off (the High contrast switch is person-only, docs/AI.md 3.1).
  The apps' custom painters that do (K582): Terminal's grid (the ground
  WINDOW, text and cursor TEXT, the selection TEXT_SELECTION with
  ON_ACCENT letters, find marks HOVER and FOCUS_RING; the 16 ANSI colours
  are content and stay), System Monitor's history graphs (edge
  CARD_BORDER, no see-through band or fill; the series colours stay) and
  Paint's workspace (ground WINDOW, page edge CARD_BORDER) and
  Calendar's all-day chips (the window's ground, an edge and a dot in the
  event's colour, TEXT: 21:1; owner's choice, 25 December 2026).

Every system surface follows, as they are kui windows: the file
chooser, the root dialog, password fields, the desktop's dialogs, and
the desktop's own colours (shelllook.c, through `kui_app_follow`).
`KUI_FLAGS_KNOWN` grew to bit 14. Host checks in kui_core_test.c
(`test_high_contrast`, `test_contrast_goldens`: the sample and the
controls, widgets, text, lists, shell and chooser scenes at 100% and
the sample at 150%) and kui_test.c (the file equals the built-in theme;
every text pair at least 7:1, every edge, mark and focus ring at least
3:1; the resource colours distinct; the key refused when wrong); the
tree fuzzer turns high contrast on and off between frames.
`kui_version_minor()` is 5.

**Built in 1.6 (24 December 2026, from the owner's Legion report on
Music's scrolling):** scroll containers whose bars work, and a tracked
element that lets the wheel pass.

- **A scroll container's bar is a real bar.** Until 1.6 kui only drew
  it: it could not be dragged, a click on its track did nothing and it
  never lit up. Now `core.c` drives it with 1.4's `kui_scrollbar`
  (`kui__container_bar`: the right `KUI_SCROLLBAR_ROOM` strip of the
  container, the content's height, what is in sight, the scroll
  position): the pointer near it shows the faint track and the wider
  pill, the thumb drags (the content follows, and the drag chooses
  nothing under it), a click on the track pages, and the near and
  dragged faces are those of 1.4. At rest it draws exactly as before
  (paint.c draws it with `kui_scrollbar_paint` now), so no picture
  changed. A modal dialog keeps the bar under it out of reach, a
  disabled container's bar does nothing, and when nothing scrolls the
  strip belongs to the content again.
- **`KUI_WHEEL_PASSES`** (bit 15): a `KUI_TRACK` element got every
  wheel turn over it, so a tracked element covering a list's row or tile
  (Music's drag grip on a queue row) stopped the list scrolling there.
  With the flag the wheel goes on to the scroll container around it; the
  element still gets its presses, drags and keys. `KUI_FLAGS_KNOWN` grew
  to bit 15. In the catalogue since 1.7 (`wheel-passes`, below).
- **A list described again when it falls short.** `kui_list_open`
  works out the rows in sight from the last frame's size; after a
  resize, a scale change or wider tiles (more columns) the rows described
  could stop short of the bottom of the view, which stayed blank until
  the next scroll. `kui_end` now notices (`lists_short`) and
  `kui_app_frame` describes the frame once more, as it does when an
  element is first revealed.
- **The meaning tree says how far a list is scrolled**: a list's line
  ends in ` scroll=Y/MAX` (points; `0/0` when nothing scrolls), added at
  the end of the line as the tree's rules ask, so an agent knows whether
  the last item is in sight.
Host checks in kui_core_test.c (`test_container_bar`: the near face and
its partial repaint, the thumb dragged to the end with nothing chosen,
the last tile in sight, the track paging back, a click left of the bar
reaching the tile, a wider list described again, no bar when nothing
scrolls, a modal dialog over it, the wheel passing and not passing).
Music's self-test scrolls every view to its end at 100% and 150% by the
wheel, the bar and the End key. `kui_version_minor()` is 6.

**Built in 1.7 (25 December 2026, a debt pass):** additions an agent and
a designer need; nothing a 1.6 program uses changed.

- **`wheel-passes` in the catalogue** (K683). `KUI_WHEEL_PASSES` is the
  66th property, on every element that takes `track` (today the custom
  element): the inspector (`kui_inspect`) and a designer's catalogue show
  it, and the day a layout file or a Lua script can make a tracked
  element it reads and writes `wheel-passes="true"` (`wheel_passes =
  true` in Lua) with nothing more to add. Until then a file or a script
  is refused it by name, as it is refused `track` (`<box> has no
  property "wheel-passes"`).
- **An agent sets a spin box by value** (K566, 25 December 2026).
  `kui_act_value` takes a `KUI_SPINBOX` with a `.msg` as if the value
  were typed and Enter pressed: clamped to `.min`-`.max` (a time picker
  without a range to 00:00-23:59, in minutes) and, as typed text,
  not moved onto `.step` (the step is the arrows' and chevrons'); the
  message carries the caller's source and agent, the box shows it at
  once, and the refusals are a slider's (disabled `-EPERM`, no `.msg`
  `-ENOSYS`, person-only and the agent rules, past 32 bits `-ERANGE`,
  a full queue `-ENOSPC`). The meaning tree says `actions=set,step` for
  a spin box (it said `step` before; "set" is kui_act_value) and, as
  before, `value=V/MIN-MAX`. System Monitor's amber band is set this
  way in its self-test.
- **A templated segment owns its edges** (K572, 25 December 2026). The
  hairline kui draws between two unchosen segments (DEFAULT_LOOK batch
  5) belongs to the built-in look: when either segment of the pair is
  drawn by the program's own template (`.template_id`, `template=` in a
  file), kui draws none there and the template decides. Built-in
  segments draw exactly as before, so no picture changed.

Host checks in kui_core_test.c (`test_spin_box_value`, the sample's
spin box set by an agent, `test_segment_template_owns_hairline`),
kui_layout_test.c (`test_wheel_passes`) and kuilua_test.c. System
Monitor's self-test sets its amber band through `kui_act_value`.
`kui_version_minor()` is 7.

**Built in 1.8 (25 December 2026, for the Virtual Keyboard; docs/
VKEYBOARD.md):** what an on-screen keyboard needs, and nothing an agent
can reach.

- **`kui_keyboard_window(app, msg)`** (in setup): the main window opens
  with `WM_FLAG_NO_FOCUS` - a click on it never takes the keys from the
  window the person types into - and `update` gets `msg` with
  `KUI_WHAT_KEY_TARGET` (32) each time the desktop says where keys go or
  why they don't (`.raw` a `struct wm_keys_info`, `.value` its reason).
- **`kui_key_send(app, key, action)`**: one key (abi/input.h's code,
  action 1 press, 0 release, 2 repeat), queued (`KUI_KEYS_QUEUED`, 64;
  -EAGAIN past that) and sent on kui_run's next turn in order; -EPERM
  without `kui_keyboard_window`. Whether it is typed is the desktop's
  decision (wm/protocol.h "THE ON-SCREEN KEYBOARD").
- **`kui_dock(app, points)`**: keep the bottom of the screen for the main
  window (0: float again); **`kui_resize(app, w, h)`**: ask for a new
  size of the main window in points (the Virtual Keyboard grows when its
  number pad is shown).
- Headless, nothing is sent: `kui_app_keys_take`, `kui_app_dock` and
  `kui_app_resize_asked` hand a self-test what was asked.

None of these is an element: an agent's action can't reach them, only
the program's own code; the Virtual Keyboard makes every key
`KUI_PERSON_ONLY` and sends a key only for the person's own pointer
(`KUI_SOURCE_PERSON`). Host checks in kui_core_test.c
(`test_keyboard_asks`: refused without the keyboard window, bad keys,
the ring full and handed over in order, the dock and a size read back);
the 1.0 record still holds. `kui_version_minor()` is 8.

**Built in 1.9 (25 December 2026, for the Magnifier; docs/MAGNIFIER.md):**

- **`kui_magnifier(app, msg)`** (in setup): `update` gets `msg` with
  `KUI_WHAT_MAGNIFIER` (33) each time the desktop says what the lens
  shows or why not (`.raw` a `struct wm_magnifier_info`, `.value` its
  reason) - the answer to each ask, and Super+Esc taking it away.
- **`kui_magnify(app, on, width, height, zoom_pct)`**: the lens on or
  off with a view of width x height pixels (100-1200 x 60-900) at
  100-3200 percent; sent on kui_run's next turn, only when it changed
  or the desktop answered since the last ask (it may have taken the
  lens away by itself - Super+Esc, a refusal, the lock - so "on" again
  must go out; audit 17 F1); -EINVAL out of range, -EPERM without
  `kui_magnifier`. The desktop
  draws the lens and listens only to the system's Magnifier.
- Headless, nothing is sent: `kui_app_magnify_asked` hands a self-test
  what was asked and its serial.

Also in 1.9, for Snip (docs/SNIP.md):

- **`kui_snipper(app, msg)`** (in setup): `update` gets `msg` with
  `KUI_WHAT_SNIP` (34) for each snip's answer (`.raw` a `struct
  wm_snip_info`: the result, the size and, when taken, the pixels -
  valid only during update; `.value` the result). `.raw` NULL with a
  negative `.value`: the ask couldn't be sent to the desktop at all
  (that error; audit 17 L3) - no answer will come for it.
- **`kui_snip(app, mode, delay_s)`**: ask the desktop to let the person
  snip (`KUI_SNIP_RECTANGLE`, `_WINDOW`, `_SCREEN`; 0-10 s); sent on
  kui_run's next turn; -EINVAL, -EPERM without `kui_snipper`. The
  desktop takes the picture only from the person's own drag or click,
  and listens only to the system's Snip. Headless:
  `kui_app_snip_asked`.

Neither is an element: only the program's own code reaches them.

1.10 (25 December 2026, for the Run box's recent commands):
**`KUI_MARK_CLOCK`** (16), a clock face, "clock" in the catalogue.
`kui_version_minor()` is 10.

1.11 (25 December 2026, for the redesigned right-click menus): 23 line
icons - `KUI_MARK_CUT`, `_COPY`, `_PASTE`, `_RENAME`, `_TRASH`, `_OPEN`,
`_LIST`, `_ARCHIVE`, `_PATH`, `_PROPERTIES`, `_SHORTCUT`, `_DESKTOP`,
`_STAR`, `_GRID`, `_SORT`, `_REFRESH`, `_UNDO`, `_NEW`, `_APPS`, `_GEAR`,
`_TERMINAL`, `_FOLDER`, `_FILE` (named the same in the catalogue), drawn at
a fixed 14 pt at any size; a menu item's `.mark` shows in its leading
column (the menu-check slot); **`kui_mark_draw(surface, box, mark, color,
scale)`** draws one outside kui (the desktop's own menus). Additions only;
`kui_version_minor()` is 11.

1.12 (29 December 2026, for the desktop's copy box and the Run box):
**`KUI_FIELD_BARE`** (2), a text box with no face, edge or lines at rest,
hovered or focused - only its text, placeholder, caret and selection on
its parent's ground; a click anywhere in it focuses it, and its name and
text are in the meaning tree as any field's. It has no ring of its own,
but high contrast rings it while focused (TK9: the focus ring always
shows). "bare" in the catalogue, the template "field-bare". The Run box's
field uses it (owner: "the textbox is like not there, but it really
is"). **`KUI_MARK_TRANSFERS`** (40), the panel's Transfers glyph (two
arrows, one each way), "transfers" in the catalogue; the copy box's
Transfers button shows it. Additions only; `kui_version_minor()` is 12.

1.13 (30 December 2026, K786, the Virtual Keyboard moved by its body):
**`kui_begin_move(app, window)`**: from the update of the person's
left-button press or drag (`.button` 1, DOWN or DRAG) on an element of
that window, the window follows the pointer as if its title bar had
been grabbed, until the button is let go (`WM_MOVE_START`, 41, in
wm/protocol.h "MOVING BY THE BODY"). The element gets the release at
once and none of the move. -EPERM from anything else: an agent's or a
program's own message, the right button, a hover; the desktop checks
the press again itself. **`kui_app_move_asked(app, &window)`** is the
serial of the last ask (for tests). Additions only; `kui_version_minor()`
is 13.

1.14 (31 December 2026, K1310 step 3, the media island):
**`kui_media_listener(app, msg)`**: the app's media session events
(`WM_EVENT_MEDIA`: the media island's previous, play/pause, next and seek,
the person's media keys, a refusal) arrive as `msg` with `what`
KUI_WHAT_MEDIA (35), `value` the event (`WM_MEDIA_EV_*`), `raw` the
`struct wm_media_event`, the source PERSON (PROGRAM for a refusal). The
session itself is sent with wm.h's `wm_media_set` / `wm_media_art` /
`wm_media_clear` (docs/NOTIFICATIONS.md section 10).
**`kui_app_media_listener(app)`** reads it back (for tests). Additions
only; `kui_version_minor()` is 14.

1.15 (2 January 2027, audit 18 H1, ended from outside):
**`kui_on_terminate(app, msg)`** (in setup, or later from update): when
the program is asked to end from outside - the system shutting down or
restarting, the person's End task in Task Manager; on Kovalen SIGTERM
(docs/POWER.md) - update gets `msg` once, `what` KUI_WHAT_TERMINATE (36),
source PROGRAM (no element and no agent can send it), on the UI thread
in order with the rest. It is the app's moment to keep unsaved work where
it is offered back (Notepad writes its recovery file, whole, there and
then): no dialog it opens would be seen, and the shutdown kills a program
still running about 5 s after it asked. When update returns, the app ends
as a close that quits would: kui_run returns 0, or the code of a
`kui_quit` update made. kui_run installs a SIGTERM handler for such an app
that only notes the signal and writes a byte to the loop's wake pipe (a
signal that interrupts the wait, or comes just before it, is seen at
once); it puts the default back when it returns without one having come.
A program that doesn't call it keeps its own SIGTERM handling (Music has
its own handler). **`kui_app_on_terminate(app)`** reads it back, and
**`kui_app_terminate(app)`** does what kui_run does on SIGTERM (for
self-tests and other platforms). Tested on the host (kui_core_test.c,
test_terminate) and on Kovalen (`kuitodo --terminate-test`, the KTEST
the_toolkit_gives_an_app_ended_from_outside_its_last_message). The
shutdown's own "X has unsaved changes" prompt stays the desktop's step
(audit 15 r3 F2). Additions only; `kui_version_minor()` is 15.

**The additions this asks for**, each a later step's, none needed for the
freeze:

1. `kui_set_title(app, title)`: the window's title while it runs
   (Music, Photos, Files, Notepad, Paint, Terminal, Kondensar).
2. More than one window per app (Search): a second `kui_app` in the same
   `kui_run` loop, or `kui_run_windows`.
3. Tray icons and their menus as messages (Search, Music).
4. Drag and drop: a drag source (paths, from a custom element or a list
   item) and a drop target (a message with the paths), on the existing
   `wm_drag_*` rules (only the person's own drag, only to their own
   user's windows).
5. Waking on the program's own handles (Terminal): `kui_watch(app,
   handle, msg)`, a message when the handle is ready. A task (`kui_task`)
   that blocks on the handle and posts works today, with the program's
   own lock for the data.
6. A document element for big texts (Notepad): the program keeps the
   text and kui asks for the lines it shows (as a list asks for its
   items), with edits sent as messages. **This is the one with design
   choices** (what the model's calls are, how undo and find fit, what an
   agent and a screen reader see); it goes to the owner before it is
   built.
7. Bringing the window to the front (Search's hot key), and the opening
   animation (Photos): small, on `wm_window_control` and
   `wm_window_animate`.
8. A pointer shape per element (Search shows a text cursor over its own
   painted field): a `cursor` property for custom elements.

## 7. The C interface: rules that keep it stable and bindable

These rules exist so the interface can stay compatible for years and
so C#, Rust and Lua can call it without glue code in C:

1. **Opaque handles** (`kui_ui *`, `kui_window *`), never structs the
   app reaches into. Lifetimes are written down for every function.
2. **Strings are UTF-8**, passed as pointer + length (a `kui_str`) or
   NUL-terminated where marked; the toolkit copies what it keeps.
3. **No varargs in the binding layer.** The `printf`-style helpers in
   the C example are thin C conveniences over a plain function.
4. **Callbacks are always a function pointer plus a `void *user`**;
   no callback runs on another thread.
5. **Plain-data structs only**, each with a `size` or version field so
   they can grow.
6. **Errors are return codes** (negative errno style, as the rest of
   Kovalen), never `exit` and never a crash for bad input from the app.
7. **One UI thread per window**; other threads hand work back with
   `kui_post(window, msg)`, or the work is a task (`kui_task_start`,
   TK8a): it runs on a worker thread and its result comes back as a
   message, `KUI_WHAT_TASK`.
8. **Versioned**: `kui_version()`, and symbols are only ever added.
   Something removed or changed gets a new name. **Version 1.0 was
   frozen on 23 December 2026 (the owner).** Section 7b says how that
   is checked.

### 7b. The 1.0 freeze, checked

`tests/host/kui_api_1_0.c` is the record of the 1.0 interface: 140
functions, 9 typedefs, 468 constants and enumerators and the fields of
32 structs, as compile-time checks. `tools/kui_api_freeze.py` wrote it
from the headers when the API was frozen. It is never rewritten for a
1.x change; a 2.0 (the owner's decision) would get a file of its own.
`make kui-host-test` compiles it against today's headers
(`tests/host/kui_api_check.sh`). It also proves that the check catches
three changes the freeze forbids (a return type, an enumerator's value,
a field's type) and allows two additions (a new function, a new field
at the end of a struct that starts with `size`).

What may change in 1.x, and how the record allows it:

- **New functions, constants, enumerators and structs**: always.
- **A struct that starts with `uint32_t size`** (rule 5) may grow at its
  end. Its fields keep their types and offsets, so a program built
  against 1.0 still works when it sets `size` to its own `sizeof`.
- **The *_COUNT enumerators** grow with new tokens and kinds.
  `struct kui_theme`'s arrays are sized by them, so its size and its
  fields' offsets are not frozen, only the fields' element types. A
  program reads a theme only by the token enumerators.
- **`KUI_VERSION_MINOR`** (`kui_version_minor()`) is raised by each 1.x
  release that adds something. A program can ask for it at run time.
- **A file format's version** (`KUI_LAYOUT_VERSION`,
  `KUI_THEME_VERSION`) may grow when a reader learns a newer format
  while still reading the old one.

What stays exactly as it is: every prototype, typedef and other
constant, limits included. A limit that sizes an array is part of a
struct's layout, so raising one needs a new name. The structs without a
`size` field also stay exact: `kui_attr`, `kui_cat_element`,
`kui_cat_hint`, `kui_cat_message`, `kui_cat_prop`, `kui_color`,
`kui_edges`, `kui_element_out`, `kui_font_spec`, `kui_layout_error`,
`kui_layout_msg`, `kui_length`, `kui_painter`, `kui_preview_sample`,
`kui_range`, `kui_setter` and `kui_theme_error`. They are small,
fixed-shape records. Anything they would need later goes in a new
struct with a new call. `struct kui_part` holds a `kui_props`, which may
grow, so only its fields up to it are fixed in place.

**Growing while kui is static.** Today every program is built against
the kui it links, so a struct that grows (1.1's `kui_app_def.summon_msg`
and `kui_props.cursor`) needs nothing more than a rebuild, and kui's
readers ask for the size they were built with. Before kui could become
a shared library (option B, section 11a), two things need doing (K531).
The readers must take a 1.0-sized struct and treat the fields it lacks
as zero. And `kui_part` holds a `kui_props` by value, in arrays, so a
template must say the size of its parts. **The catalogue's property
mask** (`kui_cat_element.props`, 64 bits, frozen) is full since 1.1's
`cursor` took the last bit; programs read an element's properties with
`kui_catalog_has(element, property)`, which a 65th property won't need
changing (K532). Inside kui the masks then grow wider.

The freeze is for the C interface (`kui/kui.h`, `kui/theme.h`,
`kui/tokens.h`). The Lua scripts' interface (`kuilua.h`) and the layout
and theme file formats have their own version numbers and are not part
of this record.

### 7a. Lifetimes and ownership (TK8a)

Who owns each thing kui hands out or takes, and when it stops being
valid. Bindings (Lua, C#, Rust) follow these rules; a designer relies on
them.

| Thing | Owner | Valid |
|---|---|---|
| `kui_ui` (`kui_create`) | the program | until `kui_destroy`; one thread uses it at a time (the UI thread) |
| `kui_app` (`kui_app_create`, `kui_run`) | the program; `kui_run` makes and ends its own | until `kui_app_destroy` (or `kui_run` returns); `kui_post` from any thread only while it runs |
| The app's state (`def.state`) | the program | the app keeps the pointer: it must live as long as the app; undo keeps its own copies |
| Text given to an element (labels, names, tooltips, a text box's text, class lists) | the program | only during the call: kui copies it into the frame |
| Setters (`.setters`), a class's setters, a template | the program | only during the call (`kui_class_add`, `kui_template_add` and a frame copy them) |
| A theme (`kui_set_theme`) | the program | only during the call (copied) |
| An image (`.image`) and a painter's `user` (`.painter`) | the program | from the frame that names them until a later frame stops naming them and has been painted: painting reads them; change `.image_version` / the painter's `version` when the pixels change |
| The clipboard callbacks (`kui_set_clipboard`) | the program | the struct is copied; its `user` must live as long as the ui |
| A layout file (`kui_layout_load`) | the program | until `kui_layout_free`; installed into one ui (`kui_layout_install`), whose classes and templates are then the ui's own; free it only after the last frame that describes it |
| An element's id (`kui_id`) | nobody: a number | stable as long as the key path is the same; refers to an element only while a frame describes it (`-ENOENT` otherwise) |
| A message's `.text` | kui | until the next event, tick or `kui_end`: copy it |
| `kui_meaning`'s text, `kui_undo_states` | the caller's buffer | the caller's |
| A task's `data` (`kui_task_start`) | the program | until the task's message arrives (or the app is destroyed: kui waits for the worker) |
| A template's id, a class's name | the ui | until `kui_destroy` (there is no removal) |

A layout file can be installed into only one ui today: a designer that
shows one file in several previews needs it in any number (K528).

## 8. Languages

- **C** - first, from TK1; with TCC on Kovalen, people can write apps on
  Kovalen itself.
- **Lua** - second (TK6, built): small apps and tools as a script plus an
  `app.conf`, run by `kui-lua`. A scripted app is the quickest way for a
  newcomer to make something real. As built (user/musl/kuilua; the API in
  kuilua.h, packing in APPS-SDK.md "Apps in Lua"):
  - **The runner is the app's program** (owner's choice, 21 December
    2026): each `.kapp` carries a copy of kui-lua under the program name
    of its `app.conf`, next to `main.lua`, and run that way it runs only
    its own folder's `main.lua`. The kernel sees an ordinary app: the app
    hash rule (main.lua is part of it), `network = no`, the firewall's
    per-app rules and agents' records apply unchanged, and no program can
    run its own script under an app's identity. `/bin/kui-lua FILE.lua`
    is the developer's way to run any script, as itself. About 1 MB per
    app (static, like every musl program) until kui is a shared library
    (TK8).
  - **Like C and the layout files** (owner's choice): `ui:NAME(label,
    props, children)` for every catalogue element, the same names and
    properties (`_` for `-`), checked by the core's own `kui_element`
    exactly as a layout file is; messages are names. A list calls its
    function per item in sight with a 1-based place; `msg.place` says
    which row a message came from.
  - **Undo** works as in C: the state must be plain data; the binding
    keeps deep copies per step, kui keeps the history and its authors
    (person, program, agent: an agent's step is shown and taken back).
  - **A failing script never crashes**: a Lua error, a bad property,
    over 64 MiB or a call over 3 s stops it, and the window shows what
    went wrong with a Quit. Text chunks only (no bytecode), no debug
    library, no C modules; `require` loads `.lua` files from the app's
    folder only.
  - **Self-tests**: `PROGRAM --selftest` runs `app.selftest(t)` headless
    (press, type, choose, ticks, undo, as an agent, the meaning tree, a
    golden hash; `--golden-out DIR` saves the pictures), after the
    runner's own checks (both themes, two sizes).
  - Style classes and templates (K489, 1.1): `app.styles = "look.xml"`
    names a layout file in the app's folder; its classes and templates
    are installed in the window, and the view names them
    (`classes = "loud"`, `template = "pill"`) as a file's elements do.
    The file is checked when the app loads; a template the window has
    none of stops the view with the reason.
  - Not offered to scripts yet (K489): pictures (`image`), custom
    painters (`custom`) and the code editor (`editor`) - what a layout
    file can't hold either; a script that uses one is stopped with the
    reason.
- **Rust** - when the Rust step of the platform lands (ROADMAP "Next:
  the platform", step 3): a thin safe wrapper over the C interface.
- **C#** (TK10, docs/CSHARP.md) - **.NET NativeAOT**: C# compiled ahead
  of time on a PC into one ordinary program, for `linux-musl-x64`, linked
  against Kovalen's musl like any other port. The usual .NET runtime
  compiles code while it runs (a JIT), which needs memory that is
  writable and executable: Kovalen refuses that on purpose (W^X, debt
  K92). NativeAOT needs no JIT, so it fits the security model unchanged.
  `Kovalen.Kui` is generated from the catalogue
  (`tools/kui_cs_binding.c` -> `user/csharp/Kovalen.Kui/Kui.g.cs`, held
  to it by `make kui-cs-binding-test`): a method and a props struct per
  element, typed by the catalogue, each calling `kui_element` as the Lua
  binding does, with kui linked statically and called through
  DirectPInvoke. Undo, messages by name, the failure page and the
  self-test follow the Lua binding. The elements a binding can't describe
  yet (custom, image, editor, calendar, day: K489) are left out, as in
  Lua. The counter in C# draws exactly the C counter's pixels with the
  same meaning tree, checked on Kovalen. One kernel change came with it:
  memory reserved with no access is promised only when made usable
  (K640), for the GC's address range.

## 9. Security in the toolkit

Kovalen already checks what may run (the execution policy, the app hash
rule) and keeps people's files apart (private homes). The toolkit
carries this into apps:

- **The system owns Open and Save** (TK5a, done). `kui_choose()` (or
  `wm_choose()` for an app without kui) asks the desktop, which starts
  `/bin/portalk` as the person for that one request; the chooser is
  drawn there, in a window the app can't draw into or read. The app gets
  back the chosen path and an open handle, and nothing else: Open - the
  file, READ; Folder - the folder; Save - the safe save's empty
  temporary file beside the chosen one, WRITE only (it can't read what
  it replaces). The app writes it, closes the handle and calls
  `kui_save_finish(app, request, true)`; only then does the portal sync
  it and put it in place (docs/SAFE_SAVING.md), so the old file stays
  whole until the new one is. An app that goes away mid-save leaves the
  old file, and the temporary one is removed - also when it goes while
  the chooser is still up, just as the person pressed Save: a Save's
  portal gives the desktop its port before its window, so the desktop
  tells it to drop the save and closes the chooser instead of stopping
  it (K485); a portal that dies tells
  the app -EPIPE; Esc or Cancel is -ECANCELED. The desktop trusts a
  portal's answers only from a process it started itself from
  /bin/portalk (by the pid the kernel stamps on each message; pids are
  never reused), and checks every request and answer with the same
  pure code the library uses (user/wm/choose.c, fuzzed). The chooser
  remembers the last folder per program (settings domain `portalk`) and
  is a kui app itself (user/programs/portalk; its self-test has golden
  images). Like the root dialog, it takes a choice (Open, Save, Enter
  in the name or path field, a double-click, Replace) only from the
  person's own input and only once it has been in front of the person
  for CHOOSER_ARM_MS (500 ms, from `kui_app_def.shown_msg`, K1442): an
  Enter meant for the program can't land on a just-opened Save. Typing
  and walking the folders work at once. With per-app rights (ROADMAP "Apps from strangers"), an app
  from a stranger will have no other way into the person's files.
  Kovalen's own apps use the same call (TK5d: Notepad and Paint).
  An app writes the Save handle, closes it, then asks for the commit,
  and counts as saved the state it wrote, not the state when the answer
  came (Notepad: doc_mark_written; Paint: history_mark_written), and
  only for the document it was saving. tests/chooser-shots.sh takes
  pictures of the chooser and its mark from Notepad.
- **Drag and drop and the clipboard** keep their present rules (only
  the person's own drag, only to their own user's windows), and the
  toolkit uses them, so apps can't go round them.
- **Password fields** are drawn and read by the toolkit: the text never
  appears in the accessibility tree, can't be copied out (K300 already
  does this), and is wiped after use - Ctrl+V's buffer too (audit 15). A
  password box with no `.name` is named by its placeholder, or not at all,
  never by its text as other controls are (audit 15).
- **Asking for root** goes through one system dialog (TK5c, done),
  never through an app drawing its own password prompt. A program asks
  the desktop (`wm_ask_root()`, WM_CHOOSE with mode WM_CHOOSE_ROOT,
  wm/protocol.h "ROOT WORK") for one of the system's root jobs: install
  a .kapp, remove an app (optionally with everyone's data), create an
  account, delete an account (optionally with its home). The desktop
  starts `/bin/portalk root ...` as the person; the dialog (portalk
  rootask.c, golden images in both themes) says who asks and for what
  (who by the kernel's word: a system program in /bin by its name, any
  other by its full path, then the title it gave in brackets, so a
  program can't pose as another by its file name or title; audit 15).
  The window has no password field of any kind: a new account's own
  password is typed on the secure screen too (owner, 31 December 2026,
  K1401: "On the secure screen").
  **Root's password is typed only on the kernel's secure screen** (audit
  15 r3 F1, owner 31 December 2026, K1400): a full-screen program could
  draw a perfect copy of any desktop window, so a password box in a
  window is never the real one. Once the dialog has been in front for
  ROOTASK_ARM_MS, it
  hands the request to the kernel (`SYS_LOGIN LOGIN_ROOT_RUN` with a
  `struct login_root_ask` and an empty password field; abi/syscall.h
  "ROOT'S PASSWORD ON THE SECURE SCREEN", session/rootprompt.c), which
  starts its secure screen over the desktop - `/bin/login --secure`, the
  one Ctrl+Alt+Del uses, as nobody, the screen's cover: every program's
  frames dropped, all input to it, no program able to draw on it or read
  its keys. It shows who asks by the kernel's own name for the asking
  program (the pid the desktop gave, checked to be a live program of the
  person: a system program's name or a full path, marked "part of
  Kovalen" or "check the path", an agent's program marked with the
  agent's name, the window's title in brackets if the kernel's rule for
  shown text allows it), what for (the kernel's own words for the
  request, never the dialog's) and root's password field, with Cancel
  and Enter; Esc refuses. Keyboard only works throughout (Tab, Shift+Tab,
  Enter, Space, Esc); the person's dark or light theme, High contrast
  black and text size are followed (passed in the ask; only looks).
  Golden images in all three looks (`login --selftest`,
  tests/host/login_test.c). The dialog asks the kernel again every 100
  ms with the same bytes (the answer is bound to their SHA-256, to the
  dialog, the desktop and the asking program) and shows that it waits.
  Wrong passwords are said, and waited out, on the secure screen; the
  request ends refused after LOGIN_ROOT_ASK_WAIT_MS (2 minutes), when
  the asking program ends, when the desktop or the dialog ends, on a
  lock or a logout, or on the rescue console. A request that still
  carries a password is the old way: refused (-EPERM) and logged.
  The secure screen answers only the request it was started for (by
  number), shows the asking program's path with any byte the shown-text
  rule refuses as `\xNN`, in a box of its own below the kernel's marks
  (so its own text, wrapped on a space or '/', can't pose as a mark;
  second review N3), counts no key or click for its first 0.7 s
  (nor a key held from before), and offers Cancel only if the card can't
  fit the screen; a job longer than 12 rows is refused (-E2BIG, "too long
  to show whole on the secure screen"), as is any request while the
  session is locked (K1400 review). Root's password field opens only
  after the person presses Ctrl+Alt+Del on the secure screen (owner, 31
  December 2026: "Require Ctrl Alt Del"): the key no program ever
  receives, noted by the kernel itself, 0.7 s after the screen's first
  frame with the request reached the display at the earliest and once
  per request. Until then the
  field says "Locked: press Ctrl+Alt+Del" and typing goes nowhere; on a
  program's copy the same press brings up the real secure screen
  instead (docs/SERVICES.md section 14).
  A request that creates an account (K1401) shows two more fields above
  root's, "The new account's password" and "The same again", locked
  behind the same press; the screen checks them first (at least
  LOGIN_NEW_PASSWORD_MIN characters - not bytes - the same twice: "The two new
  passwords are not the same", the second field emptied, nothing asked
  of the kernel) and sends them with root's (`LOGIN_SECURE_ROOT_ANSWER`
  with a `struct login_root_new_password`). The kernel checks them
  again (-EINVAL, -ERANGE, nothing counted against root), keeps them
  with the grant and, when it starts `settings --create-account`, gives
  the new password as that job's input on a pipe of its own: it never
  passes through portalk or the asking program. Golden image of the
  create view in `login --selftest`.
  The program never sees a password: it hears 0, -ECANCELED or -EIO (the
  job ran and failed; the dialog showed the job's last line), and looks
  again at what it changed. The kernel accepts `LOGIN_ROOT_RUN`
  only from the /bin/portalk the session's desktop started for this
  dialog and named with `LOGIN_ROOT_DIALOG` (K488; not a chooser's or a
  question's), running as the logged-in person and not as an agent, checks root's password
  through accountk (with its waits after wrong tries; root with the
  built-in password is refused before any secure screen, -ENOKEY), checks the request against its
  own short list (`settings --install-app FILE --no-window
  --expect=NAME --sha256=HEX`, `--uninstall-app NAME [--delete-data]`,
  `--create-account NAME`, `--delete-account NAME [--delete-home]`) and
  starts it as root, each try in the security log ("root dialog"). An
  install is of the bytes the person saw (K487): the dialog reads the
  package itself, as the person, whole into memory, and shows the app's
  name, title and version from it (a package it can't read or would
  refuse is said, with only Close left); its request names that app and
  the SHA-256 of those bytes, and Settings' install window and the
  installer (`kondensar install --expect NAME --sha256 HEX`), as root,
  each read the file once into memory and refuse it if either differs -
  so a package swapped after the person looked is never installed. While the dialog is up the
  desktop holds the screen for it (K484): one at a time (-EBUSY), no
  window stays full screen or may go full screen, every activation goes
  to the dialog, every key reaches it (Alt+F4 closes it), and presses
  outside it do nothing; only the person's own input counts in it (kui
  KUI_SOURCE_PERSON), and Esc or the X cancel. Nothing happens in
  it, and an agent's question can't be allowed, until the window has
  been in front of the person for a moment (ROOTASK_ARM_MS,
  ASKING_ARM_MS), counted from the runner's `kui_app_def.shown_msg`
  (K486): its first frame composed by the desktop (a frame callback),
  shown and the active window - not from the program's start, which on
  a loaded machine can be long before. A running root job can't
  be cancelled half way: the window stays until it ends. Settings uses
  it for Install, Uninstall, Add Account and Remove Account when not
  root; a person changes their own password with `SYS_LOGIN
  LOGIN_PASSWORD` (the old one, then the new one), so no password is
  typed into a hidden terminal any more.
  **Version 2 (K539)**: `struct login_root_run2` (abi/syscall.h; the
  same call, told apart by its first word, so version 1's requests work
  as before) has two jobs. `LOGIN_ROOT_JOB_LIST` is version 1's list.
  `LOGIN_ROOT_JOB_PROGRAM` runs one program as root: Task Manager's Run
  new task with "Create this task with administrative privileges" asks
  for it (`WM_ROOT_RUN_PROGRAM`, the command line with the program's full
  path). The dialog shows the exact program and each argument before
  anything is asked, and refuses at once, naming the rule, anything but a program
  of the boot image: `/bin/NAME` (letters, digits, `-`, `_`, `.`, not
  starting with `.`; no other folder, no `..`, no installed app) and not
  the session's or the services' own (initk, securityk, sessionk,
  accountk, netk, diskk, desktop, login, portalk;
  `login_root_program_ok`). The owner decided (25 December 2026) that only a short
  allow-list runs this way: Task Manager, Settings, Files, Disks, System
  Monitor and the service and power tools (`taskmgr`, `settings`,
  `files`, `disks`, `sysmon`, `service`, `power`, `reboot`,
  `shutdown`); everything else is refused with that rule's own words
  ("only Task Manager, Settings, Files, Disks, System Monitor and the
  service and power tools can be run as administrator; use sudo in a
  terminal for others") - so no interpreter, shell, su/sudo, file tool
  or server. Their arguments are checked too: no test switch
  (`--selftest...`, `--golden-out...`), none of Settings' app and
  account switches (those are the dialog's own jobs), and no switch that
  writes a file its argument names (`sysmon --report FILE`, `power
  report [SECONDS] FILE`), and no command that only prints (`--json`,
  `--print`, `--help`, `--preview`, `service list`/status/log, `power`
  alone or `power report`): a root task has no output, so it is refused
  up front, and a started command-line tool's answer says its output
  isn't shown (use sudo in a terminal). The rules and their words are one table in
  abi/syscall.h (`login_root_program_rule`, `login_root_arguments_rule`),
  used by the kernel and portalk alike (and by Files and Settings run
  as administrator, below). The dialog shows each argument in quotes (spaces at
  its edges can't pass for another argument), checks each with the
  kernel's own "shown as it is" rule (`login_root_text_shown_ok`: valid
  UTF-8, no control, bidi or zero-width characters), and refuses a line
  that would take more than 12 lines in its box (measured with the
  body font as drawn); with a bigger text size the box scrolls, so the
  whole command is always there to read. The kernel checks the same text rule
  (rootrun.c `rootrun_request2_program`), then, as it opens the file,
  that what it resolved is the boot image's read-only `/bin` itself
  (`SPAWN_BOOT_IMAGE`, `exec_policy_boot_image`): a link or a mount
  can't pass a different file off as one. It starts the program as root,
  detached (nobody's child, its own group, no standard handles, working
  folder `/`, root's own minimal environment - PATH, LANG, HOME, USER,
  LOGNAME - never the caller's), and answers at once: 0 means started,
  not finished; the dialog says the process number and that it is ended
  in Task Manager. Every start and every refusal is in the security log
  with the rule (a line the dialog refuses before asking is still sent
  to the kernel, without a password, so the kernel refuses and logs it
  itself); a start is logged whole - the program and every argument, in
  parts of 40 bytes, so nothing is cut. The started program has no
  terminal (`SPAWN_NO_TERMINAL`), not even the calling thread's. Agents can never ask for it (section 2.5 of docs/
  AGENTS.md), and kui refuses every agent action in a window of a
  program that runs as root (`agent_gate`; its meaning tree says
  `agents=off`) - every window the runner puts on the screen
  (`kui__app_on_screen`); a headless ui, as in a self-test, is the
  program's own.
  **What a root task may start (K539 final review, owner 25 December
  2026)**: the kernel marks the dialog's program a *root task*
  (`SPAWN_ROOT_TASK`, `struct process` `root_task`), every process it
  starts inherits the mark, and nothing drops it. In every spawn path a
  marked process may start only what the dialog itself could: a boot
  image /bin program on the allow-list, under the argument rules
  (proc/process.c `root_task_spawn_check`, the same abi/syscall.h
  table); `files FOLDER` and `files --properties` pass, a shell, an
  interpreter, Notepad, Kondensar or keepfiles do not (-EPERM, logged
  whole with the rule). An ordinary root process (a service's child,
  sudo's program) has no mark. A program reads its own mark
  (`PROCESS_DETAIL_ROOT_TASK`; `process_is_root_task()` in kovalen.h),
  and Task Manager, Files and Settings switch off what would start
  anything else - Run new task, Add a startup app; opening programs and
  other programs' files, Open with, Open terminal here, Compress,
  Extract, Install; the licence viewer, Keep your files - saying "not
  available in a program run as administrator; use sudo in a terminal"
  (`ROOT_TASK_NOT_HERE`). **Every refusal is logged whole**: the rule,
  the program and every argument in 40-byte parts
  (`security_log_command`), a wrong password too; portalk hands each
  refusal it makes before the password to the kernel as
  `LOGIN_ROOT_JOB_REFUSED` (no password: never a try, never a start), so
  the kernel logs it with its own rule (or the dialog's). Task Manager
  leaves the dialog's rules to the dialog: a command it would refuse
  goes there, is refused with the rule shown, and is logged. **Drags**:
  the desktop delivers a drag only to windows of the source's account
  (`wm_drag_may_see`), so a person's program can't hand paths to a
  window run as root, and Files run as root refuses any drop but its
  own drags. The clipboard is the person's alone already (the kernel's
  `clipboard_may_use`); Files run as root also pastes only a clip root
  itself set (`paste_refused_as_root`). What these root tools may
  change, rather than start, is a known property (PLAN.md K751).
- **An app can't pretend to be the system**: windows show the app's
  name from its `app.conf`, and system dialogs carry a mark apps can't
  draw (as the secure screen already has). The desktop draws it on the
  frame of a portal's windows (TK5a: an accent strip along the top and a
  "System" badge before the title; the owner chose this look, option A,
  on 21 December 2026),
  never inside, so nothing a program draws can copy it.

## 10. Other toolkits: the rule

Kovalen will run ported programs that bring their own interface - the
planned WordCraft desktop app uses egui (ROADMAP "Next: the platform",
step 6). These are **allowed as ported apps**, like a game drawing
itself: they run in a window, they are not part of the system, and the
SDK does not offer them. Where it is cheap they follow the theme's
colours. Kovalen's own apps never use them. This keeps the "one
toolkit" rule honest without refusing good programs.

## 11. The plan

| Step | What | Done when |
|---|---|---|
| **TK0** | This design reviewed by the owner; name chosen; open questions (section 12) answered | owner's yes |
| **TK1** | Golden images of today's apps kept as the reference (section 6a); the dark theme measured from them and `look.h`. Core: element tree, the diff by id, layout (row, column, stack, grid, scroll), events, focus and Tab order, theme tokens, rendering through `look`/`gfx`, headless rendering for tests | a test app's golden images match; layout fuzzed on the host |
| **TK2** | The first set of elements (section 6), each with keyboard use, accessibility role and golden-image tests; every visual property overridable per state; app themes, style classes, per-element styles, **templates** (the built-in controls themselves made from them) and custom painters (section 6b); the **light theme** | every element passes its tests in dark and light themes and with a test app theme |
| **TK3** | The declarative API in C (`kui_run`, view/update, `kui_post`, timers) | the counter example and a to-do list app run |
| **TK3b** | The element catalogue (`kui_catalog`) with headers and docs generated from it; layout files (load, check, save) and their fuzzer (section 6c) | a layout file round-trips; the fuzzer finds nothing in a long run |
| **TK4** | First apps moved: **Calculator** (small), then **Calendar** and **Disks** | they match their reference images (section 6a); their self-tests pass; lines of code drop |
| **TK5** | System file chooser (portal) and system root dialog; Notepad and Paint use them | an app can open and save without path access |
| **TK6** | Lua binding and `kui-lua`; two sample apps; an app template | a 50-line Lua app installs as a `.kapp` and runs |
| **TK7** | The big apps moved one by one: Settings, Search, Task Manager, System Monitor, Music, Photos, Files, Notepad, Paint, Terminal, Kondensar; the desktop's own dialogs | no app keeps its own controls; `look` is only kui's renderer |
| **TK8s** | Stabilisation (outside review, 22 December 2026): K522-K525 fixed, allocation-failure tests, kui benchmarks, a fresh independent review of `user/kui` | every finding fixed with a test; benchmarks recorded before and after |
| **TK8a** | The remaining apps (TK7's list) checked on paper against kui; what they need added; **API 1.0 frozen** | every control and message those apps need is in kui or listed as an addition |
| **TK8b** | The SDK: headers, libraries, `.kapp` packaging, docs, samples, an app template for C and Lua | a person outside the project builds and installs an app from the docs alone |
| **TK8c** | The inspector and headless preview a designer needs (section 6c) | a layout file previews without running its app |
| **TK8d** | The toolkit as a shared system library: a loader for shared libraries and its security design, decided with the owner first (or static kept at 1.0) | the owner's choice, built and tested |
| **TK9** | Accessibility service: the tree exposed to a screen reader; high-contrast theme (done in 1.5: "High contrast black", the owner's choice); text scaling (checked at 150%). No speech yet (owner, 23 December 2026) | a window can be used by keyboard and screen reader only |
| **TK10** | C#: a NativeAOT test program built for `linux-musl-x64`, linked with Kovalen's musl; then a C# binding (`Kovalen.Kui`) and the counter example in C# | a C# app runs on the Legion |

TK1-TK4 are one stage of work; TK5-TK6 the next; then TK8 (owner, 22 December 2026: TK8 before TK7), TK7, TK9 and TK10.
The toolkit comes **before** the Rust step of the platform (owner,
December 2026). Rust and C# bindings follow their platform steps. A
Kovalen IDE (section 6c) is a later project on top of TK8.

## 11a. TK8d: the options for a shared kui (for the owner to choose)

Today every kui app carries its own copy: in Contacts' program (500 KB
of code) about 275 KB is kui and 146 KB the drawing library and fonts.
A fix to kui reaches an app only when the app is built again. The
kernel refuses any program that asks for a dynamic linker
(`src/proc/elf.c`: PT_INTERP and PT_DYNAMIC), so a shared kui needs one
of these. Nothing is built until the owner chooses.

| | **A. Static at 1.0** | **B. A user-space loader** | **C. A shared kui page set** |
|---|---|---|---|
| How | as now: each app links kui | the kernel starts `/lib/kovalen-ld` (and only it) for a program that names it; the loader maps `/lib/libkui.so` from the system image, relocates, seals | the kernel maps one signed, read-only, position-independent kui blob from the system image into a kui app (asked for by an ELF note), at a random address; apps call it through a versioned table |
| New kernel code | none | small: accept exactly one interpreter path; `mprotect` that never allows W+X and never X after W | small: map one blob, fill one table pointer; no relocation in the kernel |
| W^X | as now | the loader writes relocations, then makes them read-only before the app runs (RELRO); needs care | the blob is never writable |
| The app hash rule | covers all the app's code | covers the app's files; the library is the system's (like /bin), checked as part of the signed image | the same as B |
| A kui fix reaches apps | after each app is rebuilt | at the next boot with the new image | the same as B |
| Memory | each app its own copy | one copy | one copy |
| General shared libraries later (C#, Rust, others) | no | yes: this is the general mechanism | no: kui only (others would each need their own) |
| Risk | none new | a loader is a classic attack target; the most work | narrow, but special-purpose |

**The owner's choice (23 December 2026): A.** kui stays static at 1.0.
A shared library (B) is its own later step, when a second shared library
is wanted too.

**Recommendation (as written for the choice): A now, B later.** Keep kui static at 1.0: the API is
already frozen-safe for that (every struct has a `size`, additions only),
apps stay self-contained, and no new kernel surface comes in just
before the Legion checks. Build B as its own step when a second shared
library is wanted too (C#'s runtime, TK10, will want one), with its own
security review; C is smaller but solves only kui.

## 12. The owner's answers (December 2026)

1. **Name**: Kovalen UI; `kui` in code.
2. **Static or shared library**: static (linked into each app) until
   TK8, a shared system library from API 1.0. (22 December 2026: the
   shared library is its own step, TK8d, because Kovalen has no loader
   for shared libraries yet; its design goes to the owner first.)
   (23 December 2026, TK8d: static at 1.0; a user-space loader later,
   as its own step, when a second shared library is wanted - section
   11a.)
   (23 December 2026: API 1.0 frozen; section 7b.)
3. **Light theme**: yes, in TK2, next to the dark one.
4. **Order**: the toolkit before the Rust step.

And two requirements the owner added:

5. **Keep today's look**: Task Manager, Paint, System Monitor, Disks,
   Files, Notepad, Music, Calculator, Calendar, Photos, Settings and
   Search are the reference (section 6a; amended December 2026). Any
   conflict between them, or any open question about the look, is
   decided together with the owner.
6. **Let developers restyle everything** for their own apps, and keep
   the door open for a Visual-Studio-like IDE for Kovalen (sections 6b
   and 6c).
7. **A design direction: Argus** (owner, 15 December 2026). The owner
   likes the look of Argus (github.com/Ray-lea/Argus, a task manager for
   Windows in Rust), close to where Kovalen already is, and wants its
   spirit in the toolkit, and Task Manager redesigned in that spirit
   (in English). Argus is **AGPL-3.0** and Kovalen is MIT, so **nothing
   of it is copied**: no code, icons, SVG pictures, layouts as files or
   screenshots; and its fonts (Segoe UI Variable, Microsoft YaHei UI)
   are Microsoft's, not ours to ship. Kovalen keeps Inter. What is taken
   are the design ideas, made again in our own code:
   - **one colour per resource**, chosen to work for red-green colour
     blindness (Argus: CPU cyan, memory purple, disk amber, network
     green, GPU rose, battery yellow-green), as theme tokens every app
     uses, not Task Manager's own;
   - **large numbers** for the overall load; **tabular (fixed-width)
     digits** in tables and readouts, so columns don't jitter;
   - live readouts and specs first, the rest of the space for **smooth
     curves** that scroll with time;
   - a **grid of cards**, one per metric, with gentle motion when a
     section opens or the page changes (motion tokens; off with the
     accessibility setting);
   - **history**: which processes were busy, going back days;
   - a **read-only view for AI agents**, off by default (Argus has one):
     for Kovalen, through its own versioned records and permissions
     (docs/AI.md 3.1).
   How: when Task Manager moves to the toolkit (TK5-TK7), mock-ups of
   the redesign are rendered next to today's Task Manager and the owner
   chooses; the agreed colours, numbers, curves, cards and motion become
   theme tokens (section 6b) for every app. This amends point 5 for Task
   Manager: its look will change, by the owner's choice.
8. **The best design, not a copy** (owner, 22 December 2026). The goal is
   an IDE in which people build, compile and package Kovalen apps
   (ROADMAP "A Kovalen IDE"), and programmers who enjoy making apps for
   Kovalen. WPF's freedoms are wanted - restyle any control, templates
   that replace a control's look, styles, a designer - but not its
   problems where a better design exists: kui keeps its model of state,
   view and update (messages, no callback handlers whose lifetimes leak;
   the view rebuilt from state instead of a binding engine; the diff
   instead of property-change callbacks), and gets from the catalogue
   what a designer needs (TK8a). Every such choice is thought through
   and shown to the owner before it is fixed in API 1.0.
