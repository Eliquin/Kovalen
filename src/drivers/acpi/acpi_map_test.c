/*
 * acpi_map_test.c - the mappings ACPICA gives back are kept for reuse
 * (acpi_os.c, "MAPPINGS KEPT FOR REUSE"; PLAN.md K281).
 *
 *   acpi_kept_mappings_keep_their_cache_type
 *       a device register block (the HPET) is mapped uncached, given back,
 *       and mapped again: the same mapping, still uncached; RAM is mapped
 *       write-back and never kept;
 *   acpi_methods_run_repeatedly_unmap_a_bounded_number_of_times
 *       the measurement for the record: AML methods that declare a
 *       SystemMemory region inside the method (as laptop firmware's
 *       battery and thermal methods do) and AcpiOsReadMemory, run over and
 *       over - first with nothing kept (as before K281), then kept: how
 *       many unmaps and kernel-half TLB invalidations each way, that
 *       "kept" stays under a bound, and that every reading is right
 *       (tables, the HPET, a page of RAM that changes between reads).
 *
 * Run with TEST_SMP=4 to see the shootdown interrupts too; on one CPU
 * there is nobody to tell, and the unmaps are what counts.
 */
#include "test/ktest.h"
#include "drivers/acpi/aml_internal.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/tlb_stats.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define SIG_RSDP  0x20445352u           /* "RSD " (of "RSD PTR ")          */
#define SIG_RSDT  0x54445352u           /* "RSDT"                          */
#define SIG_XSDT  0x54445358u           /* "XSDT"                          */

static bool aml_running(void)
{
    return !boot_cmdline_has("acpi=noaml") && acpi_aml_running();
}

/* The HPET's registers, from its ACPI table (QEMU has one): 0 if none. */
static uint64_t hpet_physical(void)
{
    ACPI_TABLE_HEADER *table;
    if (ACPI_FAILURE(AcpiGetTable(ACPI_SIG_HPET, 1, &table)))
        return 0;
    const ACPI_TABLE_HPET *hpet = (const ACPI_TABLE_HPET *)table;
    return hpet->Address.SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY ? hpet->Address.Address : 0;
}

/* The HPET's capabilities (low half: vendor, timers, revision - fixed),
 * read through a mapping of our own, not ACPI's. */
static uint32_t hpet_reference(uint64_t pa)
{
    volatile uint32_t *regs = vmm_map_physical(pa, 8, VMM_WRITE | VMM_UNCACHED);
    if (regs == NULL)
        return 0;
    uint32_t value = regs[0];
    vmm_unmap_physical((void *)regs, 8);
    return value;
}

/* A page of RAM and its physical address. */
static volatile uint32_t *ram_page(uint64_t *pa)
{
    uint32_t *p = vmm_alloc(1, VMM_WRITE);
    if (p != NULL && !vmm_query(vmm_kernel_space(), (uintptr_t)p, pa, NULL)) {
        vmm_free(p, 1);
        p = NULL;
    }
    return p;
}

static unsigned flags_of(const void *address)
{
    unsigned flags = 0;
    uint64_t pa;
    vmm_query(vmm_kernel_space(), ALIGN_DOWN((uintptr_t)address, PAGE_SIZE), &pa, &flags);
    return flags;
}

