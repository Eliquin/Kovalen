/*
 * kuilua.h - Kovalen UI from Lua (TK6; docs/TOOLKIT.md section 8,
 * docs/APPS-SDK.md "Apps in Lua").
 *
 * A Lua app is one script, main.lua, that returns a table:
 *
 *     local app = { title = "Counter", width = 360, height = 240 }
 *     function app.init(ctl) return { count = 0 } end
 *     function app.view(ui, s)
 *         ui:column({ key = "counter", width = "*", height = "*", pad = 24,
 *                     gap = 16, align_x = "center", align_y = "center" }, function()
 *             ui:text(tostring(s.count), { key = "count", font = "display" })
 *             ui:button("Add one", { key = "add", variant = "primary", msg = "add" })
 *         end)
 *     end
 *     function app.update(s, msg, ctl)
 *         if msg.name == "add" then s.count = s.count + 1; ctl:undoable() end
 *     end
 *     return app
 *
 * THE VIEW. `ui:NAME(...)` describes one element of kui's catalogue (the
 * same names and properties as a layout file: docs/KUI_CATALOG.md; '_'
 * in a Lua name is '-'). An element with a label takes it first
 * (ui:button("OK", props)); one with children takes a function that
 * describes them (ui:row(props, function() ... end)); the rest take
 * props only. Property values are strings, whole numbers, true/false, or
 * for `pad` a list of 1, 2 or 4 numbers; kui checks each exactly as it
 * checks a layout file (kui_element), and a wrong one stops the script
 * with the reason. `msg` is a name: update gets msg.name. A list calls
 * its function for each item in sight, with the item's place (1-based):
 * ui:list(props, function(i) ui:item({ checked = ... }, function() ... end) end);
 * the item's key and value are the binding's (its place), and a list's
 * messages carry places from 1. `ui:element(name, props [, fn])` is the
 * same by name.
 *
 * MESSAGES. update(state, msg, ctl): msg.name, msg.what ("press",
 * "activate", "close", "toggle", "range", ...), msg.value (a check box's
 * true/false, a spin box's number, a list's place), msg.text (a text
 * box's text), msg.place (the list item's place, 1-based, for a message
 * from inside a list's item: which row's delete button), msg.source
 * ("person", "program" or "agent") and msg.agent (an agent's id). ctl: ctl:timer(ms, name [, repeat]) -> id,
 * ctl:stop_timer(id), ctl:quit([code]), ctl:undoable(), ctl:undo(),
 * ctl:redo(). init(ctl) may start timers.
 *
 * UNDO. With app.undo = true the state must be plain data (tables,
 * strings, numbers, booleans); kui's undo (Ctrl+Z, Ctrl+Y, "who did
 * it", agent steps shown and taken back: docs/AI.md) then works as for a
 * C app: an update that changed something worth taking back calls
 * ctl:undoable(). The binding keeps a copy of the state after each
 * message (keep it small); kui keeps the history and its authors.
 *
 * FAILURES. The script is the app's own code, run with the app's rights
 * (as a C app is). A Lua error, a bad property, more than KUILUA_MEMORY
 * bytes or a call longer than KUILUA_CALL_MS stops the script: the window
 * then shows what went wrong and a Quit button, and the reason goes to
 * standard error. Never a crash. Only text chunks are loaded (no
 * bytecode); the debug library is left out. The time limit is checked
 * between Lua instructions, so it can't stop one long call into C (a
 * string pattern that backtracks a great deal, say): such an app hangs
 * as a C app in an endless loop does, and the desktop offers to close
 * it. An element closes even when an error inside it is caught (pcall).
 *
 * PASSWORDS (audit 15, N5). ui:password's text and msg.text of a
 * password box are Lua strings: Lua keeps strings unchanged until its
 * collector frees them and never wipes them, so the toolkit's wipe (K522)
 * can't reach a script's copies. A script that asks for a secret should
 * use it at once and drop every reference (state.pw = nil); the password
 * itself never reaches the meaning tree or an agent, as in C.
 *
 * WHEN. ctl acts only in init and update; t only in app.selftest's own
 * lines (not from a view or an update it caused); ui only while view
 * runs. A handle kept for later refuses with a clear error.
 *
 * SELF-TEST. app.selftest(t) is run by `PROGRAM --selftest` without a
 * window: t:frame([w, h]), t:press(path), t:type(path, text),
 * t:set(path, number), t:choose(path, place), t:tick(ms), t:state(),
 * t:meaning(), t:pixels(w, h [, name]) (a hash of the drawn window, for
 * golden images; with a name and --golden-out DIR also saved as
 * DIR/NAME.bmp), t:as_agent(on) (the next actions are an agent's),
 * t:undo(), t:redo(), t:undo_by() ("person", "agent", ... or nil: who
 * made the step Ctrl+Z would take back) and t:check(ok, what). A path is
 * the keys from the window down, "buttons/add"; a list's item is
 * "item-N" (N its place). Before it the runner checks every app the same
 * way: init, view in both themes at two sizes, no error.
 *
 * STYLES (K489). app.styles = "look.xml" names a layout file in the
 * app's folder (docs/TOOLKIT.md section 7): its style classes and
 * templates are the app's, so the view can say { classes = "danger" } or
 * { template = "pill" } as a file's elements do. kui checks the file when
 * the app loads (a bad one stops it, with the line and the reason); a
 * template name the file doesn't define stops the view. Only its classes
 * and templates are used: a view in it is not shown.
 *
 * MODULES. require("a.b") loads a.b.lua from the app's folder - text
 * only, names of letters, digits, _ and - - and nothing else: no C
 * modules, no package.path.
 *
 * Pure C over a C library (musl on Kovalen, the build machine's for the
 * host tests): no Kovalen system calls here.
 */
