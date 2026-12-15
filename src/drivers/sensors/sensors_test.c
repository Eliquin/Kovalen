/*
 * sensors_test.c - the kernel half of the System Monitor.
 *
 *   - which registers would be read on the owner's laptop, in a virtual
 *     machine and on an AMD processor (cpu_sensors_plan is pure);
 *   - a register the processor refuses gives -EIO, not a crash;
 *   - a full read on the test machine (QEMU) works and says "not
 *     available" for everything QEMU does not have;
 *   - the SMBIOS parser on a laptop-like table, on damaged tables and on
 *     random damage; entry point checks;
 *   - the NVMe health page's arithmetic;
 *   - masking: serials and UUIDs only for root;
 *   - the inventory of the test machine (PCI, interrupts, kernel facts).
 */
#include "test/ktest.h"
#include "drivers/sensors/sensors.h"
#include "drivers/nvme.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/probe.h"
#include "proc/syscall_hwinfo.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "boot/build_info.h"

/* ----------------------------------------------------- register plans -- */

static const struct cpu_sensor_id legion = {
    .intel = true, .hypervisor = false, .family = 6, .model = 0xA5,  /* Comet Lake-H */
    .cpuid6_eax = (1u << 0) | (1u << 6), .cpuid6_ecx = 1u, .cpuid1_ecx = 1u << 7,
};

KTEST(sensors_plan_reads_everything_on_a_comet_lake_laptop)
{
    uint64_t p = cpu_sensors_plan(&legion);
    KCHECK(p & HWINFO_MSR_MICROCODE);
    KCHECK(p & HWINFO_MSR_THERM_STATUS);
    KCHECK(p & HWINFO_MSR_PKG_THERM);
    KCHECK(p & HWINFO_MSR_TEMP_TARGET);
    KCHECK(p & HWINFO_MSR_APERF_MPERF);
    KCHECK(p & HWINFO_MSR_PERF_STATUS);
    KCHECK(p & HWINFO_MSR_PLATFORM_INFO);
    KCHECK(p & HWINFO_MSR_TURBO_RATIOS);
    KCHECK(p & HWINFO_MSR_RAPL_UNIT);
    KCHECK(p & HWINFO_MSR_PKG_ENERGY);
    KCHECK(p & HWINFO_MSR_PKG_POWER_LIMIT);
    KCHECK(p & HWINFO_MSR_PERF_LIMITS);
    KCHECK(p & HWINFO_MSR_PSYS_ENERGY);           /* the power kit's two */
    KCHECK(p & HWINFO_MSR_PKG_CST_CONFIG);
}

KTEST(sensors_plan_follows_cpuid_not_the_model_alone)
{
    struct cpu_sensor_id id = legion;
    id.cpuid6_eax = 0;                  /* no digital thermal sensor */
    uint64_t p = cpu_sensors_plan(&id);
    KCHECK(!(p & HWINFO_MSR_THERM_STATUS));
    KCHECK(!(p & HWINFO_MSR_PKG_THERM));
    KCHECK(!(p & HWINFO_MSR_TEMP_TARGET));
    id = legion;
    id.cpuid6_ecx = 0;
    id.cpuid1_ecx = 0;
    p = cpu_sensors_plan(&id);
    KCHECK(!(p & HWINFO_MSR_APERF_MPERF));
    KCHECK(!(p & HWINFO_MSR_PERF_STATUS));
}

KTEST(sensors_plan_skips_model_registers_in_a_virtual_machine)
{
    struct cpu_sensor_id id = legion;
    id.hypervisor = true;
    uint64_t p = cpu_sensors_plan(&id);
    KCHECK(p & HWINFO_MSR_THERM_STATUS);          /* CPUID says so: tried */
    KCHECK(!(p & HWINFO_MSR_PLATFORM_INFO));
    KCHECK(!(p & HWINFO_MSR_TEMP_TARGET));
    KCHECK(!(p & HWINFO_MSR_RAPL_UNIT));
    KCHECK(!(p & HWINFO_MSR_PKG_ENERGY));
    KCHECK(!(p & HWINFO_MSR_PERF_LIMITS));
    KCHECK(!(p & HWINFO_MSR_PSYS_ENERGY));
    KCHECK(!(p & HWINFO_MSR_PKG_CST_CONFIG));
}

