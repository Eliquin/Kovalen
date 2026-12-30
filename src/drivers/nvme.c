/*
 * nvme.c - NVMe SSDs (the "M.2" disks of modern laptops). See nvme.h.
 *
 * NVMe IN ONE MINUTE (NVM Express base specification 1.4)
 * Like xHCI, NVMe talks through queues in RAM. A "submission queue" holds
 * 64-byte commands we write; the matching "completion queue" holds
 * 16-byte answers the SSD writes. A doorbell register tells the SSD "I
 * added commands up to here" (submission tail) or "I have read answers up
 * to here" (completion head). Each answer carries a "phase" bit that the
 * SSD flips on every lap around the queue - so we know a new answer when
 * we see one, without reading any register.
 *
 * Queue 0 is the ADMIN queue: "identify yourself", "create an I/O queue".
 * We create one I/O queue pair (1) for reads and writes. Data is passed by
 * physical address ("PRP" entries): PRP1 is the first page, PRP2 the second
 * page or, for longer transfers, a page listing all the others.
 *
 * Disks are made up of NAMESPACES; a laptop SSD has one (number 1). Its
 * sectors ("logical blocks") are 512 or 4096 bytes. The block layer counts
 * in 512-byte sectors; with 4096-byte blocks we read whole blocks into the
 * bounce buffer and copy out what was asked.
 *
 * INTERRUPTS: each queue has its own MSI-X vector (admin: 0, I/O: 1), or
 * both share one MSI vector. A waiting thread spins briefly (most
 * commands finish in microseconds), then sleeps until the queue's
 * interrupt - at most 10 ms at a time, looking at the queue again after
 * each, so a lost interrupt costs time, never the answer. The interrupt
 * must prove itself first (pci_msi.h: the admin queue's with an Identify,
 * the I/O queue's with a read of block 0); without it, or with "msi=off",
 * the driver polls as before: spinning, then a 1 ms sleep per look. A
 * command takes from tens of microseconds to a few milliseconds.
 *
 * WHEN THE SSD DOES NOT ANSWER (G6)
 * Every command has a fixed time limit: 30 s for reads, writes and
 * flushes, 60 s for admin commands (the same limits other systems use; an
 * SSD busy with its own garbage collection can take seconds, never tens).
 * Before G6 the limit was the controller's CAP.TO, up to 127.5 s - which
 * is the time the controller may take to become READY, not to answer a
 * command - with the disk's lock held all along. While waiting, the
 * driver also reads the status register (CSTS) at every sleep: all ones
 * means the SSD is gone from the bus (unplugged, or its link died), and
 * CSTS.CFS means the controller itself failed. Either ends the wait at
 * once instead of after the limit.
 *   - Gone: the disk is "dead" - every later command fails with -EIO.
 *   - A command that never answered, or a failed controller: the
 *     controller is RESET (controller_reset): CC.EN off, wait until it is
 *     not ready, then set up again exactly as at boot - new admin and I/O
 *     queues, a new bounce buffer and PRP list - and the command is tried
 *     once more. The old queues and buffers are KEPT, never reused (as K19
 *     and K67 do for USB and SATA): a controller that missed its time
 *     limit may still finish the old command later, writing into what was
 *     its memory. Each reset keeps 37 pages (148 KiB). More than three
 *     resets within a minute, or sixteen in all, and the disk is dead
 *     instead: an SSD that keeps failing is not used any more.
 * Before G6 a single time-out made the disk dead until the next boot.
 *
 * STOPPED BY THE IOMMU (K1050): when the IOMMU stops the SSD's DMA (too
 * many refused accesses, or its IOMMU unit failed: iommu.h), it calls
 * nvme_iommu_stopped from its own thread. That marks the disk stopped
 * and wakes every waiting command, which then ends at once (no reset: a
 * reset cannot bring back a device whose bus mastering is forbidden) and
 * makes the disk dead. The log, the driver list and the health answer
 * say "stopped by the IOMMU" - not a time-out 30 s later.
 *
 * HEALTH (K1049): the SMART page and the error count are read by a
 * thread of the disk's own ("nvme0 health"), never by the caller:
 * nvme_describe only copies the last reading (under a spinlock) and asks
 * for a new one when it is older than a second. So the watchdog's round,
 * which reads the health every minute, can never wait for the disk - a
 * round that waited for a stalled SSD (60 s admin limit, then a reset)
 * stopped the round counter, and the HPET NMI watchdog reset a release
 * machine (hpet_nmi.c). A health query is optional, so it is also kept
 * from hurting the disk: it uses a page of its own (not the bounce
 * buffer), a short limit (HEALTH_TIMEOUT_MS), and when it is not
 * answered it never resets the controller and never counts against the
 * reset budget - the page is left to the controller (it may still answer
 * into it), the health reads "timed out", and the next query waits
 * HEALTH_BACKOFF_MS. Only reads, writes and flushes decide a reset.
 * After HEALTH_LOST_MAX unanswered queries the disk's health is not
 * asked for again this boot.
 *
 * POWER (G6, K381): if the controller supports Autonomous Power State
 * Transitions (Identify: APSTA), the driver gives it a table built from
 * its own power states (nvme_apst_table): after a while idle it drops by
 * itself to its deepest non-operational state whose entry and exit
 * latency together stay under 100 ms. That is where a laptop SSD saves
 * most of its power; without it, it stays in its highest state. The boot
 * option "nvme.apst=off" leaves APST as the firmware set it.
 *
 * WHAT THE SSD SAYS IS HOSTILE: Identify (controller and namespace) and
 * the SMART page are read by pure functions (nvme_identify.c) that check
 * every field against the buffer and the driver's limits, and are fuzzed
 * on the host (tools/fuzz/storage/fuzz_nvme.c).
 *
 * SAFETY: NVMe disks are READ-ONLY unless the boot command line says
 * "nvme=rw". The SSD of a laptop holds its real operating system: Kovalen
 * should look, not touch.
 */
#include <stdint.h>
#include <stdbool.h>
#include "security/random_seed.h"
#include "drivers/nvme.h"
#include "drivers/driver_list.h"
#include "drivers/pci.h"
#include "abi/hwinfo.h"
#include "drivers/pci_msi.h"
#include "drivers/timer.h"
#include "sync/semaphore.h"
#include "block/block.h"
#include "boot/boot_info.h"
#include "mm/dma.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "sync/mutex.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "drivers/power/power_activity.h"
#include "drivers/iommu/iommu.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "lib/panic.h"

/* Controller registers. */
#define REG_CAP     0x00
#define REG_VS      0x08
#define REG_INTMS   0x0C    /* interrupt mask set: 1 bits mask vectors */
#define REG_INTMC   0x10    /* interrupt mask clear (not with MSI-X)  */
#define REG_CC      0x14
#define REG_CSTS    0x1C
#define REG_AQA     0x24
#define REG_ASQ     0x28
#define REG_ACQ     0x30

#define CC_ENABLE   (1u << 0)
#define CC_QUEUE_ENTRY_SIZES (6u << 16 | 4u << 20)  /* 64-byte commands, 16-byte answers */
#define CSTS_READY  (1u << 0)
#define CSTS_FATAL  (1u << 1)                       /* CFS: controller fatal status */
#define CSTS_GONE   0xFFFFFFFFu                     /* all ones: not on the bus     */
/* Shutdown notification (NVMe 1.4, 3.6.2): CC.SHN = 01b "normal", then
 * CSTS.SHST reads 10b once the controller has finished. */
#define CC_SHN_MASK      (3u << 14)
#define CC_SHN_NORMAL    (1u << 14)
#define CSTS_SHST_MASK   (3u << 2)
#define CSTS_SHST_DONE   (2u << 2)
#define SHUTDOWN_WAIT_MS 10000

/* Commands. */
#define ADMIN_CREATE_SQ   0x01
#define ADMIN_CREATE_CQ   0x05
#define ADMIN_GET_LOG     0x02              /* read-only: SMART, error log */
#define ADMIN_IDENTIFY    0x06
#define ADMIN_SET_FEATURES 0x09
#define FEATURE_APST      0x0C
#define IO_FLUSH          0x00
#define IO_WRITE          0x01
#define IO_READ           0x02

#define QUEUE_ENTRIES     64
#define BOUNCE_BYTES      NVME_MAX_TRANSFER /* 128 KiB per command at most */
#define BOUNCE_PAGES      (BOUNCE_BYTES / PAGE_SIZE)

