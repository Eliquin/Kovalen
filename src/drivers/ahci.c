/*
 * ahci.c - the SATA disk driver (AHCI: "Advanced Host Controller Interface").
 *
 * HOW A SATA CONTROLLER WORKS
 * The controller (the "HBA", host bus adapter) is a PCI device. Its
 * registers sit in memory (BAR 5, "ABAR"): some global ones, then a block
 * of registers for each of up to 32 PORTS - one disk per port.
 *
 * We don't send a disk the data byte by byte. Instead we prepare, in RAM:
 *
 *   COMMAND LIST (1 KiB, per port): 32 slots of 32 bytes. Each slot says
 *     "there is a command in the table at address X, it reads/writes N
 *     bytes". We only ever use slot 0: one command at a time per disk.
 *   COMMAND TABLE: the command itself, as a "FIS" (frame information
 *     structure: the packet format of SATA) - e.g. "READ DMA EXT, sector
 *     1234, 8 sectors" - followed by the PRDT, a list of memory areas the
 *     data goes to or comes from.
 *   RECEIVED FIS area (256 bytes): where the controller stores the disk's
 *     answers.
 *
 * Then one register write (PxCI, "command issue") starts the command. The
 * controller sends it to the disk, and moves the data between disk and RAM
 * BY ITSELF - that's DMA, "direct memory access": the CPU is free in the
 * meantime. When it's done, the controller clears the PxCI bit and raises
 * an interrupt.
 *
 * ROBUSTNESS
 *   - Every wait has a timeout. A command that never finishes, or ends
 *     with an error, leads to a port reset, and the I/O fails with -EIO
 *     (after a retry) - the kernel never hangs on a broken disk.
 *   - We don't rely on the interrupt alone: the waiting thread also looks
 *     at the registers every millisecond. PCI interrupt lines are often
 *     shared, may be misconfigured by the firmware, or masked if another
 *     device misbehaves (see irq_register_shared) - the disk still works,
 *     just a little slower.
 *   - Data goes through a "bounce buffer" owned by the driver. It is
 *     physically contiguous and (if the controller can't address more)
 *     below 4 GiB, whatever memory the caller passed in.
 *   - IDENTIFY's answer is the disk's to choose: it is read by a pure
 *     function (ahci_parse_identify, in ahci_identify.c) that checks
 *     every field and is fuzzed on the host (tools/fuzz/storage/fuzz_ahci.c).
 *
 * SAFETY: SATA disks are READ-ONLY unless the boot command line says
 * "sata=rw" (owner's decision, G6, December 2026), like NVMe ("nvme=rw")
 * and USB disks ("usbdisk=rw"): a SATA disk in a desktop holds another
 * system's data, and Kovalen should look, not touch. The block layer
 * refuses writes to a read-only disk; this driver refuses them again.
 *
 * POWER-OFF: block_shutdown_all calls ahci_shutdown: FLUSH CACHE EXT,
 * then STANDBY IMMEDIATE, so a hard disk parks its heads and a solid
 * state disk records a clean power-off instead of an emergency one.
 * Neither command writes the media.
 *
 * A DISK THAT IS GONE (K1051): pulled from a hot-swap or eSATA bay, its
 * link dead, the controller off the bus (registers reading all ones), or
 * the controller's DMA stopped by the IOMMU (K1050). Before K1051 nothing
 * noticed: every read waited out its 10 s limit, twice, and shutdown's
 * flush and standby each did too. Now:
 *   - every command first checks the link (PxSSTS.DET = 3: a device is
 *     there and the PHY is up), and the wait for a command checks it at
 *     every wake (each millisecond), with the IOMMU's stop flag;
 *   - a command that ends without a link, or fails, is followed by the
 *     port's recovery (a COMRESET waits up to 1 s for the link); with no
 *     link after it the port is GONE;
 *   - a gone port refuses every command at once (-EIO to the block
 *     layer, no retry), its block device is marked detached (so `recover`
 *     and `image` tell a gone disk from bad sectors), the log and the
 *     driver list say why, and shutdown skips its flush and standby.
 * HOT-PLUG (K1078). Each port's PhyRdy and connect changes (PxIS.PRCS,
 * PCS) wake a thread per controller ("ahci hotplug"; without interrupts it
 * looks at every port each 2 s): a gone disk's port is taken off the
 * controller and its block device unregistered once no one holds it (its
 * mounts let go first; retried every 5 s, never freed while in use); a
 * disk put in is started, IDENTIFYed and registered under a new name,
 * behind the same sata=rw gate as at boot. A link that blinked while a
 * disk stayed registered makes the next command re-read its IDENTIFY
 * first: another disk in its place (serial or model differ, or a size
 * that shrank) is gone, never written as if it were the first one. A
 * command that had to reset the link itself (a COMRESET inside
 * issue_command) is not sent: it goes back through that check first
 * (fresh review r2 of K1078). A port whose device was refused stays
 * ignored until its link changes - the interrupt, which has to clear
 * PxSERR's change bits, remembers the change for the thread
 * (link_events) - and a disk that was only not READY (no signature yet,
 * a failed IDENTIFY: a hard disk still spinning up) is tried again 5,
 * 10, 20 and 40 s later. PhyRdy changes under link power management
 * still cost a check each (K1200).
 * A port that loses its link during the probe's IDENTIFY, before it was
 * ever a disk, is only "no disk": one warning, no [FAILED] line and no
 * driver-list entry (fresh review of K1051). A gone disk counts as a
 * failure on the controller's driver-list entry, with its reason, while
 * the entry stays "running" for the controller's other ports
 * (driver_list.c: a driver with devices is running).
 */
#include "security/random_seed.h"
#include "drivers/ahci.h"
#include "drivers/driver_list.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "block/block.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "mm/vmm.h"
#include "mm/dma.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "drivers/power/power_activity.h"
#include "drivers/iommu/iommu.h"
#include "boot/boot_info.h"

/* ---- global HBA registers ---- */
#define HBA_CAP        0x00
#define HBA_GHC        0x04
#define HBA_IS         0x08
#define HBA_PI         0x0C
#define HBA_VS         0x10
#define HBA_CAP2       0x24
#define HBA_BOHC       0x28

#define CAP_S64A       (1u << 31)       /* can address 64-bit memory   */
#define CAP_SSS        (1u << 27)       /* staggered spin-up           */
#define GHC_HR         (1u << 0)        /* HBA reset                   */
#define GHC_IE         (1u << 1)        /* interrupts enabled          */
#define GHC_AE         (1u << 31)       /* AHCI mode enabled           */
#define CAP2_BOH       (1u << 0)        /* BIOS/OS handoff supported   */
#define BOHC_BOS       (1u << 0)
#define BOHC_OOS       (1u << 1)
#define BOHC_BB        (1u << 4)

/* ---- per-port registers (at 0x100 + port * 0x80) ---- */
#define PORT_CLB       0x00
#define PORT_CLBU      0x04
#define PORT_FB        0x08
#define PORT_FBU       0x0C
#define PORT_IS        0x10
#define PORT_IE        0x14
#define PORT_CMD       0x18
#define PORT_TFD       0x20
#define PORT_SIG       0x24
#define PORT_SSTS      0x28
#define PORT_SCTL      0x2C
#define PORT_SERR      0x30
#define PORT_CI        0x38

#define CMD_ST         (1u << 0)        /* start processing commands   */
#define CMD_SUD        (1u << 1)        /* spin up device              */
#define CMD_FRE        (1u << 4)        /* receive FISes               */
#define CMD_FR         (1u << 14)       /* FIS receive running         */
#define CMD_CR         (1u << 15)       /* command list running        */

#define TFD_ERR        (1u << 0)
#define TFD_DRQ        (1u << 3)
#define TFD_BSY        (1u << 7)

#define IS_DHRS        (1u << 0)        /* the disk answered (D2H FIS) */
#define IS_ERRORS      ((1u << 30) | (1u << 29) | (1u << 28) | (1u << 27) | \
                        (1u << 26) | (1u << 24) | (1u << 23))
#define IS_TFES        (1u << 30)       /* the disk reported an error  */
/* Hot-plug (K1078). Both are read-only mirrors of a PxSERR bit and stay
 * set - with their interrupt - until that bit is cleared. */
#define IS_PCS         (1u << 6)        /* connect change: SERR.DIAG.X */
#define IS_PRCS        (1u << 22)       /* PhyRdy change: SERR.DIAG.N  */
#define IE_HOTPLUG     (IS_PCS | IS_PRCS)
#define SERR_DIAG_N    (1u << 16)       /* PhyRdy changed              */
#define SERR_DIAG_X    (1u << 26)       /* a device sent COMINIT       */
#define SERR_CHANGED   (SERR_DIAG_N | SERR_DIAG_X)

#define SSTS_DET       0xFu             /* device detection            */
#define DET_PRESENT    3u               /* a device, PHY communication up */
#define ALL_ONES       0xFFFFFFFFu      /* off the bus                 */

#define SIG_ATA        0x00000101u      /* a hard disk                 */
#define SIG_ATAPI      0xEB140101u      /* a CD/DVD drive              */

/* ---- ATA commands ---- */
#define ATA_READ_DMA_EXT     0x25
#define ATA_WRITE_DMA_EXT    0x35
#define ATA_FLUSH_CACHE_EXT  0xEA
#define ATA_IDENTIFY         0xEC
#define ATA_STANDBY_IMMEDIATE 0xE0

#define FIS_TYPE_H2D   0x27

#define DMA_BYTES          (128 * 1024)
#define MAX_SECTORS_PER_IO (DMA_BYTES / SECTOR_SIZE)
#define COMMAND_TIMEOUT_MS 10000
#define IO_ATTEMPTS        2
/* Where in the port's page the check that a disk is still the same one
 * reads its IDENTIFY (K1078): past the command table (2048 + 0x90), so a
 * write's data, already in the bounce buffer, is not overwritten. */
