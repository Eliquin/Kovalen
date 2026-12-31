/*
 * netdev.c - the network adapters and the "net" thread. See netdev.h.
 *
 * ONE THREAD FOR ALL RECEIVING
 * Received frames are not handled in the interrupt handler: the network
 * stack takes locks, sends answers (an ARP reply, a ping reply) and keeps
 * timers - too much for a few microseconds with interrupts off. So an
 * adapter's interrupt handler only quietens its card and "kicks" the net
 * thread; the thread then polls every adapter (netdev_ops.poll), which
 * hands the frames to the stack. The same thread looks at the link and
 * runs the stack's timers.
 *
 * The thread doesn't TRUST the interrupts either (as the disk drivers
 * don't), but it doesn't keep a fixed tick for that: see THE NET
 * THREAD'S SLEEP below.
 *
 * ADAPTERS START SIDE BY SIDE (the boot's network stage, G3b): each in a
 * worker of its own, so registering, the list of cards without a driver
 * and the net thread's start are under `adapters_lock` (a mutex: the
 * thread's creation and netk's notice may sleep). Readers of the adapter
 * list need no lock: an adapter is complete before adapter_count counts
 * it (release), and adapters never leave the list (but all at once, at
 * the boot, if there is no net thread to poll them: netdev_start_finish).
 */
#include "drivers/net/netdev.h"
#include "drivers/driver_list.h"
#include "net/service.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define UNSUPPORTED_MAX 4
/* A frame found by a look no interrupt announced: the adapter's
 * interrupts are suspect, and it is polled every NETDEV_POLL_NO_IRQ_MS
 * for this long after the last such frame (THE NET THREAD'S SLEEP). */
#define SUSPECT_MS      10000

static struct netdev *adapters[NET_ADAPTERS_MAX];
static size_t adapter_count;
static uint64_t generation = 1;

static char unsupported[UNSUPPORTED_MAX][NET_NAME_MAX];
static size_t unsupported_count;
static bool wifi_present;              /* atomic: net_get_status reads it under a spinlock */

static bool init_done, thread_started;     /* under adapters_lock */
static struct mutex adapters_lock = MUTEX_INIT(adapters_lock, "net adapters");
static size_t starts_failed;                /* atomic: adapters whose driver failed */

static netdev_receiver_t receiver;
static netdev_tick_t stack_tick;
static bool offline;                    /* the network-off switch (atomic) */

/* The kick: a flag and a wait queue, under one lock (wait.h explains why
 * the flag must be checked and slept on in one step). The stack's next
 * deadline is kept under the same lock, so a deadline set by another
 * thread (netdev_stack_timer) can't fall between the thread's last look
 * and its sleep. */
static struct spinlock kick_lock = SPINLOCK_INIT("net kick");
static struct wait_queue kick_queue = WAIT_QUEUE_INIT(kick_queue, "net kick");
static bool kicked;
static uint64_t stack_due;              /* uptime ms; 0 = at once          */
static uint64_t thread_laps, thread_ticks;  /* netdev_thread_stats (atomic) */

/* ------------------------------------------------------------- adapters -- */

static void start_net_thread(void);

int netdev_claims(const struct pci_device *pci)
{
    if (!netdev_is_adapter(pci))
        return 0;
    if (iwl_claims(pci))
        return 2;
    return e1000_claims(pci) || rtl8168_claims(pci) ? 1 : 0;
}

static bool place_before(const struct netdev_place *a, const struct netdev_place *b)
{
    if (a->bus != b->bus)
        return a->bus < b->bus;
    if (a->slot != b->slot)
        return a->slot < b->slot;
    return a->function < b->function;
}

static bool number_taken(uint32_t n, const uint32_t *taken, size_t taken_count)
{
    for (size_t i = 0; i < taken_count; i++)
        if (taken[i] == n)
            return true;
    return false;
}

uint32_t netdev_pick_number(const struct netdev_place *claimed, size_t count,
                            const struct netdev_place *self, bool wireless,
                            const uint32_t *taken, size_t taken_count)
{
    uint32_t of_kind = 0, place = 0;
    for (size_t i = 0; i < count; i++) {
        if (claimed[i].wireless != wireless)
            continue;
        of_kind++;
        if (self != NULL && place_before(&claimed[i], self))
            place++;
    }
    if (self != NULL && !number_taken(place, taken, taken_count))
        return place;
    uint32_t n = of_kind;
    while (number_taken(n, taken, taken_count))
        n++;
    return n;
}

