/*
 * netaccess.c - who may use the network (FR-05), the network-off switch
 * (P5), and the network as one record (NET_REPORT). netaccess.h says
 * what each means and why; this file is how.
 *
 * LOCKS: `lock` (a leaf) keeps the apps already logged as undeclared,
 * the counters and when the network was switched off. `switch_mutex`
 * makes one switch at a time; it takes inet_lock (connections) and
 * net_lock (addresses) one after the other, never nested, and nothing
 * here is called with either held.
 */
#include "net/netaccess.h"
#include "net/netlog.h"
#include "net/net.h"
#include "net/inet.h"
#include "net/firewall.h"
#include "net/fwguard.h"
#include "net/wifi/wifi.h"
#include "drivers/net/netdev.h"
#include "security/apps.h"
#include "security/security.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "proc/uaccess.h"
#include "abi/net.h"
#include "abi/security.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "fs/vfs.h"
#include "security/agents.h"

/* Apps logged as using the network without a `network` line: each once
 * per boot. More distinct apps than this in one boot: the rest are
 * counted, and the log says so once. */
#define UNDECLARED_LOGGED_MAX 64

_Static_assert(sizeof(((struct process *)0)->net_app) == APPS_NAME_MAX + 1,
               "a process's app name holds any app's");

static struct spinlock lock = SPINLOCK_INIT("netaccess");
static char undeclared[UNDECLARED_LOGGED_MAX][APPS_NAME_MAX + 1];
static size_t undeclared_count;
static bool undeclared_full_logged;
static uint64_t refused_total, undeclared_total;

static bool off;                        /* the switch (atomic)             */
static uint64_t off_since_ms;           /* under `lock`                    */
static struct mutex switch_mutex = MUTEX_INIT(switch_mutex, "network switch");
/* Keeping the switch (K409), under switch_mutex: root switched it in this
 * boot (so a file read later doesn't undo it), and it changed since it was
 * last written (the firewall thread writes it). `generation` counts the
 * changes, so a save that raced a newer one doesn't mark it saved. */
static bool off_chosen, off_unsaved;
static uint64_t off_generation;

/* --------------------------------------------------- at a program's start -- */

/* Is the child's image in the folder of the app it is named after (its
 * own app), rather than a program that app started? Only then does it
 * count as that app elsewhere (process.h net_app_own; the microphone).
 * `err` and `app` are apps_network_of's answer for its own image. */
void netaccess_mark_own(struct process *child, int err, const char *app)
{
    child->net_app_own = err != -ENOENT && app[0] != '\0' && strcmp(child->net_app, app) == 0;
}

void netaccess_spawn(struct process *child, const struct process *parent,
                     const struct vfs_file *image)
{
    char app[APPS_NAME_MAX + 1] = "";
    int network = APPS_NETWORK_UNDECLARED;
    int err = apps_network_of(image, app, &network);
    uint8_t mine = NET_ACCESS_SYSTEM;
    if (err == 0) {
        mine = network == APPS_NETWORK_YES ? NET_ACCESS_APP_YES
             : network == APPS_NETWORK_NO  ? NET_ACCESS_APP_NO : NET_ACCESS_APP_UNDECLARED;
    } else if (err != -ENOENT) {
        /* An app whose app.conf can't be read: no network (netaccess.h). */
        klog_warn("%s (app %s): its app.conf could not be read (%s); it gets no network",
                  child->name, app[0] ? app : "?", error_name(err));
        mine = NET_ACCESS_APP_NO;
    }
    /* A refused parent's children are refused, and keep naming its app. */
    if (parent != NULL && parent->net_access == NET_ACCESS_APP_NO) {
        child->net_access = NET_ACCESS_APP_NO;
        strlcpy(child->net_app, mine == NET_ACCESS_APP_NO && app[0] ? app : parent->net_app,
                sizeof child->net_app);
        netaccess_mark_own(child, err, app);
        return;
    }
    child->net_access = mine;
    strlcpy(child->net_app, app, sizeof child->net_app);
    /* A system program started by an app is the system's again (its own
     * rule), but the connection log still says whose it was. */
    if (mine == NET_ACCESS_SYSTEM && parent != NULL && parent->net_app[0] != '\0')
        strlcpy(child->net_app, parent->net_app, sizeof child->net_app);
    netaccess_mark_own(child, err, app);
}

