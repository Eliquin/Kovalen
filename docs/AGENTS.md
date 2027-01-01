# Agents: an identity, grants and a record for programs that act for a person

G8 (owner, 15 December 2026; PLAN.md G8, "AI foundations"). docs/AI.md is
the long-term plan; this file is what is built: the model, the contracts,
and what a person sees. The kernel's half is `src/security/agents.c`
(`agents.h` says how the checks hook in), the system call is in
`src/abi/agent.h`, the program is `agents` (`user/programs/agents.c`).

Nothing here knows about AI. An "agent" is any program a person wants to
run on a short leash - an AI assistant first of all (docs/AI.md FR-04,
FR-05, FR-12, FR-18), but also a script from the internet, a build tool,
a helper someone else wrote. docs/AI.md section 3.1 is the standard: the
agent's state can be read by a program, a refusal says which rule
decided, the permissions are narrow and can be taken back, and the
person can see, limit, pause and stop it without its cooperation.

## 1. The model

**An agent is a kernel principal, separate from accounts.** It is an
entry in the kernel's registry: an id, a name, the person it acts for
(its *owner*), who made it and when, its state (active, paused,
stopped). At most `AGENTS_MAX` (32) at once; a name is unique on the
machine (a-z, 0-9, `-`, `_`, up to 31 bytes - the same rule as an app's
name, so a firewall rule can name either).

**A program runs as an agent** when it is started that way
(`AGENT_SPAWN`; the `agents start` command). From then on:

- Its credentials carry the agent's id (`struct cred.agent`,
  `src/proc/cred.h`), and so do those of **every program it starts**,
  whatever the call asks: the kernel's one spawn path
  (`process_spawn_agent`, `src/proc/process.c`) copies the parent's agent
  into the child. A program of agent A asking to start one as agent B,
  as root, or as another account, gets `-EPERM`. No system call sets or
  clears the id. It can't be dropped, changed or forged from user space.
- It runs with its **owner's account** (uid and group): files it makes
  are the person's, as they would be if the person did it. An owner is
  always a person's account (uid 1000 and up): never root, never a
  service account - an agent never holds root's powers, and "agent" never
  means "administrator".
- Every permission check **also asks the agent's grants** (section 2).
  The account's own rules (modes, owners, the private homes) apply as
  before, on top: a grant never lets an agent do what its owner couldn't.

**Who may make and start agents**: a person, for themselves; root, for
any person. An agent may make, start or change no agent - not even
itself. The kernel checks this, not the `agents` program.

**An agent ends with its person (K889).** When its owner's account is
deleted, its agents are stopped and removed (`agents_owner_gone`, from
`account_delete`): an agent acts for one person only, and the uid may be
given to someone else later. Their log files stay. The uid is marked
gone before the agents are looked for, under the lock `agent_create`
checks the account under, so an AGENT_CREATE racing the deletion is
either found and removed or refused (`-EINVAL`); a new account given the
uid clears the mark.

**One agent can't take its person's room (K861, K889 review).** A
person's account holds at most 128 processes and 1024 threads (the last
32 and 256 of the machine stay for root and the services); within that,
one agent's programs at most 32 processes and 256 threads
(`AGENT_PROCESS_MAX`, `-EAGAIN` past it), so a looping agent leaves its
person room for the desktop, the session and their restarts.

**A reason it gives** (AGENT_ASK) must be well-formed UTF-8, decoded
strictly (no overlong forms, surrogates, nothing past U+10FFFF), with no
character a person can't see as written: controls, line separators,
characters that show nothing (zero widths, soft hyphen, fillers,
variation selectors, tags, invisible operators, the BOM), the marks that
turn text around, and the noncharacters (`agent_reason_ok`, abi/agent.h).
The folder of a folder grant it asks for is held to the same rule
(`agent_shown_text_ok`, K988), so the folder the person is asked about is
the one they read.

**Its programs start no higher than NORMAL (K859)**, even when a service
running higher starts one for it, and an agent's "lower only" priority
check is made in one step with the change.

**Logs say which agent acted (K889).** A security event made in an
agent's program carries the agent's id (`struct security_event.agent`,
`agent=N` in security.log); a program log line from one is tagged
`name[pid] uid U agent N` in the kernel log. (LOG_READ's record has no
agent field yet: `struct log_record` is in the frozen app interface v1.1,
so that waits for its next version - PLAN.md K889.)

## 2. Grants: default nothing

An agent starts with **no grant at all**. Each right is given separately,
is narrow, can be taken back at any time, and may end by itself:

| Grant (as text) | What it allows |
|---|---|
| `read PATH` | reading and listing the folder PATH and everything beneath it |
| `write PATH` | the same, and changing it: create, write, delete, rename, chmod - inside |
| `net tcp to ADDRESS[/BITS] port N[-M]` | TCP connections to there |
| `net udp to ... port N[-M]` | UDP datagrams to there |
| `net any to ADDRESS[/BITS]\|any` | every protocol (pings too) to there; `to any` is every address: a wide grant, to be given knowingly |
| `... for N(s\|m\|h\|d)` | the grant ends by itself after that long (a week at most) |

At most `AGENT_GRANTS_MAX` (16) per agent. The text is parsed by
`agent_grant_parse` (`src/abi/agent.h`, fuzzed by `netfuzz-agentgrant`);
the kernel takes a `struct agent_grant` and checks it again
(`agent_grant_valid`).

