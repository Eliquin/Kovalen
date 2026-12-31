/*
 * acpi_map_test.c - the mappings ACPICA gives back are kept for reuse
 * (acpi_os.c, "MAPPINGS KEPT FOR REUSE"; PLAN.md K281).
 *
 *   acpi_kept_mappings_keep_their_cache_type
 *       a reserved range of the memory map is mapped uncached, given back,
 *       and mapped again: the same mapping, still uncached; RAM is mapped
 *       write-back and never kept; device registers outside the memory
 *       map (the HPET) are not kept either (G6: a BAR can move);
 *   acpi_methods_run_repeatedly_unmap_a_bounded_number_of_times
 *       the measurement for the record: AML methods that declare a
 *       SystemMemory region inside the method (as laptop firmware's
 *       battery and thermal methods do) and AcpiOsReadMemory, run over and
 *       over - first with nothing kept (as before K281), then kept: how
 *       many unmaps and kernel-half TLB invalidations each way, that
 *       "kept" stays under a bound, and that every reading is right
 *       (tables, the HPET);
 *   acpi_aml_never_reaches_the_kernels_memory (G6)
 *       a SystemMemory region over a page of RAM is refused - reading and
 *       writing - and the page is untouched; ACPI memory still works;
 *       AcpiOsReadMemory refuses RAM too; acpi_table_place_ok agrees.
 *
 * Run with TEST_SMP=4 to see the shootdown interrupts too; on one CPU
 * there is nobody to tell, and the unmaps are what counts.
 */
#include "test/ktest.h"
#include "drivers/acpi/aml_internal.h"
#include "drivers/acpi/aml.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/tlb_stats.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "drivers/acpi.h"
#include "drivers/timer.h"
#include "sched/thread.h"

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

/* A reserved range of the memory map, one page at least, touching no RAM
 * (QEMU's BIOS area at the top of 4 GiB): its first page, or 0. */
static uint64_t reserved_page(void)
{
    const struct boot_info *boot = boot_info();
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        uint64_t first = ALIGN_UP(r->base, PAGE_SIZE);
        if (r->type != BOOT_MEMORY_RESERVED || r->base < 0x100000 ||
            first + PAGE_SIZE > r->base + r->length)
            continue;
        bool clash = false;
        for (size_t k = 0; k < boot->memory_count && !clash; k++) {
            const struct boot_memory_region *o = &boot->memory[k];
            clash = o->type != BOOT_MEMORY_RESERVED && first < o->base + o->length &&
                    o->base < first + PAGE_SIZE;
        }
        if (!clash)
            return first;
    }
    return 0;
}

