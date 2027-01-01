/*
 * agents.c - the agent registry, its grants, its checks and its action
 * records. See agents.h; docs/AGENTS.md is the model and what a person
 * sees; abi/agent.h the system call.
 *
 * THE REGISTRY. AGENTS_MAX slots of struct agent (allocated when made).
 * An agent's id is its slot and a generation ((generation << 5) | slot):
 * a removed agent's id is never given to another, so a program still
 * carrying it (being ended) matches nothing and is refused everything -
 * fail closed. A removed agent keeps its slot until its records are in
 * its log file (or there is no store to write them to).
 *
 * GRANTS are kept as given, plus, for a folder, WHERE it is: the file
 * system and the path inside it (fs/vfs.h vfs_place), with that file
 * system's mount serial - a disk unmounted and mounted again, or another
 * one mounted there, is not the granted folder any more (the grant then
 * allows nothing until it is given again). A check compares the place
 * the VFS resolved for the operation with each grant's: same file system,
 * path inside the folder. Nothing a program spells can change that place
 * (agents.h, THE CHECKS).
 *
 * RECORDS (FR-12, FR-18). Each agent has its own ring of
 * AGENT_RECORDS_KEPT records in memory, and its own log file in the
 * security store, Kovalen/System/agent-UID-NAME.log, which the security
 * service appends to (service.c asks agents_records_pending). A flood of
 * refusals - an agent banging on a locked door - fills only its own ring
 * and its own file: it can't push another agent's records, or the
 * security log's events, out of memory or off the disk (the quota per
 * principal). What its own flood pushed out before it was written is
 * counted (records_lost) and said in the file.
 *
 * REVOCATION. Taking a grant back (AGENT_REVOKE, a timed grant ending,
 * AGENT_REMOVE) is final for every new operation at once: the next check
 * no longer finds it. Then its programs' open files and sockets that the
 * remaining grants don't cover are CLOSED (close_uncovered): a program
 * that kept a file open can't go on reading it. An operation already
 * inside the kernel on that handle finishes (it holds its own reference).
 * Its programs' MAPPINGS of files are ended the same way (K430,
 * close_mappings): the program's next touch there faults, as at any
 * address nothing maps.
 *
 * THE STOP KEY (G8b, docs/AI.md 3.1: the person can pause any agent
 * without its cooperation). Ctrl+Alt+Pause is caught by the input hub
 * before any program sees it (input/input.c) and calls stop_key_pressed
 * in the keyboard's interrupt; that only counts the press and wakes the
 * "agents-stop" kernel thread, which pauses every active agent through
 * the same path as `agents pause` (set_paused), each with a record, then
 * leaves a kernel log line and one security event. Resuming is the
 * person's choice, agent by agent (`agents resume NAME`).
 *
 * THE CONSOLE (G8b). An agent may write to the console it was started
 * on, but not read what the person types there (only redirected input:
 * a pipe or a file it was handed), not change the console's mode (which
 * would switch off Ctrl+C, the person's way to stop it, or echo), and
 * not read or type into a terminal window: console_refusal, in the gate.
 */
#include "security/agent_private.h"
#include "security/agents.h"
#include "security/security.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/accounts.h"
#include "proc/syscall_spawn.h"
#include "proc/object.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "fs/vfs.h"
#include "net/inet.h"
#include "net/firewall.h"
#include "mm/kheap.h"
#include "mm/page_cache.h"
#include "mm/memory.h"
#include "lib/time.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "abi/syscall.h"
#include "abi/security.h"
#include "abi/process.h"
#include "abi/signal.h"
#include "abi/clock.h"
#include "abi/log.h"
#include "abi/accountservice.h"
#include "abi/pipe.h"
#include "abi/socket.h"
#include "abi/input.h"
#include "input/input.h"
#include "session/session.h"

#define SLOT_BITS   5
_Static_assert((1u << SLOT_BITS) == AGENTS_MAX, "an id's slot bits hold AGENTS_MAX");

struct kgrant {
    struct agent_grant g;
    /* FOLDER: where it is (fs/vfs.h vfs_place). `fs` is only compared,
     * never followed, unless the serial matches the live one the VFS
     * handed the check. */
    struct filesystem *fs;
    uint64_t           serial;
    bool               ignore_case;
    char               relative[FILE_PATH_MAX];
};

struct agent {
    uint32_t id;
    char     name[AGENT_NAME_MAX];
    uint32_t owner, owner_gid, created_by;
    int64_t  created;
    uint64_t created_ms;
    uint32_t state;
    bool     removed;
    struct kgrant grants[AGENT_GRANTS_MAX];
    uint32_t grant_count;
    uint32_t next_grant;
    uint32_t net_grants;            /* of grant_count, network ones       */
    uint32_t timed;                 /* of grant_count, ending ones        */
    /* Grants taken back so far (revoked, ended, removed): an open that
     * read it before its check and finds it moved at its handle's
     * install looks again (agent_open_recheck, K889). */
    uint64_t revocations;
    /* The records: made counts all ever made, written those in the file;
     * ring[n % AGENT_RECORDS_KEPT] is the n-th. */
    struct agent_record ring[AGENT_RECORDS_KEPT];
    uint64_t made, written, lost, refusals, last_seq;
    /* Its newest question to the person (TK5b; id 0: none yet), kept
     * until it asks again. `answering`: an AGENT_ANSWER is giving the
     * grant (it can't end meanwhile). After a question not granted, no
     * new one before quiet_until (uptime); quiet_level counts those in a
     * row (each doubles the wait; a grant starts it over). */
    struct agent_question question;
    bool     answering;
    uint64_t quiet_until;
    uint32_t quiet_level;
};

static struct spinlock agents_lock = SPINLOCK_INIT("agents");
static struct agent   *slots[AGENTS_MAX];
static uint32_t        generations[AGENTS_MAX];
static uint64_t        next_record_seq = 1;
static uint32_t        log_cursor;          /* round robin for the writer */
/* Changes (create, grant, revoke, remove) one at a time, so a revocation's
 * closing of handles never races a new grant's. Never held by a check. */
static struct mutex    control_mutex = MUTEX_INIT(control_mutex, "agent control");
/* Pause and resume one at a time (a state flip and its walk), apart from
 * control_mutex (audit 8, K991): a revocation's closing holds
 * control_mutex while it waits for each of the agent's programs'
 * agent_map_lock, which the agent itself holds across a file map or a
 * receive that may fault on a slow or pulled disk - so the stop key,
 * waiting for control_mutex, waited on the agent it was meant to stop.
 * The pause takes no lock an agent can hold: only this, agents_lock and
 * the process lock. */
static struct mutex    pause_mutex = MUTEX_INIT(pause_mutex, "agent pause"); /* pause, resume, stop (K991) */
/* The thread that ends timed grants. */
static struct wait_queue expiry_queue = WAIT_QUEUE_INIT(expiry_queue, "agent grants ending");
static bool            expiry_started;
static struct spinlock expiry_lock = SPINLOCK_INIT("agent grants ending");
/* Raised by every kick (expiry_lock): the thread reads it before it looks
 * for the next end and waits only if no kick came meanwhile - a grant
 * added between its look and its wait is never missed (review of K938). */
static uint64_t        expiry_seq;
/* Test hook: called by the thread between its look and its wait. */
static void (*expiry_gap_hook)(void);
/* Questions to the person (TK5b): their ids, and how long they wait. */
static uint32_t        next_question = 1;
uint64_t agents_ask_wait_ms = AGENT_ASK_WAIT_MS;
uint64_t agents_ask_quiet_ms = AGENT_ASK_QUIET_MS;

static const char *right_name(uint32_t right)
{
    if (right & AGENT_RIGHT_WRITE)
        return "write";
    if (right & AGENT_RIGHT_READ)
        return "read";
    if (right & AGENT_RIGHT_NET)
        return "net";
    if (right & AGENT_RIGHT_CALL)
        return "call";
    if (right & AGENT_RIGHT_CONTROL)
        return "control";
    return "none";
}

/* Lock held. The live agent with this id, or NULL. */
static struct agent *lookup_locked(uint32_t id)
{
    if (id == 0)
        return NULL;
    struct agent *a = slots[id & (AGENTS_MAX - 1)];
    return a != NULL && a->id == id && !a->removed ? a : NULL;
}

uint32_t agent_current(void)
{
    struct thread *t = thread_current();
    return t != NULL ? t->cred.agent : 0;
}

/* Control characters out (they would make a second line in a log file),
 * '"' too (the log's quotes). */
static void clean_copy(char *out, size_t size, const char *in)
{
    size_t i = 0;
    for (; in != NULL && in[i] != '\0' && i + 1 < size; i++)
        out[i] = (unsigned char)in[i] < 0x20 || in[i] == 0x7f || in[i] == '"' ? '?' : in[i];
    out[i] = '\0';
}

/*
 * Lock held: a record for `a`. The time is read by the caller, before
 * the lock (a clock read under a spinlock only makes it longer). A record
 * that would push out one not yet written counts as lost from memory.
 */
static void record_locked(struct agent *a, uint32_t kind, uint32_t right, int32_t result,
                          uint32_t grant, int64_t pid, uint32_t uid, const char *target,
                          const char *detail, int64_t time_s, uint64_t uptime_ms)
{
    if (a->made - a->written >= AGENT_RECORDS_KEPT)
        a->lost++;
    struct agent_record *r = &a->ring[a->made % AGENT_RECORDS_KEPT];
    memset(r, 0, sizeof *r);
    r->seq = next_record_seq++;
    r->time = time_s;
    r->uptime_ms = uptime_ms;
    r->version = AGENT_RECORD_VERSION;
    r->agent = a->id;
    r->uid = uid;
    r->kind = kind;
    r->pid = pid;
    r->right = right;
    r->result = result;
    r->approval = AGENT_APPROVAL_NONE;
    r->grant = grant;
    clean_copy(r->target, sizeof r->target, target);
    clean_copy(r->detail, sizeof r->detail, detail);
    a->made++;
    a->last_seq = r->seq;
    if (result < 0)
        a->refusals++;
}

static int64_t clock_now(uint64_t *uptime_ms)
{
    int64_t now;
    *uptime_ms = timer_uptime_ms();
    return time_now(&now) ? now : 0;
}

static int64_t current_pid(void)
{
    struct process *p = process_current();
    return p != NULL ? process_pid(p) : 0;
}

/* A record for agent `id`, taking the lock (and waking the log writer). */
/* A record for something an agent's program did (or asked for) that is
 * not the calling thread's: its own pid and uid (the net/socket.c SYN
 * records the inet thread writes). */
static void record_for(uint32_t id, uint32_t kind, uint32_t right, int32_t result,
                       uint32_t rule, uint32_t grant, int64_t pid, uint32_t uid,
                       const char *target, const char *detail);

static void record(uint32_t id, uint32_t kind, uint32_t right, int32_t result, uint32_t rule,
                   uint32_t grant, uint32_t uid, const char *target, const char *detail)
{
    record_for(id, kind, right, result, rule, grant, current_pid(), uid, target, detail);
}

