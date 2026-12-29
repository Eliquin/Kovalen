/*
 * efi_vars.c - ask the UEFI firmware, once at boot, whether Secure Boot
 * is on. READ ONLY: the only firmware function ever called is
 * GetVariable. SetVariable is never looked up, let alone called, and
 * nothing in Kovalen writes a firmware variable.
 *
 * WHY THIS IS NOT SIMPLE
 * The answer is in the firmware variable "SecureBoot" (UEFI spec 3.3:
 * 1 = on, 0 = off). Before the boot an EFI program just calls
 * GetVariable; but Limine has left the firmware's boot services long
 * before the kernel starts, and only the small "runtime services" remain.
 * They are firmware code at PHYSICAL addresses (Limine never moves them
 * with SetVirtualAddressMap), and our page tables map no such addresses.
 * So, for the moment of the call:
 *   1. a temporary top-level page table is made: the kernel's half copied
 *      (so this code, its stack and the exception handlers stay where they
 *      are), and in the lower half exactly the regions the firmware's
 *      memory map marks EFI_MEMORY_RUNTIME, at their own addresses
 *      (supervisor only, device registers uncached; runtime DATA and
 *      device registers not executable - only the firmware's runtime CODE
 *      regions, and types we can't place, may run, see region_flags);
 *   2. with interrupts off, CR3 is switched to it, GetVariable is called
 *      through efi_call.asm (the firmware's calling convention), and CR3
 *      is switched back at once;
 *   3. the temporary tables are freed. Nothing of it remains.
 * The system table and the runtime services table are read through
 * probe_read_u64 and checked by signature first; a function pointer must
 * point into the firmware's runtime code. If the firmware faults anyway,
 * the exception handler returns here (efi_call_recover) and the answer is
 * "unknown" - the boot goes on.
 *
 * Runs once, on the boot processor, before the other processors start
 * and before any program: the firmware may use SSE registers, which then
 * belong to nobody. The boot option `efivars=off` skips it entirely.
 */
#include "boot/efi_vars.h"
#include "boot/boot_info.h"
#include "arch/x86_64/efi_call.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/paging.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/idt.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "mm/vmm.h"            /* vmm_nx_supported */
#include "lib/string.h"
#include "lib/kprintf.h"

volatile bool efi_call_active;
volatile uint64_t efi_call_fault_vector, efi_call_fault_rip, efi_call_fault_address;
extern uint64_t efi_call_saved_rsp;
extern char efi_call_recover_point[];

bool efi_call_recover(struct interrupt_frame *frame, uint64_t vector, uint64_t cr2)
{
    /* NMI and machine checks are not the firmware's doing; a double fault
     * has no usable state to return to. */
    if (!efi_call_active || vector == 2 || vector == 8 || vector == 18 || (frame->cs & 3) != 0)
        return false;
    efi_call_active = false;
    efi_call_fault_vector = vector;
    efi_call_fault_rip = frame->rip;
    efi_call_fault_address = cr2;
    frame->rip = (uint64_t)efi_call_recover_point;
    frame->rsp = efi_call_saved_rsp;
    frame->rflags &= ~((1ull << 9) | (1ull << 10));     /* interrupts stay off, DF clear */
    return true;
}

/* ---------------------------------------------------------------- UEFI -- */

#define EFI_SYSTEM_TABLE_SIGNATURE   0x5453595320494249ull      /* "IBI SYST" */
#define EFI_RUNTIME_SERVICES_SIGNATURE 0x56524553544e5552ull    /* "RUNTSERV" */
#define EFI_ST_RUNTIME_SERVICES      88     /* offset of RuntimeServices in the system table */
#define EFI_ST_SIZE                  120
#define EFI_RT_GET_VARIABLE          72     /* offset of GetVariable: the only one used */
#define EFI_RT_SIZE                  136

#define EFI_SUCCESS                  0ull
#define EFI_NOT_FOUND                0x800000000000000Eull

#define EFI_RUNTIME_SERVICES_CODE    5
#define EFI_RUNTIME_SERVICES_DATA    6
#define EFI_MEMORY_MAPPED_IO         11
#define EFI_MEMORY_MAPPED_IO_PORT    12
#define EFI_MEMORY_UC                0x1ull

/* At most this much firmware memory is mapped. Code and data are a few
 * MiB, but the runtime regions also hold device memory the firmware
 * needs (the flash chip's registers; on some laptops, such as the Legion,
 * hundreds of MiB more). 2 MiB pages cover most of it, 4 KiB pages only
 * the ends of a region, so the tables stay few: MAX_TABLES of them. */
