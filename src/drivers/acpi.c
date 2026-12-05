/*
 * acpi.c - finding the power-off registers in the ACPI tables. See acpi.h.
 *
 * Every table starts with the same 36-byte header (signature, length,
 * checksum...). All the bytes of a table add up to 0 (mod 256): we check
 * that before believing anything in it. Tables are in physical memory that
 * isn't ours, so each is mapped (read-only) just while we read it.
 */
#include "drivers/acpi.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"

#define MAX_TABLE_SIZE  (4u << 20)      /* refuse absurd lengths (a DSDT is ~10-200 KiB) */
#define SLP_EN          (1u << 13)
#define SCI_EN          (1u << 0)

struct acpi_header {
    char     signature[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

struct acpi_rsdp {
    char     signature[8];              /* "RSD PTR "                        */
    uint8_t  checksum;                  /* over the first 20 bytes           */
    char     oem_id[6];
    uint8_t  revision;                  /* 0: ACPI 1.0 (RSDT); 2+: XSDT too  */
    uint32_t rsdt_address;
    uint32_t length;                    /* revision 2+                       */
    uint64_t xsdt_address;
    uint8_t  extended_checksum;
    uint8_t  reserved[3];
} __attribute__((packed));

/* What we need from the FADT, decoded at boot. */
static struct {
    bool     ready;
    uint16_t pm1a_control;
    uint16_t pm1b_control;              /* 0 = none */
    uint16_t sleep_type_a, sleep_type_b;
    uint32_t smi_command;               /* to switch the chipset into ACPI mode */
    uint8_t  acpi_enable;
    uint16_t reset_port;                /* FADT reset register (I/O), 0 = none */
    uint8_t  reset_value;
} power;

/* FADT layout we rely on (offsets in bytes). ACPI 1.0's FADT is 116 bytes
 * long; every field read without a further length check lies below that.
 * A shorter table is damaged (or not a FADT): reading it would mean reading
 * whatever memory follows it as power-control ports. */
#define FADT_MIN_LENGTH      116
#define FADT_FLAGS           112
#define FADT_RESET_REG       116        /* a 12-byte "generic address"     */
#define FADT_RESET_VALUE     128
#define FADT_FLAG_RESET_REG  (1u << 10) /* the reset register is valid     */

static bool checksum_ok(const void *data, size_t length)
{
    const uint8_t *bytes = data;
    uint8_t sum = 0;
    for (size_t i = 0; i < length; i++)
        sum = (uint8_t)(sum + bytes[i]);
    return sum == 0;
}

/* Map a whole table (header first, to learn its length). NULL if it is
 * missing, too big or fails its checksum. Unmap with unmap_table. */
static struct acpi_header *map_table(uint64_t physical)
{
    if (physical == 0)
        return NULL;
    struct acpi_header *h = vmm_map_physical(physical, sizeof *h, 0);
    if (h == NULL)
        return NULL;
    uint32_t length = h->length;
    vmm_unmap_physical(h, sizeof *h);
    if (length < sizeof *h || length > MAX_TABLE_SIZE)
        return NULL;
    h = vmm_map_physical(physical, length, 0);
    if (h != NULL && !checksum_ok(h, length)) {
        klog_warn("ACPI: table %.4s has a bad checksum", h->signature);
        vmm_unmap_physical(h, length);
        return NULL;
    }
    return h;
}

static void unmap_table(struct acpi_header *h)
{
    if (h != NULL)
        vmm_unmap_physical(h, h->length);
}

/* Find the table with `signature` through the RSDT/XSDT. Returns its
 * physical address, or 0. */
static uint64_t find_table(const struct acpi_rsdp *rsdp, const char *signature)
{
    bool extended = rsdp->revision >= 2 && rsdp->xsdt_address != 0;
    struct acpi_header *root = map_table(extended ? rsdp->xsdt_address : rsdp->rsdt_address);
    if (root == NULL)
        return 0;
    size_t entry_size = extended ? 8 : 4;
    size_t count = (root->length - sizeof *root) / entry_size;
    const uint8_t *entries = (const uint8_t *)(root + 1);
    uint64_t found = 0;
    for (size_t i = 0; i < count && found == 0; i++) {
        uint64_t address = 0;
        memcpy(&address, entries + i * entry_size, entry_size);
        struct acpi_header *h = vmm_map_physical(address, sizeof *h, 0);
        if (h == NULL)
            continue;
        if (memcmp(h->signature, signature, 4) == 0)
            found = address;
        vmm_unmap_physical(h, sizeof *h);
    }
    unmap_table(root);
    return found;
}

/*
 * The signatures of all tables in the root table, "FACP APIC HPET ...",
 * for the boot log. Always '\0'-terminated; cut short if out is full.
 */
static void list_tables(const struct acpi_rsdp *rsdp, char *out, size_t size)
{
    out[0] = '\0';
    bool extended = rsdp->revision >= 2 && rsdp->xsdt_address != 0;
    struct acpi_header *root = map_table(extended ? rsdp->xsdt_address : rsdp->rsdt_address);
    if (root == NULL)
        return;
    size_t entry_size = extended ? 8 : 4;
    size_t count = (root->length - sizeof *root) / entry_size;
    const uint8_t *entries = (const uint8_t *)(root + 1);
    size_t length = 0;
    for (size_t i = 0; i < count && length + 6 <= size; i++) {
        uint64_t address = 0;
        memcpy(&address, entries + i * entry_size, entry_size);
        struct acpi_header *h = vmm_map_physical(address, sizeof *h, 0);
        if (h == NULL)
            continue;
        if (length > 0)
            out[length++] = ' ';
        for (int c = 0; c < 4; c++) {
            char ch = h->signature[c];
            out[length++] = ch >= 0x20 && ch < 0x7F ? ch : '?';
        }
        out[length] = '\0';
        vmm_unmap_physical(h, sizeof *h);
    }
    unmap_table(root);
}

/* One AML integer as used in a package: 0x0A nn (byte), 0x0B nnnn (word),
 * 0x00 (Zero), 0x01 (One), or a small raw value. */
static bool aml_integer(const uint8_t **p, const uint8_t *end, uint16_t *out)
{
    if (*p >= end)
        return false;
    uint8_t op = *(*p)++;
    if (op == 0x0A) {
        if (*p >= end)
            return false;
        *out = *(*p)++;
    } else if (op == 0x0B) {
        if (*p + 1 >= end)
            return false;
        *out = (uint16_t)((*p)[0] | ((*p)[1] << 8));
        *p += 2;
    } else if (op == 0x00 || op == 0x01) {
        *out = op;
    } else if (op < 0x08) {
        *out = op;                      /* some firmware stores raw values */
    } else {
        return false;
    }
    return true;
}

/*
 * Find "\_S5_" in the DSDT and decode it:
 *   08 (NameOp)  [5C '\']  "_S5_"  12 (PackageOp)  PkgLength  NumElements
 *   SLP_TYPa  SLP_TYPb  ...
 */
static bool parse_s5(const struct acpi_header *dsdt, uint16_t *a, uint16_t *b)
{
    const uint8_t *start = (const uint8_t *)(dsdt + 1);
    const uint8_t *end = (const uint8_t *)dsdt + dsdt->length;
    for (const uint8_t *p = start; p + 4 < end; p++) {
        if (memcmp(p, "_S5_", 4) != 0)
            continue;
        /* Must be a name definition: NameOp just before (maybe with '\'). */
        bool named = (p > start && p[-1] == 0x08) ||
                     (p > start + 1 && p[-1] == '\\' && p[-2] == 0x08);
        const uint8_t *q = p + 4;
        if (!named || q >= end || *q != 0x12)
            continue;
        q++;
        if (q >= end)
            return false;
        q += ((*q >> 6) & 3) + 1;       /* PkgLength: 1-4 bytes */
        q++;                            /* NumElements */
        return aml_integer(&q, end, a) && aml_integer(&q, end, b);
    }
    return false;
}

/*
 * The ACPI power-management timer: a counter in the chipset that goes up
 * 3,579,545 times per second, read from an I/O port. Every ACPI PC has
 * one (the FADT says where), and it keeps counting when the old PIT and
 * the HPET are switched off - so it is how we measure the local APIC
 * timer on such machines (timer.c). Safe to call before acpi_init().
 */
bool acpi_pm_timer(uint16_t *port, bool *wide)
{
    uint64_t rsdp_physical = boot_info()->acpi_rsdp_physical;
    if (rsdp_physical == 0)
        return false;
    struct acpi_rsdp *rsdp = vmm_map_physical(rsdp_physical, sizeof *rsdp, 0);
    if (rsdp == NULL)
        return false;
    bool valid = memcmp(rsdp->signature, "RSD PTR ", 8) == 0 && checksum_ok(rsdp, 20) &&
                 (rsdp->revision < 2 || checksum_ok(rsdp, sizeof *rsdp));
    uint64_t fadt_physical = valid ? find_table(rsdp, "FACP") : 0;
    vmm_unmap_physical(rsdp, sizeof *rsdp);
    struct acpi_header *fadt = map_table(fadt_physical);
    if (fadt == NULL)
        return false;
    bool found = false;
    if (fadt->length >= FADT_MIN_LENGTH) {
        const uint8_t *f = (const uint8_t *)fadt;
        uint32_t block, flags;
        memcpy(&block, f + 76, 4);                  /* PM_TMR_BLK */
        memcpy(&flags, f + FADT_FLAGS, 4);
        /* ACPI 2.0+: the "extended" address, if the old one is empty
         * and the new one is in I/O space. */
        if (block == 0 && fadt->length >= 220 && f[208] == 1) {
            uint64_t x;
            memcpy(&x, f + 212, 8);
            block = x <= 0xFFFF ? (uint32_t)x : 0;
        }
        if (block != 0 && block <= 0xFFFF) {
            *port = (uint16_t)block;
            *wide = (flags & (1u << 8)) != 0;       /* TMR_VAL_EXT: 32 bits */
            found = true;
        }
    }
    unmap_table(fadt);
    return found;
}

/*
 * Any other table, for the drivers that need one (the IOMMU's DMAR): found
 * through the RSDT/XSDT, mapped read-only and checked like the others.
 */
const void *acpi_table_map(const char *signature, uint32_t *length)
{
    uint64_t rsdp_physical = boot_info()->acpi_rsdp_physical;
    if (rsdp_physical == 0)
        return NULL;
    struct acpi_rsdp *rsdp = vmm_map_physical(rsdp_physical, sizeof *rsdp, 0);
    if (rsdp == NULL)
        return NULL;
    bool valid = memcmp(rsdp->signature, "RSD PTR ", 8) == 0 && checksum_ok(rsdp, 20) &&
                 (rsdp->revision < 2 || checksum_ok(rsdp, sizeof *rsdp));
    uint64_t physical = valid ? find_table(rsdp, signature) : 0;
    vmm_unmap_physical(rsdp, sizeof *rsdp);
    struct acpi_header *h = map_table(physical);
    if (h != NULL)
        *length = h->length;
    return h;
}

void acpi_table_unmap(const void *table)
{
    unmap_table((struct acpi_header *)table);
}

void acpi_init(void)
{
    uint64_t rsdp_physical = boot_info()->acpi_rsdp_physical;
    if (rsdp_physical == 0) {
        klog_warn("ACPI: no tables found; power-off won't work");
        return;
    }
    struct acpi_rsdp *rsdp = vmm_map_physical(rsdp_physical, sizeof *rsdp, 0);
    if (rsdp == NULL)
        return;
    bool valid = memcmp(rsdp->signature, "RSD PTR ", 8) == 0 && checksum_ok(rsdp, 20) &&
                 (rsdp->revision < 2 || checksum_ok(rsdp, sizeof *rsdp));
    uint64_t fadt_physical = valid ? find_table(rsdp, "FACP") : 0;
    /* For the boot log: which ACPI version, who made the tables, which
     * tables there are. */
    char oem[7] = "";
    char tables[128] = "";
    uint8_t revision = rsdp->revision;
    if (valid) {
        for (int i = 0; i < 6; i++)
            oem[i] = rsdp->oem_id[i] >= 0x20 && rsdp->oem_id[i] < 0x7F ? rsdp->oem_id[i] : ' ';
        oem[6] = '\0';
        for (int i = 5; i >= 0 && oem[i] == ' '; i--)
            oem[i] = '\0';
        list_tables(rsdp, tables, sizeof tables);
    }
    vmm_unmap_physical(rsdp, sizeof *rsdp);
    if (!valid) {
        klog_warn("ACPI: the RSDP is damaged");
        return;
    }
    klog_ok("ACPI %s tables from \"%s\"", revision >= 2 ? "2.0+" : "1.0", oem);
    klog_detail("Tables: %s", tables[0] ? tables : "(none)");

    struct acpi_header *fadt = map_table(fadt_physical);
    if (fadt == NULL) {
        klog_warn("ACPI: no FADT; power-off won't work");
        return;
    }
    if (fadt->length < FADT_MIN_LENGTH) {
        klog_warn("ACPI: the FADT is too short (%u bytes); power-off won't work",
                  fadt->length);
        unmap_table(fadt);
        return;
    }
    const uint8_t *f = (const uint8_t *)fadt;
    uint32_t dsdt32, pm1a, pm1b, smi, flags;
    uint64_t dsdt64 = 0;
    memcpy(&dsdt32, f + 40, 4);
    memcpy(&smi, f + 48, 4);
    memcpy(&pm1a, f + 64, 4);
    memcpy(&pm1b, f + 68, 4);
    if (fadt->length >= 148)
        memcpy(&dsdt64, f + 140, 8);
    /* ACPI 2.0+ may give the PM1 control blocks only as "extended" (GAS)
     * addresses; use those if the old fields are empty and they are I/O. */
    if (pm1a == 0 && fadt->length >= 184 && f[172] == 1)
        memcpy(&pm1a, f + 176, 4);
    if (pm1b == 0 && fadt->length >= 196 && f[184] == 1)
        memcpy(&pm1b, f + 188, 4);
    power.smi_command = smi;
    power.acpi_enable = f[52];
    /* The reset register: ACPI 2.0+ (long enough to hold it), flagged as
     * supported, and in I/O space (address space id 1) - the only kind we
     * drive (it is what every PC chipset and VMware report: port 0xCF9). */
    memcpy(&flags, f + FADT_FLAGS, 4);
    if (fadt->length >= FADT_RESET_VALUE + 1 && (flags & FADT_FLAG_RESET_REG) &&
        f[FADT_RESET_REG] == 1) {
        uint64_t port;
        memcpy(&port, f + FADT_RESET_REG + 4, 8);
        if (port != 0 && port <= 0xFFFF) {
            power.reset_port = (uint16_t)port;
            power.reset_value = f[FADT_RESET_VALUE];
        }
    }
    unmap_table(fadt);

    struct acpi_header *dsdt = map_table(dsdt64 ? dsdt64 : dsdt32);
    uint16_t a = 0, b = 0;
    bool s5 = dsdt != NULL && parse_s5(dsdt, &a, &b);
    unmap_table(dsdt);
    if (!s5 || pm1a == 0 || pm1a > 0xFFFF || pm1b > 0xFFFF) {
        klog_warn("ACPI: no usable power-off (S5) information");
        return;
    }
    power.pm1a_control = (uint16_t)pm1a;
    power.pm1b_control = (uint16_t)pm1b;
    power.sleep_type_a = a & 7;
    power.sleep_type_b = b & 7;
    power.ready = true;
    klog_detail("Power-off ready: PM1a control port 0x%x, sleep type %u",
                power.pm1a_control, power.sleep_type_a);
}

void acpi_reset(void)
{
    if (power.reset_port == 0)
        return;
    outb(power.reset_port, power.reset_value);
    /* The reset takes effect within microseconds; give it a moment. */
    for (volatile uint32_t i = 0; i < 10000000u; i++)
        ;
}

bool acpi_can_power_off(void)
{
    return power.ready;
}

void acpi_power_off(void)
{
    if (!power.ready)
        return;
    /* Some chipsets start in "legacy" mode: ask the firmware to switch to
     * ACPI mode first, and wait (up to 3 s) until it has. */
    if (!(inw(power.pm1a_control) & SCI_EN) && power.smi_command != 0 &&
        power.smi_command <= 0xFFFF && power.acpi_enable != 0) {
        outb((uint16_t)power.smi_command, power.acpi_enable);
        uint64_t deadline = timer_uptime_ms() + 3000;
        while (!(inw(power.pm1a_control) & SCI_EN) && timer_uptime_ms() < deadline)
            cpu_relax();
    }
    interrupts_disable();
    outw(power.pm1a_control, (uint16_t)((power.sleep_type_a << 10) | SLP_EN));
    if (power.pm1b_control != 0)
        outw(power.pm1b_control, (uint16_t)((power.sleep_type_b << 10) | SLP_EN));
    /* The power should be gone within microseconds. Give it a moment. */
    for (volatile uint64_t i = 0; i < 100000000ull; i++)
        ;
    interrupts_enable();
}
