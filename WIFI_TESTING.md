# Testing Wi-Fi on the Legion 5 (Intel AX201)

Kovalen's Wi-Fi driver was written for the Lenovo Legion 5 15IMH6's
Intel Wi-Fi 6 AX201, without the card: QEMU can't emulate it. Each
layer that could be tested in QEMU was tested there: the firmware file
parser on the real files, the DMA ring layouts, the start-up time limits,
the whole station side (scan results, open and WPA2 connections,
the 4-way handshake, data, deauthentication) against a simulated access
point. The parts that talk to the card itself were written from the
documented behaviour, then **run on the Legion** (December 2026): it
connects with WPA2, gets an address, served a phone over Wi-Fi, and a
drop seen once under load was fixed (PLAN.md K86, K170). Not yet seen on
the real card: the automatic firmware restart (section 3). This guide is
for testing a new build the same way: what to do, what you should see,
and how to send the log back.

Wi-Fi can't harm anything else. If a step fails, the driver stops,
gives the card back its memory and says why in the network flyout. Wired
networking, the desktop and the disks carry on as before. The driver
never touches the NVMe disk, and only lets the card read or write memory
it allocated for it.

## 1. Build the ISO with the firmware

The card needs its firmware, a 1.4 MB program from Intel. It is not in
git. On the Linux machine that builds Kovalen:

```sh
tools/fetch_firmware.sh     # downloads 3 firmware files + Intel's licence into firmware/
make                        # kovalen.iso, now with /boot/firmware/*.ucode
```

The script checks each file's SHA-256 and refuses a file that doesn't
match. Without `firmware/` the test ISO still builds, and the flyout then
says *"Firmware missing: iwlwifi-QuZ-a0-hr-b0-77.ucode"*. The signed
release stick (`make release`, `kovalen-release.iso`) refuses to build
without the firmware.

Write the ISO to the USB stick the way you did before. Check that the
stick runs the build you meant: the login and lock screens show it in
their bottom right corner ("Build 1a2b3c4 · date", PLAN.md K351), and an
old build can look like a Wi-Fi bug.

## 2. Boot with a writable USB stick (to save the log)

To save the log to the stick, Kovalen has to be allowed to write to USB
disks. In Limine's boot menu, select **/Kovalen** and press **E**. Add
this line under the entry, then press **F10** to boot:

```
    cmdline: usbdisk=rw
```

You can also add the line to `limine.conf` before running `make`.
**Never add `nvme=rw`.** The NVMe disk holds Windows. Wi-Fi doesn't need
it, and without that option Kovalen can't write to that disk at all.

A second USB stick formatted FAT32 (by Windows is fine) is the simplest
place for the log. It shows up as `/disk1` or `/disk2`; `mount` lists
the disks.

## 3. Watch it start

The boot screen shows a line for the Wi-Fi card. A few seconds after the
desktop appears, open a Terminal (or use the console) and type:

```
wifi
```

Expected: `Intel Wi-Fi 6 AX201: not connected`. If you see something
else, the message says which step stopped. `wifi log` shows each step in
detail. In order, the lines to look for are:

| Stage | Line in `wifi log` |
|---|---|
| PCI | `iwl: PCI 00:14.3 [8086:06f0], BAR0 ..., CSR_HW_REV ...` |
| Waking the card | `iwl: MAC QuZ (CSR_HW_REV ..., step A), radio HR2 (CSR_HW_RF_ID ...)` |
| CNVi / RF ids | `iwl: CNVi ..., CRF ..., OTP ..., radio mailbox ...` |
| Firmware choice | `iwl: firmware iwlwifi-QuZ-a0-hr-b0-77.ucode: ...` |
| Sections | `iwl: firmware sections: N LMAC, N UMAC, N paging (... KB) in RAM` |
| Context info | `iwl: starting the firmware (context info at 0x...)` |
| ALIVE | `iwl: ALIVE: status ..., LMAC .., UMAC .., error logs at ...` |
| Calibration | `iwl: firmware initialised (calibration done)` |
| NVM | `iwl: NVM v..: bands 2.4 GHz 5 GHz, antennas TX 3 RX 3, ...` |
| MAC address | `iwl: MAC address ...` (should match the one Windows shows) |
| Regulatory | `iwl: regulatory domain ...: N channels, N may send` |
| Ready | `iwl: ready; N pages of DMA memory in use` |

If it stops early, the last lines say why. Some likely failures:

- **`the card does not answer (registers read all ones)`**: the card is
  powered off or hidden. Check that Wi-Fi is enabled in the BIOS setup,
  and that airplane mode was off when Windows shut down.
