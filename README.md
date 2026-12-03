# LearnOS

A tiny 64-bit operating system kernel, written in C (plus a little assembly)
**for learning**. Every file is heavily commented to explain not just *what*
the code does, but *why*.

It only targets one machine: a virtual PC (VMware or QEMU). No real hardware
support, no 30 million lines of drivers - just the basics, so you can
understand all of it.

![LearnOS running](screenshot.png)

## What it can do

- Boots on both BIOS and UEFI (using the [Limine](https://github.com/limine-bootloader/limine) bootloader)
- Draws text on the screen pixel by pixel (its own font renderer)
- Logs everything to the serial port (great for debugging)
- Sets up the CPU's GDT and IDT tables
- Handles CPU exceptions (e.g. divide by zero) with a register dump
- Drivers: PIT timer (100 Hz) and PS/2 keyboard
- A little shell: `help`, `clear`, `echo`, `info`, `mem`, `uptime`, `sleep`, `crash`, `reboot`

## Reading order

Read the files in the order the computer runs them:

| # | File | What you learn |
|---|------|----------------|
| 1 | `limine.conf`, `linker.ld` | How the bootloader finds the kernel, and where it goes in memory |
| 2 | `src/kernel.c` | **Start here.** Asking the bootloader for things; the boot sequence |
| 3 | `src/io.h`, `src/serial.c` | Talking to hardware through I/O ports |
| 4 | `src/screen.c`, `src/font.c` | What a framebuffer is; drawing letters from pixels |
| 5 | `src/kprintf.c` | Writing printf without a C library |
| 6 | `src/gdt.c` | CPU segments (and a real bug story in the comments!) |
| 7 | `src/idt.c`, `src/interrupts.asm` | **The hardest part:** how interrupts work |
| 8 | `src/pic.c` | How devices signal the CPU |
| 9 | `src/timer.c` | Your first driver: counting time |
| 10 | `src/keyboard.c` | A real driver: scancodes, Shift, a ring buffer |
| 11 | `src/shell.c` | Putting it together. **Add your own commands here!** |

`src/string.c` (memcpy, strlen, ...) and `src/limine.h` (the official
bootloader header) are support files.

## Run it in VMware Workstation (Windows)

You only need the file `learnos.iso`.

1. **File → New Virtual Machine… → Typical**.
2. Choose **Installer disc image file (iso)** and select `learnos.iso`.
   VMware will say it can't detect the operating system - that's expected.
3. Guest operating system: **Other**, version **Other 64-bit**.
4. Name it `LearnOS`. The disk size doesn't matter (we never use it); the
   default is fine.
5. Click **Customize Hardware…**:
   - Memory: 256 MB is plenty.
   - **Add… → Serial Port → Use output file**, e.g.
     `C:\Users\<you>\Documents\learnos-serial.txt`.
     The kernel writes its log there, so you can read it even after a crash.
6. Finish, then **Power on**.
7. Click inside the VM window to type. Press **Ctrl+Alt** to get your mouse back.

BIOS or UEFI firmware both work (*VM Settings → Options → Advanced*). If you
choose UEFI, keep **Secure Boot off**: the bootloader isn't signed by Microsoft.

When you change the code, rebuild the ISO and just restart the VM. VMware
reads the ISO again on every boot.

## Build it yourself (on Windows, using WSL)

The build uses Linux tools. On Windows 10 the easiest way is **WSL**
(Windows Subsystem for Linux):

1. Open PowerShell **as administrator** and run `wsl --install`, then reboot.
   This installs Ubuntu.
2. In the Ubuntu window, install the tools:

   ```bash
   sudo apt update && sudo apt install -y build-essential nasm xorriso git
   ```

3. Go into the project folder and build:

   ```bash
   make
   ```

   The first build downloads the Limine bootloader automatically.
4. This creates `learnos.iso`. Your Windows drives are under `/mnt/`, e.g.
   `/mnt/c/Users/<you>/`, so you can keep the project there and point VMware
   at the ISO directly.

Other commands: `make clean` deletes build output, and `make run` starts it
in QEMU (`sudo apt install qemu-system-x86`) - handy for quick tests.

## Ideas for what to do next

Roughly from easiest to hardest:

1. **Add a shell command** - e.g. `color`, `calc 2+3`, or a `time` command
   that reads the real-time clock chip (CMOS, ports 0x70/0x71).
2. **Arrow keys and command history** - handle the 0xE0 scancodes that
   `keyboard.c` currently ignores.
3. **A physical memory manager** - keep track of which 4 KiB pages of the
   "usable" RAM (see `mem`) are free, and write `alloc_page()` / `free_page()`.
4. **A heap** - `kmalloc()` / `kfree()` built on top of that.
5. **Multitasking** - use the timer interrupt to switch between two tasks,
   each with its own stack. This is the big "aha!" moment of OS development.
6. **User mode** - run code in ring 3, so a bug in a program can't crash the
   kernel (needs a TSS, user segments and system calls).

The [OSDev Wiki](https://wiki.osdev.org) explains all of these in depth.

## Credits

- Bootloader: [Limine](https://github.com/limine-bootloader/limine) (BSD license); `src/limine.h` is 0BSD.
- Font: public domain 8x8 VGA font by Daniel Hepper ([font8x8](https://github.com/dhepper/font8x8)).
