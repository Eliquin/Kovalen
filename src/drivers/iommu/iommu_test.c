/*
 * iommu_test.c - DMA isolation: the DMAR parser, the page tables, and a
 * real device stopped by the IOMMU.
 *
 * The parser and the page tables need no IOMMU and run on every machine.
 * The rest depends on the machine `make test` boots:
 *   - the plain run ("pc" machine) has no IOMMU: everything must be
 *     untranslated, as Kovalen always ran;
 *   - the IOMMU run (TEST_IOMMU=1: q35 with an Intel VT-d unit) must show
 *     each driver's device in a private domain, devices without a driver
 *     blocked, and QEMU's "edu" teaching device - which no driver claims -
 *     unable to write anywhere it was not given. That is the proof that
 *     matters: a device told to write over memory that is not its own
 *     produces a fault, and the memory stays untouched.
 */
#include "test/ktest.h"
#include "drivers/iommu/iommu.h"
#include "drivers/iommu/iommu_pt.h"
#include "drivers/iommu/dmar.h"
#include "drivers/iommu/iommu_ir.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "mm/dma.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

/* ---- building DMAR tables ---------------------------------------------------- */

struct table {
    uint8_t bytes[1024];
    size_t  length;
};

static void put16(struct table *t, size_t at, uint16_t v) { memcpy(t->bytes + at, &v, 2); }
static void put32(struct table *t, size_t at, uint32_t v) { memcpy(t->bytes + at, &v, 4); }
static void put64(struct table *t, size_t at, uint64_t v) { memcpy(t->bytes + at, &v, 8); }

static void table_start(struct table *t, uint8_t width_minus_one, uint8_t flags)
{
    memset(t, 0, sizeof *t);
    memcpy(t->bytes, "DMAR", 4);
    t->bytes[36] = width_minus_one;
    t->bytes[37] = flags;
    t->length = 48;
}

static void table_finish(struct table *t)
{
    put32(t, 4, (uint32_t)t->length);
}

static size_t structure_start(struct table *t, uint16_t type, size_t fixed)
{
    size_t at = t->length;
    put16(t, at, type);
    t->length += fixed;
    return at;
}

static void structure_end(struct table *t, size_t at)
{
    put16(t, at + 2, (uint16_t)(t->length - at));
}

static size_t drhd(struct table *t, uint8_t flags, uint64_t base)
{
    size_t at = structure_start(t, 0, 16);
    t->bytes[at + 4] = flags;
    put16(t, at + 6, 0);
    put64(t, at + 8, base);
    return at;
}

static size_t rmrr(struct table *t, uint64_t base, uint64_t limit)
{
    size_t at = structure_start(t, 1, 24);
    put64(t, at + 8, base);
    put64(t, at + 16, limit);
    return at;
}

/* A scope with `pairs` (device, function) steps from `bus`. */
static void scope(struct table *t, uint8_t type, uint8_t bus, const uint8_t *path, size_t pairs)
{
    size_t at = t->length;
    t->bytes[at] = type;
    t->bytes[at + 1] = (uint8_t)(6 + 2 * pairs);
    t->bytes[at + 4] = type == DMAR_SCOPE_HPET ? 3 : 0;    /* enumeration id */
    t->bytes[at + 5] = bus;
    memcpy(t->bytes + at + 6, path, 2 * pairs);
    t->length += 6 + 2 * pairs;
}

/* What a laptop like the Legion has: a graphics unit listing 00:02.0, an
 * "include all" unit with the IOAPIC and HPET, RMRRs for the USB
 * controller and the graphics, and an ATSR we don't use. */
static void laptop_table(struct table *t)
{
    static const uint8_t gfx[] = { 0x02, 0 }, usb[] = { 0x14, 0 }, ioapic[] = { 0x1e, 7 },
                         hpet[] = { 0x1e, 6 };
    table_start(t, 38, 0x05);
    size_t s = drhd(t, 0, 0xfed90000);
    scope(t, DMAR_SCOPE_ENDPOINT, 0, gfx, 1);
    structure_end(t, s);
    s = drhd(t, 1, 0xfed91000);
    scope(t, DMAR_SCOPE_IOAPIC, 0, ioapic, 1);
    scope(t, DMAR_SCOPE_HPET, 0, hpet, 1);
    structure_end(t, s);
    s = rmrr(t, 0x7c000000, 0x7c01ffff);
    scope(t, DMAR_SCOPE_ENDPOINT, 0, usb, 1);
    structure_end(t, s);
    s = rmrr(t, 0x80000000, 0x87ffffff);
    scope(t, DMAR_SCOPE_ENDPOINT, 0, gfx, 1);
    structure_end(t, s);
    s = structure_start(t, 2, 8);            /* ATSR: skipped */
    structure_end(t, s);
    table_finish(t);
}

static struct dmar_info info;           /* ~12 KiB: not on the test's stack */

KTEST(dmar_reads_a_laptop_like_table)
{
    struct table t;
    laptop_table(&t);
    const char *problem = dmar_parse(t.bytes, t.length, &info);
    KCHECK(problem == NULL);
    KCHECK_EQ(info.address_width, 39);
    KCHECK(info.interrupt_remapping);
    KCHECK(info.dma_ctrl_platform_opt_in);
    KCHECK_EQ(info.unit_count, 2);
    KCHECK_EQ(info.units[0].base, 0xfed90000);
    KCHECK(!info.units[0].include_all);
    KCHECK_EQ(info.units[0].scope_count, 1);
    KCHECK_EQ(info.units[0].scopes[0].path[0].device, 2);
    KCHECK(info.units[1].include_all);
    KCHECK_EQ(info.units[1].scope_count, 0);    /* IOAPIC and HPET: not PCI scopes */
    /* The HPET's source id for its remapping entry (K371): 00:1e.6. */
    KCHECK(!info.units[0].has_hpet);
    KCHECK(info.units[1].has_hpet);
    KCHECK_EQ(info.units[1].hpet_id, 3);
    KCHECK_EQ(info.units[1].hpet_source, 0x1e << 3 | 6);
    KCHECK_EQ(info.rmrr_count, 2);
    KCHECK_EQ(info.rmrrs[0].base, 0x7c000000);
    KCHECK_EQ(info.rmrrs[0].limit, 0x7c01ffff);
    KCHECK_EQ(info.rmrrs[0].scopes[0].path[0].device, 0x14);
    KCHECK_EQ(info.ignored_structures, 1);
}