#define IDENTIFY_SPARE     3584
/* The hot-plug thread (K1078): with interrupts it sleeps until a port
 * changes, and looks at every port once in HOTPLUG_SAFETY_MS in case a
 * controller never reports one; polled, it looks every HOTPLUG_POLL_MS
 * (a few register reads). A gone disk still mounted is tried for removal
 * every HOTPLUG_RETRY_MS until it is unmounted. */
#define HOTPLUG_SAFETY_MS  30000
#define HOTPLUG_POLL_MS    2000
#define HOTPLUG_RETRY_MS   5000
/* A device refused only because it was not ready yet (setup_port's
 * PORT_NOT_READY: no signature after 6 s and a COMRESET, or its IDENTIFY
 * failed - a 3.5" disk in a hot-swap bay can take longer than that to
 * spin up) is tried again NOT_READY_FIRST_MS later, then twice as long
 * each time, NOT_READY_TRIES times (5, 10, 20, 40 s), then left until its
 * link changes (fresh review r2 of K1078). */
#define NOT_READY_TRIES    4
#define NOT_READY_FIRST_MS 5000

struct ahci_controller;

struct ahci_port {
    struct block_device     device;
    struct ahci_controller *hba;
    int                     index;
    volatile uint8_t       *regs;
    struct mutex            lock;           /* one command at a time       */
    struct spinlock         irq_lock;
    struct wait_queue       waiters;
    phys_addr_t             memory_phys;    /* command list, FIS, table    */
    uint8_t                *memory;
    phys_addr_t             dma_phys;       /* the bounce buffer           */
    uint8_t                *dma;
    char                    serial[24];
    uint64_t                timeouts, errors;
    /* Interrupt status bits latched by the interrupt handler (irq_lock).
     * The handler must acknowledge PxIS to stop the interrupt, which wipes
     * the error bits the waiter needs to see - so it ORs them in here
     * first. Without this, a disk error would be acknowledged away and
     * show up only as a 10-second timeout. */
    uint32_t                latched_is;
    /* Set when recovery could not stop the port's command engine. A port
     * in that state must not be given commands (the controller may still
     * be working on the old command table), so every request fails fast
     * instead of hanging. */
    bool                    disabled;
    /* Set once (atomically) when the disk is gone (see A DISK THAT IS
     * GONE): every command is refused from then on. */
    bool                    gone;
    bool                    registered;     /* a disk the system knows: only
                                               then is gone reported      */
    bool                    gone_reported;  /* port_gone logged it (tests) */
    bool                    pretend;        /* the tests' (port_write)     */
    /* The link changed since the disk was identified (K1078; atomic): set
     * by the interrupt (PxIS.PCS/PRCS) and by every COMRESET of a
     * registered disk; the next command first checks, with IDENTIFY, that
     * the same disk is there - a disk swapped in the bay between two
     * commands must never get the other one's writes. */
    bool                    phy_changed;
    uint32_t                identity_checks;    /* (tests)             */
    bool                    size_change_logged; /* check_same_disk     */
    /* ahci_shutdown keeps this port's lock for good (atomic; fresh review
     * r2 of K1078): the structure is then never freed - a held mutex in
     * freed memory is a trap for anything that tracks lock owners. */
    bool                    lock_kept;
    struct ahci_port       *next_retired;   /* the controller's list       */
};

struct ahci_controller {
    const struct pci_device *pci;
    volatile uint8_t        *abar;
    size_t                   abar_size;
    int                      irq;           /* -1: none (polling only)     */
    bool                     s64a;
    uint32_t                 implemented;
    /* ports[] is read by the interrupt handler, on any processor. A port
     * given up during setup is taken out under this lock: once it is
     * released, no handler can still be using the port's structure, so
     * it can be freed. */
    struct spinlock          ports_lock;
    struct ahci_port        *ports[32];
    /* 0, or the enum iommu_stop_reason the IOMMU stopped its DMA for
     * (atomic; ahci_iommu_stopped). */
    int                      iommu_stop;
    bool                     pretend;       /* the tests' RAM controller   */
    /* HOT-PLUG (K1078; see hotplug_main). hotplug_ports: ports to look at,
     * set by the interrupt and port_gone (under hotplug_lock, with a wake
     * of hotplug_wait). ignored: ports with a device the driver does not
     * use (a CD drive, an IDENTIFY it refused) - not tried again until
     * their link changes. retired: gone disks still registered (mounted),
     * removed once nothing uses them. The last three: the thread's own. */
    struct spinlock          hotplug_lock;
    struct wait_queue        hotplug_wait;
    uint32_t                 hotplug_ports;
    bool                     hotplug_stop;
    struct thread           *hotplug;
    uint32_t                 ignored;
    struct ahci_port        *retired;
    uint32_t                 attached;      /* disks found after the boot  */
    /* Ports without a structure (empty or ignored) whose link changed
     * (hotplug_lock): the interrupt must clear PxSERR's change bits to end
     * itself, so without this the thread could not tell an ignored port's
     * device was swapped (fresh review r2 of K1078). */
    uint32_t                 link_events;
    /* A device that was not ready (PORT_NOT_READY; the thread's): tries so
     * far, and when to try again (0: no try pending). */
    uint8_t                  not_ready_tries[32];
    uint64_t                 retry_at_ms[32];
    /* Gone ports whose lock ahci_shutdown kept (lock_kept): off the disk
     * list, never freed (the thread's; counted for the tests). */
    struct ahci_port        *kept;
    uint32_t                 kept_count;
};

static int disk_counter;                    /* atomic: boot and hot-plug   */

/* Ports whose memory was deliberately kept because they would not stop
 * (release_port). */
static volatile uint64_t ports_leaked;

/* Commands issued to every port (atomic): for the benchmarks' "commands
 * per MiB" (storage_bench.c). */
static volatile uint64_t commands_issued;

/* ------------------------------------------------------ register access -- */

static inline uint32_t hba_read(struct ahci_controller *h, uint32_t reg)
{
    return *(volatile uint32_t *)(h->abar + reg);
}
static inline void hba_write(struct ahci_controller *h, uint32_t reg, uint32_t value)
{
    volatile uint32_t *at = (volatile uint32_t *)(h->abar + reg);
    if (__builtin_expect(h->pretend, 0) && reg == HBA_IS) {
        /* Write-1-to-clear, as the real one; atomic: the test's thread
         * sets bits beside it. */
        __atomic_and_fetch((uint32_t *)at, ~value, __ATOMIC_SEQ_CST);
        return;
    }
    *at = value;
}
static inline uint32_t port_read(struct ahci_port *p, uint32_t reg)
{
    return *(volatile uint32_t *)(p->regs + reg);
}
static inline void port_write(struct ahci_port *p, uint32_t reg, uint32_t value)
{
    volatile uint32_t *at = (volatile uint32_t *)(p->regs + reg);
    /* PxIS and PxSERR are write-1-to-clear. A pretend port's registers
     * are plain RAM (the kernel tests): it clears them the same way. */
    if (__builtin_expect(p->pretend, 0) && (reg == PORT_IS || reg == PORT_SERR)) {
        __atomic_and_fetch((uint32_t *)at, ~value, __ATOMIC_SEQ_CST);
        return;
    }
    *at = value;
}

/* A register of port `index` that has no structure (an empty port). */
static inline uint32_t raw_port_read(struct ahci_controller *h, int index, uint32_t reg)
{
    return *(volatile uint32_t *)(h->abar + 0x100 + index * 0x80 + reg);
}
static inline void raw_port_write(struct ahci_controller *h, int index, uint32_t reg,
                                  uint32_t value)
{
    volatile uint32_t *at = (volatile uint32_t *)(h->abar + 0x100 + index * 0x80 + reg);
    if (__builtin_expect(h->pretend, 0) && (reg == PORT_IS || reg == PORT_SERR)) {
        __atomic_and_fetch((uint32_t *)at, ~value, __ATOMIC_SEQ_CST);
        return;
    }
    *at = value;
}