KTEST(sensors_plan_reads_nothing_on_amd_or_unknown_models)
{
    struct cpu_sensor_id id = legion;
    id.intel = false;
    KCHECK_EQ(cpu_sensors_plan(&id), 0);
    id = legion;
    id.model = 0x01;                    /* not in the list */
    uint64_t p = cpu_sensors_plan(&id);
    KCHECK(!(p & HWINFO_MSR_PLATFORM_INFO));
    KCHECK(!(p & HWINFO_MSR_RAPL_UNIT));
    id = legion;
    id.family = 15;
    KCHECK(!(cpu_sensors_plan(&id) & HWINFO_MSR_RAPL_UNIT));
    id = legion;
    id.model = 0x8E;                    /* Kaby Lake: Skylake or newer */
    KCHECK(cpu_sensors_plan(&id) & HWINFO_MSR_PERF_LIMITS);
    id.model = 0x3C;                    /* Haswell: no perf limit reasons */
    KCHECK(!(cpu_sensors_plan(&id) & HWINFO_MSR_PERF_LIMITS));
    KCHECK(!(cpu_sensors_plan(&id) & HWINFO_MSR_PSYS_ENERGY));     /* Skylake on */
    KCHECK(cpu_sensors_plan(&id) & HWINFO_MSR_PKG_CST_CONFIG);     /* every listed model */
}

/* The labels inside msr_safe.asm. */
extern const char msr_read_safe_access[], msr_read_safe_fault[];

KTEST(sensors_refused_msr_gives_an_error_not_a_crash)
{
    /* The exception table covers the rdmsr and leads to the error path,
     * which answers -EIO. */
    KCHECK_EQ(extable_find_fixup((uint64_t)msr_read_safe_access),
              (uint64_t)msr_read_safe_fault);
    int (*fault_path)(void) = (int (*)(void))(uintptr_t)msr_read_safe_fault;
    KCHECK_EQ(fault_path(), -EIO);
    /* A register no processor implements: real processors and KVM raise
     * a #GP, which is caught; QEMU's software CPU answers 0 for registers
     * it does not know. Either way: no crash. */
    uint64_t v = 0x1234;
    int rc = msr_read_safe(0xDEADBEEFu, &v);
    KCHECK(rc == -EIO || (rc == 0 && v == 0));
    if (!lapic_x2apic_mode()) {
        rc = msr_read_safe(0x802, &v);  /* x2APIC id in xAPIC mode: #GP on hardware */
        KCHECK(rc == -EIO || rc == 0);
    }
    /* An architectural register every 64-bit processor (and QEMU) has:
     * the local APIC's base (0x1B), never 0 (its address is in it). */
    KCHECK_EQ(msr_read_safe(0x1B, &v), 0);
    KCHECK(v != 0);
}

KTEST(sensors_cpu_read_on_the_test_machine)
{
    struct hwinfo_cpu *cpu = kzalloc(sizeof *cpu);
    KCHECK(cpu != NULL);
    cpu_sensors_read(cpu);
    KCHECK(cpu->vendor[0] != '\0');
    KCHECK(cpu->cpus >= 1);
    KCHECK_EQ(cpu->core_count, cpu->cpus);
    KCHECK(cpu->answered >= 1);
    KCHECK((cpu->msr_valid & ~cpu->msr_tried) == 0);
    KCHECK(cpu->cores[0].valid & HWINFO_CORE_ANSWERED);
    if (cpu->hypervisor[0] != '\0') {
        /* QEMU: the model-specific registers are not even tried. */
        KCHECK(!(cpu->msr_tried & HWINFO_MSR_RAPL_UNIT));
        KCHECK(!(cpu->msr_tried & HWINFO_MSR_TEMP_TARGET));
    }
    /* A second read sees the counters move forward. */
    uint64_t tsc0 = cpu->cores[0].tsc;
    cpu_sensors_read(cpu);
    KCHECK(cpu->cores[0].tsc > tsc0);
    kfree(cpu);
}