KTEST(dmar_refuses_damaged_tables)
{
    struct table t;
    laptop_table(&t);
    KCHECK(dmar_parse(t.bytes, 20, &info) != NULL);             /* too short */
    KCHECK(dmar_parse(t.bytes, t.length - 1, &info) != NULL);   /* length lies */
    KCHECK(dmar_parse(NULL, 100, &info) != NULL);

    struct table bad = t;
    memcpy(bad.bytes, "DMAX", 4);
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);

    bad = t;
    put16(&bad, 48 + 2, 0);                         /* a structure of length 0 */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    put16(&bad, 48 + 2, 1000);                      /* longer than the table */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    bad.bytes[48 + 16 + 1] = 0;                     /* a scope of length 0 */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    bad.bytes[48 + 16 + 1] = 7;                     /* half a path entry */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    bad.bytes[48 + 16 + 6] = 32;                    /* device 32 */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    put64(&bad, 48 + 8, 0);                         /* registers at 0 */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    put64(&bad, 48 + 8, 0xfed90800);                /* not page aligned */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    bad.bytes[48 + 4] = 1;                          /* two "include all" units */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    bad.bytes[36] = 10;                             /* an 11-bit host width */
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);

    /* RMRRs: not whole pages, backwards. */
    size_t rm = 48 + 24 + 32;                       /* the first RMRR */
    KCHECK_EQ(t.bytes[rm], 1);
    bad = t;
    put64(&bad, rm + 8, 0x7c000800);
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    put64(&bad, rm + 16, 0x7c000000);
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
    bad = t;
    put64(&bad, rm + 16, 0x6fffffff);
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);

    /* No unit at all. */
    table_start(&bad, 38, 0);
    table_finish(&bad);
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);

    /* More scopes than one structure may have. */
    table_start(&bad, 38, 0);
    size_t s = drhd(&bad, 0, 0xfed90000);
    static const uint8_t one[] = { 1, 0 };
    for (int i = 0; i <= DMAR_MAX_SCOPES; i++)
        scope(&bad, DMAR_SCOPE_ENDPOINT, 0, one, 1);
    structure_end(&bad, s);
    table_finish(&bad);
    KCHECK(dmar_parse(bad.bytes, bad.length, &info) != NULL);
}

/* The parser reads firmware data: random damage must never make it read
 * outside the table, loop, or claim more than its arrays hold. */
KTEST(dmar_survives_random_damage)
{
    struct table t, bad;
    laptop_table(&t);
    uint64_t seed = 0x2545F4914F6CDD1Dull;
    size_t accepted = 0;
    for (int round = 0; round < 3000; round++) {
        bad = t;
        int flips = 1 + round % 6;
        for (int f = 0; f < flips; f++) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            bad.bytes[seed % t.length] = (uint8_t)(seed >> 24);
        }
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        size_t length = round % 4 == 0 ? (size_t)(seed % (t.length + 1)) : t.length;
        if (dmar_parse(bad.bytes, length, &info) == NULL) {
            accepted++;
            KCHECK(info.unit_count >= 1 && info.unit_count <= DMAR_MAX_UNITS);
            KCHECK(info.rmrr_count <= DMAR_MAX_RMRRS);
            for (size_t u = 0; u < info.unit_count; u++) {
                KCHECK(info.units[u].scope_count <= DMAR_MAX_SCOPES);
                KCHECK(info.units[u].base != 0 && (info.units[u].base & 0xFFF) == 0);
            }
            for (size_t r = 0; r < info.rmrr_count; r++)
                KCHECK(info.rmrrs[r].limit > info.rmrrs[r].base);
        }
    }
    KCHECK(accepted > 0);           /* some damage is harmless (OEM fields) */
}

/* ---- scopes through bridges ---------------------------------------------------- */

/* A pretend PCI tree: 00:1c.0 is a bridge to buses 2-3, 02:00.0 a bridge
 * to bus 3, 03:00.0 a device; 00:1d.0 a "bridge" whose secondary bus is
 * 0 (a loop, as broken firmware might leave it). */
static uint32_t fake_config(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset)
{
    bool bridge = (bus == 0 && device == 0x1c && function == 0) ||
                  (bus == 0 && device == 0x1d && function == 0) ||
                  (bus == 2 && device == 0 && function == 0);
    bool endpoint = (bus == 3 && device == 0 && function == 0) ||
                    (bus == 0 && device == 0x14 && function == 0);
    if (!bridge && !endpoint)
        return 0xFFFFFFFFu;
    switch (offset) {
    case 0x00: return 0x12348086u;
    case 0x0C: return bridge ? 1u << 16 : 0;
    case 0x18:
        if (bus == 0 && device == 0x1c) return 0x030200;    /* sub 3, sec 2, pri 0 */
        if (bus == 2) return 0x030302;                     /* sub 3, sec 3, pri 2 */
        return 0;                                          /* 00:1d.0: sec 0 */
    default:   return 0;
    }
}

KTEST(dmar_scopes_follow_bridges)
{
    struct dmar_scope s;
    struct dmar_target t;
    memset(&s, 0, sizeof s);

    s.type = DMAR_SCOPE_ENDPOINT;
    s.start_bus = 0;
    s.path_length = 3;
    s.path[0].device = 0x1c;
    KCHECK(dmar_resolve_scope(&s, fake_config, &t));
    KCHECK_EQ(t.bus, 3);
    KCHECK_EQ(t.devfn, 0);
    KCHECK(!t.bridge);
    KCHECK(dmar_target_covers(&t, 3, 0));
    KCHECK(!dmar_target_covers(&t, 3, 1));

    /* The bridge itself as a sub-hierarchy: everything on buses 2-3. */
    s.type = DMAR_SCOPE_BRIDGE;
    s.path_length = 1;
    KCHECK(dmar_resolve_scope(&s, fake_config, &t));
    KCHECK(t.bridge);
    KCHECK_EQ(t.secondary, 2);
    KCHECK_EQ(t.subordinate, 3);
    KCHECK(dmar_target_covers(&t, 3, 0));
    KCHECK(dmar_target_covers(&t, 0, 0x1c << 3));
    KCHECK(!dmar_target_covers(&t, 4, 0));

    /* An endpoint named as a bridge scope covers nothing behind it. */
    s.path[0].device = 0x14;
    KCHECK(!dmar_resolve_scope(&s, fake_config, &t));

    /* Absent devices, and a path through a device that is not a bridge or
     * through a bridge that points backwards. */
    s.type = DMAR_SCOPE_ENDPOINT;
    s.path[0].device = 0x15;
    KCHECK(!dmar_resolve_scope(&s, fake_config, &t));
    s.path_length = 2;
    s.path[0].device = 0x14;
    KCHECK(!dmar_resolve_scope(&s, fake_config, &t));
    s.path[0].device = 0x1d;
    KCHECK(!dmar_resolve_scope(&s, fake_config, &t));
    s.path_length = 0;
    KCHECK(!dmar_resolve_scope(&s, fake_config, &t));
}

/* ---- page tables ---------------------------------------------------------------- */

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