**Always allowed, without a grant**: reading the system's read-only boot
image (`/bin`, `/res`: the programs it runs and their pictures - nobody's
data); its own memory, threads, children and pipes; writing to the
console it was started on, and reading its input when that input was
handed to it (a pipe or a file); the files and sockets handed to it as
open handles (handles are capabilities: whoever gave it one chose to
share it).

**A volume's size and free space** (`SYS_FS_INFO`, `df`) only through
a place its folder grants cover (or the boot image): the free space of
a volume it has no grant on - or of a folder outside them on the same
volume - is refused (`-EACCES`) and recorded like a file (K430).

**The console is the person's (G8b)**: an agent may not read what the
person types at the console (`CONSOLE_READ` when its input is not
redirected), change the console's mode (`CONSOLE_MODE_SET`,
`_SET_FLUSH`: that would switch Ctrl+C - the person's way to stop it -
or the echo off), or read from or type into a terminal window
(`TERMINAL_READ`, `TERMINAL_WRITE`). Each is refused (`-EACCES`) and
recorded with its reason ("refused: the console's typed input is the
person's", "... mode (Ctrl+C, echo) is the person's", "a terminal window
is the person's").

**Who has the keyboard** (`INPUT_CONFIG_GET_OWNER`, K437): an agent may
ask, and gets the state only - whether a program holds the input, the
secure screen or a lock has it, a program is barred - with no other
program's pid, agent or name and no console counts (another program's
details are not its to see). Enough to tell the person why it can't act
("the screen is locked").

**Never allowed, whatever it holds** (no "tool" grant exists yet, PLAN.md
debt): the screen, the keyboard and mouse (but for the owner record
above; `SYS_INPUT_STATE` too - the keys held now and the pointer: its
root exception in `src/proc/syscall_input.c` asks no agent question, and
needs none, because this call gate refuses the call with `-EACCES` before
it runs, and an agent never has root's uid; K1072, pinned by
`agent_calls_outside_its_lot_are_refused`), the clipboard, sound, disks
and volumes, the session, accounts, logging in, the machine's power and
clock, the list of programs and their details, the list of every
program's sockets and the connection log (`SOCKET_LIST`, netstat;
`NET_CONN_LOG`: other programs' connections, K410), the services (a port
looked up or published by name), the network's settings, and folding
the person's randomness into a new key (`SECURITY_RANDOM_FOLD`: the
person's own act in Settings, never a loop's; what the generator is built
on stays readable through `HWINFO_RANDOM`, as of up to a second ago). And it may
signal, suspend, re-prioritise or end only programs of the same agent.

**Another account's powers (G8d stage 4)**: an agent never starts a
program as another account (`PROCESS_SPAWN_AS`, behind `su` and `sudo`:
refused by the gate, and by the call itself before it reads the
request, so no password is ever typed for an agent), never makes,
deletes or changes an account (`SYS_ACCOUNT`) and never changes a
password (`LOGIN_PASSWORD`). `su`, `sudo`, `passwd` and `users` say so
before they ask for anything. Locking and ending the session (`lock`,
`logout`) are the person's too.

**The panel is the person's (shell stage 4, 23 December 2026)**: an
agent may read how the Pantheon panel is set up - `panel --json`
(`user/commands/panel.c`, version 1: position, size, lock, auto-hide,
the gap to its menus, and each item's place, shown or hidden, with a
`"changed_by":"person"` key saying who may change it), or Settings >
Personalisation > Panel's meaning tree - where its grants let it read
the person's settings folder; a refusal is said with the kernel's
reason, never passed off as the defaults. It may not change it: every
control on that Settings page is `KUI_PERSON_ONLY` (refused with
-EACCES, checked by the Settings self-test), the panel's own right-click
menu and its resizing edge take only the person's pointer, and `panel`
takes no arguments. The settings live in the person's `desktop.conf`: a
`write` grant on their settings folder would reach them, so don't give
one to an agent that has no business there.

**Keeping files on the stick is the person's (TK7, 23 December 2026)**:
an agent program has no disk calls at all (the kernel's agent gate
keeps `SYS_DISK` shut, `DISK_KEEP_INFO` included), so what the boot
stick can do reaches it only as the person shows it: the "Keep your
files on this stick?" window's meaning tree (sizes, the steps, what went
wrong). It never sets the stick up, answers the offer or sees a secret. The window (`keepfiles`)
is `KUI_PERSON_ONLY` as a whole, so kui refuses every agent action in it
(-EACCES, with the rule's words); its update also drops any message that
is not the person's (or, for its own timer, the program's). Root's
password goes into kui's system password box (never in the meaning
tree, never typed by an agent, wiped by kui), and the program wipes its
copy as soon as the kernel has it; the recovery key is drawn by a
painter, so it is on the screen and in no meaning tree. Behind the window the
kernel's `DISK_KEEP_CHOOSE`, `_START` and `_STATUS` are root's, and the
agent gate refuses them first; behind the gate, keepfiles_choose, _start,
_status and _setup_partition refuse an agent's cred themselves (-EACCES,
the KTESTs check it), so a later change to the gate opens nothing here.
The window's self-test checks each of these.

### 2.1 Folders

A folder grant names a folder **where it really is**: when it is given,
the path is resolved (links followed) and the kernel keeps the file
system it is on, that file system's mount serial and the path inside it
(`vfs_place`). The person (or root) giving it must be able to reach it.

The check (`agent_file_check`) runs inside the VFS's permission checks
(`src/fs/vfs.c`, `check_traverse` and the checks for creating, removing,
opening for writing and chmod), on the place the VFS resolved for the
operation: the file system, and the path inside it, with links already
followed and `..` already taken. It must be the granted file system and
lie inside the granted folder; a change needs the write right. So no
spelling leads out:

