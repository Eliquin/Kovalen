# Notifications: the islands and the bell

Kovalen's notifications (PLAN.md K1310, the owner's design and mock-ups
of 31 December 2026) pop up as **islands** that drop in from the panel,
and every one is kept in the **bell's list** on the panel. Step 1 of
K1310 (sections 1-8) is the island surface, where it goes, its settings,
and today's notifications and the microphone/camera indicator moved onto
it. Step 2 (section 9) is **live islands**: a program's island kept by an
id and changed in place, with progress, a reminder's buttons and urgency
(app interface additions), used by Transfers, Calendar and `notify`.
Step 3 (the media island for Music and the Video Player, opening on
hover) is still open.

| What | Where |
|---|---|
| The islands, the stack, the bell's list | `user/programs/desktop/notify.c` |
| The privacy island (microphone, camera) | `user/programs/desktop/micpill.c` |
| Where they go, how they move (pure) | `user/include/islands.h`, `user/lib/islands.c` |
| The settings' rules (shared with Settings) | `user/include/desktop_prefs.h` |
| Settings > Notifications | `user/programs/settings/page_notifications.c` |
| Pictures and behaviour checks | `user/programs/desktop/islandscene.c` (`desktop --selftest shell`) |
| Live islands: the protocol, its checks | `user/wm/protocol.h` "LIVE ISLANDS", `user/wm/island.c` |
| ... the library | `wm_island_set`, `wm_island_clear`, `WM_EVENT_ISLAND` (`user/wm/wm.h`) |
| ... Transfers' and Calendar's | `user/programs/desktop/transfers.c`, `calendar.c` |
| ... the command | `notify --live` (`user/programs/notify.c`) |
| Host checks | `tests/host/islands_test.c` (`make islands-host-test`) |
| A real desktop | KTEST `desktop_keeps_a_programs_live_island_and_sends_its_button_back` (`wmtest islands`) |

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

These rows are the person's alone (audit 17, M2): Do Not Disturb and the
Pop-ups card silence every app at once, so, like the per-app switches,
they are `KUI_PERSON_ONLY` in Settings and the page refuses an agent's
message again; an agent reads them in the meaning tree. Only "Send Test
Notification" is open to it.

## 7. For agents (docs/AI.md 3.1)