static void record_for(uint32_t id, uint32_t kind, uint32_t right, int32_t result,
                       uint32_t rule, uint32_t grant, int64_t pid, uint32_t uid,
                       const char *target, const char *detail)
{
    uint64_t up;
    int64_t when = clock_now(&up);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = slots[id & (AGENTS_MAX - 1)];
    if (a != NULL && a->id == id) {
        record_locked(a, kind, right, result, grant, pid, uid, target, detail, when, up);
        a->ring[(a->made - 1) % AGENT_RECORDS_KEPT].rule = rule;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    security_service_kick();
}

/* ------------------------------------------------------------- folders -- */

static char fold(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Is `path` the folder `dir` or inside it (paths inside one file system,
 * no leading '/', "" the root)? Case folded on a file system whose names
 * ignore case: there "Docs" is the folder "docs" (an alias spelled
 * otherwise - an 8.3 name - only makes the check refuse, never allow). */
static bool within(const char *path, const char *dir, bool ignore_case)
{
    size_t n = strlen(dir);
    if (n == 0)
        return true;                    /* the file system's root */
    for (size_t i = 0; i < n; i++) {
        char a = path[i], b = dir[i];
        if (a == '\0')
            return false;
        if (ignore_case ? fold(a) != fold(b) : a != b)
            return false;
    }
    return path[n] == '\0' || path[n] == '/';
}

/* The boot image (/bin, /res): what every program needs to run, and
 * nobody's data. Read-only, so reading it is always allowed. */
static bool system_image(const struct filesystem *fs)
{
    return fs->read_only && fs->type != NULL && strcmp(fs->type, "bootfs") == 0;
}

/* Lock held: the grant of `a` that allows it (index), -1 none; with
 * *read_only set when only a read grant covered a write. */
static int folder_grant_locked(struct agent *a, const struct filesystem *fs, uint64_t serial,
                               const char *relative, bool write, uint64_t now,
                               bool *read_only)
{
    *read_only = false;
    /* Audit 17 F5: a folder the system keeps for the person that names
     * files from everywhere (Search's index) is no grant's
     * (security/agent_private.h). Case folded where some file system the
     * path crosses could ignore case: refusing more is the safe side. */
    if (agent_private_path(relative, true))
        return -1;
    for (uint32_t i = 0; i < a->grant_count; i++) {
        struct kgrant *k = &a->grants[i];
        if (k->g.kind != AGENT_GRANT_FOLDER || k->fs != fs || k->serial != serial)
            continue;
        if (k->g.expires_ms != 0 && now >= k->g.expires_ms)
            continue;
        if (!within(relative, k->relative, k->ignore_case))
            continue;
        if (write && !(k->g.rights & AGENT_RIGHT_WRITE)) {
            *read_only = true;
            continue;
        }
        return (int)i;
    }
    return -1;
}

int agent_file_check(const struct cred *c, struct filesystem *fs, const char *relative,
                     bool write)
{
    if (!write && system_image(fs))
        return 0;
    uint64_t serial = fs->serial;       /* the caller holds fs->lock */
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(c->agent);
    bool timed = a != NULL && a->timed > 0;
    spin_unlock_irqrestore(&agents_lock, flags);
    uint64_t now = timed ? timer_uptime_ms() : 0;

    flags = spin_lock_irqsave(&agents_lock);
    a = lookup_locked(c->agent);
    bool read_only = false;
    int found = a != NULL ? folder_grant_locked(a, fs, serial, relative, write, now, &read_only)
                          : -1;
    spin_unlock_irqrestore(&agents_lock, flags);
    int alias = 0;
    if (found >= 0) {
        /* The private folders by what a path reaches, not only how it
         * is spelled (audit 17 review M-1, K1691): "SEARCH~1" on FAT is
         * ".search". Asked only once a grant would allow (review M-2,
         * K1702: a refused operation pays nothing for it), with no
         * spinlock held (it calls the driver); an answer it can't give
         * refuses. Then the grants again, and the use counted: one may
         * have been taken back meanwhile. */
        alias = vfs_private_alias_locked(fs, relative);
        flags = spin_lock_irqsave(&agents_lock);
        a = lookup_locked(c->agent);
        found = a != NULL && alias == 0
              ? folder_grant_locked(a, fs, serial, relative, write, now, &read_only) : -1;
        if (found >= 0) {
            a->grants[found].g.uses++;
            if (now != 0)
                a->grants[found].g.last_used_ms = now;
        }
        spin_unlock_irqrestore(&agents_lock, flags);
        if (found >= 0)
            return 0;
    }
    /* Refused: the record says where and by which rule. The place is
     * named as the VFS saw it: the volume and the path inside it. */
    char target[sizeof ((struct agent_record *)0)->target];
    ksnprintf(target, sizeof target, "%s:/%s", fs->type != NULL ? fs->type : "?", relative);
    bool private_place = agent_private_path(relative, true);
    record(c->agent, AGENT_RECORD_FILE, write ? AGENT_RIGHT_WRITE : AGENT_RIGHT_READ, -EACCES,
           a == NULL ? AGENT_RULE_REMOVED
           : alias != 0 ? AGENT_RULE_FOLDER_OUTSIDE
           : read_only ? AGENT_RULE_FOLDER_READ_ONLY : AGENT_RULE_FOLDER_OUTSIDE,
           0, c->uid, target,
           a == NULL ? "refused: no such agent (removed)"
           : alias > 0 ? "refused: the person's alone (another name for it), no grant covers it"
           : alias < 0 ? "refused: couldn't tell whether it is the person's alone"
           : private_place ? "refused: the person's alone, no grant covers it"
           : read_only ? "refused: its grant here is read-only"
                       : "refused: outside its folder grants");
    return -EACCES;
}

/* Is the open file (on fs, at relative) covered by `a`'s grants now
 * (lock held)? For the revocation's closing. */
static bool file_covered_locked(struct agent *a, const struct filesystem *fs, uint64_t serial,
                                const char *relative, bool write, uint64_t now)
{
    if (!write && system_image(fs))
        return true;
    bool read_only;
    return folder_grant_locked(a, fs, serial, relative, write, now, &read_only) >= 0;
}

/* proc/syscall.c, at PORT_RECEIVE into a program of agent `id`, with
 * the rights it was sent with: may the agent hold it NOW? An ALLOW LIST
 * (K889 review): shared memory, ports and pipes carry nothing a grant
 * names; a file only if its folder grants cover it (for writing only if
 * it was sent with the write right: the handle can do no more); a socket
 * only with a network grant, and a connected one only from a peer its
 * grants cover (agent_net_incoming_ok). Every other kind - a terminal (it
 * would type into a person's shell), the keyboard, the screen, sound,
 * the microphone, the camera, another program's process, thread or
 * resource group - is never an agent's: refused, recorded. */
static int file_check_now(uint32_t id, struct vfs_file *f, bool write, const char *detail);

/* May a handle with `rights` on `f` write to it? Both must say so: the
 * handle's right (what was sent, K889) and the file's open mode (vfs_write
 * refuses a file not open for writing whatever the handle says). The
 * receive check and the revocation's closing judge a file the same way. */
static bool file_handle_writes(const struct vfs_file *f, uint32_t rights)
{
    return (rights & RIGHT_WRITE) != 0 && (f->flags & (FILE_WRITE | FILE_APPEND)) != 0;
}

int agent_received_handle_check(uint32_t id, struct kobject *object, uint32_t rights)
{
    struct cred c = cred_current();
    char target[sizeof ((struct agent_record *)0)->target];
    switch (object->type) {
    case KOBJECT_SHM:
    case KOBJECT_PORT:
    case KOBJECT_PIPE:
        return 0;
    case KOBJECT_SOCKET: {
        int refused = agent_net_socket(id, "a socket received through a port");
        if (refused < 0)
            return refused;
        struct sock *sk = (struct sock *)object;        /* the kobject comes first */
        uint32_t peer = __atomic_load_n(&sk->remote_address, __ATOMIC_RELAXED);
        uint16_t peer_port = __atomic_load_n(&sk->remote_port, __ATOMIC_RELAXED);
        uint16_t local_port = __atomic_load_n(&sk->local_port, __ATOMIC_RELAXED);
        uint8_t protocol = sk->type == SOCKET_STREAM ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
        if (peer == 0 || agent_net_incoming_ok(id, sk->fw_adapter, protocol, peer, peer_port,
                                               local_port))
            return 0;                   /* unconnected: each receive is checked */
        ksnprintf(target, sizeof target, "socket %u.%u.%u.%u:%u", (peer >> 24) & 0xFF,
                  (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF, peer_port);
        record(id, AGENT_RECORD_NET, AGENT_RIGHT_NET, -EACCES, AGENT_RULE_HANDLE_NOT_COVERED, 0,
               c.uid, target, "refused: a received socket to a peer no grant covers");
        return -EACCES;
    }
    case KOBJECT_FILE:
        break;
    default:
        ksnprintf(target, sizeof target, "a handle of kind %u", (unsigned)object->type);
        record(id, AGENT_RECORD_CALL, AGENT_RIGHT_CALL, -EACCES, AGENT_RULE_HANDLE_KIND, 0,
               c.uid, target, "refused: a kind of handle agents never hold");
        return -EACCES;
    }
    struct vfs_file *f = vfs_file_from_object(object);
    return file_check_now(id, f, file_handle_writes(f, rights),
                          "refused: a received handle no grant covers");
}

int agent_inherited_handle_check(uint32_t id, bool counted, uint64_t before,
                                 struct kobject *object, uint32_t rights)
{
    if (counted && agent_revocations(id) == before)
        return 0;                       /* no grant was taken back meanwhile */
    struct cred c = cred_current();
    char target[sizeof ((struct agent_record *)0)->target];
    switch (object->type) {
    case KOBJECT_FILE:
        return file_check_now(id, vfs_file_from_object(object),
                              file_handle_writes(vfs_file_from_object(object), rights),
                              "refused: its grant was taken back as the program started");
    case KOBJECT_SOCKET: {
        int refused = agent_net_socket(id, "a socket handed on at a start");
        if (refused < 0)
            return refused;
        struct sock *sk = (struct sock *)object;
        uint32_t peer = __atomic_load_n(&sk->remote_address, __ATOMIC_RELAXED);
        uint16_t peer_port = __atomic_load_n(&sk->remote_port, __ATOMIC_RELAXED);
        uint16_t local_port = __atomic_load_n(&sk->local_port, __ATOMIC_RELAXED);
        uint8_t protocol = sk->type == SOCKET_STREAM ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
        if (peer == 0 || agent_net_incoming_ok(id, sk->fw_adapter, protocol, peer, peer_port,
                                               local_port))
            return 0;
        ksnprintf(target, sizeof target, "socket %u.%u.%u.%u:%u", (peer >> 24) & 0xFF,
                  (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF, peer_port);
        record(id, AGENT_RECORD_NET, AGENT_RIGHT_NET, -EACCES, AGENT_RULE_HANDLE_NOT_COVERED, 0,
               c.uid, target, "refused: a socket to a peer no grant covers now");
        return -EACCES;
    }
    default:
        return 0;   /* pipes, terminals, ports: no revocation closes them */
    }
}

int agent_open_recheck(uint32_t id, uint64_t before, struct vfs_file *f, bool write)
{
    if (agent_revocations(id) == before)
        return 0;                       /* no grant was taken back meanwhile */
    return file_check_now(id, f, write, "refused: its grant was taken back as it opened");
}

uint64_t agent_revocations(uint32_t id)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    uint64_t n = a != NULL ? a->revocations : UINT64_MAX;
    spin_unlock_irqrestore(&agents_lock, flags);
    return n;
}

/* Is the open file `f` covered by agent `id`'s grants now (for writing,
 * with `write`)? 0, or -EACCES recorded with `detail`. */
static int file_check_now(uint32_t id, struct vfs_file *f, bool write, const char *detail)
{
    struct cred c = cred_current();
    char target[sizeof ((struct agent_record *)0)->target];
    char relative[FILE_PATH_MAX];
    uint64_t serial;
    bool covered = false;
    /* The path it was opened at, checked (in one hold of its volume's
     * lock) to still name this file (review r2 L1, K1705), and whether
     * it reaches a private folder by another name (audit 17 review M1,
     * K1691): a handle the person's program opened at
     * "IN/SEARCH~1/index" and handed over, or left to an agent's program
     * at its start, is judged as an agent's own open of that path would
     * be. No spinlock is held here (the driver is called). A place or an
     * answer that can't be told: refused. */
    int alias = 0;
    uint64_t now = 0;
    if (vfs_file_place(f, relative, &serial) == 0) {
        uint64_t flags = spin_lock_irqsave(&agents_lock);
        struct agent *a = lookup_locked(id);
        bool timed = a != NULL && a->timed > 0;
        spin_unlock_irqrestore(&agents_lock, flags);
        now = timed ? timer_uptime_ms() : 0;
        flags = spin_lock_irqsave(&agents_lock);
        a = lookup_locked(id);
        covered = a != NULL && file_covered_locked(a, f->fs, serial, relative, write, now);
        spin_unlock_irqrestore(&agents_lock, flags);
    }
    /* Only what a grant covers pays for the identity walk (review r2 N1);
     * then the grants again on the place it gave. */
    if (covered) {
        alias = -EIO;
        covered = vfs_file_place_private(f, relative, &serial, &alias) == 0 && alias == 0;
        if (covered) {
            uint64_t flags = spin_lock_irqsave(&agents_lock);
            struct agent *a = lookup_locked(id);
            covered = a != NULL && file_covered_locked(a, f->fs, serial, relative, write, now);
            spin_unlock_irqrestore(&agents_lock, flags);
        }
    }
    if (covered)
        return 0;
    ksnprintf(target, sizeof target, "file %s", f->path != NULL ? f->path : "?");
    record(id, AGENT_RECORD_FILE, write ? AGENT_RIGHT_WRITE : AGENT_RIGHT_READ, -EACCES,
           AGENT_RULE_HANDLE_NOT_COVERED, 0, c.uid, target,
           alias > 0 ? "refused: a handle to the person's alone (another name for it)"
           : alias == -ESTALE ? "refused: the file was moved or replaced since it was opened"
                              : detail);
    return -EACCES;
}

/* ------------------------------------------------------------- network -- */

bool agent_name_of(uint32_t id, char out[AGENT_NAME_MAX])
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    if (a != NULL)
        strlcpy(out, a->name, AGENT_NAME_MAX);
    spin_unlock_irqrestore(&agents_lock, flags);
    return a != NULL;
}

static bool net_granted(uint32_t id, uint8_t protocol, uint32_t destination, uint16_t port,
                        bool count)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    bool timed = a != NULL && a->timed > 0;
    spin_unlock_irqrestore(&agents_lock, flags);
    uint64_t now = timed ? timer_uptime_ms() : 0;
    flags = spin_lock_irqsave(&agents_lock);
    a = lookup_locked(id);
    bool allowed = false;
    for (uint32_t i = 0; a != NULL && i < a->grant_count && !allowed; i++) {
        struct kgrant *k = &a->grants[i];
        if (k->g.expires_ms != 0 && now >= k->g.expires_ms)
            continue;
        if (agent_grant_net_fits(&k->g, protocol, destination, port)) {
            allowed = true;
            if (count) {
                k->g.uses++;
                if (now != 0)
                    k->g.last_used_ms = now;
            }
        }
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    return allowed;
}

bool agent_net_granted(uint32_t id, uint8_t protocol, uint32_t destination, uint16_t port)
{
    return net_granted(id, protocol, destination, port, true);
}

static const char *protocol_name(uint8_t protocol)
{
    return protocol == NET_FW_PROTO_TCP ? "tcp" : protocol == NET_FW_PROTO_UDP ? "udp" : "icmp";
}

void agent_net_refused(uint32_t id, uint8_t protocol, uint32_t destination, uint16_t port,
                       uint32_t rule, const char *why)
{
    char target[64];
    ksnprintf(target, sizeof target, "%s %u.%u.%u.%u:%u", protocol_name(protocol),
              (destination >> 24) & 0xFF, (destination >> 16) & 0xFF, (destination >> 8) & 0xFF,
              destination & 0xFF, port);
    struct cred c = cred_current();
    record(id, AGENT_RECORD_NET, AGENT_RIGHT_NET, -EACCES, rule, 0, c.uid, target, why);
}

int agent_net_socket(uint32_t id, const char *what)
{
    char name[AGENT_NAME_MAX];
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    bool any = a != NULL && a->net_grants > 0;
    if (a != NULL)
        strlcpy(name, a->name, sizeof name);
    spin_unlock_irqrestore(&agents_lock, flags);
    /* A rule of root's naming it is a network grant too (firewall.h). */
    if (any || (a != NULL && firewall_agent_has_rules(name)))
        return 0;
    struct cred c = cred_current();
    record(id, AGENT_RECORD_NET, AGENT_RIGHT_NET, -EACCES,
           a == NULL ? AGENT_RULE_REMOVED : AGENT_RULE_NET_NO_GRANT, 0, c.uid, what,
           a == NULL ? "refused: no such agent (removed)" : "refused: it has no network grant");
    return -EACCES;
}

/*
 * INCOMING (K889). A grant names peers - an address or network, a
 * protocol and ports. What comes in to an agent's program (a connection
 * it accepts, a datagram it receives, a connected socket handed to it) is
 * let through only from a peer one of its grants - or one of root's
 * "allow out ... agent NAME" rules - covers: the peer's address in the
 * grant's network, and either the peer's port (the answers of a service
 * it talks to: a DNS server's from port 53) or the agent's own port (a
 * peer that may reach what the agent serves) in the grant's ports. A
 * grant "net tcp to 10.0.0.5 port 8080" so lets 10.0.0.5 connect to the
 * agent's port 8080, and nobody else. Loopback is no exception: an agent
 * serving on 127.0.0.1 needs a grant naming 127.0.0.1, like any peer.
 * Lock: agents_lock and fw_lock, both leaves - the caller may hold
 * inet_lock. Nothing recorded here (agent_net_incoming_refused).
 */
bool agent_net_incoming_ok(uint32_t id, uint8_t adapter, uint8_t protocol, uint32_t peer,
                           uint16_t peer_port, uint16_t local_port)
{
    if (net_granted(id, protocol, peer, peer_port, true) ||
        net_granted(id, protocol, peer, local_port, true))
        return true;
    char name[AGENT_NAME_MAX];
    if (!agent_name_of(id, name))
        return false;                   /* removed: nothing comes in */
    return firewall_agent_allowed(adapter, name, protocol, peer, peer_port) ||
           firewall_agent_allowed(adapter, name, protocol, peer, local_port);
}

void agent_net_incoming_refused(uint32_t id, uint8_t protocol, uint32_t peer, uint16_t peer_port,
                                uint16_t local_port, uint32_t count)
{
    struct cred c = cred_current();
    agent_net_incoming_refused_for(id, protocol, peer, peer_port, local_port, count,
                                   current_pid(), c.uid);
}

void agent_net_incoming_refused_for(uint32_t id, uint8_t protocol, uint32_t peer,
                                    uint16_t peer_port, uint16_t local_port, uint32_t count,
                                    int64_t pid, uint32_t uid)
{
    char target[64], detail[60];
    ksnprintf(target, sizeof target, "in %s from %u.%u.%u.%u:%u to port %u",
              protocol_name(protocol), (peer >> 24) & 0xFF, (peer >> 16) & 0xFF,
              (peer >> 8) & 0xFF, peer & 0xFF, peer_port, local_port);
    ksnprintf(detail, sizeof detail, "refused: no grant covers the peer (%u so far)", count);
    record_for(id, AGENT_RECORD_NET, AGENT_RIGHT_NET, -EACCES, AGENT_RULE_NET_INCOMING, 0, pid,
               uid, target, detail);
}

/* ------------------------------------------------- the system call gate -- */

/*
 * What a program running as an agent may ask the kernel for at all
 * (docs/AGENTS.md, WHAT AN AGENT MAY DO). Its files and its network are
 * decided by the grants where they are used (above); this gate keeps out
 * everything an agent has no grant for: the person's screen, keyboard,
 * clipboard and sound, the services (ports by name), disks and volumes,
 * the session, accounts, the machine's power and clock, other programs'
 * details. "Tools" - a named capability an agent may be granted - come
 * later (docs/AGENTS.md; PLAN.md debt): until then these stay shut.
 */
static bool call_allowed(uint64_t number, uint64_t op, bool *network)
{
    *network = false;
    switch (number) {
    /* Its own life, memory, threads, handles and children. */
    case SYS_EXIT: case SYS_SLEEP: case SYS_UPTIME: case SYS_TIME: case SYS_GETPID:
    case SYS_SPAWN: case SYS_WAIT: case SYS_KILL: case SYS_YIELD:
    case SYS_MEMORY_MAP: case SYS_MEMORY_UNMAP: case SYS_MEMORY:
    case SYS_HANDLE_CLOSE: case SYS_HANDLE_WAIT:
    case SYS_SHM_CREATE: case SYS_SHM_MAP:
    case SYS_THREAD: case SYS_FUTEX: case SYS_PIPE:
    /* Ports it holds a handle to (given to it); never by name, below. */
    case SYS_PORT_CREATE: case SYS_PORT_SEND: case SYS_PORT_RECEIVE:
    case SYS_PORT_RECEIVE_WHO:
    /* The console it was started on (its terminal's, if any). */
    case SYS_CONSOLE_WRITE: case SYS_CONSOLE_READ: case SYS_CONSOLE_INFO:
    case SYS_CONSOLE_MODE: case SYS_TERMINAL_READ: case SYS_TERMINAL_WRITE:
    /* Files: the folder grants decide, in the VFS. */
    case SYS_FILE_OPEN: case SYS_FILE_READ: case SYS_FILE_WRITE: case SYS_FILE_SEEK:
    case SYS_FILE_TRUNCATE: case SYS_FILE_FSTAT: case SYS_DIR_READ: case SYS_FILE_STAT:
    case SYS_DIR_CREATE: case SYS_FILE_DELETE: case SYS_DIR_DELETE: case SYS_RENAME:
    case SYS_FS_SYNC: case SYS_FS_INFO: case SYS_CHDIR: case SYS_GETCWD:
    case SYS_CHMOD: case SYS_CHOWN: case SYS_LINK: case SYS_LOCK:
    case SYS_FILE_BENEATH:
    case SYS_FILE_SYNC: case SYS_FILE_REPLACE: case SYS_FILE_PREAD: case SYS_FILE_PWRITE:
    case SYS_FILE_TIMES:
    /* Signals and priorities: only its own programs (agent_may_touch). */
    case SYS_SIGNAL: case SYS_SCHED:
    /* Who it is; read-only facts about the machine programs need to run
     * (the processors, the memory). */
    case SYS_IDENTITY: case SYS_SYSTEM_INFO: case SYS_CPU_STATS: case SYS_HWINFO:
        return true;
    /* Sockets: the network grants decide (netaccess.c, firewall.c) - but
     * not the list of every program's sockets (netstat): other programs'
     * connections, like NET_CONN_LOG below (K410). A case of its own: `op`
     * is only SYS_SOCKET's operation; for the calls above it is a handle,
     * a length or an exit code, and must not be compared with SOCKET_LIST
     * (a review found every call above refused for the value 14). */
    case SYS_SOCKET:
        return op != SOCKET_LIST;
    /* Who has the keyboard, as an agent may see it (K437: the state, no
     * other program's pid or name; proc/syscall_input.c owner_for_agent). */
    case SYS_INPUT_CONFIG:
        return op == INPUT_CONFIG_GET_OWNER;
    case SYS_CLOCK:
        return op == CLOCK_OP_GET || op == CLOCK_OP_RESOLUTION || op == CLOCK_OP_SLEEP ||
               op == CLOCK_OP_ZONE;
    case SYS_LOG:
        return op == LOG_WRITE;         /* its own program log line */
    case SYS_PROCESS:
        /* Starting its own programs and resource groups for them; not
         * opening others' processes nor signalling service groups. */
        return op == PROCESS_STATUS || op == PROCESS_SPAWN || op == PROCESS_RGROUP_CREATE ||
               op == PROCESS_RGROUP_LIMITS || op == PROCESS_RGROUP_STATS ||
               op == PROCESS_RGROUP_SPAWN || op == PROCESS_RGROUP_KILL ||
               op == PROCESS_MEMORY_BAND;  /* into BACKGROUND only (K835) */
    case SYS_SECURITY:
        /* What anyone may read of the policy; its own agent's record;
         * a report (the account's budget, and marked as the agent's).
         * Never SECURITY_RANDOM_FOLD: folding the person's randomness in
         * is the person's own act (Settings), not something to drive in
         * a loop; what the generator is built on stays readable
         * (SYS_HWINFO's HWINFO_RANDOM, coarse for an agent). */
        return op == SECURITY_STATUS || op == SECURITY_CHECK_EXEC || op == SECURITY_REPORT ||
               (op >= AGENT_FIRST && op <= AGENT_LAST);
    case SYS_NET:
        /* Names, pings and the state only with a network grant: a name
         * lookup is a packet to the network too. */
        *network = true;
        return op == NET_DNS || op == NET_PING || op == NET_STATUS;
    default:
        return false;
    }
}

static const char *call_name(uint64_t number)
{
    switch (number) {
    case SYS_PORT_LOOKUP:     return "services (port lookup)";
    case SYS_PORT_PUBLISH:    return "services (port publish)";
    case SYS_INPUT_OPEN: case SYS_INPUT_READ: case SYS_INPUT_STATE: case SYS_INPUT_CONFIG:
                              return "the keyboard and mouse";
    case SYS_DISPLAY_OPEN: case SYS_DISPLAY_INFO: case SYS_DISPLAY_PRESENT:
                              return "the screen";
    case SYS_CLIPBOARD_SET: case SYS_CLIPBOARD_GET: case SYS_CLIPBOARD_INFO:
    case SYS_CLIPBOARD_CLEAR: return "the clipboard";
    case SYS_CLIPBOARD_HISTORY: return "the clipboard's history";
    case SYS_AUDIO:           return "sound";
    case SYS_CAMERA:          return "the camera";
    case SYS_LOGIN:           return "logging in";
    case SYS_SESSION:         return "the session";
    case SYS_POWER: case SYS_POWER_POLICY: return "the machine's power";
    case SYS_VOLUME: case SYS_DISK: return "disks and volumes";
    case SYS_PROCESS_LIST: case SYS_STATS: case SYS_PROCESS_END:
                              return "other programs";
    case SYS_ACCOUNT_LIST: case SYS_ACCOUNT:
                              return "the accounts";
    case SYS_TERMINAL_OPEN:   return "a new terminal";
    case SYS_INIT:            return "the services";
    case SYS_NET:             return "the network's settings";
    case SYS_SOCKET:          return "other programs' connections";  /* SOCKET_LIST */
    case SYS_SECURITY:        return "the security settings";
    case SYS_CLOCK:           return "setting the clock";
    case SYS_LOG:             return "the program log";
    case SYS_CONSOLE_READ:    return "the console's typed input";
    case SYS_CONSOLE_MODE:    return "the console's mode";
    case SYS_TERMINAL_READ: case SYS_TERMINAL_WRITE:
                              return "a terminal window";
    case SYS_PROCESS:         return "other programs";
    default:                  return "a system call";
    }
}

/*
 * The console calls an agent may not make (see the top, THE CONSOLE): the
 * refusal's words (at most 63 bytes: a record's detail), or NULL. Its typed input is the person's (a password at a prompt, what
 * they type to another program); its mode decides whether Ctrl+C stops
 * the program - an agent switching that off would take the person's
 * hand off it; a terminal window's output and input are a person's
 * session. Reading redirected input (a pipe, a file) is the agent's own.
 */
static const char *console_refusal(uint64_t number, uint64_t op)
{
    switch (number) {
    case SYS_CONSOLE_READ: {
        struct process *self = process_current();
        if (self != NULL && (self->std_redirected & (1u << STD_INPUT)))
            return NULL;
        return "refused: the console's typed input is the person's";
    }
    case SYS_CONSOLE_MODE:
        if (op == CONSOLE_MODE_GET || op == CONSOLE_MODE_GET_TERMINAL)
            return NULL;
        /* Job control (G8d): which program has the keyboard, and Ctrl+C
         * to it, are the person's, as the keyboard itself is. */
        if (op == CONSOLE_FOREGROUND_SET || op == CONSOLE_INTERRUPTS ||
            op == CONSOLE_FOREGROUND_SIGNAL || op == CONSOLE_INTERRUPT_WATCH)
            return "refused: which program has the keyboard is the person's";
        return "refused: the console's mode (Ctrl+C, echo) is the person's";
    case SYS_TERMINAL_READ: case SYS_TERMINAL_WRITE:
        return "refused: a terminal window is the person's";
    default:
        return NULL;
    }
}

int agent_syscall_gate(uint32_t id, uint64_t number, uint64_t a1)
{
    bool network;
    uint32_t rule = AGENT_RULE_CALL_NOT_IN_LOT;
    const char *console = console_refusal(number, a1);
    bool allowed = console == NULL && call_allowed(number, a1, &network);
    const char *why = console != NULL ? console
                                      : "refused: not in an agent's lot (no tool grant)";
    if (console != NULL) {
        network = false;
        rule = AGENT_RULE_CONSOLE;
    }
    if (allowed && network) {
        uint64_t flags = spin_lock_irqsave(&agents_lock);
        struct agent *a = lookup_locked(id);
        bool any = a != NULL && a->net_grants > 0;
        char name[AGENT_NAME_MAX];
        if (a != NULL)
            strlcpy(name, a->name, sizeof name);
        spin_unlock_irqrestore(&agents_lock, flags);
        allowed = any || (a != NULL && firewall_agent_has_rules(name));
        why = "refused: it has no network grant";
        rule = AGENT_RULE_NET_NO_GRANT;
    }
    if (allowed)
        return 0;
    char target[64];
    ksnprintf(target, sizeof target, "%s (call %lu, op %lu)", call_name(number),
              (unsigned long)number, (unsigned long)a1);
    struct cred c = cred_current();
    record(id, AGENT_RECORD_CALL, AGENT_RIGHT_CALL, -EACCES, rule, 0, c.uid, target, why);
    return -EACCES;
}

/* ------------------------------------------- refusals of other calls -- */

void agent_control_refused(uint32_t id, uint32_t rule, const char *target, const char *detail)
{
    if (id == 0)
        return;
    struct cred c = cred_current();
    record(id, AGENT_RECORD_CALL, AGENT_RIGHT_CONTROL, -EPERM, rule, 0, c.uid, target, detail);
}

void agent_touch_refused(const struct cred *caller, int64_t target_pid, const char *what)
{
    if (caller->agent == 0)
        return;
    char target[64];
    ksnprintf(target, sizeof target, "%s, process %ld", what, (long)target_pid);
    record(caller->agent, AGENT_RECORD_CALL, AGENT_RIGHT_CONTROL, -EPERM,
           AGENT_RULE_OTHER_PROGRAM, 0, caller->uid, target,
           "refused: not a program of the same agent");
}

/* ------------------------------------------------------------- spawning -- */

int agent_spawn_check(const struct cred *cred)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(cred->agent);
    int err = a == NULL ? -ESRCH
            : cred->uid != a->owner ? -EPERM
            : a->state == AGENT_STATE_STOPPED ? -ECANCELED : 0;
    spin_unlock_irqrestore(&agents_lock, flags);
    return err;
}

bool agent_paused(uint32_t id)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    bool paused = a != NULL && a->state == AGENT_STATE_PAUSED;
    spin_unlock_irqrestore(&agents_lock, flags);
    return paused;
}

