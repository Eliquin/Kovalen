/*
 * abi/agent.h - AGENTS: a kernel identity for an AI agent (or any program
 * a person wants to run on a short leash), its GRANTS and its ACTION
 * RECORDS (G8; docs/AGENTS.md is the model and the contract, docs/AI.md
 * FR-04, FR-05, FR-08, FR-09, FR-12, FR-18). Shared by the kernel
 * (src/security/agents.c), the `agents` program and the fuzzer.
 *
 * The operations are SYS_SECURITY's (abi/security.h), numbers AGENT_FIRST
 * to AGENT_LAST:
 *
 *     int64_t SYS_SECURITY(uint32_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
 *
 * WHO MAY: "the owner" is the person the agent acts for; "root" is the
 * administrator. A program that is itself an agent may only use
 * AGENT_SELF and read its own records: an agent never makes, starts,
 * changes or ends agents, itself included (-EPERM).
 *
 *   AGENT_CREATE  (const char *name, uint32_t owner_uid) -> id      root, a person
 *                 A new agent, owned by `owner_uid` (a person's account,
 *                 ACCOUNT_SVC_PEOPLE_FIRST..LAST: never root nor a
 *                 service), holding no grant at all. A person may only
 *                 make agents for themselves (owner_uid = their uid, or
 *                 AGENT_OWNER_SELF). `name`: AGENT_NAME_MAX - 1 bytes at
 *                 most of a-z, 0-9, '-', '_' (not first) - unique on the
 *                 machine. -EEXIST the name is taken, -ENOSPC AGENTS_MAX,
 *                 -EINVAL a bad name or owner.
 *   AGENT_REMOVE  (id) -> 0                                         root, owner
 *                 Its programs end (as AGENT_STOP), its grants go, and
 *                 its name is free again. Its records stay in the log
 *                 file (Kovalen/System/agent-UID-NAME.log).
 *   AGENT_GRANT   (id, const struct agent_grant *grant) -> grant id  root, owner
 *                 Give it one right (struct agent_grant, below). A folder
 *                 is resolved now (links followed) and must be a folder
 *                 the CALLER may reach; the grant names that folder from
 *                 then on. -ENOSPC AGENT_GRANTS_MAX, -EEXIST the same
 *                 right already, -EINVAL a bad grant, -ENOTDIR, -ENOENT.
 *   AGENT_REVOKE  (id, grant_id) -> 0                               root, owner
 *                 Takes it back AT ONCE: the next operation is refused,
 *                 and its programs' open files and sockets the remaining
 *                 grants no longer cover are CLOSED (docs/AGENTS.md,
 *                 REVOCATION). -ENOENT no such grant.
 *   AGENT_SPAWN   (id, const struct agent_spawn *spawn) -> pid      root, owner
 *                 Start a program AS the agent: it runs as the owner's
 *                 account, carries the agent's identity, and so does every
 *                 program it starts - for good. The caller's child.
 *   AGENT_PAUSE   (id) -> 0                                         root, owner
 *                 Its programs stop running (as SCHED_SUSPEND), and any it
 *                 starts meanwhile start stopped.
 *   AGENT_RESUME  (id) -> 0                                         root, owner
 *   AGENT_STOP    (id) -> how many programs were ended              root, owner
 *                 Ends every program it runs (SIGKILL: no cooperation
 *                 asked). It stays, with its grants, and may be started
 *                 again.
 *   AGENT_LIST    (struct agent_info *out, size_t max) -> how many  anyone
 *                 The agents the caller may see: root all, a person their
 *                 own, an agent itself. Returns the count (all of them,
 *                 even when more than max).
 *   AGENT_GRANTS  (id, struct agent_grant *out, size_t max) -> how many
 *                 Its grants (root, owner, the agent itself).
 *   AGENT_RECORDS (id, struct agent_record *out, size_t max, uint64_t after_seq)
 *                 -> how many                  root, owner, the agent itself
 *                 Its action records with seq > after_seq still in
 *                 memory, oldest first (the file keeps them all).
 *   AGENT_SELF    (struct agent_info *out) -> 0; -ENOENT: the caller is
 *                 not an agent. How a program learns whether, and as
 *                 which agent, it runs.
 *
 * Errors besides those: -EPERM (not root, not the owner, or an agent
 * asking), -ESRCH (no such agent), -EFAULT.
 *
 * WHAT AN AGENT MAY DO (docs/AGENTS.md has the whole table): its own
 * memory, threads and children, pipes, the console it was started on;
 * files ONLY beneath its folder grants (and the read-only system image,
 * /bin and /res); the network ONLY to its network grants (and what root's
 * firewall rules for it allow, "agent NAME"); nothing else - no services
 * (ports), no screen, keyboard, clipboard, sound, disks, sessions,
 * accounts; no signal to a program that is not the same agent's. Each
 * refusal says -EACCES (or -EPERM where the call always did) and is an
 * action record naming the rule.
 */