`notify_islands_describe` gives each island as a line: its slot (1 nearest
the anchor), kind (`privacy`, `message`, `progress` or `reminder`), sender
(the checked subject, `kovalen` for the desktop's own), `agent="NAME"`
when an agent's program sent it, title, body, a live island's
`progress=N/1000` or `busy`, `seconds_left`, `ongoing=yes`, `urgent=yes`,
time left (ms, `paused` while held, or `until-closed`) and its actions
(`Close`, `Open NAME`, a live island's buttons by their labels; `Stop` on
the privacy island), then the waiting ones, then the `hidden` live ones
(an ongoing island put away with X, or waiting for pop-ups to be allowed:
still happening, still in the bell's list).

An island sent by an agent's program is labelled on the island itself
("Agent NAME" in a small pill after the title, and "Agent · " in the
bell's row): the kernel says which agent sent the message
(`port_message_info.sender_agent`), and the name is looked up among the
person's agents (`agent_list`; one the desktop can't see is labelled
"Agent" alone). Nothing the message says sets it. This holds for
WM_NOTIFY as for live islands. The shell has no
meaning tree for agents yet (K680): today only the desktop's self-test
reads it, and no agent can press X, Open, Stop or a live island's buttons
- those stay the person's: a button press reaches its program only from
the desktop's pointer handling (`notify_pointer` -> `live_button`), never
from a message. When K680 gives the shell a meaning tree, the islands are
read from it, and pressing another app's island stays person-only.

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
- `desktop --selftest shell`, the damage (K1390): a second picture drawn
  only where damage was noted, a frame per tick, must equal a whole
  repaint after every frame - one island shown and gone at its time,
  three and X, the privacy island coming and going, pop-ups off, the
  bottom right. Every island's damage and draw test covers the island
  and its shadow (`island_reach`, desktop.h).
- `desktop --selftest shell`, live islands (section 9.7).

## 9. Live islands (K1310 step 2)

A program that said hello to the desktop keeps **live islands**: each
named by a small id of its own (0-3, `WM_ISLANDS_PER_PROGRAM`), set again
to change it **in place** and cleared when it is over. WM_NOTIFY is
unchanged and still the way to say one thing once.

```
   +-----------------------------------------------------------+
   | ( 64%)  Copying 3 files to STICK            [ Stop ]  (X) |  progress
   |  ring   64% · 3 min left                                  |
   +-----------------------------------------------------------+
   | [cal]   Design review                [Snooze 10 min] [Dismiss] (X) |  reminder
   |         in 10 minutes, 14:00 - Room 2                     |
   +-----------------------------------------------------------+
```

### 9.1 The message

`WM_ISLAND_SET` (`struct wm_island_set`, exactly 256 bytes, the port's
limit) and `WM_ISLAND_CLEAR` (`struct wm_island_clear`). Fields:

| Field | Values |
|---|---|
| `id` | 0-3, the program's own |
| `kind` | `WM_ISLAND_MESSAGE`, `WM_ISLAND_PROGRESS`, `WM_ISLAND_REMINDER` |
| `flags` | `WM_ISLAND_ONGOING` (stays until it is over, not the pop-up time), `WM_ISLAND_URGENT` |
| `progress` | progress kind: 0-1000 per mille or `WM_ISLAND_BUSY`; other kinds `WM_ISLAND_NO_PROGRESS` |
| `seconds_left` | progress kind: 0-604800 or `WM_ISLAND_NO_TIME`; other kinds `WM_ISLAND_NO_TIME` |
| `title` | 1-47 bytes, `body` 0-95, each strict UTF-8 with no control characters, zero after its end |
| `icon` | a name in /res, `[a-z0-9_-]` |
| `buttons` | up to 2 labels of 1-19 bytes; a second only with a first |
| `generation` | the program's number for this island's life (section 9.3, Generations); 0: none |
| `header.window` | 0 |

`wm_island_check` (user/wm/island.c, pure) is the one check, shared by
the desktop and the library; each refusal has a rule
(`enum wm_island_rule`) and a sentence (`wm_island_rule_text`). The
library's `wm_island_set(id, &island)` builds the message from a
zero-friendly `struct wm_island` (an unset progress or time means none),
refuses a text that doesn't fit with -E2BIG (never cut), checks it with
the desktop's own rules (-EINVAL), connects without a window if needed,
and keeps the program's connection while it has islands.

### 9.2 What comes back

`WM_EV_ISLAND` (`struct wm_ev_island`; `WM_EVENT_ISLAND` with
`e.island` in the library) says, for an id:

| `what` | When |
|---|---|
| `WM_ISLAND_EV_BUTTON` | the person pressed button `button` (0 or 1) |
| `WM_ISLAND_EV_CLOSED` | the person closed it with X, or a double-click opened the sender (the id is free) |
| `WM_ISLAND_EV_HIDDEN` | an ongoing island was put away (X on progress, pop-ups off, pushed out of a full stack); it is still kept and updated |
| `WM_ISLAND_EV_ENDED` | over by itself: its time ran out, the bell took it, a button ended it, or pop-ups were off for a non-ongoing one (the id is free) |
| `WM_ISLAND_EV_REFUSED` | the message was refused: `error` (-EINVAL, -EPERM switched off - also later, when the person switches the app off while its islands live -, -ESRCH not named, -ENOSPC the limit, -EAGAIN too many new ones) and `rule` |

Every event carries the island's `generation` (a refusal: the refused
message's).

### 9.3 Rules

- **Named and switched as WM_NOTIFY.** A new id is named by the sender's
  checked subject and asked of the person's per-app switch (a refusal is
  counted in the record as a dropped notification); an agent's program is
  labelled (section 7).
- **In place.** A SET of a known id changes its island and its one entry
  in the bell's list; it never re-animates or moves the island in the
  stack, and the island never gets narrower while it is up (the ones
  beside it would move at every percent). Redrawn at most
  `WM_ISLAND_REDRAW_HZ` (4) times a second, always the newest state;
  updates in between are not answered.
- **Limits.** 4 ids per program; programs together keep at most 24 live
  islands (the desktop keeps 24 more for its own, so Transfers always has
  room); past that `WM_ISLAND_RULE_LIMIT`. At most `WM_ISLAND_NEW_MAX`
  (4) new islands in `WM_ISLAND_NEW_WINDOW_MS` (10 s) a program, updates
  free; past that `WM_ISLAND_RULE_RATE` (-EAGAIN).
- **After X.** When the person closes a program's island with X, that
  program's new islands go to the bell's list only for
  `WM_ISLAND_QUIET_MS` (30 s): a non-ongoing one ends at once (ENDED),
  an ongoing one is hidden until its row in the bell is clicked or it is
  over. An island closed can't come straight back as a new pop-up.
- **Switched off later.** The per-app switch is looked at every 2 s while
  a program has live islands: switched off, they end (REFUSED,
  `WM_ISLAND_RULE_SWITCHED_OFF`).
- **Generations.** The library counts up `generation` each time an id is
  made anew. Events about an earlier life (a CLOSED crossing the
  program's new SET of that id) are dropped by the library, and a SET for
  an id with no island that still carries the generation its last island
  ended with (sent before the program heard) is dropped by the desktop
  without an answer.
- **Sender.** A program's island names its sender after the title, small
  and muted ("· Notes": the catalogue's name of the kernel-checked
  subject, else the subject's name), so it can't pass for one of the
  desktop's own (Transfers, Calendar), which have none.
- **Text.** The desktop's own islands' words (a file's name, an event's
  title) are made clean UTF-8 before they are sent: a broken byte becomes
  "?", a control a space, a letter cut short at the end is dropped.
  Every island's and notification's title, body, buttons, the sender's
  name and an agent's name are then shown as window titles are
  (gates_clean_text, K1350): an invisible or direction-changing
  character (a right-to-left override U+202E, a zero-width space U+200B)
  shows as U+FFFD, so no text can make itself read as another program's.
- **Over.** A program's islands go when it clears them, disconnects or
  dies; the bell's list keeps their last state.
- **The stack's order.** First the privacy island, then the desktop's
  own live islands (Transfers, Calendar), then one urgent island per
  program (a program's second urgent island queues with the rest), then
  the rest, the newest first within each. An island that becomes urgent
  or stops being urgent moves to its place - after the redraw limit, as
  any change.
- **Urgent** islands stay until closed. They do **not** pass Do Not
  Disturb or "show pop-ups" off: the person's quiet wins - unless the
  person lets that app through Do Not Disturb (K1320: Settings >
  Notifications > Apps, "Urgent ones from NAME during Do Not Disturb",
  off by default, the person's alone; `[urgent]` in notifications.conf).
  Only urgent live islands pass, never past "show pop-ups" off, and never
  an agent's program's.
- **Ongoing** islands stay until they are over; opening the bell and
  Clear all leave them (a copy still running, a reminder waiting for an
  answer). Pop-ups off or Do Not Disturb keep them hidden, in the bell's
  list, and they come back as soon as pop-ups may show again (a reminder
  is never lost for the session); their end pops up then too. Clicking
  the bell's row of a hidden ongoing island brings it back with its
  buttons. A full stack (16) lets the oldest waiting island that is over
  by itself go first; an ongoing one is pushed out only when nothing else
  waits, and comes back.
- **Changes** of ongoing or urgent wait for the redraw limit like any
  other update.
- **Owners inside the desktop** (Transfers, Calendar) hear of their
  islands after the change that caused it is complete, never from inside
  the stack's own update.

### 9.4 What X does, by kind

| Kind | X | A button |
|---|---|---|
| progress, ongoing | hides it (HIDDEN): the work goes on, the bell's row keeps updating, its end pops up again | stays (BUTTON); the program answers with an update ("Stopped") |
| progress, not ongoing ("Done") | closes it (CLOSED) | stays (BUTTON) |
| message | closes it (CLOSED) | ends it (BUTTON, then ENDED) |
| reminder | closes it (CLOSED): counts as Dismiss | ends it (BUTTON, then ENDED) |

A double-click opens the sender as for any notification (section 2) and
closes the island; on a button it is only that button.

### 9.5 The drawing

A progress island has a **ring** in the icon's place: a track
(`shell_track`, visible in high contrast) and the done part from the top,
clockwise, in the accent (the text colour in high contrast), the app's
icon small inside. The line is "64% · 3 min left" ("N s left" under a
minute, "N min left" rounded up, "N h M min left"), then " · body". Busy
is a quarter arc turning once every 1.2 s, standing still with reduce
motion; the island is redrawn at 30 a second only while a busy ring is up.
Buttons are kui pills (28 px high, at least 64 wide), hover and press
shown, right-aligned before X; at most 124 px each, so two of them leave
the title at least 100 px on the widest island (a longer label is cut
with "...", inside its pill).

### 9.6 The users

- **Transfers** (desktop/transfers.c): one ongoing progress island per
  running job ("Copying 3 files to STICK", bytes or items done, the time
  left from its rate, "Waiting for the disk" / "Paused" / "Files wait for
  you"), with **Stop** (TX_CANCEL) while it can be stopped. A job over
  within 1 s pops nothing; a quiet one (no new progress) still gets its
  island after 1 s. Its end replaces it as a normal timed island: "Copied
  ... / Done" (progress 100 %), "Failed. Open Transfers to see why." or
  "Stopped. What was done stays.". Double-click opens Transfers.
- **Calendar reminders** (desktop/calendar.c): an ongoing reminder island
  with **Snooze 10 min** and **Dismiss**. Snooze shows it again 10
  minutes later with its words as of then, unless the event was deleted,
  moved (date, start, repeat) or its reminder changed or turned off; at
  most 8 wait (one more replaces the soonest), and at most 4 reminders are
  islands at once (one more ends the oldest; its row stays in the bell). Snoozes are
  kept in desktop.conf (`[reminder_snoozes]`, K1321), so a desktop restart
  or the next session brings them back; one more than 10 minutes late by
  then, or a damaged line, is dropped.
- **`notify --live`** (user/programs/notify.c): a script's or an agent's
  island for as long as the command runs - progress, a reminder, buttons,
  ongoing, urgent, an id - printing what the person does (`button N
  LABEL`, `closed`, `hidden`, `ended`, `refused WORDS`) and reading
  changes from a piped or redirected input (`progress`, `left`, `title`,
  `text`, `ongoing`, `done`, `id`, `clear`); the last line counts without
  a newline too, and a line over 255 bytes is refused whole with a
  message (exit 1), never cut. `notify --help` lists them.
  The KTEST `desktop_names_a_notify_that_ends_at_once_and_keeps_its_switch`
  runs it (a live progress island, named and counted, ended by its pop-up
  time; a bad `--progress` refused).
- **`fetch`** (K1322, 1 January 2027; user/musl/programs/fetch_island.c):
  the person's own download, once it has run a second, is a live progress
  island - the one Transfers uses: "Downloading NAME", the ring (or a
  turning one with no known size), "2.0 MB of 10.0 MB · 1.0 MB/s", the
  time left and Stop. Stop ends the download as a failure would (the
  `.part` file deleted, an existing file kept; exit code 7); X only hides
  it; it goes when the download ends. An agent's fetch shows none (the
  kernel's AGENT_SELF says whether the caller is one): the person follows
  an agent through its records and the agents page, not through pop-ups
  it makes by downloading. `-q` shows none either, nor does a run without
  a desktop. Its words, the rules of who and when, and that every island
  passes `wm_island_check` (random names and sizes included) are the host
  check `make fetch-island-host-test`.
- The Lua and C# bindings have no WM_NOTIFY today and no live islands
  either (K1323).

### 9.7 Tests

- `make islands-host-test`: `wm_island_check` at every limit (each rule,
  strict UTF-8: overlong forms, surrogates, past U+10FFFF, cut short,
  controls and C1, bytes after the end; icons; button order), a million
  random and mutated messages (whatever passes meets the rules), the rule
  sentences, the progress line (percent, the time words, cutting on a
  whole letter), and `notify --live`'s line reader (user/include/
  line_feed.h: the last line, empty lines, a long line refused whole, in
  every piece size).
- `desktop --selftest shell`: the pictures `shell-islands-live` (a
  Transfers copy at 64 % with Stop, a busy ring, a Calendar reminder with
  its two buttons) in dark, light and high contrast, `-updated` (the copy
  at 80 %, the same box) and `-agent`; every refusal coming back with its
  rule, the per-app switch, the limit of 24; in place (one bell entry, 20
  updates in 400 ms drawn 2-3 times, the newest drawn, nothing moved);
  Stop heard and the island kept; X per kind; a reminder's button (BUTTON
  then ENDED); urgent first and under the privacy island, not through Do
  Not Disturb; an ongoing one hidden in Do Not Disturb and its end shown
  after; the bell sparing ongoing ones; the busy ring turning and still
  with reduce motion; Transfers (quick, quiet, Stop, Done, Failed) and
  Calendar (Snooze, back after 10 minutes, Dismiss, a deleted, moved or
  re-timed event, the reminder turned off). The review fixes: the rate
  limit (-EAGAIN), bell-only for 30 s after X, one urgent per program and
  the desktop's own ahead, becoming urgent waiting for the redraw limit
  and then moving, a reminder hidden by pop-ups off or Do Not Disturb
  coming back (with the settings call and by the main loop's look), its
  bell row bringing it back and Dismiss, a full stack sparing an ongoing
  island, at most 4 reminder islands, an app switched off later, an
  owner's handler setting an island from inside (heard after), the
  generations (echoed, a stale SET dropped, a refusal's), and long labels
  with a broken file name (`shell-islands-live-long`: cut inside the
  pills, the title kept, "?" for the broken bytes, "· copier").
- KTEST `desktop_keeps_a_programs_live_island_and_sends_its_button_back`:
  `wmtest islands` on a real desktop - the library's refusals, an island
  shown, changed in place (the same rows), this test's press on its
  button sent back (BUTTON then ENDED), a REFUSED of an earlier life of
  an id left unread past the rate window and not delivered after the id
  is set anew, and its next island gone when the program is killed.

## 10. The media island (K1310 step 3)

A program that plays sound tells the desktop what it plays, and the
desktop shows it as the **media island**: the first island after the
privacy island, counted in the three (user/programs/desktop/media.c;
wm/protocol.h "MEDIA SESSIONS"; the library's `wm_media_*` in wm.h).

### 10.1 The session

- `WM_MEDIA_SET` (44, `struct wm_media_set`, 232 bytes): state (playing,
  paused, stopped), the controls it answers (`WM_MEDIA_CAN_PREVIOUS`,
  `_PLAY_PAUSE`, `_NEXT`, `_SEEK`, `_STOP`), a track number, the position
  and length in ms (length 0: unknown, a stream; at most a week), the
  title (needed), artist and album (optional), an icon name.
- `WM_MEDIA_ART` (46, `struct wm_media_art`, with shared memory): a cover
  of at most 128 x 128 for a track, or none (0 x 0, no memory).
- `WM_MEDIA_CLEAR` (45): the session ends. It also ends with the program.
- One session per program, at most 16 in the desktop. The sender is named
  by the subject the kernel checked, never by the message.
- A program makes at most 4 new sessions in 10 s (`WM_MEDIA_NEW_MAX`,
  `WM_MEDIA_NEW_WINDOW_MS`; past it `WM_MEDIA_RULE_RATE`, -EAGAIN), and
  within the same budget its starts take the island from another
  program's session (past it, it plays on behind). The person's per-app
  notification switch counts for media too: a switched-off app's session
  is refused (`WM_MEDIA_RULE_SWITCHED_OFF`, -EPERM), and one that exists
  ends within 2 s of the switch (review 3, K1377).
- Everything is checked as hostile (`wm_media_check`,
  `wm_media_art_check` in user/wm/island.c, the same code in the library
  and the desktop): sizes, states, controls, times (the position never
  past a known length), strict UTF-8 texts without controls and zero after
  their end, reserved fields 0. The cover's memory is checked to be shared
  memory big enough (and no bigger than the picture's pages: never a big
  object mapped whole) before it is mapped, then copied into the desktop's
  own buffer and drawn opaque. A refusal comes back as `WM_EV_MEDIA`
  `WM_MEDIA_EV_REFUSED` with its rule.
- The library fits the title, artist and album (`wm_media_fit`: cut at a
  letter, anything broken or a control becomes U+FFFD): they come from a
  file's tags.
- Rate: a program's SETs are drawn at most 4 a second (the newest wins),
  counted from its last whichever session it was (a CLEAR starts nothing
  afresh), covers copied at most as often. Only a change to the session
  shown (or about to be) redraws anything. The desktop moves the position on by
  itself while playing, so a player sends a SET only when the track, the
  state, the length or the controls change, or after a seek - Music sends
  one when its position drifts more than 1.5 s from the desktop's.

### 10.2 The island

- Compact (52 px high, 260-420 wide): the cover, "title · artist", who
  sent it, small and muted ("· Music", as a program's islands say it),
  "Agent NAME" in a tag for an agent's program, a play/pause and X. The pointer resting on it for 300 ms opens it
  (440 x 148, over the theme's long motion, at once with reduce motion):
  the big cover, title, artist and album, the progress line with its times
  (a press and drag on it seeks, sent on release, only when the session
  offers seek and knows its length), previous, play/pause and next (each
  only if offered), and the program's own volume slider (K1371): the
  value of its row in the sound flyout's Apps list
  (`AUDIO_PROGRAM_VOLUME`; a press and a drag set it as the flyout's do,
  a move unmutes), greyed without a knob while the kernel lists no sound
  stream of the program; only the person's pointer moves it, an agent
  reads `volume=` (and `muted=yes`) and sees "Volume" among the opened
  island's actions. It shrinks back 400 ms after the pointer leaves.
- Which session: a person's program's before any agent's, then the one
  that last started playing (else the newest).
- When it shows: while the session plays; for 2 minutes after it paused
  (`WM_MEDIA_PAUSED_KEEP_MS`: long enough to answer the door and press
  play on it, short enough that a forgotten pause leaves the screen);
  not while stopped. The pointer on it holds it. It is not a
  notification: Do Not Disturb and "Show pop-up notifications" leave it
  alone; its own switch, Settings > Notifications > "Show what is
  playing" (`[notifications] media_island`, on by default), turns it off.
  While a window is full screen it stays away; a media key shows it for
  3 s.
- X hides the program's island until its next track or until the person
  presses play on it themselves (a media key). It is kept with the
  program, not the session: a CLEAR and a new SET, or the program's own
  PLAYING, don't undo it. The music keeps playing.
- A press (or a seek) counts only for the track it began on: a new track
  arriving between press and release drops it.
- A double-click on it (not on a control) opens the sender: its window,
  its app's window, or its app started. The island stays.

### 10.3 The keys

Play/pause, next, previous and stop on the keyboard (abi/input.h MEDIA
KEYS, K541) go to the session shown, or - with the island hidden (X, the
switch, full screen) - to the one that last started playing, and only for
controls it offers. Stop is the player's own stop, or else a pause (never
a start). The keys never go to an agent's program (with only agents'
sessions they do nothing); a press on an agent's island's own buttons is
the person's and goes. The volume keys stay the desktop's (volume.c).

### 10.4 For agents (K680)

Only the person presses the island's controls: they come from the
desktop's own pointer handling and the person's keyboard, never from a
message. `notify_islands_describe` lists the session for agents and the
self-test: `island slot=N kind=media sender=... title=... artist=...
album=... state=playing position=...ms length=...ms artwork=yes form=compact
actions="Close, Open Music, Previous, Pause, Next, Seek"`, and a line
`media ... hidden=closed|switched-off|stopped|another-shown|full-screen|paused`
for each session not shown.

### 10.5 Users

Music publishes its session (the song, its cover once the now-playing bar
has loaded it, playing or paused, the position) and obeys play/pause,
next, previous, seek and stop (as a pause). It keeps playing when the
island is closed. A CLEAR the desktop was too busy for, or a session
refused for its rate, is sent again at Music's housekeeping (every 2 s);
`wm_media_clear` keeps the session when the send fails. Music is a kui app and ends with the desktop (kui quits
on WM_EVENT_GONE), so a desktop restart ends its session with it. kui
apps get the events with `kui_media_listener(app, msg)` (kui 1.14,
KUI_WHAT_MEDIA, `m->raw` the `struct wm_media_event`). The Video Player
(Kovalen-apps) does not publish yet (K1370).

### 10.6 Tests

- `make islands-host-test`: every rule of `wm_media_check` and
  `wm_media_art_check` at its limit and past it, a million random and
  mutated messages (whatever passes meets the rules), `wm_media_fit` over
  random bytes (always accepted, whole letters), the clock, time words,
  when it is wanted, where a press on the line seeks.
- `desktop --selftest shell` (mediascene.c): the pictures `shell-media`
  (compact, three themes), `shell-media-open` (three themes),
  `-paused`, `-long`, `-noart`, `-agent`, `-stack` (with the privacy
  island and notifications); every refusal with its rule, the session limit, the
  rate, the clock, opening and shrinking (and with reduce motion), each
  control from the island (only the offered ones), a press dragged off a
  button, the seek, the volume slider (press, drag past the end, let go,
  muted, no stream; K1371), X and its return, the paused grace, stopped, the
  keys (held, Stop as a pause, none without a session), two sessions, the
  program gone, the switch, Do Not Disturb, the double-click; review 3
  (K1377): the rate across a CLEAR, a CLEAR/SET loop neither taking the
  island nor the keys past the budget, starts that take it counted, the X
  through a CLEAR and the program's PLAYING (back at the person's play),
  an agent's session named, never over the person's, never the keys, the
  per-app switch at the start and while playing, no redraw for a session
  not shown, memory too big, a port and memory without READ as a cover,
  the covers' rate and a waiting one closed with its program, a press
  across a new track, a double-click across two sessions, full screen and
  a key's 3 s. The islands' damage scene draws the media island frame
  by frame (in, open, its clock, a seek dragged past both ends, X, the
  next track, gone; the dark theme and high contrast) against whole
  repaints.
- `settings --selftest`: the switch and what it writes.
- `music --selftest`: the session told, each control obeyed, refusals and
  unknown events ignored, no SET for nothing.
- KTEST `desktop_shows_a_programs_media_island_and_sends_its_controls_back`
  (`wmtest media`): the library's refusals, the island shown, opened
  under the pointer, Next pressed and heard by the program (from the
  island), the play/pause key heard (from the key), the island gone with
  the killed program - not one row of it left below the panel.
