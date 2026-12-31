/*
 * agents.h - AGENTS in the kernel: an identity separate from accounts,
 * its grants, its action records (G8; docs/AGENTS.md has the model, the
 * contracts and what a person sees; abi/agent.h the system call).
 *
 * THE IDENTITY. An agent is an entry in the kernel's registry (agents.c):
 * an id, a name, the person it acts for (its owner), when and by whom it
 * was made, its state. A program started as an agent (AGENT_SPAWN, or a
 * kernel caller of process_spawn_agent) carries the id in its credentials
 * (struct cred.agent, proc/cred.h), and so does every program it starts
 * (process.c, spawn: inherited whatever the call asks, and a program of
 * one agent can't start another's: -EPERM). No system call sets or
 * clears it. The program keeps the owner's uid - files it makes are the
 * owner's - but every check below asks the agent's grants as well. An
 * agent's owner is always a person (never root, never a service): an
 * agent can never hold root's powers.
 *
 * THE CHECKS (each one load and branch when cred.agent is 0, the common
 * case - measured by the security.records benchmark):
 *   files    fs/vfs.c's permission checks call agent_file_check(): the
 *            resolved place (the file system and the path inside it,
 *            links already followed, ".." already taken) must lie beneath
 *            a folder grant ON THE SAME FILE SYSTEM - so a link, a "..",
 *            a bind or a mount leading out is refused, whatever its
 *            spelling - with the write right for any change. Reading the
 *            boot image (/bin, /res) is always allowed: the programs.
 *   network  net/netaccess.c refuses a socket to an agent without a
 *            network grant; the firewall (net/firewall.c) decides each
 *            connection and datagram to an address: root's block rules,
 *            root's "allow out ... agent NAME" rules, then the agent's
 *            own network grants (agent_net_granted). Nothing else.
 *   calls    syscall.c asks agent_syscall_gate() before every system call
 *            of an agent's program: those outside an agent's lot (the
 *            screen, input, services, disks, sessions...) are -EACCES.
 *   others   a program of an agent may signal, suspend or end only
 *            programs of the same agent (agent_may_touch).
 * Every refusal is an action record (below).
 *
 * LOCKING. One spinlock, agents_lock: a leaf (nothing is called with it
 * held but the record ring's own code), so the checks may run under a
 * file system's lock, the firewall's or the process lock.
 */
#ifndef SECURITY_AGENTS_H
#define SECURITY_AGENTS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/agent.h"
#include "proc/cred.h"

struct filesystem;
struct process;

/* The calling thread's agent (0: none). */
uint32_t agent_current(void);

/* May a program acting as `caller` signal, suspend or end one acting as
 * `target`? Not an agent: as before (its own rules decide). An agent:
 * only programs of the same agent. */
static inline bool agent_may_touch(const struct cred *caller, const struct cred *target)
{
    return caller->agent == 0 || caller->agent == target->agent;
}

/* fs/vfs.c, lock held: may `c` (c->agent != 0) read, or with `write`
 * change, `relative` on `fs`? 0, or -EACCES (recorded). */
int  agent_file_check(const struct cred *c, struct filesystem *fs, const char *relative,
                      bool write);

/* net/netaccess.c, at a socket or a ping: 0, or -EACCES when agent
 * `agent` holds no network grant and no rule of root's names it
 * (recorded, with `what`). */
int  agent_net_socket(uint32_t agent, const char *what);
/* proc/syscall.c, PORT_RECEIVE into a program of `agent`: 0 if the
 * attached object is covered by its grants now, or -EACCES (recorded) -
 * a handle parked in a port queue must not outlive a revocation. */
struct kobject;
int  agent_received_handle_check(uint32_t agent, struct kobject *object, uint32_t rights);
/* FILE_OPEN for a program of `agent` (K889): how many of its grants were
 * taken back so far (UINT64_MAX: no such agent) - read before the open;
 * then, with the process's agent_map_lock held up to the handle's install
 * (a revocation's closing takes it too), agent_open_recheck: 0 if none
 * was taken back since `before` or the grants left still cover the file;
 * else -EACCES, recorded - the revocation's closing ran in between and
 * would never see this handle. */
