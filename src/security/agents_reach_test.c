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
 *   agent_listener_refusals_are_recorded_without_an_accept  the SYN's record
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
 *   agent_accept_revoked_before_its_install_is_not_kept  the review's points:
 *   agent_accepted_connection_ends_with_its_grant      SOCKET_ACCEPT's window,
 *   agent_revocation_judges_a_file_by_its_handles_rights  the closing's
 *   root_must_change_is_told_only_to_who_may_know      judgement, LOGIN_INFO,
 *   an_agent_cannot_fill_its_persons_share             one agent's share, a
 *   no_agent_is_made_for_an_account_being_deleted      create after the scan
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
    uint64_t syn_refused = tcp_stats.agent_syn_refused;
    if (c1 != NULL) {
        sock_setopt(c1, SOCKET_OPT_NONBLOCK, 1);
        KCHECK_EQ(sock_connect(c1, INET_LOOPBACK, l->local_port), -EINPROGRESS);
    }
    /* 127.0.0.1 is no peer its grants name: its SYN gets no answer at all
     * (K1071: before, the handshake completed and accept reset it), and
     * the refusal is recorded by the agent's accept. */
    child = accept_as(&as, l, 500);
    KCHECK(child == NULL);
    KCHECK(l->agent_refused >= 1);
    KCHECK(tcp_stats.agent_syn_refused > syn_refused);
    KCHECK(rule_count(id, AGENT_RULE_NET_INCOMING) >= 1);
    if (c1 != NULL) {
        KCHECK_EQ(c1->tcp.state, SOCKET_STATE_SYN_SENT);   /* never answered */
        sock_close(c1);
        c1 = NULL;
    }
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

/* The newest record of agent `id` saying rule `rule` (false: none). */
static bool last_rule_record(uint32_t id, uint32_t rule, struct agent_record *out)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n; i++) {
        if (r[i].rule == rule && r[i].version == AGENT_RECORD_VERSION) {
            *out = r[i];
            found = true;
        }
    }
    kfree(r);
    return found;
}

/*
 * Fresh review r2 of K1071: a SYN an agent's listener refuses was recorded
 * only at the listener's next accept - which a program driven by poll
 * never makes, since a refused SYN makes nothing to accept: the person's
 * record showed nothing for any number of refused peers. And when it was
 * recorded it carried the accepting thread's uid. Now the inet thread
 * records it at once, for the listener's owner: here nobody accepts, and
 * the thread that connects is root's, yet the record comes, with the
 * agent's owner's uid.
 */
KTEST(agent_listener_refusals_are_recorded_without_an_accept)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-syn", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "net tcp to 127.0.0.2 port 1") > 0);
    struct cred as = { f.uid, f.gid, id };
    struct sock *l = NULL, *c = NULL;
    struct cred saved = cred_set_current(as);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    cred_set_current(saved);
    if (l == NULL)
        goto out;
    KCHECK_EQ(sock_bind(l, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    KCHECK_EQ(rule_count(id, AGENT_RULE_NET_INCOMING), 0);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &c), 0);   /* root's */
    if (c != NULL) {
        sock_setopt(c, SOCKET_OPT_NONBLOCK, 1);
        KCHECK_EQ(sock_connect(c, INET_LOOPBACK, l->local_port), -EINPROGRESS);
    }
    KCHECK(WAIT_UNTIL(rule_count(id, AGENT_RULE_NET_INCOMING) >= 1, 2000));
    struct agent_record r;
    KCHECK(last_rule_record(id, AGENT_RULE_NET_INCOMING, &r));
    if (last_rule_record(id, AGENT_RULE_NET_INCOMING, &r)) {
        KCHECK_EQ(r.uid, f.uid);                    /* the listener's owner */
        KCHECK_EQ(r.pid, l->pid);
        KCHECK_EQ(r.result, -EACCES);
    }
    KCHECK(l->agent_refused >= 1);
    if (c != NULL)
        KCHECK_EQ(c->tcp.state, SOCKET_STATE_SYN_SENT);     /* never answered */