/* ------------------------------------------------------------ SMBIOS -- */

struct table {
    uint8_t bytes[2048];
    size_t  length;
};

static void put(struct table *t, const void *data, size_t n)
{
    memcpy(t->bytes + t->length, data, n);
    t->length += n;
}

/* One structure: its formatted part (type, length, handle, fields), then
 * its strings, each ended by NUL, the set by another NUL. */
static void structure(struct table *t, uint8_t type, const uint8_t *fields, uint8_t fields_length,
                      const char *const *strings, size_t count)
{
    uint8_t header[4] = { type, (uint8_t)(4 + fields_length), (uint8_t)t->length, 0 };
    put(t, header, 4);
    put(t, fields, fields_length);
    for (size_t i = 0; i < count; i++)
        put(t, strings[i], strlen(strings[i]) + 1);
    if (count == 0)
        put(t, "", 1);
    put(t, "", 1);
}

static void laptop_table(struct table *t)
{
    memset(t, 0, sizeof *t);
    uint8_t bios[0x18 - 4] = { 1, 2, 0, 0xF0, 3, 0xFF };   /* vendor, version, ..., date, ROM */
    bios[0x14 - 4] = 1; bios[0x15 - 4] = 47; bios[0x16 - 4] = 1; bios[0x17 - 4] = 40;
    const char *bios_s[] = { "LENOVO", "FSCN30WW", "03/15/2021" };
    bios[0x09 - 4] = 0xFF;              /* extended ROM size follows... */
    structure(t, 0, bios, sizeof bios, bios_s, 3);
    /* (the extended size field is past this short structure: unknown) */

    uint8_t system[0x1B - 4] = { 1, 2, 3, 4 };
    for (int i = 0; i < 16; i++)
        system[0x08 - 4 + i] = (uint8_t)(0xA0 + i);
    system[0x19 - 4] = 5; system[0x1A - 4] = 6;
    const char *system_s[] = { "LENOVO", "82JW", "Legion 5 15IMH6", "PF2ABCDE",
                               "LENOVO_MT_82JW", "Legion 5 15IMH6" };
    structure(t, 1, system, sizeof system, system_s, 6);

    uint8_t board[0x08 - 4] = { 1, 2, 3, 4 };
    const char *board_s[] = { "LENOVO", "LNVNB161216", "SDK0R32862 WIN", "BOARDSERIAL" };
    structure(t, 2, board, sizeof board, board_s, 4);

    uint8_t chassis[0x09 - 4] = { 1, 0x0A, 0, 2 };          /* notebook */
    const char *chassis_s[] = { "LENOVO", "CHASSISSERIAL" };
    structure(t, 3, chassis, sizeof chassis, chassis_s, 2);

    uint8_t cpu[0x28 - 4] = { 0 };
    cpu[0x04 - 4] = 1;                  /* socket */
    cpu[0x07 - 4] = 2;                  /* manufacturer */
    cpu[0x10 - 4] = 3;                  /* version */
    cpu[0x12 - 4] = 100;                /* external 100 MHz */
    cpu[0x14 - 4] = 0xB0; cpu[0x15 - 4] = 0x13;   /* max 5040 MHz */
    cpu[0x16 - 4] = 0x28; cpu[0x17 - 4] = 0x0A;   /* current 2600 MHz */
    cpu[0x23 - 4] = 6; cpu[0x24 - 4] = 6; cpu[0x25 - 4] = 12;
    const char *cpu_s[] = { "U3E1", "Intel(R) Corporation",
                            "Intel(R) Core(TM) i7-10750H CPU @ 2.60GHz" };
    structure(t, 4, cpu, sizeof cpu, cpu_s, 3);

    for (int slot = 0; slot < 2; slot++) {
        uint8_t mem[0x28 - 4] = { 0 };
        mem[0x08 - 4] = 64; mem[0x0A - 4] = 64;     /* widths */
        mem[0x0C - 4] = 0x00; mem[0x0D - 4] = 0x40; /* 16384 MB */
        mem[0x0E - 4] = 0x0D;                       /* SODIMM */
        mem[0x10 - 4] = 1; mem[0x11 - 4] = 2;       /* locator, bank */
        mem[0x12 - 4] = 0x1A;                       /* DDR4 */
        mem[0x15 - 4] = 0x80; mem[0x16 - 4] = 0x0C; /* 3200 MT/s */
        mem[0x17 - 4] = 3; mem[0x18 - 4] = 4; mem[0x1A - 4] = 5;  /* manuf., serial, part */
        mem[0x20 - 4] = 0x80; mem[0x21 - 4] = 0x0C;
        mem[0x26 - 4] = 0xB0; mem[0x27 - 4] = 0x04; /* configured 1200 mV */
        const char *mem_s[] = { slot ? "DIMM 1" : "DIMM 0", "BANK 0", "Samsung",
                                "MEMSERIAL", "M471A2K43DB1-CWE" };
        structure(t, 17, mem, sizeof mem, mem_s, 5);
    }

    uint8_t battery[0x1A - 4] = { 0 };
    battery[0x04 - 4] = 1; battery[0x05 - 4] = 2; battery[0x08 - 4] = 3;
    battery[0x09 - 4] = 0x06;                       /* lithium-ion */
    battery[0x0A - 4] = 0x58; battery[0x0B - 4] = 0x1B;   /* 7000 x 10 */
    battery[0x0C - 4] = 0x4C; battery[0x0D - 4] = 0x3B;   /* 15180 mV */
    battery[0x15 - 4] = 10;
    const char *battery_s[] = { "Front", "SMP", "L20M4PC1" };
    structure(t, 22, battery, sizeof battery, battery_s, 3);

    structure(t, 127, NULL, 0, NULL, 0);
}