#ifndef ABI_AGENT_H
#define ABI_AGENT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/file.h"
#include "abi/net.h"

#define AGENT_CREATE    64u
#define AGENT_REMOVE    65u
#define AGENT_GRANT     66u
#define AGENT_REVOKE    67u
#define AGENT_SPAWN     68u
#define AGENT_PAUSE     69u
#define AGENT_RESUME    70u
#define AGENT_STOP      71u
#define AGENT_LIST      72u
#define AGENT_GRANTS    73u
#define AGENT_RECORDS   74u
#define AGENT_SELF      75u
#define AGENT_FIRST     AGENT_CREATE
#define AGENT_LAST      79u             /* 76-79: kept for the next ones */

#define AGENT_NAME_MAX      32          /* with the '\0' (= NET_FW_APP_NAME_MAX) */
#define AGENTS_MAX          32          /* agents at once                         */
#define AGENT_GRANTS_MAX    16          /* grants per agent                       */
#define AGENT_RECORDS_KEPT  64          /* records per agent kept in memory       */
#define AGENT_OWNER_SELF    0xFFFFFFFFu /* AGENT_CREATE: the caller's own account */
#define AGENT_DURATION_MAX  NET_FW_DURATION_MAX     /* a timed grant: a week    */
#define AGENT_SPAWN_ARGS_MAX 32
#define AGENT_GRANT_TEXT_MAX (FILE_PATH_MAX + 64)   /* agent_grant_format       */

/* The record versions (fields are only ever added at the end; `size`
 * says how much of the structure the kernel filled in). */
#define AGENT_INFO_VERSION   1u
#define AGENT_GRANT_VERSION  1u
#define AGENT_RECORD_VERSION 1u

/* An agent's state. */
#define AGENT_STATE_ACTIVE   1u         /* its programs run (or may be started) */
#define AGENT_STATE_PAUSED   2u         /* its programs are held                */
#define AGENT_STATE_STOPPED  3u         /* its programs were ended              */

/* ---- grants -------------------------------------------------------------- */

/* `kind` */
#define AGENT_GRANT_FOLDER   1u         /* a folder and everything beneath it   */
#define AGENT_GRANT_NET      2u         /* network destinations                 */
/* `rights` of a folder grant (write includes read: one can't sensibly
 * change what one can't see). */
#define AGENT_RIGHT_READ     (1u << 0)
#define AGENT_RIGHT_WRITE    (1u << 1)
/* What a record says was used or asked for (struct agent_record.right). */
#define AGENT_RIGHT_NET      (1u << 2)
#define AGENT_RIGHT_CALL     (1u << 3)  /* a system call outside the agent's lot */
#define AGENT_RIGHT_CONTROL  (1u << 4)  /* the agent's life: start, pause, grants */