/* --------------------------------------------- its programs, all of them -- */

/* fn(p) for every running program of agent `id`, in pieces (held, the
 * lock not held); how many. */
static size_t for_each_program(uint32_t id, void (*fn)(struct process *p, void *arg), void *arg)
{
    enum { PIECE = 16 };
    size_t total = 0;
    int64_t after = 0;
    for (;;) {
        struct process *held[PIECE];
        size_t n = process_agent_hold(id, after, held, PIECE);
        for (size_t i = 0; i < n; i++) {
            after = process_pid(held[i]);
            if (fn != NULL)
                fn(held[i], arg);
            process_put(held[i]);
        }
        total += n;
        if (n < PIECE)
            return total;
    }
}

/* The agent's pause is a hold of its own (K980): SCHED_RESUME, which
 * any program of the same agent or account may call, clears only
 * `suspended`, never this. */
static void suspend_one(struct process *p, void *arg)
{
    process_set_agent_held(p, *(bool *)arg);
}

static void kill_one(struct process *p, void *arg)
{
    (void)arg;
    process_kill(p);
}

/*
 * REVOCATION's second half (the top): close what the agent's programs
 * hold that a grant just taken back covered and the grants left don't -
 * files by where they are (the folder grants), sockets by where they
 * lead (the network grants and root's rules for it). A handle the taken
 * grant never covered - a file the person handed the agent, its output
 * redirected to a file - stays: that was the person's choice, not the
 * grant's. Each closing is a record.
 */
