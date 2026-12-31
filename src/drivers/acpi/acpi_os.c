/*
 * acpi_os.c - ACPICA's OS services layer (the AcpiOs* functions) on
 * Kovalen's kernel.
 *
 * ACPICA (src/drivers/acpica) is written to run on any operating system:
 * everything it needs from one goes through the functions in acpiosxf.h,
 * and this file provides them:
 *
 *   memory        kmalloc/kfree; ACPICA's own object caches on top
 *   mapping       physical memory (tables, SystemMemory operation regions)
 *                 through vmm_map_physical - write-back where the memory
 *                 map says RAM or ACPI memory, uncached elsewhere (device
 *                 registers); every mapping is remembered, so an unmap of
 *                 the wrong size can never reach vmm_unmap_physical (which
 *                 would panic) - it is logged and corrected instead;
 *                 the last few ACPICA gave back stay mapped for reuse,
 *                 where nobody else can get the memory (K281, "MAPPINGS
 *                 KEPT FOR REUSE")
 *   locks         a spinlock taken with interrupts off; semaphores as
 *                 struct semaphore; ACPICA's mutexes as OS mutexes. A
 *                 "forever" wait AML asks for is cut at
 *                 AML_FOREVER_LIMIT_MS; one on ACPICA's own locks never
 *                 is (K1053, "WHICH FOREVER WAITS ARE CUT")
 *   interrupts    the SCI on its legacy line, shared; the line is set to
 *                 level-triggered in the 8259's ELCR, as the ACPI
 *                 specification says the SCI is (Linux does the same)
 *   I/O           ports (inb/inw/inl) - the PCI configuration and CMOS
 *                 port pairs the kernel shares are emulated (K1056) -,
 *                 physical memory, and PCI configuration space (segment
 *                 0, through 0xCF8)
 *   time          the uptime clock in 100 ns units; Sleep on the
 *                 scheduler, Stall as a busy wait
 *   deferred work two kernel threads: "acpi events" (GPE methods, EC
 *                 queries) and "acpi notify" (Notify handlers). Work is
 *                 queued in fixed rings, so the SCI handler never
 *                 allocates; a full ring drops the work and counts it
 *   messages      ACPICA's printf output, put together into lines for the
 *                 kernel log; errors and warnings are counted, and after
 *                 AML_LOG_LINES_MAX lines only counted
 *
 * Nothing here panics on ACPICA's behalf: a firmware bug must cost a
 * logged error, never the kernel.
 */
#include "drivers/acpi/aml_internal.h"
#include "accommon.h"
#include "drivers/pci.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "sync/spinlock.h"
#include "sync/semaphore.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"
#include "lib/panic.h"

struct aml_counters aml_counters;

void aml_count_error(void)
{
    __atomic_add_fetch(&aml_counters.errors, 1, __ATOMIC_RELAXED);
}

/* ---- start and stop ---------------------------------------------------- */

ACPI_STATUS AcpiOsInitialize(void)
{
    /* Boot option acpikeep=off: unmap every mapping at once, as before
     * K281 (to compare; "MAPPINGS KEPT FOR REUSE" below). */
    if (boot_cmdline_has("acpikeep=off"))
        acpi_os_keep_mappings(false);
    return AE_OK;
}

ACPI_STATUS AcpiOsTerminate(void)
{
    return AE_OK;
}

ACPI_PHYSICAL_ADDRESS AcpiOsGetRootPointer(void)
{
    return (ACPI_PHYSICAL_ADDRESS)boot_info()->acpi_rsdp_physical;
}

/* No table or predefined name is replaced: the firmware's are used. */
ACPI_STATUS AcpiOsPredefinedOverride(const ACPI_PREDEFINED_NAMES *InitVal, ACPI_STRING *NewVal)
{
    (void)InitVal;
    *NewVal = NULL;
    return AE_OK;
}

ACPI_STATUS AcpiOsTableOverride(ACPI_TABLE_HEADER *ExistingTable, ACPI_TABLE_HEADER **NewTable)
{
    (void)ExistingTable;
    *NewTable = NULL;
    return AE_OK;
}

ACPI_STATUS AcpiOsPhysicalTableOverride(ACPI_TABLE_HEADER *ExistingTable,
                                        ACPI_PHYSICAL_ADDRESS *NewAddress,
                                        UINT32 *NewTableLength)
{
    (void)ExistingTable;
    *NewAddress = 0;
    *NewTableLength = 0;
    return AE_OK;
}

/* ---- memory ------------------------------------------------------------- */

/* acpi_os_test_fail_allocations: the thread whose allocations fail, by
 * id (0: none). One relaxed load per allocation otherwise. */
static uint64_t alloc_fail_thread;

void acpi_os_test_fail_allocations(bool on)
{
    /* Only for the KTESTs (K653 review): never on a running system. */
    KASSERT(!on || ktest_is_running());
    struct thread *self = thread_current();
    __atomic_store_n(&alloc_fail_thread, on && self != NULL ? self->id : 0, __ATOMIC_RELAXED);
}

bool acpi_os_test_fail_allocations_left(void)
{
    return __atomic_exchange_n(&alloc_fail_thread, 0, __ATOMIC_RELAXED) != 0;
}

void *AcpiOsAllocate(ACPI_SIZE Size)
{
    uint64_t failing = __atomic_load_n(&alloc_fail_thread, __ATOMIC_RELAXED);
    if (failing != 0 && !in_interrupt()) {
        struct thread *self = thread_current();
        if (self != NULL && self->id == failing)
            return NULL;
    }
    return kmalloc(Size == 0 ? 1 : Size);
}

void AcpiOsFree(void *Memory)
{
    kfree(Memory);
}

/*
 * Every mapping ACPICA holds: the address it was given and the size it
 * asked for, so an unmap of the wrong size is caught (and corrected, never
 * passed on); and the mapping underneath - its block, the physical
 * address of its first page and its cache type - which is what is kept
 * for reuse or unmapped.
 */
struct mapping {
    struct mapping *next;
    void           *address;    /* what AcpiOsMapMemory returned          */
    size_t          size;       /* what it was asked for                  */
    uintptr_t       base;       /* the block: page-aligned, `pages` long  */
    uint64_t        first;      /* the physical address of its first page */
    uint64_t        pages;
    unsigned        flags;      /* VMM_WRITE, with VMM_UNCACHED or not    */
    bool            keepable;   /* may stay mapped once ACPICA is done    */
};
static struct mapping *mappings;
static struct spinlock mappings_lock = SPINLOCK_INIT("acpi mappings");

