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
 * SAFETY: NVMe disks are READ-ONLY unless the boot command line says
 * "nvme=rw". The SSD of a laptop holds its real operating system: Kovalen
 * should look, not touch.
 */
#include <stdint.h>
#include <stdbool.h>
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
#define CSTS_FATAL  (1u << 1)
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
#define IO_FLUSH          0x00
#define IO_WRITE          0x01
#define IO_READ           0x02

#define QUEUE_ENTRIES     64
#define BOUNCE_PAGES      32                /* 128 KiB per command at most */
#define BOUNCE_BYTES      (BOUNCE_PAGES * PAGE_SIZE)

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

struct nvme {
    const struct pci_device *pci;
    volatile uint8_t *regs;
    uint64_t regs_size;
    uint32_t timeout_ms;
    struct queue admin, io;
    struct mutex lock;                      /* one command at a time */
    bool     dead;                          /* a command never answered */
    uint8_t    *bounce;                     /* BOUNCE_BYTES, physically contiguous */
    phys_addr_t bounce_phys;
    uint64_t   *prp_list;                   /* one page */
    phys_addr_t prp_list_phys;
    uint32_t block_shift;                   /* 9 (512) or 12 (4096) */
    uint32_t max_blocks;                    /* per command */
    struct pci_msi msi;                     /* interrupts (pci_msi.h)     */
    unsigned io_vector;                     /* the I/O queue's: 0 or 1    */
    unsigned io_cq_vectors;                 /* vectors when its completion
                                               queue was made with one; 0:
                                               made without interrupts    */
    uint64_t commands, sleeps;              /* for the tests' figures     */
    struct block_device device;
    /* What Identify said, kept for the System Monitor (nvme_describe). */
    char     serial[21];
    char     firmware[9];
    uint16_t vendor, subsystem_vendor;
    uint16_t warning_temp_k, critical_temp_k;
    uint32_t version;
    /* The last health reading (log pages 0x02 and 0x01), under `lock`. */
    uint8_t  smart[512];
    uint64_t error_count;
    bool     smart_valid, errlog_valid;
    int32_t  health_status;
    uint64_t health_ms;                     /* uptime of the last try; 0 never */
};

static struct nvme *first_disk;             /* for the tests              */

static size_t disk_count;

/* The disks that were set up, in order (nvme_describe's index). */
#define NVME_DISKS_MAX 8
static struct nvme *disks[NVME_DISKS_MAX];
static size_t disks_listed;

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
    uint64_t deadline = timer_deadline_ms(n->timeout_ms);
    for (;;) {
        uint32_t csts = rd32(n, REG_CSTS);
        if (csts == 0xFFFFFFFFu)
            return false;                   /* the device is gone */
        if (((csts & CSTS_READY) != 0) == ready)
            return true;
        if (timer_ticks() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
}

static bool queue_init(struct nvme *n, struct queue *q, uint16_t id)
{
    /* (sq_phys and cq_phys are the addresses the CONTROLLER uses: mm/dma.h.) */
    q->sq = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &q->sq_phys);
    q->cq = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &q->cq_phys);
    if (q->sq == NULL || q->cq == NULL)
        return false;
    q->tail = q->head = 0;
    q->phase = 1;
    q->id = id;
    q->irq = false;
    semaphore_init(&q->done, 0, "nvme queue");
    uint32_t stride = 4u << ((rd64(n, REG_CAP) >> 32) & 0xF);
    q->sq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * id) * stride);
    q->cq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * id + 1) * stride);
    return true;
}

/* Submit one command and wait for its answer. Returns the status (0 =
 * success), or -1 if no answer came in time. Lock held (or setup). */
