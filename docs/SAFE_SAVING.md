# Saving a file safely: `file_replace`

This is the design of Kovalen's atomic replace (PLAN.md "Safe saving",
step 1; debt rows K251 and K252). It is the contract the code and the
power-cut tests are written against. When the code and this file
disagree, one of them is a bug.

## 1. The promise

A program saves `PATH` by writing the new content under a temporary name
next to it, syncing that file, and then calling

    file_replace(temp, PATH)        /* SYS_FILE_REPLACE, 92 */

From the moment the call returns, `PATH` holds the new file on the disk.
If the power goes at **any** moment before or during the save, `PATH`
holds, after the next mount, either the whole old file or the whole new
one, byte for byte: never a short, empty or missing file, never a mix.
This holds on FAT32, exFAT and ext4 (NTFS is read-only; the RAM file
system has no power cut to survive).

What a cut may leave besides that is garbage that hurts nobody: the
temporary file (a name the saver chose and can recognise), or clusters
marked used that no file owns ("lost": the volume is marked dirty and
`disk check ... repair`, chkdsk or fsck give them back).

## 2. The call

`file_replace(from, to)`:

- `from` must be a file (a folder: -EISDIR; anything else: -EINVAL).
- If `to` is not there, it is an ordinary rename. On FAT a rename is two
  directory writes (the new entry, then the old one taken away), synced
  in that order (K430): a power cut between them leaves two names for the
  file, and the volume's check takes the second back (`repair_entry`:
  a second file entry whose chain starts where an earlier file's does),
  so the rename either happened or didn't - never an empty file, never no
  file. An empty file has no clusters to tell its names by: a cut rename
  of one leaves two empty files. A name whose first cluster a damaged
  chain of something else ran into is kept, emptied.
- If `to` is a file, it is replaced in one step. A folder: -EISDIR.
  Never across volumes (-EXDEV). A file open anywhere: -EBUSY (the VFS
  first drops cached pages that nobody holds, then tries once more). A
  read-only file on FAT/exFAT: -EACCES, as deleting it would be. A user
  other than root needs the same right as for deleting `to`.
- A link at `to` is followed: the file it points at is replaced and the
  link stays (what an editor saving through a link expects).
- When the call returns 0, the change is on the disk (each driver ends
  with a write barrier or a journal commit).
- A driver without the operation: -ENOSYS (NTFS's read-only driver and
  the boot volume never get that far: -EROFS).

