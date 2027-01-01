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
 *   AGENT_STOP_KEY (struct agent_stop_key *out) -> 0     root, the person
 *                 What Ctrl+Alt+Pause did (K434): how many presses were
 *                 handled since boot, when the last one was and how many
 *                 agents it paused. The desktop shows a notice when the
 *                 count moves. For root and the person logged in (who
 *                 pressed it); -EPERM for anyone else and for an agent.
 *
 *   AGENT_SERVICE_REFUSED (const struct agent_service_refusal *r) -> 0
 *                 (K1433)                           the system's services
 *                 A service refused an agent's request: the refusal goes
 *                 into the agent's action record (kind
 *                 AGENT_RECORD_SERVICE, rule AGENT_RULE_SERVICE), as the
 *                 kernel's own refusals do. Only process 1, a boot image
 *                 program initk started as a service, and the person's
 *                 transfer service (/bin/transferk); never an agent's
 *                 program (-EPERM, recorded as AGENT_RULE_NOT_AN_AGENTS),
 *                 -EPERM for every other caller. The agent and pid must be
 *                 those the kernel stamped on a message the caller took
 *                 off a port (SYS_PORT_RECEIVE_WHO), one record per
 *                 message, among its last 16 agents' messages: else
 *                 -ENOENT - a service can't write into the record of an
 *                 agent that asked it nothing. The record's target is
 *                 "SERVICE: what" with the caller's program name from the
 *                 kernel, its detail the rule text. -EINVAL: a wrong
 *                 version, reserved not 0, a result not -4095..-1, or a
 *                 text empty, not '\0'-ended or not plain to read
 *                 (agent_shown_text_ok). -ESRCH: the agent is gone.
 *
 * ASKING THE PERSON (TK5b, docs/AGENTS.md section 2.4). An agent that
 * needs a right it lacks asks for it; the person answers in a system
 * dialog (the desktop starts /bin/portalk for it), or with `agents
 * answer`. Nothing is granted unless a person says so.
 *
 *   AGENT_ASK     (const struct agent_ask *ask) -> question id      the agent
 *                 Ask the person for one grant, with a reason in the
 *                 agent's own words (shown as such). One question waits
 *                 at a time per agent; it is answered, or ends unanswered
 *                 after AGENT_ASK_WAIT_MS, or when the agent is stopped.
 *                 -EPERM not an agent, -EINVAL a bad grant or reason,
 *                 -EBUSY one is waiting, -EAGAIN too soon after one that
 *                 wasn't granted (denied or unanswered): AGENT_ASK_QUIET_MS,
 *                 doubled for each such question in a row up to 64 times,
 *                 so an agent can't keep putting windows in front of its
 *                 person; a grant starts it over.
 *   AGENT_QUESTIONS (struct agent_question *out, size_t max) -> how many
 *                 The questions the caller may see: root all, a person
 *                 their agents', an agent its own. Each agent's newest
 *                 (waiting or answered) is kept until it asks again.
 *   AGENT_ANSWER  (question id, uint32_t answer, uint32_t duration_s)
 *                 -> the new grant's id, or 0 (denied)          root, owner
 *                 AGENT_ANSWER_ALLOW gives the grant asked for, for
 *                 duration_s (0: until taken back; 1..AGENT_DURATION_MAX),
 *                 as AGENT_GRANT would - the folder resolved as the one
 *                 answering, who must reach it, and only if the path the
 *                 agent wrote (the one the person saw) is the folder's
 *                 real path: one that leads elsewhere (a link, "..") is
 *                 refused, -EXDEV. A grant that can't be made ends the
 *                 question as denied, saying why. AGENT_ANSWER_DENY
 *                 refuses; AGENT_ANSWER_DENY_SETTING refuses saying the
 *                 person's setting ([agents] requests = never) decided.
 *                 -ENOENT no such question, -EALREADY answered or ended,
 *                 -EPERM an agent (itself included) or another person.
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
#define AGENT_ASK       76u
#define AGENT_QUESTIONS 77u
#define AGENT_ANSWER    78u
#define AGENT_STOP_KEY  79u             /* K434 */
#define AGENT_SERVICE_REFUSED 80u       /* K1433 */
#define AGENT_FIRST     AGENT_CREATE
#define AGENT_LAST      80u

#define AGENT_REASON_MAX     200        /* with the '\0'                          */
#define AGENT_ASK_WAIT_MS    120000u    /* a question ends unanswered after this  */
#define AGENT_ASK_QUIET_MS   30000u     /* after one not granted, no new question
                                           for this, doubled each time in a row */
#define AGENT_ASK_VERSION    1u
#define AGENT_QUESTION_VERSION 1u