struct close_pass {
    uint32_t id;
    char     name[AGENT_NAME_MAX];
    size_t   closed;
    size_t   count;                         /* the grants taken back */
    struct kgrant taken[AGENT_GRANTS_MAX];
};

/* Did a grant taken back cover the file (fs, serial, relative)? */
static bool taken_file(const struct close_pass *pass, const struct filesystem *fs,
                       uint64_t serial, const char *relative)
{
    for (size_t i = 0; i < pass->count; i++) {
        const struct kgrant *k = &pass->taken[i];
        if (k->g.kind == AGENT_GRANT_FOLDER && k->fs == fs && k->serial == serial &&
            within(relative, k->relative, k->ignore_case))
            return true;
    }
    return false;
}

/* Did a network grant taken back cover this socket (unconnected: any)? */
static bool taken_net(const struct close_pass *pass, uint8_t protocol, uint32_t peer,
                      uint16_t port, bool connected)
{
    for (size_t i = 0; i < pass->count; i++) {
        const struct kgrant *k = &pass->taken[i];
        if (k->g.kind == AGENT_GRANT_NET &&
            (!connected || agent_grant_net_fits(&k->g, protocol, peer, port)))
            return true;
    }
    return false;
}

/* A connection is judged as INCOMING judges a peer (K889 review): by the
 * peer's port or by its own port - a connection it accepted on port 8080
 * was let in by a grant naming 8080, not the caller's passing port, and
 * taking that grant back must end it. */
static bool socket_covered(const struct close_pass *pass, struct sock *s, bool any_network)
{
    uint32_t remote = __atomic_load_n(&s->remote_address, __ATOMIC_RELAXED);
    uint16_t port = __atomic_load_n(&s->remote_port, __ATOMIC_RELAXED);
    uint16_t local = __atomic_load_n(&s->local_port, __ATOMIC_RELAXED);
    uint8_t protocol = s->type == SOCKET_STREAM ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
    bool connected = remote != 0;
    if (!taken_net(pass, protocol, remote, port, connected) &&
        !(connected && taken_net(pass, protocol, remote, local, true)))
        return true;                    /* not the taken grant's doing */
    if (!connected)
        return any_network;             /* unconnected: each send is checked */
    return net_granted(pass->id, protocol, remote, port, false) ||
           net_granted(pass->id, protocol, remote, local, false) ||
           firewall_agent_allowed(s->fw_adapter, pass->name, protocol, remote, port) ||
           firewall_agent_allowed(s->fw_adapter, pass->name, protocol, remote, local);
}

/*
 * MAPPINGS (K430). A mapping keeps no handle: it holds the file's page
 * cache, which knows its file system and the path its first reader was
 * opened by - perhaps another link to the file than the one the agent
 * mapped. So the rule fails closed: a mapping of a file on a volume a
 * taken folder grant was on is ended unless the grants left cover the
 * cache's path (for a shared writable mapping: with write). One on
 * another volume, or of the boot image read-only, was never the taken
 * grant's doing and stays. The program's own image is not a mapping here
 * (running code; process_file_mappings leaves it out).
 */
static bool taken_volume(const struct close_pass *pass, const struct filesystem *fs,
                         uint64_t serial)
{
    for (size_t i = 0; i < pass->count; i++) {
        const struct kgrant *k = &pass->taken[i];
        if (k->g.kind == AGENT_GRANT_FOLDER && k->fs == fs && k->serial == serial)
            return true;
    }
    return false;
}

#define MAPPINGS_AT_ONCE 16              /* on the stack: 512 bytes */

static void close_mappings(struct process *p, struct close_pass *pass, uint64_t now)
{
    struct process_file_mapping maps[MAPPINGS_AT_ONCE];
    uintptr_t from = 0;
    for (;;) {
        size_t n = process_file_mappings(p, from, maps, MAPPINGS_AT_ONCE);
        for (size_t i = 0; i < n; i++) {
            const char *relative;
            struct filesystem *fs = page_cache_place(maps[i].cache, &relative);
            bool keep = !maps[i].writes_file && system_image(fs);
            if (!keep) {
                mutex_lock(&fs->lock);
                uint64_t serial = fs->serial;
                keep = !taken_volume(pass, fs, serial);
                /* The private folders' identity rule too (audit 17
                 * review M1, K1691), in the same hold: a mapping whose
                 * cache was first opened at "IN/SEARCH~1/index" ends. */
                int alias = !keep && relative != NULL ? vfs_private_alias_locked(fs, relative)
                                                      : 0;
                mutex_unlock(&fs->lock);
                if (!keep && relative != NULL && alias == 0) {
                    uint64_t flags = spin_lock_irqsave(&agents_lock);
                    struct agent *a = lookup_locked(pass->id);
                    keep = a != NULL && file_covered_locked(a, fs, serial, relative,
                                                            maps[i].writes_file, now);
                    spin_unlock_irqrestore(&agents_lock, flags);
                }
            }
            /* (Another piece of a mapping already ended finds nothing.) */
            if (!keep && process_end_mapping(p, maps[i].mapping_id, maps[i].cache)) {
                char what[sizeof ((struct agent_record *)0)->target];
                ksnprintf(what, sizeof what, "mapping of %s:/%s",
                          fs->type != NULL ? fs->type : "?",
                          relative != NULL ? relative : "(a file)");
                pass->closed++;
                record(pass->id, AGENT_RECORD_CLOSED, AGENT_RIGHT_READ, 0,
                       AGENT_RULE_GRANT_GONE, 0,
                       process_cred(p).uid, what, "unmapped: no grant covers it any more");
            }
            page_cache_put(maps[i].cache);
            from = maps[i].start + PAGE_SIZE;
        }
        if (n < MAPPINGS_AT_ONCE)
            break;
    }
}

static void close_in(struct process *p, void *arg)
{
    struct close_pass *pass = arg;
    /* Held from the handles' closing to the mappings' look (process.h,
     * agent_map_lock): a file map in flight either added its mapping
     * before (close_mappings finds it) or takes its handle after (closed:
     * it fails). K430 review: before, a map that took its handle just
     * before the close and added the mapping after the look kept it. */
    mutex_lock(&p->agent_map_lock);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(pass->id);
    bool any_network = a != NULL && a->net_grants > 0;
    bool timed = a != NULL && a->timed > 0;
    spin_unlock_irqrestore(&agents_lock, flags);
    any_network = any_network || firewall_agent_has_rules(pass->name);
    uint64_t now = timed ? timer_uptime_ms() : 0;
    for (int h = 0; h < HANDLE_TABLE_SIZE; h++) {
        struct kobject *object;
        uint32_t rights;
        if (handle_get(&p->handles, h, KOBJECT_ANY, 0, &object, &rights) < 0)
            continue;
        bool keep = true;
        char what[sizeof ((struct agent_record *)0)->target];
        what[0] = '\0';
        if (object->type == KOBJECT_FILE) {
            struct vfs_file *f = vfs_file_from_object(object);
            char relative[FILE_PATH_MAX];
            uint64_t serial;
            /* Judged as the receive check judges it (K889 review): by
             * what this handle may do, not only by the file's mode - a
             * file opened for writing but sent read-only stays under a
             * read grant. */
            bool write = file_handle_writes(f, rights);
            /* Where it is now; a file whose place can't be told (its
             * volume gone or mounted over) is closed: fail closed. */
            if (vfs_file_place(f, relative, &serial) < 0) {
                keep = false;
            } else if (taken_file(pass, f->fs, serial, relative)) {
                /* Judged again with the private folders' identity rule
                 * (audit 17 review M1, K1691), as file_check_now judges
                 * it: only the files a taken grant covered pay for it. */
                int alias = -EIO;
                keep = vfs_file_place_private(f, relative, &serial, &alias) == 0 &&
                       alias == 0;
                if (keep) {
                    flags = spin_lock_irqsave(&agents_lock);
                    a = lookup_locked(pass->id);
                    keep = a != NULL &&
                           file_covered_locked(a, f->fs, serial, relative, write, now);
                    spin_unlock_irqrestore(&agents_lock, flags);
                }
            }
            ksnprintf(what, sizeof what, "file %s", f->path != NULL ? f->path : "?");
        } else if (object->type == KOBJECT_SOCKET) {
            struct sock *s = (struct sock *)object;     /* the kobject comes first */
            keep = socket_covered(pass, s, any_network);
            uint32_t r = s->remote_address;
            ksnprintf(what, sizeof what, "socket to %u.%u.%u.%u:%u", (r >> 24) & 0xFF,
                      (r >> 16) & 0xFF, (r >> 8) & 0xFF, r & 0xFF, s->remote_port);
        }
        if (!keep && handle_close_if(&p->handles, h, object) == 0) {
            pass->closed++;
            record(pass->id, AGENT_RECORD_CLOSED, object->type == KOBJECT_SOCKET
                                                      ? AGENT_RIGHT_NET : AGENT_RIGHT_READ,
                   0, AGENT_RULE_GRANT_GONE, 0, process_cred(p).uid, what, "closed: no grant covers it any more");
        }
        kobject_put(object);
    }
    close_mappings(p, pass, now);
    mutex_unlock(&p->agent_map_lock);
}

/* `pass` holds the grants taken back (pass->count of them). */
static size_t close_uncovered(uint32_t id, struct close_pass *pass)
{
    pass->id = id;
    pass->closed = 0;
    if (pass->count == 0 || !agent_name_of(id, pass->name))
        return 0;
    for_each_program(id, close_in, pass);
    return pass->closed;
}

/* --------------------------------------------------------- the registry -- */

/*
 * Accounts deleted lately (K889 review), under control_mutex: no agent is
 * made for one, even while the account directory still lists it (accountk
 * publishes it again on its own). A uid given to a new account leaves the
 * list (agents_owner_new). The oldest falls out after OWNERS_GONE_KEPT
 * deletes - long after the directory has dropped it.
 */
#define OWNERS_GONE_KEPT 16
static uint32_t owners_gone[OWNERS_GONE_KEPT];
static size_t   owners_gone_next;

static bool owner_gone_locked(uint32_t owner)
{
    for (size_t i = 0; i < OWNERS_GONE_KEPT; i++)
        if (owners_gone[i] == owner)
            return true;
    return false;
}

static bool may_own(uint32_t uid)
{
    return uid >= ACCOUNT_SVC_PEOPLE_FIRST && uid <= ACCOUNT_SVC_PEOPLE_LAST;
}

/* Free a removed agent's slot whose records are all written (lock held):
 * the memory to free, or NULL. */
static struct agent *reclaim_locked(struct agent *a, bool force)
{
    if (!a->removed || (!force && a->written < a->made))
        return NULL;
    uint32_t slot = a->id & (AGENTS_MAX - 1);
    if (slots[slot] == a)
        slots[slot] = NULL;
    return a;
}

static void expiry_thread_start(void);
static void expiry_kick(void);
static void question_end_locked(struct agent *a, uint32_t state, int32_t result,
                                uint32_t approval, uint32_t grant, uint32_t by,
                                const char *detail, int64_t when, uint64_t up);

int agent_create(const char *name, uint32_t owner, uint32_t by, uint32_t *id_out)
{
    if (name == NULL || !agent_name_ok(name) || !may_own(owner))
        return -EINVAL;
    (void)agents_boot_tag();            /* made here, no lock held (its records' tag) */
    struct agent *fresh = kzalloc(sizeof *fresh);
    if (fresh == NULL)
        return -ENOMEM;
    expiry_thread_start();
    uint64_t up;
    int64_t when = clock_now(&up);
    mutex_lock(&control_mutex);
    /* Its person's account must exist, looked at under control_mutex: an
     * account being deleted is marked here (agents_owner_gone) before its
     * agents are looked for, so a create either comes first - and its
     * agent is found and removed - or is refused (K889 review). */
    struct account_entry account;
    if (owner_gone_locked(owner) || !account_by_uid(owner, &account)) {
        mutex_unlock(&control_mutex);
        kfree(fresh);
        return -EINVAL;
    }
    struct agent *gone = NULL;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    int err = 0;
    int free_slot = -1;
    for (int i = 0; i < AGENTS_MAX; i++) {
        struct agent *a = slots[i];
        if (a == NULL) {
            if (free_slot < 0)
                free_slot = i;
        } else if (!a->removed && strcmp(a->name, name) == 0) {
            err = -EEXIST;
        }
    }
    if (err == 0 && free_slot < 0) {
        /* Every slot taken: a removed agent whose records were never
         * written (no service, a full disk) gives its slot up. */
        for (int i = 0; i < AGENTS_MAX && free_slot < 0; i++)
            if (slots[i]->removed) {
                gone = reclaim_locked(slots[i], true);
                free_slot = i;
            }
        if (free_slot < 0)
            err = -ENOSPC;
    }
    if (err == 0) {
        uint32_t g = ++generations[free_slot];
        if (g == 0 || g >= (1u << (32 - SLOT_BITS)))
            g = generations[free_slot] = 1;
        fresh->id = (g << SLOT_BITS) | (uint32_t)free_slot;
        strlcpy(fresh->name, name, sizeof fresh->name);
        fresh->owner = owner;
        fresh->owner_gid = account.gid;
        fresh->created_by = by;
        fresh->created = when;
        fresh->created_ms = up;
        fresh->state = AGENT_STATE_ACTIVE;
        fresh->next_grant = 1;
        slots[free_slot] = fresh;
        char target[48];
        ksnprintf(target, sizeof target, "owner %u", owner);
        record_locked(fresh, AGENT_RECORD_CREATED, AGENT_RIGHT_CONTROL, 0, 0, current_pid(), by,
                      target, "made, with no grant", when, up);
        *id_out = fresh->id;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    mutex_unlock(&control_mutex);
    kfree(gone);
    if (err < 0) {
        kfree(fresh);
        return err;
    }
    security_event(SECURITY_EVENT_AGENT, by, current_pid(), name,
                   "agent made (id %u) for uid %u", fresh->id, owner);
    security_service_kick();
    return 0;
}

bool agent_owner(uint32_t id, uint32_t *owner_out)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    if (a != NULL)
        *owner_out = a->owner;
    spin_unlock_irqrestore(&agents_lock, flags);
    return a != NULL;
}