static int submit(struct nvme *n, struct queue *q, struct command *c, uint32_t *result)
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

    uint64_t deadline = timer_deadline_ms(n->timeout_ms);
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
            /* A stale answer (after a timeout): skip it - but within the
             * same time limit, or a device that keeps posting answers to
             * other commands would hold us here for ever. */
            if (timer_ticks() >= deadline)
                return -1;
            continue;
        }
        uint64_t now = timer_ticks();
        if (now >= deadline)
            return -1;
        if (q->irq) {
            /* A short spin for the quick ones, then sleep until the
             * interrupt (10 ms at most: a lost one only costs time). */
            if (++spins < 500) {
                cpu_relax();
                continue;
            }
            n->sleeps++;
            uint64_t wait = deadline - now < 10 ? deadline - now : 10;
            (void)semaphore_down_timeout(&q->done, wait);
            continue;
        }
        /* Most commands finish within microseconds, a big read in a few
         * hundred: spin first (a sleep costs a whole millisecond). */
        if (++spins < 50000) {
            cpu_relax();
        } else {
            n->sleeps++;
            thread_sleep_ms(1);
        }
    }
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
     * bounce buffer the next command uses - as every other timeout, the
     * disk is not used (audit 2). */
    if (status < 0)
        n->dead = true;
    return status == 0;
}

/* Switch to interrupts if they work; else (or with msi=off) poll as
 * before, with every vector masked in the controller. The admin queue
 * exists, the I/O queue may. Lock held or setup. True: interrupts on. */
static bool interrupts_setup(struct nvme *n)
{
    char name[24];
    ksnprintf(name, sizeof name, "NVMe %02x:%02x.%u", n->pci->bus, n->pci->slot,
              n->pci->function);
    struct pci_msi_request r = {
        .name = name, .vectors = 2, .min_vectors = 1,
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
        if (err == -ENODEV)
            klog_detail("%s: polled (%s)", name, why);
        else
            klog_warn("%s: no interrupts (%s); polled as before", name, why);
        return false;
    }
    n->admin.irq = true;
    return true;
}

