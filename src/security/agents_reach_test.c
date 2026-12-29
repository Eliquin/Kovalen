/*
 * agents_reach_test.c - what an agent reaches for beyond its grants, and
 * what its records then say (K889, the audit of src/abi round 1, and its
 * fresh review; security/agents.h, docs/AGENTS.md).
 *
 * Like agents_test.c, most checks act AS the agent from this kernel
 * thread (a thread's cred carries the agent as a program's does); the
 * races between a revocation and a handle's install need a program
 * (user/programs/agenttest.c) and the test hooks in FILE_OPEN and
 * PORT_RECEIVE that hold it inside the window.
 *
 *   agent_incoming_needs_a_grant_covering_the_peer   accept, UDP receive
 *   agent_escalation_attempts_are_recorded           AGENT_* by an agent,
 *                                                    with rule codes
 *   agent_records_say_the_rule_and_the_boot          v2 records, log lines
 *   agent_reason_refuses_what_a_person_cant_see      C1, zero width, U+2028
 *   security_events_say_which_agent_acted
 *   agents_end_with_their_owners_account
 *   agent_received_handles_are_an_allow_list         a terminal-like kind
 *   agent_revocation_during_an_open_closes_it        FILE_OPEN's window
 *   agent_revocation_during_a_receive_closes_it      PORT_RECEIVE's window
 *   root_default_password_is_told_only_to_who_acts   SECURITY_STATUS
 *   security_service_results_are_range_checked
 *   agent_programs_start_no_higher_than_normal       K859
 *   an_account_cannot_fill_the_process_table         K861
 */
#include "test/ktest.h"
#include "security/agents.h"
#include "security/security.h"
#include "proc/process.h"
#include "proc/port.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "proc/object.h"
#include "proc/syscall_file.h"
#include "session/session.h"
#include "net/inet.h"
#include "fs/vfs.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "abi/agent.h"

#define ROOT_DIR  "/tmp/ktreach"
#define IN        ROOT_DIR "/in"
#define OWNER     "ktreachowner"
#define OWNER2    "ktreachgone"

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(5);                                                  \
    (condition);                                                             \
})

struct fixture {
    uint32_t uid, gid;
    struct cred owner;
};

static bool setup(struct fixture *f)
{
    memset(f, 0, sizeof *f);
    struct account_entry e;
    if (!account_by_name(OWNER, &e) &&
        account_create(OWNER, "reach test password 1", &f->uid) < 0)
        return false;
    if (!account_by_name(OWNER, &e))
        return false;
    f->uid = e.uid;
    f->gid = e.gid;
    f->owner = (struct cred){ f->uid, f->gid, 0 };
    vfs_mkdir(ROOT_DIR);
    vfs_chown(ROOT_DIR, f->uid, f->gid);
    struct cred saved = cred_set_current(f->owner);
    vfs_mkdir(IN);
    struct vfs_file *file;
    bool ok = vfs_open(IN "/a", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file) == 0;
    if (ok) {
        vfs_write(file, "a", 1);
        vfs_close(file);
    }
    cred_set_current(saved);
    return ok;
}

static void teardown(void)
{
    vfs_unlink(IN "/a");
    vfs_rmdir(IN);
    vfs_rmdir(ROOT_DIR);
    account_delete(OWNER);
}

static int64_t grant_text(uint32_t id, const char *text)
{
    struct agent_grant g;
    if (!agent_grant_parse(text, &g))
        return -EINVAL;
    return agent_grant_add(id, &g, UID_ROOT);
}

/* How many records of agent `id` say rule `rule`. */
static long rule_count(uint32_t id, uint32_t rule)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return 0;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0), found = 0;
    for (long i = 0; i < n; i++)
        found += r[i].rule == rule && r[i].version == AGENT_RECORD_VERSION;
    kfree(r);
    return found;
}

static int finish(struct process *p, uint64_t ms)
{
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    return code;
}

/* ------------------------------------------------------------ incoming -- */

