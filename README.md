# Kovalen

A 64-bit operating system written from scratch in C (plus a little
assembly), built to become a full operating system for the future: a home
where **people and AI work together as partners** - secure, robust,
resilient and fast, with AI in mind from the start rather than added
later ([docs/AI.md](docs/AI.md), section 3.1). The name comes from the
covalent bond: two partners share, neither owns the other. Every file is
commented to explain not just *what* the code does, but *why*.

It runs in virtual machines (QEMU, VMware) and on one real laptop, a Lenovo
Legion 5 15IMH6: started from a USB stick with Secure Boot on, it shows a
desktop, joins Wi-Fi on the Intel AX201, plays sound, sets the screen's
brightness and reads (never writes) the Windows disk. Hardware support
grows deliberately, one well-tested driver at a time, starting from that
laptop.

> **Status: in development (v0.3, December 2026).** The kernel's version
> is the first line of [kernel-version.txt](kernel-version.txt): an
> element of the periodic table for the generation and a number that
> rises by 1 with every commit into `Development` (*Helium-830*, for
> example). Each build shows it and its commit on the login and lock
> screens.
> [PLAN.md](PLAN.md) says what comes next and what is still owed.

![The console once Kovalen has started: the kernel's report and its services starting](boot-screen.png)

![The login screen, with the build's name and commit](login.png)

![The desktop: Files, Notepad and a terminal](desktop.png)

![The terminal: the hw and uptime commands](terminal.png)

![The Task Manager over the desktop](taskmgr.png)

## What it can do

- Boots on both BIOS and UEFI (using the [Limine](https://github.com/limine-bootloader/limine) bootloader)
- A **boot screen**: the Kovalen logo, every boot step as it happens
  (`[  OK  ]`, `[ WARN ]`, `[FAILED]`) with details under it - CPU model and
  features, RAM, each PCI device, disks and partitions, ... - and a
  progress bar. `log` shows the messages again later; `log problems` only
  the warnings; `log previous` the boot before's (root). Every program can
  write to it too (`program_log`, one system call): the kernel puts the
  program's name, pid and account in front (`files[12] uid 1000: ...`),
  keeps the line on one line, and lets each program write 20 lines at
  once, then 4 a second - the rest are counted and said ("37 lines
  dropped"); its problems are in `log problems` and the System Monitor's
  counts
- Keeps its log across reboots: every message also goes to
  `Kovalen/Logs/kernel.log` on the system disk (the stick), every two
  seconds and at shutdown; the two boots before are `kernel.1.log` and
  `kernel.2.log` - after a crash or a hang, the last lines say how far it
  got. Only root can read them
- Measures itself: `profile [seconds]` (root) samples where the processors
  spend their time - the top kernel functions and programs; the `bench`
  program times a system call, a thread switch, a page fault and a thread
  start, and shows when the boot reached each step
- Draws text on the screen pixel by pixel (its own font renderer)
- Logs everything to the serial port, each line with the time since boot
  (`[   1.234] [  OK  ] ...`) - great for debugging
- Sets up the CPU's GDT, TSS (with emergency stacks) and IDT
- Physical memory manager: tracks every 4 KiB page of RAM, catches double frees
- Virtual memory: its own page tables; code is read-only, data can't be
  executed (W^X + NX); guard pages catch stack overflows; the bootloader's
  memory is reclaimed after boot
- Kernel heap: `kmalloc`/`kfree` with size-class slabs, poisoning of freed
  memory and detection of invalid or double frees
- **Crash reports**: every CPU exception or failed check prints a report
  instead of silently resetting - the registers, a **stack trace with
  function names** (read from kernel.elf's own symbol table), what the
  faulting address is ("a NULL pointer", "a GUARD PAGE", "user memory",
  "not a valid address"...), the decoded error code, then the uptime, the
  process, the memory statistics and the last kernel messages. It always
  reaches the screen (taken back from the desktop by force) and the
  serial port, between fixed markers so tools can cut it out
- Memory statistics (`mem`): RAM kept apart by meaning - **reported** by
  the firmware's memory map (not the same as installed RAM), **managed**
  by the page allocator, **available** now, **reserved** and
  **reclaimable** (see `src/mm/mem_stats.h`) - then RAM in use and its peak, the kernel heap by
  size class with its peak and failed allocations, kernel address space,
  and each program's memory (also in `ps`, and in the desktop's About box)
- Multitasking: kernel threads with guard-paged stacks, a preemptive
  round-robin scheduler (10 ms slices), sleeping, wait queues, mutexes
  and semaphores; a CPU halts when there is nothing to do
- **Multiple processors**: every CPU core of the machine runs threads (up
  to 64), taking them from one shared run queue. Each core has its own
  data (via the GS register), segment tables, local APIC timer and idle
  thread; cores wake each other, keep their TLBs consistent (shootdowns;
  a sleeping core is not woken for one but catches up as it wakes) and
  are all stopped when the kernel crashes. `cpus` shows each core,
  `cpus tlb` where the shootdowns come from, `cpus locks` how often
  locks were contended and how long they were waited for
- **User programs** in ring 3, each in its own address space: a crashing
  program is ended and cleaned up, the rest of the system runs on.
  System calls, an ELF loader, processes (spawn/wait/kill), shared memory
  and message ports for programs to talk to each other, AVX and AVX2 in
  programs (XSAVE: each thread's full vector state is saved, 832 bytes
  with AVX; boot option `noxsave` falls back to SSE only), SMEP/SMAP/UMIP
  (the kernel never runs or reads program memory by accident; programs
  can't learn where the kernel's tables are), and a kernel built with a
  random stack canary: an overflow on a kernel stack is caught before
  the function returns. Each program's stack and memory are placed at
  random addresses (ASLR), and `fuzz` throws thousands of random system
  calls at the kernel as an ordinary user, in every test run (on the
  test ISO). What the whole system has only so many of - pipes, shared
  memory, terminals, audio streams - each account other than root gets
  a share of, so one account's programs can't take it all
  (`src/proc/account_limits.h`)
- A small C library for programs (`user/`), and programs to try:
  `hello`, `greet`, `crashme` (18 ways to crash), `spin`, `inputtest` (shows
  every keyboard and mouse event), `gfxdemo` (graphical, in a window),
  the `desktop` itself, and test programs (on the test ISO only: `make test`
  boots `build/kovalen-test.iso`; `kovalen.iso` carries only the programs above)
- **Desktop apps**, each with a built-in self-test (`<app> --selftest`):
  **Files** (an explorer on kui, the toolkit: a sidebar of
  places - Home, Desktop, Recent, Starred, Trash, your starred folders - and the
  drives by friendly name ("Local disk", "DATA (USB drive)", "System
  (memory)") with a slim bar of how full each is, and an **eject**
  button on USB drives (a toast says when the stick can be pulled out;
  the ejected drive stays listed, greyed, one click from mounting it
  again; root can also unmount other disks from their menu); a Computer
  page of drive cards; clickable breadcrumbs, search-as-you-type, list or icon
  view, sortable columns; **drag and drop** of files and folders to and
  from other Files windows and the desktop (onto the list, a folder or a
  place in the sidebar: moved on the same drive, copied to another, Ctrl
  copies, Shift moves, as in Windows; onto the sidebar's Trash: moved to
  the Trash, as Delete does); cut / copy / paste / rename with progress and
  Esc to cancel (a copy is counted first: it shows how much is done, and
  one that can't fit is refused before it writes anything); a real
  **Trash** in `~/.Trash` with Restore and Empty Trash (Shift+Delete
  deletes for good); **Undo** (Ctrl+Z) of the last renames, moves, copies,
  moves to the Trash and new items (an undo never deletes for good);
  `files --json [FOLDER]` gives a folder as JSON for programs and agents (and `--trash`, `--starred`, `--recent`, `--search TEXT` the Trash with origins, the lists and a tree search); right-click menus everywhere, and a **Properties**
  window: size, dates, volume space, and the owner / group / everyone
  permissions, editable by the file's owner. An agent can drive every
  control through kui's meaning tree, but deleting, emptying the Trash,
  running a program, opening a terminal, changing permissions and pasting
  into another account's home stay the person's (refused with the rule
  that decided). Built not to freeze: a slow folder is read as a kui task
  while the window says how far it got (Esc stops it), and filtering and sorting work in memory - with
  5000 entries a search keystroke costs about 1 ms instead of reading the
  folder again; the folder shown follows changes made elsewhere. Problems
  go into the kernel log (`log problems`) and into its own,
  `/config/files.log`, which anyone can read, and when Files itself
  crashes it adds what it was doing to both and opens the same folder
  next time),
  **Notepad** (files up to 1 GB - a 50 MB file of a million lines opens,
  scrolls and types without a stall; find and replace, word wrap, zoom,
  unlimited undo; Unix, Windows and old Mac line endings and invalid
  UTF-8 kept byte for byte; a save that can't lose the old file, and
  unsaved text kept in a recovery file and offered back after a crash),
  **Calculator** (memory,
  history, exact decimal display), **KCalculator** (the Calculator's
  Basic view and a Scientific view on 256-bit numbers: complex numbers,
  CODATA constants, unit conversions, statistics, integrals, derivatives,
  limits and an equation solver; docs/KCALCULATOR.md), **Paint** (the classic bitmap editor:
  pencil, brushes, airbrush, marker, twelve shapes that stay adjustable
  until you click away, text, fill, colour picker and magnifier; a
  selection to move, copy, resize, rotate, flip, crop and paste; zoom
  from 12.5% to 800% with a pixel grid; undo that keeps only the 64x64
  tiles a change touched; opens BMP, PNG, JPEG and GIF pictures; BMP
  files saved safely; on Kovalen UI with Paste from, drag and drop, a
  right-click menu, recent files and what agents may do said and
  undoable), **Photos** (`imgview`, after the Windows 10 Photos
  app: a dark window that is all picture, a tool bar that hides itself,
  arrows at the edges and the arrow keys for the folder's other pictures,
  sorted as in Files and preloaded; smooth zoom at the pointer with the
  wheel, a slider or + and -, fit and 100 % with a double-click, drag to
  pan; rotate and flip, and save that; animated GIFs; an information pane
  with the camera data and place; a filmstrip and a grid of the whole
  folder, searched by name and sorted by name, date or size; slideshow
  (F5, with its own controls) and full screen (F11); copy the picture or
  its path, open in Paint, set as desktop background, move to the Trash
  (asked first); a menu bar (File, Edit, View, Go) that can be hidden. Built on
  Kovalen UI: every button and menu item has a name and keys, it follows
  the light or dark theme and the scale, and an agent may look around
  but never delete or overwrite. Pictures are decoded by two helper
  processes into shared memory, so the window never waits and a broken
  file can only crash a helper), **Music** (MP3, FLAC
  and WAV with decoders written from scratch - MPEG-1/2/2.5 Layer III with
  LAME/Xing gapless trimming, every FLAC subframe type, PCM up to 32-bit
  and float; songs resampled to 48 kHz and played gaplessly from seconds
  of decoded sound, so the window never stutters the music; a library of
  your home's Music folder and any disk you add, scanned a little at a
  time and cached; ID3v1/v2, Vorbis comment and WAV tags, BMP, PNG, JPEG and GIF covers;
  Songs, Albums, Artists, Folders and Queue views with search and sorted
  columns; shuffle, repeat, play next, a queue you reorder by dragging; a
  seek bar, the system volume, a small spectrum; a tray icon - left click
  plays or pauses, right click skips; Files opens songs in it),
  **Video Player** (`video`, an app from the Kovalen-apps repository,
  installed with `install video.kapp`; the first musl window program: whatever
  the built-in FFmpeg decodes - MKV, MP4, AVI, WebM, MOV, TS with H.264,
  HEVC, VP9, AV1 and more, 10-bit included - all on the processor;
  the picture scaled with its shape kept, the sound mixed down to stereo
  at 48 kHz and the picture kept in step with it; the file's text
  subtitles and a `.srt` beside it; play, pause, seek bar, volume and
  full screen in a bar that hides itself; Space, the arrows, F, M, A for
  the next sound track, S for the next subtitles; it remembers the volume
  and where you stopped; Files opens videos in it),
  **Calendar** (month, week and day
  views, an event editor with repeats, reminders, colours, place and
  notes; drag an event to move it in the week view; search; reminders
  pop up as desktop toasts even when the app is closed), **Search** (finds
  any file or folder by name as you type, like Everything: `report 2026`,
  `*.jpg`, `ext:mp3;flac`, `path:music`, `!tmp`, `a|b`; columns Name, Path,
  Size and Date that sort with a click and resize by dragging the line
  between two headers - a double click fits the column - the widths kept
  in its settings. Its index of every name it may see is kept in your own
  home, in a private `~/.search` (its own file format with a checksum; a
  damaged or old file is rebuilt, never trusted), so it answers at once
  after a restart; it is built again in the background every 6 hours (1,
  6, 12 or 24 hours, or never; F5 or "Index now" for one now) while the
  window keeps answering, and the status bar says how old, how big and
  how many. The gear in the status bar opens its Settings: the interval,
  the folders to index and to leave out, USB drives, hidden files,
  minimize to the tray, start in the tray at login, Ctrl+Space. Minimized
  it waits in the tray - a click brings it back; the right-click menu has
  Show Search, Index now, when it last indexed, Settings and Quit - and
  **Ctrl+Space** anywhere on the desktop shows it with the search
  selected, or starts it), **Task Manager** (laid out like
  Windows 11's: a process table with 15 columns to choose from - Disk and
  Network each program's own traffic, told only for your own programs
  (K14) - search by name, PID or path, Run new task (Ctrl+N: a program
  and its arguments, started as you; only programs in a trusted place
  run; the person's own button, never an agent's), `taskmgr --json` for
  programs and agents (processors, memory, every program with its CPU,
  memory and traffic, disks, adapters), grouped into your processes, Kovalen's (the kernel,
  process 1, the services and everything run by root or a service account)
  and other people's, each group folding away and sorted on its own; the
  kernel's own threads one row each under the Kernel line - name, CPU and
  state (`taskmgr --kernel-threads`; to anyone but root their CPU time
  only in tenths of a second); a
  right-click menu - End process, End process tree,
  Open file location, Properties, Copy; a Services page listing every
  `initk` service - its state, process, account, restarts, critical and
  protected marks, whether it starts at boot, and why it last failed -
  with Start, Stop and Restart that go through `initk` and its rules
  (root only; protected services never stop), Enable and Disable at boot
  (root only, from the next boot on; what the system needs - critical,
  protected, the account and session services and what they need - can
  never be disabled; `service enable|disable NAME` does it too; with
  encrypted homes it takes effect at each boot's first login, when they
  open, and with homes in memory it lasts this boot only - both say so), and for
  root the selected service's last lines: what
  `initk` logged about it and what its processes logged (`service log
  NAME` shows them too); a Startup apps page with the programs your desktop starts
  when you log in - add, remove, switch on and off, and each one's
  startup impact (Low, Medium or High, from the CPU time it used and what
  it read in its first 10 seconds); they run with your
  rights only, from trusted places, and one that is missing or fails is
  logged and skipped; a Performance page with a card and
  60-second graph for the CPU (overall or per core), the memory (what it is
  spent on: programs, shared, kernel heap, file cache, free), every disk
  (read and write speed, each volume's free space), the network adapter
  (receive and send, address, link, packets) and the sound card; a
  Settings page with the update speed and its own measuring cost), **System
  Monitor** (every sensor the machine has, like HWiNFO: processor
  temperatures, clocks, voltage, power and throttling, memory, disk health
  (NVMe SMART), traffic and errors, interrupts - each with its current,
  lowest, highest and average value, the range it should stay in and where
  that range comes from, coloured green, amber or red, with a sparkline and
  a 10-minute graph; a Summary with a verdict and the boot options in
  words (safe mode, writing to USB disks, ...), a searchable inventory,
  diagnostics, an event log, a Thermal page (every temperature as a card
  coloured by level, the firmware's own ACPI sensors among them, with
  their history), a Power page (the battery in detail, a graph of the
  power drawn and the time left at that rate, the charger, the lid, the
  backlight's levels, and the power kit: where the power goes - battery,
  package, cores, graphics, DRAM, platform side by side and never added,
  the rest of the platform as an estimate - the busiest wake-up sources,
  the devices' power states, an energy estimate per program, every value
  labelled measured, estimate, activity only or unavailable; docs/POWER.md),
  a read-only Firmware page (ACPI's interpreter, its
  devices, the firmware's recent events), a Drivers page - every driver built into the
  kernel, what it is for, the devices it runs or why it could not start
  one, as the drivers reported it themselves - the services, and a text
  report with all of it to save or copy; only reads the hardware, never
  writes it), **Terminal** (`kosh`, the shell, in a window - as many as
  you like, each with its own working directory, history, `su` and
  background jobs; programs started there print into it and read what is
  typed there; tabs, find in the scrollback, four colour schemes, a
  right-click menu and a Preferences dialog; Tab completion and Ctrl+R
  history search in the shell), **Settings** (macOS
  System Preferences style: a sidebar whose search finds single settings
  and jumps to them; the desktop's layout and wallpaper - nine pictures
  come with Kovalen - with live previews; notifications and Do Not
  Disturb; the network with a connection test; sound with the volume,
  mute and a test chime; the keyboard layout; the mouse's speed,
  left-handed buttons and natural scrolling; your password and the
  accounts; locking when you are away; the date, the screen and its
  brightness, the disks and the computer, all live - and nothing in it
  ever makes the window wait). They all
  share the desktop's dark, flat **Pantheon look**: one small library
  (`user/look/look.h`) holds the palette and the common controls -
  buttons, text fields, menu bars and drop-down menus, slim scroll bars,
  tabs, switches, sliders, dialogs - so every app matches its window
  frame and the others
- **Settings** the Linux way, standardised the macOS way: every program
  keeps its settings in a small text file (`/config/notepad.conf`) that
  holds only what you changed, over Kovalen's defaults in
  `/res/defaults`. One library (`user/include/settings.h`) reads and writes
  them for every program - typed values, comments kept, saves that a crash
  can't damage - and the `config` command shows and changes them. On a
  FAT32 disk they are kept across restarts (Windows can read them too:
  `Kovalen\Config` on the disk)
- **One clipboard for every program**: copy text in Notepad and paste it
  in Calculator, the Run box or at the console (`clip`); copy files in
  Files and paste them in another Files window - or their paths into
  Notepad. It is kept by the kernel, so it survives the program that
  copied quitting and the desktop restarting. It belongs to the person
  logged in: programs of any other account (services, another user's
  background programs, an account reached with `su`) can't read or
  change it, and it is emptied at logout
- **A login screen, accounts and private homes**: you log in with a name
  and a password (root / toor the very first time - and then Kovalen
  makes you choose your own before going on); root makes more accounts
  (`users create alice`). Each account has its own home folder, which the
  kernel hides from everyone else - another user's home isn't "locked",
  it doesn't exist for you, by any name or path. Passwords are kept only
  as salted PBKDF2-SHA-256 hashes; wrong ones make the name wait, longer
  each time (the login screen counts down: "Try again in 8 s")
- **Execution control and a protected security service**: programs run
  only from the boot image's `/bin` or from places root allowed
  (`security allow`) - not from `/tmp`, a home folder or a USB stick that
  somebody dropped a program on. The security store (accounts, the
  execution policy, the security log) is written by `securityk`, a
  service that not even root's programs can end
- **File permissions**, the Unix way: every file has an
  owner, a group and `rwx` bits for the owner, the group and everyone
  else; `/tmp` is sticky (only a file's owner may delete it). The desktop
  and its programs run as the one who logged in, so a program can't damage
  what the system or someone else needs; `su` and `sudo` (with a password)
  act as `root`. `ls -l`, `chmod` (`644`, `u+x`, `go-w`), `chown`,
  `whoami`, `id`; on a FAT32 disk a file without w bits is read-only, as
  in Windows
- **Files on a real disk**: a PCI bus scan, a SATA (AHCI) driver using DMA
  and interrupts, a write-back block cache (a disk that keeps failing
  writes is made read-only with a loud warning, saves on it report the
  failure instead of "saved", and what it refused is kept in memory
  until a person retries or discards it in Disks or with `disk retry` /
  `disk discard`), MBR/GPT partitions, and a
  **FAT32** filesystem with long names - the disk can be read by Windows
  and Linux, and `format` makes one the way Windows would. Its older
  forms, **FAT16 and FAT12** (small sticks, camera cards), are read and
  written the same way; which one a volume is follows from its number of
  clusters, as on Windows (formatting and resizing stay FAT32). A VFS puts it
  all in one tree: `/disk` (FAT32), `/tmp` (in RAM), `/bin` (the programs),
  `/res` (pictures).
  **Other systems' disks, read-only**: NVMe SSDs, SATA disks and USB disks (external
  hard disks, sticks, card readers - plugged in and out while running),
  with Windows' **NTFS** (compressed, sparse and fragmented files, big
  folders) and **exFAT**: a laptop's Windows partitions and an external
  drive show up as `/disk1`, `/disk2`, ... and nothing on them can be
  changed. (Boot options `nvme=rw`, `sata=rw` and `usbdisk=rw` allow writing FAT32
  (FAT16, FAT12) and exFAT volumes there - exFAT with files bigger than 4 GB, so a
  film fits; NTFS is never written. An exFAT volume that uses TexFAT,
  has unknown flags or a bad checksum, or was not unmounted cleanly
  stays read-only, and the kernel log says why.) **Linux disks** too:
  **ext4** as Linux's `mkfs.ext4` makes it today is read and **written**
  (on devices that may be written, as above) - checksums checked and
  kept, big folders, files over 4 GB, sparse files, symbolic and hard
  links, Linux's owners, groups and permissions exactly as stored
  (Linux's user numbers, which need not match Kovalen's accounts). Every
  change goes through ext4's **journal** first (jbd2, as Linux writes
  it; file data before the metadata that points at it, like Linux's
  data=ordered), so a power cut leaves the volume as it was before or
  after a change, never half-way: the next mount, by Kovalen or Linux,
  replays the journal, and Linux's `e2fsck` finds it clean. ext2, ext3,
  a volume Linux marked as having errors, a damaged journal or one with
  features Kovalen doesn't know, and a few rare features (quotas,
  bigalloc, ...) stay read-only, and the kernel log and the shell say
  why. Big folders keep their hashed index (htree) up to date, as Linux
  does, so a name is found among tens of thousands without reading them
  all. `disk format PART exfat` makes a new exFAT volume (written from
  Microsoft's specification: Windows' cluster sizes, the recommended
  up-case table; the host's `fsck.exfat` checks what it makes), so a big
  USB drive can take files over 4 GiB.
  `format --ext4 sata1` makes a new ext4 volume (flex_bg, folder
  indexes, and room set aside to grow it, as `mkfs.ext4` does); `disk
  resize` and `disk grow` make an ext4 volume bigger, crash-safe through
  its journal (never smaller), and `fsck` checks one (it only looks;
  repairs are Linux's `e2fsck`). Which volume is
  mounted where is up to the disk service
  `diskk`: root can give a stick, by its serial number, its own folder
  (`/backup`), make it read-only or keep it from being mounted by itself
  (`/home/root/Settings/disks.conf`; docs/SERVICES.md section 15).
  Programs use files through system calls - `file_sync` (fsync) puts
  one file on the disk without syncing the whole volume, as a saver needs
  before it renames a new file over an old one; `fsck` checks and repairs a
  volume; `shutdown` writes everything and powers off through ACPI
- **DMA isolation** with an Intel IOMMU (VT-d) when the machine has one:
  every device with a driver can copy only to and from the memory its
  driver gave it, and devices without a driver are blocked once the boot
  is over. The boot menu's *DMA isolation off* entry (`iommu=off`) leaves
  the IOMMU untouched (on a development stick: a release kernel ignores
  `iommu=off`, `iommu=lax` and `intremap=off` and says so in the log). The IOMMU also **remaps interrupts**: a device's
  interrupt message must name an entry made for that device. It **fails
  closed**: a device that makes more than 32 refused accesses in a second
  is quarantined (its DMA stopped for the boot, its driver told), a unit
  that stops answering stops its devices' DMA instead of letting them
  through untranslated, and a device whose bus mastering is off at boot
  starts blocked
- **The NVIDIA GPU powered off by default** (`dgpu=on`, the boot menu's
  "NVIDIA graphics on" entry, keeps it; on the Legion it saved 12 W at
  idle): the NVIDIA
  GPU's functions are kept from every driver, put in D3hot, and the
  firmware's power resources of its PCI Express root port (`_PR3`)
  switched off - D3cold, as Windows and Linux leave an unused dGPU
- **A hardware watchdog for hangs nothing else sees:** an HPET comparator
  sends the boot CPU an NMI every second, which checks that every CPU
  ticks, the watchdog thread runs and the boot is not hung; a release
  kernel resets a machine that stops for a minute (`nmiwd=off` leaves the
  HPET alone). The chipset's TCO watchdog is only looked at, and logged
- **Interrupts by message** (MSI/MSI-X) for the NVMe disk (one vector per
  queue), USB, sound and the wired network: each device proves its first
  interrupt or keeps polling as before. Boot options `intremap=off`
  (remapping off) and `msi=off` (no message interrupts at all) are the
  way back if a machine misbehaves
- **Disks**, a disk manager (Applications > Disks, or `disks` in the
  launcher): every disk with a map of its partitions and free space, and a
  table of volumes (label, type, file system, size, use, mount point).
  Root can make a new **GPT or MBR** partition table, **create**,
  **delete**, **format** (FAT32), **grow and shrink** a FAT32 volume,
  **grow** an ext4 one (only bigger, as `disk resize`/`disk grow` do:
  Kovalen never shrinks ext4), **merge** either with the partition
  after it, **check and repair** a FAT32 (or FAT16, FAT12) one,
  rename it, change a partition's type, mount and unmount, and repair a
  GPT whose first copy is damaged from its backup. Every change runs as a
  kernel job with progress and **Cancel**; the window never waits for the
  disk. **Safety first**: a read-only disk (an NVMe, SATA or USB disk without
  `nvme=rw` / `sata=rw` / `usbdisk=rw`) shows why and offers no change; another
  system's partitions - EFI, Microsoft reserved, NTFS/BitLocker, Windows
  recovery, Linux - are marked with a shield and need their name typed
  before they can be deleted or formatted; every dialog says what will be
  lost; the kernel checks everything again (one job at a time, the disk
  claimed, the table re-read and compared with what the window saw, both
  GPT copies written and read back), and only root may change anything
- **Sound**: an **Intel High Definition Audio** driver (the sound chip
  of practically every PC since 2005, and QEMU's `intel-hda`): it resets
  the controller, talks to the codecs through the CORB/RIRB command rings
  (or immediate commands), reads each codec's graph of widgets and picks
  the outputs itself - built-in speakers, headphones, line out - by the
  firmware's pin descriptions; switches the speakers off while headphones
  are plugged in. 48 kHz 16-bit stereo through one DMA stream; volume
  0-100 % on the codec's amplifier, and mute. Programs: `volume` (show,
  `volume 70`, `volume +10`, `mute`, `unmute`), `beep` (a two-note chime,
  or `beep 440`) and `play file.wav`; one system call, `SYS_AUDIO`
  (`src/abi/audio.h`). A **mixer** in the kernel lets several programs
  play at once: each opens sound streams (any rate from 8 to 48 kHz,
  16-bit or float, mono or stereo) with its own volume, pause, drain and
  a clock of what has been heard (`audio_stream_position`, precise to a
  few milliseconds, for keeping pictures in step with the sound); the
  panel's sound popup has a slider
  per program. No sound card is fine: the boot logs it and goes on
- **Keyboard and mouse**: a PS/2 controller driver; every key (arrows,
  F-keys, keypad, Pause...), key releases and repeats, the lock LEDs, and
  keyboard layouts (US, UK, German, French, Spanish, with dead keys: ^ then
  e = ê); a PS/2 mouse with wheel and 5 buttons; and **VMware's absolute
  pointer**, so the mouse moves in and out of the VM window without being
  captured. One input event system serves both: the console turns keys into
  text (UTF-8, terminal escape codes), and a program can take all keyboard
  and mouse events for itself (the window manager will). Ctrl+Alt+Backspace
  takes them back from a program that hangs - and keeps them: that program
  and its children can't take them again until you hand the foreground on
  (the shell does when it ends or you start another). **Ctrl+Alt+Pause**
  pauses every agent (docs/AGENTS.md); no program sees or can block it
- The console understands UTF-8 (Latin-1 characters such as é ñ ü £) and the
  common terminal escape codes (cursor movement, erasing, 16 colours), and
  draws a mouse pointer; the shell's **line editor** has arrow keys,
  Home/End, Delete, a command history (Up/Down), **Tab
  completion** (commands, programs after `run`, files and folders; a
  second Tab lists the choices), **Ctrl+R** to search the history
  backwards, Ctrl+L to clear the screen, and Ctrl+A / E / K / U / W;
  **Shift+Page Up/Down** (and the mouse wheel) scroll the console back
  through the last 2000 lines that went off the screen
- Drivers: a clock read from a counter that can't miss anything (the
  CPU's invariant TSC, calibrated against the HPET, the ACPI PM timer or
  the PIT and kept in step across CPUs, or the HPET or PM timer itself),
  with a 1000 Hz tick from the PIT, or from the local APIC timer on
  laptops whose PIT is switched off, only on busy processors (an idle
  one stops it and sleeps until its next timer event: tickless idle,
  `nohz=off` keeps it); real-time
  clock (the date), PS/2 keyboard
  and mouse, USB keyboards, mice and disks (xHCI controllers), VMware
  pointer, PCI, AHCI (SATA), NVMe, HD Audio, network cards (Intel e1000/e1000e,
  Realtek RTL8111/8168, Intel Wi-Fi 6 AX201), ACPI power-off
- **Battery, charger, lid and power button** (through the firmware's
  ACPI methods, run by ACPICA; checked in QEMU, a real laptop not yet):
  a battery icon on the panel with the charge, the time left, the
  battery's wear and cycles; "Battery low" at 10 %, "Battery very low"
  at 5 %, and at 2 % Kovalen saves everything and shuts down by itself.
  Closing the lid shuts down cleanly (Settings > Power can make it do
  nothing while you are logged in); Kovalen never sleeps. The power
  button asks "Shut down?" first and shuts down after a minute without
  an answer. The kernel decides all of it, so it happens even when the
  desktop is gone. `battery` in the shell shows the same
- **Using less power** (checked in QEMU, a real laptop not yet): idle
  processors stop their 1 ms tick (tickless idle: a handful of timer
  interrupts a second instead of a thousand) and sleep in the deepest
  MWAIT state the firmware lists that suits the time to their next
  timer event, and are not woken for TLB shootdowns (they flush once on
  waking instead; boot option `lazytlb=off` wakes them as before); freed
  kernel blocks (thread stacks, large heap blocks) wait for one batched
  flush instead of a shootdown each, their addresses and pages reused
  only after it (`src/mm/vmm.c`, "DEFERRED FREES"); the
  firmware's methods reuse the last few memory mappings they gave back
  instead of unmapping each time (every unmap is a shootdown; `acpi`
  counts them, `acpikeep=off` unmaps at once as before), and Intel's
  Speed Shift runs the clock;
  three power profiles - Power saver, Balanced, Performance - in
  Settings > Power and the battery flyout, with "Use Power saver on
  battery" on by default. `power` in the shell shows the profile, the
  idle states with their share of the time, each processor's timer
  interrupts a second and average sleep, and each processor's clock.
  Kovalen writes only three of the processor's power registers, and
  the boot entry "Kovalen (power management off)" writes none, keeps
  the tick and keeps the Wi-Fi radio awake (`idle=halt nohwp nohz=off
  wifips=off`). Every boot entry but "Kovalen (NVIDIA graphics on)"
  (`dgpu=on`) powers the discrete GPU off. An NVMe SSD that can drop to
  its idle power states by itself (APST) is given a table built from its
  own states: the deepest one it can leave within 100 ms, after 50 times
  that latency idle (`src/drivers/nvme.c`, POWER; boot option
  `nvme.apst=off` leaves it as the firmware set it)
- **Networking**: drivers for the Intel e1000 and e1000e (what QEMU,
  VirtualBox and VMware emulate) and the Realtek RTL8111/8168 (the wired
  port of many laptops), with DMA descriptor rings and interrupts; the
  link is watched (a cable pulled out or plugged in shows within a
  fraction of a second); an IPv4 stack - Ethernet, ARP (with a queue for
  packets waiting on an answer), routing to the gateway, fragment
  reassembly that refuses overlaps, ICMP and a **DHCP client** (address,
  gateway, DNS servers, domain) - which runs outside the kernel, in the
  network service `netk`, with the WPA2 key handshake: a malformed answer
  crashes a service that is started again, not the kernel. **TCP** after RFC 9293: the whole state
  machine, unguessable initial sequence numbers (RFC 6528), window
  scaling, round-trip timing and back-off (RFC 6298), fast retransmit and
  NewReno recovery, slow start, Nagle, delayed ACKs, zero-window probes,
  keepalive, RFC 5961 challenge ACKs, bounded buffers and a SYN-flood-proof
  backlog (SYN cookies when it is full, a share per remote address, small
  buffers until a connection is accepted); **UDP**; a loopback interface (127.0.0.1). Programs get
  **sockets** - handles that work with `handle_wait` - through
  `SYS_SOCKET` (`src/abi/socket.h`), a BSD-style layer (`sockets.h`:
  `tcp_connect("example.org", 80, 5000)`) and a **DNS resolver** in the
  user library (`dns.h`: A and AAAA, CNAME chains, a TTL cache, random
  IDs and ports, retries, TCP fallback, `/config/hosts`). Tools:
  `ifconfig`, `ping example.org`, `nslookup`, `nc` (connect or listen),
  `fetch` / `wget` (plain HTTP/1.1 - there is no TLS, so no https://),
  `netstat` and a small `httpd`. No IPv6 or TLS.
  **Wi-Fi** for one card, the Intel Wi-Fi 6 AX201 of the Lenovo Legion 5
  (written from documented behaviour; QEMU can't emulate the card, so it
  is **untested on the hardware** - see [WIFI_TESTING.md](WIFI_TESTING.md)).
  The driver wakes the card, loads Intel's firmware through the gen2
  "context info", and drives it with command, TX and RX DMA rings.
  Every wait has a time limit, and the card only ever reaches memory the
  driver allocated for it. The driver then reads the NVM and the
  regulatory domain and scans 2.4 and 5 GHz. A station layer, tested in
  QEMU against a simulated access point, parses beacons, does open
  authentication and association, the **WPA2-Personal** 4-way handshake
  with CCMP (PBKDF2, the PRF, AES key wrap and CCMP checked against the
  standards' test vectors; AES in constant time: AES-NI, or a bitsliced
  S-box without it) and open networks. It converts 802.11 to and
  from Ethernet, so DHCP, TCP and the rest work unchanged, and it
  reconnects after a loss (a connection counts as lost, as in Linux,
  after 19 beacons missed in a row with nothing heard from the AP for
  4 of them; leaving flushes the card's TX queue before removing it).
  Under load the Wi-Fi thread handles at most 16 frames each way per
  round before polling the card again. WPA3 and enterprise networks are listed as
  not supported. Saved networks keep the key derived from the password,
  never the password, in a root-only file in `/config`, and connect at
  boot. The firmware comes from linux-firmware and is never committed:
  `tools/fetch_firmware.sh` downloads it with pinned SHA-256 sums, and
  the ISO builds without it (the flyout then says "firmware missing").
  Use it from the panel's network flyout, from Settings > Wi-Fi, or
  with `wifi` (`scan`, `connect`, `disconnect`, `status`, `log save`;
  `wifi auto NAME on|off` and `wifi priority NAME 0-15` choose which
  saved network joins first). Disconnecting by hand stays disconnected
  until you connect again or switch the radio off and on
- **A firewall**, on from the first boot: nothing on the network can
  connect to this computer until root allows it. Replies to its own
  traffic (web pages it fetches, DNS answers) always come back. Other
  computers' pings get no answer unless root turns that on. What it
  drops it drops silently, so a port scan learns nothing. As root,
  in the Terminal:
  `firewall` shows the state, the rules and the drops;
  `firewall allow tcp 80` lets a web server in (`udp 5000-5010`, or
  `tcp 22 from 192.168.1.0/24` for one network only);
  `firewall remove tcp 80`; `firewall ping on`; `firewall off`;
  `firewall drops` lists what was refused, and `firewall check tcp 80`
  says whether a port can be reached. Settings > Network has the same
  switches and rules, and `httpd` and `nc -l` say when the firewall
  blocks the port they listen on. The rules are kept in
  `/home/root/Settings/firewall.conf`. Every table someone on the
  network could fill has a limit (PLAN.md, "The network against
  threat 1"). Since G7b: network **profiles** - a network root marks
  with `firewall network home` is Home (known by its gateway's MAC and
  its Wi-Fi name); every other one is Public: nothing in, no pings.
  Rules that **block** (`firewall block both with 10.0.0.5`), rules for
  **one app** and for what it may **reach** (`firewall allow out tcp
  443 to 1.2.3.0/24 app mail`: an app with outgoing rules gets only
  those; `firewall strict on`: every app needs one), rules **for a
  while** (`... for 30m`), each with a hit counter and its last use
  (`firewall rules`). `firewall explain tcp 10.0.0.7:22` says which rule
  decides and why; `firewall report` gives the whole record as lines a
  script or an agent can read (SYS_NET's NET_FW_REPORT, versioned).
  Every change, profile change and refusal is in the security log
- A little shell: `help`, `status` (memory, processors, disk space,
  uptime and your programs with their PIDs, printed once), `clear`, `echo`
  (also `> file`), `info`, `mem`, `uptime`, `date`, `ps`, `programs`, `run`, `jobs`, `kill`, `sleep`,
  `desktop`, `pwd`, `cd`, `ls`, `cat`, `touch`, `cp`, `mv` (both save safely: the destination is replaced whole or not at all), `transfer` (copies, moves and deletes through transferk, the Transfers queue), `rm` (`rm -r` judges the real path, links resolved, refuses `/` and a tree holding a mounted volume or a bind's source, and never steps onto another volume while it deletes), `mkdir`, `rmdir`, `find` (`-name '*.txt'`, `-type f|d|l`, `-maxdepth`, `-mindepth`, `-newer`: never follows a link, stays on the volume of each path, at most 64 levels, an unreadable folder said and counted), `df`,
  `sync`, `disks`, `lspci`, `acpi`, `mount`, `umount`, `format`, `fsck`, `keymap`,
  `input`, `log`, `crash` (development kernels only), `reboot`, `shutdown`, `battery`; for accounts `whoami`, `id`,
  `su`, `exit`, `sudo`, `chmod`, `chown`, `ls -l`; `clip` for the
  clipboard; `ifconfig` (or `net`), `ping`, `nslookup` (or `host`), `nc`
  (or `netcat`), `fetch` (or `wget`), `netstat`, `httpd`, `wifi` and `firewall` for the network
  - kosh's `help` lists the /bin commands by group (system, processes,
    files, storage, users, security, hardware, power, apps, other);
    `help files` shows one group, `help ls` one command's usage (its
    `--help`), `help --all` every program in /bin and the installed apps.
    Each command names its group in its own definition; the build makes
    kosh's index from those lines (tools/command_index.sh), so `help` and
    Tab after `help` read no file for it (K1786). The network and service
    tools are programs of their own without a group yet (K1788). The
    rescue console's own `help` (the kernel shell) still lists its
    commands by category, marking root's `[root]`
  - `--json` (K1790): `ps`, `df`, `disk list|show|jobs`, `log`, `sensors`,
    `netstat`, `ifconfig` and `service [list]|status` (and most other
    commands) print one JSON object for scripts and agents - a
    `"version"`, snake_case keys with their units, `"errors"` and `"ok"`,
    no half object ever, and never more than the text shows the same
    caller. The convention and every schema: docs/JSON_OUTPUT.md
  - `eject` makes a USB drive safe to remove. The person logged in may
    `mount`, `umount` and `eject` their USB drives (root: any disk, and
    a directory of its choice), the same rule the kernel applies to the
    Files app
  - `disk` (root) edits partitions as the Disks app does: `disk show usb0`,
    `disk new-table usb0 gpt`, `disk create usb0 2G [fat32|raw] [LABEL]`,
    `disk delete|format|merge|resize|label|name|type|check ...`, `disk
    grow usb0p2` (an ext4 volume fills its partition), `disk jobs`, `disk
    cancel`. Anything that destroys data says what is lost
    and asks for the disk's name typed back; Ctrl+C stops a job that can
    be stopped safely
  - `date set 2026-12-08 14:30` and `timezone set +01:00 Berlin` (root)
    set the clock and the time zone; `lock` locks the screen as the
    desktop's Lock does
  - `hw` shows the hardware as the System Monitor sees it (`hw drivers`,
    `hw usb`, `hw sensors`, `hw watchdog`, `hw interrupts`, `hw thermal`,
    `hw power`, `hw firmware`, `hw all`) and
    `boot` the boot check, Secure Boot, the policy, the boot options and
    each boot step's time; both print `sysmon --print PART`, and
    `sysmon --json` gives the verdict, the findings, every sensor, the
    drivers and the services as JSON for programs and agents
  - `power` shows the processor's power profile, Speed Shift, idle
    states and clocks; `power saver|balanced|performance` and `power
    battery-saver on|off` change them (root or the person logged in)
    and keep the choice in the caller's own Settings (desktop.conf's
    [power], as Settings > Power does; K207), so the next login has it;
    `power report [seconds] [file]` records where the power goes for a
    minute (or what you ask) into a text file and prints the summary
    (docs/POWER.md: how to measure on the Legion)
  - `sensors` prints every temperature: the firmware's own sensors
    (ACPI thermal zones, Intel INT3403) with their since-boot range and
    critical level, the processor's package and cores, and the fans
    ("controlled by the firmware")
  - `kill` now stops a program politely (SIGTERM, then a kill after
    the grace period; `kill -9` at once); `nice PID low` changes its
    priority (above normal: root), `suspend` and `resume` pause it - for
    its owner or root, never process 1 or the security service
  - `firewall`, `security` and `volume` are commands of their own now
    (no `run`); `volume apps` lists the programs playing and `volume app
    music 40` sets one program's volume, as Settings > Sound does;
    `startup` lists and edits your startup apps (`startup add notepad`,
    `startup disable ID`, `startup remove ID`) and each one's startup
    impact, as the Task Manager does
  - `search WORDS` finds files by name with the Search app's own index
    and rules (`search --in /disk1 *.jpg|*.png`, `ext:mp3;flac`,
    `--sort size`); `du [FOLDER]` shows how big each folder is; `recover [--partial]
    SOURCE DEST` (root) copies a file or a whole folder onto another disk,
    checked and resumable (see "Recovering files")
  - `ln -s TARGET NAME` makes a symbolic link, `ln FILE NAME` a hard
    link (a second name for the same file), and `readlink NAME` shows
    where a link points; `ls` shows a link as `name -> target`. Only the
    RAM file system (`/tmp`) has links now; FAT disks have none, so
    `recover` and the Files app skip links there and list them
  - When something keeps failing (root): `crashes` lists what crashed in
    this boot - programs, services, the kernel - and `crashes previous`
    in the boot before (its log is kept on the system disk); `service
    log NAME [previous]` shows what one service said and did; `config
    --user ana check` / `config --user ana reset desktop` repairs one
    person's settings (a reset keeps the file as
    `desktop.conf.before-reset`)
- **Graphics** (in user mode, `user/gfx/`): a program can take over the
  screen; it draws a whole frame in its own memory and the kernel copies
  only the parts that changed ("dirty rectangles") - no flicker, little
  work. The drawing library has rectangles, lines, smooth (anti-aliased)
  lines, circles and rounded rectangles, soft shadows, gradients,
  transparency (premultiplied alpha), clipping, image copying and smooth
  scaling; **proportional anti-aliased fonts** (Inter and JetBrains Mono,
  5 sizes, UTF-8, word wrapping, "…" when too long), pre-drawn into one
  **font file** that programs map at their first text and share (see
  Fonts, next); a careful **BMP**
  reader and writer (every common variant, also RLE and transparency;
  fuzz-tested); and **PNG, JPEG and GIF decoders** written from scratch
  (DEFLATE, every PNG colour type, Adam7; baseline and progressive JPEG,
  every subsampling, CMYK, EXIF orientation and camera data, decoding at
  1/2, 1/4 or 1/8 size for speed; animated GIFs), checked against
  reference decoders and fuzzed. Icons and a wallpaper come along in `/res`.
- **Fonts** (`user/gfx/fontpack.h`, `fonts.c`): every font and size is a
  picture drawn ahead of time with FreeType (`tools/make_font.py`) and
  kept in one versioned binary file, `/res/fonts/fonts.kfp` (417 KB: 14
  fonts). A program maps it read-only at its first text - the pages are
  the page cache's, so all programs share one copy - and checks all of
  it first (every offset, length, count and table; a damaged or hostile
  file is refused with the reason, never read past; fuzzed by `make
  fuzz-net-quick`). The file is in the boot's list of hashes like every
  boot file: changed on the stick, it is left out. Without it (missing,
  left out, refused) programs draw with two small fonts built into the
  library, Sans 13 and Mono 14, and log why once - so the login and
  secure screens always have text. Before, the fonts were C arrays
  compiled into every program: 225-370 KB per graphical program, 4.4 MB
  in all.
  The console keeps running out of sight and comes back when the program
  ends - or when you press Ctrl+Alt+Backspace
- **A desktop**, **started automatically** at the end of the boot (the
  console is the fallback - see below), with **two layouts**, switched live
  by right-clicking the bar. **Pantheon** (the default, like ByteShell's
  Pantheon layout and Linux Lite's panel): a thin dark panel along the top
  with an **Applications launcher** (a toolbar with your picture and name
  and Home, Search, Settings, Lock and power buttons; the apps as a grid of
  big icons with stacks or an A-Z list, search as you type, Enter runs a
  command when nothing matches; your pinned apps as a list at the right,
  which Settings > Appearance can hide), an **open-apps
  drop-down** (icons and titles or icons only; switch, minimize, close,
  right-click menu, pinned programs, keyboard), the date and time in the
  middle with a **calendar** pop-up (big time and date, a month grid with
  week numbers and event dots, zoom out to the year and the decade,
  keyboard navigation, today's agenda and a "+ Add event" box that takes
  `14:00 Lunch with Ana`); on the right, ordered like Windows 10's corner
  from the edge inwards: a strip that **shows the desktop**, the
  **notifications bell**, a **volume** icon (slider, mute, the wheel), a
  **network** icon (link, address, router; a toast when the cable comes
  or goes; Wi-Fi networks with signal bars, a password field,
  Connect / Disconnect / Forget), a **power button** whose pop-over (after SliTaz's panel menu)
  has a **brightness** slider, shortcuts and Lock / Log off / Restart /
  Shut down, the keyboard layout, and the **tray**: a chevron whose
  flyout holds the icons of programs running in the background (the
  window protocol's `WM_TRAY_SET`; `run traydemo &` tries it). Window
  title bars have minimize, maximize and close on the right, as on
  Windows. **Classic**, in the
  style of Windows 7: a dark glass
  taskbar with a round Start button, program buttons (pinned and running,
  grouped per program) with **live thumbnails**, a two-line clock with a
  calendar, and "Show desktop" in the corner; a two-column **Start menu**
  with pinned and recent programs, All Programs, **search as you type**
  (programs and pictures), links, and Shut down / Restart / Exit to
  console; **files on the desktop**: your `~/Desktop` folder as icons on
  the wallpaper, in both layouts (select, rubber band, double-click to
  open, F2 renames in place - names up to 255 bytes, the name without its
  extension selected, Shift or the mouse to select -, Delete to the
  Trash, Ctrl+C / X / V; the
  wallpaper's menu makes a New folder or New text file), **icons where
  you put them** - drag one onto the wallpaper and it snaps to that cell
  of the grid, its place saved by name in your `desktop.conf`, new icons
  fill the free cells around the placed ones, "Sort by name" and "Align
  to grid" in the wallpaper's menu, an "N more" cell that opens Files
  when they don't all fit, icons off a smaller screen put in free cells
  without losing their places - and **drag and
  drop** between the desktop and Files - copy or move as Windows decides
  it, a "+ Copy" / "Move" badge under the pointer, Esc to cancel; up to
  four copies or moves into the desktop at once, each with its own
  progress box and Cancel, more waiting their turn; glass **window frames** with minimize, maximize
  and close, moving, resizing from every edge, double-click to maximize,
  **Aero Snap** (drag to the top or a side), Alt+Tab, Win+D, Win+R,
  Win+Up/Down, Alt+F4; a window that a running program closes and opens
  again (Search back from the tray, a settings window) comes back where
  it was, at its size and maximized if it was, fitted to the screen if
  that changed (K193: the last four titles per program); a program may let the
  person move a window by its body (`WM_MOVE_START`, K786: only during
  their own press); **Ctrl+Alt+Del** and a **lock screen** that the
  desktop can't fake (Win+L, Lock in the power pop-over or the
  Ctrl+Alt+Del menu: the kernel locks the session and covers the desktop
  with its own secure screen, `login --secure` - a big clock over the
  wallpaper until Ctrl+Alt+Del, then your password, which only that
  screen sees, and a countdown after wrong ones; docs/SERVICES.md
  section 14); **notifications**
  - islands that drop in from the panel (docs/NOTIFICATIONS.md: at most
  three, the microphone/camera privacy island first, X to close,
  double-click to open the app that sent them, their place, distance and
  time in Settings) that programs post with `wm_notify()` or
  `run notify TITLE TEXT`, kept in the bell's list; and its own Run, About
  and message windows.
  The window manager is an ordinary **user program** - a "server": other
  programs talk to it through message ports (`user/wm/protocol.h`) and
  draw into shared memory it lends them; the `wm` library hides all that
  (`wm_window_open`, draw, `wm_window_present`, `wm_wait_event`). The same
  program also runs without the desktop, full screen. Programs can't hurt
  it: every message is checked, a program that stops reading its messages
  is cut off, a crashed program's windows just go away (with a "has
  stopped working" message), a hung one gets "(Not Responding)" and can be
  ended with a second click on X. And if the desktop itself crashes, the
  kernel starts it again; its programs are told and close. It composes on
  a **steady clock at the screen's refresh rate** (read from the
  monitor's EDID; 60 Hz when unknown, `[display] refresh_hz` to
  override), repainting and copying only what changed; programs that
  animate get a **frame callback** once per frame ("your frame reached
  the screen at T, the next is at T'") and draw exactly at the screen's
  rate - none while minimized or covered. A program that redraws all of
  its window every frame (a video player, a game) can use **whole
  frames**: two in its shared buffer, drawn into the hidden one and
  flipped, with no copy in the program; and a window can go **full
  screen** (no frame, no panel or taskbar). **Super+F** shows frame times,
  missed frames and pixels per frame in the corner. Other programs can
  read the **window list** (titles, programs, states), follow its changes
  and activate, minimize or politely close windows of their own user
- **A clear line between the console and the desktop**
  (`src/session/session.h`): the kernel decides once, at the end of the
  boot, and logs why - the desktop, or the text console with the shell
  when the boot menu's *console only* entry was chosen, there is no usable
  screen, the desktop program is missing, or it crashed 3 times within a
  minute. The desktop owns the screen and input only through system
  calls; the console comes back when it exits, crashes, on
  Ctrl+Alt+Backspace, and for a kernel crash report
- An automated in-kernel test suite (`make test`), and a **hardware
  matrix** (`make hw-matrix`) that boots the real system on 25 different
  virtual machines and checks each ends up in the right place

See [ROADMAP.md](ROADMAP.md) for where it's going: the goal is a simple
desktop with a file manager.

## Project layout

```
src/
  kernel.c            the entry point - START READING HERE
  arch/x86_64/        everything specific to the x86-64 CPU
  drivers/            hardware: screen, serial, timer, PS/2 keyboard and mouse,
                      VMware pointer, PCI, SATA, NVMe, ACPI, usb/ (xHCI,
                      HID keyboards and mice, mass storage), net/ (network
                      cards: e1000, RTL8168; iwl/ the Intel AX201 Wi-Fi)
  net/                the network stack: ARP, IPv4, ICMP (SYS_NET); the
                      channel to netk (service.c); UDP, TCP, loopback,
                      sockets (SYS_SOCKET); wifi/ the 802.11 station
                      and CCMP
  input/              the input hub, keyboard layouts, keys -> console text
  block/              disks: the block cache, partitions, RAM disks
  fs/                 files: the VFS, FAT32, exFAT, ext4, NTFS (read-only),
                      ramfs (/tmp), bootfs (/bin, /res),
  mm/                 memory management
  sync/               locks
  lib/                support code: strings, printf, panic, font
  proc/               user programs: processes, system calls, ELF loader, IPC
  abi/                definitions shared by the kernel and user programs
  session/            the login screen loop, logging out, homes.c (/home and /config)
  shell/              the command line
  test/               the test framework
  limine.h            the bootloader's official header
user/
  include/kovalen.h   the C library for programs (system calls, printf, malloc)
  lib/                its implementation, and crt0.asm, where programs start;
                      settings.c and settings_format.c (settings.h)
  gfx/                the graphics library: drawing, fonts, damage lists, and the
                      BMP, PNG, JPEG and GIF picture formats
  gfx/fonts/          the two built-in fonts, used when the font file can't be
                      (generated by tools/make_font.py)
  wm/                 windows: the protocol, and the library programs use
  programs/           the programs (one .c file each)
  programs/desktop/   the desktop: window manager, panel and launcher, taskbar, Start menu
  user.ld             the memory layout of a program
  musl/               Kovalen's port of musl, the C library of ported programs
                      (docs/MUSL.md)
  rust/               Rust programs on Rust's own std and Kovalen's musl, built
                      with tools/kovalen-rustc and kovalen-cargo (docs/RUST.md)
res/                  icons and wallpapers (PNG), shown as /res
res/defaults/         every program's default settings, shown as /res/defaults
res/fonts/            the font file (every font and size), shown as /res/fonts
                      (and /res/licenses: the third-party licences, made at
                      build time by tools/make_licenses.sh into build/licenses)
fonts/                the fonts' licenses
tools/                scripts that made the fonts and the pictures
tests/                scripts and config for `make test`
```

Tests live next to the code they test, in files ending in `_test.c`.

## Reading order

Read the files in the order the computer runs them:

| # | File | What you learn |
|---|------|----------------|
| 1 | `limine.conf`, `linker.ld` | How the bootloader finds the kernel, and where each section goes in memory |
| 2 | `src/kernel.c` | **Start here.** The boot sequence, in two phases (and `arch/x86_64/stack_switch.asm`, the jump between them) |
| 3 | `src/boot/boot_info.c` | Asking the bootloader for things, and copying the answers |
| 4 | `src/arch/x86_64/io.h`, `cpu.h` | Talking to hardware ports; controlling interrupts |
| 5 | `src/drivers/serial.c` | The simplest possible driver |
| 6 | `src/drivers/screen.c`, `src/lib/font.c` | What a framebuffer is; drawing letters from pixels |
| 7 | `src/lib/kprintf.c` | Writing printf without a C library |
| 8 | `src/arch/x86_64/gdt.c` | CPU segments, the TSS and emergency stacks (and a real bug story!) |
| 9 | `src/arch/x86_64/idt.c`, `interrupts.asm` | **The hardest part:** how interrupts work |
| 10 | `src/lib/panic.c`, `src/arch/x86_64/stacktrace.c` | Stopping safely after a bug; finding the cause |
| 11 | `src/arch/x86_64/probe.asm`, `extable.c` | Memory accesses that are *allowed* to fail |
| 12 | `src/sync/spinlock.h`, `src/sched/preempt.h` | Why shared data needs locks, and how they work |
| 13 | `src/mm/memory.h`, `src/mm/pmm.c` | Physical vs virtual memory; handing out RAM pages |
| 14 | `src/arch/x86_64/paging.h`, `src/mm/vmm.c`, `src/arch/x86_64/tlb.h` | Page tables, enforced W^X and no-execute, frozen kernel layout, all-or-nothing mapping, owned KVA blocks, TLB invalidation (and why a sleeping CPU may skip it until it wakes) |
| 15 | `src/mm/kheap.c`, `src/mm/kheap_internal.h` | `kmalloc`/`kfree`: slabs for small objects, guarded pages and an authoritative registry for large ones (a few freed ones kept mapped for reuse, poisoned); every piece of metadata validated before use; `mem check` walks it all |
| 16 | `src/arch/x86_64/pic.c` | How devices signal the CPU |
| 17 | `src/drivers/timer.c`, `src/drivers/rtc.c`, `src/lib/time.c` | Counting time; reading the date; calendar maths |
| 18 | `src/lib/list.h` | The linked list used everywhere in the kernel |
| 19 | `src/sched/thread.h`, `context_switch.asm`, `sched.c` | **Multitasking:** threads, switching, the scheduler |
| 20 | `src/sched/wait.h`, `src/sync/mutex.c`, `semaphore.c` | Sleeping until something happens; locks that sleep |
| 21 | `src/drivers/keyboard.c`, `src/input/scancode.c`, `src/input/tty.c` | A real driver: scancodes; turning key presses into text in a ring buffer, and waking a waiting thread |
| 22 | `src/shell/shell.c` | Putting it together. **Add your own commands here!** |
| 23 | `src/test/ktest.h`, any `*_test.c` | How the kernel tests itself |
| 24 | `src/proc/process.h`, `src/arch/x86_64/user_mode.c`, `src/arch/x86_64/fpu.c`, `src/lib/stack_protector.c` | **User mode:** what a process is; FPU state (XSAVE, XCR0 and the save area's size from CPUID, xsaveopt's rule), SMEP/SMAP/UMIP, the `syscall` instruction, the stack canary |
| 25 | `src/arch/x86_64/gdt.c`, `user_entry.asm` | Ring 3 segments; entering user mode and coming back on a system call |
| 26 | `src/abi/syscall.h`, `src/proc/syscall.c`, `uaccess.c` | The system call interface, and never trusting a program's pointers |
| 27 | `src/mm/vmm.c` (address spaces), `src/proc/process_memory.c` | One address space per process; memory regions |
| 28 | `src/proc/elf.c`, `src/proc/process.c` | Loading a program file; the life of a process, from spawn to zombie |
| 29 | `src/proc/object.c`, `shm.c`, `port.c` | Handles with rights; shared memory; message ports |
| 30 | `user/lib/crt0.asm`, `user/include/kovalen.h`, `user/lib/*.c` | The other side: a C library for programs, `malloc` |
| 31 | `user/programs/*.c` | Programs! Start with `hello.c` and `crashme.c` |
| 32 | `src/drivers/pci.c` | Finding the devices: the PCI bus, configuration space, BARs |
| 33 | `src/drivers/ahci.c` | **A real disk driver:** command lists, DMA, interrupts, error recovery |
| 34 | `src/block/block.h`, `block.c` | Block devices; a write-back cache (per-bucket locks, CLOCK reuse, clustered I/O) and a flusher thread |
| 35 | `src/block/partition.c` | MBR and GPT partition tables (and their checksums) |
| 36 | `src/fs/vfs.h`, `vfs.c` | **The VFS:** paths, mount points, open files as handles |
| 37 | `src/fs/ramfs.c`, `bootfs.c` | Two simple filesystems: one in RAM, one for the boot programs |
| 38 | `src/fs/fat.h`, `fat.c` | **FAT32:** clusters, the FAT, long names, formatting, checking; FAT16 and FAT12 (12-bit entries, the fixed root directory) |
| 39 | `src/fs/storage.c`, `src/proc/syscall_file.c` | Mounting disks; file system calls from programs |
| 40 | `src/drivers/acpi.c`, `src/shell/files.c` | Powering off; the file commands of the shell |
| 41 | `src/drivers/ps2.c` | The PS/2 controller: two devices on one chip, and never hanging on a dead one |
| 42 | `src/abi/input.h`, `src/input/input.c` | **The input hub:** one event format for every device; modifiers, grabs, merging mouse moves |
| 43 | `src/input/keymap.c` | Keyboard layouts and dead keys; Unicode code points |
| 44 | `src/drivers/mouse.c`, `src/drivers/vmmouse.c` | Mouse packets and staying in step; VMware's "backdoor" for the absolute pointer |
| 45 | `src/drivers/screen.c`, `src/lib/kprintf.c` (again) | UTF-8 and escape codes; drawing a pointer over text; messages from interrupt handlers |
| 46 | `src/lib/line_edit.c` | A line editor with history, shared by the shell and programs |
| 47 | `src/proc/syscall_input.c`, `user/programs/inputtest.c` | Giving a program the keyboard and mouse, safely |
| 48 | `src/lib/klog.c`, `src/arch/x86_64/cpu_info.c` | Status messages with a history; asking the CPU what it is (CPUID) |
| 49 | `src/boot/boot_screen.c`, `src/drivers/screen.c` (again) | The boot screen: a text window, scaled letters, a progress bar; the back buffer that makes scrolling fast |
| 50 | `user/gfx/gfx.h`, `pixel.h`, `surface.c`, `draw.c` | **Graphics:** surfaces, premultiplied alpha, dividing by 255 fast, clipping lines |
| 51 | `user/gfx/shapes.c`, `blit.c` | Anti-aliasing by distance; shadows; copying and scaling images (fixed point, bilinear) |
| 52 | `user/gfx/font.h`, `font.c`, `fontpack.h`, `fonts.c`, `tools/make_font.py` | Fonts as coverage masks; UTF-8; measuring, wrapping, "…"; a binary file format read without trusting it |
| 53 | `user/gfx/bmp.c` | Reading a file format safely: trust nothing, check every size |
| 54 | `src/abi/display.h`, `src/proc/syscall_display.c`, `user/gfx/damage.c`, `user/gfx/system.c` | Lending the screen to a program; dirty rectangles; Ctrl+Alt+Backspace; the refresh rate from the EDID; copying a frame in one downward sweep |
| 55 | `src/sched/poll.c`, `src/proc/syscall_wait.c` | Waiting for many things at once (`handle_wait`), without missing any |
| 56 | `user/wm/protocol.h`, `user/wm/wm.c` | **Windows:** a protocol of messages and shared memory; paced presenting; frame callbacks; whole frames (flip) and full screen windows; the window list; one library for desktop and full screen |
| 57 | `user/programs/desktop/desktop.h`, `main.c` | **The window manager:** a server that trusts no one; one wait for everything |
| 58 | `user/programs/desktop/compose.c`, `windows.c`, `winlist.c` | Compositing from damage on a frame clock (one frame per refresh, precise sleeps, honest about tearing); window frames, dragging, snapping, focus; one window list for the panel, Alt+Tab and other programs, and who may control whose windows |
| 58a | `user/programs/desktop/dialogs.c` | The desktop's own dialogs on kui without a client: a headless kui app per window, painted into a surface the desktop owns, input translated by hand; a fixed pool and a plain fallback so "X has stopped working" shows with no memory to spare |
| 58b | `user/programs/desktop/shelllook.c`, `shellscene.c` | The shell's colours from the person's kui theme and accent (panel, drop-downs, title bars), with "a little of the text colour" tints that work on light and dark; a fixed scene on a fixed clock that draws the whole Pantheon screen as golden pictures |
| 58c | `user/lib/panel_items.c`, `user/programs/settings/page_panel.c` | The Pantheon panel's items: eleven items in three zones, read forgivingly from desktop.conf so a later widget slots in; the Settings page that arranges them, the person's alone |
| 59 | `user/programs/desktop/layout.c`, `panel.c`, `launcher.c`, `taskbar.c`, `startmenu.c`, `ui.c` | A shell's look, two ways: a top panel and launcher, or glass, a Start menu and thumbnails |
| 60 | `src/arch/x86_64/percpu.h`, `lapic.c`, `smp.h`, `smp.c`, `ap_entry.asm`, `tlb_stats.h`, `tlb.c` | **Several processors:** each CPU's own data, starting the others, messages between CPUs, TLB shootdowns, lazy CPUs, and counting where shootdowns come from |
| 61 | `src/sched/sched.c` (top), `src/sync/spinlock.c` | A run queue per CPU: the lock order, the lock handed across the switch, waking a thread that is still leaving its CPU; spinlocks that wait safely |
| 62 | `user/programs/gfxdemo.c`, `wmtest.c` | Programs in windows; testing a server by breaking its rules |
| 63 | `src/session/session.h`, `session.c` | **The session:** desktop or console, and who owns the screen and the keyboard |
| 64 | `src/lib/elf_symbols.c`, `src/lib/crash_report.c`, `src/arch/x86_64/idt.c` | Crash reports that explain themselves: function names, addresses in words |
| 65 | `src/mm/mem_stats.h`, `mem_stats.c`, `src/lib/klog.c` | What "how much RAM" means (five different answers); peaks; a log that survives a crash |
| 66 | `tests/hw-matrix.sh` | Testing the whole boot on many machines, and the missing-device paths |
| 67 | `user/programs/notepad/notepad.h`, `buffer.c`, `columns.c`, `fileio.c`, `recovery.c`, `ui.c` | **Notepad:** a gap buffer with a line index that edits never walk, scanning eight bytes at a time, a column cache for 10 MB lines, undo that groups typing, saving without ever losing the old file, a recovery file for crashes; the window as a kui view, the text as one custom element |
| 68 | `user/programs/files/files.h`, `view.c`, `update.c`, `commands.c`, `volumes.c`; `user/fileops/fileops.h`, `fileops.c`, `trash.c` (shared with the desktop) | **Files:** an explorer on kui (the view describes the window, the update answers messages; folder reads, copies, counts and ejects are kui tasks); copying folders safely, with progress and cancel; naming drives from what `fs_info` says (file system, label, the disk they are on); a Trash that remembers where things came from |
| 69 | `src/proc/process.c` (`process_list`, `process_end`), `user/programs/taskmgr/model.c` | **Task Manager:** what the kernel tells about its processes and CPUs; turning counters into percentages |
| 70 | `user/programs/calc/engine.c`, `number.c` | **Calculator:** why 0.1 + 0.2 shows 0.3; printing and reading floating-point numbers exactly |
| 71 | `user/include/settings.h`, `res/defaults/desktop.conf` | **Settings:** what a program sees - layers, types, the file format |
| 72 | `user/lib/settings_format.c`, `user/lib/settings.c` | A parser that survives any input; saving atomically with two renames and a lock file nobody can leave behind |
| 73 | `src/session/homes.c`, `vfs_bind` in `src/fs/vfs.c` | **/home and /config:** bind mounts onto the disk's homes, RAM without a disk, moving the old files into root's home |
| 74 | `user/programs/config.c` | The `config` command (like macOS's `defaults`) |
| 75 | `src/abi/file.h` (PERMISSIONS), `src/proc/cred.h`, `cred.c` | **Permissions:** accounts, credentials per thread, the one check every file operation goes through |
| 76 | `src/fs/vfs.c` (the permission checks), `fat.c` (`fill_info`, `fat_chmod`) | Where the checks run (under the file system's lock), the sticky rule, and mapping Unix modes onto FAT's read-only attribute |
| 77 | `src/shell/users.c` | `su`, `sudo` and their passwords, `users`, `passwd`, `chmod u+x` parsing |
| 77a | `src/lib/sha256.c`, `src/proc/accounts.c`, `src/session/session.c` | **Logging in:** PBKDF2, the accounts file, the login screen loop and what logging out cleans up |
| 77b | `src/fs/fat.c` (`owner_below`, `hidden_from_caller`), `src/session/homes_test.c` | **Private homes:** why another user's home is "not found" by any path, and the tests that try |
| 77c | `src/fs/tree.h`, `tree.c` (and `vfs_unlink_beneath` in `vfs.c`), `src/lib/path_join.h` | **Deleting a whole folder:** in batches read from the folder's start, never following a link (every name removed through a confined lookup), stopping when a folder keeps growing; and why a path that doesn't fit is refused, never cut |
| 78 | `src/proc/clipboard.h`, `clipboard.c`, `user/include/clipboard.h` | **The clipboard:** why in the kernel, formats, sequence numbers, and copying out without holding a lock |
| 79 | `src/drivers/nvme.c` | **NVMe SSDs:** submission and completion queues, phase bits, PRP lists |
| 80 | `src/drivers/usb/xhci.c` (bulk, `storage_command`), `msc.c` | **USB disks:** bulk-only transport, SCSI commands, a thread per disk, unplugging while mounted |
| 81 | `src/fs/ntfs.c` | **NTFS:** the MFT, attributes and run lists, fixups, B-tree folders, LZNT1 compression |
| 82 | `src/fs/exfat.c` | **exFAT:** FAT's successor - entry sets, checksums, name hashes, "no FAT chain" files and turning them into chains, 64-bit sizes and ValidDataLength, the order of writes and the VolumeDirty flag |
| 82a | `src/fs/ext4.c` | **ext4 (reading):** superblock, groups and inodes, extent trees and ext2's block maps, folders with an htree read in order, inline data, CRC-32C on every piece of metadata, and what a hostile disk can't make it do |
| 82b | `src/fs/ext4_journal.c` | **A journal (jbd2):** transactions, descriptor, revoke and commit blocks, replaying after a crash in four passes (every block checked before any is written; a damaged transaction keeps the journal and the volume read-only), checkpointing, and why data is written before the metadata that points at it |
| 82c | `src/fs/ext4_alloc.c`, `ext4_write.c` | **ext4 (writing):** bitmaps and free counts, growing and splitting an extent tree, folders and their checksum tails, renames and link counts, the orphan list for files deleted while open |
| 82d | `src/fs/ext4_mkfs.c`, `ext4_fsck.c` | **Making and checking ext4:** the layout of a new volume (groups, flex groups, backups, the reserved descriptor blocks, the journal), and checking that every block is owned once |
| 82e | `src/fs/ext4_htree.c` | **Folder indexes (htree):** Linux's name hashes, a B-tree of hash ranges two or three levels deep, splitting a full leaf, and what "continued" means when two names share a hash |
| 82f | `src/fs/ext4_grow.c` | **Growing a volume:** new block groups, the resize inode's odd lists, and growing in steps that each commit whole through the journal |
| 82g | `src/fs/exfat_format.c`, `exfat_mkfs.c` | **Making exFAT:** a new volume from Microsoft's specification - the boot region and its checksum, Windows' cluster sizes, 1 MiB alignment, the recommended up-case table, and a write order that leaves no half-made volume behind |
| 83 | `user/programs/files/menu.c`, `properties.c` | **Right-click menus and Properties:** kui menus built from one list of commands; Properties as a kui window counting a huge folder as a task (a queue, not recursion); showing only what the kernel would allow, and the permission boxes the person's alone |
| 84 | `src/proc/terminal.h`, `terminal.c` | **Terminals:** a pseudo-terminal - two rings, a foreground of its own, hanging up when the window closes |
| 85 | `src/shell/common.h` (`struct shell_session`), `src/proc/terminal.c` (`sys_terminal_open`) | A terminal's shell is `kosh`, a child of the window's program (audit 13: it was the kernel shell in a kernel thread, outside the window's rules); the kernel shell is the console's alone; where `kprintf` goes (`src/lib/kprintf.c`) |
| 86 | `user/programs/terminal/grid.c`, `main.c` | **The Terminal window:** the same escape codes as the console, scrollback in a ring of lines, selecting across wrapped lines |
| 87 | `user/programs/settings/settingsapp.h`, `main.c`, `shell.c` | **The Settings app:** immediate-mode controls (one list for drawing, clicks and Tab); doing what a program has no system call for by driving the shell in a hidden terminal, like `expect` |
| 88 | `user/look/look.h`, `look.c`, `edit.h`, `edit.c` | **The apps' shared look:** one palette and stateless controls (buttons, fields, menus, slim scroll bars, sliders) that any app can draw - and hit-test with the same arithmetic; the one-line field's editing (UTF-8 caret, selection, clipboard; ASCII-only and password fields, drawn as dots) on a buffer the caller owns, for every one-line field of the desktop, Files, Notepad and Settings |
| 89 | `src/drivers/net/netdev.h`, `netdev.c` | **Network cards:** what every driver provides; one thread for all receiving, woken by interrupts but never trusting them; noticing a pulled cable |
| 90 | `src/drivers/net/e1000.c` | **A network driver:** descriptor rings and the DD bit, HEAD and TAIL, the EEPROM, link status |
| 91 | `src/drivers/net/rtl8168.c` | The same idea with an OWN bit; one PCI id, dozens of chip versions; a driver written for hardware it was never tested on, so it gives up instead of guessing |
| 92 | `src/net/net.h`, `net.c` | **The network stack:** Ethernet, ARP, IPv4 and ICMP; checksums; routing to the gateway; how `ping` waits for its answer; why an ARP entry confirmed in the last 30 s is not overwritten by another MAC, and the gateway's move is logged |
| 93 | `user/programs/netk/dhcp.c`, `src/abi/net.h` | **DHCP:** four messages to get an address, leases and renewal (in the network service, `netk`); the one system call (`SYS_NET`) behind `ifconfig`, `ping` and a panel's network icon |
| 94 | `src/drivers/audio/hda.h`, `hda.c`, `hda_codec.c` | **Sound:** HD Audio's controller (link reset, CORB/RIRB, stream descriptors and buffer descriptor lists) and its codecs (verbs, a graph of widgets, finding a path from a pin back to a DAC) |
| 95 | `src/drivers/audio/audio.c`, `src/proc/syscall_audio.c`, `user/lib/audio.c` | Playing without interrupts: a ring the hardware loops over, silence behind it; the volume rule; making a chime from sine waves |
| 96 | `src/block/ptable.h`, `ptable.c` | **Partition tables, written:** GPT's two copies, CRCs and protective MBR; MBR entries; 1 MiB alignment; reading back what was written |
| 97 | `src/fs/diskman.h`, `diskman.c`, `src/abi/disk.h` | **The disk manager:** snapshots of every disk, one job at a time on a worker thread, claims, checks against a stale view, protected partitions, progress and cancel |
| 98 | `src/proc/syscall_disk.c` | `SYS_DISK`: copying a request in and a reply out; only root may start a change |
| 99 | `user/programs/disks/disks.h`, `model.c`, `main.c`, `ui.c` | **Disks:** a model without drawing (what is allowed and why, what will be lost, typed confirmations), a window that never waits for the disk |
| 100 | `user/include/desktop_prefs.h`, `src/abi/input.h` (`SYS_INPUT_CONFIG`), `src/input/input.c` | **Preferences two programs share:** one header of rules for the desktop and Settings (toast time, Do Not Disturb, when to lock); pointer speed with a carried remainder, swapped buttons and natural scrolling in the kernel's input hub |
| 101 | `user/programs/settings/page_network.c`, `page_sound.c`, `page_about.c`, `page_storage.c` | **Never blocking a window:** a ping per event-loop step, sound fed to a non-blocking driver, `info` asked through a hidden shell, one disk asked per step - each with a spinner |
| 102 | `src/abi/stats.h`, `src/proc/syscall_stats.c`, `DISK_IO` in `src/proc/syscall_disk.c` | **Resource statistics:** one system call (`SYS_STATS`) for memory composition, scheduler counters and one process's details; counters that only grow, so a reader can never see a rate go backwards |
| 103 | `user/programs/taskmgr/sample.c`, `model.c` | **Task Manager's measuring:** two samples make a rate; rings of 60 values; CPUID and the TSC from ring 3; timing its own cost |
| 104 | `user/programs/taskmgr/performance.c` | Graphs that read well: 1-2-5 scales, hover to see a past value, a view built as data (stats and facts) that fits any window size |
| 105 | `user/programs/taskmgr/processes.c`, `menu.c`, `dialogs.c`, `main.c` | A process table with chosen columns, a right-click menu with submenus, ending a whole tree of programs (children first, yourself last), Properties that keep the last facts after the program is gone |
| 106 | `src/lib/line_edit.c` (`complete`, `search_feed`), `src/shell/complete.c` | **Tab completion and Ctrl+R:** the shared line editor asks its owner for names; the shell offers commands, programs or paths (checked like any open); searching the history backwards |
| 107 | `user/programs/terminal/terminal.h`, `tabs.c`, `find.c`, `scheme.c`, `prefs.c`, `paste.c` | **The Terminal's models:** tabs, find over wrapped lines, colour schemes checked for contrast, preferences, pasted text made safe (no controls, the question before several lines) - plain data that `terminal --selftest` checks without a window |
| 108 | `user/programs/terminal/view.c`, `main.c`, `src/proc/terminal.c` (`sys_terminal_read`) | **Drawing fast:** a cache of ready-blended glyphs, redrawing only the rows that changed, reading 64 KiB a call, one wait on every tab's terminal (`wm_wait_event_any`) |
| 109 | `user/include/calendar.h`, `user/lib/calendar.c` | **Dates and events:** leap years, weekdays and ISO week numbers from day numbers; a documented one-line-per-event text file that survives damage (bad lines are kept, not lost) and is saved atomically under a lock; repeats and reminder times |
| 110 | `user/programs/desktop/calendar.c` | The clock's calendar pop-up: month, year and decade views, an agenda and quick add; repainting only what changed; checking reminders once a minute without re-reading an unchanged file, and never showing one twice |
| 111 | `user/programs/calendar/calapp.h`, `model.c`, `views.c`, `editor.c`, `main.c`, `selftest.c` | **Calendar:** month, week and day views drawn from one list of hit targets, dragging in a time grid, an editor that validates before it saves; `calendar --selftest` checks the whole library |
| 112 | `user/programs/paint/paint.h`, `history.c`, `image.c` | **Paint:** a picture core without a window; undo that saves 64x64 tiles and swaps them back, bounded in steps and bytes; what to do when undo memory runs out |
| 113 | `user/programs/paint/raster.c`, `select.c` | Drawing every pixel through one span function; Bresenham lines, shapes sampled at pixel centres, a scanline flood fill in bounded memory; floating selections |
| 114 | `user/programs/paint/view.c`, `tools.c`, `ui.c`, `main.c` | Zoom as eighths and coordinate maps that round-trip; repainting only damaged rectangles; coalescing pointer moves; shapes that stay adjustable; the window on kui (the view and the update), with what agents may and may not do |
| 115 | `src/net/inet.h`, `ip.c` | **IPv4 for sockets:** routing (on the link or via the gateway), a queue for packets waiting on ARP, fragment reassembly that is bounded, refuses overlaps and options, and allocates outside its interrupts-off lock (handing out its own buffer: no copy), 0.0.0.0 refused but for a DHCP answer, rate-limited ICMP errors; loopback and the "inet" thread; the lock order. `ip_bench.c`: what each costs |
| 116 | `src/abi/socket.h`, `src/net/socket.c` | **Sockets:** one system call, handles that `handle_wait` understands, two lifetimes (the program's handle and TCP's own), ports and who may bind them, timeouts and non-blocking mode, never trusting a user pointer |
| 117 | `src/net/udp.c`, `tcp_out.c` | **UDP**, and the sending half of TCP: initial sequence numbers by keyed hash, MSS and window scaling, RFC 7323 timestamps (TSval and TSecr), the windows we advertise, Nagle, the congestion window, retransmission timing |
| 118 | `src/net/tcp.c` | **TCP's receiving half:** the RFC 9293 state machine segment by segment, acceptable segments, RFC 5961 against blind resets, RFC 7323 timestamps and PAWS, NewReno fast recovery, the out-of-order queue, the listen backlog, timers |
| 119 | `src/net/tcp_test.c`, `ip_test.c`, `tcp_bench.c` | Testing a protocol: a fake peer that answers segment by segment through a test tap, and a lossy link that drops, doubles and reorders; stress on the test clock (sequence numbers wrapping round 2^32, ACKs during retransmission, a window shut and reopened, the peer gone mid-write, a listener closed with connections pending); its benchmarks over loopback |
| 120 | `src/lib/dns.h`, `dns.c`, `user/lib/dns_client.c` | **DNS:** names with compression pointers that may only point backwards, CNAME chains, ignoring records nobody asked about, the TTL cache; the resolver's random IDs and ports, retries and TCP fallback |
| 121 | `user/include/sockets.h`, `user/programs/fetch.c`, `nc.c`, `httpd.c` | **Network programs:** HTTP/1.1 by hand (lengths, chunks, redirects, bounded headers), watching the keyboard and a socket in one loop, a server that a silent client can't stop |
| 122 | `user/programs/music/core.h`, `io.c`, `wav.c`, `flac.c`, `md5.c` | **Music's decoders:** one interface for every format, a buffered reader that treats files as hostile; FLAC's frames, rice codes, LPC and stereo decorrelation, checked against the stream's MD5 |
| 123 | `user/programs/music/mp3.c`, `mp3_tables.c` | **MP3 in fixed point:** frame sync, the bit reservoir, Huffman tables, requantising, joint stereo, the hybrid filter bank (IMDCT and polyphase); gapless trimming from the LAME tag; exact seeking with a frame index and a byte-sized pre-roll |
| 124 | `user/programs/music/resample.c`, `tags.c` | A polyphase windowed-sinc resampler to 48 kHz that keeps its history across tracks (gapless); ID3v2 (unsynchronisation, UTF-16), ID3v1, Vorbis comments, RIFF INFO, covers in any format the gfx library reads, told by their bytes |
| 125 | `user/programs/music/player.c`, `queue.c`, `src/drivers/audio/audio.c` (`audio_fade_out`) | **Never a gap:** a ring of seconds ahead of the driver, segments that say which song is heard now, decoding one song ahead, taking it back when the queue changes; pausing and skipping with a fade the driver does (`AUDIO_FADE_OUT`) |
| 126 | `user/programs/music/library.c`, `main.c`, `view.c`, `selftest.c` | An incremental library scan under a time budget, a cache saved atomically; one thread that feeds sound, scans and draws in slices; a self-test against ffmpeg's decoding, damaged files and a pretend sound card |
| 127 | `user/gfx/image.h`, `image.c`, `inflate.c`, `png.c` | **Picture formats:** one entry point that sniffs the format; DEFLATE with table-driven Huffman codes; PNG's filters, Adam7 and checksums; limits and out-of-memory handled everywhere |
| 128 | `user/gfx/jpeg.c`, `exif.c`, `gif.c` | **JPEG:** Huffman decoding, progressive scans, a fast integer IDCT and decoding at 1/8 size from the DC terms alone; camera data in EXIF; GIF's LZW and animation with disposal |
| 129 | `user/programs/imgview/photos.h`, `folder.c`, `view.c`, `render.c` | **Photos:** zoom and pan as arithmetic tested without a window; one affine map for all 8 orientations; mipmaps against shimmering, bilinear filtering with two channels per multiply |
| 130 | `user/programs/imgview/worker.c`, `loader.c`, `selftest.c` | **Decoding in helper processes:** the window owns the shared memory and checks everything the helper says; cancelling, killing a stuck helper, a cache with a memory budget that preloads the neighbours |
| 131 | `src/net/wifi/ieee80211.h`, `bss.c` | **802.11 frames:** frame control and the three addresses, information elements read without trusting a length, beacons into a scan list, the RSN element that tells WPA2 from WPA3 |
| 132 | `src/net/wifi/wpa_crypto.h`, `wpa_crypto.c`, `user/programs/netk/wpa_keys.c` | **WPA2's cryptography:** PBKDF2 from passphrase to key, AES key wrap, CCMP (AES-CCM) in the kernel, its whole contract checked (header length, packet number, key id, sizes; a refused frame leaves no plaintext); the 802.11 PRF and the MIC in `netk` - each checked against the standards' test vectors |
| 133 | `user/programs/netk/eapol.h`, `eapol.c`, `wpa.c` | **The 4-way handshake:** nonces, the MIC that proves both sides know the password, the replay counter, unwrapping the group key; why a forged message 1 changes nothing and a repeated message 3 installs nothing (KRACK) |
| 134 | `src/net/wifi/wifi.h`, `wifi.c`, `simap_test.c`, `simap.h`, `src/net/service.c`, `src/net/wifi_bench.c` | **The station:** scan, authenticate, associate, hand the handshake to `netk` and install its keys, as a state machine with deadlines; 802.11 to and from Ethernet (LLC/SNAP); saved networks; packet numbers that never wrap (new keys by joining again before 2^48); power saving while connected (`wifi powersave`, boot option `wifips=off`); testing it all against a simulated access point, and measuring CCMP and the station's path through it (`net.wifi`) |
| 135 | `src/drivers/net/iwl/iwl_fw.h`, `iwl_fw.c` | **Firmware files:** a TLV container read with every length checked; choosing the file from the card's own revision registers |
| 136 | `src/drivers/net/iwl/iwl.h`, `iwl_trans.c` | **Talking to a Wi-Fi card:** waking it, DMA memory the card may only reach where the driver allows, the context info that starts the firmware, command/TX/RX rings, a time limit on every wait |
| 137 | `src/drivers/net/iwl/iwl_mvm.c`, `iwl_pcie.c` | **The firmware's commands:** NVM, regulatory domain, MAC/link/station contexts, a scan request, sending and receiving frames; failing cleanly at any step |
| 138 | `user/programs/wifi.c`, `user/programs/desktop/netstatus.c` | **Wi-Fi for people:** a password read without echo, a flyout laid out by one function that also hit-tests, wiping a password as soon as it is handed over |
| 139 | `tools/fuzz/driver.c` | **A fuzzer in 500 lines:** coverage from the compiler's edge callbacks, mutations that write "interesting" numbers, saving the input that crashed |
| 140 | `tools/fuzz/storage/shim.c`, `fuzz_fs.c`, `make_seeds.py` | **Fuzzing a kernel file system on the host:** the few kernel services it needs, sparse disk images, seeds built byte by byte, and the regression inputs for bugs found |
| 141 | `tools/fuzz/storage/fuzz_usb.c`, `src/drivers/usb/xhci.c` (`dci_usable`), `hid.c` (`hid_parse`) | **A USB device that lies:** scripted SCSI replies, endpoint 0 named as a data endpoint, a HID report count of four billion |
| 142 | `src/security/security.h`, `policy.c`, `src/abi/security.h` | **Execution control:** one choke point for every program start, the check made on the open file the bytes are then read from, places tied to their disk, a spelling that can only lose trust, refusals logged at a bounded rate |
| 143 | `src/security/store.c`, `service.c`, `user/programs/securityk.c` | **A protected service:** a store guarded by a marker the file system finds under any spelling, one request slot with a deadline, stopping a service that does not answer before writing in its place, a keeper that gives up loudly |
| 144 | `user/programs/accountk/throttle.c` (in the kernel until Foundation 2 item 3), `src/security/events.c`, `user/programs/login.c` | **Waiting after wrong passwords:** keyed buckets nobody can flush, one check of a name at a time, a countdown on the login screen, a forced change of a well-known password; a security log that a program can add to but never forge |
| 145 | `src/mm/dma.h`, `dma.c`, `dma_test.c` | **Memory a device may use:** why a driver asks for "DMA memory" instead of plain pages, the device address next to the CPU's pointer, mapping a buffer for one direction only, refusing overlaps |
| 146 | `src/drivers/iommu/dmar.h`, `dmar.c` | **Finding the IOMMU:** the ACPI DMAR table read without trusting a length, device scopes walked through PCI bridges, the firmware's reserved regions (RMRR) |
| 147 | `src/drivers/iommu/iommu_pt.h`, `iommu_pt.c` | **A device's page tables:** the same idea as the CPU's, read by the IOMMU; read/write bits, large pages, all-or-nothing mapping, flushing the CPU cache when the IOMMU can't see it |
| 148 | `src/drivers/iommu/iommu.h`, `iommu.c`, `iommu_test.c` | **DMA isolation (Intel VT-d):** root and context tables, one domain per device, pass-through while firmware's devices are taken over, invalidation with time limits, reading faults; a test where a device tries to write outside its memory and is stopped |
| 149 | `src/abi/thread.h`, `src/proc/process.c` (threads, the exit group), `src/proc/syscall_thread.c` | **Threads in a program:** one address space, many stacks; why ending a program needs every thread to leave first; checking every address before it goes into rip, rsp or FS base |
| 150 | `src/sync/futex.c`, `user/lib/thread.c` | **Futexes and the locks on them:** why the value check and going to sleep must be one step; a mutex that costs no system call when free; thread-local storage (variant II, the TCB at FS:0) |
| 151 | `src/sched/sched.c` (run queues), `src/proc/thread_test.c` | **Priorities without starvation:** stride scheduling across four levels; measuring the shares in a test |
| 152 | `src/mm/leakcheck.c`, `src/mm/vmm.c` (`unlink_empty_tables`) | **Proving nothing leaks:** waiting for asynchronous clean-up, caches that look like leaks, freeing kernel page tables safely |
| 153 | `src/lib/string.c`, `tests/host/string_test.c` | **A fast memcpy:** why `rep movsb` is slow under emulation, overlapping moves for short sizes, memmove in both directions, testing against a reference on the build machine |
| 154 | `src/net/firewall.h`, `firewall.c`, `firewall_conf.c`, `src/abi/net.h` (THE FIREWALL, THE RULE MODEL), `user/programs/firewall.c`, `src/net/firewall_test.c`, `firewall_rules_test.c`, `firewall_bench.c` | **A firewall:** default deny, and why replies still get in; a leaf lock any layer may take; rules kept in a file written atomically and read back failing safe (a damaged file can close ports, never open them), proved with a power cut at every write of a save; silent drops; root-only changes checked before a pointer is touched. G7b: a rule model where block wins over allow, rules tied to the hash-checked app identity (and, later, an agent's), Home and Public profiles known by the gateway's MAC, one per adapter (K422: judged by the adapter a packet came in on or its route leaves on, the strictest where it can't be known), outgoing lists per app checked once per connection, timed rules ended on the net thread's deadline, an index that keeps 256 rules as cheap as 16, `explain` and a versioned record for people and agents, and audit records summed up where packets drive them |
| 155 | `src/net/udp.c`, `tcp.c` (SYN cookies, per-address shares, out-of-window ACKs), `tcp_out.c` (reset limit), `socket.c` (per-account limit, buffers grown at accept) | **Limits against strangers:** every queue counted in bytes and in entries, rate limits that keep us from flooding others, SYN cookies instead of refusing everyone when the queue is full, and nothing big kept for a stranger until a program accepts it |
| 156 | `tools/fuzz/net/driver.c`, `shim.c`, `fuzz_tcp.c`, `fuzz.mk` | **Fuzzing the kernel on the host:** a coverage-guided mutation fuzzer in under 400 lines; the kernel's network code compiled unchanged with the sanitizers around a small fake kernel; following sequence numbers so random input gets past a TCP handshake |
| 157 | `src/drivers/timer.c`, `timer_test.c`, `src/lib/time_test.c` (the RTC test) | **A clock that can't lose time:** reading a counter instead of counting interrupts; widening narrow counters; a seqlock so other CPUs never see half a change; never going backwards on any CPU; measuring a rate under emulation's noise with bracketed readings and a median; a test that holds interrupts off on every CPU and compares with the RTC |
| 158 | `src/arch/x86_64/tsc.h`, `tsc.c` | **The time-stamp counter:** what "invariant" promises, where CPUID and hypervisors state its rate, and a two-CPU hand-shake that measures how far apart two cores' counters are |
| 159 | `src/security/service.c` (`keep`), `user/programs/securityk.c` (test modes), `src/security/security_test.c` (the last test) | **Testing failure on purpose:** a service told to hang or crash by the one party that chooses its command line; the real recovery code run by the test, and the system left as it was found |
| 160 | `src/drivers/pci.c` (`pci_enable`, `pci_intx`), `src/drivers/pci_test.c` | **Interrupt lines nobody listens to:** why a polling driver must keep INTx off, how one silent device on a shared line can switch off its neighbour's interrupts, and turning the line on only once a handler is there |
| 161 | `src/drivers/ahci.c` (`release_port`), `src/drivers/ahci_test.c` | **Freeing memory a device may still write:** stop, reset, stop again - and when a port still won't stop, leaking a few KiB on purpose rather than resetting the controller under the boot disk; testing it with fake registers |
| 162 | `src/drivers/acpi.c` (`map_table`, `parse_s5`), `tools/fuzz/storage/fuzz_acpi.c` | **Firmware tables are input too:** checking every length before it is used, mapping exactly what was checked, falling back from the XSDT to the RSDT; fuzzing tables against a fake physical memory |
| 163 | `src/boot/boot_info.c` (`boot_cmdline_copy`), `src/boot/boot_info_test.c`, `src/shell/common.c` (`shell_window_may_act`), `tools/fuzz/storage/fuzz_line_edit.c` | **Small parsers, big consequences:** a command line cut in the wrong place that would switch on writes to the internal disk; a shell any program can type into, held to the same foreground rule as the system calls; fuzzing a line editor |
| 164 | `src/abi/clock.h`, `src/sched/clock.c`, `src/drivers/timer.c` (PRECISE EVENTS), `src/sched/sched_cpu_test.c` | **Time in nanoseconds:** clocks programs can read, CPU time charged at every switch, sleeps ended by a one-shot timer event instead of the next tick - and falling back when the hardware's timer mode doesn't fire |
| 165 | `src/abi/pipe.h`, `src/proc/pipe.h`, `pipe.c` | **Pipes:** a ring buffer shared by two kernel objects; copying to and from a program without holding a spinlock (turns instead of locks); why writes of up to 4096 bytes are atomic; the end of the stream as "no write end left"; handing a child its standard input and output |
| 166 | `src/abi/signal.h`, `src/proc/signal.h`, `signal.c`, `user/lib/signal.c`, `user/programs/signaltest.c` | **Signals:** running a program's function in the middle of its own code - the saved registers and FPU state on its stack, the return through the kernel that puts them back, making an interrupted system call again (and only the time that was left); queued signals from a fixed pool, capped per program and per user, that merge when full; an alternate stack, so a handler can catch running out of stack; a polite stop that becomes a kill |
| 167 | `user/lib/stdio.c` (THREADS) | **A lock a signal handler can't deadlock on:** a futex lock owned by a thread, recursive through a counter raised before taking it; what "async-signal-safe" means |
| 168 | `src/abi/memory.h`, `src/mm/fault.c`, `src/mm/user_memory.c`, `src/mm/page_cache.c`, `src/proc/process_memory.c`, `src/sync/futex.c` (keys), `src/proc/memory_test.c` | **Memory on demand:** a mapping that only reserves, a page given at the first touch; promising RAM when mapping so a program is told "no" while it still can be; a fault the kernel takes under a spinlock refused, not slept in; one page cache per file shared by every mapping and by `read`, kept after the last close for the next read (within a budget, dropped when the file is deleted or renamed and when its volume is unmounted, locked or pulled out: `src/fs/page_cache_test.c`); copy-on-write; writing back through the file system's own write path; futexes keyed by the shared object, not the address; programs mapped from their files (`src/proc/elf_file.c`): every copy of a program runs the same frames of code, and a running program's file can't be written (`-ETXTBSY`) |
| 169 | `src/abi/hwinfo.h`, `src/proc/syscall_hwinfo.c`, `src/drivers/sensors/` (`msr_safe.asm`, `cpu_sensors.c`, `smbios.c`) | **Reading hardware without trusting it:** an `rdmsr` that turns a #GP into an error through the exception table; deciding from CPUID and the model which registers exist; per-CPU registers read by each CPU in its own tick; a versioned answer an older program can still read; SMBIOS parsed with every length checked (and fuzzed); serials for root only |
| 170 | `user/programs/sysmon/` (`model.c`, `sample.c`, `diagnose.c`, `view.c`, `view_sensors.c`, `json.c`, `selftest.c`) | **The System Monitor:** raw registers into degrees, volts, MHz and watts (TjMax minus the readout, APERF/MPERF, RAPL with its 32-bit wrap); ranges with a source and an amber band; statistics and 10-minute rings; a sampler thread handing finished snapshots to the window through three buffers; testing that hand-over for torn reads |
| 171 | `src/drivers/audio/mixer.h`, `mixer.c`, `audio.c`, `src/abi/audio.h` (STREAMS) | **A sound mixer:** a ring per stream with one writer and one reader, resampling with an integer phase so 44.1 kHz never drifts, volume curves and glides, a saturating sum; staying a few ms ahead of the hardware, underruns that play silence, a clock from the device's position, a null output when there is no card |
| 172 | `src/arch/x86_64/vectors.h`, `irq_vector.h`, `irq_vector.c`, `irq_vector_test.c` | **Vectors handed out at run time:** a pool of interrupt numbers with a handler and context each, freeing one while it may still fire, counting every interrupt, choosing a processor |
| 173 | `src/drivers/pci_msi.h`, `pci_msi.c`, `pci_msi_test.c` | **Interrupts by message (MSI, MSI-X):** an interrupt as a memory write, the MSI-X table and its masks, and never trusting a new mechanism before it proved itself once - with the way back when it does not |
| 174 | `src/drivers/iommu/iommu_ir.h`, `iommu_ir.c`, `iommu.c` (interrupt remapping, the fault interrupt) | **Interrupt remapping:** why a device could otherwise interrupt any processor, the remapping table and its entries, the invalidation queue, switching it on only after a test interrupt came through |
| 175 | `src/drivers/sensors/watchdog.h`, `watchdog.c`, `watchdog_test.c`, `src/sched/sched.c` (`thread_wait_snapshot`) | **A kernel watchdog that only watches:** edges of the throttle flags without clearing their sticky bits, corrected machine-check errors remembered instead of cleared, a soft lockup seen by the stuck CPU's own tick (counted in samples, not seconds), hung threads and the waits that only look hung, interrupt storms from per-vector counts; an interrupt-safe ring of events for the log, crash reports and the System Monitor |
| 176 | `user/wm/protocol.h` (DRAG AND DROP), `user/wm/drag.c`, `user/programs/desktop/dnd.c`, `icons.c`, `places.c`, `jobs.c`, `selftest.c`, `user/fileops/drop.c`, `src/proc/desktop_dnd_test.c` | **Drag and drop, and files on the desktop:** only paths travel, and only from a drag the person really made; the window manager checks the list and who may see it, the program that takes the drop does the work with its own rights; Windows' copy-or-move rules; a folder shown as icons on the wallpaper, kept up to date by one stat every two seconds; icons in grid cells saved by name in a settings file (a hash for the key, the name in the value), arranged by pure functions a self-test can check; copies on threads of their own, a few at once and the rest in a queue, so the screen never stops |
| 177 | `src/drivers/nvme.c` (WHEN THE SSD DOES NOT ANSWER, POWER), `nvme_identify.c`, `nvme_test.c`, `src/drivers/usb/xhci.c` (WHEN THINGS GO WRONG), `xhci_test.c`, `msc.c` (`flush_disk`, `msc_parse_sense`), `msc_test.c`, `ahci_identify.c`, `src/drivers/storage_bench.c`, `tools/fuzz/storage/fuzz_nvme.c`, `fuzz_ahci.c` | **Disks and USB when they fail (G6):** fixed time limits and a status register read at every wait; resetting an SSD or a USB controller and keeping every page it may still write; aborting a lost command after making it a No Op; a cache flush that counts only when the drive confirms it; both formats of SCSI sense data; autonomous power states from the SSD's own table; pretend controllers played by a test thread, so the driver's real recovery code runs; the parsers split out pure and fuzzed |
| 178 | `user/programs/accountk/accounts.c` (FAIL CLOSED, `recover`), `src/proc/accounts.c` (`account_recover_root`, `recover_with_key`), `src/security/store.c` (`write_atomic_locked`, what a power cut left, files kept aside), `check_budget.c`, `src/security/store_test.c`, `src/proc/accounts_store_test.c`, `store_bench.c` | **Failing closed (G8):** a damaged accounts file kept aside and never written over, root locked instead of falling back to a built-in password, and a way back only for whoever the kernel can name (the recovery key, the rescue console where the disk is in reach anyway); a save that a power cut at any write leaves whole, and its leftovers finished or undone at the next attach; a guard that knows the store by a marker under any spelling, mounts included; a token bucket per account for work anyone may ask for |
| 179 | `src/drivers/audio/hda_codec.c` (inputs), `hda_report.c`, `capture.c`, `mic_access.c`, `src/proc/syscall_audio.c` (THE MICROPHONE) | **The microphone** (docs/AUDIO.md): finding a codec's input pins and their paths to an ADC, NHLT and the DSP verdict, capture rings read without a lock by one reader, who may record and how the person is asked, sees and stops it |
| 180 | `user/programs/recorder/wav.c`, `model.c`, `view.c` | **The Recorder:** a strict WAV reader, recording into memory and a safe save, playing with a position from the speaker's own clock, person-only controls |
| 181 | `src/drivers/usb/xhci.c` (CAMERAS), `uvc_parse.c`, `uvc.c`, `src/drivers/camera/camera.c`, `camera_access.c`, `src/proc/syscall_camera.c` | **The camera** (docs/CAMERA.md): isochronous transfers that are never retried and whose losses are counted, a USB Video Class camera's descriptors and payloads read as hostile input, pictures written straight into a reader's read-only shared memory with a slot it holds, the light off whenever the stream stops, who may use the camera and the switch that turns it off for all |
| 182 | `user/programs/cameraapp/model.c`, `convert.c`, `view.c` | **The Camera app:** on and off as one button, YUY2/NV12 converted in integers straight from the shared slot, Motion JPEG decoded into the picture's own memory, every refusal in words, the camera's picture never in the meaning tree |
| 183 | `user/wm/protocol.h` (THE ON-SCREEN KEYBOARD), `user/programs/desktop/vkeys.c`, `user/programs/vkeyboard/vk_board.c`, `view.c`, `paint.c` | **The Virtual Keyboard** (docs/VKEYBOARD.md): the desktop's six-rule gate that types a key only from the system's own keyboard under the person's real pointer, with the kernel's keymap; boards whose geometry is the toolkit's own rule, sticky keys, hover and repeat, the dock |
| 184 | `user/wm/protocol.h` (THE MAGNIFIER), `user/programs/desktop/magnify.c`, `lens.c`, `user/programs/magnifier/model.c`, `view.c` | **The Magnifier** (docs/MAGNIFIER.md): a lens drawn by the desktop from the frame it composes, redrawn only when the pointer or what is under it moves, nearest-pixel rows built once and copied, the accent outline and zoom label; only the system's own Magnifier run by the person may show it, Super+Esc always takes it away |
| 185 | `user/wm/protocol.h` (SNIP), `user/programs/desktop/snip.c`, `user/programs/snip/model.c`, `view.c`, `user/lib/kondensar/kz_png.c` | **Snip** (docs/SNIP.md): the desktop freezes its own scene without Snip's windows, dims it with a shift per pixel of what changed, and hands only the part the person chose to the system's Snip as read-only shared memory; Copy as a BMP, Save as a PNG through the Save dialog |
| 186 | `user/fileops/shortcut_text.c`, `shortcut.c`, `shortcut_badge.c`, `user/programs/files/commands.c` (shortcuts) | **Shortcuts** (docs/SHORTCUTS.md): a small `.kshortcut` file naming an absolute path, read as hostile input; it opens its target through the target's own gates, never a command line, never another shortcut; the mark drawn once for Files and the desktop |
| 187 | `user/programs/desktop/dialogs.c` (Run suggestions, `run_layout`), `windows.c` (bare windows) | **The Run box** (docs/RUN.md): suggestions built from the history, the catalogue, /bin and the folder of a typed path, with bounded reads; a frameless window that grows below or above its box without moving it; person-only rows |
| 188 | `user/musl/kcalc/eval.c`, `kcmath.c`, `calculus.c`, `numfmt.c` | **KCalculator:** a real expression parser with precedence and implied multiplication; complex numbers on LibBF with C99's branch cuts; tanh-sinh integrals, Richardson derivatives and a bracketing solver, each with a step budget (docs/KCALCULATOR.md) |
| 175a | `src/abi/file.h` (FILE LOCKS), `src/fs/lock.h`, `lock.c`, `src/fs/lock_test.c` | **File locks:** advisory locks held by an open file, not a program (why closing one handle must not drop another's locks); byte ranges split and merged so an open never conflicts with itself; every new record allocated before the spinlock; a cap per program and for the system; waits a signal or a kill ends without leaving anything behind; finding a deadlock by following who waits for whom |
| 175b | `src/drivers/scrollback.h`, `scrollback.c`, `scrollback_test.c`, `src/drivers/screen.c` (scrollback), `src/input/tty.c` (the scroll keys) | **Scrollback:** remembering text instead of pixels - a grid of cells kept by every drawing path, a ring of lines that scrolled away, the history drawn on the screen only while the back buffer keeps the live picture, so going back (and a panic) never needs the history |
| 175c | `src/abi/log.h`, `src/proc/program_log.c`, `program_log_test.c`, `user/programs/initk/loop.c` (`collect_service_lines`, `INIT_MSG_LOG`) | **A log for every program:** a tag only the kernel writes, a line cleaned so it can't start another one or forge a tag (control characters, C1 controls, bidirectional overrides, broken UTF-8), a token bucket per process and "N lines dropped" said exactly once; the service manager giving each service its own last lines by the writer's process group |
| 175d | `src/drivers/acpi/thermal.h`, `thermal.c`, `thermal_test.c`, `user/programs/sysmon/view_thermal.c`, `view_power.c`, `view_firmware.c` | **Reading the firmware's thermometers:** ACPI thermal zones and Intel's INT3403 sensors, tenths of a kelvin, refusing a value that is no temperature, backing off a method that fails, and answering programs from a kept copy so no system call ever runs the firmware's code |
| 175e | `src/arch/x86_64/cpu_power.c`, `cpu_power_msr.asm`, `cpu_idle.c`, `src/drivers/acpi/cstate.c`, `src/sched/sched.c` (`idle_loop`) | **Using less power:** MWAIT hints and C-states, telling the firmware with `_OSC`/`_PDC` and reading `_CST`, why deep states need ARAT, a menu governor from the next timer event and recent sleeps; Speed Shift's capabilities and request, EPP and EPB; writing model-specific registers through one allowlist that checks CPUID, masks reserved bits and survives a #GP |
| 175f | `src/drivers/net/netdev.h` (RECOVERING), `e1000.c`, `rtl8168.c`, `netdev_test.c`, `src/drivers/audio/hda.c` (WHICH ANSWER IS WHOSE, A BROKEN STREAM), `audio.c` (WHEN THE STREAM FAILS), `src/drivers/net/iwl/iwl_trans.c` (THE FIRMWARE IS NOT TRUSTED, INTERRUPTS) | **Devices that stop, and devices that lie:** a transmit watchdog and a restart limit for a stuck network card; why a ring's last slot must stay empty (TAIL == HEAD means "nothing"); a frame copied out of the card's memory before the stack reads it; a codec's late answer that must never be taken for the next verb's; a sound stream restarted once, then the null output; firmware writes that only ever select among what the driver knows (a command slot in flight, a buffer the card owns); an interrupt proven by the firmware's own ALIVE, and a thread that sleeps instead of polling |
| 175g | `src/drivers/mouse.c` (STAYING IN STEP, WAS THE MOUSE RESET?), `mouse_parser.c`, `keyboard.c` (A LOST BYTE), `ps2.c` (A STUCK CONTROLLER), `ps2_test.c`, `src/drivers/screen.c` (SCROLLING MANY LINES AT ONCE), `tools/fuzz/drivers/`, `src/drivers/netaudio_bench.c` | **Input and the console under stress:** timing as the only marker of where a packet starts, silence as the only difference between a reset and a packet, a controller whose buffer never empties, scrolling 100 lines for the price of one; fuzzing the firmware file, the card's RX writes, the mouse, the scancodes, the screen's escape codes and a codec's graph on the host; measuring a mixer's lateness, a key's way to the input queue and a frame's copy |
| 175h | `src/drivers/acpi/ec.c` (the circuit breaker), `acpi_os.c` (AML KEPT OFF THE KERNEL'S MEMORY), `aml.c` (GPE storms), `thermal.c` (CRITICAL AND HOT), `src/drivers/rtc.c` (WAKING UP LESS), `src/drivers/platform_bench.c` | **Firmware that misbehaves (G6):** an embedded controller that hangs costs three timeouts, not one per access; AML that may not write the kernel's RAM; a GPE storm switched off and on again with backoff; a thermal zone at its critical point shuts the machine down cleanly; a clock chip read with a deadline under a spinlock, and a thread that sleeps to the second boundary instead of polling it |
| 175i | `src/drivers/iommu/iommu.c` (FAIL SAFE, quarantine), `src/drivers/pci.c` (DEVICES KEPT OUT, SIZING A BAR), `src/drivers/acpi/dgpu.h`, `dgpu.c`, `dgpu_test.c` | **Failing closed, and switching hardware off:** a device that faults too often and a unit that stops answering both lose their DMA rather than the isolation; a device the kernel must never touch again; a GPU powered down through PCI power states and the firmware's power resources |
| 175j | `src/drivers/sensors/hpet_nmi.h`, `hpet_nmi.c`, `tco.h`, `tco.c`, `hpet_nmi_test.c` | **A watchdog the kernel can't stop:** an HPET comparator's message delivered as an NMI, re-armed from its own handler with no lock and no clock read that could deadlock; through an interrupt remapping entry when remapping is on; a reset only on a release kernel; the chipset's TCO watchdog read, never written |
| 175k | `docs/POWER.md`, `src/drivers/power/` (`power_model.c`, `power_meter.c`, `power_devices.c`, `power_activity.h`, `power_test.c`), `src/proc/process.c` (`process_energy_round`), `src/shell/power_report.c`, `user/programs/sysmon/view_power.c` | **Finding where the power goes:** a 32-bit energy register turned into a 64-bit count without missing a wrap, the battery as a meter (only discharging stretches, a stale 0 W treated as unknown), never adding a whole to its parts, an estimate that says it is one and conserves what it shares out, wake-ups counted where a thread is made ready, a driver's counter as one atomic add in its own cache line, configuration space read as hostile data, and a measurement that costs no wake-up of its own |
| 175l | `src/drivers/net/netdev.c` (THE NET THREAD'S SLEEP), `src/net/ip.c` (the inet thread, `tcp_timer_hint`), `src/net/netaccess.h`, `netaccess.c`, `netlog.h`, `netlog.c`, `src/security/apps.h` (THE NETWORK LINE), `src/net/netaccess_test.c`, `src/net/netpower_bench.c` | **A network that sleeps, asks and tells:** a thread that wakes for deadlines and events instead of a tick (and the race a deadline set from another thread must not lose); a per-app permission read from a hashed manifest and inherited by children; a connection log that costs nothing per packet; one versioned status record; an off switch that leaves loopback working |
| 175m | `src/net/fwguard.h`, `fwguard.c`, `fwguard_test.c`, `fwguard_bench.c`, `src/net/netlog.h` (EACH APP'S USE AND ITS CAP), `netlog.c` | **Who knocks, and how much each app uses (G7b):** telling a port scan from a client retrying (different ports in a window, from nmap's own timing), a token bucket per source next to SYN cookies, blocks that double and are forgotten, a fixed table that a flood of spoofed sources can't use to free a real scanner (a running block is never evicted; past blocks survive eviction in keyed buckets), audit records written off the packet path and rate-limited; bytes counted per app without an atomic on the hot path, and a cap that refuses sends but never drops what already arrived |
| 175n | `docs/AGENTS.md`, `src/abi/agent.h`, `src/security/agents.h`, `agents.c`, `agents_test.c`, `records_bench.c`, `src/proc/cred.h` (`agent`), `src/proc/process.c` (`process_spawn_agent`), `src/fs/vfs.c` (`agent_check`, `vfs_place`), `src/security/events.c` (REPORTS ARE KEPT APART), `user/programs/agents.c`, `agenttest.c` | **A principal that is not an account (G8):** an identity the kernel stamps at spawn and every child inherits, which no call can drop or forge; rights given one at a time and taken back at once, open handles closed with them; confinement judged on the place the VFS resolved, not on the spelling (links, `..`, binds, mounts); a gate on system calls that fails closed; a record per principal so one flood can't rotate away another's, and reports kept apart from the events they could have pushed out |
| 175o | `src/input/input.c` (THE BARRIER, A NEW OWNER STARTS CLEAN, WAKE-UPS, THE AGENTS' STOP), `src/proc/syscall_input.c` (`input_open_check`, `input_foreground_handed_over`, `input_may_configure`), `src/abi/input.h` (`struct input_owner`), `src/sched/poll.c` (THE COST OF A NOTIFY), `src/input/scancode.c` (Pause), `src/security/agents.c` (THE STOP KEY, THE CONSOLE), `src/input/input_owner_test.c`, `input_bench.c`, `tools/fuzz/drivers/fuzz_scancode.c` | **Taking the keyboard back for real (G8b):** an emergency key that bars the program and its children until the person hands the foreground over, with the shell's Ctrl+C kept working meanwhile; a new owner that never sees another's held keys or half-typed accent; one wake-up per burst, and a notify that costs nothing for sleepers on other objects; who has the keyboard as a record a program reads; a chord no program can see or block that pauses every agent; a fuzzer whose oracle says what a byte after E1 must decode to |
| 175p | `src/lib/aes.c` (the bitsliced S-box), `aes_xts.c`, `aes_xts_test.c`, `src/lib/string.c` (memmove), `kprintf.c` (ATOMICS), `klog.c` (the stream), `elf_symbols.c` (SORTED ONCE), `time.c`, `unicode.c`, `format.c`, `lib_bench.c`, `tests/host/string_test.c`, `tests/host/lib_test.c` | **A library that holds under pressure (G8c):** AES computed instead of looked up - the S-box as GF(2^8) arithmetic on 64 bytes at once, squarings as plain XORs, so no secret picks a cache line; why `volatile` is not a way to share data between processors, and the store-buffer race a full fence closes; memmove deciding on integers, not on pointers C can't compare; a symbol table sorted once at boot that a crash during the sort can still read; sizes refused loudly instead of half done; testing against the C library and a naive loop with the sanitizers watching |
| 175q | `src/lib/log_chain.h`, `log_chain.c`, `src/security/store.c` (`append_locked`), `user/programs/securityk.c`, `user/programs/security.c` (`security verify`), `src/security/log_chain_test.c`, `tools/fuzz/net/fuzz_logchain.c`, `src/lib/klog.h` (THE LOG AS RECORDS), `src/abi/hwinfo.h` (HWINFO_LOG_ENTRIES), `src/lib/errno.h` (`error_explain`) | **Logs a machine can trust and read (G8c):** a running SHA-256 chain through the security logs that rotation keeps and a power cut can't break - the next writer attests the remains of an interrupted write, so only a hand-made line breaks the chain - and what such a chain does not prove; the kernel log as numbered records with a source a program reads without parsing; an explanation for every error code that an agent can pass on to its person |

## Run it in VMware Workstation (Windows)

You only need the file `kovalen.iso`.

1. **File → New Virtual Machine… → Typical**.
2. Choose **Installer disc image file (iso)** and select `kovalen.iso`.
   VMware will say it can't detect the operating system - that's expected.
3. Guest operating system: **Other**, version **Other 64-bit**.
4. Name it `Kovalen`. Any disk size will do (1 GB is plenty); the next step
   makes sure it is the right kind.
5. Click **Customize Hardware…**:
   - Memory: 256 MB is plenty.
   - Processors: any number works (Kovalen uses every core, up to 64).
     `cpus` in the shell shows what each one does.
   - **The hard disk must be SATA** - Kovalen has a SATA (AHCI) driver only.
     For "Other 64-bit" VMware usually creates an IDE or SCSI disk: select
     **Hard Disk** and **Remove** it, then **Add… → Hard Disk → SATA →
     Create a new virtual disk**, 1 GB, *Store as a single file*.
   - **Add… → Serial Port → Use output file**, e.g.
     `C:\Users\<you>\Documents\kovalen-serial.txt`.
     The kernel writes its log there, so you can read it even after a crash.
6. Finish, then **Power on**. The boot screen lists every step and what it
   found. If everything is `[  OK  ]` the desktop starts after a moment; if a
   step reports a problem the screen stays up (up to 15 seconds, any key
   continues) so you can read it. `log` shows all the messages again,
   `log problems` only the warnings. (To skip the pause, add
   `cmdline: nopause` under `/Kovalen` in `limine.conf`.)
7. Click inside the VM window to type. The mouse doesn't need to be
   captured: Kovalen uses VMware's absolute pointer, so it simply follows
   your mouse over the window (you see Kovalen's own arrow there). If the
   keyboard is captured, **Ctrl+Alt** gives it back to Windows.

**Keyboard layout.** Kovalen starts with the US layout. If your keyboard is
different, type `keymap` to see the choices and e.g. `keymap de` (also `uk`,
`fr`, `es`) to switch. Accent keys work as on Windows: ^ then e types ê.
`input` shows what Kovalen found (keyboard, mouse type, VMware pointer) and
`run inputtest` shows every key and mouse event as it happens (Esc stops it).

In the shell, **Up/Down** bring back earlier commands, **Left/Right**,
**Home/End**, **Backspace/Delete** edit the line, and **Ctrl+C** stops the
program running in the foreground. Output longer than the screen (`help`,
`log`) can be read back: **Shift+Page Up** / **Shift+Page Down** scroll the
console by half a screen through the last 2000 lines that went off the top
(the boot messages too, and what `clear` cleared), **Shift+Home** jumps to
the oldest, **Shift+End** back to the bottom; the mouse wheel scrolls
three lines a step. A bar at the bottom says how far back you are; new
output or any other key brings the screen back to the bottom (the key is
typed as usual). If a program that took over the keyboard
ever hangs, **Ctrl+Alt+Backspace** takes the keyboard back (then Ctrl+C).

**The desktop** starts by itself after the boot. The icons on it are the
files in your `~/Desktop` folder: right-click the wallpaper for New folder
or New text file, double-click one to open it, drag it onto Files (or
drag files from Files onto the wallpaper) to copy or move it. Use
**Applications** on the panel (or the Windows key; in the Classic layout the
Start button) to start Files, Notepad, the Calculator, the
Terminal, the Task Manager, the Image Viewer or the Graphics Demo; in the
launcher just type to search. **Ctrl+Space** opens Search (or brings it
back from the tray) from anywhere on the desktop - not on the login or
lock screen; Search's Settings can turn it off. The pill next to Applications lists the
open windows: click one to switch to it. Right-click the panel to switch
to the Classic layout (Windows 7 taskbar) and back - or do it in
**Settings** (Applications, Settings, or `settings wallpaper` in the
Terminal to open a page): pick a category on the left (Up/Down, or type
in the search box, or Ctrl+F - it finds setting names too, e.g. "mute"
or "password", opens the page as you type and makes the setting flash;
Enter goes to it). Tab moves between the controls and Space or Enter
uses one. Changes apply at once; Users changes passwords and adds or
removes accounts (as root, or with the administrator's password), Lock
Screen & Privacy locks the screen after 1-30 idle minutes, Keyboard sets
the layout and how soon and how fast a held key repeats (PS/2 and USB),
Date & Time the clock's 24-hour or AM/PM format, seconds and date,
Wi-Fi scans (in the background, the window stays live), connects with a
password, disconnects, and for saved networks sets auto-join, a priority
and Forget, Network shows the addresses, the firewall and lets you pick
your own DNS servers, and Settings remembers the page and the window size. **The Terminal** runs `kosh`, the shell, in a window -
a program of yours, under every rule your programs are under (the
console's kernel shell is only the rescue console): right-click the desktop for "Open terminal", or in
Files right-click the empty list or a place for "Open terminal here".
Select text by dragging (past the top or bottom edge it scrolls),
double-click for a word, triple-click for a line, Shift+click to extend;
Ctrl+C copies (with a selection; without one it stops the program) and
Ctrl+V pastes (a program that reads keys raw, as an editor does, gets
Ctrl+V as a key, and Ctrl+C too if it turned signals off; Ctrl+Shift+C /
Ctrl+Shift+V still copy and paste). Right-click opens a menu (Copy, Paste, Select all, Find,
Clear, New tab, Open in Files, font size, Preferences); Preferences can
make right-click copy and paste instead. **Tabs**: Ctrl+Shift+T opens
one, Ctrl+Shift+W (or the x, or a middle click) closes it and its shell,
Ctrl+Tab / Ctrl+Shift+Tab and Ctrl+1..9 switch; the window's title
follows the tab, and a program can set it (`ESC ] 0 ; title BEL`).
Ctrl+Shift+F finds in the scrollback (Enter / Shift+Enter for the
match above / below, "Aa" for case, Esc closes). Ctrl+= / Ctrl+-
change the font size; the colour scheme (Pantheon, Campbell, One Half
Dark, Solarized Dark), cursor, scrollback, bell and the window's size
are remembered in `terminal.conf`. The wheel and Shift+Page Up/Down
scroll back; `exit` closes the tab. In Files, double-click a text file to open it in
Notepad, a picture to open it in the Image Viewer (or right-click, Open
with: Image Viewer or Paint); a song (MP3, FLAC, WAV) opens in Music,
a video (MKV, MP4, AVI, WebM...) in the Video Player, once its app is
installed.
Delete moves to the Trash (restore from there with right-click,
Restore), and so does dragging items onto the Trash in the sidebar;
Shift+Delete deletes for good after asking. Ctrl+D stars an
item (Starred; a starred folder also gets a place in the sidebar),
Ctrl+F searches the folder, Ctrl+1 / Ctrl+2 switch between the list and
the icons, and hovering a drive shows its free space. Right-click (or the
Menu key, or Shift+F10) an item, the empty list, a place or a desktop
icon for its menu; **Properties** (Alt+Enter) shows its size, dates and
permissions, and lets the file's owner tick which of owner, group and
everyone else may read, write and run it. Files can be changed in
`/tmp` (kept in memory until shutdown) and on `/disk` (the FAT32 disk, if
the VM has one); `/bin` and `/res` are read-only. In the Task Manager, any
program can be ended - the desktop too: it starts again by itself. Windows move by their title
bar and resize from any edge; drag one to the top of the screen to
maximize it, to the left or right edge to fill that half. Alt+Tab
switches, Win+D shows the desktop, Win+R opens Run (try `imgview /res`),
Win+L locks the screen. `run notify "Hello" "from the terminal"` pops up
a notification; the bell at the top right lists the past ones.
In the Classic layout, rest the pointer on a taskbar button to see its
windows. **Shut down** (the power button at the right of the panel, or
Start → Shut down) saves the disks and powers off; the arrow next to it has Restart
and Exit to console (Ctrl+Alt+Backspace also returns to the console);
at the console, `desktop` starts it again.

**Notepad** edits text files of any size up to 1 GB: opening a 50 MB
file of a million lines takes half a second (even in the emulator), and
typing, scrolling and searching cost the
same in it as in a short one - also in a single 10 MB line. `notepad
FILE` opens a file (`FILE:LINE` with the caret on that line). Ctrl+F
opens the find bar (it searches as you type; Enter / Shift+Enter or F3 /
Shift+F3 for the next / previous match, Alt+C match case, Alt+W whole
words, Alt+R wrap around; every match on the screen is highlighted),
Ctrl+H adds Replace (Replace all is one undo step), Ctrl+G goes to a line
(or `line:column`). Undo has no step limit (Ctrl+Z, Ctrl+Y), typing is
undone a word at a time. Tab and Shift+Tab indent and unindent the
selected lines, Enter keeps the indentation, Home goes to the first
non-blank; Ctrl+L selects the line, double- and triple-click a word and a
line, and dragging past an edge scrolls. Format has word wrap (Alt+Z)
and Font (the size: 12, 14, 16, 20 or 24 points, with a preview; the
family is JetBrains Mono, since the editor keeps every letter one column
wide); View has the zoom on top of that size (Ctrl+Plus / Minus / 0, or
Ctrl+wheel). Format also shows and changes the
line ending (LF, CRLF or CR - a file is saved with the one it had, mixed
ones are kept as they are) and the encoding: UTF-8 with or without a
byte order mark, UTF-16 LE or BE, or Windows-1252 (ANSI), also shown in
the status bar. A file is opened in its own encoding (UTF-16 by its byte
order mark, or without one only when plainly so; Windows-1252 when it
is not UTF-8) and saved back byte for byte; text the chosen encoding
can't hold is refused with its line, never dropped. Bytes that are not
valid UTF-8 are shown as boxes and saved back exactly; a file with NUL
bytes opens read-only. Saving writes a new file next to the old one and
only then swaps them, keeping the file's permissions, so a full disk or a
crash never leaves half a file; when the file is read-only or the disk
full, Notepad offers Save as. A file changed by another program is
reloaded (or, with unsaved changes, Notepad asks); a deleted one is
noticed. While there are unsaved changes, Notepad keeps a copy in
`/config/notepad-recovery` every few seconds of quiet; if it crashes or
the machine goes off, the next Notepad offers to restore the text. The
status bar (View > Status bar hides it) shows the line and column, the
size, the line ending, encoding and zoom. A right click (or Shift+F10, or
the menu key) opens Undo, Cut, Copy, Paste, Delete, Select all and Find;
F5 types the time and date. Notepad is made with the toolkit (kui), so
every menu item, button and field is named for screen readers and
agents: an agent can read the text on screen, find, go to a line,
change the text only with Replace and Replace all (each one Ctrl+Z step,
and the status line says so) and change the view (word wrap, zoom, the
status bar); New, Open, Save, Reload, Exit, the clipboard, Undo and
Redo, Delete, Indent, Time/date, line endings and the "save the
changes?" questions are the person's alone. `notepad --json` prints the settings, the recent files and any
unsaved texts left behind, without opening a window.

**Kondensar - archives.** `kondensar` opens, tests, unpacks and makes
archives, at the console and in the rescue console (from the kernel
shell, `kondensar ...`; in a Terminal window too).

*The Kondensar window* (Start menu: Kondensar; `kondensar-app
[ARCHIVE]`) shows an archive as a tree with sizes and packed sizes.
Extract (everything, or the selection) asks for a folder, then shows a
dry run - what will be written, what is already there, what is skipped
or refused - and writes only after "Extract"; a progress bar with Cancel
follows, and a file already there is a question (Overwrite, Rename,
Skip; "the same for every file"). Test reads it all and says whether
every checksum agrees. Create packs files and folders into a zip, tar,
tar.gz or gz at a level from 0 to 9. The work runs on a thread of its
own, so the window never freezes. In Files, double-clicking a .zip,
.tar, .tar.gz, .tgz or .gz opens it there, and the right-click menu has
"Extract here" (into a new folder named after the archive, unless it
holds a single thing), "Extract to..." and "Compress...".

```
kondensar list photos.zip                  what is inside
kondensar test backup.tar.gz               read it all, check every CRC
kondensar extract photos.zip -C /home/ana/Photos
kondensar extract site.tgz docs/index.html one entry (or a folder)
kondensar create notes.zip notes/ todo.txt a folder goes in under its name
kondensar create backup.tar.gz notes/.     notes/. puts what is in it
kondensar add notes.zip more.txt           same name: replaced
kondensar help extract                     every option
```

*Formats* (told apart by their content, not their name; the name chooses
the format only when creating): **zip** - stored and deflate, ZIP64
(files over 4 GiB, more than 65535 entries) read and written, data
descriptors, UTF-8 and old CP437 names, every CRC-32 checked; encrypted
entries and other methods (bzip2, LZMA, ...) are refused with a message.
**tar** - ustar and pax read and written, GNU long names read; links,
devices and FIFOs are skipped with a warning, never made. **tar.gz /
.tgz** and **gzip** (.gz, one file; several members are one file).

*Safety: everything is checked before the first byte is written.* A name
that is absolute, has a drive letter (`C:`), a `..` part, or hides one
behind a backslash is refused, and by default nothing at all is
extracted then (`--skip-bad` extracts the rest). No link is followed or
made: a link already in the target where the archive puts a folder stops
the extraction. Zip bombs: at most 16 GiB in all, 100 000 entries, and
an expansion of 1000:1 per entry (a lying size is caught as it unpacks);
`--max-size`, `--max-entries`, `--max-ratio`, `--no-limits` change them.
An archive inside the archive is only a file. The free space is checked
first, and on FAT32 every file of 4 GiB or more is named before anything
starts. Names the disk can't hold (FAT's `? * : < > | "`, `CON`, a
trailing dot) are renamed with a note (`--strict-names` refuses them).
Existing files: `--ask` (the default), `--skip`, `--overwrite`,
`--rename` ("name (2).txt"). Each file is written under a temporary name
and renamed into place only when whole, its CRC agrees and it is on the
disk (its own sync), so a power cut leaves each name with the old file
or the new one, never a short one; Esc or
Ctrl+C cancels, and the half-written file is deleted. Extracted files
belong to whoever extracts them, mode 0644 (folders 0755): never set-id,
never executable. Creating writes to `ARCHIVE.kz-part`, tests the new
archive (`--no-verify` skips that) and only then names it. The exit code
is 0 done, 1 done with entries skipped, 2 a wrong command line, else the
error's number (`user/include/kondensar.h`, the library's documented C
API, which the window uses too).

DEFLATE is miniz's (`user/lib/kondensar/miniz`, release 3.0.2, MIT
licence, kept unchanged with its SHA-256s; `tools/fetch_miniz.sh
--check` verifies them).

**Settings.** Programs remember things: the desktop its wallpaper,
Notepad its recent files (File menu), window size, zoom, word wrap,
tab and find options, Files the folder
and sort order you left, Task Manager its page, columns, sorting and update speed,
the System Monitor its page, refresh rate and amber margin. Each program
has a text file of settings; at the console:

```
config where                              where they are kept
config list                               every program with settings
config show desktop                       all of its settings; * = yours
config set desktop wallpaper.file /res/wallpaper.bmp
config set desktop wallpaper.fit fit      fill | fit | stretch: shows at once
config set notepad view.font_size 16
config reset notepad                      back to the defaults
config check                              lines in the files that can't be used
```

The files are plain text - `/config/desktop.conf` opens in Notepad - and
only hold what you changed; the defaults, with an explanation of every
setting, are in `/res/defaults`. A line that can't be understood is
reported (`config check`) and skipped, never a reason for a program not to
start. They are yours: `/config` is the `Settings` folder in your home, so
every account has its own wallpaper and its own Notepad font.

**The clipboard.** Ctrl+X, Ctrl+C and Ctrl+V work between all programs:
Notepad, Files, Calculator (copy a result, paste a number), Paint
(pictures travel as BMP data; one too big for the clipboard can still be
pasted in the same Paint) and the text
boxes of the desktop (Run, Start search). Files copied in Files paste as
files in Files and as their paths in Notepad; what was Cut is taken off
the clipboard once it has been moved. At the console:

```
clip                          show what is on it
clip some text                put text on it, to paste on the desktop
clip < notes.txt              a text file's contents
clip > copy.txt               write it into a file (>> adds)
clip clear                    empty it
```

**Logging in.** Kovalen starts at a login screen that shows the desktop
picture, a small **Log in** button and, in the bottom-right corner, the
keyboard layout, the network, accessibility (high contrast and the text
size, for the login screen) and power (Restart, Shut down). A click on
Log in, or Enter, opens the sign-in over the picture blurred as the lock
screen's: one field that asks for the name (Enter or the arrow), then the
password; Esc in the empty name field, or 30 s without input, goes back. A wrong name and a wrong password get the same answer ("Can't
log in. Check the user name and password.") and the field shakes; no name
is filled in, and Caps Lock is pointed out. The first time there is
one account, the administrator: name **root**, password **toor**. Logging
in with it, the screen asks at once for a new password of your own (at
least 8 characters, not one of the most common passwords such as
"password" or "12345678", not `toor`), twice, and only then goes on to the
desktop - at the console, the same questions. Until root has a password
of its own this happens at every login. (Without a FAT32 disk the
accounts live in memory, so that is every boot.) Root makes the others:

```
users                         the accounts
users create alice            a new account; asks for its password twice (never on
                              the line: a password there was shown and kept in memory)
users delete alice            the account; its home is kept as alice.old
users delete alice --delete-home    ...or deleted with it
passwd                        change your own password (root: passwd alice)
logout                        back to the login screen (Start menu: Log off)
```

**Homes.** Every account has a home folder, `/home/NAME`, where its
programs start, where Files opens and where its settings live
(`/home/NAME/Settings` is its `/config`). A home belongs to its owner, and
the kernel hides it from everyone else but root: logged in as alice,
`/home` holds `alice` and nothing else, and `/home/bob/notes.txt` - by any
spelling, through `..`, by its short 8.3 name or through `/disk` - is "not
found". On the FAT32 disk the homes are `Kovalen/Home` (the accounts file
is `Kovalen/System/accounts`, root's alone); the first time Kovalen uses a
disk it moves the files already on it into root's home. Without a disk,
homes and accounts live in memory until shutdown. Logging out ends your
programs and empties the clipboard and `/tmp`.

**Accounts.** The system's files (`/`, `/bin`, `/res`) are root's and can
be read but not changed; your home is yours. At the console the prompt
shows who you are and the folder you are in: `alice@kovalen:/home/alice>`,
and a red `root@kovalen:/#` for root.

```
whoami, id                    who am I (uid=1000(alice) gid=1000(alice))
ls -l /                       permissions and owners: drwxrwxrwt root root ... tmp/
chmod 600 notes.txt           only I may read and write it; also u+x, go-w, a=r, +t
sudo format sata1             one command as root (format, mount, umount, fsck)
su                            become root until 'exit' (asks root's password)
su bob                        become bob (asks bob's password; root isn't asked)
sudo chown root notes.txt     give a file away (only root may)
kill 4                        your own programs; 'sudo kill' for anyone's
```

A wrong password makes that name wait before the next try: 1, 2, 4, 8, 16,
then 30 seconds at most, and after 15 quiet minutes it is forgotten. The
kernel keeps the count, so it holds for the login screen, `su`, `sudo`
and `passwd` alike, and a try that comes too early is not even looked at
(the login screen shows "Try again in 8 s" and counts down). An unknown
name waits and takes as long as a wrong password, and the screen answers
both alike, so neither tells a guesser anything. Every wrong password is in the security log.
So is every `su` and `sudo` at the console (who, to whom, and the command
`sudo` ran, word for word), every program started as another account (`su`
and `sudo` in a terminal: the program and its arguments), `kill` of another
account's program, `date set` and `timezone`, setting up encrypted homes, and
every disk job that writes (`disk`, `format`), as `admin` events.
Early in a boot on a computer whose random generator is not ready yet, a
login or a new password can be answered "Not yet": nothing was checked or
changed; move the mouse and type a little, then try again. An account
can't be deleted while it is logged in, and a login can't slip in while
it is being deleted. FAT32 has no owners of its own: on the system disk the
owner comes from where a file is (in `Kovalen/Home/alice`: alice's), on any
other FAT32 disk - a USB stick - everything belongs to whoever is logged
in. `chmod` there sets or clears the read-only attribute, which Windows
sees too. What this does not protect against: someone who takes the disk
to another computer - on FAT32 the files are not encrypted (see below).

**Encrypted homes.** `homes setup PARTITION` (root only) turns a
partition - on the boot stick after its boot partitions, or on another
USB or SATA disk; never the laptop's NVMe SSD, never a whole disk -
into an encrypted volume: AES-256-XTS (with the processor's AES-NI)
with ext4 inside. It asks you to type the partition's name and root's
password, shows its progress, copies the homes, the accounts, the
settings and the logs in (each file read back and compared), moves
`/home` and `/config` onto it, and overwrites and deletes the old
copies on the FAT32 disk. Then it shows a **recovery key** once: write
it down. It goes to the screen only, never to the serial port (the
`homes` program in the foreground uses SYS_CONSOLE_WRITE's
CONSOLE_WRITE_SCREEN_ONLY; `homes --json` hands it to whatever reads
its output, as asked).

```
homes                         where the homes are kept, encrypted or not, and who has a key
homes setup sata1p2           encrypt them on sata1p2 (erases sata1p2)
homes recovery-key            a new recovery key (the old one stops working)
homes release                 move /home and /config into memory until the next login
homes attach                  ...and back onto their disk now
```

From then on the volume opens at the first login of each boot: until
then `/home` is in memory and only the built-in accounts exist. Root's
password opens it, and so does every other account's that has a key:
accounts made after the setup get one at once; accounts that existed
before get theirs when root sets their password (`passwd alice`; they
can change it after logging in) - `homes setup` and `homes` list who
still has none, and such an account trying to log in is told "Your
account has no key to the encrypted homes yet". `passwd` changes the key
with the password, and deleted accounts lose theirs. If every password is forgotten, log in as `root` with the
recovery key as the password: it opens the volume and becomes root's
password. Change it with `passwd` at once: until you do, every root
login reminds you (under the console's welcome, in each root shell, as
a notification on the desktop, on the login screen and in Settings >
Users). Someone with the stick in another
computer sees the volume's header (salts, wrapped keys, the number of
PBKDF2 rounds) and random bytes; the boot partition (Limine, the kernel,
the programs) and a note `Kovalen/ENCRYPTED` on the FAT32 disk stay
readable. The key lives only in the kernel's memory, and only while
someone is logged in: **logging out locks the volume** - its files are
written, it is unmounted and closed and its key wiped - so the next
login needs a password again (a program of a service still holding a
file there keeps it open until the next logout; the log says so). It
is wiped at shutdown too. Without the recovery
key and every password, the files are gone for good. What the
encryption gives is **confidentiality only**: AES-XTS does not
authenticate the data, so someone who can write to the stick can change
an encrypted sector, and it reads back as garbage that nothing notices
(ext4 may, or may not), or put back an older copy of one. The header's
checksum is a plain SHA-256 (torn writes and damage, not tampering);
what is keyed are each key slot's check and the volume key's check, so
an edited header never opens with a wrong key - it doesn't open. A
header with anything Kovalen doesn't write itself is refused as "no
volume" (src/block/crypt.h). Computers without
an encrypted volume keep using the FAT32 disk or memory as before.
Design and limits: PLAN.md, Stage F step 5 and K157-K163.

**Changing the disk that holds the homes.** While anyone is logged in,
the disk holding `/home` (the FAT32 system disk or the encrypted volume)
can't be unmounted, resized or repartitioned. `homes release` (root)
writes everything (accounts, security log, kernel log) and moves `/home`
and `/config` into memory until the next login: "Your homes are now in
memory; nothing is lost on the disk; they come back at the next login
(or `homes attach`)". An encrypted volume is locked as well. Then `disk
resize`, `disk create` or the Disks app may change that disk. It is
refused, naming the programs, while some have files open there. What
you save in `/home` or `/config` meanwhile is in memory only and is gone
at the next login; `homes attach` puts the homes back during the
session (root's password reopens an encrypted volume). Accounts can't
be made, deleted or given a new password meanwhile (K986): the change
would be undone at the next login, so it is refused ("the homes are
released: attach them or log in again first").

**Where programs may come from.** A program starts only from `/bin` (the
boot image, which nothing can change while Kovalen runs) or from a place
root allowed. A program copied to `/tmp`, into a home or onto a USB
stick is refused with "programs may not run from this place", for root
too - so a program someone tricks you into downloading can't simply be
started, and a buggy one can't drop another one and run it. Code a
program writes into its own memory never runs either (W^X). Root
decides:

```
security                  the service, the store, the allowed places
security check /disk/tools/x       would a program there run?
sudo security allow /disk/tools    let programs in that folder (on that disk) run
sudo security allow /disk1/apps --removable    ...a USB stick only when said so
sudo security disallow /disk/tools no longer
sudo security log 20      the last 20 security events
```

An allowed place is tied to the disk it was on: a stick mounted at the
same path later is not trusted. The list is kept in
`Kovalen/System/exec-policy`.

**The security service.** `securityk` is started by the kernel at boot,
as root, and marked protected: no program can end it, not even root's
from the Task Manager. It is the program that writes the security store
- the accounts, the execution policy and `security.log` (each change of
password, account or policy, every refused program, every wrong
password). If it crashes it is started again; after three crashes in a
minute the kernel does its work itself and says so. Logging in never
depends on it: the kernel checks passwords.

**If you lock yourself out.** Each safety has a way back, for whoever
sits at the keyboard before Kovalen starts: in the boot menu press `e`
on the entry and add to the `cmdline:` line -

```
reset-root-password   root's password is toor again (saved); logging in
                      as root then asks for a new one (logged as a recovery)
execpolicy=off        programs run from anywhere this boot (logged)
securityk=off         don't start the security service; the kernel
                      writes the store and the log itself
```

They are never in the menu by default, and a program can't set them: only
the bootloader at the keyboard can. A **release** build ignores
`reset-root-password`, `execpolicy=off` and `securityk=off` altogether -
and `iommu=off`, `iommu=lax` and `intremap=off` too (PLAN.md K155) - with
a line in the log for each (`Boot: 'iommu=off' ignored - a release build
takes no boot option that weakens security`): on a release stick, whoever
holds the laptop must not get root or switch a protection off by typing a
word. The disk gates `nvme=rw`, `sata=rw` and `usbdisk=rw` work on both builds. There, a forgotten root
password can only be undone from another computer: deleting
`Kovalen/System/accounts` on the system disk (and any
`accounts.damaged-N` beside it) brings back root with `toor` (and no
other accounts; the homes stay).

**If the accounts file is damaged** (PLAN.md G8, FAIL CLOSED): it is
kept aside as `accounts.damaged-N`, never written over, and nobody can
log in - root neither, with any password; the login screen and the
console say so. With encrypted homes, log in as root with the recovery
key as the password. Without them, start *Kovalen (rescue console)*,
log in as `root` with an empty password and choose root's new password.
Either way the people whose lines in the file were whole keep their
accounts, and a new file is written. A file that can't be read (a disk
error) locks the same way, untouched, until it reads again. That anyone with the disk in
hand can do the same is why the encryption work (S8) matters: with
encrypted homes (`homes setup`) the accounts file is inside the volume,
and a forgotten root password is undone with the recovery key instead.

**Known problem (PLAN.md K132):** today `e` stops with *"Entry is too big
to be edited"* and the machine must be restarted. Limine edits at most
4096 bytes per entry, and every Kovalen entry is bigger: its module lines
were already 4.3-4.7 KB, and since verified boot each also carries 128-digit
hashes. Until that is fixed, these options can't be typed at the menu;
the rescue console entry below covers what needs no weakening.

**Safe mode instead.** The menu has an entry *Kovalen (safe mode)* with
`msi=off intremap=off timer=periodic`: for a machine that hangs or loses
a device with the normal entry. On a release stick `intremap=off` is
ignored like the other options that weaken protection: interrupts are
still remapped there.

**The rescue console from the menu.** The entry *Kovalen (rescue console)*
starts no services: only root's login on the screen (and the serial line).
It weakens nothing - root's password is still asked, by the account
service (accountk) as always. If accountk can't run there (a broken
stick), the console stays locked and says so: it never opens without a
password; write the stick again. From there:

```
log problems      only the warnings and errors since boot
log previous      the boot before's messages (kept on the disk)
bootcheck         the boot files' hashes: the verdict at boot, and every
                  file in memory hashed again now
fsck /disk        check a FAT32 disk (fsck /disk repair fixes it)
passwd NAME       give an account a new password (root can for anyone)
service list      the services, and service start NAME
service log NAME  a service's last lines
reboot
```

The recovery options that weaken security
(`reset-root-password`, `execpolicy=off`, `securityk=off`) are deliberately
not in the menu, because anyone holding the laptop could choose them; they
were to come back with the encryption work (S8), which is done: whether
they do is the owner's decision (with encrypted homes, `reset-root-password`
can't open the volume anyway - the recovery key does). A release stick
(`make release`, `kovalen-release.iso`) goes further: its menu can't be
edited at all (no `e`, no blank entry), and its kernel ignores those
options even if they were typed - boot release builds on a real machine.
Only release sticks are signed with the owner's key, so with Secure Boot
on a development stick doesn't start at all; a release stick started
without Secure Boot says so on the desktop after login.

**Writing to USB disks.** Every USB disk is read-only unless Kovalen was
started with `usbdisk=rw` (one exception: the space after the boot
partitions of the stick Kovalen started from, where it keeps your files -
below). Since that can't be typed, the menu has an entry
*Kovalen (allow writing to USB disks)*: FAT32 volumes on USB disks become
writable (homes and settings kept across restarts, saved reports), so
do exFAT volumes on them (files over 4 GB too), NTFS stays read-only,
and the internal NVMe is never written - there is no `nvme=rw` entry. A writable FAT32 partition on the Kovalen stick
itself (after its boot partitions) becomes the system disk
(`session/homes.h`; its loose files are moved into root's home). A
second stick never does, however early it is found (K1410): it is
mounted at `/disk1`, `/disk2`, ... like any other volume, and the log
says `a writable FAT32 volume, but never the system disk`.

**The stick Kovalen started from keeps its boot partitions.** The boot
loader tells which disk it read the kernel from (by its partition
table's disk id). On that disk the start, up to the end of the boot
partitions (the ISO image, the EFI system partition and every partition
starting among them), is never written, even with `usbdisk=rw`: those
partitions are read-only ("it holds the system Kovalen started from"),
and the `disk` command and the Disks app refuse a new partition table
or deleting, changing or formatting one of them. A partition after them
can be made and used like any other (`block/bootdisk.c`).

**The stick's layout.** Write the ISO to the stick as it is: with
`dd if=kovalen-release.iso of=/dev/sdX bs=4M conv=fsync` on Linux, with
Rufus in **DD Image mode**, or with balenaEtcher (docs/SECURE_BOOT.md,
"Write the stick"). The image carries a GPT (`tools/secureboot/pack_iso.sh`)
with three partitions, and room for 49 more:

```
  sector 0       protective MBR, Limine's BIOS boot code
  1-14           the GPT (52 entries); Limine's second stage after it
  64-195         usb0p1 "Gap0"                ISO 9660 (the start of the image)
  196-8387       usb0p2 "EFI boot partition"  FAT, 4 MiB: shim, Limine, MokManager
  8388-...       usb0p3 "Gap1"                ISO 9660 (the rest: kernel, programs)
  ... image end  the GPT's backup (at the end of the IMAGE, not of the stick)
  after it       free: from the next whole MiB (about 30 MiB in) to the stick's end
```

So `disk create usb0 1G raw` (with `usbdisk=rw`) makes a partition in the
free space after the boot partitions; the first change to the table also
moves the GPT's backup to the stick's real end, as `sgdisk -e` would
(only sectors 0-14 and the stick's last sectors are written; the boot
partitions, the boot code and Limine's stages stay as they were). Without
`usbdisk=rw` only the one partition Kovalen keeps files in can be made
there (below), and then only sectors 1-14 and the stick's end are
written - sector 0 never. As a
CD/DVD image (VMware, a burned disc) the same file boots through El Torito
as before.

**Keeping your files on the stick.** At root's first login on a stick
written from the ISO, right after the new password, a window offers:
*Keep your files on this stick?* It shows the free space after the boot
partitions and a size (all of it by default, at least 256 MiB). *Set up*
asks for root's password once more, makes partition 4 ("Kovalen homes")
in that space with the disk manager and runs the same setup as `homes
setup` on it, then shows the recovery key once - write it down. *Not now*
asks again at the next start; *Don't ask again* is kept on the stick
itself (one sector near its end, outside every partition; flashing the
ISO again forgets it). Settings > Storage > *Keep files on this stick*
starts the same setup later, finishes one a power cut stopped, uses an
existing partition after the boot partitions, or turns the question
back on. At the console: `homes stick`, `homes stick setup all`, `homes
stick existing`, `homes stick ask-again`. It is never offered on a CD,
an old MBR stick, in the rescue console, when the homes are encrypted
already, when the free space is too small, or when another disk looks
just like the stick (two sticks written from the same ISO). Only the
stick Kovalen started from is ever touched, never another USB disk or
the NVMe SSD.

All of it works with the normal menu entries. Without `usbdisk=rw` the
stick Kovalen started from is read-only except for **its own space**:
from the first whole MiB after its boot partitions to its end. That is
where the partition, the "don't ask again" sector and the encrypted
homes are, so the kept files are writable at every normal start. The
kernel decides it for every write, at the block layer (`block/block.h`,
"THE BOOT STICK'S OWN SPACE"): only on the disk the boot loader named by
its GPT disk GUID, only while no other disk looks like it, never sector 0
or the boot partitions; the one table change allowed is adding that
partition (the main GPT, sectors 1-14, and the backup at the stick's
end). Every other USB disk stays read-only without `usbdisk=rw`, the
NVMe SSD without `nvme=rw`, a SATA disk without `sata=rw` (G6, December
2026: a desktop's SATA disk holds another system's data too), in release
builds too.

**Installing apps.** Once your files are kept on the stick, root can
install apps there. An app is one folder - `app.conf` (its name,
version, program, title, icon, description), its program and its files -
packed as one file, `NAME.kapp` (a zip: `kondensar pack FOLDER` makes
one, or `cd FOLDER && zip -r ../NAME.kapp .` on another machine).

```
install /disk/hello-window.kapp           shows the app, asks, installs
install hello-window-2.kapp --yes         the same name again: an update
apps                                      what is installed (anyone)
apps check hello-window                   what changed in it since (anyone)
run hello-window                          start it (or from the Start menu)
uninstall hello-window                    the app goes; ~/AppData stays
uninstall hello-window --delete-data      ... and everyone's AppData too
```

In Files, right-click a `.kapp`: *Install* opens Settings' install
window - the app's name, version, title, description and size, and the
version it replaces - where you type root's password and watch it
install (any file name works, quotes and all: the path never goes
through a shell line). The package is judged whole before anything is unpacked
(names, links, sizes, a zip bomb, `app.conf`); it is unpacked into a
hidden folder in `/InstalledApps`, its files become root's and read-only,
**a hash of the whole folder** goes into the list of installed apps (in
the security store, next to the execution policy), and the folder is
renamed into place - a power cut leaves the old app or the new one,
never half of one. From then on the app's program runs **only while its
folder still hashes to what the list says**: the kernel hashes it at a
start, through the very file it then runs, and remembers the "yes" with
each file's and folder's change count (ext4's `i_version`) - the next
start of an unchanged app checks the counts instead of reading it all
again, while the stick stays attached. A changed or added file - also
one changed through a link or another path, or with the stick in another
computer - and it is refused: "install it again"; `apps check NAME`
lists every changed, missing and added file. Programs still never run from homes or USB
sticks. Apps keep their data in `~/AppData/NAME`. Without the kept-files
partition, `install` says so and points to *Keep your files on this
stick*. `apps/hello-window` is a sample app (`make kapps` packs it into
`build/kapps/`).

**Recovering files.** When the desktop or the system no longer starts,
choose *Kovalen (rescue console, writing to USB disks)*: the rescue
console (root's password, no services), with FAT32 and exFAT on USB
sticks writable - an exFAT stick takes films and other files over 4 GB,
which FAT32 can't hold. Every disk is mounted by itself - Windows' NTFS
read-only, the NVMe never written - and `disks` shows where. The console
lists only what works there (no service runs: `log problems`, `boot`,
`bootcheck`, `disks`, `df`, `hw disks`, `fsck`, `passwd`), and `help
recovery` walks through it all, step by step. Copy onto a
stick: `mount nvme0p2 /windows`, `mount usb0 /rescued`, then
`recover /windows/Users/Ana/Pictures /rescued` copies the whole folder:
it first lists the whole folder and checks the stick has room (nothing
is copied otherwise; the room counts one file already there being made
again, since a changed copy is replaced only after the new one is
checked), copies each file into its own folder on the stick
(`.recover-staging`, removed at the end), reads it back from the disk
and compares SHA-256 hashes before putting it in place as NAME (an older
NAME is replaced in one step, never lost on the way; a file named
`photo.jpg.old` or `.part` is a file like any other), skips a file that
can't be read (a bad sector: tried twice) and goes on, and lists the
skipped ones in `/rescued/recover-report.txt` - said only once the
report is on the stick. It never follows a link on the stick: a link
where a file or folder goes is refused or, for a link it copies, put
back. On a FAT or exFAT stick a name the stick can't hold gets one it
can - a character FAT refuses (`"*/:<>?\|`, control characters) and a
trailing dot or space become `_`, and of names that differ only in case
(`Notes` and `notes`) the later one becomes `notes (2)` - each said and
listed in the report (*Complete, with names changed*); a folder it
can't make is skipped with all in it, listed, and the rest goes on. A
stick holding unfinished copies from a run cut off by a power cut asks
for `fsck` first (on FAT a cut rename can leave two names on the same
space). Names from the disk being rescued are shown with control
characters as `\xNN`. If part of the folder can't be listed (a folder with a bad
sector, a path too long for the stick, too little memory), nothing is
copied and it says what was missed; `recover --partial SOURCE DEST`
copies what can be seen anyway. The last line says how it ended:
*Complete*, *Complete, with unreadable files*, *Partial*, *Interrupted*,
*Source disappeared* or *Destination failure* (a stick pulled out or
unmounted stops it - nothing is written into the empty folder it was
mounted on). Ctrl+C stops it; the same command again continues,
skipping what is already there and identical. It never writes to the
disk it reads from. `search --in /windows *.jpg|*.png` finds files
(the Search app's rules), `du /windows/Users` shows how big folders are.
Then `sync` and `eject usb0`. The rescue console sets up no new
system disk, so a stick's own files stay where they are (in the other
entries a writable FAT32 volume on the disk Kovalen started from
becomes the system disk; docs/SERVICES.md section 15, K1410). All of
this is root's: another account mounts only USB sticks and reads only
what is its own.
A Windows partition encrypted with BitLocker can't be read: `disks`
shows it as *BitLocker-protected* and `mount` says so (Kovalen never
writes to it).
Before copying from a disk that misbehaves, `hw disks` shows an NVMe
disk's own health report (SMART): a verdict, wear, spare blocks,
temperature, media errors and unsafe shutdowns. *FAILING* means copy
what matters off it now. `sysmon --print disks` prints the same.
For such a disk, `sudo image nvme0 /rescued/nvme0.img` copies the
whole disk (or one partition) into a file in GNU ddrescue's order, so
what reads easily is safe before the disk is worn on what doesn't:
first 1 MiB at a time, skipping ahead past a part that fails (further
after each failure in a row), then what was skipped; then each failed
part is trimmed - read from both ends in to its first bad sector - and
what is between scraped, 4 KiB and then sector by sector. Sectors that
still fail become zeros, listed in `nvme0.img.map` (GNU ddrescue's map
format, with its states kept: copied, bad, not tried, not trimmed, not
scraped - a ddrescue map continues here). It shows MB/s, the time left,
the phase and the bad sectors; Ctrl+C stops it at once, even while a
read hangs on the dying disk, with the map saved, and `image --resume
nvme0 /rescued/nvme0.img` continues and tries the bad sectors once
more. The source is only read - not even data the cache still holds
for it is written onto it: the image is the disk as it is, and it says
so (unmount the disk first for an image with that data). The map's comments say
which disk it is of (size, model, the partition's place, the disk's id
and the volume's serial number): `--resume` refuses another disk -
changing nothing - and when it can't tell (a disk with no id, or a map
from ddrescue) it asks for `image --resume --force-source ...` - give
that only when you are certain it is the same disk: resuming onto an
image of another disk mixes the two. Each
range read in one go without a bad sector is hashed (SHA-256) and read
back from the image, listed in `nvme0.img.sums`; `--resume` checks them
again, and copies again what no longer matches, and what the map calls
copied but a shortened image no longer holds. The sums catch accidental
damage (a bad stick, a copy cut short), not deliberate changes: they
are plain SHA-256 with no key, so whoever can change the image can
change `nvme0.img.sums` to match. The last line says how it
ended: *Complete and verified*, *Complete*, *Complete with unreadable
sectors* (never "verified": those are zeros), *Interrupted* (with the
command that continues), *Source disappeared*, *Destination failure* or
*Verification failed*. It never writes to the
disk it reads, and refuses a file on that same disk (an encrypted
volume on it counts as that disk too, for `recover` as well; judged on the
folder it opened, and the image, its map, sums and `.sha256` are never
written through a link left there), a stick without
room, or FAT32 for an image of 4 GiB or more (use exFAT). An image of a
BitLocker partition stays encrypted.
An exFAT stick that Windows or a camera didn't unmount cleanly is mounted
read-only. `fsck usb0` checks it and says what is wrong (lost space,
files sharing space, damaged entries); `sudo fsck usb0 repair` unmounts
it, frees lost space, cuts a damaged file down to its readable part
(and says which), fixes checksums, clears the "dirty" mark and mounts it
again writable. It refuses what it doesn't fully understand (changing
nothing), and never repairs a volume on the NVMe (FAT32 and exFAT alike,
partitions and encrypted volumes included). If the computer starts
shutting down meanwhile, a repair stops at its next safe step (between
folders or entry sets): what it fixed is written, an exFAT volume stays
marked dirty, and running the repair again finishes it.
`sudo selftest` runs each app's own self-test (all, or the ones named:
`selftest notepad paint`) and ends with a line each: passed or FAILED.
`sudo memtest` writes patterns into the RAM that is free and reads them
back (`memtest 512 3`: 512 MB, three passes); a wrong word is a bad bit,
shown with its address. It can't test the memory the system itself is
using - a memory tester booted from a stick does that.

**The console instead.** The boot menu (3 seconds) has a second entry,
*Kovalen (console only)*: the same system, but it stays at the text
console with the shell. Kovalen also falls back to the console by itself
when the desktop can't run - no usable screen, or a desktop that keeps
crashing - and says why (`log` shows the `Session:` lines).
Programs like `imgview` and `gfxdemo` also work without the desktop
(`run imgview /res/wallpaper.bmp`): then they use the whole screen.

BIOS or UEFI firmware both work (*VM Settings → Options → Advanced*). With
UEFI, Secure Boot works too, but only after you enroll your own key once,
on a build signed with it ([docs/SECURE_BOOT.md](docs/SECURE_BOOT.md)).
Otherwise keep **Secure Boot off**. Either way Limine checks every file's
BLAKE2B hash and refuses a changed one.

When you change the code, rebuild the ISO and just restart the VM. VMware
reads the ISO again on every boot.

**The first time, format the disk.** A new virtual disk is empty. In
Kovalen:

```
disks                  shows the disk, e.g. "sata0  1.0 GiB  VMware Virtual SATA Hard Drive"
sudo format sata0 MYDISK   erases it (you type "sata0" again to confirm), makes
                           one FAT32 partition and mounts it at /disk
                           (sudo: only root may erase a disk); through the
                           disk manager, as `disk` does: its rules for
                           protected partitions, one job per disk, the
                           security log, and a stick swapped meanwhile is
                           never the one erased
```

From then on it is mounted at `/disk` at every boot. Try:

```
cd /disk
echo my first file > notes.txt
cat notes.txt
ls
shutdown
```

**Always leave with `shutdown`** (or `reboot`): data is written to the disk
a few seconds after it changes, and `shutdown` writes everything and marks
the volume as cleanly closed before switching the VM off. If the VM is
powered off another way, the next boot warns about it; `sudo fsck` checks
the disk - a check only reads, and changes nothing, not even a wrong
free-space count - and `sudo fsck /disk repair` fixes what it can and
says whether the fixes are on the disk. The disk is ordinary FAT32:
attach the `.vmdk` to a Windows or Linux VM and the files are there.

## Build it yourself (on Windows, using WSL)

The build uses Linux tools. On Windows 10 the easiest way is **WSL**
(Windows Subsystem for Linux):

1. Open PowerShell **as administrator** and run `wsl --install`, then reboot.
   This installs Ubuntu.
2. In the Ubuntu window, install the tools:

   ```bash
   sudo apt update && sudo apt install -y build-essential nasm xorriso git qemu-system-x86 dosfstools mtools fdisk sbsigntool ovmf
   ```

   (`sbsigntool` signs the boot loader for Secure Boot, and `ovmf` is the
   UEFI firmware the tests boot. See [docs/SECURE_BOOT.md](docs/SECURE_BOOT.md).)

3. Go into the project folder and build:

   ```bash
   make
   ```

   The first build downloads the Limine bootloader, and shim and MokManager
   from Debian's signed packages (their hashes are checked), automatically.
   With a key in `keys/` (`tools/secureboot/make_signing_key.sh`) the boot
   loader is signed for Secure Boot. Without one, make says it isn't.
4. This creates `kovalen.iso`. Your Windows drives are under `/mnt/`, e.g.
   `/mnt/c/Users/<you>/`, so you can keep the project there and point VMware
   at the ISO directly.

Other commands: `make clean` deletes build output, and `make run` starts it
in QEMU (`sudo apt install qemu-system-x86`) - handy for quick tests.

## Testing

```bash
make test
```

(Speed is measured the same way, in the booted kernel: `make bench`,
docs/BENCHMARKS.md.)

This builds a special test ISO, boots it in QEMU without a window, runs
every kernel test and prints `ALL KERNEL TESTS PASSED` (or what failed, with
file and line). It needs QEMU installed. Add `TEST_UEFI=1` to test with UEFI
firmware (needs the `ovmf` package), `TEST_CPU=max` to test on a CPU
model with SMEP/SMAP/UMIP, XSAVE and AVX2 (when KVM isn't available), or `TEST_SMP=4` to give
the machine 4 processors (they really run at the same time: QEMU uses one
host thread per processor).

`make test` runs every part below and takes about 23 minutes without
KVM. While working, `make test-quick` runs only the parts that cover what
changed since the last full `make test` that passed (it records that
commit in `build/last-full-test`): the kernel tests always, and an
end-to-end script only when a path it covers changed (`tests/quick-test.sh`
lists the rules; a change to the kernel's core or to the test scripts runs
everything, documents alone run nothing). `QUICK_LIST=1 make test-quick`
shows what it would run. A release ISO still needs the full `make test`.

`make test` boots the test ISO twice: on a plain PC (`make test-plain`),
and on a q35 machine with an Intel IOMMU and QEMU's `edu` test device
(`make test-iommu`). The second run proves that every driver still works
when each device may reach only its own memory, and a test makes the
`edu` device write outside its memory to see the IOMMU stop it. The
IOMMU run has only the tests of the code that reaches devices (drivers,
disks, file systems, the network: `IOMMU_TEST_DIRS` in the GNUmakefile,
the kernel's `ktest.dirs=` option); the plain run has them all but the
C# tests. Those run on an image of their own with the C# test programs
(`make test-csharp`, docs/CSHARP.md section 6): their 10.7 MB of boot
files would stay in the 256 MiB test machine's RAM for every other test
(K652). The usual test images leave them out by name with the kernel's
`ktest.not=csharp` option (tests/limine-test.conf), and `make test-one
KTEST=...csharp...` picks the C# image by itself.

**Memory over the run.** The tests run one after another in one
256 MiB machine, so what one keeps, every later one lacks. `make test-one
KTEST_CMDLINE="ktest.until=notepad_editing ktest.mem=1"` runs every test
up to the first one with that in its name, in the full run's order
(`ktest.until=`), and prints after each one where the memory is
(`ktest.mem=1`: a `mem: free= cache= clean= blocks= heap= tmp= promised=
procs= names=` line, sizes in KiB, src/test/ktest.c); `tools/ktest_mem.py
build/test-serial.log` sums such a log up into the tests that kept the
most. Every run fails a test that leaves file data or names in `/tmp`
(it is RAM, for every later test; K654).

**What the runner guards (audit 13).** A failed check returns from its
test at once, past the test's own clean-up, so after every test the
runner puts back, and fails the test for, what it left: the other CPUs
paused, interrupts off, the thread acting as another account, any fault
switch or test hook still armed (the table in `src/test/ktest_knobs.c`;
a test file's own state - a pretend battery, an apps folder - goes back
through `ktest_at_end`), and programs it started that still run 5 s
after it ended (killed and named; the account service, which the kernel
starts again on demand, is left running). Kernel threads it started that still
run get a `note:` line (some start for good on first use). A test that
never ends is named by the runner's watchdog after 600 s
(`ktest.timeout=SECONDS`, 0: no limit), with where the runner waits, its
stack and every blocked thread, and the run ends as failed - instead of
the host's guard saying only "hang" after 2100 s. A choice that matches
no test (`make test-one KTEST=<typo>`) is refused, never "ALL TESTS
PASSED", and so are number options that aren't numbers (`ktest.repeat=`,
`ktest.mem=`). A test that can't run here says so with `KSKIP("why")`: a
`SKIP` line and a list in the summary instead of a silent pass
(`ktest.no_skip=1` makes each one a failure). `make test-harness`
(`tests/ktest-harness-test.sh`, in `make test`) checks the refusals and
the watchdog with runs that must fail.

**Kondensar** is tested three ways, all on archives made at test time
(`tests/make-kondensar-archives.py`: the host's own zip, tar and gzip,
and hostile ones built byte by byte - zip slip, absolute names, a bomb, a
4 GiB file, an encrypted entry). `make kondensar-host-test` runs the
library on the build machine under the sanitizers and has `unzip -t`,
`tar` and `gzip -t` judge what it made (`KZ_BIG=1` adds a 4 GiB file
through zip and tar). `make test-one KTEST=kondensar` runs
`/bin/kondensar` in QEMU on the same archives (copied to the host-made
FAT32 disk) - list, test, extract, every refusal, cancel, round trips -
and afterwards the host checks the archives Kovalen made; the same run
has `kondensar-app --selftest` check the window's logic (its command
line, the tree, the dry run's summary, and its jobs on the worker
thread in /tmp) and the `kondensar` shell command. `make
fuzz-archive-quick` (in `make test`) and `make fuzz-archive` fuzz the zip,
tar, gzip and inflate readers.

**Installed apps** are tested at three levels. KTESTs `apps_` check the
list's strict parser, the hash rule (a changed, added or removed file,
another program in the folder, a damaged list: all refused), the
remembered verdict (a second start hashes nothing; an edit that keeps
the size and the time, an edit through a link or a bind mount, a
remount: hashed again), install,
update and uninstall with power cuts at each step (recovery at the next
attach), and, end to end, `install`/`uninstall` on the sample app and on
hostile packages (zip slip, absolute and backslash names, links, a bomb,
bad CRCs, a bad or missing `app.conf`, a system program's name) made by
`tests/make-kapps.py`, with the refusals without the partition and for
non-root. `make fuzz-net-quick` fuzzes the list (`applist`) and
`app.conf` (`appconf`). `make test-gpt-stick` installs an app on a stick
with kept files, restarts (it still runs), changes it, restarts (it is
refused).

**The fonts** are tested three ways. `make host-tests` reads the
committed font file on the build machine under the sanitizers
(`tests/host/font_test.c`): every font must be the font that was compiled
into the programs before - the hash of its content and of what the
drawing code draws with it, taken from the old C arrays and kept in
`user/programs/gfxtest_fonts.h` - and 41 kinds of damage must each be
refused with their reason. `gfxtest` (a KTEST) does the same in Kovalen
from `/res/fonts`, and tries the loader with a missing file and damaged
copies (the built-in fonts then). `make fuzz-net-quick` fuzzes the reader
and the drawing code behind it (`tools/fuzz/net/fuzz_fonts.c`, seeds cut
from the real file). `tests/font-shots.sh LABEL` takes pictures of the
login, desktop, secure screen, Notepad at every zoom, terminal and
Settings, and `tests/font-shots.sh compare A B` counts what changed.

**The licence notices** (`/res/licenses`, below) are tested twice. `make
host-tests` runs `tests/host/licenses_check.py`: the index lists every
third-party part with all its fields, each text it names is there and
holds that licence and nothing unlisted lies about (`tcc.kapp`'s own
notices are Kovalen-apps' to check). The KTEST
`licenses_index_lists_every_part` reads the index on the booted stick
(the Wi-Fi firmware's too when the stick has firmware), `settings
--selftest` parses it as About does, and the TinyCC KTEST (with
Kovalen-apps' `tcc.kapp` on the test disk) finds the notices in the
installed app.

**The Secure Boot chain** is tested end to end:

```bash
make test-secureboot
```

It boots `kovalen.iso`, signed with a throwaway key, in QEMU with OVMF in
Secure Boot mode with Microsoft's keys. The throwaway certificate is put
into shim's MokList, as MokManager would after the owner enrolled it. The
signed stick must boot and log `Verified boot: yes`. A changed kernel, a
changed program, a changed `limine.conf` and an unsigned boot loader must
each be refused. With Secure Boot off, it must still boot. It takes about
35 seconds. `make test` runs it as well, and says `SKIPPED` if `ovmf`,
`sbsigntool` or `virt-fw-vars` are missing.

**The hardware matrix** tests the whole boot, not the parts:

```bash
make hw-matrix
```

It boots the normal system (no test mode) on 46 virtual machines - 64 MB
and 4 GB of RAM, BIOS and UEFI, 2, 4 and 8 CPUs, old and new CPU models, no ACPI,
no HPET, no PS/2 controller, no screen, VMware's and other graphics cards,
a Full HD screen, another chipset (q35), sound cards (one, two, one
without a codec), no disk, an empty disk, a disk of
random bytes, a GPT disk, a broken partition table, no network card, an
unsupported one (RTL8139) and two, an IOMMU (Intel VT-d: a laptop-like
machine, one without pass-through, one with 48-bit addresses and caching
mode, one with 4 GB), the *console only*
menu entry, a boot disk without the desktop - and checks from each
serial log that the boot finished without a crash report and the session
ended where it should: the desktop holding the screen (and still running
a few seconds later), or the console for the expected reason; and that
the network card QEMU gives each machine got an address by DHCP. The logs
stay in `build/hw-matrix/`; `tests/hw-matrix.sh no-acpi q35` runs just
those machines.

The test machine also has a sound card (QEMU's `intel-hda` with an
`hda-duplex` codec, playing into nothing): the tests check the driver
finds the codec and its line out, that the volume reaches the codec's
amplifier, that samples are played to the end, and run `audiotest`,
`volume`, `beep` and `play`. Without the device the same tests check
that everything answers "no sound device". To *hear* it, boot with
`-audiodev wav,id=a,path=out.wav -device intel-hda -device
hda-output,audiodev=a` and run `beep`: `out.wav` holds the chime.

Many tests start real programs from `user/programs/`; `syscalltest`,
`memtest`, `ipctest`, `fputest` and `avxtest` test the kernel from the inside,
from user mode, and report through their exit code. `avxtest` needs a
processor with AVX2 for most of its checks: `TEST_CPU=max make test-one
KTEST=fpu` (QEMU's software "max" CPU has XSAVE and AVX2; add `TEST_SMP=4`
for threads moving between processors); the plain run's `qemu64` has no
XSAVE and tests the fallback, as does `KTEST_CMDLINE=noxsave`. Its `storm`
mode runs on every processor (xmm0-15, ymm0-15 with AVX2): threads with
their own registers, MXCSR and x87 control word moved, preempted, signalled
every millisecond and (with `churn`) ending all the while (K1736, K1737).

**The Foundation's exit check** is two tests. `stress` (a real program,
also on the stick) runs everything at once in two programs: a big file
written, mapped, checked and changed page by page; 8 threads passing
numbered, checksummed frames through a ring in shared memory, guarded by a
lock and condition variables that are futexes across the two programs; a
pipe; two sounds at once; and a window drawn at the screen's rate - then
the kernel test checks no kernel memory was lost. `make test` runs it with
a 16 MB file; `make test-stress` with a 1 GB file on a 1.2 GB disk, bigger
than the test machine's RAM (slow: most of an hour on an emulated
processor). On a real machine, run `stress` from a Terminal (it puts its
file on `/disk`; `stress --mb 256` for a smaller one).
`make test-soak` (K469) runs src/lib together - formatting, the log,
strings, crypto, random and the heap from three threads - for
`SOAK_SECONDS` (default an hour) and checks that rounds don't get slower
(against a fixed yardstick, so a busy host doesn't count) and that the
heap doesn't grow; `make test` runs the same test for 4 seconds.
`make test-service-kill` boots the stick, logs in, opens a Terminal with
Win+R and kills the services one by one (`kill netk`, `kill diskk`, `kill
sessionk`): each must come back, the desktop must keep working, and the
protected ones (`accountk`, `securityk`) can't be killed at all.

The test machine gets two SATA disks. One holds a FAT32 volume made **by
Linux's** `mkfs.fat`: the kernel must mount it, read a file and write one,
and afterwards Linux's `fsck.fat` must find the volume clean - so what Kovalen
writes is checked by someone else's code. The other is a scratch disk the
SATA driver tests write to. (These need `dosfstools` and `mtools`; without
them the host-made disk is skipped.) A third disk is shaped like a Windows
laptop's (`tests/make-test-disk.sh`, made with Linux's `mkntfs`, `ntfs-3g`
and `mkfs.exfat`): FAT32, NTFS and exFAT partitions full of compressed,
sparse and fragmented files and folders of thousands of names. It is
attached twice, as an NVMe SSD and as a USB disk, and every file must read
back exactly as Linux wrote it. Two USB sticks are written to: a FAT32 one,
and an exFAT one made by `mkfs.exfat` (5 GiB, sparse) on which the kernel
makes folders, renames and deletes, and a file of more than 4 GiB that
turns from one run of clusters into a FAT chain; afterwards `fsck.exfat`
(exfatprogs) must find it clean and `tests/exfat-read.py` - written from
the specification, not from Kovalen's driver - must read every file back
and find the allocation bitmap exactly matching what the files own. A
SATA disk holds four Linux volumes made by Linux's own `mke2fs` and
`debugfs` (`tests/make-ext4-disk.sh`): ext4 as made today, an older ext4,
ext2 and ext4 with 1 KiB blocks, with a folder of 600 names (an htree), a
5 GiB sparse file, a file in 300 pieces, space set aside but never
written, links of every kind, a FIFO and odd owners; every file must read
back with the SHA-256 its MANIFEST.txt gives. Then the kernel writes to
the three ext4 ones (a copy of the disk: the one Linux made stays as it
was) - folders, files, a file grown past 4 GiB, the htree folder, an
extent tree cut, a rename, a symbolic link, chmod - and afterwards Linux's
`e2fsck -fn` must find every volume clean and `debugfs` must read what
Kovalen wrote (needs `e2fsprogs` and `gdisk`). `make ext4-host-check`
runs the ext4 driver on the host against `e2fsck`: every operation on
new volumes of 16 sizes, the same changes to Linux-made volumes, folders
of tens of thousands of names (hash collisions, an index full to its last
level), volumes grown by Kovalen and by Linux's `resize2fs`, and a
workload - and a grow - cut off by a "power cut" at many places, after
which both Kovalen's and Linux's journal replay must leave a clean
volume. Inside Kovalen, `run filetest /disk`
tests the file system calls on the disk from a user program.

The disk manager gets two more SATA disks of its own. Kernel tests make a
GPT on one and an MBR on the other, create and format partitions on them,
and afterwards Linux checks Kovalen's work: `sgdisk -v` must find no
problem in the GPT (both copies, the CRCs, the protective MBR), `sgdisk -i`
and `sfdisk --dump` must show the partitions where they were asked for, and
`fsck.fat` and `mtype` must find clean volumes with the file written into
them. Further tests grow and shrink volumes full of files, damage tables,
try every refusal (read-only, mounted, protected, not root, out of place,
a stale view, a second job) and cancel jobs; `disks --selftest` checks the
app's own rules, and the fuzzer may call `SYS_DISK` only to read.

The input tests feed made-up scancodes, mouse bytes and key events through
the decoders, the layouts and the input hub, and check that QEMU's PS/2
keyboard, wheel mouse and VMware-compatible pointer were all found. To try
input by hand, `make run` and use `run inputtest`.

The test machine also gets a network card: an Intel e1000 with a fixed
MAC address on QEMU's "user mode" network, a pretend LAN inside QEMU with
a DHCP server and a gateway (10.0.2.2) that answers pings - nothing
leaves the computer. The tests check the card is found with that MAC and
a link, that a sent frame is counted, that DHCP gives 10.0.2.15 and that
the gateway answers a ping; `nettest` checks the `SYS_NET` system call
from user mode. The RTL8168 driver can't be tried in QEMU (it has no such
card): its chip table, and what every driver does with a card that never
answers, are tested without one. By hand, `make run` and `ifconfig`,
`ping 10.0.2.2`; in QEMU's monitor (Ctrl+Alt+2) `set_link e1000.0 off`
pulls the cable out.

TCP is tested segment by segment: a test tap catches what the stack
sends to two documentation networks, and the test answers like a peer
would - handshakes (also simultaneous), resets that must hit the exact
sequence number, a SYN flood against a small backlog (SYN cookies, and a
real client still getting in), zero windows, full buffers, retransmission
with back-off, fast retransmit, timers minutes long run in an instant on
a test clock - and over a
"lossy link" between two sockets that drops, doubles and reorders
packets while 300 KB must still arrive intact. Fragment reassembly,
DNS answers built to hurt (pointer loops, forged records) and garbage
packets have their own tests; `sockettest` checks `SYS_SOCKET` from user
mode as an ordinary user, and a program killed in the middle of a
connection must leave nothing behind. Finally `tests/net-host.py` runs
real servers on the host: the guest `fetch`es a 3 MB file over HTTP
(SHA-256 checked, speed reported), asks the host's DNS server with
`nslookup` (a name, a CNAME, an answer that only fits TCP, a missing
name), and the host downloads the file back from the guest's `httpd`
through QEMU's port forwarding. The DNS server is the helper's own, so
no test depends on the internet.

To add a test, create or open a `*_test.c` file next to the code and write:

```c
#include "test/ktest.h"

KTEST(my_new_test)
{
    KCHECK_EQ(1 + 1, 2);
}
```

It is found and run automatically.

## When it crashes

A kernel bug stops the system with a report, on the screen (even if the
desktop had it) and on the serial port:

```
*** KERNEL CRASH *** CPU EXCEPTION 14: Page fault
  at 0xffffffff800177a4 in cmd_crash+0x64
  in thread 'main'
  cause: kernel read of 0x10 (page not mapped)
  that address is a NULL pointer (+0x10): a missing check for NULL
  RIP=...  (all the registers, CR2, CR3, the error code)

Stack trace (most recent call first):
  #0  0xffffffff80017999  shell_run+0xe9
  #1  0xffffffff8002fd9b  session_start+0x3b
  ...
--- context ---
Kovalen 0.1-dev (stage 8), built ...; up 10.307 s
Thread 'main' (a kernel thread)
Page allocator: 505 MiB managed, 500 MiB available; in use 4.1 MiB, peak 16 MiB
Kernel heap:   ...
Last kernel messages:
  [   5.917] [ INFO ] Session: console (after the desktop closed by the user)
=== END OF CRASH REPORT ===
```

The function names come with the report; for the exact source line, run
this in WSL:

```bash
addr2line -f -e build/kernel.elf 0xffffffff80003220
```

Try `crash divide`, `crash pagefault`, `crash stack`, `crash overflow`, `crash smash` (the stack canary), `crash mutex` or `crash assert` in
the console shell of a development kernel to see each kind of report (a
release kernel has no `crash`, and none of the kernel tests' hooks:
`tools/check_release_kernel.sh` checks the release build). Use the same `build/kernel.elf` the ISO
was built from, or the addresses won't match.

A crash in a **user program** is different: the kernel prints a short
report - the cause, the address in words, the function and its callers
(`at 0x4000fd in main+0x3d`, `called from ... in _start+0x6`) - ends that
program, logs it (`log problems`), and carries on. Try `run crashme null`,
`run crashme cli` or `run crashme stack`, then keep using the shell. For
the source line, use `addr2line -e build/user/bin/<program> <address>`.

## Where it stands

For the whole map - every part a complete operating system needs, and
which of them Kovalen has, partly has or still lacks - see
[THE_BIG_PICTURE.md](THE_BIG_PICTURE.md).

Kovalen reached **v0.1 alpha** in early December 2026 and kept growing
into v0.3; [PLAN.md](PLAN.md)
says how - which layer each part belongs to (kernel core, drivers,
system services, system apps, user apps), the stages after the alpha
(v0.2 foundations and security first), the kernel debt still owed and
the security plan. At the alpha, the goal was reached: it boots in
VMware into a graphical desktop, windows move with the mouse, and a file
manager creates, opens, saves, renames and deletes files on a virtual hard
disk that keeps them across restarts. On the way it got more than planned:
multiple processors, crash reports that explain themselves, settings,
accounts and file permissions, and a clipboard shared by every program.

In numbers (December 2026): about 152,000 lines in the kernel (without
ACPICA) plus 52,000 lines of its tests, and 214,000 in the programs and
their libraries - all counting the many comments; about 70 programs and
services; 916 kernel tests run in several machine setups (BIOS, UEFI, a
modern CPU, 1 to 4 processors, the IOMMU on), end-to-end tests of the boot
stick, Secure Boot, recovery and the services, and a boot test on 46
virtual machines with missing or unusual hardware.

Since the alpha it got what the alpha listed as missing: a terminal window
on the desktop, POSIX programs through a musl C library (Lua, SQLite,
TinyCC, FFmpeg run unchanged), demand paging, copy-on-write and a page
cache (reading order 164), Wi-Fi on the Legion's card, apps installed from
packages (the Video Player lives in its own repository, Kovalen-apps), and
the laptop's own battery, sensors, lid and backlight.

**What it still lacks** - each a big project of its own: IPv6, TLS (so no
https), WPA3, USB hubs, writing to NTFS, recording sound (and HDMI audio),
real graphics drivers (the screen is the firmware's framebuffer), fork and
exec (by design), and a shared widget toolkit.
[ROADMAP.md](ROADMAP.md) lists what was done and what was left open.

**Reading it.** The [reading order](#reading-order) above goes from the
first instruction at boot to the clipboard, one file at a time. Each file
explains *why* as well as *what*, so it can be read like a book.

**Building on it.** Small experiments, each a good first change:

1. **Write a program**: copy `user/programs/hello.c` to a new file - the
   Makefile picks it up automatically - and start it with `run`.
2. **Add a shell command**, e.g. `color` or `calc 2+3`.
3. **Write a test** for something, and see it run with `make test`.
4. **Add a `heap` command** that `kmalloc`s a few blocks and shows the
   `mem` statistics changing, then frees them again.
5. **Add a `clock` command** that starts a thread printing the time every
   second (`thread_create` + `thread_sleep_ms`), then watch it in `ps`.
6. **Add a keyboard layout** to `src/input/keymap.c` (Italian? Dvorak?),
   with a test in `src/input/input_test.c`.
7. **Write a tiny game** with `input_open` / `input_read`: move a `@`
   around the screen with the arrow keys (escape codes position the
   cursor: `ESC [ row ; col H`).
8. **Write a graphical program**: start from `user/programs/gfxdemo.c`
   - a drawing program that paints where you click, or a clock with hands
   (`gfx_draw_line_smooth`, `gfx_sin`). It gets a window on the desktop
   with `wm_window_open`; add it to the catalog in
   `user/programs/desktop/apps.c` (with an icon in `res/`) to see it in the
   launcher and the Start menu.
9. **Write `wc` as a program**: count the lines, words and bytes of a file
   with `file_open` and `file_read` (see `user/include/kovalen.h`), then
   `run wc /disk/notes.txt`. Programs can be run from the disk too:
   `run /disk/myprog`.

The [OSDev Wiki](https://wiki.osdev.org) explains all of these topics in depth.

## Credits

- Bootloader: [Limine](https://github.com/limine-bootloader/limine) (BSD license); `src/limine.h` is 0BSD.
- Secure Boot: [shim](https://github.com/rhboot/shim) 16.1 and MokManager
  by Red Hat and contributors (BSD-2-Clause), Debian's signed binaries
  unchanged, fetched with their SHA-256s by `tools/fetch_shim.sh`.
- Font: public domain 8x8 VGA font by Daniel Hepper ([font8x8](https://github.com/dhepper/font8x8)), ASCII and Latin-1.
- Fonts for graphical programs, pre-drawn into `res/fonts/fonts.kfp` (and
  two sizes into `user/gfx/fonts/`):
  [Inter](https://github.com/rsms/inter) (SIL Open Font License 1.1) and
  [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) (Apache License 2.0);
  see `fonts/`.
- DEFLATE in Kondensar: [miniz](https://github.com/richgel999/miniz) 3.0.2
  by Rich Geldreich and others (MIT license), its inflate and deflate
  engines in `user/lib/kondensar/miniz/` with their `LICENSE`.
- The C library for ported programs: [musl](https://musl.libc.org/) 1.2.5
  by Rich Felker and contributors (MIT license). Its source is not in this
  repository: `tools/fetch_musl.sh` downloads the release and checks its
  SHA-256; Kovalen keeps only its overlay (`user/musl/`, docs/MUSL.md).
- musl's test suite, [libc-test](https://wiki.musl-libc.org/libc-test)
  by Szabolcs Nagy and contributors (MIT license), fetched file by file
  with SHA-256s by `tools/fetch_libc_test.sh`, never committed.
- [Lua](https://www.lua.org/) 5.4.7 by Lua.org, PUC-Rio (MIT license),
  built unchanged as a test of the musl port; fetched with its SHA-256 by
  `tools/fetch_lua.sh`, never committed.
- [LibBF](https://bellard.org/libbf/) 2025-06-03 by Fabrice Bellard
  (MIT license): KCalculator's 256-bit numbers (docs/KCALCULATOR.md),
  with two memory-leak fixes of ours (tools/libbf/); fetched with its SHA-256 by `tools/fetch_libbf.sh`,
  never committed.
- [zlib](https://zlib.net/) 1.3.1 by Jean-loup Gailly and Mark Adler
  (zlib license): its own `minigzip`, built unchanged with musl; fetched
  with its SHA-256 by `tools/fetch_zlib.sh`, never committed.
- [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 3.6.8 by the Mbed TLS
  contributors (Trusted Firmware; Apache-2.0): TLS for `fetch https://`
  and apps (docs/TLS.md), built unchanged with musl; fetched with its
  checksum by `tools/fetch_mbedtls.sh`, never committed.
- Rust's standard library (Apache-2.0 OR MIT) and LLVM's libunwind
  (Apache-2.0 WITH LLVM-exception AND NCSA), from the PC's rustup tool
  chain, in the Rust test programs of the test images only (docs/RUST.md
  section 6; `tools/rust_notices.sh` writes their notices). Never
  committed, nothing fetched by this repository.
- [winit](https://github.com/rust-windowing/winit) 0.30.13 (Apache-2.0),
  [softbuffer](https://github.com/rust-windowing/softbuffer) 0.4.8 (MIT OR
  Apache-2.0) and raw-window-handle 0.6.2 (MIT OR Apache-2.0 OR Zlib) by
  the rust-windowing contributors, with Kovalen back ends (docs/RUST.md
  section 8): fetched from crates.io with their SHA-256s by
  `tools/fetch_rust_crates.sh` and patched from `user/rust/patches/`,
  never committed; their small dependencies (bitflags, cursor-icon, dpi,
  smol_str, tracing, pin-project-lite, cfg_aliases: MIT and/or Apache-2.0)
  are pinned in the program's `Cargo.lock`. No image of this repository
  carries them: Kovalen-apps' game `glowmoth` links them through the app
  SDK (docs/RUST.md section 10), its package with their notices.
- [WordCraft](https://github.com/storytold/wordcraft) 0.22.0 (commit
  c2505f8a) by the WordCraft contributors (MIT OR Apache-2.0; used under
  MIT): its command line `wordcraft-cli`, built unchanged with the Rust
  tools, is an app of Kovalen-apps (`wordcraft.kapp`; docs/RUST.md
  section 9): no image of this repository carries it, and its source is
  fetched there (by SHA-256), never here. Kovalen's
  `tools/rust_licence_check.py` checks the licences of the 343 crates it
  links at each build: all permissive, and one MPL-2.0 crate
  (`option-ext`) the owner accepted (PLAN.md K620), whose source goes in
  the package. Its embedded fonts (Source Sans 3, Source Serif 4, Inter,
  JetBrains Mono) are SIL OFL 1.1.
- Mozilla's root certificates (MPL-2.0), as curl's project extracts them:
  `/res/certs/roots.pem`, unchanged; fetched with its checksum by
  `tools/fetch_cacerts.sh`, never committed.
- [SQLite](https://sqlite.org/) 3.55.0 by D. Richard Hipp and
  contributors (public domain): its own `sqlite3` shell, built unchanged
  with musl; fetched with its checksum by `tools/fetch_sqlite.sh`, never
  committed.
- [TinyCC](https://bellard.org/tcc/) 0.9.28rc by Fabrice Bellard and
  contributors (LGPL 2.1): the `tcc.kapp` app of Kovalen-apps, the
  compiler unchanged and built with this SDK's musl; fetched with its
  SHA-256 by Kovalen-apps' `tcc/fetch_tcc.sh`, never committed.
- The AML interpreter: [ACPICA](https://github.com/acpica/acpica) release
  20260930 by Intel Corporation (dual-licensed; used under its BSD-3-Clause
  terms), its core in `src/drivers/acpica/` unchanged, with
  `LICENSE.BSD-3-Clause`; `tools/fetch_acpica.sh --check` verifies it.

## License

Kovalen is released under the [MIT License](LICENSE). The parts listed
under Credits keep their own licenses: the Limine bootloader (BSD), shim
and MokManager (BSD-2-Clause), the fonts (public domain, SIL OFL 1.1,
Apache 2.0), miniz (MIT), ACPICA (BSD-3-Clause, chosen from its BSD/GPL
dual licence). musl, libc-test, Lua and LibBF (all MIT), zlib (zlib license),
SQLite (public domain) and TinyCC (LGPL 2.1) are downloaded when you
build, not kept here. Intel's Wi-Fi firmware is not part of this
repository: `tools/fetch_firmware.sh` downloads it, with Intel's own
redistribution licence, when you build.

**On the stick.** The build puts every third-party part's licence text
on the stick, in `/res/licenses` (`tools/make_licenses.sh`, from the
licence files in the fetched tarballs and downloads, and the ones kept
in this tree; nothing of them is committed). `INDEX.txt` there lists each
part: its version, licence, what of the stick it is in and where its
source comes from. Settings > About > *Third-party licences* lists them
and opens each text in Notepad. `tcc.kapp` carries its own: TinyCC's
`COPYING` (LGPL 2.1), a `SOURCE.txt` naming the exact commit it is built
from, unchanged, and musl's `COPYRIGHT` for the C library it ships
(`licenses/` in the app's folder).
