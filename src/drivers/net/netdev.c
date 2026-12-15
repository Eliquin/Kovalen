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
 * don't): it wakes at least every 100 ms anyway - every 10 ms for an
 * adapter whose interrupts have never arrived, so a machine with broken
 * interrupt routing still gets its packets in good time.
 */
#include "drivers/net/netdev.h"
#include "drivers/driver_list.h"
#include "net/service.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define POLL_MS_IRQ     100         /* interrupts seen working             */
#define POLL_MS_NO_IRQ  10          /* polling only                        */
#define TICK_MS         100         /* the stack's timers                  */
#define UNSUPPORTED_MAX 4

static struct netdev *adapters[NET_ADAPTERS_MAX];
static size_t adapter_count;
static uint64_t generation = 1;

static char unsupported[UNSUPPORTED_MAX][NET_NAME_MAX];
static size_t unsupported_count;
static bool wifi_present;

static bool init_done, thread_started;

static netdev_receiver_t receiver;
static void (*stack_tick)(uint64_t now_ms);

/* The kick: a flag and a wait queue, under one lock (wait.h explains why
 * the flag must be checked and slept on in one step). */
static struct spinlock kick_lock = SPINLOCK_INIT("net kick");
static struct wait_queue kick_queue = WAIT_QUEUE_INIT(kick_queue, "net kick");
static bool kicked;

/* ------------------------------------------------------------- adapters -- */

static void start_net_thread(void);

int netdev_register(struct netdev *dev)
{
    if (adapter_count == NET_ADAPTERS_MAX)
        return -ENOSPC;
    dev->index = (uint32_t)adapter_count;
    /* Cables are "ethN", radios "wlanN", each counted from 0. */
    uint32_t kind = 0;
    for (size_t i = 0; i < adapter_count; i++)
        kind += adapters[i]->wireless == dev->wireless;
    ksnprintf(dev->ifname, sizeof dev->ifname, "%s%u", dev->wireless ? "wlan" : "eth", kind);
    /* Publish only a complete adapter: readers look at adapter_count. */
    adapters[adapter_count] = dev;
    __atomic_store_n(&adapter_count, adapter_count + 1, __ATOMIC_RELEASE);
    netdev_changed();
    if (init_done)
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
    int err = dev->ops->transmit(dev, frame, length);
    if (err < 0) {
        count(&dev->tx_dropped, 1);
        return err;
    }
    count(&dev->tx_packets, 1);
    count(&dev->tx_bytes, length);
    return 0;
}

void netdev_set_receiver(netdev_receiver_t r, void (*tick)(uint64_t now_ms))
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
        return false;
    }
    return now_ms - w->progress_ms >= NETDEV_TX_TIMEOUT_MS;
}

static int net_thread(void *unused)
{
    (void)unused;
    uint64_t next_tick = 0;
    for (;;) {
        uint32_t interval = POLL_MS_IRQ;
        size_t n = netdev_count();
        for (size_t i = 0; i < n; i++) {
            struct netdev *dev = adapters[i];
            dev->ops->poll(dev);
            if (!dev->has_irq || __atomic_load_n(&dev->interrupts, __ATOMIC_RELAXED) == 0)
                interval = POLL_MS_NO_IRQ;
        }
        uint64_t now = timer_uptime_ms();
        if (now >= next_tick) {
            next_tick = now + TICK_MS;
            if (stack_tick != NULL)
                stack_tick(now);
        }
        uint64_t flags = spin_lock_irqsave(&kick_lock);
        if (!kicked)
            wait_queue_wait(&kick_queue, &kick_lock, timer_deadline_ms(interval));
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
    if (wifi)
        wifi_present = true;
    if (unsupported_count < UNSUPPORTED_MAX)
        strlcpy(unsupported[unsupported_count], name, NET_NAME_MAX);
    unsupported_count++;
    klog_info("%s at %02x:%02x.%u: present, not supported (no driver)%s", name, pci->bus,
              pci->slot, pci->function, wifi ? "; Kovalen has no driver for this Wi-Fi card" : "");
}

size_t netdev_unsupported_count(void)
{
    return unsupported_count;
}

const char *netdev_unsupported_name(size_t index)
{
    return index < unsupported_count && index < UNSUPPORTED_MAX ? unsupported[index] : "";
}

bool netdev_wifi_present(void)
{
    return wifi_present;
}

static void start_net_thread(void)
{
    if (thread_started)
        return;
    struct thread *t = thread_create("net", net_thread, NULL);
    if (t == NULL) {
        klog_warn("Network: no memory for the net thread; the adapters stay unused");
        return;
    }
    thread_started = true;
    thread_detach(t);
}

void netdev_init(void)
{
    static int (*const probes[])(const struct pci_device *) = { e1000_probe, rtl8168_probe,
                                                                 iwl_probe };
    size_t failed = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci = pci_device_at(i);
        if (pci->class_code != 0x02)
            continue;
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
        if (result > 0)
            driver_attach(ids[p], where);
        else if (result < 0)
            driver_fail(ids[p], where, "could not be started (the kernel log says why)");
        if (result == 0)
            note_unsupported(pci);
        else if (result < 0)
            failed++;
    }
    init_done = true;
    if (netdev_count() == 0) {
        klog_info("No network adapter Kovalen can use%s", failed ? " (one failed to start)" : "");
        return;
    }
    start_net_thread();
    if (!thread_started)
        __atomic_store_n(&adapter_count, 0, __ATOMIC_RELEASE);
}