/* Time limits (see WHEN THE SSD DOES NOT ANSWER). */
#define IO_TIMEOUT_MS     30000
#define ADMIN_TIMEOUT_MS  60000
#define READY_TIMEOUT_MIN_MS 1000           /* CAP.TO, at least this        */
#define RESETS_PER_WINDOW 3
#define RESET_WINDOW_MS   60000
#define RESETS_MAX        16                /* in all, then dead            */
/* What each reset keeps: admin and I/O queues (4 pages), the bounce
 * buffer, the PRP list - six allocations. */
#define KEPT_PER_RESET    6
#define KEPT_MAX          (KEPT_PER_RESET * RESETS_MAX)
#define APST_MAX_LATENCY_US 100000

/* Health (see HEALTH at the top). A healthy SSD answers GET LOG PAGE
 * within milliseconds; 5 s is generous and still far below the HPET
 * watchdog's 30 s (and the reads it holds up wait at most this long). */
#define HEALTH_TIMEOUT_MS  5000
#define HEALTH_BACKOFF_MS  300000           /* after one that was not answered */
#define HEALTH_FRESH_MS    1000             /* a reading is new for this long */
#define HEALTH_LOST_MAX    4                /* pages left to the controller   */

/* submit()'s answers besides an NVMe status (>= 0). */
#define SUBMIT_TIMEOUT    (-1)              /* no answer within the limit   */
#define SUBMIT_FAILED     (-2)              /* CSTS.CFS: the controller failed */
#define SUBMIT_GONE       (-3)              /* CSTS all ones: not on the bus */
#define SUBMIT_STOPPED    (-4)              /* the IOMMU stopped its DMA    */

/* An I/O helper's answer: the controller was reset, the command was not
 * done - do the whole transfer again (its data is in a new bounce buffer). */
#define AGAIN             1

struct command {
    uint8_t  opcode, flags;
    uint16_t id;
    uint32_t nsid;
    uint64_t reserved;
    uint64_t metadata;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
_Static_assert(sizeof(struct command) == 64, "NVMe commands are 64 bytes");

struct completion {
    uint32_t result, reserved;
    uint16_t sq_head, sq_id;
    uint16_t id;
    uint16_t status;                        /* bit 0: phase; bits 1-15: status */
};

struct queue {
    volatile struct command    *sq;
    volatile struct completion *cq;
    phys_addr_t sq_phys, cq_phys;
    uint16_t tail, head, id;
    uint16_t next_command;                  /* command IDs, per queue */
    uint8_t  phase;
    volatile uint32_t *sq_doorbell, *cq_doorbell;
    bool     irq;                           /* wait for its interrupt     */
    struct semaphore done;                  /* its interrupt came         */
};

struct kept {
    void  *virt;
    size_t bytes;
};

struct nvme {
    const struct pci_device *pci;           /* NULL: pretend hardware (tests) */
    char     label[24];                     /* "NVMe 02:00.0", for the log  */
    volatile uint8_t *regs;
    uint64_t regs_size;
    uint32_t ready_timeout_ms;              /* CAP.TO: becoming (not) ready */
    uint32_t io_timeout_ms, admin_timeout_ms;
    struct queue admin, io;
    /* One command at a time. Taken by every block operation, by the
     * health thread (a health query) and for good by nvme_shutdown -
     * never by nvme_describe. */
    struct mutex lock;
    bool     dead;                          /* no more commands (see top);
                                               written under `lock`, read
                                               atomically by nvme_describe */
    /* Set (atomically, without `lock`) by nvme_iommu_stopped: the IOMMU
     * stopped the device's DMA; 0, or an enum iommu_stop_reason. */
    int      iommu_stop;
    bool     shut_down;                     /* nvme_shutdown began (atomic) */
    uint8_t    *bounce;                     /* BOUNCE_BYTES, physically contiguous */
    phys_addr_t bounce_phys;
    uint64_t   *prp_list;                   /* one page */
    phys_addr_t prp_list_phys;
    uint32_t block_shift;                   /* 9 (512) or 12 (4096) */
    uint32_t max_blocks;                    /* per command */
    struct pci_msi msi;                     /* interrupts (pci_msi.h)     */
    bool     interrupts;                    /* messages on (else polled, every
                                               vector masked by INTMS)    */
    unsigned io_vector;                     /* the I/O queue's: 0 or 1    */
    unsigned io_cq_vectors;                 /* vectors when its completion
                                               queue was made with one; 0:
                                               made without interrupts    */
    uint32_t io_cq_flags;                   /* CREATE CQ's CDW11, kept for a
                                               reset to make it the same  */
    uint64_t commands, sleeps;              /* for the tests' figures     */
    /* Resets (see WHEN THE SSD DOES NOT ANSWER). */
    uint32_t resets;                        /* in all                     */
    uint32_t resets_in_window;
    uint64_t window_start_ms;
    struct kept kept[KEPT_MAX];             /* memory a reset kept        */
    uint32_t kept_count;
    /* Autonomous power state transitions, as set (nvme_apst_table). */
    bool     apst_on;
    uint64_t apst[NVME_APST_ENTRIES];
    struct block_device device;
    /* What Identify said, kept for the System Monitor (nvme_describe). */
    char     serial[21];
    char     firmware[9];
    uint16_t vendor, subsystem_vendor;
    uint16_t warning_temp_k, critical_temp_k;
    uint32_t version;
    /* The last health reading (log pages 0x02 and 0x01): the snapshot
     * nvme_describe copies, under health_lock (see HEALTH at the top). */
    uint8_t  smart[512];
    uint64_t error_count;
    bool     smart_valid, errlog_valid;
    int32_t  health_status;
    uint64_t health_ms;                     /* uptime of the last try; 0 never */
    bool     health_wanted;                 /* a reading was asked for     */
    bool     health_running;                /* the thread is reading       */
    bool     health_off;                    /* HEALTH_LOST_MAX reached     */
    bool     health_stop;                   /* the thread is to end (tests) */
    uint32_t health_test_pause_ms;          /* tests: a pause before `lock` */
    uint64_t health_retry_ms;               /* no new query before this    */
    uint64_t health_queries;                /* sent, for the tests         */
    struct thread *health_thread;           /* NULL: none (no memory)      */
    /* The health thread's own, under `lock`: */
    uint32_t health_timeout_ms, health_backoff_ms;
    uint8_t    *health_page;                /* GET LOG answers land here   */
    phys_addr_t health_page_phys;
    uint8_t    *health_lost[HEALTH_LOST_MAX];   /* left to the controller */
    uint32_t    health_lost_count;
};

/*
 * The health snapshots of every disk, the disks' listing for tests (the
 * fake one) and the health threads' requests: one spinlock. Held only to
 * copy a snapshot or flip a flag - never across a command.
 */
static struct spinlock health_lock = SPINLOCK_INIT("nvme health");
/* Woken on every request and every finished reading (health_lock). */
static struct wait_queue health_queue = WAIT_QUEUE_INIT(health_queue, "nvme health");

static struct nvme *first_disk;             /* for the tests              */

static size_t disk_count;

/* The disks that were set up, in order (nvme_describe's index). */
#define NVME_DISKS_MAX 8
static struct nvme *disks[NVME_DISKS_MAX];
static size_t disks_listed;
/* A pretend disk a test listed after the real ones (health_lock). */
static struct nvme *test_listed;

static inline uint32_t rd32(struct nvme *n, uint32_t offset)
{
    return *(volatile uint32_t *)(n->regs + offset);
}

static inline uint64_t rd64(struct nvme *n, uint32_t offset)
{
    return rd32(n, offset) | (uint64_t)rd32(n, offset + 4) << 32;
}

static inline void wr32(struct nvme *n, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)(n->regs + offset) = value;
}

static inline void wr64(struct nvme *n, uint32_t offset, uint64_t value)
{
    wr32(n, offset, (uint32_t)value);
    wr32(n, offset + 4, (uint32_t)(value >> 32));
}

static bool wait_ready(struct nvme *n, bool ready)
{
    uint64_t deadline = timer_deadline_ms(n->ready_timeout_ms);
    for (;;) {
        uint32_t csts = rd32(n, REG_CSTS);
        if (csts == CSTS_GONE)
            return false;                   /* the device is gone */
        if (((csts & CSTS_READY) != 0) == ready)
            return true;
        if (timer_ticks() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
}

/* Give a queue new memory (both halves: a page each) and start it empty.
 * (sq_phys and cq_phys are the addresses the CONTROLLER uses: mm/dma.h.)
 * Its semaphore and `irq` are set up once, in setup: an interrupt handler
 * may name the queue at any moment. */
static bool queue_memory(struct nvme *n, struct queue *q, uint16_t id)
{
    q->sq = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &q->sq_phys);
    q->cq = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &q->cq_phys);
    if (q->sq == NULL || q->cq == NULL) {
        dma_free_coherent((void *)q->sq, PAGE_SIZE);
        dma_free_coherent((void *)q->cq, PAGE_SIZE);
        q->sq = NULL;
        q->cq = NULL;
        return false;
    }
    q->tail = q->head = 0;
    q->phase = 1;
    q->id = id;
    uint32_t stride = 4u << ((rd64(n, REG_CAP) >> 32) & 0xF);
    q->sq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * id) * stride);
    q->cq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * id + 1) * stride);
    return true;
}