KTEST(smbios_reads_a_laptop_like_table)
{
    static struct table t;
    laptop_table(&t);
    struct hwinfo_smbios *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    smbios_parse_table(t.bytes, t.length, 0, s);
    KCHECK(s->flags & HWINFO_SMBIOS_PRESENT);
    KCHECK(!(s->flags & HWINFO_SMBIOS_DAMAGED));
    KCHECK_EQ(s->structures, 9);
    KCHECK_STR_EQ(s->bios_vendor, "LENOVO");
    KCHECK_STR_EQ(s->bios_version, "FSCN30WW");
    KCHECK_STR_EQ(s->bios_date, "03/15/2021");
    KCHECK_EQ(s->bios_major, 1);
    KCHECK_EQ(s->bios_minor, 47);
    KCHECK_EQ(s->ec_minor, 40);
    KCHECK_STR_EQ(s->system_product, "82JW");
    KCHECK_STR_EQ(s->system_version, "Legion 5 15IMH6");
    KCHECK_STR_EQ(s->system_serial, "PF2ABCDE");
    KCHECK_STR_EQ(s->system_family, "Legion 5 15IMH6");
    KCHECK_EQ(s->system_uuid[0], 0xA0);
    KCHECK_STR_EQ(s->board_product, "LNVNB161216");
    KCHECK_STR_EQ(s->board_serial, "BOARDSERIAL");
    KCHECK_EQ(s->chassis_type, 0x0A);
    KCHECK_STR_EQ(s->cpu_version, "Intel(R) Core(TM) i7-10750H CPU @ 2.60GHz");
    KCHECK_EQ(s->cpu_max_mhz, 5040);
    KCHECK_EQ(s->cpu_current_mhz, 2600);
    KCHECK_EQ(s->cpu_threads, 12);
    KCHECK_EQ(s->memory_count, 2);
    KCHECK_EQ(s->memory_slots, 2);
    KCHECK_STR_EQ(s->memory[1].locator, "DIMM 1");
    KCHECK_EQ(s->memory[0].size_mb, 16384);
    KCHECK_EQ(s->memory[0].memory_type, 0x1A);
    KCHECK_EQ(s->memory[0].speed_mts, 3200);
    KCHECK_EQ(s->memory[0].configured_mv, 1200);
    KCHECK_STR_EQ(s->memory[0].part_number, "M471A2K43DB1-CWE");
    KCHECK_STR_EQ(s->memory[0].serial, "MEMSERIAL");
    KCHECK(s->flags & HWINFO_SMBIOS_BATTERY);
    KCHECK_STR_EQ(s->battery_chemistry, "Lithium-ion");
    KCHECK_EQ(s->battery_design_mwh, 70000);
    KCHECK_EQ(s->battery_design_mv, 15180);

    smbios_mask(s);
    KCHECK(s->h.flags & HWINFO_FLAG_MASKED);
    KCHECK_STR_EQ(s->system_serial, "");
    KCHECK_STR_EQ(s->board_serial, "");
    KCHECK_STR_EQ(s->chassis_serial, "");
    KCHECK_STR_EQ(s->memory[0].serial, "");
    KCHECK_EQ(s->system_uuid[0], 0);
    KCHECK_STR_EQ(s->system_product, "82JW");          /* names stay */
    kfree(s);
}