In the kernel the call is `vfs_replace`; `vfs_save_atomic(path, data,
size, mode)` is the whole save for content in memory (it writes
`path.new`, syncs it, replaces; a folder is refused with -EISDIR before
anything is made, a size of 0 saves an empty file, and a failure deletes
`path.new` again where the volume still takes writes - on a disk that
failed the sync, nothing of it reached the disk: G5,
`vfs_save_atomic_failing_leaves_the_old_file_and_no_temporary`). It
opens `path.new` without following a link there (a link planted at that
name is refused with -ELOOP, never written through; review r3, 31
December 2026); the fixed name stays because the security store's
readers settle a `NAME.new` a power cut left (K426). For other files
the kernel has `vfs_save_whole(path, data, size, like)`: a temporary of
its own (`vfs_temp_beside`: `.save-TICKS-N` beside the file, made new
and exclusive and 0600 from its first byte, never an existing file or
link), written and synced, then `vfs_temp_settle`: the owner (`like`'s,
when root writes another account's file) and the mode set on the
finished data while the temporary is still open (`vfs_file_set_rights`:
only if its name is still that very file, so nothing put at the name
meanwhile gets root's chown; fresh review of audit 14, F1, K1232), then
the replace. A volume that keeps no owners or modes
(FAT: -ENOSYS) is no failure; any other failure to set them deletes the
temporary and fails the save, the old file whole. In user space `kovalen.h` has
`file_replace`, and `user/lib/safesave.c` the whole save:

    struct file_save s;
    if (file_save_begin(&s, path) == 0) {      /* PATH.kvsave-PID-N    */
        file_save_write(&s, data, size);       /* or write s.handle    */
        err = file_save_commit(&s);            /* sync, rights, close, replace */
    }
    /* or, for content in memory: file_save_atomic(path, data, size) */

The temporary is made exclusive, without following a link, and private
(`FILE_PRIVATE`: 0600 from its creation, so no other account can open it
while the new content goes in; audit 14, M2). `file_save_commit` then
gives the finished file the old file's mode (a new file: 0644) and, when
root saves, the old file's owner and group - the rules of the kernel's
`vfs_temp_settle` - before the close and the replace, in one call
beneath the temporary's folder that acts only if the name is still the
file the save holds open (`file_rights_beneath`, FILE_BENEATH_RIGHTS), so
a link, or a hard link to another account's file, that someone who writes
the folder swapped in as the temporary is refused, never changed through
(fresh review of audit 14, F1; by name after the close, a hard link put
there got root's chown); a mode or owner that can't be set
fails the save (FAT and exFAT, which keep neither, are no failure). On
any failure it deletes the temporary file and leaves the old one
untouched. `file_save_begin` refuses a folder (-EISDIR) and a read-only
file (-EACCES) before writing anything.

`file_save_commit` is two steps, also callable on their own:
`file_save_seal` (sync, rights, close; on failure the temporary is
deleted) and `file_save_put_in_place` (the replace; on failure the
sealed temporary is kept and the caller decides). A move across volumes
needs the gap between them: `mv` (and `command_copy_file_staged` in
user/lib/command.c) seals the copy, deletes the source, and only then
puts the copy in place - so a source that can't be deleted leaves the
destination as it was (`file_save_abort`), and a replace that fails
after the delete keeps the sealed copy under its temporary name, which
the message names: the content is never lost (audit 16, H1; K1440).

## 3. Why each file system's replace is crash-safe

The whole argument is the same everywhere: find the **one write** that
switches the name from the old data to the new data, make sure everything
the new data needs is on the disk *before* it (a barrier: the cache
written out and the device flushed), and free the old data only *after*
it. Then a cut before the write leaves the old file, and a cut after it
leaves the new one.

The saver has already synced the new file (`file_sync`), so its data,
its cluster chain or extents and its directory entry are on the disk
when the replace starts.

### FAT32 (and FAT12/16) - `fat_replace`

A FAT file's name, first cluster and size live together in its 32-byte
short directory entry; its long name is in the entries just before it.

0. Barrier.
1. The new file's own entry (and its long-name entries) are deleted;
   barrier. A cut from here on leaves the old file under its name and the
   new file's clusters lost.
2. The **old file's short entry is rewritten in place**: the new file's
   first cluster, size, attributes and modified and accessed times go
   into it; the name, the long name, the case bits and the creation time
   stay. A 32-byte entry never crosses a sector, so this is one sector
   write: the moment the name changes. Barrier.
3. The old file's clusters are freed.

A rename-based save would need to delete the old entry and write the new
name elsewhere (FAT directories are clusters anywhere on the disk): two
writes in two places, with a moment between them when the name is
missing. That is the gap K252 described.

### exFAT - `exfat_replace`

An exFAT name is an *entry set*: a file entry (attributes, times, the
set's checksum), a stream entry (first cluster, sizes, the NoFatChain
flag) and one or more name entries. The file and stream entries are the
two that change; the checksum covers the whole set, so a torn write is
seen, never trusted.

0. Barrier.
1. The new file's set is deleted; barrier (as on FAT, a cut leaves lost
   clusters at worst).
2. The old set's file and stream entries get the new file's attributes,
   times, NoFatChain flag, sizes and first cluster and a new checksum
   (the name and the creation time kept), written in **one sector write**
   when the two entries lie in one sector. Barrier.
3. The old file's clusters are freed.

The two entries lie in one sector unless the set starts at the last
32-byte slot of a 512-byte sector. Kovalen never starts a set there:
`dir_find_room` skips that slot (and, when the set would start on an
"end" entry there, writes an unused entry first, since only "end"
entries may follow an "end" entry). So every set Kovalen made can be
replaced in place.

A set made by another system may start at that slot. Then the replace
first **moves the set unchanged**: an exact copy elsewhere in the folder
(where its head fits one sector), barrier, the original deleted,
barrier; then the copy's head is rewritten in one sector write as
above (PLAN.md K320). A cut between the copy and the delete leaves the
same set twice, byte for byte: the same name and the old file, either
of which opens it whole. The volume is marked dirty, so it mounts
read-only until `disk check`, which reports the second copy ("in the
folder twice") and drops it without touching the clusters the two
share. A cut anywhere else leaves one set, the old file or the new.
`safe_save_exfat_split_set_cut_at_every_write` cuts after every write
request of such a replace and runs the check after each.

### ext4 - `ext4_replace`

The ext4 driver writes through its journal: a rename over an existing
file (remove the old name, add the new one, free the old inode and its
blocks) is one journal transaction, and a transaction is replayed whole
or not at all at the next mount. The replace is that rename followed by
a journal commit, so it is on the disk when the call returns.

Every block of the journal is checked before the replay writes any
(src/fs/ext4_journal.c). If a committed transaction is damaged (a block
whose checksum is wrong, or that points outside the volume), the ones
before it are replayed whole, nothing of it or after it is written, and
the journal is kept as it was: the volume is mounted read-only, saying
which transaction, until e2fsck has looked at it. A power cut during the
replay leaves the journal untouched (it is emptied last), and the next
mount replays it again with the same result.

### The RAM file system - `ramfs_replace`

The old node is freed and the new one renamed under the lock; there is
no disk.

## 4. The savers

Every program that saves a file now goes through this path:

| Saver | How |
|---|---|
| Notepad (`notepad/fileio.c`), its recovery file (`recovery.c`) | `file_save_*` (begin, write, `file_save_seal`), then for the document's own file `file_replace_ex` with `FILE_REPLACE_EXPECT`: only while the file is still the version Notepad loaded or saved, else -ESTALE and the person decides (audit 18 M1); recovery: a private file made exclusive and nofollow, sync, `file_replace` |
| Paint (`paint/fileio.c`) | `file_save_*` |
| The Recorder's takes (`recorder/model.c`, K665) | streamed into `file_save_begin`'s temporary file; sizes written and synced every 10 s; Stop: cut to whole frames, final sizes, sync, rename (a failure keeps the file); the next start finishes a crash's leftover (dead PID, the Recorder's own header) under its name |
| Photos, the turned picture (`imgview/actions.c`) | writes `PATH.photos~`, syncs it, `file_replace` |
| gfx's `gfx_image_save` (`gfx/system.c`: the BMPs of Paint's quick saves, Photos' "Set as wallpaper", Snip, the tests) | `file_save_atomic` (audit 15, r2 F5: it used to truncate and write in place, so a cut or a full disk left an empty or short picture, the wallpaper's included); KTEST `graphics_library_and_display_calls_work` fails a save's sync and finds the old picture whole |
| Music's library cache (`music/library.c`) | `file_save_atomic` |
| Music's playlists and saved queue (`music/playlist.c`) | `file_save_atomic` |
| Search's index (`search/persist.c`) | `file_save_*` (the new file 0600) |
| The settings library (`lib/settings.c`) | Everything beneath the folder, opened FILE_NO_LINKS without following its own name: `NAME.new` - whatever has that name deleted first, then made exclusive, no-follow and private - sync, the old file's mode (and, by root, owner), the confined replace (retrying -EBUSY); a link as the folder, the file, the lock, `.new` or `.old` is refused (-ELOOP) and reported, never read, written or changed through (audit 14, H1: root's `config --user NAME` saves in a folder NAME writes) |
| The calendar library (`lib/calendar.c`) | the same |
| securityk's store files | `NAME.new`, sync, `file_replace` |
| The kernel's own store writes, when securityk is not running (`security/store.c`, G8) | `vfs_save_atomic`; until G8 it deleted `NAME` first and renamed `NAME.new` unsynced. At every attach a leftover `NAME.new` is deleted when `NAME` is there. When it is not, it is left for the file's reader (K426): a first save cut before its rename (it may be short: a prefix) or an older build's save cut between its two steps. The reader reads it in `NAME`'s place and settles it (`security_store_settle`): whole by the file's format, it becomes `NAME`; not, it is kept aside as `NAME.unfinished-N` (never read, never deleted) and the file is as before that save - none. Each judges by parsing and by its end line, which a prefix never has (K426, K500): `# end of the accounts`, `# end of the execution policy`, `# end of the installed apps`; a file without one (saved before them) is still read when it is `NAME` itself. The reader holds its own writer's lock from the read to the settle (the policy's change lock, the apps' lock, accountk's one request at a time), so a save can't slip in between. Before K426 the attach made it `NAME` unseen, and a short accounts file locked root out until a recovery |
| The firewall's rules (`net/firewall_conf.c`) | `vfs_save_atomic` (0600) |
| The time zone (`sched/clock.c`) | `vfs_save_atomic` |
| The network-off switch (`net/netaccess.c`: root's `Settings/network-switch`, K409) | the firewall thread's `vfs_save_atomic` after each switch; read where firewall.conf is read; a damaged file means off (failing safe) |
| The random generator's saved seed and its ledger (`security/random_seed.c`: `random-seed`, `random-seed.used` in the security store) | the kernel's own store write (`vfs_save_atomic`); at a start the ledger is written before the new seed, and both before the old seed is used, so a cut at any point never lets one seed be counted twice; one the volume won't read is kept aside as NAME.damaged-N and a fresh one written (K476); never on a read-only system volume |
| The console shell's `cp` and `mv` across volumes (`shell/files.c`, audit 13; review r3) | the destination resolved first (a link there is written through to its target, as a plain `cp` does; a link to nothing is refused); a temporary from `vfs_temp_beside` (`.copying-…`, private 0600, exclusive) in the target's folder, written, synced, then `vfs_temp_settle` gives it the old file's owner and mode (a new file: root's, 0644) after the data, through the still-open temporary (F1), and `vfs_replace` puts it in place; a failure to set them fails the copy (not on FAT, which keeps neither), deletes the temporary and leaves the old destination whole; `mv` deletes its source only after that |
| The console shell's `echo >`, `clip >`, `acpi >` and `power report` (`shell_write_file`, audit 13; review r3) | `vfs_save_whole` with the old file's mode and owner (a new file: 0644); appends, links and devices are written in place |
| Kondensar's extraction and `create --replace`/`add` (`kz_platform.c`) | `kzp_rename` uses `file_replace` over an existing file; the move-aside path stays for volumes without it (-ENOSYS) |

The loaders still understand what older builds left (`.old`/`.new`
files, a moved-aside old file): nothing new creates them.

### Logs are appended, not replaced (G8c)

The security store's logs (`security.log`, `reports.log`, each agent's
`agent-UID-NAME.log`) are the one kind of file that grows by appending:
a whole-file replace for every line would cost the whole file each time.
A power cut while a line is appended can leave half a line. Since G8c
every line ends with a link in a SHA-256 chain (`lib/log_chain.h`), and
the writer - securityk, or the kernel's `store.c` when it is not running -
reads the end of the file before it appends: after half a line it puts a
`'\n'` first, then a linked marker line attesting the bytes the cut left
(`log-chain: N byte(s) after the line before were left by an interrupted
write (sha256 ...)`), then its own lines, linked to the last whole line.
So a cut never joins two lines, never breaks the chain, and `security
verify` reports it as an interrupted write - while a line put in by hand
does break it. Only where a write can have been cut is anything attested
(K440): the first write to a log after a stop that was not clean, or
after a write to it failed or its writer died in this start. A clean
shutdown leaves the store's `logs-closed` file once no more lines can
come; the next start reads it and takes it away before writing. So lines
added at the end of a log after a clean stop break the chain too. Rotation (one rename per step, each synced before the next, K430) keeps the chain:
a rotated log's first line links to the last line of its old copy.
`src/security/log_chain_test.c` cuts a line and checks all of this
through the kernel's writer, and (K430) cuts the power after every
write request of a rotating append to an agent's log, by the kernel's
writer on FAT32, exFAT and ext4 and by securityk on ext4: after the volume's own repair no
line is lost but the oldest copy's, no link is broken, and the next
start's append continues the chain.