- `IN/../OUT/x`, `/./..//`: the path is normalised first; refused.
- a link inside pointing out, absolute or relative, to a file or a
  folder: followed, and its target judged; refused.
- a rename or a hard link from inside to outside, or the other way:
  both ends are checked; refused.
- a bind mount inside showing a folder outside: the VFS resolves it to
  that folder; refused.
- another disk mounted inside the folder: another file system; refused.
  (A grant covers one file system: `read /home` does not reach a disk
  mounted at `/home/alice/usb`.)
- the granted folder's disk unmounted and mounted again (or another disk
  mounted there): a new mount serial; the grant allows nothing until it
  is given again.
- a rename racing the operation: the check and the operation run on the
  same path under the file system's lock, so what is changed is what was
  judged; a link put in place meanwhile is not followed (the VFS fails
  the operation instead).

The grant names the folder's PATH on its file system: if the person
renames the granted folder, the grant goes on naming the old path (what
is there now, if anything), not the folder under its new name - as a
firewall rule names an address, not a machine.

This is the confinement G5 built for `vfs_open_beneath` (docs/AI.md 6.2),
with the place, not the spelling, deciding: an agent needs no special
"open beneath" call, because every path it uses is judged this way.
Names on file systems that ignore case (FAT, exFAT, NTFS) are compared
without case; another alias of a name (an 8.3 short name) is refused,
never allowed.

**Folders no grant covers** (audit 17 F5, `security/agent_private.h`):
some folders the system keeps for the person summarise places far
outside them. Search's index (`~/.search`) lists the name and path of
every file the person can see, on every disk, so a grant on the home
would hand an agent the names in `~/Private`, on a USB stick, in
`/vault`. No grant covers a path that passes through a folder of such a
name (compared without case), not even a grant naming the folder itself.
A name is not the folder: FAT gives `.search` the 8.3 alias `SEARCH~1`
and finds it by either, NTFS keeps DOS names, so the VFS also compares
what each part of a path reaches with the private folder beside it, by
the driver's own identity of the entry, and refuses any other name for
it (`vfs_private_alias_locked`, fs/vfs.c; audit 17 review M-1, K1691).
A file in one is never handed to an agent either: a handle it receives
through a port, and each one left to its program at a start (from a
parent of another account or agent: always; K1704) are checked with both
rules at the path they were opened at, which must still name that very
file - moved or replaced since, refused (`vfs_file_place_private`,
K1705); so a program of the person's that opened `SEARCH~1/index`, or a
file since moved into `.search`, can't pass it on. A revocation judges
open files the same way, and mappings by the path their cache was first
opened at. Nobody can give a file in such a folder a second name (a hard
link elsewhere would put it under another grant; K1706). The identity
check is asked only when a grant would allow, not at all on file
systems where an entry has one name (ext4, the RAM file system), and
which folders hold a private name is kept for a few folders until a name
on that volume changes (K1702).
An agent that tries an alias learns that the folder exists (`-EACCES`,
not `-ENOENT`): it sees the name in a listing anyway. The person still
reaches it as ever.

A refused file operation gets `-EACCES`, and the agent's record says why
(section 3): "outside its folder grants", "its grant here is
read-only", or "the person's alone, no grant covers it".

### 2.2 The network

An agent with **no network grant and no rule of root's naming it has no
network at all**: no socket (not even a loopback one) and no name lookup
(`src/net/netaccess.c`, the gate). With one, each new connection and each
datagram to an address goes through the firewall (`src/net/firewall.c`):

1. root's **block** rules - for any program, for its app, or for this
   agent (`block out ... agent NAME`) - refuse;