- **`the radio is switched off (the Wi-Fi key or switch)`**: press the
  laptop's airplane-mode key. Since K1194 that is all: the card's switch
  is watched (its RF-kill interrupt while running, the switch line every
  250 ms while off), Settings and the network panel say "switched off by
  the computer's Wi-Fi key or airplane-mode switch" (`NET_WIFI_OFF` with
  `NET_WIFI_FLAG_RFKILL`), nothing is scanned or joined meanwhile, and
  when the switch comes on the card starts again and the network it was
  on is joined again by itself (unless Wi-Fi was switched off in Kovalen
  meanwhile). To check on the Legion: switch it off while connected
  (`wifi log` shows `iwl: radio switch: off` and `the radio is switched
  off by the Wi-Fi key or switch`), then on again. While it is off, the
  log must stay quiet: repeated `starting ...` or `radio switching on`
  lines four times a second would mean the card reads its switch as on
  while it is held in reset (K1303). If Wi-Fi was switched off in Kovalen
  and the switch comes on, the card is not started at all until Wi-Fi is
  switched on (`Wi-Fi stays off, as chosen`).
- **`no ALIVE: CSR_INT ...`**: the firmware didn't start. This is the
  most likely place for a mistake in the driver, and the register
  values in that line are exactly what is needed to fix it.
- **`firmware error during command ...`**, **`... while waiting for ...`**
  or **`... while running`**: the firmware stopped. The error-log lines
  that follow (`LMAC error log ...`, `UMAC error log ...`) say where.
  Kovalen then restarts it by itself: `restarting the firmware (restart 1
  of 3 allowed within 5 minutes ...)`, the usual start-up lines (ALIVE,
  NVM, regulatory domain), `firmware restarted in N ms`, and the station
  reconnects (`Lost the connection to ...`, `trying ... again`,
  `connected to ...`). Please send the log whenever this happens: the
  restart itself has only been tested without the card.
- **`firmware error: TX queue N made no progress for ... ms`**: the
  firmware stopped answering frames without crashing (no error log of
  its own). After 2.5 s without progress Kovalen restarts it the same
  way (K1058). **`a TX response for queue N names slot ...`** is a
  firmware answer that named a frame it was never given: restarted too.
  **`iwl: a late TX response for queue N names slot ..., already given
  back; ignored`** (trace) is harmless: an answer that came after a
  flush had already finished those frames.
- **`3 restarts within 5 minutes is the limit`**: the firmware kept
  stopping, so Wi-Fi stays off (the flyout says so). Likewise
  **`the card could not be stopped cleanly`** or **`the firmware restart
  failed`**.

`wifi off` and then `wifi on` restarts the card from scratch, as often
as you like (and allows three automatic restarts again).

## 4. Scan

```
wifi scan
```

It takes a few seconds, then lists the networks it heard: bars, channel,
security. Your home network should appear on 2.4 GHz and/or 5 GHz. WPA3-only
and enterprise networks are listed as "(not supported)".

## 5. Connect

Use a WPA2-Personal network (most home routers, and phone hotspots set
to WPA2), or an open one.

```
wifi connect "Network name"
```