/* SMBIOS 3.1's extended ROM size in GB (G6): 16383 GB is more KiB than
 * 32 bits hold - saturated, not wrapped; and a memory range that wraps is
 * never "firmware memory". */
KTEST(smbios_big_rom_size_and_wrapping_ranges)
{
    static struct table t;
    memset(&t, 0, sizeof t);
    uint8_t bios[0x1A - 4] = { 1, 2, 0, 0xF0, 3, 0xFF };
    bios[0x18 - 4] = 0xFF;
    bios[0x19 - 4] = 0x7F;              /* 0x7FFF: unit 1 (GB), 16383 of them */
    const char *bios_s[] = { "V", "1", "D" };
    structure(&t, 0, bios, sizeof bios, bios_s, 3);
    structure(&t, 127, NULL, 0, NULL, 0);
    struct hwinfo_smbios *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    if (s == NULL)
        return;
    smbios_parse_table(t.bytes, t.length, 0, s);
    KCHECK_EQ(s->bios_rom_kb, UINT32_MAX);
    /* 3 GB: 3 x 1024 x 1024 KiB, exactly. */
    memset(&t, 0, sizeof t);
    bios[0x18 - 4] = 0x03;
    bios[0x19 - 4] = 0x40;
    structure(&t, 0, bios, sizeof bios, bios_s, 3);
    structure(&t, 127, NULL, 0, NULL, 0);
    smbios_parse_table(t.bytes, t.length, 0, s);
    KCHECK_EQ(s->bios_rom_kb, 3u * 1024 * 1024);
    kfree(s);
    KCHECK(!smbios_firmware_memory(UINT64_MAX - 15, 32));
    KCHECK(!smbios_firmware_memory(0x1000, 0));
}

KTEST(smbios_refuses_damaged_tables)
{
    static struct table t;
    struct hwinfo_smbios *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);

    /* A structure claiming to be longer than the table: nothing read. */
    laptop_table(&t);
    t.bytes[1] = 0xF0;
    smbios_parse_table(t.bytes, 0x40, 0, s);
    KCHECK(s->flags & HWINFO_SMBIOS_DAMAGED);
    KCHECK(!(s->flags & HWINFO_SMBIOS_PRESENT));

    /* A length below the header's own 4 bytes. */
    laptop_table(&t);
    t.bytes[1] = 2;
    smbios_parse_table(t.bytes, t.length, 0, s);
    KCHECK(s->flags & HWINFO_SMBIOS_DAMAGED);

    /* Strings that never end: the walk stops, nothing read past the end. */
    laptop_table(&t);
    size_t cut = 30;                    /* inside the first string set */
    smbios_parse_table(t.bytes, cut, 0, s);
    KCHECK(s->flags & HWINFO_SMBIOS_DAMAGED);
    KCHECK_STR_EQ(s->bios_vendor, "");

    /* Damage later in the table keeps what came before. */
    laptop_table(&t);
    smbios_parse_table(t.bytes, t.length - 8, 0, s);
    KCHECK(s->flags & HWINFO_SMBIOS_DAMAGED);
    KCHECK_STR_EQ(s->bios_vendor, "LENOVO");
    KCHECK_STR_EQ(s->system_product, "82JW");

    /* The count from the 32-bit entry point is a limit. */
    laptop_table(&t);
    smbios_parse_table(t.bytes, t.length, 2, s);
    KCHECK_EQ(s->structures, 2);
    KCHECK_STR_EQ(s->board_product, "");

    /* A string number past the set, unprintable bytes, spaces. */
    memset(&t, 0, sizeof t);
    uint8_t board[4] = { 9, 2, 1, 0 };
    const char *board_s[] = { "  Padded  ", "Bad\x01\xFF" };
    structure(&t, 2, board, sizeof board, board_s, 2);
    smbios_parse_table(t.bytes, t.length, 0, s);
    KCHECK_STR_EQ(s->board_manufacturer, "");
    KCHECK_STR_EQ(s->board_product, "Bad??");
    KCHECK_STR_EQ(s->board_version, "Padded");

    /* Empty and tiny tables. */
    smbios_parse_table(t.bytes, 0, 0, s);
    KCHECK(!(s->flags & HWINFO_SMBIOS_PRESENT));
    smbios_parse_table(t.bytes, 3, 0, s);
    KCHECK(!(s->flags & HWINFO_SMBIOS_PRESENT));
    kfree(s);
}

