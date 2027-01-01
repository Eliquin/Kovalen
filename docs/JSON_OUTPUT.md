# Structured output: `--json` (K1790)

The shell's commands print text for people. With `--json` they print the
same answers as one JSON object, so a person's script or an AI agent can
read the system's state without scraping text (docs/AI.md section 3.1:
honest, machine-readable state; stable documented contracts).

This file is the contract: the convention every command follows, how it is
versioned, and the schema of each command that system tools and agents are
expected to read (`ps`, `df`, `disk`, `log`, `sensors`, `netstat`,
`ifconfig`, `service`). Every command in `/bin` that takes `--json` follows
the same convention (`command --help` says whether it does); the others
document their keys in their own file's header (`user/commands/NAME.c`)
and in the docs listed at the end.

## 1. The convention

- **One object per run**, on standard output, ended by one line break.
  Nothing else is printed on standard output.
- **The envelope.** Every object starts with `"command"` (the command's
  name) and `"version"` (the schema's version, a number; 1 today), and
  ends with `"errors"` (a list, empty when all went well) and `"ok"`
  (`true` when the command did everything it was asked). In between are
  the command's own keys:

  ```json
  {"command":"df","version":1, ...the command's keys...,
   "errors":[],"ok":true}
  ```

- **Keys** are `snake_case`, and a key's unit is in its name: `_bytes`,
  `_ms`, `_seconds`, `_mbps`, `_percent`, `celsius` (whole degrees),
  `celsius_tenths` (tenths of a degree). Sizes are bytes, never KiB or
  "1.2 MB"; times since boot are milliseconds.
- **Values.** Numbers are JSON numbers (integers: no float is written, a
  fraction is a key in a smaller unit). Yes/no is `true`/`false`.
  Something the kernel did not say, or that does not apply, is `null` -
  never `0` or `""` standing in for "unknown". Words that name a state
  are lowercase (`"ready"`, `"established"`, `"link_up"`).
- **Strings** are the kernel's and other programs' data (file names,
  program names, labels): every one is escaped (quotes, backslashes,
  control characters), and a byte that is not valid UTF-8 becomes
  `\ufffd`, so the output is always valid JSON (user/lib/json_text.c,
  fuzzed through tools/fuzz/taskmgr).
- **Bounded.** A list the kernel cut to fit says so (`"cut": true`, or a
  `_total` beside it); nothing is dropped without a word. Long text (a
  log line) is never cut to fit a buffer.
- **The same permissions as the text.** `--json` asks the kernel and the
  services exactly what the text form asks, as the same caller, and
  shows no field the text does not show: another account's sockets are
  left out for both, a MAC address the kernel hides is `null`, `log`
  refuses both forms to anyone but root. The kernel decides at every
  system call; a command has no power of its own.
- **State, not actions, for the system tools.** The eight commands of
  section 4 take `--json` only on their forms that read: `disk delete`,
  `service stop`, `net off` and the like refuse it (exit 2) before
  anything is done, so a script can't start a change while expecting a
  report. The file commands (`cp`, `mv`, `rm`, `mkdir`, ...) take it to
  report what they did, and with `--preview --json` what they would do
  (`{"would": "..."}`), doing nothing.

## 2. Errors and exit codes

| Exit | Standard output | Standard error |
|------|-----------------|----------------|
| 0 | the object, `"ok": true`, `"errors": []` | nothing |
| 1 | the object, whole, `"ok": false`, each failure in `"errors"` | each failure as a line |
| 2 | **nothing** | the usage error and the usage |

- **A failure (exit 1)** still gives one whole object - never half of one.
  What the command could read is in it (for example `df` lists the
  volumes it could read), and `"errors"` holds each failure:
  `{"path": "/x", "errno": 2, "error": "not found", "message": "there is
  no /x"}` (`path` and `errno`/`error` only when they apply; at most 16
  are kept, then `"errors_not_shown": N`). A program reads the exit code
  or `"ok"` first, and never takes a partial answer for a whole one.
- **A wrong command line (exit 2)** - an unknown option, a missing word,
  `--json` on a form that has none - prints nothing at all on standard
  output (the object begun is dropped), so a reader never sees half an
  object.
- **Standard output failing** (a full disk when redirected) makes the
  exit code 1 and says so on standard error: a cut document is never a
  success.

## 3. Versioning

The `"version"` is the schema's. Within a version, a key may be **added**
(readers must ignore keys they do not know); a key is never renamed,
removed or given another meaning or unit. Anything else is a new version,
written down here first. Version 1 is the first; where version 1 has a
known wart it is listed with the command and stays until a version 2.

## 4. The commands

Types: `N` a number, `S` a string, `B` true/false, `|null` when it may be
null. Every object also has the envelope of section 1.

### `ps [-k] --json`

```
"programs": [ { "pid": N, "parent": N (0: the kernel started it),
                "user": S, "name": S,
                "state": "running" | "suspended" | "finished",
                "exit_code": N (only when finished),
                "memory_bytes": N, "handles": N, "threads": N,
                "cpu_ms": N, "started_ms": N,
                "service": B, "foreground": B, "system": B }, ... ],
"kernel_threads": [ { "id": N, "name": S,                  (with -k)
                      "state": "ready" | "running" | "waiting" | "other",
                      "cpu": N (-1: on none now), "cpu_ms": N }, ... ],
"kernel_threads_total": N,                                  (with -k)
"summary": { "threads": N, "context_switches": N, "processors": N }
```

`summary` is left out when the kernel's scheduler totals could not be
read. `user` is the account's name, or `"uid N"` when no account has it.

### `df --json`

```
"mounts": [ { "path": S, "bind": false, "type": S,
              "total_bytes": N, "used_bytes": N, "free_bytes": N,
              "device": S ("" when none), "label": S, "read_only": B },
            { "path": S, "bind": true, "shows": S }, ... ],
"cut": B
```

A bind mount shows another folder (`shows`). A volume unmounted while
`df` ran, or one this caller may not see, is left out.

### `disk list --json`, `disk show DISK --json`, `disk jobs --json`

A disk (`disks[]` of `list`, and `disk` of `show`):

```
{ "name": S ("sata0", "usb0"), "model": S,
  "bus": "SATA" | "NVMe" | "USB" | "RAM" | "disk",
  "bytes": N,
  "table": "GPT" | "MBR" | "no table (one volume)" | "empty" | "unknown contents",
  "read_only": B, "read_only_reason": S, "holds_home": B, "busy": B,
  "unwritten_bytes": N, "note": S }
```

`show` adds the partitions and the free space:

```
"partitions": [ { "device": S, "number": N, "start_bytes": N, "bytes": N,
                  "type": S, "file_system": S ("" when none),
                  "label": S, "name": S, "mounted_on": S,
                  "protected": B, "why_protected": S,
                  "not_unmounted_cleanly": B,
                  "free_bytes": N (only when known) }, ... ],
"free_space": [ { "start_bytes": N, "bytes": N }, ... ]
```

`jobs` lists the disk service's last 16 jobs:

```
"jobs": [ { "id": N, "what": S, "disk": S, "device": S,
            "state": "waiting" | "running" | "done" | "failed" | "cancelled",
            "progress_permille": N, "phase": S, "message": S }, ... ]
```

Version 1's wart: `bus`, `table`, `file_system` and a job's `what` are
the words the text shows (`"no table (one volume)"`, `"repair table"`),
not snake_case. They are stable within version 1. Every other `disk`
form changes a disk and refuses `--json` (exit 2).

### `log [problems | previous] --json` (root)

```
"lines": [ S, ... ],       each line, whole, in the text's order
"boot_lost": N,              (this boot) messages that did not fit the history
"file": S                    (previous) the file it was kept in
```

Anyone but root gets exit 1, `"ok": false` and the reason, as with the
text; an agent needs a grant (docs/AGENTS.md).

### `sensors --json`

```
"firmware":  { "read": false, "why": S }
           | { "read": true, "poll_ms": N,
               "sensors": [ { "name": S, "path": S,
                              "celsius_tenths": N|null,
                              "lowest_tenths": N, "highest_tenths": N,
                              "critical_tenths": N (when the firmware has one),
                              "level": "" | "warm" | "HOT" | "HOT (near critical)",
                              "not_read": S (when celsius_tenths is null) }, ... ] },
"processor": { "read": false, "why": S }
           | { "read": true, "tjmax_celsius": N,
               "sensors": [ { "name": S ("Package", "Core 0"), "celsius": N,
                              "level": "" | "warm" | "HOT (near TjMax)" }, ... ] },
"fans":      { "controlled_by": "firmware", "acpi_read": B, "acpi_fan": S|null }
```

`lowest_tenths`, `highest_tenths` and `critical_tenths` are tenths of a
degree Celsius like `celsius_tenths` (version 1's wart: their names do
not say Celsius). Kovalen never drives the fans.

### `netstat [-l] [-t | -u] [-v] --json`

```
"sockets": [ { "protocol": "tcp" | "udp",
               "local_address": S ("0.0.0.0": every address), "local_port": N,
               "remote_address": S|null, "remote_port": N|null,
               "state": "listen" | "established" | "time_wait" | ... | "bound" | "connected",
               "receive_queue_bytes": N, "send_queue_bytes": N,
               "pid": N|null (null: no program holds it now, TCP finishing),
               "orphan": B,
               "received_bytes": N, "sent_bytes": N,
               "retransmits": N, "rtt_ms": N, "cwnd_bytes": N (TCP only) }, ... ],
"scope": "all_accounts" (root) | "own_account",
"cut": B
```

`-l`, `-t` and `-u` filter as in the text; `-v`'s counters are always
there. The socket's account is not shown (the text does not show it
either). An agent may not list sockets (the kernel refuses; exit 1).

