# The app SDK: apps built outside this repository

Kovalen's apps do not have to live in this repository. An app here would
mean a new Kovalen image for every fix to it, and the image would keep
growing with every app. So apps live in their own repository,
**Kovalen-apps** (https://github.com/Eliquin/Kovalen-apps), with one
folder per app. Each app goes out as one `.kapp` package, which the owner
installs with `install FILE.kapp` (or Files → Install). The first app
there is the Video Player (`video/`, K344).

This file says what this repository gives such an app: a versioned app
interface it can rely on, the SDK it is built with, and the runner that
tests it on Kovalen.

## 1. The app interface, and its version

An app is linked statically. Everything it was built with that touches
the system is frozen inside it for good: the system call numbers, the
structures it passes to the kernel, and the window protocol's messages.
That set is the **app interface**. Its version is the ABI number in every
program's Kovalen mark (`KOVALEN_NOTE_ABI` in `src/abi/program.h`).
Version 1 is today's.

**Frozen.** `src/abi/interface/v1.lock` records version 1 as frozen on
14 December 2026 (1,717 entries), `v1.1.lock` what was added since
(2,262 entries, 29 December 2026, audit 6), and `v1.2.lock` the headers
`<kovalen.h>` also pulls into every program and the minor note (2,779
entries, 29 December 2026, K889), and `v1.3.lock` the clipboard's history
(SYS_CLIPBOARD_HISTORY, abi/clipboard.h), STATS_SUBJECT, PROCESS_PROGRAM_KEY
(K814), the pinned ARP entries' calls and structure (K807), the hidden
command line's flag PROCESS_DETAIL_COMMAND_HIDDEN (K965) and the private
create FILE_PRIVATE with FILE_OPEN_FLAGS_ALL (K1013): 86 entries, 29-30
December 2026, merged from five branches (Helium-850), `v1.4.lock` the
window manager's WM_MOVE_START and K792's two messages (Helium-851), and
`v1.5.lock` the Wi-Fi handshake failure reason, the hidden-names flag and
PROCESS_SPAWN_BACKGROUND with PROCESS_SPAWN_ALL_FLAGS (Helium-852; the
all-flags mask may only grow, like SYS_COUNT), and `v1.6.lock` the
console's CONSOLE_MODE_GIVE_BACK (terminals run kosh, audit 13), the
screen-only console write CONSOLE_WRITE_SCREEN_ONLY with
CONSOLE_WRITE_FLAGS (the recovery key never reaches the serial port) and
DISK_PLUG (disk jobs bound to the disk that was asked about; DISK_START's
second argument takes that plug number, 0 as before) (Helium-853), and
`v1.7.lock` audit 14's additions (Helium-854): the security operations apps
call (src/abi/security_app.h) and agent.h, the macros the freezer now locks
(initialisers, several-argument macros, multi-line strings), the per-call
SOCKET_CALL_DONTWAIT with SOCKET_OP_MASK, FILE_BENEATH_CHOWN, FILE_BENEATH_RIGHTS
with `struct file_rights` and FILE_RIGHTS_KEEP (rights set only on the file a
handle holds), ESHUTTINGDOWN, `struct hwinfo_shutdown` (HWINFO_POWER v4) and
CONSOLE_INTERRUPT_WATCH, and the live islands (WM_ISLAND_SET, WM_ISLAND_CLEAR,
WM_EV_ISLAND, their structs with `generation`, the WM_ISLAND_* constants and rules;
K1310 step 2), the media sessions (WM_MEDIA_SET/CLEAR/ART, WM_EV_MEDIA,
their structs and the WM_MEDIA_* constants and rules; K1310 step 3), the
secure-screen root prompt (LOGIN_SECURE_ROOT_INFO/ANSWER, struct
login_root_ask and struct login_secure_root; K1400, K1401) and the lock
screen's look (LOGIN_LOCK_LOOK, LOGIN_SECURE_LOOK, struct login_lock_look;
K1420) (687 entries), and `v1.8.lock` audit 16's additions (Helium-855, 83 entries): SIGNAL_FAULT_* and `fault_flags` in signal_info (SEGV_ACCERR), AT_MINSIGSTKSZ, PROCESS_SPAWN_SIGNALS with `struct process_spawn_sig` (posix_spawn's mask and defaults), the resource groups' PROCESS_RGROUP_MORE_LIMITS and PROCESS_RGROUP_PASSED, DISK_SVC_IDENTITY with `struct block_identity`, AGENT_SERVICE_REFUSED with `struct agent_service_refusal` (services' refusals in an agent's record), the LOGIN_FLAG_DISK_* reasons, FILE_PRIVATE on SYS_DIR_CREATE and FILE_BENEATH_MKDIR, FILE_UNLINK_LINK, and the rest `check` lists (apps built for v1.8 are refused by older kernels, so none silently loses FILE_PRIVATE;
kovalen.h's struct file_save grew uid and gid: rebuild apps that use it): every enum value and
`#define`d number in the app-facing headers (hex and macros over several
lines too), one-argument macros at sample arguments (`EXIT_SIGNALED`,
`SIGNAL_BIT`), string macros (`WM_PORT_NAME`, as a hash of the text),
and every structure's size, alignment, field offsets and field types (a
hash of the type as the compiler spells it, so a same-size change of
type is caught; members of an anonymous union or structure too, K1243). The compiler reads them (`tools/app_interface.py`, via
clang), not a text search, so a value without an explicit `= n` is
caught too. Every kernel build checks the headers against every lock.
Adding an entry is fine, since apps built earlier never use it; the
build lists additions no lock holds yet, and a release kernel refuses
them: `tools/app_interface.py freeze-additions` writes the next
`v1.N.lock`, checked from then on like `v1.lock`, so what ships is
always frozen. Changing or removing one fails
the build and names the entry, because it would break the apps built for
that version. Counts may grow: `SYS_COUNT`, when system calls are
added (an app never passes it), `PROCESS_SPAWN_ALL_FLAGS` with a new
spawn flag, and `AGENT_LAST` with a new agent operation (K1433). And one limit may be raised:
`WM_WINDOWS_PER_PROGRAM` (8 in version 1, 32 now: the owner's decision,
25 December 2026). A program built for
the lower number stays inside it - the window library it linked keeps a
table of that size and refuses the window past it itself (-EMFILE) - and
no program may rely on being refused at the limit; a program that talks
the window protocol itself checks every WM_CREATE's answer (-EMFILE: its
own 32; -EDQUOT: its 8 screens of pixels, or the 12 screens all the
programs of its account share (`WM_ACCOUNT_SCREENS`); -ENFILE: the desktop's table
is full but for the few slots kept for the system's own windows, the
file chooser and the root dialog among them).

