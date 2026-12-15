/*
 * platform_bench.c - benchmarks of the platform drivers: ACPI (the AML
 * interpreter and its OS layer), the IOMMU, PCI configuration space and
 * message interrupts. Step one of G6 in the gardening pass (PLAN.md,
 * docs/BENCHMARKS.md): the "before" of every change to these drivers.
 *
 *   drivers.acpi   through ACPICA on the test SSDT (tests/acpi/ktest-ssdt.asl,
 *                  which every test and benchmark boot has):
 *                    eval_sta          \_SB.KBAT._STA, a method returning a
 *                                      constant: the cost of one evaluation
 *                    loop_100          \_SB.KTST.LOOP(100): a While loop of
 *                                      100 rounds (the interpreter itself)
 *                    sysmem_method     \_SB.KTST.MRD4(RSDP): a method that
 *                                      declares a SystemMemory region and
 *                                      reads a dword of it (laptop battery
 *                                      and thermal methods do this)
 *                    namespace_walk    every object of the namespace visited
 *                                      once (AcpiWalkNamespace)
 *                    map_unmap_table   AcpiOsMapMemory + AcpiOsUnmapMemory
 *                                      of the RSDT's page (ACPI memory)
 *                    map_unmap_mmio    the same for the HPET's registers
 *                                      (device memory outside the map)
 *                    ec_read           \_SB.KAC0._PSR with the simulated EC
 *                                      attached: one EC read transaction
 *                                      through Kovalen's EC driver (ec.c)
 *   drivers.iommu  dma_alloc_coherent + dma_free_coherent of 4 KiB and of
 *                  64 KiB for QEMU's edu device: behind the IOMMU
 *                  (TEST_IOMMU=1) that is a map, an unmap and the IOTLB
 *                  invalidation; without one, the allocation alone (the
 *                  value "translated" says which)
 *   drivers.pci    a configuration read (one dword through 0xCF8/0xCFC);
 *                  a whole capability walk (an id no device has)
 *   drivers.irq    edu's MSI: from the write that makes the device
 *                  interrupt to the handler having run (latency)
 *
 * Every case leaves the machine as it found it: the simulated EC is
 * detached, edu's MSI given back and its command register restored.
 * edu's IOMMU domain is the exception (the first allocation moves it from
 * blocked into a private domain, as any driver's does): benchmarks run in
 * a boot of their own, with no test after them.
 */
#include "test/kbench.h"
#include "drivers/acpi/aml_internal.h"
#include "drivers/acpi/ec_sim.h"
#include "drivers/iommu/iommu.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "drivers/timer.h"
#include "arch/x86_64/irq_vector.h"
#include "boot/boot_info.h"
#include "mm/dma.h"
#include "mm/vmm.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"

#define EDU_VENDOR      0x1234
#define EDU_DEVICE      0x11E8
#define EDU_IRQ_STATUS  0x24
#define EDU_IRQ_RAISE   0x60
#define EDU_IRQ_ACK     0x64

/* ------------------------------------------------------------- ACPI -- */

static void eval_path(void *arg, uint64_t n)
{
    static struct aml_result r;         /* ~1.7 KiB: not on the stack */
    const char *path = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)acpi_aml_evaluate(path, NULL, 0, &r);
}

static void eval_loop_100(void *arg, uint64_t n)
{
    (void)arg;
    static struct aml_result r;
    uint64_t rounds = 100;
    for (uint64_t i = 0; i < n; i++)
        (void)acpi_aml_evaluate("\\_SB.KTST.LOOP", &rounds, 1, &r);
}

static void eval_mrd4(void *arg, uint64_t n)
{
    static struct aml_result r;
    uint64_t where = *(const uint64_t *)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)acpi_aml_evaluate("\\_SB.KTST.MRD4", &where, 1, &r);
}

static ACPI_STATUS count_one(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)handle;
    (void)level;
    (void)ret;
    (*(uint64_t *)context)++;
    return AE_OK;
}

static void walk_namespace(void *arg, uint64_t n)
{
    uint64_t *objects = arg;
    for (uint64_t i = 0; i < n; i++) {
        *objects = 0;
        AcpiWalkNamespace(ACPI_TYPE_ANY, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, count_one, NULL,
                          objects, NULL);
    }
}

static void map_unmap(void *arg, uint64_t n)
{
    uint64_t where = *(const uint64_t *)arg;
    for (uint64_t i = 0; i < n; i++) {
        void *p = AcpiOsMapMemory(where, 4);
        if (p != NULL)
            AcpiOsUnmapMemory(p, 4);
    }
}