/* Has the controller failed or left the bus, or did the IOMMU stop it?
 * SUBMIT_STOPPED, SUBMIT_GONE, SUBMIT_FAILED or 0. */
static int controller_trouble(struct nvme *n)
{
    if (__atomic_load_n(&n->iommu_stop, __ATOMIC_ACQUIRE) != 0)
        return SUBMIT_STOPPED;
    uint32_t csts = rd32(n, REG_CSTS);
    if (csts == CSTS_GONE)
        return SUBMIT_GONE;
    if (csts & CSTS_FATAL)
        return SUBMIT_FAILED;
    return 0;
}

/* Submit one command and wait for its answer, at most `limit_ms`.
 * Returns the status (0 = success), or SUBMIT_TIMEOUT / SUBMIT_FAILED /
 * SUBMIT_GONE / SUBMIT_STOPPED. Lock held (or setup). */
static int submit_within(struct nvme *n, struct queue *q, struct command *c, uint32_t *result,
                         uint32_t limit_ms)
{
    c->id = ++q->next_command;
    volatile struct command *slot = &q->sq[q->tail];
    memcpy((void *)slot, c, sizeof *c);
    q->tail = (uint16_t)((q->tail + 1) % QUEUE_ENTRIES);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* Interrupts of earlier commands that were seen by spinning: forget
     * them, so the wait below sleeps for this command's. */
    while (semaphore_trydown(&q->done))
        ;
    *q->sq_doorbell = q->tail;
    n->commands++;

    uint64_t deadline = timer_deadline_ms(limit_ms);
    uint32_t spins = 0;
    for (;;) {
        volatile struct completion *e = &q->cq[q->head];
        uint16_t status = e->status;
        if ((status & 1) == q->phase) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            uint16_t id = e->id;
            if (result != NULL)
                *result = e->result;
            if (++q->head == QUEUE_ENTRIES) {
                q->head = 0;
                q->phase ^= 1;
            }
            *q->cq_doorbell = q->head;
            if (id == c->id)
                return status >> 1;
            /* A stale answer (a command of before a reset cannot answer
             * here: its queue was replaced): skip it - but within the
             * same time limit, or a device that keeps posting answers to
             * other commands would hold us here for ever. */
            if (timer_ticks() >= deadline)
                return SUBMIT_TIMEOUT;
            continue;
        }
        uint64_t now = timer_ticks();
        if (now >= deadline)
            return SUBMIT_TIMEOUT;
        if (q->irq) {
            /* A short spin for the quick ones, then sleep until the
             * interrupt (10 ms at most: a lost one only costs time). */
            if (++spins < 500) {
                cpu_relax();
                continue;
            }
        } else if (++spins < 50000) {
            /* Most commands finish within microseconds, a big read in a
             * few hundred: spin first (a sleep costs a whole millisecond). */
            cpu_relax();
            continue;
        }
        /* About to sleep: is the controller still there and well, and
         * not stopped by the IOMMU? A failed or stopped one never
         * answers; waiting out the limit would only hold the lock. (Once
         * per sleep: a register read is a round trip over PCIe, too slow
         * for every spin. nvme_iommu_stopped wakes the sleep below.) */
        int trouble = controller_trouble(n);
        if (trouble < 0)
            return trouble;
        n->sleeps++;
        if (q->irq) {
            uint64_t wait = deadline - now < 10 ? deadline - now : 10;
            (void)semaphore_down_timeout(&q->done, wait);
        } else {
            thread_sleep_ms(1);
        }
    }
}

/* submit_within with the queue's usual limit (see the time limits). */
static int submit(struct nvme *n, struct queue *q, struct command *c, uint32_t *result)
{
    return submit_within(n, q, c, result,
                         q == &n->admin ? n->admin_timeout_ms : n->io_timeout_ms);
}

/* ---- interrupts ------------------------------------------------------- */

/* MSI-X: one vector per queue. */
static void queue_interrupt(void *context)
{
    struct queue *q = context;
    semaphore_up(&q->done);
}

/* MSI: one vector for both queues. */
static void shared_interrupt(void *context)
{
    struct nvme *n = context;
    semaphore_up(&n->admin.done);
    semaphore_up(&n->io.done);
}

static int admin_identify(struct nvme *n, uint32_t cns, uint32_t nsid);

/* The proof: Identify (harmless, read-only) makes the admin queue's
 * vector fire. Plain MSI is masked by INTMS until cleared (MSI-X ignores
 * both registers, and must not be sent them). */
static bool prove_admin(void *context)
{
    struct nvme *n = context;
    if (n->msi.mode == PCI_MSI_MSI)
        wr32(n, REG_INTMC, 0xFFFFFFFFu);
    int status = admin_identify(n, 1, 0);
    /* No answer at all: the Identify may still finish later, into the
     * bounce buffer the next command uses - during setup the disk is
     * simply not used (audit 2). */
    if (status < 0)
        __atomic_store_n(&n->dead, true, __ATOMIC_RELEASE);
    return status == 0;
}

/* Switch to interrupts if they work; else (or with msi=off) poll as
 * before, with every vector masked in the controller. The admin queue
 * exists, the I/O queue may. Lock held or setup. True: interrupts on. */
static bool interrupts_setup(struct nvme *n)
{
    struct pci_msi_request r = {
        .name = n->label, .vectors = 2, .min_vectors = 1,
        .allow_msix = true, .allow_msi = true,
        .handlers = { queue_interrupt, queue_interrupt },
        .contexts = { &n->admin, &n->io },
        .labels = { "admin", "I/O" },
        .cpu = -1,
        .prove = prove_admin, .prove_context = n, .prove_vector = 0,
    };
    /* Plain MSI has one vector for both queues. */
    struct pci_msi_caps caps;
    if (pci_msi_caps(n->pci, &caps) && caps.msix_at == 0) {
        r.vectors = 1;
        r.handlers[0] = shared_interrupt;
        r.contexts[0] = n;
        r.labels[0] = NULL;
    }
    const char *why;
    int err = pci_msi_enable(&n->msi, n->pci, &r, &why);
    if (err < 0) {
        wr32(n, REG_INTMS, 0xFFFFFFFFu);
        n->interrupts = false;
        if (err == -ENODEV)
            klog_detail("%s: polled (%s)", n->label, why);
        else
            klog_warn("%s: no interrupts (%s); polled as before", n->label, why);
        return false;
    }
    n->admin.irq = true;
    n->interrupts = true;
    return true;
}

/* Point the command at `bytes` of the bounce buffer (PRP1, PRP2/list). */
static void set_data(struct nvme *n, struct command *c, size_t bytes)
{
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    KASSERT(pages <= BOUNCE_PAGES);
    c->prp1 = n->bounce_phys;
    if (pages <= 1)
        c->prp2 = 0;
    else if (pages == 2)
        c->prp2 = n->bounce_phys + PAGE_SIZE;
    else {
        for (size_t i = 1; i < pages; i++)
            n->prp_list[i - 1] = n->bounce_phys + i * PAGE_SIZE;
        c->prp2 = n->prp_list_phys;
    }
}

static int admin_identify(struct nvme *n, uint32_t cns, uint32_t nsid)
{
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_IDENTIFY;
    c.nsid = nsid;
    c.cdw10 = cns;
    set_data(n, &c, PAGE_SIZE);
    return submit(n, &n->admin, &c, NULL);
}

/* ---- starting the controller, and starting it again ------------------- */

/*
 * CC.EN off, wait until it is not ready; new admin queues (in n->admin),
 * CC.EN on, wait until ready and not failed; then a new bounce buffer, PRP
 * list and I/O queue memory. Whatever these pointed to before is the
 * caller's (setup: nothing; a reset: kept). Lock held or setup.
 */
static bool controller_enable(struct nvme *n)
{
    wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_ENABLE);
    if (!wait_ready(n, false))
        return false;
    if (!queue_memory(n, &n->admin, 0))
        return false;
    wr32(n, REG_AQA, (QUEUE_ENTRIES - 1) << 16 | (QUEUE_ENTRIES - 1));
    wr64(n, REG_ASQ, n->admin.sq_phys);
    wr64(n, REG_ACQ, n->admin.cq_phys);
    wr32(n, REG_CC, CC_QUEUE_ENTRY_SIZES | CC_ENABLE);
    if (!wait_ready(n, true) || (rd32(n, REG_CSTS) & CSTS_FATAL)) {
        klog_warn("%s: the controller didn't start", n->label);
        return false;
    }
    n->bounce = dma_alloc_coherent(n->pci, BOUNCE_BYTES, 0, &n->bounce_phys);
    n->prp_list = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &n->prp_list_phys);
    if (n->bounce == NULL || n->prp_list == NULL)
        return false;
    return queue_memory(n, &n->io, 1);
}