/* Point the command at `bytes` of the bounce buffer (PRP1, PRP2/list). */
static void set_data(struct nvme *n, struct command *c, size_t bytes)
{
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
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

/* Read or write whole device blocks through the bounce buffer. */
static int io_blocks(struct nvme *n, bool write, uint64_t block, uint32_t count)
{
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = write ? IO_WRITE : IO_READ;
    c.nsid = 1;
    c.cdw10 = (uint32_t)block;
    c.cdw11 = (uint32_t)(block >> 32);
    c.cdw12 = count - 1;
    set_data(n, &c, (size_t)count << n->block_shift);
    if (n->dead)
        return -EIO;
    int status = submit(n, &n->io, &c, NULL);
    if (status < 0) {
        /* The command may still be running, and finish later by writing
         * into the bounce buffer - in the middle of the next command's
         * data. So no more commands to this disk. */
        n->dead = true;
        klog_warn("%s: the SSD stopped answering; it is no longer used", n->device.name);
        return -EIO;
    }
    if (status != 0) {
        klog_warn("%s: %s at block %lu failed (status 0x%x)", n->device.name,
                  write ? "write" : "read", block, status);
        return -EIO;
    }
    power_activity_io(HWINFO_ACT_NVME_COMMANDS, HWINFO_ACT_NVME_BYTES, (uint64_t)count << n->block_shift);
    return 0;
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
        size_t bytes = sectors * SECTOR_SIZE;
        if (write) {
            /* Partial blocks: read them first (read-modify-write). */
            if (skip != 0 || (skip + sectors) % per_block != 0)
                err = io_blocks(n, false, block, (uint32_t)blocks);
            if (err == 0) {
                memcpy(n->bounce + skip * SECTOR_SIZE, write_buffer, bytes);
                err = io_blocks(n, true, block, (uint32_t)blocks);
            }
            write_buffer = (const uint8_t *)write_buffer + bytes;
        } else {
            err = io_blocks(n, false, block, (uint32_t)blocks);
            if (err == 0)
                memcpy(read_buffer, n->bounce + skip * SECTOR_SIZE, bytes);
            read_buffer = (uint8_t *)read_buffer + bytes;
        }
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
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = IO_FLUSH;
    c.nsid = 1;
    mutex_lock(&n->lock);
    /* A disk that stopped answering gets no more commands (io_blocks). */
    if (n->dead) {
        mutex_unlock(&n->lock);
        return -EIO;
    }
    int status = submit(n, &n->io, &c, NULL);
    if (status < 0) {
        n->dead = true;                 /* as in io_blocks: it may finish later */
        klog_warn("%s: the SSD stopped answering; it is no longer used", n->device.name);
    }
    mutex_unlock(&n->lock);
    return status == 0 ? 0 : -EIO;
}

/*
 * The power is about to go: the "normal shutdown" notification. This is
 * a controller register, not a write to the media: the drive finishes its
 * own housekeeping and records a clean power-off instead of an "unsafe
 * shutdown". The lock is taken and kept and the disk marked dead, so
 * nothing reaches it after.
 */
static int nvme_shutdown(struct block_device *dev)
{
    struct nvme *n = dev->driver_data;
    mutex_lock(&n->lock);
    n->dead = true;                         /* no more commands */
    uint32_t cc = rd32(n, REG_CC);
    if (cc == 0xFFFFFFFFu || !(cc & CC_ENABLE))
        return -EIO;
    wr32(n, REG_CC, (cc & ~CC_SHN_MASK) | CC_SHN_NORMAL);
    uint64_t deadline = timer_deadline_ms(SHUTDOWN_WAIT_MS);
    for (;;) {
        uint32_t csts = rd32(n, REG_CSTS);
        if (csts == 0xFFFFFFFFu)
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

/* Identify strings: ASCII padded with spaces. */
static void copy_trimmed(char *out, size_t size, const uint8_t *in, size_t length)
{
    size_t end = length;
    while (end > 0 && (in[end - 1] == ' ' || in[end - 1] == 0))
        end--;
    size_t i = 0;
    for (; i < end && i + 1 < size; i++)
        out[i] = in[i] >= 0x20 && in[i] < 0x7F ? (char)in[i] : '?';
    out[i] = '\0';
}

/* "512 GB"-style sizes for the log: GiB, or MiB below 1 GiB. */
static void format_size(uint64_t bytes, char *out, size_t size)
{
    if (bytes >= (1ull << 30))
        ksnprintf(out, size, "%lu GiB", bytes >> 30);
    else
        ksnprintf(out, size, "%lu MiB", bytes >> 20);
}

static bool setup(const struct pci_device *pci)
{
    const struct pci_bar *bar = &pci->bars[0];
    if (bar->is_io || bar->address == 0 || bar->size < 0x2000)
        return false;
    struct nvme *n = kzalloc(sizeof *n);
    if (n == NULL)
        return false;
    n->pci = pci;
    n->regs_size = bar->size;
    n->regs = vmm_map_physical(bar->address, bar->size, VMM_WRITE | VMM_UNCACHED);
    if (n->regs == NULL)
        goto fail;
    pci_enable(pci, true);
    mutex_init(&n->lock, "nvme");

    uint64_t cap = rd64(n, REG_CAP);
    n->timeout_ms = (uint32_t)((cap >> 24) & 0xFF) * 500;
    if (n->timeout_ms < 1000)
        n->timeout_ms = 1000;
    if (((cap >> 48) & 0xF) != 0) {
        klog_warn("NVMe %02x:%02x.%u: needs pages bigger than 4 KiB", pci->bus, pci->slot,
                  pci->function);
        goto fail;
    }
    uint32_t max_entries = (uint32_t)(cap & 0xFFFF) + 1;
    /* The doorbells are at 0x1000 + k * stride, and we ring four of them
     * (admin and I/O queue, each a submission and a completion doorbell).
     * The stride comes from the device (up to 128 KiB): every doorbell
     * must lie inside the registers we mapped. */
    uint64_t stride = 4ull << ((cap >> 32) & 0xF);
    if (0x1000 + 3 * stride + 4 > n->regs_size) {
        klog_warn("NVMe %02x:%02x.%u: doorbells (stride %lu) outside its registers",
                  pci->bus, pci->slot, pci->function, stride);
        goto fail;
    }

    /* Turn it off, give it the admin queues, turn it on. (MSI-X on but
     * held back first: see pci_msi_prepare.) */
    wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_ENABLE);
    if (!wait_ready(n, false))
        goto fail;
    pci_msi_prepare(pci);
    if (!queue_init(n, &n->admin, 0))
        goto fail;
    wr32(n, REG_AQA, (QUEUE_ENTRIES - 1) << 16 | (QUEUE_ENTRIES - 1));
    wr64(n, REG_ASQ, n->admin.sq_phys);
    wr64(n, REG_ACQ, n->admin.cq_phys);
    wr32(n, REG_CC, CC_QUEUE_ENTRY_SIZES | CC_ENABLE);
    if (!wait_ready(n, true) || (rd32(n, REG_CSTS) & CSTS_FATAL)) {
        klog_warn("NVMe %02x:%02x.%u: the controller didn't start", pci->bus, pci->slot,
                  pci->function);
        goto fail;
    }
    n->bounce =dma_alloc_coherent(n->pci, BOUNCE_BYTES, 0, &n->bounce_phys);
    n->prp_list = dma_alloc_coherent(n->pci, PAGE_SIZE, 0, &n->prp_list_phys);
    if (n->bounce == NULL || n->prp_list == NULL)
        goto fail;
    /* The I/O queue's doorbells and semaphore, before an interrupt can
     * name it (its vector's handler is given &n->io). */
    if (!queue_init(n, &n->io, 1))
        goto fail;

    /* Interrupts, if they prove themselves; else polling (pci_enable
     * already keeps INTx off: K66; interrupts_setup masks the vectors). */
    bool interrupts = interrupts_setup(n);
    if (n->dead)
        goto fail;
    n->io_vector = interrupts && n->msi.count >= 2 ? 1 : 0;

    /* Who are you? (model, largest transfer) */
    if (admin_identify(n, 1, 0) != 0)
        goto fail;
    char model[BLOCK_MODEL_MAX];
    copy_trimmed(model, sizeof model, n->bounce + 24, 40);
    /* For the System Monitor: serial number, firmware revision, PCI ids,
     * the warning and critical temperatures (WCTEMP, CCTEMP, in kelvin;
     * 0 = the controller names none). */
    copy_trimmed(n->serial, sizeof n->serial, n->bounce + 4, 20);
    copy_trimmed(n->firmware, sizeof n->firmware, n->bounce + 64, 8);
    memcpy(&n->vendor, n->bounce + 0, 2);
    memcpy(&n->subsystem_vendor, n->bounce + 2, 2);
    memcpy(&n->warning_temp_k, n->bounce + 266, 2);
    memcpy(&n->critical_temp_k, n->bounce + 268, 2);
    uint8_t mdts = n->bounce[77];
    uint32_t max_bytes = BOUNCE_BYTES;
    if (mdts != 0 && mdts < 20 && (PAGE_SIZE << mdts) < max_bytes)
        max_bytes = (uint32_t)(PAGE_SIZE << mdts);

    /* Namespace 1: its size and block size. */
    if (admin_identify(n, 0, 1) != 0)
        goto fail;
    uint64_t blocks;
    memcpy(&blocks, n->bounce, 8);
    uint8_t format = n->bounce[26] & 0xF;
    uint32_t lbaf;
    memcpy(&lbaf, n->bounce + 128 + 4 * format, 4);
    n->block_shift = (lbaf >> 16) & 0xFF;
    /* Metadata with each block (LBAF.MS): separate metadata would be
     * written by the device to an address we never gave it (MPTR 0), and
     * an extended block wouldn't match our transfers. Not used (audit 2). */
    if ((lbaf & 0xFFFF) != 0) {
        klog_warn("NVMe %02x:%02x.%u: namespace 1 keeps %u bytes of metadata per block; "
                  "not used", pci->bus, pci->slot, pci->function, lbaf & 0xFFFF);
        goto fail;
    }
    /* blocks: from the device. Bounded so that sectors and bytes (blocks
     * << 3, then << 9) can't overflow below. */
    if (blocks == 0 || blocks > (UINT64_MAX >> 12) || n->block_shift < 9 ||
        n->block_shift > 12) {
        klog_warn("NVMe %02x:%02x.%u: namespace 1 is empty or has %u-byte blocks",
                  pci->bus, pci->slot, pci->function, 1u << n->block_shift);
        goto fail;
    }
    n->max_blocks = max_bytes >> n->block_shift;

    /* One I/O queue pair: completion queue first, then submission. */
    uint32_t entries = QUEUE_ENTRIES <= max_entries ? QUEUE_ENTRIES : max_entries;
    if (entries != QUEUE_ENTRIES)
        goto fail;
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_CREATE_CQ;
    c.prp1 = n->io.cq_phys;
    c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | 1;
    /* Physically contiguous; with interrupts: enabled, on io_vector. */
    c.cdw11 = 1u | (interrupts ? 2u | n->io_vector << 16 : 0);
    if (submit(n, &n->admin, &c, NULL) != 0)
        goto fail;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_CREATE_SQ;
    c.prp1 = n->io.sq_phys;
    c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | 1;
    c.cdw11 = 1u << 16 | 1;                 /* completion queue 1, contiguous */
    if (submit(n, &n->admin, &c, NULL) != 0)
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
            klog_warn("NVMe %02x:%02x.%u: the I/O queue's interrupt did not arrive; that "
                      "queue is polled", pci->bus, pci->slot, pci->function);
    }

    struct block_device *d = &n->device;
    strlcpy(d->model, model, sizeof d->model);
    d->sectors = blocks << (n->block_shift - 9);
    d->read_only = !boot_cmdline_has("nvme=rw");
    if (d->read_only)
        strlcpy(d->read_only_reason, "started without the boot option nvme=rw",
                sizeof d->read_only_reason);
    d->bus = BLOCK_BUS_NVME;
    d->ops = &nvme_ops;
    d->driver_data = n;
    if (block_register(d) < 0)
        goto fail;
    disk_count++;
    uint32_t version = rd32(n, REG_VS);
    n->version = version;
    /* Published last: nvme_describe (the watchdog, on another CPU) reads
     * disks[i] only below disks_listed. */
    if (disks_listed < NVME_DISKS_MAX) {
        disks[disks_listed] = n;
        __atomic_store_n(&disks_listed, disks_listed + 1, __ATOMIC_RELEASE);
    }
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
    /* Leave the controller off; the memory is a few pages, kept. The
     * interrupts go first: the vectors' handlers point into n. */
    n->admin.irq = n->io.irq = false;
    pci_msi_disable(&n->msi);
    pci_msi_unprepare(pci);
    if (n->regs != NULL)
        wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_ENABLE);
    return false;
}