struct vfs_file;
uint64_t agent_revocations(uint32_t agent);
int  agent_open_recheck(uint32_t agent, uint64_t before, struct vfs_file *file, bool write);
/* proc/process.c, a standard handle handed to a new program of `agent`
 * (K990), under the child's agent_map_lock before its install: 0 if no
 * grant was taken back since `before` (with `counted`; without, it is
 * always judged) or the grants left still cover it (files; sockets by
 * where they lead); else -EACCES, recorded. Other kinds always pass. */
int  agent_inherited_handle_check(uint32_t agent, bool counted, uint64_t before,
                                  struct kobject *object, uint32_t rights);
/* Incoming network traffic for a program of `agent` (K889; agents.c,
 * INCOMING): may this peer reach it? No lock but leaves taken (inet_lock
 * may be held). The refusal's record (no lock held): `count` refusals on
 * that socket so far. */
bool agent_net_incoming_ok(uint32_t agent, uint8_t adapter, uint8_t protocol, uint32_t peer,
                           uint16_t peer_port, uint16_t local_port);
void agent_net_incoming_refused(uint32_t agent, uint8_t protocol, uint32_t peer,
                                uint16_t peer_port, uint16_t local_port, uint32_t count);
/* The same for a refusal that is not the calling thread's (a SYN to an
 * agent's listener, recorded later by the inet thread: fresh review r2 of
 * K1071): the socket's owner `uid` and `pid` go in the record. Thread
 * context, no lock held (it reads the clock). */
void agent_net_incoming_refused_for(uint32_t agent, uint8_t protocol, uint32_t peer,
                                    uint16_t peer_port, uint16_t local_port, uint32_t count,
                                    int64_t pid, uint32_t uid);
/* net/firewall.c, after root's rules for the agent said nothing: does a
 * network grant of `agent` allow it? Counted as the grant's use.
 * `name_out` (AGENT_NAME_MAX, may be NULL): the agent's name, for the
 * firewall's own rules. */
bool agent_net_granted(uint32_t agent, uint8_t protocol, uint32_t destination, uint16_t port);
/* Its name (false: no such agent). For the firewall's agent rules. */
bool agent_name_of(uint32_t agent, char out[AGENT_NAME_MAX]);
/* The firewall refused it: an action record. */
void agent_net_refused(uint32_t agent, uint8_t protocol, uint32_t destination, uint16_t port,
                       uint32_t rule, const char *why);

/* A refused attempt of agent `agent` (0: nothing done) at what only a
 * person or root may: an action record, result -EPERM, with the rule
 * (AGENT_RULE_*). K889: before, these were bare -EPERM, unseen. */
void agent_control_refused(uint32_t agent, uint32_t rule, const char *target,
                           const char *detail);
/* `caller` (an agent's program; else nothing) was refused a signal, a
 * priority, a suspend, a band or an end for process `target_pid`, not
 * the same agent's (agent_may_touch): recorded. No lock may be held but
 * sleeping ones (it takes agents_lock and wakes the log writer). */
void agent_touch_refused(const struct cred *caller, int64_t target_pid, const char *what);

/* proc/syscall.c, before every system call of a program whose cred has
 * an agent: 0, or -EACCES (recorded). `a1`: the call's first argument
 * (the operation, for calls that have them). */
int  agent_syscall_gate(uint32_t agent, uint64_t number, uint64_t a1);

/* proc/process.c, spawning a program as `cred` (cred->agent != 0):
 * 0, -ESRCH (no such agent: it was removed), -EPERM (cred is not its
 * owner's account), -ECANCELED (stopped). And, under the process lock,
 * whether its programs are paused now (a new one starts held by the
 * pause, K980). */
int  agent_spawn_check(const struct cred *cred);
bool agent_paused(uint32_t agent);