KTEST(acpi_kept_mappings_keep_their_cache_type)
{
    if (!aml_running())
        return;
    uint64_t hpet = hpet_physical();
    uint64_t reserved = reserved_page();
    KCHECK(hpet != 0);
    KCHECK(reserved != 0);
    uint64_t ram_pa = 0;
    volatile uint32_t *ram = ram_page(&ram_pa);
    KCHECK(ram != NULL);
    if (hpet == 0 || reserved == 0 || ram == NULL)
        return;
    bool was = acpi_os_keep_mappings(true);
    acpi_os_release_kept_mappings();

    /* A reserved range: uncached; given back, kept; asked again, the same
     * mapping comes back - still uncached, with the same contents. */
    volatile uint32_t *a = AcpiOsMapMemory(reserved, 8);
    KCHECK(a != NULL);
    KCHECK(flags_of((const void *)a) & VMM_UNCACHED);
    uint32_t want = a[1];
    AcpiOsUnmapMemory((void *)a, 8);
    KCHECK_EQ(acpi_os_kept_mappings(), 1);
    volatile uint32_t *b = AcpiOsMapMemory(reserved + 4, 4);    /* same page */
    KCHECK_EQ((uintptr_t)b, (uintptr_t)a + 4);
    KCHECK(flags_of((const void *)b) & VMM_UNCACHED);
    KCHECK_EQ(b[0], want);
    KCHECK_EQ(acpi_os_kept_mappings(), 0);                      /* taken     */
    /* While it is held, another request for that page gets its own. */
    volatile uint32_t *c = AcpiOsMapMemory(reserved, 4);
    KCHECK(c != NULL && ALIGN_DOWN((uintptr_t)c, PAGE_SIZE) != ALIGN_DOWN((uintptr_t)b, PAGE_SIZE));
    AcpiOsUnmapMemory((void *)c, 4);
    AcpiOsUnmapMemory((void *)b, 4);
    KCHECK_EQ(acpi_os_kept_mappings(), 2);

    /* Device registers outside the memory map (the HPET): uncached, right,
     * and unmapped at once - not kept (G6). */
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    uint32_t hpet_want = hpet_reference(hpet);
    volatile uint32_t *h = AcpiOsMapMemory(hpet, 8);
    KCHECK(h != NULL);
    KCHECK(flags_of((const void *)h) & VMM_UNCACHED);
    KCHECK_EQ(h[0], hpet_want);
    AcpiOsUnmapMemory((void *)h, 8);
    acpi_aml_summary(&after);
    KCHECK_EQ(after.maps_unmapped - before.maps_unmapped, 1);
    KCHECK_EQ(acpi_os_kept_mappings(), 2);

    /* RAM the kernel hands out: refused, not mapped at all (K1070: ACPICA's
     * own table and FACS mappings went unchecked - a FACS "in RAM" had the
     * Global Lock's compare-and-swap write a kernel page). */
    kprintf("(a WARN line next is expected: the refusal) ");
    acpi_aml_summary(&before);
    uint64_t refused = aml_os_memory_refused();
    ram[0] = 0x4B323831;
    volatile uint32_t *r = AcpiOsMapMemory(ram_pa, 4);
    KCHECK(r == NULL);
    KCHECK_EQ(aml_os_memory_refused(), refused + 1);
    KCHECK_EQ(ram[0], 0x4B323831u);
    acpi_aml_summary(&after);
    KCHECK_EQ(after.maps_made - before.maps_made, 0);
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
    uint64_t rsdp, sdt, hpet;
    uint32_t sdt_signature, hpet_value;
};

/* ROUNDS times: the RSDP's and the RSDT's (or XSDT's) signature, the
 * HPET's capabilities through AML and through AcpiOsReadMemory. */
static void run(const struct places *p, bool keep, struct map_result *out)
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
    if (p.rsdp == 0 || p.hpet == 0)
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
    struct map_result before, after;
    run(&p, false, &before);            /* as before K281 */
    run(&p, true, &after);
    acpi_os_keep_mappings(was);

    kprintf("\n      %u rounds of 3 AML methods and 1 AcpiOsReadMemory", ROUNDS);
    report("nothing kept (before K281)", &before);
    report("kept                      ", &after);
    kprintf("\n      ");

    /* Every reading right, every way. */
    KCHECK_EQ(before.wrong, 0);
    KCHECK_EQ(after.wrong, 0);
    /* Before: each access mapped and unmapped (4 a round; the EC's polls
     * and events may add a few). */
    KCHECK(before.unmapped >= 4 * ROUNDS);
    KCHECK(before.invalidations >= 4 * ROUNDS);
    /* Kept: the first round maps the tables' pages (one, if the RSDP and
     * the RSDT share one), every other access to them reuses it. The
     * HPET, device memory outside the memory map, is not kept (G6): its
     * two accesses a round are made and unmapped each time. The rest is
     * bounded by a slot table's worth, whatever else ACPI does meanwhile,
     * and the kernel-half invalidations follow (a little slack for other
     * drivers' device unmaps). */
    KCHECK(after.reused >= 2 * ROUNDS - 8);
    KCHECK(after.made <= 2 * ROUNDS + 8);
    KCHECK(after.unmapped >= 2 * ROUNDS);
    KCHECK(after.unmapped <= 2 * ROUNDS + 8);
    KCHECK(after.invalidations <= after.unmapped + 8);
    KCHECK(after.remote <= after.unmapped + 8);
}