/* ------------------------------------------------------------ the check -- */

static void log_undeclared(const struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    for (size_t i = 0; i < undeclared_count; i++) {
        if (strcmp(undeclared[i], p->net_app) == 0) {
            spin_unlock_irqrestore(&lock, flags);
            return;
        }
    }
    bool log = true, full = false;
    if (undeclared_count < UNDECLARED_LOGGED_MAX) {
        strlcpy(undeclared[undeclared_count++], p->net_app, APPS_NAME_MAX + 1);
    } else {
        log = false;
        full = !undeclared_full_logged;
        undeclared_full_logged = true;
    }
    undeclared_total++;
    spin_unlock_irqrestore(&lock, flags);
    if (log)
        klog_info("app %s (%s, pid %ld) uses the network without saying so: its app.conf "
                  "should say 'network = yes' (allowed for now; docs/APPS-SDK.md)",
                  p->net_app, p->name, (long)process_pid(p));
    else if (full)
        klog_info("more apps use the network without saying so; no more are named");
}

int netaccess_check(const char *what)
{
    /* An AGENT (G8, security/agents.h): no network grant, no socket at
     * all - not even a loopback one (recorded in its own log). Then, as
     * for any program, its app's line. */
    uint32_t agent = agent_current();
    if (agent != 0) {
        int refused = agent_net_socket(agent, what);
        if (refused < 0)
            return refused;
    }
    struct process *p = process_current();
    if (p == NULL)
        return 0;                               /* the kernel's own */
    switch (p->net_access) {
    case NET_ACCESS_APP_NO:
        break;
    case NET_ACCESS_APP_UNDECLARED:
        /* Once this process has been through it, its app is in the list
         * (or the list was full): nothing more to look up. */
        if (!__atomic_load_n(&p->net_logged, __ATOMIC_ACQUIRE)) {
            log_undeclared(p);
            __atomic_store_n(&p->net_logged, true, __ATOMIC_RELEASE);
        }
        return 0;
    default:
        return 0;
    }
    uint64_t flags = spin_lock_irqsave(&lock);
    refused_total++;
    bool first = !p->net_logged;
    __atomic_store_n(&p->net_logged, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&lock, flags);
    /* Once per process: an app that asks in a loop can't flood the logs;
     * NET_REPORT counts every refusal. */
    if (first) {
        klog_warn("%s (pid %ld): refused %s - its app %s says 'network = no'", p->name,
                  (long)process_pid(p), what, p->net_app);
        security_event(SECURITY_EVENT_NETWORK_REFUSED, p->cred.uid, process_pid(p), p->name,
                       "refused %s: app %s says 'network = no'", what, p->net_app);
    }
    return -EACCES;
}

void netaccess_counts(uint64_t *refused, uint64_t *undeclared_out)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    *refused = refused_total;
    *undeclared_out = undeclared_total;
    spin_unlock_irqrestore(&lock, flags);
}

void netaccess_test_reset(void)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    undeclared_count = 0;
    undeclared_full_logged = false;
    refused_total = undeclared_total = 0;
    spin_unlock_irqrestore(&lock, flags);
}

/* ---------------------------------------------------- the network-off switch -- */

bool netaccess_is_off(void)
{
    return __atomic_load_n(&off, __ATOMIC_ACQUIRE);
}

/* Reset every TCP connection to another machine (inet_lock taken). A
 * listener stays: nothing can reach it while the network is off, and it
 * serves again when it is back. Each socket is held while it is aborted:
 * that may take it (and only it) out of the table, as tcp_timers does. */
static size_t reset_remote_connections(void)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM || s->tcp.state == SOCKET_STATE_CLOSED ||
            s->tcp.state == SOCKET_STATE_LISTEN || s->remote_address == 0 ||
            ip_is_local(s->remote_address))
            continue;
        kobject_get(&s->object);
        tcp_abort(s, -ENETDOWN);
        kobject_put(&s->object);
        n++;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return n;
}

/* Give up every address DHCP gave (net_lock taken): netk asks again
 * when the network is back. Addresses set by hand stay, unused. */
static void release_dhcp_addresses(void)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (dev->ip.from_dhcp && dev->ip.address != 0)
            net_set_address(dev, NULL);
    }
    spin_unlock_irqrestore(&net_lock, flags);
}

