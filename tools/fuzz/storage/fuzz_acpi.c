/*
 * fuzz_acpi.c - fuzz the ACPI table walkers (drivers/acpi.c).
 *
 * The firmware's tables are the first thing the kernel believes about the
 * machine: the RSDP points to the RSDT/XSDT, that to the FADT (power-off
 * and reset ports, the PM timer), the FADT to the DSDT, whose AML holds
 * the \_S5_ sleep values. Every length and pointer in them comes from the
 * firmware. Input format:
 *
 *   u32 offset of the RSDP, then the "physical memory" (offset 0 = address 0)
 *
 * The offset's top bit (G6) gives the machine a memory map whose second
 * half is RAM the kernel hands out: a table there must be refused before
 * it is mapped (acpi_table_place_ok), and the harness aborts if anything
 * of that half is mapped.
 *
 * vmm_map_physical gives each mapping its own buffer of exactly the size
 * asked for, so reading one byte past a mapped table is caught; and every
 * vmm_unmap_physical must name a live mapping with exactly the size it was
 * mapped with (the kernel panics otherwise), and nothing may stay mapped.
 * Addresses outside the input are "not mappable" (NULL), as a physical
 * address the VMM refuses would be.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/acpi.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"

static const uint8_t *memory;
static size_t memory_size;
static struct boot_info info;

struct mapping {
    void  *at;
    size_t size;
};
static struct mapping mappings[16];

const struct boot_info *boot_info(void)
{
    return &info;
}

uint64_t timer_uptime_ms(void)
{
    return 0;                           /* (only acpi_power_off waits; not run) */
}

static size_t ram_start = SIZE_MAX;     /* the map's RAM half, or none */

void *vmm_map_physical(phys_addr_t pa, size_t size, unsigned flags)
{
    (void)flags;
    if (size == 0 || pa >= memory_size || size > memory_size - pa)
        return NULL;
    if (pa + size > ram_start) {
        fprintf(stderr, "fuzz_acpi: %zu bytes mapped at %#llx, in the kernel's RAM\n", size,
                (unsigned long long)pa);
        abort();
    }
    for (size_t i = 0; i < sizeof mappings / sizeof mappings[0]; i++) {
        if (mappings[i].at != NULL)
            continue;
        void *copy = malloc(size);
        if (copy == NULL)
            return NULL;
        memcpy(copy, memory + pa, size);
        mappings[i] = (struct mapping){ copy, size };
        return copy;
    }
    fprintf(stderr, "fuzz_acpi: more than 16 tables mapped at once\n");
    abort();
}

void vmm_unmap_physical(void *address, size_t size)
{
    for (size_t i = 0; i < sizeof mappings / sizeof mappings[0]; i++) {
        if (mappings[i].at != address)
            continue;
        if (mappings[i].size != size) {
            fprintf(stderr, "fuzz_acpi: unmapped %zu bytes of a %zu-byte mapping\n", size,
                    mappings[i].size);
            abort();
        }
        free(address);
        mappings[i] = (struct mapping){ NULL, 0 };
        return;
    }
    fprintf(stderr, "fuzz_acpi: unmapping %p, which is not mapped\n", address);
    abort();
}

/* The AML interpreter (src/drivers/acpi/): not built into this fuzzer,
 * which reads the tables only; acpi.c falls back to its own \_S5_. */
bool acpi_aml_s5(uint16_t *type_a, uint16_t *type_b)
{
    (void)type_a; (void)type_b;
    return false;
}

void acpi_aml_power_off(void)
{
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 4)
        return 0;
    uint32_t rsdp;
    memcpy(&rsdp, data, 4);
    memory = data + 4;
    memory_size = size - 4;
    memset(&info, 0, sizeof info);
    ram_start = SIZE_MAX;
    if (rsdp & 0x80000000u) {
        rsdp &= 0x7FFFFFFFu;
        /* The RSDP itself is the bootloader's word, not checked: keep it
         * out of the RAM half. */
        ram_start = memory_size / 2;
        if ((uint64_t)rsdp + 36 > ram_start)
            ram_start = (uint64_t)rsdp + 36 < memory_size ? rsdp + 36 : memory_size;
        info.memory_count = 2;
        info.memory[0] = (struct boot_memory_region){ 0, ram_start, BOOT_MEMORY_RESERVED };
        info.memory[1] = (struct boot_memory_region){ ram_start, memory_size - ram_start,
                                                      BOOT_MEMORY_USABLE };
    }
    info.acpi_rsdp_physical = rsdp;

    acpi_init();
    uint16_t port;
    bool wide;
    if (acpi_pm_timer(&port, &wide) && port == 0) {
        fprintf(stderr, "fuzz_acpi: a PM timer at port 0\n");
        abort();
    }
    uint32_t length = 0;
    const void *dmar = acpi_table_map("DMAR", &length);
    if (dmar != NULL) {
        if (length < 36 || memcmp(dmar, "DMAR", 4) != 0) {
            fprintf(stderr, "fuzz_acpi: acpi_table_map returned a wrong table\n");
            abort();
        }
        acpi_table_unmap(dmar, length);
    }
    (void)acpi_can_power_off();

    for (size_t i = 0; i < sizeof mappings / sizeof mappings[0]; i++) {
        if (mappings[i].at != NULL) {
            fprintf(stderr, "fuzz_acpi: %zu bytes left mapped\n", mappings[i].size);
            abort();
        }
    }
    return 0;
}