/* The HPET's registers, from its table (QEMU has one): 0 if none. */
static uint64_t hpet_physical(void)
{
    ACPI_TABLE_HEADER *table;
    if (ACPI_FAILURE(AcpiGetTable(ACPI_SIG_HPET, 1, &table)))
        return 0;
    const ACPI_TABLE_HPET *hpet = (const ACPI_TABLE_HPET *)table;
    return hpet->Address.SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY ? hpet->Address.Address : 0;
}

/* The RSDT's (else the XSDT's) physical address, from the RSDP. */
static uint64_t root_table_physical(void)
{
    uint64_t rsdp = boot_info()->acpi_rsdp_physical;
    if (rsdp == 0)
        return 0;
    const uint8_t *p = vmm_map_physical(rsdp, 36, 0);
    if (p == NULL)
        return 0;
    uint32_t rsdt;
    uint64_t xsdt = 0;
    memcpy(&rsdt, p + 16, 4);
    if (p[15] >= 2)
        memcpy(&xsdt, p + 24, 8);
    vmm_unmap_physical((void *)p, 36);
    return rsdt != 0 ? rsdt : xsdt;
}

KBENCH(drivers_acpi)
{
    if (!acpi_aml_running()) {
        kbench_fail(kb, "the AML interpreter is not running (acpi=noaml?)");
        return;
    }
    if (!acpi_aml_exists("\\_SB.KTST.LOOP")) {
        kbench_fail(kb, "no test SSDT (tests/acpi/ktest-ssdt.aml): nothing to measure on");
        return;
    }
    kbench_time(kb, "eval_sta", eval_path, (void *)"\\_SB.KBAT._STA");
    kbench_time(kb, "loop_100", eval_loop_100, NULL);
    uint64_t rsdp = boot_info()->acpi_rsdp_physical;
    kbench_time(kb, "sysmem_method", eval_mrd4, &rsdp);
    uint64_t objects = 0;
    kbench_time(kb, "namespace_walk", walk_namespace, &objects);
    kbench_value(kb, "namespace_objects", "objects", objects);

    /* Both with mappings kept for reuse, as the machine runs. */
    bool was = acpi_os_keep_mappings(true);
    uint64_t table = root_table_physical();
    if (table == 0) {
        kbench_fail(kb, "no RSDT or XSDT");
    } else {
        kbench_time(kb, "map_unmap_table", map_unmap, &table);
    }
    uint64_t hpet = hpet_physical();
    if (hpet == 0) {
        kbench_fail(kb, "no HPET table");
    } else {
        kbench_time(kb, "map_unmap_mmio", map_unmap, &hpet);
    }
    acpi_os_release_kept_mappings();
    acpi_os_keep_mappings(was);

    int err = ec_sim_attach();
    if (err != 0) {
        kbench_fail(kb, "the simulated EC would not attach (%s)", error_name(err));
        return;
    }
    kbench_time(kb, "ec_read", eval_path, (void *)"\\_SB.KAC0._PSR");
    ec_sim_detach();
}

/* ------------------------------------------------------------ IOMMU -- */

static const struct pci_device *find_edu(void)
{
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == EDU_VENDOR && d->device_id == EDU_DEVICE)
            return d;
    }
    return NULL;
}

struct alloc_case {
    const struct pci_device *dev;
    size_t bytes;
    bool failed;
};

static void alloc_free(void *arg, uint64_t n)
{
    struct alloc_case *c = arg;
    for (uint64_t i = 0; i < n; i++) {
        dma_addr_t address;
        void *p = dma_alloc_coherent(c->dev, c->bytes, 0, &address);
        if (p == NULL) {
            c->failed = true;
            return;
        }
        dma_free_coherent(p, c->bytes);
    }
}

KBENCH(drivers_iommu)
{
    const struct pci_device *edu = find_edu();
    if (edu == NULL) {
        kbench_fail(kb, "no edu device (tests/run-tests.sh adds one)");
        return;
    }
    kbench_value(kb, "translated", "bool", iommu_active() ? 1 : 0);
    struct alloc_case c = { .dev = edu, .bytes = 4096 };
    kbench_time(kb, "dma_alloc_free_4k", alloc_free, &c);
    c.bytes = 64 * 1024;
    kbench_time(kb, "dma_alloc_free_64k", alloc_free, &c);
    if (c.failed)
        kbench_fail(kb, "dma_alloc_coherent failed");
    if (iommu_active())
        kbench_value(kb, "edu_private", "bool",
                     iommu_device_state(edu) == IOMMU_DEVICE_PRIVATE ? 1 : 0);
}

/* -------------------------------------------------------------- PCI -- */