KTEST(iommu_page_tables_map_check_and_unmap)
{
    uint64_t before = free_pages();
    struct iommu_pagetable pt;
    KCHECK_EQ(iommu_pt_init(&pt, 3, true), 0);
    const uint64_t iova = 0x12340000;
    const phys_addr_t phys = 0x7650000;
    KCHECK_EQ(iommu_pt_map(&pt, iova, phys, 4, IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE, 12), 0);
    KCHECK_EQ(pt.mapped_pages, 4);
    phys_addr_t found;
    unsigned access;
    for (int i = 0; i < 4; i++) {
        KCHECK(iommu_pt_lookup(&pt, iova + i * PAGE_SIZE + 0x123, &found, &access));
        KCHECK_EQ(found, phys + i * PAGE_SIZE + 0x123);
        KCHECK_EQ(access, IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE);
    }
    KCHECK(!iommu_pt_lookup(&pt, iova - PAGE_SIZE, &found, &access));
    KCHECK(!iommu_pt_lookup(&pt, iova + 4 * PAGE_SIZE, &found, &access));

    /* The same mapping again is refused (G6: one owner per leaf, or the
     * first unmap would take it from the other); a different one in the
     * way too; either changes nothing (all or nothing). */
    KCHECK_EQ(iommu_pt_map(&pt, iova, phys, 4, IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE, 12),
              -EEXIST);
    KCHECK_EQ(iommu_pt_map(&pt, iova + 3 * PAGE_SIZE, 0x9990000, 2, IOMMU_ACCESS_READ, 12),
              -EBUSY);
    KCHECK_EQ(iommu_pt_map(&pt, iova + 3 * PAGE_SIZE, phys + 3 * PAGE_SIZE, 2,
                           IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE, 12), -EEXIST);
    KCHECK(!iommu_pt_lookup(&pt, iova + 4 * PAGE_SIZE, &found, &access));
    KCHECK_EQ(pt.mapped_pages, 4);

    /* Read-only. */
    KCHECK_EQ(iommu_pt_map(&pt, 0x40000000, 0x1000, 1, IOMMU_ACCESS_READ, 12), 0);
    KCHECK(iommu_pt_lookup(&pt, 0x40000000, &found, &access));
    KCHECK_EQ(access, IOMMU_ACCESS_READ);

    /* Bad arguments. */
    KCHECK_EQ(iommu_pt_map(&pt, iova + 1, phys, 1, IOMMU_ACCESS_READ, 12), -EINVAL);
    KCHECK_EQ(iommu_pt_map(&pt, 1ull << 39, phys, 1, IOMMU_ACCESS_READ, 12), -EINVAL);
    KCHECK_EQ(iommu_pt_map(&pt, (1ull << 39) - PAGE_SIZE, phys, 2, IOMMU_ACCESS_READ, 12),
              -EINVAL);
    KCHECK_EQ(iommu_pt_map(&pt, 0, phys, 1, 0, 12), -EINVAL);
    KCHECK_EQ(iommu_pt_map(&pt, 0, phys, 1, IOMMU_ACCESS_READ, 13), -EINVAL);

    /* Unmap: a page not mapped makes the whole call fail, changing nothing. */
    KCHECK_EQ(iommu_pt_unmap(&pt, iova, 5), -EINVAL);
    KCHECK(iommu_pt_lookup(&pt, iova, &found, &access));
    KCHECK_EQ(iommu_pt_unmap(&pt, iova, 4), 0);
    KCHECK(!iommu_pt_lookup(&pt, iova, &found, &access));
    KCHECK_EQ(iommu_pt_unmap(&pt, iova, 1), -EINVAL);
    KCHECK_EQ(pt.mapped_pages, 1);

    iommu_pt_destroy(&pt);
    KCHECK_EQ(free_pages(), before);
    KCHECK(!iommu_pt_lookup(&pt, 0x40000000, &found, &access));
}

KTEST(iommu_page_tables_large_pages)
{
    uint64_t before = free_pages();
    struct iommu_pagetable pt;
    KCHECK_EQ(iommu_pt_init(&pt, 4, false), 0);         /* with cache flushing */
    KCHECK_EQ(iommu_pt_map(&pt, 0x200000, 0x400000, 2, IOMMU_ACCESS_READ, 21), 0);
    KCHECK_EQ(pt.mapped_pages, 1024);
    phys_addr_t found;
    unsigned access;
    KCHECK(iommu_pt_lookup(&pt, 0x3FF123, &found, &access));
    KCHECK_EQ(found, 0x5FF123);
    /* A small page inside a large one is refused; so is unmapping a
     * piece of a large page. */
    KCHECK_EQ(iommu_pt_map(&pt, 0x201000, 0x9000, 1, IOMMU_ACCESS_READ, 12), -EBUSY);
    KCHECK_EQ(iommu_pt_unmap(&pt, 0x200000, 1), -EINVAL);
    KCHECK_EQ(iommu_pt_map(&pt, 0x100000, 0x400000, 1, IOMMU_ACCESS_READ, 21), -EINVAL);
    /* 1 GiB, as for the identity map of a unit without pass-through. */
    KCHECK_EQ(iommu_pt_map(&pt, 1ull << 30, 1ull << 30, 3, IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE,
                           30), 0);
    KCHECK(iommu_pt_lookup(&pt, (3ull << 30) + 0x1234, &found, &access));
    KCHECK_EQ(found, (3ull << 30) + 0x1234);
    iommu_pt_destroy(&pt);

    /* 5 levels reach 57 bits; 2 levels are not a VT-d table. */
    KCHECK_EQ(iommu_pt_init(&pt, 5, true), 0);
    KCHECK_EQ(iommu_pt_map(&pt, 1ull << 56, 0x1000, 1, IOMMU_ACCESS_READ, 12), 0);
    KCHECK(iommu_pt_lookup(&pt, 1ull << 56, &found, &access));
    iommu_pt_destroy(&pt);
    KCHECK_EQ(iommu_pt_init(&pt, 2, true), -EINVAL);
    KCHECK_EQ(free_pages(), before);
}

/* ---- the machine we booted on ----------------------------------------------------- */

static const struct pci_device *find_class(uint8_t class_code, uint8_t subclass)
{
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->class_code == class_code && d->subclass == subclass)
            return d;
    }
    return NULL;
}

KTEST(iommu_devices_are_where_they_should_be)
{
    struct iommu_stats s;
    iommu_get_stats(&s);
    if (!iommu_active()) {
        /* No IOMMU (or iommu=off): exactly as Kovalen always ran. */
        KCHECK_EQ(s.units_translating, 0);
        for (size_t i = 0; i < pci_device_count(); i++)
            KCHECK_EQ(iommu_device_state(pci_device_at(i)), IOMMU_DEVICE_UNTRANSLATED);
        return;
    }
    KCHECK(s.units_translating >= 1);
    KCHECK(s.devices_private >= 1);
    /* Drivers' devices: their own domain. (The test run's network card,
     * USB controller and NVMe disk; whichever this machine has.) */
    const struct pci_device *nic = find_class(0x02, 0x00);
    const struct pci_device *usb = find_class(0x0C, 0x03);
    const struct pci_device *nvme = find_class(0x01, 0x08);
    if (nic != NULL)
        KCHECK_EQ(iommu_device_state(nic), IOMMU_DEVICE_PRIVATE);
    if (usb != NULL)
        KCHECK_EQ(iommu_device_state(usb), IOMMU_DEVICE_PRIVATE);
    if (nvme != NULL)
        KCHECK_EQ(iommu_device_state(nvme), IOMMU_DEVICE_PRIVATE);
    /* The host bridge has no driver: blocked. A display keeps passthrough
     * (the screen is drawn through it). */
    const struct pci_device *host = find_class(0x06, 0x00);
    if (host != NULL)
        KCHECK_EQ(iommu_device_state(host), IOMMU_DEVICE_BLOCKED);
    const struct pci_device *display = find_class(0x03, 0x00);
    if (display != NULL)
        KCHECK(iommu_device_state(display) == IOMMU_DEVICE_PASSTHROUGH ||
               iommu_device_state(display) == IOMMU_DEVICE_UNTRANSLATED);
    KCHECK(s.mapped_pages > 0);
}

