/*
 * shim.c - the kernel around the network stack, for the host fuzzers
 * (tools/fuzz/net). The stack's own files (the .c files in src/net, src/lib/dns.c,
 * src/net/wifi/{bss,eapol,wpa_crypto}.c) are compiled unchanged; what
 * they call outside the network code is here, as small as it can be:
 *
 *   memory      malloc/free (ASan watches every byte)
 *   time        a pretend clock the harness moves (fuzz_now_ms)
 *   randomness  a fixed sequence, so every run of an input is the same
 *   threads     none: waits return at once, wake-ups do nothing
 *   objects     reference counts as the kernel keeps them
 *   one adapter "eth0", 10.0.2.15/24, gateway 10.0.2.2; what it sends is
 *               counted and dropped
 *   files       none (the firewall's store just isn't there)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "fuzz_net.h"
#include "net/net.h"
#include "net/inet.h"
#include "drivers/net/netdev.h"
#include "net/netaccess.h"
#include "net/netlog.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/random.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/uaccess.h"
#include "proc/accounts.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/poll.h"
#include "fs/vfs.h"
#include "session/homes.h"
#include "net/wifi/wifi.h"
#include "net/service.h"
#include "net/wifi/wifi_log.h"
#include "net/firewall.h"
#include "security/security.h"
#include "security/agents.h"
#include "lib/format.h"
#include "abi/net.h"

uint64_t fuzz_now_ms = 1000;
uint64_t fuzz_frames_sent;

/* --------------------------------------------------------------- memory -- */

void *kmalloc(size_t size) { return malloc(size ? size : 1); }
void *kzalloc(size_t size) { return calloc(1, size ? size : 1); }
void *kcalloc(size_t count, size_t size) { return calloc(count ? count : 1, size ? size : 1); }
void kfree(void *p) { free(p); }

/* ----------------------------------------------------------------- time -- */

uint64_t timer_uptime_ms(void) { return fuzz_now_ms; }
uint64_t timer_ticks(void) { return fuzz_now_ms; }
uint64_t timer_deadline_ms(uint64_t ms) { return fuzz_now_ms + ms; }

/* ----------------------------------------------------------- randomness -- */

static uint64_t random_state = 0x9E3779B97F4A7C15ull;

void fuzz_random_reset(void) { random_state = 0x9E3779B97F4A7C15ull; }

void random_bytes(void *out, size_t size)
{
    uint8_t *p = out;
    for (size_t i = 0; i < size; i++) {
        random_state ^= random_state << 13;
        random_state ^= random_state >> 7;
        random_state ^= random_state << 17;
        p[i] = (uint8_t)random_state;
    }
}

/* The kernel's version waits (up to timeout_ms) for the generator to be
 * seeded; this one always is. Deterministic, as random_bytes: a crash
 * must replay from its input. 0 = filled. */
int random_bytes_secure(void *out, size_t size, uint64_t timeout_ms)
{
    (void)timeout_ms;
    random_bytes(out, size);
    return 0;
}

/* Always seeded here (see random_bytes_secure). */
bool random_ready(void) { return true; }

/* ------------------------------------------------------------------ log -- */

void klog(enum klog_level level, const char *format, ...)
{
    (void)level;
    (void)format;
}

void kprintf(const char *format, ...) { (void)format; }

size_t ksnprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buffer, size, format, args);
    va_end(args);
    return n < 0 ? 0 : (size_t)n;
}

size_t kvsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    int n = vsnprintf(buffer, size, format, args);
    return n < 0 ? 0 : (size_t)n;
}

/* The security log (the firewall's audit records): formatted, then
 * dropped - so a bad format or argument is still found by the sanitizers. */
void security_event(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                    const char *format, ...)
{
    (void)kind;
    (void)uid;
    (void)pid;
    (void)subject;
    char detail[96];
    va_list args;
    va_start(args, format);
    vsnprintf(detail, sizeof detail, format, args);
    va_end(args);
}

size_t klog_history_text(char *out, size_t size)
{
    if (size)
        out[0] = '\0';
    return 0;
}