out:
    if (c != NULL)
        sock_close(c);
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
    /* The tag is made once, with no lock held (agent_create; the review:
     * not from agent_record_format under agents_lock). */
    uint64_t tag = agents_boot_tag();
    char line[512];
    size_t n = agent_record_format(&r, "ktreach", line, sizeof line);
    KCHECK(n > 0 && line[n - 1] == '\n');
    KCHECK(strstr(line, " v2 boot=") != NULL);
    KCHECK(strstr(line, " rule=folder-read-only ") != NULL);
    /* The boot's tag: fixed for the boot, never 0, in every line. */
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
    /* Strict UTF-8 (the review): overlong forms hiding a newline or a
     * U+202E, surrogates, past U+10FFFF, stray and missing continuations. */
    KCHECK(!agent_reason_ok("over\xC0\x8Along"));                      /* overlong \n */
    KCHECK(!agent_reason_ok("over\xC1\xBF"));                          /* overlong 7F */
    KCHECK(!agent_reason_ok("over\xE0\x80\xAF"));                      /* overlong '/' */
    KCHECK(!agent_reason_ok("over\xF0\x82\x80\xAE"));                  /* overlong 202E */
    KCHECK(!agent_reason_ok("surrogate\xED\xA0\x80"));                 /* U+D800 */
    KCHECK(!agent_reason_ok("big\xF4\x90\x80\x80"));                   /* U+110000 */
    KCHECK(!agent_reason_ok("big\xF5\x80\x80\x80"));
    KCHECK(!agent_reason_ok("stray\x80"));
    KCHECK(!agent_reason_ok("cut\xE2\x82"));                            /* missing one */
    KCHECK(!agent_reason_ok("cut\xE2\x82" "x"));
    KCHECK(!agent_reason_ok("\xFF"));
    /* Code points that show nothing (the review's list). */
    KCHECK(!agent_reason_ok("soft\xC2\xADhyphen"));                     /* U+00AD */
    KCHECK(!agent_reason_ok("cgj\xCD\x8F"));                            /* U+034F */
    KCHECK(!agent_reason_ok("filler\xE1\x85\x9F"));                    /* U+115F */
    KCHECK(!agent_reason_ok("filler\xE3\x85\xA4"));                    /* U+3164 */
    KCHECK(!agent_reason_ok("mongolian\xE1\xA0\x8E"));                 /* U+180E */
    KCHECK(!agent_reason_ok("invisible\xE2\x81\xA1times"));            /* U+2061 */
    KCHECK(!agent_reason_ok("invisible\xE2\x81\xA4plus"));             /* U+2064 */
    KCHECK(!agent_reason_ok("vs\xEF\xB8\x8F"));                        /* U+FE0F */
    KCHECK(!agent_reason_ok("annot\xEF\xBF\xB9"));                     /* U+FFF9 */
    KCHECK(!agent_reason_ok("annot\xEF\xBF\xBB"));                     /* U+FFFB */
    KCHECK(!agent_reason_ok("nonchar\xEF\xBF\xBF"));                   /* U+FFFF */
    KCHECK(!agent_reason_ok("tag\xF3\xA0\x80\x81"));                   /* U+E0001 */
    KCHECK(!agent_reason_ok("tag\xF3\xA0\x81\xBF"));                   /* U+E007F */
    KCHECK(!agent_reason_ok("vs\xF3\xA0\x84\x80"));                    /* U+E0100 */
    /* Still taken: other scripts and emoji. */
    KCHECK(agent_reason_ok("\xE6\x97\xA5\xE6\x9C\xAC \xD0\x9F\xD1\x80\xD0\xB8"));   /* 日本 При */
    KCHECK(agent_reason_ok("ok \xF0\x9F\x98\x80"));                    /* U+1F600 */
    KCHECK(agent_reason_ok("\xF4\x8F\xBF\xBD"));                       /* U+10FFFD */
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

/* Audit 7, K960: PORT_RECEIVE's path where the handle is installed but
 * the program can't be told which (another thread unmapped `info_out`)
 * returned with the agent's map lock held. The agent's next open then
 * panicked on the recursive lock, and a revocation - which takes that
 * lock to close what the grant no longer covers - hung for good, holding
 * the control mutex every agent operation needs. Now: the receive fails,
 * the agent opens the file again (the lock is free), and the revocation
 * completes and takes the new handle away (0). */
KTEST(agent_receive_that_cannot_tell_its_handle_gives_the_lock_back)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-lost", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN);
    KCHECK(g > 0);
    port_test_fail_attached_info_copy_for("agenttest", true);
    const char *argv[] = { "agenttest", "losthold", IN "/a" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    /* The failed receive used the flag up; then the second open: two
     * handles (the port, the file) - or the program already ended. */
    bool holding = p != NULL &&
        WAIT_UNTIL(p->state != PROCESS_ALIVE ||
                   (!port_test_fail_attached_info_copy_pending() &&
                    handle_count(&p->handles) >= 2), 10000);
    KCHECK(holding);
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);     /* completes */
    port_test_fail_attached_info_copy_for("agenttest", false);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), 0);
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
/* An account's usage entry whose last process went while one of its
 * threads was still leaving was handed to the next account, and the late
 * exit was taken off that account: its thread count wrapped and all its
 * later starts failed (the full test run, 29 December 2026). */