/*
 * MAPPINGS KEPT FOR REUSE (PLAN.md K281)
 *
 * Once it runs, ACPICA maps and unmaps all the time: AcpiOsReadMemory and
 * AcpiOsWriteMemory map for every single access (registers in memory
 * space), and an operation region declared inside a method is mapped at
 * its first access and unmapped when the method returns - the battery's
 * and the thermal zones' methods on many laptops, at every poll. Each
 * unmap is a kernel-half change every other CPU must hear about (a TLB
 * shootdown, tlb.h), and the next call maps the same page again.
 *
 * So the last few mappings ACPICA gave back stay mapped, in `kept`, and a
 * request for the same physical pages with the same cache type takes one
 * back: no map, no unmap, no shootdown. The key is exact - the first
 * physical page, the number of pages and the cache type - so a mapping is
 * never reused with the other cache type, nor for a range the rules below
 * would map differently (a two-page mapping that is write-back because
 * one page is ACPI memory never serves the device page beside it). When
 * every slot or the page budget is taken, the least recently used half
 * goes, in one batch. acpi_os_release_kept_mappings() gives all of them
 * back (the tests; anyone who wants the address space); the boot option
 * acpikeep=off keeps none. `acpi` in the shell counts the mappings made,
 * reused and unmapped; `cpus tlb` names who still unmaps.
 *
 * ONLY WHAT NOBODY ELSE CAN GET. A mapping stays only if every one of
 * its pages lies in ACPI memory (the tables), ACPI NVS or a reserved
 * range of the memory map. Memory the kernel hands out or maps another
 * way - free RAM, the bootloader's memory (the page allocator takes it
 * after startup), the kernel's own, the framebuffer (mapped write-
 * combining) - is unmapped at once, as before: a page of RAM can be
 * someone's page table or an uncached buffer a moment later, and must
 * not keep a second, write-back way in. Device registers outside the
 * memory map are unmapped at once too (G6): a PCI BAR may be moved and a
 * hot-plugged device may appear at an address nobody owned before. What
 * is kept never changes owner: tables, NVS and reserved ranges are never
 * given to the page allocator. A kept mapping of such a range is exactly
 * the one a new AcpiOsMapMemory would build.
 *
 * Who calls AcpiOsUnmapMemory: the table manager (tables, their headers,
 * the RSDP: ACPI memory or the BIOS area), the deactivation of a
 * SystemMemory operation region (wherever the AML said: checked as above)
 * and AcpiOsReadMemory/WriteMemory (wherever a register block said:
 * checked as above). Kovalen's own code does not map through here.
 */
#define KEPT_SLOTS          8
#define KEPT_MAX_PAGES      4           /* mappings up to 16 KiB are kept  */
#define KEPT_TOTAL_PAGES    16          /* 64 KiB of address space at most */
static struct {
    uintptr_t base;                     /* 0: a free slot                  */
    uint64_t  first, pages;
    unsigned  flags;
    uint64_t  used;                     /* when it was given back (LRU)    */
} kept[KEPT_SLOTS];
static uint64_t kept_pages;             /* all of kept: mappings_lock      */
static uint64_t kept_clock;
static bool     keep_allowed = true;

/* The end of a memory map entry, never wrapping (the map is the
 * bootloader's; a bad entry must not make the checks below wrap). */
static uint64_t region_end(const struct boot_memory_region *r)
{
    return r->length > UINT64_MAX - r->base ? UINT64_MAX : r->base + r->length;
}

/* Does [pa, pa + length) touch an entry of the map with type `type`?
 * length > 0; pa + length must not wrap (the callers check). */
static bool touches(uint64_t pa, uint64_t length, const bool *types)
{
    const struct boot_info *boot = boot_info();
    uint64_t end = pa + length;
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        if (r->length == 0 || pa >= region_end(r) || end <= r->base)
            continue;
        if ((unsigned)r->type <= BOOT_MEMORY_UNKNOWN && types[r->type])
            return true;
    }
    return false;
}

/* RAM or firmware memory the direct map may cache: mapped write-back. */
static const bool cached_types[BOOT_MEMORY_UNKNOWN + 1] = {
    [BOOT_MEMORY_USABLE] = true, [BOOT_MEMORY_ACPI_RECLAIMABLE] = true,
    [BOOT_MEMORY_ACPI_NVS] = true, [BOOT_MEMORY_BOOTLOADER_RECLAIMABLE] = true,
    [BOOT_MEMORY_KERNEL] = true,
};

/* Memory the kernel hands out or maps its own way (free RAM, the
 * bootloader's - given to the page allocator after the boot -, the
 * kernel's image, the screen, broken RAM): AML never reaches it. */
static const bool os_types[BOOT_MEMORY_UNKNOWN + 1] = {
    [BOOT_MEMORY_USABLE] = true, [BOOT_MEMORY_BOOTLOADER_RECLAIMABLE] = true,
    [BOOT_MEMORY_KERNEL] = true, [BOOT_MEMORY_FRAMEBUFFER] = true, [BOOT_MEMORY_BAD] = true,
};

/* Is [pa, pa + length) RAM or firmware memory the direct map may cache
 * (so it must be mapped write-back too)? */
static bool range_is_memory(uint64_t pa, uint64_t length)
{
    return touches(pa, length, cached_types);
}

/* Is every page of [first, first + pages pages) inside one entry of the
 * map that is ACPI memory, NVS or reserved? Device registers outside the
 * map are NOT: a PCI BAR can be moved, a hot-plugged device can appear
 * there (G6). */
static bool range_is_firmware_owned(uint64_t first, uint64_t pages)
{
    const struct boot_info *boot = boot_info();
    for (uint64_t p = 0; p < pages; p++) {
        uint64_t page = first + p * PAGE_SIZE;
        bool covered = false;
        for (size_t i = 0; i < boot->memory_count && !covered; i++) {
            const struct boot_memory_region *r = &boot->memory[i];
            uint64_t size = region_end(r) - r->base;
            covered = (r->type == BOOT_MEMORY_ACPI_RECLAIMABLE ||
                       r->type == BOOT_MEMORY_ACPI_NVS || r->type == BOOT_MEMORY_RESERVED) &&
                      size >= PAGE_SIZE && page >= r->base && page - r->base <= size - PAGE_SIZE;
        }
        if (!covered)
            return false;
    }
    return true;
}

/* May a mapping of the pages [first, first + pages) stay once ACPICA is
 * done with it (MAPPINGS KEPT FOR REUSE: "only what nobody else can get")?
 * Only ACPI memory, NVS and reserved ranges, none of the kernel's. */
static bool range_stays_put(uint64_t first, uint64_t pages)
{
    if (pages > KEPT_MAX_PAGES)
        return false;
    return range_is_firmware_owned(first, pages) &&
           !touches(first, pages * PAGE_SIZE, os_types);
}

/*
 * AML KEPT OFF THE KERNEL'S MEMORY (G6). The firmware's AML may declare a
 * SystemMemory operation region anywhere and write it, and so may a
 * register block in a table (AcpiOsReadMemory/WriteMemory). Real firmware
 * points them at its own memory (ACPI NVS, reserved ranges) and at device
 * registers; a region over RAM the kernel hands out would let a firmware
 * bug - or a planted SSDT - write page tables, a program's memory or the
 * kernel itself through a write-back mapping of its own. So such a range
 * is refused: the AML gets an error (AE_AML_ILLEGAL_ADDRESS), the kernel
 * keeps running. The first refusal is logged with its address; later
 * ones only counted (the `acpi` summary), as a GPE method can repeat.
 */
static uint64_t memory_refused;

bool aml_os_memory_allowed(uint64_t pa, uint64_t length, const char *what)
{
    if (length == 0)
        return true;
    bool wraps = pa + length < pa;
    if (!wraps && !touches(pa, length, os_types))
        return true;
    uint64_t n = __atomic_add_fetch(&memory_refused, 1, __ATOMIC_RELAXED);
    aml_count_error();
    if (n == 1)
        klog_warn("ACPI: the firmware's %s at %#lx (%lu bytes) is the kernel's memory "
                  "(RAM, the kernel, the screen): refused; later refusals are only counted",
                  what, (unsigned long)pa, (unsigned long)length);
    return false;
}

uint64_t aml_os_memory_refused(void)
{
    return __atomic_load_n(&memory_refused, __ATOMIC_RELAXED);
}

/* Take the kept mapping of exactly these pages with exactly this cache
 * type out of `kept`: its block, or 0. mappings_lock held. */
