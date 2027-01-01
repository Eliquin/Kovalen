# Settings: the pages, their keys and the rules for a new one

Settings (`user/programs/settings`) is a kui app (TK7, December 2026):
a sidebar with the pages' tree on the left, the page on the right, one
search over every page and sub-page. This file is the contract for
anyone adding a page, and for programs and agents that open one.

## The tree

Decided with the owner (23 December 2026): sub-pages only where a
category really has parts of its own.

| Page | Key | Older keys that still work |
|---|---|---|
| Network | `network` | `net`, `internet` |
| - Wi-Fi | `network/wifi` | `wifi`, `wlan`, `wireless` |
| - Ethernet | `network/ethernet` | `ethernet`, `wired`, `lan` |
| Devices | `devices` | |
| - Keyboard | `devices/keyboard` | `keyboard` |
| - Mouse & Touchpad | `devices/mouse` | `mouse`, `touchpad` |
| Display | `display` | |
| Sound | `sound` | |
| Notifications | `notifications` | |
| Clipboard | `clipboard` | `clipboard-history`, `paste` |
| Personalisation | `personalisation` | `appearance` |
| - Wallpaper | `personalisation/wallpaper` | `wallpaper`, `background` |
| - Panel | `personalisation/panel` | `panel`, `taskbar` |
| - Desktop icons | `personalisation/desktop-icons` | `desktop-icons`, `icons`, `desktop` |
| Apps | `apps` | |
| - Startup apps | `apps/startup` | `startup`, `autostart`, `login-apps` |
| - Default apps | `apps/defaults` | `defaults`, `default-apps`, `open-with` |
| Accounts | `accounts` | `users`, `user`, `account` |
| - Sign-in & Lock | `accounts/lock` | `lock`, `sign-in`, `signin` |
| Time & Language | `time` | `datetime`, `date`, `clock` |
| - Region | `time/region` | `region` |
| Accessibility | `accessibility` | |
| Privacy & Security | `security` | `privacy` |
| - Firewall | `security/firewall` | `firewall` |
| - AI and agents | `security/agents` | `agents`, `ai` |
| - Microphone | `privacy/microphone` | `microphone`, `mic` |
| - Camera | `privacy/camera` | `camera`, `webcam` |
| Power & Battery | `power` | `battery` |
| Storage | `storage` | |
| - Trash | `storage/trash` | `trash`, `bin`, `recycle-bin`, `recyclebin` |
| About | `about` | `system`, `info` |
| - Software | `about/software` | `software`, `licences`, `licenses` |
| - Hardware | `about/hardware` | `hardware`, `specs` |

Places kept for later, named in `categories.c`: VPN and Proxy under
Network, Bluetooth and Printers under Devices, App permissions under
Privacy & Security.

### The pages added on 29 December 2026 (wip/settings-up)

- **Default apps** (`apps/defaults`, person-only): which app opens each
  of nine types of file (a file's name decides its type: "holiday.jpg"
  holding a program opens as a picture, never runs; only a file whose
  name gives no type runs when it starts like a program - K1458) (pictures, music, video, text, documents, PDF,
  archives, app packages, the rest). A choice is a built-in program
  (`bin:NAME`), an installed app (`app:NAME`) or a program chosen with
  the file chooser (`path:/...`): that one must be a regular ELF file,
  not a link, outside /bin and /InstalledApps (those are chosen from the
  lists, by name: a text file is never opened by the shell), in folders
  that are real folders owned by the person or root and changeable by
  nobody else, owned by the person or root, writable by nobody else, executable, and
  allowed by the kernel's execution control (security_check_exec) -
  anything else is refused with the rule that decided. Stored in the
  `defaultapps` domain, `[open]`; read by Files, the desktop, the Run
  box and both Open with menus (`open_command_for`, fileops); a choice
  that no longer passes falls back to the built-in app and says so. Reset
  puts every type back. Links: K893. Rules: `user/fileops/default_apps*`.