/* The I/O queue pair: completion queue first, then submission. */
static bool create_io_queues(struct nvme *n)
{
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_CREATE_CQ;
    c.prp1 = n->io.cq_phys;
    c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | 1;
    c.cdw11 = n->io_cq_flags;
    if (submit(n, &n->admin, &c, NULL) != 0)
        return false;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_CREATE_SQ;
    c.prp1 = n->io.sq_phys;
    c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | 1;
    c.cdw11 = 1u << 16 | 1;                 /* completion queue 1, contiguous */
    return submit(n, &n->admin, &c, NULL) == 0;
}

/* Hand the controller n->apst (Set Features, APST enabled). Lock held or
 * setup. 0, an NVMe status, or a SUBMIT_* failure. */
static int apst_send(struct nvme *n)
{
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_SET_FEATURES;
    c.cdw10 = FEATURE_APST;
    c.cdw11 = 1;                            /* APSTE */
    memset(n->bounce, 0, PAGE_SIZE);
    memcpy(n->bounce, n->apst, sizeof n->apst);
    set_data(n, &c, sizeof n->apst);
    return submit(n, &n->admin, &c, NULL);
}

/* Remember an allocation a reset leaves to the controller (see top). */
static void keep(struct nvme *n, void *virt, size_t bytes)
{
    if (virt == NULL)
        return;
    KASSERT(n->kept_count < KEPT_MAX);      /* RESETS_MAX bounds the resets */
    n->kept[n->kept_count].virt = virt;
    n->kept[n->kept_count].bytes = bytes;
    n->kept_count++;
}

/*
 * The controller did not answer in time, or failed (CSTS.CFS): reset it
 * and set it up again as at boot (see WHEN THE SSD DOES NOT ANSWER).
 * Lock held. True if it works again; false: the disk is dead now.
 */
static bool controller_reset(struct nvme *n, const char *why)
{
    uint64_t now = timer_uptime_ms();
    if (n->resets_in_window == 0 || now - n->window_start_ms > RESET_WINDOW_MS) {
        n->window_start_ms = now;
        n->resets_in_window = 0;
    }
    if (n->resets >= RESETS_MAX || n->resets_in_window >= RESETS_PER_WINDOW) {
        __atomic_store_n(&n->dead, true, __ATOMIC_RELEASE);
        klog_fail("%s: %s again (%u resets so far); the SSD is no longer used",
                  n->device.name, why, n->resets);
        return false;
    }
    n->resets++;
    n->resets_in_window++;
    klog_warn("%s: %s; resetting the controller (reset %u)", n->device.name, why, n->resets);
    keep(n, (void *)n->admin.sq, PAGE_SIZE);
    keep(n, (void *)n->admin.cq, PAGE_SIZE);
    keep(n, (void *)n->io.sq, PAGE_SIZE);
    keep(n, (void *)n->io.cq, PAGE_SIZE);
    keep(n, n->bounce, BOUNCE_BYTES);
    keep(n, n->prp_list, PAGE_SIZE);
    n->admin.sq = n->io.sq = NULL;
    n->admin.cq = n->io.cq = NULL;
    n->bounce = NULL;
    n->prp_list = NULL;

    bool ok = controller_enable(n);
    /* A reset clears INTMS: polled, every vector is masked again (with
     * plain MSI they stay unmasked, as prove_admin left them; MSI-X must
     * not be sent INTMS at all). */
    if (ok && !n->interrupts)
        wr32(n, REG_INTMS, 0xFFFFFFFFu);
    ok = ok && create_io_queues(n);
    if (ok && n->apst_on) {
        /* Features are not kept across a reset: power states again. */
        int status = apst_send(n);
        if (status != 0) {
            n->apst_on = false;
            klog_warn("%s: power state table refused after the reset (status %d)",
                      n->device.name, status);
            ok = status >= 0;
        }
    }
    if (!ok) {
        __atomic_store_n(&n->dead, true, __ATOMIC_RELEASE);
        klog_fail("%s: the controller did not start again; the SSD is no longer used",
                  n->device.name);
        return false;
    }
    klog_ok("%s: the controller works again after the reset", n->device.name);
    return true;
}

/*
 * submit() said SUBMIT_*: decide. Gone: dead. Otherwise reset; AGAIN if
 * that worked (the caller does its whole transfer again), -EIO if not.
 */
static int command_trouble(struct nvme *n, int failure, const char *what)
{
    if (failure == SUBMIT_STOPPED) {
        /* Bus mastering is forbidden for the rest of the boot: a reset
         * would only time out. nvme_iommu_stopped said why already. */
        __atomic_store_n(&n->dead, true, __ATOMIC_RELEASE);
        return -EIO;
    }
    if (failure == SUBMIT_GONE) {
        __atomic_store_n(&n->dead, true, __ATOMIC_RELEASE);
        klog_fail("%s: the SSD is gone from the bus (its registers read all ones); "
                  "it is no longer used", n->device.name);
        return -EIO;
    }
    char why[64];
    ksnprintf(why, sizeof why, failure == SUBMIT_FAILED ? "the controller failed during %s"
              : "no answer to %s", what);
    return controller_reset(n, why) ? AGAIN : -EIO;
}

/* ---- block I/O -------------------------------------------------------- */

/* Read or write whole device blocks through the bounce buffer. 0, -EIO,
 * or AGAIN (the controller was reset: nothing was done). Lock held. */
static int io_blocks(struct nvme *n, bool write, uint64_t block, uint32_t count)
{
    if (n->dead)
        return -EIO;
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = write ? IO_WRITE : IO_READ;
    c.nsid = 1;
    c.cdw10 = (uint32_t)block;
    c.cdw11 = (uint32_t)(block >> 32);
    c.cdw12 = count - 1;
    set_data(n, &c, (size_t)count << n->block_shift);
    int status = submit(n, &n->io, &c, NULL);
    if (status < 0)
        return command_trouble(n, status, write ? "a write" : "a read");
    if (status != 0) {
        klog_warn("%s: %s at block %lu failed (status 0x%x)", n->device.name,
                  write ? "write" : "read", block, status);
        return -EIO;
    }
    power_activity_io(HWINFO_ACT_NVME_COMMANDS, HWINFO_ACT_NVME_BYTES, (uint64_t)count << n->block_shift);
    return 0;
}

/* One command's worth of a transfer: `blocks` device blocks from `block`,
 * `sectors` of them the caller's (from `skip` sectors in). A partial
 * block written is read first (read-modify-write). 0, -EIO or AGAIN. */
static int transfer_piece(struct nvme *n, bool write, uint64_t block, uint32_t blocks,
                          uint32_t skip, size_t sectors, void *read_buffer,
                          const void *write_buffer)
{
    uint32_t per_block = 1u << (n->block_shift - 9);
    size_t bytes = sectors * SECTOR_SIZE;
    int err;
    if (write) {
        if (skip != 0 || (skip + sectors) % per_block != 0) {
            err = io_blocks(n, false, block, blocks);
            if (err != 0)
                return err;
        }
        memcpy(n->bounce + skip * SECTOR_SIZE, write_buffer, bytes);
        return io_blocks(n, true, block, blocks);
    }
    err = io_blocks(n, false, block, blocks);
    if (err == 0)
        memcpy(read_buffer, n->bounce + skip * SECTOR_SIZE, bytes);
    return err;
}

/* The block layer's 512-byte sectors -> device blocks. */
static int nvme_transfer(struct block_device *dev, uint64_t lba, size_t count,
                         void *read_buffer, const void *write_buffer)
{
    struct nvme *n = dev->driver_data;
    bool write = write_buffer != NULL;
    uint32_t per_block = 1u << (n->block_shift - 9);        /* sectors per block */
    mutex_lock(&n->lock);
    int err = 0;
    while (count > 0 && err == 0) {
        uint64_t block = lba / per_block;
        uint32_t skip = (uint32_t)(lba % per_block);         /* sectors */
        uint64_t blocks = (skip + count + per_block - 1) / per_block;
        if (blocks > n->max_blocks)
            blocks = n->max_blocks;
        size_t sectors = (size_t)blocks * per_block - skip;
        if (sectors > count)
            sectors = count;
        /* After a reset the piece is done once more, from the start: its
         * data was in the old bounce buffer. Once: controller_reset
         * itself gives up on an SSD that keeps failing. */
        err = transfer_piece(n, write, block, (uint32_t)blocks, skip, sectors,
                             read_buffer, write_buffer);
        if (err == AGAIN)
            err = transfer_piece(n, write, block, (uint32_t)blocks, skip, sectors,
                                 read_buffer, write_buffer);
        if (err == AGAIN)
            err = -EIO;
        size_t bytes = sectors * SECTOR_SIZE;
        if (write)
            write_buffer = (const uint8_t *)write_buffer + bytes;
        else
            read_buffer = (uint8_t *)read_buffer + bytes;
        lba += sectors;
        count -= sectors;
    }
    mutex_unlock(&n->lock);
    return err;
}

