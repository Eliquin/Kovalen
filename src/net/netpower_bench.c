/*
 * netpower_bench.c - how often the network stack's kernel threads wake
 * the machine (suite net.power; docs/BENCHMARKS.md, docs/POWER.md).
 *
 * Every wake-up costs power: the processor leaves its idle state, and the
 * package often leaves its deep one. On the owner's Legion the "net"
 * thread woke 91 times a second with nothing to do (G7). The stack's
 * threads should wake only for something real: a frame, a timer that is
 * due (TCP's, ARP's, a DHCP lease's end, a fragment's), a safety look at
 * the cards. This suite counts it, from the scheduler's own per-thread
 * counters (struct thread's `wakeups`, the power kit's HWINFO_WAKEUPS),
 * over a few seconds in three situations:
 *
 *   idle      nothing open, no address
 *   tcp_open  one idle TCP connection over loopback (both ends ours):
 *             an established connection has no timer running unless data
 *             is in flight or keep-alive is on, so it should cost nothing
 *   dhcp      eth0 holds an address from "DHCP" (set here as netk would,
 *             a lease of an hour): the lease's end is a deadline an hour
 *             away, not a reason to look every 100 ms
 *
 * Reported per thread ("net", "inet") as wake-ups a second (kbench_value:
 * shown, not judged). QEMU's e1000 has a working interrupt, so its count
 * is what an interrupt-driven adapter costs; the Legion's Wi-Fi adapter
 * (wlan0, fed by the wifi thread) is another case, explained in
 * docs/POWER.md.
 */
#include "test/kbench.h"
#include "net/inet.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define WINDOW_MS   3000        /* each situation is watched this long */
#define SETTLE_MS   300         /* after setting it up, before counting */
#define THREADS_MAX 128

/* The wake-ups of the kernel thread called `name` so far; false if there
 * is none. */
static bool wakeups_of(const char *name, uint64_t *out)
{
    struct kernel_thread_wakeups *list = kcalloc(THREADS_MAX, sizeof *list);
    if (list == NULL)
        return false;
    size_t n = thread_kernel_wakeups(list, THREADS_MAX, NULL);
    bool found = false;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(list[i].name, name) == 0) {
            *out = list[i].wakeups;
            found = true;
            break;
        }
    }
    kfree(list);
    return found;
}

/* Count the "net" and "inet" threads' wake-ups over WINDOW_MS; report
 * both as wake-ups a second under `label`. */
static void watch(struct kbench_context *kb, const char *label)
{
    static const char *const names[] = { "net", "inet" };
    uint64_t before[2] = { 0, 0 }, after[2] = { 0, 0 };
    bool have[2];
    thread_sleep_ms(SETTLE_MS);
    uint64_t start = timer_uptime_ms();
    for (int i = 0; i < 2; i++)
        have[i] = wakeups_of(names[i], &before[i]);
    thread_sleep_ms(WINDOW_MS);
    uint64_t elapsed = timer_uptime_ms() - start;
    for (int i = 0; i < 2; i++)
        have[i] = have[i] && wakeups_of(names[i], &after[i]);
    if (elapsed == 0)
        elapsed = 1;
    for (int i = 0; i < 2; i++) {
        char what[64];
        ksnprintf(what, sizeof what, "%s_%s_wakeups", label, names[i]);
        if (!have[i]) {
            kbench_fail(kb, "%s: no kernel thread called \"%s\"", what, names[i]);
            continue;
        }
        /* Per second, rounded; the measuring thread's own sleeps are not
         * these threads' wake-ups. */
        kbench_value(kb, what, "per_s", ((after[i] - before[i]) * 1000 + elapsed / 2) / elapsed);
    }
}

/* One idle loopback connection, both ends ours: the listener, the
 * client and the accepted end. False (and nothing left open) on failure. */
