/*
 * iommu.c - Intel VT-d DMA remapping. See iommu.h for what it does and
 * the order of events at boot; this file explains how and why.
 *
 * THE HARDWARE, IN SHORT (Intel's VT-d specification, "legacy" mode)
 * Each unit has a page of registers. To translate, it needs:
 *   - a ROOT TABLE: 256 entries, one per PCI bus, each pointing to
 *   - a CONTEXT TABLE: 256 entries, one per device/function on that bus.
 *     A context entry says how this device's DMA is treated: through
 *     second-level page tables (iommu_pt.h) of a "domain", or passed
 *     through untranslated, plus the domain's id (DID), which tags what
 *     the unit caches for it.
 * The unit caches context entries and translations (the IOTLB); after
 * changing a table, software asks for those caches to be dropped
 * ("invalidation") through two registers and waits until the unit says
 * it is done. Refused accesses are written into fault recording registers.
 *
 * FAIL SAFE, ALWAYS
 * This code runs on a laptop that also holds a Windows installation, and a
 * mistake here can mean a black screen or a machine that won't boot. So:
 *   - Anything odd in the DMAR table, in a unit's capabilities, or in what
 *     the firmware left switched on: that unit stays OFF, with a log line
 *     saying why. "Off" is how Kovalen always ran.
 *   - Every register wait has a time limit. A unit that stops answering
 *     after translation is on FAILS CLOSED (G6, the owner's decision):
 *     translation is NOT switched off - that would let every device it
 *     guards reach all of memory - but every device behind it has its DMA
 *     stopped (bus mastering off, and kept off: pci_forbid_dma), except
 *     the display the screen is drawn through, whose scan-out the screen
 *     needs; their drivers
 *     are told (iommu_on_stop), new mappings for them fail with -EIO, and
 *     the log and the driver list say so. A machine whose disks and
 *     network stop is a bad day; one whose devices may write anywhere is
 *     a compromised one.
 *   - The unit that guards only the integrated graphics is never switched
 *     on: the firmware's screen (Limine's framebuffer, and the GPU's own
 *     "stolen" memory) is scanned out by it, and Kovalen has no graphics
 *     driver that could tell us everything it needs. Identity-mapping
 *     the framebuffer alone would not be enough (the GPU also reads its
 *     page tables, the GTT, from stolen memory - which an RMRR names on
 *     some machines but not all). An integrated GPU is part of the
 *     processor, not a device someone can plug in, so leaving it
 *     untranslated gives up little.
 *   - The display the screen is drawn through (pci_picture_device(): the
 *     boot framebuffer lies in one of its BARs) keeps passthrough on any
 *     other unit for the same reason - an NVIDIA GPU behind a PCIe port,
 *     which on the Legion drives the screen when its "hybrid mode" is
 *     off. ONLY that one (K1055): another display function - the same
 *     NVIDIA GPU in hybrid mode, held off with no driver - is blocked,
 *     stopped and quarantined like any device. If the picture's device is
 *     not known, every display keeps passthrough, as before, and the log
 *     says so.
 *
 * WHEN DEVICES CHANGE DOMAIN
 *   enable:   every device of the unit whose bus mastering is on ->
 *             passthrough (firmware's leftovers keep working: the xHCI's
 *             BIOS hand-off, a NIC's ring); one whose bus mastering is OFF
 *             -> blocked at once (G6): it is doing no DMA, so nothing
 *             breaks, and if a driver later switches bus mastering on it
 *             reaches nothing until that driver's first DMA allocation
 *             gives it its own domain. The screen's display: passthrough,
 *             always
 *   claim:    the driver's first DMA allocation -> its private domain, with
 *             the firmware's RMRR regions for it identity-mapped. Drivers
 *             allocate after resetting their device, so it is quiet.
 *   lockdown: end of boot: every device still in passthrough and not the
 *             screen's display -> blocked (an empty domain, or one with only its
 *             RMRRs). A device without a driver has no reason to do DMA.
 *   quarantine (G6): a device that makes more than QUARANTINE_FAULTS
 *             refused accesses within a second is not mistaken any more -
 *             it is broken or hostile: its DMA is stopped (bus mastering
 *             off and kept off), its context entry blocked, its driver
 *             told (iommu_on_stop), and the log says so. The screen's
 *             display only gets the log line (the screen is scanned out
 *             by it).
 *
 * LOCKING
 * `lock` (a mutex: the waits sleep) serialises all table changes and
 * invalidations. `fault_lock` (a spinlock) guards the fault registers and
 * counters, so the fault thread and the tests never wait on a table change.
 */
#include "drivers/iommu/iommu.h"
#include "test/ktest.h"
#include "lib/panic.h"
#include "drivers/driver_list.h"
#include "drivers/iommu/dmar.h"
#include "drivers/iommu/iommu_pt.h"
#include "drivers/iommu/iommu_ir.h"
#include "drivers/pci_msi.h"
#include "drivers/sensors/hpet_nmi.h"
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/lapic.h"
#include "sync/semaphore.h"
#include "drivers/acpi.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"    /* boot_weakening_option */
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/* ---- registers (VT-d specification, chapter 11) ------------------------ */
#define REG_VER         0x00
#define REG_CAP         0x08
#define REG_ECAP        0x10
#define REG_GCMD        0x18
#define REG_GSTS        0x1C
#define REG_RTADDR      0x20
#define REG_CCMD        0x28
#define REG_FSTS        0x34
#define REG_FECTL       0x38
#define REG_FEDATA      0x3C            /* the fault interrupt's message      */
#define REG_FEADDR      0x40
#define REG_FEUADDR     0x44
#define REG_PMEN        0x64
#define REG_IQH         0x80            /* invalidation queue head            */
#define REG_IQT         0x88            /*   ... tail (we write it)           */
#define REG_IQA         0x90            /*   ... address and size             */
#define REG_IRTA        0xB8            /* interrupt remapping table address  */

/* Global command / status bits (the same positions in both). */
#define GCMD_TE         (1u << 31)      /* translation enable                 */
#define GCMD_SRTP       (1u << 30)      /* set root table pointer (one-shot)  */
#define GCMD_WBF        (1u << 27)      /* write buffer flush (one-shot)      */
#define GCMD_QIE        (1u << 26)      /* queued invalidation enable         */
#define GCMD_IRE        (1u << 25)      /* interrupt remapping enable         */
#define GCMD_SIRTP      (1u << 24)      /* set remapping table ptr (one-shot) */
#define GCMD_CFI        (1u << 23)      /* let old-format interrupts through  */
/* GSTS bits that mirror a persistent command; the one-shot ones (RTPS,
 * FLS, WBFS, IRTPS) must never be written back into GCMD. */
#define GSTS_PERSISTENT 0x96FFFFFFu

#define CAP_RWBF        (1ull << 4)     /* write buffer must be flushed       */
#define CAP_PLMR        (1ull << 5)     /* protected low memory region        */
#define CAP_PHMR        (1ull << 6)     /* protected high memory region       */
#define CAP_CM          (1ull << 7)     /* caching mode: caches "not present" */
#define CAP_SLLPS_2M    (1ull << 34)
#define CAP_SLLPS_1G    (1ull << 35)
#define CAP_DWD         (1ull << 54)    /* can drain writes on IOTLB flush    */
#define CAP_DRD         (1ull << 55)    /* can drain reads                    */
#define CAP_SAGAW(cap)  (((cap) >> 8) & 0x1F)
#define CAP_MGAW(cap)   ((unsigned)(((cap) >> 16) & 0x3F) + 1)
#define CAP_ND(cap)     ((unsigned)((cap) & 7))
#define CAP_FRO(cap)    ((size_t)(((cap) >> 24) & 0x3FF) * 16)
#define CAP_NFR(cap)    ((size_t)(((cap) >> 40) & 0xFF) + 1)

#define ECAP_C          (1ull << 0)     /* page-walks snoop the CPU caches    */
#define ECAP_QI         (1ull << 1)     /* queued invalidation                */
#define ECAP_IR         (1ull << 3)     /* interrupt remapping                */
#define ECAP_EIM        (1ull << 4)     /* x2APIC destinations in entries     */
#define ECAP_PT         (1ull << 6)     /* pass-through supported             */
#define ECAP_IRO(ecap)  ((size_t)(((ecap) >> 8) & 0x3FF) * 16)

/* Context command register: invalidate the context cache. */
#define CCMD_ICC        (1ull << 63)
#define CCMD_GLOBAL     (1ull << 61)
/* IOTLB invalidate register (at ECAP.IRO + 8). */
#define IOTLB_IVT       (1ull << 63)
#define IOTLB_GLOBAL    (1ull << 60)
#define IOTLB_DR        (1ull << 49)
#define IOTLB_DW        (1ull << 48)
#define IOTLB_IAIG(v)   (((v) >> 57) & 3)

#define FSTS_PFO        (1u << 0)       /* a fault was lost: records full     */
#define FSTS_PPF        (1u << 1)       /* primary fault pending              */
#define FSTS_IQE        (1u << 4)       /* invalidation queue error           */
#define FSTS_CLEARABLE  0x7Du           /* PFO, AFO, APF, IQE, ICE, ITE       */
#define FECTL_IM        (1u << 31)      /* fault interrupt masked             */
#define PMEN_EPM        (1u << 31)      /* protected memory regions enabled   */
#define PMEN_PRS        (1u << 0)

#define FRCD_F          (1ull << 63)    /* in the record's upper half         */
#define FRCD_T          (1ull << 62)    /* 1: a read, 0: a write              */

/* Context entry, lower half: present, translation type; upper: width, DID. */
#define CTX_PRESENT     1ull
#define CTX_TT_PASS     (2ull << 2)

#define WAIT_MS         1000            /* every register wait's limit        */

/* Domain ids: 0 is reserved when the unit runs in caching mode. */
#define DID_PASSTHROUGH 1
#define DID_BLOCKED     2
#define DID_FIRST_OWN   3

/* A device with more refused accesses than this in one second is stopped
 * (quarantine, above). A driver's honest mistake is one or two faults;
 * dozens a second is a device writing wherever it likes. */
#define QUARANTINE_FAULTS   32

/* The fault log's rate limit: lines per window. */
#define FAULT_LOG_LINES     8
#define FAULT_LOG_WINDOW_MS 10000
#define FAULT_THREAD_MS     100         /* polling, without the interrupt   */
#define FAULT_SAFETY_MS     1000        /* polling as a safety net beside it */

/* Queued invalidation (VT-d spec 6.5.2): 256 descriptors of 16 bytes. */
#define QI_ENTRIES          256
#define QI_CONTEXT          0x1ull      /* descriptor types                 */
#define QI_IOTLB            0x2ull
#define QI_IEC              0x4ull
#define QI_WAIT             0x5ull
#define QI_GLOBAL           (1ull << 4) /* context and IOTLB: global        */
#define QI_IOTLB_DW         (1ull << 6)
#define QI_IOTLB_DR         (1ull << 7)
#define QI_IEC_INDEX        (1ull << 4) /* IEC: one entry, not all          */
#define QI_WAIT_SW          (1ull << 5) /* write the status word when done  */
#define QI_WAIT_FN          (1ull << 6) /* fence: after everything before   */

/* Interrupt remapping per unit (K60). */
enum ir_unit_state {
    IR_NONE,                            /* not set up: off                  */
    IR_READY,                           /* table given, remapping still off */
    IR_TRIAL,                           /* on, for the first device's proof */
    IR_ON,
    IR_FAILED,                          /* the proof failed: off for good   */
};