#define MAX_PAGES        (16ull << 18)          /* 64 GiB in 4 KiB pages */
#define MAX_TABLES       1024
#define LARGE_PAGE       (2ull << 20)
#define LOWER_HALF_LIMIT (1ull << 47)

struct efi_guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t  d[8];
};

static const struct efi_guid global_variable = {
    0x8be4df61, 0x93ca, 0x11d2, { 0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c } };
static const struct efi_guid shim_lock = {
    0x605dab50, 0xe046, 0x4300, { 0xab, 0xb6, 0x3d, 0xd8, 0x10, 0xdd, 0x8b, 0x23 } };

/* The temporary page tables. */
static phys_addr_t tables[MAX_TABLES];
static size_t table_count;

static uint64_t *new_table(void)
{
    if (table_count == MAX_TABLES)
        return NULL;
    phys_addr_t page = pmm_alloc_page_zeroed();
    if (page == PHYS_NULL)
        return NULL;
    tables[table_count++] = page;
    return phys_to_virt(page);
}

static void free_tables(void)
{
    for (size_t i = 0; i < table_count; i++)
        pmm_free_page(tables[i]);
    table_count = 0;
}

/* The next-level table under entry `e` of `table`, made if missing. */
static uint64_t *descend(uint64_t *table, unsigned e)
{
    if (!(table[e] & PTE_PRESENT)) {
        uint64_t *next = new_table();
        if (next == NULL)
            return NULL;
        table[e] = virt_to_phys(next) | PTE_PRESENT | PTE_WRITABLE;
    }
    return phys_to_virt(table[e] & PTE_ADDRESS_MASK);
}

/* A page two regions share (a firmware that reports them overlapping):
 * executable if either region may run code there - a region kept
 * executable must stay so, whatever the other says. */
static void allow_exec_if(uint64_t *entry, uint64_t flags)
{
    if (!(flags & PTE_NX))
        *entry &= ~PTE_NX;
}

/* Map physical page `pa` at the same virtual address. A page inside a
 * 2 MiB page mapped already (regions the firmware reports overlapping)
 * is mapped by that; a 4 KiB page mapped already keeps its mapping. */
static bool map_identity(uint64_t *pml4, uint64_t pa, uint64_t flags)
{
    uint64_t *pdpt = descend(pml4, pml4_index(pa));
    uint64_t *pd = pdpt != NULL ? descend(pdpt, pdpt_index(pa)) : NULL;
    if (pd == NULL)
        return false;
    if (pd[pd_index(pa)] & PTE_HUGE) {
        allow_exec_if(&pd[pd_index(pa)], flags);
        return true;
    }
    uint64_t *pt = descend(pd, pd_index(pa));
    if (pt == NULL)
        return false;
    if (pt[pt_index(pa)] & PTE_PRESENT)
        allow_exec_if(&pt[pt_index(pa)], flags);
    else
        pt[pt_index(pa)] = pa | flags;
    return true;
}

/* Map the 2 MiB page at `pa` (aligned) at the same virtual address, if
 * that slot is still free; false if it isn't (then map it in 4 KiB pages)
 * or there is no memory for the tables (*failed). */
static bool map_identity_large(uint64_t *pml4, uint64_t pa, uint64_t flags, bool *failed)
{
    uint64_t *pdpt = descend(pml4, pml4_index(pa));
    uint64_t *pd = pdpt != NULL ? descend(pdpt, pdpt_index(pa)) : NULL;
    if (pd == NULL) {
        *failed = true;
        return false;
    }
    if (pd[pd_index(pa)] & PTE_PRESENT) {
        if (!(pd[pd_index(pa)] & PTE_HUGE))
            return false;
        allow_exec_if(&pd[pd_index(pa)], flags);
        return true;
    }
    pd[pd_index(pa)] = pa | flags | PTE_HUGE;
    return true;
}

/* Map [physical, physical + pages * 4 KiB) at its own addresses: 2 MiB
 * pages where a whole one fits, 4 KiB pages at the ends. */
static bool map_region(uint64_t *pml4, uint64_t physical, uint64_t pages, uint64_t flags)
{
    uint64_t pa = physical, end = physical + pages * PAGE_SIZE;
    while (pa < end) {
        bool failed = false;
        if (pa % LARGE_PAGE == 0 && end - pa >= LARGE_PAGE &&
            map_identity_large(pml4, pa, flags, &failed)) {
            pa += LARGE_PAGE;
            continue;
        }
        if (failed || !map_identity(pml4, pa, flags))
            return false;
        pa += PAGE_SIZE;
    }
    return true;
}

/* Is [address, address + size) inside one runtime region (of `type`, or
 * of any type if type < 0)? */