struct agent_grant {
    uint32_t version;           /* AGENT_GRANT_VERSION (the kernel's)          */
    uint32_t id;                /* the kernel's; 0 when granting                */
    uint32_t kind;              /* AGENT_GRANT_*                                */
    uint32_t rights;            /* FOLDER: AGENT_RIGHT_READ [| _WRITE]; NET: 0  */
    uint32_t duration_s;        /* when granting: 0 = until taken back, else
                                   1..AGENT_DURATION_MAX seconds              */
    uint32_t granted_by;        /* the kernel's: who gave it (uid)              */
    uint64_t created_ms;        /* the kernel's: uptime when given              */
    uint64_t expires_ms;        /* the kernel's: uptime when it ends; 0 never   */
    uint64_t uses;              /* the kernel's: operations it allowed          */
    uint64_t last_used_ms;      /* the kernel's: uptime of the last; 0 never    */
    /* NET: what may be reached (as a firewall rule's, abi/net.h). */
    uint8_t  protocol;          /* NET_FW_PROTO_TCP / _UDP / _ANY (pings too)   */
    uint8_t  prefix;            /* 0 = any address, else bits of `peer`         */
    uint16_t port_first;        /* TCP/UDP: 1..65535; ANY: 0                    */
    uint16_t port_last;
    uint16_t reserved0;
    uint32_t peer;
    uint32_t reserved[3];       /* 0                                            */
    /* FOLDER: the folder, absolute. The kernel's copy is the folder as
     * resolved when it was granted (links followed). */
    char     path[FILE_PATH_MAX];
};
_Static_assert(sizeof(struct agent_grant) == 336, "struct agent_grant is ABI");

/* ---- the agent as a record ----------------------------------------------- */

struct agent_info {
    uint32_t version;           /* AGENT_INFO_VERSION                           */
    uint32_t size;              /* sizeof(struct agent_info) the kernel knows   */
    uint32_t id;
    uint32_t owner_uid;         /* the person it acts for                       */
    char     name[AGENT_NAME_MAX];
    uint32_t state;             /* AGENT_STATE_*                                */
    uint32_t created_by;        /* uid                                          */
    int64_t  created;           /* unix seconds (0: the clock was unknown)      */
    uint64_t created_ms;        /* uptime                                       */
    uint32_t processes;         /* its programs running now                     */
    uint32_t grants;            /* how many                                     */
    uint64_t records;           /* action records made since it was created     */
    uint64_t records_lost;      /* of them, gone from memory before they were
                                   written to its log (its own flood)          */
    uint64_t refusals;          /* of them, refusals                            */
    uint64_t last_seq;          /* the newest record's seq; 0 none              */
};
_Static_assert(sizeof(struct agent_info) == 112, "struct agent_info is ABI");

/* AGENT_SPAWN. Pointers into the caller's memory. */
struct agent_spawn {
    const char        *program;     /* as SYS_SPAWN's                          */
    const char *const *argv;
    uint64_t           argc;        /* <= AGENT_SPAWN_ARGS_MAX                 */
    const char        *cwd;         /* absolute; NULL: the caller's            */
};

/* ---- action records (FR-12, FR-18) ---------------------------------------- */

/* `kind` */
#define AGENT_RECORD_CREATED   1u   /* made (target: its owner)                 */
#define AGENT_RECORD_STARTED   2u   /* a program started as it (target: path)   */
#define AGENT_RECORD_PAUSED    3u
#define AGENT_RECORD_RESUMED   4u
#define AGENT_RECORD_STOPPED   5u   /* its programs ended (result: how many)    */
#define AGENT_RECORD_REMOVED   6u
#define AGENT_RECORD_GRANTED   7u   /* target: the grant as text                */
#define AGENT_RECORD_REVOKED   8u
#define AGENT_RECORD_EXPIRED   9u   /* a timed grant ended                       */
#define AGENT_RECORD_CLOSED    10u  /* an open file or socket closed at a
                                       revocation (target: what)              */
#define AGENT_RECORD_FILE      11u  /* a file operation refused (target: path)  */
#define AGENT_RECORD_NET       12u  /* the network refused (target: where)      */
#define AGENT_RECORD_CALL      13u  /* a system call refused (target: which)    */

/* `approval`: whether a person approved it. Approval dialogs come with the
 * toolkit (docs/AGENTS.md): today every record says NONE. */
#define AGENT_APPROVAL_NONE        0u   /* no approval was asked for           */
#define AGENT_APPROVAL_REQUIRED    1u   /* (later) asked for, not answered     */
#define AGENT_APPROVAL_GRANTED     2u   /* (later)                             */
#define AGENT_APPROVAL_DENIED      3u   /* (later)                             */