struct unit {
    const struct dmar_unit *desc;
    char     name[8];               /* "dmar0"                                */
    volatile uint8_t *regs;
    size_t   regs_size;
    uint64_t cap, ecap;
    unsigned levels;                /* page table levels of every domain      */
    bool     coherent;
    bool     pass_through;          /* ECAP.PT: context entries can pass      */
    bool     translating;
    bool     failed;                /* stopped answering: its devices stopped  */
    bool     graphics_only;
    bool     refused;               /* left off for a reason found at init    */
    uint32_t domains;               /* how many domain ids it has             */
    uint32_t next_did;
    size_t   fault_offset, fault_records, iotlb_offset;
    phys_addr_t root;
    phys_addr_t context[256];       /* per bus; PHYS_NULL = none yet          */
    size_t   context_pages;
    struct iommu_pagetable blocked; /* empty: every access refused            */
    struct iommu_pagetable identity;/* all RAM, if no pass-through support    */
    struct dmar_target targets[DMAR_MAX_SCOPES];
    bool     resolved[DMAR_MAX_SCOPES];
    /* Queued invalidation: on only where interrupt remapping needs it. */
    bool     qi;
    volatile uint64_t *qi_queue;    /* QI_ENTRIES descriptors                  */
    phys_addr_t qi_queue_phys;
    volatile uint32_t *qi_status;   /* the wait descriptor's status word       */
    phys_addr_t qi_status_phys;
    unsigned qi_tail;
    uint32_t qi_sequence;
    /* Interrupt remapping. */
    enum ir_unit_state ir;
    bool     ir_x2apic;             /* entries name x2APIC ids (IRTA.EIME)     */
    bool     ir_compat;             /* old-format interrupts let through (CFI) */
    volatile uint64_t *irt;         /* IOMMU_IRT_ENTRIES entries, two words each */
    phys_addr_t irt_phys;
    struct iommu_irt_bitmap irt_used;
};

struct device {
    const struct pci_device *pci;
    uint8_t  bus, devfn;
    struct unit *unit;              /* NULL: no unit guards it                */
    enum iommu_device_state state;
    bool     display;               /* PCI class 0x03 (any display function)  */
    bool     scanout;               /* the one the screen is drawn through:
                                     * never blocked or stopped (K1055)     */
    bool     has_rmrr;
    uint32_t did;                   /* own domain id; 0 = none yet            */
    struct iommu_pagetable pt;      /* own domain (root PHYS_NULL = none)     */
    /* Faults in the current one-second window (fault_lock), and whether
     * its DMA was stopped (quarantine or a failed unit: lock). */
    uint64_t fault_window_start;
    uint32_t fault_window_count;
    bool     quarantine_due;        /* the poll stops it next (atomic)        */
    bool     stopped;
    bool     told;                  /* its driver heard of the stop           */
    enum iommu_stop_reason stop_reason;
    iommu_stop_fn on_stop;          /* the driver's: told when it is stopped  */
    void    *on_stop_context;
};

static struct dmar_info dmar;       /* big (RMRR scopes): not on a stack      */
static struct unit units[DMAR_MAX_UNITS];
static size_t unit_count;
static struct device devices[PCI_MAX_DEVICES];
static size_t device_count;
static bool active;
static uint64_t highest_address;    /* end of the highest RAM or RMRR byte    */

static struct mutex lock = MUTEX_INIT(lock, "iommu");
static uint16_t hpet_nmi_entry;         /* the HPET NMI watchdog's IRTE (K371) */
static bool hpet_nmi_handle_valid;
static uint32_t quarantine_faults = QUARANTINE_FAULTS;  /* iommu_test_quarantine_limit */
static size_t devices_stopped;
static struct spinlock fault_lock = SPINLOCK_INIT("iommu faults");
static uint64_t fault_total, faults_unlogged;
static uint64_t interrupt_fault_total;  /* of those: remapping refused an interrupt */
static struct iommu_fault last_fault;
static bool have_last_fault;
static uint64_t log_window_start;
static unsigned log_window_lines;

/* The fault interrupt (K65): one vector for every unit's fault event. */
static struct semaphore fault_wake = SEMAPHORE_INIT(fault_wake, 0, "iommu faults");
/* Devices were stopped (a failed unit, a quarantine) whose drivers have
 * not been told yet: the fault thread's next look tells them. */
static bool tell_pending;
static bool fault_irq_on;
static uint8_t fault_vector;

/* ---- register access ---------------------------------------------------- */

static void flush_if_needed(const struct unit *u, const volatile void *p, size_t length);

static uint32_t rd32(const struct unit *u, size_t offset)
{
    return *(volatile uint32_t *)(u->regs + offset);
}

static void wr32(const struct unit *u, size_t offset, uint32_t value)
{
    *(volatile uint32_t *)(u->regs + offset) = value;
}

static uint64_t rd64(const struct unit *u, size_t offset)
{
    return *(volatile uint64_t *)(u->regs + offset);
}

/* One 64-bit store: the invalidation registers start their work when the
 * upper half (with the "go" bit) arrives, so it must not come first. */
static void wr64(const struct unit *u, size_t offset, uint64_t value)
{
    *(volatile uint64_t *)(u->regs + offset) = value;
}

/* Wait until (register & mask) == want, at most WAIT_MS. */
static bool wait32(const struct unit *u, size_t offset, uint32_t mask, uint32_t want)
{
    uint64_t deadline = timer_uptime_ms() + WAIT_MS;
    for (;;) {
        uint32_t value = rd32(u, offset);
        if (value == 0xFFFFFFFFu)
            return false;                   /* the unit is gone */
        if ((value & mask) == want)
            return true;
        if (timer_uptime_ms() > deadline)
            return false;
        cpu_relax();
    }
}

static bool wait64_clear(const struct unit *u, size_t offset, uint64_t bit)
{
    uint64_t deadline = timer_uptime_ms() + WAIT_MS;
    for (;;) {
        uint64_t value = rd64(u, offset);
        if (value == ~0ull)
            return false;
        if (!(value & bit))
            return true;
        if (timer_uptime_ms() > deadline)
            return false;
        cpu_relax();
    }
}

/* Switch a persistent global command bit on or off and wait for the
 * status to follow. */
static bool global_command(const struct unit *u, uint32_t bit, bool on)
{
    uint32_t status = rd32(u, REG_GSTS) & GSTS_PERSISTENT;
    wr32(u, REG_GCMD, on ? status | bit : status & ~bit);
    return wait32(u, REG_GSTS, bit, on ? bit : 0);
}

/* A one-shot command (SRTP, WBF): set it with the persistent bits; then
 * wait for its status bit to read `done`. */
static bool global_oneshot(const struct unit *u, uint32_t bit, bool done)
{
    uint32_t status = rd32(u, REG_GSTS) & GSTS_PERSISTENT;
    wr32(u, REG_GCMD, status | bit);
    return wait32(u, REG_GSTS, bit, done ? bit : 0);
}

/* Units that buffer writes to the tables (CAP.RWBF) must flush them before
 * the tables are read again. */
static bool flush_write_buffer(const struct unit *u)
{
    if (!(u->cap & CAP_RWBF))
        return true;
    return global_oneshot(u, GCMD_WBF, false);
}

/*
 * QUEUED INVALIDATION. Interrupt remapping needs it: the unit's cache of
 * remapping entries (the "IEC") can only be flushed with a descriptor in
 * the invalidation queue, not through registers. Once the queue is on,
 * the register way must not be used at all, so context and IOTLB flushes
 * go through the queue too. Every request is followed by a "wait"
 * descriptor that makes the unit write a status word to memory when it
 * has finished everything before it; we watch that word, with the same
 * time limit as every register wait. The queue is only ever one request
 * deep (we wait each time), so it never fills.
 */
static bool qi_submit(struct unit *u, uint64_t low, uint64_t high)
{
    uint32_t done = ++u->qi_sequence;
    if (done == 0)
        done = u->qi_sequence = 1;
    *u->qi_status = 0;
    unsigned at = u->qi_tail;
    unsigned wait_at = (at + 1) % QI_ENTRIES;
    u->qi_queue[at * 2] = low;
    u->qi_queue[at * 2 + 1] = high;
    u->qi_queue[wait_at * 2] = QI_WAIT | QI_WAIT_SW | QI_WAIT_FN | (uint64_t)done << 32;
    u->qi_queue[wait_at * 2 + 1] = u->qi_status_phys;
    flush_if_needed(u, &u->qi_queue[at * 2], 16);
    flush_if_needed(u, &u->qi_queue[wait_at * 2], 16);
    flush_if_needed(u, u->qi_status, sizeof *u->qi_status);
    u->qi_tail = (wait_at + 1) % QI_ENTRIES;
    wr64(u, REG_IQT, (uint64_t)u->qi_tail << 4);
    uint64_t deadline = timer_uptime_ms() + WAIT_MS;
    for (;;) {
        if (!u->coherent)
            iommu_flush_cache((const void *)u->qi_status, sizeof *u->qi_status);
        if (*u->qi_status == done)
            return true;
        uint32_t status = rd32(u, REG_FSTS);
        if (status == 0xFFFFFFFFu || (status & FSTS_IQE))
            return false;                   /* refused a descriptor, or gone */
        if (timer_uptime_ms() > deadline)
            return false;
        cpu_relax();
    }
}

static bool invalidate_context(struct unit *u)
{
    if (!flush_write_buffer(u))
        return false;
    if (u->qi)
        return qi_submit(u, QI_CONTEXT | QI_GLOBAL, 0);
    wr64(u, REG_CCMD, CCMD_ICC | CCMD_GLOBAL);
    return wait64_clear(u, REG_CCMD, CCMD_ICC);
}

/* Forget the cached remapping entry `index` (or all, index < 0). */
static bool invalidate_iec(struct unit *u, int index)
{
    uint64_t low = QI_IEC;
    if (index >= 0)
        low |= QI_IEC_INDEX | (uint64_t)index << 32;
    return qi_submit(u, low, 0);
}

/*
 * Drop every cached translation. Global rather than per domain or per
 * page: mappings change only when a driver allocates or frees DMA memory
 * (setup and teardown, never per transfer), so the simplest correct
 * choice costs nothing measurable. Draining makes sure DMA already in
 * flight with the old translation has finished before we return.
 */
static bool invalidate_iotlb(struct unit *u)
{
    if (!flush_write_buffer(u))
        return false;
    if (u->qi) {
        uint64_t low = QI_IOTLB | QI_GLOBAL;
        if (u->cap & CAP_DRD)
            low |= QI_IOTLB_DR;
        if (u->cap & CAP_DWD)
            low |= QI_IOTLB_DW;
        return qi_submit(u, low, 0);
    }
    uint64_t command = IOTLB_IVT | IOTLB_GLOBAL;
    if (u->cap & CAP_DRD)
        command |= IOTLB_DR;
    if (u->cap & CAP_DWD)
        command |= IOTLB_DW;
    wr64(u, u->iotlb_offset + 8, command);
    if (!wait64_clear(u, u->iotlb_offset + 8, IOTLB_IVT))
        return false;
    return IOTLB_IAIG(rd64(u, u->iotlb_offset + 8)) != 0;   /* 0: refused */
}

/*
 * Stop one device's DMA for good (lock held): bus mastering off and kept
 * off (pci_forbid_dma), state blocked; its driver is told later, outside
 * the lock (tell_drivers). The screen's display is left running (the
 * screen is scanned out by it) - the caller says so in the log. True if it was
 * stopped now.
 */
static bool stop_device(struct device *d, enum iommu_stop_reason why)
{
    if (d->scanout || d->stopped)
        return false;
    pci_forbid_dma(d->pci, true);
    d->stopped = true;
    d->told = false;
    d->stop_reason = why;
    d->state = IOMMU_DEVICE_BLOCKED;
    devices_stopped++;
    return true;
}

