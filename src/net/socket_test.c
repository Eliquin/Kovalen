/*
 * socket_test.c - sockets from user mode, and what happens to them when
 * their program dies.
 *
 * user/programs/sockettest does the checks a program can do (hostile
 * arguments, TCP and UDP over loopback, timeouts, handle_wait); it runs
 * here as an ordinary user. The second test has a program connect to a
 * kernel socket and then kills it while it waits inside a system call:
 * its sockets must close (a reset, because it left data unread) and be
 * freed - nothing of a dead program may stay behind.
 */
#include "test/ktest.h"
#include "net/inet.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(5);                                                  \
    (condition);                                                             \
})

KTEST(sockettest_program_passes_as_an_ordinary_user)
{
    const char *argv[] = { "sockettest" };
    struct cred user = CRED_USER;
    struct process *p;
    size_t sockets = sock_count();
    /* Its connections end in TIME_WAIT, as TCP requires - normally 2 x 30
     * s. Shortened here to 2 x 0.5 s: sockets left behind for a minute
     * would be freed in the middle of a later test, and the leak checks
     * there (thread_test.c) would see kernel memory come back that they
     * never handed out. */
    uint32_t saved_msl = tcp_msl_ms;
    tcp_msl_ms = 500;
    KCHECK_EQ(process_spawn_as("sockettest", argv, 1, NULL, "/", 0, &user, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    /* K14: its megabyte went out and came back in, counted both ways;
     * no file traffic. */
    struct process_details *d = kmalloc(sizeof *d);
    struct cred root = CRED_ROOT;
    KCHECK(d != NULL && process_get_details(process_pid(p), &root, d) == 0);
    if (d != NULL) {
        KCHECK(d->net_sent_bytes >= (1u << 20));
        KCHECK(d->net_received_bytes >= (1u << 20));
        KCHECK(!(d->flags & PROCESS_DETAIL_IO_HIDDEN));
        kfree(d);
    }
    process_release(p);
    tcp_msl_ms = saved_msl;
    KCHECK_EQ(code, 0);
    /* Only TIME_WAIT lingers; the rest is gone at once. Nothing it had is
     * still listening. */
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    size_t lingering = 0, listening = 0;
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        lingering += s->tcp.state == SOCKET_STATE_TIME_WAIT;
        listening += s->type == SOCKET_STREAM && s->tcp.state == SOCKET_STATE_LISTEN &&
                     s->uid == user.uid;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    KCHECK_EQ(listening, 0);
    KCHECK(WAIT_UNTIL(sock_count() <= sockets + lingering, 2000));
    /* And once TIME_WAIT is over, nothing at all. */
    KCHECK(WAIT_UNTIL(sock_count() <= sockets, 5000));
}

/* Audit 14, L7: /config/hosts - an address token too long to be one is
 * refused (it was cut: "192.168.100.1000" read as .100), and the lines
 * past the 16 KiB the client reads, the one cut at the limit too, name
 * no host. Root, to write the file (put back as it was). */
KTEST(the_hosts_file_refuses_long_addresses_and_lines_past_its_limit)
{
    const char *argv[] = { "sockettest", "hosts" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as("sockettest", argv, 2, NULL, "/", 0, &root, &p), 0);
    if (p == NULL)
        return;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    KCHECK_EQ(code, 0);
}

KTEST(socket_cleanup_when_a_program_dies_mid_connection)
{
    size_t sockets = sock_count();
    struct sock *l, *a = NULL;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(l, 2), 0);
    char port[8];
    ksnprintf(port, sizeof port, "%u", l->local_port);
    const char *argv[] = { "sockettest", "hold", port };
    struct cred user = CRED_USER;
    struct process *p;
    KCHECK_EQ(process_spawn_as("sockettest", argv, 3, NULL, "/", 0, &user, &p), 0);
    /* (Not WAIT_UNTIL: it evaluates its condition once more at the end,
     * and a second accept or receive would take something else.) */
    uint64_t end = timer_uptime_ms() + 5000;
    while (sock_accept(l, &a) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    KCHECK(a != NULL);
    if (a == NULL) {
        process_kill(p);
        process_wait(p, NULL, false, WAIT_FOREVER);
        process_release(p);
        sock_close(l);
        return;
    }
    sock_setopt(a, SOCKET_OPT_NONBLOCK, 1);
    char b[16];
    long got = -EAGAIN;
    end = timer_uptime_ms() + 2000;
    while ((got = sock_recv(a, b, sizeof b)) == -EAGAIN && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    long sent = sock_send(a, "never read", 10);
    /* It sits in a blocking receive on a UDP socket now. (Checks come
     * after the kill: a failed check returns, and must not leave the
     * program running.) */
    thread_sleep_ms(50);
    size_t with_program = sock_count();
    int killed = process_kill(p);
    process_wait(p, NULL, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(got, 2);
    KCHECK_EQ(sent, 10);
    KCHECK(with_program >= sockets + 3);        /* listener, ours, its TCP and UDP */
    KCHECK_EQ(killed, 0);
    /* Its connection was reset (data unread), so ours sees that... */
    KCHECK(WAIT_UNTIL(a->tcp.state == SOCKET_STATE_CLOSED, 2000));
    KCHECK_EQ(sock_recv(a, b, sizeof b), -ECONNRESET);
    sock_close(a);
    sock_close(l);
    /* ...and every socket of the dead program is freed. */
    KCHECK(WAIT_UNTIL(sock_count() == sockets, 2000));
}

/* How many of the visible sockets are bound to `port` (SOCKET_LIST). */
static size_t listed_on(struct socket_info *list, size_t max, uint16_t port)
{
    size_t n = sock_list_visible(list, max), found = 0;
    for (size_t i = 0; i < n && i < max; i++)
        if (list[i].local.port == port)
            found++;
    return found;
}

/* K410: SOCKET_LIST (netstat) follows the connection log's rule - root
 * sees every account's sockets, anyone else only its own account's. */
KTEST(socket_list_shows_others_only_their_own_accounts_sockets)
{
    struct sock *mine = NULL, *roots = NULL;
    struct socket_info *list = kmalloc(SOCKETS_MAX * sizeof *list);
    KCHECK(list != NULL);
    struct cred old = cred_set_current(CRED_USER);
    int made = sock_create(SOCKET_DATAGRAM, &mine);
    cred_set_current(old);
    if (made == 0 && sock_bind(mine, 0, 0) == 0 && sock_create(SOCKET_DATAGRAM, &roots) == 0 &&
        sock_bind(roots, 0, 0) == 0) {
        uint16_t user_port = mine->local_port, root_port = roots->local_port;
        size_t root_sees_user = listed_on(list, SOCKETS_MAX, user_port);
        size_t root_sees_root = listed_on(list, SOCKETS_MAX, root_port);
        size_t total_for_root = sock_list_visible(NULL, 0);
        old = cred_set_current(CRED_USER);
        size_t user_sees_user = listed_on(list, SOCKETS_MAX, user_port);
        size_t user_sees_root = listed_on(list, SOCKETS_MAX, root_port);
        size_t total_for_user = sock_list_visible(NULL, 0);
        cred_set_current((struct cred){ UID_USER + 1, GID_USERS, 0 });
        size_t other_sees_user = listed_on(list, SOCKETS_MAX, user_port);
        size_t other_sees_root = listed_on(list, SOCKETS_MAX, root_port);
        cred_set_current(old);
        sock_close(mine);
        sock_close(roots);
        kfree(list);
        KCHECK_EQ(root_sees_user, 1u);
        KCHECK_EQ(root_sees_root, 1u);
        KCHECK_EQ(user_sees_user, 1u);
        KCHECK_EQ(user_sees_root, 0u);
        KCHECK(total_for_user < total_for_root);
        KCHECK_EQ(other_sees_user, 0u);
        KCHECK_EQ(other_sees_root, 0u);
        return;
    }
    if (mine != NULL)
        sock_close(mine);
    if (roots != NULL)
        sock_close(roots);
    kfree(list);
    KCHECK(!"could not make and bind the two test sockets");
}
