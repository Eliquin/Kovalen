# The power kit: what draws the battery, and where

The owner's Legion 5 15IMH6 draws about 25.6 W on battery under Kovalen
(a video playing, the backlight at 100 %), against 10-15 W idle under
Windows (PLAN.md K381). The power kit (G6) finds out where that power
goes. It measures what the hardware can measure, estimates what it
can't, and says which is which. It never changes a setting to measure:
it only reads.

This page covers what each number means, how exact it is, and how to
measure on the Legion.

## The four kinds of value

Every number the kit shows is labelled as one of these:

| Label | Means | Examples |
|---|---|---|
| **measured power / measured energy** | a counter the hardware or firmware keeps | the battery's rate and remaining capacity; RAPL package, cores, graphics, DRAM and platform (PSys) energy; package and core C-state residency |
| **estimate** | worked out from measured numbers, with a stated assumption | the rest of the platform (battery minus package); energy per program and per resource group (package energy split by CPU time) |
| **activity only** | a count of work done, with no energy known behind it | NVMe/AHCI commands and bytes, USB transfers, Wi-Fi frames, sound periods, wake-ups |
| **unavailable** | not readable here, always with the reason | PSys "reads 0: the platform did not enable it"; anything in a virtual machine; the NVIDIA GPU's power without a driver |

Nothing is ever summed across a whole and its parts. Cores and graphics
are **parts** of the package. They are shown beside it and never added
to it. Battery and package come from different meters, so "rest of the
platform" is an estimate and is labelled as one.

## Where the numbers come from