### A disk that drops off its bus for a moment (K710)

A save that is under way when its USB disk vanishes for a moment - its
controller reset after a host system error, a short bus drop - is not
failed. The USB disk driver (`drivers/usb/msc.c`, "WHEN THE DISK GOES
AWAY FOR A MOMENT") holds the reads and writes of a disk in use for up
to 30 s; when the stick comes back as a new USB device and is checked to
be the same one (the same USB ids, serial number, size and block size,
the same first 40 sectors - its partition table with its random
identifiers - and the same content in every clean block the cache holds
of it), the waiting writes go to it and the save finishes as if nothing
happened: no file system turns read-only, the encrypted volume above it
stays open, open files carry on. A different stick, or anything the check
is unsure of, is refused (it becomes a new disk; nothing is written to
it). Not back in time: as before, the disk is lost - the save fails, the
volume is unmounted when its files are closed, and the log says so and
what to do. Two sticks that look the same in all of that (no serial
number, written from the same image) are told apart only while one of
them stays: if the other dropped too, neither is taken back. A stick
that lost its power in the gap may have dropped writes it held in its
own cache since the last flush: the driver reads back the first and
last block of the newest 32 of them before taking it back (one missing
refuses it), and if writes were made that it could not check, the stick
is taken back with a lasting error, as for any lost write: its data
stays readable, but it turns read-only and every save, sync and fsync on
it fails until it is plugged in again - no save is ever told its data is
safe when that is not known (K711: the owner may choose to refuse such
a stick instead). A sync that comes while another sync's flush of the
same disk is still on its way waits for that flush and takes its
result. While a disk is away, the background flusher and the cache's
room-making pass it by, so the other disks' saves are not held up - a
drop in the middle of the flusher's own write to it makes that write
wait, but a spare flusher thread takes the rounds on meanwhile (K1142) -
and a shutdown does not wait for it: a drop during shutdown loses the kept
data at once. What no check can catch: an exact clone of the stick put
in while it waits, with nothing unflushed to tell them apart.

## 5. The tests

`src/proc/safe_save_test.c` runs each saver's real save code - the
programs' `--selftest save PATH N` modes (Notepad, Paint, Photos, Music,
Search, `settingstest save`, the calendar, securityk) and the kernel
functions (`firewall_store_write`, `clock_zone_write`) - over an old file
on a FAT32, an exFAT and an ext4 RAM disk, with the disk's writes cut
silently after a budget of sectors (`src/test/ktest_disk.h`): 32 cuts
spread across the save and the unmount after it, then cuts halving the
gap around the write where the name changes. After each cut the volume
is mounted from what reached the disk and the name must hold the whole
old file or the whole new one.