/* SYS_SECURITY's AGENT_* operations (security/service.c passes them on). */
int64_t agent_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* ---- the kernel's own interface (the system call, the tests, the bench) --
 * `by`: the uid acting (the checks of who may are the system call's). */
int     agent_create(const char *name, uint32_t owner, uint32_t by, uint32_t *id_out);
int     agent_remove(uint32_t id, uint32_t by);
int64_t agent_grant_add(uint32_t id, const struct agent_grant *grant, uint32_t by);
int     agent_revoke(uint32_t id, uint32_t grant_id, uint32_t by);
int     agent_set_paused(uint32_t id, bool pause, uint32_t by);
/* The stop key (G8b): Ctrl+Alt+Pause pauses every active agent, from a
 * kernel thread woken by the input hub (docs/AGENTS.md section 5).
 * Started once at boot (after the secure screen); 0 or -ENOMEM. The
 * tests: how many presses there were, and how many were handled. */
int      agents_stop_key_start(void);
uint64_t agents_stop_key_presses(void);
uint64_t agents_stop_key_rounds(void);
/* AGENT_STOP_KEY (K434): may `me` read it (root, the person logged in;
 * never an agent: 0 or -EPERM), and the answer. */
int      agents_stop_key_may_read(const struct cred *me);
void     agents_stop_key_status(struct agent_stop_key *out);
long    agent_stop(uint32_t id, uint32_t by);
/* Note a program started as it (AGENT_SPAWN's record). */
void    agent_started(uint32_t id, int64_t pid, const char *path, uint32_t by);
/* The account `owner` was deleted (proc/accounts.c, K889): its agents are
 * stopped and removed, recorded as done by `by` - an agent must not
 * outlive its person, nor act for whoever gets the uid next. How many. */
size_t  agents_owner_gone(uint32_t owner, uint32_t by);
/* A new account got uid `owner` (proc/accounts.c): agents may be made for
 * it again (agents_owner_gone marked it). */
void    agents_owner_new(uint32_t owner);
int     agent_info_get(uint32_t id, struct agent_info *out);
/* Its grants, its records with seq > after: how many there are / were
 * copied. -ESRCH: no such agent. */
long    agent_grants_copy(uint32_t id, struct agent_grant *out, size_t max);
long    agent_records_copy(uint32_t id, struct agent_record *out, size_t max, uint64_t after);
/* The owner of `id` (false: none). */
bool    agent_owner(uint32_t id, uint32_t *owner_out);
/* Questions to the person (TK5b; abi/agent.h AGENT_ASK, AGENT_QUESTIONS,
 * AGENT_ANSWER), as the system call does them for caller `me`. */
int64_t agent_ask(const struct cred *me, const struct agent_ask *ask);
long    agent_questions_copy(const struct cred *me, struct agent_question *out, size_t max);
int64_t agent_answer(const struct cred *me, uint32_t question, uint32_t answer,
                     uint32_t duration_s);
/* How long a question waits, and the quiet after a denial (ms; the
 * tests shorten them). */
extern uint64_t agents_ask_wait_ms;
extern uint64_t agents_ask_quiet_ms;

/* ---- writing the records to the security store (service.c, events.c) --
 * The next lines of one agent's records not yet in its log file (whole
 * lines, at most `size` bytes): the bytes, and the file's name in
 * `name` (agent-UID-NAME.log), the agent in *agent_out and the seq of the
 * last record in *last_out. 0: nothing waiting. */
size_t agents_records_pending(char *out, size_t size, char *name, size_t name_size,
                              uint32_t *agent_out, uint64_t *last_out);
void   agents_records_written(uint32_t agent, uint64_t last);

/* This boot's tag in every record line (boot=, K889): random, fixed for
 * the boot, never 0. */
uint64_t agents_boot_tag(void);

/* For tests: the records' lines exactly as the log file gets them. */
size_t agent_record_format(const struct agent_record *r, const char *name, char *out,
                           size_t size);

/* AGENT_SPAWN's first step: a stopped agent becomes active again (a
 * paused one stays paused). */
void agent_may_run_again(uint32_t id);

/* For tests (audit 8, K982): a one-shot hook agent_remove calls between
 * its stop and its removal. */
void agents_test_remove_hook(void (*hook)(uint32_t id));
/* For tests (K989): the "records lost" notice agents_records_pending
 * starts with, into `size` (> 1) bytes; its length (< size). */
size_t agents_test_lost_notice(char *out, size_t size, uint64_t lost, const char *name);
/* For tests: called by the expiry thread between its look for the next
 * grant to end and its wait (NULL: none). */
void agents_set_expiry_gap_hook_for_tests(void (*hook)(void));

#endif