/*
 * A unit stopped answering while translating (a register or queue wait
 * timed out): FAIL CLOSED (see the top). Translation stays on - its
 * tables are still ours, and whatever the unit still does, it does with
 * them - and every device it guards has its DMA stopped. Lock held; the
 * drivers are told after it is let go (iommu_poll_faults' pattern: they
 * may call back into the DMA layer).
 */
static void unit_fail(struct unit *u, const char *what)
{
    if (u->failed)
        return;
    u->failed = true;
    size_t stopped = 0, displays = 0;
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (d->unit != u)
            continue;
        if (stop_device(d, IOMMU_STOP_UNIT_FAILED)) {
            __atomic_store_n(&d->quarantine_due, false, __ATOMIC_RELAXED);
            stopped++;
        } else if (d->scanout) {
            displays++;
        }
    }
    klog_fail("IOMMU %s: %s timed out; it is taken for failed: the DMA of its %zu device(s) "
              "is stopped (bus mastering off), translation stays on - nothing is let through "
              "untranslated", u->name, what, stopped);
    if (displays > 0)
        klog_warn("IOMMU %s: the display the screen is drawn through keeps running (the "
                  "screen is scanned out by it)", u->name);
    driver_fail(DRIVER_IOMMU, u->name, "stopped answering: its devices' DMA is stopped");
    /* Told outside the lock: iommu_poll_faults' loop does it for every
     * device that is stopped and not yet told. */
    __atomic_store_n(&tell_pending, true, __ATOMIC_RELEASE);
    semaphore_up(&fault_wake);
}

/* ---- context entries ------------------------------------------------------ */

static void flush_if_needed(const struct unit *u, const volatile void *p, size_t length)
{
    if (!u->coherent)
        iommu_flush_cache((const void *)p, length);
}

static volatile uint64_t *context_entry(struct unit *u, uint8_t bus, uint8_t devfn)
{
    if (u->context[bus] == PHYS_NULL) {
        phys_addr_t table = pmm_alloc_page_zeroed();
        if (table == PHYS_NULL)
            return NULL;
        flush_if_needed(u, phys_to_virt(table), PAGE_SIZE);
        u->context[bus] = table;
        u->context_pages++;
        volatile uint64_t *root = phys_to_virt(u->root);
        root[bus * 2 + 1] = 0;
        root[bus * 2] = table | CTX_PRESENT;
        flush_if_needed(u, &root[bus * 2], 16);
    }
    volatile uint64_t *table = phys_to_virt(u->context[bus]);
    return &table[devfn * 2];
}

/*
 * Point a device's context entry somewhere: `table` (a domain's page
 * tables) with domain id `did`, or pass-through if table is PHYS_NULL.
 * An entry is 128 bits and the unit may read it at any moment, so a
 * present entry is first made not-present and flushed from the unit's
 * cache; only then are both halves rewritten (upper first, the present bit
 * last). A DMA that hits the short gap is refused and logged, which is
 * why devices only change domain when they are quiet (see the top).
 */
static int set_context(struct unit *u, struct device *d, phys_addr_t table, uint32_t did)
{
    volatile uint64_t *entry = context_entry(u, d->bus, d->devfn);
    if (entry == NULL)
        return -ENOMEM;
    if ((entry[0] & CTX_PRESENT) && u->translating) {
        entry[0] = 0;
        flush_if_needed(u, entry, 16);
        if (!invalidate_context(u) || !invalidate_iotlb(u)) {
            unit_fail(u, "a cache invalidation");
            return 0;
        }
    }
    uint64_t low = CTX_PRESENT;
    if (table == PHYS_NULL && u->pass_through)
        low |= CTX_TT_PASS;
    else
        low |= (table != PHYS_NULL ? table : u->identity.root) & ~0xFFFull;
    entry[1] = (uint64_t)(u->levels - 2) | (uint64_t)did << 8;
    entry[0] = low;
    flush_if_needed(u, entry, 16);
    if (u->translating && (!invalidate_context(u) || !invalidate_iotlb(u)))
        unit_fail(u, "a cache invalidation");
    return 0;
}

/* ---- domains -------------------------------------------------------------- */

static uint32_t config_read(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);

/* Identity-map every RMRR that names this device into its own tables. */
static int map_rmrrs(struct device *d)
{
    for (size_t r = 0; r < dmar.rmrr_count; r++) {
        const struct dmar_rmrr *rm = &dmar.rmrrs[r];
        if (rm->segment != 0)
            continue;
        bool mine = false;
        for (size_t s = 0; s < rm->scope_count && !mine; s++) {
            struct dmar_target t;
            if (dmar_resolve_scope(&rm->scopes[s], config_read, &t) && dmar_target_covers(&t, d->bus, d->devfn))
                mine = true;
        }
        if (!mine)
            continue;
        /* Page by page: two RMRRs of a device may overlap, and a page is
         * mapped once (iommu_pt_map refuses a second owner). */
        size_t pages = (size_t)((rm->limit - rm->base + 1) / PAGE_SIZE);
        for (size_t p = 0; p < pages; p++) {
            uint64_t at = rm->base + p * PAGE_SIZE;
            phys_addr_t already;
            unsigned rights;
            if (iommu_pt_lookup(&d->pt, at, &already, &rights))
                continue;
            int err = iommu_pt_map(&d->pt, at, at, 1, IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE, 12);
            if (err < 0)
                return err;
        }
    }
    return 0;
}

/* Give the device page tables and a domain id of its own (once). */
static int own_domain(struct device *d)
{
    struct unit *u = d->unit;
    if (d->pt.root == PHYS_NULL) {
        if (u->next_did >= u->domains)
            return -ENOSPC;
        int err = iommu_pt_init(&d->pt, u->levels, u->coherent);
        if (err < 0)
            return err;
        if (d->has_rmrr && (err = map_rmrrs(d)) < 0) {
            iommu_pt_destroy(&d->pt);
            return err;
        }
        d->did = u->next_did++;
    }
    return set_context(u, d, d->pt.root, d->did);
}

static struct device *find_device(const struct pci_device *pci)
{
    if (pci == NULL)
        return NULL;
    for (size_t i = 0; i < device_count; i++)
        if (devices[i].bus == pci->bus && devices[i].devfn == (pci->slot << 3 | pci->function))
            return &devices[i];
    return NULL;
}

/* ---- the DMA layer's calls --------------------------------------------------- */

int iommu_map(const struct pci_device *dev, uint64_t iova, phys_addr_t phys, size_t pages,
              unsigned access)
{
    if (!active)
        return 0;
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = 0;
    if (d == NULL || d->unit == NULL || !d->unit->translating)
        goto out;
    /* Stopped (a failed unit, a quarantine): no new DMA for it. */
    if (d->stopped || d->unit->failed) {
        err = -EIO;
        goto out;
    }
    if (d->state != IOMMU_DEVICE_PRIVATE) {
        err = own_domain(d);
        if (err < 0) {
            klog_warn("IOMMU: %02x:%02x.%u can't get a domain of its own (%s)", d->bus,
                      d->devfn >> 3, d->devfn & 7, error_name(err));
            goto out;
        }
        if (d->unit->failed) {
            err = -EIO;                     /* the unit failed meanwhile */
            goto out;
        }
        d->state = IOMMU_DEVICE_PRIVATE;
        klog_detail("IOMMU: %02x:%02x.%u %s now reaches only its own memory", d->bus,
                    d->devfn >> 3, d->devfn & 7, pci_class_name(d->pci));
    }
    err = iommu_pt_map(&d->pt, iova, phys, pages, access, 12);
    if (err == -EEXIST)
        klog_warn("IOMMU: %02x:%02x.%u: %#lx mapped twice; refused (one owner per page)",
                  d->bus, d->devfn >> 3, d->devfn & 7, (unsigned long)iova);
    /* A unit in caching mode may have cached the "not present" entries:
     * those must go too. Others only need their write buffer flushed. */
    if (err == 0 && (d->unit->cap & CAP_CM) && !invalidate_iotlb(d->unit))
        unit_fail(d->unit, "an IOTLB invalidation");
    else if (err == 0 && !flush_write_buffer(d->unit))
        unit_fail(d->unit, "a write buffer flush");
out:
    mutex_unlock(&lock);
    return err;
}

/* Tests only (K1070; under `lock`): see iommu_test_unmap_unit_failed. */
static const struct pci_device *unmap_failed_scope;

void iommu_test_unmap_unit_failed(const struct pci_device *dev)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    unmap_failed_scope = dev;
    mutex_unlock(&lock);
}

bool iommu_test_mapped(const struct pci_device *dev, uint64_t iova)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    phys_addr_t phys;
    unsigned access;
    bool mapped = d != NULL && d->pt.root != PHYS_NULL &&
                  iommu_pt_lookup(&d->pt, iova, &phys, &access);
    mutex_unlock(&lock);
    return mapped;
}

/*
 * A FAILED UNIT (K1070; audit 10, platform 8). Before, an unmap on a unit
 * taken for failed did nothing and said 0: dma.c then zeroed the pages and
 * gave them to the page allocator while the device's tables - "the second
 * wall, for a device that ignores the command register" - still named
 * them. Now the tables are cleared all the same (plain memory: the unit
 * walks them on its next miss), and since no invalidation can be
 * confirmed, the answer is IOMMU_UNMAP_UNCONFIRMED: the memory is never
 * reused. The same when this unmap's own IOTLB flush is not confirmed.
 */
int iommu_unmap(const struct pci_device *dev, uint64_t iova, size_t pages)
{
    if (!active)
        return 0;
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = 0;
    if (d != NULL && d->unit != NULL && d->unit->translating &&
        d->pt.root != PHYS_NULL && (d->state == IOMMU_DEVICE_PRIVATE || d->stopped)) {
        /* (A stopped device's bus mastering is off: its memory may be
         * reused once the tables no longer name it either.) */
        bool failed = d->unit->failed || (unmap_failed_scope != NULL && unmap_failed_scope == dev);
        err = iommu_pt_unmap(&d->pt, iova, pages);
        /* Only when the unit has dropped its cached copy may the memory be
         * handed to someone else. */
        if (err == 0 && failed) {
            err = IOMMU_UNMAP_UNCONFIRMED;
        } else if (err == 0 && !invalidate_iotlb(d->unit)) {
            unit_fail(d->unit, "an IOTLB invalidation");
            err = IOMMU_UNMAP_UNCONFIRMED;
        }
    }
    mutex_unlock(&lock);
    return err;
}

bool iommu_active(void)
{
    return active;
}

enum iommu_device_state iommu_device_state(const struct pci_device *dev)
{
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    enum iommu_device_state state = d != NULL ? d->state : IOMMU_DEVICE_UNTRANSLATED;
    mutex_unlock(&lock);
    return state;
}

const char *iommu_device_state_name(enum iommu_device_state state)
{
    switch (state) {
    case IOMMU_DEVICE_UNTRANSLATED: return "untranslated";
    case IOMMU_DEVICE_PASSTHROUGH:  return "passthrough";
    case IOMMU_DEVICE_BLOCKED:      return "blocked";
    case IOMMU_DEVICE_PRIVATE:      return "private";
    }
    return "?";
}

/* ---- faults ------------------------------------------------------------------- */

const char *iommu_fault_reason_name(uint8_t reason)
{
    switch (reason) {
    case 0x01: return "no root entry for its bus";
    case 0x02: return "no context entry: the device is not known";
    case 0x03: return "its context entry is invalid";
    case 0x04: return "address beyond the unit's width";
    case 0x05: return "write to memory it may not write";
    case 0x06: return "read from memory it may not read";
    case 0x07: return "a page table address is invalid";
    case 0x08: return "the root table address is invalid";
    case 0x09: return "the context table address is invalid";
    case 0x0A: return "reserved bits set in a root entry";
    case 0x0B: return "reserved bits set in a context entry";
    case 0x0C: return "reserved bits set in a page table entry";
    case 0x0D: return "translation type blocked";
    case 0x20: return "the interrupt message is malformed";
    case 0x21: return "it names an entry beyond the remapping table";
    case 0x22: return "it names an empty remapping entry";
    case 0x23: return "the remapping table could not be read";
    case 0x24: return "reserved bits set in its remapping entry";
    case 0x25: return "old-format interrupts are blocked";
    case 0x26: return "it names another device's remapping entry";
    case 0x27: return "it names a posted remapping entry";
    default:   return "unknown reason";
    }
}