KTEST(an_accounts_entry_is_not_reused_while_its_threads_leave)
{
    KCHECK(process_test_use_entry_kept());
}

/* The grant-expiry thread with no timed grant waits for work: an idle
 * wait, never one the watchdog reports as hung after 120 s. */
KTEST(agent_grant_expiry_waits_idle_without_a_timed_grant)
{
    /* The thread starts with the first agent: one made (and removed)
     * here, so the test needs no agent test before it. */
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    int made = agent_create("ktreach-idle", f.uid, UID_ROOT, &id);
    if (made == 0)
        agent_remove(id, UID_ROOT);
    teardown();
    KCHECK_EQ(made, 0);
    static struct thread_wait_info w[256];
    bool seen = false, idle = false;
    for (int round = 0; round < 50 && !seen; round++) {
        size_t n = thread_wait_snapshot(w, 256);
        for (size_t i = 0; i < n && i < 256; i++)
            if (strcmp(w[i].name, "agent-grants") == 0 && !w[i].has_deadline) {
                seen = true;
                idle = w[i].idle;
            }
        if (!seen)
            thread_sleep_ms(10);
    }
    KCHECK(seen);
    KCHECK(idle);
}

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
    /* Checked without returning: the held programs go below whatever
     * this finds. (A KCHECK returns at once; once it left up to 128 held
     * programs behind, and every later program of the account answered
     * -EAGAIN - the apps tests, and a crash after them: the full test run,
     * 29 December 2026, K937.) */
    uint32_t now = 0;
    process_account_use(UID_USER, &now, &threads);
    if (err != -EAGAIN)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "the start past the limit: %d, not -EAGAIN",
                   err);
    if (now != ACCOUNT_PROCESS_MAX || before + started != ACCOUNT_PROCESS_MAX)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "%u programs counted (%u before, %zu "
                   "started), not %u", now, before, started, (uint32_t)ACCOUNT_PROCESS_MAX);
    if (threads < now)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "%u threads for %u programs", threads, now);
    /* Root (and the services initk restarts) are not held back by it. */
    struct cred root = CRED_ROOT;
    struct process *r = NULL;
    err = process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &root, &r);
    if (err != 0)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "root's start at the limit: %d", err);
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
    /* Each leaves the count when its last reference goes - on several
     * CPUs a moment after the wait saw it end: waited for, bounded. */
    uint64_t until = timer_uptime_ms() + 2000;
    for (;;) {
        process_account_use(UID_USER, &now, &threads);
        if (now == before || timer_uptime_ms() >= until)
            break;
        thread_sleep_ms(5);
    }
    KCHECK_EQ(now, before);
}

/* ------------------------------------------- the fresh review's points -- */

/* A program of agent `id` that only sleeps, to hold handles the test puts
 * in its table (NULL: couldn't). */
static struct process *sleeper(const struct fixture *f, uint32_t id)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    if (process_spawn_agent("spin", argv, 2, NULL, "/", 0, &f->owner, NULL, NULL, NULL, id,
                            &p) < 0)
        return NULL;
    return p;
}

static bool handle_holds(struct process *p, int h, struct kobject *expected)
{
    struct kobject *object;
    uint32_t rights;
    if (handle_get(&p->handles, h, KOBJECT_ANY, 0, &object, &rights) < 0)
        return false;
    bool same = object == expected;
    kobject_put(object);
    return same;
}

/* SOCKET_ACCEPT's window (review point 1): the peer is checked under
 * inet_lock, a grant taken back before the handle is installed must not
 * leave the agent the connection: refused at the accept (3) or closed
 * (0); never kept (1). */