- `src/net/firewall_test.c` (G7) goes further for the firewall: its save
  is cut after every write request (not a sample), both silently and with
  the disk failing (turning read-only: the rules are also read back from
  the read-only volume before the "reboot"), over an old file and as the
  first save; after each cut the volume's own checker repairs it and
  `firewall_store_read` - the loader, leftovers cleaned up - must give
  the old rules or the new ones exactly. A damaged file keeps only its
  valid rules with the firewall on and pings off (firewall_conf.c FAILING
  SAFE). Since G7b the file is version 2 (rules of every kind - allow and
  block, in and out, for an app, per profile - and the Home networks);
  the saved rules in these tests are of every kind, a G7 file is read
  and saved again as version 2, and a damaged file that may have lost a
  rule (a damaged entry or key, a wrong count of rules, a file cut before
  its shape shows) also turns "strict" on, so that no app is let out by
  the loss of its outgoing rules. The record says the file was damaged
  (`NET_FW_FORCED`). A damaged block rule comes back from the LAST GOOD
  COPY (K419): `firewall.conf.last-good`, the same text written with
  `vfs_save_atomic` right after every save of the file and only ever
  from the rules in memory. When firewall.conf is damaged its block
  rules the damage cost are added back from a whole copy (never an
  allow rule, an option or a network: those could open what root closed
  since), the firewall stays in its safe mode and says so
  (`NET_FW_RESTORED`, the log, the audit record) until root's next
  change writes both whole. A copy damaged too gives nothing back. A
  copy that can't be READ then is kept, not written over; before the
  file is next written whole, a mark (`firewall.conf.keep-good`, K511)
  goes on the disk, so a later boot still reads the copy and gives its
  block rules back once it can, then writes the copy again and removes
  the mark. A power cut between the two writes leaves the copy one save older: at
  worst a block rule root just removed comes back after damage - more
  closed, never more open.
  Version 3 (K412) also keeps each app's network cap (`net cap`), with
  its count before the rules: a damaged cap entry or a wrong count is a
  problem (on, no pings) but not a rule's. Version 4 (K404) ends with
  a SHA-256 of every byte before it: bit rot that still reads as a valid
  rule ("tcp 22" turned "tcp 23"), a missing checksum (a cut file), a
  damaged one or text after it fail safe as a damaged rule entry does
  (on, no pings, strict); the test flips one bit at every byte of a
  written file and each is seen. Files from before (G7, versions 2 and
  3) have no checksum and are read as they are, then saved again as
  version 4. A hand edit breaks the checksum too: the firewall then
  fails safe until root's next change with `firewall` writes it whole.
  Version 5 (K413) adds the scan and flood guard's switch and allow-list
  (`firewall guard`): a damaged file keeps the guard ON whatever it says
  and only the allow-list's valid entries; a version 5 file without its
  `guard` line is damaged. Older files read as "on, no allow-list" and
  are saved again as version 5.