All of it is read through `SYS_HWINFO` (`src/abi/hwinfo.h`, "the power
kit"). The kernel side is `src/drivers/power/`.

### Measured

- **The battery** (`HWINFO_ENERGY.battery`, `power_model.c`). The
  firmware's `_BST` gives a rate (mW) and the remaining capacity (mWh).
  The battery service reads it every 30 s while discharging. The kit keeps
  two independent measures of the energy drawn, both counted only over
  stretches where two readings in a row were discharging:
  - the **rate, integrated** with trapezoids between readings
    (`integrated_uwh` / `integrated_ms`);
  - the **fuel gauge's drop** (`capacity_drop_mwh` / `capacity_ms`). This
    is coarse: whole mWh, and some gauges step in tens of mWh.

  A rate of 0 while discharging is treated as "not updated" (K381's stale
  samples), not as 0 W. Values over 500 W or 10 kWh are the firmware's
  nonsense and are treated as unknown. A gap of over 10 minutes is not
  bridged.

  **Accuracy.** This is the only meter that covers the whole system:
  screen, Wi-Fi, disks, dGPU, fans and voltage-regulator losses. The
  Legion's embedded controller averages the rate itself, over a few
  seconds. With 30 s readings, short spikes are smoothed away. Averages
  over a minute or more are good to a few per cent. `power report` reads
  every 5 s.
- **RAPL** (`HWINFO_ENERGY.domains[]`; Intel SDM vol. 3B 15.10). These are
  the processor's own energy counters, MSRs 0x611 (package), 0x639 (cores),
  0x641 (graphics), 0x619 (DRAM) and 0x64D (platform/PSys), in units of
  1/2^ESU J (MSR 0x606: 61 µJ on the Legion). The 32-bit registers wrap
  in about 44 minutes at 100 W. The kernel keeps 64-bit totals and reads
  them every second, on the kernel watchdog's existing wake-up, so no wrap
  is missed (`HWINFO_EDOM_GAP` would say if one could have been).
  **Accuracy:** Intel models the energy rather than measuring it with a
  shunt. It is close for the package; the parts are approximate. DRAM is
  often absent on laptops. PSys needs the board and firmware to enable it,
  and reads 0 otherwise; the kit says so and never shows "0 W".
  Programs that are not root get the energies in 1/16 J steps, refreshed
  at most twice a second. This is the same rule as `HWINFO_CPU`
  (Platypus, CVE-2020-8694).
- **Package C-state residency** (`cpu.pc2` .. `cpu.pc10`) and **per-core
  C-states** (HWINFO_CPU). These say how much of the time the whole
  processor slept, and how deeply. Deep package states (PC8-PC10) are
  where a laptop's idle power is won.
- **The package C-state limit** (MSR 0xE2, `HWINFO_ENERGY.cst_limit`).
  Bits 3:0 cap the deepest package state. Bit 15 (CFG Lock) means no OS
  can change it before a reset. The kit decodes it for Skylake and later
  client models (SDM vol. 4, table 2-39) and shows the raw value for
  others. A cap at PC2/PC3 keeps the package out of its deep idle states,
  whatever Kovalen does. This is the first thing to check when idle power
  is high.

### Estimated

- **Rest of the platform** = battery − package, from the two meters over
  the same interval. It covers the screen, Wi-Fi, disks, the NVIDIA GPU,
  fans, memory not counted by RAPL, and regulator losses. The two meters
  sample at different moments, so a single reading can be off by a watt.
  Use averages over a minute.
- **Energy per program and per resource group** (`HWINFO_APP_ENERGY`). Once
  a second, the package energy RAPL counted since the last round is
  shared out by CPU time. Each program gets energy × (its CPU time in the
  round) / (all processors' busy time in the round). The kernel's threads
  get the busy time no program had. Programs that ended during the round
  leave their share "unattributed". The rounds conserve energy: programs
  + kernel + unattributed = the package's energy (a KTEST checks this).

  What the estimate leaves out:
  - the package's idle power is charged to whoever ran;
  - an interrupt counts for the program it interrupted;
  - clock speed is not weighed;
  - the screen, Wi-Fi, disks and the rest of the platform are not in it
    at all.

  Treat it as a ranking, not a bill. Each program's share is also added
  to its **resource group** (`rgroup.energy_uj`, `rgroup_get_stats`).
  That counter is what docs/AI.md FR-13's **energy budgets** will be built
  on: a group's energy is counted the way its CPU time and disk bytes
  already are.

### Activity only

- **Wake-ups.** Every wake-up costs power: the processor leaves its idle
  state, and the package often leaves its deep one. The kit counts:
  - **interrupts** per source (`HWINFO_INTERRUPTS`);
  - each processor's **local timer** interrupts;
  - **IPIs** by kind (`HWINFO_WAKEUPS.cpus[]`): reschedule (pauses use the
    same vector) and TLB shootdown. Kovalen has no "call a function" IPI;
  - every **thread's wake-ups**, and those of them caused by its own timer
    (`HWINFO_WAKEUPS.threads[]`; `wakeups` and `timer_wakeups` in
    `struct thread`, counted in `make_ready_where` under the wait lock).

  Interrupts and thread wake-ups overlap, because an interrupt often wakes
  a thread. The top list is a guide to who wakes the machine, not a
  partition of the wake-ups. Kernel threads' counts are coarse (multiples
  of 16) for anyone but root, as their CPU times are in SYS_STATS. Other
  accounts' threads are only summed. `HWINFO_INTERRUPTS` is coarse the
  same way for anyone but root (K473): every count in steps of 16, so the
  keyboard's line can't time someone's typing. So are
  `HWINFO_WAKEUPS.cpus[]`' counts (K494). Each processor's idle part
  (`HWINFO_INTERRUPTS.cpu_idle[]`: its sleeps, their length, the time its
  tick was stopped) is a copy read at most once a second for anyone but
  root, with `idle_sampled_us` saying when (version 4): an idle
  processor's sleep time grows by the whole sleep at the moment a key
  press wakes it, so rounding could not hide that moment. The same holds
  for `HWINFO_POWER`'s idle states (K508): their entries, usage and
  residency are one such copy for anyone but root, with
  `cpu_idle_sampled_us` saying when (version 3) and `cpu.flags`
  `HWINFO_CPUPM_IDLE_KEPT`; System Monitor takes each state's share over
  the copies' own interval, and `power` says how old its counts are. The kernel's
  own `power report` reads the counts directly and stays exact; the
  `power report` program says when its counts are coarse.
- **The idle states follow the firmware (K258).** On a charger change a
  laptop's firmware sends Notify 0x81 ("C-states changed") to every
  processor object; Kovalen then reads the processor's `_CST` again
  (once for the whole burst), keeps what the processor can do and puts a
  different table in force from each processor's next sleep (the counts
  above start again with it). A `_CST` that can't be read, or lists
  nothing usable, keeps the table in force. Notify 0x80 ("performance
  capabilities changed") makes Kovalen read `_PPC`, the firmware's limit
  on the P-states, and log it when it changes: it is not followed, as
  Kovalen leaves the clock to the processor (HWP, above) and tells the
  firmware nothing about P-states (PLAN.md K258).
- **Device activity** (`HWINFO_ENERGY.activity[]`;
  `src/drivers/power/power_activity.h`). Each driver adds one line where
  the work completes:
  - NVMe and AHCI: commands and bytes;
  - xHCI: transfers and bytes (bulk storage and HID reports);
  - iwl: Wi-Fi frames sent and received;
  - the sound mixer: its 5 ms passes while sound plays.

  Each line is one relaxed atomic add into the processor's own cache line.
  `drivers.power` measures its cost.
- **Device power states** (`HWINFO_DEVICE_POWER`). These are read from
  configuration space:
  - each PCI function's **D-state** (PMCSR) and PME bits;
  - for PCI Express functions, the link's **ASPM** (L0s/L1 supported in
    LNKCAP, enabled in LNKCTL), clock power management, and speed and
    width.

  A link that supports ASPM but has it off draws more at idle.

  The NVIDIA GPU is powered off by default (the boot option `dgpu=on`
  keeps it): every NVIDIA function is then left alone, its configuration
  space is not read, and the row says why (`power_devices.c`,
  `dgpu_left_alone`, asking `dgpu.c`).