static void info_locked(const struct agent *a, struct agent_info *out)
{
    memset(out, 0, sizeof *out);
    out->version = AGENT_INFO_VERSION;
    out->size = sizeof *out;
    out->id = a->id;
    out->owner_uid = a->owner;
    strlcpy(out->name, a->name, sizeof out->name);
    out->state = a->state;
    out->created_by = a->created_by;
    out->created = a->created;
    out->created_ms = a->created_ms;
    out->grants = a->grant_count;
    out->records = a->made;
    out->records_lost = a->lost;
    out->refusals = a->refusals;
    out->last_seq = a->last_seq;
}

int agent_info_get(uint32_t id, struct agent_info *out)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    if (a != NULL)
        info_locked(a, out);
    spin_unlock_irqrestore(&agents_lock, flags);
    if (a == NULL)
        return -ESRCH;
    out->processes = (uint32_t)for_each_program(id, NULL, NULL);
    return 0;
}

long agent_grants_copy(uint32_t id, struct agent_grant *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    long total = -ESRCH;
    if (a != NULL) {
        total = a->grant_count;
        for (uint32_t i = 0; i < a->grant_count && i < max; i++)
            out[i] = a->grants[i].g;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    return total;
}

long agent_records_copy(uint32_t id, struct agent_record *out, size_t max, uint64_t after)
{
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    long n = -ESRCH;
    if (a != NULL) {
        n = 0;
        uint64_t first = a->made > AGENT_RECORDS_KEPT ? a->made - AGENT_RECORDS_KEPT : 0;
        for (uint64_t i = first; i < a->made && (size_t)n < max; i++) {
            const struct agent_record *r = &a->ring[i % AGENT_RECORDS_KEPT];
            if (r->seq > after)
                out[n++] = *r;
        }
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    return n;
}

/* A grant as given, made ready outside every lock: checked, and a
 * folder resolved now (links followed) AS THE CALLER - the one who grants
 * a folder must be able to reach it. NULL and *err on failure. */
static struct kgrant *grant_prepare(const struct agent_grant *in, int *err)
{
    if (!agent_grant_valid(in)) {
        *err = -EINVAL;
        return NULL;
    }
    struct kgrant *k = kzalloc(sizeof *k);
    if (k == NULL) {
        *err = -ENOMEM;
        return NULL;
    }
    k->g = *in;
    if (k->g.kind == AGENT_GRANT_FOLDER) {
        char real[FILE_PATH_MAX];
        int e = vfs_place(in->path, real, &k->fs, &k->serial, k->relative, &k->ignore_case);
        if (e < 0) {
            kfree(k);
            *err = e;
            return NULL;
        }
        strlcpy(k->g.path, real, sizeof k->g.path);
    }
    return k;
}

/*
 * control_mutex held: give agent `id` the prepared grant `k` (a copy is
 * kept; the caller frees k). `approval`: the record's (GRANTED when a
 * person answered a question). The new grant's id, or -ESRCH, -ENOSPC,
 * -EEXIST. `name` (AGENT_NAME_MAX) and `text` (AGENT_GRANT_TEXT_MAX)
 * get the agent's name and the grant as text, for the security event.
 */
static int64_t grant_insert(uint32_t id, struct kgrant *k, uint32_t by, uint32_t approval,
                            char *name, char *text)
{
    uint64_t up;
    int64_t when = clock_now(&up);
    k->g.version = AGENT_GRANT_VERSION;
    k->g.granted_by = by;
    k->g.created_ms = up;
    k->g.expires_ms = k->g.duration_s != 0 ? up + (uint64_t)k->g.duration_s * 1000 : 0;
    k->g.uses = k->g.last_used_ms = 0;
    agent_grant_format(&k->g, text, AGENT_GRANT_TEXT_MAX);
    name[0] = '\0';
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    int64_t result = a == NULL ? -ESRCH : a->grant_count >= AGENT_GRANTS_MAX ? -ENOSPC : 0;
    for (uint32_t i = 0; result == 0 && i < a->grant_count; i++) {
        const struct kgrant *o = &a->grants[i];
        if (o->g.kind == k->g.kind && o->g.rights == k->g.rights &&
            o->g.protocol == k->g.protocol && o->g.prefix == k->g.prefix &&
            o->g.peer == k->g.peer && o->g.port_first == k->g.port_first &&
            o->g.port_last == k->g.port_last && o->fs == k->fs && o->serial == k->serial &&
            strcmp(o->relative, k->relative) == 0 && o->g.duration_s == k->g.duration_s)
            result = -EEXIST;
    }
    if (result == 0) {
        k->g.id = a->next_grant++;
        a->grants[a->grant_count++] = *k;
        if (k->g.kind == AGENT_GRANT_NET)
            a->net_grants++;
        if (k->g.expires_ms != 0)
            a->timed++;
        strlcpy(name, a->name, AGENT_NAME_MAX);
        record_locked(a, AGENT_RECORD_GRANTED, AGENT_RIGHT_CONTROL, 0, k->g.id, current_pid(), by,
                      text, approval == AGENT_APPROVAL_GRANTED ? "granted: the person allowed it"
                                                               : "granted",
                      when, up);
        a->ring[(a->made - 1) % AGENT_RECORDS_KEPT].approval = approval;
        result = k->g.id;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    return result;
}

int64_t agent_grant_add(uint32_t id, const struct agent_grant *in, uint32_t by)
{
    int err;
    struct kgrant *k = grant_prepare(in, &err);
    if (k == NULL)
        return err;
    char name[AGENT_NAME_MAX], text[AGENT_GRANT_TEXT_MAX];
    mutex_lock(&control_mutex);
    int64_t result = grant_insert(id, k, by, AGENT_APPROVAL_NONE, name, text);
    mutex_unlock(&control_mutex);
    bool timed = k->g.expires_ms != 0;
    kfree(k);
    if (result > 0) {
        security_event(SECURITY_EVENT_AGENT, by, current_pid(), name, "grant #%ld: %s",
                       (long)result, text);
        if (timed)
            expiry_kick();
    }
    return result;
}

/* Lock held: take grant index i out of `a`. */
static void drop_grant_locked(struct agent *a, uint32_t i)
{
    if (a->grants[i].g.kind == AGENT_GRANT_NET)
        a->net_grants--;
    if (a->grants[i].g.expires_ms != 0)
        a->timed--;
    for (uint32_t j = i + 1; j < a->grant_count; j++)
        a->grants[j - 1] = a->grants[j];
    a->grant_count--;
}

int agent_revoke(uint32_t id, uint32_t grant_id, uint32_t by)
{
    uint64_t up;
    int64_t when = clock_now(&up);
    char text[AGENT_GRANT_TEXT_MAX] = "", name[AGENT_NAME_MAX] = "";
    struct close_pass *pass = kzalloc(sizeof *pass);
    if (pass == NULL)
        return -ENOMEM;
    mutex_lock(&control_mutex);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    int err = a == NULL ? -ESRCH : -ENOENT;
    bool timed = false;
    for (uint32_t i = 0; a != NULL && i < a->grant_count; i++) {
        if (a->grants[i].g.id != grant_id)
            continue;
        timed = a->grants[i].g.expires_ms != 0;
        agent_grant_format(&a->grants[i].g, text, sizeof text);
        pass->taken[pass->count++] = a->grants[i];
        drop_grant_locked(a, i);
        a->revocations++;
        strlcpy(name, a->name, sizeof name);
        record_locked(a, AGENT_RECORD_REVOKED, AGENT_RIGHT_CONTROL, 0, grant_id, current_pid(),
                      by, text, "taken back", when, up);
        err = 0;
        break;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    /* From here on no check finds it; now what is still open. */
    size_t closed = err == 0 ? close_uncovered(id, pass) : 0;
    mutex_unlock(&control_mutex);
    kfree(pass);
    /* A timed grant taken back: the expiry thread looks again, or it
     * slept on towards that grant's end (an hour at most) though nothing
     * timed was left - a wait for nothing, said as a timed one (K938). */
    if (timed)
        expiry_kick();
    if (err == 0)
        security_event(SECURITY_EVENT_AGENT, by, current_pid(), name,
                       "grant #%u taken back (%lu open closed): %s", grant_id,
                       (unsigned long)closed, text);
    return err;
}

/* Pause or resume `id`, recorded with `detail` (agent_set_paused and the
 * stop key). `quiet`: no security event of its own (the stop key leaves
 * one for all). */
static int set_paused(uint32_t id, bool pause, uint32_t by, const char *detail, bool quiet,
                      char name_out[AGENT_NAME_MAX]);

int agent_set_paused(uint32_t id, bool pause, uint32_t by)
{
    return set_paused(id, pause, by, pause ? "its programs held" : "running again", false, NULL);
}

static int set_paused(uint32_t id, bool pause, uint32_t by, const char *detail, bool quiet,
                      char name_out[AGENT_NAME_MAX])
{
    uint64_t up;
    int64_t when = clock_now(&up);
    mutex_lock(&pause_mutex);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    int err = a == NULL ? -ESRCH
            : pause && a->state != AGENT_STATE_ACTIVE ? -EALREADY
            : !pause && a->state != AGENT_STATE_PAUSED ? -EALREADY : 0;
    char name[AGENT_NAME_MAX] = "";
    if (err == 0) {
        /* The state first: a program it starts from now on (spawn reads
         * it under the process lock) starts suspended; then the ones
         * there are (process.c, process_agent_hold). */
        a->state = pause ? AGENT_STATE_PAUSED : AGENT_STATE_ACTIVE;
        strlcpy(name, a->name, sizeof name);
        record_locked(a, pause ? AGENT_RECORD_PAUSED : AGENT_RECORD_RESUMED, AGENT_RIGHT_CONTROL,
                      0, 0, current_pid(), by, "", detail, when, up);
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    size_t n = 0;
    if (err == 0)
        n = for_each_program(id, suspend_one, &pause);
    mutex_unlock(&pause_mutex);
    if (err == 0 && !quiet)
        security_event(SECURITY_EVENT_AGENT, by, current_pid(), name, "%s (%lu program(s))",
                       pause ? "paused" : "resumed", (unsigned long)n);
    if (name_out != NULL)
        strlcpy(name_out, name, AGENT_NAME_MAX);
    return err;
}

/* ---------------------------------------------- the stop key (G8b) -- */

static struct spinlock   stop_lock = SPINLOCK_INIT("agents stop key");
static struct wait_queue stop_queue = WAIT_QUEUE_INIT(stop_queue, "agents stop key");
static uint64_t          stop_presses;          /* stop_lock               */
static uint64_t          stop_rounds;           /* atomic: presses handled */
/* The last round, for AGENT_STOP_KEY (K434): written with stop_rounds,
 * all under stop_lock, so a reader sees one round's whole answer. */
static uint64_t          stop_last_ms;          /* stop_lock               */
static uint32_t          stop_last_paused;      /* stop_lock               */
static uint32_t          stop_last_by;          /* stop_lock               */
static bool              stop_started;          /* atomic                  */

/* Ctrl+Alt+Pause, from the keyboard's interrupt (input.h): count it and
 * wake the thread. No other lock, no allocation. */
static void stop_key_pressed(void)
{
    uint64_t flags = spin_lock_irqsave(&stop_lock);
    stop_presses++;
    wait_queue_wake_all(&stop_queue);
    spin_unlock_irqrestore(&stop_lock, flags);
}

/* Pause every active agent; how many were paused (their names, comma
 * separated, in `names` as far as they fit). */
static size_t pause_all(uint32_t by, char *names, size_t size)
{
    uint32_t ids[AGENTS_MAX];
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    for (int i = 0; i < AGENTS_MAX; i++) {
        struct agent *a = slots[i];
        if (a != NULL && !a->removed && a->state == AGENT_STATE_ACTIVE)
            ids[count++] = a->id;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    size_t paused = 0;
    names[0] = '\0';
    for (size_t i = 0; i < count; i++) {
        char name[AGENT_NAME_MAX] = "";
        /* -EALREADY or -ESRCH: paused, stopped or removed meanwhile -
         * nothing left to do for that one. */
        if (set_paused(ids[i], true, by, "paused by Ctrl+Alt+Pause (the person at the keyboard)",
                       true, name) != 0)
            continue;
        paused++;
        size_t used = strlen(names);
        if (used + strlen(name) + 3 < size)
            ksnprintf(names + used, size - used, "%s%s", used > 0 ? ", " : "", name);
    }
    return paused;
}

__attribute__((noreturn)) static int stop_thread(void *argument)
{
    (void)argument;
    cred_set_current(CRED_ROOT);
    uint64_t handled = 0;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&stop_lock);
        while (stop_presses == handled)
            wait_queue_wait_idle(&stop_queue, &stop_lock, WAIT_FOREVER);
        uint64_t presses = stop_presses;
        spin_unlock_irqrestore(&stop_lock, flags);

        /* Who acted: the person logged in, else root (the console). */
        struct cred person;
        uint32_t by = session_user(NULL, 0, &person) ? person.uid : UID_ROOT;
        char names[160];
        size_t paused = pause_all(by, names, sizeof names);
        klog_warn("Agents: Ctrl+Alt+Pause: %lu agent(s) paused%s%s (resume each with "
                  "'agents resume NAME')", (unsigned long)paused, paused > 0 ? ": " : "", names);
        security_event(SECURITY_EVENT_AGENT, by, 0, "*",
                       "Ctrl+Alt+Pause: every agent paused (%lu)%s%s", (unsigned long)paused,
                       paused > 0 ? ": " : "", names);
        security_service_kick();        /* the records to their files */
        handled = presses;
        /* The answer AGENT_STOP_KEY gives (the desktop's notice, K434):
         * the round and what it did, together. */
        flags = spin_lock_irqsave(&stop_lock);
        stop_last_ms = timer_uptime_ms();
        stop_last_paused = paused > UINT32_MAX ? UINT32_MAX : (uint32_t)paused;
        stop_last_by = by;
        __atomic_store_n(&stop_rounds, handled, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&stop_lock, flags);
    }
}

int agents_stop_key_start(void)
{
    if (__atomic_exchange_n(&stop_started, true, __ATOMIC_ACQ_REL))
        return 0;
    struct thread *t = thread_create("agents-stop", stop_thread, NULL);
    if (t == NULL) {
        __atomic_store_n(&stop_started, false, __ATOMIC_RELEASE);
        klog_fail("Agents: can't start the Ctrl+Alt+Pause thread (out of memory): the key "
                  "does nothing; 'agents pause NAME' still works");
        return -ENOMEM;
    }
    thread_detach(t);
    input_set_agent_pause_handler(stop_key_pressed);
    return 0;
}

uint64_t agents_stop_key_rounds(void)
{
    return __atomic_load_n(&stop_rounds, __ATOMIC_ACQUIRE);
}

int agents_stop_key_may_read(const struct cred *me)
{
    if (me->agent != 0)
        return -EPERM;                  /* an agent watches no stop key */
    if (cred_is_root(me))
        return 0;
    /* The person at the keyboard: the one logged in. Anyone else would
     * learn when that person pressed a key. */
    struct cred person;
    if (session_user(NULL, 0, &person) && person.uid == me->uid)
        return 0;
    return -EPERM;
}

void agents_stop_key_status(struct agent_stop_key *out)
{
    memset(out, 0, sizeof *out);
    out->version = AGENT_STOP_KEY_VERSION;
    out->size = sizeof *out;
    uint64_t flags = spin_lock_irqsave(&stop_lock);
    out->rounds = __atomic_load_n(&stop_rounds, __ATOMIC_RELAXED);
    out->last_ms = stop_last_ms;
    out->last_paused = stop_last_paused;
    out->last_by = stop_last_by;
    spin_unlock_irqrestore(&stop_lock, flags);
}

uint64_t agents_stop_key_presses(void)
{
    uint64_t flags = spin_lock_irqsave(&stop_lock);
    uint64_t presses = stop_presses;
    spin_unlock_irqrestore(&stop_lock, flags);
    return presses;
}

long agent_stop(uint32_t id, uint32_t by)
{
    uint64_t up;
    int64_t when = clock_now(&up);
    mutex_lock(&pause_mutex);         /* never a lock an agent can hold (K991) */
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    if (a != NULL) {
        a->state = AGENT_STATE_STOPPED;     /* no new program (spawn's check) */
        /* A question it asked has nobody to hear the answer now. */
        if (a->question.state == AGENT_QUESTION_WAITING && !a->answering)
            question_end_locked(a, AGENT_QUESTION_WITHDRAWN, -ECANCELED,
                                AGENT_APPROVAL_REQUIRED, 0, by,
                                "withdrawn: its programs were stopped", when, up);
    }
    char name[AGENT_NAME_MAX] = "";
    if (a != NULL)
        strlcpy(name, a->name, sizeof name);
    spin_unlock_irqrestore(&agents_lock, flags);
    if (a == NULL) {
        mutex_unlock(&pause_mutex);
        return -ESRCH;
    }
    /* Ended whatever they are doing, suspended ones included (a kill
     * wakes a suspended thread: process.c, return to user). */
    size_t n = for_each_program(id, kill_one, NULL);
    char count[32];
    ksnprintf(count, sizeof count, "%lu program(s)", (unsigned long)n);
    flags = spin_lock_irqsave(&agents_lock);
    a = lookup_locked(id);
    if (a != NULL)
        record_locked(a, AGENT_RECORD_STOPPED, AGENT_RIGHT_CONTROL, (int32_t)0, 0, current_pid(),
                      by, count, "its programs ended", when, up);
    spin_unlock_irqrestore(&agents_lock, flags);
    mutex_unlock(&pause_mutex);
    security_service_kick();
    security_event(SECURITY_EVENT_AGENT, by, current_pid(), name, "stopped: %s ended", count);
    return (long)n;
}

static void (*remove_test_hook)(uint32_t id);    /* tests: between the stop and the removal */

void agents_test_remove_hook(void (*hook)(uint32_t id))
{
    __atomic_store_n(&remove_test_hook, hook, __ATOMIC_RELEASE);
}

int agent_remove(uint32_t id, uint32_t by)
{
    long stopped = agent_stop(id, by);
    if (stopped < 0)
        return (int)stopped;
    void (*hook)(uint32_t) = __atomic_exchange_n(&remove_test_hook, NULL, __ATOMIC_ACQ_REL);
    if (hook != NULL)
        hook(id);
    uint64_t up;
    int64_t when = clock_now(&up);
    char folder[FILE_PATH_MAX];
    bool store = security_store_path(folder);
    mutex_lock(&control_mutex);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    struct agent *gone = NULL;
    char name[AGENT_NAME_MAX] = "";
    bool timed = false;
    if (a != NULL) {
        strlcpy(name, a->name, sizeof name);
        record_locked(a, AGENT_RECORD_REMOVED, AGENT_RIGHT_CONTROL, 0, 0, current_pid(), by, "",
                      "removed: its grants are gone", when, up);
        timed = a->timed > 0;
        a->grant_count = a->net_grants = a->timed = 0;
        a->removed = true;
        a->revocations++;
        /* Kept until its records are in its file - unless there is no
         * file to write them to. */
        gone = reclaim_locked(a, !store);
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    /* Audit 8 (K982): its owner's AGENT_SPAWN between the stop above and
     * the removal made it active again and started a program the stop
     * never saw. Removed now, nothing more starts (spawn's check reads
     * the registry under the process lock, and a program that passed it
     * is in the process list by then): this walk ends every one left. */
    if (a != NULL)
        for_each_program(id, kill_one, NULL);
    mutex_unlock(&control_mutex);
    if (a == NULL)
        return -ESRCH;
    /* Its programs are being ended; whatever they still hold goes. */
    kfree(gone);
    if (timed)
        expiry_kick();                  /* its timed grants went too (K938) */
    security_service_kick();
    security_event(SECURITY_EVENT_AGENT, by, current_pid(), name, "agent removed (id %u)", id);
    return 0;
}

void agents_owner_new(uint32_t owner)
{
    mutex_lock(&control_mutex);
    for (size_t i = 0; i < OWNERS_GONE_KEPT; i++)
        if (owners_gone[i] == owner)
            owners_gone[i] = 0;
    mutex_unlock(&control_mutex);
}

size_t agents_owner_gone(uint32_t owner, uint32_t by)
{
    /* Marked first, under control_mutex (agent_create looks under it):
     * from here no agent is made for it, and every one made before is in
     * the registry for the scan below. */
    mutex_lock(&control_mutex);
    if (!owner_gone_locked(owner)) {
        owners_gone[owners_gone_next] = owner;
        owners_gone_next = (owners_gone_next + 1) % OWNERS_GONE_KEPT;
    }
    mutex_unlock(&control_mutex);
    uint32_t ids[AGENTS_MAX];
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    for (int i = 0; i < AGENTS_MAX; i++) {
        struct agent *a = slots[i];
        if (a != NULL && !a->removed && a->owner == owner)
            ids[count++] = a->id;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    size_t removed = 0;
    for (size_t i = 0; i < count; i++)
        if (agent_remove(ids[i], by) == 0)  /* (-ESRCH: removed meanwhile) */
            removed++;
    if (removed > 0)
        klog_info("Agents: account %u was deleted: its %lu agent(s) were stopped and removed",
                  owner, (unsigned long)removed);
    return removed;
}

void agent_started(uint32_t id, int64_t pid, const char *path, uint32_t by)
{
    char detail[48];
    ksnprintf(detail, sizeof detail, "program %ld started as it", (long)pid);
    record(id, AGENT_RECORD_STARTED, AGENT_RIGHT_CONTROL, 0, AGENT_RULE_NONE, 0, by, path,
           detail);
    char name[AGENT_NAME_MAX];
    if (agent_name_of(id, name))
        security_event(SECURITY_EVENT_AGENT, by, pid, name, "started %s (process %ld)", path,
                       (long)pid);
}

/* --------------------------------------------------- timed grants end -- */

/* The next grant to end over all agents (uptime ms), UINT64_MAX none. */
static uint64_t next_end(void)
{
    uint64_t next = UINT64_MAX;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    for (int i = 0; i < AGENTS_MAX; i++) {
        struct agent *a = slots[i];
        if (a == NULL || a->removed || a->timed == 0)
            continue;
        for (uint32_t j = 0; j < a->grant_count; j++)
            if (a->grants[j].g.expires_ms != 0 && a->grants[j].g.expires_ms < next)
                next = a->grants[j].g.expires_ms;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    return next;
}

/* End every grant whose time is up (they already allow nothing: the
 * checks compare the time); then close what they covered. */
static void end_grants(uint64_t now)
{
    uint64_t up;
    int64_t when = clock_now(&up);
    struct close_pass *pass = kzalloc(sizeof *pass);
    if (pass == NULL) {
        /* They allow nothing already (the checks compare the time); the
         * closing waits for the next round. */
        klog_warn("Agents: no memory to end timed grants now; trying again");
        return;
    }
    mutex_lock(&control_mutex);
    for (int i = 0; i < AGENTS_MAX; i++) {
        uint32_t id = 0;
        size_t ended = 0;
        char name[AGENT_NAME_MAX] = "";
        pass->count = 0;
        uint64_t flags = spin_lock_irqsave(&agents_lock);
        struct agent *a = slots[i];
        if (a != NULL && !a->removed && a->timed > 0) {
            for (uint32_t j = 0; j < a->grant_count;) {
                struct kgrant *k = &a->grants[j];
                if (k->g.expires_ms == 0 || now < k->g.expires_ms) {
                    j++;
                    continue;
                }
                char text[AGENT_GRANT_TEXT_MAX];
                agent_grant_format(&k->g, text, sizeof text);
                record_locked(a, AGENT_RECORD_EXPIRED, AGENT_RIGHT_CONTROL, 0, k->g.id, 0, 0,
                              text, "its time ended", when, up);
                pass->taken[pass->count++] = *k;
                drop_grant_locked(a, j);
                ended++;
                a->revocations++;
            }
            id = a->id;
            strlcpy(name, a->name, sizeof name);
        }
        spin_unlock_irqrestore(&agents_lock, flags);
        if (ended > 0) {
            size_t closed = close_uncovered(id, pass);
            security_event(SECURITY_EVENT_AGENT, UID_ROOT, 0, name,
                           "%lu timed grant(s) ended (%lu open closed)", (unsigned long)ended,
                           (unsigned long)closed);
        }
    }
    mutex_unlock(&control_mutex);
    kfree(pass);
    security_service_kick();
}

__attribute__((noreturn)) static int expiry_thread(void *argument)
{
    (void)argument;
    cred_set_current(CRED_ROOT);
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&expiry_lock);
        uint64_t seen = expiry_seq;
        spin_unlock_irqrestore(&expiry_lock, flags);
        uint64_t end = next_end();
        void (*hook)(void) = __atomic_load_n(&expiry_gap_hook, __ATOMIC_ACQUIRE);
        if (hook != NULL)
            hook();
        flags = spin_lock_irqsave(&expiry_lock);
        /* With no timed grant it waits for work: an idle wait (K126), or
         * the watchdog took the thread for hung after 120 s without a
         * timed grant (found by the full test run, 29 December 2026).
         * A kick since its look: it looks again first. The clock is read
         * once (audit 8): read twice, a millisecond ticking over between
         * the test and the subtraction wrapped it into a wait of
         * centuries. */
        bool kicked = expiry_seq != seen;
        uint64_t now = timer_uptime_ms();
        if (kicked)
            ;                           /* a kick came: look again */
        else if (end == UINT64_MAX)
            wait_queue_wait_idle(&expiry_queue, &expiry_lock, WAIT_FOREVER);
        else if (now < end)
            wait_queue_wait(&expiry_queue, &expiry_lock, timer_deadline_ms(end - now));
        spin_unlock_irqrestore(&expiry_lock, flags);
        now = timer_uptime_ms();
        if (end != UINT64_MAX && now >= end)
            end_grants(now);
    }
}

void agents_set_expiry_gap_hook_for_tests(void (*hook)(void))
{
    __atomic_store_n(&expiry_gap_hook, hook, __ATOMIC_RELEASE);
}

static void expiry_kick(void)
{
    uint64_t flags = spin_lock_irqsave(&expiry_lock);
    expiry_seq++;
    wait_queue_wake_all(&expiry_queue);
    spin_unlock_irqrestore(&expiry_lock, flags);
}

static void expiry_thread_start(void)
{
    if (__atomic_exchange_n(&expiry_started, true, __ATOMIC_ACQ_REL))
        return;
    struct thread *t = thread_create("agent-grants", expiry_thread, NULL);
    if (t == NULL) {
        /* The checks still compare the time: a timed grant allows nothing
         * once it ended. Only the closing of what it covered waits for
         * the next revocation. Said loudly. */
        __atomic_store_n(&expiry_started, false, __ATOMIC_RELEASE);
        klog_fail("Agents: can't start the thread that ends timed grants (out of memory); "
                  "they still allow nothing once ended");
        return;
    }
    thread_detach(t);
}

/* ----------------------------------------------------- records to disk -- */

/* 0 until the first agent is made (agent_create asks, with no lock
 * held); then fixed for the boot. */
static uint64_t boot_tag;

uint64_t agents_boot_tag(void)
{
    uint64_t t = __atomic_load_n(&boot_tag, __ATOMIC_ACQUIRE);
    if (t != 0)
        return t;
    /* Uniqueness, not secrecy: the generator's bytes, even before it is
     * fully seeded, with the uptime folded in; never 0. */
    random_bytes(&t, sizeof t);
    t ^= timer_uptime_ms() * 0x9E3779B97F4A7C15ull;
    if (t == 0)
        t = 1;
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&boot_tag, &expected, t, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        t = expected;                   /* another CPU's came first */
    return t;
}

size_t agent_record_format(const struct agent_record *r, const char *name, char *out, size_t size)
{
    char when[TIME_STRING_SIZE] = "(clock unknown)";
    if (r->time != 0) {
        struct date_time dt;
        time_from_unix(r->time, &dt);
        time_format(&dt, when);
    }
    const char *approval = r->approval == AGENT_APPROVAL_NONE ? "none"
                         : r->approval == AGENT_APPROVAL_REQUIRED ? "required"
                         : r->approval == AGENT_APPROVAL_GRANTED ? "granted" : "denied";
    /* boot= (K889): ids and seqs start again at each boot, and one
     * person's agent of the same name writes to the same file in every
     * boot - the boot's own random tag tells their lines apart. rule=:
     * the rule that decided, as a code (version 2). */
    return (size_t)ksnprintf(out, size,
                             "%s v%u boot=%016lx seq=%lu agent=%s id=%u uid=%u pid=%ld kind=%s "
                             "right=%s result=%d rule=%s approval=%s grant=%u detail=\"%s\" "
                             "target=\"%s\"\n",
                             when, r->version,
                             /* Only read here: agent_record_format runs under
                              * agents_lock (agents_records_pending), and the
                              * generator is no leaf (review). A record exists
                              * only once an agent was made, which set it. */
                             (unsigned long)__atomic_load_n(&boot_tag, __ATOMIC_ACQUIRE),
                             (unsigned long)r->seq, name, r->agent, r->uid, (long)r->pid,
                             agent_record_kind_name(r->kind), right_name(r->right), r->result,
                             agent_rule_name(r->rule), approval, r->grant, r->detail, r->target);
}

/* The "records lost" line at the start of `out` (`size` > 1); its length.
 * ksnprintf answers the length it wanted, and the notice with a long name
 * is longer than the 96 bytes the caller checks for: the length is held
 * to what was written (audit 8, K989) - before, `used` passed `size` and
 * the next `size - used` wrapped round. A cut notice still ends in '\n'. */
static size_t lost_notice(char *out, size_t size, uint64_t lost, const char *name)
{
    size_t want = (size_t)ksnprintf(out, size, "(%lu record(s) of %s were lost before they "
                                    "could be written: its own flood)\n",
                                    (unsigned long)lost, name);
    size_t used = want < size ? want : size - 1;
    out[used - 1] = '\n';
    return used;
}

size_t agents_test_lost_notice(char *out, size_t size, uint64_t lost, const char *name)
{
    return lost_notice(out, size, lost, name);
}

size_t agents_records_pending(char *out, size_t size, char *name, size_t name_size,
                              uint32_t *agent_out, uint64_t *last_out)
{
    char line[512];
    size_t used = 0;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    for (uint32_t step = 0; step < AGENTS_MAX && used == 0; step++) {
        uint32_t i = (log_cursor + step) % AGENTS_MAX;
        struct agent *a = slots[i];
        if (a == NULL || a->written >= a->made)
            continue;
        log_cursor = (i + 1) % AGENTS_MAX;
        ksnprintf(name, name_size, "agent-%u-%s.log", a->owner, a->name);
        uint64_t n = a->written;
        uint64_t oldest = a->made > AGENT_RECORDS_KEPT ? a->made - AGENT_RECORDS_KEPT : 0;
        if (n < oldest && size > 96) {
            used = lost_notice(out, size, oldest - n, a->name);
            n = oldest;
        }
        for (; n < a->made; n++) {
            size_t len = agent_record_format(&a->ring[n % AGENT_RECORDS_KEPT], a->name, line,
                                             sizeof line);
            if (len >= sizeof line)
                len = sizeof line - 1;
            if (used + len > size)
                break;
            memcpy(out + used, line, len);
            used += len;
        }
        *agent_out = a->id;
        *last_out = n;                  /* records up to n (a count) */
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    return used;
}

void agents_records_written(uint32_t id, uint64_t last)
{
    struct agent *gone = NULL;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = slots[id & (AGENTS_MAX - 1)];
    if (a != NULL && a->id == id && last > a->written && last <= a->made) {
        a->written = last;
        gone = reclaim_locked(a, false);
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    kfree(gone);
}

/* ---------------------------------------------- questions to the person -- */

/*
 * TK5b (docs/AGENTS.md section 2.4). An agent asks for one grant with a
 * reason; the question waits (one per agent) until a person answers it
 * (AGENT_ANSWER: the desktop's dialog, or `agents answer`), until
 * agents_ask_wait_ms pass (looked at lazily, whenever questions are read,
 * asked or answered: nothing runs for it in between), or until the agent
 * is stopped. Asking grants nothing: only a person's ALLOW does, as
 * AGENT_GRANT would, with the one answering resolving the folder.
 */

/* Lock held: question of `a` ends; an ANSWERED record says how. */
static void question_end_locked(struct agent *a, uint32_t state, int32_t result,
                                uint32_t approval, uint32_t grant, uint32_t by,
                                const char *detail, int64_t when, uint64_t up)
{
    struct agent_question *q = &a->question;
    q->state = state;
    q->answered_ms = up;
    q->answered_by = by;
    q->grant_id = grant;
    clean_copy(q->detail, sizeof q->detail, detail);
    char text[AGENT_GRANT_TEXT_MAX];
    agent_grant_format(&q->grant, text, sizeof text);
    record_locked(a, AGENT_RECORD_ANSWERED, AGENT_RIGHT_CONTROL, result, grant, q->pid, by, text,
                  detail, when, up);
    a->ring[(a->made - 1) % AGENT_RECORDS_KEPT].approval = approval;
}

static void question_refused_locked(struct agent *a, uint64_t up);

/* Lock held: a waiting question whose time is up ends unanswered (and,
 * like a denial, keeps the agent quiet a while). */
static void question_expire_locked(struct agent *a, int64_t when, uint64_t up)
{
    if (a->question.state == AGENT_QUESTION_WAITING && !a->answering &&
        up >= a->question.ends_ms) {
        question_end_locked(a, AGENT_QUESTION_EXPIRED, -ETIMEDOUT, AGENT_APPROVAL_REQUIRED, 0, 0,
                            "nobody answered in time", when, up);
        question_refused_locked(a, up);
    }
}

int64_t agent_ask(const struct cred *me, const struct agent_ask *in)
{
    if (me->agent == 0)
        return -EPERM;                  /* only an agent asks for itself */
    if (in->version != AGENT_ASK_VERSION || in->reserved != 0 ||
        !agent_grant_valid(&in->grant) || !agent_reason_ok(in->reason))
        return -EINVAL;
    /* The folder is shown to the person to allow: it must read as it is
     * (K988) - no zero-width or direction marks, no broken UTF-8. */
    if (in->grant.kind == AGENT_GRANT_FOLDER &&
        !agent_shown_text_ok(in->grant.path, sizeof in->grant.path))
        return -EINVAL;
    uint64_t up;
    int64_t when = clock_now(&up);
    int64_t pid = current_pid();
    char text[AGENT_GRANT_TEXT_MAX];
    struct agent_grant g = in->grant;
    /* Only what a program may ask for: the kernel's fields start empty. */
    g.version = AGENT_GRANT_VERSION;
    g.id = g.granted_by = 0;
    g.created_ms = g.expires_ms = g.uses = g.last_used_ms = 0;
    agent_grant_format(&g, text, sizeof text);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(me->agent);
    int64_t result = 0;
    if (a == NULL) {
        result = -ESRCH;
    } else {
        question_expire_locked(a, when, up);
        if (a->question.state == AGENT_QUESTION_WAITING)
            result = -EBUSY;
        else if (up < a->quiet_until)
            result = -EAGAIN;
    }
    if (result == 0) {
        struct agent_question *q = &a->question;
        memset(q, 0, sizeof *q);
        q->version = AGENT_QUESTION_VERSION;
        q->size = sizeof *q;
        q->id = next_question++;
        if (next_question == 0)
            next_question = 1;
        q->agent = a->id;
        q->owner_uid = a->owner;
        q->state = AGENT_QUESTION_WAITING;
        strlcpy(q->agent_name, a->name, sizeof q->agent_name);
        q->asked_ms = up;
        q->ends_ms = up + agents_ask_wait_ms;
        q->pid = pid;
        q->grant = g;
        strlcpy(q->reason, in->reason, sizeof q->reason);
        record_locked(a, AGENT_RECORD_ASKED, AGENT_RIGHT_CONTROL, 0, 0, pid, a->owner, text,
                      "asked the person", when, up);
        a->ring[(a->made - 1) % AGENT_RECORDS_KEPT].approval = AGENT_APPROVAL_REQUIRED;
        result = q->id;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    if (result > 0)
        security_service_kick();
    return result;
}

long agent_questions_copy(const struct cred *me, struct agent_question *out, size_t max)
{
    uint64_t up;
    int64_t when = clock_now(&up);
    long n = 0;
    bool ended = false;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    for (int i = 0; i < AGENTS_MAX; i++) {
        struct agent *a = slots[i];
        if (a == NULL || a->removed || a->question.id == 0)
            continue;
        bool visible = me->agent != 0 ? me->agent == a->id
                                      : cred_is_root(me) || me->uid == a->owner;
        if (!visible)
            continue;
        uint64_t made = a->made;
        question_expire_locked(a, when, up);
        ended |= a->made != made;
        if ((size_t)n < max)
            out[n] = a->question;
        n++;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    if (ended)
        security_service_kick();
    return n;
}

/* Lock held: the live agent whose newest question is `question`. */
static struct agent *question_owner_locked(uint32_t question)
{
    for (int i = 0; i < AGENTS_MAX && question != 0; i++) {
        struct agent *a = slots[i];
        if (a != NULL && !a->removed && a->question.id == question)
            return a;
    }
    return NULL;
}

/* The quiet time after the n-th question in a row that wasn't granted:
 * agents_ask_quiet_ms, doubled each time up to 64 times (30 s .. 32 min
 * by default), so an agent the person keeps refusing or ignoring can't
 * keep putting windows in front of them. A grant starts it over. */
static uint64_t quiet_for(uint32_t level)
{
    return agents_ask_quiet_ms << (level < 6 ? level : 6);
}

/* Lock held: the question ended without a grant; the next waits longer. */
static void question_refused_locked(struct agent *a, uint64_t up)
{
    a->quiet_until = up + quiet_for(a->quiet_level);
    if (a->quiet_level < 6)
        a->quiet_level++;
}

/* Lock held: `a`'s question `question`, still waiting (expired lazily)?
 * 0, or -ENOENT, -EALREADY. */
static int question_waiting_locked(struct agent *a, uint32_t question, int64_t when, uint64_t up)
{
    if (a == NULL || a->removed || a->question.id != question)
        return -ENOENT;
    question_expire_locked(a, when, up);
    return a->question.state == AGENT_QUESTION_WAITING && !a->answering ? 0 : -EALREADY;
}

int64_t agent_answer(const struct cred *me, uint32_t question, uint32_t answer,
                     uint32_t duration_s)
{
    if (me->agent != 0)
        return -EPERM;                  /* an agent never answers, itself least */
    if (answer != AGENT_ANSWER_ALLOW && answer != AGENT_ANSWER_DENY &&
        answer != AGENT_ANSWER_DENY_SETTING)
        return -EINVAL;
    if (answer == AGENT_ANSWER_ALLOW && duration_s > AGENT_DURATION_MAX)
        return -EINVAL;
    uint64_t up;
    int64_t when = clock_now(&up);
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = question_owner_locked(question);
    int64_t result = a == NULL ? -ENOENT
                   : !cred_is_root(me) && me->uid != a->owner ? -EPERM
                   : question_waiting_locked(a, question, when, up);
    uint32_t id = a != NULL ? a->id : 0;
    struct agent_grant g;
    if (result == 0 && answer != AGENT_ANSWER_ALLOW) {
        bool setting = answer == AGENT_ANSWER_DENY_SETTING;
        question_end_locked(a, AGENT_QUESTION_DENIED, -EACCES, AGENT_APPROVAL_DENIED, 0, me->uid,
                            setting ? "denied: the person's setting says agents may not ask"
                                    : "denied by the person",
                            when, up);
        question_refused_locked(a, up);
    } else if (result == 0) {
        g = a->question.grant;
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    if (result < 0 || answer != AGENT_ANSWER_ALLOW) {
        security_service_kick();
        return result;
    }

    /* Allowed: the grant, as AGENT_GRANT would make it, for the time the
     * person chose. Made ready outside every lock (a slow disk must not
     * hold up a stop), with the answering person's rights. The person saw
     * the path the agent wrote: it must BE the folder granted - a link,
     * a "..", any spelling that resolves elsewhere is refused (else an
     * agent with a write grant could make "~/Work/notes" lead to "~"). */
    g.duration_s = duration_s;
    int err = 0;
    struct kgrant *k = grant_prepare(&g, &err);
    const char *why = NULL;
    if (k == NULL) {
        result = err;
        why = "denied: the folder couldn't be given (it is gone, or out of reach)";
    } else if (g.kind == AGENT_GRANT_FOLDER && strcmp(k->g.path, g.path) != 0) {
        result = -EXDEV;
        why = "denied: the folder named leads elsewhere (a link or ..)";
    }
    char name[AGENT_NAME_MAX] = "", text[AGENT_GRANT_TEXT_MAX] = "";
    bool timed = false;
    mutex_lock(&control_mutex);
    flags = spin_lock_irqsave(&agents_lock);
    a = lookup_locked(id);
    int still = question_waiting_locked(a, question, when, up);
    if (still == 0 && why == NULL)
        a->answering = true;            /* it can't end while the grant is made */
    spin_unlock_irqrestore(&agents_lock, flags);
    if (still < 0) {
        result = still;                 /* it ended meanwhile: nothing given */
    } else if (why == NULL) {
        result = grant_insert(id, k, me->uid, AGENT_APPROVAL_GRANTED, name, text);
        timed = result > 0 && k->g.expires_ms != 0;
        if (result < 0)
            why = "denied: the grant couldn't be made (no room, or it has it already)";
    }
    flags = spin_lock_irqsave(&agents_lock);
    a = lookup_locked(id);
    if (still == 0 && a != NULL && a->question.id == question) {
        a->answering = false;
        if (result > 0) {
            question_end_locked(a, AGENT_QUESTION_GRANTED, 0, AGENT_APPROVAL_GRANTED,
                                (uint32_t)result, me->uid, "allowed by the person", when, up);
            a->quiet_level = 0;
        } else {
            /* It can't be given: the question ends, so the agent hears
             * why at once instead of waiting it out. */
            question_end_locked(a, AGENT_QUESTION_DENIED, (int32_t)result, AGENT_APPROVAL_DENIED,
                                0, me->uid, why, when, up);
            question_refused_locked(a, up);
        }
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    mutex_unlock(&control_mutex);
    kfree(k);
    security_service_kick();
    if (result > 0) {
        security_event(SECURITY_EVENT_AGENT, me->uid, current_pid(), name,
                       "grant #%ld (asked for, allowed): %s", (long)result, text);
        if (timed)
            expiry_kick();
    }
    return result;
}

/* ----------------------------------------------------- the system call -- */

static struct cred caller_cred(void)
{
    struct process *me = process_current();
    return me != NULL ? process_cred(me) : cred_current();
}

/* May `me` change agent `id` (root, or its owner; never an agent)? */
static int may_control(const struct cred *me, uint32_t id)
{
    if (me->agent != 0)
        return -EPERM;
    uint32_t owner;
    if (!agent_owner(id, &owner))
        return -ESRCH;
    return cred_is_root(me) || me->uid == owner ? 0 : -EPERM;
}

/* May `me` read agent `id` (root, its owner, the agent itself)? */
static int may_read(const struct cred *me, uint32_t id)
{
    uint32_t owner;
    if (!agent_owner(id, &owner))
        return -ESRCH;
    if (me->agent != 0) {
        if (me->agent == id)
            return 0;
        agent_control_refused(me->agent, AGENT_RULE_NOT_AN_AGENTS, "another agent's grants or records",
                              "refused: an agent reads only its own");
        return -EPERM;
    }
    return cred_is_root(me) || me->uid == owner ? 0 : -EPERM;
}

static int64_t list(const struct cred *me, uint64_t out, uint64_t max_in)
{
    size_t max = max_in > AGENTS_MAX ? AGENTS_MAX : (size_t)max_in;
    if (max > 0 && !user_range_ok(out, max * sizeof(struct agent_info)))
        return -EFAULT;
    struct agent_info *infos = kmalloc(sizeof *infos * AGENTS_MAX);
    if (infos == NULL)
        return -ENOMEM;
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    for (int i = 0; i < AGENTS_MAX; i++) {
        struct agent *a = slots[i];
        if (a == NULL || a->removed)
            continue;
        bool visible = me->agent != 0 ? me->agent == a->id
                                      : cred_is_root(me) || me->uid == a->owner;
        if (visible)
            info_locked(a, &infos[n++]);
    }
    spin_unlock_irqrestore(&agents_lock, flags);
    for (size_t i = 0; i < n; i++)
        infos[i].processes = (uint32_t)for_each_program(infos[i].id, NULL, NULL);
    size_t copy = n < max ? n : max;
    int err = copy > 0 && copy_to_user((void *)out, infos, copy * sizeof *infos) < 0 ? -EFAULT
                                                                                    : 0;
    kfree(infos);
    return err < 0 ? err : (int64_t)n;
}

void agent_may_run_again(uint32_t id)
{
    /* It may run again: a stopped agent becomes active (a paused one
     * stays paused: its new program starts held). */
    uint64_t flags = spin_lock_irqsave(&agents_lock);
    struct agent *a = lookup_locked(id);
    if (a != NULL && a->state == AGENT_STATE_STOPPED)
        a->state = AGENT_STATE_ACTIVE;
    spin_unlock_irqrestore(&agents_lock, flags);
}

static int64_t spawn(const struct cred *me, uint32_t id, uint64_t user_spawn)
{
    struct agent_spawn s;
    if (copy_from_user(&s, (const void *)user_spawn, sizeof s) < 0)
        return -EFAULT;
    if (s.argc > AGENT_SPAWN_ARGS_MAX)
        return -E2BIG;
    char cwd[FILE_PATH_MAX];
    struct process *self = process_current();
    if (s.cwd != NULL) {
        char raw[FILE_PATH_MAX];
        long n = copy_string_from_user(raw, s.cwd, sizeof raw);
        if (n < 0)
            return n == -ENAMETOOLONG ? -EINVAL : n;
        if (raw[0] != '/' || vfs_normalize(raw, cwd) < 0)
            return -EINVAL;
    } else if (self != NULL) {
        process_get_cwd(self, cwd);
    } else {
        strlcpy(cwd, "/", sizeof cwd);
    }
    uint32_t owner;
    if (!agent_owner(id, &owner))
        return -ESRCH;
    struct account_entry account;
    if (!account_by_uid(owner, &account))
        return -ESRCH;
    agent_may_run_again(id);
    struct cred cred = { account.uid, account.gid, id };
    struct process *child = NULL;
    int64_t pid = spawn_from_user_agent((uint64_t)s.program, (uint64_t)s.argv, s.argc, cwd,
                                        &cred, SPAWN_NEW_GROUP | SPAWN_HOLD, id, &child);
    if (pid < 0)
        return pid;
    agent_started(id, pid, child->path, me->uid);
    process_put(child);
    return pid;
}

/* What an agent may never do through SYS_SECURITY's AGENT_* operations:
 * make, change, start, stop or answer for agents, itself included, nor
 * watch the stop key (abi/agent.h, WHO MAY). Its words, or NULL. */
static const char *escalation(uint64_t op)
{
    switch (op) {
    case AGENT_CREATE:   return "AGENT_CREATE (making an agent)";
    case AGENT_REMOVE:   return "AGENT_REMOVE (removing an agent)";
    case AGENT_GRANT:    return "AGENT_GRANT (giving a grant)";
    case AGENT_REVOKE:   return "AGENT_REVOKE (taking a grant back)";
    case AGENT_SPAWN:    return "AGENT_SPAWN (starting a program as an agent)";
    case AGENT_PAUSE:    return "AGENT_PAUSE";
    case AGENT_RESUME:   return "AGENT_RESUME";
    case AGENT_STOP:     return "AGENT_STOP";
    case AGENT_ANSWER:   return "AGENT_ANSWER (answering a question)";
    case AGENT_STOP_KEY: return "AGENT_STOP_KEY (the person's stop key)";
    case AGENT_SERVICE_REFUSED: return "AGENT_SERVICE_REFUSED (a service's refusal record)";
    default:             return NULL;
    }
}

/*
 * AGENT_SERVICE_REFUSED (K1433, abi/agent.h): a system service's refusal
 * of an agent's request, into that agent's action record. Who may: only
 * the kernel's idea of a system service (process_may_record_service_
 * refusals); for whom: only an agent whose message, as the kernel stamped
 * it, the caller took off a port and hasn't used for a record yet. The
 * service's name is the kernel's (the program's), never the caller's
 * words; its words are only what was asked and which rule decided, both
 * checked as text a person reads.
 */
static int64_t service_refused(uint64_t user)
{
    struct process *me = process_current();
    if (me == NULL || !process_may_record_service_refusals(me))
        return -EPERM;
    struct agent_service_refusal r;
    if (copy_from_user(&r, (const void *)user, sizeof r) < 0)
        return -EFAULT;
    if (r.version != AGENT_REFUSAL_VERSION || r.reserved != 0 || r.result >= 0 ||
        r.result < -4095 || !agent_shown_text_ok(r.what, sizeof r.what) ||
        !agent_shown_text_ok(r.rule, sizeof r.rule))
        return -EINVAL;
    if (!process_agent_message_use(me, r.agent, r.pid))
        return -ENOENT;
    uint32_t owner = 0;
    if (!agent_owner(r.agent, &owner))
        return -ESRCH;
    char target[sizeof ((struct agent_record *)0)->target];
    ksnprintf(target, sizeof target, "%s: %s", me->name, r.what);
    record_for(r.agent, AGENT_RECORD_SERVICE, AGENT_RIGHT_CALL, r.result, AGENT_RULE_SERVICE, 0,
               r.pid, owner, target, r.rule);
    return 0;
}

int64_t agent_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    struct cred me = caller_cred();
    uint32_t id = (uint32_t)a;
    int err;
    /* An agent's program trying what only a person or root may (K889):
     * refused as before, -EPERM, and now its own record says so - an
     * agent reaching for more power is what its person most needs to
     * see. */
    const char *reach = me.agent != 0 ? escalation(op) : NULL;
    if (reach != NULL) {
        agent_control_refused(me.agent, AGENT_RULE_NOT_AN_AGENTS, reach,
                              "refused: an agent never makes, changes or answers for agents");
        return -EPERM;
    }
    if (op == AGENT_SERVICE_REFUSED)
        return service_refused(a);
    if (op != AGENT_CREATE && op != AGENT_LIST && op != AGENT_SELF && op != AGENT_ASK &&
        op != AGENT_QUESTIONS && op != AGENT_STOP_KEY && a > UINT32_MAX)
        return -ESRCH;
    switch (op) {
    case AGENT_CREATE: {
        if (me.agent != 0)
            return -EPERM;
        char name[AGENT_NAME_MAX + 1];
        long n = copy_string_from_user(name, (const char *)a, sizeof name);
        if (n < 0)
            return n == -ENAMETOOLONG ? -EINVAL : n;
        uint32_t owner = b == AGENT_OWNER_SELF ? me.uid : (uint32_t)b;
        if (b > UINT32_MAX)
            return -EINVAL;
        if (!cred_is_root(&me) && (owner != me.uid || !may_own(me.uid)))
            return -EPERM;
        uint32_t new_id;
        err = agent_create(name, owner, me.uid, &new_id);
        return err < 0 ? err : (int64_t)new_id;
    }
    case AGENT_REMOVE:
        if ((err = may_control(&me, id)) < 0)
            return err;
        return agent_remove(id, me.uid);
    case AGENT_GRANT: {
        if ((err = may_control(&me, id)) < 0)
            return err;
        struct agent_grant *g = kmalloc(sizeof *g);
        if (g == NULL)
            return -ENOMEM;
        int64_t result = copy_from_user(g, (const void *)b, sizeof *g) < 0 ? -EFAULT
                                                                           : agent_grant_add(id, g, me.uid);
        kfree(g);
        return result;
    }
    case AGENT_REVOKE:
        if ((err = may_control(&me, id)) < 0)
            return err;
        return b > UINT32_MAX ? -ENOENT : agent_revoke(id, (uint32_t)b, me.uid);
    case AGENT_SPAWN:
        if ((err = may_control(&me, id)) < 0)
            return err;
        return spawn(&me, id, b);
    case AGENT_PAUSE:
    case AGENT_RESUME:
        if ((err = may_control(&me, id)) < 0)
            return err;
        return agent_set_paused(id, op == AGENT_PAUSE, me.uid);
    case AGENT_STOP:
        if ((err = may_control(&me, id)) < 0)
            return err;
        return agent_stop(id, me.uid);
    case AGENT_LIST:
        return list(&me, a, b);
    case AGENT_GRANTS: {
        if ((err = may_read(&me, id)) < 0)
            return err;
        size_t max = c > AGENT_GRANTS_MAX ? AGENT_GRANTS_MAX : (size_t)c;
        if (max > 0 && !user_range_ok(b, max * sizeof(struct agent_grant)))
            return -EFAULT;
        struct agent_grant *grants = kmalloc(sizeof *grants * AGENT_GRANTS_MAX);
        if (grants == NULL)
            return -ENOMEM;
        long total = agent_grants_copy(id, grants, max);
        size_t n = total > 0 ? ((size_t)total < max ? (size_t)total : max) : 0;
        err = n > 0 && copy_to_user((void *)b, grants, n * sizeof *grants) < 0 ? -EFAULT : 0;
        kfree(grants);
        return err < 0 ? err : total;
    }
    case AGENT_RECORDS: {
        if ((err = may_read(&me, id)) < 0)
            return err;
        size_t max = c > AGENT_RECORDS_KEPT ? AGENT_RECORDS_KEPT : (size_t)c;
        if (max == 0)
            return 0;
        if (!user_range_ok(b, max * sizeof(struct agent_record)))
            return -EFAULT;
        struct agent_record *records = kmalloc(sizeof *records * max);
        if (records == NULL)
            return -ENOMEM;
        long n = agent_records_copy(id, records, max, d);
        err = n > 0 && copy_to_user((void *)b, records, (size_t)n * sizeof *records) < 0
                  ? -EFAULT : 0;
        kfree(records);
        return err < 0 ? err : n;
    }
    case AGENT_ASK: {
        struct agent_ask *ask = kmalloc(sizeof *ask);
        if (ask == NULL)
            return -ENOMEM;
        int64_t result = copy_from_user(ask, (const void *)a, sizeof *ask) < 0 ? -EFAULT
                                                                              : agent_ask(&me, ask);
        kfree(ask);
        return result;
    }
    case AGENT_QUESTIONS: {
        size_t max = b > AGENTS_MAX ? AGENTS_MAX : (size_t)b;
        if (max > 0 && !user_range_ok(a, max * sizeof(struct agent_question)))
            return -EFAULT;
        struct agent_question *qs = kmalloc(sizeof *qs * AGENTS_MAX);
        if (qs == NULL)
            return -ENOMEM;
        long total = agent_questions_copy(&me, qs, max);
        size_t n = (size_t)total < max ? (size_t)total : max;
        err = n > 0 && copy_to_user((void *)a, qs, n * sizeof *qs) < 0 ? -EFAULT : 0;
        kfree(qs);
        return err < 0 ? err : total;
    }
    case AGENT_ANSWER:
        if (b > UINT32_MAX || c > UINT32_MAX)
            return -EINVAL;
        return agent_answer(&me, id, (uint32_t)b, (uint32_t)c);
    case AGENT_STOP_KEY: {
        /* What Ctrl+Alt+Pause did (K434): the desktop's notice. */
        if ((err = agents_stop_key_may_read(&me)) < 0)
            return err;
        struct agent_stop_key status;
        agents_stop_key_status(&status);
        return copy_to_user((void *)a, &status, sizeof status) < 0 ? -EFAULT : 0;
    }
    case AGENT_SELF: {
        if (me.agent == 0)
            return -ENOENT;
        struct agent_info info;
        err = agent_info_get(me.agent, &info);
        if (err < 0)
            return err;
        return copy_to_user((void *)a, &info, sizeof info) < 0 ? -EFAULT : 0;
    }
    default:
        return -EINVAL;
    }
}