/* switch_mutex held: the switch to `want_off`, in one step (netaccess.h).
 * `who` names who asked, for the log. True if it changed. */
static bool switch_locked(bool want_off, const char *who)
{
    if (__atomic_load_n(&off, __ATOMIC_ACQUIRE) == want_off)
        return false;
    if (want_off) {
        /* First the connections, while their resets can still go out (the
         * peers learn at once, rather than after their time-outs); then
         * the flag (routing refuses all but this machine: net.c, route),
         * the gate, the addresses, the radio. */
        size_t reset = reset_remote_connections();
        __atomic_store_n(&off, true, __ATOMIC_RELEASE);
        netdev_set_offline(true);
        release_dhcp_addresses();
        int wifi = wifi_hold_off(true);
        uint64_t flags = spin_lock_irqsave(&lock);
        off_since_ms = timer_uptime_ms() | 1;
        spin_unlock_irqrestore(&lock, flags);
        klog_info("the network is off (%s): %lu connection(s) reset, every adapter "
                  "down%s; loopback still works", who, (unsigned long)reset,
                  wifi == 0 ? ", Wi-Fi's radio off" : "");
    } else {
        netdev_set_offline(false);
        __atomic_store_n(&off, false, __ATOMIC_RELEASE);
        int wifi = wifi_hold_off(false);
        uint64_t flags = spin_lock_irqsave(&lock);
        off_since_ms = 0;
        spin_unlock_irqrestore(&lock, flags);
        klog_info("the network is on again (%s)%s", who,
                  wifi == 0 ? "; Wi-Fi as its switch says" : "");
    }
    /* netk hears every adapter again: no link while off, and a link (so
     * DHCP) when on (net/service.c). */
    netdev_changed();
    return true;
}

int netaccess_set_off(bool want_off)
{
    struct cred me = cred_current();
    if (!cred_is_root(&me))
        return -EPERM;
    /* One switch at a time, start to end: two roots switching at once
     * must not leave the gate open with the flag saying off. */
    mutex_lock(&switch_mutex);
    struct process *p = process_current();
    char who[48];
    ksnprintf(who, sizeof who, "asked by %s", p != NULL ? p->name : "the kernel");
    /* Root's choice for this boot, also when it was already so: a file
     * read later must not undo it (netaccess_store_load). */
    off_chosen = true;
    if (switch_locked(want_off, who)) {
        off_unsaved = true;
        off_generation++;
    }
    bool kick = off_unsaved;
    mutex_unlock(&switch_mutex);
    if (kick)
        firewall_kick();                /* its thread writes the file */
    return 0;
}

/* ------------------------------------------------ keeping the switch -- */

/* The file's text, and what reading it gives: 0 and *off_out, -ENOENT (no
 * file: on), -EINVAL (damaged), or the read's error. */
#define SWITCH_FILE_MAX 512
static const char switch_text_on[] =
    "# Kovalen's network switch (root only; `net off`, `net on`).\n"
    "network = on\n";
static const char switch_text_off[] =
    "# Kovalen's network switch (root only; `net off`, `net on`).\n"
    "network = off\n";

int netaccess_switch_parse(const char *text, size_t size, bool *off_out)
{
    /* Comment lines ('#') and blank ones are passed over; exactly one
     * line "network = on" or "network = off" (blanks around '=' as the
     * settings format allows), nothing else. */
    int seen = 0;
    bool want = false;
    size_t i = 0;
    while (i < size) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        size_t a = i, b = end;
        while (a < b && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r'))
            a++;
        while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' || text[b - 1] == '\r'))
            b--;
        if (a < b && text[a] != '#') {
            if (b - a < 7 || memcmp(text + a, "network", 7) != 0)
                return -EINVAL;
            a += 7;
            while (a < b && (text[a] == ' ' || text[a] == '\t'))
                a++;
            if (a == b || text[a] != '=')
                return -EINVAL;
            a++;
            while (a < b && (text[a] == ' ' || text[a] == '\t'))
                a++;
            if (b - a == 2 && memcmp(text + a, "on", 2) == 0)
                want = false;
            else if (b - a == 3 && memcmp(text + a, "off", 3) == 0)
                want = true;
            else
                return -EINVAL;
            if (++seen > 1)
                return -EINVAL;         /* twice: which one? damage */
        }
        i = end + 1;
    }
    if (seen != 1)
        return -EINVAL;                 /* empty, or only comments: cut short */
    *off_out = want;
    return 0;
}

