# The camera and the Camera app

How Kovalen finds a USB camera, turns it on and off, delivers its
pictures, who may use it, and how a person sees and stops it. The owner
asked for it on 24 December 2026: "an app that can turn on or off my
laptop camera. No recording for the moment." The target is the Legion 5
15IMH6's built-in webcam, a USB Video Class (UVC) device on the xHCI bus.

The code, from the bus up:

| Piece | Where |
|---|---|
| Isochronous IN transfers, the camera's endpoint | `src/drivers/usb/xhci.c` (CAMERAS), `usb_video.h` |
| UVC descriptors, probe/commit, payloads (pure, fuzzed) | `src/drivers/usb/uvc_parse.c` |
| The UVC driver: choosing a mode, streaming, the shutter, the report | `src/drivers/usb/uvc.c` |
| The camera layer: one stream, slots in shared memory, the switch, the list | `src/drivers/camera/camera.c` |
| Who may use it (the privacy store) | `src/drivers/camera/camera_access.c` on `src/security/device_access.c` |
| The system call SYS_CAMERA (97) | `src/proc/syscall_camera.c`, contract `src/abi/camera.h` |
| `camera` (report, switch, apps) | `user/commands/camera.c` |
| The question window | `user/programs/portalk/micask.c` (`portalk camera ID`) |
| The indicator | `user/programs/desktop/micpill.c` |
| Settings > Privacy & Security > Camera | `user/programs/settings/page_camera.c` |
| The Camera app | `user/programs/cameraapp/` |

## 1. `camera report` - run this first on the Legion

