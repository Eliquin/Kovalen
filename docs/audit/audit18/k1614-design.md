# K1614, option A (owner, 2 January 2027): the protected system choices

## The problem (audit 17 A, L11)

"Person-only" today is only kui's refusal of an agent's press in the
Settings window. The keys behind it live in /config/system.conf, a file
any of the person's programs can write (`config set`, an installed app).
transferk then deletes from the Trash on that file's word, agents' request
dialogs follow it, and high contrast can be switched off under the person.
Nothing tells the person when a change was made outside Settings.

## The keys that move

- [agents] requests
- [files] trash_auto_delete, trash_when_low, trash_max_size
- [accessibility] high_contrast

Everything else stays in system.conf.

## The design

1. **The store.** sessionk (root) keeps one file per person, written with
   the safe save. It is root-owned, and the person's programs may read it
   but not write it. It lives in a place the person can't rename, delete
   or replace. Where exactly is settled in implementation, after reading
   src/session/homes.c, the security store and how root-only files are
   kept on the FAT system disk (the Wi-Fi keys are one such file).
   - Readers check that the file is root-owned and not writable by others
     before they trust it.
   - sessionk creates the store at login from the values then in
     system.conf (a one-time move). After that, a missing or damaged
     store is rebuilt from the safe values (the Trash never deletes by
     itself, agents may ask as by default, high contrast as last known),
     with a log line. Readers never take a wider value from anywhere else.
2. **Reading.** system_prefs_read (user/lib/system_prefs.c) overlays the
   protected keys from the store, so every reader (the desktop, transferk,
   kui, the secure screen, Settings) gets them without changes. The same
   keys in system.conf are ignored from then on, and `config set` on them
   is refused with a message naming the rule ("changed only in Settings,
   by the person: K1614").
3. **Writing.** Only the desktop asks sessionk to change the store.
   sessionk started the desktop and holds its process handle, so the
   sender is checked by the kernel-recorded pid while that handle lives
   (no pid reuse). The desktop is the one process holding the person's
   input device, so it can tell a real press from a program.
   - Settings' switch sends the request to the desktop (a WM message).
   - A change in the **tighter** direction (agents: never; Trash deletes
     later or never; high contrast on) goes through at once.
   - A change in the **wider** direction (agents may ask; Trash deletes
     sooner; high contrast off) needs the person's yes in a small card
     drawn by the desktop ("Trash will delete items after 1 hour. Change
     / Cancel"), answered only by real input, never by an agent.
   - After a write, the desktop sends WM_EV_SETTINGS as today.
4. **Honest state (docs/AI.md 3.1).** `config get` and `--json` show these
   keys with "protected: true". A refused change names the rule. The
   security log records each change with the asking program.

## Tests (each fails without the fix)

- A person program writes system.conf's trash_auto_delete = 1h: transferk
  still reads "never".
- `config set files trash_auto_delete 1h` is refused with the K1614 rule.
- A request to sessionk from a process that isn't the desktop is refused.
- A wider change without the card's yes is refused; a tighter one passes.
- A store that isn't root-owned is ignored, and the safe values apply.
- The one-time move at login carries the old values over.
- A fresh security review before the merge (security-sensitive).