struct agent_record {
    uint64_t seq;               /* 1, 2, 3... over all agents, since boot       */
    int64_t  time;              /* unix seconds (0: clock unknown)              */
    uint64_t uptime_ms;
    uint32_t version;           /* AGENT_RECORD_VERSION                         */
    uint32_t agent;             /* the agent's id                               */
    uint32_t uid;               /* the account it acted as (its owner), or who
                                   acted on it (control records)               */
    uint32_t kind;              /* AGENT_RECORD_*                               */
    int64_t  pid;               /* the program (0: none, the kernel)            */
    uint32_t right;             /* AGENT_RIGHT_* used or asked for              */
    int32_t  result;            /* 0, or the error the program got (-EACCES)    */
    uint32_t approval;          /* AGENT_APPROVAL_*                             */
    uint32_t grant;             /* the grant it was about (0: none)             */
    char     target[128];       /* the path, the address, the call; '\0'-ended  */
    char     detail[64];        /* which rule decided, in words                 */
};
_Static_assert(sizeof(struct agent_record) == 256, "struct agent_record is ABI");

/* ---- names and grants as text (the `agents` program, the fuzzer) --------- */

/* A state and a record's kind in one word, as `agents` and Settings show
 * them (and `agents report` writes them). */
static inline const char *agent_state_name(uint32_t state)
{
    return state == AGENT_STATE_ACTIVE ? "active" : state == AGENT_STATE_PAUSED ? "paused"
         : state == AGENT_STATE_STOPPED ? "stopped" : "?";
}

static inline const char *agent_record_kind_name(uint32_t kind)
{
    switch (kind) {
    case AGENT_RECORD_CREATED: return "created";
    case AGENT_RECORD_STARTED: return "started";
    case AGENT_RECORD_PAUSED:  return "paused";
    case AGENT_RECORD_RESUMED: return "resumed";
    case AGENT_RECORD_STOPPED: return "stopped";
    case AGENT_RECORD_REMOVED: return "removed";
    case AGENT_RECORD_GRANTED: return "granted";
    case AGENT_RECORD_REVOKED: return "revoked";
    case AGENT_RECORD_EXPIRED: return "expired";
    case AGENT_RECORD_CLOSED:  return "closed";
    case AGENT_RECORD_FILE:    return "file";
    case AGENT_RECORD_NET:     return "net";
    case AGENT_RECORD_CALL:    return "call";
    default:                   return "record";
    }
}

/* a-z 0-9 first, then a-z 0-9 - _; 1..AGENT_NAME_MAX - 1 bytes. */
static inline bool agent_name_ok(const char *name)
{
    return net_fw_app_name_ok(name);
}

/* Is `g` a grant a program may ask for (the fields the kernel fills in
 * are not looked at)? Folder paths: absolute, '\0'-ended, no control
 * characters (normalised by the kernel). */
static inline bool agent_grant_valid(const struct agent_grant *g)
{
    if (g->duration_s > AGENT_DURATION_MAX || g->reserved0 != 0 ||
        g->reserved[0] != 0 || g->reserved[1] != 0 || g->reserved[2] != 0)
        return false;
    if (g->kind == AGENT_GRANT_FOLDER) {
        if (g->rights != AGENT_RIGHT_READ && g->rights != (AGENT_RIGHT_READ | AGENT_RIGHT_WRITE))
            return false;
        if (g->path[0] != '/')
            return false;
        size_t n = 0;
        while (n < FILE_PATH_MAX && g->path[n] != '\0') {
            if ((unsigned char)g->path[n] < 0x20 || g->path[n] == 0x7f)
                return false;
            n++;
        }
        return n < FILE_PATH_MAX && g->protocol == 0 && g->prefix == 0 && g->peer == 0 &&
               g->port_first == 0 && g->port_last == 0;
    }
    if (g->kind == AGENT_GRANT_NET) {
        if (g->rights != 0 || g->path[0] != '\0' || g->prefix > 32)
            return false;
        uint32_t mask = g->prefix == 0 ? 0 : g->prefix == 32 ? 0xFFFFFFFFu
                                                             : ~(0xFFFFFFFFu >> g->prefix);
        if ((g->peer & ~mask) != 0)
            return false;
        if (g->protocol == NET_FW_PROTO_ANY)
            return g->port_first == 0 && g->port_last == 0;
        if (g->protocol != NET_FW_PROTO_TCP && g->protocol != NET_FW_PROTO_UDP)
            return false;
        return g->port_first >= 1 && g->port_last >= g->port_first;
    }
    return false;
}