void panic(const char *format, ...)
{
    fprintf(stderr, "fuzz: kernel panic: %s\n", format);
    abort();
}

/* ------------------------------------------------------- threads, waits -- */

struct thread *thread_create(const char *name, thread_entry_t entry, void *argument)
{
    (void)name; (void)entry; (void)argument;
    return NULL;                        /* the callers cope (no inet thread) */
}
void thread_detach(struct thread *t) { (void)t; }
void thread_sleep_ms(uint64_t ms) { fuzz_now_ms += ms; }

void wait_queue_init(struct wait_queue *q, const char *name) { (void)q; (void)name; }
size_t wait_queue_wake_all(struct wait_queue *q) { (void)q; return 0; }
int wait_queue_wait(struct wait_queue *q, struct spinlock *lock, uint64_t deadline)
{
    (void)q; (void)lock; (void)deadline;
    return -ETIMEDOUT;
}
int wait_queue_wait_interruptible(struct wait_queue *q, struct spinlock *lock, uint64_t deadline)
{
    (void)q; (void)lock;
    if (deadline != WAIT_FOREVER && fuzz_now_ms < deadline)
        fuzz_now_ms = deadline;         /* time passes while "asleep" */
    return -ETIMEDOUT;
}
void poll_notify(const void *key) { (void)key; }

/* -------------------------------------------------------------- objects -- */

void kobject_init(struct kobject *o, enum kobject_type type, const struct kobject_ops *ops)
{
    memset(o, 0, sizeof *o);
    o->type = type;
    o->ops = ops;
    o->references = 1;
}

void kobject_get(struct kobject *o) { o->references++; }

void kobject_put(struct kobject *o)
{
    if (o->references == 0) {
        fprintf(stderr, "fuzz: kobject_put on an object with no references\n");
        abort();
    }
    if (--o->references == 0 && o->ops && o->ops->destroy)
        o->ops->destroy(o);
}

int handle_get(struct handle_table *t, int h, uint32_t type, uint32_t rights,
               struct kobject **out, uint32_t *rights_out)
{
    (void)t; (void)h; (void)type; (void)rights; (void)out; (void)rights_out;
    return -EBADF;
}

int handle_install(struct handle_table *t, struct kobject *o, uint32_t rights)
{
    (void)t; (void)o; (void)rights;
    return -EMFILE;
}

/* ------------------------------------------------- who, user memory -- */

static struct cred current_cred = { 0, 0, 0 };
struct cred cred_current(void) { return current_cred; }
struct cred cred_set_current(struct cred c) { struct cred old = current_cred; current_cred = c; return old; }
bool cred_can_switch(void) { return true; }
struct cred cred_begin_system_work(void) { return cred_set_current(CRED_ROOT); }
void cred_end_system_work(struct cred saved) { current_cred = saved; }
uint32_t account_session_uid(void) { return 1000; }
struct process *process_current(void) { return NULL; }
bool session_is_login_screen(int64_t pid) { (void)pid; return false; }
int64_t process_pid(const struct process *p) { (void)p; return 0; }
void process_count_io(unsigned kind, int64_t bytes) { (void)kind; (void)bytes; }

bool user_range_ok(uintptr_t address, size_t size) { (void)address; (void)size; return true; }
int copy_from_user(void *to, const void *from, size_t size) { memcpy(to, from, size); return 0; }
int copy_to_user(void *to, const void *from, size_t size) { memcpy(to, from, size); return 0; }
int user_fault_in_writable(void *to, size_t size) { (void)to; (void)size; return 0; }

/* ---------------------------------------------------------------- files -- */