/* Wait (sleeping 1 ms at a time) until (register & mask) == value. */
static bool wait_reg(volatile uint8_t *base, uint32_t reg, uint32_t mask, uint32_t value,
                     uint64_t timeout_ms)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    for (;;) {
        if ((*(volatile uint32_t *)(base + reg) & mask) == value)
            return true;
        if (timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
}

/* -------------------------------------------------------- port control -- */

/* Is the disk there, with its link up? False also when the controller
 * is off the bus (all ones). */
static bool link_up(struct ahci_port *p)
{
    uint32_t ssts = port_read(p, PORT_SSTS);
    return ssts != ALL_ONES && (ssts & SSTS_DET) == DET_PRESENT;
}

static bool iommu_stopped(struct ahci_port *p)
{
    return p->hba != NULL && __atomic_load_n(&p->hba->iommu_stop, __ATOMIC_ACQUIRE) != 0;
}

/* Ask the controller's hot-plug thread to look at `index` (K1078). Any
 * context; nothing without a thread. */
static void hotplug_look(struct ahci_controller *h, int index)
{
    if (h == NULL || __atomic_load_n(&h->hotplug, __ATOMIC_ACQUIRE) == NULL)
        return;
    uint64_t flags = spin_lock_irqsave(&h->hotplug_lock);
    h->hotplug_ports |= 1u << index;
    wait_queue_wake_all(&h->hotplug_wait);
    spin_unlock_irqrestore(&h->hotplug_lock, flags);
}

/* The disk is gone (see A DISK THAT IS GONE): once, with the reason in
 * the log and the driver list; the hot-plug thread then takes it off the
 * list and looks for a disk put in its place (K1078). Port lock held. */
static void port_gone(struct ahci_port *p, const char *why)
{
    if (__atomic_exchange_n(&p->gone, true, __ATOMIC_ACQ_REL))
        return;
    p->device.detached = true;
    hotplug_look(p->hba, p->index);
    /* During the probe (no disk yet, not even a name) setup_port says
     * "ignoring the disk" itself: no failure of anything registered. */
    if (!p->registered)
        return;
    p->gone_reported = true;
    klog_fail("%s: %s; the disk is no longer used", p->device.name, why);
    if (p->hba != NULL && p->hba->pci != NULL) {
        char where[16], text[96];
        driver_pci_name(p->hba->pci, where);
        ksnprintf(text, sizeof text, "%s (port %d) gone: %s", p->device.name, p->index, why);
        driver_fail(DRIVER_AHCI, where, text);
    }
}

static bool port_stop(struct ahci_port *p)
{
    port_write(p, PORT_CMD, port_read(p, PORT_CMD) & ~CMD_ST);
    if (!wait_reg(p->regs, PORT_CMD, CMD_CR, 0, 500))
        return false;
    port_write(p, PORT_CMD, port_read(p, PORT_CMD) & ~CMD_FRE);
    return wait_reg(p->regs, PORT_CMD, CMD_FR, 0, 500);
}

static void port_start(struct ahci_port *p)
{
    wait_reg(p->regs, PORT_CMD, CMD_CR, 0, 500);
    port_write(p, PORT_CMD, port_read(p, PORT_CMD) | CMD_FRE);
    port_write(p, PORT_CMD, port_read(p, PORT_CMD) | CMD_ST);
}

/* "COMRESET": reset the link to the disk, as if it had been unplugged and
 * plugged in again. Returns true if a device is there afterwards. */
static bool port_comreset(struct ahci_port *p)
{
    /* The link goes down and up: whatever answers afterwards may be
     * another disk (K1078) - a registered one is checked again before
     * its next command. */
    if (p->registered)
        __atomic_store_n(&p->phy_changed, true, __ATOMIC_RELEASE);
    uint32_t sctl = port_read(p, PORT_SCTL) & ~0xFu;
    port_write(p, PORT_SCTL, sctl | 1);             /* DET = 1: reset      */
    thread_sleep_ms(2);                             /* at least 1 ms       */
    port_write(p, PORT_SCTL, sctl);                 /* DET = 0: release    */
    if (!wait_reg(p->regs, PORT_SSTS, 0xF, 3, 1000))  /* DET = 3: connected */
        return false;
    port_write(p, PORT_SERR, 0xFFFFFFFF);           /* clear errors        */
    return true;
}

/*
 * After an error or timeout: get the port back into a working state.
 *
 * The command engine must be stopped (PxCMD.CR = 0) before anything is
 * reset or restarted. If it refuses, the AHCI specification's next step is
 * a COMRESET (the drive is probably hung mid-command), then stopping again.
 * If even that fails, the port is disabled: better one disk returning
 * errors than the controller DMA-ing into memory we reuse.
 */
static void port_recover(struct ahci_port *p)
{
    bool stopped = port_stop(p);
    if (!stopped) {
        port_comreset(p);
        stopped = port_stop(p);
    }
    if (!stopped) {
        p->disabled = true;
        klog_fail("%s: the controller won't stop this port; disabling the disk",
                   p->device.name);
        return;
    }
    port_write(p, PORT_SERR, 0xFFFFFFFF);
    port_write(p, PORT_IS, 0xFFFFFFFF);
    if (port_read(p, PORT_TFD) & (TFD_BSY | TFD_DRQ)) {
        port_comreset(p);
        wait_reg(p->regs, PORT_TFD, TFD_BSY | TFD_DRQ, 0, 2000);
    }
    port_write(p, PORT_IS, 0xFFFFFFFF);
    port_start(p);
}

/* ----------------------------------------------------------- interrupts -- */

static volatile uint64_t interrupts_handled;

uint64_t ahci_interrupt_count(void)
{
    return __atomic_load_n(&interrupts_handled, __ATOMIC_RELAXED);
}

static bool ahci_irq(void *context)
{
    struct ahci_controller *h = context;
    uint32_t pending = hba_read(h, HBA_IS);
    if (pending == 0)
        return false;                               /* not us */
    __atomic_fetch_add(&interrupts_handled, 1, __ATOMIC_RELAXED);
    spin_lock(&h->ports_lock);
    for (int i = 0; i < 32; i++) {
        /* A port we don't use may still be pending; one outside the
         * register area (see setup_controller) is never touched. */
        if (!(pending & (1u << i)) || !(h->implemented & (1u << i)))
            continue;
        struct ahci_port *p = h->ports[i];
        uint32_t is = raw_port_read(h, i, PORT_IS);
        if (is & IE_HOTPLUG) {
            /* A disk put in, pulled out or swapped (K1078). PCS and PRCS
             * only clear with their PxSERR bits - left set, the interrupt
             * would never end. The thread does the rest. */
            raw_port_write(h, i, PORT_SERR, SERR_CHANGED);
            if (p != NULL)
                __atomic_store_n(&p->phy_changed, true, __ATOMIC_RELEASE);
            spin_lock(&h->hotplug_lock);
            h->hotplug_ports |= 1u << i;
            if (p == NULL)                  /* the SERR bits are gone: kept here */
                h->link_events |= 1u << i;
            wait_queue_wake_all(&h->hotplug_wait);
            spin_unlock(&h->hotplug_lock);
        }
        if (p != NULL) {
            /* Acknowledge, remember what happened (see latched_is), and
             * wake whoever waits. */
            port_write(p, PORT_IS, is);
            spin_lock(&p->irq_lock);
            p->latched_is |= is;
            wait_queue_wake_all(&p->waiters);
            spin_unlock(&p->irq_lock);
        } else {
            raw_port_write(h, i, PORT_IS, 0xFFFFFFFF);
        }
    }
    spin_unlock(&h->ports_lock);
    hba_write(h, HBA_IS, pending);
    return true;
}

/* ------------------------------------------------------------- commands -- */

/*
 * Issue one ATA command on slot 0. `bytes` of data move between the disk
 * and the memory at `buffer_phys` (the bounce buffer, or the IDENTIFY
 * spare; 0 bytes for none). Port lock held. Returns 0 or -EIO (-ENODEV:
 * the disk is gone; -EAGAIN: the link was reset, or changed, before the
 * command went out - a registered disk's command is then NOT sent, and
 * run_command checks the disk is the same one first). run_command is the
 * one to call.
 */
static int issue_command(struct ahci_port *p, uint8_t command, uint64_t lba,
                         uint16_t sectors, size_t bytes, bool write, phys_addr_t buffer_phys)
{
    uint8_t *command_list = p->memory;              /* 1 KiB at offset 0    */
    uint8_t *table = p->memory + 2048;              /* 128-byte aligned     */
    phys_addr_t table_phys = p->memory_phys + 2048;

    if (p->disabled || __atomic_load_n(&p->gone, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (iommu_stopped(p)) {
        port_gone(p, "the controller was stopped by the IOMMU");
        return -ENODEV;
    }
    /* Still there? One register read, against a command's milliseconds.
     * A link that is down gets one COMRESET (up to 1 s) to come back -
     * the disk may have dropped it for a moment. */
    if (!link_up(p)) {
        if (port_read(p, PORT_SSTS) == ALL_ONES || !port_comreset(p)) {
            port_gone(p, port_read(p, PORT_SSTS) == ALL_ONES
                             ? "the controller is gone from the bus (its registers read all ones)"
                             : "no link to the disk (removed, or its link died)");
            return -ENODEV;
        }
    }
    /* The disk must be idle before a new command. */
    if (port_read(p, PORT_TFD) & (TFD_BSY | TFD_DRQ)) {
        port_recover(p);
        if (p->disabled || (port_read(p, PORT_TFD) & (TFD_BSY | TFD_DRQ)))
            return -EIO;
    }
    /* A COMRESET above (port_comreset marks it), or a change the interrupt
     * saw meanwhile: whatever answers now may be another disk, put in
     * while the link was down. A registered disk's command - perhaps a
     * write - waits for run_command's identity check (fresh review r2 of
     * K1078: before, it went out in this same call). */
    if (p->registered && __atomic_load_n(&p->phy_changed, __ATOMIC_ACQUIRE))
        return -EAGAIN;

    /* Command header, slot 0. */
    uint32_t *header = (uint32_t *)command_list;
    memset(header, 0, 32);
    header[0] = 5u                                  /* FIS length: 5 dwords */
              | (write ? (1u << 6) : 0)
              | ((bytes ? 1u : 0u) << 16);          /* PRDT entries         */
    header[2] = (uint32_t)table_phys;
    header[3] = (uint32_t)(table_phys >> 32);

    /* The command FIS. */
    memset(table, 0, 0x80 + 16);
    uint8_t *fis = table;
    fis[0] = FIS_TYPE_H2D;
    fis[1] = 0x80;                                  /* "this is a command"  */
    fis[2] = command;
    fis[4] = (uint8_t)lba;
    fis[5] = (uint8_t)(lba >> 8);
    fis[6] = (uint8_t)(lba >> 16);
    fis[7] = 0x40;                                  /* LBA addressing       */
    fis[8] = (uint8_t)(lba >> 24);
    fis[9] = (uint8_t)(lba >> 32);
    fis[10] = (uint8_t)(lba >> 40);
    fis[12] = (uint8_t)sectors;
    fis[13] = (uint8_t)(sectors >> 8);

    /* One memory area: the bounce buffer. */
    if (bytes) {
        uint32_t *prd = (uint32_t *)(table + 0x80);
        prd[0] = (uint32_t)buffer_phys;
        prd[1] = (uint32_t)(buffer_phys >> 32);
        prd[2] = 0;
        prd[3] = (uint32_t)(bytes - 1) | (1u << 31);   /* interrupt when done */
    }

    port_write(p, PORT_IS, 0xFFFFFFFF);
    uint64_t flags = spin_lock_irqsave(&p->irq_lock);
    p->latched_is = 0;                              /* this command's only  */
    spin_unlock_irqrestore(&p->irq_lock, flags);
    /* Everything above must be in memory before the controller looks. */
    __asm__ volatile ("mfence" ::: "memory");
    port_write(p, PORT_CI, 1);
    __atomic_fetch_add(&commands_issued, 1, __ATOMIC_RELAXED);

    /* Wait for the slot to clear, an error, or the timeout. */
    uint64_t give_up = timer_deadline_ms(COMMAND_TIMEOUT_MS);
    int result = 0;
    flags = spin_lock_irqsave(&p->irq_lock);
    for (;;) {
        /* Error bits: live, or already acknowledged by the handler. */
        uint32_t is = port_read(p, PORT_IS) | p->latched_is;
        if (is & IS_ERRORS) {
            result = -EIO;
            break;
        }
        if (!(port_read(p, PORT_CI) & 1))
            break;
        /* The drive answered this command (a D2H register FIS: DHRS) with
         * an error status, but the slot did not clear (some controllers
         * do this when error interrupts are masked): an error, not
         * something to wait 10 s for. Only after DHRS - before it, TFD
         * still shows the PREVIOUS command's status. */
        uint32_t tfd = port_read(p, PORT_TFD);
        if ((is & IS_DHRS) && (tfd & TFD_ERR) && !(tfd & TFD_BSY)) {
            result = -EIO;
            break;
        }
        /* The link went down, or the IOMMU stopped the controller: no
         * answer is coming - end the wait now, not at the limit. */
        if (!link_up(p) || iommu_stopped(p)) {
            result = -ENODEV;
            break;
        }
        if (timer_ticks() >= give_up) {
            result = -ETIMEDOUT;
            break;
        }
        /* Sleep until the interrupt - or 1 ms, whichever comes first. */
        wait_queue_wait(&p->waiters, &p->irq_lock, timer_deadline_ms(1));
    }
    spin_unlock_irqrestore(&p->irq_lock, flags);
    __asm__ volatile ("" ::: "memory");

    if (result == 0 && (port_read(p, PORT_TFD) & TFD_ERR))
        result = -EIO;
    if (result < 0) {
        /* Off the bus, or stopped by the IOMMU: nothing to recover. */
        if (port_read(p, PORT_SSTS) == ALL_ONES) {
            port_gone(p, "the controller is gone from the bus (its registers read all ones)");
            return -ENODEV;
        }
        if (iommu_stopped(p)) {
            port_gone(p, "the controller was stopped by the IOMMU");
            return -ENODEV;
        }
        if (result == -ETIMEDOUT)
            p->timeouts++;
        else
            p->errors++;
        /* (During the probe the disk has no name yet: its port then.) */
        char where[24];
        if (p->device.name[0] != '\0')
            strlcpy(where, p->device.name, sizeof where);
        else
            ksnprintf(where, sizeof where, "AHCI port %d", p->index);
        klog_warn("%s: command 0x%x at sector %lu failed (%s, TFD 0x%x); "
                "resetting the port", where, command, lba,
                result == -ETIMEDOUT ? "timeout" : result == -ENODEV ? "the link went down"
                                                                     : "disk error",
                port_read(p, PORT_TFD));
        port_recover(p);
        /* The recovery's COMRESET waited up to 1 s for the link. */
        if (!link_up(p)) {
            port_gone(p, "no link to the disk after a port reset (removed, or its link died)");
            return -ENODEV;
        }
        return -EIO;
    }
    return 0;
}

/* Did the link change since the disk was identified (K1078)? The
 * interrupt's flag, or - on a polled controller, or before the interrupt
 * came - PxSERR's change bits, cleared here. Port lock held. */
static bool link_changed(struct ahci_port *p)
{
    bool changed = __atomic_exchange_n(&p->phy_changed, false, __ATOMIC_ACQ_REL);
    uint32_t serr = port_read(p, PORT_SERR);
    if (serr != ALL_ONES && (serr & SERR_CHANGED)) {
        port_write(p, PORT_SERR, SERR_CHANGED);
        changed = true;
    }
    return changed;
}

/*
 * The link changed (K1078): is the disk there the one this port's block
 * device is? Its IDENTIFY (into the spare area: a write's data is already
 * in the bounce buffer) must give the same serial number and model, and
 * no fewer sectors (a size that grew is kept, see below). Another disk:
 * the old one is gone (and the hot-plug thread attaches the
 * new one under a new name) - so a disk swapped between two commands
 * never gets the other's writes. An IDENTIFY that fails leaves the check
 * owed: no command is sent unchecked (-EAGAIN: the link was reset during
 * the check itself - run_command checks again). Port lock held. 0 or an
 * error.
 */
static int check_same_disk(struct ahci_port *p)
{
    p->identity_checks++;
    int err = issue_command(p, ATA_IDENTIFY, 0, 0, SECTOR_SIZE, false,
                            p->memory_phys + IDENTIFY_SPARE);
    if (err == -ENODEV)
        return err;
    if (err < 0) {
        __atomic_store_n(&p->phy_changed, true, __ATOMIC_RELEASE);
        return err == -EAGAIN ? -EAGAIN : -EIO;
    }
    struct ahci_identity identity;
    bool same = ahci_parse_identify((const uint16_t *)(p->memory + IDENTIFY_SPARE),
                                    &identity) == 0 &&
                strcmp(identity.serial, p->serial) == 0 &&
                strcmp(identity.model, p->device.model) == 0;
    if (!same) {
        port_gone(p, "another disk was put in its place (its IDENTIFY differs)");
        return -ENODEV;
    }
    if (identity.sectors != p->device.sectors) {
        /* The same serial number and model, another size: a host protected
         * area the firmware set as volatile is lost at a COMRESET (fresh
         * review r2 of K1078), and the disk is the same one. Grown: it is
         * kept at the size it was registered with (what lies past it was
         * never ours). Shrunk: what was registered no longer fits - gone.
         * Without a serial number the size is all that tells two disks of
         * one model apart: gone too. */
        if (p->serial[0] == '\0' || identity.sectors < p->device.sectors) {
            port_gone(p, p->serial[0] == '\0'
                             ? "a disk without a serial number answered with another size"
                             : "the disk now reports fewer sectors than it was registered with");
            return -ENODEV;
        }
        if (!p->size_change_logged) {
            p->size_change_logged = true;
            klog_warn("%s: the disk now reports %lu sectors (registered with %lu: a host "
                      "protected area undone by a link reset?); it keeps its first size",
                      p->device.name, (unsigned long)identity.sectors,
                      (unsigned long)p->device.sectors);
        }
    }
    return 0;
}

/* Run one ATA command (see issue_command) on the disk this port's block
 * device is - checked first when its link changed (K1078), and again when
 * the link was reset on the way (issue_command's -EAGAIN; three rounds at
 * most, then -EIO: a link that keeps changing gets no command). */
static int run_command(struct ahci_port *p, uint8_t command, uint64_t lba,
                       uint16_t sectors, size_t bytes, bool write)
{
    for (int round = 0; round < 3; round++) {
        if (p->registered && !p->disabled && !__atomic_load_n(&p->gone, __ATOMIC_ACQUIRE) &&
            link_changed(p)) {
            int err = check_same_disk(p);
            if (err == -EAGAIN)
                continue;
            if (err < 0)
                return err;
        }
        int err = issue_command(p, command, lba, sectors, bytes, write, p->dma_phys);
        if (err != -EAGAIN)
            return err;
    }
    return -EIO;
}

static int ahci_transfer(struct block_device *dev, uint64_t lba, size_t count,
                         void *read_buffer, const void *write_buffer)
{
    struct ahci_port *p = dev->driver_data;
    bool write = write_buffer != NULL;
    mutex_lock(&p->lock);
    int err = 0;
    size_t done = 0;
    while (done < count && err == 0) {
        size_t chunk = count - done;
        if (chunk > MAX_SECTORS_PER_IO)
            chunk = MAX_SECTORS_PER_IO;
        size_t bytes = chunk * SECTOR_SIZE;
        /* A gone port's memory may have been given back (retire_port). */
        if (p->dma == NULL || __atomic_load_n(&p->gone, __ATOMIC_ACQUIRE)) {
            err = -ENODEV;
            break;
        }
        if (write)
            memcpy(p->dma, (const uint8_t *)write_buffer + done * SECTOR_SIZE, bytes);
        for (int attempt = 0; attempt < IO_ATTEMPTS; attempt++) {
            err = run_command(p, write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT,
                              lba + done, (uint16_t)chunk, bytes, write);
            if (err == 0 || err == -ENODEV)
                break;                      /* (gone: no second try) */
        }
        if (err == 0 && !write)
            memcpy((uint8_t *)read_buffer + done * SECTOR_SIZE, p->dma, bytes);
        if (err == 0)
            power_activity_io(HWINFO_ACT_AHCI_COMMANDS, HWINFO_ACT_AHCI_BYTES, bytes);
        done += chunk;
    }
    mutex_unlock(&p->lock);
    /* The block layer knows -EIO; that the disk is gone it reads in
     * dev->detached. */
    return err == -ENODEV ? -EIO : err;
}

static int ahci_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return ahci_transfer(dev, lba, count, buffer, NULL);
}

static int ahci_write(struct block_device *dev, uint64_t lba, size_t count,
                      const void *buffer)
{
    /* Without "sata=rw" no SATA disk is written. The block layer refuses
     * already; refusing here too means no bug above the driver - a cache
     * writeback, a file system writing around the cache - can get a write
     * to the hardware (as nvme.c and msc.c do). */
    if (dev->read_only)
        return -EROFS;
    return ahci_transfer(dev, lba, count, NULL, buffer);
}

static int ahci_flush(struct block_device *dev)
{
    struct ahci_port *p = dev->driver_data;
    mutex_lock(&p->lock);
    int err = run_command(p, ATA_FLUSH_CACHE_EXT, 0, 0, 0, false);
    mutex_unlock(&p->lock);
    return err == -ENODEV ? -EIO : err;
}

/*
 * The power is about to go: empty the disk's write cache (FLUSH CACHE
 * EXT), then STANDBY IMMEDIATE - a hard disk parks its heads (an
 * emergency retract at power loss wears it; SMART counts those), a solid
 * state disk finishes its housekeeping. Neither writes the media. The
 * port's lock is taken and KEPT, and the port disabled: the disk is not
 * used after this (the block layer's contract), and anything that still
 * tried would wait or fail instead of waking the disk again. 0 when the
 * disk confirmed both.
 */
static int ahci_shutdown(struct block_device *dev)
{
    struct ahci_port *p = dev->driver_data;
    mutex_lock(&p->lock);
    /* Kept from here on: the structure must outlive it (retire_port). */
    __atomic_store_n(&p->lock_kept, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&p->gone, __ATOMIC_ACQUIRE)) {
        /* Nothing to flush or park: no time-outs at power-off. */
        p->disabled = true;
        kprintf("[warn] %s: the disk is gone; nothing to flush\n", dev->name);
        return -EIO;
    }
    int flushed = run_command(p, ATA_FLUSH_CACHE_EXT, 0, 0, 0, false);
    int standby = flushed == -ENODEV ? -ENODEV
                                     : run_command(p, ATA_STANDBY_IMMEDIATE, 0, 0, 0, false);
    p->disabled = true;                     /* no more commands; lock kept */
    if (flushed < 0 || standby < 0)
        kprintf("[warn] %s: the disk did not confirm the power-off (%s)\n", dev->name,
                flushed < 0 ? "cache flush" : "standby");
    int err = flushed < 0 ? flushed : standby;
    return err == -ENODEV ? -EIO : err;
}

static const struct block_ops ahci_ops = {
    .read = ahci_read,
    .write = ahci_write,
    .flush = ahci_flush,
    .shutdown = ahci_shutdown,
};

/* ------------------------------------------------------ setting up a disk -- */

/*
 * Give back the memory of a port whose engine we started (K67).
 *
 * The command list, the received-FIS area and the bounce buffer are the
 * CONTROLLER's while the port's engines run: freed then, a late FIS or
 * the data of an unfinished command could land in pages that by now
 * belong to someone else. So the port is stopped first - and if it
 * refuses, reset (COMRESET) and stopped again, as port_recover does.
 *
 * A port that still won't stop keeps its memory for ever: 132 KiB,
 * deliberately leaked, with a log line. The alternative - resetting the
 * whole controller (GHC.HR) until it lets go - would also stop every
 * other port on it, and one of those may hold the disk we run from.
 * Leaking is the one choice that is always safe.
 *
 * Returns true if the memory was freed. The structure itself is not
 * DMA memory; the caller frees it.
 */
static bool release_port(struct ahci_port *p)
{
    bool stopped = port_stop(p);
    if (!stopped) {
        port_comreset(p);
        stopped = port_stop(p);
    }
    if (!stopped) {
        __atomic_fetch_add(&ports_leaked, 1, __ATOMIC_RELAXED);
        klog_warn("AHCI port %d won't stop; keeping its %lu KiB of DMA memory for good "
                  "(the controller may still write there)", p->index,
                  (unsigned long)((PAGE_SIZE + DMA_BYTES) / 1024));
        return false;
    }
    /* An empty port still tells the hot-plug thread of a disk put in. */
    port_write(p, PORT_IE, p->hba != NULL && p->hba->hotplug != NULL ? IE_HOTPLUG : 0);
    dma_free_coherent(p->memory, PAGE_SIZE);
    dma_free_coherent(p->dma, DMA_BYTES);
    p->memory = NULL;
    p->dma = NULL;
    return true;
}

/* The probe's IDENTIFY on a port not yet registered: 0 with `identity`
 * filled, or an error with `*why` saying what for the log. (Before the
 * fresh review a command that failed with -ENODEV - the link gone - was
 * logged with identity.why, never set then.) `*answered`: false when the
 * command itself failed (a disk not ready yet may answer later), true when
 * the disk answered (an answer refused is final). */
static int probe_identify(struct ahci_port *p, struct ahci_identity *identity, const char **why,
                          bool *answered)
{
    mutex_lock(&p->lock);
    int err = run_command(p, ATA_IDENTIFY, 0, 0, SECTOR_SIZE, false);
    mutex_unlock(&p->lock);
    *answered = err == 0;
    if (err < 0) {
        *why = err == -ENODEV ? "no link to the disk during IDENTIFY" : "IDENTIFY failed";
        return err;
    }
    err = ahci_parse_identify((const uint16_t *)p->dma, identity);
    if (err < 0)
        *why = identity->why;
    return err;
}

/* Take a port that interrupts may already see out of ports[] (see
 * ports_lock), then release it and free the structure. */
static void drop_port(struct ahci_controller *h, struct ahci_port *p)
{
    uint64_t flags = spin_lock_irqsave(&h->ports_lock);
    if (h->ports[p->index] == p)
        h->ports[p->index] = NULL;
    spin_unlock_irqrestore(&h->ports_lock, flags);
    release_port(p);
    kfree(p);
}

/*
 * The IOMMU stopped the controller's DMA (K1050; iommu.h STOPPED DEVICES):
 * its thread, without its lock. Flag it and wake every port's waiter -
 * their commands end at once (run_command sees the flag) and the ports
 * are gone. Not the ports' locks: a command may hold one for 10 s.
 */
static void ahci_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                               void *context)
{
    struct ahci_controller *h = context;
    __atomic_store_n(&h->iommu_stop, (int)why, __ATOMIC_RELEASE);
    uint64_t flags = spin_lock_irqsave(&h->ports_lock);
    for (int i = 0; i < 32; i++) {
        struct ahci_port *p = h->ports[i];
        if (p == NULL)
            continue;
        spin_lock(&p->irq_lock);
        wait_queue_wake_all(&p->waiters);
        spin_unlock(&p->irq_lock);
    }
    spin_unlock_irqrestore(&h->ports_lock, flags);
    iommu_report_stop(DRIVER_AHCI, pci, "AHCI", why);
}