static uintptr_t kept_take(uint64_t first, uint64_t pages, unsigned flags)
{
    for (int i = 0; i < KEPT_SLOTS; i++) {
        if (kept[i].base == 0 || kept[i].first != first || kept[i].pages != pages ||
            kept[i].flags != flags)
            continue;
        uintptr_t base = kept[i].base;
        kept[i].base = 0;
        kept_pages -= pages;
        return base;
    }
    return 0;
}

/* Empty slots into victims[] (KEPT_SLOTS long), least recently used
 * first: at least `slots` of them, and on until a free slot and room for
 * `pages` more are there. Returns how many. mappings_lock held; the
 * caller unmaps them after letting go of it. */
static int kept_evict(int slots, uint64_t pages, uintptr_t *victims, uint64_t *victim_pages)
{
    int n = 0;
    for (;;) {
        int used = 0, oldest = -1;
        for (int i = 0; i < KEPT_SLOTS; i++) {
            if (kept[i].base == 0)
                continue;
            used++;
            if (oldest < 0 || kept[i].used < kept[oldest].used)
                oldest = i;
        }
        if (oldest < 0 ||
            (n >= slots && used < KEPT_SLOTS && kept_pages + pages <= KEPT_TOTAL_PAGES))
            return n;
        victims[n] = kept[oldest].base;
        victim_pages[n++] = kept[oldest].pages;
        kept_pages -= kept[oldest].pages;
        kept[oldest].base = 0;
    }
}

static void unmap_blocks(const uintptr_t *blocks, const uint64_t *pages, int n)
{
    for (int i = 0; i < n; i++)
        vmm_unmap_physical((void *)blocks[i], pages[i] * PAGE_SIZE);
    if (n > 0)
        __atomic_add_fetch(&aml_counters.maps_unmapped, (uint64_t)n, __ATOMIC_RELAXED);
}

/* ACPICA is done with m: keep its block (making room by unmapping the
 * older half when full), or unmap it. */
static void give_back(const struct mapping *m)
{
    uintptr_t blocks[KEPT_SLOTS + 1];
    uint64_t pages[KEPT_SLOTS + 1];
    int n = 0, slot = -1;
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    if (keep_allowed && m->keepable) {
        for (int i = 0; i < KEPT_SLOTS && slot < 0; i++)
            if (kept[i].base == 0)
                slot = i;
        if (slot < 0 || kept_pages + m->pages > KEPT_TOTAL_PAGES) {
            n = kept_evict(KEPT_SLOTS / 2, m->pages, blocks, pages);
            for (int i = 0; i < KEPT_SLOTS && slot < 0; i++)
                if (kept[i].base == 0)
                    slot = i;
        }
        if (slot >= 0 && kept_pages + m->pages <= KEPT_TOTAL_PAGES) {
            kept[slot].base = m->base;
            kept[slot].first = m->first;
            kept[slot].pages = m->pages;
            kept[slot].flags = m->flags;
            kept[slot].used = ++kept_clock;
            kept_pages += m->pages;
        } else {
            slot = -1;
        }
    }
    spin_unlock_irqrestore(&mappings_lock, flags);
    if (slot < 0) {
        blocks[n] = m->base;
        pages[n++] = m->pages;
    }
    unmap_blocks(blocks, pages, n);
}

size_t acpi_os_release_kept_mappings(void)
{
    uintptr_t blocks[KEPT_SLOTS];
    uint64_t pages[KEPT_SLOTS];
    int n = 0;
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    for (int i = 0; i < KEPT_SLOTS; i++) {
        if (kept[i].base == 0)
            continue;
        blocks[n] = kept[i].base;
        pages[n++] = kept[i].pages;
        kept_pages -= kept[i].pages;
        kept[i].base = 0;
    }
    spin_unlock_irqrestore(&mappings_lock, flags);
    unmap_blocks(blocks, pages, n);
    return (size_t)n;
}

bool acpi_os_keep_mappings(bool allowed)
{
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    bool was = keep_allowed;
    keep_allowed = allowed;
    spin_unlock_irqrestore(&mappings_lock, flags);
    if (!allowed)
        acpi_os_release_kept_mappings();
    return was;
}

size_t acpi_os_kept_mappings(void)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    for (int i = 0; i < KEPT_SLOTS; i++)
        if (kept[i].base != 0)
            n++;
    spin_unlock_irqrestore(&mappings_lock, flags);
    return n;
}

void *AcpiOsMapMemory(ACPI_PHYSICAL_ADDRESS Where, ACPI_SIZE Length)
{
    if (Length == 0 || Where + Length < Where || Where + Length > UINT64_MAX - PAGE_SIZE)
        return NULL;
    struct mapping *m = kmalloc(sizeof *m);
    if (m == NULL)
        return NULL;
    uint64_t first = ALIGN_DOWN(Where, PAGE_SIZE);
    uint64_t pages = (ALIGN_UP(Where + Length, PAGE_SIZE) - first) / PAGE_SIZE;
    unsigned cached = VMM_WRITE, uncached = VMM_WRITE | VMM_UNCACHED;

    /* A kept mapping of these pages first - before anything walks the
     * memory map (hundreds of entries on a machine with many boot files:
     * a reuse must stay cheap). Both cache types are looked for: the
     * second is only ever kept when the first could not be made (the
     * direct map knows better, below) - and still could not be. A kept
     * mapping was keepable when it was made, and a range's type never
     * changes. */
    uintptr_t base = 0;
    unsigned type = cached;
    const unsigned either[2] = { cached, uncached };
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    for (int i = 0; i < 2 && base == 0; i++)
        if ((base = kept_take(first, pages, either[i])) != 0)
            type = either[i];
    spin_unlock_irqrestore(&mappings_lock, flags);
    bool keepable = true;
    if (base != 0) {
        __atomic_add_fetch(&aml_counters.maps_reused, 1, __ATOMIC_RELAXED);
    } else {
        /* Not the kernel's memory (K1070, audit 10 platform 10): AML
         * regions and register blocks were checked already, but ACPICA's
         * own table and FACS mappings were not - a FADT whose FACS address
         * points into RAM had the Global Lock's compare-and-swap flip bits
         * in whatever kernel page lay there. Kovalen's own table reader
         * refuses the same places (acpi_table_place_ok). */
        if (!aml_os_memory_allowed(Where, Length, "mapping")) {
            kfree(m);
            return NULL;
        }
        bool memory = range_is_memory(Where, Length);
        const unsigned types[2] = { memory ? cached : uncached, memory ? uncached : cached };
        type = types[0];
        void *address = vmm_map_physical(Where, Length, types[0]);
        if (address == NULL) {          /* the direct map knows better */
            type = types[1];
            address = vmm_map_physical(Where, Length, types[1]);
        }
        if (address == NULL) {
            kfree(m);
            return NULL;
        }
        base = ALIGN_DOWN((uintptr_t)address, PAGE_SIZE);
        __atomic_add_fetch(&aml_counters.maps_made, 1, __ATOMIC_RELAXED);
        keepable = range_stays_put(first, pages);
    }
    m->address = (void *)(base + (Where - first));
    m->size = Length;
    m->base = base;
    m->first = first;
    m->pages = pages;
    m->flags = type;
    m->keepable = keepable;
    flags = spin_lock_irqsave(&mappings_lock);
    m->next = mappings;
    mappings = m;
    spin_unlock_irqrestore(&mappings_lock, flags);
    return m->address;
}

