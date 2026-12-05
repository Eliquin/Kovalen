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
 *     saying why. "Off" is how LearnOS always ran.
 *   - Every register wait has a time limit. A unit that stops answering
 *     after translation is on is switched off again (best effort), and its
 *     devices carry on untranslated. That never breaks a driver, because
 *     a DMA buffer's device address is its physical address (iommu.h):
 *     with translation off it is still right.
 *   - The unit that guards only the integrated graphics is never switched
 *     on: the firmware's screen (Limine's framebuffer, and the GPU's own
 *     "stolen" memory) is scanned out by it, and LearnOS has no graphics
 *     driver that could tell us everything it needs. Identity-mapping
 *     the framebuffer alone would not be enough (the GPU also reads its
 *     page tables, the GTT, from stolen memory - which an RMRR names on
 *     some machines but not all). An integrated GPU is part of the
 *     processor, not a device someone can plug in, so leaving it
 *     untranslated gives up little.
 *   - Display devices on other units (an NVIDIA GPU behind a PCIe port,
 *     which on the Legion may drive the screen when its "hybrid mode" is
 *     off) keep passthrough for the same reason.
 *
 * WHEN DEVICES CHANGE DOMAIN
 *   enable:   every device of the unit -> passthrough (firmware's leftovers
 *             keep working: the xHCI's BIOS hand-off, a NIC's ring)
 *   claim:    the driver's first DMA allocation -> its private domain, with
 *             the firmware's RMRR regions for it identity-mapped. Drivers
 *             allocate after resetting their device, so it is quiet.
 *   lockdown: end of boot: every device still in passthrough and not a
 *             display -> blocked (an empty domain, or one with only its
 *             RMRRs). A device without a driver has no reason to do DMA.
 *
 * LOCKING
 * `lock` (a mutex: the waits sleep) serialises all table changes and
 * invalidations. `fault_lock` (a spinlock) guards the fault registers and
 * counters, so the fault thread and the tests never wait on a table change.
 */
#include "drivers/iommu/iommu.h"
#include "drivers/iommu/dmar.h"
#include "drivers/iommu/iommu_pt.h"
#include "drivers/acpi.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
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
#define REG_PMEN        0x64

/* Global command / status bits (the same positions in both). */
#define GCMD_TE         (1u << 31)      /* translation enable                 */
#define GCMD_SRTP       (1u << 30)      /* set root table pointer (one-shot)  */
#define GCMD_WBF        (1u << 27)      /* write buffer flush (one-shot)      */
#define GCMD_QIE        (1u << 26)      /* queued invalidation enable         */
#define GCMD_IRE        (1u << 25)      /* interrupt remapping enable         */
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

/* The fault log's rate limit: lines per window. */
#define FAULT_LOG_LINES     8
#define FAULT_LOG_WINDOW_MS 10000
#define FAULT_THREAD_MS     100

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
};

struct device {
    const struct pci_device *pci;
    uint8_t  bus, devfn;
    struct unit *unit;              /* NULL: no unit guards it                */
    enum iommu_device_state state;
    bool     display;
    bool     has_rmrr;
    uint32_t did;                   /* own domain id; 0 = none yet            */
    struct iommu_pagetable pt;      /* own domain (root PHYS_NULL = none)     */
};

static struct dmar_info dmar;       /* big (RMRR scopes): not on a stack      */
static struct unit units[DMAR_MAX_UNITS];
static size_t unit_count;
static struct device devices[PCI_MAX_DEVICES];
static size_t device_count;
static bool active;
static uint64_t highest_address;    /* end of the highest RAM or RMRR byte    */

static struct mutex lock = MUTEX_INIT(lock, "iommu");
static struct spinlock fault_lock = SPINLOCK_INIT("iommu faults");
static uint64_t fault_total, faults_unlogged;
static struct iommu_fault last_fault;
static bool have_last_fault;
static uint64_t log_window_start;
static unsigned log_window_lines;

/* ---- register access ---------------------------------------------------- */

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

static bool invalidate_context(const struct unit *u)
{
    if (!flush_write_buffer(u))
        return false;
    wr64(u, REG_CCMD, CCMD_ICC | CCMD_GLOBAL);
    return wait64_clear(u, REG_CCMD, CCMD_ICC);
}

/*
 * Drop every cached translation. Global rather than per domain or per
 * page: mappings change only when a driver allocates or frees DMA memory
 * (setup and teardown, never per transfer), so the simplest correct
 * choice costs nothing measurable. Draining makes sure DMA already in
 * flight with the old translation has finished before we return.
 */
