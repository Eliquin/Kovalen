/*
 * netaccess_test.c - G7's network items for the battery and for people
 * (docs/AI.md): the net thread sleeping to its next deadline while the
 * stack's timers still run, the network-off switch (and, K409, its file
 * kept across a restart), and the connection log. The per-app network line is tested with the installed apps
 * (security/apps_test.c), where an app can be installed.
 *
 * On QEMU's e1000 with netk for DHCP (KTEST_WITH_NETK): 10.0.2.15, the
 * gateway 10.0.2.2. Without the card the hardware parts say "skipped".
 */
#include "test/ktest.h"
#include "net/netk_ktest.h"
#include "net/netaccess.h"
#include "net/netlog.h"
#include "net/firewall.h"
#include "fs/vfs.h"
#include "abi/file.h"
#include "net/inet.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

static struct netdev *e1000(const char *test)
{
    for (size_t i = 0; i < netdev_count(); i++)
        if (strcmp(netdev_at(i)->driver, "e1000") == 0)
            return netdev_at(i);
    kprintf("      (%s: skipped - no e1000 network card in this machine)\n", test);
    return NULL;
}

static uint64_t thread_wakeups(const char *name)
{
    struct kernel_thread_wakeups *list = kcalloc(128, sizeof *list);
    if (list == NULL)
        return 0;
    size_t n = thread_kernel_wakeups(list, 128, NULL);
    uint64_t w = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, name) == 0)
            w = list[i].wakeups;
    kfree(list);
    return w;
}

/* A UDP datagram from a kernel socket (the kernel may always). */
static long send_udp(uint32_t to, uint16_t port)
{
    struct sock *s;
    int err = sock_create(SOCKET_DATAGRAM, &s);
    if (err < 0)
        return err;
    long n = sock_sendto(s, "x", 1, to, port);
    sock_close(s);
    return n;
}

/* ------------------------------------------------------- the net thread -- */

KTEST_WITH_NETK(net_thread_sleeps_to_its_next_deadline_and_its_timers_run)
{
    struct netdev *dev = e1000("net thread");
    if (dev == NULL)
        return;
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
    thread_sleep_ms(500);                       /* DHCP's last frames */

    /* Idle with an address and a lease: the e1000's safety look once a
     * second (its link is up), nothing else. It was about 91 a second
     * before G7 (net.power benchmark). */
    uint64_t laps0, ticks0, laps1, ticks1;
    netdev_thread_stats(&laps0, &ticks0);
    uint64_t net0 = thread_wakeups("net"), inet0 = thread_wakeups("inet");
    thread_sleep_ms(3000);
    uint64_t net1 = thread_wakeups("net"), inet1 = thread_wakeups("inet");
    netdev_thread_stats(&laps1, &ticks1);
    kprintf("      net thread: %lu wake-ups, %lu laps, %lu timer runs in 3 s; inet: %lu\n",
            net1 - net0, laps1 - laps0, ticks1 - ticks0, inet1 - inet0);
    KCHECK(net1 - net0 <= 3 * (1000 / NETDEV_SAFETY_MS) + 3);
    KCHECK(inet1 - inet0 <= 2);

    /* ARP: a datagram to a machine nobody answers for waits, is asked
     * about once a second, and is dropped after 3 s - the stack's timers,
     * run at their deadline (netdev_stack_timer), with no tick behind. */
    struct ip_stats before, after;
    ip_get_stats(&before);
    KCHECK_EQ(send_udp(NET_IPV4(10, 0, 2, 77), 9), 1);
    ip_get_stats(&after);
    KCHECK_EQ(after.arp_queued, before.arp_queued + 1);
    uint64_t start = timer_uptime_ms();
    KCHECK(WAIT_UNTIL((ip_get_stats(&after), after.arp_dropped > before.arp_dropped), 5000));
    uint64_t took = timer_uptime_ms() - start;
    KCHECK(took >= 2800 && took <= 4000);

    /* A lease's end, an hour away for the stack: brought to 300 ms, it is
     * enforced then (the thread had nothing else to wake for), and netk
     * asks for a new address. */
    struct netdev_ipv4 shorter;
    uint64_t flags = spin_lock_irqsave(&net_lock);
    shorter = dev->ip;
    shorter.lease_end_ms = timer_uptime_ms() + 300;
    net_set_address(dev, &shorter);
    spin_unlock_irqrestore(&net_lock, flags);
    start = timer_uptime_ms();
    KCHECK(WAIT_UNTIL(dev->ip.address == 0, 2000));
    took = timer_uptime_ms() - start;
    KCHECK(took >= 250 && took <= 1000);
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
}