The app-facing headers are `src/abi/` (system calls, files, processes,
threads, memory, signals, clocks, pipes, sockets, network, sound,
display, input, clipboard, log, exceptions, camera, the program mark) and
`user/wm/protocol.h`, and since v1.2 (K889) every other header
`<kovalen.h>` pulls in: volumes, Disks, the System Monitor's statistics,
the hardware information and sessions - an app can use them, so they
can't change under it. The hardware information's answers grow by the
rule below ("Structures that grow"), so their sizes may grow; their
fields' offsets and types are locked like everything else. Since audit
14 the security operations any app may call (`src/abi/security_app.h`:
SECURITY_STATUS, PLACES, CHECK_EXEC, REPORT, APP_LIST, APP_CHECK and
RANDOM_FOLD, with their structures; Settings, the file chooser and the
installer use them) and the agent calls (`agent.h`: an agent's own
identity, grants and action records, docs/AGENTS.md) are part of it too;
they are frozen in v1.7. Only the service
channels (`accountservice.h`, `netservice.h`, `init.h`, and `security.h`'s
root and service operations: ALLOW, DISALLOW, EVENTS, the app install
steps, SERVICE_WAIT, DONE, LOG_ANCHORS) are not part of it: those
programs ship in the image with the kernel and change with it. Their
system call numbers are still locked, since a number is never reused.
`tools/app_interface.py check` also names every `#define` in these
headers it could lock as none of its kinds, so a new kind of macro can't
drop out of the lock unseen; initialisers (a GUID's bytes), macros of
several arguments and strings over several lines are locked (audit 14).

**The minor number (K889).** Additions are frozen as `v1.1`, `v1.2` ...,
and `KOVALEN_NOTE_ABI_MINOR` in `src/abi/program.h` is the newest of them
this kernel runs (3 now). Every program carries the one its start files
were built with in a second note beside the mark (`KOVALEN_NOTE_MINOR`;
crt0 and Kovalen's musl crt1 write it, so C, Lua, Rust and C# apps all
get it by being rebuilt). The loader refuses a program of the newest
version whose minor number is above the kernel's (-ENOEXEC), and the
installer says "update Kovalen first": an app built for additions an
older Kovalen lacks no longer starts there only to see its new calls fail
one by one. A program without the note - every one built before it -
counts as minor 0 and runs as before; a program of an older version runs
whatever its minor number. `tools/app_interface.py check` fails when
`KOVALEN_NOTE_ABI_MINOR` is not the newest lock's number, and
`freeze-additions` says to raise it (with the two start files) when it
writes a new lock. The kernel test
`elf_minor_note_refuses_additions_this_kernel_lacks` checks the rule and
that today's start files carry today's number; `bad-minornewer.kapp`
checks the installer.

**Meaning is frozen too.** Within a version, a field, a flag, an
operation or a call never changes what it means: the same arguments
give the same kind of answer, the same errors for the same reasons, and
a field keeps its unit and its range. The lock can only see numbers and
layouts, so this half is checked by behaviour:
`src/proc/abi_probe_test.c` runs `abiprobe` (every version 1 call
family: results, main errors, the reserved rule row by row) and three
programs built from pinned version 1 sources that include nothing of
today's tree (`tests/abi-v1/`, built at test time; `abiv1more`, K889,
makes every version 1 call an ordinary account can make safely - about
50 of them - beyond the first two's 19). A fourth, `abiv1era` (K463),
is `abiprobe` itself as built while the interface was version 1 alone:
`tests/abi-v1/era.sh` builds it from commit 8b49635 (the last before
v1.1.lock) with that tree's own headers, library, start code, linker
script and build rules, and it must still pass its default checks and
the reserved rule on today's kernel. It needs that commit in the build's
git history (any clone not cut shallower than 29 December 2026; else
`KOVALEN_ABI_V1_FETCH=1` fetches that one commit); without it the image
leaves it out and the test says it was skipped. Checks there are
only ever added; a changed meaning is a breaking change.

**Structures that grow.** A structure a call fills in may grow within a
version only the way `abi/hwinfo.h` ("GROWING WITHOUT BREAKING") grows
its answers, and this is the rule for every structure that grows:

* it starts with its size and its layout version (a header), or the
  call takes the caller's size;
* new fields are only ever added at the end;
* a caller with an older, smaller structure gets the start of it,
  exactly the fields it knows, and the version that layout had;
* a caller on an older kernel sees a smaller size or version and treats
  the fields past it as absent.

A structure without such a size (most of version 1's) never grows: a
new field means a new operation or a new structure.

**A breaking change** is a new version: write `vN.lock`
(`tools/app_interface.py freeze N`) and raise `KOVALEN_NOTE_ABI`. The
kernel keeps running version N-1 programs until `KOVALEN_NOTE_ABI_MIN` is
raised past it. The loader refuses any program outside
`KOVALEN_NOTE_ABI_MIN..KOVALEN_NOTE_ABI`.

**In app.conf:** `requires = N` says which version the app needs (1 if
not given). Before unpacking anything, the installer
(`user/lib/apppackage.c`) refuses, in words:

* an app that needs a newer interface than this Kovalen runs: "update
  Kovalen first";
* one built for an interface this Kovalen no longer runs: "get a newer
  version of the app";
* a program with no Kovalen mark;
* a program whose mark says a newer interface than its `requires` (an
  inconsistent package).

`tests/make-kapps.py` builds one hostile package for each case, and
`src/proc/kapp_test.c` checks that each one is refused.

### Reserved fields and unused arguments (G4)

So that a field or an argument can be given a meaning later without an
old program's leftovers being read as one:

* **Reserved fields in structures a program passes in must be 0**, and
  so must flag bits that are not defined: anything else is `-EINVAL`.
* **Arguments a header's table gives as `0` must be 0**, for example
  `MEMORY_UNMAP`'s third (`-EINVAL` otherwise). Every library (Kovalen's
  `syscallN`, musl's `KVn`) passes them as 0.
* **Reserved fields the kernel writes are 0.**
* **Registers past an operation's arguments: pass them as 0.** Every
  Kovalen library does (`syscallN`, musl's `KVn` and `__syscallN`).
  Whether the kernel checks them depends on the call, and in version 1
  that is frozen as it is (K461):
  * **refused** with `-EINVAL`: `SYS_HWINFO` (the fifth register),
    `SYS_DISK`, `SYS_STATS` and `SYS_VOLUME` (the fourth and fifth),
    `SYS_ACCOUNT` (the fifth, and an operation above 32 bits),
    `SYS_INPUT_CONFIG` (the third to the fifth), and every operation of
    `SYS_AUDIO`, `SYS_LINK` and `SYS_POWER_POLICY`; `SYS_CLOCK`'s
    `CLOCK_OP_SET`, `CLOCK_OP_ZONE` and `CLOCK_OP_SET_ZONE`;
    `SYS_SECURITY`'s `SECURITY_RANDOM_FOLD`. `abiprobe reserved` has rows
    for each of these calls; plain `abiprobe` checks that `SYS_GETPID`
    and `CLOCK_OP_GET` ignore them.
  * **ignored**, as on Linux: every other call and operation. musl's
    thread start code (`src/thread/x86_64/clone.c`) makes three-argument
    `SYS_THREAD` calls that leave the fourth and fifth registers as they
    were, and `SYS_THREAD` ignores them.

  A new call or operation refuses them, as the newer ones above do:
  `SYS_FILE_TIMES` and `SYS_CAMERA` (the fifth) and
  `SYS_CLIPBOARD_HISTORY` (the fourth and fifth).
  `tools/syscall_contract.py show` lists, per call, the registers its
  handler compares with 0 (the system call contract, below).
* **Two documented exceptions in version 1**, kept because musl passes
  Linux's own structures through:
  * `struct signal_stack.reserved` is the padding of Linux's `stack_t`;
  * `memory_map_request.handle` and `.offset` with `MEMORY_ANONYMOUS`
    carry mmap's `fd = -1` and its offset.

  Both are ignored.

A new operation or structure follows the rule from the start.

### The system call contract (K1713)

How many arguments each system call takes is written in two places: the
call's comment in `src/abi/syscall.h` and the signature lines of its own
header. The kernel's handler for it (`src/proc/syscall.c`'s
`syscall_table`) is given all five registers. `tools/syscall_contract.py`
ties the text to the code, so they can't drift apart again as they did
for `SYS_SECURITY` (K1710: documented with four arguments, read as five):

* **`syscall.h`**: the comment after `SYS_X = n,` starts with the
  argument list: `(int handle, void *buffer, size_t size)`, `()` for
  none, `[, flags]` for optional trailing arguments (they count: the
  kernel reads them). No `...`: the count is written out.
* **Signature lines** in any `src/abi` header: a comment line starting
  `SYS_X(`. If its first argument is an operation constant
  (`SYS_NET(NET_INFO, struct net_adapter_info *out, size_t max)`) it
  describes one operation and may use fewer registers, never more; if
  it is a plain name (`SYS_AUDIO(op, a, b, c, d)`) it is the general form
  and gives the full count.
* **The handler**, read by clang (the table by index, the handler's body
  as a syntax tree): a parameter is an argument when the body uses it
  for something; one it only discards (`(void)p;`) or compares with 0
  (the "must be 0" refusals above) is not. The count is the last
  argument's position; the registers after it are *refused* (compared
  with 0) or *ignored*.

The rule: `syscall.h`'s count and every general signature equal the
handler's count, every operation's line is at most that. A call without
a handler or an argument list fails too. `syscall_contract.py check`
runs in `make host-tests` and before a release kernel is linked;
`show` (or `show --json`) prints the contract: per call its number,
handler, arguments (with a pointer flag read from the text), count and
refused registers. Not checked yet (PLAN.md K1726): each operation's
count against the branch that runs it, pointer sizes, and per-operation
refusals. A mismatch is fixed where it is wrong; a change to what the
kernel reads changes the interface, which only the owner decides.

### Additions since version 1 was frozen

Additions keep version 1 (old apps never send or expect them):

* **`WM_EV_SETTINGS` (126)**, `struct wm_ev_settings`: the person's
  system-wide choices (`struct system_choices`, 20 bytes: theme, accent,
  scale, text size, reduce motion, focus ring, week start, date format,
  temperature unit, agent requests; K481; high contrast, in what was the
  first reserved byte, TK9). An app built before TK9 checked that byte
  was zero, so while high contrast is on its library refuses the
  message and the app keeps the choices it had (it would not draw in
  high contrast anyway); rebuilt against this SDK it follows. The desktop sends it right
  after `WM_EV_WELCOME` and again on every change. A kui app follows it
  without code; another app reads `wm_system_choices()` (after
  `wm_connect()`, or once a window is open) and handles
  `WM_EVENT_SETTINGS`. Values outside `system_choices_valid` are
  refused by the library, so an app only ever sees valid ones.
* **`WM_SET_SIZE` (24)**, `struct wm_set_size`, through
  `wm_window_set_size()`: an app asks for its window's contents at a new
  size (a new scale, say). The desktop keeps the window on the screen and
  leaves a maximized or full-screen one as it is.

* **The system file chooser (TK5a)**: requests `WM_CHOOSE_PATH` (25),
  `WM_CHOOSE` (26), `WM_SAVE_FINISH` (27); events `WM_EV_CHOSEN_PATH`
  (127), `WM_EV_CHOSEN` (128, with the file's handle), `WM_EV_SAVED`
  (129). Through `wm_choose()` / `wm_save_finish()` and the events
  `WM_EVENT_CHOSEN` / `WM_EVENT_SAVED` (wm.h), or `kui_choose()` /
  `kui_save_finish()` in a kui app. The messages and their rules are in
  wm/protocol.h, "THE SYSTEM FILE CHOOSER". A Save's handle is WRITE
  only; close it before `wm_save_finish`, or the commit fails with
  -EBUSY. Requests 28-31 and event 130 are the chooser's own (portalk);
  the desktop ignores them from any other program.
* **Root work (TK5c)**: `wm_ask_root(window, request, action, argument,
  option)` asks the desktop for one of the system's root jobs
  (`WM_ROOT_INSTALL_APP` with the .kapp's whole path, which the person
  must be able to read; `WM_ROOT_UNINSTALL_APP`, `WM_ROOT_CREATE_ACCOUNT`,
  `WM_ROOT_DELETE_ACCOUNT` with the name; `option` true deletes the data
  or the home too). The system's root dialog asks the person for root's
  password; the app never sees it. The answer is `WM_EVENT_CHOSEN` with
  mode `WM_CHOOSE_ROOT` and a status only: 0 done, -ECANCELED, -EIO (the
  job failed; the dialog said why), -EBUSY (a root dialog is open
  already), -EINVAL, -EPIPE. Nothing else can be run as root this way;
  wm/protocol.h "ROOT WORK" has the rules.
* **The Magnifier (December 2026)**: `WM_MAGNIFY` (36, `wm_magnify()`)
  and the event `WM_EV_MAGNIFIER` (134, `WM_EVENT_MAGNIFIER`) are the
  system Magnifier's own: the desktop draws the lens and refuses the
  request from any program but `/bin/magnifier` it started, run by the
  person (wm/protocol.h "THE MAGNIFIER", docs/MAGNIFIER.md). An app has
  nothing to do for the lens: it magnifies the screen as it is.
* **A bigger clipboard (December 2026)**: `CLIPBOARD_ITEM_LIMIT` (64 MB
  per format) and `CLIPBOARD_TOTAL_LIMIT` (128 MB per clip) are the
  kernel's limits now; v1's `CLIPBOARD_ITEM_MAX` / `_TOTAL_MAX` (4 / 8
  MB) stay as they were frozen, so apps built before never store more
  (they read any size). A big clip can also get -ENOMEM when RAM is
  short (all clips together hold at most a quarter of it). Files of any
  size go by their paths (`CLIPBOARD_FILES`). The bridge has
  `KVW_CLIP_ITEM_LIMIT`; Rust's `clipboard::ITEM_MAX` is 64 MB.
* **Snip (December 2026)**: `WM_SNIP` (37, `wm_snip()`) and the event
  `WM_EV_SNIP` (135, `WM_EVENT_SNIP`) are the system Snip's own: the
  desktop freezes the screen, the person chooses, and only the chosen
  part goes to `/bin/snip` it started, run by the person (wm/protocol.h
  "SNIP", docs/SNIP.md). No app can read the screen. `png_write.h`
  (`png_write_xrgb`) saves any picture as a PNG.
* **The on-screen keyboard (December 2026)**: the window flag
  `WM_FLAG_NO_FOCUS` (bit 2; `WM_FLAGS_ALL` is today's set, while
  `WM_FLAGS_KNOWN` stays version 1's): a click never makes the window
  active, so the keys stay where they were (a palette may use it too).
  `WM_KEYBOARD_START` (35, `wm_keyboard_start()`) asks the desktop to
  start or show the system's Virtual Keyboard; any app may send it.
  `WM_KEY_SEND` (33) and `WM_DOCK` (34), with the event
  `WM_EV_KEY_TARGET` (133), are the keyboard's own: the desktop refuses
  them from any program but the system's `/bin/vkeyboard` it started
  itself (wm/protocol.h "THE ON-SCREEN KEYBOARD", docs/VKEYBOARD.md). A
  key it types reaches an app as an ordinary `WM_EV_INPUT`, sent as the
  longer `struct wm_ev_input_from` with `origin` WM_INPUT_FROM_KEYBOARD;
  the library gives it as `wm_event.input_origin` (an app built before
  reads the first part only, and every key still works).
* **Live islands (K1310 step 2, 31 December 2026)**: `WM_ISLAND_SET`
  (42, `struct wm_island_set`, exactly 256 bytes) and `WM_ISLAND_CLEAR`
  (43, `struct wm_island_clear`), with the event `WM_EV_ISLAND` (137,
  `struct wm_ev_island`), and the constants `WM_ISLAND*` (kinds message,
  progress, reminder; flags ongoing, urgent; `WM_ISLAND_BUSY`,
  `WM_ISLAND_NO_PROGRESS`, `WM_ISLAND_NO_TIME`, the limits, the events'
  `WM_ISLAND_EV_*` and the refusals' `enum wm_island_rule`). Through
  `wm_island_set(id, &island)` / `wm_island_clear(id)` and the event
  `WM_EVENT_ISLAND` (`e.island`: id, what, button, error, rule) in wm.h:
  a program keeps up to 4 islands, each changed in place by its id, with
  a progress ring ("64% · 3 min left"), up to 2 buttons whose presses
  come back as events, and a reminder kind; they go when the program
  ends. `wm_island_check()` and `wm_island_rule_text()` (wm/island.c)
  are the desktop's own checks, for a program that builds the message
  itself. The rules, what X does per kind, and urgency are in
  wm/protocol.h "LIVE ISLANDS" and docs/NOTIFICATIONS.md section 9;
  `notify --live` does it from a script. A program makes at most 4 new
  islands in 10 s (`WM_ISLAND_NEW_MAX`, `WM_ISLAND_NEW_WINDOW_MS`;
  `WM_ISLAND_RULE_RATE`), its new islands go to the bell only for 30 s
  after the person closes one with X (`WM_ISLAND_QUIET_MS`), and the
  island is drawn with the program's name after the title. `generation`
  in the SET and the event (the library fills and filters it) tells an
  island's lives apart. Lua and C# apps have no binding
  for notifications yet (K1323). These additions are not in a lock yet:
  they go into the next one (`tools/app_interface.py freeze-additions`).
* **Media sessions (K1310 step 3, 31 December 2026)**: `WM_MEDIA_SET`
  (44, `struct wm_media_set`), `WM_MEDIA_CLEAR` (45, `struct
  wm_media_clear`) and `WM_MEDIA_ART` (46, `struct wm_media_art`, with
  shared memory), the event `WM_EV_MEDIA` (138, `struct wm_ev_media`),
  the constants `WM_MEDIA_*` (states, `WM_MEDIA_CAN_*` controls, the
  text sizes, `WM_MEDIA_TIME_MAX`, `WM_MEDIA_ART_MAX` 128,
  `WM_MEDIA_SESSIONS_MAX` 16, `WM_MEDIA_REDRAW_HZ`,
  `WM_MEDIA_PAUSED_KEEP_MS`, `WM_MEDIA_NEW_MAX` 4 in
  `WM_MEDIA_NEW_WINDOW_MS` 10 s (new sessions; the rules
  `WM_MEDIA_RULE_SWITCHED_OFF` and `WM_MEDIA_RULE_RATE`, review 3), the events' `WM_MEDIA_EV_*` and
  `WM_MEDIA_FROM_*`) and `enum wm_media_rule`; `wm_media_check()`,
  `wm_media_art_check()`, `wm_media_rule_text()` and `wm_media_fit()`
  (wm/island.c). Through `wm_media_set(&media)`, `wm_media_art(track,
  pixels, w, h, stride)`, `wm_media_clear()` and the event
  `WM_EVENT_MEDIA` (`e.media`: what, origin, position_ms, error, rule) in
  wm.h, and in kui 1.14 `kui_media_listener(app, msg)` (KUI_WHAT_MEDIA):
  what a program plays is shown on the media island and the person's
  presses there and their media keys come back (docs/NOTIFICATIONS.md
  section 10). Lua and C# have no binding yet (K1373). Not in a lock yet.
* **Ended from outside (kui 1.15, audit 18 H1, 2 January 2027)**:
  `kui_on_terminate(app, msg)`, `kui_app_on_terminate(app)`,
  `kui_app_terminate(app)` and `KUI_WHAT_TERMINATE` (36): the shutdown or
  Task Manager's End (SIGTERM) reaches a kui app as one last message, on
  its own thread, and the app then ends as a close would - the moment to
  keep unsaved work for recovery (docs/TOOLKIT.md, 1.15). kui installs the
  SIGTERM handler only for an app that asks. Not in a lock yet.

## 2. The SDK: `make app-sdk`

```bash
make app-sdk
```

This builds what a musl app links against, then writes
`build/app-sdk.mk`:

* Kovalen's musl: its headers, `libc.a`, and the `kovalen-musl-gcc`
  wrapper. Programs built with it are static, carry the Kovalen mark and
  have stack canaries (`-fstack-protector-strong`, set from the kernel's
  random start bytes; audit 14) (docs/MUSL.md). When the system says RAM
  is short (SIGMEMORY), musl's malloc already gives freed memory back;
  an app drops its own caches from its main loop, not in the handler
  (malloc and free are not async-signal-safe).
* The bridge, `libkovalen-musl.a`: windows, drawing, sound and settings
  for a musl program (docs/MUSL.md section 3.1), Kovalen UI (`kui/kui.h`,
  docs/TOOLKIT.md), the reference-picture check (`golden.h`) for an
  app's self-test, and the transfer client (`transfer/client.h`,
  `transfer/batch.h`; below).
* FFmpeg's and dav1d's static libraries (docs/MUSL.md section 8.5).
  `tools/fetch_ffmpeg.sh` and `tools/fetch_dav1d.sh` fetch them into
  `external/` and check their checksums. Some old formats are left out
  on purpose (K1164: RealMedia, Indeo, Sorenson, Cinepak, H.261, VP6/VP7
  and others); `av_removed.h` (header-only, on `KOVALEN_MUSL_CFLAGS`'s
  path) gives the sentence that names such a file's format, so an app
  says why instead of FFmpeg's generic "invalid data".

`build/app-sdk.mk` (rules in `user/musl/sdk.mk`) is a file of make
variables. **Every path in it is absolute**, so an app repository simply
includes it:

| Variable | What it is |
|---|---|
| `KOVALEN_ROOT` | this checkout |
| `KOVALEN_COMMIT` | its commit, with "(with local changes)" if the tree is dirty |
| `KOVALEN_MUSL_CC` | the compiler |
| `KOVALEN_MUSL_CFLAGS` | flags for a program using the bridge's headers |
| `KOVALEN_MUSL_LIBS` | the bridge; link it last |
| `KOVALEN_MUSL_DEPS` | files whose change means relinking, for rules |
| `KOVALEN_MUSL_SYSROOT` | musl's `include/` and `lib/`, for an app that ships them (Kovalen-apps' `tcc`) |
| `KOVALEN_MAKE_KAPP` | `python3 tools/make_kapp.py`, taking `FOLDER OUT.kapp` |
| `MUSL_VERSION`, `MUSL_COPYRIGHT` | musl's version and licence file |
| `FFMPEG_VERSION`, `FFMPEG_SHA256` | the FFmpeg release and its tarball's checksum |
| `FFMPEG_CFLAGS`, `FFMPEG_LIBS`, `FFMPEG_DEPS` | to compile and link against FFmpeg |
| `FFMPEG_LICENSE`, `FFMPEG_LGPL` | FFmpeg's `LICENSE.md` and `COPYING.LGPLv2.1` |
| `DAV1D_VERSION`, `DAV1D_SHA256`, `DAV1D_COPYING` | the same for dav1d |
| `KV_TLS_LIBS`, `KV_TLS_DEPS` | TLS (`kv_tls.h`, docs/TLS.md): `libkvtls.a` (kv_tls and Mbed TLS) with the bridge; link it last |
| `MBEDTLS_VERSION`, `MBEDTLS_LICENSE` | Mbed TLS's version and its licence file |
| `KOVALEN_RUSTC`, `KOVALEN_CARGO` | rustc and cargo making Kovalen programs from Rust (docs/RUST.md): Rust's stock `x86_64-unknown-linux-musl` standard library linked against Kovalen's musl. They need rustup's tool chain on the PC only when an app uses them |
| `KOVALEN_RUST_CHECK` | `tools/rust_check_program.sh PROGRAM LIBC.A [BRIDGE.A]`: the Kovalen mark, Kovalen's musl, static, W^X, no raw system call outside musl (and the bridge, for a program with windows; docs/RUST.md section 3.3) |
| `KOVALEN_RUST_NOTICES` | `tools/rust_notices.sh OUT`: the licence notices a package with a Rust program carries (Rust's std, LLVM's libunwind, musl; docs/RUST.md section 6) |
| `KOVALEN_RUST_LICENCES` | `tools/rust_licence_check.py MANIFEST PACKAGE [--list FILE] [--notices DIR] [--accept CRATE=LICENCE]`: every crate the program links, its licence checked against PLAN.md section 7 (the build stops otherwise), the list, and `DIR/crates.txt` with each crate's licence texts for the package (docs/RUST.md section 10) |
| `KOVALEN_MUSL_LIBC`, `KOVALEN_MUSL_BRIDGE_LIB` | musl's `libc.a` and the bridge `libkovalen-musl.a`: the check's `LIBC.A` and `BRIDGE.A` |
| `KOVALEN_MUSL_BRIDGE` | the bridge's folder; the kovalen-window crate's build script links it from there (set it in the environment of `KOVALEN_CARGO`) |
| `KOVALEN_RUST_CRATES`, `KOVALEN_RUST_WINDOW_CRATE` | winit, softbuffer and raw-window-handle with Kovalen's back ends (`build/rust/crates`, made by `make rust-sdk`), and the kovalen-window crate (`user/rust/lib/kovalen-window`): a Rust program with windows (docs/RUST.md sections 8 and 10) |
| `KOVALEN_KUI_LUA`, `KOVALEN_KUI_LUA_NOTICES` | the Lua runner an app written in Lua carries as its program, and its licence notices (Lua's, musl's): "Apps in Lua" below |

The file is rewritten only when its contents change, so an app's rules
can depend on it. An app that links FFmpeg statically must carry
FFmpeg's licence and a note saying where the exact source is and how to
relink it (LGPL 2.1, section 6). The Video Player's `SOURCE.txt.in` is
the model for that note.

**Copies, moves and deletes** go through transferk, the session's
transfer service (docs/TRANSFERS.md), as Files and the desktop do: the
job survives a power cut, a file that fails is set aside with its reason
while the rest goes on, and the person sees, pauses, stops and decides
it in the Transfers window. `transfer/client.h` is the protocol's calls
(`tc_connect`, `tc_job_new`, `tc_list`, `tc_files`, `tc_control` - also
`TX_UNDO` and `TX_CANCEL_REMOVE` - `tc_sums`, `tc_left`, `tc_wait`; each tc_client
is one connection, one per thread; `tc_job_new` with `TJ_CHECK` checks a
folder, its one source, against a b2sum list, its destination, and
`tc_left` lists the files that differ or are missing; a job an agent
asks for waits in state `TX_ASKING` until the person answers with
`TX_ALLOW` or `TX_DENY`, person-only requests, and a refusal names its
rule, such as `TX_RULE_GRANTS` for a path outside the agent's grants,
docs/TRANSFERS.md section 16);
`transfer/batch.h` takes any list of items, splits it into transferk's
jobs, follows them and says where every item went (`tb_run`), and names
a copy so nothing waits (`tb_free_name`). Both are in the bridge:

```c
#include "transfer/batch.h"
struct tc_client c;
if (tc_connect(&c) == 0) {               /* through the desktop          */
    struct tb_item it = { .source = "/home/me/a.txt", .dest = "/disk",
                          .op = TJ_COPY, .conflict = TJ_ASK };
    struct tb_batch b = { .items = &it, .count = 1 };
    tb_run(&c, &b);                      /* b.waiting: set aside for you */
    tc_close(&c);
}
```

An app may only ask; transferk and the kernel decide (an agent's jobs
wait for TR6's grants, docs/TRANSFERS.md section 6). The `transfer`
command is the same from the shell.

An app that links `KV_TLS_LIBS` carries Mbed TLS's licence
(`MBEDTLS_LICENSE`, Apache-2.0) in its package. It gets TLS 1.2/1.3 with
the system's root list and checks it can't switch off (docs/TLS.md
section 4): `kv_tls.h` has no option to skip a certificate or name check.

### The package

An app is a folder:

* `app.conf` (strict; `user/include/appconf.h`): `name`, `version`,
  `program`, `title`, `icon`, `description`, optionally `terminal`,
  `requires` (section 1), `selftest` (section 3), `network` (below) and
  `category`: `system`, `media`, `office`, `accessories` (the default) or
  `games` - where the Start menu and the desktop's right-click Open >
  list the app.
  `title` and `description` must be UTF-8 without invisible characters
  (controls, no-break or odd spaces, zero-width or direction marks, the
  soft hyphen, a byte order mark: `appconf_invisible`). A title that
  looks like a system app's, another app's, a system program's or a
  word like "Kovalen" or "administrator" is not shown in the microphone
  and camera questions and the indicator: there the app is named by its
  `name` (docs/AUDIO.md, K670).
* The program.
* Anything else it needs, such as its icon, `defaults/` and `licenses/`.

`KOVALEN_MAKE_KAPP FOLDER OUT.kapp` packs it. The result is the same
bytes at every build. The installer (`user/programs/kondensar/install.c`)
puts it in `/InstalledApps/NAME/` and hashes the folder. The kernel then
checks that hash at every start of the program.

An installed app runs by its name: for a bare name, `process.c` looks in
`/bin` first, then in the installed apps. So Files, Search and drag and
drop start it just as they start a system program, and so do the
shells (K655): typed in the Terminal (`wordcraft-cli --version`, no
`run` needed) or in kosh, with exactly `run`'s checks - the spawn's, so
the hash rule, the file's permissions and the network line decide - and
Tab completes the installed apps' names (kosh keeps the list it
fetched for 2 s, K1446: an app installed less than 2 s ago may not
complete yet; it starts all the same, the kernel finds it). An app's name must not be a
program in `/bin` nor one kosh keeps for itself (its built-ins `cd`,
`exit`, `help`, `jobs`, `unset` and its words `install`, `uninstall`,
`apps`, `search`, `hw`, `boot`: `src/security/shell_names.h`); the
installer refuses those. For an app installed under such a name
before that rule, /bin's program or the shell's own command runs and
the shell says which app it hid and how to start it (its path, or `run
NAME` in the Terminal); a kosh word whose name is also an app's is
refused, naming both.

**The network line (G7, docs/AI.md FR-05).** An app says whether it
uses the network:

```
network = yes        # it does
network = no         # it never does
```

The kernel reads this line itself, at every start of the app's program,
from the folder the hash rule has just checked
(`src/security/apps.h`, THE NETWORK LINE; `src/net/netaccess.h`):

* `network = no`: the app gets no IP socket (`SOCKET_CREATE`, TCP and
  UDP, loopback included) and no ping (`NET_PING`): `-EACCES`. The
  first refusal of each process is written to the kernel log and the
  security log; `net status` counts them all. A program the app starts
  is refused too, even one from `/bin`: otherwise the app would only have
  to start `/bin/fetch`. A socket handle given to it by a program that
  has the network still works (that program chose to share it).
* `network = yes`: the network as usual.
* No line: the network as usual **for now** (the owner's decision, G7:
  nothing that works today breaks). The kernel log says once per app
  per boot that the app should declare it. A later version may refuse
  undeclared apps, so every app should have the line.
* A line the kernel can't read (twice, another word, a damaged file):
  no network. The installer refuses such a file anyway.

The check is made once per socket, when it is made: the answer cannot
change while the program runs, so nothing is checked per packet.

**What an app uses is counted, and root may cap it** (G7b;
`src/net/netlog.h`): every byte an app's programs send and receive is
counted for the app - all its processes together, and programs it starts
from `/bin` too - and shown by `net apps`. Root may cap an app at so many
bytes an hour to and from other machines (`net cap APP SIZE`). Over the
cap the app's sends fail with `-EDQUOT` ("over its quota") until the hour
starts over: a program should report it and wait, not retry in a loop.
What it receives is never dropped, and talking to this machine itself
(127.0.0.1) is never capped.
Programs in `/bin` are the system's and keep the network. An older
Kovalen's installer does not know the line and refuses the package
("an unknown key"); install it on this version or later.

A settings default under `/res/defaults` is part of the image, so an app
does not get one. It has its defaults built in, as settings already
allows (`settings_get_*` with a default value). Its user settings go to
`/config/NAME.conf` as usual.

### Apps in Rust

A Rust program is built with `KOVALEN_CARGO` (or `KOVALEN_RUSTC`),
checked with `KOVALEN_RUST_CHECK` and `KOVALEN_RUST_LICENCES`, and packed
with its notices (`KOVALEN_RUST_NOTICES` and the licence check's
`crates.txt`). One with windows (winit and softbuffer) first runs
`make -C $(KOVALEN_ROOT) rust-sdk`, which makes the patched crates and the
bridge; apart from `app-sdk` so that an app without Rust never fetches
crates. docs/RUST.md section 10 has the steps, and Kovalen-apps'
`glowmoth/` (a game in a window) and `wordcraft/` (WordCraft's command
line, built unchanged from its fetched sources) are the two models.

### Apps in Lua (TK6)

An app can be one Lua script with Kovalen UI (docs/TOOLKIT.md section 8;
what a script can use is in `user/musl/kuilua/kuilua.h`). Its folder
holds only `app.conf` and `main.lua` (and other `.lua` files it
`require`s, from its own folder only, and the layout file `app.styles`
names for its style classes and templates). `apps/lua-template` is the
template to copy, `apps/lua-counter` (48 lines) and `apps/lua-todo` the
samples. Pack it with the runner as its program:

```make
$(KOVALEN_MAKE_KAPP) myapp myapp.kapp --runner $(KOVALEN_KUI_LUA) \
    --notices $(KOVALEN_KUI_LUA_NOTICES)
```

The package then holds `kui-lua` under the name of `app.conf`'s
`program` line, and `licenses/lua.txt` and `licenses/musl.txt` (the
runner is built from both). Started under that name, the runner runs
`main.lua` from its own folder and nothing else: the only arguments are
`--selftest` and, with it, `--golden-out DIR`. So a Lua app is an
ordinary app to the kernel - its hash covers `main.lua`, its
`network` line holds, its agents' records name it - and no one can run
another script with its identity. `selftest = NAME --selftest` in
`app.conf` runs the script's `app.selftest` (section 3).

While writing it, `/bin/kui-lua main.lua` runs a script in a window and
`kui-lua main.lua --selftest` tests it, on Kovalen; the host checks run
the same binding on the build machine (`make kuilua-host-test`).

A script that fails (a Lua error, a property kui refuses, over 64 MiB,
one call over 3 seconds) stops, and its window says what went wrong and
offers Quit; the reason goes to standard error, and the app exits 1.

### Apps in C on Kovalen UI (TK8b)

kui's C interface is frozen at **1.0** (23 December 2026): from then on
it only grows, so an app built against 1.0 keeps building
(docs/TOOLKIT.md section 7b). An app that uses something added later in
1.x can check `kui_version_minor()` at run time (1.1: titles, tray,
watched handles, drag and drop, more windows; 1.2: frames paced by the
screen, full screen and a hidden pointer, for players and games; 1.3:
`KUI_ALL_BUTTONS`, right- and middle-button drags on a drawing area,
`kui_msg.button` saying which; 1.4: `struct kui_scrollbar`, kui's
scroll bar for a custom element that scrolls itself, drawn and driven
by `kui_scrollbar_paint` and `kui_scrollbar_pointer`; 1.5: high
contrast, below; 1.6: scroll bars that work, `KUI_WHEEL_PASSES`; 1.7:
`kui_act_value` sets a spin box, `wheel-passes` in the catalogue, an
app's segment template owns its edges; 1.8: an on-screen keyboard's
`kui_keyboard_window`, `kui_key_send`, `kui_dock`, `kui_resize`; 1.9:
the Magnifier's `kui_magnifier`, `kui_magnify`).

**High contrast (1.5, TK9).** A person can turn on Settings >
Accessibility > High contrast. Every kui app then draws in "High
contrast black" whatever it asked for, with no code of its own: its own
theme and the accent are set aside, and **its literal colours give
way** - a `KUI_ARGB` background, edge or text colour (in props, classes,
templates) is replaced by the theme's colour for that role, a control
whose face went gets an edge, a disabled control is a green outline
with green text, and text always reads at 7:1 on what is under it. Name
colours by token (`KUI_TOK(KUI_C_...)`) and they keep their meaning
there. What is truly content - a colour swatch, a chart's series, a
label's own colour that means something - takes `KUI_CONTENT_COLORS`
(`content-colors="true"` in a layout file) and keeps its colours;
swatches, shares and pictures are never recoloured. An app's own theme
can't replace High contrast black while the person has it on: only its
sizes and fonts are used. A custom painter
(`kui_custom`) draws its own pixels, so it asks `kui_high_contrast(ui)`
and, when true, draws with the theme's tokens (`kui_get_theme`), solid
edges and no shadows or see-through fills. Test it: draw a scene after
`kui_app_follow` with `.high_contrast = true` and keep its picture.

An app in C uses Kovalen UI from the bridge: `#include "kui/kui.h"`,
compile with `KOVALEN_MUSL_CFLAGS`, link with `KOVALEN_MUSL_LIBS`.
Two folders show it, built exactly like this, with nothing from Kovalen
but `build/app-sdk.mk`:

* `apps/c-template`: the smallest whole app to copy - a window, a
  message, a self-test with a reference picture - with its `Makefile`.
* `apps/contacts`: **Contacts**, the toolkit's sample (a list of
  people, found by typing, added and changed in a dialog, deleted with a
  confirmation). It shows each part a real app needs:

  | Part | Where |
  |---|---|
  | state, view, update (TOOLKIT.md section 7) | `app.h`, `app.c` |
  | a list of thousands, drawn only where it is seen | `view_list` |
  | a dialog with fields, a problem shown under them, Esc to close | `view_dialog` |
  | reading the file off the UI thread (`kui_task_start`) | `load_work`, `loaded` |
  | saving safely, one save at a time (`file_save_atomic`, docs/SAFE_SAVING.md) | `save`, `store.c` |
  | the file read as hostile input: limits, refusals, a fuzzer | `model.c`, `tools/fuzz/kui/fuzz_contacts.c` |
  | a file it can't read is shown and never saved over | `loaded` (PHASE_BROKEN) |
  | the keyboard: Ctrl+N, Del, Enter in the list, Esc | `contacts_view` |
  | agents: allowed to find, add and change; Delete is the person's (`KUI_PERSON_ONLY`) | `view_person`, `view_dialog` |
  | the self-test: model, the window headless, pictures in both themes | `selftest.c` |

Its `Makefile` is the one to start from:

```make
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
SDK ?= ../../build/app-sdk.mk
include $(SDK)
$(OBJ)/%.o: $(HERE)%.c $(SDK) $(KOVALEN_MUSL_DEPS)
	$(KOVALEN_MUSL_CC) -O2 -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -c $< -o $@
$(PKG)/myapp: $(OBJECTS)
	$(KOVALEN_MUSL_CC) -o $@ $(OBJECTS) $(KOVALEN_MUSL_LIBS)
# then app.conf and licenses/musl.txt (MUSL_COPYRIGHT) into $(PKG), and
	$(KOVALEN_MAKE_KAPP) $(PKG) myapp.kapp
```

`make -C apps/contacts SDK=/abs/build/app-sdk.mk OUT=/abs/out` makes
`OUT/contacts.kapp`; Kovalen's own build calls it the same way. The
program carries musl, so the package carries musl's notice.

**The self-test runs on the build machine too.** Kovalen UI also builds
for the build machine (`-DKUI_HOST`), so a C app's view, update and
self-test can run there under the sanitizers, as Contacts' do
(`tests/host/contacts_test.c`, `make contacts-host-test`): the same
picture hashes as on Kovalen, as the fonts and the drawing code are the
same. Keep the few calls only Kovalen has (`kui_run_app`,
`kui_system_theme`, `golden_check`, `file_save_atomic`) in `main.c` and
a small store file, as Contacts does.

### Apps in C# (TK10: not in the SDK yet)

C# programs build in Kovalen's own tree today (docs/CSHARP.md): NativeAOT
on the build machine with the pinned .NET SDK (`make csharp-sdk`), one
static program per app linked against Kovalen's musl, Kovalen UI through
the generated `Kovalen.Kui` binding (`user/csharp/Kovalen.Kui`,
`--selftest` included). What an app outside this repository needs is not
packed yet: `make app-sdk` carrying `Kovalen.props`, `tools/kovalen-dotnet`,
the link wrapper, the check and the binding, a C# app template, and
`.kapp` packaging with .NET's licence notices (K642, K647). Until then a
C# app is built here, as the test programs are.

## 3. Testing an app: its self-test, run by Kovalen

An app is tested only through what any app has: its package, the
installer, its own program and the desktop. No code of an app is ever
compiled into Kovalen, so a change inside the kernel cannot break an
app's tests, and an app's tests cannot reach into the kernel.

The app declares its self-test in `app.conf`:

```
selftest = video --selftest
```

It follows the same rules as `terminal`: the app's own name, then plain
words. The command checks everything it can about the app and exits 0
when all of it passed.

Kovalen's **app test runner** (`src/proc/app_selftest_test.c`) takes
every package in the test host disk's `Kovalen/extapps` and:

1. installs it with `install` as root, into an apps folder of the test's
   own, exactly as the owner would;
2. starts the desktop (when there is a screen) and runs the `selftest`
   line, installed, as root (the test disk's clips are root's). It must
   exit 0 within 30 minutes;
3. answers the app's **screen probes** while it runs (below);
4. uninstalls it and checks its folder is gone.

An app without a `selftest` line is only installed and uninstalled.

**The screen probe.** An app cannot read the screen, and should not be
able to. To check that what it drew really appears, after the desktop
has composed it, the app asks the runner:

* it writes lines `X Y RRGGBB` (screen coordinates, at most 16 lines) to
  `/tmp/selftest-screen/probe.new` and renames that to `probe`;
* the runner looks at those pixels for up to a second, removes `probe`,
  and writes `/tmp/selftest-screen/answer`: `ok`, or
  `different X Y: RRGGBB` for the first pixel that differs;
* any answer other than `ok` fails the test, whatever the app's exit
  code.

The folder exists only under the runner. Outside it, an app skips its
screen checks and says so.

**Packages on the test disk.** `TEST_KAPPS="/abs/a.kapp ..."` makes
`tests/run-tests.sh` copy them to `Kovalen/extapps`. The host disk is
512 MiB, so they must fit beside the test clips (the largest today,
wordcraft.kapp, is about 28 MB).

**An app's own KTESTs.** Kovalen may keep deeper tests of an app than its
self-test can make - a KTEST that plays a game the way a person would, or
checks a converter's output byte by byte (glowmoth's
`rust_window_test.c`, wordcraft-cli's `wordcraft_test.c`, TinyCC's in
`kapp_test.c`). Such a test installs the package from the test disk
itself (`test/app_install.h`: `ktest_app_kapp`, `ktest_app_setup`,
`ktest_app_install`, `ktest_app_uninstall`, `ktest_app_teardown`), runs
the app by its name, and uninstalls it; without the package it says so
and passes. The app's repository runs it with `make test-one
KTEST=... TEST_KAPPS=...` (Kovalen-apps' `make test-glowmoth`,
`test-wordcraft`, `test-tcc`). From Kovalen-apps,
`make test-video` runs:

```bash
make -C KOVALEN test-one KTEST=app_packages TEST_KAPPS=.../build/video.kapp
```

Without `TEST_KAPPS`, the runner tests Kovalen's own sample app
(`apps/hello-window`, whose `app.conf` has a `selftest` line), so every
`make test` checks the runner itself. Kovalen's own tests never depend on
Kovalen-apps. Kovalen-apps
pins the Kovalen commit it was tested with as a submodule (`kovalen`).

## 4. What needs a new Kovalen image, and what does not

* **A change inside an app** (its `src/`, `app.conf` or tests) needs a
  new `.kapp`, nothing more. The owner installs it again, as an update.
* **A change to the SDK** needs both. That means musl, the bridge's ABI,
  FFmpeg's version, or the kernel interfaces an app uses. Kovalen changes
  first; Kovalen-apps then moves its submodule to that commit and builds
  the apps again.