2. root's **allow** rules about this agent (`allow out tcp 443 to
   1.2.3.4 agent NAME`) allow;
3. the agent's own **network grants** allow;
4. anything else is refused (`-EACCES`), whether or not the firewall has
   other rules and whatever "strict" says.

Root's rules about an agent are rules about what goes out only (an agent
listening for the network gets nothing in by a rule of its own). They
are saved with the firewall's rules (`agent NAME` in firewall.conf).

An agent never pins or unpins an ARP entry (K807: `firewall pin`,
NET_FW_ARP_PIN_SET), even an agent of root: which MAC this machine trusts
for its gateway is the person's choice, refused (`-EPERM`) and recorded.

**What comes in (K889).** Root's firewall decides what reaches the
machine at all; then what reaches an agent's program is bound to its
grants as well. A connection it accepts, a datagram it receives, and a
connected socket handed to it are let through only from a peer that one
of its network grants - or one of root's `allow out ... agent NAME`
rules - covers: the peer's address in the grant's network, and either
the peer's port (the answers of a service it talks to: a DNS server's
from port 53) or the agent's own port (a peer that may reach what it
serves) in the grant's ports. So `net tcp to 10.0.0.5 port 8080` lets
10.0.0.5 connect to the agent's port 8080, and nobody else. Loopback is
no exception: an agent serving on 127.0.0.1 needs a grant naming
127.0.0.1. A connection from anyone else is reset before the agent sees
it, a datagram dropped unread (`src/net/socket.c`, `incoming_allowed`);
a listener the agent's program made answers no SYN from such a peer at
all (K1071: no SYN-ACK, and no TIME_WAIT of an earlier connection ends
for it). Each is counted on the socket and recorded (rule `net-incoming`)
at the 1st, 2nd, 4th, 8th... refusal on that socket, so a peer flooding
an agent's port can't flood its log; a refused SYN is recorded by the
network thread at once, for the listener's owner, whether or not the
program ever calls accept (fresh review r2 of K1071). Another program reading the same
socket is judged by its own rules, not the agent's.

### 2.3 Revocation

Taking a grant back (`agents revoke`, a timed grant ending, `agents
remove`) is **final at once for every new operation**: the next check no
longer finds the grant. Then the kernel **closes** what the agent's
programs hold that the grant taken back covered and the remaining grants
don't: open files beneath the folder (judged by where they are now; a
file whose place can't be told any more is closed; one open for writing
needs a write grant left), and sockets to destinations no grant or rule
allows any more (`close_uncovered`). A handle the taken grant never
covered - a file the person handed the agent, its output redirected to a
file - stays: that was the person's choice. The program's next use of a
closed handle gets `-EBADF`. Its **mappings of files** end the same way
(K430): a mapping keeps no handle, only the file's page cache, which
knows the volume and the path its first reader opened (perhaps another
link to the file), so the rule fails closed - a mapping of a file on a
volume a taken folder grant was on is unmapped unless the grants left
cover that path (for a shared writable mapping, with write), even a file
the person handed it there; one on another volume, or of the boot image
read-only, stays, and so does the program's own image (running code).
The program's next touch of an ended mapping faults, as at any address
nothing maps. Each closing and unmapping is a record.

**No handle slips past a revocation (K889).** The closing scans each of
the agent's programs under its `agent_map_lock`; FILE_OPEN,
FILE_BENEATH's open, SOCKET_ACCEPT and PORT_RECEIVE install their handle
under the same lock. A receive checks and installs in one step; an open,
which can wait on a disk, and an accept, which can wait for a caller,
note the agent's revocation count first and, under the lock, look again
if a grant was taken back in between (`agent_open_recheck`; for an
accept the peer, as INCOMING judges it): refused unless the grants left
cover it (an accepted connection is reset, the call says `-EACCES`).
The closing judges a connection as INCOMING does - by the peer's port or
its own - so taking back the grant that let a caller in ends the
connection; and a file by what its handle may do (the write right and a
file open for writing both needed), as the receive check does.

**Handles an agent may receive** (PORT_RECEIVE, K889): an allow list -
shared memory, ports and pipes (nothing a grant names), a file its
folder grants cover (for writing only if it was sent with the write
right), a socket with a network grant and, if connected, to a peer its
grants cover. Any other kind - a terminal (it would type into a person's
shell), the keyboard, the screen, sound, the microphone, the camera,
another program's process, thread or resource group - is refused with a
record (rule `handle-kind`); the message arrives without it. A program
started as an agent gets as standard handles only pipes and files (the
person's choice, as before).

Honest limits: an operation already inside the kernel on that handle
finishes; a socket closed this way ends with a normal close (data already
handed to it may still go out); a file the program mapped into memory on
a volume the taken grant was on is unmapped (K430). Root's block rule
about an agent ends its TCP connections already open too, as a block
about an app does (K430: the socket keeps the agent's name its connect
was checked for).

### 2.4 Asking the person (TK5b, K429)

An agent that needs a right it wasn't given may **ask its person for
it**, with a reason (`AGENT_ASK`; `agents ask "read /home/alice/Trip"
"to sort the photos by date"`). Asking grants nothing. The question
waits in the kernel, one per agent, until:

- **the person answers** (`AGENT_ANSWER`): the desktop shows a system
  window for it (`/bin/portalk agent ID`, started by the desktop as the
  person, with the system mark), or the person types `agents answer ID
  allow [for 1h]` / `agents answer ID deny`. Only the agent's owner or
  root may answer; **never an agent**, the asking one least. The window
  reads the question from the kernel itself, shows which agent, what it
  wants in plain words, its reason marked as its own (unchecked) words,
  and for how long: what it asked, 10 minutes, 1 hour, 1 day, or until
  taken back (that last only if the person picks it). Allow is not live
  until the window has been in front of the person - on the screen,
  shown and active - for a second (K486: counted from its first frame,
  not from the program's start; dead again while another window is
  active, and the second starts over); closing the window denies; input that is not the
  person's (kui's agent actions) is ignored. **Allow** makes the grant
  exactly as `agents grant` would, the folder resolved with the
  answering person's rights - and only if the path the agent wrote,
  the one the person read, is that folder's real path: a link or a ".."
  that leads elsewhere is refused and the question denied, saying so
  (`-EXDEV`), as is a grant that can't be made. **Deny** gives nothing.
  After a question that wasn't granted (denied or unanswered) the agent
  may not ask again for 30 s (`AGENT_ASK_QUIET_MS`), doubled for each
  such question in a row up to 32 minutes; a grant starts it over. So a
  refused agent can't flood its person with windows;
- **the person's setting says no**: with `[agents] requests = never`
  (Settings > AI and agents) the desktop denies at once, without a
  window, and the record says the setting decided;
- **nobody answers** in 2 minutes (`AGENT_ASK_WAIT_MS`): it ends
  unanswered, nothing given (and the quiet time follows, as for a
  denial);
- **the agent is stopped**: it is withdrawn.

`AGENT_QUESTIONS` lists the questions the caller may see (the person
their own agents', root all, an agent its own: that is how `agents ask`
learns the answer). Each question is a record twice: `asked` (approval
`required`) and `answered`, whose approval says `granted` or `denied`
(or stays `required` when it ran out or was withdrawn), with the grant
made and who answered. The desktop looks for new questions every second
and shows at most two agent questions at once, with two more places kept
for the microphone's and camera's questions, so neither kind can keep the
other waiting (audit 15, user/programs/desktop/gates.h `GATES_ASKING_*`);
the rest wait their turn.

### 2.5 Root's password is never an agent's (TK5c)

An agent can't ask for root work: the system's root dialog (docs/
TOOLKIT.md section 9) is a person's. Two gates hold it shut: an agent's
lot has no `SYS_LOGIN` at all (so neither `LOGIN_ROOT_RUN` nor
`LOGIN_PASSWORD`: -EACCES, recorded), and it can't look up the desktop
by name to open a window or ask it for anything. The kernel checks once
more that the root dialog's caller is not an agent (-EPERM). Inside the
dialog only the person's own input counts: kui's agent and program
actions are ignored.

Root's password itself is typed only on the kernel's secure screen
(K1400, docs/SERVICES.md section 14): the screen takes the display and
all input, so no program - and no agent acting through one - can draw
on it, read its keys or press its buttons, and `LOGIN_SECURE_ROOT_INFO`
and `LOGIN_SECURE_ROOT_ANSWER` answer only that screen, for the one
request it was started for (an agent's lot has no `SYS_LOGIN` anyway;
agenttest checks both, and the prompt's own gate refuses an agent's
program even if it posed as the screen - a KTEST checks that too).
The field opens only after the person presses Ctrl+Alt+Del on that
screen (owner, 31 December 2026), a key that reaches no program and no
agent: only the person's own hand at the keyboard can open it. A new
account's password is typed there too, behind the same press (K1401),
and goes to the job by the kernel: an agent that asks for an account
never sees it, nor does the dialog. When an agent's
program is the one that asked, the secure screen says so, with the
agent's name, beside the kernel's own name for the program, so the
person sees an agent is behind the request before typing anything.

The same holds for version 2's "run this program as root" (K539, Task
Manager's "Create this task with administrative privileges"): the same
call, refused to an agent by both gates (agenttest checks both jobs). Even for the person it starts only a short allow-list
(owner, 25 December 2026: Task Manager, Settings, Files, Disks, System
Monitor and the service and power tools; abi/syscall.h
`login_root_program_rule`), with no test, job or file-writing switch
(`login_root_arguments_rule`), so no interpreter, shell or script
hidden behind a path can run as root from a dialog. Nor can anything
that program starts: the kernel marks it a root task, its descendants
keep the mark, and a marked process may start only the same allow-list
under the same rules (K539 final review; proc/process.c
`root_task_spawn_check`), so a root Task Manager, Files or Settings
can't be used to reach a shell. Every refusal is in the security log
whole (rule, program, every argument), including the ones the dialog
makes before anything is asked (`LOGIN_ROOT_JOB_REFUSED`). And no person's
program can drag paths into a window run as root (the desktop delivers
a drag only within one account).
And an agent never acts in a **window of a program running as root**:
kui's `agent_gate` (user/kui/core.c), the one door every agent action
into a window goes through, refuses them all there ("agents never act in
a window of a program running as root", -EACCES), and the window's
meaning tree says `agents=off` - every window kui's runner puts on the
screen (`kui__app_on_screen`). That is where it is enforced for
actions inside a window. An agent's program can't look the desktop up,
but a person's program could hand it the desktop's port, so the desktop
judges every request by the kernel's own word on the sender
(`sender_agent`, never a name the program claims; audit 15,
user/programs/desktop/gates.c `gates_agent_refusal`). An agent's program
may say hello, send a notification, set and clear its islands, close its
own window and read the frame statistics - what is labelled for agents.
Everything else is refused per request with the rule named in the
desktop's log (once per agent and kind of request): no window of its own
(-EACCES, said at once), no window list, no window controls
(`WM_WINDOW_ACTION`: -EACCES), no lock, no file chooser, no tray icon, no
drag, no keys, no Magnifier and no Snip. The desktop's window controls
are besides only for the window's own account or root, and never close
or hide a system window (the file chooser, the root dialog, a question;
only bringing it forward is allowed), so the only way an agent's action
reaches a window is through kui's agent path.

### 2.6 The on-screen keyboard is a person's (December 2026)

The Virtual Keyboard (docs/VKEYBOARD.md) types into other programs'
windows, so no agent can drive it. Three gates: every key of it is a
person-only element (`KUI_PERSON_ONLY`: an agent's `kui_act` on a key is
refused, -EACCES, and so is the program's own; only the person's pointer
types); the desktop types a key only while the person's real pointer is
on the keyboard's window (no program or agent can move the hardware's
pointer); and the desktop refuses keys from any sender that is not the
system's `/bin/vkeyboard` it started itself, running as the person and
not as an agent (`PROCESS_DETAIL_AGENT` in the process details says
which processes run for an agent). An agent can't reach the desktop to
open a window anyway (2.5). Nor can an agent start or raise it, or turn
on its hover to type: the desktop takes `WM_KEYBOARD_START` only from the
person's own program right after the person's press in its window, never
from an agent's process (and Settings' "Open" is person-only), and hover
to type comes on only by the person's click in the keyboard, never from
the settings file an agent could write. It can read the keyboard's
meaning tree: where keys go now ("Types into Notepad" or "Keys off" and
why), the layout, which keys are held or locked, and whether hover to
type is on.

### 2.6a The Terminal and Search's results are a person's (audit 17)

A Terminal window is the person's own shell, with all of the person's
rights: whatever reaches it runs as them. The kernel already refuses an
agent `SYS_TERMINAL_OPEN` and handles of a terminal; the window itself
is now the person's too. Every element of it - the text, the tabs, the
menu, Preferences, the paste question - is `KUI_PERSON_ONLY`, and the
Terminal's update ignores every agent's message besides, so an agent
can't type, paste, clear, close a tab or change a setting (such as the
paste question). It can read the window's meaning tree. An agent that
needs a shell gets its own confined kind one day, never the person's
(K1663).

Search's results name files everywhere, past any folder an agent was
granted, and opening one may run a program. So the search box is the
person's too (audit 17 review M-2, K1692): an agent can't choose what to
look for, and the box, the results list and its menu are
`KUI_PERSON_ONLY`; Search refuses an agent's query, open, open folder,
copy and Enter. Search's settings window decides what the index collects
(hidden names, removable drives, the folders indexed and left out, Index
now), so only the person changes it: its cards are `KUI_PERSON_ONLY` and
an agent's message is refused there too; an agent may only turn its
pages to read them. What the person's own search shows is still in the
window's meaning tree, which has no notion yet of who reads it
(K1700). A query interface whose answers an agent's grants filter is
K1667.

Pasted text is hostile input (audit 17 F3): the Terminal takes out
control characters (but tab and new line), C1 and bidi controls and
invalid UTF-8, and asks the person before text with several lines (each
runs as a command as it arrives) or over 5 KB reaches the shell; the
question's Paste is person-only.

### 2.7 Human Only (planned: K847-K850; owner, 28 December 2026)

The person can put an app, and files and folders, out of every agent's
reach: no agent may see, read, change, save or share them, whatever it
holds. Design agreed with the owner; not built yet.

- **An app** (K847): Task Manager's right-click "Human Only On" sets a
  kernel flag on the program and everything it starts; "Human Only Off"
  clears it. Only a person switches it, never an agent; its owner or
  root, from the window in front. While on, kui's agent gate refuses
  every agent read and action in its windows (the refusal names the
  rule), files it saves are marked, the desktop notifies on and off and
  marks the title bar. It lasts while the app runs.
- **Files and folders** (K848): marked from Files' and the desktop's
  right-click menus. A marked folder covers what is in it; moves and
  copies keep the mark. An agent never sees a marked item's name in a
  listing and is refused by name. Disks that can't keep the mark (FAT,
  exFAT) refuse it, and copying a marked item onto one asks the person.
- **Only apps the person started** (K849): marked items open only in
  programs started from the desktop by the person (and what they
  start), plus a short named list of system helpers - so a malicious
  program that never declares itself an agent is refused too.
- **What it can't do** (K850): it does not protect a disk read on another
  computer (that needs encryption, which Kovalen does not have yet); it
  does not undo what an agent read before the switch; switching an app
  off does not unmark the files it saved.

## 3. Action records (FR-12, FR-18)

Every agent has its own **action record**: what was done to it and by it,
as typed records (`struct agent_record`, version 2):

| Field | |
|---|---|
| `seq` | 1, 2, 3 ... over all agents since boot |
| `time`, `uptime_ms` | when |
| `agent`, `uid`, `pid` | the principal: the agent, the account it acted as (or who acted on it), the program |
| `kind` | created, started, paused, resumed, stopped, removed, granted, revoked, expired, closed; file, net, call (refusals); asked, answered (section 2.4); service (a system service's refusal, K1433) |
| `right` | read, write, net, call, control |
| `target` | the path (as volume:path), the address, the call |
| `result` | 0, or the error the program got |
| `approval` | none for most; a question's records say required, granted or denied (section 2.4), and a grant made by a person's answer says granted |
| `grant`, `detail` | the grant it was about, and which rule decided, in words (60 bytes from version 2) |
| `rule` | version 2 (K889): which rule decided, as a code (`AGENT_RULE_*`, abi/agent.h): `removed`, `folder-outside`, `folder-read-only`, `net-no-grant`, `net-not-covered`, `net-block-rule`, `net-incoming`, `call-not-in-lot`, `console`, `handle-not-covered`, `handle-kind`, `not-an-agents`, `other-program`, `grant-gone`, `service` (K1433); 0 (`none`) where nothing was refused. It takes the last 4 bytes that were `detail`'s, so the record stays 256 bytes and a version 1 reader still reads a whole string in `detail` |

**Every refusal by an agent's grants is recorded** - and, since K889,
every refused reach for more: AGENT_CREATE, AGENT_GRANT, AGENT_REVOKE,
AGENT_SPAWN, AGENT_PAUSE/RESUME/STOP/REMOVE, AGENT_ANSWER and
AGENT_STOP_KEY by an agent (rule `not-an-agents`), reading another
agent's grants or records, and a signal, priority, suspend, memory band
or end for a program that is not the same agent's (rule
`other-program`). They still answer `-EPERM` as before.

**A service's refusals too** (K1433). A system service that refuses an
agent's request - initk (an agent may only list services and read their
status) and the person's transfer service (an agent's job outside its
grants, or what only the person may do) - puts the refusal into the
agent's record with `AGENT_SERVICE_REFUSED`: kind `service`, rule
`service`, the target "SERVICE: what was asked" with the service's name
as the kernel knows the program, the detail its rule in words, the
result what it answered. Only process 1, a boot image program initk
started as a service, and /bin/transferk may make the call (an agent's
try is itself a `not-an-agents` record); and only for an agent whose
message the caller took off a port, as the kernel stamped it - one
record per message, among its last 16 agents' messages - so no service
can write into the record of an agent that asked it nothing.
Successful operations
are counted per grant (`uses`), not recorded one by one: a record per
file read would cost every read and flood the log; FR-18's "every
tool-mediated action" comes with tools.

**Where they go.** Each agent's records have a ring of
`AGENT_RECORDS_KEPT` (64) in memory (`agents records NAME`,
`AGENT_RECORDS`) and their own file in the security store,
`Kovalen/System/agent-UID-NAME.log`, appended by the security service
(`securityk`) like the security log - one line per record:

```
2026-12-15 10:41:07 v2 boot=3f0c9a51d2e48b07 seq=12 agent=helper id=33 uid=1000 pid=57 kind=file right=read result=-13 rule=folder-outside approval=none grant=0 detail="refused: outside its folder grants" target="ext4:/home/alice/secret.txt" chain=5c1e...a07b
```

`boot=` (K889) is a random tag fixed for the boot: ids and `seq` start
again at every boot, and an agent of the same name and person writes to
the same file in each, so the tag is what tells their lines apart.

Append-only (the store's guard lets only the service change it), synced
after each append, and rotated at 256 KiB keeping `SECURITY_LOG_KEEP` (4)
old copies (section 4). A power cut in the middle of a rotation loses no
record but the oldest copy's (the one the rotation drops) and breaks no
link, with either writer (the kernel's own on FAT32, exFAT and ext4;
securityk on ext4): KTEST `agent_log_rotation_survives_power_cuts` cuts after every
write request of a rotating append (K430).

**Tamper-evident (G8c).** Each line ends with `chain=` and its link in a
running SHA-256 chain: the hash of the line before's link and this
line's text (`src/lib/log_chain.h`). The chain goes on across rotation
and survives a power cut (the next write attests a half-written line).
`security verify` (root) checks every log of the store - security.log,
reports.log, every agent's - from its oldest copy and names the first
broken link: a record edited, removed or put in, or a whole old copy
taken away. `security verify --report` says the same as versioned lines
(`verify v1 log=... result=intact|broken|restarted ...`; a chain that
starts again mid-log is "restarted": not proven). **The kernel's record
(K439):** for every log written in this start the kernel keeps where its
chain ended before the first write and after the last, read back from
the disk; `security verify` compares (`anchor=match|cut|changed|dropped|
missing|none|lost|busy`), so records cut off the end, links recomputed,
a copy deleted or the whole log deleted in this start are caught - also
when the next write came first (`changed`). A write that has begun and
not ended (securityk writing) is said so (`busy`: checked again, 50 ms
apart), and one securityk died in is ended by whichever writer comes
next, never a false `changed`. What it does not catch: what
was done to the disk before this start's first write to a log (another
computer, a rescue boot) - the chain has no secret key; a key sealed in
the TPM is the next step (PLAN.md K439).

**The quota per principal.** An agent banging on a locked door fills
only its own ring and its own file: it can't push another agent's
records, or the security log's events, out of memory or off the disk.
What its own flood pushed out of memory before it was written is counted
(`records_lost`) and the file says so ("N record(s) of NAME were lost
before they could be written: its own flood"). Changes to agents
(made, started, paused, stopped, removed; a grant given, taken back or
ended) are also security events (`SECURITY_EVENT_AGENT`), so root's
security log shows them; refusals stay in the agent's own log.

## 4. The security log can't be flooded away (PLAN.md G8 item 3)

Before G8, any program could file 10 `SECURITY_REPORT`s a second into the
same ring and the same file as the real events: real events were pushed
out of memory, and the 256 KiB file rotated away - with its one old copy
- in about five minutes. Now (`src/security/events.c`):

- **Reports are kept apart**: their own ring in memory and their own
  file, `reports.log`. They can't push a real event out of either.
  `SECURITY_EVENTS` still shows both, merged in seq order, so readers of
  the log see what they saw before.
- **A budget per account**: `SECURITY_REPORT_BURST` (10) at once, then
  one per `SECURITY_REPORT_REFILL_MS` (6 s), besides the old limit of 10
  a second over all accounts. One account flooding uses up its own
  budget only; its next accepted report says how many were refused. A
  report from an agent's program says so ("agent NAME").
- **More old copies**: every log of the store (security.log, reports.log,
  each agent's) is rotated on its own at 256 KiB keeping 4 old copies:
  `.old` (the newest, the name readers already know), `.old.2`, `.old.3`,
  `.old.4`. Each step is one rename, so a power cut in the middle loses
  no line (at worst one copy's name is free). The kernel's own writer
  (`src/security/store.c`) and the service (`user/programs/securityk.c`)
  rotate the same way.

## 5. What a person sees and does

The `agents` command (root, and each person for their own agents):

```
agents                              the agents you may see
agents make helper                  a new agent acting for you, with no right
agents grant helper read /home/alice/Documents
agents grant helper write /home/alice/Drafts for 2h
agents grant helper net tcp to 10.0.0.5 port 11434     a local model server
agents grants helper                its grants, numbered, with their use counts
agents start helper /bin/someprogram ARGS              starts in its first folder
agents pause helper / agents resume helper
agents stop helper                  ends every program it runs
agents revoke helper 2              takes grant #2 back - at once
agents records helper               what it did and was refused
agents questions                    what your agents asked, and how it ended
agents answer 4 allow for 1h        answer question #4 (or: deny)
agents ask "read /home/alice/Trip" "to sort the photos"
                                    (run as an agent) ask, and wait
