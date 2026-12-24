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
| Personalisation | `personalisation` | `appearance` |
| - Wallpaper | `personalisation/wallpaper` | `wallpaper`, `background` |
| Apps | `apps` | |
| - Startup apps | `apps/startup` | `startup`, `autostart`, `login-apps` |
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
| About | `about` | `system`, `info` |
| - Software | `about/software` | `software`, `licences`, `licenses` |
| - Hardware | `about/hardware` | `hardware`, `specs` |

Places kept for later, named in `categories.c`: VPN and Proxy under
Network, Bluetooth and Printers under Devices, Default apps under Apps,
App permissions under Privacy & Security.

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
  choice, msg)`, `tick` (once a second), `work` (one short background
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
  rootwork.c): the person types root's password in the system's window,
  never in Settings, and the page hears only the status.
- **Person-only pages.** Now that Settings is a kui app, an agent can
  read every page's meaning tree. The pages that widen what agents may
  do or weaken the computer's defences are the person's alone
  (`KUI_PERSON_ONLY` on the page's column and on its dialogs, as a
  dialog's parent is the window): AI and agents, Firewall, Privacy &
  Security, Microphone, Camera, Accounts, Sign-in & Lock, Apps, Startup apps, Network and
  Wi-Fi. An agent's action there is refused with "the element is for the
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