static int nvme_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return nvme_transfer(dev, lba, count, buffer, NULL);
}

static int nvme_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    /* Without "nvme=rw" the SSD (with Windows on it) is never written.
     * The block layer refuses already; refusing here too means no bug
     * above the driver - a cache flush, a file system writing directly -
     * can get a write to the hardware. */
    if (dev->read_only)
        return -EROFS;
    return nvme_transfer(dev, lba, count, NULL, buffer);
}

static int nvme_flush(struct block_device *dev)
{
    struct nvme *n = dev->driver_data;
    mutex_lock(&n->lock);
    int result = -EIO;
    for (int attempt = 0; attempt < 2 && !n->dead; attempt++) {
        struct command c;
        memset(&c, 0, sizeof c);
        c.opcode = IO_FLUSH;
        c.nsid = 1;
        int status = submit(n, &n->io, &c, NULL);
        if (status >= 0) {
            result = status == 0 ? 0 : -EIO;
            break;
        }
        /* Reset: the flush is sent again (to the new queues). */
        if (command_trouble(n, status, "a cache flush") != AGAIN)
            break;
    }
    mutex_unlock(&n->lock);
    return result;
}

/*
 * The power is about to go: the "normal shutdown" notification. This is
 * a controller register, not a write to the media: the drive finishes its
 * own housekeeping and records a clean power-off instead of an "unsafe
 * shutdown".
 *
 * The lock is taken and NEVER given back, and the disk marked dead. That
 * is on purpose: after CC.SHN the controller must not be sent commands
 * (NVMe 1.4, 7.6.2), and block_shutdown_all is the last thing before the
 * power goes. A thread that still tried a read - a program not yet
 * stopped, a late writeback - waits on the lock until the power is gone
 * instead of reaching a controller that is shutting down. (The block
 * layer calls this once per disk, from one thread. The one thing it waits
 * for that needs this lock is a health reading already under way, and it
 * waits for that before taking the lock, bounded.)
 */
static int nvme_shutdown(struct block_device *dev)
{
    struct nvme *n = dev->driver_data;
    /* First, before the lock: the health thread asks for no reading
     * from now on, and nvme_describe answers from the snapshot. */
    __atomic_store_n(&n->shut_down, true, __ATOMIC_RELEASE);
    /* A reading already under way may have passed the thread's shut_down
     * check and be on its way to `lock`: taken here first and kept, the
     * thread would wait on it for ever (the hung-thread report at power-
     * off; fresh review of K1049). So let it finish first - it is bounded
     * by the health limit, after whatever block operation holds the lock
     * now - and only then take the lock. No new reading can start:
     * health_due refuses once shut_down is set, and health_running is
     * set with health_lock held, so it is seen here. */
    uint64_t flags = spin_lock_irqsave(&health_lock);
    uint64_t wait_until = timer_deadline_ms(SHUTDOWN_WAIT_MS + 2 * HEALTH_TIMEOUT_MS);
    while (n->health_running) {
        if (wait_queue_wait(&health_queue, &health_lock, wait_until) == -ETIMEDOUT) {
            klog_warn("%s: its health reading did not end before the shutdown", dev->name);
            break;
        }
    }
    spin_unlock_irqrestore(&health_lock, flags);
    mutex_lock(&n->lock);
    __atomic_store_n(&n->dead, true, __ATOMIC_RELEASE);     /* no more commands */
    uint32_t cc = rd32(n, REG_CC);
    if (cc == 0xFFFFFFFFu || !(cc & CC_ENABLE))
        return -EIO;
    wr32(n, REG_CC, (cc & ~CC_SHN_MASK) | CC_SHN_NORMAL);
    uint64_t deadline = timer_deadline_ms(SHUTDOWN_WAIT_MS);
    for (;;) {
        uint32_t csts = rd32(n, REG_CSTS);
        if (csts == CSTS_GONE)
            return -EIO;
        if ((csts & CSTS_SHST_MASK) == CSTS_SHST_DONE)
            return 0;
        if (timer_ticks() >= deadline) {
            kprintf("[warn] %s: no answer to the shutdown notice\n", dev->name);
            return -ETIMEDOUT;
        }
        thread_sleep_ms(1);
    }
}

static const struct block_ops nvme_ops = {
    .read = nvme_read,
    .write = nvme_write,
    .flush = nvme_flush,
    .shutdown = nvme_shutdown,
};

/* "512 GB"-style sizes for the log: GiB, or MiB below 1 GiB. */
static void format_size(uint64_t bytes, char *out, size_t size)
{
    if (bytes >= (1ull << 30))
        ksnprintf(out, size, "%lu GiB", bytes >> 30);
    else
        ksnprintf(out, size, "%lu MiB", bytes >> 20);
}

/* ---- setting a controller up ------------------------------------------ */

/* Allocate a disk for registers at `regs` (pci: NULL for pretend
 * hardware), with its locks and queue semaphores; check CAP. NULL with
 * a log line if the controller can't be used. */
static struct nvme *nvme_new(const struct pci_device *pci, volatile uint8_t *regs,
                             uint64_t regs_size, const char *label)
{
    struct nvme *n = kzalloc(sizeof *n);
    if (n == NULL)
        return NULL;
    n->pci = pci;
    n->regs = regs;
    n->regs_size = regs_size;
    strlcpy(n->label, label, sizeof n->label);
    strlcpy(n->device.name, label, sizeof n->device.name);
    mutex_init(&n->lock, "nvme");
    semaphore_init(&n->admin.done, 0, "nvme queue");
    semaphore_init(&n->io.done, 0, "nvme queue");
    n->io_timeout_ms = IO_TIMEOUT_MS;
    n->admin_timeout_ms = ADMIN_TIMEOUT_MS;

    uint64_t cap = rd64(n, REG_CAP);
    /* CAP.TO (500 ms units, up to 127.5 s): how long the controller may
     * take to become ready or not ready - for those waits only. */
    n->ready_timeout_ms = (uint32_t)((cap >> 24) & 0xFF) * 500;
    if (n->ready_timeout_ms < READY_TIMEOUT_MIN_MS)
        n->ready_timeout_ms = READY_TIMEOUT_MIN_MS;
    if (((cap >> 48) & 0xF) != 0) {
        klog_warn("%s: needs pages bigger than 4 KiB", label);
        kfree(n);
        return NULL;
    }
    uint32_t max_entries = (uint32_t)(cap & 0xFFFF) + 1;
    if (max_entries < QUEUE_ENTRIES) {
        klog_warn("%s: queues of %u entries at most", label, max_entries);
        kfree(n);
        return NULL;
    }
    /* The doorbells are at 0x1000 + k * stride, and we ring four of them
     * (admin and I/O queue, each a submission and a completion doorbell).
     * The stride comes from the device (up to 128 KiB): every doorbell
     * must lie inside the registers we mapped. */
    uint64_t stride = 4ull << ((cap >> 32) & 0xF);
    if (0x1000 + 3 * stride + 4 > regs_size) {
        klog_warn("%s: doorbells (stride %lu) outside its registers", label, stride);
        kfree(n);
        return NULL;
    }
    return n;
}

/* Identify the controller and namespace 1 (into n), after
 * controller_enable. False with a log line if the disk can't be used. */
static bool identify(struct nvme *n, struct nvme_controller_id *id)
{
    if (admin_identify(n, 1, 0) != 0)
        return false;
    nvme_parse_identify_controller(n->bounce, id);
    strlcpy(n->serial, id->serial, sizeof n->serial);
    random_seed_note_disk('n', n->serial);    /* the seed's machine tie (K472) */
    strlcpy(n->firmware, id->firmware, sizeof n->firmware);
    strlcpy(n->device.model, id->model, sizeof n->device.model);
    n->vendor = id->vendor;
    n->subsystem_vendor = id->subsystem_vendor;
    n->warning_temp_k = id->warning_temp_k;
    n->critical_temp_k = id->critical_temp_k;

    if (admin_identify(n, 0, 1) != 0)
        return false;
    struct nvme_namespace_id ns;
    if (nvme_parse_identify_namespace(n->bounce, &ns) < 0) {
        klog_warn("%s: namespace 1 is not used: %s", n->label, ns.why);
        return false;
    }
    n->block_shift = ns.block_shift;
    n->max_blocks = id->max_transfer >> n->block_shift;
    n->device.sectors = ns.blocks << (n->block_shift - 9);
    return true;
}