- **The display, Wi-Fi and sound** (`HWINFO_ENERGY`):
  - the backlight's way (the Intel PWM, ACPI, or software), the last level
    set, and for the Intel PWM the live duty, frequency and panel power;
    the System Monitor's "Display backlight" card shows these first (the
    level Kovalen set and how, the duty as a fraction of the period) and
    the firmware's `_BQC` after them as the firmware's view only: dimming
    through the Intel PWM never reaches it, so on the Legion it stays at
    100 (K1048);
  - Wi-Fi power save, as the driver chose it;
  - the number of open sound streams.

## What the code already shows

These come from reading the code while building the kit. Each is to be
confirmed by measuring on the Legion:

- **Wi-Fi never saves power.** `iwl_mvm.c` sends DEVICE_POWER with CAM
  (constantly awake mode), and the kit shows "power save: off". The AX201
  in power-save mode sleeps between beacons; in CAM its receiver stays on.
- **Wi-Fi sends data at a fixed 12 Mb/s** (`op_tx`). The radio is on air
  longer for every frame than at a negotiated rate.
- **The sound thread wakes 10 times a second even when nothing plays**
  (IDLE_WAKE_MS 100, to watch the headphone jack), and 200 times a
  second while sound plays (5 ms periods, polled LPIB).
- **The kernel watchdog wakes once a second.** The kit uses that wake-up
  rather than adding one of its own.