- **Trash** (`storage/trash`, person-only): the space and item count
  (walked in steps, links not followed, "at least" past 1 000 000
  entries), Open Trash (Files), Empty Trash after a question (transferk
  jobs: journaled, with Transfers' progress; refused in a program run as
  administrator), and auto-delete after 1 hour, 24 hours, 7 days or 30
  days (`[files] trash_auto_delete`, system domain), empty when the
  disk's free space is under 5, 10 or 20 per cent (`trash_when_low`)
  and keep the Trash under 1, 5, 10 or 50 GB (`trash_max_size`), the
  oldest items first (K895; all three off by default) - carried out by
  transferk itself (docs/TRANSFERS.md sections 17 and 17a).
- **Clipboard** (`clipboard`, person-only): what is on the clipboard now,
  Clear, and the history (abi/clipboard.h "THE HISTORY"): off unless
  turned on; 10/25/50/100 items plus up to 25 pinned; clear at log-out;
  Paste Again, Pin, Delete, Clear History. Never kept: what a program
  marks private (CLIPBOARD_PRIVATE) and nothing from password boxes;
  agents are refused by the kernel's gate; the items' text is drawn by a
  painter, so it is in no meaning tree (the rows say what each item is,
  not what it says). `[clipboard]` in the system domain; the desktop
  hands it to the kernel at login and on every change.
- **Notifications > Pop-ups** (K1310, docs/NOTIFICATIONS.md): show pop-up
  notifications (`popups`; off = the bell's list only), Position (follow
  the panel, Top or Bottom) and Alignment (Left, Centre, Right; only for
  Top or Bottom) - together `popup_position` - the distance from the panel
  (`popup_distance`, 0-48 px), and how long a pop-up stays (4, 6, 10 or 30
  s: `toast_seconds`, or "Until I close it": `toast_until_closed`), all in
  `[notifications]` of the desktop domain, by the rules of
  `user/include/desktop_prefs.h`. The desktop follows the place and the
  switch at once. The privacy island (microphone, camera) shows whatever
  this page says, and the page says so.
- **Notifications > Apps**: every program that has sent a notification
  (the desktop's record, `notifyrecord` domain: shown and blocked counts,
  the last time), each with a switch (`notifications` domain, `[apps]`,
  keyed by notify_key of the sender's kernel-checked subject:
  STATS_SUBJECT). Off, the desktop drops its notifications and counts
  them. A sender gone before it could be named is refused (wm_notify
  waits for the desktop's word that it was named, so `notify` in a
  script is named "bin:notify"). The switches are person-only. Rules: `user/include/notify_rules.h`.
- **About**: the Kovalen name (`[about] name`, system domain; the rule
  is system_name_check: 32 bytes, proper UTF-8, no control, invisible,
  look-alike-space, tag or bidi characters, at most 2 combining marks in
  a row, none of `< > " / \ |`), shown in About's hero, in Copy
  Details and in the desktop's About box; it is the account's (K898).
  **Software > Installed**: when Keep files set the stick up (the
  encrypted volume's creation time), else "Not recorded" (K899).
- **Desktop icons** (`personalisation/desktop-icons`, 30 December 2026,
  K1023): the icon size (small, medium, large, extra large: 32, 48, 64,
  96 px, times the system scale), the corner the icons start from, the
  distances from that corner's two edges (0-200 px; the panel is not
  counted, the icons never go under it), the gaps between the columns
  and the rows (0-100 px, the same between every two), Auto arrange or
  placed by you, and Align icons to grid (placed icons snap to a cell,
  or stay exactly where they are dropped); a preview of the screen with
  the grid and "N columns, M rows", and Reset. Stored in the desktop
  domain, `[desktop-icons]` (res/defaults/desktop.conf lists the keys
  and the defaults: medium, top left, 10 px, no gaps, placed, aligned -
  the grid of before). The desktop follows within two seconds; its
  wallpaper menu's View has the size, both switches and "Icon layout..."
  (this page). The size, corner, distances and gaps may be changed by an
  agent, as the theme and accent may; Auto arrange, Align and Reset are
  person-only (they move the icons the person placed), refused by kui
  and again by the page. Rules: `user/include/desk_icons.h` (the grid's
  maths, host check `make desk-icons-host-test`). The icons' names grow
  with the size and the system scale (K1024): 13 px for small, medium
  and large at 100 % (the look of before), 16 px for extra large, and
  those times the scale, always one of the font's sizes (13, 16, 20, 28;
  `desk_label_px`); the cells' name room grows with them, so the
  preview counts what the desktop shows. Under Auto arrange an icon
  dragged onto the wallpaper takes the place in the order nearest the
  drop and the rest shift along, as on Windows (K1028); that order is
  the person's own, kept in `desktop.conf` (`[icon-order] by = custom`
  and `[icon-sequence]`, one "RANK,NAME" per icon) until a Sort by is
  chosen; icons new since then follow, in name order, and the menu's
  Sort by shows no dot while it holds.