/* Power states (see POWER at the top). Lock held or setup. */
static void apst_setup(struct nvme *n, const struct nvme_controller_id *id)
{
    if (!id->apst)
        return;
    if (boot_cmdline_has("nvme.apst=off")) {
        klog_detail("%s: power state transitions left as they were (nvme.apst=off)",
                    n->device.name);
        return;
    }
    uint32_t used = nvme_apst_table(id, APST_MAX_LATENCY_US, n->apst);
    if (used == 0) {
        klog_detail("%s: no power state worth entering by itself", n->device.name);
        return;
    }
    int status = apst_send(n);
    if (status < 0) {
        (void)command_trouble(n, status, "the power state table");
        return;
    }
    if (status != 0) {
        klog_warn("%s: power state table refused (status 0x%x)", n->device.name, status);
        return;
    }
    n->apst_on = true;
    uint32_t deepest = (uint32_t)(n->apst[0] >> 3) & 0x1F;
    klog_detail("%s: idle power states on (deepest PS%u after %lu ms idle)", n->device.name,
                deepest, (unsigned long)(n->apst[0] >> 8));
}

/* Give back what a setup that failed allocated: the controller is off
 * (CC.EN 0 and not ready) or never had their addresses. */
static void free_memory(struct nvme *n)
{
    dma_free_coherent((void *)n->admin.sq, PAGE_SIZE);
    dma_free_coherent((void *)n->admin.cq, PAGE_SIZE);
    dma_free_coherent((void *)n->io.sq, PAGE_SIZE);
    dma_free_coherent((void *)n->io.cq, PAGE_SIZE);
    dma_free_coherent(n->bounce, BOUNCE_BYTES);
    dma_free_coherent(n->prp_list, PAGE_SIZE);
    n->admin.sq = n->io.sq = NULL;
    n->admin.cq = n->io.cq = NULL;
    n->bounce = NULL;
    n->prp_list = NULL;
}

static bool health_start(struct nvme *n);
static void nvme_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                               void *context);

static bool setup(const struct pci_device *pci)
{
    const struct pci_bar *bar = &pci->bars[0];
    if (bar->is_io || bar->address == 0 || bar->size < 0x2000)
        return false;
    char label[24];
    ksnprintf(label, sizeof label, "NVMe %02x:%02x.%u", pci->bus, pci->slot, pci->function);
    volatile uint8_t *regs = vmm_map_physical(bar->address, bar->size,
                                              VMM_WRITE | VMM_UNCACHED);
    if (regs == NULL)
        return false;
    pci_enable(pci, true);
    struct nvme *n = nvme_new(pci, regs, bar->size, label);
    if (n == NULL)
        return false;                       /* (the mapping stays: a few pages) */
    /* Told at once if the IOMMU stops its DMA (K1050). -ENODEV: no IOMMU
     * guards it - nothing to hear of. */
    (void)iommu_on_stop(pci, nvme_iommu_stopped, n);

    /* Turn it off, give it the admin queues, turn it on. (MSI-X on but
     * held back first: see pci_msi_prepare.) */
    pci_msi_prepare(pci);
    struct nvme_controller_id *id = kmalloc(sizeof *id);
    if (id == NULL || !controller_enable(n))
        goto fail;

    /* Interrupts, if they prove themselves; else polling (pci_enable
     * already keeps INTx off: K66; interrupts_setup masks the vectors). */
    bool interrupts = interrupts_setup(n);
    if (n->dead)
        goto fail;
    n->io_vector = interrupts && n->msi.count >= 2 ? 1 : 0;

    if (!identify(n, id))
        goto fail;
    /* Physically contiguous; with interrupts: enabled, on io_vector. */
    n->io_cq_flags = 1u | (interrupts ? 2u | n->io_vector << 16 : 0);
    if (!create_io_queues(n))
        goto fail;

    /* Named before the first read below, so its warnings say which disk. */
    ksnprintf(n->device.name, sizeof n->device.name, "nvme%lu", (uint64_t)disk_count);

    /* The I/O queue's interrupt proves itself with a read of block 0
     * (reading only: the disk may hold another system). */
    if (interrupts) {
        uint64_t before = pci_msi_count(&n->msi, n->io_vector);
        if (io_blocks(n, false, 0, 1) == 0) {
            uint64_t deadline = timer_uptime_ms() + 100;
            while (pci_msi_count(&n->msi, n->io_vector) == before &&
                   timer_uptime_ms() <= deadline)
                thread_sleep_ms(1);
        }
        n->io.irq = pci_msi_count(&n->msi, n->io_vector) != before;
        if (n->io.irq)
            n->io_cq_vectors = n->msi.count;
        if (!n->io.irq)
            klog_warn("%s: the I/O queue's interrupt did not arrive; that queue is polled",
                      label);
    }
    if (n->dead)
        goto fail;
    apst_setup(n, id);
    if (n->dead)
        goto fail;

    struct block_device *d = &n->device;
    d->read_only = !boot_cmdline_has("nvme=rw");
    if (d->read_only)
        strlcpy(d->read_only_reason, "started without the boot option nvme=rw",
                sizeof d->read_only_reason);
    d->bus = BLOCK_BUS_NVME;
    d->ops = &nvme_ops;
    d->driver_data = n;
    if (block_register(d) < 0)
        goto fail;
    kfree(id);
    disk_count++;
    uint32_t version = rd32(n, REG_VS);
    n->version = version;
    (void)health_start(n);                  /* (without: health says -ENOMEM) */
    /* Published last: nvme_describe (the watchdog, on another CPU) reads
     * disks[i] only below disks_listed. Under health_lock: a pretend
     * disk listed by a test sits just past the real ones. */
    uint64_t flags = spin_lock_irqsave(&health_lock);
    if (disks_listed < NVME_DISKS_MAX && test_listed == NULL) {
        disks[disks_listed] = n;
        __atomic_store_n(&disks_listed, disks_listed + 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&health_lock, flags);
    char size[16];
    format_size(d->sectors * SECTOR_SIZE, size, sizeof size);
    klog_ok("NVMe %u.%u SSD at %02x:%02x.%u: %s \"%s\", %s%s", version >> 16,
            (version >> 8) & 0xFF, pci->bus, pci->slot, pci->function, d->name, d->model,
            size, d->read_only ? ", read-only (boot option nvme=rw to write)" : "");
    if (n->block_shift != 9)
        klog_detail("%u-byte blocks", 1u << n->block_shift);
    if (interrupts) {
        char how[80];
        pci_msi_describe(&n->msi, how, sizeof how);
        klog_detail("%s: interrupts by %s%s", d->name, how,
                    n->io.irq ? "" : " (I/O queue polled)");
    }
    if (first_disk == NULL)
        first_disk = n;
    if (block_scan_partitions(d) > 0)
        block_log_partitions(d);
    return true;

fail:
    /* Leave the controller off; the memory is a few pages, kept (the
     * controller had their addresses and may not have stopped). The
     * interrupts go first: the vectors' handlers point into n. */
    kfree(id);
    (void)iommu_on_stop(pci, NULL, NULL);
    n->admin.irq = n->io.irq = false;
    pci_msi_disable(&n->msi);
    pci_msi_unprepare(pci);
    wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_ENABLE);
    return false;
}

/* ----------------------------------------------------- health (read) -- */

/*
 * GET LOG PAGE (admin opcode 0x02), one page of it into the health page
 * (`bytes` <= 4096: one PRP), with the short health limit. Read-only by
 * definition - it changes nothing on the disk (the "retain asynchronous
 * event" bit is left 0, which only matters for event logs we never read).
 * `dwords` - 1 goes in NUMDL. Lock held. Returns 0, an NVMe status, or a
 * SUBMIT_* failure.
 */
static int health_get_log(struct nvme *n, uint8_t page, uint32_t bytes)
{
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_GET_LOG;
    c.nsid = 0xFFFFFFFFu;                   /* the whole controller */
    c.cdw10 = ((bytes / 4 - 1) & 0xFFFF) << 16 | page;
    c.prp1 = n->health_page_phys;
    c.prp2 = 0;
    __atomic_add_fetch(&n->health_queries, 1, __ATOMIC_RELAXED);
    return submit_within(n, &n->admin, &c, NULL, n->health_timeout_ms);
}

