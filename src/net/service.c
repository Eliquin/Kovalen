/*
 * service.c - the kernel's end of the channel to netk, the network
 * service (abi/netservice.h, docs/SERVICES.md section 12).
 *
 * WHAT IS KEPT HERE
 *   - who the service is: one process, started with SPAWN_NET_SERVICE,
 *     that asked NET_SVC_ATTACH and is still alive;
 *   - which adapters changed since netk last heard (a bit each): their
 *     state is read when netk asks, so a change is never lost and never
 *     reported stale - a queue of states could fill up, a bit can't;
 *   - the Wi-Fi handshake: its number, its state (the PMK, the two
 *     addresses, the RSN elements; once the keys are in, the KCK, KEK and
 *     replay counter too, for a netk that restarts) and whether netk has
 *     heard of it;
 *   - a queue of frames for netk: DHCP messages and EAPOL frames, copied
 *     in. DHCP may fill at most DHCP_SLOTS_MAX of it, so EAPOL always has
 *     room (K1071, audit 11: any machine on the network may broadcast
 *     DHCP answers, and a flood of them pushed the handshake's frames out
 *     of a shared queue). Full: the oldest DHCP message goes (the oldest
 *     frame if there is none), counted in `dropped` - as if the network
 *     had lost it, which both protocols survive.
 *
 * WHAT NETK SENDS is checked as anything from a program is: the adapter
 * exists, DHCP goes only from port 68 to 67 and only to the broadcast
 * address, an address must make sense, EAPOL only to the access point of
 * the current handshake, keys only for it.
 */
#include "net/service.h"
#include "net/net.h"
#include "net/netaccess.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "mm/kheap.h"
#include "abi/syscall.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"

#define FRAME_SLOTS 16
#define DHCP_SLOTS_MAX (FRAME_SLOTS - 4)        /* 4 kept for EAPOL (K1071) */

struct frame_slot {
    uint32_t type;                      /* NET_SVC_EVENT_DHCP or _EAPOL       */
    uint32_t adapter, handshake;
    uint32_t length;
    uint8_t  data[NET_SVC_FRAME_MAX];
};

static struct spinlock lock = SPINLOCK_INIT("netsvc");
static struct wait_queue events = WAIT_QUEUE_INIT(events, "netsvc");

/* --- under `lock` --- */
static struct process *attached;
static uint32_t adapters_dirty;         /* bit i: adapter i changed           */
static struct {
    uint32_t number;                    /* 0: never was one                   */
    uint32_t adapter;
    bool     active, dirty;
    struct net_svc_handshake state;
} handshake;
static uint32_t next_handshake = 1;
static struct frame_slot frames[FRAME_SLOTS];
static size_t frames_head, frames_count;
static uint64_t dropped;

static uint32_t all_adapters(void)
{
    size_t n = netdev_count();
    return n >= 32 ? ~0u : (1u << n) - 1;
}

bool net_service_attached(void)
{
    return __atomic_load_n(&attached, __ATOMIC_ACQUIRE) != NULL;
}

/* Moves on whenever a service attaches or ends (under the lock). */
static uint32_t generation;

uint32_t net_service_generation(void)
{
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

static bool is_service(struct process *p)
{
    return p != NULL && __atomic_load_n(&attached, __ATOMIC_ACQUIRE) == p;
}

void net_service_adapters_changed(void)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    adapters_dirty |= all_adapters();
    if (attached != NULL)
        wait_queue_wake_all(&events);
    spin_unlock_irqrestore(&lock, flags);
}

/* Take the queued frame `at` (counted from the oldest) out, wiped; the
 * later ones move up (lock held). */
static void frame_remove(size_t at)
{
    struct frame_slot *gone = &frames[(frames_head + at) % FRAME_SLOTS];
    secure_zero(gone->data, gone->length);
    for (size_t i = at; i + 1 < frames_count; i++)
        frames[(frames_head + i) % FRAME_SLOTS] = frames[(frames_head + i + 1) % FRAME_SLOTS];
    frames_count--;
}

/* Queue a frame (lock held). DHCP never takes EAPOL's last slots: a DHCP
 * message over its share replaces the oldest DHCP message, and a full
 * queue gives up its oldest DHCP message first. */