KTEST(acpi_kept_mappings_keep_their_cache_type)
{
    if (!aml_running())
        return;
    uint64_t hpet = hpet_physical();
    KCHECK(hpet != 0);
    uint64_t ram_pa = 0;
    volatile uint32_t *ram = ram_page(&ram_pa);
    KCHECK(ram != NULL);
    if (hpet == 0 || ram == NULL)
        return;
    bool was = acpi_os_keep_mappings(true);
    acpi_os_release_kept_mappings();

    /* Device registers: uncached; given back, kept; asked again, the same
     * mapping comes back - still uncached, with the right value. */
    uint32_t want = hpet_reference(hpet);
    volatile uint32_t *a = AcpiOsMapMemory(hpet, 8);
    KCHECK(a != NULL);
    KCHECK(flags_of((const void *)a) & VMM_UNCACHED);
    KCHECK_EQ(a[0], want);
    AcpiOsUnmapMemory((void *)a, 8);
    KCHECK_EQ(acpi_os_kept_mappings(), 1);
    volatile uint32_t *b = AcpiOsMapMemory(hpet + 4, 4);      /* same page */
    KCHECK_EQ((uintptr_t)b, (uintptr_t)a + 4);
    KCHECK(flags_of((const void *)b) & VMM_UNCACHED);
    KCHECK_EQ(acpi_os_kept_mappings(), 0);                    /* taken     */
    /* While it is held, another request for that page gets its own. */
    volatile uint32_t *c = AcpiOsMapMemory(hpet, 4);
    KCHECK(c != NULL && ALIGN_DOWN((uintptr_t)c, PAGE_SIZE) != ALIGN_DOWN((uintptr_t)b, PAGE_SIZE));
    KCHECK_EQ(c[0], want);
    AcpiOsUnmapMemory((void *)c, 4);
    AcpiOsUnmapMemory((void *)b, 4);
    KCHECK_EQ(acpi_os_kept_mappings(), 2);

    /* RAM: write-back, and unmapped at once - the page goes back to the
     * page allocator below, and nothing of ACPI's may still reach it. */
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    volatile uint32_t *r = AcpiOsMapMemory(ram_pa, 4);
    KCHECK(r != NULL);
    KCHECK(!(flags_of((const void *)r) & (VMM_UNCACHED | VMM_WRITE_COMBINE)));
    ram[0] = 0x4B323831;
    KCHECK_EQ(r[0], 0x4B323831);
    AcpiOsUnmapMemory((void *)r, 4);
    acpi_aml_summary(&after);
    KCHECK_EQ(after.maps_unmapped - before.maps_unmapped, 1);
    KCHECK_EQ(acpi_os_kept_mappings(), 2);

    /* On demand, all of them go. */
    KCHECK_EQ(acpi_os_release_kept_mappings(), 2);
    KCHECK_EQ(acpi_os_kept_mappings(), 0);
    vmm_free((void *)ram, 1);
    acpi_os_keep_mappings(was);
}

/* ------------------------------------------------- the measurement -- */

#define ROUNDS 200

struct map_result {
    uint64_t made, reused, unmapped;    /* acpi_os.c's counters            */
    uint64_t invalidations;             /* kernel-half, "kernel device"    */
    uint64_t remote, ipis;              /* ...that others had to hear of   */
    uint64_t served;                    /* shootdown interrupts, all CPUs  */
    uint64_t wrong;                     /* readings that were not right    */
};

struct map_sample {
    struct aml_summary aml;
    struct tlb_cause_counts device;
    uint64_t served;
};

static void sample(struct map_sample *s)
{
    acpi_aml_summary(&s->aml);
    struct tlb_cause_counts all[TLB_CAUSES];
    uint64_t lazy;
    tlb_stats_total(all, &lazy);
    s->device = all[TLB_CAUSE_KERNEL_DEVICE];
    s->served = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c != NULL && c->online)
            s->served += c->shootdowns;
    }
}

static bool mrd4(uint64_t pa, uint64_t *value)
{
    struct aml_result r;
    uint64_t args[1] = { pa };
    if (acpi_aml_evaluate("\\_SB.KTST.MRD4", args, 1, &r) != 0 || r.value.type != AML_INTEGER)
        return false;
    *value = r.value.integer;
    return true;
}

static bool mwr4(uint64_t pa, uint32_t value)
{
    struct aml_result r;
    uint64_t args[2] = { pa, value };
    return acpi_aml_evaluate("\\_SB.KTST.MWR4", args, 2, &r) == 0;
}

struct places {
    uint64_t rsdp, sdt, hpet, ram_pa;
    uint32_t sdt_signature, hpet_value;
    volatile uint32_t *ram;
};

/* ROUNDS times: the RSDP's and the RSDT's (or XSDT's) signature, the
 * HPET's capabilities through AML and through AcpiOsReadMemory; with
 * `ram`, a page of RAM written by AML and read back, and the other way. */