`sudo camera report` (root only, like `audio report`) lists every USB
video device: its ids, port, bus speed and UVC version; the control
units (camera terminal with its controls, processing units, extension
units) and whether the camera reports a **privacy shutter** (the camera
terminal's privacy control, read live: open or CLOSED); every streaming
interface with its alternate settings and endpoints (isochronous or
bulk, packet size, transactions per microframe, bytes per interval,
interval); every format (YUY2, NV12, MJPEG, others by GUID) with its
sizes and frame rates; any problem found in the descriptors; and what
Kovalen would show ("Kovalen would show: YUY2 640x480 at 30 fps, setting
3 (3060 bytes an interval)") or why it can't. It ends with a **Verdict**:

- `Verdict: no camera found. On the Legion, check the camera switch on
  the right side: it cuts the camera off the USB bus. ...` - the Legion
  5's camera has a hardware kill switch (an "e-shutter" slider on the
  right edge) that removes the device from the bus; Kovalen can't see it
  then, and can't turn it back on.
- `Verdict: the camera can be used: <mode>[; privacy shutter CLOSED]
  [; switch off].`

Under each camera, what its last stream met ("last stream: ... intervals
delivered, ... missed, ... without an event, ... ring overruns", then
every error count by completion code, how often the endpoint was started
again, the first TRB the controller refused word for word with the
endpoint's state, Stop retries and refused SET_INTERFACE 0 at the turn
off, and why it ended on its own). After a failed or choppy picture on
the Legion, send this part back: it says what the controller did (K715).

A camera behind a USB hub is not read yet (K691): the report says so.

## 2. Streaming over xHCI

A UVC webcam streams on an **isochronous IN endpoint** (xHCI section
4.11.2.3, 4.14.2). The streaming interface's alternate setting 0 has no
bandwidth; the others offer larger and larger packets. The driver
(`video_start`): SET_INTERFACE to the chosen setting, Configure Endpoint
(type 5, isochronous IN; CErr 0, as isochronous transfers are never
retried; Interval from bInterval - 1, +3 at full speed; Max Packet Size,
Max Burst / Mult for high speed (wMaxPacketSize bits 12:11) and
SuperSpeed (the companion descriptor); Max ESIT Payload = bytes per
interval), then 64 transfer descriptors on the ring, each one page (at
most 4096 bytes an interval, K692), each an Isoch TRB with Start
Isoch ASAP, ISP, and TBC/TLBPC set as xHCI 4.11.2.3 says (below
SuperSpeed TBC is 0 and TLBPC the packets less one; Linux's
xhci-ring.c does the same). Only every 8th asks for an interrupt
(Block Event Interrupt on the rest), so a camera at 8000 intervals a
second costs 1000 interrupts.

Each completion gives its payload to the UVC driver and is queued again
at once. Errors are counted (`camera report` shows every count) and none
is fatal by itself; after any error the endpoint context's state is read
back, as Linux's xhci-ring.c does:

| Completion | What happens |
|---|---|
| Success, Short Packet | the payload goes up |
| Missed Service (23) | that interval is lost (a named TD, or, with no TRB pointer, nothing to retire) |
| an event naming a later TD | the earlier ones were lost (counted "without an event") |
| Ring Overrun / Underrun (15/14) | the doorbell is rung again |
| Transaction (4), Babble (3), Data Buffer (2), Isoch/Bandwidth Overrun (31/18) | the interval is lost, the stream goes on; given up only after more than 1000 bad intervals in a second that are also more than the good ones |
| TRB Error (5) - also one naming the Link TRB or no TRB - or any error that left the endpoint Halted or in its Error state | the controller's thread starts the endpoint again (`recover_video`: Reset Endpoint if halted, Set TR Dequeue Pointer past every transfer, all 64 queued afresh); at most 3 times in 10 s, the 4th gives it up. The first refused TRB is kept word for word for the report |
| Stall (6) | given up: the camera layer tells the reader `-EIO` |
| no event for 200 ms and the endpoint reads Halted or Error | started again as above (a controller may write the state back after the event; counted "found halted with no event") |

The refused TRB is kept with its ring slot (255 is the Link TRB) and its
address as the offset in its page only: no physical address goes into
the log or the report. A start that fails keeps the last stream's counts;
they start again only once the endpoint is configured.

Stopping (`video_stop`; the order after the owner's Legion report of 24
December 2026, where a stop freed the ring while the controller could
still read it):

1. The endpoint must be seen not running: Stop Endpoint, and its
   context's state read back. A Context State Error is believed only if
   the state says Stopped, Halted or Error; one that still says Running
   (a host may answer so when the stop meets the endpoint starting;
   Linux's xhci_handle_cmd_stop_ep stops it again too) is stopped
   again, up to 4 times.
2. Configure Endpoint drops it; it must succeed.
3. Then SET_INTERFACE 0, which turns the camera's light off (Linux's
   `usb_set_interface` also drops the endpoints first). Unanswered or
   refused, it is tried once more, then logged and counted. Nothing on
   the controller depends on it any more, but the camera may go on
   streaming to nobody with its light on, so (K716) it is retired as a
   broken one is - its USB 2 port turned off (it suspends, the light
   goes off), its pages kept - except that its port is not given up:
   the next port scan attaches it afresh, and that attach's port reset
   puts it back to setting 0. A built-in webcam comes back without a
   replug.

If 1 or 2 fails, the device is broken (below): its pages are kept for
good. **The stream's pages** (its ring and 64 buffers) are allocated at
the camera's first start and then belong to the device: the next start
reuses them, and they are freed only when its slot is disabled (Disable
Slot stops every endpoint), or kept for good when that fails. No page a
camera endpoint ever had goes back while the slot lives. An unplug (or a
controller restart) marks the stream gone; the reader then gets `-EIO`.

When the stream is given up (a stall, an error flood, an endpoint that
keeps failing), the controller's
thread can't call the driver back, so the camera layer's own thread
(`camera-end`) stops it at once - as above, the light off -
without waiting for the program to call; until then it stays listed as
in use, with Stop. A camera whose device breaks (its control endpoint
can't be recovered) has its slot disabled and its USB 2 port turned off
(PED, xHCI 5.4.8): with no more SOFs it suspends (USB 2.0 7.1.7.6) and
its light goes off; a USB 3 port is left enabled (K692).

The long configuration descriptor (more than a page) is read with one
Data TRB, which must not cross a 64 KiB boundary (xHCI 6.4.1): the
buffer is twice the size and the side that crosses none is used
(`xhci_dma_window`); every control transfer asserts the rule.

**Bulk-streaming cameras** (a few UVC cameras stream on a bulk endpoint)
are reported, but not streamed yet (K693): the report says "Kovalen
can't show its picture: it streams over a bulk endpoint (PLAN.md K693)".

## 3. The UVC driver

At attach the configuration descriptor is parsed (`uvc_parse_config`;
every length and count checked against the descriptor, a lying one
refused or skipped and noted in the report's problems). Choosing a mode
(`choose` in uvc.c), unless the program asks for a size:

1. the largest uncompressed picture (YUY2 or NV12) up to 1280x720 at 15
   frames a second or more that fits the bus's room - the largest
   setting's bytes an interval times the intervals a second, less 10% -
   and is at least 640x480;
2. else Motion JPEG at the largest size up to 1280x720;
3. else any format the camera has that we can show.

Probe/commit (UVC 1.1 section 4.3.1.1; 26, 34 or 48 bytes by UVC
version): SET_CUR probe, GET_CUR probe (the camera's answer: its
dwMaxPayloadTransferSize and dwMaxVideoFrameSize), SET_CUR commit. The
alternate setting is the smallest that carries the camera's payload
size. Some cameras answer a payload size larger than they need for
uncompressed pictures; the driver works out the real need from the
picture size and speed, as Linux's FIX_BANDWIDTH quirk does (read, not
copied).

**Payloads** (UVC 1.5 section 2.4.3.3): each starts with a header
(length, flags: FID, EOF, PTS, SCR, ERR, EOH). The assembler
(`uvc_asm_feed`) checks the header length against the payload and the
flags, and writes the data straight into the picture's slot in the
shared memory (no copy in between). A picture ends at EOF or when FID
flips. It is given only if whole: an uncompressed one at exactly its
size, a Motion JPEG one starting with SOI; one with ERR, a lost
interval, or a wrong size is thrown away (counted as damaged).

## 4. The camera layer and SYS_CAMERA

One program at a time has the camera (`-EBUSY`). A stream that is
ending (stopped, failed or closed, its device still being stopped) is
waited for, up to 10 s, before an OPEN says `-EBUSY`: a program that
closes its stream and opens the camera again at once gets it (K1140). Its pictures go into
shared memory (three slots: writing, ready, held): the driver writes the
next picture into a free slot; CAMERA_FRAME gives the newest ready one
and holds it for the program until its next call, so it never reads a
picture being written. Slow programs skip pictures (counted), they
never slow the camera. The memory is handed out with RIGHT_READ only:
programs map it read-only. abi/camera.h has the whole contract.

Locks: the run lock (one start/stop at a time) is taken before the
driver's locks (uvc's, then the controller's), before the layer's state
lock, before the sink's spinlock (the payload path, called from the
controller's thread). The state lock is never held across a driver call.

The current stream holds no reference: the handle's last put stops the
device while it is still current (so nothing else can start it
meanwhile), and whoever ends a stream from the list (STOP, the switch,
a revoke, the ender) takes it with `kobject_try_get`, leaving it alone at
0 - its destroy is already turning the light off.

## 5. Who may use the camera

The microphone's rules (docs/AUDIO.md section 3), with answers of their
own in the security store's `camera` file (safe saves; the person's
answers and changes written at once, a program denying itself at most
once a second, K669):

- A program is allowed only by the person, by its subject ("app:NAME",
  "bin:NAME", "path:/its/path"). The first time it asks (CAMERA_ASK);
  the desktop shows the system's question window, "\"Camera\" wants
  to use the camera" (named as the microphone's question names it:
  docs/AUDIO.md, K670) with Allow (live after a second in front) and
  Don't allow. Root's programs need no question (root can read every
  picture on the disk anyway); the indicator still shows them.
