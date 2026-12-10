# The Kovalen toolkit (design, December 2026)

Status: **design, agreed in principle with the owner; not started.**
Working name: `kui` (Kovalen UI). The name is the owner's to change.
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
   (colours, spacing, radii, type sizes). Apps name tokens, never
   colours. Changing the theme changes every app.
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
programs - which are musl programs - use the same toolkit.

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
element; the exact spelling is decided in TK1.)

The same app in Lua, through the binding:

```lua
local kui = require("kui")
local state = { count = 0 }

kui.run("Counter", state, function(ui, s)
  ui:column({ pad = 16, gap = 8 }, function()
    ui:text("Clicks: " .. s.count)
    ui:row({ gap = 8 }, function()
      ui:button("Add one", function() s.count = s.count + 1 end)
      ui:button("Reset",   function() s.count = 0 end, { disabled = s.count == 0 })
    end)
  end)
end)
```

And, much later, in C#:

```csharp
var count = 0;
Kui.Run("Counter", ui =>
    ui.Column(pad: 16, gap: 8, () => {
        ui.Text($"Clicks: {count}");
        ui.Row(gap: 8, () => {
            ui.Button("Add one", () => count++);
            ui.Button("Reset", () => count = 0, disabled: count == 0);
        });
    }));
```

Big apps (Files, Notepad, Paint) need controls with their own drawing
and fast paths - a text editor of a million lines, an image canvas. The
model allows **custom elements**: an element that draws itself into its
rectangle with `gfx` and handles its own input, inside a declarative
window. Nothing forces a whole app through the diff.

There is **no markup language** (like XAML) in the first versions: the
view is code. A markup format can be added on top later if it earns its
place; it can never be the only way.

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
motion durations. Dark is the default (today's look); light and
high-contrast themes are files, not code. Apps may add their own tokens
but can't override the system's.

**Text:** the fonts in `/res/fonts`; UTF-8 everywhere in the API;
shaping and right-to-left later (HarfBuzz is in PLAN.md "Reusing
existing code") behind the same API; input methods later.

**Accessibility tree:** every element has a role, a name, a state and
actions. The toolkit keeps this tree and will expose it to a screen
reader through a system service later; building it from the start
costs little and is nearly impossible to add to apps afterwards.

**Animation:** small and optional (state changes may fade or slide by
theme durations); never needed for correctness; off with "reduce
motion".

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
   `kui_post(window, msg)`.
8. **Versioned**: `kui_version()`, and symbols are only ever added.
   Something removed or changed gets a new name. Version 1.0 is frozen
   in TK8; before that, breaking changes are allowed and listed.

## 8. Languages

- **C** - first, from TK1; with TCC on Kovalen, people can write apps on
  Kovalen itself.
- **Lua** - second (TK6): small apps and tools as a script plus an
  `app.conf`, run by a `kui-lua` host program. A scripted app is the
  quickest way for a newcomer to make something real.
- **Rust** - when the Rust step of the platform lands (ROADMAP "Next:
  the platform", step 3): a thin safe wrapper over the C interface.
- **C#** - the owner's goal, at a later stage. The way that fits
  Kovalen is **.NET NativeAOT**: C# compiled ahead of time on a PC into
  one ordinary program, for `linux-musl-x64`, then linked against
  Kovalen's musl like any other port, and calling `kui` through
  `[LibraryImport]`. The usual .NET runtime compiles code while it runs
  (a JIT), which needs memory that is writable and executable: Kovalen
  refuses that on purpose (W^X, debt K92). NativeAOT needs no JIT, so
  it fits the security model unchanged. What it needs from Kovalen -
  threads, signals for the garbage collector, `mmap`, clocks - musl
  already provides; TK10 checks it with a real program before anything
  is promised.

## 9. Security in the toolkit

Kovalen already checks what may run (the execution policy, the app hash
rule) and keeps people's files apart (private homes). The toolkit
carries this into apps:

- **The system owns Open and Save.** `kui_choose_file()` asks a system
  program (a portal, in Linux's word) to show the dialog. The app gets
  back an open handle to the file the person picked, or a folder
  handle, and nothing else. With per-app rights (ROADMAP "Apps from
  strangers"), an app from a stranger has no other way into the
  person's files. Kovalen's own apps use the same call.
- **Drag and drop and the clipboard** keep their present rules (only
  the person's own drag, only to their own user's windows), and the
  toolkit uses them, so apps can't go round them.
- **Password fields** are drawn and read by the toolkit: the text never
  appears in the accessibility tree, can't be copied out (K300 already
  does this), and is wiped after use.
- **Asking for root** goes through one system dialog (as Settings'
  install window does today), never through an app drawing its own
  password prompt.
- **An app can't pretend to be the system**: windows show the app's
  name from its `app.conf`, and system dialogs carry a mark apps can't
  draw (as the secure screen already has).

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
| **TK1** | Core: element tree, the diff by id, layout (row, column, stack, grid, scroll), events, focus and Tab order, theme tokens from `look.h`, rendering through `look`/`gfx`, headless rendering for tests | a test app's golden images match; layout fuzzed on the host |
| **TK2** | The first set of elements (section 6), each with keyboard use, accessibility role and golden-image tests | every element passes its tests in dark and light themes |
| **TK3** | The declarative API in C (`kui_run`, view/update, `kui_post`, timers) | the counter example and a to-do list app run |
| **TK4** | First apps moved: **Calculator** (small), then **Calendar** and **Disks** | they behave as before; their self-tests pass; lines of code drop |
| **TK5** | System file chooser (portal) and system root dialog; Notepad and Paint use them | an app can open and save without path access |
| **TK6** | Lua binding and `kui-lua`; two sample apps; an app template | a 50-line Lua app installs as a `.kapp` and runs |
| **TK7** | The big apps moved one by one: Settings, Search, Task Manager, System Monitor, Music, Photos, Files, Notepad, Paint, Terminal, Kondensar; the desktop's own dialogs | no app keeps its own controls; `look` is only kui's renderer |
| **TK8** | API 1.0 frozen; the SDK: headers, libraries, `.kapp` packaging, docs, samples, an app template for C and Lua | a person outside the project builds and installs an app from the docs alone |
| **TK9** | Accessibility service: the tree exposed to a screen reader; high-contrast theme; text scaling | a window can be used by keyboard and screen reader only |
| **TK10** | C#: a NativeAOT test program built for `linux-musl-x64`, linked with Kovalen's musl; then a C# binding (`Kovalen.Kui`) and the counter example in C# | a C# app runs on the Legion |

TK1-TK4 are one stage of work; TK5-TK7 the next; TK8-TK10 after.
Rust and C# bindings follow their platform steps, not the other way
round.

## 12. Questions for the owner

1. **The name**: `kui` is a working name.
2. **Static or shared library**: linked into each app (simple, each app
   self-contained, as today) or one shared system library (a theme or
   bug fix reaches every app without rebuilding; needs a shared-library
   loader and the hash rule for it). The recommendation is static until
   TK8, shared from 1.0.
3. **A light theme** in TK2, or dark only at first.
4. **Order**: the toolkit before or after the Rust step of the platform
   (ROADMAP "Next: the platform" puts Rust first; the toolkit doesn't
   depend on Rust).