void AcpiOsUnmapMemory(void *LogicalAddress, ACPI_SIZE Size)
{
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    struct mapping **link = &mappings, *m;
    while ((m = *link) != NULL && m->address != LogicalAddress)
        link = &m->next;
    if (m != NULL)
        *link = m->next;
    spin_unlock_irqrestore(&mappings_lock, flags);
    if (m == NULL) {
        klog_warn("ACPI: asked to unmap %p, which it never mapped; ignored", LogicalAddress);
        aml_count_error();
        return;
    }
    if (m->size != Size)
        klog_warn("ACPI: unmap of %p with %lu bytes, mapped with %lu; used that",
                  LogicalAddress, (unsigned long)Size, (unsigned long)m->size);
    give_back(m);
    kfree(m);
}

ACPI_STATUS AcpiOsGetPhysicalAddress(void *LogicalAddress, ACPI_PHYSICAL_ADDRESS *PhysicalAddress)
{
    phys_addr_t pa;
    if (LogicalAddress == NULL || PhysicalAddress == NULL ||
        !vmm_query(vmm_kernel_space(), (uintptr_t)LogicalAddress & ~(uintptr_t)(PAGE_SIZE - 1),
                   &pa, NULL))
        return AE_ERROR;
    *PhysicalAddress = pa + ((uintptr_t)LogicalAddress & (PAGE_SIZE - 1));
    return AE_OK;
}

/* ---- spinlocks ----------------------------------------------------------- */

ACPI_STATUS AcpiOsCreateLock(ACPI_SPINLOCK *OutHandle)
{
    struct spinlock *lock = kmalloc(sizeof *lock);
    if (lock == NULL)
        return AE_NO_MEMORY;
    *lock = (struct spinlock)SPINLOCK_INIT("acpi");
    *OutHandle = lock;
    return AE_OK;
}

void AcpiOsDeleteLock(ACPI_SPINLOCK Handle)
{
    kfree(Handle);
}

ACPI_CPU_FLAGS AcpiOsAcquireLock(ACPI_SPINLOCK Handle)
{
    return spin_lock_irqsave(Handle);
}

void AcpiOsReleaseLock(ACPI_SPINLOCK Handle, ACPI_CPU_FLAGS Flags)
{
    spin_unlock_irqrestore(Handle, Flags);
}

/* ---- semaphores and mutexes ------------------------------------------------
 *
 * WHICH "FOREVER" WAITS ARE CUT (K1053)
 * ACPICA asks for two kinds of waits that are meant to last "until done"
 * (ACPI_WAIT_FOREVER, 0xFFFF):
 *
 *   - waits the firmware's AML asks for itself: Acquire (Mutex, 0xFFFF),
 *     Wait (Event, 0xFFFF), a Serialized method's mutex, the Global Lock.
 *     ACPICA checks every one of these and fails the AML cleanly when they
 *     time out, so they are cut at the limit (aml_forever_limit_ms, 30 s):
 *     a firmware bug costs a logged error, never a thread stuck for ever;
 *   - ACPICA's OWN locks: the interpreter and namespace mutexes and the
 *     rest of AcpiGbl_MutexInfo, the _OSI mutex and the namespace
 *     reader/writer lock. These must never be cut: AcpiExEnterInterpreter
 *     (exutils.c) only logs a failed acquire and runs on as if it held the
 *     interpreter, so a cut lets two threads walk and change the namespace
 *     at once - memory corruption. Linux honours ACPI_WAIT_FOREVER in
 *     acpi_os_wait_semaphore for the same reason.
 *
 * To tell them apart, ACPICA's mutexes are real OS mutexes here
 * (ACPI_MUTEX_TYPE = ACPI_OSL_MUTEX, ackovalen.h), each with a flag. The
 * locks ACPICA makes for itself all exist once AcpiInitializeSubsystem
 * returns, before any AML has run, and aml.c then marks exactly those
 * (aml_os_mark_internal_mutexes). A wait on a marked mutex lasts until it
 * is done; past each limit it logs a warning and counts it
 * (internal_waits_long) - the evidence of firmware that holds the
 * interpreter that long - but never gives up. Everything else keeps the
 * cut. (Before K1053 the mutexes were binary semaphores, ACPICA's
 * default, and every forever wait was cut.)
 */

/* The limit for a "forever" wait AML asks for (tests shorten it). */
static uint32_t aml_forever_limit_ms = AML_FOREVER_LIMIT_MS;

void aml_os_test_forever_limit(uint32_t ms)
{
    __atomic_store_n(&aml_forever_limit_ms, ms != 0 ? ms : AML_FOREVER_LIMIT_MS,
                     __ATOMIC_RELAXED);
}

/* Take `units` of semaphore `s` within `timeout` ms (ACPI_WAIT_FOREVER:
 * the forever limit; 0: only what is there now). All or nothing. */
static ACPI_STATUS wait_cut(struct semaphore *s, UINT32 units, UINT16 timeout)
{
    /* In an interrupt handler nothing may sleep: only what is there now. */
    bool may_sleep = !in_interrupt() && timeout != 0;
    bool forever = timeout == ACPI_WAIT_FOREVER;
    uint32_t forever_ms = __atomic_load_n(&aml_forever_limit_ms, __ATOMIC_RELAXED);
    uint64_t limit = forever ? forever_ms : timeout;
    uint64_t deadline = timer_uptime_ms() + limit;
    for (UINT32 taken = 0; taken < units; taken++) {
        bool got;
        if (!may_sleep) {
            got = semaphore_trydown(s);
        } else {
            uint64_t now = timer_uptime_ms();
            got = now < deadline && semaphore_down_timeout(s, deadline - now) == 0;
        }
        if (!got) {
            for (UINT32 i = 0; i < taken; i++)
                semaphore_up(s);
            if (forever && may_sleep) {
                __atomic_add_fetch(&aml_counters.waits_cut, 1, __ATOMIC_RELAXED);
                aml_count_error();
                klog_warn("ACPI: a wait the firmware asked to last until done gave up after %u ms",
                          forever_ms);
            }
            return AE_TIME;
        }
    }
    return AE_OK;
}

ACPI_STATUS AcpiOsCreateSemaphore(UINT32 MaxUnits, UINT32 InitialUnits, ACPI_SEMAPHORE *OutHandle)
{
    (void)MaxUnits;
    if (OutHandle == NULL)
        return AE_BAD_PARAMETER;
    struct semaphore *s = kmalloc(sizeof *s);
    if (s == NULL)
        return AE_NO_MEMORY;
    semaphore_init(s, InitialUnits, "acpi");
    *OutHandle = s;
    return AE_OK;
}

ACPI_STATUS AcpiOsDeleteSemaphore(ACPI_SEMAPHORE Handle)
{
    if (Handle == NULL)
        return AE_BAD_PARAMETER;
    kfree(Handle);
    return AE_OK;
}

ACPI_STATUS AcpiOsWaitSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units, UINT16 Timeout)
{
    if (Handle == NULL || Units == 0)
        return AE_BAD_PARAMETER;
    return wait_cut(Handle, Units, Timeout);
}

/* An ACPICA mutex: a binary semaphore (1 = free), as before K1053, so a
 * release from another thread behaves as it always did; ACPICA itself
 * keeps owners and depths for AML mutexes. */
struct acpi_os_mutex {
    struct semaphore sem;
    bool internal;              /* one of ACPICA's own locks: never cut */
};

ACPI_STATUS AcpiOsCreateMutex(ACPI_MUTEX *OutHandle)
{
    if (OutHandle == NULL)
        return AE_BAD_PARAMETER;
    struct acpi_os_mutex *m = kmalloc(sizeof *m);
    if (m == NULL)
        return AE_NO_MEMORY;
    semaphore_init(&m->sem, 1, "acpi mutex");
    m->internal = false;
    *OutHandle = m;
    return AE_OK;
}