/* AGENT_ANSWER's `answer` */
#define AGENT_ANSWER_ALLOW         1u
#define AGENT_ANSWER_DENY          2u
#define AGENT_ANSWER_DENY_SETTING  3u   /* [agents] requests = never      */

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
/* Version 2 (K889): the record says which rule decided as a code too
 * (`rule`, AGENT_RULE_*), in the last 4 bytes that were detail's; the
 * size stays 256 and detail stays '\0'-ended within its 60 bytes, so a
 * version 1 reader still reads a whole string there. */
#define AGENT_RECORD_VERSION 2u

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

/* AGENT_SERVICE_REFUSED (K1433). */
#define AGENT_REFUSAL_VERSION  1u
#define AGENT_REFUSAL_WHAT_MAX 84       /* with the '\0'                          */
#define AGENT_REFUSAL_RULE_MAX 60       /* with the '\0' (= agent_record.detail)  */
struct agent_service_refusal {
    uint32_t version;           /* AGENT_REFUSAL_VERSION                        */
    uint32_t agent;             /* as the kernel stamped the message            */
    int64_t  pid;               /* the message's sender_pid                     */
    int32_t  result;            /* what the service answered (-EACCES...)       */
    uint32_t reserved;          /* 0                                            */
    char     what[AGENT_REFUSAL_WHAT_MAX];  /* what was asked, in words         */
    char     rule[AGENT_REFUSAL_RULE_MAX];  /* the rule that decided, in words  */
};
_Static_assert(sizeof(struct agent_service_refusal) == 168,
               "struct agent_service_refusal is ABI");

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
#define AGENT_RECORD_ASKED     14u  /* it asked the person (target: the grant;
                                       approval REQUIRED)                      */
#define AGENT_RECORD_ANSWERED  15u  /* the question ended (result 0 granted,
                                       -EACCES denied, -ETIMEDOUT nobody
                                       answered, -ECANCELED withdrawn;
                                       approval GRANTED, DENIED or REQUIRED) */
#define AGENT_RECORD_SERVICE   16u  /* a system service refused a request
                                       (target: "SERVICE: what"; K1433)      */

/* `approval`: whether a person was asked, and what they said (TK5b:
 * AGENT_ASK; a grant given through an answer says GRANTED). */
#define AGENT_APPROVAL_NONE        0u   /* no approval was asked for           */
#define AGENT_APPROVAL_REQUIRED    1u   /* asked for, not answered (yet)       */
#define AGENT_APPROVAL_GRANTED     2u   /* the person allowed it               */
#define AGENT_APPROVAL_DENIED      3u   /* the person (or their setting) said no */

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
    char     detail[60];        /* which rule decided, in words                 */
    uint32_t rule;              /* version 2: which rule decided (AGENT_RULE_*);
                                   0 for what no rule decided (a grant given) */
};
_Static_assert(sizeof(struct agent_record) == 256, "struct agent_record is ABI");
_Static_assert(__builtin_offsetof(struct agent_record, rule) == 252,
               "rule takes detail's last 4 bytes of version 1");

/* `rule`: which rule decided a refusal (or a closing), as a code a
 * program can act on without reading the words (docs/AI.md 3.1). New
 * codes are only ever added. */
#define AGENT_RULE_NONE             0u  /* nothing refused                       */
#define AGENT_RULE_REMOVED          1u  /* the agent is gone (removed)           */
#define AGENT_RULE_FOLDER_OUTSIDE   2u  /* outside its folder grants             */
#define AGENT_RULE_FOLDER_READ_ONLY 3u  /* its grant there is read-only          */
#define AGENT_RULE_NET_NO_GRANT     4u  /* no network grant (nor rule) at all    */
#define AGENT_RULE_NET_NOT_COVERED  5u  /* no grant or root's rule covers the peer */
#define AGENT_RULE_NET_BLOCK_RULE   6u  /* a block rule of root's                */
#define AGENT_RULE_NET_INCOMING     7u  /* an incoming peer no grant covers      */
#define AGENT_RULE_CALL_NOT_IN_LOT  8u  /* a call outside an agent's lot         */
#define AGENT_RULE_CONSOLE          9u  /* the console or a terminal: the person's */
#define AGENT_RULE_HANDLE_NOT_COVERED 10u /* a received handle no grant covers   */
#define AGENT_RULE_HANDLE_KIND      11u /* a received handle of a kind agents never hold */
#define AGENT_RULE_NOT_AN_AGENTS    12u /* an agent tried to make, change, start or
                                           answer for agents (itself included)  */
#define AGENT_RULE_OTHER_PROGRAM    13u /* a signal, priority or end for a program
                                           that is not the same agent's        */