KTEST(smbios_survives_random_damage)
{
    static struct table t, damaged;
    laptop_table(&t);
    struct hwinfo_smbios *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    uint32_t seed = 12345;
    for (int round = 0; round < 3000; round++) {
        damaged = t;
        int changes = 1 + round % 8;
        for (int i = 0; i < changes; i++) {
            seed = seed * 1103515245u + 12345u;
            damaged.bytes[(seed >> 8) % t.length] = (uint8_t)(seed >> 24);
        }
        seed = seed * 1103515245u + 12345u;
        size_t length = (seed >> 8) % (t.length + 1);
        smbios_parse_table(damaged.bytes, length, 0, s);
        /* Every string stays terminated inside its field. */
        KCHECK(memchr(s->bios_vendor, 0, sizeof s->bios_vendor) != NULL);
        KCHECK(memchr(s->system_product, 0, sizeof s->system_product) != NULL);
        KCHECK(s->memory_count <= HWINFO_MEMORY_MAX);
    }
    kfree(s);
}

static void checksum(uint8_t *p, size_t n, size_t at)
{
    uint8_t sum = 0;
    p[at] = 0;
    for (size_t i = 0; i < n; i++)
        sum = (uint8_t)(sum + p[i]);
    p[at] = (uint8_t)-sum;
}

KTEST(smbios_entry_points_are_checked)
{
    uint8_t e[32];
    struct smbios_entry entry;
    memset(e, 0, sizeof e);
    memcpy(e, "_SM3_", 5);
    e[6] = 24; e[7] = 3; e[8] = 2;
    uint32_t length = 0x1234;
    uint64_t address = 0x7A000000;
    memcpy(e + 12, &length, 4);
    memcpy(e + 16, &address, 8);
    checksum(e, 24, 5);
    KCHECK(smbios_parse_entry(e, sizeof e, &entry));
    KCHECK(entry.is_64bit);
    KCHECK_EQ(entry.major, 3);
    KCHECK_EQ(entry.table_length, 0x1234);
    KCHECK_EQ(entry.table_address, 0x7A000000);
    e[10] ^= 1;                         /* checksum wrong */
    KCHECK(!smbios_parse_entry(e, sizeof e, &entry));
    e[10] ^= 1;
    e[6] = 200;                         /* longer than what we have */
    checksum(e, 24, 5);
    KCHECK(!smbios_parse_entry(e, sizeof e, &entry));
    KCHECK(!smbios_parse_entry(e, 10, &entry));

    memset(e, 0, sizeof e);
    memcpy(e, "_SM_", 4);
    e[5] = 31; e[6] = 2; e[7] = 8;
    memcpy(e + 16, "_DMI_", 5);
    uint16_t length16 = 0x400, count = 30;
    uint32_t address32 = 0xF0000;
    memcpy(e + 22, &length16, 2);
    memcpy(e + 24, &address32, 4);
    memcpy(e + 28, &count, 2);
    checksum(e + 16, 15, 5);
    checksum(e, 31, 4);
    KCHECK(smbios_parse_entry(e, sizeof e, &entry));
    KCHECK(!entry.is_64bit);
    KCHECK_EQ(entry.structures, 30);
    KCHECK_EQ(entry.table_address, 0xF0000);
    e[17] = 'X';                        /* "_DMI_" damaged */
    checksum(e, 31, 4);
    KCHECK(!smbios_parse_entry(e, sizeof e, &entry));
    memcpy(e, "NOPE", 4);
    KCHECK(!smbios_parse_entry(e, sizeof e, &entry));
}