static bool in_runtime(const struct boot_info *boot, uint64_t address, uint64_t size, int type)
{
    for (size_t i = 0; i < boot->efi_runtime_count; i++) {
        const struct boot_efi_region *r = &boot->efi_runtime[i];
        if (type >= 0 && r->type != (uint32_t)type)
            continue;
        /* boot_info kept only regions that pass this; checked again so
         * the end below is never computed for one that would overflow. */
        if (boot_efi_region_problem(r->physical, r->pages, boot->physical_limit) != NULL)
            continue;
        uint64_t end = r->physical + r->pages * PAGE_SIZE;
        if (address >= r->physical && address < end && size <= end - address)
            return true;
    }
    return false;
}

/*
 * How a runtime region is mapped for the call. Device registers (and any
 * region the firmware marks uncached) uncached. Runtime DATA and device
 * registers not executable when the CPU has NX: nothing should run there,
 * and a firmware bug that jumps there faults (and is recovered) instead of
 * running whatever the bytes are. Runtime CODE stays writable and
 * executable, as every other type does: real firmware writes inside its
 * code regions (a variable cache, its own globals), and what a laptop's
 * firmware does is not known until checked there (PLAN.md K368: the
 * EFI_MEMORY_RO / EFI_MEMORY_XP attributes and the memory attributes
 * table could narrow it).
 */
uint64_t efi_vars_region_flags(const struct boot_efi_region *r, bool nx)
{
    uint64_t flags = PTE_PRESENT | PTE_WRITABLE;
    bool device = r->type == EFI_MEMORY_MAPPED_IO || r->type == EFI_MEMORY_MAPPED_IO_PORT;
    if (device || (r->attribute & EFI_MEMORY_UC))
        flags |= PTE_PCD | PTE_PWT;         /* PAT index 3: uncached */
    if (nx && (device || r->type == EFI_RUNTIME_SERVICES_DATA))
        flags |= PTE_NX;
    return flags;
}

/* One GetVariable: 0 and the bytes, or the EFI status / EFI_CALL_FAULTED. */
static uint64_t get_variable(uint64_t function, const uint16_t *name, const struct efi_guid *guid,
                             uint8_t *data, uint64_t *size)
{
    uint32_t attributes = 0;
    efi_call_active = true;
    uint64_t status = efi_call_guarded(function, (uint64_t)name, (uint64_t)guid,
                                       (uint64_t)&attributes, (uint64_t)size, (uint64_t)data);
    efi_call_active = false;
    return status;
}

/* The whole question, from the boot information `boot` (this boot's, or a
 * test's made-up one). */
static enum secure_boot_state read_secure_boot(const struct boot_info *boot,
                                               struct efi_secure_boot *out)
{
    memset(out, 0, sizeof *out);
    out->setup_mode = -1;
    out->shim_validation = -1;
    if (boot->firmware != BOOT_FIRMWARE_UEFI64) {
        strlcpy(out->problem, "not started by UEFI firmware", sizeof out->problem);
        return out->state = SECURE_BOOT_NOT_UEFI;
    }
    out->state = SECURE_BOOT_UNKNOWN;
    if (boot_cmdline_contains(boot->cmdline, "efivars=off")) {
        strlcpy(out->problem, "not asked (boot option efivars=off)", sizeof out->problem);
        return out->state;
    }
    if (boot->efi_system_table_physical == 0 || boot->efi_runtime_count == 0) {
        strlcpy(out->problem, boot->efi_map_problem[0] ? boot->efi_map_problem
                              : "the bootloader passed no UEFI runtime services", sizeof out->problem);
        return out->state;
    }
    if (!in_runtime(boot, boot->efi_system_table_physical, EFI_ST_SIZE, -1)) {
        strlcpy(out->problem, "the UEFI system table is outside the firmware's memory",
                sizeof out->problem);
        return out->state;
    }