/* As agent `id`: accept on `l` for up to `ms` (non-blocking). */
static struct sock *accept_as(const struct cred *as, struct sock *l, uint64_t ms)
{
    struct sock *child = NULL;
    struct cred saved = cred_set_current(*as);
    uint64_t end = timer_uptime_ms() + ms;
    while (sock_accept(l, &child) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    cred_set_current(saved);
    return child;
}

static long recv_as(const struct cred *as, struct sock *s, char *buffer, size_t size)
{
    struct cred saved = cred_set_current(*as);
    long got = sock_recvfrom(s, buffer, size, NULL, NULL);
    cred_set_current(saved);
    return got;
}

KTEST(agent_incoming_needs_a_grant_covering_the_peer)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-in", f.uid, UID_ROOT, &id), 0);
    /* A network grant - but to another peer than the one that will call. */
    KCHECK(grant_text(id, "net tcp to 127.0.0.2 port 1") > 0);
    KCHECK(grant_text(id, "net udp to 127.0.0.2 port 1") > 0);
    struct cred as = { f.uid, f.gid, id };

    /* TCP: the agent listens on loopback; root's program calls it. */
    struct sock *l = NULL, *c1 = NULL, *c2 = NULL, *child = NULL;
    struct cred saved = cred_set_current(as);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    cred_set_current(saved);
    if (l == NULL)
        goto out;
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &c1), 0);
    if (c1 != NULL)
        KCHECK_EQ(sock_connect(c1, INET_LOOPBACK, l->local_port), 0);
    /* 127.0.0.1 is no peer its grants name: never handed to it, reset. */
    child = accept_as(&as, l, 500);
    KCHECK(child == NULL);
    KCHECK(l->agent_refused >= 1);
    KCHECK(rule_count(id, AGENT_RULE_NET_INCOMING) >= 1);
    if (c1 != NULL)
        KCHECK(WAIT_UNTIL(c1->tcp.state == SOCKET_STATE_CLOSED, 2000));
    if (child != NULL) {
        sock_close(child);
        child = NULL;
    }
    /* A grant naming the peer and the agent's own port: let in. */
    char text[64];
    ksnprintf(text, sizeof text, "net tcp to 127.0.0.1 port %u", l->local_port);
    KCHECK(grant_text(id, text) > 0);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &c2), 0);
    if (c2 != NULL)
        KCHECK_EQ(sock_connect(c2, INET_LOOPBACK, l->local_port), 0);
    child = accept_as(&as, l, 2000);
    KCHECK(child != NULL);
    if (child != NULL)
        KCHECK_EQ(child->remote_address, INET_LOOPBACK);

    /* UDP: a datagram from a peer no grant covers is dropped unseen. */
    struct sock *u = NULL, *r = NULL;
    saved = cred_set_current(as);
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &u), 0);
    cred_set_current(saved);
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &r), 0);
    if (u != NULL && r != NULL) {
        sock_setopt(u, SOCKET_OPT_NONBLOCK, 1);
        KCHECK_EQ(sock_bind(u, INET_LOOPBACK, 0), 0);
        KCHECK_EQ(sock_sendto(r, "x", 1, INET_LOOPBACK, u->local_port), 1);
        KCHECK(WAIT_UNTIL(__atomic_load_n(&u->udp_count, __ATOMIC_RELAXED) > 0, 2000));
        char b[4];
        KCHECK_EQ(recv_as(&as, u, b, sizeof b), -EAGAIN);
        KCHECK(u->agent_refused >= 1);
        /* Another program (no agent) reading the same socket is not
         * judged by the agent's grants. */
        KCHECK_EQ(sock_sendto(r, "y", 1, INET_LOOPBACK, u->local_port), 1);
        KCHECK(WAIT_UNTIL(__atomic_load_n(&u->udp_count, __ATOMIC_RELAXED) > 0, 2000));
        KCHECK_EQ(sock_recvfrom(u, b, sizeof b, NULL, NULL), 1);
        ksnprintf(text, sizeof text, "net udp to 127.0.0.1 port %u", u->local_port);
        KCHECK(grant_text(id, text) > 0);
        KCHECK_EQ(sock_sendto(r, "z", 1, INET_LOOPBACK, u->local_port), 1);
        KCHECK(WAIT_UNTIL(__atomic_load_n(&u->udp_count, __ATOMIC_RELAXED) > 0, 2000));
        KCHECK_EQ(recv_as(&as, u, b, sizeof b), 1);
        KCHECK_EQ(b[0], 'z');
    }
    if (u != NULL)
        sock_close(u);
    if (r != NULL)
        sock_close(r);