static void queue_frame(uint32_t type, uint32_t adapter, uint32_t number,
                        const uint8_t *data, size_t size)
{
    size_t dhcp = 0, oldest_dhcp = FRAME_SLOTS;
    for (size_t i = 0; i < frames_count; i++)
        if (frames[(frames_head + i) % FRAME_SLOTS].type == NET_SVC_EVENT_DHCP) {
            if (dhcp++ == 0)
                oldest_dhcp = i;
        }
    if ((type == NET_SVC_EVENT_DHCP && dhcp >= DHCP_SLOTS_MAX) || frames_count == FRAME_SLOTS) {
        frame_remove(oldest_dhcp < frames_count ? oldest_dhcp : 0);
        dropped++;
    }
    struct frame_slot *f = &frames[(frames_head + frames_count) % FRAME_SLOTS];
    f->type = type;
    f->adapter = adapter;
    f->handshake = number;
    f->length = (uint32_t)size;
    memcpy(f->data, data, size);
    frames_count++;
    wait_queue_wake_all(&events);
}

/* Forget the queued frames (lock held): of one kind for one handshake,
 * or (number 0) every EAPOL frame. Keys never sit in the queue, but
 * frames of an old handshake are of no use to anyone. */
static void drop_eapol(uint32_t number)
{
    size_t kept = 0;
    for (size_t i = 0; i < frames_count; i++) {
        struct frame_slot *f = &frames[(frames_head + i) % FRAME_SLOTS];
        if (f->type == NET_SVC_EVENT_EAPOL && (number == 0 || f->handshake == number)) {
            secure_zero(f->data, f->length);
            continue;
        }
        if (kept != i)
            frames[(frames_head + kept) % FRAME_SLOTS] = *f;
        kept++;
    }
    frames_count = kept;
}

void net_service_dhcp_received(uint32_t index, const uint8_t *message, size_t size)
{
    if (size > NET_SVC_FRAME_MAX)
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    if (attached != NULL)
        queue_frame(NET_SVC_EVENT_DHCP, index, 0, message, size);
    spin_unlock_irqrestore(&lock, flags);
}

uint32_t net_service_handshake_begin(uint32_t adapter, const struct net_svc_handshake *state)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    if (handshake.active)
        drop_eapol(handshake.number);
    uint32_t number = next_handshake++;
    if (next_handshake == 0)
        next_handshake = 1;
    handshake.number = number;
    handshake.adapter = adapter;
    handshake.active = true;
    handshake.dirty = true;
    handshake.state = *state;
    handshake.state.flags = NET_SVC_HANDSHAKE_ACTIVE;
    if (attached != NULL)
        wait_queue_wake_all(&events);
    spin_unlock_irqrestore(&lock, flags);
    return number;
}

void net_service_handshake_update(uint32_t number, const struct net_svc_handshake *state)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    if (handshake.active && handshake.number == number) {
        handshake.state = *state;
        handshake.state.flags = NET_SVC_HANDSHAKE_ACTIVE | NET_SVC_HANDSHAKE_RESUMED;
    }
    spin_unlock_irqrestore(&lock, flags);
}

void net_service_eapol_received(uint32_t number, const uint8_t *frame, size_t size)
{
    if (size > NET_SVC_EAPOL_MAX)
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    if (attached != NULL && handshake.active && handshake.number == number)
        queue_frame(NET_SVC_EVENT_EAPOL, handshake.adapter, number, frame, size);
    spin_unlock_irqrestore(&lock, flags);
}

void net_service_handshake_end(uint32_t number)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    if (handshake.active && handshake.number == number) {
        handshake.active = false;
        handshake.dirty = true;
        secure_zero(&handshake.state, sizeof handshake.state);
        drop_eapol(number);
        if (attached != NULL)
            wait_queue_wake_all(&events);
    }
    spin_unlock_irqrestore(&lock, flags);
}

void net_service_process_ended(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    if (attached == p) {
        __atomic_store_n(&attached, NULL, __ATOMIC_RELEASE);
        __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
        /* Nobody to hand frames to; the next netk hears the state anew. */
        for (size_t i = 0; i < frames_count; i++) {
            struct frame_slot *f = &frames[(frames_head + i) % FRAME_SLOTS];
            secure_zero(f->data, f->length);
        }
        frames_count = 0;
        wait_queue_wake_all(&events);
        klog_warn("Network: the network service (pid %ld) ended: no new addresses or Wi-Fi "
                  "handshakes until it is back", p->pid);
    }
    spin_unlock_irqrestore(&lock, flags);
}