/* G6: the firmware's AML never reaches memory the kernel hands out. */
KTEST(acpi_aml_never_reaches_the_kernels_memory)
{
    if (!aml_running())
        return;
    uint64_t ram_pa = 0;
    volatile uint32_t *ram = ram_page(&ram_pa);
    KCHECK(ram != NULL);
    if (ram == NULL)
        return;
    ram[0] = 0x600DF00D;
    struct aml_summary before, after;
    acpi_aml_summary(&before);
    uint64_t v = 0;
    KCHECK(!mrd4(ram_pa, &v));                  /* read: refused   */
    KCHECK(!mwr4(ram_pa, 0xBAD0BAD0));          /* write: refused  */
    KCHECK_EQ(ram[0], 0x600DF00D);              /* untouched       */
    UINT64 direct = 0;
    KCHECK_EQ(AcpiOsReadMemory(ram_pa, &direct, 32), AE_AML_ILLEGAL_ADDRESS);
    KCHECK_EQ(AcpiOsWriteMemory(ram_pa, 0xBAD0BAD0, 32), AE_AML_ILLEGAL_ADDRESS);
    KCHECK_EQ(ram[0], 0x600DF00D);
    acpi_aml_summary(&after);
    KCHECK(after.memory_refused >= before.memory_refused + 4);
    KCHECK(after.errors > before.errors);
    /* ACPI's own memory and device registers still work. */
    uint64_t rsdp = boot_info()->acpi_rsdp_physical;
    KCHECK(mrd4(rsdp, &v));
    KCHECK_EQ(v, SIG_RSDP);
    KCHECK(acpi_table_place_ok(rsdp, 20));
    KCHECK(!acpi_table_place_ok(ram_pa, 36));
    KCHECK(!acpi_table_place_ok(UINT64_MAX - 8, 36));
    KCHECK(!acpi_table_place_ok(rsdp, 0));
    vmm_free((void *)ram, 1);
}

/* G6: AcpiOsWaitEventsComplete from inside a worker (a GPE method that
 * removes a handler) does not wait for itself: it took the whole 30 s
 * limit before. */
KTEST(acpi_wait_for_events_from_a_worker_does_not_wait_for_itself)
{
    if (!aml_running())
        return;
    int64_t ms = aml_os_test_wait_from_worker();
    KCHECK(ms >= 0);
    KCHECK(ms < 2000);
}

/* G6: a GPE that storms is switched off, then on again after a pause that
 * doubles with each storm. (The GPE number may not exist on the test
 * machine: the bookkeeping is what is checked; AcpiSetGpe's answer is
 * only logged.) */
static void gpe_storm_checks(struct ktest_context *ktest_ctx, uint32_t gpe)
{
    uint32_t storms = 0, storms0 = 0;
    uint64_t back_at = 0;
    aml_gpe_test_state(gpe, &storms0, &back_at);    /* (a repeat starts higher) */
    KCHECK_EQ(back_at, 0);
    aml_gpe_test_storm(gpe, 501, 300);
    uint64_t deadline = timer_uptime_ms() + 2000;
    while (aml_gpe_test_state(gpe, &storms, &back_at) && back_at == 0 &&
           timer_uptime_ms() < deadline)
        thread_sleep_ms(5);
    KCHECK(aml_gpe_test_state(gpe, &storms, &back_at));
    KCHECK_EQ(storms, storms0 + 1);
    KCHECK(back_at != 0);
    /* The events worker switches it on again after ~300 ms. */
    deadline = timer_uptime_ms() + 3000;
    while (aml_gpe_test_state(gpe, &storms, &back_at) && timer_uptime_ms() < deadline)
        thread_sleep_ms(10);
    KCHECK(!aml_gpe_test_state(gpe, &storms, &back_at));
    KCHECK_EQ(back_at, 0);
    /* A second storm: off again, now for twice as long. */
    aml_gpe_test_storm(gpe, 501, 300);
    deadline = timer_uptime_ms() + 2000;
    while (back_at == 0 && timer_uptime_ms() < deadline) {
        aml_gpe_test_state(gpe, &storms, &back_at);
        thread_sleep_ms(5);
    }
    uint64_t now = timer_uptime_ms();
    KCHECK_EQ(storms, storms0 + 2);
    /* Twice the last pause (the first doubles from storm 1 on). */
    uint64_t pause = 300ull << storms0;
    KCHECK(back_at > now + pause && back_at <= now + 2 * pause);
    deadline = timer_uptime_ms() + 3000;
    while (aml_gpe_test_state(gpe, &storms, &back_at) && timer_uptime_ms() < deadline)
        thread_sleep_ms(10);
    KCHECK(!aml_gpe_test_state(gpe, &storms, &back_at));
}