/* ---- pretend ports, for the kernel tests (ahci.h) ---------------------- */

struct block_device *ahci_test_fake_disk(volatile uint8_t *regs)
{
    struct ahci_controller *h = kzalloc(sizeof *h);
    struct ahci_port *p = kzalloc(sizeof *p);
    if (h == NULL || p == NULL) {
        kfree(h);
        kfree(p);
        return NULL;
    }
    h->ports_lock = (struct spinlock)SPINLOCK_INIT("ahci ports");
    h->hotplug_lock = (struct spinlock)SPINLOCK_INIT("ahci hotplug");
    wait_queue_init(&h->hotplug_wait, "ahci hotplug");
    h->irq = -1;
    h->pretend = true;
    p->hba = h;
    p->index = 0;
    p->regs = regs;
    p->pretend = true;
    mutex_init(&p->lock, "ahci port");
    p->irq_lock = (struct spinlock)SPINLOCK_INIT("ahci irq");
    wait_queue_init(&p->waiters, "ahci");
    p->memory = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &p->memory_phys);
    p->dma = dma_alloc_coherent(NULL, DMA_BYTES, 0, &p->dma_phys);
    if (p->memory == NULL || p->dma == NULL) {
        dma_free_coherent(p->memory, PAGE_SIZE);
        dma_free_coherent(p->dma, DMA_BYTES);
        kfree(p);
        kfree(h);
        return NULL;
    }
    h->ports[0] = p;
    p->registered = true;                   /* as a disk after setup_port */
    strlcpy(p->device.name, "sata-fake", sizeof p->device.name);
    p->device.sectors = 2048;
    p->device.ops = &ahci_ops;
    p->device.driver_data = p;
    p->device.read_only = false;            /* pretend hardware: writable */
    return &p->device;
}