int vfs_stat(const char *path, struct file_info *out) { (void)path; (void)out; return -ENOENT; }
int vfs_mkdir(const char *path) { (void)path; return -ENOENT; }
int vfs_unlink(const char *path) { (void)path; return -ENOENT; }
int vfs_rename(const char *a, const char *b) { (void)a; (void)b; return -ENOENT; }
int vfs_chmod(const char *path, uint32_t mode) { (void)path; (void)mode; return -ENOENT; }
int vfs_sync_all(void) { return 0; }
int vfs_save_atomic(const char *path, const void *data, size_t size, uint32_t mode)
{ (void)path; (void)data; (void)size; (void)mode; return -EIO; }
int vfs_open(const char *path, unsigned flags, struct vfs_file **out)
{
    (void)path; (void)flags; (void)out;
    return -ENOENT;
}
void vfs_close(struct vfs_file *f) { (void)f; }
long vfs_write(struct vfs_file *f, const void *b, size_t n) { (void)f; (void)b; (void)n; return -EIO; }
int vfs_read_whole(const char *path, size_t max, void **data, size_t *size)
{
    (void)path; (void)max; (void)data; (void)size;
    return -ENOENT;
}
struct filesystem *vfs_mounted_at(const char *path) { (void)path; return NULL; }
bool homes_where(char *out, size_t size) { if (size) out[0] = '\0'; return false; }
/* The firewall's thread is never started here: nobody is told of mounts. */
int block_add_change_hook(void (*hook)(void)) { (void)hook; return 0; }

/* ------------------------------------------------------- the adapter -- */

static struct netdev eth0;
static bool eth0_ready;
static netdev_receiver_t receiver;
static netdev_tick_t ticker;

struct netdev *fuzz_eth0(void)
{
    if (!eth0_ready) {
        memset(&eth0, 0, sizeof eth0);
        static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
        memcpy(eth0.mac, mac, 6);
        strcpy(eth0.ifname, "eth0");
        eth0.link_up = true;
        eth0.index = 0;
        eth0_ready = true;
    }
    return &eth0;
}

void netdev_set_receiver(netdev_receiver_t r, netdev_tick_t tick) { receiver = r; ticker = tick; }
/* The stack's deadlines: the fuzzer runs the timers itself (fuzz_tick). */
void netdev_stack_timer(uint64_t when_ms) { (void)when_ms; }
bool netdev_offline(void) { return false; }
/* The network permission, the switch and the connection log (G7,
 * netaccess.c, netlog.c): the fuzzer is the kernel itself - allowed,
 * on, nothing logged. */
int netaccess_check(const char *what) { (void)what; return 0; }
bool netaccess_is_off(void) { return false; }
/* The switch's saved state (K409): the fuzzer has no store - nothing to
 * read, never anything waiting to be written. */
int netaccess_store_load(void) { return 0; }
bool netaccess_store_unsaved(void) { return false; }
int netaccess_store_save(void) { return 0; }
int64_t netaccess_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3)
{ (void)op; (void)a1; (void)a2; (void)a3; return -EINVAL; }
/* Agents (security/agents.c, G8): the fuzzer's threads are no agent, so
 * the firewall's agent path is never taken; these only link. */
uint32_t agent_current(void) { return 0; }
bool agent_name_of(uint32_t agent, char out[AGENT_NAME_MAX]) { (void)agent; out[0] = '\0'; return false; }
bool agent_net_granted(uint32_t agent, uint8_t protocol, uint32_t destination, uint16_t port)
{ (void)agent; (void)protocol; (void)destination; (void)port; return false; }
void agent_net_refused(uint32_t agent, uint8_t protocol, uint32_t destination, uint16_t port,
                       uint32_t rule, const char *why)
{ (void)agent; (void)protocol; (void)destination; (void)port; (void)rule; (void)why; }
/* What comes in to an agent (K889): no agent here, so every peer may. */
bool agent_net_incoming_ok(uint32_t agent, uint8_t adapter, uint8_t protocol, uint32_t peer,
                           uint16_t peer_port, uint16_t local_port)
{ (void)agent; (void)adapter; (void)protocol; (void)peer; (void)peer_port; (void)local_port; return true; }
uint64_t agent_revocations(uint32_t agent) { (void)agent; return 0; }
/* SOCKET_ACCEPT's agent path takes the program's agent_map_lock (K889);
 * the fuzzer runs on one thread and is no agent, so these only link. */