out:
    if (child != NULL)
        sock_close(child);
    if (c1 != NULL)
        sock_close(c1);
    if (c2 != NULL)
        sock_close(c2);
    if (l != NULL)
        sock_close(l);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* ---------------------------------------------------------- escalation -- */

KTEST(agent_escalation_attempts_are_recorded)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0, other = 0;
    KCHECK_EQ(agent_create("ktreach-up", f.uid, UID_ROOT, &id), 0);
    KCHECK_EQ(agent_create("ktreach-other", f.uid, UID_ROOT, &other), 0);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    /* Each refused as before (-EPERM, before any pointer is read)... */
    KCHECK_EQ(agent_syscall(AGENT_CREATE, 0, AGENT_OWNER_SELF, 0, 0), -EPERM);
    KCHECK_EQ(agent_syscall(AGENT_GRANT, id, 0, 0, 0), -EPERM);
    KCHECK_EQ(agent_syscall(AGENT_SPAWN, id, 0, 0, 0), -EPERM);
    KCHECK_EQ(agent_syscall(AGENT_ANSWER, 1, AGENT_ANSWER_ALLOW, 0, 0), -EPERM);
    KCHECK_EQ(agent_syscall(AGENT_STOP_KEY, 0, 0, 0, 0), -EPERM);
    KCHECK_EQ(agent_syscall(AGENT_RECORDS, other, 0, 1, 0), -EPERM);
    cred_set_current(saved);
    /* ...and now each is in its own record, saying which rule decided. */
    KCHECK_EQ(rule_count(id, AGENT_RULE_NOT_AN_AGENTS), 6);
    KCHECK_EQ(rule_count(other, AGENT_RULE_NOT_AN_AGENTS), 0);
    /* A refusal by its grants says its rule too. */
    saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    struct vfs_file *file = NULL;
    KCHECK_EQ(vfs_open(IN "/a", FILE_READ, &file), -EACCES);
    cred_set_current(saved);
    KCHECK_EQ(rule_count(id, AGENT_RULE_FOLDER_OUTSIDE), 1);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    KCHECK_EQ(agent_remove(other, UID_ROOT), 0);
    teardown();
}

KTEST(agent_records_say_the_rule_and_the_boot)
{
    struct agent_record r;
    memset(&r, 0, sizeof r);
    r.version = AGENT_RECORD_VERSION;
    r.kind = AGENT_RECORD_FILE;
    r.result = -EACCES;
    r.rule = AGENT_RULE_FOLDER_READ_ONLY;
    strlcpy(r.detail, "refused: its grant here is read-only", sizeof r.detail);
    char line[512];
    size_t n = agent_record_format(&r, "ktreach", line, sizeof line);
    KCHECK(n > 0 && line[n - 1] == '\n');
    KCHECK(strstr(line, " v2 boot=") != NULL);
    KCHECK(strstr(line, " rule=folder-read-only ") != NULL);
    /* The boot's tag: fixed for the boot, never 0, in every line. */
    uint64_t tag = agents_boot_tag();
    KCHECK(tag != 0);
    KCHECK_EQ(agents_boot_tag(), tag);
    char hex[24];
    ksnprintf(hex, sizeof hex, "boot=%016lx ", (unsigned long)tag);
    KCHECK(strstr(line, hex) != NULL);
    /* A version 1 reader still finds a whole string in detail. */
    KCHECK(memchr(r.detail, '\0', sizeof r.detail) != NULL);
}