bool ahci_test_fake_gone(struct block_device *dev)
{
    struct ahci_port *p = dev->driver_data;
    return __atomic_load_n(&p->gone, __ATOMIC_ACQUIRE);
}

bool ahci_test_fake_gone_reported(struct block_device *dev)
{
    struct ahci_port *p = dev->driver_data;
    return __atomic_load_n(&p->gone_reported, __ATOMIC_ACQUIRE);
}

int ahci_test_fake_probe_identify(struct block_device *dev, const char **why)
{
    struct ahci_port *p = dev->driver_data;
    struct ahci_identity identity;
    bool answered;
    p->registered = false;                  /* as in setup_port, before it is one */
    return probe_identify(p, &identity, why, &answered);
}

void ahci_test_fake_iommu_stop(struct block_device *dev)
{
    struct ahci_port *p = dev->driver_data;
    ahci_iommu_stopped(NULL, IOMMU_STOP_QUARANTINE, p->hba);
}

void ahci_test_fake_free(struct block_device *dev)
{
    /* Pretend hardware never wrote the buffers; nothing holds the lock
     * unless the test shut the disk down (then it is simply dropped). */
    struct ahci_port *p = dev->driver_data;
    dma_free_coherent(p->memory, PAGE_SIZE);
    dma_free_coherent(p->dma, DMA_BYTES);
    kfree(p->hba);
    kfree(p);
}

uint64_t ahci_commands_issued(void)
{
    return __atomic_load_n(&commands_issued, __ATOMIC_RELAXED);
}