- `src/security/store_test.c` (G8) does the same for the kernel's own
  store write (`security_store_write_survives_power_cuts_{fat32,exfat,ext4}`):
  a cut after every write request, dropped and failing, over an old file
  and as the first save; after each, the volume's repair and the attach's
  tidy, the file is the old one or the new one - or, for a first save,
  none, or a prefix of the new bytes (a `NAME.new` cut before its rename,
  left for its reader and settled: whole it becomes `NAME`, short it is
  kept aside as `NAME.unfinished-1` - or, for the accounts, as
  `NAME.damaged-1`, which locks root until a recovery; K426, K498). `accounts_fail_closed_when_the_file_is_damaged_or_unreadable`
  (`src/proc/accounts_store_test.c`) cuts an account change after every
  write and checks the real accountk afterwards: the accounts are never
  locked, and the change is there whole or not at all;
  `accounts_survive_a_power_cut_in_their_first_save` does the same for the
  accounts' first save on a new disk: whole, or a short leftover kept
  aside as damaged, never made the file, and root locked until a recovery
  (K426; fail closed since K498).
- `safe_save_exfat_split_set_survives_power_cuts`: the relocation path,
  with sets placed at the end of a sector on purpose
  (`exfat_test_place_anywhere`).
- `safe_save_replace_rules`: the call's rules on the RAM file system,
  FAT32, exFAT and ext4 (over a file, a missing target, folders, across
  volumes, a case change, an open target).