static bool invalidate_iotlb(const struct unit *u)
{
    if (!flush_write_buffer(u))
        return false;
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

/* A unit that stopped answering while translating: switch translation off
 * (best effort) so its devices keep working, untranslated. */
static void unit_fail(struct unit *u, const char *what)
{
    klog_fail("IOMMU %s: %s timed out; translation switched off, its devices are not "
              "isolated any more", u->name, what);
    if (rd32(u, REG_GSTS) != 0xFFFFFFFFu)
        (void)global_command(u, GCMD_TE, false);
    u->translating = false;
    for (size_t i = 0; i < device_count; i++)
        if (devices[i].unit == u)
            devices[i].state = IOMMU_DEVICE_UNTRANSLATED;
    bool any = false;
    for (size_t i = 0; i < unit_count; i++)
        any |= units[i].translating;
    active = any;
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
        size_t pages = (size_t)((rm->limit - rm->base + 1) / PAGE_SIZE);
        int err = iommu_pt_map(&d->pt, rm->base, rm->base, pages,
                               IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE, 12);
        if (err < 0)
            return err;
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
    if (d->state != IOMMU_DEVICE_PRIVATE) {
        err = own_domain(d);
        if (err < 0) {
            klog_warn("IOMMU: %02x:%02x.%u can't get a domain of its own (%s)", d->bus,
                      d->devfn >> 3, d->devfn & 7, error_name(err));
            goto out;
        }
        if (!d->unit->translating)
            goto out;                       /* the unit failed meanwhile */
        d->state = IOMMU_DEVICE_PRIVATE;
        klog_detail("IOMMU: %02x:%02x.%u %s now reaches only its own memory", d->bus,
                    d->devfn >> 3, d->devfn & 7, pci_class_name(d->pci));
    }
    err = iommu_pt_map(&d->pt, iova, phys, pages, access, 12);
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

int iommu_unmap(const struct pci_device *dev, uint64_t iova, size_t pages)
{
    if (!active)
        return 0;
    mutex_lock(&lock);
    struct device *d = find_device(dev);
    int err = 0;
    if (d != NULL && d->unit != NULL && d->unit->translating &&
        d->state == IOMMU_DEVICE_PRIVATE) {
        err = iommu_pt_unmap(&d->pt, iova, pages);
        /* Only when the unit has dropped its cached copy may the memory be
         * handed to someone else. */
        if (err == 0 && !invalidate_iotlb(d->unit))
            unit_fail(d->unit, "an IOTLB invalidation");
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
    default:   return "unknown reason";
    }
}

static void log_fault(const struct iommu_fault *f)
{
    const struct pci_device *pci = NULL;
    for (size_t i = 0; i < device_count; i++)
        if (devices[i].bus == f->bus && devices[i].devfn == f->devfn)
            pci = devices[i].pci;
    /* The two refusals a device without a mapping gets are the same
     * story, "it may not touch that memory": say so in plain words. */
    bool no_mapping = f->reason == 0x05 || f->reason == 0x06;
    klog_warn("IOMMU blocked a DMA %s by %02x:%02x.%u (%s) at %#lx: %s",
              f->write ? "write" : "read", f->bus, f->devfn >> 3, f->devfn & 7,
              pci != NULL ? pci_class_name(pci) : "unknown device", (unsigned long)f->address,
              no_mapping ? "not its memory" : iommu_fault_reason_name(f->reason));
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
            struct iommu_fault f = {
                .bus = (uint8_t)(high >> 8), .devfn = (uint8_t)high,
                .address = rd64(u, at) & ~0xFFFull,
                .reason = (uint8_t)(high >> 32),
                .write = !(high & FRCD_T),
            };
            wr32(u, at + 12, 1u << 31);     /* F is write-1-to-clear */
            found++;
            fault_total++;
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
    return found;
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

static int fault_thread(void *argument)
{
    (void)argument;
    for (;;) {
        thread_sleep_ms(FAULT_THREAD_MS);
        if (active)
            iommu_poll_faults();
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
    mutex_unlock(&lock);
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    out->faults = fault_total;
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

    /* Every device it guards: pass-through for now. */
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (d->unit != u)
            continue;
        if (set_context(u, d, PHYS_NULL, DID_PASSTHROUGH) < 0) {
            unit_release(u);
            return "out of memory for its context tables";
        }
        d->state = IOMMU_DEVICE_PASSTHROUGH;
    }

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
        klog_detail("IOMMU %s: %zu fault record(s) from before LearnOS cleared", u->name, old);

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
    device_count = 0;
    for (size_t i = 0; i < pci_device_count() && device_count < PCI_MAX_DEVICES; i++) {
        const struct pci_device *pci = pci_device_at(i);
        struct device *d = &devices[device_count++];
        memset(d, 0, sizeof *d);
        d->pci = pci;
        d->bus = pci->bus;
        d->devfn = (uint8_t)(pci->slot << 3 | pci->function);
        d->display = pci->class_code == 0x03;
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
            klog_info("IOMMU %s: PCI segment %u, which LearnOS does not scan; left off",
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

void iommu_init(void)
{
    if (boot_cmdline_has("iommu=off")) {
        klog_info("DMA isolation: off (iommu=off on the command line)");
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
            continue;
        }
        on++;
    }
    if (on == 0) {
        klog_info("DMA isolation: off - no IOMMU unit could be used");
        return;
    }
    active = true;
    struct thread *t = thread_create("iommu", fault_thread, NULL);
    if (t != NULL)
        thread_detach(t);
    else
        klog_warn("IOMMU: no thread to read faults; they are only counted when asked");
    klog_ok("DMA isolation: on - %zu IOMMU unit(s) translate; each driver's device will "
            "reach only its own memory", on);
    if (boot_cmdline_has("iommu=lax"))
        klog_detail("iommu=lax: devices without a driver will keep reaching all memory");
}

void iommu_lockdown(void)
{
    if (!active || boot_cmdline_has("iommu=lax"))
        return;
    mutex_lock(&lock);
    size_t blocked = 0, kept = 0, failed = 0;
    for (size_t i = 0; i < device_count; i++) {
        struct device *d = &devices[i];
        if (d->unit == NULL || !d->unit->translating || d->state != IOMMU_DEVICE_PASSTHROUGH)
            continue;
        if (d->display) {
            kept++;
            continue;
        }
        int err = d->has_rmrr ? own_domain(d)
                              : set_context(d->unit, d, d->unit->blocked.root, DID_BLOCKED);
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
                    "through them)", kept);
    if (failed > 0)
        klog_warn("IOMMU: %zu device(s) could not be blocked (out of memory); they keep "
                  "reaching all memory", failed);
}