static void log_fault(const struct iommu_fault *f)
{
    const struct pci_device *pci = NULL;
    for (size_t i = 0; i < device_count; i++)
        if (devices[i].bus == f->bus && devices[i].devfn == f->devfn)
            pci = devices[i].pci;
    if (f->interrupt) {
        klog_warn("IOMMU blocked an interrupt from %02x:%02x.%u (%s), remapping entry %u: %s",
                  f->bus, f->devfn >> 3, f->devfn & 7,
                  pci != NULL ? pci_class_name(pci) : "unknown device", f->index,
                  iommu_fault_reason_name(f->reason));
        return;
    }
    /* The two refusals a device without a mapping gets are the same
     * story, "it may not touch that memory": say so in plain words. */
    bool no_mapping = f->reason == 0x05 || f->reason == 0x06;
    klog_warn("IOMMU blocked a DMA %s by %02x:%02x.%u (%s) at %#lx: %s",
              f->write ? "write" : "read", f->bus, f->devfn >> 3, f->devfn & 7,
              pci != NULL ? pci_class_name(pci) : "unknown device", (unsigned long)f->address,
              no_mapping ? "not its memory" : iommu_fault_reason_name(f->reason));
}

/* One more refused DMA access of bus/devfn, in its one-second window
 * (fault_lock held): over the limit, it is due for quarantine. */
static void count_device_fault(uint8_t bus, uint8_t devfn, uint64_t now)
{
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (d->bus != bus || d->devfn != devfn)
            continue;
        if (now - d->fault_window_start >= 1000) {
            d->fault_window_start = now;
            d->fault_window_count = 0;
        }
        if (++d->fault_window_count > quarantine_faults && !d->stopped) {
            __atomic_store_n(&d->quarantine_due, true, __ATOMIC_RELEASE);
            __atomic_store_n(&tell_pending, true, __ATOMIC_RELEASE);
        }
        return;
    }
}

/*
 * Quarantine the devices that are due, then tell the drivers of every
 * device stopped since the last time (a quarantine, a failed unit) -
 * outside the lock, as a driver's answer may well be to free its DMA
 * memory (dma.h -> iommu_unmap, which takes the lock).
 *
 * One driver at a time (K1070): the lock is taken again for each, and
 * the one to tell is copied out under it. A list of all of them on the
 * stack was 4 KiB (PCI_MAX_DEVICES entries) on the fault thread's and
 * every caller's stack; a static list would need a lock of its own held
 * across the drivers' answers. Stops are rare, so the rescan costs
 * nothing that matters. (Thread context only: it takes a mutex - never
 * from an interrupt, an NMI or a panic.)
 */
static void stop_and_tell(void)
{
    if (!__atomic_exchange_n(&tell_pending, false, __ATOMIC_ACQ_REL))
        return;
    mutex_lock(&lock);
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (!__atomic_exchange_n(&d->quarantine_due, false, __ATOMIC_ACQ_REL))
            continue;
        uint32_t seen = d->fault_window_count;
        if (d->scanout) {
            klog_warn("IOMMU: display %02x:%02x.%u made %u refused accesses in a second; "
                      "it keeps running (the screen is scanned out by it)", d->bus,
                      d->devfn >> 3, d->devfn & 7, seen);
        } else if (stop_device(d, IOMMU_STOP_QUARANTINE)) {
            /* Its context entry too: nothing it sends is translated now.
             * (Bus mastering off already stops it; this is the second
             * wall, for a device that ignores the command register.) */
            if (d->unit != NULL && d->unit->translating && !d->unit->failed)
                (void)set_context(d->unit, d, d->unit->blocked.root, DID_BLOCKED);
            klog_fail("IOMMU: %02x:%02x.%u (%s) made %u refused DMA accesses in a second: "
                      "quarantined - its DMA is stopped for this boot and its driver told",
                      d->bus, d->devfn >> 3, d->devfn & 7, pci_class_name(d->pci), seen);
        }
    }
    /* The device table is built once, at iommu_init, and never shrinks:
     * an index carried across the unlocked calls stays valid. */
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (!d->stopped || d->told)
            continue;
        d->told = true;
        if (d->on_stop == NULL) {
            klog_detail("IOMMU: %02x:%02x.%u has no driver that asked to hear of it",
                        d->bus, d->devfn >> 3, d->devfn & 7);
            continue;
        }
        const struct pci_device *pci = d->pci;
        iommu_stop_fn fn = d->on_stop;
        void *context = d->on_stop_context;
        enum iommu_stop_reason why = d->stop_reason;
        mutex_unlock(&lock);
        fn(pci, why, context);
        mutex_lock(&lock);
    }
    mutex_unlock(&lock);
}

size_t iommu_poll_faults(void)
{
    enum { BATCH = 16 };
    struct iommu_fault batch[BATCH];
    size_t batch_count = 0, found = 0;
    uint64_t now = timer_uptime_ms();

    uint64_t flags = spin_lock_irqsave(&fault_lock);
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        if (u->regs == NULL || u->refused)
            continue;
        uint32_t status = rd32(u, REG_FSTS);
        if (status == 0xFFFFFFFFu || !(status & (FSTS_PPF | FSTS_PFO)))
            continue;
        for (size_t r = 0; r < u->fault_records; r++) {
            size_t at = u->fault_offset + r * 16;
            uint64_t high = rd64(u, at + 8);
            if (!(high & FRCD_F))
                continue;
            uint64_t low = rd64(u, at);
            struct iommu_fault f = {
                .bus = (uint8_t)(high >> 8), .devfn = (uint8_t)high,
                .address = low & ~0xFFFull,
                .reason = (uint8_t)(high >> 32),
                .write = !(high & FRCD_T),
            };
            /* Remapping faults (0x20 and up) carry the entry's index in
             * bits 48-63 instead of an address. */
            if (f.reason >= 0x20 && f.reason < 0x30) {
                f.interrupt = true;
                f.index = (uint16_t)(low >> 48);
                f.address = 0;
                f.write = false;
                interrupt_fault_total++;
            }
            wr32(u, at + 12, 1u << 31);     /* F is write-1-to-clear */
            found++;
            fault_total++;
            if (!f.interrupt)
                count_device_fault(f.bus, f.devfn, now);
            last_fault = f;
            have_last_fault = true;
            if (now - log_window_start >= FAULT_LOG_WINDOW_MS) {
                log_window_start = now;
                log_window_lines = 0;
            }
            if (log_window_lines < FAULT_LOG_LINES && batch_count < BATCH) {
                log_window_lines++;
                batch[batch_count++] = f;
            } else {
                faults_unlogged++;
            }
        }
        if (status & FSTS_PFO)
            faults_unlogged++;              /* at least one lost entirely */
        wr32(u, REG_FSTS, status & FSTS_CLEARABLE);
    }
    uint64_t unlogged = faults_unlogged;
    spin_unlock_irqrestore(&fault_lock, flags);

    /* Logging outside the spinlock: klog takes locks of its own. */
    for (size_t i = 0; i < batch_count; i++)
        log_fault(&batch[i]);
    if (batch_count > 0 && log_window_lines >= FAULT_LOG_LINES)
        klog_warn("IOMMU: more faults are counted but not logged for %d s (%lu so far)",
                  FAULT_LOG_WINDOW_MS / 1000, (unsigned long)unlogged);
    stop_and_tell();
    return found;
}

int iommu_on_stop(const struct pci_device *dev, iommu_stop_fn fn, void *context)
{
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = d != NULL ? 0 : -ENODEV;
    if (d != NULL) {
        d->on_stop = fn;
        d->on_stop_context = context;
    }
    mutex_unlock(&lock);
    return err;
}

bool iommu_device_stopped(const struct pci_device *dev)
{
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    bool stopped = d != NULL && d->stopped;
    mutex_unlock(&lock);
    return stopped;
}

const char *iommu_stop_reason_text(enum iommu_stop_reason why)
{
    switch (why) {
    case IOMMU_STOP_QUARANTINE:  return "too many refused DMA accesses in a second";
    case IOMMU_STOP_UNIT_FAILED: return "its IOMMU unit failed";
    }
    return "for an unknown reason";
}

void iommu_report_stop(int driver, const struct pci_device *pci, const char *name,
                       enum iommu_stop_reason why)
{
    char where[16] = "pretend";
    if (pci != NULL)
        driver_pci_name(pci, where);
    char text[96];
    ksnprintf(text, sizeof text, "stopped by the IOMMU (%s); its driver gave it up",
              iommu_stop_reason_text(why));
    klog_fail("%s (%s): %s", name != NULL ? name : "a device", where, text);
    if (pci == NULL)
        return;
    driver_detach((enum driver_id)driver, where);
    driver_fail((enum driver_id)driver, where, text);
}

iommu_stop_fn iommu_test_stop_fn(const struct pci_device *dev)
{
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    iommu_stop_fn fn = d != NULL ? d->on_stop : NULL;
    mutex_unlock(&lock);
    return fn;
}

uint32_t iommu_test_quarantine_limit(uint32_t per_second)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    uint32_t was = quarantine_faults;
    quarantine_faults = per_second != 0 ? per_second : QUARANTINE_FAULTS;
    spin_unlock_irqrestore(&fault_lock, flags);
    return was;
}

int iommu_test_fail_closed(const struct pci_device *dev)
{
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = d == NULL || d->unit == NULL || !d->unit->translating ? -ENODEV
            : stop_device(d, IOMMU_STOP_UNIT_FAILED) ? 0 : -EBUSY;
    if (err == 0)
        klog_info("IOMMU: %02x:%02x.%u stopped as its failed unit's devices are (test)",
                  d->bus, d->devfn >> 3, d->devfn & 7);
    mutex_unlock(&lock);
    if (err == 0) {
        __atomic_store_n(&tell_pending, true, __ATOMIC_RELEASE);
        stop_and_tell();
    }
    return err;
}

int iommu_test_release(const struct pci_device *dev)
{
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = d == NULL || !d->stopped ? -EINVAL : 0;
    if (err == 0) {
        d->stopped = false;
        d->told = false;
        if (devices_stopped > 0)
            devices_stopped--;
        uint64_t flags = spin_lock_irqsave(&fault_lock);
        d->fault_window_count = 0;
        spin_unlock_irqrestore(&fault_lock, flags);
        /* Back to its own domain if it had one, else blocked; DMA allowed
         * again (the caller switches bus mastering on). */
        if (d->pt.root != PHYS_NULL && set_context(d->unit, d, d->pt.root, d->did) == 0)
            d->state = IOMMU_DEVICE_PRIVATE;
        pci_forbid_dma(d->pci, false);
    }
    mutex_unlock(&lock);
    return err;
}

bool iommu_last_fault(struct iommu_fault *out)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    bool have = have_last_fault;
    if (have)
        *out = last_fault;
    spin_unlock_irqrestore(&fault_lock, flags);
    return have;
}

/* The units' fault event: a message on fault_vector (iommu_init). It
 * only wakes the thread; reading the records takes a lock and logging. */
static void fault_interrupt(void *context)
{
    (void)context;
    semaphore_up(&fault_wake);
}

static void fault_interrupt_mask_all(void)
{
    for (size_t i = 0; i < unit_count; i++)
        if (units[i].regs != NULL && units[i].translating)
            wr32(&units[i], REG_FECTL, FECTL_IM);
}

