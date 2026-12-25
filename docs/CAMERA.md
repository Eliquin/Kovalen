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
at once. Errors (each counted, none fatal by itself):

| Completion | What happens |
|---|---|
| Success, Short Packet | the payload goes up |
| Missed Service (23) | that interval is lost (a named TD, or, with no TRB pointer, nothing to retire) |
| an event naming a later TD | the earlier ones were lost (xHCI reports only the IOC ones) |
| Ring Overrun / Underrun (15/14) | the doorbell is rung again |
| Transaction, Babble, Data Buffer, Isoch/Bandwidth Overrun | the interval is lost; more than 1000 a second: given up |
| Stall or anything else | given up: the camera layer tells the reader `-EIO` |

Stopping (`video_stop`): Stop Endpoint, SET_INTERFACE 0 (which turns the
camera's light off), Configure Endpoint to drop it, and the pages freed.
A controller that doesn't answer marks the device broken, and the pages
stay with it (the controller may still write them) until the device is
freed. An unplug (or a controller restart) marks the stream gone; the
reader then gets `-EIO`.

When the stream is given up (a stall, an error flood), the controller's
thread can't call the driver back, so the camera layer's own thread
(`camera-end`) stops it at once - SET_INTERFACE 0, the light off -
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

One program at a time has the camera (`-EBUSY`). Its pictures go into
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
  the desktop shows the system's question window, "\"cameraapp\" wants
  to use the camera" with Allow (live after a second in front) and
  Don't allow. Root's programs need no question (root can read every
  picture on the disk anyway); the indicator still shows them.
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
a pill at the top of the screen (above the taskbar in the Classic
layout) says who, with a green lens mark, and its Stop button turns the
camera off (CAMERA_STOP). With the microphone in use too, the two pills
sit side by side. It is drawn by the desktop over every window, not a
panel item that could be hidden.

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