void AcpiOsDeleteMutex(ACPI_MUTEX Handle)
{
    kfree(Handle);
}

/* A wait on one of ACPICA's own locks: until it is done. Each time it
 * passes the limit it says so (and counts it once), so a firmware method
 * that holds the interpreter that long is on record - but it keeps
 * waiting, because giving up here is what corrupts the namespace. */
static void wait_internal(struct acpi_os_mutex *m)
{
    uint32_t slice = __atomic_load_n(&aml_forever_limit_ms, __ATOMIC_RELAXED);
    uint64_t start = timer_uptime_ms();
    bool counted = false;
    while (semaphore_down_timeout(&m->sem, slice) != 0) {
        if (!counted) {
            __atomic_add_fetch(&aml_counters.internal_waits_long, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&aml_counters.warnings, 1, __ATOMIC_RELAXED);
            counted = true;
        }
        klog_warn("ACPI: still waiting for ACPICA's own lock after %lu ms (firmware AML "
                  "holding the interpreter); waiting on, as it must",
                  (unsigned long)(timer_uptime_ms() - start));
    }
}

ACPI_STATUS AcpiOsAcquireMutex(ACPI_MUTEX Handle, UINT16 Timeout)
{
    if (Handle == NULL)
        return AE_BAD_PARAMETER;
    if (Handle->internal && Timeout == ACPI_WAIT_FOREVER && !in_interrupt()) {
        wait_internal(Handle);
        return AE_OK;
    }
    return wait_cut(&Handle->sem, 1, Timeout);
}

void AcpiOsReleaseMutex(ACPI_MUTEX Handle)
{
    if (Handle != NULL)
        semaphore_up(&Handle->sem);
}

/* Mark one of ACPICA's own locks (see "WHICH FOREVER WAITS ARE CUT"). */
static bool mark_internal(ACPI_MUTEX m)
{
    if (m == NULL)
        return false;
    m->internal = true;
    return true;
}

bool aml_os_mark_internal_mutexes(void)
{
    bool all = true;
    for (unsigned i = 0; i < ACPI_NUM_MUTEX; i++)
        all &= mark_internal(AcpiGbl_MutexInfo[i].Mutex);
    all &= mark_internal(AcpiGbl_OsiMutex);
    all &= mark_internal(AcpiGbl_NamespaceRwLock.ReaderMutex);
    all &= mark_internal(AcpiGbl_NamespaceRwLock.WriterMutex);
    return all;
}

bool aml_os_test_mutex_is_internal(ACPI_MUTEX m)
{
    return m != NULL && m->internal;
}

ACPI_STATUS AcpiOsSignalSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units)
{
    if (Handle == NULL)
        return AE_BAD_PARAMETER;
    for (UINT32 i = 0; i < Units; i++)
        semaphore_up(Handle);
    return AE_OK;
}

/*
 * The Global Lock, shared with the firmware (SMM, the EC) through a word
 * in the FACS (ACPI 6.5 section 5.2.10.1.1): bit 0 "pending", bit 1
 * "owned". To take it, set owned; if it was owned already, set pending
 * instead and wait for the firmware's release event. Returns non-zero if
 * the lock is now ours (ACPICA's ACPI_ACQUIRE_GLOBAL_LOCK).
 */