static void run(const struct places *p, bool keep, bool ram, struct map_result *out)
{
    acpi_os_keep_mappings(keep);
    acpi_os_release_kept_mappings();
    struct map_sample a, b;
    sample(&a);
    uint64_t wrong = 0, v;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        wrong += !mrd4(p->rsdp, &v) || v != SIG_RSDP;
        wrong += !mrd4(p->sdt, &v) || v != p->sdt_signature;
        wrong += !mrd4(p->hpet, &v) || v != p->hpet_value;
        UINT64 direct = 0;
        wrong += ACPI_FAILURE(AcpiOsReadMemory(p->hpet, &direct, 32)) || direct != p->hpet_value;
        if (ram) {
            uint32_t mark = 0x4B320000u + i;
            wrong += !mwr4(p->ram_pa, mark) || p->ram[0] != mark;
            p->ram[0] = ~mark;
            wrong += !mrd4(p->ram_pa, &v) || v != (uint32_t)~mark;
        }
    }
    sample(&b);
    out->made = b.aml.maps_made - a.aml.maps_made;
    out->reused = b.aml.maps_reused - a.aml.maps_reused;
    out->unmapped = b.aml.maps_unmapped - a.aml.maps_unmapped;
    out->invalidations = b.device.changes - a.device.changes;
    out->remote = b.device.remote - a.device.remote;
    out->ipis = b.device.ipis - a.device.ipis;
    out->served = b.served - a.served;
    out->wrong = wrong;
}

static void report(const char *what, const struct map_result *r)
{
    kprintf("\n      %s: %lu mappings made, %lu reused, %lu unmapped; %lu kernel-half "
            "invalidations (%lu other CPUs had to hear of, %lu interrupts sent), %lu "
            "shootdown interrupts served; %lu wrong readings", what, r->made, r->reused,
            r->unmapped, r->invalidations, r->remote, r->ipis, r->served, r->wrong);
}

KTEST(acpi_methods_run_repeatedly_unmap_a_bounded_number_of_times)
{
    if (!aml_running())
        return;
    struct places p = { .rsdp = boot_info()->acpi_rsdp_physical, .hpet = hpet_physical() };
    KCHECK(p.rsdp != 0);
    KCHECK(p.hpet != 0);
    p.ram = ram_page(&p.ram_pa);
    KCHECK(p.ram != NULL);
    if (p.rsdp == 0 || p.hpet == 0 || p.ram == NULL)
        return;
    /* The RSDT, or the XSDT when there is no RSDT (each below 4 GiB on
     * the test machine), and what is in it - read through AML too. */
    uint64_t rsdt = 0, xsdt = 0;
    KCHECK(mrd4(p.rsdp + 16, &rsdt));
    KCHECK(mrd4(p.rsdp + 24, &xsdt));
    p.sdt = rsdt != 0 ? rsdt : xsdt;
    p.sdt_signature = rsdt != 0 ? SIG_RSDT : SIG_XSDT;
    p.hpet_value = hpet_reference(p.hpet);
    KCHECK(p.sdt != 0);
    KCHECK(p.hpet_value != 0 && p.hpet_value != 0xFFFFFFFFu);

    bool was = acpi_os_keep_mappings(true);
    struct map_result before, after, with_ram;
    run(&p, false, false, &before);     /* as before K281 */
    run(&p, true, false, &after);
    run(&p, true, true, &with_ram);
    acpi_os_keep_mappings(was);
    vmm_free((void *)p.ram, 1);

    kprintf("\n      %u rounds of 3 AML methods and 1 AcpiOsReadMemory", ROUNDS);
    report("nothing kept (before K281)", &before);
    report("kept                      ", &after);
    report("kept, and a page of RAM   ", &with_ram);
    kprintf("\n      ");

    /* Every reading right, every way. */
    KCHECK_EQ(before.wrong, 0);
    KCHECK_EQ(after.wrong, 0);
    KCHECK_EQ(with_ram.wrong, 0);
    /* Before: each access mapped and unmapped (4 a round; the EC's polls
     * and events may add a few). */
    KCHECK(before.unmapped >= 4 * ROUNDS);
    KCHECK(before.invalidations >= 4 * ROUNDS);
    /* Kept: the first round maps the three pages (two, if the RSDP and
     * the RSDT share one), every other access reuses them. At most a slot
     * table's worth is ever unmapped, whatever else ACPI does meanwhile,
     * and the kernel-half invalidations follow (a little slack for other
     * drivers' device unmaps). */
    KCHECK(after.made <= 8);
    KCHECK(after.reused >= 4 * ROUNDS - 8);
    KCHECK(after.unmapped <= 8);
    KCHECK(after.invalidations <= after.unmapped + 8);
    KCHECK(after.remote <= after.unmapped + 8);
    /* RAM is never kept: its two accesses a round are unmapped each time;
     * the rest still is not. */
    KCHECK(with_ram.unmapped >= 2 * ROUNDS);
    KCHECK(with_ram.unmapped <= 2 * ROUNDS + 8);
}