void mutex_lock(struct mutex *m) { (void)m; }
void mutex_unlock(struct mutex *m) { (void)m; }
void agent_net_incoming_refused(uint32_t agent, uint8_t protocol, uint32_t peer,
                                uint16_t peer_port, uint16_t local_port, uint32_t count)
{ (void)agent; (void)protocol; (void)peer; (void)peer_port; (void)local_port; (void)count; }
void agent_net_incoming_refused_for(uint32_t agent, uint8_t protocol, uint32_t peer,
                                    uint16_t peer_port, uint16_t local_port, uint32_t count,
                                    int64_t pid, uint32_t uid)
{ (void)agent; (void)protocol; (void)peer; (void)peer_port; (void)local_port; (void)count;
  (void)pid; (void)uid; }
void netlog_socket_owned(struct sock *s) { (void)s; }
/* Each app's network cap (netlog.c, kept in firewall.conf by firewall.c,
 * K412): the fuzzer has no apps; firewall.c's calls only link. */
int netlog_app_cap(const char *app, uint64_t bytes) { (void)app; (void)bytes; return 0; }
size_t netlog_caps_get(struct netlog_cap *out, size_t max) { (void)out; (void)max; return 0; }
size_t netlog_caps_replace(const struct netlog_cap *caps, size_t count)
{ (void)caps; (void)count; return 0; }
void netlog_socket_gone(struct sock *s) { (void)s; }
void fuzz_receive(const uint8_t *frame, size_t length)
{
    if (receiver && length >= ETH_HEADER && length <= ETH_FRAME_MAX)
        receiver(fuzz_eth0(), frame, length);   /* netdev.c's checks first */
}
void fuzz_tick(void) { if (ticker) (void)ticker(fuzz_now_ms); }

size_t netdev_count(void) { return 1; }
struct netdev *netdev_at(size_t index) { return index == 0 ? fuzz_eth0() : NULL; }
void (*fuzz_on_transmit)(const uint8_t *frame, size_t length);

int netdev_transmit(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    /* Read every byte, so ASan notices a frame built past its buffer. */
    volatile uint8_t sum = 0;
    for (size_t i = 0; i < length; i++)
        sum ^= ((const uint8_t *)frame)[i];
    (void)sum;
    fuzz_frames_sent++;
    if (fuzz_on_transmit)
        fuzz_on_transmit(frame, length);
    return 0;
}

/* ---------------------------------------------------- building frames -- */

const uint8_t fuzz_peer_mac[6] = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 };

size_t fuzz_eth(uint8_t *out, uint16_t type, const uint8_t *payload, size_t length)
{
    if (length > ETH_FRAME_MAX - ETH_HEADER)
        length = ETH_FRAME_MAX - ETH_HEADER;
    memcpy(out, fuzz_eth0()->mac, 6);
    memcpy(out + 6, fuzz_peer_mac, 6);
    put_be16(out + 12, type);
    memcpy(out + ETH_HEADER, payload, length);
    return ETH_HEADER + length;
}

size_t fuzz_ipv4(uint8_t *out, uint32_t source, uint32_t destination, uint8_t protocol,
                 const uint8_t *payload, size_t length, bool fix_checksum)
{
    if (length > ETH_FRAME_MAX - ETH_HEADER - 20)
        length = ETH_FRAME_MAX - ETH_HEADER - 20;
    uint8_t *ip = out + ETH_HEADER;
    memcpy(out, fuzz_eth0()->mac, 6);
    memcpy(out + 6, fuzz_peer_mac, 6);
    put_be16(out + 12, ETHERTYPE_IPV4);
    memset(ip, 0, 20);
    ip[0] = 0x45;
    put_be16(ip + 2, (uint16_t)(20 + length));
    ip[8] = 64;
    ip[9] = protocol;
    put_be32(ip + 12, source);
    put_be32(ip + 16, destination);
    memcpy(ip + 20, payload, length);
    put_be16(ip + 10, net_checksum(ip, 20));
    if (fix_checksum) {
        size_t at = protocol == IP_PROTO_TCP ? 16 : protocol == IP_PROTO_UDP ? 6 : 2;
        if (length >= at + 2) {
            put_be16(ip + 20 + at, 0);
            uint16_t sum = protocol == IP_PROTO_ICMP
                           ? net_checksum(ip + 20, length)
                           : inet_checksum(source, destination, protocol, ip + 20, length);
            if (protocol == IP_PROTO_UDP && sum == 0)
                sum = 0xFFFF;
            put_be16(ip + 20 + at, sum);
        }
    }
    return ETH_HEADER + 20 + length;
}
void netdev_changed(void) {}
uint64_t netdev_generation(void) { return 1; }
size_t netdev_unsupported_count(void) { return 0; }
const char *netdev_unsupported_name(size_t index) { (void)index; return ""; }
bool netdev_wifi_present(void) { return false; }
void netdev_kick(void) {}
void netdev_count_rx_error(struct netdev *dev) { (void)dev; }