/* K1055: only the display the screen is drawn through (pci.c's picture
 * device) keeps pass-through; any other display function - the IOMMU
 * run's secondary-vga (tests/run-tests.sh), as the Legion's driverless
 * NVIDIA GPU - follows the rule for every device without a driver:
 * blocked. Before K1055 every class-0x03 device kept all of memory. */
KTEST(iommu_only_the_screens_display_keeps_passthrough)
{
    if (!iommu_active())
        return;
    const struct pci_device *picture = pci_picture_device();
    KCHECK(picture != NULL);                    /* QEMU's VGA holds the framebuffer */
    if (picture == NULL)
        return;
    KCHECK(iommu_device_state(picture) == IOMMU_DEVICE_PASSTHROUGH ||
           iommu_device_state(picture) == IOMMU_DEVICE_UNTRANSLATED);
    size_t others = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->class_code != 0x03 || d == picture)
            continue;
        others++;
        KCHECK_EQ(iommu_device_state(d), IOMMU_DEVICE_BLOCKED);
        /* And nothing lets it back into all of memory by the test door. */
        KCHECK_EQ(iommu_test_passthrough(d), 0);
        KCHECK_EQ(iommu_device_state(d), IOMMU_DEVICE_PASSTHROUGH);
        KCHECK_EQ(iommu_lockdown(), 0);
        KCHECK_EQ(iommu_device_state(d), IOMMU_DEVICE_BLOCKED);
    }
    KCHECK(others >= 1);                        /* the run's secondary-vga */
}

/* ---- the edu device: a DMA engine with no driver ---------------------------------- */

#define EDU_VENDOR      0x1234
#define EDU_DEVICE      0x11E8
#define EDU_ID          0x00
#define EDU_DMA_SRC     0x80
#define EDU_DMA_DST     0x88
#define EDU_DMA_COUNT   0x90
#define EDU_DMA_CMD     0x98
#define EDU_CMD_RUN     1u
#define EDU_CMD_TO_RAM  2u
#define EDU_BUFFER      0x40000     /* the device's own 4 KiB, in its space */

static void edu_write(volatile uint8_t *regs, size_t offset, uint64_t value)
{
    *(volatile uint64_t *)(regs + offset) = value;
}

/* Copy `count` bytes between the device's buffer and the address `ram`
 * (a device address), and wait until the device says it is done. The
 * edu device moves the data 100 ms (of virtual time) after being asked. */
static bool edu_copy(volatile uint8_t *regs, uint64_t ram, uint32_t count, bool to_ram)
{
    edu_write(regs, EDU_DMA_SRC, to_ram ? EDU_BUFFER : ram);
    edu_write(regs, EDU_DMA_DST, to_ram ? ram : EDU_BUFFER);
    edu_write(regs, EDU_DMA_COUNT, count);
    edu_write(regs, EDU_DMA_CMD, EDU_CMD_RUN | (to_ram ? EDU_CMD_TO_RAM : 0));
    uint64_t deadline = timer_uptime_ms() + 5000;
    while (*(volatile uint32_t *)(regs + EDU_DMA_CMD) & EDU_CMD_RUN) {
        if (timer_uptime_ms() > deadline)
            return false;
        thread_sleep_ms(5);
    }
    return true;
}

static bool all_bytes(const uint8_t *p, size_t n, uint8_t value)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != value)
            return false;
    return true;
}

/* The new fault must be the edu device's, at `page`, a write, refused
 * for want of a (writable) mapping. */
static bool fault_is(const struct pci_device *edu, uint64_t before, phys_addr_t page)
{
    iommu_poll_faults();
    struct iommu_stats s;
    iommu_get_stats(&s);
    struct iommu_fault f;
    return s.faults - s.interrupt_faults > before && iommu_last_fault(&f) && f.bus == edu->bus &&
           f.devfn == (edu->slot << 3 | edu->function) && f.address == page && f.write &&
           (f.reason == 0x05 || f.reason == 0x02 || f.reason == 0x06);
}

/* DMA faults only: interrupts refused by remapping (pci_msi_test.c
 * provokes one) are another story. */
static uint64_t faults_now(void)
{
    iommu_poll_faults();
    struct iommu_stats s;
    iommu_get_stats(&s);
    return s.faults - s.interrupt_faults;
}

/* Faults these tests made on purpose (another may run first, or this one
 * again with ktest.repeat). */
static uint64_t faults_by_tests;

/* K1050: every DMA driver asks to be told when the IOMMU stops its device
 * (iommu_on_stop) - NVMe, AHCI, xHCI, HD Audio and the network cards. A
 * driver that forgets would keep waiting on a device that can no longer
 * reach its memory, up to its own long time limits. Checked for each such
 * device this machine has whose DMA the IOMMU translates (PRIVATE: its
 * driver mapped memory for it). The drivers' own tests show what each
 * does when told (nvme_test.c, ahci_test.c, xhci_test.c, netdev_test.c,
 * iwl_test.c). */
static bool dma_driver_class(const struct pci_device *d)
{
    return d->class_code == 0x02 ||                                 /* network     */
           (d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x30) || /* xHCI */
           (d->class_code == 0x01 && d->subclass == 0x08) ||        /* NVMe        */
           (d->class_code == 0x01 && d->subclass == 0x06) ||        /* AHCI        */
           (d->class_code == 0x04 && d->subclass == 0x03);          /* HD Audio    */
}

KTEST(iommu_every_dma_driver_is_told_when_its_device_is_stopped)
{
    if (!iommu_active())
        return;                         /* nothing can stop a device */
    unsigned checked = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (!dma_driver_class(d) || iommu_device_state(d) != IOMMU_DEVICE_PRIVATE)
            continue;
        if (iommu_test_stop_fn(d) == NULL)
            kprintf("    %02x:%02x.%u [%04x:%04x] class %02x%02x: no stop callback\n", d->bus,
                    d->slot, d->function, d->vendor_id, d->device_id, d->class_code,
                    d->subclass);
        KCHECK(iommu_test_stop_fn(d) != NULL);
        checked++;
    }
    /* The test machine has at least a network card, xHCI and the NVMe. */
    KCHECK(checked >= 3);
}