    /* The temporary page tables. The total is added up without
     * overflowing: each region was checked (it fits the physical address
     * space), and the sum stops at MAX_PAGES. */
    uint64_t pages = 0;
    bool too_large = false;
    for (size_t i = 0; i < boot->efi_runtime_count && !too_large; i++) {
        const struct boot_efi_region *r = &boot->efi_runtime[i];
        if (boot_efi_region_problem(r->physical, r->pages, boot->physical_limit) != NULL)
            continue;                   /* never mapped (below) */
        if (r->pages > MAX_PAGES - pages)
            too_large = true;
        else
            pages += r->pages;
    }
    if (too_large) {
        strlcpy(out->problem, "the firmware's memory is too large to map (over 64 GiB)",
                sizeof out->problem);
        return out->state;
    }
    uint64_t *pml4 = new_table();
    if (pml4 == NULL) {
        strlcpy(out->problem, "no memory for the firmware's page tables", sizeof out->problem);
        return out->state;
    }
    const uint64_t *kernel_pml4 = phys_to_virt(read_cr3() & PTE_ADDRESS_MASK);
    for (unsigned e = PAGE_TABLE_ENTRIES / 2; e < PAGE_TABLE_ENTRIES; e++)
        pml4[e] = kernel_pml4[e];
    bool mapped = true;
    for (size_t i = 0; i < boot->efi_runtime_count && mapped; i++) {
        const struct boot_efi_region *r = &boot->efi_runtime[i];
        if (boot_efi_region_problem(r->physical, r->pages, boot->physical_limit) != NULL ||
            r->physical >= LOWER_HALF_LIMIT ||
            r->pages > (LOWER_HALF_LIMIT - r->physical) / PAGE_SIZE)
            continue;                   /* can't be at its own address: left out */
        mapped = map_region(pml4, r->physical, r->pages,
                            efi_vars_region_flags(r, vmm_nx_supported()));
    }
    if (!mapped) {
        free_tables();
        ksnprintf(out->problem, sizeof out->problem,
                  "no memory for the firmware's page tables (%lu MiB in %zu regions)",
                  (unsigned long)(pages / 256), boot->efi_runtime_count);
        return out->state;
    }

    static const uint16_t secure_boot_name[] = u"SecureBoot";
    static const uint16_t setup_mode_name[] = u"SetupMode";
    static const uint16_t mok_state_name[] = u"MokSBStateRT";
    uint8_t secure_boot[8] = { 0 }, setup_mode[8] = { 0 }, mok_state[8] = { 0 };
    uint64_t secure_boot_size = sizeof secure_boot, setup_mode_size = sizeof setup_mode;
    uint64_t mok_state_size = sizeof mok_state;
    uint64_t status = EFI_CALL_FAULTED, setup_status = EFI_CALL_FAULTED;
    uint64_t mok_status = EFI_CALL_FAULTED;
    const char *problem = NULL;

    uint64_t flags = irq_save();
    uint64_t old_cr3 = read_cr3();
    write_cr3(virt_to_phys(pml4));
    uint64_t st = boot->efi_system_table_physical, rt = 0, get_variable_fn = 0, signature = 0;
    if (probe_read_u64((const void *)st, &signature) != 0 ||
        signature != EFI_SYSTEM_TABLE_SIGNATURE)
        problem = "the UEFI system table's signature is wrong";
    else if (probe_read_u64((const void *)(st + EFI_ST_RUNTIME_SERVICES), &rt) != 0 ||
             !in_runtime(boot, rt, EFI_RT_SIZE, -1))
        problem = "the runtime services table is outside the firmware's memory";
    else if (probe_read_u64((const void *)rt, &signature) != 0 ||
             signature != EFI_RUNTIME_SERVICES_SIGNATURE)
        problem = "the runtime services table's signature is wrong";
    else if (probe_read_u64((const void *)(rt + EFI_RT_GET_VARIABLE), &get_variable_fn) != 0 ||
             !in_runtime(boot, get_variable_fn, 1, EFI_RUNTIME_SERVICES_CODE))
        problem = "GetVariable is not in the firmware's runtime code";
    else {
        status = get_variable(get_variable_fn, secure_boot_name, &global_variable, secure_boot,
                              &secure_boot_size);
        if (status != EFI_CALL_FAULTED)
            setup_status = get_variable(get_variable_fn, setup_mode_name, &global_variable,
                                        setup_mode, &setup_mode_size);
        if (setup_status != EFI_CALL_FAULTED)
            mok_status = get_variable(get_variable_fn, mok_state_name, &shim_lock, mok_state,
                                      &mok_state_size);
    }
    write_cr3(old_cr3);
    irq_restore(flags);
    free_tables();

    if (problem != NULL) {
        strlcpy(out->problem, problem, sizeof out->problem);
        return out->state;
    }
    struct efi_secure_boot_answers answers = {
        .secure_boot_status = status, .setup_status = setup_status, .mok_status = mok_status,
        .secure_boot_size = secure_boot_size, .setup_size = setup_mode_size,
        .mok_size = mok_state_size,
        .secure_boot = secure_boot[0], .setup_mode = setup_mode[0], .mok_state = mok_state[0],
        .fault_vector = efi_call_fault_vector, .fault_rip = efi_call_fault_rip,
    };
    return efi_secure_boot_decode(&answers, out);
}