/* ------------------------------------------------------ the off switch -- */

/* A loopback TCP connection carries a few bytes both ways. */
static bool loopback_works(void)
{
    struct sock *l = NULL, *c = NULL, *a = NULL;
    bool ok = false;
    if (sock_create(SOCKET_STREAM, &l) < 0)
        return false;
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    if (sock_bind(l, INET_LOOPBACK, 0) < 0 || sock_listen(l, 2) < 0 ||
        sock_create(SOCKET_STREAM, &c) < 0)
        goto out;
    int err = sock_connect(c, INET_LOOPBACK, l->local_port);
    if (err < 0)
        goto out;
    uint64_t end = timer_uptime_ms() + 3000;
    while (sock_accept(l, &a) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    if (a == NULL || sock_send(c, "abc", 3) != 3)
        goto out;
    char b[4];
    sock_setopt(a, SOCKET_OPT_NONBLOCK, 1);
    long got = -EAGAIN;
    end = timer_uptime_ms() + 2000;
    while ((got = sock_recv(a, b, sizeof b)) == -EAGAIN && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    ok = got == 3 && memcmp(b, "abc", 3) == 0;
out:
    if (a != NULL)
        sock_close(a);
    if (c != NULL)
        sock_close(c);
    sock_close(l);
    return ok;
}

/* ------------------------------------------- an address that goes (K1071) -- */

/* A connection to ourselves over `address` (an adapter's): *client and
 * *server, both ESTABLISHED, or false. */
static bool pair_over(uint32_t address, struct sock *l, struct sock **client,
                      struct sock **server)
{
    *client = *server = NULL;
    if (sock_create(SOCKET_STREAM, client) < 0)
        return false;
    if (sock_connect(*client, address, l->local_port) < 0)
        return false;
    uint64_t end = timer_uptime_ms() + 3000;
    while (sock_accept(l, server) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    return *server != NULL && (*client)->tcp.state == SOCKET_STATE_ESTABLISHED &&
           (*server)->tcp.state == SOCKET_STATE_ESTABLISHED;
}

static void pair_close(struct sock **client, struct sock **server)
{
    if (*client != NULL)
        sock_close(*client);
    if (*server != NULL)
        sock_close(*server);
    *client = *server = NULL;
}

static uint32_t tcp_state(struct sock *s)
{
    return __atomic_load_n(&s->tcp.state, __ATOMIC_RELAXED);
}

/* The tests' grace for a released address (ip.c: 60 s for real). */
#define GRACE_MS 1500

/* A few bytes still go from client to server. */
static bool still_talking(struct sock *client, struct sock *server)
{
    if (client == NULL || server == NULL ||
        client->tcp.state != SOCKET_STATE_ESTABLISHED || sock_send(client, "ok", 2) != 2)
        return false;
    sock_setopt(server, SOCKET_OPT_NONBLOCK, 1);
    char b[4];
    long got = -EAGAIN;
    uint64_t end = timer_uptime_ms() + 2000;
    while ((got = sock_recv(server, b, sizeof b)) == -EAGAIN && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    return got == 2 && memcmp(b, "ok", 2) == 0;
}

static void set_address(struct netdev *dev, const struct netdev_ipv4 *ip)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    net_set_address(dev, ip);
    spin_unlock_irqrestore(&net_lock, flags);
}

static void address_goes_body(struct ktest_context *ktest_ctx, struct netdev *dev,
                              const struct netdev_ipv4 *a, const struct netdev_ipv4 *b)
{
    struct sock *l = NULL, *client = NULL, *server = NULL, *lc = NULL, *ls = NULL;
    struct sock *ll = NULL;
    char buffer[4];
    set_address(dev, a);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &ll), 0);
    if (l == NULL || ll == NULL)
        goto out;
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    sock_setopt(ll, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, a->address, 0), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    KCHECK_EQ(sock_bind(ll, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(ll, 4), 0);
    /* Over loopback: never touched by an adapter's address. */
    KCHECK(pair_over(INET_LOOPBACK, ll, &lc, &ls));

    /* The address changes: its connections end at once, "address not
     * available" - before K1071 they stayed ESTABLISHED until their own
     * time-outs. */
    KCHECK(pair_over(a->address, l, &client, &server));
    set_address(dev, b);
    /* (At once - well inside the grace a release gets.) */
    KCHECK(WAIT_UNTIL(client != NULL && server != NULL &&
                      tcp_state(client) == SOCKET_STATE_CLOSED &&
                      tcp_state(server) == SOCKET_STATE_CLOSED, GRACE_MS / 3));
    if (client != NULL) {
        sock_setopt(client, SOCKET_OPT_NONBLOCK, 1);
        KCHECK_EQ(sock_recv(client, buffer, sizeof buffer), -EADDRNOTAVAIL);
    }
    KCHECK_EQ(tcp_state(l), SOCKET_STATE_LISTEN);     /* a listener stays */
    KCHECK_EQ(tcp_state(lc), SOCKET_STATE_ESTABLISHED);
    KCHECK_EQ(tcp_state(ls), SOCKET_STATE_ESTABLISHED);
    pair_close(&client, &server);

    /* Released - a Wi-Fi drop, a cable moved - and the same address back
     * within the grace: the connection carries on (before the fix of the
     * fresh review it ended at once, -ENETDOWN). */
    set_address(dev, a);
    KCHECK(pair_over(a->address, l, &client, &server));
    set_address(dev, NULL);
    thread_sleep_ms(GRACE_MS / 3);
    KCHECK_EQ(tcp_state(client), SOCKET_STATE_ESTABLISHED);
    set_address(dev, a);
    thread_sleep_ms(GRACE_MS + 500);
    KCHECK(still_talking(client, server));
    /* Released again late in a grace that a return ended: a whole new
     * grace (the first note went with the return). */
    set_address(dev, NULL);
    thread_sleep_ms(GRACE_MS * 2 / 3);
    set_address(dev, a);
    thread_sleep_ms(GRACE_MS / 6);
    set_address(dev, NULL);                     /* the first grace ends in ~GRACE/6 */
    thread_sleep_ms(GRACE_MS / 2);
    KCHECK_EQ(tcp_state(client), SOCKET_STATE_ESTABLISHED);
    set_address(dev, a);
    thread_sleep_ms(GRACE_MS + 500);
    KCHECK(still_talking(client, server));
    pair_close(&client, &server);

    /* Released and not back: ended once the grace is over, "network is
     * down" - not before. */
    KCHECK(pair_over(a->address, l, &client, &server));
    set_address(dev, NULL);
    thread_sleep_ms(GRACE_MS / 3);
    KCHECK_EQ(tcp_state(client), SOCKET_STATE_ESTABLISHED);
    KCHECK(WAIT_UNTIL(client != NULL && server != NULL &&
                      tcp_state(client) == SOCKET_STATE_CLOSED &&
                      tcp_state(server) == SOCKET_STATE_CLOSED, GRACE_MS + 1500));
    if (server != NULL) {
        sock_setopt(server, SOCKET_OPT_NONBLOCK, 1);
        KCHECK_EQ(sock_recv(server, buffer, sizeof buffer), -ENETDOWN);
    }
    KCHECK_EQ(tcp_state(lc), SOCKET_STATE_ESTABLISHED);
    pair_close(&client, &server);

    /* Gone and back before the inet thread looked (the same lease
     * again): the connection lives on. */
    set_address(dev, a);
    KCHECK(pair_over(a->address, l, &client, &server));
    uint64_t flags = spin_lock_irqsave(&net_lock);
    net_set_address(dev, NULL);
    net_set_address(dev, a);
    spin_unlock_irqrestore(&net_lock, flags);
    thread_sleep_ms(100);
    KCHECK(client != NULL && tcp_state(client) == SOCKET_STATE_ESTABLISHED);
    KCHECK(server != NULL && tcp_state(server) == SOCKET_STATE_ESTABLISHED);
out:
    pair_close(&client, &server);
    pair_close(&lc, &ls);
    if (l != NULL)
        sock_close(l);
    if (ll != NULL)
        sock_close(ll);
}

KTEST(tcp_connections_end_when_their_address_goes_or_changes)
{
    struct netdev *dev = e1000("address goes");
    if (dev == NULL)
        return;
    /* Set by hand (no netk here, so nothing else moves it meanwhile);
     * whatever the adapter had is put back after. */
    struct netdev_ipv4 saved, a, b;
    uint64_t flags = spin_lock_irqsave(&net_lock);
    saved = dev->ip;
    spin_unlock_irqrestore(&net_lock, flags);
    memset(&a, 0, sizeof a);
    a.address = NET_IPV4(10, 0, 2, 15);
    a.netmask = NET_IPV4(255, 255, 255, 0);
    a.gateway = NET_IPV4(10, 0, 2, 2);
    b = a;
    b.address = NET_IPV4(10, 0, 2, 16);
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    uint32_t grace = ip_address_grace_ms;
    ip_address_grace_ms = GRACE_MS;
    address_goes_body(ktest_ctx, dev, &a, &b);
    ip_address_grace_ms = grace;
    tcp_get_stats(&after);
    KCHECK_EQ(after.address_gone, before.address_gone + 4);
    set_address(dev, saved.address != 0 ? &saved : NULL);
}

/* Run /bin/PROGRAM ARG as an ordinary user: its exit code. */
static int run_user(const char *program, const char *arg)
{
    const char *argv[] = { program, arg };
    struct cred user = CRED_USER;
    struct process *p;
    int err = process_spawn_as(program, argv, 2, NULL, "/", 0, &user, &p);
    if (err < 0)
        return err;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/* With the network off (the caller switches it back on, whatever
 * happens here: a failed check returns at once). */
static void while_off(struct ktest_context *ktest_ctx, struct netdev *dev)
{
    KCHECK(netaccess_is_off());
    KCHECK_EQ(dev->ip.address, 0u);                 /* the DHCP address given up */
    uint32_t source, mtu;
    KCHECK_EQ(ip_route(NET_IPV4(10, 0, 2, 2), &source, &mtu), -ENETDOWN);
    struct net_ping_result r;
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 500, &r), -ENETDOWN);
    static uint8_t frame[ETH_FRAME_MIN];
    memset(frame, 0xFF, 12);
    frame[12] = 0x88; frame[13] = 0xB5;
    KCHECK_EQ(netdev_transmit(dev, frame, sizeof frame), -ENETDOWN);
    /* Loopback keeps working - local programs talk as before. */
    KCHECK(loopback_works());
    /* netk sees no link and asks for nothing; the address stays gone. */
    thread_sleep_ms(2000);
    KCHECK_EQ(dev->ip.address, 0u);
    /* The tools, as an ordinary user: the record says off; `net off` is
     * root's; the user's own programs (sockettest over loopback) work. */
    KCHECK_EQ(run_user("ifconfig", "status"), 0);
    KCHECK_EQ(run_user("ifconfig", "off"), 1);
    KCHECK_EQ(run_user("sockettest", "loopback"), 0);
}

KTEST_WITH_NETK(network_off_takes_every_adapter_down_and_keeps_loopback)
{
    struct netdev *dev = e1000("network off");
    if (dev == NULL)
        return;
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
    struct net_ping_result r;
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);

    /* Not root: no. */
    struct cred old = cred_set_current(CRED_USER);
    int as_user = netaccess_set_off(true);
    cred_set_current(old);
    KCHECK_EQ(as_user, -EPERM);
    KCHECK(!netaccess_is_off());

    KCHECK_EQ(netaccess_set_off(true), 0);
    while_off(ktest_ctx, dev);
    /* On again (also after a failed check): DHCP from the start, the
     * gateway answers. */
    KCHECK_EQ(netaccess_set_off(false), 0);
    KCHECK(!netaccess_is_off());
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);
}