agents remove helper                stops it and forgets it (its log file stays)
agents report                       the same as lines a program can read
security verify                     root: are the agents' logs (and the
                                    security log) unbroken chains?
```

**Settings > AI and agents** (K481, December 2026) shows the same
without a terminal: every agent the person may see, with its state and
what it is doing, Pause/Resume and Stop; a click opens one, with its
grants (each with Revoke) and its newest records, refusals marked. It
reads the kernel again every second, so it never shows a stale state,
and a refused action says why in words (only an agent's owner or root
may act on it). Making agents and granting rights stay with the
`agents` command for now: a grant is a decision the person types, and
the page adds no way around that.

`agents report` prints versioned `key=value` lines (`agents v1`, `agent
v1 ...`, `grant v1 ...`; fields only ever added at the end): the
machine-readable state of every agent the caller may see. The same comes
as structures from `AGENT_LIST` and `AGENT_GRANTS` (each with a version
and, for `agent_info`, its size).

A program can ask whether it runs as an agent (`AGENT_SELF`, `agents
self`) and read its own grants and records: an agent can explain to its
person what it was refused, and why, instead of guessing.

**Pause** holds every program of the agent, and any it starts meanwhile
starts held; **resume** lets them go on. The hold is the kernel's own
(K980), apart from `SCHED_SUSPEND`'s: a `SCHED_RESUME` from the agent's
programs (or anyone's) does not lift it, only the agent's resume does.
Pause and resume take a lock of their own (K991), never one an agent's
program can hold, so a stalled disk under the agent can't delay the
person's brake.

**Ctrl+Alt+Pause pauses every agent at once (G8b)**, from the keyboard,
whatever has the screen: the input hub catches the chord in the
keyboard's interrupt before any program could see it (a program holding
the keyboard, the secure screen, the console - none gets the key, its
repeats or its release, and a full or stuck queue changes nothing), and
wakes the kernel thread `agents-stop`, which pauses each active agent as
`agents pause` would (each with a record: "paused by Ctrl+Alt+Pause (the
person at the keyboard)"), then writes one kernel log line and one
security event naming them. The desktop shows a notice of it ("Agents
paused", with how many; K434): it reads `AGENT_STOP_KEY` (root and the
person logged in) every second and announces each new round. Resuming is
the person's choice, agent by agent (`agents resume NAME`, Settings > AI
and agents). On a laptop without a Pause key the
keyboard's own Fn combination for Pause (or Break: Ctrl+Pause) is the
same key code (which one the Legion 5 uses is a check on the machine). **Stop**
ends them all at once (SIGKILL: no cooperation asked); the agent stays,
with its grants, and may be started again. **Remove** stops it, takes
every grant back and frees its name; its log file stays. A person may
also end an agent's program like any of their own (the Task Manager,
`kill`).

## 6. Contracts

- `src/abi/agent.h`: the operations (SYS_SECURITY 64-79), the structures
  (sizes asserted), the grant text, its parser and formatter. Records and
  structures only grow at the end; `version` says which.
- `src/security/agents.h`: how the kernel's checks call the registry, and
  the lock order (`agents_lock` is a leaf).
- `struct cred.agent` (`src/proc/cred.h`): set only by the kernel's spawn,
  inherited, never root's.

## 7. Cost

The checks cost nothing for programs that are not agents: one load and a
branch in the system call dispatcher, in the VFS's checks and at a new
connection. For an agent's program, one spinlock and a walk over at most
16 grants per check. The benchmark suite `security.records`
(`src/security/records_bench.c`) measures a file opened and stat'ed and
`/bin/hello` spawned without an agent and as an agent with 0, 1 and 16
grants, an action record, an event and a report over budget; PLAN.md's G8
entry has the numbers.

## 8. Not yet (PLAN.md debt rows)

- **Tools**: a named capability an agent may be granted (a service's port,
  the clipboard for a moment, a screenshot) - FR-07, FR-14. Until then
  all of those stay shut.
- **Approvals for one operation**: today an agent asks for a grant (section
  2.4), not for a single operation as it happens (FR-06's "ask before
  this delete"); that waits for named tools (K429). The first service
  ready for it is transferk (docs/TRANSFERS.md section 16, TR6): an
  agent's copy, move, delete or check is checked against its FOLDER
  grants, waits as "asking" until the person presses Allow or Deny in
  Transfers, and runs paused after a restart. An agent sees only its own
  jobs and those wholly inside its folder grants; the person's other
  jobs are left out of its list and refused by number (K1452). It is
  reachable once an agent can be given transferk's port as a tool.
- **Agents last the boot**: the registry is in memory; grants are given
  again after a restart. Their log files are kept.
- **The records' chain is anchored only for the current start** (G8c,
  K439): someone who can write the store's disk while Kovalen is not
  running and recomputes every link after a change, or cuts records off
  the end, is not caught by `security verify`; nor
  are a few unchained lines added at the very end after an unclean stop
  (the next write attests them as an interrupted write's, and verify
  names each such place; after a clean stop they break the chain, K440 -
  unless the same hand also removed the store's `logs-closed` file).
- **Root's rules for what comes in to an agent**: an agent's incoming
  peers are bound to its grants and root's `allow out ... agent NAME`
  rules (section 2.2, K889); there is no `allow in ... agent NAME` rule
  of its own.
- **Energy, CPU and memory budgets per agent** (FR-13): resource groups
  (G1, G2) can hold an agent's programs (`PROCESS_RGROUP_*` are in its
  lot); a group per agent made by `agents start` is a next step.