### `ifconfig --json`

```
"state": "no_adapter" | "unplugged" | "link_up" | "online" | "unknown",
"network_off": B|null,       the network switch ('net off'); null: not known
"adapters": [ { "name": S ("eth0"), "description": S, "pci": S, "driver": S,
                "link_up": B, "speed_mbps": N|null, "full_duplex": B|null,
                "mac": S|null ("52:54:00:12:34:56"), "mac_hidden": B,
                "ipv4": S|null, "prefix_length": N|null,
                "gateway": S|null, "dns_server": S|null,
                "dhcp": B, "lease_seconds": N|null,
                "rx_packets": N, "rx_bytes": N, "rx_dropped": N, "rx_errors": N,
                "tx_packets": N, "tx_bytes": N, "tx_dropped": N,
                "interrupts": B, "link_changes": N }, ... ],
"dns": { "servers": [S, ...], "domain": S } | null,
"adapters_without_driver": N,
"first_without_driver": S|null,
"wifi_without_driver": B
```

The MAC address is root's only (it names the machine on every network):
for anyone else `"mac": null, "mac_hidden": true`, as the text's "(root
only)". Only the listing takes `--json`; `net status` has its own
`name=value` form, and `net log`, `guard`, `apps` and the switches refuse
`--json` (exit 2).