KTEST(iommu_stops_a_device_writing_outside_its_memory)
{
    const struct pci_device *edu = NULL;
    for (size_t i = 0; i < pci_device_count() && edu == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == EDU_VENDOR && d->device_id == EDU_DEVICE)
            edu = d;
    }
    if (edu == NULL || !iommu_active())
        return;                         /* the plain run: nothing to stop it with */
    /* Nothing went wrong so far: no driver's DMA was refused while the
     * machine booted and the earlier tests ran (but for the faults the
     * quarantine test provoked on purpose, if it ran first). */
    KCHECK_EQ(faults_now(), faults_by_tests);
    /* edu has no driver: the boot blocked it - or, when this test runs
     * again (ktest.repeat), the first run gave it its own, now empty,
     * domain. */
    enum iommu_device_state state = iommu_device_state(edu);
    KCHECK(state == IOMMU_DEVICE_BLOCKED ||
           (faults_by_tests != 0 && state == IOMMU_DEVICE_PRIVATE));
    KCHECK(edu->bars[0].address != 0 && !edu->bars[0].is_io);
    volatile uint8_t *regs = vmm_map_physical(edu->bars[0].address, PAGE_SIZE,
                                              VMM_WRITE | VMM_UNCACHED);
    KCHECK(regs != NULL);
    uint16_t command = pci_read16(edu, 0x04);
    pci_enable(edu, true);
    KCHECK_EQ(*(volatile uint32_t *)(regs + EDU_ID) & 0xFF, 0xED);

    /* The victim: a page of kernel memory full of 0xA5. */
    phys_addr_t victim = pmm_alloc_page();
    KCHECK(victim != PHYS_NULL);
    uint8_t *v = phys_to_virt(victim);
    memset(v, 0xA5, PAGE_SIZE);

    /* 1. Blocked: a write to it is refused, the page untouched - and the
     * unit says so by its fault interrupt (K65), when it has one. */
    struct iommu_stats stats;
    iommu_get_stats(&stats);
    uint64_t fault_interrupts = stats.fault_interrupts;
    uint64_t before = faults_now();
    KCHECK(edu_copy(regs, victim + 64, 64, true));
    KCHECK(all_bytes(v, PAGE_SIZE, 0xA5));
    if (stats.fault_interrupt) {
        uint64_t deadline = timer_uptime_ms() + 1000;
        do {
            iommu_get_stats(&stats);
            if (stats.fault_interrupts > fault_interrupts)
                break;
            thread_sleep_ms(1);
        } while (timer_uptime_ms() < deadline);
        KCHECK(stats.fault_interrupt);
        KCHECK(stats.fault_interrupts > fault_interrupts);
    }
    KCHECK(fault_is(edu, before, victim));

    /* 2. Given a buffer, the device works - inside it. (Its first DMA
     * allocation moves it into a private domain.) */
    dma_addr_t buffer_address;
    uint8_t *buffer = dma_alloc_coherent(edu, PAGE_SIZE, 0, &buffer_address);
    KCHECK(buffer != NULL);
    KCHECK_EQ(iommu_device_state(edu), IOMMU_DEVICE_PRIVATE);
    for (int i = 0; i < 64; i++)
        buffer[i] = (uint8_t)(i * 3 + 1);
    KCHECK(edu_copy(regs, buffer_address, 64, false));
    KCHECK(edu_copy(regs, buffer_address + 2048, 64, true));
    KCHECK_EQ(memcmp(buffer + 2048, buffer, 64), 0);

    /* 3. Still nothing outside it. */
    before = faults_now();
    KCHECK(edu_copy(regs, victim, 64, true));
    KCHECK(all_bytes(v, PAGE_SIZE, 0xA5));
    KCHECK(fault_is(edu, before, victim));

    /* 4. Mapped read-only: reading works, writing is refused. */
    dma_addr_t victim_address;
    KCHECK_EQ(dma_map_phys(edu, victim, PAGE_SIZE, DMA_TO_DEVICE, &victim_address), 0);
    dma_addr_t again;
    KCHECK_EQ(dma_map_phys(edu, victim, PAGE_SIZE, DMA_TO_DEVICE, &again), -EBUSY);
    KCHECK_EQ(again, 0);
    before = faults_now();
    KCHECK(edu_copy(regs, victim_address, 64, true));
    KCHECK(all_bytes(v, PAGE_SIZE, 0xA5));
    KCHECK(fault_is(edu, before, victim));
    KCHECK(edu_copy(regs, victim_address + 128, 16, false));    /* a read: allowed */
    KCHECK_EQ(dma_unmap_phys(edu, victim_address, PAGE_SIZE), 0);

    /* 5. Mapped for writing, it is written; unmapped again, it is not -
     * which also proves the IOMMU forgot the old translation (its IOTLB
     * was flushed): QEMU's unit caches translations like real ones. */
    KCHECK(edu_copy(regs, buffer_address, 64, false));     /* the pattern again */
    KCHECK_EQ(dma_map_phys(edu, victim, PAGE_SIZE, DMA_FROM_DEVICE, &victim_address), 0);
    KCHECK(edu_copy(regs, victim_address, 64, true));
    KCHECK_EQ(memcmp(v, buffer, 64), 0);
    KCHECK_EQ(dma_unmap_phys(edu, victim_address, PAGE_SIZE), 0);
    memset(v, 0xA5, PAGE_SIZE);
    before = faults_now();
    KCHECK(edu_copy(regs, victim_address, 64, true));
    KCHECK(all_bytes(v, PAGE_SIZE, 0xA5));
    KCHECK(fault_is(edu, before, victim));

    dma_free_coherent(buffer, PAGE_SIZE);
    faults_by_tests = faults_now();               /* ours, on purpose (a repeat) */
    pci_write16(edu, 0x04, command | 0x0400);     /* as it was, INTx kept off (K66) */
    vmm_unmap_physical((void *)regs, PAGE_SIZE);
    pmm_free_page(victim);
}

/* ---- stopped devices: quarantine and a failed unit (G6) ---------------------------- */

static uint32_t stop_calls;
static enum iommu_stop_reason stop_why;
static uintptr_t stop_hook_frame;       /* where the hook's frame was (K1070) */

static void stop_hook(const struct pci_device *dev, enum iommu_stop_reason why, void *context)
{
    (void)dev;
    (void)context;
    __atomic_add_fetch(&stop_calls, 1, __ATOMIC_RELEASE);
    stop_why = why;
    stop_hook_frame = (uintptr_t)__builtin_frame_address(0);
}

/* Tell the stopped drivers, and wait (up to 1 s) until the hook was called
 * `calls` times in all: the IOMMU's fault thread may be telling them at
 * the same moment, on another processor, and then iommu_poll_faults finds
 * nothing left to do and returns before the hook ran (seen with
 * TEST_SMP=4 and the IOMMU, 31 December 2026). */
static uint32_t stop_calls_reach(uint32_t calls)
{
    iommu_poll_faults();
    uint64_t end = timer_uptime_ms() + 1000;
    while (__atomic_load_n(&stop_calls, __ATOMIC_ACQUIRE) < calls && timer_uptime_ms() < end)
        thread_sleep_ms(1);
    return __atomic_load_n(&stop_calls, __ATOMIC_ACQUIRE);
}

/* K1070: how far below `from` (a caller's frame) the stop hook ran. The
 * IOMMU tells drivers from its fault thread; it once kept a 4 KiB list of
 * them on that stack, so a driver's answer ran over 4 KiB deeper than its
 * caller. Now each driver is told straight from the loop. */
static size_t hook_depth_below(uintptr_t from)
{
    return from > stop_hook_frame ? from - stop_hook_frame : 0;
}
enum { STOP_HOOK_DEPTH_LIMIT = 1536 };

/* After a stop: no bus mastering, and none to be had; nothing reaches
 * memory any more, not even a fault; no new mapping. */
