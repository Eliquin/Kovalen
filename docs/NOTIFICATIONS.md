# Notifications: the islands and the bell

Kovalen's notifications (PLAN.md K1310, the owner's design and mock-ups
of 31 December 2026) pop up as **islands** that drop in from the panel,
and every one is kept in the **bell's list** on the panel. This document
is step 1 of K1310: the island surface, where it goes, its settings, and
today's notifications and the microphone/camera indicator moved onto it.
Steps 2 (richer notifications: an id updated in place, progress, buttons,
urgency, as app interface additions) and 3 (the media island for Music
and the Video Player, opening on hover) are still open.

| What | Where |
|---|---|
| The islands, the stack, the bell's list | `user/programs/desktop/notify.c` |
| The privacy island (microphone, camera) | `user/programs/desktop/micpill.c` |
| Where they go, how they move (pure) | `user/include/islands.h`, `user/lib/islands.c` |
| The settings' rules (shared with Settings) | `user/include/desktop_prefs.h` |
| Settings > Notifications | `user/programs/settings/page_notifications.c` |
| Pictures and behaviour checks | `user/programs/desktop/islandscene.c` (`desktop --selftest shell`) |
| Host checks | `tests/host/islands_test.c` (`make islands-host-test`) |

## 1. Where a notification comes from

- The desktop's own: the battery, Transfers ("Transfers done"), Calendar
  reminders, the network, the boot warning, root's recovery-key password,
  agents paused (Ctrl+Alt+Pause).
- Any program of the session: `wm_notify()` in the window library,
  WM_NOTIFY in the window protocol, the `notify` command. The sender is
  named by the subject the kernel checked (`process_subject`:
  `app:NAME`, `bin:NAME`, `path:/...`), never by what the message says;
  per-app switches (Settings > Notifications > Apps) drop a sender's
  notifications, counted.

Every notification that is not dropped goes into the bell's list (20
kept, newest first, unchanged by K1310). It also pops up as an island
unless **Show pop-up notifications** is off or **Do Not Disturb** is on
(`prefs_popup_shown`).

## 2. The island

```
   +---------------------------------------------------+
   | [icon]  Olek · Notes                          (X) |   60 px high,
   |         Are we still on for tomorrow? I can b…    |   320-480 wide
   +---------------------------------------------------+
```

The app's icon (32 px), the title in bold, one line of the body cut with
"…", and an X. Drawn on the theme's `island` colour with an `island-edge`
line, `radius-island` corners (18) and the flyout's shadow; the three
themes (dark, light, high contrast black) each give these tokens
(res/themes, user/kui/tokens.h; high contrast: black, a white edge, and
the contrast checks of tests/host/kui_test.c).

What the person can do:

| | |
|---|---|
| Pointer over the islands | every island's time stops, and the stack doesn't change under the pointer (a new one waits) |
| X | closes the island; it stays in the bell's list |
| Double-click | opens what sent it, then the island goes (below) |
| One click | nothing else (the owner: double-click opens) |
| Opening the bell | every island goes (the list shows them all); the privacy island stays |
| Clear all / a click on a row | forgets them; a waiting island of a forgotten one goes too |

**What a double-click opens.** A program's notification: the sender's own
window brought forward (pids are never reused, so a window of that pid is
the sender's), else a window of the app its subject names (`app:NAME` or
`bin:NAME` -> that catalogue entry), else that app started as the launcher
starts it. A `path:` sender, or one whose app isn't in the catalogue, has
nothing to open: the double-click does nothing and the description says
so. The desktop's own open their place: Transfers -> the Transfers window;
the battery -> Settings > Power; a reminder -> Calendar; the network ->
Settings > Network (Wi-Fi); the boot warning -> Settings > About; root's
password -> Settings > Accounts; agents paused -> Settings > Security >
Agents. Nothing a message says can choose what is opened.

## 3. The stack