static bool open_connection(struct kbench_context *kb, struct sock **l, struct sock **c,
                            struct sock **a)
{
    *l = *c = *a = NULL;
    if (sock_create(SOCKET_STREAM, l) < 0) {
        kbench_fail(kb, "tcp_open: no socket");
        return false;
    }
    sock_setopt(*l, SOCKET_OPT_NONBLOCK, 1);
    if (sock_bind(*l, INET_LOOPBACK, 0) < 0 || sock_listen(*l, 2) < 0 ||
        sock_create(SOCKET_STREAM, c) < 0) {
        kbench_fail(kb, "tcp_open: could not listen on loopback");
        goto fail;
    }
    sock_setopt(*c, SOCKET_OPT_NONBLOCK, 1);
    int err = sock_connect(*c, INET_LOOPBACK, (*l)->local_port);
    if (err < 0 && err != -EINPROGRESS && err != -EAGAIN) {
        kbench_fail(kb, "tcp_open: connect failed (%d)", err);
        goto fail;
    }
    uint64_t end = timer_uptime_ms() + 3000;
    while (sock_accept(*l, a) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    if (*a == NULL) {
        kbench_fail(kb, "tcp_open: the connection was never accepted");
        goto fail;
    }
    /* A few bytes each way, so both ends have had traffic and their
     * acknowledgements are done before counting. */
    char buffer[8];
    if (sock_send(*c, "ping", 4) != 4 || sock_send(*a, "pong", 4) != 4) {
        kbench_fail(kb, "tcp_open: could not send");
        goto fail;
    }
    sock_setopt(*a, SOCKET_OPT_NONBLOCK, 1);
    end = timer_uptime_ms() + 2000;
    long got_a = -EAGAIN, got_c = -EAGAIN;
    while ((got_a <= 0 || got_c <= 0) && timer_uptime_ms() < end) {
        if (got_a <= 0)
            got_a = sock_recv(*a, buffer, sizeof buffer);
        if (got_c <= 0)
            got_c = sock_recv(*c, buffer, sizeof buffer);
        thread_sleep_ms(5);
    }
    if (got_a != 4 || got_c != 4) {
        kbench_fail(kb, "tcp_open: the bytes did not arrive");
        goto fail;
    }
    return true;
fail:
    if (*a != NULL)
        sock_close(*a);
    if (*c != NULL)
        sock_close(*c);
    if (*l != NULL)
        sock_close(*l);
    *l = *c = *a = NULL;
    return false;
}

KBENCH(net_power)
{
    watch(kb, "idle");

    struct sock *l, *c, *a;
    if (open_connection(kb, &l, &c, &a)) {
        watch(kb, "tcp_open");
        sock_close(a);
        sock_close(c);
        sock_close(l);
    }

    /* An address "from DHCP" on the first wired adapter, as netk sets
     * one; the adapter's own settings come back afterwards. */
    struct netdev *dev = NULL;
    for (size_t i = 0; i < netdev_count() && dev == NULL; i++)
        if (!netdev_at(i)->wireless && netdev_at(i)->link_up)
            dev = netdev_at(i);
    if (dev == NULL) {
        kbench_fail(kb, "dhcp: no wired adapter with a link (QEMU's e1000 was expected)");
        return;
    }
    struct netdev_ipv4 *saved = kmalloc(sizeof *saved);
    if (saved == NULL) {
        kbench_fail(kb, "dhcp: no memory");
        return;
    }
    struct netdev_ipv4 lease = {
        .address = NET_IPV4(10, 0, 2, 15), .netmask = NET_IPV4(255, 255, 255, 0),
        .gateway = NET_IPV4(10, 0, 2, 2), .dns = NET_IPV4(10, 0, 2, 3),
        .from_dhcp = true, .lease_end_ms = timer_uptime_ms() + 3600u * 1000u,
        .dns_servers = { NET_IPV4(10, 0, 2, 3) }, .dns_count = 1,
    };
    uint64_t flags = spin_lock_irqsave(&net_lock);
    *saved = dev->ip;
    net_set_address(dev, &lease);
    spin_unlock_irqrestore(&net_lock, flags);
    watch(kb, "dhcp");
    flags = spin_lock_irqsave(&net_lock);
    net_set_address(dev, saved->address != 0 ? saved : NULL);
    spin_unlock_irqrestore(&net_lock, flags);
    kfree(saved);
}