/* The claimed cards, for number_for (under adapters_lock): every PCI
 * function can be one, so there is room for all. */
static struct netdev_place claimed_cards[PCI_MAX_DEVICES];

/* `dev`'s number (adapters_lock held): its place among the claimed cards,
 * found by its location ("bb:ss.f", as the drivers write it). */
static uint32_t number_for(const struct netdev *dev)
{
    struct netdev_place self = { 0 };
    size_t count = 0;
    bool found = false;
    for (size_t i = 0; i < pci_device_count() && count < PCI_MAX_DEVICES; i++) {
        const struct pci_device *pci = pci_device_at(i);
        int kind = netdev_claims(pci);
        if (kind == 0)
            continue;
        struct netdev_place p = { pci->bus, pci->slot, pci->function, kind == 2 };
        char where[sizeof dev->location];
        ksnprintf(where, sizeof where, "%02x:%02x.%u", pci->bus, pci->slot, pci->function);
        if (!found && p.wireless == dev->wireless && strcmp(where, dev->location) == 0) {
            self = p;
            found = true;
        }
        claimed_cards[count++] = p;
    }
    struct netdev_place *claimed = claimed_cards;
    uint32_t taken[NET_ADAPTERS_MAX];
    size_t taken_count = 0;
    for (size_t i = 0; i < adapter_count; i++)
        if (adapters[i]->wireless == dev->wireless)
            taken[taken_count++] = adapters[i]->number;
    return netdev_pick_number(claimed, count, found ? &self : NULL, dev->wireless, taken,
                              taken_count);
}

int netdev_register(struct netdev *dev)
{
    mutex_lock(&adapters_lock);
    if (adapter_count == NET_ADAPTERS_MAX) {
        mutex_unlock(&adapters_lock);
        return -ENOSPC;
    }
    dev->index = (uint32_t)adapter_count;
    /* Cables are "ethN", radios "wlanN": N by PCI address (netdev.h,
     * NAMES; K447). */
    dev->number = number_for(dev);
    ksnprintf(dev->ifname, sizeof dev->ifname, "%s%u", dev->wireless ? "wlan" : "eth",
              dev->number);
    /* Publish only a complete adapter: readers look at adapter_count. */
    adapters[adapter_count] = dev;
    __atomic_store_n(&adapter_count, adapter_count + 1, __ATOMIC_RELEASE);
    bool later = init_done;
    mutex_unlock(&adapters_lock);
    netdev_changed();
    if (later)
        start_net_thread();                 /* an adapter that came later */
    return 0;
}

size_t netdev_count(void)
{
    return __atomic_load_n(&adapter_count, __ATOMIC_ACQUIRE);
}

struct netdev *netdev_at(size_t index)
{
    return index < netdev_count() ? adapters[index] : NULL;
}

uint64_t netdev_generation(void)
{
    return __atomic_load_n(&generation, __ATOMIC_RELAXED);
}

void netdev_changed(void)
{
    __atomic_fetch_add(&generation, 1, __ATOMIC_RELAXED);
    net_service_adapters_changed();     /* netk hears every adapter again */
}

static void count(uint64_t *counter, uint64_t amount)
{
    __atomic_fetch_add(counter, amount, __ATOMIC_RELAXED);
}

void netdev_set_link(struct netdev *dev, bool up, uint32_t speed_mbps, bool full_duplex)
{
    if (!up) {
        speed_mbps = 0;
        full_duplex = false;
    }
    if (dev->link_known && dev->link_up == up && dev->speed_mbps == speed_mbps &&
        dev->full_duplex == full_duplex)
        return;
    bool first = !dev->link_known;
    bool changed = !first && dev->link_up != up;
    dev->link_up = up;
    dev->speed_mbps = speed_mbps;
    dev->full_duplex = full_duplex;
    dev->link_known = true;
    if (changed)
        count(&dev->link_changes, 1);
    netdev_changed();
    if (up)
        klog_info("%s: link up, %u Mbit/s %s duplex%s", dev->ifname, speed_mbps,
                  full_duplex ? "full" : "half", changed ? " (cable plugged in)" : "");
    else if (!first)
        klog_info("%s: link down (cable unplugged, or the other end is off)", dev->ifname);
}

