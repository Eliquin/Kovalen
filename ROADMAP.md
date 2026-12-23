# Kovalen Roadmap

> **Status (11 December 2026): v0.1 alpha, v0.2 and the v0.3 Foundation
> are done; so are Foundation 2 (services out of the kernel), boot
> hardening, Stage F (ext4, encrypted homes), keeping files on the boot
> stick, the laptop's power (battery, lid, idle states, power profiles,
> tickless idle, the real backlight), fonts as files, musl, and video
> playback (FFmpeg and dav1d). Apps now also live outside the system,
> in Kovalen-apps, each a `.kapp` with its own self-test: the Video
> Player, the Tiny C Compiler and ten games. **Next is the toolkit,
> Kovalen UI** (docs/TOOLKIT.md, TK1 first), then Rust programs,
> `wordcraft-cli` and WordCraft's desktop app (see "Next: the platform"
> at the end).**
> How the work is ordered from here - the layers (kernel, drivers, system
> services, system apps, user apps), the system call reservations, the
> stages v0.2-v0.5, the kernel debt register and the security plan - is
> in [PLAN.md](PLAN.md). This file is the list of work; PLAN.md decides
> its order and how each item is built.

**Goal of the alpha (v0.1):** boot in VMware, log in to a simple graphical
desktop, move windows with the mouse, and use a file manager to create, open,
save, rename and delete files on a real virtual hard disk that survive a
reboot.

Everything is built in **stages**. Each stage is finished, tested and
committed before the next one starts. A stage is never left half-done.

---

## Quality rules (apply to every stage)

These are what "production quality" means for this project:

1. **No stubs, no fake code.** If a feature is in, it works fully, including
   error cases. If something is left out on purpose, the code says so and
   rejects it cleanly (e.g. "unsupported filesystem feature").
2. **Every error is handled.** Functions that can fail return an error code;
   callers check it. Bad input from a disk, a device or a user program never
   crashes the kernel.
3. **Kernel bugs are caught early and loudly.** Assertions check internal
   assumptions. When one fails, the kernel stops with a clear message,
   registers and a stack trace, instead of silently corrupting data.
4. **Automated tests.** Every subsystem has tests that run inside the real
   kernel in QEMU (`make test`). A stage is done only when all tests pass.
5. **Warnings are errors.** The code compiles with `-Wall -Wextra -Werror`.
6. **Explained.** Every file starts with what it does and why; tricky lines
   get comments, so people and AI agents alike can read and trust it.