/*
 * Read the faults when the interrupt says there are some - and, as a
 * safety net, every FAULT_SAFETY_MS anyway (every FAULT_THREAD_MS without
 * the interrupt). If the net catches faults twice in a row with no
 * interrupt since the last look, the interrupt does not work on this
 * machine: it is masked and the thread polls quickly again, as before.
 */
static int fault_thread(void *argument)
{
    (void)argument;
    uint64_t seen_interrupts = 0;
    unsigned silent_catches = 0;
    for (;;) {
        bool irq = __atomic_load_n(&fault_irq_on, __ATOMIC_ACQUIRE);
        int woken = semaphore_down_timeout(&fault_wake, irq ? FAULT_SAFETY_MS : FAULT_THREAD_MS);
        if (!active)
            continue;
        stop_and_tell();            /* a unit failed under the lock meanwhile */
        size_t found = iommu_poll_faults();
        if (!irq)
            continue;
        uint64_t interrupts = irq_vector_count(fault_vector);
        if (woken != 0 && found > 0 && interrupts == seen_interrupts) {
            if (++silent_catches >= 2) {
                __atomic_store_n(&fault_irq_on, false, __ATOMIC_RELEASE);
                fault_interrupt_mask_all();
                klog_warn("IOMMU: faults were found without their interrupt; back to "
                          "looking every %d ms", FAULT_THREAD_MS);
            }
        } else if (found > 0) {
            silent_catches = 0;
        }
        seen_interrupts = interrupts;
    }
    return 0;
}

void iommu_get_stats(struct iommu_stats *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&lock);
    out->units = unit_count;
    for (size_t i = 0; i < unit_count; i++) {
        const struct unit *u = &units[i];
        if (u->translating)
            out->units_translating++;
        out->table_pages += u->context_pages + (u->root ? 1 : 0) + u->blocked.table_pages +
                            u->identity.table_pages;
    }
    for (size_t i = 0; i < device_count; i++) {
        const struct device *d = &devices[i];
        switch (d->state) {
        case IOMMU_DEVICE_PRIVATE:     out->devices_private++; break;
        case IOMMU_DEVICE_BLOCKED:     out->devices_blocked++; break;
        case IOMMU_DEVICE_PASSTHROUGH: out->devices_passthrough++; break;
        default:                       out->devices_untranslated++; break;
        }
        out->mapped_pages += d->pt.mapped_pages;
        out->table_pages += d->pt.table_pages;
    }
    out->devices_stopped = devices_stopped;
    for (size_t i = 0; i < unit_count; i++)
        out->units_failed += units[i].failed;
    for (size_t i = 0; i < unit_count; i++) {
        if (units[i].ir == IR_ON || units[i].ir == IR_TRIAL)
            out->units_remapping++;
        out->remap_entries += iommu_irt_in_use(&units[i].irt_used);
    }
    mutex_unlock(&lock);
    out->fault_interrupt = __atomic_load_n(&fault_irq_on, __ATOMIC_ACQUIRE);
    out->fault_interrupts = out->fault_interrupt ? irq_vector_count(fault_vector) : 0;
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    out->faults = fault_total;
    out->interrupt_faults = interrupt_fault_total;
    out->faults_not_logged = faults_unlogged;
    spin_unlock_irqrestore(&fault_lock, flags);
}

/* ---- finding out who is behind which unit --------------------------------------- */

static uint32_t config_read(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset)
{
    struct pci_device d = { .bus = bus, .slot = device, .function = function };
    return pci_read32(&d, offset);
}

/* Does this bridge speak PCI Express? A conventional PCI bridge (or a
 * PCIe-to-PCI bridge) hides the devices behind it: their DMA arrives with
 * the bridge's requester id, not their own (see unit_has_hidden_devices). */
static bool bridge_is_express(const struct pci_device *bridge)
{
    if (!(pci_read16(bridge, 0x06) & (1u << 4)))
        return false;                           /* no capability list */
    uint8_t at = (uint8_t)(pci_read32(bridge, 0x34) & 0xFC);
    for (int guard = 0; at >= 0x40 && guard < 48; guard++) {
        uint32_t header = pci_read32(bridge, at);
        if ((header & 0xFF) == 0x10) {          /* the PCI Express capability */
            unsigned type = (header >> 20) & 0xF;
            return type != 7;                   /* 7: PCIe-to-PCI bridge */
        }
        at = (uint8_t)((header >> 8) & 0xFC);
    }
    return false;
}

/* Is the device behind a bridge that hides requester ids? Walks up the
 * bridges by bus number (at most 8 steps: no real tree is deeper, and a
 * broken configuration must not make us loop). */
static bool behind_hiding_bridge(uint8_t bus)
{
    for (int depth = 0; bus != 0 && depth < 8; depth++) {
        const struct pci_device *parent = NULL;
        for (size_t i = 0; i < pci_device_count(); i++) {
            const struct pci_device *b = pci_device_at(i);
            if (b->header_type == 1 && ((pci_read32(b, 0x18) >> 8) & 0xFF) == bus)
                parent = b;
        }
        if (parent == NULL)
            return false;                       /* a root bus of its own */
        if (!bridge_is_express(parent))
            return true;
        bus = parent->bus;
    }
    return false;
}

static struct unit *unit_for(uint8_t bus, uint8_t devfn)
{
    /* A unit that lists the device (or a bridge above it) first ... */
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        if (u->desc->segment != 0 || u->desc->include_all)
            continue;
        for (size_t s = 0; s < u->desc->scope_count; s++)
            if (u->resolved[s] && dmar_target_covers(&u->targets[s], bus, devfn))
                return u;
    }
    /* ... else the one that takes all the others. */
    for (size_t i = 0; i < unit_count; i++)
        if (units[i].desc->segment == 0 && units[i].desc->include_all)
            return &units[i];
    return NULL;
}

/* ---- switching a unit on ------------------------------------------------------- */

/* Smallest page table depth the unit supports that reaches every address
 * a DMA buffer or an RMRR can have. 0 if none does. */
static unsigned choose_levels(uint64_t cap)
{
    unsigned mgaw = CAP_MGAW(cap);
    for (unsigned levels = 3; levels <= 5; levels++) {
        if (!(CAP_SAGAW(cap) & (1u << (levels - 2))))
            continue;
        unsigned bits = iommu_pt_address_bits(levels);
        if (bits > mgaw)
            bits = mgaw;
        if (bits >= 64 || highest_address <= (1ull << bits))
            return levels;
    }
    return 0;
}

/* All RAM, identity-mapped with the biggest pages the unit allows - for a
 * unit without pass-through support (rare: early VT-d versions). */
static int build_identity(struct unit *u)
{
    int err = iommu_pt_init(&u->identity, u->levels, u->coherent);
    if (err < 0)
        return err;
    unsigned shift = (u->cap & CAP_SLLPS_1G) ? 30 : 21;
    uint64_t size = 1ull << shift;
    size_t pages = (size_t)((highest_address + size - 1) / size);
    err = iommu_pt_map(&u->identity, 0, 0, pages, IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE, shift);
    if (err < 0)
        iommu_pt_destroy(&u->identity);
    return err;
}

static void unit_release(struct unit *u)
{
    for (unsigned bus = 0; bus < 256; bus++)
        if (u->context[bus] != PHYS_NULL)
            pmm_free_page(u->context[bus]);
    memset(u->context, 0, sizeof u->context);
    u->context_pages = 0;
    if (u->root != PHYS_NULL)
        pmm_free_page(u->root);
    u->root = PHYS_NULL;
    iommu_pt_destroy(&u->blocked);
    iommu_pt_destroy(&u->identity);
    for (size_t i = 0; i < device_count; i++)
        if (devices[i].unit == u)
            devices[i].state = IOMMU_DEVICE_UNTRANSLATED;
}

/* Check one unit and switch it on. NULL on success, else why not. */
static const char *unit_start(struct unit *u)
{
    /* Registers: the first page holds everything we need to decide; the
     * fault and IOTLB registers may lie further (their offsets are in the
     * capabilities), then the mapping grows. */
    u->regs_size = PAGE_SIZE;
    u->regs = vmm_map_physical(u->desc->base, u->regs_size, VMM_WRITE | VMM_UNCACHED);
    if (u->regs == NULL)
        return "its registers could not be mapped";
    uint32_t version = rd32(u, REG_VER);
    u->cap = rd64(u, REG_CAP);
    u->ecap = rd64(u, REG_ECAP);
    if (version == 0 || version == 0xFFFFFFFFu || u->cap == ~0ull || u->cap == 0)
        return "it does not answer";
    u->fault_offset = CAP_FRO(u->cap);
    u->fault_records = CAP_NFR(u->cap);
    u->iotlb_offset = ECAP_IRO(u->ecap);
    size_t needed = u->fault_offset + u->fault_records * 16;
    if (u->iotlb_offset + 16 > needed)
        needed = u->iotlb_offset + 16;
    if (needed > (64u << 10))
        return "its register layout is impossible";
    if (needed > u->regs_size) {
        vmm_unmap_physical((void *)u->regs, u->regs_size);
        u->regs_size = ALIGN_UP(needed, PAGE_SIZE);
        u->regs = vmm_map_physical(u->desc->base, u->regs_size, VMM_WRITE | VMM_UNCACHED);
        if (u->regs == NULL)
            return "its registers could not be mapped";
    }
    klog_detail("IOMMU %s at %#lx: VT-d %u.%u, %u-bit addresses, %s%s%s", u->name,
                (unsigned long)u->desc->base, (version >> 4) & 0xF, version & 0xF,
                CAP_MGAW(u->cap), u->desc->include_all ? "all other devices" : "listed devices",
                (u->ecap & ECAP_C) ? "" : ", tables not cache coherent",
                (u->cap & CAP_CM) ? ", caching mode" : "");

    u->levels = choose_levels(u->cap);
    if (u->levels == 0)
        return "it can't reach all of memory";
    u->coherent = (u->ecap & ECAP_C) != 0;
    u->pass_through = (u->ecap & ECAP_PT) != 0;
    u->domains = 1u << (4 + 2 * CAP_ND(u->cap));
    if (u->domains > 65536)
        u->domains = 65536;
    if (!u->pass_through && !(u->cap & (CAP_SLLPS_2M | CAP_SLLPS_1G)))
        return "it has neither pass-through nor large pages";

    /* What the firmware left on. Interrupt remapping belongs to tables we
     * don't own: leave the unit alone. Queued invalidation and translation
     * we take over (their tables may lie in memory we will reuse). */
    uint32_t status = rd32(u, REG_GSTS);
    if (status & GCMD_IRE)
        return "the firmware left interrupt remapping on";
    if ((status & GCMD_QIE) && !global_command(u, GCMD_QIE, false))
        return "queued invalidation, left on by the firmware, won't switch off";
    if ((status & GCMD_TE) && !global_command(u, GCMD_TE, false))
        return "translation, left on by the firmware, won't switch off";
    if (status & GCMD_TE)
        klog_info("IOMMU %s: the firmware had left translation on; switched off to start over",
                  u->name);

    u->root = pmm_alloc_page_zeroed();
    if (u->root == PHYS_NULL || iommu_pt_init(&u->blocked, u->levels, u->coherent) < 0 ||
        (!u->pass_through && build_identity(u) < 0)) {
        unit_release(u);
        return "out of memory for its tables";
    }
    flush_if_needed(u, phys_to_virt(u->root), PAGE_SIZE);
    u->next_did = DID_FIRST_OWN;
    if (!u->pass_through)
        klog_detail("IOMMU %s has no pass-through: \"all memory\" is an identity map with "
                    "%s pages", u->name, (u->cap & CAP_SLLPS_1G) ? "1 GiB" : "2 MiB");

    /* Every device it guards: pass-through if its bus mastering is on (it
     * may be doing DMA the firmware started), blocked if it is off (G6: it
     * does none, so it needs none - until a driver's first allocation
     * gives it its own domain). The display the screen is drawn through:
     * pass-through always (K1055: only that one). */
    size_t quiet = 0;
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (d->unit != u)
            continue;
        bool blocked = !d->scanout && !pci_bus_master(d->pci);
        int err = !blocked ? set_context(u, d, PHYS_NULL, DID_PASSTHROUGH)
                : d->has_rmrr ? own_domain(d)
                              : set_context(u, d, u->blocked.root, DID_BLOCKED);
        if (err < 0) {
            unit_release(u);
            return "out of memory for its context tables";
        }
        d->state = blocked ? IOMMU_DEVICE_BLOCKED : IOMMU_DEVICE_PASSTHROUGH;
        quiet += blocked;
    }
    if (quiet > 0)
        klog_detail("IOMMU %s: %zu device(s) with bus mastering off start blocked", u->name,
                    quiet);

    wr64(u, REG_RTADDR, u->root);
    if (!global_oneshot(u, GCMD_SRTP, true)) {
        unit_release(u);
        return "it did not take the root table";
    }
    if (!invalidate_context(u) || !invalidate_iotlb(u)) {
        unit_release(u);
        return "it did not flush its caches";
    }
    /* Faults are polled (the fault thread): keep the fault interrupt
     * masked, so a fault never sends an interrupt message nobody set up.
     * Then forget what is left from the firmware's time. */
    wr32(u, REG_FECTL, FECTL_IM);
    size_t old = 0;
    for (size_t r = 0; r < u->fault_records; r++) {
        size_t at = u->fault_offset + r * 16;
        if (rd64(u, at + 8) & FRCD_F) {
            wr32(u, at + 12, 1u << 31);
            old++;
        }
    }
    wr32(u, REG_FSTS, rd32(u, REG_FSTS) & FSTS_CLEARABLE);
    if (old > 0)
        klog_detail("IOMMU %s: %zu fault record(s) from before Kovalen cleared", u->name, old);

    if (!global_command(u, GCMD_TE, true)) {
        (void)global_command(u, GCMD_TE, false);
        unit_release(u);
        return "it did not switch translation on";
    }
    u->translating = true;
    /* Firmware may have protected memory regions on (DMA protection while
     * booting). With translation on they are not needed, and they would
     * block pass-through devices from that memory. */
    if ((u->cap & (CAP_PLMR | CAP_PHMR)) && (rd32(u, REG_PMEN) & PMEN_PRS)) {
        wr32(u, REG_PMEN, rd32(u, REG_PMEN) & ~PMEN_EPM);
        if (!wait32(u, REG_PMEN, PMEN_PRS, 0))
            klog_warn("IOMMU %s: the firmware's protected memory regions stay on", u->name);
        else
            klog_detail("IOMMU %s: the firmware's protected memory regions switched off",
                        u->name);
    }
    return NULL;
}