/* ------------------------------------------- Wi-Fi, as net.c sees it -- */

bool wifi_present(void) { return false; }
void wifi_get_status(struct net_wifi_status *out) { memset(out, 0, sizeof *out); }
int wifi_scan(void) { return -ENODEV; }
size_t wifi_results(struct net_wifi_bss *out, size_t max) { (void)out; (void)max; return 0; }
int wifi_connect(const uint8_t *ssid, size_t len, const char *pass, bool save)
{
    (void)ssid; (void)len; (void)pass; (void)save;
    return -ENODEV;
}
int wifi_disconnect(void) { return -ENODEV; }
bool wifi_connected_name(uint8_t ssid[NET_WIFI_SSID_MAX], uint8_t *length)
{
    (void)ssid;
    *length = 0;
    return false;                       /* no Wi-Fi here: no pin of one holds */
}
int wifi_forget(const uint8_t *ssid, size_t len) { (void)ssid; (void)len; return -ENOENT; }
size_t wifi_known(struct net_wifi_known *out, size_t max) { (void)out; (void)max; return 0; }
int wifi_known_set(const uint8_t *ssid, size_t len, uint32_t flags)
{
    (void)ssid; (void)len; (void)flags;
    return -ENOENT;
}
int wifi_enable(bool on) { (void)on; return -ENODEV; }
int wifi_set_power_save(bool on) { (void)on; return -ENODEV; }
size_t wifi_log_text(char *out, size_t size) { if (size) out[0] = '\0'; return 0; }

/* ------------------------------------------------- the stack, running -- */

/* Brings the stack up as a booted machine has it: eth0 at 10.0.2.15/24
 * behind 10.0.2.2, whose MAC ARP already knows, and the firewall letting
 * in what the harnesses' sockets listen on (and pings) - so the packets
 * reach the code behind the firewall too. Safe to call again. */
void fuzz_stack_up(void)
{
    static bool up;
    if (up)
        return;
    up = true;
    net_init();
    struct netdev *dev = fuzz_eth0();
    struct netdev_ipv4 ip = {
        .address = FUZZ_ME, .netmask = 0xFFFFFF00u, .gateway = FUZZ_PEER, .dns = FUZZ_PEER,
        .dns_servers = { FUZZ_PEER }, .dns_count = 1,
    };
    net_set_address(dev, &ip);
    uint8_t arp[28] = { 0, 1, 8, 0, 6, 4, 0, 2 }, frame[ETH_FRAME_MAX];
    memcpy(arp + 8, fuzz_peer_mac, 6);
    put_be32(arp + 14, FUZZ_PEER);
    memcpy(arp + 18, dev->mac, 6);
    put_be32(arp + 24, FUZZ_ME);
    fuzz_receive(frame, fuzz_eth(frame, ETHERTYPE_ARP, arp, sizeof arp));
    firewall_allow_temporary(NET_FW_PROTO_TCP, FUZZ_TCP_PORT, FUZZ_TCP_PORT);
    firewall_allow_temporary(NET_FW_PROTO_UDP, FUZZ_UDP_PORT, FUZZ_UDP_PORT);
    firewall_set(NET_FW_OPT_PING, true, false);
    /* Pings are answered on a Home network only (G7b): this one is. */
    struct net_fw_network home = { .profile = NET_FW_PROFILE_HOME };
    memcpy(home.gateway_mac, fuzz_peer_mac, 6);
    firewall_test_network(&home);
    firewall_network_set(&home, false);
}