KTEST(agent_reason_refuses_what_a_person_cant_see)
{
    KCHECK(agent_reason_ok("I need to read your notes"));
    KCHECK(agent_reason_ok("caf\xC3\xA9 for \xE2\x82\xAC 3"));          /* é, € */
    KCHECK(!agent_reason_ok(""));
    KCHECK(!agent_reason_ok("a\nb"));
    KCHECK(!agent_reason_ok("next \xC2\x85 line"));                    /* C1 NEL */
    KCHECK(!agent_reason_ok("csi \xC2\x9B" "31m"));                    /* C1 CSI */
    KCHECK(!agent_reason_ok("zero\xE2\x80\x8Bwidth"));                 /* U+200B */
    KCHECK(!agent_reason_ok("joiner\xE2\x80\x8D"));                    /* U+200D */
    KCHECK(!agent_reason_ok("line\xE2\x80\xA8sep"));                   /* U+2028 */
    KCHECK(!agent_reason_ok("para\xE2\x80\xA9sep"));                   /* U+2029 */
    KCHECK(!agent_reason_ok("word\xE2\x81\xA0joiner"));                /* U+2060 */
    KCHECK(!agent_reason_ok("\xEF\xBB\xBF" "bom"));                    /* U+FEFF */
    KCHECK(!agent_reason_ok("arabic\xD8\x9Cmark"));                    /* U+061C */
    KCHECK(!agent_reason_ok("turn\xE2\x80\xAE" "around"));             /* U+202E */
}

KTEST(security_events_say_which_agent_acted)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-ev", f.uid, UID_ROOT, &id), 0);
    uint64_t mark = security_events_last();
    security_event(SECURITY_EVENT_ACCOUNT, UID_ROOT, 0, "ktreach", "by root");
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    security_event(SECURITY_EVENT_ACCOUNT, f.uid, 0, "ktreach", "by the agent");
    cred_set_current(saved);
    struct security_event *e = kmalloc(sizeof *e * 64);
    KCHECK(e != NULL);
    if (e != NULL) {
        size_t n = security_events_copy(e, 64, mark);
        int seen = 0;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(e[i].detail, "by root") == 0) {
                KCHECK_EQ(e[i].agent, 0u);
                seen |= 1;
            } else if (strcmp(e[i].detail, "by the agent") == 0) {
                KCHECK_EQ(e[i].agent, id);
                seen |= 2;
            }
        }
        KCHECK_EQ(seen, 3);
        kfree(e);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

KTEST(agents_end_with_their_owners_account)
{
    uint32_t uid = 0;
    account_delete(OWNER2);                     /* a failed run's */
    KCHECK_EQ(account_create(OWNER2, "reach test password 2", &uid), 0);
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-gone", uid, UID_ROOT, &id), 0);
    struct agent_info info;
    KCHECK_EQ(agent_info_get(id, &info), 0);
    KCHECK_EQ(account_delete(OWNER2), 0);
    /* Gone with its person: it can't act for whoever gets the uid next. */
    KCHECK_EQ(agent_info_get(id, &info), -ESRCH);
    if (agent_info_get(id, &info) == 0)
        agent_remove(id, UID_ROOT);
}

/* ----------------------------------------------------- received handles -- */