/*
 * A grant as text - what `agents grant NAME ...` takes and shows:
 *
 *     read PATH [for DURATION]
 *     write PATH [for DURATION]            (read and write)
 *     net [tcp|udp|any] to ADDRESS[/BITS]|any [port N[-M]] [for DURATION]
 *
 * PATH is absolute; one word, or in double quotes when it holds blanks
 * (it can't hold a '"' then). DURATION: N then s, m, h or d, at most a
 * week. tcp and udp need a port; "any" (the default) means every
 * protocol, pings included, on every port. "to any" is every address: a
 * wide grant, to be given knowingly (docs/AI.md section 6.2).
 * agent_grant_parse: true and *out (zeroed, then filled in) if `text` is
 * one whole, valid grant.
 */
static inline bool agent_take_duration(const char **p, uint32_t *out)
{
    uint32_t amount, unit;
    if (!net_fw_number(p, 99999, &amount) || amount == 0)
        return false;
    char u = **p;
    unit = u == 's' ? 1 : u == 'm' ? 60 : u == 'h' ? 3600 : u == 'd' ? 86400 : 0;
    if (unit == 0)
        return false;
    (*p)++;
    if ((**p != '\0' && **p != ' ' && **p != '\t') ||
        (uint64_t)amount * unit > AGENT_DURATION_MAX)
        return false;
    *out = amount * unit;
    *p = net_fw_skip_spaces(*p);
    return true;
}

static inline bool agent_grant_parse(const char *text, struct agent_grant *out)
{
    struct agent_grant g;
    for (size_t i = 0; i < sizeof g; i++)
        ((uint8_t *)&g)[i] = 0;
    const char *p = net_fw_skip_spaces(text);
    bool folder = false;
    if (net_fw_take_word(&p, "read")) {
        folder = true;
        g.rights = AGENT_RIGHT_READ;
    } else if (net_fw_take_word(&p, "write")) {
        folder = true;
        g.rights = AGENT_RIGHT_READ | AGENT_RIGHT_WRITE;
    } else if (!net_fw_take_word(&p, "net")) {
        return false;
    }
    if (folder) {
        g.kind = AGENT_GRANT_FOLDER;
        size_t n = 0;
        if (*p == '"') {
            p++;
            while (*p != '"') {
                if (*p == '\0' || n + 1 >= FILE_PATH_MAX)
                    return false;
                g.path[n++] = *p++;
            }
            p++;
            if (*p != '\0' && *p != ' ' && *p != '\t')
                return false;
        } else {
            while (*p != '\0' && *p != ' ' && *p != '\t') {
                if (n + 1 >= FILE_PATH_MAX)
                    return false;
                g.path[n++] = *p++;
            }
        }
        g.path[n] = '\0';
        p = net_fw_skip_spaces(p);
    } else {
        g.kind = AGENT_GRANT_NET;
        g.protocol = NET_FW_PROTO_ANY;
        if (net_fw_take_word(&p, "tcp"))
            g.protocol = NET_FW_PROTO_TCP;
        else if (net_fw_take_word(&p, "udp"))
            g.protocol = NET_FW_PROTO_UDP;
        else
            (void)net_fw_take_word(&p, "any");
        if (!net_fw_take_word(&p, "to"))
            return false;
        if (!net_fw_take_word(&p, "any") && !net_fw_take_network(&p, &g.peer, &g.prefix))
            return false;
        if (net_fw_take_word(&p, "port")) {
            uint32_t first, last;
            if (g.protocol == NET_FW_PROTO_ANY || !net_fw_number(&p, 65535, &first) || first == 0)
                return false;
            last = first;
            if (*p == '-') {
                p++;
                if (!net_fw_number(&p, 65535, &last) || last < first)
                    return false;
            }
            if (*p != '\0' && *p != ' ' && *p != '\t')
                return false;
            g.port_first = (uint16_t)first;
            g.port_last = (uint16_t)last;
            p = net_fw_skip_spaces(p);
        }
    }
    if (net_fw_take_word(&p, "for") && !agent_take_duration(&p, &g.duration_s))
        return false;
    if (*p != '\0' || !agent_grant_valid(&g))
        return false;
    *out = g;
    return true;
}