- **No desktop to ask: refused at once** (K699, as the microphone's
  K663, 30 December 2026): with nobody logged in, in a text console
  session or for another account than the person's at the desktop,
  CAMERA_ASK says `-EHOSTDOWN` at once and CAMERA_INFO's rule says why
  ("not asked, and can't be: ..."); nothing waits 120 s.
- **Agents never get the camera**: SYS_CAMERA is not in an agent's lot,
  every op says `-EACCES`. The Camera app's meaning tree names the
  picture and its size, never its pixels.
- **The camera switch** (Settings > Privacy & Security > Camera, or
  `camera off`): off, no program gets a picture and an open stream ends
  at once. Kept across restarts (`camera-switch`, "on" or "off"; a
  damaged file reads as off; a file that can't be read at all - an I/O
  error - counts as off, says so, CAMERA_SWITCH_UNREAD, and is read
  again at the next call). Off is anyone's; on is the person's only.
- Settings lists the apps that asked: Turn off (deny; ends its stream at
  once) and Forget (asked again). Allowing happens only in the question
  window.

## 6. The indicator

Whenever any program has the camera on - and for 3 s after it stops -
the **privacy island** (K1310, docs/NOTIFICATIONS.md) says who, with a
green lens mark, and its Stop button turns the camera off (CAMERA_STOP).
With the microphone in use too, the island has two rows, the
microphone's first, each with its own Stop. It is drawn by the desktop
over every window (full screen too), always first in the notifications'
stack (under the panel, above the Classic taskbar, or where the person
put the pop-ups), with a red edge, no X and no timer, and neither Do Not
Disturb nor "show pop-ups" hides it: not a panel item or a notification
that could be hidden. The Camera and Recorder apps have no notice of
their own that repeats it: their status lines and info bars say what
they are doing and why something failed.

## 7. The Camera app