/* The highest address any DMA buffer or RMRR may have: page tables must
 * reach it (the device address of a buffer is its physical address). */
static void find_highest_address(void)
{
    const struct boot_info *boot = boot_info();
    highest_address = 1ull << 32;
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        if (r->type == BOOT_MEMORY_RESERVED || r->type == BOOT_MEMORY_BAD ||
            r->type == BOOT_MEMORY_UNKNOWN)
            continue;
        if (r->base + r->length > highest_address)
            highest_address = r->base + r->length;
    }
    for (size_t i = 0; i < dmar.rmrr_count; i++)
        if (dmar.rmrrs[i].limit + 1 > highest_address)
            highest_address = dmar.rmrrs[i].limit + 1;
}

/* Which devices each unit guards, and the units that must stay off
 * because of them. */
static void assign_devices(void)
{
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        for (size_t s = 0; s < u->desc->scope_count; s++)
            u->resolved[s] = dmar_resolve_scope(&u->desc->scopes[s], config_read, &u->targets[s]);
    }
    /* K1055: only the display the boot picture comes from (pci.c found it:
     * the framebuffer is inside one of its BARs) is the screen's; another
     * display function - the Legion's NVIDIA GPU in hybrid mode, held off
     * with no driver - is a device like any other. If the picture's device
     * is unknown (no framebuffer in any display's BARs), every display is
     * kept, as before K1055: a black screen is worse than a wider gap, and
     * the log says so. */
    const struct pci_device *picture = pci_picture_device();
    size_t display_functions = 0;
    device_count = 0;
    for (size_t i = 0; i < pci_device_count() && device_count < PCI_MAX_DEVICES; i++) {
        const struct pci_device *pci = pci_device_at(i);
        struct device *d = &devices[device_count++];
        memset(d, 0, sizeof *d);
        d->pci = pci;
        d->bus = pci->bus;
        d->devfn = (uint8_t)(pci->slot << 3 | pci->function);
        d->display = pci->class_code == 0x03;
        d->scanout = d->display && (picture == NULL || pci == picture);
        display_functions += d->display;
        d->unit = unit_for(d->bus, d->devfn);
        d->state = IOMMU_DEVICE_UNTRANSLATED;
        for (size_t r = 0; r < dmar.rmrr_count && !d->has_rmrr; r++) {
            const struct dmar_rmrr *rm = &dmar.rmrrs[r];
            for (size_t s = 0; s < rm->scope_count && rm->segment == 0; s++) {
                struct dmar_target t;
                if (dmar_resolve_scope(&rm->scopes[s], config_read, &t) &&
                    dmar_target_covers(&t, d->bus, d->devfn))
                    d->has_rmrr = true;
            }
        }
    }
    if (picture == NULL && display_functions > 0)
        klog_warn("IOMMU: the boot picture's display is not known; all %zu display function(s) "
                  "keep pass-through", display_functions);
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        size_t guarded = 0, displays = 0;
        bool hidden = false;
        for (size_t k = 0; k < device_count; k++) {
            if (devices[k].unit != u)
                continue;
            guarded++;
            if (devices[k].display)
                displays++;
            if (behind_hiding_bridge(devices[k].bus))
                hidden = true;
        }
        u->graphics_only = !u->desc->include_all && guarded > 0 && displays == guarded;
        if (u->desc->segment != 0) {
            u->refused = true;
            klog_info("IOMMU %s: PCI segment %u, which Kovalen does not scan; left off",
                      u->name, u->desc->segment);
        } else if (hidden) {
            /* Their DMA would carry the bridge's id, which has no context
             * entry here: it would all be refused. (Not on the Legion or
             * in QEMU's q35, whose devices are all PCI Express.) */
            u->refused = true;
            klog_info("IOMMU %s: it guards devices behind a conventional PCI bridge; left off",
                      u->name);
        }
    }
}

/* ---- interrupt remapping (K60) ------------------------------------------------- */

bool iommu_ir_disabled_by_boot_option(void)
{
    return boot_weakening_option("intremap=off");   /* never on a release kernel */
}

/*
 * Give a translating unit an (empty) interrupt remapping table, with the
 * invalidation queue it needs; remapping itself stays OFF until the first
 * device's proof (iommu_ir_trial_begin). NULL, or why not. Lock held.
 *
 * THE ORDER (VT-d spec 6.5.2 and 9.10): queue address with the tail at
 * 0, then queue enable; the table's address (IRTA) with its size and
 * format, then "set interrupt remap table pointer" (SIRTP), then a
 * global flush of the unit's cache of entries (IEC). Remapping enable
 * (IRE) comes last, later - and if old-format interrupts are to pass,
 * CFI goes on before IRE.
 *
 * OLD-FORMAT ("compatibility") INTERRUPTS. With remapping on, a message
 * in the old format either passes untouched (CFI = 1) or is refused
 * (CFI = 0, and always in x2APIC mode). Refusing is the point: otherwise
 * any device can still interrupt any CPU by sending the old format. But
 * Kovalen's legacy interrupts come from the 8259 PIC, and on most
 * machines the PIC reaches the boot CPU through its LINT0 pin ("virtual
 * wire" through the local APIC), which never passes the IOMMU. On a
 * machine wired the other way (through the I/O APIC, whose messages DO
 * pass it) blocking them would silence the keyboard. So: blocked when the
 * boot CPU's LINT0 takes the PIC, let through (logged, debt K110)
 * otherwise.
 */
static const char *ir_setup(struct unit *u)
{
    if (!(u->ecap & ECAP_IR))
        return "it can't remap interrupts";
    if (!(u->ecap & ECAP_QI))
        return "it has no invalidation queue, which remapping needs";
    bool x2 = lapic_x2apic_mode();
    if (x2 && !(u->ecap & ECAP_EIM))
        return "the processors run in x2APIC mode, whose ids its entries can't hold";
    u->qi_queue_phys = pmm_alloc_page_zeroed();
    u->qi_status_phys = pmm_alloc_page_zeroed();
    u->irt_phys = pmm_alloc_page_zeroed();
    if (u->qi_queue_phys == PHYS_NULL || u->qi_status_phys == PHYS_NULL ||
        u->irt_phys == PHYS_NULL) {
        if (u->qi_queue_phys != PHYS_NULL)
            pmm_free_page(u->qi_queue_phys);
        if (u->qi_status_phys != PHYS_NULL)
            pmm_free_page(u->qi_status_phys);
        if (u->irt_phys != PHYS_NULL)
            pmm_free_page(u->irt_phys);
        u->qi_queue_phys = u->qi_status_phys = u->irt_phys = PHYS_NULL;
        return "out of memory for its tables";
    }
    u->qi_queue = phys_to_virt(u->qi_queue_phys);
    u->qi_status = phys_to_virt(u->qi_status_phys);
    u->irt = phys_to_virt(u->irt_phys);
    flush_if_needed(u, u->qi_queue, PAGE_SIZE);
    flush_if_needed(u, u->irt, PAGE_SIZE);
    memset(&u->irt_used, 0, sizeof u->irt_used);

    /* The queue: one page (size code 0: 256 entries of 128 bits). */
    u->qi_tail = 0;
    wr64(u, REG_IQT, 0);
    wr64(u, REG_IQA, u->qi_queue_phys);
    if (!global_command(u, GCMD_QIE, true)) {
        (void)global_command(u, GCMD_QIE, false);
        /* The unit may have looked at the page: keep it (3 pages). */
        u->irt = NULL;
        pmm_free_page(u->irt_phys);
        u->irt_phys = PHYS_NULL;
        return "its invalidation queue would not start";
    }
    u->qi = true;
    if (!invalidate_context(u) || !invalidate_iotlb(u)) {
        /* Back to the register interface, which worked until now. */
        (void)global_command(u, GCMD_QIE, false);
        u->qi = false;
        u->irt = NULL;
        pmm_free_page(u->irt_phys);
        u->irt_phys = PHYS_NULL;
        return "its invalidation queue did not answer";
    }

    wr64(u, REG_IRTA, u->irt_phys | (x2 ? 1ull << 11 : 0) | IOMMU_IRT_SIZE_CODE);
    if (!global_oneshot(u, GCMD_SIRTP, true))
        return "it did not take the remapping table";
    if (!invalidate_iec(u, -1))
        return "it did not flush its remapping cache";
    u->ir_x2apic = x2;
    u->ir_compat = !lapic_pic_through_lint0();
    u->ir = IR_READY;
    return NULL;
}

static struct unit *ir_unit_of(const struct pci_device *pci)
{
    struct device *d = find_device(pci);
    return d != NULL ? d->unit : NULL;
}