/* The grant as the text agent_grant_parse reads (the duration as given:
 * the kernel's grants show what was asked, `expires_ms` when it ends).
 * At most `size` bytes with the '\0'; AGENT_GRANT_TEXT_MAX is enough. */
static inline void agent_grant_format(const struct agent_grant *g, char *out, size_t size)
{
    if (size == 0)
        return;
    char *p = out, *end = out + size - 1;
    if (g->kind == AGENT_GRANT_FOLDER) {
        p = net_fw_put_text(p, end, (g->rights & AGENT_RIGHT_WRITE) ? "write " : "read ");
        bool blank = false;
        for (size_t i = 0; i < FILE_PATH_MAX && g->path[i] != '\0'; i++)
            blank |= g->path[i] == ' ' || g->path[i] == '\t';
        if (blank)
            p = net_fw_put_text(p, end, "\"");
        for (size_t i = 0; i < FILE_PATH_MAX && g->path[i] != '\0' && p < end; i++)
            *p++ = g->path[i];
        if (blank)
            p = net_fw_put_text(p, end, "\"");
    } else {
        p = net_fw_put_text(p, end, g->protocol == NET_FW_PROTO_TCP ? "net tcp to " :
                                    g->protocol == NET_FW_PROTO_UDP ? "net udp to " :
                                                                      "net any to ");
        if (g->prefix == 0) {
            p = net_fw_put_text(p, end, "any");
        } else {
            for (int i = 0; i < 4; i++) {
                if (i > 0)
                    p = net_fw_put_text(p, end, ".");
                p = net_fw_put_number(p, end, (g->peer >> (24 - 8 * i)) & 0xFF);
            }
            if (g->prefix != 32) {
                p = net_fw_put_text(p, end, "/");
                p = net_fw_put_number(p, end, g->prefix);
            }
        }
        if (g->protocol != NET_FW_PROTO_ANY) {
            p = net_fw_put_text(p, end, " port ");
            p = net_fw_put_number(p, end, g->port_first);
            if (g->port_last != g->port_first) {
                p = net_fw_put_text(p, end, "-");
                p = net_fw_put_number(p, end, g->port_last);
            }
        }
    }
    if (g->duration_s != 0) {
        uint32_t d = g->duration_s;
        const char *unit = "s";
        if (d % 86400 == 0) {
            d /= 86400;
            unit = "d";
        } else if (d % 3600 == 0) {
            d /= 3600;
            unit = "h";
        } else if (d % 60 == 0) {
            d /= 60;
            unit = "m";
        }
        p = net_fw_put_text(p, end, " for ");
        p = net_fw_put_number(p, end, d);
        p = net_fw_put_text(p, end, unit);
    }
    *p = '\0';
}

/* Does net grant `g` allow `protocol` to `peer`:`port` (port 0: a ping)? */
static inline bool agent_grant_net_fits(const struct agent_grant *g, uint8_t protocol,
                                        uint32_t peer, uint16_t port)
{
    if (g->kind != AGENT_GRANT_NET)
        return false;
    uint32_t mask = g->prefix == 0 ? 0 : g->prefix >= 32 ? 0xFFFFFFFFu
                                                         : ~(0xFFFFFFFFu >> g->prefix);
    if ((peer & mask) != g->peer)
        return false;
    if (g->protocol == NET_FW_PROTO_ANY)
        return true;
    return g->protocol == protocol && port >= g->port_first && port <= g->port_last;
}

#endif