int kovalen_acpi_acquire_global_lock(void *facs)
{
    volatile uint32_t *lock = &((ACPI_TABLE_FACS *)facs)->GlobalLock;
    uint32_t old = *lock, new;
    do {
        new = (old & ~3u) | 2u;                 /* owned */
        new |= (old >> 1) & 1u;                 /* pending, if it was owned */
    } while (!__atomic_compare_exchange_n(lock, &old, new, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    return (new & 3u) < 3u;
}

/* Give it back; non-zero if someone is waiting (the firmware must be told,
 * through GBL_RLS: ACPICA does that). */
int kovalen_acpi_release_global_lock(void *facs)
{
    volatile uint32_t *lock = &((ACPI_TABLE_FACS *)facs)->GlobalLock;
    uint32_t old = *lock, new;
    do {
        new = old & ~3u;
    } while (!__atomic_compare_exchange_n(lock, &old, new, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    return (int)(old & 1u);
}

/* ---- the SCI ------------------------------------------------------------- */

static ACPI_OSD_HANDLER sci_routine;
static void *sci_context;
static int sci_irq = -1;

static bool sci_interrupt(void *context)
{
    (void)context;
    ACPI_OSD_HANDLER routine = sci_routine;
    if (routine == NULL)
        return false;
    if (routine(sci_context) != ACPI_INTERRUPT_HANDLED)
        return false;
    __atomic_add_fetch(&aml_counters.sci, 1, __ATOMIC_RELAXED);
    return true;
}

/* The 8259's edge/level control registers (ports 0x4D0, 0x4D1): one bit
 * per line, 1 = level-triggered. */
#define ELCR_PORT(irq) ((uint16_t)(0x4D0 + (irq) / 8))

ACPI_STATUS AcpiOsInstallInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER ServiceRoutine,
                                          void *Context)
{
    if (ServiceRoutine == NULL)
        return AE_BAD_PARAMETER;
    /* Kovalen routes device lines through the 8259 only: a SCI above 15
     * would need an I/O APIC. The interpreter still works without it;
     * the EC is polled (ec.c). */
    if (InterruptNumber == 0 || InterruptNumber >= 16 || InterruptNumber == 2 ||
        InterruptNumber == 8) {
        klog_warn("ACPI: the SCI is on line %u, which this kernel can't take; events are polled",
                  InterruptNumber);
        return AE_NOT_IMPLEMENTED;
    }
    if (sci_routine != NULL)
        return AE_ALREADY_EXISTS;
    /* The SCI is "shareable, level, active low" (ACPI 6.5 5.2.9, SCI_INT):
     * make sure the 8259 treats its line that way. */
    uint8_t elcr = inb(ELCR_PORT(InterruptNumber));
    uint8_t bit = (uint8_t)(1u << (InterruptNumber % 8));
    if (!(elcr & bit)) {
        outb(ELCR_PORT(InterruptNumber), (uint8_t)(elcr | bit));
        klog_detail("ACPI: line %u set to level-triggered for the SCI", InterruptNumber);
    }
    sci_context = Context;
    sci_routine = ServiceRoutine;
    if (irq_register_shared((int)InterruptNumber, sci_interrupt, NULL) != 0) {
        sci_routine = NULL;
        klog_warn("ACPI: line %u is not shareable; the SCI is not used", InterruptNumber);
        return AE_ALREADY_EXISTS;
    }
    sci_irq = (int)InterruptNumber;
    return AE_OK;
}

ACPI_STATUS AcpiOsRemoveInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER ServiceRoutine)
{
    if (sci_routine != ServiceRoutine || (int)InterruptNumber != sci_irq)
        return AE_NOT_EXIST;
    irq_unregister_shared((int)InterruptNumber, sci_interrupt, NULL);
    sci_routine = NULL;
    sci_irq = -1;
    return AE_OK;
}

int aml_os_sci_irq(void)
{
    return sci_irq;
}

/* ---- threads and deferred work -------------------------------------------- */

ACPI_THREAD_ID AcpiOsGetThreadId(void)
{
    struct thread *t = thread_current();
    /* Never 0 and never (UINT64)-1: ACPICA uses those as "nobody". */
    return t != NULL ? (ACPI_THREAD_ID)t->id + 1 : 1;
}

#define WORK_SLOTS 64

struct work {
    ACPI_OSD_EXEC_CALLBACK function;
    void *context;
};

struct work_queue {
    struct spinlock  lock;
    struct work      slots[WORK_SLOTS];
    unsigned         head, count;
    unsigned         running;           /* a worker is inside a function */
    struct thread   *worker;            /* the thread that serves it     */
    bool             waiting;           /* that thread waits in AcpiOsWaitEventsComplete */
    struct semaphore ready;
    const char      *name;
};

static struct work_queue events_queue = {
    .lock = SPINLOCK_INIT("acpi events"),
    .ready = SEMAPHORE_INIT(events_queue.ready, 0, "acpi events"),
    .name = "acpi events",
};
static struct work_queue notify_queue = {
    .lock = SPINLOCK_INIT("acpi notify"),
    .ready = SEMAPHORE_INIT(notify_queue.ready, 0, "acpi notify"),
    .name = "acpi notify",
};
static bool workers_started;

static bool work_take(struct work_queue *q, struct work *out)
{
    uint64_t flags = spin_lock_irqsave(&q->lock);
    bool got = q->count > 0;
    if (got) {
        *out = q->slots[q->head];
        q->head = (q->head + 1) % WORK_SLOTS;
        q->count--;
        q->running++;
    }
    spin_unlock_irqrestore(&q->lock, flags);
    return got;
}

static void work_done(struct work_queue *q)
{
    uint64_t flags = spin_lock_irqsave(&q->lock);
    q->running--;
    spin_unlock_irqrestore(&q->lock, flags);
}

static int worker_main(void *argument)
{
    struct work_queue *q = argument;
    bool events = q == &events_queue;
    __atomic_store_n(&q->worker, thread_current(), __ATOMIC_RELEASE);
    uint32_t ec_wait_ms = 500;
    for (;;) {
        if (events) {
            /* Without work: look at the EC ourselves when ec.c says (twice
             * a second, less while its GPE works), and switch GPEs back on
             * when their storm pause ends (aml.c). */
            uint64_t now = timer_uptime_ms();
            uint64_t due = aml_gpe_poll(now);
            uint64_t wait = ec_wait_ms;
            if (due != 0 && (due <= now || due - now < wait))
                wait = due > now ? due - now : 1;
            if (semaphore_down_timeout(&q->ready, wait) != 0) {
                ec_wait_ms = aml_ec_poll();
                continue;
            }
        } else {
            semaphore_down_idle(&q->ready);
        }
        struct work w;
        while (work_take(q, &w)) {
            w.function(w.context);
            work_done(q);
        }
    }
    return 0;
}

bool aml_os_start_workers(void)
{
    if (workers_started)
        return true;
    struct thread *e = thread_create("acpi events", worker_main, &events_queue);
    struct thread *n = thread_create("acpi notify", worker_main, &notify_queue);
    if (e != NULL)
        thread_detach(e);
    if (n != NULL)
        thread_detach(n);
    workers_started = e != NULL && n != NULL;
    return workers_started;
}

ACPI_STATUS AcpiOsExecute(ACPI_EXECUTE_TYPE Type, ACPI_OSD_EXEC_CALLBACK Function, void *Context)
{
    if (Function == NULL)
        return AE_BAD_PARAMETER;
    struct work_queue *q = Type == OSL_NOTIFY_HANDLER ? &notify_queue : &events_queue;
    uint64_t flags = spin_lock_irqsave(&q->lock);
    bool queued = q->count < WORK_SLOTS;
    if (queued) {
        q->slots[(q->head + q->count) % WORK_SLOTS] = (struct work){ Function, Context };
        q->count++;
    }
    spin_unlock_irqrestore(&q->lock, flags);
    if (!queued) {
        __atomic_add_fetch(&aml_counters.deferred_dropped, 1, __ATOMIC_RELAXED);
        aml_count_error();
        return AE_NO_MEMORY;
    }
    semaphore_up(&q->ready);
    return AE_OK;
}

static bool queue_idle(struct work_queue *q)
{
    uint64_t flags = spin_lock_irqsave(&q->lock);
    bool idle = q->count == 0 && q->running == 0;
    spin_unlock_irqrestore(&q->lock, flags);
    return idle;
}

/* Has the other queue's worker nothing left that we could wait for? Its
 * work is done - or it is itself waiting in AcpiOsWaitEventsComplete,
 * for us (each waiting for the other would last the whole limit). */
static bool other_done(struct work_queue *q)
{
    return queue_idle(q) || __atomic_load_n(&q->waiting, __ATOMIC_ACQUIRE);
}

/*
 * Wait (at most AML_FOREVER_LIMIT_MS) until all deferred work is done.
 * ACPICA calls this when a handler is removed (a GPE's, a notify
 * handler), to be sure no queued call to it is still to come. Called by
 * one of the workers themselves - a GPE method or an EC query that ends
 * up removing a handler - it must not wait for its own queue: the work it
 * would wait for is behind the very call it is in, and it waited the full
 * 30 s before G6. So a worker waits only for the OTHER queue, and not
 * even that while the other worker is waiting too.
 */
void AcpiOsWaitEventsComplete(void)
{
    if (in_interrupt())
        return;
    struct thread *self = thread_current();
    struct work_queue *mine = NULL, *other = NULL;
    if (self != NULL && self == __atomic_load_n(&events_queue.worker, __ATOMIC_ACQUIRE)) {
        mine = &events_queue;
        other = &notify_queue;
    } else if (self != NULL &&
               self == __atomic_load_n(&notify_queue.worker, __ATOMIC_ACQUIRE)) {
        mine = &notify_queue;
        other = &events_queue;
    }
    if (mine != NULL)
        __atomic_store_n(&mine->waiting, true, __ATOMIC_RELEASE);
    uint64_t deadline = timer_uptime_ms() + AML_FOREVER_LIMIT_MS;
    for (;;) {
        bool done = mine != NULL ? other_done(other)
                                 : queue_idle(&events_queue) && queue_idle(&notify_queue);
        if (done)
            break;
        if (timer_uptime_ms() >= deadline) {
            klog_warn("ACPI: deferred work still running after %u s; not waiting longer",
                      AML_FOREVER_LIMIT_MS / 1000);
            break;
        }
        thread_sleep_ms(1);
    }
    if (mine != NULL)
        __atomic_store_n(&mine->waiting, false, __ATOMIC_RELEASE);
}

/* Tests: AcpiOsWaitEventsComplete from inside the events worker; how long
 * it took, in ms (-1: it could not be queued). */
static volatile int64_t wait_from_worker_ms = -2;

static void wait_from_worker(void *context)
{
    (void)context;
    uint64_t start = timer_uptime_ms();
    AcpiOsWaitEventsComplete();
    __atomic_store_n(&wait_from_worker_ms, (int64_t)(timer_uptime_ms() - start),
                     __ATOMIC_RELEASE);
}

int64_t aml_os_test_wait_from_worker(void)
{
    __atomic_store_n(&wait_from_worker_ms, -2, __ATOMIC_RELEASE);
    if (ACPI_FAILURE(AcpiOsExecute(OSL_GPE_HANDLER, wait_from_worker, NULL)))
        return -1;
    uint64_t deadline = timer_uptime_ms() + AML_FOREVER_LIMIT_MS + 5000;
    while (__atomic_load_n(&wait_from_worker_ms, __ATOMIC_ACQUIRE) == -2 &&
           timer_uptime_ms() < deadline)
        thread_sleep_ms(5);
    return __atomic_load_n(&wait_from_worker_ms, __ATOMIC_ACQUIRE);
}

/* ---- time ------------------------------------------------------------------ */

void AcpiOsSleep(UINT64 Milliseconds)
{
    if (in_interrupt()) {
        AcpiOsStall((UINT32)(Milliseconds * 1000 > 0xFFFFFFFFu ? 0xFFFFFFFFu
                                                                : Milliseconds * 1000));
        return;
    }
    thread_sleep_ms(Milliseconds);
}

void AcpiOsStall(UINT32 Microseconds)
{
    uint64_t end = timer_uptime_ns() + (uint64_t)Microseconds * 1000;
    while (timer_uptime_ns() < end)
        cpu_relax();
}

/* In 100 ns units, as ACPICA's Timer opcode and loop limits count. */
UINT64 AcpiOsGetTimer(void)
{
    return timer_uptime_ns() / 100;
}

/* ---- ports, memory, PCI ---------------------------------------------------- */

/*
 * AML AND THE KERNEL'S INDEX/DATA PORT PAIRS (K1056)
 * Two port pairs are shared between the kernel and the firmware's AML:
 * PCI configuration (0xCF8 selects device and register, 0xCFC-0xCFF move
 * the data; pci.c, config_lock) and the CMOS (0x70 selects a register,
 * 0x71 moves it; rtc.c, cmos_lock). Each use is TWO accesses, and AML
 * makes them as two separate AcpiOsWritePort/ReadPort calls - so a lock
 * around each call could not keep another CPU's pci_write16 or rtc_set
 * from re-selecting in between: the AML's data would land in whatever
 * device or clock register the kernel chose last (memory decoding off on
 * the NVMe, the RTC's SET bit), and the kernel's in the AML's. ACPICA's
 * own list of protected ports covers these only for firmware that asked
 * for Windows XP exactly (hwvalid.c).
 *
 * So the AML's half of each pair is emulated here: its selector write
 * only goes into a shadow (aml_cf8, aml_cmos_index), and each data access
 * is done whole - pci_config_read/write, rtc_cmos_read/write - selector
 * and data together under the kernel's own lock. An 8- or 16-bit data
 * write stays a write of that width to 0xCFC + n, as the AML made it,
 * never a read-modify-write of the dword (pci.c, PARTIAL WRITES: that
 * would clear the write-1-to-clear status bits beside it; the same holds
 * for AcpiOsWritePciConfiguration below). Only what the hardware
 * decodes as the pair is taken: CONFIG_ADDRESS is a 32-bit register (a
 * byte at 0xCF9 is the chipset's reset control, passed through as
 * before); CMOS by bytes. Bit 7 of a CMOS index is the NMI mask on many
 * chipsets: never written (it would silence the NMI watchdog), counted.
 * A data access the pair could not have meant (CONFIG_ADDRESS not
 * enabled, a misaligned or crossing access) is refused, counted and
 * logged once. Every emulated access is counted (acpi report).
 */
static struct spinlock aml_port_lock = SPINLOCK_INIT("acpi ports");
static uint32_t aml_cf8;                /* the AML's CONFIG_ADDRESS (shadow) */
static uint8_t aml_cmos_index;          /* the AML's CMOS index (shadow)     */
static bool port_refusal_logged;

static void count_port(bool refused, const char *why, uint16_t port, uint32_t width)
{
    __atomic_add_fetch(refused ? &aml_counters.ports_refused : &aml_counters.ports_emulated, 1,
                       __ATOMIC_RELAXED);
    if (refused && !__atomic_exchange_n(&port_refusal_logged, true, __ATOMIC_RELAXED))
        klog_warn("ACPI: AML's %u-bit access to port 0x%x refused (%s); counted from now on",
                  width, port, why);
}

/* The data port 0xCFC + `byte` through the AML's CONFIG_ADDRESS: which
 * device and register, or false if that is no configuration access. */
static bool cf8_target(uint32_t cf8, unsigned byte, uint32_t width, uint8_t *bus,
                       uint8_t *slot, uint8_t *function, uint16_t *offset, const char **why)
{
    if (!(cf8 & (1u << 31)) || (cf8 & 0x7F000003u) != 0) {
        *why = "no configuration address enabled";
        return false;
    }
    if (byte % (width / 8) != 0 || byte + width / 8 > 4) {
        *why = "misaligned in the data window";
        return false;
    }
    *bus = (uint8_t)(cf8 >> 16);
    *slot = (uint8_t)((cf8 >> 11) & 0x1F);
    *function = (uint8_t)((cf8 >> 8) & 7);
    *offset = (uint16_t)((cf8 & 0xFC) + byte);
    return true;
}

/* An emulated access (true), or one that goes to the hardware (false).
 * `*status` is the answer for an emulated one. */
static bool shared_port(uint16_t port, uint32_t *value, uint32_t width, bool write,
                        ACPI_STATUS *status)
{
    *status = AE_OK;
    if (port == 0xCF8 && width == 32) {
        uint64_t flags = spin_lock_irqsave(&aml_port_lock);
        if (write)
            aml_cf8 = *value;
        else
            *value = aml_cf8;
        spin_unlock_irqrestore(&aml_port_lock, flags);
        count_port(false, NULL, port, width);
        return true;
    }
    if (port >= 0xCFC && port <= 0xCFF) {
        uint64_t flags = spin_lock_irqsave(&aml_port_lock);
        uint32_t cf8 = aml_cf8;
        spin_unlock_irqrestore(&aml_port_lock, flags);
        uint8_t bus, slot, function;
        uint16_t offset;
        const char *why = NULL;
        bool ok = cf8_target(cf8, port - 0xCFCu, width, &bus, &slot, &function, &offset, &why);
        if (ok)
            ok = write ? pci_config_write(bus, slot, function, offset, width, *value)
                       : pci_config_read(bus, slot, function, offset, width, value);
        if (!ok) {
            if (why == NULL)
                why = "not a configuration access";
            if (!write)
                *value = width == 32 ? 0xFFFFFFFFu : (1u << width) - 1;
            *status = AE_AML_ILLEGAL_ADDRESS;
        }
        count_port(!ok, why, port, width);
        return true;
    }
    if (port == 0x70 || port == 0x71) {
        if (width != 8) {
            if (!write)
                *value = width == 32 ? 0xFFFFFFFFu : (1u << width) - 1;
            *status = AE_AML_ILLEGAL_ADDRESS;
            count_port(true, "the CMOS pair takes bytes", port, width);
            return true;
        }
        uint64_t flags = spin_lock_irqsave(&aml_port_lock);
        if (port == 0x70) {
            if (write) {
                if (*value & 0x80)
                    __atomic_add_fetch(&aml_counters.ports_nmi_mask_dropped, 1,
                                       __ATOMIC_RELAXED);
                aml_cmos_index = (uint8_t)(*value & 0x7F);
            } else {
                *value = aml_cmos_index;
            }
            spin_unlock_irqrestore(&aml_port_lock, flags);
        } else {
            uint8_t index = aml_cmos_index;
            spin_unlock_irqrestore(&aml_port_lock, flags);
            if (write)
                rtc_cmos_write(index, (uint8_t)*value);
            else
                *value = rtc_cmos_read(index);
        }
        count_port(false, NULL, port, width);
        return true;
    }
    return false;
}

ACPI_STATUS AcpiOsReadPort(ACPI_IO_ADDRESS Address, UINT32 *Value, UINT32 Width)
{
    if (Address > 0xFFFF || Value == NULL)
        return AE_BAD_ADDRESS;
    if (Width != 8 && Width != 16 && Width != 32)
        return AE_BAD_PARAMETER;
    uint16_t port = (uint16_t)Address;
    ACPI_STATUS status;
    uint32_t v = 0;
    if (shared_port(port, &v, Width, false, &status)) {
        *Value = v;
        return status;
    }
    switch (Width) {
    case 8:  *Value = inb(port); return AE_OK;
    case 16: *Value = inw(port); return AE_OK;
    default: *Value = inl(port); return AE_OK;
    }
}

ACPI_STATUS AcpiOsWritePort(ACPI_IO_ADDRESS Address, UINT32 Value, UINT32 Width)
{
    if (Address > 0xFFFF)
        return AE_BAD_ADDRESS;
    if (Width != 8 && Width != 16 && Width != 32)
        return AE_BAD_PARAMETER;
    uint16_t port = (uint16_t)Address;
    ACPI_STATUS status;
    uint32_t v = Width == 32 ? Value : Value & ((1u << Width) - 1);
    if (shared_port(port, &v, Width, true, &status))
        return status;
    switch (Width) {
    case 8:  outb(port, (uint8_t)Value); return AE_OK;
    case 16: outw(port, (uint16_t)Value); return AE_OK;
    default: outl(port, Value); return AE_OK;
    }
}

ACPI_STATUS AcpiOsReadMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 *Value, UINT32 Width)
{
    if (Width != 8 && Width != 16 && Width != 32 && Width != 64)
        return AE_BAD_PARAMETER;
    if (!aml_os_memory_allowed(Address, Width / 8, "register"))
        return AE_AML_ILLEGAL_ADDRESS;
    volatile void *p = AcpiOsMapMemory(Address, Width / 8);
    if (p == NULL)
        return AE_BAD_ADDRESS;
    switch (Width) {
    case 8:  *Value = *(volatile uint8_t *)p; break;
    case 16: *Value = *(volatile uint16_t *)p; break;
    case 32: *Value = *(volatile uint32_t *)p; break;
    default: *Value = *(volatile uint64_t *)p; break;
    }
    AcpiOsUnmapMemory((void *)p, Width / 8);
    return AE_OK;
}

ACPI_STATUS AcpiOsWriteMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 Value, UINT32 Width)
{
    if (Width != 8 && Width != 16 && Width != 32 && Width != 64)
        return AE_BAD_PARAMETER;
    if (!aml_os_memory_allowed(Address, Width / 8, "register"))
        return AE_AML_ILLEGAL_ADDRESS;
    volatile void *p = AcpiOsMapMemory(Address, Width / 8);
    if (p == NULL)
        return AE_BAD_ADDRESS;
    switch (Width) {
    case 8:  *(volatile uint8_t *)p = (uint8_t)Value; break;
    case 16: *(volatile uint16_t *)p = (uint16_t)Value; break;
    case 32: *(volatile uint32_t *)p = (uint32_t)Value; break;
    default: *(volatile uint64_t *)p = Value; break;
    }
    AcpiOsUnmapMemory((void *)p, Width / 8);
    return AE_OK;
}