It asks for the password and shows a `*` for each character (prefer
this to `wifi connect NAME PASSWORD`: a password typed on the line stays
in the shell's history; the security log leaves it out either way). It then
follows the steps: *connecting*, *checking the password*, *connected*,
then an address from DHCP. On the desktop, the network icon on the panel
does the same. Click the icon, pick the network, type the password,
press **Connect**. When Wi-Fi is the link in use, the panel shows signal
bars.

Then try:

- `ping 1.1.1.1` and `fetch http://example.org/` (no https: Kovalen has
  no TLS);
- `wifi disconnect`, then `wifi connect "Network name"` again (no
  password needed now: the network was saved);
- restart Kovalen: it reconnects to the saved network by itself;
- `wifi forget "Network name"`;
- in the flyout, a wrong password: it should say the password was wrong
  - after a few seconds, as Kovalen tries a second time by itself first:
  one failed handshake is no proof (a forged frame or an impostor access
  point ends one just the same), two in a row on the same access point
  are (PLAN.md K1065); in between it says "the secure connection could
  not be set up (trying again)";
- walking away from the router: *"the network is out of reach"*, then it
  reconnects when you come back - within about 12 minutes: a lost
  connection is tried 5 times (the first after 1 s, the rest 3 minutes
  apart), then Kovalen gives up as if you had pressed Disconnect
  (*"gave up after 5 tries ...; connect again to retry"*) and stops
  joining that network by itself until you connect again or switch
  Wi-Fi off and on.

In Settings > Network, the Wi-Fi card switches the radio on and off and
lists the saved networks with a **Forget** button each.

## 6. Power saving and the data rate (PLAN.md K399, December 2026)

Two changes that QEMU can only partly test (its simulated access point
has no radio): checked there are the commands' layouts, their order,
and that the station switches power saving on and off at the right
moments; NOT checked is what the AX201's firmware does with them.

**The data rate.** After connecting, the firmware's own rate scaling
chooses the rate of data frames from the rates the access point offers
(before, every data frame went at 12 Mbit/s). Management frames and the
key handshake still go at a fixed low rate. In `wifi log` look for:

- `iwl: the firmware chooses the data rate (rates 0x..., TLC v...)` just
  after `iwl: associated`. If instead it says `rate scaling not set up`
  or `rate scaling refused`, data stays at 12 Mbit/s: send the log (the
  TLC version in it is what is needed).
- `iwl: the firmware's rate scaling sends data at N Mb/s` lines while
  traffic flows: close to the router N should climb to 54 (2.4 GHz
  with a good signal: 36-54); further away it should drop.
- **Check**: `fetch` a large file (`fetch http://speedtest.tele2.net/10MB.zip
  /disk1/x.zip`, for example) and note the time; before this change it
  could not beat about 1 MB/s. Then watch for `firmware error` lines
  (there should be none) and that the connection stays.

**Power saving.** Once connected (keys in), the radio may doze between
the access point's beacons: `wifi` shows `power saving on (the radio
dozes between beacons)`, and `wifi log` has `power saving on: the radio
may doze between beacons`. `power` (the power report) shows Wi-Fi power
save "on".

- **Check**: connected and idle for a few minutes, `ping 192.168.x.1`
  (your router) a few times: the first reply may take up to ~100-300 ms
  (the card wakes at the next beacon), later ones are quick. A download
  must run as fast as with power saving off.
- **Compare**: `wifi powersave off`, then the same; `wifi` says `power
  saving off`. Note the battery drain in System Monitor with each, idle
  and connected, for ten minutes or so. `wifi powersave on` switches it
  back (both are kept across restarts).
- **If Wi-Fi misbehaves with power saving** (drops, `firmware error`,
  very slow pings): `wifi powersave off`, and if it still does, boot the
  menu entry **Kovalen (power management off)**, which now also has
  `wifips=off` (no Wi-Fi power saving for that boot at all). Send the
  log either way.

## 7. Save the log and send it back

```
wifi log save /disk1/wifi-log.txt
```

Run it as root (`sudo wifi log save /disk1/wifi-log.txt`) to include
the kernel log: without root, only the Wi-Fi log is saved. The file
holds the Wi-Fi log, followed by the whole kernel log. Neither
contains your password: the driver never logs it. Network names and
access point addresses do appear. Send the file back, together with
what you did and what you saw.

## What is known to be missing

- WPA3 (SAE), enterprise (802.1X) and WEP networks: listed, not joined.
- Hidden networks are not listed in the flyout. `wifi connect NAME`
  looks for one by name (untested).
- 802.11n/ac/ax rates: data goes at 802.11a/b/g rates only (at most 54
  Mbit/s), chosen by the firmware (section 6). Encryption is done by the
  processor, not the card.
- Channel switch announcements (CSA) are not followed. While joined,
  beacons that name our access point but differ from it (another
  sender, channel, name or security) are ignored as forgeries (PLAN.md
  K1071; `wifi log` has "a beacon naming our AP ... ignored"), so an
  access point that really moves to another channel is lost and found
  again by the usual reconnect (the first try after 1 s).
- Power saving is the firmware's basic one (section 6): no U-APSD, no
  beacon filtering (the card still passes every beacon up, about ten a
  second), no low-power receive.
- Interrupts (PLAN.md K111, written December 2026, not yet seen on the Legion): the
  driver asks for one message interrupt (MSI) and keeps it only if the firmware's
  ALIVE arrives through it at start-up; `wifi log` then says "iwl: interrupts by MSI"
  (or why the card is polled, as before: every 2-50 ms). With interrupts the wifi
  thread wakes when the card has something, plus a safety poll every 100 ms (20 ms
  while joining). Once a minute `wifi log` has a line "wifi thread: N wake-ups in
  60 s (X a second), driver interrupts on/off": connected and idle, X was 200
  polled; with interrupts it should be about 10 plus the card's interrupts (its
  beacons). Worth checking on the Legion: that line, a download (no stalls, no
  "firmware error" lines), and a suspend-free hour connected.
- Interrupt storms (PLAN.md K1330): a cause the driver did not acknowledge (the
  high-priority RX bit, fixed) made the AX201 send 165,000 messages a second.
  A guard now stops using interrupts when 2000 rounds in one second find nothing
  to do (counted only when two such rounds come in a row): `wifi log` (and `log`)
  then says "iwl: interrupt storm: ... CSR_INT ..., CSR_INT_MASK ...,
  CSR_FH_INT_STATUS ...; the card is polled, interrupts tried again in N s" and
  Wi-Fi goes on polled, retrying after 10 s, 20 s, ... up to 10 minutes (back to
  10 s once the last trip is an hour or more ago, its back-off included). If
  messages keep coming with the mask off, a second line says the message
  interrupt was switched off until the retry. Send those lines back: their
  register values name the cause. The once-a-minute "wifi thread: ..." line ends
  with "at most N empty interrupt rounds in a second": during a download that
  is the margin to the guard's 2000. With Wi-Fi
  on, System Monitor's interrupts or `hw interrupts` should show the Wi-Fi vector at a few per second idle.
