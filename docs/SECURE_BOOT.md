# Secure Boot and verified boot

Kovalen can check that nothing on its boot stick was changed, for example
by malware on the Windows side of the laptop. This page explains how that
works, and then, step by step, how to turn it on for the Lenovo Legion 5.

You don't have to use it. With Secure Boot off, Kovalen boots exactly as
before, and it still checks every file's fingerprint.

## How it works, in plain words

Starting Kovalen happens in steps. Each step checks the next one before
running it:

1. **The laptop's firmware** (what F2 opens) runs only programs signed by
   a company it trusts, which is Microsoft on every normal PC. That is what
   "Secure Boot" means.
2. **shim** is a small program that Microsoft signed, for Linux
   distributions. Kovalen uses Debian's copy, which the build downloads and
   checks. shim runs only programs signed by Microsoft, by Debian, or by a
   key **you** added to it once (your "MOK", Machine Owner Key).
3. **Limine** is Kovalen's boot loader, signed with your key. The
   fingerprint of its settings file (`limine.conf`) is built into Limine.
   That file lists the fingerprint (a BLAKE2B hash) of the kernel and of
   every other file Limine loads. If a single byte of any of them differs,
   Limine stops.
4. **The kernel** checks every file once more against its own list, and
   writes what it found in the log and the System Monitor.

So with Secure Boot on, changing any file on the stick (the kernel, a
program, the settings, or Limine itself) means the laptop refuses to boot
it, and shows a message saying so. With Secure Boot off, steps 3 and 4
still happen. But someone who changed Limine itself, or Limine together
with its settings, would not be noticed. So "off" means "checked, but
not sealed".

### What runs where

| File on the stick | What it is | Signed by |
|---|---|---|
| `EFI/BOOT/BOOTX64.EFI` | shim 16.1 from Debian package `shim-signed` 1.51+16.1-2 | Microsoft |
| `EFI/BOOT/mmx64.efi` | MokManager (the blue screen for enrolling keys), from `shim-helpers-amd64-signed` 1+16.1+2 | Debian (checked by shim) |
| `EFI/BOOT/grubx64.efi` | Limine 9.6.7, with an added SBAT section and its config's hash built in. shim starts whatever is called `grubx64.efi` | your key |
| `KOVALEN.CER` | your certificate (public), for MokManager | - |
| `boot/limine/limine.conf` | the menu, with every file's hash | its hash is in Limine |
| `boot/limine/hashes.b2` | the same hashes, for the kernel's own check | its hash is in limine.conf |

`tools/fetch_shim.sh` downloads the two Debian packages and checks their
SHA-256 hashes, and those of the files inside, against fixed values. If
Debian's mirror no longer has them, it uses snapshot.debian.org instead.
Nothing from them is stored in git. Debian's `fbx64.efi` is left out on
purpose: it would write boot entries into the firmware. Debian's
copyright file for shim (BSD-2-Clause) is kept too, checked the same
way, and goes on the stick as `/res/licenses/shim.txt`
(`tools/make_licenses.sh`).

## Building a signed stick

> **How the owner does it (decided December 2026).** Kovalen is built in
> a cloud session, not on the owner's computer, and the owner keeps one
> key. The key was made once (fingerprint below); the owner keeps the
> three files from `keys/` safe (password manager or a USB stick in a
> drawer, see "Keeping the key"). When a new build session starts, the
> owner uploads the three files into it, they go into `keys/`, and the
> ISO comes back signed. The key is enrolled at the blue MokManager
> screen once, ever. If the files are ever lost: make a new key and
> enroll it once more - nothing else breaks.
>
> Owner key, made 2026-12-05, SHA-1 fingerprint (what MokManager shows):
> `8D:3D:75:51:24:D0:D4:58:A3:94:6B:EF:F8:FC:C3:7C:A9:38:D0:F1`

For building on your own Linux or WSL computer instead:

On the build computer (Linux or WSL), one time:

```bash
sudo apt install sbsigntool mtools openssl
tools/secureboot/make_signing_key.sh
```

This makes `keys/kovalen-mok.key` (the **private** key, never share it),
`keys/kovalen-mok.crt` and `keys/kovalen-mok.cer`. Git ignores `keys/`.
The script prints the key's fingerprint. Write down the first few
characters, because MokManager shows the same fingerprint when you
enroll the key.