uint64_t ahci_ports_leaked(void)
{
    return __atomic_load_n(&ports_leaked, __ATOMIC_RELAXED);
}

bool ahci_release_fake_port(volatile uint8_t *regs, void **memory, void **dma)
{
    *memory = *dma = NULL;
    struct ahci_port *p = kzalloc(sizeof *p);
    if (p == NULL)
        return false;
    p->regs = regs;
    p->index = 31;
    phys_addr_t unused;
    p->memory = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &unused);
    p->dma = dma_alloc_coherent(NULL, DMA_BYTES, 0, &unused);
    bool freed = false;
    if (p->memory != NULL && p->dma != NULL) {
        freed = release_port(p);
        if (!freed) {
            *memory = p->memory;            /* kept: pretend hardware, the */
            *dma = p->dma;                  /* test gives them back        */
        }
    } else {
        dma_free_coherent(p->memory, PAGE_SIZE);
        dma_free_coherent(p->dma, DMA_BYTES);
    }
    kfree(p);
    return freed;
}

/* What setup_port found on a port. */
enum port_found {
    PORT_EMPTY,                 /* no device (no link)                       */
    PORT_DISK,                  /* a disk, registered                        */
    PORT_REFUSED,               /* a device not used, or set-up failed       */
    PORT_NOT_READY,             /* refused, but only because the device did
                                   not answer yet (tried again)              */
};

/*
 * Set up the disk on port `index`, if one is there, and register it - at
 * boot, or later from the hot-plug thread (`hotplug`: a disk put in after
 * the boot, K1078). The boot gate sata=rw decides the same way for both.
 */
static enum port_found setup_port(struct ahci_controller *h, int index, bool hotplug)
{
    volatile uint8_t *regs = h->abar + 0x100 + index * 0x80;
    uint32_t ssts = *(volatile uint32_t *)(regs + PORT_SSTS);
    if (ssts == ALL_ONES || (ssts & 0xF) != 3)
        return PORT_EMPTY;                          /* nothing plugged in */

    struct ahci_port *p = kzalloc(sizeof *p);
    if (p == NULL)
        return PORT_REFUSED;
    p->hba = h;
    p->index = index;
    p->regs = regs;
    p->pretend = h->pretend;
    mutex_init(&p->lock, "ahci port");
    p->irq_lock = (struct spinlock)SPINLOCK_INIT("ahci irq");
    wait_queue_init(&p->waiters, "ahci");

    /* Stop whatever the firmware left running - before any memory of ours
     * is involved: a port that won't stop never gets any. */
    if (!port_stop(p)) {
        klog_warn("AHCI port %d won't stop; ignoring it", index);
        kfree(p);
        return PORT_REFUSED;
    }

    /* Our memory: command list etc. (1 page) and the bounce buffer. The
     * *_phys fields are the addresses the CONTROLLER uses (mm/dma.h).
     * Not given to the port yet, so it can simply be freed. */
    unsigned dma_flags = h->s64a ? 0 : DMA_32BIT;
    p->memory = dma_alloc_coherent(h->pci, PAGE_SIZE, dma_flags, &p->memory_phys);
    p->dma = dma_alloc_coherent(h->pci, DMA_BYTES, dma_flags, &p->dma_phys);
    if (p->memory == NULL || p->dma == NULL) {
        klog_warn("AHCI port %d: no suitable memory for DMA", index);
        dma_free_coherent(p->memory, PAGE_SIZE);
        dma_free_coherent(p->dma, DMA_BYTES);
        kfree(p);
        return PORT_REFUSED;
    }
    port_write(p, PORT_CLB, (uint32_t)p->memory_phys);
    port_write(p, PORT_CLBU, (uint32_t)(p->memory_phys >> 32));
    port_write(p, PORT_FB, (uint32_t)(p->memory_phys + 1024));
    port_write(p, PORT_FBU, (uint32_t)((p->memory_phys + 1024) >> 32));
    port_write(p, PORT_SERR, 0xFFFFFFFF);
    port_write(p, PORT_IS, 0xFFFFFFFF);
    port_write(p, PORT_IE, IS_DHRS | IS_ERRORS | IE_HOTPLUG);
    port_write(p, PORT_CMD, port_read(p, PORT_CMD) | CMD_SUD);
    port_start(p);

    /* Wait for the disk to be ready, then see what it is. */
    wait_reg(p->regs, PORT_TFD, TFD_BSY | TFD_DRQ, 0, 3000);
    uint32_t signature = port_read(p, PORT_SIG);
    if (signature == 0xFFFFFFFF) {
        /* The disk hasn't introduced itself yet (it does so when the link
         * comes up, and the controller reset may have hidden that): reset
         * the link to make it do it again. */
        port_stop(p);
        port_comreset(p);
        port_start(p);
        wait_reg(p->regs, PORT_TFD, TFD_BSY | TFD_DRQ, 0, 3000);
        signature = port_read(p, PORT_SIG);
    }
    if (signature != SIG_ATA) {
        if (signature == SIG_ATAPI)
            klog_detail("Port %d: CD/DVD drive (not used)", index);
        else if (signature == 0xFFFFFFFF)
            klog_warn("AHCI port %d: the device has not introduced itself (still "
                      "spinning up?); ignoring it for now", index);
        drop_port(h, p);
        return signature == 0xFFFFFFFF ? PORT_NOT_READY : PORT_REFUSED;
    }

    uint64_t flags = spin_lock_irqsave(&h->ports_lock);
    h->ports[index] = p;                            /* interrupts may come now */
    spin_unlock_irqrestore(&h->ports_lock, flags);
    struct ahci_identity identity;
    const char *why = NULL;
    bool answered = false;
    if (probe_identify(p, &identity, &why, &answered) < 0) {
        klog_warn("AHCI port %d: %s; ignoring the disk%s", index, why,
                  answered ? "" : " for now");
        drop_port(h, p);
        return answered ? PORT_REFUSED : PORT_NOT_READY;
    }
    strlcpy(p->device.model, identity.model, sizeof p->device.model);
    strlcpy(p->serial, identity.serial, sizeof p->serial);
    if (!hotplug && !h->pretend)
        random_seed_note_disk('s', p->serial);    /* the seed's machine tie (K472):
                                                     the boot's disks only */
    ksnprintf(p->device.name, sizeof p->device.name, "sata%d",
              __atomic_fetch_add(&disk_counter, 1, __ATOMIC_RELAXED));
    p->device.sectors = identity.sectors;
    /* The boot gate (see SAFETY at the top). */
    p->device.read_only = !boot_cmdline_has("sata=rw");
    if (p->device.read_only)
        strlcpy(p->device.read_only_reason, "started without the boot option sata=rw",
                sizeof p->device.read_only_reason);
    p->device.ops = &ahci_ops;
    p->device.bus = BLOCK_BUS_SATA;
    p->device.driver_data = p;

    if (block_register(&p->device) < 0) {
        drop_port(h, p);
        return PORT_REFUSED;
    }
    p->registered = true;           /* (a probe holds the port: no lock needed) */
    /* Changes the probe's own COMRESETs left are not news. */
    __atomic_store_n(&p->phy_changed, false, __ATOMIC_RELEASE);
    if (hotplug)
        klog_ok("AHCI port %d: a disk was put in: %s \"%s\", %lu MiB%s", index,
                p->device.name, p->device.model, identity.sectors / 2048,
                p->device.read_only ? ", read-only (boot option sata=rw to write)" : "");
    else
        klog_detail("Port %d: %s \"%s\", %lu MiB%s", index, p->device.name, p->device.model,
                    identity.sectors / 2048,
                    p->device.read_only ? ", read-only (boot option sata=rw to write)" : "");
    int partitions = block_scan_partitions(&p->device);
    if (partitions > 0)
        block_log_partitions(&p->device);
    return PORT_DISK;
}

/* ---- hot-plug (K1078) --------------------------------------------------- */

/* setup_port refused the device on port `index` (at boot, or in the
 * thread): ignored until its link changes - and, if it was only not ready
 * (PORT_NOT_READY), tried again NOT_READY_FIRST_MS later, twice as long
 * each time, NOT_READY_TRIES times (fresh review r2 of K1078). */
static void note_refused(struct ahci_controller *h, int index, enum port_found found)
{
    h->ignored |= 1u << index;
    h->retry_at_ms[index] = 0;
    if (found != PORT_NOT_READY || h->not_ready_tries[index] >= NOT_READY_TRIES)
        return;
    uint64_t wait = (uint64_t)NOT_READY_FIRST_MS << h->not_ready_tries[index];
    h->not_ready_tries[index]++;
    h->retry_at_ms[index] = timer_uptime_ms() + wait;
}

/* The ports whose retry is due at `now` (*due), and the milliseconds to
 * the next one not due yet (UINT64_MAX: none). */
static uint64_t retries_due(struct ahci_controller *h, uint64_t now, uint32_t *due)
{
    uint64_t next = UINT64_MAX;
    *due = 0;
    for (int i = 0; i < 32; i++) {
        uint64_t at = h->retry_at_ms[i];
        if (at == 0)
            continue;
        if (at <= now)
            *due |= 1u << i;
        else if (at - now < next)
            next = at - now;
    }
    return next;
}

/*
 * A port whose disk is gone leaves the controller (K1078; the hot-plug
 * thread). Its memory goes back once its engine has stopped (release_port;
 * kept for good, counted, if it won't), under its lock - a command still
 * on its way out sees `gone` and touches nothing. Then its block device
 * leaves the list (block_unregister) unless something uses it - a mounted
 * volume: then it waits on `retired` until unmounted (retry_retired).
 */