int netaccess_store_load(void)
{
    void *data = NULL;
    size_t size = 0;
    struct cred saved = cred_begin_system_work();
    int err = vfs_read_whole(NETACCESS_STORE_PATH, SWITCH_FILE_MAX, &data, &size);
    cred_end_system_work(saved);
    bool want = false;
    if (err == 0) {
        err = netaccess_switch_parse(data, size, &want);
        kfree(data);
    }
    if (err < 0 && err != -ENOENT && err != -EINVAL && err != -EFBIG)
        return err;                     /* not read: as it is; tried again */
    mutex_lock(&switch_mutex);
    if (err == -EINVAL || err == -EFBIG) {
        /* Damaged (or not what the kernel writes): off, the more closed
         * of the two - failing safe as the firewall file does. Written
         * again whole by root's next switch. */
        klog_warn("%s is damaged: the network stays off until root switches it on (`net on`)",
                  NETACCESS_STORE_PATH);
        want = true;
    }
    if (off_chosen) {
        /* Root switched in this boot before the file could be read (or
         * the file moved with /home): the newer choice stands and is
         * written there. */
        if (err != 0 || want != __atomic_load_n(&off, __ATOMIC_ACQUIRE)) {
            off_unsaved = true;
            off_generation++;
        }
    } else {
        switch_locked(want, "as it was left");
    }
    bool kick = off_unsaved;
    mutex_unlock(&switch_mutex);
    if (kick)
        firewall_kick();                /* (when not called by its thread) */
    return 0;
}

bool netaccess_store_unsaved(void)
{
    mutex_lock(&switch_mutex);
    bool unsaved = off_unsaved;
    mutex_unlock(&switch_mutex);
    return unsaved;
}