enum iommu_ir_state iommu_ir_state(const struct pci_device *dev)
{
    if (!active)
        return IOMMU_IR_OFF;
    mutex_lock(&lock);
    struct unit *u = ir_unit_of(dev);
    enum iommu_ir_state state = IOMMU_IR_OFF;
    if (u != NULL) {
        switch (u->ir) {
        case IR_READY: state = IOMMU_IR_UNDECIDED; break;
        case IR_TRIAL: state = IOMMU_IR_TRIAL; break;
        case IR_ON:    state = IOMMU_IR_ON; break;
        default:       state = IOMMU_IR_OFF; break;
        }
    }
    mutex_unlock(&lock);
    return state;
}

/* Remapping off on a unit that had it on (best effort: CFI too). */
static void ir_switch_off(struct unit *u)
{
    (void)global_command(u, GCMD_IRE, false);
    if (u->ir_compat)
        (void)global_command(u, GCMD_CFI, false);
}

bool iommu_ir_trial_begin(const struct pci_device *dev)
{
    if (!active)
        return false;
    mutex_lock(&lock);
    struct unit *u = ir_unit_of(dev);
    bool on = false;
    if (u != NULL && u->ir == IR_READY) {
        if ((u->ir_compat && !global_command(u, GCMD_CFI, true)) ||
            !global_command(u, GCMD_IRE, true)) {
            ir_switch_off(u);
            u->ir = IR_FAILED;
            klog_warn("Interrupt remapping: off - IOMMU %s would not switch it on", u->name);
        } else {
            u->ir = IR_TRIAL;
            on = true;
        }
    }
    mutex_unlock(&lock);
    return on;
}

void iommu_ir_trial_end(const struct pci_device *dev, enum iommu_ir_trial_result result,
                        const char *who)
{
    mutex_lock(&lock);
    struct unit *u = ir_unit_of(dev);
    if (u == NULL || u->ir != IR_TRIAL) {
        mutex_unlock(&lock);
        return;
    }
    if (result == IOMMU_IR_TRIAL_PROVEN) {
        u->ir = IR_ON;
        mutex_unlock(&lock);
        klog_ok("Interrupt remapping: on - %s's test interrupt came through IOMMU %s; every "
                "device interrupt must use an entry made for that device", who, u->name);
        /* The HPET NMI watchdog's plain message would be refused now. */
        hpet_nmi_remapping_on();
        if (u->ir_compat)
            klog_warn("Interrupt remapping: old-format interrupts still pass (the 8259 PIC "
                      "may reach the processor through the I/O APIC here)");
        return;
    }
    ir_switch_off(u);
    u->ir = result == IOMMU_IR_TRIAL_FAILED ? IR_FAILED : IR_READY;
    mutex_unlock(&lock);
    if (result == IOMMU_IR_TRIAL_FAILED)
        klog_warn("Interrupt remapping: off - %s's test interrupt did not come through "
                  "IOMMU %s; devices use plain messages", who, u->name);
}

/* Tests only (K1070): the next remapping-entry flush fails as if the
 * unit's queue had not answered, and the failure it causes stops only the
 * device `iec_failure_scope` - iommu_test_fail_closed's way - instead of
 * every device on the unit, so the rest of the test machine keeps its
 * disks and network. Under `lock`. */
static bool iec_failure_wanted;
static const struct pci_device *iec_failure_scope;

void iommu_test_fail_next_remap_flush(const struct pci_device *scope)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    iec_failure_wanted = scope != NULL;
    iec_failure_scope = scope;
    mutex_unlock(&lock);
}

/* Make the unit forget its cached copy of remapping entry `index` (lock
 * held). False: it did not answer in time, or refused the request. */
static uint64_t remap_flushes;          /* entry flushes asked for (atomic; tests) */

static bool flush_remapping_entry(struct unit *u, int index)
{
    __atomic_add_fetch(&remap_flushes, 1, __ATOMIC_RELAXED);
    if (iec_failure_wanted)
        return false;                   /* (tests: iommu_test_fail_next_remap_flush) */
    return invalidate_iec(u, index);
}

/*
 * A remapping-entry flush the unit did not finish (K1070; lock held). The
 * unit may still hold its old copy of entry `index`, so the entry is
 * RETIRED: it stays taken in the allocator for the rest of the boot and
 * is never handed to another device, whose interrupts would otherwise go
 * where the stale copy says. And the unit is taken for failed, as for a
 * failed context or IOTLB flush: the queue that did not answer carries
 * every other invalidation too (unit_fail: its devices' DMA is stopped,
 * translation stays on - fail closed).
 */
static void remapping_flush_failed(struct unit *u, int index, const char *what)
{
    klog_fail("IOMMU %s: remapping entry %d was %s but the unit did not confirm it forgot "
              "the old one; the entry is retired for this boot", u->name, index, what);
    if (iec_failure_wanted) {
        iec_failure_wanted = false;
        struct device *d = find_device(iec_failure_scope);
        iec_failure_scope = NULL;
        if (d != NULL && stop_device(d, IOMMU_STOP_UNIT_FAILED)) {
            klog_info("IOMMU: %02x:%02x.%u stopped as its failed unit's devices are (test)",
                      d->bus, d->devfn >> 3, d->devfn & 7);
            __atomic_store_n(&tell_pending, true, __ATOMIC_RELEASE);
            semaphore_up(&fault_wake);
        }
        return;
    }
    unit_fail(u, "a remapping entry flush");
}

int iommu_ir_map(const struct pci_device *dev, uint8_t vector, uint32_t apic_id,
                 uint16_t *handle)
{
    if (!active)
        return 0;
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    struct unit *u = d != NULL ? d->unit : NULL;
    int result = 0;
    if (u != NULL && !u->failed && (u->ir == IR_TRIAL || u->ir == IR_ON)) {
        int index = iommu_irt_alloc(&u->irt_used);
        if (index < 0) {
            result = -ENOSPC;
        } else {
            volatile uint64_t *e = &u->irt[index * 2];
            /* Upper half first: the present bit (lower half) comes last. */
            e[1] = iommu_irte_high((uint16_t)(d->bus << 8 | d->devfn));
            e[0] = iommu_irte_low(vector, apic_id, u->ir_x2apic);
            flush_if_needed(u, e, 16);
            if (!flush_remapping_entry(u, index)) {
                /* The unit may hold an older copy of this entry; the
                 * device gets no remapped message, its MSI set-up fails
                 * (pci_msi.c gives everything back). */
                e[0] = 0;
                e[1] = 0;
                flush_if_needed(u, e, 16);
                remapping_flush_failed(u, index, "made");
                result = -EIO;
            } else {
                *handle = (uint16_t)index;
                result = 1;
            }
        }
    } else if (u != NULL && u->failed && (u->ir == IR_TRIAL || u->ir == IR_ON)) {
        result = -EIO;                  /* no new entries on a unit taken for failed */
    }
    mutex_unlock(&lock);
    return result;
}

/* Tests only (K1080): QEMU's DMAR names no HPET, so a test makes the
 * unit of one device stand in for the HPET's (with a made-up source id)
 * to drive iommu_ir_map_hpet_nmi's replacement. Under `lock`. */
static const struct pci_device *test_hpet_dev;
static uint16_t test_hpet_source;

/*
 * Empty the HPET watchdog's current remapping entry and give it back
 * (K1080; lock held). As in iommu_ir_unmap: the entry is cleared, the
 * unit told to forget its cached copy, and only an entry it confirmed it
 * forgot goes back to the allocator - one it may still hold is retired
 * (never handed to another device, whose interrupts the stale copy would
 * route) and the unit is taken for failed. False: the entry was retired.
 */
static bool hpet_entry_release(struct unit *u)
{
    if (!hpet_nmi_handle_valid)
        return true;
    hpet_nmi_handle_valid = false;
    uint16_t index = hpet_nmi_entry;
    if (u == NULL || u->irt == NULL || index == 0 || index >= IOMMU_IRT_ENTRIES)
        return true;
    volatile uint64_t *e = &u->irt[index * 2];
    e[0] = 0;                                   /* not present first */
    e[1] = 0;
    flush_if_needed(u, e, 16);
    if (u->failed)
        return false;                           /* nothing can be confirmed: kept taken */
    if (!flush_remapping_entry(u, index)) {
        remapping_flush_failed(u, index, "emptied for the HPET");
        return false;
    }
    iommu_irt_free(&u->irt_used, index);
    return true;
}

/* The unit that lists the HPET (lock held): the firmware's, or a test's. */
static struct unit *hpet_unit_of(uint16_t *source)
{
    if (test_hpet_dev != NULL) {
        struct device *d = find_device(test_hpet_dev);
        *source = test_hpet_source;
        return d != NULL ? d->unit : NULL;
    }
    struct unit *found = NULL;
    for (size_t i = 0; i < unit_count; i++)
        if (units[i].desc->has_hpet && !units[i].refused) {
            found = &units[i];
            *source = found->desc->hpet_source;
        }
    return found;
}

void iommu_test_hpet_unit(const struct pci_device *dev, uint16_t source)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    if (dev == NULL && test_hpet_dev != NULL) {
        uint16_t ignored;
        hpet_entry_release(hpet_unit_of(&ignored));
    }
    test_hpet_dev = dev;
    test_hpet_source = source;
    mutex_unlock(&lock);
}

uint64_t iommu_test_remap_flushes(void)
{
    return __atomic_load_n(&remap_flushes, __ATOMIC_RELAXED);
}

bool iommu_test_hpet_entry(uint16_t *index)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    bool valid = hpet_nmi_handle_valid;
    *index = hpet_nmi_entry;
    mutex_unlock(&lock);
    return valid;
}

int iommu_ir_map_hpet_nmi(uint32_t apic_id, uint16_t *handle)
{
    if (!active)
        return 0;
    mutex_lock(&lock);
    /* The unit that lists the HPET; and is plain format blocked anywhere
     * (remapping on and old-format messages refused)? */
    uint16_t hpet_source = 0;
    struct unit *hpet_unit = hpet_unit_of(&hpet_source);
    bool blocked = false;
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        if ((u->ir == IR_ON || u->ir == IR_TRIAL) && !u->ir_compat)
            blocked = true;
    }
    int result = 0;
    if (hpet_unit != NULL && hpet_unit->failed &&
        (hpet_unit->ir == IR_ON || hpet_unit->ir == IR_TRIAL)) {
        result = -EIO;                  /* no new entries on a unit taken for failed */
    } else if (hpet_unit != NULL && (hpet_unit->ir == IR_ON || hpet_unit->ir == IR_TRIAL)) {
        /* A replacement (K1080): the old entry is emptied and flushed
         * before it is given back. The HPET's comparator is off while it
         * is reprogrammed (hpet_nmi.c), so no message is in flight. */
        int index = hpet_entry_release(hpet_unit) ? iommu_irt_alloc(&hpet_unit->irt_used)
                                                  : -EIO;
        if (index == -EIO) {
            result = -EIO;              /* the old entry is retired, the unit failed */
        } else if (index < 0) {
            result = -ENOSPC;
        } else {
            volatile uint64_t *e = &hpet_unit->irt[index * 2];
            e[1] = iommu_irte_high(hpet_source);
            e[0] = iommu_irte_low_nmi(apic_id, hpet_unit->ir_x2apic);
            flush_if_needed(hpet_unit, e, 16);
            if (!flush_remapping_entry(hpet_unit, index)) {
                /* As in iommu_ir_map: no entry, and the watchdog says off. */
                e[0] = 0;
                e[1] = 0;
                flush_if_needed(hpet_unit, e, 16);
                remapping_flush_failed(hpet_unit, index, "made for the HPET");
                hpet_nmi_handle_valid = false;
                result = -EIO;
            } else {
                hpet_nmi_entry = (uint16_t)index;
                hpet_nmi_handle_valid = true;
                *handle = (uint16_t)index;
                result = 1;
            }
        }
    } else if (blocked && hpet_unit == NULL) {
        result = -ENODEV;               /* refused, and no entry can be made */
    }
    mutex_unlock(&lock);
    return result;
}