- The programs' own self-tests make each step of a save fail (write,
  sync, replace) and check that the old file stays and nothing is left.

### Every write, every operation: `src/fs/powercut_test.c` (G5)

The tests above follow the programs' saves. The power-cut harness is
systematic instead: for each of seven operations (create a file with data,
`vfs_replace` over an existing file, rename, grow a file, delete,
`mkdir`, `vfs_save_atomic`) on FAT32, exFAT and ext4 it cuts the power
after write request 0, 1, 2, ... of the mount, the operation and the
unmount - every one - until a run loses none, once with the writes past
the cut dropped silently and once with them failing (-EIO: the block
layer's WHEN WRITES FAIL path). After each cut: a "reboot" (everything
the kernel holds of the disk forgotten), the file system's own check
(`fat_check`, `exfat_fsck_device`, ext4's journal replay and
`ext4_check`), which must find the volume clean or repair it to clean,
then the files against the contract: `vfs_replace` and `vfs_save_atomic`
leave the old file or the new one whole; a plain create or grow leaves
the old state, a prefix of what was written, or all of it - never bytes
that were not written; a delete leaves the file whole or gone; a rename
leaves the file whole under one of its two names (on FAT, a cut between
the new entry and the old one's deletion leaves two names for one chain,
which the repair turns back into one name, K430); a folder is
there and empty, or not there. A file nobody touched stays whole. The
helpers (`ktest_volume_*`, `powercut_arm_writes`, `test/ktest_disk.h`)
serve other tests too.

Its first runs found two orderings the block cache had undone (it writes
back sorted by sector, the FAT and the folders before the data): on FAT32
and exFAT a grown file's new size could reach the disk before its data,
so a cut left a file ending in what its new clusters held before; and on
FAT32 a deleted file's freed clusters could reach the disk before its
entry was gone, which the check could only cut to an empty file. Since
G5 a grown size is written only after a sync of the data (at fsync, a
sync, the unmount or the file's last close), and a delete syncs between
the entry and the freeing.