int netaccess_store_save(void)
{
    mutex_lock(&switch_mutex);
    bool now_off = __atomic_load_n(&off, __ATOMIC_ACQUIRE);
    uint64_t generation = off_generation;
    bool unsaved = off_unsaved;
    mutex_unlock(&switch_mutex);
    if (!unsaved)
        return 0;
    /* Written whole or not at all (docs/SAFE_SAVING.md): .new, synced,
     * renamed over the file. Root's alone. */
    struct cred saved = cred_begin_system_work();
    int err = now_off ? vfs_save_atomic(NETACCESS_STORE_PATH, switch_text_off,
                                        sizeof switch_text_off - 1,
                                        FILE_MODE_OWNER_R | FILE_MODE_OWNER_W)
                      : vfs_save_atomic(NETACCESS_STORE_PATH, switch_text_on,
                                        sizeof switch_text_on - 1,
                                        FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
    cred_end_system_work(saved);
    if (err == 0) {
        mutex_lock(&switch_mutex);
        if (off_generation == generation)
            off_unsaved = false;        /* (else a newer change waits) */
        mutex_unlock(&switch_mutex);
    }
    return err;
}

void netaccess_test_reboot(void)
{
    mutex_lock(&switch_mutex);
    switch_locked(false, "a test's restart");
    off_chosen = off_unsaved = false;
    mutex_unlock(&switch_mutex);
}

/* ----------------------------------------------------------- NET_REPORT -- */

/* May the caller see the Wi-Fi network's name? As NET_WIFI_LOG's rule
 * for the networks joined (net.c, may_change_wifi): root and the person
 * logged in. */
static bool may_see_ssid(void)
{
    struct cred c = cred_current();
    return c.uid == UID_ROOT || c.uid == account_session_uid();
}

/* 0, or -ENOMEM (a part could not be read: no half record). */
static int build_report(struct net_report *r)
{
    memset(r, 0, sizeof *r);
    r->version = NET_REPORT_VERSION;
    r->size = sizeof *r;
    struct net_status status;
    net_get_status(&status);
    r->state = status.state;
    r->primary = status.primary;
    r->generation = status.generation;
    if (status.flags & NET_STATUS_WIFI_PRESENT)
        r->flags |= NET_REPORT_WIFI_PRESENT;
    struct net_adapter_info *info = kmalloc(sizeof *info);
    struct net_wifi_status *wifi = kmalloc(sizeof *wifi);
    struct net_fw_status *fw = kmalloc(sizeof *fw);
    if (info == NULL || wifi == NULL || fw == NULL) {
        kfree(info);
        kfree(wifi);
        kfree(fw);
        return -ENOMEM;
    }
    size_t n = netdev_count();
    for (size_t i = 0; i < n && i < NET_ADAPTERS_MAX; i++) {
        if (!net_get_adapter(i, info))
            break;
        struct net_report_adapter *a = &r->adapters[r->adapter_count++];
        strlcpy(a->ifname, info->ifname, sizeof a->ifname);
        a->flags = info->flags & ~NET_ADAPTER_MAC_HIDDEN;
        a->speed_mbps = info->speed_mbps;
        a->ipv4 = info->ipv4;
        a->netmask = info->netmask;
        a->gateway = info->gateway;
        a->lease_seconds = info->lease_seconds;
        a->rx_bytes = info->rx_bytes;
        a->tx_bytes = info->tx_bytes;
        a->rx_dropped = info->rx_dropped;
        a->tx_dropped = info->tx_dropped;
    }
    kfree(info);
    struct net_dns_info dns;
    net_get_dns_info(&dns);
    r->dns_count = dns.count;
    memcpy(r->dns_servers, dns.servers, sizeof r->dns_servers);
    memcpy(r->domain, dns.domain, sizeof r->domain);
    r->domain[sizeof r->domain - 1] = '\0';
    wifi_get_status(wifi);
    r->wifi_state = wifi->state;
    r->wifi_signal_dbm = wifi->signal_dbm;
    r->wifi_quality = wifi->quality;
    r->wifi_channel = wifi->channel;
    if (may_see_ssid()) {
        size_t len = wifi->ssid_len <= NET_WIFI_SSID_MAX ? wifi->ssid_len : NET_WIFI_SSID_MAX;
        r->wifi_ssid_len = (uint32_t)len;
        memcpy(r->wifi_ssid, wifi->ssid, len);
        r->wifi_ssid[len] = '\0';
    } else if (wifi->ssid_len != 0) {
        r->flags |= NET_REPORT_SSID_HIDDEN;
    }
    kfree(wifi);
    firewall_get_status(fw);
    if (fw->flags & NET_FW_ENABLED)
        r->flags |= NET_REPORT_FIREWALL_ON;
    r->firewall_rules = fw->rules;
    r->firewall_dropped_tcp = fw->dropped_tcp;
    r->firewall_dropped_udp = fw->dropped_udp;
    r->firewall_dropped_icmp = fw->dropped_icmp;
    kfree(fw);
    uint64_t flags = spin_lock_irqsave(&lock);
    r->sockets_refused = refused_total;
    r->apps_undeclared = undeclared_total;
    r->off_since_ms = off_since_ms;
    spin_unlock_irqrestore(&lock, flags);
    if (netaccess_is_off())
        r->flags |= NET_REPORT_OFF;
    /* Version 2 (K417): the guard's counters, read the same way as
     * NET_GUARD_STATUS reads them (one consistent snapshot under the
     * guard's own lock). */
    struct net_guard_status guard;
    fwguard_get_status(&guard);
    r->guard_blocked_now = guard.blocked_now;
    r->guard_tracked = guard.tracked;
    r->guard_blocks_started = guard.blocks_started;
    r->guard_scans = guard.scans;
    r->guard_floods = guard.floods;
    r->guard_dropped_blocked = guard.dropped_blocked;
    r->guard_dropped_limited = guard.dropped_limited;
    r->guard_untracked = guard.untracked;
    r->uptime_ms = timer_uptime_ms();
    return 0;
}

int netaccess_report(struct net_report *r, size_t size)
{
    if (size < NET_REPORT_SIZE_V1)
        return -EINVAL;
    int err = build_report(r);
    if (err < 0)
        return err;
    /* What the caller's struct holds: a version 1 program (560 bytes)
     * gets version 1 and never a byte past its struct; anything shorter
     * than all of version 2 is told version 1 too, so `version` never
     * promises a field that was cut off. */
    if (size >= sizeof *r) {
        r->size = (uint32_t)sizeof *r;
    } else {
        r->size = (uint32_t)size;
        r->version = 1;
    }
    return 0;
}

/* ----------------------------------------------------------- the calls -- */

/* NET_APP_CAP: the app's name from the program (a1, a2 bytes, no '\0'
 * needed). 0, -EINVAL, -EFAULT. */
static int read_app_name(uint64_t address, uint64_t length, char *out, size_t size)
{
    if (length == 0 || length >= size)
        return -EINVAL;
    if (copy_from_user(out, (const void *)address, (size_t)length) < 0)
        return -EFAULT;
    out[length] = '\0';
    if (strlen(out) != length)
        return -EINVAL;                         /* a '\0' inside the name */
    return 0;
}

int64_t netaccess_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3)
{
    switch (op) {
    case NET_APP_USAGE: {
        /* Which apps an account runs, and how much they talk: root and the
         * person logged in, as the Wi-Fi network's name (NET_REPORT). */
        if (!may_see_ssid())
            return -EPERM;
        uint64_t max = a2 > NETLOG_APPS + 2 ? NETLOG_APPS + 2 : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_app_usage)))
            return -EFAULT;
        struct net_app_usage *list = max > 0 ? kcalloc(max, sizeof *list) : NULL;
        if (max > 0 && list == NULL)
            return -ENOMEM;
        size_t total = netlog_app_usage(list, max);
        int64_t result = (int64_t)total;
        size_t written = total < max ? total : (size_t)max;
        if (written > 0 && copy_to_user((void *)a1, list, written * sizeof *list) < 0)
            result = -EFAULT;
        kfree(list);
        return result;
    }
    case NET_APP_CAP: {
        struct cred me = cred_current();
        if (!cred_is_root(&me))
            return -EPERM;
        char app[NET_APP_NAME_MAX];
        int err = read_app_name(a1, a2, app, sizeof app);
        if (err == 0)
            err = firewall_app_cap(app, a3);     /* kept in firewall.conf (K412) */
        if (err < 0)
            return err;
        /* Who changed what, for the person and an agent alike (FR-12). */
        struct process *p = process_current();
        if (a3 != 0)
            security_event(SECURITY_EVENT_NETWORK_CAPPED, me.uid, p ? process_pid(p) : 0,
                           p ? p->name : "kernel", "capped app %s at %lu bytes an hour",
                           app, (unsigned long)a3);
        else
            security_event(SECURITY_EVENT_NETWORK_CAPPED, me.uid, p ? process_pid(p) : 0,
                           p ? p->name : "kernel", "took away app %s's network cap", app);
        return 0;
    }
    case NET_REPORT: {
        if (a2 < NET_REPORT_SIZE_V1)
            return -EINVAL;
        size_t size = a2 < sizeof(struct net_report) ? (size_t)a2 : sizeof(struct net_report);
        if (!user_range_ok(a1, size))
            return -EFAULT;
        struct net_report *r = kmalloc(sizeof *r);
        if (r == NULL)
            return -ENOMEM;
        int64_t result = netaccess_report(r, size);
        if (result == 0 && copy_to_user((void *)a1, r, size) < 0)
            result = -EFAULT;
        kfree(r);
        return result;
    }
    case NET_OFF:
        if (a1 > 1)
            return -EINVAL;
        return netaccess_set_off(a1 == 1);
    case NET_CONN_LOG:
    case NET_CONN_LOG2: {
        /* Version 1: one record a socket, so the ring and the socket table
         * bound it. Version 2: a socket can be NET_CONN_PEERS_MAX + 1
         * records - written up to NET_CONN_LOG2_WRITE_MAX (K409). */
        int version = op == NET_CONN_LOG2 ? 2 : 1;
        size_t size = version == 2 ? sizeof(struct net_conn_record_v2)
                                   : sizeof(struct net_conn_record);
        uint64_t limit = version == 2 ? NET_CONN_LOG2_WRITE_MAX : NET_CONN_LOG_MAX + SOCKETS_MAX;
        uint64_t max = a2 > limit ? limit : a2;
        if (max > 0 && !user_range_ok(a1, max * size))
            return -EFAULT;
        void *list = max > 0 ? kcalloc(max, size) : NULL;
        if (max > 0 && list == NULL)
            return -ENOMEM;
        long total = netlog_collect(list, max, version);
        int64_t result = total;
        size_t written = total < 0 ? 0 : (uint64_t)total < max ? (size_t)total : (size_t)max;
        if (written > 0 && copy_to_user((void *)a1, list, written * size) < 0)
            result = -EFAULT;
        kfree(list);
        return result;
    }
    default:
        return -EINVAL;
    }
}