static void stopped_checks(struct ktest_context *ktest_ctx, const struct pci_device *edu,
                           volatile uint8_t *regs, phys_addr_t victim)
{
    KCHECK(iommu_device_stopped(edu));
    KCHECK_EQ(iommu_device_state(edu), IOMMU_DEVICE_BLOCKED);
    KCHECK(!pci_bus_master(edu));
    KCHECK(pci_dma_forbidden(edu));
    pci_enable(edu, true);                      /* a driver trying again */
    KCHECK(!pci_bus_master(edu));
    uint64_t before = faults_now();
    KCHECK(edu_copy(regs, victim, 64, true));
    KCHECK(all_bytes(phys_to_virt(victim), PAGE_SIZE, 0xA5));
    KCHECK_EQ(faults_now(), before);            /* it did not even try */
    dma_addr_t address;
    void *p = dma_alloc_coherent(edu, PAGE_SIZE, 0, &address);
    KCHECK(p == NULL);
    if (p != NULL)
        dma_free_coherent(p, PAGE_SIZE);
}

static void quarantine_checks(struct ktest_context *ktest_ctx, const struct pci_device *edu,
                              volatile uint8_t *regs, phys_addr_t victim)
{
    KCHECK_EQ(iommu_on_stop(edu, stop_hook, NULL), 0);
    pci_enable(edu, true);
    KCHECK(pci_bus_master(edu));
    /* A device writing where it may not, again and again: above the
     * limit (3 here) within a second, it is quarantined. */
    uintptr_t frame = (uintptr_t)__builtin_frame_address(0);
    for (int i = 0; i < 6 && !iommu_device_stopped(edu); i++) {
        KCHECK(edu_copy(regs, victim, 64, true));
        iommu_poll_faults();
    }
    KCHECK(all_bytes(phys_to_virt(victim), PAGE_SIZE, 0xA5));
    KCHECK_EQ(stop_calls, 1);
    KCHECK_EQ(stop_why, IOMMU_STOP_QUARANTINE);
    if (hook_depth_below(frame) >= STOP_HOOK_DEPTH_LIMIT)
        kprintf("    the stop hook ran %zu bytes deeper\n", hook_depth_below(frame));
    KCHECK(hook_depth_below(frame) < STOP_HOOK_DEPTH_LIMIT);
    stopped_checks(ktest_ctx, edu, regs, victim);
    struct iommu_stats stats;
    iommu_get_stats(&stats);
    KCHECK(stats.devices_stopped >= 1);
    /* Lifted (only tests can): it works again inside its own memory. */
    KCHECK_EQ(iommu_test_release(edu), 0);
    KCHECK(!iommu_device_stopped(edu));
    pci_enable(edu, true);
    KCHECK(pci_bus_master(edu));

    /* Its unit failing stops it the same way (fail closed: translation
     * is not switched off), and its driver hears why. */
    KCHECK_EQ(iommu_test_fail_closed(edu), 0);
    KCHECK_EQ(stop_calls, 2);
    KCHECK_EQ(stop_why, IOMMU_STOP_UNIT_FAILED);
    if (hook_depth_below(frame) >= STOP_HOOK_DEPTH_LIMIT)
        kprintf("    the stop hook ran %zu bytes deeper\n", hook_depth_below(frame));
    KCHECK(hook_depth_below(frame) < STOP_HOOK_DEPTH_LIMIT);
    stopped_checks(ktest_ctx, edu, regs, victim);
    KCHECK(iommu_active());
}

KTEST(iommu_quarantines_a_device_that_keeps_faulting)
{
    const struct pci_device *edu = NULL;
    for (size_t i = 0; i < pci_device_count() && edu == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == EDU_VENDOR && d->device_id == EDU_DEVICE)
            edu = d;
    }
    if (edu == NULL || !iommu_active())
        return;
    volatile uint8_t *regs = vmm_map_physical(edu->bars[0].address, PAGE_SIZE,
                                              VMM_WRITE | VMM_UNCACHED);
    phys_addr_t victim = pmm_alloc_page();
    KCHECK(regs != NULL && victim != PHYS_NULL);
    if (regs == NULL || victim == PHYS_NULL) {
        if (regs != NULL)
            vmm_unmap_physical((void *)regs, PAGE_SIZE);
        if (victim != PHYS_NULL)
            pmm_free_page(victim);
        return;
    }
    memset(phys_to_virt(victim), 0xA5, PAGE_SIZE);
    uint16_t command = pci_read16(edu, 0x04);
    stop_calls = 0;
    uint32_t limit = iommu_test_quarantine_limit(3);
    quarantine_checks(ktest_ctx, edu, regs, victim);
    faults_by_tests = faults_now();
    iommu_test_quarantine_limit(limit);
    iommu_test_release(edu);                    /* (-EINVAL if it was not stopped) */
    iommu_on_stop(edu, NULL, NULL);
    pci_write16(edu, 0x04, command | 0x0400);   /* as it was, INTx kept off (K66) */
    vmm_unmap_physical((void *)regs, PAGE_SIZE);
    pmm_free_page(victim);
}

/* ---- interrupt remapping: the formats (K60) -------------------------------------- */

KTEST(iommu_remapping_entries_and_messages_are_encoded_bit_by_bit)
{
    /* xAPIC mode: vector 0x41 to APIC id 3; the 8-bit id in bits 40-47. */
    uint64_t low = iommu_irte_low(0x41, 3, false);
    KCHECK_EQ(low, 0x0000030000410001ull);
    /* x2APIC mode: the whole 32-bit id in bits 32-63. */
    KCHECK_EQ(iommu_irte_low(0xEF, 0x12345, true), 0x0001234500EF0001ull);
    /* Fixed, edge, physical, faults recorded, not posted: all zero. */
    KCHECK_EQ(low & 0xFFFEull, 0);
    KCHECK_EQ(low & (1ull << 15), 0);
    /* Only 00:1f.3 may use it: source id, SQ 0, SVT 1. */
    KCHECK_EQ(iommu_irte_high(0x00FB), 0x00000000000400FBull);

    /* The message for a handle, and back; bit 15 of the handle goes to
     * address bit 2. */
    uint16_t handles[] = { 1, 2, 0x7FFF, 0x8000, 0xFFFF, 255 };
    for (size_t i = 0; i < sizeof handles / sizeof handles[0]; i++) {
        uint64_t address;
        uint32_t data;
        iommu_ir_message(handles[i], &address, &data);
        KCHECK_EQ(data, 0);
        KCHECK_EQ(address & 0xFFF00000ull, 0xFEE00000ull);
        KCHECK(address & (1u << 4));                 /* remappable       */
        KCHECK_EQ(address & (1u << 3), 0);           /* no subhandle     */
        uint16_t back;
        KCHECK(iommu_ir_handle_of(address, &back));
        KCHECK_EQ(back, handles[i]);
    }
    uint64_t address;
    uint32_t data;
    iommu_ir_message(5, &address, &data);
    KCHECK_EQ(address, 0xFEE000B0ull);
    /* A plain message is not a handle. */
    uint16_t h;
    KCHECK(!iommu_ir_handle_of(0xFEE01000ull, &h));
    KCHECK(!iommu_ir_handle_of(0xFED00010ull, &h));
}

/* K371: the HPET's NMI through a remapping entry - delivery mode NMI
 * (100b in bits 7:5), no vector, the destination as for any entry. */
KTEST(iommu_remapping_entry_for_an_nmi)
{
    KCHECK_EQ(iommu_irte_low_nmi(3, false), 0x0000030000000081ull);
    KCHECK_EQ(iommu_irte_low_nmi(0x12345, true), 0x0001234500000081ull);
}