One window: the live picture (scaled to fit, its shape kept, on black),
and a bar with one big button - **Turn camera on** / **Turn camera off**
(Space) - and the status line ("On - Integrated Camera (04f2:b6dd) -
1280x720 YUY2, 30.0 fps"). Messages say plainly what is wrong: no
camera (and the Legion's switch), in use by another app, turned off in
Settings, not allowed (and where to change it), the camera failed or was
unplugged, a format that can't be shown. YUY2 and NV12 are converted
with BT.601 in integers straight from the shared slot; Motion JPEG goes
through the system's JPEG decoder, which supplies the standard Huffman
tables (JPEG Annex K) that MJPEG leaves out.

**No photos and no videos** (owner: "no recording for the moment"):
nothing is kept or written (K690).

For agents (docs/AI.md 3.1): every control is named; the status line is
the state in words; turning the camera on is the person's only
(KUI_PERSON_ONLY, and the kernel refuses agents anyway); turning it off
is open to an agent, since it only takes something away.

## 8. Testing

QEMU has no USB video device, so the camera is tested on fakes:

- **KTEST `a_usb_camera_streams_through_the_controller_and_turns_off`**:
  a made-up UVC 1.1 webcam (`uvc_test_config.h`) on the pretend xHCI
  controller of `xhci_test.c`, whose control transfers are answered as a
  camera would (probe, commit, SET_INTERFACE, the privacy control). It
  checks the report, the endpoint context the driver programs (type,
  interval, packet size, burst, ESIT payload) and the Isoch TRBs (SIA,
  TLBPC), whole 640x480 YUY2 pictures arriving in the program's slot
  (the held slot never written), skipped and damaged pictures, missed
  service and overruns, stop (light off: setting 0; endpoint dropped),
  the switch, a stall, a refused commit, permissions, an unplug
  mid-stream, and that every DMA buffer is given back.
- **KTESTs from the review** (24 December 2026):
  `a_failed_usb_camera_is_stopped_at_once_and_a_broken_ones_port_turned_off`
  (one shutter read at a time; a stalled stream stopped by the ender
  with no call of the program's, listed until then; a broken camera's
  port turned off), `a_closing_camera_stream_races_the_switch_and_stop_safely`
  (400 last-handle closes with a slow stop against a thread switching
  off, stopping and revoking), `xhci_dma_window_never_crosses_64_kib`,
  and `camera_switch_that_cant_be_read_keeps_the_camera_off`.
- **KTESTs from the Legion report** (24 December 2026):
  `a_usb_camera_stream_goes_on_after_transfer_errors_and_a_trb_error`
  (1500 transaction errors among good intervals don't end it; a TRB
  Error and a halt are started again, pictures come after; the 4th in
  10 s ends it, the ender drops it, no page given back) and
  `a_usb_camera_stop_never_frees_what_the_controller_can_reach` (a
  Context State Error with the endpoint still running is stopped again;
  the drop comes before SET_INTERFACE 0; an unanswered SET_INTERFACE 0
  is tried again, then reported; the next start reuses the pages; an
  endpoint that never stops breaks the device and every page is kept),
  and from the review after them
  `a_usb_camera_restarts_after_a_link_trb_error_or_a_silent_halt` (a TRB
  Error naming the Link TRB or no TRB, a halt with no event, no physical
  address kept, a failed start keeping the counts).
- **KTESTs for a revoke (K1712, the outside review of src/abi)**:
  `a_camera_permission_taken_back_mid_stream_stops_every_picture_and_only_that_apps`
  (pictures keep arriving from another thread while Settings takes the
  permission back: the light is off when the revoke returns, the ready
  picture is never given - `-ECANCELED` - nothing more is counted or
  written into the buffer, the indicator lists the program as ended, and
  another app of the account and the same app in another account still
  open and get pictures) and
  `a_camera_revoke_racing_its_programs_exit_frees_the_stream_once` (24
  rounds with the stream's handle, its buffer's handle and a read-only
  mapping in a real program's table, killed while the permission is
  taken back: on another thread at the same moment, inside the closing
  window on purpose, or just before; every stream destroyed exactly
  once, its buffer freed, the light off, the next program opens).
- **The event storm (K18)**: `a_usb_camera_survives_a_storm_of_hostile_transfer_events`
  (and the same for a disk and a keyboard) - the pretend controller
  writes hostile Transfer Events (any code, residuals up to 0xFFFFFF,
  pointing at the transfer in flight, stale TRBs, the Link TRB or nothing;
  then also other types, slots and pointers) into the real event ring
  while the stream runs. Checked: no transfer past its size, no picture
  past its slot, the ring never overrun, everything freed.
- **KTESTs in `uvc_parse_test.c`**: descriptors (good and lying), probe
  round trips in all three UVC versions, and the payload assembler.
- **Fuzzer `uvc`** (`make fuzz-drivers-uvc`; in `fuzz-check-drivers`):
  the descriptor parser and the payload assembler under ASan/UBSan.
- **`cameraapp --selftest`** (KTEST `the_camera_app_passes_its_selftest`):
  the app with a fake camera, colour conversion checks, every message,
  agents, and golden pictures; `portalk --selftest` the camera question;
  `camera --selftest` the command.

Not tested anywhere but the Legion: a real camera's descriptors, real
isochronous timing, the privacy shutter and the kill switch. See PLAN.md
K694.