- **The sidebar's sub-pages** (the owner's choice, 29 December 2026: D's
  bar with E's dots): an expanded section's sub-pages hang from a thin
  accent bar at the parent icon's centre line; each has a small dot
  (the accent when it is the page shown) and dimmer text, no icon.

### The Applications launcher (30 December 2026, wip/start-menu; K1030-K1034)

On the Panel page (`personalisation/panel`), before "Start again", two
sections, every control person-only like the rest of the page (an agent
reads them, its changes are refused with -EACCES; it reads the same
values with `panel --json`, key `launcher`):

- **Applications launcher**: a switch per toolbar button of the
  launcher - Home folder, Search, Settings, Lock, Power - each with the
  launcher's own icon (look/glyphs.c). Applied at once, also to an open
  launcher. **The safe minimum (K1031):** Lock and Power can be hidden
  only while the panel shows its own power menu; with that hidden they
  stay in the launcher, and their switches show on and greyed with the
  reason, so the person always has a visible way to lock and power off
  (Super+L locks regardless).
- **Launcher grid**: Columns (the most, 1-12), Spacing across (80-200
  px, icon to icon), Spacing down (92-200 px), Margin (0-60 px, beside
  the grid on both sides), and Reset to defaults (removes those four
  keys; the buttons are left as they are). The window fits the grid
  (K1033): as wide as its columns - fewer when there are fewer apps - and
  as tall as the taller of the two views, up to the room the panel's
  edge leaves; then the grid scrolls. The Pinned column and the header
  keep their layout; the window stays where the panel opens it.
  **Limit the height** (K1043): off by default (the window grows to
  the screen as above); on, **Maximum height** (260-4000 px, starting
  at 480) caps the window and the icons scroll inside it. One whole row
  always shows, in a stack too (with larger row spacing the least is
  higher). Reset to defaults takes the limit away too. While an app is
  dragged (to make or fill a stack), the grid scrolls by itself when the
  pointer is near the top or bottom edge of its rows (K1035: a row at a
  time, faster nearer the edge, at most one row every 150 ms, stopping
  at the first and last rows), and the wheel scrolls it too.

The keys, in `desktop.conf` `[launcher]` (defaults in
/res/defaults/desktop.conf, read by user/lib/launcher_prefs.c: unknown
names skipped, numbers pulled into range, junk read as the default):

| Key | Default | Range |
|---|---|---|
| `hidden_shortcuts` | empty | names from `home search settings lock power`, spaces or commas |
| `columns` | 5 | 1-12 |
| `column_spacing` | 110 | 80-200 |
| `row_spacing` | 104 | 92-200 |
| `margin` | 25 | 0-60 |
| `max_height` | 0 (no limit) | 260-4000; 0 or less is no limit |

These are desktop settings, not part of the app interface: nothing was
added to src/abi/interface.

A key is stable: `settings network/wifi` opens that page, the page shown
last is remembered by key (`settings.conf`, `view.page`), and an agent
names the page it means by key. A key is never renamed; a page that
moves keeps its old key as an alias. `category_find` matches keys and
aliases, ignoring case.

## A page