KTEST(iommu_remapping_table_allocator_never_gives_entry_0)
{
    struct iommu_irt_bitmap b;
    memset(&b, 0, sizeof b);
    KCHECK_EQ(iommu_irt_in_use(&b), 0);
    KCHECK_EQ(iommu_irt_alloc(&b), 1);
    KCHECK_EQ(iommu_irt_alloc(&b), 2);
    iommu_irt_free(&b, 1);
    KCHECK_EQ(iommu_irt_alloc(&b), 1);              /* the lowest free one */
    for (int i = 3; i < IOMMU_IRT_ENTRIES; i++)
        KCHECK_EQ(iommu_irt_alloc(&b), i);
    KCHECK_EQ(iommu_irt_in_use(&b), IOMMU_IRT_ENTRIES - 1);
    KCHECK_EQ(iommu_irt_alloc(&b), -ENOSPC);        /* full: 0 stays out */
    iommu_irt_free(&b, 0);                          /* ignored */
    iommu_irt_free(&b, IOMMU_IRT_ENTRIES);          /* ignored */
    KCHECK_EQ(iommu_irt_in_use(&b), IOMMU_IRT_ENTRIES - 1);
    iommu_irt_free(&b, 200);
    KCHECK_EQ(iommu_irt_alloc(&b), 200);
}

KTEST(iommu_remapping_switches_off_and_on_again)
{
    /* Only where remapping is on (the intremap=on run): off and on with
     * the same table; the entries in use stay. */
    struct iommu_stats s;
    iommu_get_stats(&s);
    if (s.units_remapping == 0) {
        KCHECK_EQ(iommu_ir_test_cycle(), -ENODEV);
        return;
    }
    size_t entries = s.remap_entries;
    KCHECK(entries >= 1);                           /* some driver's vector */
    KCHECK_EQ(iommu_ir_test_cycle(), 0);
    iommu_get_stats(&s);
    KCHECK(s.units_remapping >= 1);
    KCHECK_EQ(s.remap_entries, entries);
}

/* K882: the lockdown's failure path. A device it could not block is
 * counted (kmain then fails the security stage: the rescue console) and
 * stays as it was; the next lockdown blocks it. Needs a blocked device
 * without a driver, an RMRR or a display role (the IOMMU run has them). */
KTEST(iommu_lockdown_counts_a_device_it_could_not_block)
{
    if (!iommu_active())
        return;
    const struct pci_device *dev = NULL;
    for (size_t i = 0; i < pci_device_count() && dev == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (iommu_device_state(d) == IOMMU_DEVICE_BLOCKED && iommu_test_passthrough(d) == 0)
            dev = d;
    }
    if (dev == NULL) {
        klog_info("iommu test: no blocked device to put back in pass-through; skipped");
        return;
    }
    KCHECK_EQ(iommu_device_state(dev), IOMMU_DEVICE_PASSTHROUGH);
    iommu_test_fail_lockdown(1);
    size_t failed = iommu_lockdown();
    enum iommu_device_state after_failure = iommu_device_state(dev);
    size_t failed_again = iommu_lockdown();
    iommu_test_fail_lockdown(0);
    KCHECK_EQ(failed, 1);
    KCHECK_EQ(after_failure, IOMMU_DEVICE_PASSTHROUGH);
    KCHECK_EQ(failed_again, 0);
    KCHECK_EQ(iommu_device_state(dev), IOMMU_DEVICE_BLOCKED);
}

/* K1070: a remapping-entry flush (IEC) the unit does not confirm. The
 * unit may still hold the old entry, so the entry is retired - never
 * handed out again - the map fails (the MSI set-up with it), and the unit
 * is taken for failed. The test scopes that failure to edu
 * (iommu_test_fail_next_remap_flush), as iommu_test_fail_closed does, so
 * the machine keeps its other devices. Only where remapping is on for
 * edu's unit (the IOMMU run with intremap=on). */
KTEST(iommu_a_remapping_flush_that_fails_retires_the_entry)
{
    const struct pci_device *edu = NULL;
    for (size_t i = 0; i < pci_device_count() && edu == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == EDU_VENDOR && d->device_id == EDU_DEVICE)
            edu = d;
    }
    if (edu == NULL || !iommu_active())
        return;
    if (iommu_ir_state(edu) != IOMMU_IR_ON) {
        klog_info("iommu test: remapping is not on for edu's unit; skipped");
        return;
    }
    uint16_t command = pci_read16(edu, 0x04);
    stop_calls = 0;
    KCHECK_EQ(iommu_on_stop(edu, stop_hook, NULL), 0);

    /* The lowest free entry, made and emptied again (both flushes work). */
    uint16_t first;
    KCHECK_EQ(iommu_ir_map(edu, 0x41, 0, &first), 1);
    iommu_ir_unmap(edu, first);

    /* 1. Made, its flush unconfirmed: no handle, the entry empty, edu
     * stopped as its failed unit's devices are, its driver told. */
    iommu_test_fail_next_remap_flush(edu);
    uint16_t handle = 0xFFFF;
    KCHECK_EQ(iommu_ir_map(edu, 0x41, 0, &handle), -EIO);
    KCHECK_EQ(handle, 0xFFFF);
    uint64_t low = 1, high = 1;
    KCHECK(iommu_ir_entry(edu, first, &low, &high));
    KCHECK_EQ(low, 0);
    KCHECK_EQ(high, 0);
    KCHECK(iommu_device_stopped(edu));
    KCHECK_EQ(stop_calls_reach(1), 1);          /* the driver is told outside the lock */
    KCHECK_EQ(stop_why, IOMMU_STOP_UNIT_FAILED);
    KCHECK_EQ(iommu_test_release(edu), 0);

    /* 2. That entry is retired: the next one made is another. */
    uint16_t second = 0;
    KCHECK_EQ(iommu_ir_map(edu, 0x41, 0, &second), 1);
    KCHECK(second != first);

    /* 3. Emptied, its flush unconfirmed: retired too, never reused. */
    iommu_test_fail_next_remap_flush(edu);
    iommu_ir_unmap(edu, second);
    KCHECK(iommu_ir_entry(edu, second, &low, &high));
    KCHECK_EQ(low, 0);
    KCHECK(iommu_device_stopped(edu));
    KCHECK_EQ(stop_calls_reach(2), 2);
    KCHECK_EQ(iommu_test_release(edu), 0);
    uint16_t third = 0;
    KCHECK_EQ(iommu_ir_map(edu, 0x41, 0, &third), 1);
    KCHECK(third != first && third != second);
    iommu_ir_unmap(edu, third);

    iommu_test_fail_next_remap_flush(NULL);
    iommu_test_release(edu);                    /* (-EINVAL if it was not stopped) */
    iommu_on_stop(edu, NULL, NULL);
    pci_write16(edu, 0x04, command | 0x0400);   /* as it was, INTx kept off (K66) */
}