/*
 * The firmware's three answers, in words (pure: K882, tested alone).
 * The sizes are what GetVariable reported back: the buffers were 8 bytes,
 * a firmware may claim any size, and only the documented one counts.
 */
enum secure_boot_state efi_secure_boot_decode(const struct efi_secure_boot_answers *a,
                                              struct efi_secure_boot *out)
{
    out->state = SECURE_BOOT_UNKNOWN;
    out->setup_mode = -1;
    out->shim_validation = -1;
    out->firmware_faulted = false;
    out->problem[0] = '\0';
    if (a->secure_boot_status == EFI_CALL_FAULTED || a->setup_status == EFI_CALL_FAULTED ||
        a->mok_status == EFI_CALL_FAULTED) {
        out->firmware_faulted = true;
        ksnprintf(out->problem, sizeof out->problem,
                  "the firmware crashed (exception %lu at %lx)", a->fault_vector,
                  a->fault_rip);
        if (a->secure_boot_status == EFI_CALL_FAULTED)
            return out->state;
    }
    /* SetupMode (UEFI 3.3): one byte, 1 in setup mode. */
    if (a->setup_status == EFI_SUCCESS && a->setup_size == 1)
        out->setup_mode = a->setup_mode == 1;
    /* shim publishes MokSBStateRT = 1 when its own checks were switched
     * off with `mokutil --disable-validation`. Absent (NOT_FOUND): they
     * are on - or there is no shim, and the firmware itself checked the
     * loader. Anything else (the firmware faulted, another answer, a
     * value that is too short): NOT known, and never counted as on. */
    if (a->mok_status == EFI_SUCCESS && a->mok_size >= 1)
        out->shim_validation = a->mok_state == 1 ? 0 : 1;
    else if (a->mok_status == EFI_NOT_FOUND)
        out->shim_validation = 1;
    if (a->secure_boot_status == EFI_SUCCESS && a->secure_boot_size == 1) {
        if (a->secure_boot == 1)
            return out->state = SECURE_BOOT_ON;
        return out->state = out->setup_mode == 1 ? SECURE_BOOT_SETUP_MODE : SECURE_BOOT_OFF;
    }
    if (a->secure_boot_status == EFI_NOT_FOUND) {
        strlcpy(out->problem, "this firmware has no Secure Boot", sizeof out->problem);
        return out->state = SECURE_BOOT_OFF;
    }
    if (a->secure_boot_status == EFI_SUCCESS)
        ksnprintf(out->problem, sizeof out->problem,
                  "SecureBoot came back %lu bytes long (1 expected)", a->secure_boot_size);
    else
        ksnprintf(out->problem, sizeof out->problem, "GetVariable answered 0x%lx",
                  a->secure_boot_status);
    return out->state;
}

enum secure_boot_state efi_read_secure_boot(struct efi_secure_boot *out)
{
    return read_secure_boot(boot_info(), out);
}

enum secure_boot_state efi_vars_test_read(const struct boot_info *boot,
                                          struct efi_secure_boot *out)
{
    return read_secure_boot(boot, out);
}

/* Tests: map `count` regions as efi_read_secure_boot would (each with
 * efi_vars_region_flags under `nx`); how many tables it took, and the
 * entry that maps `probe` (0 if none; its PTE_HUGE bit says 2 MiB).
 * Nothing stays. */
size_t efi_vars_test_map(const struct boot_efi_region *regions, size_t count, bool nx,
                         uint64_t probe, uint64_t *entry)
{
    *entry = 0;
    uint64_t *pml4 = new_table();
    if (pml4 == NULL)
        return 0;
    bool mapped = true;
    for (size_t i = 0; i < count && mapped; i++)
        mapped = map_region(pml4, regions[i].physical, regions[i].pages,
                            efi_vars_region_flags(&regions[i], nx));
    size_t used = mapped ? table_count : 0;
    if (mapped && (pml4[pml4_index(probe)] & PTE_PRESENT)) {
        uint64_t *pdpt = phys_to_virt(pml4[pml4_index(probe)] & PTE_ADDRESS_MASK);
        if (pdpt[pdpt_index(probe)] & PTE_PRESENT) {
            uint64_t *pd = phys_to_virt(pdpt[pdpt_index(probe)] & PTE_ADDRESS_MASK);
            uint64_t e = pd[pd_index(probe)];
            if (e & PTE_HUGE) {
                *entry = e;
            } else if (e & PTE_PRESENT) {
                uint64_t *pt = phys_to_virt(e & PTE_ADDRESS_MASK);
                *entry = pt[pt_index(probe)];
            }
        }
    }
    free_tables();
    return used;
}