/* ----------------------------------------------------- health (read) -- */

static uint64_t le64_saturated(const uint8_t *p)
{
    /* A 128-bit little-endian counter: the low half, or "very many" if
     * the high half is in use (no laptop disk gets there). */
    uint64_t low, high;
    memcpy(&low, p, 8);
    memcpy(&high, p + 8, 8);
    return high != 0 ? UINT64_MAX : low;
}

void nvme_parse_smart(const uint8_t page[512], struct hwinfo_nvme *out)
{
    out->critical_warning = page[0];
    memcpy(&out->composite_temp_k, page + 1, 2);
    out->available_spare = page[3];
    out->spare_threshold = page[4];
    out->percentage_used = page[5];
    out->data_units_read = le64_saturated(page + 32);
    out->data_units_written = le64_saturated(page + 48);
    out->host_reads = le64_saturated(page + 64);
    out->host_writes = le64_saturated(page + 80);
    out->busy_minutes = le64_saturated(page + 96);
    out->power_cycles = le64_saturated(page + 112);
    out->power_on_hours = le64_saturated(page + 128);
    out->unsafe_shutdowns = le64_saturated(page + 144);
    out->media_errors = le64_saturated(page + 160);
    out->error_log_entries = le64_saturated(page + 176);
    memcpy(&out->warning_temp_minutes, page + 192, 4);
    memcpy(&out->critical_temp_minutes, page + 196, 4);
    for (int i = 0; i < 8; i++)
        memcpy(&out->temp_sensor_k[i], page + 200 + 2 * i, 2);
}