void netdev_receive(struct netdev *dev, const void *frame, size_t length)
{
    if (length < ETH_HEADER || length > ETH_FRAME_MAX + 4) {     /* (+ a VLAN tag) */
        count(&dev->rx_errors, 1);
        return;
    }
    count(&dev->rx_packets, 1);
    count(&dev->rx_bytes, length);
    netdev_receiver_t r = __atomic_load_n(&receiver, __ATOMIC_ACQUIRE);
    if (r == NULL) {
        count(&dev->rx_dropped, 1);
        return;
    }
    /* The network-off switch: what arrives goes no further. */
    if (__atomic_load_n(&offline, __ATOMIC_ACQUIRE)) {
        count(&dev->rx_dropped, 1);
        return;
    }
    /* Out of the card's memory before anyone looks at it (netdev.h). */
    memcpy(dev->rx_bounce, frame, length);
    r(dev, dev->rx_bounce, length);
}

void netdev_count_rx_error(struct netdev *dev)
{
    count(&dev->rx_errors, 1);
}

int netdev_transmit(struct netdev *dev, const void *frame, size_t length)
{
    if (length < ETH_HEADER || length > ETH_FRAME_MAX)
        return -EMSGSIZE;
    /* The network-off switch: nothing leaves, whoever asks (ARP, DHCP,
     * IP, a ping) - the one gate every frame passes. */
    if (__atomic_load_n(&offline, __ATOMIC_ACQUIRE)) {
        count(&dev->tx_dropped, 1);
        return -ENETDOWN;
    }
    int err = dev->ops->transmit(dev, frame, length);
    if (err < 0) {
        count(&dev->tx_dropped, 1);
        return err;
    }
    count(&dev->tx_packets, 1);
    count(&dev->tx_bytes, length);
    return 0;
}

int netdev_transmit_waiting(struct netdev *dev, const void *frame, size_t length,
                            uint64_t timeout_ms, uint64_t *busy)
{
    uint64_t deadline = 0;
    for (uint32_t spins = 0;; spins++) {
        int err = netdev_transmit(dev, frame, length);
        if (err != -EAGAIN)
            return err;
        if (busy != NULL)
            (*busy)++;
        /* The clock read only now and then: the ring usually frees a
         * slot within microseconds. */
        if ((spins & 1023) == 0) {
            uint64_t now = timer_uptime_ms();
            if (deadline == 0)
                deadline = now + timeout_ms;
            else if (now >= deadline)
                return -ETIMEDOUT;
        }
        cpu_relax();
    }
}

void netdev_set_receiver(netdev_receiver_t r, netdev_tick_t tick)
{
    stack_tick = tick;
    __atomic_store_n(&receiver, r, __ATOMIC_RELEASE);
}