KTEST(agent_accept_revoked_before_its_install_is_not_kept)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-acc", f.uid, UID_ROOT, &id), 0);
    enum { PORT = 47211 };
    char text[64];
    ksnprintf(text, sizeof text, "net tcp to 127.0.0.1 port %u", PORT);
    int64_t g = grant_text(id, text);
    KCHECK(g > 0);
    __atomic_store_n(&window_hooked, 0, __ATOMIC_RELEASE);
    sock_test_agent_accept_hook(slow_window);
    char port_text[8];
    ksnprintf(port_text, sizeof port_text, "%u", PORT);
    const char *argv[] = { "agenttest", "accepthold", port_text };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    struct sock *c = NULL;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &c), 0);
    /* Until it listens: a refused connect is retried with a new socket. */
    for (int i = 0; c != NULL && i < 200; i++) {
        if (sock_connect(c, INET_LOOPBACK, PORT) == 0)
            break;
        sock_close(c);
        c = NULL;
        thread_sleep_ms(10);
        if (sock_create(SOCKET_STREAM, &c) < 0)
            c = NULL;
    }
    KCHECK(c != NULL);
    for (int i = 0; i < 500 && __atomic_load_n(&window_hooked, __ATOMIC_ACQUIRE) == 0; i++)
        thread_sleep_ms(10);
    KCHECK_EQ(__atomic_load_n(&window_hooked, __ATOMIC_ACQUIRE), 1);
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);     /* inside the window */
    sock_test_agent_accept_hook(NULL);
    if (p != NULL) {
        int code = finish(p, 10000);
        KCHECK(code == 3 || code == 0);
    }
    if (c != NULL)
        sock_close(c);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* A connection an agent accepted was let in by a grant naming its own
 * port; taking that grant back ends it (the revocation judges a socket by
 * the peer's port or its own, as INCOMING does). */
KTEST(agent_accepted_connection_ends_with_its_grant)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-acc2", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "net tcp to 127.0.0.2 port 1") > 0);     /* some network */
    struct cred as = { f.uid, f.gid, id };
    struct process *p = sleeper(&f, id);
    KCHECK(p != NULL);
    struct sock *l = NULL, *c = NULL, *child = NULL;
    struct cred saved = cred_set_current(as);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    cred_set_current(saved);
    if (l == NULL || p == NULL)
        goto out;
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    char text[64];
    ksnprintf(text, sizeof text, "net tcp to 127.0.0.1 port %u", l->local_port);
    int64_t g = grant_text(id, text);
    KCHECK(g > 0);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &c), 0);
    if (c != NULL)
        KCHECK_EQ(sock_connect(c, INET_LOOPBACK, l->local_port), 0);
    child = accept_as(&as, l, 2000);
    KCHECK(child != NULL);
    if (child == NULL)
        goto out;
    int h = handle_install(&p->handles, &child->object, RIGHT_READ | RIGHT_WRITE);
    KCHECK(h >= 0);
    KCHECK(handle_holds(p, h, &child->object));
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);
    KCHECK(!handle_holds(p, h, &child->object));
    if (h >= 0) {
        /* The handle's closing (the revocation's, or the program's end)
         * closes the connection; only our reference is left to drop. */
        kobject_put(&child->object);
        child = NULL;
    }