7. **Professional quality only** (the owner's standard, December 2026):
   crash-resilient, secure by default, measured and fast. Nothing is
   demo or placeholder code; the details are in CLAUDE.md "The quality
   bar" and PLAN.md section 6.

Honest limits: Kovalen targets x86_64 (up to 64 CPU cores, each with its
own run queue), tested in QEMU and on the owner's Lenovo Legion 5. It
started as a learning OS; it is now built to become a full operating
system, a home for people and AI working together (docs/AI.md 3.1). "Robust" means
correct and defensive on that hardware, not certified for every machine.

---

## Stage 0 - Boot and basics ✅ (v0.0)

- [x] Boot via Limine on BIOS and UEFI
- [x] Framebuffer text console with our own font renderer
- [x] Serial port (COM1) debug log
- [x] GDT, IDT, CPU exception handler
- [x] 8259 PIC, PIT timer, PS/2 keyboard
- [x] Minimal shell

## Stage 1 - Solid foundation ✅

Things every later stage depends on.

- [x] Source tree organised by subsystem (`arch/`, `mm/`, `drivers/`, ...)
- [x] In-kernel test framework + `make test` (runs headless in QEMU)
- [x] Assertions, `panic()` with formatted message and **stack trace**
- [x] `ksnprintf` (format text into a buffer - needed by the GUI later)
- [x] TSS with separate emergency stacks (IST), so even a kernel stack
      overflow produces a readable error instead of an instant reset
- [x] Spinlocks that also block interrupts (safe shared data)
- [x] **RAM, part 1: physical memory manager** - tracks every 4 KiB page
      of RAM, hands out free pages, detects double-free and invalid frees
- [x] Race-free waiting in the keyboard and timer drivers; spurious IRQ
      handling in the PIC

## Stage 2 - Memory

- [x] **RAM, part 2: virtual memory manager** - our own page tables;
      map/unmap pages, per-section permissions (code read-only,
      data non-executable), guard pages that catch stack overflows
- [x] Reclaim the memory the bootloader used
- [x] **Kernel heap** - `kmalloc()` / `kfree()` (size-class slab allocator,
      with corruption checks)

## Stage 3 - Time and multitasking

- [x] Real-time clock (CMOS): the current date and time, for file
      timestamps and the desktop clock
- [x] **A clock that can't lose time** (v0.2, K46): uptime and the wall
      clock are read from the invariant TSC (rate from CPUID or measured
      against the HPET, PM timer or PIT; each CPU's TSC compared with the
      boot CPU's), else the HPET or the PM timer; the timer interrupt only
      wakes threads and ends time slices
- [x] Kernel threads: each with its own stack (with guard page)
- [x] Preemptive scheduler driven by the timer interrupt
- [x] Sleeping, wait queues, mutexes, semaphores
- [x] Input drivers wake waiting threads instead of busy-waiting
- [x] **Precise time** (v0.3, K80): `SYS_CLOCK` reads monotonic, real,
      process and thread CPU time in nanoseconds and sleeps for a
      duration or until a moment; a sleep ends at its deadline through a
      one-shot timer event (TSC deadline or LAPIC one-shot, tested at
      start, falling back to the 1 ms tick); CPU time is charged from the
      clock at every switch
- [x] **A run queue per CPU** (v0.3, K4): placement of new and woken
      threads, idle CPUs stealing, periodic balancing, a wake-up message
      to an idle CPU; the four priority levels keep their shares

## Stage 4 - Programs and protection ✅

This is what makes the OS crash-resilient: a buggy app is killed, the
kernel and other apps keep running.

- [x] User mode (ring 3) with its own address space per process; each
      thread gets a kernel stack for system calls (TSS RSP0 on every switch)
      and its own floating-point/SSE registers (saved lazily: only when
      another program used them in between)
- [x] SMEP and SMAP when the CPU has them: the kernel can't run user code,
      and only touches user memory through checked copy functions
- [x] UMIP when the CPU has it: programs can't read where the GDT/IDT are
      (`sgdt`, `sidt`, ...); the kernel built with `-fstack-protector-strong`
      and a canary picked at boot (RDRAND), so a stack overflow stops the
      kernel with a report naming the function; every CPU has them, not
      just the boot CPU (the others used to be set up too early and had
      none)
- [x] ASLR: each program's stack top and mapped memory start at random
      addresses (22 and 28 bits); `fuzz`: random system calls with nasty
      arguments, run as a user in the kernel tests, checking nothing leaks
- [x] System calls via the `syscall` instruction; every argument checked
- [x] Load programs from ELF files (strictly validated, W^X per page);
      the bootloader loads them as modules until we have a disk (Stage 5)
- [x] Processes: spawn (with arguments), exit, wait, kill; any CPU
      exception in a program ends just that program, which is cleaned up
      completely (memory, handles, children)
- [x] A small user-space C library (`user/`): `printf`, `readline`, a
      checked `malloc`, system call wrappers
- [x] Shared memory between processes (needed by the window manager: each
      app draws into a buffer the window manager can read)
- [x] Message passing between processes: ports with names, and handles
      (with rights) sent inside messages
- [x] Shell: `run` (foreground or `&` background), Ctrl+C, `jobs`, `kill`,
      `programs`; only the foreground program reads the keyboard

## Stage 5 - Storage (the hard disk) ✅

- [x] PCI bus scan (find the devices VMware provides), with BAR sizing and
      shared interrupt lines
- [x] **AHCI (SATA) disk driver** with DMA and interrupts (and polling as a
      fallback), controller reset and BIOS hand-off, error recovery with a
      port reset and retry, 10 s command timeouts
- [x] Block cache: 4 KiB blocks, LRU, write-back with a flusher thread
      every 5 seconds, sized from free RAM
- [x] Partition tables: MBR (including the extended/logical chain) and GPT
      (with CRC checks and the backup copy)
- [x] Virtual File System (VFS): one API for all filesystems; open files
      are handles with rights; paths like `/disk/notes.txt`, relative paths
      from a per-process working directory
- [x] **FAT32 filesystem, read and write**: long names (UTF-8 ↔ UTF-16),
      Windows-style 8.3 aliases, both FAT copies, FSInfo, the "cleanly
      unmounted" flag; `format` (Microsoft's layout rules) and `fsck` (finds
      and repairs lost clusters, broken chains, cross-links, wrong sizes).
      Checked against Linux's `mkfs.fat` and `fsck.fat` in `make test`
- [x] In-memory filesystem for `/tmp` (and `/bin`: the boot programs as
      read-only files; programs can also be started from the disk)
- [x] Shell commands: `ls`, `cat`, `cp`, `mv`, `rm`, `mkdir`, `rmdir`,
      `touch`, `echo > file`, `cd`, `pwd`, `df`, `sync`, `disks`, `lspci`,
      `mount`, `umount`, `format`, `fsck`
- [x] Clean shutdown (ACPI power-off), stopping programs and writing all
      data to disk first

## Stage 6 - Input ✅

- [x] Keyboard: every key (arrows, F1-F12, keypad, Pause, Print Screen),
      key releases and repeats, Ctrl/Alt/AltGr/Windows keys, the Caps/Num/
      Scroll Lock LEDs (an interrupt-driven state machine); layouts US, UK,
      German, French, Spanish with dead keys (`keymap`)
- [x] A proper PS/2 controller driver (self test, port tests, time limits
      everywhere; a missing controller or device never stops the boot)
- [x] **PS/2 mouse** driver: wheel and 5-button modes, packet
      resynchronisation, reset detection
- [x] VMware absolute mouse (no mouse capture needed in the VM window),
      falling back to the PS/2 mouse if VMware reports an error
- [x] Input event system shared by keyboard and mouse: one event format,
      modifier and pointer state, mouse moves merged while queued, overflow
      reporting; events go to the console or to ONE program that grabbed
      them (SYS_INPUT_OPEN/READ/STATE, foreground programs only);
      Ctrl+Alt+Backspace takes the input back
- [x] Console: UTF-8 and Latin-1 font, terminal escape codes, a mouse
      pointer; keys become terminal byte sequences; messages printed by
      interrupt handlers are parked instead of colliding with other output
- [x] Line editor with history for the shell and for programs' `readline`
- [x] `input` command and `inputtest` program; tests for every layer
- [x] Boot screen: logo, every boot step with details (`[  OK  ]` /
      `[ WARN ]` / `[FAILED]`), progress bar, a pause to read problems;
      the kernel message history (`log`, `log problems`); CPU identification
      (CPUID); a back buffer in RAM so scrolling never reads video memory

## Stage 7 - Graphics ✅

- [x] The kernel lends the screen to one program at a time
      (`SYS_DISPLAY_OPEN/INFO/PRESENT`): the foreground program only;
      the console keeps drawing into its back buffer, out of sight, and
      comes back when the program closes the display, exits, crashes - or
      the user presses Ctrl+Alt+Backspace
- [x] Double buffering and dirty rectangles: programs draw a whole frame
      in their own memory and present only the changed rectangles (a
      damage list that merges and never overlaps)
- [x] Drawing library in user mode (`user/gfx/`): premultiplied alpha,
      clipping everywhere, rectangles, crisp and smooth lines, circles,
      rings, rounded rectangles, soft shadows, gradients, coverage masks,
      copying, blending and scaling (nearest or bilinear)
- [x] Fonts: proportional and anti-aliased (Inter regular and semibold,
      11-28 px; JetBrains Mono 14 and 16 px with box drawing), UTF-8,
      measuring, word wrapping, ellipsis
- [x] BMP reading (1/4/8/16/24/32 bits, RLE, bit fields, alpha, every
      header version; fuzz-tested) and writing (24-bit, or 32-bit with
      alpha); icons and a wallpaper in `/res`
- [x] PNG, JPEG and GIF decoders, written from scratch (`user/gfx/`):
      DEFLATE/zlib; PNG of every colour type and bit depth, tRNS, the five
      filters, Adam7, CRC checks; baseline and progressive JPEG, every
      subsampling, restart markers, greyscale, CMYK/YCCK, EXIF orientation
      and camera data, decoding at 1/2, 1/4 and 1/8 size; GIF with LZW,
      transparency, interlacing and animation (disposal, delays, loops).
      One entry point that sniffs the format, works on memory buffers and
      enforces size limits (8192 px a side, 32 Mpx); checked against
      Pillow on the host (`tools/imagecheck`), fuzzed, and failed at every
      allocation
- [x] Programs: `gfxdemo` (a small desktop: drag, raise and close windows,
      F12 screenshot), `imgview` (became Photos, Stage 8), `gfxtest`
      (tests, also run by `make test`)

## Stage 8 - Desktop and file manager → **Alpha v0.1** ✅

**Design decision: the window manager runs in USER MODE**, as a separate
process, like a "server" in a microkernel. The kernel only gives it access
to the screen and the input events; apps talk to it with messages and share
their window contents through shared memory. If the window manager crashes,
the kernel survives and can restart it. (The rest of the kernel stays
monolithic - see the kernel-types discussion in the project history.)

- [x] Kernel side: one process can own the screen and receive all
      keyboard/mouse events (Stages 6 and 7)
- [x] Waiting for many handles at once (`handle_wait`: input, ports,
      the display), and power off / restart for the desktop (`power`)
- [x] Window manager process: windows, title bars, drag, focus, z-order,
      close; minimize, maximize, resize from every edge, Aero Snap,
      Alt+Tab, "(Not Responding)" for hung programs
- [x] Window manager protocol: create window, draw (shared memory, paced
      presents of dirty rectangles), input events, resize, close; a client
      library (`user/wm/`) that also runs programs full screen without it
- [x] The window manager is restarted if it crashes; its programs are
      told and close
- [x] **The desktop is the default**: the kernel starts it at the end of
      the boot (`src/session/`), with a clean, documented boundary to the
      console - the console is the fallback (boot menu "console only", no
      usable screen, desktop missing, or crashing again and again), and
      every decision is logged
- [x] Observability: time-stamped serial log; crash reports with function
      names (kernel and programs), addresses explained, decoded error
      codes, uptime, process, memory statistics and the last log lines;
      memory peaks and heap size classes (`mem`, `SYS_SYSTEM_INFO`, the
      About box)
- [x] Stability: the whole boot tested on 28 virtual machines and
      missing-device setups (`make hw-matrix`)
- [x] **Multiple processors (SMP)**: every CPU core runs threads (up to
      64). Per-CPU data through the GS register (`swapgs` on every entry
      from user mode), a GDT and TSS per CPU, the local APIC with its own
      timer on each CPU, messages between CPUs (IPIs): wake an idle CPU,
      TLB shootdown, stop everything on a crash (NMI). One run queue with
      a scheduler lock handed across the context switch; FPU registers
      that follow a thread to another CPU; spinlocks that name the CPU
      holding them; `cpus` and `ps` show who runs where. Tested with 1, 2
      and 4 CPUs (`make test TEST_SMP=4`) and in the hardware matrix
- [ ] Screens with 16 or 24 bits per pixel (some old graphics cards, e.g.
      QEMU's Cirrus): today the kernel says why and uses the serial port
      only. VMware's SVGA always offers 32 bits, so this is low priority
- [x] Desktop, in the style of Windows 7: wallpaper, glass
      taskbar with grouped program buttons and live thumbnails, clock and
      calendar, Start menu with search, Run / About / message windows
- [x] **Pantheon layout** (the default; after ByteShell's Pantheon layout):
      a top panel with an Applications launcher (icon grid, search, run a
      command), an open-apps drop-down (two looks, pinned programs,
      keyboard, right-click menu), a centred clock with a calendar and the
      user's power menu; flat dark menus. Switch live between Pantheon and
      Classic (right-click the bar, or `layout.style` in desktop.conf);
      windows refit to the new work area
- [x] Panel right side: keyboard layout, user, search; a power button with
      a pop-over (brightness - the real backlight since K198 -, shortcuts,
      power) and a
      show-desktop strip at the edge
- [x] A lock screen (Win+L, Lock in the power pop-over; the kernel checks
      the password: `LOGIN_UNLOCK`, only for the session's desktop; after
      wrong passwords it counts down "try again in 8 s", v0.2) and
      notifications (toasts, the panel's bell; `wm_notify`, `run notify`).
      The desktop has no icons any more: apps start from the launcher
- [x] Right-click menus: on the empty desktop and in Files (items, the empty list, the places; Menu key,
      Shift+F10); a **Properties** window (`files --properties PATH`,
      Alt+Enter): type, location, size (a folder's counted live, without
      freezing), dates, a volume's used / free space, and the permissions
      as an owner / group / everyone grid of Read / Write / Run (a
      folder's List / Change / Enter) plus the sticky bit; editable only
      when the kernel would allow it (the owner or root, a writable
      volume), FAT32 shown as its single Read-only mark, and what the
      disk really kept read back after every change
- [ ] Widget toolkit: buttons, labels, text boxes, lists, scrollbars, menus
      (the desktop has its own small set in `desktop/ui.c`; programs need
      a shared one)
- [x] **File manager** (`files`): browse folders, create/rename/delete files
      and folders, cut/copy/paste with progress and cancel
- [x] Files, polished: a Pear OS-style dark sidebar (Home, Recent,
      Starred, Trash, starred folders, then the drives by friendly name -
      "Local disk", "NVMe drive", "DATA (USB drive)" - with usage bars and
      a free-space tooltip; `fs_info` now names the disk a volume is on),
      a Computer page of drive cards, breadcrumbs, search, icon view, a
      per-user Trash (`~/.Trash`, restore, empty, Shift+Delete), Recent
      (with Notepad's recent files), Starred
- [x] Files: eject a USB drive (SYS_VOLUME): an eject button on USB
      drives in the sidebar, Eject / Unmount (root: other disks too) in
      the drives' menus, a "Safe to remove" toast, views on the drive go
      Home (in every Files window); ejected drives stay listed, greyed,
      and mount again with a click
- [ ] Files: a network place (needs networking), thumbnails in the icon
      view (the decoders and `gfx_image_thumbnail` are there now; Files
      needs a background helper like Photos' so a folder of photos never
      makes it wait). Picture files are named by type ("JPEG image") and
      open in Photos
- [x] Text editor (`notepad`): undo/redo, selection, safe save, line endings
      and UTF-8 kept as they were
- [x] Calculator (`calc`): memory, history, exact decimals
- [x] Calendar (`calendar`): month, week and day views, an event editor
      (all-day or timed, repeats, reminders, colours, place, notes), drag
      to move in the week view, search; events in `/config/calendar.events`
      (documented text format, atomic save, damaged lines kept); the
      clock's pop-up shows dots, an agenda, quick add, year and decade
      views, and the desktop shows reminder toasts. Still missing: changing
      or skipping one occurrence of a repeating event, events that span
      several days
- [x] Paint (`paint`), like the classic Windows paint program: pencil,
      brushes, shapes that stay adjustable, text, fill, picker, magnifier;
      selections (move, copy, resize, transparent, rotate/flip, crop);
      resize and skew; zoom 12.5-800% with a pixel grid; tile-based undo
      bounded in memory; BMP open and safe save; pictures on the system
      clipboard (`CLIPBOARD_IMAGE`); `paint --selftest` in the kernel tests
- [x] Paint opens PNG, JPEG and GIF (the first frame); Save on such a
      picture asks for a .bmp name
- [ ] Paint: saving PNG and JPEG (needs encoders in the gfx library),
      anti-aliased shapes, rulers, rotating by any angle
- [x] Music (`music`): MP3 (MPEG-1/2/2.5 Layer III, fixed point, LAME/Xing
      gapless, exact seeking), FLAC and WAV (8/16/24/32-bit, float)
      decoders written from scratch; resampling to 48 kHz and mixing to
      stereo; gapless playback from a ring seconds ahead of the driver;
      pause, seek and skip without a click (`AUDIO_FADE_OUT`, op 5 of
      `SYS_AUDIO`); ID3v1/v2.2-2.4, Vorbis comments, RIFF INFO; BMP,
      PNG, JPEG and GIF covers (big JPEGs decoded at reduced size);
      a library (home Music folder plus added folders and disks) scanned
      incrementally and cached in `/config`; Songs, Albums, Artists,
      Folders, Queue; search, sorting, shuffle, repeat, play next, drag to
      reorder; Files' "Open with > Music"; `music --selftest` (against
      ffmpeg's decoding, thousands of damaged files, a pretend sound card)
      in the kernel tests
- [ ] Music: AAC/M4A, Ogg Vorbis and Opus (listed, greyed out), one Music
      for every file opened (two copies play over each other: there is no way yet to
      hand files to a running program), playlists saved as files, ReplayGain,
      an equaliser, a mini player in the panel
- [x] **Photos** (`imgview`), after the Windows 10 Photos app: an
      auto-hiding tool bar; the folder's pictures in Files' order with
      edge arrows, Left/Right, Home/End and the wheel (a setting), wrapping
      round; zoom at the pointer (animated), fit and 100 %, a zoom slider,
      double-click, drag to pan; mipmaps and bilinear filtering when
      shrinking, nearest above 300 %; rotate and flip in 8 orientations,
      Save rotation (BMP); animated GIFs; an information pane (size,
      type, camera, exposure, GPS place); a filmstrip and a grid with
      thumbnails made on demand; slideshow (F5, skips broken files) and
      full screen (F11); a menu with Copy (`CLIPBOARD_IMAGE`), Open with
      Paint, Open file location, Set as desktop background, Delete to the
      Trash (with a confirmation and clear messages for read-only files),
      Properties; friendly sentences for every failure; settings in
      `imgview.conf`. Decoding happens in two helper processes
      (`imgview --worker`): the window owns the shared memory and checks
      every reply, cancels what is no longer wanted, kills a stuck helper,
      and falls back to decoding itself. A cache within a memory budget
      (a third of the free memory, at most 192 MB) preloads the next and
      previous pictures; big JPEGs show a quick reduced-size preview first.
      `imgview --selftest` (34 000 checks: decoders against references,
      damaged files, out of memory, rendering, the view, the folder, the
      cache, real helpers) runs in the kernel tests; `imgview --bench`
      times a 12 Mpx JPEG (about 1.1 s under QEMU without KVM) and a 6 Mpx
      PNG (0.6 s)
- [ ] Photos: true full screen (the window manager now has one,
      `WM_FULLSCREEN`; Photos' F11 still hides only its own chrome), video,
      editing (crop, light and colour), albums and people, printing,
      saving rotations as JPEG without loss (needs a JPEG encoder or
      lossless transforms), HEIC/WebP/TIFF, colour profiles
- [x] Task Manager (`taskmgr`), laid out like Windows 11's: processes, CPU and memory
      use, per-CPU graphs, end task (system calls `process_list`,
      `cpu_stats`, `process_end`)
- [x] Task Manager, in detail: chosen columns (user, CPU time, threads,
      handles, parent, started, path, command line), search by path, a
      right-click menu (End process / tree, Open file location,
      Properties, Copy), Performance cards for the CPU (per core, CPUID
      brand and measured speed), memory composition, each disk's I/O and
      volumes, the network adapter and sound; update speed and its own
      cost on a Settings page (system call `SYS_STATS`, `DISK_IO`)
- [x] Task Manager: a Priority column, Set priority (idle, low, normal,
      high - only root raises above normal) and Suspend / Resume in the
      right-click menu; the Threads column counts real threads (v0.2)
- [ ] Task Manager: Switch to / a polite End task (the window list is
      there since v0.3 Foundation - `wm_list_windows`, `wm_window_control`;
      PLAN debt K121), disk and network use per process (the kernel
      doesn't count them)
- [x] **Threads inside programs** (v0.2): `SYS_THREAD`, `SYS_FUTEX`,
      thread-local storage, and in the user library threads, mutexes,
      condition variables and once; ending a program ends all its threads
- [x] **Scheduler priorities** (v0.2): four levels sharing the processor
      1:4:16:32 by stride scheduling (none starves), suspend and resume
      (`SYS_SCHED`)
- [x] **A system clipboard shared by all programs**, kept by the kernel
      (survives the copying program and desktop restarts): text and file
      formats in one atomic clip (and pictures, as BMP data), Cut flag, sequence numbers and
      clear-if-unchanged; system calls `clipboard_set/get/info/clear`, a
      library (`clipboard.h`); Notepad, Files, Calculator, the desktop's
      text boxes and the shell's `clip` use it
- [x] **Settings**: one standard format and API for every program
      (`settings.h`): typed INI text files, the user's changes in
      `/config/<program>.conf` over read-only defaults in `/res/defaults`;
      atomic, merging saves that survive crashes and concurrent writers;
      `/config` lives on the FAT32 disk (`Kovalen/Config`, kept across
      restarts) or in RAM without one; the `config` tool (like macOS
      `defaults`); the desktop, Notepad, Files and Task Manager use it
- [x] **Accounts and file permissions**, Unix style: owner, group and
      `rwx` for owner / group / others on every file, a sticky `/tmp`;
      credentials per thread (the desktop and its programs run as `user`,
      the kernel as `root`); the checks in the VFS under each file
      system's lock; ramfs stores modes and owners, the boot files are
      root's and read-only, FAT32 maps the w bits to its read-only
      attribute; running a program needs r and x; a user can't end
      another user's program; system calls `chmod`, `chown`, `identity`,
      `account_list`; shell `whoami`, `id`, `su`, `sudo`, `chmod`,
      `chown`, `ls -l`, root-only `format` / `mount` / `umount` / `fsck`
- [x] **Terminal window** (the shell, inside the desktop): a kernel
      terminal object (SYS_TERMINAL_OPEN / READ / WRITE) with its own
      output and input rings, Ctrl+C count and foreground program;
      `kprintf` and programs' console text go to the calling thread's
      terminal; one shell per window, each with its own session (working
      directory, history, `su` stack, jobs); closing the window hangs up
      and stops its programs, `exit` closes the window. The window: the
      console's escape codes, 1000 lines of scrollback, selection, copy
      and paste; "Open terminal" on the desktop, "Open terminal here" in
      Files
- [x] **Terminal, polished**: tabs (Ctrl+Shift+T / W, Ctrl+Tab,
      Ctrl+1..9, a flat tab strip, middle-click closes, each tab its own
      shell, scrollback, selection and find); find in the scrollback
      (Ctrl+Shift+F: highlights, "3 of 12", case, over wrapped lines);
      word / line / Shift+click selection and auto-scroll while dragging;
      a right-click menu; four colour schemes checked for contrast, font
      14/16, cursor shape and blink, scrollback length, visual or audible
      bell, copy on select - in `terminal.conf` and a Preferences dialog;
      OSC 0 / 7 for the tab's title and folder. Faster: 64 KiB per read,
      only changed rows redrawn, a glyph cache. Shell: Tab completion,
      Ctrl+R history search, Ctrl+L
- [x] **A login screen, accounts with passwords, private homes**: the
      login screen (root / toor until changed) and the session loop -
      login, desktop as that user, log off, login again; one session at a
      time; logging out ends every program and empties the clipboard and
      `/tmp`. Passwords as salted PBKDF2-HMAC-SHA-256 (30000 rounds),
      compared in constant time, a growing wait after wrong ones; random
      salts from RDRAND mixed with input timing. Accounts in
      `Kovalen/System/accounts` on the FAT32 disk (written atomically) or
      in RAM. `/home/NAME` per account, `/config` = its `Settings`; the
      kernel hides other users' homes (FAT: owners by position in
      `Kovalen/Home`, found by cluster so no spelling or 8.3 alias gets
      around it; ramfs: a private top folder) and every path needs x on
      each folder above it. Shell `users create|delete`, `passwd`,
      `logout`; `su` and `sudo` ask for passwords. Bypass tests in
      `src/session/homes_test.c`
- [x] **Settings app** (`settings`), macOS System Preferences style: a
      searchable sidebar (category and setting names), Appearance
      (Pantheon / Classic, window-list titles or icons), Wallpaper (the
      BMPs in `/res` and your home as thumbnails, Fill / Fit / Stretch),
      Display and Storage (read-only facts from `display_info` and
      `fs_info`), Keyboard & Mouse (layout via `keymap`), Users (change
      password, add / remove accounts, log out - by driving `passwd` and
      `users` in a hidden terminal, no new system calls), Date & Time (live
      clock and calendar) and About; remembers the page and window size;
      a `--selftest` run by the kernel tests. Display also has a
      **brightness** slider (like the panel's; it sets the real backlight
      since K198)
- [x] **Settings, second round**: the search finds single settings
      (each page's keywords name anchors - headings and rows - and a
      result scrolls to its setting and flashes it; best matches first;
      the self-test checks every keyword's anchor is drawn). New pages:
      **Network** (status, adapter details and live counters from
      `SYS_NET`, Test Connection pinging the router one echo per step),
      **Sound** (device and output, the kernel's volume and mute - the
      same the panel sets - a test chime fed to `AUDIO_PLAY` without
      waiting, a clear no-device page), **Notifications** (Do Not
      Disturb, toast time; the desktop reads them), **Mouse & Touchpad**
      (pointer speed, left-handed, natural scrolling: new
      `SYS_INPUT_CONFIG` in the input hub, set again at each login),
      **Lock Screen & Privacy** (lock after 1-30 idle minutes - counted by
      the desktop - Lock Now via the new `WM_LOCK` request, home folder
      privacy, the clipboard and a Clear button). About gained the
      kernel's version and build (`info`, asked through the hidden shell),
      cores, disks, network adapter, sound device and Copy Details;
      Storage scans one folder per step and opens Disks. Nothing slow
      runs on the UI path: each page's `work()` does one short step and a
      spinner shows it. Not done: key repeat (the PS/2 keyboard repeats by
      itself; Kovalen can't set its rate yet) and default apps (Files
      reads no such setting yet)
- [x] **One look for the apps** (`user/look/look.h`): the desktop's dark,
      flat Pantheon palette and the common controls (button, text field,
      menu bar and drop-down menus, slim scroll bar, tab, switch, slider,
      dialog) in the user library; Settings, Notepad, Calculator and Task
      Manager draw with it, so their contents match the dark window frames

---

## After the alpha (optional, small additions only)

- [x] Networking: Intel e1000 / e1000e and Realtek RTL8111/8168 network
      cards, the link (cable in or out, noticed within ~0.1 s), IPv4 with
      ARP, ping both ways, a DHCP client; `ifconfig`, `ping`; one system
      call (`SYS_NET`) for a panel icon. Wi-Fi is still open
- [x] TCP and UDP sockets (`SYS_SOCKET`, `src/abi/socket.h`): RFC 9293
      TCP with RFC 6528 sequence numbers, window scaling, RFC 6298 timers,
      NewReno, Nagle, delayed ACKs, zero-window probes, keepalive, RFC 5961
      challenge ACKs, bounded buffers and a SYN-flood-proof backlog; UDP;
      loopback; IP routing, an ARP wait queue and fragment reassembly;
      sockets as handles for `handle_wait`; tested segment by segment, over
      a lossy link and end to end against servers on the host
- [x] DNS: DHCP's servers and domain (`NET_DNS`), a resolver in the user
      library (CNAME chains, compression with loop protection, random IDs
      and ports, retries, a TTL cache, AAAA, TCP fallback, `/config/hosts`)
- [x] Network tools: `ping` by name, `nslookup`/`host`, `nc`, `fetch`/`wget`
      (plain HTTP/1.1), `netstat`, a small `httpd`
- [ ] TLS, so `fetch` can do https:// (a big one: X.509, ciphers, a
      certificate store; the SHA-256 is already there)
- [ ] IPv6 (addresses, neighbour discovery, SLAAC; AAAA lookups already work)
- [ ] Networking polish: SACK and TCP timestamps, path MTU discovery
      beyond ICMP "fragmentation needed", a system-wide DNS cache (today
      each program has its own), DNS servers shown in Settings and the
      Task Manager, a per-socket view in the Task Manager
- [x] **Sound: Intel HD Audio** (`src/drivers/audio/`). The controller
      (link reset, codec discovery through STATESTS, CORB/RIRB command
      rings with a fall-back to immediate commands, one output stream with
      an 8-piece buffer descriptor list over a 128 KiB ring) and the codec
      (its widget graph; a search from every speaker, headphone and line-out
      pin back to an analog DAC, preferring routes with a volume
      amplifier; powering, selecting, unmuting, EAPD; headphones switch the
      speakers off). Polled, no interrupts: a thread silences what was
      played every 5 ms and stops the stream after a quarter second of
      nothing. Every controller and codec is looked at and the best analog
      output wins (a laptop: the Realtek, not the HDMI codecs). One system
      call, `SYS_AUDIO` (61): info, volume 0-100 and mute (root and the
      logged-in user's programs), play (never waits), stop. Programs
      `volume`, `beep` (chime or tone), `play` (PCM WAV, any rate, 8/16
      bit, converted to 48 kHz). Tests on made-up codecs (a laptop's
      Realtek, an HDMI-only one, loops) and on QEMU's device; hardware
      matrix cases with one, two and codec-less sound cards.
      `AUDIO_FADE_OUT` (op 5): fade the next milliseconds down and drop the
      rest, returning what was dropped, so a player pauses and skips
      without a click and can give the dropped sound back (Music).
      Mixing several programs' sound: v0.3 (K8, below). Left open:
      recording, HDMI/DisplayPort audio, remembering the volume across restarts, codec
      quirks (GPIO-switched speaker amplifiers on some laptops)
- [x] **Disks**, a disk manager (`user/programs/disks/`, kernel side in
      `src/fs/diskman.c`, `src/block/ptable.c`, one system call `SYS_DISK`
      (64)). New GPT or MBR tables (both GPT copies, CRCs, protective MBR,
      1 MiB alignment, everything read back), create, delete, format
      FAT32, grow and shrink FAT32 (the FAT is made with room to grow),
      merge with the free space after, check and repair, labels, names and
      types, mount and unmount, repairing a GPT from its backup copy. Each
      change is a job on one kernel worker thread with progress and cancel;
      the app polls and never blocks. Safety: only root; read-only disks
      say why and refuse every change (`-EROFS`); another system's
      partitions (EFI, MSR, NTFS/BitLocker, Windows recovery, Linux) need
      their name typed; the kernel re-reads the table and refuses a stale
      view (`-ESTALE`), refuses mounted volumes unless asked to unmount
      first, claims the disk for the job, and allows one job at a time.
      KTESTs for every operation and refusal; Linux's `sgdisk`, `sfdisk`
      and `fsck.fat` check the tables and volumes it writes; `disks
      --selftest` runs from the tests. Left open on purpose: editing
      logical (extended) MBR partitions, resizing NTFS/exFAT, moving data
      when shrinking (a shrink only gives back free clusters at the end),
      moving a partition's start, changing the disk that holds `/home`
      while it is in use
- A small game or two

## What next: priorities (most important first)

Decided together after Kovalen first ran on the real laptop. One at a
time, each finished, tested and documented before the next.

1. [x] **Right-click menus and Properties with permissions** (above)
2. [ ] **The touchpad** (I2C-HID): today the laptop needs a USB mouse
       (v0.4)
3. [ ] **USB hubs**: keyboards, mice and disks behind a hub or a dock
4. [x] **A terminal window** on the desktop: the shell (chmod, mount,
       fsck...) without leaving the desktop (above)
5. [ ] **A shared widget toolkit** (menus, buttons, check boxes, text
       fields, lists): every app has its own copy today. Now the next
       step of the platform (item 3 of "Next: the platform": Kovalen UI)
6. [x] **A Settings app**: wallpaper, mouse speed, date and time,
       accounts and passwords - what `config` and `users` do, with a window
       (above; open: key repeat rate, default apps)
7. [x] **Laptop power**: ACPICA runs the firmware's AML; battery level
       and warnings, the charger, the lid and the power button (checked on
       the Legion); idle states, Speed Shift, power profiles and tickless
       idle (in QEMU, the Legion's numbers pending). No sleep, by the
       owner's decision: closing the lid shuts down
8. [x] **Networking** on the laptop's wired port (Realtek RTL8168), IPv4,
       a small HTTP client (Wi-Fi is much harder). Partly done: the drivers
       (RTL8168 written for the laptop, tested in QEMU only on the Intel
       cards), link status, DHCP, ping, TCP, UDP, DNS and plain HTTP
       (`fetch`); Wi-Fi for the laptop's AX201 (see "Wi-Fi" below: written
       and tested in QEMU as far as QEMU allows, not yet run on the card);
       Wi-Fi now connects on the Legion and served a phone (drops under
       heavy load: K170); open: TLS for https (after musl)
9. [x] **Sound**: Intel HD Audio, and a mixer for several programs (v0.3)
10. [x] **Writing to USB disks formatted by Windows**: exFAT (with
       `fsck` repair and files of 4 GiB or more). NTFS stays
       read-only (owner's decision, December 2026; PLAN.md "File systems")
10a. [x] **ext4** for homes and settings, inside the S8 encryption
       (read and written through its journal, indexes kept, volumes
       grown; checked on the Legion)
11. [ ] The rest of the hardware list below: UAS-only disks, 4 KiB
       sectors, CompactOS files, 16/24-bit screens

## Real hardware: a 2021 laptop (Lenovo Legion 5 15IMH6)

Making Kovalen run on a real modern laptop, one blocker at a time.

- [x] A clock without the PIT: the local APIC timer, measured against the
      ACPI PM timer (or the CPU's crystal frequency), drives the tick on
      machines whose PIT is switched off
- [x] USB keyboards and mice: an xHCI driver (MSI-X since v0.3, polled
      if that fails), HID boot protocol
      and a report-descriptor parser, key repeat, hot-plug
- [ ] The touchpad: I2C controller (Intel DesignWare), I2C-HID, and the
      IOAPIC for its interrupt
- [ ] USB hubs (keyboards and mice behind an external hub)
- [x] NVMe disks (one I/O queue, an MSI-X vector per queue since v0.3,
      polled if that fails; read-only unless `nvme=rw`)
- [ ] The wired network port: a Realtek RTL8111/8168 driver (the chip
      families by their XID, the RXDV gate and OCP PHY access of the
      RTL8168G and later, the PHY powered up if Windows left it off); not
      yet tried on the laptop itself, so not ticked
- [ ] Wi-Fi: the Intel Wi-Fi 6 AX201 (CNVi, 8086:06F0). Driver, station,
      WPA2, the `wifi` command, the flyout and Settings are written. It is
      not ticked until it has run on the card: see "Wi-Fi" below and
      WIFI_TESTING.md
- [x] USB disks: bulk-only transport and SCSI, a thread per disk, hot-plug
      (unmounted when pulled out); read-only unless `usbdisk=rw`
- [x] Windows' file systems, read-only: NTFS (attribute lists, B-tree
      folders, LZNT1 compression, sparse files) and exFAT
- [ ] USB disks that only speak UAS (most also speak bulk-only), and disks
      with 4 KiB logical sectors whose partition tables count in them
- [ ] NTFS files Windows compressed with CompactOS (WOF: XPRESS/LZX) and
      OneDrive online-only files: reading them reports "unsupported"
- [ ] DMA isolation with the IOMMU (Intel VT-d): each device with a
      driver reaches only the memory its driver gave it, devices without
      a driver are blocked at the end of boot. Tested in QEMU (q35 with
      `intel-iommu`, a second `make test` run and four hw-matrix
      machines); not ticked until it has booted on the laptop (below)

## DMA isolation on the laptop: what to check

The IOMMU (PLAN.md S5) is new kernel code that changes what every device
may touch, written without the laptop. On the first boot of a v0.2 ISO:

1. **The boot screen** says, at step 72, `DMA isolation: on - N IOMMU
   unit(s) translate; ...` (N should be 1: the Comet Lake has two units,
   and the one that guards only the Intel graphics is left off on
   purpose), then `IOMMU ... guards only the graphics: left off`. At step
   98: `DMA isolation: N device(s) with a driver reach only their own
   memory; M without one blocked`.
2. **Everything still works**: the screen, the USB keyboard and mouse
   (xHCI), the NVMe disk (`mount`, open a file), Wi-Fi (`wifi scan`),
   sound (Sound app), the wired port if a cable is in.
3. **No blocked DMA**: `log problems` shows no `IOMMU blocked a DMA`
   line and no `timed out`. If one appears, write down the whole line:
   it names the device (bus:device.function and class), the address and
   the reason.
4. `lspci` lists the devices; the NVIDIA GPU and the Intel graphics keep
   working as before (the firmware's framebuffer); they are display
   devices and are left reaching all memory (debt K64).

**If it breaks booting** (hangs at step 72 or 98, or a device stops
working): in the Limine menu choose **Kovalen (DMA isolation off)**, which
boots with `iommu=off` and leaves the IOMMU exactly as the firmware left
it. To try the middle way, press E on the first entry and add a line
`cmdline: iommu=lax` (drivers keep private memory, nothing is blocked at
the end of boot). Report which of the three boots.

## Wi-Fi (the Legion's Intel AX201)

Written for one card without having it: QEMU can't emulate an Intel
Wi-Fi card. Each layer was tested as far as QEMU allows. The owner's
test guide is WIFI_TESTING.md.

**Done and tested in QEMU** (KTESTs, `make test`)
- [x] Firmware from linux-firmware, never committed:
      `tools/fetch_firmware.sh` with pinned SHA-256, Intel's licence on
      the ISO, an ISO that builds with or without it
- [x] The firmware file parser (TLVs, sections, capabilities, command
      versions), run on the real files and on damaged and truncated ones
- [x] Choosing the file from the card's CSR_HW_REV / CSR_HW_RF_ID
- [x] The layouts the card reads: TFDs, byte-count tables, RX buffer
      walks, the scan request
- [x] Giving up in time on a card that doesn't answer or doesn't say
      ALIVE, with every DMA page freed
- [x] The station: beacons and the scan list, open authentication and
      association, 802.11 to and from Ethernet (LLC/SNAP), deauthentication
      and reconnecting, against a simulated access point (scan, WPA2
      connection, DHCP, ping)
- [x] WPA2-Personal: PBKDF2, the PRF, the 4-way handshake and group key,
      AES key wrap and CCMP, against the standards' test vectors
- [x] SYS_NET Wi-Fi operations 32-40 (status, scan, results, connect,
      disconnect, forget, known, enable, log). Only root or the person
      logged in may change anything. The password is never logged.
      Saved networks keep the derived key in a root-only file in
      `/config` and connect at boot
- [x] `wifi` (scan / connect / disconnect / status / log save), the
      network flyout (bars, lock, password, Connect / Disconnect / Forget,
      connecting and failed states, bars on the panel), Settings > Network
      (on/off, saved networks); the fuzzer only makes the read-only
      operations

**Working on the Legion** (v0.2 boot, December 2026)
- [x] PCI, waking the card, the CNVi / RF ids, behind the IOMMU
- [x] Gen2 context-info firmware loading, paging, the ALIVE notification
- [x] Command, TX and RX queues on the card, polled (no MSI/MSI-X yet)
- [x] INIT, NVM (MAC address, bands, antennas), regulatory
- [x] Active scans on 2.4 and 5 GHz (24 networks found)
- [x] Joining a WPA2-Personal access point and connecting (after the
      LINK_CONFIG order fix, K86); a forged message 1 mid-handshake no
      longer stalls it (K35)

**Still to do on the hardware**
- [x] Restarting the firmware after it crashes (at most 3 times in 5
      minutes, then off until switched off and on; tested without the
      card, to confirm on the Legion; K86)

**Missing**
- [ ] WPA3 (SAE), enterprise (802.1X), WEP: reported as not supported
- [ ] Interrupts (MSI / MSI-X); the driver polls
- [ ] 802.11n/ac/ax rates and aggregation (fixed 12 Mbit/s OFDM today),
      encryption by the card (CCMP is done by the CPU)
- [ ] Power saving, roaming between access points, 6 GHz, other cards

## v0.2 - Foundations and security ✅ (December 2026; order and exit check in PLAN.md)

**Storage, USB and parser audit (v0.2 item 1 for `src/fs`, `src/block`, the
drivers, input, lib, boot, shell; S6's file-system and USB part)**
- [x] Read the storage and USB code for bugs. Fixed: an NTFS division by
      zero and an out-of-bounds read; overflow in the NTFS and USB size
      checks; exFAT/NTFS mounts not marking their device in use; an exFAT
      chain loop that hung; endpoint 0 accepted as a data endpoint; a HID
      descriptor that hung the USB thread; unsafe names ("..", "a/b") from
      NTFS and exFAT; hot-unplug races in the shell and in mounting by name.
      Defence in depth: the NVMe and USB drivers refuse writes to a
      read-only disk themselves
- [x] Host-side fuzzing (`tools/fuzz/storage`, `make fuzz`): FAT, exFAT, NTFS,
      MBR/GPT, USB descriptors with SCSI replies, HID, ELF; a few seconds
      of each in `make test`
- [x] K12 decided: the shell and the session manager move to user space in
      v0.3 (PLAN.md)
- [x] The files listed in K22 read line by line (K22 closed): fixes in
      the command line (a cut word could become `nvme=rw`), ACPI (every
      length bounded, fuzzer `acpi`), NVMe, PS/2, input, the line editor
      (fuzzer `line_edit`), rename through a bind, the private ramfs root,
      the RAM disk and HD Audio; the shell's `kill`, `shutdown`, `reboot`
      and `logout` follow the foreground rule and can't end the security
      service (threat 3). K16-K21, K70-K71 recorded
- [x] Polled PCI devices keep their interrupt line off (K66); an AHCI port
      that won't stop keeps its DMA memory instead of freeing it (K67)

**Security (S3, S4, S10)**
- [x] **Execution control** (S3): a program starts only from the boot
      image's `/bin` or from a place root allowed (`security allow`, a
      USB stick only with `--removable`), checked on the open file the
      program is read from, tied to the disk it was on; in an allowed
      place the file must be root's and writable by nobody else. Refusals
      ("programs may not run from this place") are logged at a bounded
      rate. `security check`, `security disallow`; KTESTs, `sectest`
- [x] **The security service** (S4): `securityk`, started by the kernel
      at boot and marked protected - no program, root's included, can
      end it; the only writer of `Kovalen/System` (accounts, execution
      policy, `security.log`, rotated at 256 KiB); restarted after a
      crash, given up after three in a minute (the kernel then writes
      the store itself). The security log in memory and on disk
      (`security log`), with lines programs may add but not forge
- [x] The store guard in the VFS (K50): writing, creating, deleting,
      renaming or changing the rights of anything in the store is refused
      for every program but the service, root's included
- [x] **Passwords** (S10): root's built-in password must be replaced at
      the first login (the login screen asks twice; the console too);
      wrong passwords make the name wait 1, 2, 4, 8, 16, then 30 s,
      enforced by the kernel for every way in; the login screen counts
      down "Try again in 8 s"
- [x] Recovery boot options: `reset-root-password`, `execpolicy=off`,
      `securityk=off`
- [x] The desktop's lock screen counts down the wait too, from
      `LOGIN_WAIT` (K57)
- [x] A test of a service that hangs or crashes (K58): securityk's test
      modes `--test-stall` and `--test-crash`, run by the keeper's own loop;
      checks the 5 s deadline, the stop, the kernel writing in its place,
      the restarts and giving up after three failures in a minute

**The clock (K46)**
- [x] Time is read from a counter, not counted in interrupts: the
      invariant TSC (rate stated by CPUID or the hypervisor and checked,
      or measured with bracketed readings and a median, robust under QEMU
      without KVM; each CPU's TSC compared with the boot CPU's at start-up,
      a CPU that can't be compared moves the clock to a shared counter),
      else the HPET, else the ACPI PM timer, else counted ticks. Never
      backwards on any CPU; every CPU's tick may wake sleepers. The boot
      log says what was chosen; `clock=tsc|hpet|pm|ticks` forces one
- [x] KTESTs: the counters agree, time passes with interrupts off, the
      clock keeps pace with the RTC while every CPU holds interrupts off
      (a tick count showed 705 ms of 4000 there), calibration under
      noise, switching counters without a jump. `rtc_gives_a_plausible_date`
      stays green with `TEST_SMP=4`, plain and behind the IOMMU
- [ ] On the Legion: check the boot log says "Clock: the TSC", 2496 MHz
      from the CPU's crystal, every processor "in step" (K82)

**Network security (S6)**
Someone on the same network is the first threat in PLAN section 5. Done
and tested (KTESTs, `nettest`, host fuzzers - `make test`):
- [x] A default-deny firewall for incoming traffic: on from the first
      boot, nothing allowed in until root allows a port; replies to our
      own traffic, loopback and DHCP always pass; silent drops (no reset,
      no "port unreachable"); pings answered only if root says so. The
      `firewall` program, a Firewall card in Settings > Network, and
      `httpd` / `nc` say when the firewall blocks the port they listen on.
      Rules kept in `/home/root/Settings/firewall.conf`, written
      atomically
- [x] Limits on every table a stranger can fill: UDP queues (bytes and
      datagrams), sockets per account, half-open TCP connections (oldest
      dropped, across listeners), resets and out-of-window ACKs per second,
      orphaned zero-window connections, ping answers, ARP warnings
- [x] Spoofing checks: no packets "from" our own, broadcast or loopback
      addresses; ARP claims to our address refused and a changed gateway
      MAC logged; DHCP answers sanity-checked, ACK/NAK only from the
      chosen server
- [x] Wi-Fi: no key reinstallation (KRACK, pairwise and group), message 1
      never touches the keys in use, group-addressed EAPOL and A-MSDU
      frames dropped, and a network with a saved password is never joined
      open (an "evil twin")
- [x] Host fuzzers (`tools/fuzz/net`, gcc's AddressSanitizer and
      UndefinedBehaviorSanitizer, our own coverage-guided driver):
      Ethernet, ARP, IPv4 with fragments, ICMP, UDP, TCP segment sequences
      with socket calls, DHCP, DNS, 802.11 beacons, EAPOL and CCMP,
      firewall.conf. `make fuzz-net` runs each for minutes

Open (PLAN debt K30-K38): ARP and DHCP can't be authenticated on a LAN,
no protected management frames (deauthentication attacks), no SYN
cookies, the Wi-Fi state machine isn't host-fuzzed yet.

## v0.3 - Foundation ✅ (December 2026; order and exit check in PLAN.md)

**Pipes, signals and thread-safe printf (K2, K3, K43)**
- [x] Pipes (`SYS_PIPE`): two handles, a 64 KiB buffer, atomic writes up
      to 4096 bytes, the end of the stream, -EPIPE and SIGPIPE,
      non-blocking ends, `SYS_HANDLE_WAIT`; a program starts another
      with pipe ends as its standard input and output (`spawn_with`)
- [x] Signals (`SYS_SIGNAL`): handlers that run between any two
      instructions and return with every register and the FPU state as
      they were; masks; -EINTR or a restart for an interrupted wait;
      SIGCHLD; SIGKILL that can't be caught
- [x] Polite stops: Task Manager's End and `process_end` send SIGTERM and
      kill 5 s later only if the program is still there; Ctrl+C in a
      shell sends SIGINT (the third press kills)
- [x] `printf` from several threads never mixes lines; a signal handler
      may print
- [ ] The shell's `a | b` (with the user-space shell, K97); exceptions
      as signals and an alternate signal stack (K95, K96)

**Memory on demand (K5) and futexes across programs (K42)**
- [x] Program memory is given at first touch, zeroed; mappings are
      promised RAM when made and refused if the machine could not keep
      every promise; a program that still finds no RAM at a first touch is
      ended alone, with a log line (`EXIT_OUT_OF_MEMORY`)
- [x] A page fault the kernel takes with a spinlock held or preemption
      off is refused (the copy fails with -EFAULT); the futex code reads
      its word without sleeping and retries
- [x] `SYS_MEMORY` (78): anonymous and file mappings (read-only, private
      copy-on-write, shared-writable), a hint or a fixed address, partial
      unmap, protection changes, sync, "don't need" - what musl's mmap,
      munmap, mprotect, msync and madvise need. User library:
      `memory_map_ex`, `memory_unmap_range`, `memory_protect`,
      `memory_sync`, `memory_advise`; malloc gives back its spare
      arena's pages
- [x] One bounded page cache per file, shared by every mapping and by
      `read`/`write`; shared pages written back on sync, unmap, close and
      `vfs_sync_all` through the file system's ordinary write path (so
      never to a read-only volume); clean pages evicted under pressure
- [x] A futex in shared memory or a shared file mapping is the same
      futex in every program that maps it
- [x] KTESTs (`src/proc/memory_test.c`), `maptest`, `syscalltest` cases,
      a `fuzz` entry

Open (PLAN debt K90-K94): program images are not mapped from the page
cache, files have a cache only while in use, no executable mappings,
`MEMORY_NONE` memory is still reachable through system calls, no page
cache figures in the Task Manager.

**Verified boot (S9; the stick also goes into Windows)**
- [x] UEFI Secure Boot through Debian's Microsoft-signed shim 16.1
      (downloaded at build time, every file checked against a pinned
      SHA-256), then Limine signed with the owner's own key (MOK, enrolled
      once at MokManager's blue screen), with an SBAT section added
- [x] Limine checks every file by its BLAKE2B hash in `limine.conf`, and
      the config's own hash is built into Limine (`limine enroll-config`,
      before signing). The kernel checks every file again against
      `/boot/limine/hashes.b2` and leaves out any that doesn't match
- [x] Signing reads `KOVALEN_SIGNING_KEY`/`KOVALEN_SIGNING_CERT` (or
      `keys/`, git-ignored; `tools/secureboot/make_signing_key.sh`).
      Without them the same stick is built unsigned, and make says so
- [x] The kernel logs Secure Boot's state (read only, one UEFI
      GetVariable call behind a crash guard; `efivars=off` skips it) and
      whether the boot was verified. The System Monitor's Summary,
      Diagnostics and report show it (`HWINFO_SYSTEM` version 2; version 1
      callers get version 1)
- [x] `make test-secureboot` (also in `make test`, skipped if its tools are
      missing): OVMF with Secure Boot and Microsoft's keys. A signed stick
      boots verified; a changed kernel, program or config and an unsigned
      Limine are refused
- [x] Owner's guide for Windows and the Legion: `docs/SECURE_BOOT.md`
- [x] Checked on the Legion: the GPT stick boots with Secure Boot on
      (Helium-441)
- [ ] Limine's editor for entries this big (K132); revocation story,
      measured boot, signed programs (K130, K133, K134)

**System Monitor (owner's request; `sysmon`, SYS_HWINFO 81)**
- [x] `SYS_HWINFO`: read-only sensors and inventory. Processor registers
      read only when CPUID (and family/model) says they exist, through a
      fault-safe `rdmsr` (an exception-table entry: a #GP becomes an error,
      never a crash); per-CPU registers read by each CPU in its own timer
      tick, no IPIs, at most at the refresh rate asked. SMBIOS (bounded
      parser, host fuzzer `smbios`), ACPI table list, PCI, USB, NVMe
      Identify + SMART/Health (log 0x02) + Error Information (log 0x01)
      only, interrupt counts, the kernel log (root). Serials, UUIDs and
      the log are root only. Nothing is ever written to an MSR, the EC,
      SMBus, PCI configuration space or a device
- [x] The app: a sampler thread publishes finished snapshots (three
      buffers), the window only draws. Sensors (tree by device, current /
      min / max / average / expected range with its source / status,
      sparklines, a 10-minute graph per sensor, an amber margin to set),
      Summary (identity, kernel, the verdict Healthy / Attention / Problem
      with reasons), Devices (searchable inventory with details),
      Diagnostics (every check, and "cannot be checked yet" for fans,
      battery, AC adapter, chipset), Events; refresh 250 ms - 5 s; Save
      (`~/Documents/sysmon-YYYYMMDD-HHMMSS.txt`), Copy, Reset
- [x] `sysmon --selftest` (162 checks) and `sysmon --report PATH`, both run
      by KTESTs; KTESTs for the register plans (Legion, VM, AMD, unknown
      model), the fault path, damaged SMBIOS tables and the masking
- [ ] On the Legion: temperatures against TjMax 100 °C, PL1 45 W / PL2 from
      the firmware, the NVMe's SMART, the AX201 in Devices
- [x] Battery, AC adapter, the firmware's thermal sensors (Thermal,
      Power and Firmware pages) after ACPICA; fans stay the firmware's
      and are not read (K105)
- [ ] Chipset temperature (K106); AMD sensors (K107)
- [x] The kernel watchdog (`src/drivers/sensors/watchdog.c`), read-only
      and log-only, one table of thresholds, one round a second on its own
      thread: throttle flag edges (IA32_THERM_STATUS / PACKAGE_THERM_STATUS
      live bits, log bits never cleared), corrected machine-check errors
      (MCA bank STATUS polled, VAL without UC, each reported once, counted
      per bank; no CMCI), soft lockups (sampled by each CPU's own tick: no
      switch for 20 s while one was due), hung threads (uninterruptible,
      no deadline, 120 s; idle waits left out by name), interrupt storms
      (over 100,000/s from `irq_stats_snapshot()`), NVMe critical-warning
      changes (every 60 s). Each finding: one "Watchdog:" log line, a
      count, an entry in a 64-event ring printed in crash reports and
      answered by `HWINFO_WATCHDOG`. Never panics. KTESTs: a storm of
      self-IPIs on a pool vector, a hung kernel thread, a soft lockup, the
      ring wrapping, the answers. Debt K125-K129
- [x] `HWINFO_INTERRUPTS` version 2: every source (legacy lines and the
      MSI / MSI-X vectors of the NVMe SSD, xHCI, HD Audio, ...) with name,
      kind, vector, CPU and count; programs asking with the version-1
      size still get version 1
- [x] The app: the watchdog's events among the Events (by time), a
      Diagnostics finding per kind (or "nothing noticed"), rates per
      message source in Sensors, "Kernel watchdog" and "Interrupts by
      source" in the report; self-test checks for both
- [ ] On the Legion: the "Watchdog:" lines of a normal day (throttling
      under load, no lockups or hung threads), the MSI sources' rates

**Frame pacing and the window list (K9)**
- [x] The desktop composes on a steady clock at the screen's refresh rate
      (from the monitor's EDID: `display_info.refresh_mhz`; 60 Hz when
      unknown; `[display] refresh_hz` overrides): at most one frame per
      refresh slot, at once when the screen was idle, precise absolute
      sleeps (`SYS_CLOCK`) to the slot start, no wake-ups at all when
      nothing changes
- [x] Frame callbacks (`WM_FRAME` / `WM_EV_FRAME`): "frame N reached the
      screen at T; the next is at T'", once per composed frame, only to
      windows that asked, never to a minimized, covered or locked one; a
      fast program is paced, a stalled one holds nobody up. SDK:
      `wm_window_animate`, `wm_window_request_frame`, `WM_EVENT_FRAME`
      (standalone programs get the same events from the library's own
      clock); Graphics Demo and Photos' zoom draw on them
- [x] Only damaged rectangles are repainted and copied, sent top to
      bottom; the kernel copies up to 32 rectangles as one downward sweep
      so a frame tears at most once (there is no vertical blank to sync
      to - K120)
- [x] Frame statistics: Super+F (or `desktop --stats`) shows frame time,
      copy time, wake-up lateness, pixels per frame, missed slots and
      callbacks a second; `WM_GET_STATS` gives them to programs
- [x] The window list: `WM_LIST_WINDOWS` (id, title, program, app name,
      icon, pid, user, state, workspace), `WM_WATCH_WINDOWS` change
      events, `WM_WINDOW_ACTION` activate / minimize / restore / polite
      close; same user or root only. The panel's open-apps list, the
      taskbar and Alt+Tab (now flat in the Pantheon layout) read the same
      list. SDK: `wm_list_windows`, `wm_watch_windows`,
      `wm_window_control`, `wm_window_id`
- [x] KTESTs (`src/proc/frames_test.c`: the EDID, the copy's order, a
      real desktop with `wmtest frames`, `list`, `perm-target` /
      `perm-other`, no kernel memory lost); `wmtest raw` checks pacing,
      callbacks and the list by hand
- [ ] The Task Manager's Switch to / polite End task on the window list
      (K121); workspaces (K122)

**A sound mixer (K8)**
- [x] Sound streams (`SYS_AUDIO` operations 6-14, handles of kernel
      object type 10): 16-bit or float samples, mono or stereo,
      8000-48000 Hz, a ring of 10-2000 ms; volume and mute per stream;
      pause, drain, flush with a fade; non-blocking writes or
      `AUDIO_WRITE_WAIT`, writable through `SYS_HANDLE_WAIT`; a 5 ms fade
      when a stream is closed or its program ends
- [x] The mixer (`src/drivers/audio/mixer.c`): every stream resampled to
      48 kHz with exact integer steps (no drift), stream x program x
      master volume, a saturating sum (never wrap-around); 15 ms ahead
      of the device, up to 60 ms after an underrun; underruns counted and
      played as silence, never old sound; a null output on the timer when
      there is no sound card
- [x] A clock per stream: frames played, when they were heard, the
      latency - for audio/video sync
- [x] `AUDIO_PLAY` and the other first operations keep working through a
      default stream per program; Music plays through a stream of its
      own; the desktop's sound popup has a slider and mute per program
- [x] KTESTs (`mixer_test.c`, `audio_test.c`), `audiotest`, `syscalltest`
      cases, a silent `fuzz` entry

Open (PLAN debt K115-K119): linear-interpolation resampling, per-program
volume not on the Settings page nor remembered, LPIB granularity, the
refill interrupt (MSI), 32 streams at most.

**Interrupts by message (MSI/MSI-X), interrupt remapping (K60) and the
IOMMU fault interrupt (K65)**
- [x] A pool of run-time vectors (64-239) with a handler and a context
      each, counted per vector; `irq_stats_snapshot()` lists every
      legacy line and vector with its name, kind, CPU and count (for the
      System Monitor; no system call). New vectors go to the
      least-loaded online processor
- [x] MSI and MSI-X (`src/drivers/pci_msi.c`): capabilities, the MSI-X
      table mapped uncached and programmed under the function mask with
      each entry masked while written, mask and unmask per vector. Every
      device PROVES its first interrupt (a harmless command, within
      100 ms) or goes back to polling or its interrupt line, with one log
      line; boot option `msi=off`
- [x] Drivers: NVMe (a vector per queue: admin and I/O), xHCI (event ring
      interrupter: the USB thread sleeps until there is something to do
      instead of waking every 2 ms), HD Audio (command answers), e1000e
      and RTL8168 (MSI, else the shared line as before). Every wait is
      still bounded, so a lost interrupt costs time, never a hang
- [x] Interrupt remapping on each translating VT-d unit: a table of
      source-checked entries (xAPIC or x2APIC format) switched on only
      after a device's test interrupt came through it; refused
      interrupts logged, never fatal; boot option `intremap=off`
- [x] The IOMMU's fault interrupt, with a 1 s safety look (and back to
      polling every 100 ms if faults turn up without it)
- [x] Tested in QEMU: KTESTs (`irq_vector_test.c`, `pci_msi_test.c`,
      `iommu_test.c`), the plain run, `make test-iommu` with
      `intel-iommu,intremap=on`, TEST_SMP=4, two hw-matrix machines
- [ ] On the Legion (see "Interrupts by message on the laptop" below)

Open (PLAN debt K110-K114): old-format interrupts pass on machines
whose PIC is not on LINT0, Wi-Fi (iwl) still polls, one vector per queue,
the sound stream position is polled, e1000e on MSI not MSI-X.

## After the Foundation (December 2026; details in PLAN.md)

**Boot hardening** ✅
- [x] A boot policy compiled into the kernel: `make release` builds a
      stick whose kernel, critical files and service files are checked
      against its hash list, and stops at the rescue console when one is
      changed or missing; development sticks only warn
- [x] Boot stages as named, timed log lines; boot time to the desktop
      measured; pauses only when a boot has problems
- [x] The rescue console: the kernel's console with root's password,
      offered when a critical service can't start
- [x] Ctrl+Alt+Del caught by the kernel; the lock screen and login on a
      secure surface no program can draw on
- [x] Fault-injection runs for the services and the boot

**Foundation 2: services out of the kernel** ✅
- [x] `initk` as process 1: service files, dependency order, restart
      limits, start deadlines, ordered shutdown, the `service` command
- [x] `netk` (DHCP, the WPA handshake), `accountk` (the account store),
      `diskk` (which volume is mounted where), `securityk`, `sessionk`,
      each a service under its own service account
- [x] Kernel hardening: a second audit of `src/`, CPU topology, program
      images mapped from the page cache, benchmarks, a sampling profiler,
      the kernel log kept across boots; exit check passed on the Legion
      (`bench`, `stress`, `memtest`, `selftest`)

**Recovery from the console** ✅
- [x] `recover` copies files off a computer that won't start (progress,
      cancel, free space, skip bad files, verify, resume); `image` copies
      a dying disk; `du`, `search`, `crashes`, `service log`, `config
      check/reset`, `memtest`, `selftest`, SMART in `hw disks`,
      BitLocker detected and named
- [x] Shell commands for the rest: `disk` (partitions), `date`, `lock`,
      `eject`, `hw`, `boot`, `nice`, `suspend`, `resume`, polite `kill`,
      `firewall`, `security`, `volume`, `startup`; help by category

**Stage F: storage** ✅
- [x] Symbolic and hard links (`SYS_LINK` 85), advisory file locks
      (`SYS_LOCK` 86)
- [x] ext4 read (also ext3, ext2) and written through its jbd2 journal,
      folder indexes kept, volumes grown and merged in Disks, `format
      --ext4`, `fsck` checks it
- [x] exFAT written, checked and repaired; FAT12 and FAT16 read and
      written
- [x] Encrypted homes (S8): AES-256-XTS (AES-NI when present) under a
      header with password key slots and a recovery key; ext4 inside;
      opened by the login, locked at logout; checked on the Legion
      (about 1.5 s to unlock)
- [x] The boot stick keeps its boot partitions read-only and offers the
      rest of its space to keep root's files across boots (K171, checked
      on the Legion)
- [x] Installing apps (K13): `install NAME.kapp` by root into the kept
      files, each app's folder hashed and checked by the kernel at every
      start of its program ("install it again" when changed),
      `uninstall`, `apps`, the Start menu, *Install* in Files; installed
      and run on the Legion (Helium-513)
- [x] Settings > Apps: the installed apps, and *Uninstall* (root's
      password through sudo, data kept unless asked)

**Apps** ✅
- [x] Kondensar: zip, tar and gzip archives - a library, `/bin/kondensar`
      and a window app, with Extract and Compress in Files
- [x] Search, grown up: a saved index in the person's home, refreshed
      in the background (every 6 hours by default), settings, Ctrl+Space
      from anywhere, a tray icon with a menu, resizable columns
- [x] Notepad matured; the Task Manager shows kernel threads and startup
      impact; shutdown and restart say so on screen

**The laptop's power (step K)** ✅
- [x] ACPICA 20260930 runs the firmware's AML (vendored unchanged); an
      embedded-controller driver; `acpi` (tree, read-only `eval`,
      `events`, `devices`, output into a file); `acpi=noaml`
- [x] The kernel's power service: battery charge, time left, wear and
      cycles; warnings at 10 % and 5 %, a clean shutdown at 2 %; the
      charger; the lid (shuts down, or "Do nothing"); the power button's
      dialog. A tray icon and flyout, Settings > Power, `battery`.
      Checked on the Legion (Helium-479)
- [x] The firmware's thermal sensors (`sensors`, System Monitor's
      Thermal, Power and Firmware pages); the backlight's levels read
- [x] The real backlight (K198): the slider sets the Intel GPU's PWM
      duty, else the display's `_BCM`, else dims in software; `acpi
      backlight` says which. Checked on the Legion (helium-637, hybrid
      mode: the Intel PWM). Left: dGPU-only mode, restoring the level at
      log-off
- [x] MWAIT idle states from `_CST`, Speed Shift (HWP) and the
      energy-performance hint - only the three registers the owner
      approved are ever written - power profiles (Power saver, Balanced,
      Performance; Power saver on battery), `power`
- [x] Tickless idle: idle processors stop their 1 ms tick (in QEMU from
      about 1000 timer interrupts a second to 5-140); `nohz=off`
- [ ] On the Legion: the idle numbers (`power`, the battery's rate),
      the low-battery warnings

**Files on the desktop, drag and drop** ✅ (owner's request, December 2026)
- [x] `~/Desktop` (made when missing) shown as icons on the wallpaper:
      a grid from the top left, Files' pictures, select / Ctrl / Shift /
      rubber band, open with a double-click or Enter, F2 renames in
      place, Delete to the Trash, Cut / Copy / Paste, Properties; New
      folder and New text file on the wallpaper's menu ("New folder (2)"
      as Windows names them); the folder followed with one stat every 2 s
- [x] Files' core (paths, listings, copy / move / delete, the Trash, the
      drop rules) moved into the shared library (`user/fileops`), so the
      desktop uses the same code
- [x] Drag and drop owned by the window manager (protocol.h, requests
      17-20, events 119-124): only paths, only from a press the person
      made in the source's window, checked limits and paths, seen only by
      the same user's (or root's) windows, each target a read-only copy;
      the target answers copy / move / no and does the work itself. Files
      drags its selection and takes drops on the list, a folder row or a
      place; the desktop drags its icons and takes drops on the wallpaper
      (~/Desktop) and folder icons. Same drive moves, another copies, Ctrl
      copies, Shift moves; a folder never into itself; Esc cancels
- [x] Tests: `desktop --selftest`, `files --selftest` (drops, names), and
      `src/proc/desktop_dnd_test.c` (real drags with the test's pointer,
      the protocol broken by hand)
- [ ] Saved icon places, more than one screen of icons, a job queue for
      copies, formats other than files (K260-K264)

## Next: the platform (order agreed with the owner, December 2026)

1. [x] **Fonts as files**: the 14 pre-rendered fonts left the programs
       for one checked file, `/res/fonts/fonts.kfp`, mapped from the page
       cache and shared by every program; text pixel-identical; 4.5 MB
       less in the programs, the ISO 3.8 MB smaller; two small fonts stay
       built in for the login and secure screens (debt K216-K219)
2. [x] **musl**: a full C library with musl's interface kept exactly;
       its Linux system calls become Kovalen's inside the library, never
       in the kernel. Threads, clocks, `mmap`, files and sockets real;
       signals, timers, epoll/eventfd/timerfd/signalfd, `/dev/null`,
       `/dev/zero`, `shm_open`; libc-test 113 of 131 (the rest listed with
       reasons); Lua 5.4.7 built unchanged; benchmarks, a host fuzzer
       (docs/MUSL.md; debts K229-K249)
3. [ ] **The gardening pass** - NOW (owner, 14 December 2026; PLAN.md
       "The gardening pass (G1-G12)"): the whole source tree read folder
       by folder; bugs, unchecked errors, slow paths and unfinished
       features fixed, each with a test; what is left written down as
       debt. The foundation everything later builds on
   [ ] **The toolkit, Kovalen UI** - after the gardening pass (docs/TOOLKIT.md, PLAN.md
       TK0-TK10; TK0 done, TK1 next; before Rust, by the owner's choice): one
       toolkit for every app, declarative, with a plain C interface that
       Lua, Rust and later C# (through NativeAOT) use; the look in one
       theme; the system owns Open/Save and password fields; keyboard,
       scaling and accessibility from the start; today's look kept (the
       reference: Task Manager, Paint, System Monitor, Disks, Files,
       Notepad, Music, Calculator, Calendar, Photos, Settings, Search;
       conflicts decided with the owner); every
       control restylable by app developers; the apps moved over one
       by one, then a frozen API 1.0 and the SDK
4. [x] **Rust programs**, cross-compiled on a PC: Rust's stock musl
       standard library linked against Kovalen's musl (Rust step 1,
       December 2026: docs/RUST.md; `tools/kovalen-rustc`,
       `tools/kovalen-cargo`; threads, locks, files, time, processes and
       sockets checked in QEMU; the Legion check is open)
5. [ ] **`wordcraft-cli`**: the first real Rust program (.docx to PDF,
       PNG and text)
6. [ ] **WordCraft's desktop app**: a Kovalen back end for winit, egui
       drawn on the processor
       (a ported app with its own interface: allowed, but not a system
       toolkit; TOOLKIT.md section 10)
7. [ ] The shell as a user program: later
8. [ ] **A Kovalen IDE**: a development app for building Kovalen apps
       (designer, editor, build, packaging), on top of the toolkit's
       catalogue, layout files and preview (TOOLKIT.md section 6c)
       **Languages (owner, 22 December 2026):** C and Lua first (TinyCC
       and the Lua runner already run on Kovalen), then **C#** and
       **Rust** written, built and run in the IDE. So the IDE is
       language-neutral: every language reaches kui through its binding
       over the one C interface and uses the same layout files and
       catalogue; a language is a part of the IDE with one contract
       (edit, check, build, run, debug). Building on Kovalen itself
       needs each compiler there: Rust needs rustc and LLVM ported after
       Rust's standard library runs; C# needs the .NET compilers, which
       themselves run on a JIT (writable and executable memory, refused
       by W^X), so they would come as ahead-of-time compiled programs or
       the C# build would run on a PC at first. Each is its own step,
       decided with the owner

**Groundwork for video playback** (target: 1080p, decoded on the
processor), laid during the musl port:
- [x] AVX/AVX2 in programs: the kernel turns on XSAVE and saves each
      thread's full state (832 bytes on the Legion), checks it in signal
      frames, and falls back to SSE only (`noxsave`); checked on the
      Legion with Helium-513 (`hw`: SSE, AVX, AVX2, xsaveopt)
- [x] Threads and clocks in musl, shared memory by name (`/dev/shm`)
- [x] Kovalen's windows, drawing and sound for musl programs: `wm`, `gfx`,
      `look` and the sound and settings parts of `user/lib` built a second
      time against musl (`libkovalen-musl.a`, docs/MUSL.md section 3.1);
      `muslwindow` shows it, and is tested on a real desktop
- [x] A shared-memory frame path in the window protocol: whole frames
      (`WM_FLAG_FLIP`), two frames in the window's shared buffer, the
      program draws into the one not shown and flips, with no copy in the
      program; frame callbacks say when a frame was shown and when the
      next one is due; full screen for a window (`WM_FULLSCREEN`).
      `muslframes` measures it (QEMU without KVM: 43-70 frames/s at
      1264x734; the Legion's 1080p numbers still to take)
- [x] An audio clock: `audio_stream_position` gives the frames heard at a
      monotonic time, with pause, flush for a seek and the latency
      (`src/abi/audio.h`, "A/V SYNC"); within about 2.5 ms of the
      monotonic clock under QEMU
- YUV to RGB conversion and scaling: done by FFmpeg's libswscale in the
  player, straight into the window's frame; nothing to write in
  `user/gfx`
- [x] Then dav1d, the Opus/Vorbis/FLAC decoders and FFmpeg's libavcodec:
      FFmpeg 9.1's libavformat, libavcodec, libswscale, libswresample and
      libavutil and dav1d 1.5.5, built unchanged with musl as static
      libraries (LGPL only, x86 SIMD up to AVX2/AVX-512, frame and slice
      threads), with the containers and codecs of films and series;
      `avtest` decodes 32 clips in Kovalen exactly as the same versions do
      on the build machine, survives damaged files, and measures 1080p
      speed (`avtest --bench`, for the Legion) (docs/MUSL.md section 8.5)
- [x] A media player on them: the Video Player (`video`), a musl window
      program on FFmpeg - a reader and two decoding threads, the picture
      kept in step with the sound, scaled by libswscale straight into the
      window; text subtitles and `.srt` files; seeking, full screen, a
      bar that hides itself; Files opens videos in it (docs/MUSL.md
      section 3.1). Everything is decoded on the processor: hardware
      decoding needs a GPU driver, far off
- [x] Apps outside the system: the Video Player moved to its own
      repository, Kovalen-apps (a folder per app, each a `.kapp`), built
      against Kovalen's app SDK (`make app-sdk`, docs/APPS-SDK.md) and
      tested on Kovalen's kernel from there (`make test-video`); fixing
      an app needs no new Kovalen image (K344)
- [x] The app interface v1 (a numbered ABI, `requires` in app.conf, newer
      apps refused) and app self-tests (`selftest =` in app.conf, run
      installed by Kovalen's app test, K350)
- [x] Kovalen-apps grew: the Tiny C Compiler (`tcc.kapp`; it left Kovalen's
      own build, K353) and ten original games - Snake, Space Invaders,
      Tetris, Breakout, Kovi's Quest, Chomp, Lights Out, 2048, Tank Fort,
      Paddle Rally - all played on the Legion

**Safe saving** (from an outside review of Kondensar; its fixes are in;
details in PLAN.md "Safe saving"):
- [ ] Replace a file in one step in the kernel (`file_replace`): FAT and
      exFAT switch the name to the new data in one sector write; crash
      tests; then every saver uses it
- [x] Data on the disk before the name changes: Kondensar, Paint, Photos,
      securityk and the time zone sync the new file before renaming, and
      every saver syncs the new name before deleting the old file (FAT
      frees clusters before the directory changes); power-cut KTESTs on
      FAT32 and exFAT (`safe_save_*`, src/proc/safe_save_test.c)
- [ ] Simulated out-of-memory in the host tests: every allocation made to
      fail in turn, each must end in a clean error with nothing leaked
- [ ] Files shows leftovers of interrupted writes with a *Delete* button;
      fuzzing of the name rules and of archive creation

**Later: apps from strangers** (after TLS, the toolkit and per-app
rights; PLAN.md "Apps from strangers"):
- [ ] Signed apps: the owner's offline Kovalen root key (on a hardware
      key) signs an intermediate key, which signs short-lived developer
      certificates; developers sign their `.kapp`, the store
      counter-signs and time-stamps it; the system checks the chain, the
      time and an expiring revocation list before installing; updates
      follow The Update Framework (no rollback, no frozen catalogue)
- [ ] Per-app rights (network, sound, files outside the app's data)
- [ ] The App Store: Library grid, app pages, Downloads with progress
      and a queue, updates; the owner's web page for developer sign-up,
      submissions and the catalogue

## Interrupts by message on the laptop: what to check

On the first boot of an ISO with this work (`log` or the boot screen):

1. `IOMMU dmarN: interrupt remapping table ready (256 entries, xAPIC
   ids, old-format interrupts blocked)` for the unit that translates
   (`x2APIC ids` if the firmware started the processors in x2APIC mode;
   `old-format interrupts passed` is debt K110), then `IOMMU faults:
   reported by interrupt (vector N, processor M)`. A line `IOMMU dmarN:
   no interrupt remapping - ...` says why not; the rest still works.
2. `Interrupt remapping: on - xHCI 00:14.0's test interrupt came through
   IOMMU dmarN` (the first device that proves an interrupt; it may be
   another one).
3. Per device: `USB controller (xHCI ...) ... interrupts by MSI-X ...,
   through interrupt remapping`; `nvme0: interrupts by MSI-X, 2 vectors
   ...`; `Sound: ... answers by MSI ...` (for the controller that plays);
   under the Realtek network line `Interrupts by MSI, ...`.
4. No `no interrupts (...)`, `no message interrupts`, `IOMMU blocked an
   interrupt` or `Interrupt remapping: off` warning. If one appears,
   write down the whole line: it says which device and why.
5. Everything still works: USB keyboard and mouse (typing feels the
   same), the NVMe disk, sound, Wi-Fi, the wired port.

**If the boot hangs or a device stops working**: press E on the first
Limine entry and add `cmdline: intremap=off` (remapping off, messages
still used); if that is not enough, `cmdline: msi=off` (every driver polls
or uses its interrupt line exactly as before). Report which one helped.