ACPI_STATUS AcpiOsReadPciConfiguration(ACPI_PCI_ID *PciId, UINT32 Reg, UINT64 *Value, UINT32 Width)
{
    uint32_t v;
    if (PciId == NULL || Value == NULL)
        return AE_BAD_PARAMETER;
    if (PciId->Segment != 0 || PciId->Bus > 255 || PciId->Device > 31 || PciId->Function > 7 ||
        Reg > 255 || Width == 64)
        return AE_SUPPORT;
    if (!pci_config_read((uint8_t)PciId->Bus, (uint8_t)PciId->Device, (uint8_t)PciId->Function,
                         (uint16_t)Reg, Width, &v))
        return AE_BAD_PARAMETER;
    *Value = v;
    return AE_OK;
}

ACPI_STATUS AcpiOsWritePciConfiguration(ACPI_PCI_ID *PciId, UINT32 Reg, UINT64 Value, UINT32 Width)
{
    if (PciId == NULL)
        return AE_BAD_PARAMETER;
    if (PciId->Segment != 0 || PciId->Bus > 255 || PciId->Device > 31 || PciId->Function > 7 ||
        Reg > 255 || Width == 64)
        return AE_SUPPORT;
    if (!pci_config_write((uint8_t)PciId->Bus, (uint8_t)PciId->Device, (uint8_t)PciId->Function,
                          (uint16_t)Reg, Width, (uint32_t)Value))
        return AE_BAD_PARAMETER;
    return AE_OK;
}