### `service [list] --json`, `service status NAME --json`

```
"services": [ { "name": S,
                "state": "stopped" | "starting" | "ready" | "stopping"
                         | "waiting_to_restart" | "failed" | "unknown",
                "restarts": N,
                "at_boot": "enabled" | "disabled" | "required" | "unknown",
                "critical": B, "protected": B, "session": B,
                "network_service": B, "account_service": B,
                "left_out": B }, ... ],
"ready": N, "failed": N, "total": N, "cut": B
```

`status NAME`:

```
"service": { "name": S, "description": S, "state": S (as above),
             "since_ms": N, "why": S, "pid": N|null, "user": S|null,
             "restarts": N,
             "last_exit_status": N|null (as SYS_WAIT gives it),
             "last_exit": S|null ("exit code 3", "crashed: page fault"),
             "should_run": B, "at_boot": S (as above),
             "at_boot_note": S|null (whether a change at boot lasts),
             "critical": B, ... "left_out": B (as in the list) }
```

initk decides who may look (anyone). Without initk (process 1 not
running), or an unknown service, the object says so: exit 1, `"ok":
false`. `start`, `stop`, `restart`, `enable`, `disable` and `log` refuse
`--json` (exit 2).

## 5. Where it lives, and how it is tested

| Part | File |
|------|------|
| The writer (commas, nesting, numbers, misuse caught) and the strict reader | `user/lib/json_write.c`, `user/include/json_write.h` |
| The one string escaper | `user/lib/json_text.c` |
| The envelope, errors, the exit codes, `--json` taken from argv | `user/lib/command.c` (`command_begin`, `command_end`, `command_usage`) |
| The commands | `user/commands/{ps,df,disk,log,sensors}.c`, `user/programs/{netstat,ifconfig,service}.c` |

- `make host-tests`: `tests/host/json_write_test.c` (the writer's exact
  output, escapes, integer edges, every misuse, the reader) and
  `tests/host/lib_test.c` (json_text), with AddressSanitizer and UBSan.
- The escaper and the strict reader are fuzzed by `make fuzz-taskmgr-quick`
  (part of `make test`; `make fuzz-taskmgr` for longer).
- On Kovalen: `src/proc/json_output_test.c` runs each command with
  `--json`, standard output and standard error apart, and checks the
  output with `/bin/jsoncheck` (a test-only program: one whole object,
  read strictly, with the keys above); as root and as another account
  (the same permissions); refusals leave standard output empty.
  `src/proc/initk_run_test.c` does the same for `service` with a real
  initk. Each command's `--selftest` checks its JSON too.

Other commands with JSON of their own: `files --json` (README), `taskmgr
--json` and `sysmon --json` (their files' headers), `panel --json`
(docs/AGENTS.md), `transfer ... --json` (docs/TRANSFERS.md), `mem --json`
(docs/COMPRESSED_MEMORY.md), `power state --json` (docs/POWER.md),
`audio report --json` (docs/AUDIO.md).