/* What one health query found, published by health_publish. */
struct health_reading {
    uint8_t  smart[512];
    uint64_t error_count;
    bool     smart_valid, errlog_valid;
    int32_t  status;
    bool     back_off;                      /* not answered: wait before the next */
    bool     give_up;                       /* ... and HEALTH_LOST_MAX reached    */
};

/*
 * A health query that failed without an NVMe status: decide, WITHOUT a
 * reset (see HEALTH at the top). Gone or stopped: the disk is dead, as
 * for any command (that spends no reset either). Otherwise - no answer,
 * or the controller reports a failure - the page may still be written by
 * the controller: it is left to it, and the next query waits.
 */
static void health_trouble(struct nvme *n, int failure, struct health_reading *r)
{
    r->smart_valid = r->errlog_valid = false;
    if (failure == SUBMIT_GONE || failure == SUBMIT_STOPPED) {
        (void)command_trouble(n, failure, "a health query");
        r->status = -EIO;
        return;
    }
    r->status = failure == SUBMIT_TIMEOUT ? -ETIMEDOUT : -EIO;
    r->back_off = true;
    KASSERT(n->health_lost_count < HEALTH_LOST_MAX);    /* health_off stops before */
    n->health_lost[n->health_lost_count++] = n->health_page;
    n->health_page = NULL;
    r->give_up = n->health_lost_count >= HEALTH_LOST_MAX;
    klog_warn("%s: %s a health query within %u ms; health is %s (no reset: only reads "
              "and writes decide one)", n->device.name,
              failure == SUBMIT_TIMEOUT ? "no answer to" : "the controller failed during",
              n->health_timeout_ms, r->give_up ? "not read again this boot"
                                               : "read again after a pause");
}

/* Read the two health pages into `r`. Lock held (the health thread). */
static void health_read(struct nvme *n, struct health_reading *r)
{
    memset(r, 0, sizeof *r);
    if (n->dead) {
        r->status = -EIO;
        return;
    }
    if (n->health_page == NULL) {
        n->health_page = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &n->health_page_phys);
        if (n->health_page == NULL) {
            r->status = -ENOMEM;
            return;
        }
    }
    int status = health_get_log(n, 0x02, 512);
    if (status < 0) {
        health_trouble(n, status, r);
        return;
    }
    r->status = status;
    r->smart_valid = status == 0;
    if (status == 0)
        memcpy(r->smart, n->health_page, sizeof r->smart);
    /* The newest error log entry: its first 8 bytes are the error count. */
    status = health_get_log(n, 0x01, 64);
    if (status < 0) {
        /* The SMART page did arrive (already copied out); only the
         * error count is lost, and the status says why. */
        bool smart = r->smart_valid;
        health_trouble(n, status, r);
        r->smart_valid = smart;
        return;
    }
    r->errlog_valid = status == 0;
    if (status == 0)
        memcpy(&r->error_count, n->health_page, 8);
}

/* The reading becomes the snapshot. */
static void health_publish(struct nvme *n, const struct health_reading *r)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&health_lock);
    if (r->smart_valid)
        memcpy(n->smart, r->smart, sizeof n->smart);
    n->smart_valid = r->smart_valid;
    if (r->errlog_valid)
        n->error_count = r->error_count;
    n->errlog_valid = r->errlog_valid;
    n->health_status = r->status;
    n->health_ms = now ? now : 1;
    if (r->back_off)
        n->health_retry_ms = now + n->health_backoff_ms;
    if (r->give_up)
        n->health_off = true;
    n->health_running = false;
    wait_queue_wake_all(&health_queue);
    spin_unlock_irqrestore(&health_lock, flags);
}

/*
 * The disk's health thread: sleeps (idle: not a hung thread) until a
 * reading is asked for, then reads it under the disk's lock - waiting
 * there behind a long read or a reset is fine: nobody waits for this
 * thread (nvme_describe answers from the snapshot meanwhile).
 */
static int health_main(void *argument)
{
    struct nvme *n = argument;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&health_lock);
        while (!n->health_wanted && !n->health_stop)
            wait_queue_wait_idle(&health_queue, &health_lock, WAIT_FOREVER);
        bool stop = n->health_stop;
        n->health_wanted = false;
        if (stop) {
            /* A reading asked for and never made: nobody waits for it
             * either (fresh review of K1049). */
            n->health_running = false;
            wait_queue_wake_all(&health_queue);
        }
        spin_unlock_irqrestore(&health_lock, flags);
        if (stop)
            break;
        struct health_reading *r = kmalloc(sizeof *r);
        if (r == NULL) {
            static const struct health_reading none = { .status = -ENOMEM };
            health_publish(n, &none);
            continue;
        }
        if (__atomic_load_n(&n->shut_down, __ATOMIC_ACQUIRE)) {
            /* nvme_shutdown keeps the lock for good: no reading now. */
            memset(r, 0, sizeof *r);
            r->status = -EIO;               /* (it is dead from now on) */
        } else {
            uint32_t pause = __atomic_load_n(&n->health_test_pause_ms, __ATOMIC_RELAXED);
            if (pause > 0)
                thread_sleep_ms(pause);     /* tests: widen the window to `lock` */
            mutex_lock(&n->lock);
            health_read(n, r);
            mutex_unlock(&n->lock);
        }
        health_publish(n, r);
        kfree(r);
    }
    return 0;
}

/* Start a disk's health thread (setup, or a pretend disk). False: none
 * (no memory) - nvme_describe then says -ENOMEM for its health. */
static bool health_start(struct nvme *n)
{
    n->health_timeout_ms = HEALTH_TIMEOUT_MS;
    n->health_backoff_ms = HEALTH_BACKOFF_MS;
    char name[32];
    ksnprintf(name, sizeof name, "%s health", n->device.name);
    n->health_thread = thread_create(name, health_main, n);
    if (n->health_thread == NULL) {
        klog_warn("%s: no health thread (out of memory); its health is not read",
                  n->device.name);
        n->health_status = -ENOMEM;
        return false;
    }
    return true;
}

/* Disk `index` of the listing, or NULL. health_lock held. */
static struct nvme *listed(size_t index)
{
    size_t real = __atomic_load_n(&disks_listed, __ATOMIC_ACQUIRE);
    if (index < real)
        return disks[index];
    if (index == real)
        return test_listed;
    return NULL;
}

/* Does the snapshot need a new reading now? health_lock held. */
static bool health_due(struct nvme *n, uint64_t now)
{
    if (n->health_thread == NULL || n->health_off || n->health_running || n->health_wanted ||
        __atomic_load_n(&n->shut_down, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&n->dead, __ATOMIC_ACQUIRE))
        return false;
    if (now < n->health_retry_ms)
        return false;
    return n->health_ms == 0 || now - n->health_ms >= HEALTH_FRESH_MS;
}

int nvme_describe(size_t index, struct hwinfo_nvme *out, uint32_t wait_ms)
{
    uint64_t deadline = timer_deadline_ms(wait_ms);
    uint64_t flags = spin_lock_irqsave(&health_lock);
    struct nvme *n = listed(index);
    if (n == NULL) {
        spin_unlock_irqrestore(&health_lock, flags);
        return -ENODEV;
    }
    uint64_t now = timer_uptime_ms();
    if (health_due(n, now)) {
        n->health_wanted = true;
        n->health_running = true;
        wait_queue_wake_all(&health_queue);
        /* A caller that may wait (SYS_HWINFO) gets this very reading,
         * if it comes within wait_ms; the watchdog (0) never waits. */
        while (wait_ms > 0 && n->health_running) {
            if (wait_queue_wait(&health_queue, &health_lock, deadline) == -ETIMEDOUT)
                break;
            /* (Still listed: only nvme_test_fake_stop unlists, and it
             * is never called while a test describes the same disk.) */
        }
    }
    /* Identity: set once at setup, never changed. */
    strlcpy(out->name, n->device.name, sizeof out->name);
    strlcpy(out->model, n->device.model, sizeof out->model);
    strlcpy(out->serial, n->serial, sizeof out->serial);
    strlcpy(out->firmware, n->firmware, sizeof out->firmware);
    if (n->pci != NULL)
        ksnprintf(out->pci, sizeof out->pci, "%02x:%02x.%u", n->pci->bus, n->pci->slot,
                  n->pci->function);
    else
        strlcpy(out->pci, "pretend", sizeof out->pci);
    out->pci_vendor = n->vendor;
    out->subsystem_vendor = n->subsystem_vendor;
    out->version = n->version;
    out->size_bytes = n->device.sectors * SECTOR_SIZE;
    out->warning_temp_k = n->warning_temp_k;
    out->critical_temp_k = n->critical_temp_k;
    out->flags = 0;
    if (n->device.read_only)
        out->flags |= HWINFO_NVME_READ_ONLY;
    bool dead = __atomic_load_n(&n->dead, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&n->iommu_stop, __ATOMIC_ACQUIRE) != 0;
    if (dead)
        out->flags |= HWINFO_NVME_DEAD;
    if (n->smart_valid) {
        out->flags |= HWINFO_NVME_HEALTH;
        nvme_parse_smart(n->smart, out);
    }
    if (n->errlog_valid) {
        out->flags |= HWINFO_NVME_ERRLOG;
        out->error_count_latest = n->error_count;
    }
    out->health_ms = n->health_ms;
    /* A dead or stopped disk says so even before a reading noticed. */
    out->health_status = dead && n->health_status >= 0 ? -EIO : n->health_status;
    spin_unlock_irqrestore(&health_lock, flags);
    return 0;
}