static void config_read(void *arg, uint64_t n)
{
    const struct pci_device *d = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)pci_read32(d, 0x00);
}

static void capability_walk(void *arg, uint64_t n)
{
    const struct pci_device *d = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)pci_find_capability(d, 0xFE);         /* no device has it: the whole list */
}

KBENCH(drivers_pci)
{
    /* The device with the longest capability list: the walk's worst. */
    const struct pci_device *longest = NULL;
    unsigned longest_count = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (!(pci_read16(d, 0x06) & (1u << 4)))
            continue;
        unsigned count = 0;
        uint8_t at = (uint8_t)(pci_read32(d, 0x34) & 0xFC);
        for (int guard = 0; at >= 0x40 && guard < 48; guard++, count++)
            at = (uint8_t)((pci_read32(d, at) >> 8) & 0xFC);
        if (count > longest_count) {
            longest = d;
            longest_count = count;
        }
    }
    if (pci_device_count() == 0) {
        kbench_fail(kb, "no PCI device");
        return;
    }
    kbench_time(kb, "config_read", config_read, (void *)pci_device_at(0));
    if (longest == NULL) {
        kbench_fail(kb, "no device with a capability list");
        return;
    }
    kbench_value(kb, "capabilities_walked", "count", longest_count);
    kbench_time(kb, "capability_walk", capability_walk, (void *)longest);
}

/* -------------------------------------------------------------- MSI -- */

static volatile uint8_t *edu_regs;
static volatile uint64_t edu_seen;

static void edu_interrupt(void *context)
{
    (void)context;
    *(volatile uint32_t *)(edu_regs + EDU_IRQ_ACK) =
        *(volatile uint32_t *)(edu_regs + EDU_IRQ_STATUS);
    __atomic_add_fetch(&edu_seen, 1, __ATOMIC_RELEASE);
}

static bool edu_prove(void *context)
{
    (void)context;
    uint64_t before = __atomic_load_n(&edu_seen, __ATOMIC_ACQUIRE);
    *(volatile uint32_t *)(edu_regs + EDU_IRQ_RAISE) = 1;
    uint64_t deadline = timer_uptime_ms() + 1000;
    while (__atomic_load_n(&edu_seen, __ATOMIC_ACQUIRE) == before)
        if (timer_uptime_ms() > deadline)
            return false;
    return true;
}

KBENCH(drivers_irq)
{
    const struct pci_device *edu = find_edu();
    const char *reason;
    if (edu == NULL || pci_msi_disabled_by_boot_option() || !irq_vector_usable(&reason)) {
        kbench_fail(kb, "no edu device or no message interrupts on this boot");
        return;
    }
    edu_regs = vmm_map_physical(edu->bars[0].address, PAGE_SIZE, VMM_WRITE | VMM_UNCACHED);
    if (edu_regs == NULL) {
        kbench_fail(kb, "edu's registers could not be mapped");
        return;
    }
    uint16_t command = pci_read16(edu, 0x04);
    pci_enable(edu, true);              /* a message is a write the device makes */
    static struct pci_msi msi;
    memset(&msi, 0, sizeof msi);
    struct pci_msi_request r;
    memset(&r, 0, sizeof r);
    r.name = "edu bench";
    r.vectors = r.min_vectors = 1;
    r.allow_msi = true;
    r.handlers[0] = edu_interrupt;
    r.cpu = -1;
    r.prove = edu_prove;
    const char *why = "";
    int err = pci_msi_enable(&msi, edu, &r, &why);
    if (err != 0) {
        kbench_fail(kb, "edu's MSI would not start: %s (%s)", why, error_name(err));
    } else {
        kbench_latency_begin(kb);
        for (int i = 0; i < 2000; i++) {
            uint64_t before = __atomic_load_n(&edu_seen, __ATOMIC_ACQUIRE);
            uint64_t start = kbench_now_ns();
            *(volatile uint32_t *)(edu_regs + EDU_IRQ_RAISE) = 1;
            uint64_t deadline = start + 1000000000ull;
            uint64_t now;
            while (__atomic_load_n(&edu_seen, __ATOMIC_ACQUIRE) == before &&
                   (now = kbench_now_ns()) < deadline)
                ;
            now = kbench_now_ns();
            if (now >= deadline) {
                kbench_fail(kb, "an MSI never arrived");
                break;
            }
            kbench_record(kb, now - start);
        }
        kbench_latency_end(kb, "msi_raise_to_handler");
        pci_msi_disable(&msi);
    }
    pci_write16(edu, 0x04, command);
    vmm_unmap_physical((void *)edu_regs, PAGE_SIZE);
    edu_regs = NULL;
}