#define AGENT_RULE_GRANT_GONE       14u /* closed: no grant covers it any more   */
#define AGENT_RULE_SERVICE          15u /* a system service's own rule (detail
                                           says which; K1433)                  */

static inline const char *agent_rule_name(uint32_t rule)
{
    switch (rule) {
    case AGENT_RULE_NONE:               return "none";
    case AGENT_RULE_REMOVED:            return "removed";
    case AGENT_RULE_FOLDER_OUTSIDE:     return "folder-outside";
    case AGENT_RULE_FOLDER_READ_ONLY:   return "folder-read-only";
    case AGENT_RULE_NET_NO_GRANT:       return "net-no-grant";
    case AGENT_RULE_NET_NOT_COVERED:    return "net-not-covered";
    case AGENT_RULE_NET_BLOCK_RULE:     return "net-block-rule";
    case AGENT_RULE_NET_INCOMING:       return "net-incoming";
    case AGENT_RULE_CALL_NOT_IN_LOT:    return "call-not-in-lot";
    case AGENT_RULE_CONSOLE:            return "console";
    case AGENT_RULE_HANDLE_NOT_COVERED: return "handle-not-covered";
    case AGENT_RULE_HANDLE_KIND:        return "handle-kind";
    case AGENT_RULE_NOT_AN_AGENTS:      return "not-an-agents";
    case AGENT_RULE_OTHER_PROGRAM:      return "other-program";
    case AGENT_RULE_GRANT_GONE:         return "grant-gone";
    case AGENT_RULE_SERVICE:            return "service";
    default:                            return "?";
    }
}

/* ---- the stop key (G8b, K434) --------------------------------------------- */

/* AGENT_STOP_KEY's answer. A press is handled by the kernel thread
 * `agents-stop` a moment after the key (docs/AGENTS.md section 5);
 * `rounds` moves when it has paused the agents, so a watcher that sees
 * it move can say at once what happened. Over every person's agents:
 * only the count, never another person's agent names. */
#define AGENT_STOP_KEY_VERSION 1u
struct agent_stop_key {
    uint32_t version;           /* AGENT_STOP_KEY_VERSION                       */
    uint32_t size;              /* sizeof(struct agent_stop_key) the kernel knows */
    uint64_t rounds;            /* presses handled since boot                   */
    uint64_t last_ms;           /* uptime when the last was handled; 0 none     */
    uint32_t last_paused;       /* agents the last one paused (0: none ran)     */
    uint32_t last_by;           /* the uid it was counted for (the person
                                   logged in, or root at the console)         */
};
_Static_assert(sizeof(struct agent_stop_key) == 32, "struct agent_stop_key is ABI");

/* ---- questions to the person (TK5b) --------------------------------------- */

struct agent_ask {
    uint32_t version;           /* AGENT_ASK_VERSION                            */
    uint32_t reserved;          /* 0                                            */
    struct agent_grant grant;   /* what it asks for (as for AGENT_GRANT; its
                                   duration_s is what it suggests)            */
    char     reason[AGENT_REASON_MAX];  /* why, in its own words; '\0'-ended,
                                   printable (no control characters)          */
};
_Static_assert(sizeof(struct agent_ask) == 544, "struct agent_ask is ABI");

/* `state` */
#define AGENT_QUESTION_WAITING   1u
#define AGENT_QUESTION_GRANTED   2u
#define AGENT_QUESTION_DENIED    3u
#define AGENT_QUESTION_EXPIRED   4u     /* nobody answered in time      */
#define AGENT_QUESTION_WITHDRAWN 5u     /* the agent was stopped         */

struct agent_question {
    uint32_t version;           /* AGENT_QUESTION_VERSION                       */
    uint32_t size;              /* sizeof(struct agent_question) the kernel knows */
    uint32_t id;                /* the question's (never 0, never reused)       */
    uint32_t agent;             /* the agent's id                               */
    uint32_t owner_uid;         /* the person it acts for (who is asked)        */
    uint32_t state;             /* AGENT_QUESTION_*                             */
    char     agent_name[AGENT_NAME_MAX];
    uint64_t asked_ms;          /* uptime                                       */
    uint64_t ends_ms;           /* WAITING: when it ends unanswered             */
    uint64_t answered_ms;       /* 0: not answered                              */
    uint32_t answered_by;       /* uid                                          */
    uint32_t grant_id;          /* GRANTED: the grant it became                 */
    int64_t  pid;               /* the program that asked                       */
    struct agent_grant grant;   /* what was asked for                           */
    char     reason[AGENT_REASON_MAX];
    char     detail[64];        /* how it ended, in words                       */
};
_Static_assert(sizeof(struct agent_question) == 696, "struct agent_question is ABI");