Then `make release` as always. It finds the key in `keys/` by itself and
prints

```
  SIGN kovalen-release.iso: boot loader signed with kovalen-mok.crt
```

**Only release sticks are signed** (PLAN.md K131). `kovalen.iso`, the
development stick, stays unsigned even with a key, and make says why:

```
  NOTE kovalen.iso: NOT SIGNED - a development stick is never signed with the
       owner's key (PLAN.md K131): with Secure Boot on, only release sticks start.
```

A development stick's menu can be edited and its kernel takes the
recovery options that weaken security; with Secure Boot on, shim refuses
it, so nobody can start one on your laptop - not even one of your own
lying around. `make SIGN_DEVELOPMENT=1` signs it anyway, for a deliberate
test.

A key kept somewhere else is given with
`make KOVALEN_SIGNING_KEY=/path/key.pem KOVALEN_SIGNING_CERT=/path/cert.pem`.
Without a key, make builds the same stick unsigned and says so:

```
  NOTE kovalen.iso: NOT SIGNED - no KOVALEN_SIGNING_KEY/KOVALEN_SIGNING_CERT.
```

An unsigned stick boots with Secure Boot off. With Secure Boot on, shim
refuses it.

## Keeping the key

Whoever has the private key can make your laptop boot their own program,
once that key is enrolled. If you lose the key, you can't sign new builds
with it: you make a new key and enroll it (step 5 again), and that's all.
Nothing breaks. Choosing where the key lives is your decision. Some
options, from simplest to strongest:

- **On your own build computer only** (`keys/` in the WSL folder), plus a
  copy on a USB stick kept in a drawer. Simple. The key is as safe as that
  computer.
- **In a password manager** (as a file attachment or secure note). Builds
  in throwaway containers, such as cloud sessions where the build
  computer is new every time, get it through a secret setting for the two
  variables `KOVALEN_SIGNING_KEY` and `KOVALEN_SIGNING_CERT` (a path to a
  file written from the secret). The key then exists wherever that secret
  is readable.
- **Encrypted at rest**: keep only an encrypted copy (for example
  `openssl pkey -aes256`, or `gpg -c`) and decrypt it into a temporary
  file just for the build. This protects a stolen copy but adds a step.