#ifndef KUILUA_H
#define KUILUA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kui/kui.h"

#define KUILUA_SCRIPT_MAX  (1024u * 1024u)          /* main.lua's bytes       */
#define KUILUA_MEMORY      (64u * 1024u * 1024u)    /* the script's heap      */
#define KUILUA_CALL_MS     3000u                    /* one call into the script */
#define KUILUA_NAMES       1024u                    /* message names           */

typedef struct kuilua kuilua;

struct kuilua_options {
    uint32_t    size;                   /* sizeof(struct kuilua_options)      */
    const char *source;                 /* the script's text ...              */
    size_t      length;                 /* ... and its bytes                  */
    const char *chunk;                  /* its name in messages: "main.lua"   */
    const char *folder;                 /* where require() looks (NULL: none) */
    size_t      memory;                 /* 0: KUILUA_MEMORY                   */
    uint32_t    call_ms;                /* 0: KUILUA_CALL_MS                  */
};

/* Load and run the script (it returns the app table). 0 and *out, or
 * -EINVAL (not a script, or it failed: why says where), -E2BIG (over
 * KUILUA_SCRIPT_MAX), -ENOMEM. */
int  kuilua_load(const struct kuilua_options *o, kuilua **out, char *why, size_t why_size);
void kuilua_free(kuilua *k);
/* The kui app: title, size, view, update, setup (init) and the state the
 * binding keeps. Valid while k lives. */
void kuilua_app_def(kuilua *k, struct kui_app_def *def);
/* Has the script failed (an error since loading)? Its reason, or NULL. */
const char *kuilua_failure(const kuilua *k);

/* The self-test without a window (see SELF-TEST): 0 if every check
 * passed; else the number that failed, each said on standard error.
 * `light` is the light theme (NULL: only the dark one is drawn).
 * `golden_out` (NULL: none) is a folder where t:pixels(w, h, name) saves
 * NAME.bmp, the picture it hashed (the runner's --golden-out DIR). */
int  kuilua_selftest(kuilua *k, const struct kui_theme *light, const char *golden_out);

#endif