/* ------------------------------------ the switch kept across a restart -- */

/* K409. The file holds "network = off" (want_off) or "= on". */
static bool switch_file_says(bool want_off)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(NETACCESS_STORE_PATH, 4096, &data, &size) < 0)
        return false;
    bool off = false;
    bool ok = netaccess_switch_parse(data, size, &off) == 0 && off == want_off;
    kfree(data);
    return ok;
}

static int switch_file_write(const char *text)
{
    return vfs_save_atomic(NETACCESS_STORE_PATH, text, strlen(text),
                           FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
}

/* The checks; the caller switches the network on and puts the file back. */
static void switch_kept_checks(struct ktest_context *ktest_ctx)
{
    /* The text: one line among comments and blank lines, nothing else. */
    bool off = false;
    KCHECK_EQ(netaccess_switch_parse("network = off\n", strlen("network = off\n"), &off), 0);
    KCHECK(off);
    KCHECK_EQ(netaccess_switch_parse("# x\n\n  network=on  \r\n",
                                     strlen("# x\n\n  network=on  \r\n"), &off), 0);
    KCHECK(!off);
    static const char *const bad[] = {
        "", "# only a comment\n", "network = of\n", "network = on\nnetwork = on\n",
        "networks = on\n", "network on\n", "network = on\nx\n", "network = \n",
        "network = offf\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        KCHECK_EQ(netaccess_switch_parse(bad[i], strlen(bad[i]), &off), -EINVAL);

    /* Off: written; a restart reads it back - directly, and through the
     * firewall thread, as at boot. */
    KCHECK_EQ(netaccess_set_off(true), 0);
    firewall_test_settle(5000);
    KCHECK(!netaccess_store_unsaved());
    KCHECK(switch_file_says(true));
    netaccess_test_reboot();
    KCHECK(!netaccess_is_off());
    KCHECK_EQ(netaccess_store_load(), 0);
    KCHECK(netaccess_is_off());
    netaccess_test_reboot();
    firewall_test_reboot();
    KCHECK(WAIT_UNTIL(netaccess_is_off(), 5000));

    /* On: written; read back on. */
    KCHECK_EQ(netaccess_set_off(false), 0);
    firewall_test_settle(5000);
    KCHECK(switch_file_says(false));
    netaccess_test_reboot();
    KCHECK_EQ(netaccess_store_load(), 0);
    KCHECK(!netaccess_is_off());

    /* Damaged: off (failing safe); root's `on` writes it whole again. */
    KCHECK_EQ(switch_file_write("network = maybe\n"), 0);
    netaccess_test_reboot();
    KCHECK_EQ(netaccess_store_load(), 0);
    KCHECK(netaccess_is_off());
    KCHECK_EQ(netaccess_set_off(false), 0);
    firewall_test_settle(5000);
    KCHECK(switch_file_says(false));

    /* No file: on. */
    KCHECK_EQ(vfs_unlink(NETACCESS_STORE_PATH), 0);
    netaccess_test_reboot();
    KCHECK_EQ(netaccess_store_load(), 0);
    KCHECK(!netaccess_is_off());

    /* Root's choice in this boot before the file was read stands, and is
     * written: the file said off, root said on. */
    KCHECK_EQ(switch_file_write("network = off\n"), 0);
    netaccess_test_reboot();
    KCHECK_EQ(netaccess_set_off(false), 0);
    KCHECK_EQ(netaccess_store_load(), 0);
    KCHECK(!netaccess_is_off());
    firewall_test_settle(5000);
    KCHECK(switch_file_says(false));
}

KTEST(network_off_switch_is_kept_across_a_restart)
{
    firewall_test_settle(5000);
    void *had = NULL;
    size_t had_size = 0;
    int read = vfs_read_whole(NETACCESS_STORE_PATH, 4096, &had, &had_size);
    KCHECK(read == 0 || read == -ENOENT);
    switch_kept_checks(ktest_ctx);
    /* As it was: on, nothing waiting, the file as before. */
    netaccess_set_off(false);
    firewall_test_settle(5000);
    netaccess_test_reboot();
    int back = 0;
    if (read == 0)
        back = vfs_save_atomic(NETACCESS_STORE_PATH, had != NULL ? had : "", had_size,
                               FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
    else
        vfs_unlink(NETACCESS_STORE_PATH);
    kfree(had);
    KCHECK_EQ(back, 0);
}

/* ------------------------------------------------- the connection log -- */

static struct net_conn_record *find(struct net_conn_record *list, long n, int64_t pid,
                                    uint32_t protocol, bool live)
{
    for (long i = 0; i < n; i++)
        if (list[i].pid == pid && list[i].protocol == protocol &&
            ((list[i].flags & NET_CONN_LIVE) != 0) == live)
            return &list[i];
    return NULL;
}

/* The checks, with `l` listening for sockettest; the caller cleans up. */
static void log_checks(struct ktest_context *ktest_ctx, struct sock *l,
                       struct net_conn_record *list, struct process **pp, struct sock **ap)
{
    char port[8];
    ksnprintf(port, sizeof port, "%u", l->local_port);
    /* sockettest hold: connects, sends "hi", then waits on a UDP socket. */
    const char *argv[] = { "sockettest", "hold", port };
    struct cred user = CRED_USER;
    KCHECK_EQ(process_spawn_as("sockettest", argv, 3, NULL, "/", 0, &user, pp), 0);
    int64_t pid = process_pid(*pp);
    uint64_t end = timer_uptime_ms() + 5000;
    while (sock_accept(l, ap) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    KCHECK(*ap != NULL);
    struct sock *a = *ap;
    char b[4];
    long got = -EAGAIN;
    sock_setopt(a, SOCKET_OPT_NONBLOCK, 1);
    end = timer_uptime_ms() + 2000;
    while ((got = sock_recv(a, b, sizeof b)) == -EAGAIN && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    KCHECK_EQ(got, 2);
    thread_sleep_ms(50);                        /* its UDP socket made, too */

    /* Open: its TCP connection (2 bytes out), named and counted. */
    const size_t max = NET_CONN_LOG_MAX + SOCKETS_MAX;
    long n = netlog_collect(list, max, 1);
    KCHECK(n > 0);
    struct net_conn_record *tcp = find(list, n, pid, NET_FW_PROTO_TCP, true);
    KCHECK(tcp != NULL);
    KCHECK_EQ(tcp->bytes_out, 2u);
    KCHECK_EQ(tcp->remote_address, INET_LOOPBACK);
    KCHECK_EQ(tcp->remote_port, l->local_port);
    KCHECK_EQ(tcp->uid, UID_USER);
    KCHECK(tcp->flags & NET_CONN_LOOPBACK);
    KCHECK_EQ(strcmp(tcp->program, "sockettest"), 0);
    KCHECK(tcp->start_ms != 0 && tcp->end_ms == 0);
    /* Another account sees none of it; its own does. */
    struct cred old = cred_set_current((struct cred){ UID_USER + 1, GID_USERS, 0 });
    long other = netlog_collect(list, max, 1);
    bool leaked = false;
    for (long i = 0; i < other && (size_t)i < max; i++)
        leaked |= list[i].pid == pid;
    cred_set_current(CRED_USER);
    long mine = netlog_collect(list, max, 1);
    cred_set_current(old);
    KCHECK(!leaked);
    KCHECK(find(list, mine, pid, NET_FW_PROTO_TCP, true) != NULL);

    /* Ended: the program killed (its UDP socket goes at once); our end
     * closed too, so its TCP socket ends after a short TIME_WAIT. Each
     * stays in the log with the bytes and an end. */
    uint64_t written = netlog_test_written();
    process_kill(*pp);
    process_wait(*pp, NULL, false, WAIT_FOREVER);
    process_release(*pp);
    *pp = NULL;
    sock_close(a);
    *ap = NULL;
    KCHECK(WAIT_UNTIL(netlog_test_written() >= written + 2, 5000));
    n = netlog_collect(list, max, 1);
    tcp = find(list, n, pid, NET_FW_PROTO_TCP, false);
    KCHECK(tcp != NULL);
    KCHECK_EQ(tcp->bytes_out, 2u);
    KCHECK(tcp->end_ms >= tcp->start_ms);
    KCHECK(find(list, n, pid, NET_FW_PROTO_UDP, false) != NULL);
}

KTEST(connection_log_shows_a_programs_connections_to_its_account)
{
    struct sock *l;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(l, 2), 0);
    struct net_conn_record *list = kcalloc(NET_CONN_LOG_MAX + SOCKETS_MAX, sizeof *list);
    uint32_t saved_msl = tcp_msl_ms;
    tcp_msl_ms = 200;                           /* TIME_WAIT: shortened for the test */
    struct process *p = NULL;
    struct sock *a = NULL;
    if (list != NULL)
        log_checks(ktest_ctx, l, list, &p, &a);
    tcp_msl_ms = saved_msl;
    kfree(list);
    if (p != NULL) {
        process_kill(p);
        process_wait(p, NULL, false, WAIT_FOREVER);
        process_release(p);
    }
    if (a != NULL)
        sock_close(a);
    sock_close(l);
    KCHECK(list != NULL);
}

/* K409: an unconnected UDP socket talks to 200 machines (loopback ports
 * here): version 2 shows each of the first 64 with its own counts and the
 * other 136 together, while it is open and after it ended; version 1 still
 * one record with the whole socket's counts. A reply is counted for its
 * peer, and a flood of peers costs one table and 65 records. */
static long v2_find(const struct net_conn_record_v2 *list, long n, uint16_t port, uint64_t t0,
                    bool live, uint32_t flag, uint16_t remote_port, long *count)
{
    long found = -1;
    *count = 0;
    for (long i = 0; i < n && i < NET_CONN_LOG2_WRITE_MAX; i++) {
        const struct net_conn_record *c = &list[i].c;
        if (c->local_port != port || c->start_ms < t0 || c->protocol != NET_FW_PROTO_UDP ||
            ((c->flags & NET_CONN_LIVE) != 0) != live || !(c->flags & flag))
            continue;
        (*count)++;
        if (remote_port == 0 || c->remote_port == remote_port)
            found = i;
    }
    return found;
}

KTEST(connection_log_keeps_each_udp_peer_apart)
{
    enum { PEERS = 200 };
    struct net_conn_record_v2 *list = kcalloc(NET_CONN_LOG2_WRITE_MAX, sizeof *list);
    struct net_conn_record *v1 = kcalloc(NET_CONN_LOG_MAX + SOCKETS_MAX, sizeof *v1);
    struct sock *s = NULL, *peer = NULL;
    KCHECK(list != NULL && v1 != NULL);
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &s), 0);
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &peer), 0);
    if (list == NULL || v1 == NULL || s == NULL || peer == NULL)
        goto out;
    uint64_t t0 = timer_uptime_ms();
    KCHECK_EQ(sock_bind(s, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_bind(peer, INET_LOOPBACK, 0), 0);
    netlog_test_tag(s, "");                     /* a program's (the kernel's own aren't logged) */
    uint16_t me = s->local_port, first = peer->local_port;
    /* Three datagrams of 10 bytes to the first peer, which answers 7. */
    for (int i = 0; i < 3; i++)
        KCHECK_EQ(sock_sendto(s, "0123456789", 10, INET_LOOPBACK, first), 10);
    KCHECK_EQ(sock_sendto(peer, "answer!", 7, INET_LOOPBACK, me), 7);
    KCHECK(WAIT_UNTIL(s->log.datagrams_in == 1, 2000));
    /* 199 more machines, 5 bytes each (nobody listens: unanswered). */
    for (int i = 1, port = 50000; i < PEERS; port++) {
        if (port == first || port == me)
            continue;
        KCHECK_EQ(sock_sendto(s, "hello", 5, INET_LOOPBACK, (uint16_t)port), 5);
        i++;
    }

    /* Open. Version 2: 64 peers, one "others" record with the rest. */
    long n = netlog_collect(list, NET_CONN_LOG2_WRITE_MAX, 2), peers, others;
    long at = v2_find(list, n, me, t0, true, NET_CONN_PEER, first, &peers);
    long rest = v2_find(list, n, me, t0, true, NET_CONN_OTHER_PEERS, 0, &others);
    KCHECK_EQ(peers, NET_CONN_PEERS_MAX);
    KCHECK_EQ(others, 1);
    KCHECK(at >= 0 && rest >= 0);
    if (at >= 0) {
        const struct net_conn_record_v2 *r = &list[at];
        KCHECK_EQ(r->c.bytes_out, 30u);
        KCHECK_EQ(r->datagrams_out, 3u);
        KCHECK_EQ(r->c.bytes_in, 7u);
        KCHECK_EQ(r->datagrams_in, 1u);
        KCHECK_EQ(r->c.remote_address, INET_LOOPBACK);
        KCHECK(r->c.flags & NET_CONN_UNCONNECTED);
        KCHECK(r->c.flags & NET_CONN_LOOPBACK);
        KCHECK(r->c.start_ms >= t0 && r->last_ms >= r->c.start_ms);
        KCHECK_EQ(strcmp(r->c.program, "kernel test"), 0);
    }
    if (rest >= 0) {
        const struct net_conn_record_v2 *r = &list[rest];
        KCHECK_EQ(r->datagrams_out, (uint64_t)(PEERS - NET_CONN_PEERS_MAX));
        KCHECK_EQ(r->c.bytes_out, 5u * (PEERS - NET_CONN_PEERS_MAX));
        KCHECK_EQ(r->c.remote_address, 0u);
    }
    /* Version 1: one record, the whole socket. */
    long n1 = netlog_collect(v1, NET_CONN_LOG_MAX + SOCKETS_MAX, 1), mine = 0;
    for (long i = 0; i < n1 && i < NET_CONN_LOG_MAX + SOCKETS_MAX; i++) {
        if (v1[i].local_port != me || v1[i].start_ms < t0 || !(v1[i].flags & NET_CONN_LIVE))
            continue;
        mine++;
        KCHECK_EQ(v1[i].bytes_out, 30u + 5u * (PEERS - 1));
        KCHECK_EQ(v1[i].bytes_in, 7u);
        KCHECK(v1[i].flags & NET_CONN_UNCONNECTED);
        KCHECK_EQ(v1[i].flags & (NET_CONN_PEER | NET_CONN_OTHER_PEERS), 0u);
    }
    KCHECK_EQ(mine, 1);

    /* Ended: its record and its 65 peers' go into the ring. */
    uint64_t written = netlog_test_written();
    sock_close(s);
    s = NULL;
    KCHECK(WAIT_UNTIL(netlog_test_written() >= written + 1 + NET_CONN_PEERS_MAX + 1, 2000));
    n = netlog_collect(list, NET_CONN_LOG2_WRITE_MAX, 2);
    at = v2_find(list, n, me, t0, false, NET_CONN_PEER, first, &peers);
    v2_find(list, n, me, t0, false, NET_CONN_OTHER_PEERS, 0, &others);
    KCHECK_EQ(peers, NET_CONN_PEERS_MAX);
    KCHECK_EQ(others, 1);
    KCHECK(at >= 0 && list[at].c.end_ms != 0 && list[at].c.bytes_in == 7);
    n1 = netlog_collect(v1, NET_CONN_LOG_MAX + SOCKETS_MAX, 1);
    mine = 0;
    for (long i = 0; i < n1 && i < NET_CONN_LOG_MAX + SOCKETS_MAX; i++)
        if (v1[i].local_port == me && v1[i].start_ms >= t0 && !(v1[i].flags & NET_CONN_LIVE))
            mine++;
    KCHECK_EQ(mine, 1);
out:
    if (s != NULL)
        sock_close(s);
    if (peer != NULL)
        sock_close(peer);
    kfree(list);
    kfree(v1);
}

/* The network's service threads sleep until there is work - since G7 for
 * minutes on an idle machine - and say so (an IDLE wait, K126), so the
 * hang watchdog never takes them for hung. On the Legion it once did:
 * "hung thread: 'inet' waits for 'inet' for 120 s" (15 December 2026).
 * Whenever one of them is seen in a wait no deadline ends and nothing
 * interrupts, that wait must be idle. */
KTEST(net_threads_sleeping_without_end_say_they_are_idle)
{
    struct thread_wait_info *waits = kcalloc(256, sizeof *waits);
    KCHECK(waits != NULL);
    if (waits == NULL)
        return;
    static const char *const names[] = { "net", "inet" };
    unsigned seen = 0;
    for (int round = 0; round < 20; round++) {
        size_t n = thread_wait_snapshot(waits, 256);
        for (size_t i = 0; i < n; i++) {
            for (size_t k = 0; k < sizeof names / sizeof names[0]; k++) {
                if (strcmp(waits[i].name, names[k]) != 0 || !waits[i].kernel)
                    continue;
                if (waits[i].interruptible == 0 && !waits[i].has_deadline &&
                    waits[i].queue != 0) {
                    seen++;
                    KCHECK(waits[i].idle);
                }
            }
        }
        thread_sleep_ms(100);
    }
    kprintf("      %u endless sleeps of the net threads seen, all idle\n", seen);
    kfree(waits);
}