/*
 * K1080: replacing the HPET NMI watchdog's remapping entry empties the old
 * entry and has the unit forget it before giving it back - as
 * iommu_ir_unmap does. Before the fix the old entry was given back to the
 * allocator still present in the table and still cached, never flushed:
 * here a lower entry is free, so the replacement lands there and the old
 * one would stay present (and could be handed out with the stale copy
 * still in the unit). And when the old entry's flush is not confirmed,
 * it is retired, never handed out again. QEMU's DMAR names no HPET, so
 * edu's unit stands in for the HPET's (iommu_test_hpet_unit).
 */
KTEST(iommu_hpet_entry_replacement_flushes_the_old_entry_first)
{
    const struct pci_device *edu = NULL;
    for (size_t i = 0; i < pci_device_count() && edu == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == EDU_VENDOR && d->device_id == EDU_DEVICE)
            edu = d;
    }
    if (edu == NULL || !iommu_active())
        return;
    if (iommu_ir_state(edu) != IOMMU_IR_ON) {
        klog_info("iommu test: remapping is not on for edu's unit; skipped");
        return;
    }
    uint16_t command = pci_read16(edu, 0x04);
    iommu_test_hpet_unit(edu, 0x00F0);          /* a made-up HPET source id */

    /* A lower entry taken, then the HPET's above it; the lower one freed. */
    uint16_t low_entry = 0, first = 0, index = 0;
    KCHECK_EQ(iommu_ir_map(edu, 0x41, 0, &low_entry), 1);
    KCHECK_EQ(iommu_ir_map_hpet_nmi(0, &first), 1);
    KCHECK(first > low_entry);
    KCHECK(iommu_test_hpet_entry(&index));
    KCHECK_EQ(index, first);
    uint64_t lo = 0, hi = 0;
    KCHECK(iommu_ir_entry(edu, first, &lo, &hi));
    KCHECK(lo & 1);                             /* present */
    iommu_ir_unmap(edu, low_entry);

    /* 1. The replacement: a new entry (the lower, free one), and the old
     * one empty in the table. */
    uint16_t second = 0;
    uint64_t flushes = iommu_test_remap_flushes();
    KCHECK_EQ(iommu_ir_map_hpet_nmi(0, &second), 1);
    KCHECK(second != first);
    /* Two flushes: the old entry's (emptied) before it was freed, and the
     * new one's (made). Before K1080 only the new one's. */
    KCHECK_EQ(iommu_test_remap_flushes() - flushes, 2u);
    KCHECK(iommu_ir_entry(edu, first, &lo, &hi));
    KCHECK_EQ(lo, 0);
    KCHECK_EQ(hi, 0);
    KCHECK(iommu_ir_entry(edu, second, &lo, &hi));
    KCHECK(lo & 1);
    /* ... and the old one handed out again only after its flush. */
    uint16_t reuse = 0;
    KCHECK_EQ(iommu_ir_map(edu, 0x42, 0, &reuse), 1);
    KCHECK_EQ(reuse, first);
    iommu_ir_unmap(edu, reuse);

    /* 2. The old entry's flush unconfirmed: the replacement fails, the
     * old entry is empty and retired (never handed out again), the
     * HPET holds no entry. */
    iommu_test_fail_next_remap_flush(edu);
    uint16_t third = 0xFFFF;
    KCHECK_EQ(iommu_ir_map_hpet_nmi(0, &third), -EIO);
    KCHECK_EQ(third, 0xFFFF);
    KCHECK(!iommu_test_hpet_entry(&index));
    KCHECK(iommu_ir_entry(edu, second, &lo, &hi));
    KCHECK_EQ(lo, 0);
    KCHECK(iommu_device_stopped(edu));
    iommu_poll_faults();
    KCHECK_EQ(iommu_test_release(edu), 0);
    uint16_t after = 0;
    KCHECK_EQ(iommu_ir_map(edu, 0x43, 0, &after), 1);
    KCHECK(after != second);
    iommu_ir_unmap(edu, after);

    iommu_test_fail_next_remap_flush(NULL);
    iommu_test_hpet_unit(NULL, 0);
    iommu_test_release(edu);                    /* (-EINVAL if it was not stopped) */
    pci_write16(edu, 0x04, command | 0x0400);   /* as it was, INTx kept off (K66) */
}

/*
 * K1070 (audit 10, platform 8): an unmap on a failed IOMMU unit used to do
 * nothing and say 0 - dma.c then zeroed the buffer and gave its pages back
 * to the page allocator while the device's tables still named them. Now
 * the tables are cleared all the same, and the pages of a freed buffer are
 * kept out of circulation for good (no invalidation can be confirmed); a
 * mapping of someone else's pages is cleared and said. The unit's failure
 * is pretended for edu alone (the real unit carries the test disks).
 */
KTEST(iommu_unmap_on_a_failed_unit_clears_the_tables_and_keeps_the_pages)
{
    const struct pci_device *edu = NULL;
    for (size_t i = 0; i < pci_device_count() && edu == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == EDU_VENDOR && d->device_id == EDU_DEVICE)
            edu = d;
    }
    if (edu == NULL || !iommu_active())
        return;
    uint16_t command = pci_read16(edu, 0x04);
    dma_addr_t address;
    uint8_t *buffer = dma_alloc_coherent(edu, PAGE_SIZE, 0, &address);
    KCHECK(buffer != NULL);
    if (buffer == NULL)
        return;
    KCHECK(iommu_test_mapped(edu, address));
    struct dma_stats before, after;
    dma_get_stats(&before);

    iommu_test_unmap_unit_failed(edu);
    dma_free_coherent(buffer, PAGE_SIZE);
    dma_get_stats(&after);
    KCHECK(!iommu_test_mapped(edu, address));           /* out of the tables */
    KCHECK_EQ(after.buffers, before.buffers - 1);
    KCHECK_EQ(after.kept_pages, before.kept_pages + 1);  /* never reused */

    /* A mapping of the caller's page: out of the tables, and said. */
    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);
    if (page != PHYS_NULL) {
        dma_addr_t mapped;
        KCHECK_EQ(dma_map_phys(edu, page, PAGE_SIZE, DMA_FROM_DEVICE, &mapped), 0);
        KCHECK(iommu_test_mapped(edu, mapped));
        /* Unconfirmed: the caller is told it must keep the page (fresh
         * review r2 of K1070: before, it returned as if all was well). */
        KCHECK_EQ(dma_unmap_phys(edu, mapped, PAGE_SIZE), -EIO);
        KCHECK(!iommu_test_mapped(edu, mapped));
        struct dma_stats later;
        dma_get_stats(&later);
        KCHECK_EQ(later.unconfirmed_unmaps, after.unconfirmed_unmaps + 1);
        /* (The test's own page: the device is not reaching it - it was
         * never started, and the unit only plays failed - so it may go
         * back; a driver's page would stay out of circulation.) */
        pmm_free_page(page);
    }
    iommu_test_unmap_unit_failed(NULL);

    /* A working unit: freed as before. */
    buffer = dma_alloc_coherent(edu, PAGE_SIZE, 0, &address);
    KCHECK(buffer != NULL);
    if (buffer != NULL) {
        dma_get_stats(&before);
        dma_free_coherent(buffer, PAGE_SIZE);
        dma_get_stats(&after);
        KCHECK_EQ(after.kept_pages, before.kept_pages);
        KCHECK(!iommu_test_mapped(edu, address));
    }
    pci_write16(edu, 0x04, command | 0x0400);
}