At most **3** islands are up, the privacy island counted: with it up, 2
more show. The **newest is nearest the anchor** (right under a top panel):
what just happened is the first thing seen. When the stack is full the
oldest one up goes back to wait, keeping the time it had left, and comes
back when there is room, so nothing goes before it was shown its full
time. While the pointer is over any island nothing moves in the stack and
no time runs. At most 16 islands are kept up and waiting; past that the
oldest waiting one is let go (it is still in the bell's list).

## 4. Where they go

By default they **follow the panel or the taskbar**:

| Panel / taskbar | Islands |
|---|---|
| Pantheon panel at the top | top centre, under it, dropping down |
| Pantheon panel at the bottom; the Classic taskbar | bottom centre, rising above it |
| Pantheon panel at the left or the right | sliding in from that side, top-aligned (12 px under the work area's top) |

A side panel's islands are top-aligned, not centred: they read top to
bottom as under a top panel, and a stack that grows never moves the ones
already up (a centred stack would jump at every arrival).

The person can choose instead: top centre, top left, top right, bottom
centre, bottom left, bottom right (a corner keeps 12 px from the screen's
side). The **distance** from the panel (or the screen's edge where there
is none) is 0-48 px, 10 by default; the next island is 8 px further.

Islands slide in from the anchor edge over the theme's `motion.long`
(250 ms, eased out) and are clipped to the work area, so they come out
from under the panel; the others glide to their new places. With **reduce
motion** (Settings > Accessibility) there is no slide: they appear in
place. The arithmetic is `islands.h` (host-checked for every edge,
corner, distance and a few hundred thousand random work areas).

## 5. The privacy island

Whenever a program records or has the camera on - and at least 3 s after
(HOLD_MS, and the kernel's 3 s RECENT lists) - the privacy island says
who ("Recorder is using the microphone", "Camera is using the camera",
one row each, the microphone's first) with a **Stop** per row that ends
every listed stream. It is micpill.c's guarantee (docs/AUDIO.md,
docs/CAMERA.md "The indicator") moved onto the island's look: a red edge
(`privacy-edge`), a dark red badge with the red dot or the green lens, a
red Stop. It is **always first** (nearest the anchor), **never** subject
to Do Not Disturb, "show pop-ups", the duration, full screen or an X
(it has none), and it never slides (it shows at once). Root's programs and
the kernel's own streams show too. Only its look and its place (the
position and distance settings) come from the islands. The Camera and
Recorder apps have no notice of their own that repeats it.

## 6. Settings

Settings > Notifications, `[notifications]` in the desktop domain
(desktop.conf), with the rules in `desktop_prefs.h`:

| Key | Values | Settings row |
|---|---|---|
| `do_not_disturb` | bool (false) | Do Not Disturb |
| `popups` | bool (true) | Show pop-up notifications |
| `popup_position` | `taskbar` (follow), `top-center`, `top-left`, `top-right`, `bottom-center`, `bottom-left`, `bottom-right`; unknown = follow | Position (Follow the panel / Top / Bottom) and Alignment (Left / Centre / Right) |
| `popup_distance` | 0-48 (10); out of range = 10 | Distance from the panel |
| `toast_seconds` | 4-30 (6); out of range = 6 | How long a pop-up stays: 4, 6, 10, 30 s |
| `toast_until_closed` | bool (false) | ... or "Until I close it" |

The desktop reads them every 2 s; the switch, the position and the
distance are followed at once (turning pop-ups off sends the islands up
away), the time and Do Not Disturb count from the next notification.

## 7. For agents (docs/AI.md 3.1)

`notify_islands_describe` gives each island as a line: its slot (1 nearest
the anchor), kind (`privacy` or `message`), sender (the checked subject,
`kovalen` for the desktop's own), title, body, time left (ms, `paused`
while held, or `until-closed`) and its actions (`Close`, `Open NAME`;
`Stop` on the privacy island), then the waiting ones. The shell has no
meaning tree for agents yet (K680): today only the desktop's self-test
reads it, and no agent can press X, Open or Stop - those stay the
person's. When K680 gives the shell a meaning tree, the islands are read
from it, and pressing another app's island stays person-only.

## 8. Tests

- `make islands-host-test`: the settings' rules (positions, distance,
  time, hostile values) and the places and moves.
- `desktop --selftest shell` (KTEST `desktop_shell_scene_draws_as_before`):
  pictures of the islands in the three themes and at every place, mid-
  slide and with X under the pointer; the stack limit with the privacy
  island, the newest first, time running out and the bell keeping them,
  the pointer holding the stack, X, one click, two slow clicks and a
  double-click opening the sender's window, a path's notification with
  nothing to open, until-closed, pop-ups off and Do Not Disturb (the
  privacy island still up), reduce motion, the Classic taskbar's place.
- `settings --selftest`: the Pop-ups rows, what each writes, refusals.