static inline const char *agent_question_state_name(uint32_t state)
{
    switch (state) {
    case AGENT_QUESTION_WAITING:   return "waiting";
    case AGENT_QUESTION_GRANTED:   return "granted";
    case AGENT_QUESTION_DENIED:    return "denied";
    case AGENT_QUESTION_EXPIRED:   return "expired";
    case AGENT_QUESTION_WITHDRAWN: return "withdrawn";
    default:                       return "?";
    }
}

/* A code point a person can't see as written (K889; agent_reason_ok):
 * controls (C0, DEL, C1), line and paragraph separators, characters that
 * show nothing (soft hyphen, the grapheme joiner, the Hangul and Khmer
 * fillers, the Mongolian selectors, zero widths, the invisible operators,
 * variation selectors, the BOM, tags, the musical format marks), the
 * marks that turn text around (U+061C, U+200E/F, U+202A-E, U+2066-9 and
 * the deprecated U+206A-F), the interlinear annotation marks and the
 * specials U+FFF0-FFFB, and the noncharacters. */
static inline bool agent_reason_hidden(uint32_t c)
{
    if (c < 0x20 || (c >= 0x7F && c <= 0x9F))
        return true;                                    /* C0, DEL, C1 */
    if ((c & 0xFFFE) == 0xFFFE || (c >= 0xFDD0 && c <= 0xFDEF))
        return true;                                    /* noncharacters */
    return c == 0x00AD || c == 0x034F || c == 0x061C ||
           c == 0x115F || c == 0x1160 || c == 0x17B4 || c == 0x17B5 ||
           (c >= 0x180B && c <= 0x180F) ||
           (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) ||
           (c >= 0x2060 && c <= 0x206F) || c == 0x3164 ||
           (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF || c == 0xFFA0 ||
           (c >= 0xFFF0 && c <= 0xFFFB) ||
           (c >= 0x1D173 && c <= 0x1D17A) ||
           (c >= 0xE0000 && c <= 0xE007F) || (c >= 0xE0100 && c <= 0xE01EF);
}

/* A reason the kernel takes: '\0'-ended within AGENT_REASON_MAX, not
 * empty, well-formed UTF-8 decoded strictly (no overlong forms - C0 8A,
 * F0 82 80 AE would hide a newline or a U+202E -, no surrogates, nothing
 * past U+10FFFF, no stray or missing continuation bytes), and no code
 * point agent_reason_hidden names: it is shown to a person and written
 * to a log, so it must read as it is (K889, and its review).
 * agent_shown_text_ok is the same rule for any text of up to `max` bytes:
 * AGENT_ASK holds the folder it asks for to it too (audit 8, K988), so
 * the path the person is asked to allow reads as it is - no zero-width
 * or direction marks. */
static inline bool agent_shown_text_ok(const char *text, size_t max)
{
    const unsigned char *u = (const unsigned char *)text;
    size_t n = 0;
    while (n < max && u[n] != '\0') {
        unsigned char b = u[n];
        uint32_t c;
        size_t length;
        unsigned char low = 0x80, high = 0xBF;          /* the second byte's range */
        if (b < 0x80) {
            c = b;
            length = 1;
        } else if (b >= 0xC2 && b <= 0xDF) {            /* C0, C1: overlong */
            c = b & 0x1Fu;
            length = 2;
        } else if (b >= 0xE0 && b <= 0xEF) {
            c = b & 0x0Fu;
            length = 3;
            if (b == 0xE0)
                low = 0xA0;                             /* overlong below U+0800 */
            else if (b == 0xED)
                high = 0x9F;                            /* U+D800-DFFF: surrogates */
        } else if (b >= 0xF0 && b <= 0xF4) {
            c = b & 0x07u;
            length = 4;
            if (b == 0xF0)
                low = 0x90;                             /* overlong below U+10000 */
            else if (b == 0xF4)
                high = 0x8F;                            /* past U+10FFFF */
        } else {
            return false;                               /* a stray continuation, F5-FF */
        }
        for (size_t k = 1; k < length; k++) {
            if (n + k >= max)
                return false;
            unsigned char t = u[n + k];                 /* '\0' fails the range too */
            if (t < (k == 1 ? low : 0x80) || t > (k == 1 ? high : 0xBF))
                return false;
            c = (c << 6) | (t & 0x3Fu);
        }
        if (agent_reason_hidden(c))
            return false;
        n += length;
    }
    return n > 0 && n < max;
}

static inline bool agent_reason_ok(const char *reason)
{
    return agent_shown_text_ok(reason, AGENT_REASON_MAX);
}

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
    case AGENT_RECORD_ASKED:   return "asked";
    case AGENT_RECORD_ANSWERED: return "answered";
    case AGENT_RECORD_SERVICE: return "service";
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

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct agent_spawn) == 32, "ABI");

#endif