- **The `net` thread woke 91 times a second on an idle Legion** (measured
  with this kit). It polled every adapter every 10 ms while any adapter's
  interrupts had not been seen - always, because Wi-Fi's adapter (`wlan0`)
  has no interrupt of its own: the `wifi` thread feeds it - and ran the
  stack's timers every 100 ms. G7 made it sleep until its next real
  deadline (`src/drivers/net/netdev.c`, THE NET THREAD'S SLEEP): `wlan0`
  is event-driven (the `wifi` thread kicks for every frame and link
  change), a card with working interrupts gets one safety look a second
  with its link up and one every 5 s without, and the stack's timers (a
  DHCP lease's end, ARP's questions, a fragment's 30 s) set the deadline
  themselves. The `inet` thread (TCP's timers) no longer wakes once a
  second with no timer running, and the `firewall` thread (it keeps
  firewall.conf) no longer looks at /home every 5 s: it sleeps until a
  rule changes, a disk is mounted or /home moves, or a failed save is due
  again (K425; KTEST `firewall_thread_sleeps_until_there_is_work`). On QEMU's e1000 (benchmark `net.power`,
  medians of 5 boots): 90 -> 1 a second idle, 55 -> 1 with an idle TCP
  connection, 10 -> 1 with a DHCP lease; `inet` 1 -> 0.
  **On the Legion, `power report` should show the `net` thread at about
  0-1 wake-ups a second while idle** (0.2 from the Realtek's safety look
  with no cable; none from Wi-Fi), plus one per burst of received frames
  while traffic flows. The `wifi` thread is separate: about 10 a second
  while connected (its own safety interval, `POLL_IRQ_SAFETY_MS`; K399's
  power save work is where that changes).

- **The desktop's polls share one beat** (audit 15, r4 X8;
  `user/programs/desktop/main.c`, THE BEAT). Finished programs, the
  agents', microphone and camera lists, the settings file, the battery,
  the network status, the volume, the Desktop folder and transferk's watch
  each counted their own "1 s (or 2 s) from now", out of step, so an idle
  desktop woke several times a second. They now run on one beat of 1 s of
  uptime (`desk_beat_after`), a wait of a second or more ends on it, and
  compose.c draws nothing when nothing changes: the idle desktop wakes
  about once a second (KTEST `desktop_left_alone_wakes_at_most_once_a_second`
  counts it with this kit's counters over 10 s on QEMU: 24 wake-ups before, 10 after). What could
  be events instead of polls is K1362.

## Where to see it

- **System Monitor → Power** (Ctrl+4). Its cards:
  - **Where the power goes**: the battery, the package with its parts
    beside it, DRAM, PSys, the rest of the platform as an estimate, the
    energy drawn on battery since boot, the battery's sampling (readings,
    period, age), and the package C-state limit;
  - **CPU energy and idle states**: every `cpu.power.*`, `cpu.idle.*` and
    `cpu.pc*` sensor with its average since the monitor started;
  - **Wake-ups**: the busiest sources per second;
  - **Energy per program**: the estimate, now and since each program
    started;
  - **Devices**: D-states, links with ASPM off, and the dGPU's row.

  The monitor's text report (Save report) has the same rows.
- **`power report [seconds] [file]`** in the terminal (`/bin/power`; the kernel shell keeps its own copy until G8d stage 5).
  It records `seconds` (default 60, at most 600) into a text file, by
  default `power-report-<uptime>.txt` in the current folder. The file has
  one CSV row a second (battery rate and the reading's age, the RAPL
  domains in mW, activity), then sections for:
  - the summary;
  - package C-state residency;
  - the top wake-up sources per second;
  - every PCI function's power state;
  - energy per program.

  The same summary is printed to the terminal. Ctrl+C ends a run early,
  and what was recorded is still written.

  **Cost:** the recorder wakes once a second and reads the meters (a few
  MSRs, no IPI). It interrupts every processor only at the start and the
  end (C-state counters). It asks for a battery reading every 5 s instead
  of every 30 s (one AML method through the embedded controller). The
  recorder itself shows up in the wake-up list, as the shell thread, at
  about 1/s.
- **`power state [--json]`** in the terminal: what a shutdown on its way
  is doing (phase, action, urgent, who asked, since when, what it waits
  for) and how the last one ended, from HWINFO_POWER's `shutdown`
  (K1101, K1105; see "Shutting down and restarting").

## Measuring on the Legion

Repeat each measurement at least twice. A run is only comparable with
another run made the same way.

1. **Prepare.**
   - Unplug the charger. Let the machine reach 90-50 % charge: near full,
     the battery reports little, and near empty the voltage sags.
   - Close every program but the terminal.
   - Wait 2 minutes after login, so start-up work is over.
   - Keep Wi-Fi in one state for the whole session (connected and idle,
     or off), and note which.