/* A port leaving for good (the thread): freed - unless ahci_shutdown kept
 * its lock (block_shutdown_all serialises that with block_unregister, so
 * the flag is settled once the device left the list): then the structure,
 * a held mutex inside, is never freed; it goes on `kept` (fresh review r2
 * of K1078: before, it was freed with its mutex held). */
static void free_or_keep(struct ahci_controller *h, struct ahci_port *p)
{
    if (__atomic_load_n(&p->lock_kept, __ATOMIC_ACQUIRE)) {
        p->next_retired = h->kept;
        h->kept = p;
        __atomic_fetch_add(&h->kept_count, 1, __ATOMIC_RELEASE);
        return;
    }
    kfree(p);
}

static void retire_port(struct ahci_controller *h, struct ahci_port *p)
{
    uint64_t flags = spin_lock_irqsave(&h->ports_lock);
    if (h->ports[p->index] == p)
        h->ports[p->index] = NULL;
    spin_unlock_irqrestore(&h->ports_lock, flags);
    /* A gone port's lock is held only for a moment (every command is
     * refused at once) - except by ahci_shutdown, which keeps it: then
     * the memory stays, as for a port that won't stop. */
    bool locked = false;
    for (int i = 0; i < 1000 && !(locked = mutex_trylock(&p->lock)); i++)
        thread_sleep_ms(1);
    if (locked) {
        if (p->memory != NULL && !release_port(p)) {
            p->memory = NULL;           /* kept by the controller for good */
            p->dma = NULL;
        }
        mutex_unlock(&p->lock);
    } else {
        __atomic_fetch_add(&ports_leaked, 1, __ATOMIC_RELAXED);
    }
    if (!p->registered) {
        free_or_keep(h, p);
        return;
    }
    p->next_retired = h->retired;
    h->retired = p;
}

/* Take gone disks that nothing uses any more off the list (thread). */
static void retry_retired(struct ahci_controller *h)
{
    struct ahci_port **link = &h->retired;
    while (*link != NULL) {
        struct ahci_port *p = *link;
        if (!block_in_use(&p->device) && block_unregister(&p->device) == 0) {
            klog_info("%s: removed from the disk list (it was gone)", p->device.name);
            *link = p->next_retired;
            free_or_keep(h, p);
        } else {
            link = &p->next_retired;
        }
    }
}

/* Did port `index` (no structure) report a link change through the
 * interrupt since the last look? Taken. */
static bool take_link_event(struct ahci_controller *h, int index)
{
    uint64_t flags = spin_lock_irqsave(&h->hotplug_lock);
    bool changed = (h->link_events & (1u << index)) != 0;
    h->link_events &= ~(1u << index);
    spin_unlock_irqrestore(&h->hotplug_lock, flags);
    return changed;
}

/*
 * Look at port `index` (the hot-plug thread): its disk still the same, or
 * gone, or a disk newly there. Nothing here holds the controller's lock
 * across a command - each port's own lock, as every command does.
 */
static void hotplug_port(struct ahci_controller *h, int index)
{
    struct ahci_port *p = h->ports[index];          /* (this thread changes it) */
    if (p != NULL)
        h->retry_at_ms[index] = 0;                  /* (a disk there: no retry owed) */
    if (p != NULL && !__atomic_load_n(&p->gone, __ATOMIC_ACQUIRE)) {
        if (p->disabled)
            return;                                 /* shut down, or stuck */
        /* A registered disk: if its link changed, the check run_command
         * makes - now, so a disk pulled out is noticed without waiting for
         * a command, and a disk swapped in is found. */
        bool changed = __atomic_load_n(&p->phy_changed, __ATOMIC_ACQUIRE) ||
                       (port_read(p, PORT_SERR) & SERR_CHANGED) != 0;
        if (!changed)
            return;
        mutex_lock(&p->lock);
        if (!p->disabled && !__atomic_load_n(&p->gone, __ATOMIC_ACQUIRE) && link_changed(p)) {
            if (!link_up(p) && (port_read(p, PORT_SSTS) == ALL_ONES || !port_comreset(p)))
                port_gone(p, port_read(p, PORT_SSTS) == ALL_ONES
                                 ? "the controller is gone from the bus (its registers read all ones)"
                                 : "no link to the disk (removed, or its link died)");
            else
                check_same_disk(p);
        }
        mutex_unlock(&p->lock);
        if (!__atomic_load_n(&p->gone, __ATOMIC_ACQUIRE))
            return;
    }
    if (p != NULL)
        retire_port(h, p);
    /* The port is empty as far as the driver knows. A device the driver
     * refused is tried again after its link changed - PxSERR's change
     * bits, or (with interrupts, which clear those) the interrupt's
     * link_events - or, refused only as not ready, when its retry is due. */
    uint32_t bit = 1u << index;
    bool changed = take_link_event(h, index);
    uint32_t serr = raw_port_read(h, index, PORT_SERR);
    if (serr != ALL_ONES && (serr & SERR_CHANGED)) {
        raw_port_write(h, index, PORT_SERR, SERR_CHANGED);
        changed = true;
    }
    uint32_t ssts = raw_port_read(h, index, PORT_SSTS);
    if (changed || ssts == ALL_ONES || (ssts & SSTS_DET) != DET_PRESENT) {
        h->ignored &= ~bit;                         /* changed, or nothing there now */
        h->not_ready_tries[index] = 0;
        h->retry_at_ms[index] = 0;
    }
    if (ssts == ALL_ONES || (ssts & SSTS_DET) != DET_PRESENT)
        return;
    if (h->ignored & bit) {
        if (h->retry_at_ms[index] == 0 || timer_uptime_ms() < h->retry_at_ms[index])
            return;
        klog_info("AHCI port %d: trying the device again (%u of %u)", index,
                  (unsigned)h->not_ready_tries[index], NOT_READY_TRIES);
        h->retry_at_ms[index] = 0;
    }
    if (block_shutting_down())
        return;
    enum port_found found = setup_port(h, index, true);
    /* The set-up's own COMRESETs changed the link: not news (left set,
     * every refusal would start the next try at once). */
    (void)take_link_event(h, index);
    if (found == PORT_DISK) {
        /* Atomic: the test reads it from another thread (it is counted after
         * setup_port has listed the disk, so a reader may see the disk first). */
        __atomic_add_fetch(&h->attached, 1u, __ATOMIC_RELEASE);
        h->not_ready_tries[index] = 0;
        return;
    }
    raw_port_write(h, index, PORT_SERR, SERR_CHANGED);
    raw_port_write(h, index, PORT_IS, 0xFFFFFFFF);
    raw_port_write(h, index, PORT_IE, IE_HOTPLUG);
    if (found != PORT_EMPTY)
        note_refused(h, index, found);
}

/*
 * THE HOT-PLUG THREAD (K1078), one per controller. Before it a disk put
 * into a port after the boot was never found, and a gone disk stayed on
 * the list for good. Woken by the interrupt (a port's PhyRdy or connect
 * change: PxIS.PRCS / PCS, enabled on every port) or by port_gone, it
 * looks at the ports named; on its time-out at every port - each 2 s on a
 * polled controller (a few register reads), each 30 s with interrupts as
 * a safety net for a controller that never reports a change. Disks are
 * set up as at boot (setup_port), gated by sata=rw the same way; a disk
 * swapped in a bay is told from the one before by its IDENTIFY
 * (check_same_disk). Idle waits: never counted as hung.
 */
static int hotplug_main(void *argument)
{
    struct ahci_controller *h = argument;
    for (;;) {
        uint64_t wait_ms = h->irq >= 0 ? HOTPLUG_SAFETY_MS : HOTPLUG_POLL_MS;
        if (h->retired != NULL && wait_ms > HOTPLUG_RETRY_MS)
            wait_ms = HOTPLUG_RETRY_MS;
        uint32_t due;
        uint64_t next_retry = retries_due(h, timer_uptime_ms(), &due);
        if (due != 0)
            wait_ms = 0;                            /* (looked at below) */
        else if (next_retry < wait_ms)
            wait_ms = next_retry;
        uint64_t deadline = timer_deadline_ms(wait_ms);
        uint64_t flags = spin_lock_irqsave(&h->hotplug_lock);
        bool timed_out = false;
        while (wait_ms > 0 && h->hotplug_ports == 0 && !h->hotplug_stop && !timed_out)
            timed_out = wait_queue_wait_idle(&h->hotplug_wait, &h->hotplug_lock,
                                             deadline) == -ETIMEDOUT;
        uint32_t look = h->hotplug_ports;
        h->hotplug_ports = 0;
        bool stop = h->hotplug_stop;
        spin_unlock_irqrestore(&h->hotplug_lock, flags);
        if (stop)
            break;
        if (timed_out)
            look |= h->implemented;                 /* the scan */
        (void)retries_due(h, timer_uptime_ms(), &due);
        look |= due;                                /* not-ready devices' retries */
        for (int i = 0; i < 32; i++)
            if (look & h->implemented & (1u << i))
                hotplug_port(h, i);
        retry_retired(h);
    }
    return 0;
}

/* Every implemented port without a disk reports a disk put in; then the
 * thread starts (K1078). False if it could not be started. */
static bool hotplug_start(struct ahci_controller *h)
{
    for (int i = 0; i < 32; i++) {
        if (!(h->implemented & (1u << i)) || h->ports[i] != NULL)
            continue;
        raw_port_write(h, i, PORT_SERR, 0xFFFFFFFF);
        raw_port_write(h, i, PORT_IS, 0xFFFFFFFF);
        raw_port_write(h, i, PORT_IE, IE_HOTPLUG);
    }
    struct thread *t = thread_create("ahci hotplug", hotplug_main, h);
    if (t == NULL)
        return false;
    __atomic_store_n(&h->hotplug, t, __ATOMIC_RELEASE);
    return true;
}

/* Firmware may still "own" the controller (for its own disk access); ask
 * it politely to let go. */