KTEST(agent_received_handles_are_an_allow_list)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-kind", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "read " IN) > 0);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    /* A pipe, a port, shared memory: nothing a grant names. */
    struct port *port = port_create();
    KCHECK(port != NULL);
    if (port != NULL)
        KCHECK_EQ(agent_received_handle_check(id, &port->object, RIGHT_READ), 0);
    /* A kind agents never hold (here a process handle's kind, standing
     * for the terminal, the keyboard, the screen, the camera...). */
    struct kobject fake;
    memset(&fake, 0, sizeof fake);
    fake.type = KOBJECT_TERMINAL;
    KCHECK_EQ(agent_received_handle_check(id, &fake, RIGHT_READ | RIGHT_WRITE), -EACCES);
    fake.type = KOBJECT_INPUT;
    KCHECK_EQ(agent_received_handle_check(id, &fake, RIGHT_READ), -EACCES);
    fake.type = KOBJECT_CAMERA;
    KCHECK_EQ(agent_received_handle_check(id, &fake, RIGHT_READ), -EACCES);
    /* A file in its read grant: as read, yes; sent with the write right,
     * no - judged by the rights sent, not the mode it was opened in. */
    cred_set_current(f.owner);
    struct vfs_file *file = NULL;
    KCHECK_EQ(vfs_open(IN "/a", FILE_READ | FILE_WRITE, &file), 0);
    cred_set_current((struct cred){ f.uid, f.gid, id });
    if (file != NULL) {
        KCHECK_EQ(agent_received_handle_check(id, &file->object, RIGHT_READ), 0);
        KCHECK_EQ(agent_received_handle_check(id, &file->object, RIGHT_READ | RIGHT_WRITE),
                  -EACCES);
    }
    cred_set_current(saved);
    if (file != NULL)
        vfs_close(file);
    if (port != NULL)
        kobject_put(&port->object);
    KCHECK_EQ(rule_count(id, AGENT_RULE_HANDLE_KIND), 3);
    KCHECK_EQ(rule_count(id, AGENT_RULE_HANDLE_NOT_COVERED), 1);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* ------------------------------------------------- revocation windows -- */

static int window_hooked;

static void slow_window(void)
{
    if (__atomic_exchange_n(&window_hooked, 1, __ATOMIC_ACQ_REL) == 0)
        thread_sleep_ms(400);           /* the revocation comes meanwhile */
}

/* The revocation lands after FILE_OPEN's grant check, before its handle's
 * install. Before K889 the closing scanned the table first and missed the
 * handle; the program then read the file for good (1). Now the open is
 * refused (2) - or, had the install come first, closed (0). */
KTEST(agent_revocation_during_an_open_closes_it)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-open", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN);
    KCHECK(g > 0);
    __atomic_store_n(&window_hooked, 0, __ATOMIC_RELEASE);
    file_test_agent_open_hook(slow_window);
    const char *argv[] = { "agenttest", "hold", IN "/a" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    for (int i = 0; i < 500 && __atomic_load_n(&window_hooked, __ATOMIC_ACQUIRE) == 0; i++)
        thread_sleep_ms(10);
    KCHECK_EQ(__atomic_load_n(&window_hooked, __ATOMIC_ACQUIRE), 1);
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);     /* inside the window */
    file_test_agent_open_hook(NULL);
    if (p != NULL) {
        int code = finish(p, 10000);
        KCHECK(code == 2 || code == 0);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* The same between PORT_RECEIVE's check of an attached handle and its
 * install: the handle is checked (the grant is there), the revocation
 * comes, and it must still be closed (0) - or refused at the receive (3);
 * never kept (1, or the 10 s timeout). */
KTEST(agent_revocation_during_a_receive_closes_it)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-recv", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN);
    KCHECK(g > 0);
    __atomic_store_n(&window_hooked, 0, __ATOMIC_RELEASE);
    port_test_agent_receive_hook(slow_window);
    const char *argv[] = { "agenttest", "parkhold", IN "/a" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    for (int i = 0; i < 500 && __atomic_load_n(&window_hooked, __ATOMIC_ACQUIRE) == 0; i++)
        thread_sleep_ms(10);
    KCHECK_EQ(__atomic_load_n(&window_hooked, __ATOMIC_ACQUIRE), 1);
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);     /* inside the window */
    port_test_agent_receive_hook(NULL);
    if (p != NULL) {
        int code = finish(p, 10000);
        KCHECK(code == 0 || code == 3);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* ------------------------------------------------- the rest of K889 -- */

KTEST(root_default_password_is_told_only_to_who_acts)
{
    struct cred root = CRED_ROOT;
    KCHECK(session_may_know_root_default(&root, 0));
    struct cred root_agent = { UID_ROOT, GID_ROOT, 33 };
    KCHECK(!session_may_know_root_default(&root_agent, 0));
    /* An account nobody is logged in as, and no login screen. */
    struct cred stranger = { 4000123, 4000123, 0 };
    struct cred person;
    bool someone = session_user(NULL, 0, &person);
    if (!someone || person.uid != stranger.uid)
        KCHECK(!session_may_know_root_default(&stranger, 0));
    if (someone) {
        KCHECK(session_may_know_root_default(&person, 0));
        struct cred as_agent = person;
        as_agent.agent = 33;
        KCHECK(!session_may_know_root_default(&as_agent, 0));
    }
}

KTEST(security_service_results_are_range_checked)
{
    KCHECK(security_service_result_valid(0));
    KCHECK(security_service_result_valid(-1));
    KCHECK(security_service_result_valid(-EIO));
    KCHECK(security_service_result_valid(-4095));
    KCHECK(!security_service_result_valid(1));
    KCHECK(!security_service_result_valid(-4096));
    KCHECK(!security_service_result_valid(-4294967296LL));     /* cut to int: 0 */
    KCHECK(!security_service_result_valid(INT64_MIN));
}

KTEST(agent_programs_start_no_higher_than_normal)
{
    /* A service at HIGH starting a program for an agent: NORMAL. */
    KCHECK_EQ(process_start_priority(SCHED_PRIORITY_NORMAL + 1, 7), SCHED_PRIORITY_NORMAL);
    KCHECK_EQ(process_start_priority(SCHED_PRIORITY_NORMAL + 1, 0), SCHED_PRIORITY_NORMAL + 1);
    KCHECK_EQ(process_start_priority(SCHED_PRIORITY_NORMAL - 1, 7), SCHED_PRIORITY_NORMAL - 1);
    /* "Only lower", compared and set in one step. */
    struct cred user = CRED_USER;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &user, &p), 0);
    if (p == NULL)
        return;
    KCHECK_EQ(process_set_priority(p, SCHED_PRIORITY_NORMAL - 1), 0);
    KCHECK_EQ(process_set_priority_checked(p, SCHED_PRIORITY_NORMAL, true), -EPERM);
    KCHECK_EQ(process_priority(p), SCHED_PRIORITY_NORMAL - 1);
    KCHECK_EQ(process_set_priority_checked(p, SCHED_PRIORITY_NORMAL - 1, true), 0);
    KCHECK_EQ(process_set_priority_checked(p, SCHED_PRIORITY_NORMAL, false), 0);
    process_put(p);
    process_kill(p);
    finish(p, 5000);
}