/* ------------------------------------- the network service, as net.c sees it -- */

/* net.c hands each DHCP message to netk (net/service.c on the machine);
 * here, to the harness that wants it (fuzz_dhcp.c gives it to netk's
 * DHCP client, as the kernel would). */
void (*fuzz_on_dhcp)(uint32_t index, const uint8_t *message, size_t size);

void net_service_dhcp_received(uint32_t index, const uint8_t *message, size_t size)
{
    if (fuzz_on_dhcp != NULL)
        fuzz_on_dhcp(index, message, size);
}

int64_t net_service_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    (void)op; (void)a1; (void)a2; (void)a3; (void)a4;
    return -ENOSYS;
}

/* ---- G7b: the scan and flood guard, the per-app byte counters ----------
 * The fuzzers drive the stack's parsers; the guard and the byte counts are
 * tested by their own KTESTs (fwguard_test.c, apps_test.c). Here the guard
 * blocks nothing and every byte may be sent - so every input reaches the
 * code under test, as before G7b. */
#include "net/fwguard.h"
#include "net/netlog.h"

bool fwguard_refuses(uint32_t source) { (void)source; return false; }
bool fwguard_tcp(uint32_t adapter, uint32_t source, uint16_t port, uint8_t flags, bool open)
{
    (void)adapter; (void)source; (void)port; (void)flags; (void)open;
    return false;
}
bool fwguard_udp(uint32_t adapter, uint32_t source, uint32_t destination, uint16_t port,
                 bool open)
{
    (void)adapter; (void)source; (void)destination; (void)port; (void)open;
    return false;
}
size_t fwguard_forget_adapter(uint32_t adapter) { (void)adapter; return 0; }
void fwguard_flush_audit(void) {}
bool fwguard_blocked(uint32_t address, uint64_t *until_ms, uint32_t *reason)
{
    (void)address; (void)until_ms; (void)reason;
    return false;
}
int fwguard_unblock(uint32_t address) { (void)address; return -ENOENT; }
/* K497: no connection is remembered as ended here, so no segment is a
 * straggler - each reaches the stack's code as before. */
void fwguard_tcp_ended(uint32_t local, uint16_t local_port, uint32_t peer, uint16_t peer_port)
{
    (void)local; (void)local_port; (void)peer; (void)peer_port;
}
bool fwguard_tcp_after_end(uint32_t source, uint16_t source_port, uint32_t destination,
                           uint16_t port)
{
    (void)source; (void)source_port; (void)destination; (void)port;
    return false;
}
/* K413: root's settings as a machine starts - on, no allow-list; a
 * change is refused (the fuzzers make none). */
void fwguard_config_get(struct fwguard_config *out)
{
    memset(out, 0, sizeof *out);
    out->on = true;
}
size_t fwguard_config_replace(const struct fwguard_config *config)
{
    (void)config;
    return 0;
}
int fwguard_change(const struct net_guard_change *change, size_t *lifted)
{
    (void)change;
    *lifted = 0;
    return -EINVAL;
}
int64_t fwguard_syscall(uint64_t op, uint64_t a1, uint64_t a2)
{
    (void)op; (void)a1; (void)a2;
    return -EINVAL;
}
void netlog_count_in(struct sock *s, size_t n, uint32_t peer) { (void)s; (void)n; (void)peer; }
void netlog_count_out(struct sock *s, size_t n, uint32_t peer) { (void)s; (void)n; (void)peer; }
int netlog_may_send(struct sock *s, uint32_t address) { (void)s; (void)address; return 0; }
bool netlog_receive_paused(struct sock *s) { (void)s; return false; }  /* (no caps: K411) */
void netlog_udp_datagram(struct sock *s, uint32_t address, uint16_t port, size_t bytes, bool in)
{ (void)s; (void)address; (void)port; (void)bytes; (void)in; }  /* (K409) */

/* An idle wait (K126) is, for the fuzzers, an ordinary one. */
int wait_queue_wait_idle(struct wait_queue *q, struct spinlock *lock, uint64_t deadline)
{
    return wait_queue_wait(q, lock, deadline);
}