2. **Idle, backlight 100 %.** Set the brightness slider to 100 %. Run
   `power report 60 idle-bl100.txt` and touch nothing for the minute.
3. **Backlight 50 %**, then **at the floor** (the slider's lowest, 5 %).
   Run `power report 60 idle-bl50.txt` and `power report 60
   idle-blfloor.txt`. The difference in system power between the three is
   the panel's backlight. The package should not change.
4. **dGPU on.** Boot the "NVIDIA graphics on" entry (`dgpu=on`; every
   other entry powers it off). Run the same three runs again. The
   difference in the rest of the platform is the NVIDIA GPU's idle draw
   (on the Legion, 15 December 2026: 23.8 W on, 11.3 W off).
5. **Wi-Fi off** (Settings → Network, or `wifi off`). Run once at
   backlight 50 %.
6. **A video.** Play the same clip in the video player for 60 s, at
   backlight 50 %.

For each run, read off:
- system W (the battery);
- package W and its parts;
- the rest of the platform;
- package C-state residency, and the PC limit from MSR 0xE2;
- the top wake-up sources;
- links with ASPM off.

Send the report files to the developer. They are plain text.

### The Windows comparison

Compare idle with idle at the same brightness, on battery, on the same
charge range:
- Windows: battery saver off, "Best power efficiency" or balanced, no
  programs open, 2 minutes after login.
- Measure with `powercfg /batteryreport` (rates over time) or a tool that
  reads the battery's discharge rate, averaged over the same 60 s.
- If the Windows tool reads RAPL (HWiNFO's "CPU Package Power", Intel's
  Power Gadget), compare package with package too.
- Compare battery with battery and package with package. Never compare
  Windows' battery figure with Kovalen's package figure.

The interesting differences are:
- **package power** (C-state residency explains most of it);
- **the rest of the platform** (Wi-Fi power save, the dGPU, ASPM, the
  panel);
- **wake-ups per second.**

## Shutting down and restarting (src/shell/power.c, audit 13)

Every way to switch off or restart goes through one state machine: the
desktop's Shut down (through `initk`), the kernel console's `shutdown`
and `reboot`, and the power policy (the battery empty, the lid, heat, the
power button). There is one claim for a request that waits for `initk`
and one for the save itself, so a second request joins the first instead
of running beside it: the console says which shutdown is on its way and
who asked, and waits for it.

| Phase | What happens | Budget (normal / urgent) |
|---|---|---|
| asked | `initk` stops the services in order; its answer is read (a refusal, no answer in 5 s or no `initk`: the kernel saves at once) | 75 s / 8 s, then the kernel saves itself |
| programs | no program starts any more (`ESHUTTINGDOWN`, "the computer is shutting down"; K1106); every program gets SIGTERM, the rest are killed - all of them, paged by pid | 5 s + 2 s / 1 s + 1 s |
| work | the disk manager's job (a check is cancelled; a repair stops at its next safe point, what it fixed written, K1212; another job that writes runs to its end), the console's `fsck repair` (stops between folders or entry sets, what it fixed written, the volume left for the next repair), `image` and `recover` (they stop at their next step, their state saved), disks still claimed | 30 s / 3 s |
| network | the access point told goodbye | 0.5 s |
| storage | every volume written and unmounted, the kept log's volume last, so the busy-volume warning and the phase times are in `kernel.log`; a write that failed is said (below) | the save's deadline |
| disks | the disks told the power is going | the save's deadline |
| hold | "Shutting down..." stays up 2 s from the start of the save (the owner's choice) | 0 |
| off | power off or reset; without ACPI power-off every CPU halts | 10 s, then "It is now safe to turn off the computer" |

SIGTERM in the programs phase is the moment a program keeps its unsaved
work. A kui app that asks for it (kui 1.15, `kui_on_terminate`;
docs/TOOLKIT.md) gets the signal as one last message on its own thread
and then ends as if closed: Notepad writes its recovery file there, whole,
and the next Notepad offers the text back (audit 18 H1). The budget is
short (1 s when urgent), so what is written then must be quick. The
prompt "X has unsaved changes" before the shutdown goes ahead is the
desktop's own step (audit 15 r3 F2).

The whole save has a deadline: 120 s, or 30 s when urgent. A phase that
hangs (a dead USB bridge) is then named in the log, the screen speaks
again, and the machine switches off or restarts without it - the person
never has to hold the power button. Each phase's time is logged
(`Power: stopping programs: 812 ms`), the baseline for the Legion.

The switch-off itself is watched too (review r1 of audit 13, K1210): the
firmware's `_PTS` and `_S5` run inside ACPI power-off, and an
embedded-controller wait or an AML loop there can block for good (on the
deadline's path the save may still hold ACPICA on another CPU). If the
machine is still on 10 s after the off phase began, the screen speaks
again, says "The computer did not switch off within 10 s. It is now safe
to turn off the computer.", and every CPU halts. Before any such halt the
HPET NMI watchdog (K371) is stopped: it would see the halted CPUs stop
ticking, and a release kernel resets the machine after 60 s of that - a
restart nobody asked for.

An urgent request (the battery empty, a thermal zone at `_CRT`) tells
`initk` (`INIT_POWER_URGENT`: the services get 5 s in all) and uses the
short budgets; it also makes a normal shutdown that is already on its
way urgent. An urgent switch-off that comes while a restart is on its way
makes it a switch-off, also when `initk` asks for the restart afterwards:
a machine never restarts on an empty battery (logged; K1214). While a
shutdown is on its way the kernel console takes no commands, and kernel
disk work (`power_hold`), new programs and disk jobs are refused with
`ESHUTTINGDOWN` (142, "the computer is shutting down"; K1106, app
interface v1.8): a program or agent can tell it from an ordinary busy
resource (`EBUSY`) and knows not to try again. musl programs see the
same `ESHUTTINGDOWN` (their `<errno.h>` and `strerror` name it; K1281,
docs/MUSL.md). A second shutdown request (`INIT_POWER`) still answers
`EBUSY`: it joins the one on its way, which is not a refusal. `initk`
reads it so. Any other refusal of its `INIT_POWER` (`ENOMEM`: no thread
for the save now) is tried again every second, 5 tries in all, and then
`initk` opens the rescue console with the reason (audit 16 L1): every
service is stopped by then, and a machine that does nothing and says
nothing is the worst outcome.

**A failed final write is said (K1104).** The storage phase keeps the
result of every write (each volume's sync, every disk's cache and
flush) and asks the block layer which disks still hold failed or lost
writes. When any failed, the log says so with the disks' names
(`Power: not everything could be written to the disks (usb0); what was
not is lost, and the volumes may need a check at the next start`), the
shutdown screen shows a second line ("Not everything could be written to
the disks (usb0).") for at least 2 s more, and the record below keeps
it. A clean save logs "every volume was unmounted; their data was
written" only when it was.

**The record of the last shutdown (K1105).** `Kovalen/Logs/shutdown.rec`
on the kept log's volume (192 bytes, CRC-32 checked; src/lib/
shutdown_record.c, fuzzed by `make fuzz-boot` target `shutrec`) is
written power-cut-safe (vfs_save_atomic) by a thread of its own, so a
stuck disk never holds the shutdown: at each start it reads the record
and writes "running"; the save writes "saving" as each phase starts
(with what the work phase waits for), "done" at its end (urgent, the
disks with unwritten data, busy volumes), or "cut" with the phase and
what it waited for when the deadline ends it. The next start reads it,
logs one line (`Last shutdown: cut by its deadline while waiting for
disk work to end (the USB disk's job)`) and keeps it for programs: a
record still saying "running" means the computer stopped without a
shutdown (power loss, a hang, the power button held), "saving" that it
went off during the save. A damaged record is said as damaged, never
half used.

**What a shutdown is doing, for programs (K1101).** `HWINFO_POWER`
version 4 (app interface v1.8) adds `struct hwinfo_shutdown`: the phase
now (`HWINFO_SHUTDOWN_PHASE_*`, as above), the action, urgent, who asked,
since when (the save and the phase) and what the work phase waits for -
and the last shutdown's record as read at this start (`last`: not read
yet, none, stopped without a shutdown, cut while saving, cut by its
deadline, done, damaged). `power state` shows both (`--json` for agents
and scripts). Nothing in it needs root; the names of the asking program
and the disk work are what the console already shows.

Tests: `make test-one KTEST=shutdown` (`src/shell/power_test.c`: one save
for requests from every path at once, the console joining, `initk`'s
answer, the urgent budget, the deadline, the work phase, no new programs,
every program stopped past 128; `a_hung_switch_off` and
`an_urgent_switch_off`; `the_shutdown_record_says_how_each_shutdown_ended`,
`the_shutdown_phase_is_visible_to_programs`,
`a_failed_final_write_is_said_on_the_screen_in_the_log_and_the_record`),
`the_shutdown_check_names_a_disk_whose_writes_failed`,
`hwinfo_power_version_follows_the_callers_size`,
`diskman_repair_stops_at_a_safe_point_when_the_computer_shuts_down`,
the record's parser in `make lib-host-test` and `make fuzz-boot`,
`hpet_nmi_stops`, the repairs that stop
(`fat_damage_repair_stops`, `exfat_fsck_repair_stops`,
`exfat_console_repair_stops`) and `initk_urgent` (`src/proc/
initk_run_test.c`); end to end, `make test-battery` (an empty battery
shuts down cleanly) and `make test-service-kill`.

## Not covered yet (and why)

These are debt rows proposed for PLAN.md. Each is shown as "unavailable"
with its reason where the page has a row for it.

- **NVMe power state and idle residency.** The current power state needs
  an admin Get Features (FID 0x02) in the NVMe driver. APST is the G6
  ACPI/power part's work, and the state should be read where APST is set
  up.
- **D-state transition counts and residency.** Kovalen puts no device
  into D3 at run time yet, so there are no transitions to count. They
  come with runtime power management.
- **PCIe L1 substates (L1.1/L1.2)** live in extended configuration space
  (above 256 bytes). The kernel reaches only the legacy 0xCF8 window here.
- **The NVIDIA GPU's power, clocks and load** need a driver. Without one,
  its D-state is all there is.
- **Bluetooth.** There is no Bluetooth driver, so the controller is
  neither managed nor reported. On the Legion it sits on the AX201's USB
  function.
- **Fan speeds.** The Legion's embedded controller has no documented RPM
  register, and Kovalen never drives the fans (K105).
- **USB device suspend.** USB devices are never suspended, so there is no
  state to show. The controller's D-state is in the device table.
- **Audio codec power state.** The HDA codec's power state (D0-D3 per
  node) is not read. The kit shows the open streams and the mixer's
  passes.
- **A resource group's energy for programs.** The counter is in the
  kernel (`rgroup_get_stats`). `PROCESS_RGROUP_STATS` is part of the
  frozen app interface v1, and a new field needs a v2 layout or a new
  operation.

## The code

| File | What |
|---|---|
| `src/drivers/power/power_model.c` | the arithmetic, pure: RAPL wraps, the battery integrator, shares, MSR 0xE2, the configuration space decoder (host-tested: `make host-tests`; fuzzed: `fuzz-storage-power`) |
| `src/drivers/power/power_meter.c` | the meters, the estimate's rounds, HWINFO_ENERGY, _WAKEUPS, _APP_ENERGY |
| `src/drivers/power/power_devices.c` | HWINFO_DEVICE_POWER |
| `src/drivers/power/power_activity.h` | the drivers' one-line counters |
| `src/drivers/power/power_test.c` | KTESTs (`make test-one KTEST=power_`) |
| `src/drivers/power/power_bench.c` | `drivers.power` (docs/BENCHMARKS.md) |
| `src/proc/process.c` | `process_energy_round`, the per-program lists |
| `user/commands/power_report.h` | `power report` (the program; `src/shell/power_report.c` is the kernel shell's copy until G8d stage 5) |
| `user/programs/sysmon/view_power.c`, `sample.c` (`build_power_kit`) | the Power page |