- **A hardware token** (a smart card or security key that does PIV or
  PKCS#11). The key can never be copied off it. `sbsign` can use one
  (`--engine pkcs11`), but Kovalen's build does not support that yet.

In every case, **never** commit the key, never put it on the boot stick,
and never paste it into a chat or an issue.

If the key may have leaked, remove it from the laptop (see "Undoing
everything" below), make a new one, and enroll the new one.

## Turning it on: step by step (Lenovo Legion 5, Windows)

Read all the steps once before starting. You need: the laptop, a USB
stick you can erase, and about 20 minutes.

### 1. BitLocker: save the recovery key first

> **The owner's Legion (checked December 2026):** Windows 10 Home 22H2,
> no BitLocker, no Device encryption, no padlock on C:. Nothing to save:
> this step can be skipped there.

Changing the Secure Boot setting can make Windows ask for its **BitLocker
recovery key** at the next start. That is a 48-digit number, and without
it Windows' files can't be read. So, first:

1. In Windows, press Start, type **Manage BitLocker**, and open it. On
   Windows Home there is no BitLocker; open **Settings → Privacy &
   security → Device encryption** instead.
2. If it says **BitLocker off** / **Device encryption off**, go to step 2.
3. If it is on, choose **Back up your recovery key** and save it
   somewhere **outside this laptop**: print it, or save it to your
   Microsoft account (it is then at https://aka.ms/myrecoverykey,
   readable from your phone). Check that you can actually see it there.
4. Then, just before going into the firmware settings (step 4), choose
   **Suspend protection** in Manage BitLocker. Windows turns it back on
   by itself after the next Windows start. (On Device encryption there is
   no suspend button. Just have the key ready.)

### 2. Check what Secure Boot is set to now

Press Start, type **msinfo32**, and open **System Information**. On the
first page, look at:

- **BIOS Mode**: must say **UEFI**. If it says "Legacy", stop here: this
  guide is not for that.
- **Secure Boot State**: **On** or **Off**. Write it down. That is what
  you go back to if you undo everything.

### 3. Write the stick

Build the release stick with your key (`make release`, see "Building a
signed stick"). Then write `kovalen-release.iso` to the USB stick (a
development `kovalen.iso` is not signed: with Secure Boot on, shim refuses
it). **This erases everything on the stick**,
including Kovalen's accounts and files if it already held them, so copy
anything you need first.

- With **Rufus** (https://rufus.ie): choose the stick and the ISO, and
  press START. When Rufus asks how to write the image, choose
  **"Write in DD Image mode"**, not ISO mode. ISO mode makes a different
  stick, with Rufus's own boot files.
- Or with **balenaEtcher**, which always writes the image as it is.

Do not change, add or remove anything on the stick afterwards. A changed
file is exactly what the checks refuse. (The image carries a GPT with
free entries; a partition Kovalen itself adds AFTER the boot partitions,
in the stick's free space, changes nothing the checks look at - README,
"The stick's layout". Signing is the same as before: the signed Limine
is in the EFI system partition and in the ISO's file tree.)

### 4. Turn on Secure Boot in the firmware settings (F2)

1. Shut the laptop down completely (Start → Power → Shut down).
2. Press the power button and immediately tap **F2** until the setup
   screen appears. (Or use the small **Novo** pinhole button and choose
   "BIOS Setup".)
3. Go to the **Security** tab and find **Secure Boot**.
4. Set **Secure Boot** to **Enabled**. Change **nothing else** there.

   **Never choose "Reset to Setup Mode", "Clear All Secure Boot Keys",
   "Delete All Keys" or anything similar.** Those remove Microsoft's keys
   from the laptop: then Windows itself won't start with Secure Boot on,
   and getting it back means "Restore Factory Keys". Kovalen never needs
   the firmware's keys changed. Your key goes into shim, not into the
   firmware.

5. If the Security tab has an option named **"Allow Microsoft 3rd Party
   UEFI CA"**, it must be **Enabled**. shim is signed with that Microsoft
   key. (Many Legion 5 models from 2021 don't show this option and
   always allow it.)
6. Check that **Boot → USB Boot** is Enabled.
7. **Set an administrator (supervisor) password** on the same Security
   tab (**Set Administrator Password**; Lenovo also calls it the
   supervisor password). Without it, anyone holding the laptop can press
   F2 and switch Secure Boot off again - then a changed boot loader
   would start, and Kovalen could only warn about it afterwards. With it,
   the firmware settings ask for the password first. Do **not** set a
   power-on password unless you want one at every start.

   **Write this password down outside the laptop** (password manager).
   A forgotten administrator password on a Lenovo laptop can't be
   cleared by you: it means a repair by Lenovo service. Kovalen doesn't
   need it for anything; you only type it when you go into F2 again.
8. **Exit → Save Changes and Exit** (or F10, then Yes).

### 5. Enroll your key at the blue MokManager screen

1. With the stick plugged in, restart and tap **F12** for the boot menu.
   Choose the USB stick (its "EFI USB Device" line).
2. The first time, shim doesn't know your key yet. It shows, for a moment,

   ```
   Verification failed: (0x1A) Security Violation
   ```

   and then opens a **blue screen: MokManager**. Press a key when it says
   "Press any key to perform MOK management". It waits only about 10
   seconds; if you miss it, the laptop goes on to the next boot device,
   so just start again from 5.1.
3. Choose **Enroll key from disk**.
4. Choose the USB stick (it is listed by a long path; it's usually the
   one with `KOVALEN` in it), then the file **KOVALEN.CER**.
5. Choose **View key 0** and check that the fingerprint matches the one
   `make_signing_key.sh` printed. Press a key to go back, then choose
   **Continue**.
6. "Enroll the key(s)?" → **Yes**.
7. Choose **Reboot**.
8. Tap **F12** again and choose the stick. This time Kovalen starts, with
   no message from shim.

That's it. From now on the laptop boots your signed sticks with Secure
Boot on, and Windows boots as before.

### 6. Check that it worked

In Kovalen, open the **System Monitor**. On **Summary**, the line
**Boot security** says

```
Verified (Secure Boot on, 95 files)
```

(the number of files may differ). The shell's `log` command shows the
same, in the kernel's own words:

```
Secure Boot: on - the firmware checked the boot loader's signature
Shim's checks: on - shim checked Limine's signature with the owner's key
Boot files: 95 checked against their BLAKE2B hashes, all match
Boot policy: release - met: every boot file matched its hash
Verified boot: yes - signed boot loader, enrolled config, every file's hash checked
```

(A development build, `kovalen.iso`, says `Boot policy: DEVELOPMENT
BUILD - ...` there instead; see the next section.)

With Secure Boot off you would see `Secure Boot: off` and
`Verified boot: partly - ...`, and Summary would say
`Files checked (Secure Boot off)`. A release stick also warns, in the log
(`Verified boot: this release stick started without a checked
signature ...`) and as a notification on the desktop right after you log
in (**Secure Boot is off** - "A changed boot loader would go unnoticed").
If you see that on your laptop and didn't switch Secure Boot off
yourself, someone else did: check F2 (and the administrator password).

## The boot policy: development and release

What happens when a boot file fails the kernel's check depends on how the
kernel was built (`src/boot/boot_policy.h`):

| | Development (`make`, `kovalen.iso`) | Release (`make release`, `kovalen-release.iso`) |
|---|---|---|
| An optional file changed or not listed (a picture, a game, a default setting, firmware) | left out, the boot goes on | left out, the boot goes on, `Boot policy: release - met without 1 optional file(s)` |
| A critical file changed, not listed or missing | left out, the boot goes on; the log says `a release build would have stopped at the rescue console here: ...` | **no services start**: the rescue console opens with the reason |
| No list of hashes, an empty one or a damaged one | nothing is checked, the boot goes on (with a warning) | **the rescue console** |
| The boot screen pauses for | warnings and failures | failures only |

**Critical** are the files without which the system is not the one that
was built: the kernel, `initk`, `securityk`, `sessionk`, `login`, the
desktop, and every service file in `/res/services`. Each must be in the
list, be loaded and match. Leaving an optional file out is always safe -
a file left out is never read or run - so the classes only decide whether
the boot goes on. The build refuses to make a stick that lacks one:
`tools/secureboot/check_required.sh` reads `boot_policy_required[]` from
`src/boot/boot_policy.c` (the one list) and checks every stick, before it
is packed, for each of those files and each `res/services/*.conf` of the
tree - on the stick, in its list of hashes, loaded by every boot entry
(the build stops with the files named; `make host-tests` tries it on
made-up sticks).

The kernel also checks the boot loader's own answers before using them
(`src/boot/boot_input.c`): a loaded file whose path is not canonical (an
empty, `.` or `..` part, a control character, a trailing `/`) or whose
address is outside the direct map or past the processor's own physical
address limit (CPUID 0x80000008; 52 bits, x86-64's most, if the
processor doesn't say; K467) is refused and counted (`N boot file(s)
ignored; the first: ...`); memory map entries that wrap or run past it
are cut short or dropped (RAM the processor couldn't address anyway);
UEFI runtime regions that are not page aligned, have no pages or reach
past it are left out (`UEFI memory map: N runtime region(s) left out`),
and a map with nothing usable left makes Secure Boot read as unknown.
The limit in force is logged at boot (`Physical address limit: N bits`).
The UEFI memory map itself must lie wholly below the same limit before it is read
through the direct map or mapped (`boot_efi_map_problem`; otherwise
`UEFI memory map: a map beyond ...`, Secure Boot unknown), and bytes
after its last whole descriptor are counted and logged (`UEFI memory
map: N byte(s) after its last whole descriptor, not read`). G3c.
While the firmware is asked, its runtime DATA and device-register
regions are mapped not executable; its runtime CODE regions stay
writable and executable (PLAN.md K368).

**The list** (`/boot/limine/hashes.b2`) is read strictly: every line is
`<128 lowercase hex digits>  <path>`, every path is under `/boot/` with no
`.` or `..` parts and no odd characters, no path appears twice, and the
last line ends with a newline. One bad line makes the whole list
untrusted. A release kernel also carries the hash of the list it was
built with (all but the kernel's own line), so a list rewritten to match
a changed file is refused too: `the list of hashes on the boot stick is
not the one this kernel was built with`. On a release stick, a list that
can't be used means every file is left out, not just the critical ones.
A program loaded from `/boot/<name>` is found as `/bin/<name>` too, so
`/boot/desktop` counts as critical like `/boot/bin/desktop`.

**The policy can't be changed from the stick.** It is a value compiled
into the kernel: the two kernels are the same code and differ only in
the policy and the list's hash (the build checks that the release kernel
really holds them), and the kernel's own hash is in the list and in
`limine.conf`. The boot option `bootpolicy=release` makes a development
build judge like a release build (to try it); `bootpolicy=development`
and `selftest` on a release build are ignored and logged. So are the
boot options that weaken a protection (PLAN.md K155): `iommu=off`,
`iommu=lax`, `intremap=off`, `securityk=off` (and `securityd=off`,
`service.securityk=off`), `execpolicy=off`, `reset-root-password` - each
gives one line, `Boot: '<option>' ignored - a release build takes no boot
option that weakens security`, and none is shown to initk or the System
Monitor as in effect. A development kernel takes them all. The disk
gates `nvme=rw`, `sata=rw` and `usbdisk=rw` work the same on both builds.
A built policy that is neither of the two (a damaged value, a bug) is
never taken as development: choosing the boot's policy, judging the
files, the weakening options and the options shown as in effect all
treat it as **release** - an unknown policy fails closed (G3c).

`bootcheck` (the rescue console, or the shell) shows the boot's verdict
and then hashes the files again - only the copies the kernel kept in
memory: the stick is not read again, and the kernel's own image is not
hashed again (the firmware and Limine checked it). A file that changed
since the boot therefore means memory that was overwritten.

What it can't do: without Secure Boot, someone with the stick can
replace the kernel itself, and a changed kernel can do anything. The
policy makes every OTHER change visible and refused; the kernel is
covered only when the firmware checks the boot loader and the boot loader
checks the kernel (Secure Boot on, the config enrolled).

**Secure Boot is reported, not required.** A release stick also starts
with Secure Boot off, as on the Legion today. The files are still
checked by the kernel, but nothing checked the boot loader and its
settings, so the summary says `Verified boot: partly`.

What the rescue console looks like after a refused release boot:

```
[FAILED] Boot policy: release - NOT met: the critical file /boot/bin/desktop does not match its hash. No services start: the rescue console opens instead
[FAILED] Init: not started - the release boot policy was not met
[FAILED] Rescue: THE RESCUE CONSOLE TAKES OVER: release boot policy: the critical file /boot/bin/desktop does not match its hash
Kovalen login:
```

Log in as root to look around (`log problems`, `info`), then write the
stick again from a build you trust. The System Monitor and Settings →
About show the policy and its verdict too.

## What a refused boot looks like

A refused boot is the protection working. Nothing is damaged, and Windows
still starts normally (choose Windows Boot Manager in F12, or unplug the
stick).

- **shim refuses Limine**: `Verification failed: (0x1A) Security
  Violation`, then the blue MokManager screen. It means Limine was not
  signed with an enrolled key: an unsigned build, a build signed with a
  new key, or a boot loader someone replaced. If you didn't expect it,
  don't enroll anything. Choose **Continue boot** or just power off, and
  write the stick again from a build you trust.
- **Limine refuses a file**: a Limine error screen saying

  ```
  Blake2b hash for URI `boot():/boot/kernel.elf` does not match!
  ```

  (or another file's name), or

  ```
  !!! CHECKSUM MISMATCH FOR CONFIG FILE !!!
  ```

  for the settings. Something changed the stick after it was written.
  Write it again from a fresh build.
- **The kernel leaves a file out**: if a file somehow got past Limine,
  the kernel logs `Boot files: <file> does NOT match its hash - left out`,
  System Monitor's Summary shows **CHANGED FILES** in red, and
  Diagnostics lists it as a problem. On a release build, a critical file
  that fails opens the rescue console instead of starting the services
  (the section above).
- **shim refuses itself** (`SBAT self-check failed` or `Security Policy
  Violation`). This happens if another system, for example a Linux
  update, told the firmware that this version of shim is no longer
  trusted. A newer Kovalen build, with a newer shim, fixes it. Until then,
  boot with Secure Boot off. (PLAN.md K130.)
- **The laptop stops right after "Asking the firmware about Secure Boot"**.
  The firmware's own code hung while Kovalen asked it one question. Choose
  the menu entry **Kovalen (don't ask the firmware about Secure Boot)**.
  Everything else is still checked, and please report it.

## Undoing everything

Kovalen itself never writes anything into the firmware. What the steps
above changed is: the Secure Boot setting (step 4), and your key in shim's
list (step 5, written by MokManager when you said Yes). shim also keeps a
note of which old boot loaders are no longer trusted (`SbatLevel`). That
note doesn't affect Windows.

- **Secure Boot off again**: F2 → Security → Secure Boot → **Disabled** →
  save. Suspend BitLocker first, as in step 1. Kovalen keeps booting, with
  the files still checked.
- **Remove your key from shim**: MokManager only offers to delete a key
  when a request is waiting, and that request is made with `mokutil`, a
  Linux tool. Kovalen never writes firmware variables, so it can't. Boot
  an Ubuntu live stick (it brings shim, MokManager and mokutil), choose
  "Try Ubuntu", open a terminal, copy `KOVALEN.CER` from the Kovalen
  stick, and run

  ```bash
  sudo mokutil --delete KOVALEN.CER
  ```

  It asks for a one-time password. Restart: the blue MokManager screen
  appears. Choose **Delete MOK → Yes**, type that password, then
  **Reboot**. (`sudo mokutil --reset` removes every enrolled key
  instead.)
- **Leaving the key enrolled** is harmless if you stop using Kovalen. It
  only lets shim start programs signed by your key, and only as long as
  nobody else has that key.

## For developers

- `make test-secureboot` builds `kovalen.iso`, signs a copy with a
  throwaway key, and boots it in QEMU on OVMF, with Secure Boot on and
  Microsoft's keys. The throwaway certificate is put into shim's MokList
  beforehand (`virt-fw-vars --add-mok`), which is what MokManager does on
  the laptop. The firmware's own key list (db) is not changed. A signed
  stick must report `Verified boot: yes`. A changed kernel, a changed
  program and a changed `limine.conf` must each be refused by Limine, and
  an unsigned Limine by shim. With Secure Boot off, both sticks boot with
  `Verified boot: partly`. `make test` runs it too, and prints `SKIPPED`
  if `ovmf`, `sbsigntool` or `virt-fw-vars` are missing.
- `make release` builds `kovalen-release.iso`: the release kernel
  (`build/release/kernel.elf`: `src/boot/boot_policy_built.c` compiled
  with `KOVALEN_RELEASE=1`, linked in the same place), its own list of
  hashes and `limine.conf` (with the boot-menu editor off), signed when
  a key is given - the only stick that is (`kovalen.iso` only with
  `SIGN_DEVELOPMENT=1`).
- `make test-boot-menu` (`tests/boot-menu-test.sh`) presses `e` and `b`
  at both sticks' menus, by BIOS and UEFI: only the development menu has
  an editor, and the release kernel (no Secure Boot there) must log its
  warning.
- `make test-boot-policy` (`tests/boot-policy-test.sh`, part of `make
  test`) boots changed copies of both sticks by BIOS, with the changed
  file's hash also taken out of `limine.conf` so that the kernel's own
  check is what is tested: a clean stick, a changed optional file, a
  changed kernel, critical file and service file, a missing critical file,
  no list, a damaged list, a list rewritten to match a changed file, the
  desktop loaded once more as `/boot/desktop`, `selftest` and
  `bootpolicy=development` on a release stick, and a development stick
  with and without `bootpolicy=release`. The
  KTESTs in `src/boot/boot_policy_test.c` judge made-up sticks for every
  case, both policies.
- `tools/secureboot/pack_iso.sh` makes the image: SBAT section, `limine
  enroll-config`, signing (last), the FAT boot image, xorriso.
- `tools/secureboot/add_hashes.sh` appends the hashes to `limine.conf`.
  `src/boot/verified_boot.c` is the kernel's own check, and
  `src/boot/efi_vars.c` the read-only Secure Boot question: one call to
  the firmware's `GetVariable` for `SecureBoot`, `SetupMode` and shim's
  `MokSBStateRT`, behind a page-table switch and a guard that turns a
  crash in the firmware into "unknown".
- The boot option `efivars=off` skips that call.
- The System Monitor reads it all from `SYS_HWINFO` `HWINFO_SYSTEM`,
  version 2 (`src/abi/hwinfo.h`). A program that asks with version 1's
  size gets version 1, unchanged. The boot policy uses fields that were
  reserved in version 2 (`boot_policy`, `boot_policy_verdict`, ...): 0
  means an older kernel that doesn't report it.
- Debt: PLAN.md K130-K134.