/* ---- stopped by the IOMMU (K1050) ------------------------------------- */

/* The IOMMU's thread, without its lock (iommu.h STOPPED DEVICES): mark
 * the disk stopped and wake every wait - not `lock`, which a command may
 * hold for its whole limit. The waiting command ends and makes the disk
 * dead (command_trouble). The DMA memory stays: a thread may be using it. */
static void nvme_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                               void *context)
{
    struct nvme *n = context;
    __atomic_store_n(&n->iommu_stop, (int)why, __ATOMIC_RELEASE);
    semaphore_up(&n->admin.done);
    semaphore_up(&n->io.done);
    iommu_report_stop(DRIVER_NVME, pci, n->device.name, why);
}

void nvme_test_interrupt_info(struct nvme_interrupt_info *out)
{
    memset(out, 0, sizeof *out);
    struct nvme *n = first_disk;
    if (n == NULL)
        return;
    mutex_lock(&n->lock);
    out->present = true;
    out->mode = n->msi.mode;
    out->vectors = n->msi.count;
    out->admin_irq = n->admin.irq;
    out->io_irq = n->io.irq;
    out->admin_interrupts = pci_msi_count(&n->msi, 0);
    out->io_interrupts = pci_msi_count(&n->msi, n->io_vector);
    out->commands = n->commands;
    out->sleeps = n->sleeps;
    mutex_unlock(&n->lock);
}

struct pci_msi *nvme_test_msi(void)
{
    return first_disk != NULL ? &first_disk->msi : NULL;
}

struct block_device *nvme_test_block_device(void)
{
    return first_disk != NULL ? &first_disk->device : NULL;
}

int nvme_test_redo_interrupts(bool lose_proof)
{
    struct nvme *n = first_disk;
    if (n == NULL)
        return -ENODEV;
    mutex_lock(&n->lock);
    n->admin.irq = n->io.irq = false;
    pci_msi_disable(&n->msi);
    if (lose_proof)
        pci_msi_test_lose_next_proof(n->pci);
    bool interrupts = interrupts_setup(n);
    /* The I/O queue was created with its vector at boot: it may wait for
     * interrupts again only if that vector exists again. */
    n->io.irq = interrupts && n->io_cq_vectors != 0 && n->msi.count == n->io_cq_vectors;
    mutex_unlock(&n->lock);
    return 0;
}

/* ---- pretend hardware, for the kernel tests (nvme.h) ------------------ */

struct nvme *nvme_test_fake_start(volatile uint8_t *regs, size_t size, uint32_t timeout_ms)
{
    struct nvme *n = nvme_new(NULL, regs, size, "nvme-fake");
    if (n == NULL)
        return NULL;
    n->io_timeout_ms = n->admin_timeout_ms = timeout_ms;
    wr32(n, REG_INTMS, 0xFFFFFFFFu);        /* polled, as with msi=off */
    struct nvme_controller_id *id = kmalloc(sizeof *id);
    n->io_cq_flags = 1;
    bool ok = id != NULL && controller_enable(n);
    if (ok)
        wr32(n, REG_INTMS, 0xFFFFFFFFu);
    ok = ok && identify(n, id) && create_io_queues(n);
    if (ok)
        apst_setup(n, id);
    kfree(id);
    if (!ok || n->dead) {
        nvme_test_fake_stop(n);
        return NULL;
    }
    n->device.ops = &nvme_ops;
    n->device.driver_data = n;
    n->device.read_only = false;            /* pretend hardware: writable */
    if (!health_start(n)) {
        nvme_test_fake_stop(n);
        return NULL;
    }
    /* As short as its other limits, never longer than a real disk's. */
    n->health_timeout_ms = timeout_ms < HEALTH_TIMEOUT_MS ? timeout_ms : HEALTH_TIMEOUT_MS;
    return n;
}

int nvme_test_fake_list(struct nvme *n, bool on)
{
    uint64_t flags = spin_lock_irqsave(&health_lock);
    int err = 0;
    /* A listed fake that a failed test left behind (it returned before
     * nvme_test_fake_stop, which unlists before it frees) is still
     * alive: replacing it is safe, and keeps one failure from failing
     * every later test. */
    if (on)
        test_listed = n;
    else if (!on && test_listed == n)
        test_listed = NULL;
    else
        err = -EBUSY;
    size_t index = __atomic_load_n(&disks_listed, __ATOMIC_ACQUIRE);
    spin_unlock_irqrestore(&health_lock, flags);
    return err < 0 ? err : (int)index;
}

void nvme_test_fake_health_limits(struct nvme *n, uint32_t timeout_ms, uint32_t backoff_ms)
{
    mutex_lock(&n->lock);
    n->health_timeout_ms = timeout_ms;
    uint64_t flags = spin_lock_irqsave(&health_lock);
    n->health_backoff_ms = backoff_ms;
    n->health_retry_ms = 0;
    spin_unlock_irqrestore(&health_lock, flags);
    mutex_unlock(&n->lock);
}

void nvme_test_fake_health_pause(struct nvme *n, uint32_t pause_ms)
{
    __atomic_store_n(&n->health_test_pause_ms, pause_ms, __ATOMIC_RELAXED);
}

void nvme_test_fake_iommu_stop(struct nvme *n)
{
    nvme_iommu_stopped(NULL, IOMMU_STOP_QUARANTINE, n);
}

int nvme_test_fake_shutdown(struct nvme *n)
{
    return nvme_shutdown(&n->device);
}

struct block_device *nvme_test_fake_device(struct nvme *n)
{
    return &n->device;
}

void nvme_test_fake_state(struct nvme *n, struct nvme_fake_state *out)
{
    mutex_lock(&n->lock);
    out->dead = n->dead;
    out->resets = n->resets;
    out->kept_allocations = n->kept_count;
    out->apst_on = n->apst_on;
    memcpy(out->apst, n->apst, sizeof out->apst);
    out->health_queries = __atomic_load_n(&n->health_queries, __ATOMIC_RELAXED);
    out->health_lost = n->health_lost_count;
    mutex_unlock(&n->lock);
}

void nvme_test_fake_stop(struct nvme *n)
{
    /* No longer listed, then its health thread ends (after a reading in
     * progress: bounded by the health limit). A disk that was shut down
     * keeps `lock`: the thread never takes it then (shut_down). */
    (void)nvme_test_fake_list(n, false);
    if (n->health_thread != NULL) {
        uint64_t flags = spin_lock_irqsave(&health_lock);
        n->health_stop = true;
        wait_queue_wake_all(&health_queue);
        spin_unlock_irqrestore(&health_lock, flags);
        thread_join(n->health_thread);
    }
    /* Pretend hardware never writes anything: what a reset or a health
     * query kept may go back too. The controller is switched off first,
     * as setup's failure path does. */
    wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_ENABLE);
    for (uint32_t i = 0; i < n->kept_count; i++)
        dma_free_coherent(n->kept[i].virt, n->kept[i].bytes);
    for (uint32_t i = 0; i < n->health_lost_count; i++)
        dma_free_coherent(n->health_lost[i], PAGE_SIZE);
    dma_free_coherent(n->health_page, PAGE_SIZE);
    free_memory(n);
    kfree(n);
}

size_t nvme_init(void)
{
    size_t working = 0;
    for (size_t i = 0;; i++) {
        const struct pci_device *pci = pci_find_class(0x01, 0x08, 0x02, i);
        if (pci == NULL)
            break;
        char where[16];
        driver_pci_name(pci, where);
        if (setup(pci)) {
            working++;
            driver_attach(DRIVER_NVME, where);
        } else {
            driver_fail(DRIVER_NVME, where, "could not be started (the kernel log says why)");
        }
    }
    return working;
}