A page is one file, `page_NAME.c`, and one line in `categories.c` (its
place and its parent). Nothing else changes: the sidebar, the search,
`settings KEY`, the remembered page and the self-test all read the
table. `struct page` (settingsapp.h):

- `name`, `key`, `aliases`, `icon`;
- `keywords`: what the search finds, `Words` or `Words=Anchor`; every
  anchor must be described on the page in any state (no device, not
  root, nothing saved), or the self-test fails - a search that jumps
  nowhere is a silent bug. A page without a natural row for an anchor
  keys a container with `part_anchor_key(name)`;
- `enter` (shown), `view` (describe it: kui re-runs it after every
  message and diffs, so a page never asks for a redraw), `update(id,
  choice, msg)` (`choice` is the byte the control's PMC(id, choice)
  carries - a segment's index, 0 for PM(id); a switch's, slider's or
  spin box's new value is `msg->value`, never `choice`: K1042), `tick` (once a second), `work` (one short background
  step; returns when to be called again), `leave` (close dialogs, wipe
  what was typed);
- `person_only`: see below.

Pages are built from the parts in `parts.c` (headings, cards of rows,
switches, choices, sliders, actions, tables, notes, the hero card) so
they all look alike and a change of look is made once. A dialog is a
`kui_dialog_open` layer; its `.msg` is the page's Cancel.

## The rules

- **Passwords and keys** are typed only into kui's system password box
  (`kui_password`: dots and a hold-to-show eye, never in the meaning
  tree, never copied, agents can't type in it). The page's own copy is
  wiped on submit, on close, on a refusal and when the page is left;
  Wi-Fi's goes only into the kernel's call.
- **Root's work** goes through the system's root dialog (`kui_ask_root`,
  rootwork.c): the person types root's password on the kernel's secure
  screen (K1400), never in Settings or any window, and the page hears only the status. A page whose
  changes are root's alone in the kernel (Firewall; Network's router
  card) shows everything read-only to anyone else and offers "Open as
  Administrator": `settings KEY` started as root by the root dialog
  (`WM_ROOT_RUN_PROGRAM`, the kernel's list of root jobs; K418, K920).
- **The firewall and the router** (K418, K920): Firewall shows the
  allowed ports, the other rules of G7b's model (block, outgoing, app,
  agent and timed rules, with their use and end; root may remove one),
  strict mode, the scan guard's blocks (root may lift one) and "Why?",
  the kernel's NET_FW_EXPLAIN answer for a question the person asks.
  Adding block, outgoing, app and timed rules is still the `firewall`
  command's (PLAN.md K1041). Network's router card trusts the router's
  MAC on the network it is on (a pinned ARP entry, K807): asked once, in
  a dialog showing the MAC; forgotten only by the person; refused claims
  by another MAC shown, with what to do.
- **Person-only pages.** Now that Settings is a kui app, an agent can
  read every page's meaning tree. The pages that widen what agents may
  do or weaken the computer's defences are the person's alone
  (`KUI_PERSON_ONLY` on the page's column and on its dialogs, as a
  dialog's parent is the window): AI and agents, Firewall, Privacy &
  Security, Microphone, Camera, Accounts, Sign-in & Lock, Apps, Startup apps, Network and
  Wi-Fi; and (29 December 2026) Default apps, Trash and Clipboard, plus
  the per-app notification switches and the Kovalen name. An agent's action there is refused with "the element is for the
  person only"; everywhere else (display, sound, personalisation ...)
  agents act as the person would.
- **Hostile input.** Counts and strings from the kernel are clamped to
  what was returned and to their arrays (`%.*s` for fixed-size names).
- **Saving often.** A slider saves at most every `SAVE_EVERY_MS` while
  it moves, and its last value from `work()`.

## Pages from apps (later)

Apps from Kovalen-apps will be able to add a page under Apps (their own
settings, through the app SDK), keyed `apps/APPNAME`. Not built yet: the
table is static today, and the design (who may add a page, what it may
describe, how it is kept from imitating a system page) is for the owner
first.