bool netdev_wait_reg32(volatile void *reg, uint32_t mask, uint32_t value, uint32_t timeout_ms)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    for (;;) {
        uint32_t now = *(volatile uint32_t *)reg;
        if (now == 0xFFFFFFFFu)
            return false;
        if ((now & mask) == value)
            return true;
        if (timer_ticks() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
}

/* ------------------------------------------------------- the net thread -- */

void netdev_kick(void)
{
    uint64_t flags = spin_lock_irqsave(&kick_lock);
    kicked = true;
    wait_queue_wake_all(&kick_queue);
    spin_unlock_irqrestore(&kick_lock, flags);
}

void netdev_poll_again(void)
{
    /* The net thread itself asks: the flag alone keeps it from sleeping. */
    uint64_t flags = spin_lock_irqsave(&kick_lock);
    kicked = true;
    spin_unlock_irqrestore(&kick_lock, flags);
}

/* ------------------------------------------------- stuck cards (restart) -- */

bool netdev_restart_allowed(struct netdev_restarts *log, uint64_t now_ms)
{
    if (log->given_up)
        return false;
    /* Forget the restarts that left the window (at[] is oldest first). */
    unsigned keep = 0;
    for (unsigned i = 0; i < log->count && i < NETDEV_RESTART_MAX; i++)
        if (now_ms < log->at[i] || now_ms - log->at[i] < NETDEV_RESTART_WINDOW_MS)
            log->at[keep++] = log->at[i];
    log->count = keep;
    if (log->count >= NETDEV_RESTART_MAX) {
        log->given_up = true;
        return false;
    }
    log->at[log->count++] = now_ms;
    log->total++;
    return true;
}

void netdev_tx_progress(struct netdev_tx_watch *w, uint64_t now_ms)
{
    w->progress_ms = now_ms;
}

bool netdev_tx_hung(struct netdev_tx_watch *w, bool pending, bool link_up, uint64_t now_ms)
{
    if (!pending || !link_up || now_ms < w->progress_ms) {
        w->progress_ms = now_ms;
        w->waiting = false;
        return false;
    }
    if (!w->waiting) {                  /* the first look that sees them */
        w->waiting = true;
        w->progress_ms = now_ms;
        return false;
    }
    return now_ms - w->progress_ms >= NETDEV_TX_TIMEOUT_MS;
}

void netdev_stack_timer(uint64_t when_ms)
{
    uint64_t flags = spin_lock_irqsave(&kick_lock);
    if (when_ms < stack_due) {
        stack_due = when_ms;
        /* Asleep or not, it looks again before it sleeps next. */
        kicked = true;
        wait_queue_wake_all(&kick_queue);
    }
    spin_unlock_irqrestore(&kick_lock, flags);
}

void netdev_set_offline(bool off)
{
    __atomic_store_n(&offline, off, __ATOMIC_RELEASE);
    netdev_changed();
    netdev_kick();
}

bool netdev_offline(void)
{
    return __atomic_load_n(&offline, __ATOMIC_ACQUIRE);
}

void netdev_thread_stats(uint64_t *laps, uint64_t *stack_ticks)
{
    *laps = __atomic_load_n(&thread_laps, __ATOMIC_RELAXED);
    *stack_ticks = __atomic_load_n(&thread_ticks, __ATOMIC_RELAXED);
}

/*
 * THE NET THREAD'S SLEEP (G7)
 * The thread used to wake every 100 ms for the stack's timers, and every
 * 10 ms while any adapter's interrupts had not been seen - which, for the
 * Wi-Fi adapter (no interrupt of its own: the wifi thread feeds it) and
 * for a card with nothing to say yet, was always: 91 wake-ups a second
 * on an idle Legion, measured. Now it sleeps until the earliest of:
 *   - a kick: an adapter's interrupt, the wifi thread's frame or link
 *     change, the stack asking (netdev_poll_again, netdev_stack_timer);
 *   - the stack's next deadline: its tick returns it (a lease's end, an
 *     ARP question, a fragment's 30 s), and an adapter change runs the
 *     tick at once (a link that went down releases a DHCP address);
 *   - each adapter's own need: nothing for an event-driven one (wlan0);
 *     a safety look after NETDEV_SAFETY_MS without a lap for one whose
 *     interrupts work (NETDEV_SAFETY_IDLE_MS without a link: a cable
 *     plugged in interrupts) - it finds a lost interrupt or a hung
 *     transmitter (netdev_tx_hung) within a second or two; and every
 *     NETDEV_POLL_NO_IRQ_MS for one without a handler (every
 *     NETDEV_POLL_NO_IRQ_IDLE_MS while it has no link), or whose
 *     interrupts are SUSPECT: a timed look (the thread woke at its
 *     deadline, not by a kick) found frames, and no interrupt had come
 *     since the lap before. Only timed looks judge: a lap a kick started
 *     often finds frames whose interrupt the card is still holding back
 *     (interrupt moderation: the e1000's ITR), which says nothing. It
 *     lasts SUSPECT_MS after the last such frame, so a machine with
 *     broken interrupt routing still gets its packets in good time once
 *     traffic flows, and an idle one stops polling.
 * An adapter whose interrupts were never seen is not suspect just for
 * that: QEMU's e1000 (INTx, not proven) and an unplugged card have
 * nothing to interrupt about. Until it says something it gets the safety
 * looks; its first frame without an interrupt makes it suspect.
 */
struct poll_state {
    uint64_t interrupts;                /* the adapter's count at the last lap */
    uint64_t rx_packets;
    uint64_t suspect_until;             /* uptime ms; 0 = not suspect        */
};

/* After polling `dev`: when must it be polled next, at the latest?
 * `timed`: this lap began because the thread's deadline came. */
static uint64_t adapter_deadline(struct netdev *dev, struct poll_state *st, uint64_t now,
                                 uint64_t irq_before, uint64_t rx_before, bool timed)
{
    if (dev->event_driven)
        return UINT64_MAX;
    if (!dev->has_irq)
        return now + (dev->link_up ? NETDEV_POLL_NO_IRQ_MS : NETDEV_POLL_NO_IRQ_IDLE_MS);
    uint64_t irq_now = __atomic_load_n(&dev->interrupts, __ATOMIC_RELAXED);
    uint64_t rx_now = __atomic_load_n(&dev->rx_packets, __ATOMIC_RELAXED);
    /* A timed look found frames, and not one interrupt since the lap
     * before: they came unannounced. (A frame arriving just before the
     * look, its interrupt still held back, makes a working card suspect
     * for SUSPECT_MS: some extra looks, never a lost frame.) */
    if (timed && rx_now != rx_before && irq_now == st->interrupts &&
        irq_before == st->interrupts)
        st->suspect_until = now + SUSPECT_MS;
    st->interrupts = irq_now;
    st->rx_packets = rx_now;
    if (st->suspect_until > now)
        return now + NETDEV_POLL_NO_IRQ_MS;
    st->suspect_until = 0;
    return now + (dev->link_up ? NETDEV_SAFETY_MS : NETDEV_SAFETY_IDLE_MS);
}

uint64_t netdev_test_adapter_deadline(struct netdev *dev, uint64_t now)
{
    struct poll_state st;
    memset(&st, 0, sizeof st);
    return adapter_deadline(dev, &st, now, 0, 0, false);
}

static int net_thread(void *unused)
{
    (void)unused;
    static struct poll_state state[NET_ADAPTERS_MAX];
    uint64_t seen_generation = 0;
    bool timed = false;                 /* this lap: the deadline woke it */
    for (;;) {
        __atomic_fetch_add(&thread_laps, 1, __ATOMIC_RELAXED);
        uint64_t wake = UINT64_MAX;
        size_t n = netdev_count();
        for (size_t i = 0; i < n; i++) {
            struct netdev *dev = adapters[i];
            uint64_t irq_before = __atomic_load_n(&dev->interrupts, __ATOMIC_RELAXED);
            uint64_t rx_before = __atomic_load_n(&dev->rx_packets, __ATOMIC_RELAXED);
            dev->ops->poll(dev);
            uint64_t due = adapter_deadline(dev, &state[i], timer_uptime_ms(), irq_before,
                                            rx_before, timed);
            if (due < wake)
                wake = due;
        }
        /* The stack's timers: due, or an adapter changed (its link, its
         * address). The deadline is taken (set to "none") before the tick
         * runs, so one set meanwhile by another thread is kept. */
        uint64_t now = timer_uptime_ms();
        uint64_t generation_now = netdev_generation();
        uint64_t flags = spin_lock_irqsave(&kick_lock);
        bool run = stack_tick != NULL && (now >= stack_due || generation_now != seen_generation);
        if (run)
            stack_due = UINT64_MAX;
        spin_unlock_irqrestore(&kick_lock, flags);
        if (run) {
            seen_generation = generation_now;
            __atomic_fetch_add(&thread_ticks, 1, __ATOMIC_RELAXED);
            uint64_t next = stack_tick(now);
            flags = spin_lock_irqsave(&kick_lock);
            if (next < stack_due)
                stack_due = next;
            spin_unlock_irqrestore(&kick_lock, flags);
        }
        flags = spin_lock_irqsave(&kick_lock);
        if (stack_due < wake)
            wake = stack_due;
        timed = false;
        if (!kicked) {
            now = timer_uptime_ms();
            if (wake > now)
                /* IDLE (K126): with only event-driven adapters and no
                 * stack deadline it sleeps until a kick - not hung. */
                timed = wait_queue_wait_idle(&kick_queue, &kick_lock,
                                             wake == UINT64_MAX ? WAIT_FOREVER
                                                                : timer_deadline_ms(wake - now))
                        == -ETIMEDOUT && !kicked;
            else
                timed = true;
        }
        kicked = false;
        spin_unlock_irqrestore(&kick_lock, flags);
    }
    return 0;
}

/* ------------------------------------------------------------- probing -- */

bool netdev_is_ax201(uint16_t device)
{
    static const uint16_t ids[] = { 0x06F0, 0x02F0, 0xA0F0, 0x43F0, 0x34F0, 0x4DF0, 0x3DF0 };
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++)
        if (ids[i] == device)
            return true;
    return false;
}