KTEST(acpi_gpe_storm_switches_off_then_on_with_backoff)
{
    if (!aml_running())
        return;
    gpe_storm_checks(ktest_ctx, 0xFE);
    aml_gpe_test_storm(0xFE, 0, 0);             /* the default pause again */
}

/*
 * K1054: a storm's switch-off holds through ACPICA's own re-enable. GPE
 * 0x0D has a level method in the test SSDT (\_GPE._L0D, counting
 * KTST.GPEC) and is enabled at boot. 500 events are counted first, then
 * one more goes through ACPICA's real dispatch (aml_gpe_test_dispatch:
 * the global handler - event 501, the storm - then AcpiEvGpeDispatch,
 * which queues _L0D behind the switch-off on the events thread). When the
 * method has run, ACPICA's finish step (notify thread) enables the GPE
 * "conditionally": before K1054 the switch-off was AcpiSetGpe(DISABLE),
 * whose EnableMask stayed set, so the GPE was enabled again here and the
 * storm went on uncounted. Now it is masked: the enable bit stays clear
 * until the pause is over, then it is unmasked and enabled again.
 */
KTEST(acpi_gpe_storm_switch_off_survives_the_methods_re_enable)
{
    if (!aml_running())
        return;
    const uint32_t gpe = 0x0D;
    bool enabled = false, masked = false;
    KCHECK(aml_gpe_test_hw(gpe, &enabled, &masked));
    KCHECK(enabled);                            /* it has a method: on at boot */
    KCHECK(!masked);
    uint64_t runs0 = 0;
    struct aml_result r;
    KCHECK_EQ(acpi_aml_evaluate("\\_SB.KTST.GPEC", NULL, 0, &r), 0);
    runs0 = r.value.integer;

    aml_gpe_test_storm(gpe, 500, 1500);         /* not yet a storm */
    KCHECK(!aml_gpe_test_state(gpe, &(uint32_t){0}, &(uint64_t){0}));
    KCHECK(aml_gpe_test_dispatch(gpe));         /* event 501: the storm */

    /* The method runs; then the finish step on the notify thread. */
    uint64_t deadline = timer_uptime_ms() + 3000;
    uint64_t runs = runs0;
    while (runs == runs0 && timer_uptime_ms() < deadline) {
        thread_sleep_ms(5);
        if (acpi_aml_evaluate("\\_SB.KTST.GPEC", NULL, 0, &r) == 0)
            runs = r.value.integer;
    }
    KCHECK_EQ(runs, runs0 + 1);
    AcpiOsWaitEventsComplete();                 /* both queues done */
    uint32_t storms = 0;
    uint64_t back_at = 0;
    KCHECK(aml_gpe_test_state(gpe, &storms, &back_at));
    KCHECK(back_at != 0);
    KCHECK(aml_gpe_test_hw(gpe, &enabled, &masked));
    KCHECK(!enabled);                           /* the re-enable did not undo it */
    KCHECK(masked);

    /* After the pause (1.5 s, longer if a repeat of this test stormed it
     * before) the events thread unmasks and enables it. */
    deadline = back_at + 3000;
    while (aml_gpe_test_state(gpe, &storms, &back_at) && timer_uptime_ms() < deadline)
        thread_sleep_ms(10);
    KCHECK(!aml_gpe_test_state(gpe, &storms, &back_at));
    KCHECK(aml_gpe_test_hw(gpe, &enabled, &masked));
    KCHECK(enabled);
    KCHECK(!masked);
    aml_gpe_test_storm(gpe, 0, 0);              /* the default pause again */
}

/* G6: the EC event poll backs off while the GPE does its work. (pure) */
KTEST(acpi_ec_poll_backs_off_while_its_gpe_works)
{
    KCHECK_EQ(acpi_ec_poll_interval(500, false, false), 500);   /* no GPE: always */
    KCHECK_EQ(acpi_ec_poll_interval(500, true, false), 1000);
    KCHECK_EQ(acpi_ec_poll_interval(4000, true, false), 8000);
    KCHECK_EQ(acpi_ec_poll_interval(8000, true, false), 8000);  /* the most */
    KCHECK_EQ(acpi_ec_poll_interval(8000, true, true), 500);    /* missed: back */
    KCHECK_EQ(acpi_ec_poll_interval(0, true, false), 500);
}