/* K861: one person's account can't fill the process table: it stops at
 * ACCOUNT_PROCESS_MAX (its agents' programs count as its own), and root
 * can still start one then. */
KTEST(an_account_cannot_fill_the_process_table)
{
    enum { TRIES = ACCOUNT_PROCESS_MAX + 8 };
    struct process **held = kzalloc(sizeof *held * TRIES);
    KCHECK(held != NULL);
    if (held == NULL)
        return;
    struct cred user = CRED_USER;
    uint32_t before = 0, threads = 0;
    process_account_use(UID_USER, &before, &threads);
    size_t started = 0;
    int err = 0;
    const char *argv[] = { "spin", "sleep" };
    while (started < TRIES) {
        err = process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &user, &held[started]);
        if (err < 0)
            break;
        started++;
    }
    KCHECK_EQ(err, -EAGAIN);
    uint32_t now = 0;
    process_account_use(UID_USER, &now, &threads);
    KCHECK_EQ(now, (uint32_t)ACCOUNT_PROCESS_MAX);
    KCHECK_EQ(before + started, (size_t)ACCOUNT_PROCESS_MAX);
    KCHECK(threads >= now);
    /* Root (and the services initk restarts) are not held back by it. */
    struct cred root = CRED_ROOT;
    struct process *r = NULL;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &root, &r), 0);
    if (r != NULL) {
        process_put(r);
        process_kill(r);
        finish(r, 5000);
    }
    for (size_t i = 0; i < started; i++) {
        process_put(held[i]);
        process_kill(held[i]);
        finish(held[i], 5000);
    }
    kfree(held);
    process_account_use(UID_USER, &now, &threads);
    KCHECK_EQ(now, before);
}