/* A network controller nobody drives: say what it is, remember it. */
static void note_unsupported(const struct pci_device *pci)
{
    char name[NET_NAME_MAX];
    const char *vendor = pci_vendor_name(pci->vendor_id);
    if (pci->vendor_id == 0x10EC)
        vendor = "Realtek";
    bool wifi = pci->subclass == 0x80 || pci->subclass == 0x0D;    /* other / 802.1x */
    if (wifi && pci->vendor_id == 0x8086 && netdev_is_ax201(pci->device_id))
        ksnprintf(name, sizeof name, "Intel Wi-Fi 6 AX201");
    else if (wifi)
        ksnprintf(name, sizeof name, "%s%sWi-Fi adapter", vendor, vendor[0] ? " " : "");
    else if (pci->vendor_id == 0x10EC && pci->device_id == 0x8139)
        ksnprintf(name, sizeof name, "Realtek RTL8139");
    else
        ksnprintf(name, sizeof name, "%s%sEthernet adapter [%04x:%04x]", vendor,
                  vendor[0] ? " " : "", pci->vendor_id, pci->device_id);
    mutex_lock(&adapters_lock);             /* adapters start side by side */
    if (wifi)
        __atomic_store_n(&wifi_present, true, __ATOMIC_RELAXED);
    if (unsupported_count < UNSUPPORTED_MAX)
        strlcpy(unsupported[unsupported_count], name, NET_NAME_MAX);
    /* Published after the name: netdev_unsupported_name's readers. */
    __atomic_store_n(&unsupported_count, unsupported_count + 1, __ATOMIC_RELEASE);
    mutex_unlock(&adapters_lock);
    klog_info("%s at %02x:%02x.%u: present, not supported (no driver)%s", name, pci->bus,
              pci->slot, pci->function, wifi ? "; Kovalen has no driver for this Wi-Fi card" : "");
}