/* -------------------------------------------------------------- NVMe -- */

KTEST(nvme_health_page_is_read_right)
{
    static uint8_t page[512];
    memset(page, 0, sizeof page);
    page[0] = 0x04;                     /* reliability degraded */
    page[1] = 0x3E; page[2] = 0x01;     /* 318 K */
    page[3] = 100; page[4] = 10; page[5] = 3;
    page[32] = 0x10; page[33] = 0x27;   /* 10000 units read */
    for (int i = 160; i < 176; i++)
        page[i] = 0xFF;                 /* 128-bit huge: saturates */
    page[128] = 0xE8; page[129] = 0x03; /* 1000 hours */
    page[192] = 7;
    page[200] = 0x40; page[201] = 0x01; /* sensor 1: 320 K */
    struct hwinfo_nvme n;
    memset(&n, 0, sizeof n);
    nvme_parse_smart(page, &n);
    KCHECK_EQ(n.critical_warning, 0x04);
    KCHECK_EQ(n.composite_temp_k, 318);
    KCHECK_EQ(n.available_spare, 100);
    KCHECK_EQ(n.spare_threshold, 10);
    KCHECK_EQ(n.percentage_used, 3);
    KCHECK_EQ(n.data_units_read, 10000);
    KCHECK_EQ(n.media_errors, UINT64_MAX);
    KCHECK_EQ(n.power_on_hours, 1000);
    KCHECK_EQ(n.warning_temp_minutes, 7);
    KCHECK_EQ(n.temp_sensor_k[0], 320);
    KCHECK_EQ(n.temp_sensor_k[1], 0);
}

/* ------------------------------------------------ answers and masking -- */

KTEST(hwinfo_masks_serials_for_everyone_but_root)
{
    struct hwinfo_smbios *s = kzalloc(sizeof *s);
    KCHECK(s != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_SMBIOS, 0, false, s), 0);
    KCHECK(s->h.flags & HWINFO_FLAG_MASKED);
    KCHECK_EQ(s->h.size, sizeof *s);
    KCHECK_EQ(s->h.version, 1);
    KCHECK_STR_EQ(s->system_serial, "");
    for (int i = 0; i < 16; i++)
        KCHECK_EQ(s->system_uuid[i], 0);
    /* Present or not, it says which. */
    KCHECK(((s->flags & HWINFO_SMBIOS_PRESENT) != 0) == (s->problem[0] == '\0'));
    KCHECK_EQ(hwinfo_fill(HWINFO_SMBIOS, 0, true, s), 0);
    KCHECK(!(s->h.flags & HWINFO_FLAG_MASKED));
    kfree(s);

    struct hwinfo_nvme n;
    for (uint32_t i = 0; i < 8; i++) {
        int rc = hwinfo_fill(HWINFO_NVME, i, false, &n);
        if (rc == -ENODEV)
            break;
        KCHECK_EQ(rc, 0);
        KCHECK(n.h.flags & HWINFO_FLAG_MASKED);
        KCHECK_STR_EQ(n.serial, "");
    }
    KCHECK_EQ(hwinfo_fill(HWINFO_NVME, 1000, true, &n), -ENODEV);
    KCHECK_EQ(hwinfo_fill(HWINFO_LOG, 0, true, &n), -EINVAL);
    KCHECK_EQ(hwinfo_fill(99, 0, true, &n), -EINVAL);
}