/* ---- messages ----------------------------------------------------------------- */

static struct spinlock print_lock = SPINLOCK_INIT("acpi print");
static char print_line[200];
static size_t print_length;
static uint64_t lines_logged;

static bool starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* One whole line from ACPICA (print_lock held). */
static void flush_line(void)
{
    print_line[print_length] = '\0';
    print_length = 0;
    const char *s = print_line;
    while (*s == ' ')
        s++;
    if (*s == '\0')
        return;
    enum klog_level level = KLOG_DETAIL;
    if (starts_with(s, "ACPI Error") || starts_with(s, "ACPI Exception") ||
        starts_with(s, "Firmware Error") || starts_with(s, "ACPI BIOS Error")) {
        aml_count_error();
        level = KLOG_WARN;
    } else if (starts_with(s, "ACPI Warning") || starts_with(s, "Firmware Warning") ||
               starts_with(s, "ACPI BIOS Warning")) {
        __atomic_add_fetch(&aml_counters.warnings, 1, __ATOMIC_RELAXED);
        level = KLOG_WARN;
    }
    if (lines_logged >= AML_LOG_LINES_MAX) {
        if (lines_logged++ == AML_LOG_LINES_MAX)
            klog_warn("ACPI: more messages than %u; from now on they are only counted",
                      AML_LOG_LINES_MAX);
        __atomic_add_fetch(&aml_counters.lines_suppressed, 1, __ATOMIC_RELAXED);
        return;
    }
    lines_logged++;
    if (starts_with(s, "ACPI"))
        klog(level, "%s", s);
    else
        klog(level, "ACPI: %s", s);
}

void AcpiOsVprintf(const char *Format, va_list Args)
{
    char text[200];
    vsnprintf(text, sizeof text, Format, Args);     /* ACPICA's own, for its formats */
    uint64_t flags = spin_lock_irqsave(&print_lock);
    for (const char *p = text; *p != '\0'; p++) {
        if (*p == '\n') {
            flush_line();
        } else if (print_length + 1 < sizeof print_line) {
            print_line[print_length++] = *p == '\t' ? ' ' : *p;
        }
    }
    spin_unlock_irqrestore(&print_lock, flags);
}

void ACPI_INTERNAL_VAR_XFACE AcpiOsPrintf(const char *Format, ...)
{
    va_list args;
    va_start(args, Format);
    AcpiOsVprintf(Format, args);
    va_end(args);
}

/* AML's Fatal opcode, and breakpoints: logged, never acted on. */
ACPI_STATUS AcpiOsSignal(UINT32 Function, void *Info)
{
    if (Function == ACPI_SIGNAL_FATAL) {
        ACPI_SIGNAL_FATAL_INFO *f = Info;
        aml_count_error();
        klog_warn("ACPI: the firmware's AML signalled a fatal error (type 0x%x, code 0x%x, "
                  "argument 0x%x); carrying on", f ? f->Type : 0, f ? f->Code : 0,
                  f ? f->Argument : 0);
    }
    return AE_OK;
}

/* Kovalen never sleeps (S1-S4); S5 needs nothing from us. */
ACPI_STATUS AcpiOsEnterSleep(UINT8 SleepState, UINT32 RegaValue, UINT32 RegbValue)
{
    (void)SleepState;
    (void)RegaValue;
    (void)RegbValue;
    return AE_OK;
}