static void bios_handoff(struct ahci_controller *h)
{
    if (!(hba_read(h, HBA_CAP2) & CAP2_BOH))
        return;
    hba_write(h, HBA_BOHC, hba_read(h, HBA_BOHC) | BOHC_OOS);
    if (!wait_reg(h->abar, HBA_BOHC, BOHC_BOS, 0, 50))
        return;
    thread_sleep_ms(25);
    wait_reg(h->abar, HBA_BOHC, BOHC_BB, 0, 2000);
}

/* (Without SSE4 the compiler's popcount needs a library we don't have.) */
static int count_bits(uint32_t value)
{
    int n = 0;
    for (; value; value &= value - 1)
        n++;
    return n;
}

/* Returns true if the controller is working (with or without disks). */
static bool setup_controller(const struct pci_device *pci)
{
    const struct pci_bar *bar = &pci->bars[5];
    if (bar->is_io || bar->address == 0 || bar->size < 0x100) {
        klog_warn("AHCI %02x:%02x.%x has no register area",
                pci->bus, pci->slot, pci->function);
        return false;
    }
    struct ahci_controller *h = kzalloc(sizeof *h);
    if (h == NULL)
        return false;
    h->pci = pci;
    h->ports_lock = (struct spinlock)SPINLOCK_INIT("ahci ports");
    h->hotplug_lock = (struct spinlock)SPINLOCK_INIT("ahci hotplug");
    wait_queue_init(&h->hotplug_wait, "ahci hotplug");
    h->abar_size = bar->size;
    h->abar = vmm_map_physical(bar->address, bar->size, VMM_WRITE | VMM_UNCACHED);
    if (h->abar == NULL) {
        kfree(h);
        return false;
    }
    pci_enable(pci, true);

    bios_handoff(h);
    /* Reset the controller: a clean start, whatever the firmware did. */
    hba_write(h, HBA_GHC, hba_read(h, HBA_GHC) | GHC_AE);
    hba_write(h, HBA_GHC, hba_read(h, HBA_GHC) | GHC_HR);
    if (!wait_reg(h->abar, HBA_GHC, GHC_HR, 0, 1000)) {
        klog_warn("AHCI: the controller doesn't come out of reset");
        vmm_unmap_physical((void *)h->abar, h->abar_size);
        kfree(h);
        return false;
    }
    hba_write(h, HBA_GHC, hba_read(h, HBA_GHC) | GHC_AE);
    /* From here on h lives for good: told at once if the IOMMU stops the
     * controller's DMA (K1050; -ENODEV: no IOMMU guards it). */
    (void)iommu_on_stop(pci, ahci_iommu_stopped, h);

    uint32_t cap = hba_read(h, HBA_CAP);
    h->s64a = (cap & CAP_S64A) != 0;
    h->implemented = hba_read(h, HBA_PI);
    /* Only ports whose registers lie inside the mapped area: some Intel
     * controllers have a 2 KiB register area (room for 14 ports) and the
     * PI register could still claim more - port 31 would be 4 KiB in,
     * past the mapping. */
    size_t room = (h->abar_size - 0x100) / 0x80;
    if (room < 32)
        h->implemented &= (1u << room) - 1;
    uint32_t version = hba_read(h, HBA_VS);
    klog_ok("AHCI %x.%x disk controller at %02x:%02x.%x: %d port(s)%s",
            version >> 16, (version >> 8) & 0xFF, pci->bus, pci->slot, pci->function,
            count_bits(h->implemented), h->s64a ? "" : ", 32-bit DMA");

    /* Interrupts: use the legacy IRQ line if the firmware assigned one. */
    h->irq = -1;
    if (pci->irq_line < 16 && irq_register_shared(pci->irq_line, ahci_irq, h) == 0) {
        h->irq = pci->irq_line;
        pci_intx(pci, true);            /* a handler is there now (K66) */
    }
    if (h->irq >= 0)
        klog_detail("Interrupts on IRQ %d", h->irq);
    else
        klog_detail("No interrupt line: the driver polls instead");
    hba_write(h, HBA_IS, 0xFFFFFFFF);
    hba_write(h, HBA_GHC, hba_read(h, HBA_GHC) | GHC_IE);

    /* Bring up each port: wake the link (staggered spin-up controllers
     * wait for us), then set it up if a disk is there. */
    for (int i = 0; i < 32; i++) {
        if (!(h->implemented & (1u << i)))
            continue;
        volatile uint8_t *regs = h->abar + 0x100 + i * 0x80;
        if (cap & CAP_SSS)
            *(volatile uint32_t *)(regs + PORT_CMD) |= CMD_SUD;
        wait_reg(regs, PORT_SSTS, 0xF, 3, 100);
        enum port_found found = setup_port(h, i, false);
        if (found == PORT_REFUSED || found == PORT_NOT_READY)
            note_refused(h, i, found);      /* until its link changes, or a retry */
    }
    if (!hotplug_start(h))
        klog_warn("AHCI: no hot-plug thread (no memory): a disk put in later is not found");
    return true;
}

size_t ahci_init(void)
{
    size_t working = 0;
    for (size_t n = 0;; n++) {
        const struct pci_device *pci = pci_find_class(0x01, 0x06, 0x01, n);
        if (pci == NULL)
            break;
        char where[16];
        driver_pci_name(pci, where);
        if (setup_controller(pci)) {
            working++;
            driver_attach(DRIVER_AHCI, where);
        } else {
            driver_fail(DRIVER_AHCI, where, "could not be started (the kernel log says why)");
        }
    }
    return working;
}

/* ---- a pretend controller, for the hot-plug tests (K1078) --------------- */

struct ahci_controller *ahci_test_fake_controller(volatile uint8_t *abar, uint32_t implemented,
                                                  bool interrupts)
{
    struct ahci_controller *h = kzalloc(sizeof *h);
    if (h == NULL)
        return NULL;
    h->ports_lock = (struct spinlock)SPINLOCK_INIT("ahci ports");
    h->hotplug_lock = (struct spinlock)SPINLOCK_INIT("ahci hotplug");
    wait_queue_init(&h->hotplug_wait, "ahci hotplug");
    h->pretend = true;
    h->abar = abar;
    h->abar_size = 0x100 + 32 * 0x80;
    h->s64a = true;
    h->implemented = implemented;
    h->irq = interrupts ? 0 : -1;       /* (never registered: the test calls the handler) */
    for (int i = 0; i < 32; i++) {
        if (!(implemented & (1u << i)))
            continue;
        enum port_found found = setup_port(h, i, false);
        if (found == PORT_REFUSED || found == PORT_NOT_READY)
            note_refused(h, i, found);
    }
    if (!hotplug_start(h)) {
        kfree(h);
        return NULL;
    }
    return h;
}

void ahci_test_fake_interrupt(struct ahci_controller *h)
{
    uint64_t flags = irq_save();
    ahci_irq(h);
    irq_restore(flags);
}

bool ahci_test_controller_disk(struct ahci_controller *h, int index, char name[16])
{
    /* Under ports_lock: a port leaves ports[] under it before it can be
     * freed (retire_port). */
    uint64_t flags = spin_lock_irqsave(&h->ports_lock);
    struct ahci_port *p = h->ports[index];
    bool there = p != NULL && p->registered && !__atomic_load_n(&p->gone, __ATOMIC_ACQUIRE);
    if (there)
        strlcpy(name, p->device.name, 16);
    spin_unlock_irqrestore(&h->ports_lock, flags);
    return there;
}

uint32_t ahci_test_controller_attached(struct ahci_controller *h)
{
    return __atomic_load_n(&h->attached, __ATOMIC_ACQUIRE);
}

uint32_t ahci_test_identity_checks(struct block_device *dev)
{
    struct ahci_port *p = dev->driver_data;
    return __atomic_load_n(&p->identity_checks, __ATOMIC_ACQUIRE);
}

/* Stop the thread, take every disk off the list, give everything back
 * (pretend hardware never wrote the buffers). */
void ahci_test_fake_controller_free(struct ahci_controller *h)
{
    uint64_t flags = spin_lock_irqsave(&h->hotplug_lock);
    h->hotplug_stop = true;
    wait_queue_wake_all(&h->hotplug_wait);
    spin_unlock_irqrestore(&h->hotplug_lock, flags);
    struct thread *t = __atomic_load_n(&h->hotplug, __ATOMIC_ACQUIRE);
    if (t != NULL)
        thread_join(t);
    for (int i = 0; i < 32; i++) {
        struct ahci_port *p = h->ports[i];
        if (p == NULL)
            continue;
        h->ports[i] = NULL;
        if (p->registered && block_unregister(&p->device) != 0)
            continue;                   /* in use: kept (a test bug, logged by the test) */
        dma_free_coherent(p->memory, PAGE_SIZE);
        dma_free_coherent(p->dma, DMA_BYTES);
        kfree(p);
    }
    while (h->retired != NULL) {
        struct ahci_port *p = h->retired;
        h->retired = p->next_retired;
        if (block_unregister(&p->device) == 0)
            kfree(p);
    }
    /* Kept ports (their lock held by the test's shutdown): pretend
     * hardware, so given back here, memory and all. */
    while (h->kept != NULL) {
        struct ahci_port *p = h->kept;
        h->kept = p->next_retired;
        dma_free_coherent(p->memory, PAGE_SIZE);
        dma_free_coherent(p->dma, DMA_BYTES);
        kfree(p);
    }
    kfree(h);
}

uint32_t ahci_test_controller_kept(struct ahci_controller *h)
{
    return __atomic_load_n(&h->kept_count, __ATOMIC_ACQUIRE);
}

uint32_t ahci_test_controller_ignored(struct ahci_controller *h)
{
    return __atomic_load_n(&h->ignored, __ATOMIC_ACQUIRE);
}