KTEST(hwinfo_inventory_of_the_test_machine)
{
    struct hwinfo_pci *pci = kzalloc(sizeof *pci);
    KCHECK(pci != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_PCI, 0, false, pci), 0);
    KCHECK(pci->count > 0);
    bool ahci = false;
    for (uint32_t i = 0; i < pci->count; i++) {
        const struct hwinfo_pci_device *d = &pci->devices[i];
        KCHECK(d->vendor != 0xFFFF);
        if (d->class_code == 0x01 && d->subclass == 0x06 && d->driver[0] != '\0') {
            KCHECK_STR_EQ(d->driver, "ahci");
            KCHECK(d->enabled_by[0] != '\0');
            ahci = true;
        }
    }
    KCHECK(ahci);                       /* make test boots with AHCI disks */
    kfree(pci);

    struct hwinfo_interrupts *irq = kzalloc(sizeof *irq);
    KCHECK(irq != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, false, irq), 0);
    KCHECK(irq->cpu_count >= 1);
    /* The clock ticks: on the local APIC timer, or before it the PIT. */
    KCHECK(irq->cpus[0].timer_ticks > 0 || irq->irq[0] > 0);
    kfree(irq);

    struct hwinfo_system *sys = kzalloc(sizeof *sys);
    KCHECK(sys != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_SYSTEM, 0, false, sys), 0);
    KCHECK(memcmp(sys->kernel_name, "Helium-", 7) == 0);
    KCHECK(sys->build_date[0] != '\0');
    KCHECK(sys->tsc_count >= 1);
    KCHECK(sys->memory_reported > 0);
    /* Version 2: the boot's checks (boot/verified_boot.h). The test ISO
     * lists every file's hash; plain QEMU starts by BIOS or by UEFI. */
    KCHECK_EQ(sys->h.version, 5u);
    KCHECK_EQ(sys->boot_hashes, HWINFO_BOOT_HASH_OK);
    KCHECK(sys->boot_files_checked > 0 && sys->boot_kernel_checked == 1);
    KCHECK_EQ(sys->boot_files_mismatched, 0u);
    /* The boot policy (its fields were reserved in version 2): the test
     * ISO's kernel is a development build, and every file matched. */
    KCHECK_EQ(sys->boot_policy, HWINFO_BOOT_POLICY_DEVELOPMENT);
    KCHECK_EQ(sys->boot_policy_built, HWINFO_BOOT_POLICY_DEVELOPMENT);
    KCHECK_EQ(sys->boot_policy_verdict, HWINFO_BOOT_VERDICT_MET);
    KCHECK_EQ(sys->boot_would_rescue, 0u);
    KCHECK_EQ(sys->boot_files_missing + sys->boot_critical_problems + sys->boot_files_left_out, 0u);
    if (sys->firmware == HWINFO_FIRMWARE_BIOS)
        KCHECK_EQ(sys->secure_boot, HWINFO_SECURE_BOOT_NOT_UEFI);
    KCHECK(sys->secure_boot <= HWINFO_SECURE_BOOT_SETUP_MODE);
    /* An older program asking with the version 1 size gets version 1. */
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V1_SIZE), 1u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V2_SIZE), 2u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V3_SIZE), 3u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V4_SIZE), 4u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, sizeof *sys), 5u);
    /* Version 5: the commit, as the build stamped it. */
    KCHECK_EQ(strcmp(sys->build_commit, kovalen_build_commit), 0);
    /* Version 3: the boot options, as the boot loader passed them. */
    KCHECK(strncmp(sys->boot_options, "selftest", 8) == 0);
    /* Version 4: the tests run after "Boot complete". */
    KCHECK(sys->boot_step_ms[HWINFO_BOOT_STEP_KERNEL_READY] > 0);
    kfree(sys);

    struct hwinfo_acpi *acpi = kzalloc(sizeof *acpi);
    KCHECK(acpi != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_ACPI, 0, false, acpi), 0);
    KCHECK(acpi->count > 0);
    bool facp = false;
    for (uint32_t i = 0; i < acpi->count; i++)
        if (memcmp(acpi->tables[i].signature, "FACP", 4) == 0)
            facp = true;
    KCHECK(facp);
    kfree(acpi);

    struct hwinfo_usb *usb = kzalloc(sizeof *usb);
    KCHECK(usb != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_USB, 0, false, usb), 0);
    KCHECK(usb->count <= HWINFO_USB_MAX);
    kfree(usb);
}