struct process *net_service_process(void)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    struct process *p = attached;
    if (p != NULL)
        process_get(p);
    spin_unlock_irqrestore(&lock, flags);
    return p;
}

static struct process *test_started;    /* by net_service_test_begin, held */

int net_service_test_begin(void)
{
    if (net_service_attached())
        return 0;
    if (test_started != NULL)
        net_service_test_end();         /* one that died: collect it */
    const char *argv[] = { "netk" };
    struct process *p;
    int err = process_spawn_flags("netk", argv, 1, NULL, "/", SPAWN_NET_SERVICE | SPAWN_NEW_GROUP,
                                  &p);
    if (err < 0)
        return err;
    test_started = p;
    uint64_t end = timer_uptime_ms() + 3000;
    while (!net_service_attached() && !process_has_ended(p) && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    return net_service_attached() ? 0 : -ETIMEDOUT;
}

void net_service_test_end(void)
{
    struct process *p = test_started;
    if (p == NULL)
        return;
    test_started = NULL;
    process_kill(p);
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

/* ------------------------------------------------------- the operations -- */

static int64_t attach(struct process *me)
{
    if (!me->net_service)
        return -EPERM;
    uint64_t flags = spin_lock_irqsave(&lock);
    int64_t result = 0;
    if (attached == me) {
        result = 0;
    } else if (attached != NULL) {
        result = -EBUSY;
    } else {
        __atomic_store_n(&attached, me, __ATOMIC_RELEASE);
        __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
        adapters_dirty = all_adapters();
        handshake.dirty = handshake.number != 0;
        frames_count = 0;
        dropped = 0;
    }
    spin_unlock_irqrestore(&lock, flags);
    if (result == 0)
        klog_info("Network: %s (pid %ld) is the network service", me->name, me->pid);
    return result;
}

/* Adapter `index`'s state as netk sees it (takes the net lock). */
static void adapter_state(uint32_t index, struct net_svc_adapter *out)
{
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&net_lock);
    struct netdev *dev = netdev_at(index);
    if (dev != NULL) {
        memcpy(out->mac, dev->mac, sizeof out->mac);
        /* The network-off switch (netaccess.h): no link as far as netk is
         * concerned, so it stops DHCP and asks again when it is on. */
        out->flags = (dev->link_up && !netaccess_is_off() ? NET_SVC_ADAPTER_LINK : 0) |
                     (dev->wireless ? NET_SVC_ADAPTER_WIRELESS : 0) |
                     (dev->ip.from_dhcp ? NET_SVC_ADAPTER_FROM_DHCP : 0);
        out->address = dev->ip.address;
        out->netmask = dev->ip.netmask;
        out->gateway = dev->ip.gateway;
        uint64_t now = timer_uptime_ms();
        if (dev->ip.address == 0)
            out->lease_left_s = 0;
        else if (dev->ip.lease_end_ms == 0)
            out->lease_left_s = 0xFFFFFFFFu;
        else
            out->lease_left_s = dev->ip.lease_end_ms > now
                                    ? (uint32_t)((dev->ip.lease_end_ms - now) / 1000) : 0;
    }
    spin_unlock_irqrestore(&net_lock, flags);
}

/* The next event, if there is one (lock NOT held; takes it). */
static bool next_event(struct net_svc_event *e)
{
    memset(e, 0, sizeof *e);
    uint64_t flags = spin_lock_irqsave(&lock);
    e->dropped = dropped;
    if (adapters_dirty != 0) {
        uint32_t index = (uint32_t)__builtin_ctz(adapters_dirty);
        adapters_dirty &= ~(1u << index);
        dropped = 0;
        spin_unlock_irqrestore(&lock, flags);
        e->type = NET_SVC_EVENT_ADAPTER;
        e->adapter = index;
        adapter_state(index, &e->u.adapter_state);
        return true;
    }
    if (handshake.dirty) {
        handshake.dirty = false;
        e->type = NET_SVC_EVENT_HANDSHAKE;
        e->adapter = handshake.adapter;
        e->handshake = handshake.number;
        if (handshake.active)
            e->u.handshake_state = handshake.state;
        else
            e->u.handshake_state.flags = 0;
        dropped = 0;
        spin_unlock_irqrestore(&lock, flags);
        return true;
    }
    if (frames_count > 0) {
        struct frame_slot *f = &frames[frames_head];
        e->type = f->type;
        e->adapter = f->adapter;
        e->handshake = f->handshake;
        e->length = f->length;
        memcpy(e->u.frame, f->data, f->length);
        secure_zero(f->data, f->length);
        frames_head = (frames_head + 1) % FRAME_SLOTS;
        frames_count--;
        dropped = 0;
        spin_unlock_irqrestore(&lock, flags);
        return true;
    }
    spin_unlock_irqrestore(&lock, flags);
    return false;
}

static int64_t wait_event(struct process *me, uint64_t user_out, uint64_t timeout_ms)
{
    if (!user_range_ok(user_out, sizeof(struct net_svc_event)))
        return -EFAULT;
    struct net_svc_event *e = kmalloc(sizeof *e);
    if (e == NULL)
        return -ENOMEM;
    uint64_t deadline = timeout_ms == TIMEOUT_FOREVER ? WAIT_FOREVER
                                                       : timer_deadline_ms(timeout_ms);
    int64_t result;
    for (;;) {
        if (!is_service(me)) {
            result = -EPERM;
            break;
        }
        if (next_event(e)) {
            result = 1;
            break;
        }
        uint64_t flags = spin_lock_irqsave(&lock);
        int waited = 0;
        if (adapters_dirty == 0 && !handshake.dirty && frames_count == 0 && attached == me) {
            if (deadline != WAIT_FOREVER && timer_ticks() >= deadline)
                waited = -ETIMEDOUT;
            else
                waited = wait_queue_wait_interruptible(&events, &lock, deadline);
        }
        spin_unlock_irqrestore(&lock, flags);
        if (waited == -EINTR) {
            result = -EINTR;
            break;
        }
        if (waited == -ETIMEDOUT) {
            result = 0;
            break;
        }
    }
    if (result == 1 && copy_to_user((void *)user_out, e, sizeof *e) < 0)
        result = -EFAULT;               /* (only an unmapped page: the event is lost,
                                         * as a frame on the air can be) */
    secure_zero(e, sizeof *e);
    kfree(e);
    return result;
}

static int64_t dhcp_send(uint64_t index, uint64_t user_message, uint64_t size, uint64_t from)
{
    if (size < NET_SVC_DHCP_MIN || size > NET_SVC_DHCP_MAX || from > 0xFFFFFFFFu)
        return -EINVAL;
    uint8_t *m = kmalloc(NET_SVC_DHCP_MAX);
    if (m == NULL)
        return -ENOMEM;
    if (copy_from_user(m, (const void *)user_message, size) < 0) {
        kfree(m);
        return -EFAULT;
    }
    int64_t result;
    uint64_t flags = spin_lock_irqsave(&net_lock);
    struct netdev *dev = index < NET_ADAPTERS_MAX ? netdev_at(index) : NULL;
    if (dev == NULL)
        result = -ENODEV;
    else if (!dev->link_up)
        result = -ENETDOWN;
    else if (from != 0 && from != dev->ip.address)
        result = -EINVAL;               /* only nobody (0.0.0.0) or itself */
    else
        result = net_send_udp(dev, (uint32_t)from, IPV4_BROADCAST, 68, 67, m, size);
    spin_unlock_irqrestore(&net_lock, flags);
    kfree(m);
    return result < 0 ? result : 0;
}

static int64_t set_address(uint64_t user_in)
{
    struct net_svc_address a;
    if (copy_from_user(&a, (const void *)user_in, sizeof a) < 0)
        return -EFAULT;
    if (a.adapter >= NET_ADAPTERS_MAX)
        return -ENODEV;
    struct netdev_ipv4 ip;
    if (!net_service_check_address(&a, timer_uptime_ms(), &ip))
        return -EINVAL;
    int64_t result = 0;
    uint64_t flags = spin_lock_irqsave(&net_lock);
    struct netdev *dev = netdev_at(a.adapter);
    if (dev == NULL)
        result = -ENODEV;
    else if (a.address != 0 && (!dev->link_up || netaccess_is_off()))
        result = -ENETDOWN;
    else if (a.address == 0 && !dev->ip.from_dhcp)
        result = 0;                     /* not netk's to release              */
    else
        net_set_address(dev, a.address != 0 ? &ip : NULL);
    spin_unlock_irqrestore(&net_lock, flags);
    return result;
}

static int64_t eapol_send(uint64_t number, uint64_t user_frame, uint64_t size)
{
    if (size == 0 || size > NET_SVC_EAPOL_MAX || number > 0xFFFFFFFFu)
        return -EINVAL;
    uint8_t frame[NET_SVC_EAPOL_MAX];
    if (copy_from_user(frame, (const void *)user_frame, size) < 0)
        return -EFAULT;
    return wifi_service_eapol_send((uint32_t)number, frame, size);
}

static int64_t install_keys(uint64_t user_in)
{
    struct net_svc_keys k;
    if (copy_from_user(&k, (const void *)user_in, sizeof k) < 0)
        return -EFAULT;
    int64_t result;
    if (k.what == 0 || (k.what & ~(NET_SVC_KEYS_PAIRWISE | NET_SVC_KEYS_GROUP)) != 0 ||
        ((k.what & NET_SVC_KEYS_GROUP) && (k.gtk_id > 3 || k.gtk_len != NET_SVC_KEY_LEN)))
        result = -EINVAL;
    else
        result = wifi_service_keys(&k);
    secure_zero(&k, sizeof k);
    return result;
}

static int64_t handshake_failed(uint64_t number, uint64_t reason, uint64_t user_message)
{
    if (number > 0xFFFFFFFFu ||
        (reason != NET_WIFI_FAIL_PASSWORD && reason != NET_WIFI_FAIL_AUTH))
        return -EINVAL;
    char message[NET_SVC_MESSAGE_MAX];
    if (copy_from_user(message, (const void *)user_message, sizeof message) < 0) {
        /* A shorter string near the end of a page: byte by byte. */
        size_t i = 0;
        for (; i < sizeof message; i++) {
            if (copy_from_user(&message[i], (const char *)user_message + i, 1) < 0)
                return -EFAULT;
            if (message[i] == '\0')
                break;
        }
        if (i == sizeof message)
            return -EINVAL;
    }
    if (strnlen(message, sizeof message) == sizeof message)
        return -EINVAL;
    for (size_t i = 0; message[i] != '\0'; i++)
        if ((unsigned char)message[i] < 0x20 || message[i] == 0x7F)
            message[i] = '?';           /* one line in the log and the flyout */
    return wifi_service_failed((uint32_t)number, (uint32_t)reason, message);
}

int64_t net_service_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    struct process *me = process_current();
    if (me == NULL)
        return -EPERM;
    if (op == NET_SVC_ATTACH)
        return attach(me);
    if (!is_service(me))
        return -EPERM;
    switch (op) {
    case NET_SVC_WAIT:             return wait_event(me, a1, a2);
    case NET_SVC_DHCP_SEND:        return dhcp_send(a1, a2, a3, a4);
    case NET_SVC_ADDRESS:          return set_address(a1);
    case NET_SVC_EAPOL_SEND:       return eapol_send(a1, a2, a3);
    case NET_SVC_KEYS:             return install_keys(a1);
    case NET_SVC_HANDSHAKE_FAILED: return handshake_failed(a1, a2, a3);
    default:                       return -EINVAL;
    }
}

/* ------------------------------------------------------ for the tests -- */

int net_service_test_queue(uint32_t type, uint32_t number, uint8_t mark)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    int result = -EBUSY;
    if (attached == NULL) {             /* never beside a real netk's frames */
        queue_frame(type, 0, number, &mark, 1);
        result = 0;
    }
    spin_unlock_irqrestore(&lock, flags);
    return result;
}

size_t net_service_test_queued(uint32_t *types, uint8_t *marks, size_t capacity,
                               uint64_t *dropped_out)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    size_t n = 0;
    if (attached == NULL) {
        for (; n < frames_count && n < capacity; n++) {
            const struct frame_slot *f = &frames[(frames_head + n) % FRAME_SLOTS];
            types[n] = f->type;
            marks[n] = f->length > 0 ? f->data[0] : 0;
        }
        *dropped_out = dropped;
        while (frames_count > 0)
            frame_remove(0);
        frames_head = 0;
        dropped = 0;
    }
    spin_unlock_irqrestore(&lock, flags);
    return n;
}