size_t netdev_unsupported_count(void)
{
    return __atomic_load_n(&unsupported_count, __ATOMIC_ACQUIRE);
}

const char *netdev_unsupported_name(size_t index)
{
    return index < netdev_unsupported_count() && index < UNSUPPORTED_MAX ? unsupported[index]
                                                                         : "";
}

bool netdev_wifi_present(void)
{
    /* No lock: net_get_status asks with its spinlock held. */
    return __atomic_load_n(&wifi_present, __ATOMIC_RELAXED);
}

static void start_net_thread(void)
{
    mutex_lock(&adapters_lock);
    if (thread_started) {
        mutex_unlock(&adapters_lock);
        return;
    }
    struct thread *t = thread_create("net", net_thread, NULL);
    if (t == NULL) {
        mutex_unlock(&adapters_lock);
        klog_warn("Network: no memory for the net thread; the adapters stay unused");
        return;
    }
    thread_started = true;
    mutex_unlock(&adapters_lock);
    thread_detach(t);
}

bool netdev_is_adapter(const struct pci_device *pci)
{
    return pci->class_code == 0x02 && !pci_held_off(pci);
}

int netdev_start_adapter(const struct pci_device *pci)
{
    /* The drivers in order; the first that takes the card starts it.
     * Each probe only reads the card's IDs before deciding, and keeps
     * its state per card: two cards may start at once. */
    static int (*const probes[])(const struct pci_device *) = { e1000_probe, rtl8168_probe,
                                                                 iwl_probe };
    static const enum driver_id ids[] = { DRIVER_E1000, DRIVER_RTL8168, DRIVER_IWLWIFI };
    int result = 0;
    size_t p = 0;
    for (; p < sizeof probes / sizeof probes[0]; p++) {
        result = probes[p](pci);
        if (result != 0)
            break;
    }
    char where[16];
    driver_pci_name(pci, where);
    if (result > 0) {
        driver_attach(ids[p], where);
    } else if (result < 0) {
        driver_fail(ids[p], where, "could not be started (the kernel log says why)");
        __atomic_fetch_add(&starts_failed, 1, __ATOMIC_RELAXED);
    } else {
        note_unsupported(pci);
    }
    return result;
}

void netdev_start_finish(bool all_finished)
{
    mutex_lock(&adapters_lock);
    init_done = true;                   /* from now on a late adapter starts the thread */
    mutex_unlock(&adapters_lock);
    if (netdev_count() == 0) {
        size_t failed = __atomic_load_n(&starts_failed, __ATOMIC_RELAXED);
        if (all_finished)
            klog_info("No network adapter Kovalen can use%s",
                      failed ? " (one failed to start)" : "");
        else
            klog_info("No network adapter yet: one is still starting, and may appear later");
        return;
    }
    start_net_thread();
    mutex_lock(&adapters_lock);
    /* No thread to poll them: unusable, so not listed (as before the
     * adapters started side by side). */
    if (!thread_started)
        __atomic_store_n(&adapter_count, 0, __ATOMIC_RELEASE);
    mutex_unlock(&adapters_lock);
}

void netdev_init(void)
{
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci = pci_device_at(i);
        if (netdev_is_adapter(pci))
            (void)netdev_start_adapter(pci);
    }
    netdev_start_finish(true);
}