out:
    if (child != NULL)
        sock_close(child);
    if (c != NULL)
        sock_close(c);
    if (l != NULL)
        sock_close(l);
    if (p != NULL) {
        process_kill(p);
        finish(p, 5000);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* The revocation's closing judges a file by what the handle may do, as
 * the receive check does (review point 7): a file opened for writing but
 * held read-only stays under a read grant when the write grant goes; the
 * same file held with the write right is closed. */
KTEST(agent_revocation_judges_a_file_by_its_handles_rights)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-rights", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "read " ROOT_DIR) > 0);
    int64_t w = grant_text(id, "write " IN);
    KCHECK(w > 0);
    struct process *p = sleeper(&f, id);
    KCHECK(p != NULL);
    struct cred saved = cred_set_current(f.owner);
    struct vfs_file *file = NULL;
    KCHECK_EQ(vfs_open(IN "/a", FILE_READ | FILE_WRITE, &file), 0);
    cred_set_current(saved);
    if (p != NULL && file != NULL) {
        int reader = handle_install(&p->handles, &file->object, RIGHT_READ);
        int writer = handle_install(&p->handles, &file->object, RIGHT_READ | RIGHT_WRITE);
        KCHECK(reader >= 0 && writer >= 0);
        KCHECK_EQ(agent_revoke(id, (uint32_t)w, UID_ROOT), 0);
        KCHECK(handle_holds(p, reader, &file->object));
        KCHECK(!handle_holds(p, writer, &file->object));
    }
    if (file != NULL)
        vfs_close(file);
    if (p != NULL) {
        process_kill(p);
        finish(p, 5000);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* LOGIN_INFO (review point 3): MUST_CHANGE tells what DEFAULT_ROOT does
 * (the store sets both for root on its built-in password), so it goes to
 * the same callers only. */
KTEST(root_must_change_is_told_only_to_who_may_know)
{
    struct cred root = CRED_ROOT;
    uint32_t told = session_login_flags(&root, 0);
    KCHECK_EQ((told & LOGIN_FLAG_MUST_CHANGE) != 0, account_must_change_password("root"));
    KCHECK_EQ((told & LOGIN_FLAG_DEFAULT_ROOT) != 0, account_root_password_is_default());
    struct cred root_agent = { UID_ROOT, GID_ROOT, 33 };
    KCHECK_EQ(session_login_flags(&root_agent, 0) &
              (LOGIN_FLAG_MUST_CHANGE | LOGIN_FLAG_DEFAULT_ROOT), 0u);
    struct cred stranger = { 4000123, 4000123, 0 };
    struct cred person;
    if (!session_user(NULL, 0, &person) || person.uid != stranger.uid)
        KCHECK_EQ(session_login_flags(&stranger, 0) &
                  (LOGIN_FLAG_MUST_CHANGE | LOGIN_FLAG_DEFAULT_ROOT), 0u);
    /* Root on its built-in password (the store marks it both ways): told
     * to who may know, to nobody else - whatever this image's root is. */
    KCHECK_EQ(session_login_root_flags(true, true, true),
              LOGIN_FLAG_DEFAULT_ROOT | LOGIN_FLAG_MUST_CHANGE);
    KCHECK_EQ(session_login_root_flags(false, true, true), 0u);
    KCHECK_EQ(session_login_root_flags(false, false, true), 0u);
}

/* One agent can't take its person's whole share (review point 4): it
 * stops at AGENT_PROCESS_MAX, and the person can still start programs. */
KTEST(an_agent_cannot_fill_its_persons_share)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-many", f.uid, UID_ROOT, &id), 0);
    enum { TRIES = AGENT_PROCESS_MAX + 4 };
    struct process **held = kzalloc(sizeof *held * TRIES);
    KCHECK(held != NULL);
    if (held == NULL)
        return;
    size_t started = 0;
    int err = 0;
    const char *argv[] = { "spin", "sleep" };
    while (started < TRIES) {
        err = process_spawn_agent("spin", argv, 2, NULL, "/", 0, &f.owner, NULL, NULL, NULL, id,
                                  &held[started]);
        if (err < 0)
            break;
        started++;
    }
    KCHECK_EQ(err, -EAGAIN);
    KCHECK_EQ(started, (size_t)AGENT_PROCESS_MAX);
    uint32_t processes = 0, threads = 0;
    process_agent_use(id, &processes, &threads);
    KCHECK_EQ(processes, (uint32_t)AGENT_PROCESS_MAX);
    /* Its person is not locked out. */
    struct process *mine = NULL;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, &mine), 0);
    if (mine != NULL) {
        process_put(mine);
        process_kill(mine);
        finish(mine, 5000);
    }
    for (size_t i = 0; i < started; i++) {
        process_kill(held[i]);
        finish(held[i], 5000);
    }
    kfree(held);
    process_agent_use(id, &processes, &threads);
    KCHECK_EQ(processes, 0u);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* An AGENT_CREATE landing after account_delete's scan for its agents
 * (review point 6): the account is marked gone before the scan, under the
 * lock agent_create looks under, so it is refused - even while the
 * account directory still lists the uid. A new account with the uid
 * clears the mark. */
KTEST(no_agent_is_made_for_an_account_being_deleted)
{
    struct fixture f;
    KCHECK(setup(&f));
    /* The scan has run; the directory (accountk's) still lists it. */
    KCHECK_EQ(agents_owner_gone(f.uid, UID_ROOT), 0u);
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-late", f.uid, UID_ROOT, &id), -EINVAL);
    if (id != 0)
        agent_remove(id, UID_ROOT);
    agents_owner_new(f.uid);                    /* as account_create does */
    id = 0;
    KCHECK_EQ(agent_create("ktreach-late", f.uid, UID_ROOT, &id), 0);
    if (id != 0)
        KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 9 (K1010): a volume's serial and plug numbers name the person's
 * devices; an agent learns them only for places its grants cover (as
 * statfs). VOLUME_EJECT/MOUNT refuse agents outright (syscall_volume.c). */
KTEST(agent_volume_serial_needs_a_grant_covering_the_place)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktreach-serial", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "read " IN) > 0);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    uint32_t serial = 0;
    uint64_t plug = 0;
    KCHECK_EQ(vfs_volume_serial(IN, &serial), 0);
    KCHECK_EQ(vfs_volume_plug(IN, &plug), 0);
    KCHECK_EQ(vfs_volume_serial("/tmp", &serial), -EACCES);
    KCHECK_EQ(vfs_volume_plug("/tmp", &plug), -EACCES);
    cred_set_current(f.owner);
    KCHECK_EQ(vfs_volume_serial("/tmp", &serial), 0);
    cred_set_current(saved);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}