void iommu_ir_unmap(const struct pci_device *dev, uint16_t handle)
{
    mutex_lock(&lock);
    struct unit *u = ir_unit_of(dev);
    if (u != NULL && u->irt != NULL && handle > 0 && handle < IOMMU_IRT_ENTRIES) {
        volatile uint64_t *e = &u->irt[handle * 2];
        e[0] = 0;                               /* not present first */
        e[1] = 0;
        flush_if_needed(u, e, 16);
        /* Freed only once the unit has forgotten it: an entry it may
         * still hold must never be handed to another device. */
        if (u->failed || !flush_remapping_entry(u, handle)) {
            if (!u->failed)
                remapping_flush_failed(u, handle, "emptied");
        } else {
            iommu_irt_free(&u->irt_used, handle);
        }
    }
    mutex_unlock(&lock);
}

bool iommu_ir_entry(const struct pci_device *dev, uint16_t handle, uint64_t *low,
                    uint64_t *high)
{
    mutex_lock(&lock);
    struct unit *u = ir_unit_of(dev);
    bool ok = u != NULL && u->irt != NULL && handle < IOMMU_IRT_ENTRIES;
    if (ok) {
        *low = u->irt[handle * 2];
        *high = u->irt[handle * 2 + 1];
    }
    mutex_unlock(&lock);
    return ok;
}

int iommu_ir_test_cycle(void)
{
    int result = -ENODEV;
    mutex_lock(&lock);
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        if (u->ir != IR_ON)
            continue;
        bool off = global_command(u, GCMD_IRE, false) && !(rd32(u, REG_GSTS) & GCMD_IRE);
        bool on = global_command(u, GCMD_IRE, true) && (rd32(u, REG_GSTS) & GCMD_IRE);
        if (!on) {
            ir_switch_off(u);
            u->ir = IR_FAILED;
            klog_warn("Interrupt remapping: off - IOMMU %s would not switch it on again", u->name);
        }
        result = off && on ? 0 : -EIO;
        if (result < 0)
            break;
    }
    mutex_unlock(&lock);
    return result;
}

/* ---- the fault interrupt (K65) ----------------------------------------------------- */

/* Give every translating unit's fault event a message to the vector
 * fault_interrupt() runs on. These messages come from the unit itself and
 * are never remapped (VT-d spec 7.3), so they use the plain format. */
static void fault_interrupt_setup(void)
{
    if (pci_msi_disabled_by_boot_option()) {
        klog_detail("IOMMU faults: looked for every %d ms (msi=off)", FAULT_THREAD_MS);
        return;
    }
    uint8_t vector;
    uint32_t cpu, apic_id;
    int err = irq_vector_alloc("IOMMU faults", IRQ_KIND_OTHER, fault_interrupt, NULL, -1,
                               &vector, &cpu, &apic_id);
    uint64_t fault_address = 0;
    if (err == 0 && !pci_msi_plain_address(apic_id, &fault_address)) {
        /* That CPU's x2APIC id does not fit the plain message (these are
         * never remapped): the boot CPU's, then. */
        irq_vector_free(vector);
        err = irq_vector_alloc("IOMMU faults", IRQ_KIND_OTHER, fault_interrupt, NULL, 0,
                               &vector, &cpu, &apic_id);
    }
    if (err < 0) {
        klog_detail("IOMMU faults: no interrupt (%s); looked for every %d ms",
                    error_name(err), FAULT_THREAD_MS);
        return;
    }
    if (!pci_msi_plain_address(apic_id, &fault_address)) {
        irq_vector_free(vector);
        klog_detail("IOMMU faults: processor %u's APIC id %u does not fit a plain message; "
                    "looked for every %d ms", cpu, apic_id, FAULT_THREAD_MS);
        return;
    }
    fault_vector = vector;
    mutex_lock(&lock);
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        if (u->regs == NULL || !u->translating)
            continue;
        wr32(u, REG_FEDATA, vector);
        wr32(u, REG_FEADDR, (uint32_t)fault_address);
        wr32(u, REG_FEUADDR, 0);
        wr32(u, REG_FECTL, 0);                  /* unmasked */
    }
    mutex_unlock(&lock);
    __atomic_store_n(&fault_irq_on, true, __ATOMIC_RELEASE);
    klog_detail("IOMMU faults: reported by interrupt (vector %u, processor %u); also "
                "looked for every %d ms", vector, cpu, FAULT_SAFETY_MS);
}

void iommu_init(void)
{
    if (boot_weakening_option("iommu=off")) {      /* never on a release kernel */
        klog_info("DMA isolation: off (iommu=off on the command line)");
        driver_off(DRIVER_IOMMU, "iommu=off on the command line");
        return;
    }
    uint32_t length = 0;
    const void *table = acpi_table_map("DMAR", &length);
    if (table == NULL) {
        klog_info("DMA isolation: no IOMMU on this machine (no ACPI DMAR table)");
        return;
    }
    const char *problem = dmar_parse(table, length, &dmar);
    acpi_table_unmap(table, length);
    if (problem != NULL) {
        klog_warn("DMA isolation: off - the DMAR table is refused: %s", problem);
        driver_fail(DRIVER_IOMMU, "DMAR table", problem);
        return;
    }
    klog_detail("DMAR: %zu IOMMU unit(s), %zu reserved memory region(s)%s%s", dmar.unit_count,
                dmar.rmrr_count, dmar.interrupt_remapping ? ", interrupt remapping possible" : "",
                dmar.dma_ctrl_platform_opt_in ? ", firmware protects DMA while booting" : "");
    for (size_t i = 0; i < dmar.rmrr_count; i++)
        klog_detail("RMRR %#lx-%#lx (%zu device scope(s)), kept reachable for its devices",
                    (unsigned long)dmar.rmrrs[i].base, (unsigned long)dmar.rmrrs[i].limit,
                    dmar.rmrrs[i].scope_count);

    unit_count = dmar.unit_count;
    for (size_t i = 0; i < unit_count; i++) {
        units[i].desc = &dmar.units[i];
        ksnprintf(units[i].name, sizeof units[i].name, "dmar%zu", i);
    }
    find_highest_address();
    assign_devices();

    size_t on = 0;
    for (size_t i = 0; i < unit_count; i++) {
        struct unit *u = &units[i];
        if (u->refused)
            continue;
        if (u->graphics_only) {
            u->refused = true;
            klog_info("IOMMU %s guards only the graphics: left off, the screen is drawn "
                      "through it", u->name);
            continue;
        }
        mutex_lock(&lock);
        problem = unit_start(u);
        mutex_unlock(&lock);
        if (problem != NULL) {
            u->refused = true;
            if (u->regs != NULL)
                vmm_unmap_physical((void *)u->regs, u->regs_size);
            u->regs = NULL;
            klog_warn("IOMMU %s left off: %s", u->name, problem);
            driver_fail(DRIVER_IOMMU, u->name, problem);
            continue;
        }
        on++;
        /* Interrupt remapping: prepared here, switched on by the first
         * device that proves an interrupt (pci_msi.c). */
        if (iommu_ir_disabled_by_boot_option())
            continue;
        if (!dmar.interrupt_remapping) {
            klog_detail("IOMMU %s: the firmware does not offer interrupt remapping", u->name);
            continue;
        }
        mutex_lock(&lock);
        const char *ir_problem = u->translating ? ir_setup(u) : "translation failed";
        mutex_unlock(&lock);
        if (ir_problem != NULL)
            klog_info("IOMMU %s: no interrupt remapping - %s", u->name, ir_problem);
        else
            klog_detail("IOMMU %s: interrupt remapping table ready (%d entries, %s ids, "
                        "old-format interrupts %s); on once a device proves an interrupt",
                        u->name, IOMMU_IRT_ENTRIES, u->ir_x2apic ? "x2APIC" : "xAPIC",
                        u->ir_compat ? "passed" : "blocked");
    }
    if (on == 0) {
        klog_info("DMA isolation: off - no IOMMU unit could be used");
        return;
    }
    active = true;
    if (iommu_ir_disabled_by_boot_option())
        klog_info("Interrupt remapping: off (intremap=off on the command line)");
    fault_interrupt_setup();
    struct thread *t = thread_create("iommu", fault_thread, NULL);
    if (t != NULL)
        thread_detach(t);
    else
        klog_warn("IOMMU: no thread to read faults; they are only counted when asked");
    for (size_t i = 0; i < unit_count; i++)
        if (!units[i].refused)
            driver_attach(DRIVER_IOMMU, units[i].name);
    klog_ok("DMA isolation: on - %zu IOMMU unit(s) translate; each driver's device will "
            "reach only its own memory", on);
    if (boot_weakening_option("iommu=lax"))
        klog_detail("iommu=lax: devices without a driver will keep reaching all memory");
}

/* Tests only (K882): the next this many devices the lockdown tries to
 * block fail as if out of memory, so its failure path runs. Under `lock`. */
static unsigned lockdown_failures_wanted;

void iommu_test_fail_lockdown(unsigned devices)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    lockdown_failures_wanted = devices;
    mutex_unlock(&lock);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool iommu_test_fail_lockdown_disarm(void)
{
    mutex_lock(&lock);
    bool was = lockdown_failures_wanted != 0;
    lockdown_failures_wanted = 0;
    mutex_unlock(&lock);
    return was;
}

int iommu_test_passthrough(const struct pci_device *dev)
{
    KASSERT(ktest_is_running());
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = d == NULL || d->unit == NULL || !d->unit->translating || d->unit->failed ||
              d->scanout || d->has_rmrr || d->state != IOMMU_DEVICE_BLOCKED ? -EINVAL
            : set_context(d->unit, d, PHYS_NULL, DID_PASSTHROUGH);
    if (err == 0)
        d->state = IOMMU_DEVICE_PASSTHROUGH;
    mutex_unlock(&lock);
    return err;
}

size_t iommu_lockdown(void)
{
    if (!active || boot_weakening_option("iommu=lax"))
        return 0;
    mutex_lock(&lock);
    size_t blocked = 0, kept = 0, failed = 0;
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (d->unit == NULL || !d->unit->translating || d->unit->failed ||
            d->state != IOMMU_DEVICE_PASSTHROUGH)
            continue;
        if (d->scanout) {
            kept++;
            continue;
        }
        int err;
        if (lockdown_failures_wanted > 0) {
            lockdown_failures_wanted--;
            err = -ENOMEM;              /* (tests: iommu_test_fail_lockdown) */
        } else {
            err = d->has_rmrr ? own_domain(d)
                              : set_context(d->unit, d, d->unit->blocked.root, DID_BLOCKED);
        }
        if (err < 0) {
            failed++;
            continue;
        }
        if (d->unit->translating)
            d->state = IOMMU_DEVICE_BLOCKED;
        blocked++;
    }
    size_t private_count = 0;
    for (size_t i = 0; i < device_count; i++)
        if (devices[i].state == IOMMU_DEVICE_PRIVATE)
            private_count++;
    mutex_unlock(&lock);
    klog_ok("DMA isolation: %zu device(s) with a driver reach only their own memory; "
            "%zu without one blocked", private_count, blocked);
    if (kept > 0)
        klog_detail("%zu display device(s) keep reaching all memory (the screen is drawn "
                    "through %s)", kept, kept == 1 ? "it" : "them: which one is not known");
    for (size_t i = 0; i < unit_count; i++)
        if (units[i].ir == IR_READY)
            klog_info("Interrupt remapping: IOMMU %s is ready but no device proved an "
                      "interrupt through it yet; still off", units[i].name);
    if (failed > 0)
        klog_warn("IOMMU: %zu device(s) could not be blocked (out of memory); they keep "
                  "reaching all memory", failed);
    return failed;
}
