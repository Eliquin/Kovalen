# Shortcuts

A shortcut is a small file that stands for another file or folder, as a
`.lnk` file does on Windows: a folder of your projects on the desktop, a
film from a USB stick, a program in `/bin`. Opening the shortcut opens
what it leads to. Deleting it leaves the target alone.

The owner chose this design on 25 December 2026: shortcut **files**
rather than symbolic links (links exist only on ext4; a shortcut file
works on every volume, FAT and exFAT sticks included), the mark **"A"**
(a white rounded tile with an accent arrow at the icon's bottom left),
and the **same name** as the target ("Projects", then "Projects (2)").

## Using them

- **Files**, right-click one or more items: **Create shortcut** makes
  one beside them (in a folder that can't be changed it offers the
  desktop instead, as Windows does), **Add shortcut to desktop** puts it
  on the desktop. Undo (Ctrl+Z) takes new shortcuts back to the Trash.
- **The desktop**, right-click icons: **Create shortcut**.
- **Opening** (double-click, Enter, Open with several selected): a
  folder is shown in Files; a file opens with its app; a program runs.
  Running a program stays the person's alone, as when they open the
  program itself: an agent is refused by the same gate.
- **A broken shortcut** (its target moved, renamed, deleted, or its
  disk unplugged): Files says where it led and offers **Delete shortcut**
  (to the Trash); the desktop says so and how to remove it. Nothing is
  opened.
- **Open target location** (Files, on a shortcut): the folder its target
  is in, with the target chosen.
- **Rename**: the box shows the name without `.kshortcut`; the extension
  stays on, so it stays a shortcut.
- **Properties**: the target's picture with the mark, and a **Target:**
  line ("(not found)" when broken).
- **For agents**: `files --json` lists a shortcut with `"kind":
  "shortcut"`, its `"target"`, and `"target_kind"` (`folder`, `image`,
  `program`, `text`, `audio`, `video`, `file`, or `missing` /
  `unreadable`), so a broken one is seen as broken, never as a file.

## The file

`NAME.kshortcut`, UTF-8 text, at most 4096 bytes:

```
Kovalen shortcut 1
target=/home/anna/Videos/holiday.mp4
```

The first line, exactly, says what it is and its version. Then `key=value`
lines (LF or CR LF); `target` is the only key version 1 has. Keys a reader
doesn't know are passed over, so a later version can add some without
breaking older readers.

## Why opening one is safe

A shortcut can come from any USB stick, download or archive, so its bytes
are hostile (`user/fileops/shortcut_text.c`):

- at most 4096 bytes, no NUL byte, no line longer than a path, the first
  line exactly, exactly one target;
- the target absolute and canonical: no `..`, `.`, `//` or trailing `/`,
  no control characters, shorter than a path may be. A path that isn't
  canonical is refused, never quietly turned into another one;
- it opens its target only as opening the target itself would, through
  the same gates. It has no arguments, working folder, icon file or
  command line: nothing a `.lnk` file has been misused for;
- a shortcut to a shortcut is never followed (no chains, no loops): it
  opens as a file;
- a refusal says which rule decided ("isn't in the shortcut format", "the
  target isn't there any more") and leaves the file as it is.

The parser has a host test with the sanitizers (`make shortcut-host-test`,
57 checks) and a fuzzer (`make fuzz-shortcut`; its quick run is part of
`make test`). The fuzzer found a refused file (two targets) leaving its
first target behind in the result; fixed the same day, with a test.

## Where the code is

| File | What |
|------|------|
| `user/fileops/shortcut_text.c` | the text: parse, format, the name, the rename rule (pure; host test, fuzzer) |
| `user/fileops/shortcut.c` | on disk: read (bounded), create (safe save, free name), resolve (the target's kind) |
| `user/fileops/shortcut_badge.c` | the mark, drawn the same in Files and on the desktop |
| `user/fileops/listing.c` | `KIND_SHORTCUT`; the target's kind kept in the item (one small read per shortcut, none for anything else) |
| `user/programs/files/` | the menu commands, opening, rename, Properties, `--json` |
| `user/programs/desktop/icons.c` | the desktop's icons: the mark, opening, rename, Create shortcut |

## Not done (debt in PLAN.md)

- K799: a moved or renamed target is not followed (Windows tracks link
  targets by an object id); the shortcut says it is broken instead.
  Checked 30 December 2026: programs get no stable file id (file_info has
  no inode; musl's st_ino hashes the path), only ext4 and the RAM file
  system have one inside the kernel (not FAT, exFAT, NTFS), and a safe
  save (file_save_atomic) makes a new file each time, so even ext4's
  inode changes at every edit. Following a target needs a lasting
  (volume, file id) that survives a replace - an ABI and on-disk
  decision, written down in PLAN.md K799.
- K800: no "Add to desktop" for apps from the Applications menu yet, and
  the file chooser (portalk) shows a shortcut as a file rather than
  following it.