/*
 * GET LOG PAGE (admin opcode 0x02): read-only by definition - it changes
 * nothing on the disk (the "retain asynchronous event" bit is left 0,
 * which only matters for event logs we never read). `dwords` - 1 goes in
 * NUMDL. Lock held. Returns 0, an NVMe status, or -1 for no answer.
 */
static int admin_get_log(struct nvme *n, uint8_t page, uint32_t bytes)
{
    struct command c;
    memset(&c, 0, sizeof c);
    c.opcode = ADMIN_GET_LOG;
    c.nsid = 0xFFFFFFFFu;                   /* the whole controller */
    c.cdw10 = ((bytes / 4 - 1) & 0xFFFF) << 16 | page;
    set_data(n, &c, bytes);
    return submit(n, &n->admin, &c, NULL);
}

/* Read the two health pages, at most once a second. Lock held. */
static void refresh_health(struct nvme *n)
{
    uint64_t now = timer_uptime_ms();
    if (n->health_ms != 0 && now - n->health_ms < 1000)
        return;
    n->health_ms = now ? now : 1;
    if (n->dead) {
        n->health_status = -EIO;
        return;
    }
    int status = admin_get_log(n, 0x02, 512);
    if (status < 0) {
        /* As in io_blocks: the command may still finish later and write
         * into the bounce buffer during another command. */
        n->dead = true;
        n->smart_valid = n->errlog_valid = false;
        n->health_status = -ETIMEDOUT;
        klog_warn("%s: the SSD did not answer a health query; it is no longer used",
                  n->device.name);
        return;
    }
    n->health_status = status;
    n->smart_valid = status == 0;
    if (status == 0)
        memcpy(n->smart, n->bounce, sizeof n->smart);
    /* The newest error log entry: its first 8 bytes are the error count. */
    status = admin_get_log(n, 0x01, 64);
    if (status < 0) {
        n->dead = true;
        n->errlog_valid = false;
        klog_warn("%s: the SSD did not answer a health query; it is no longer used",
                  n->device.name);
        return;
    }
    n->errlog_valid = status == 0;
    if (status == 0)
        memcpy(&n->error_count, n->bounce, 8);
}

int nvme_describe(size_t index, struct hwinfo_nvme *out)
{
    if (index >= __atomic_load_n(&disks_listed, __ATOMIC_ACQUIRE))
        return -ENODEV;
    struct nvme *n = disks[index];
    mutex_lock(&n->lock);
    refresh_health(n);
    strlcpy(out->name, n->device.name, sizeof out->name);
    strlcpy(out->model, n->device.model, sizeof out->model);
    strlcpy(out->serial, n->serial, sizeof out->serial);
    strlcpy(out->firmware, n->firmware, sizeof out->firmware);
    ksnprintf(out->pci, sizeof out->pci, "%02x:%02x.%u", n->pci->bus, n->pci->slot,
              n->pci->function);
    out->pci_vendor = n->vendor;
    out->subsystem_vendor = n->subsystem_vendor;
    out->version = n->version;
    out->size_bytes = n->device.sectors * SECTOR_SIZE;
    out->warning_temp_k = n->warning_temp_k;
    out->critical_temp_k = n->critical_temp_k;
    out->flags = 0;
    if (n->device.read_only)
        out->flags |= HWINFO_NVME_READ_ONLY;
    if (n->dead)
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
    out->health_status = n->health_status;
    mutex_unlock(&n->lock);
    return 0;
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
