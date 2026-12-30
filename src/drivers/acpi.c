/*
 * acpi.c - finding the power-off registers in the ACPI tables. See acpi.h.
 *
 * Every table starts with the same 36-byte header (signature, length,
 * checksum...). All the bytes of a table add up to 0 (mod 256): we check
 * that before believing anything in it. Tables are in physical memory that
 * isn't ours, so each is mapped (read-only) just while we read it - and
 * only if the memory map says it is not ours (acpi_table_place_ok, G6): a
 * root table entry that points into RAM the kernel hands out is refused
 * before anything there is mapped or read.
 */
#include "drivers/acpi.h"
#include "drivers/acpi/aml.h"
#include "drivers/driver_list.h"
#include "abi/hwinfo.h"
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
#define SLP_TYP_MASK    (7u << 10)
#define GBL_RLS         (1u << 2)       /* write-only: a 1 raises an SMI */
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

static uint64_t places_refused;

bool acpi_table_place_ok(uint64_t physical, uint64_t length)
{
    if (length == 0 || physical + length < physical)
        return false;
    const struct boot_info *boot = boot_info();
    uint64_t end = physical + length;
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        uint64_t r_end = r->length > UINT64_MAX - r->base ? UINT64_MAX : r->base + r->length;
        if (r->length == 0 || physical >= r_end || end <= r->base)
            continue;
        switch (r->type) {
        case BOOT_MEMORY_RESERVED:
        case BOOT_MEMORY_ACPI_RECLAIMABLE:
        case BOOT_MEMORY_ACPI_NVS:
        case BOOT_MEMORY_UNKNOWN:
            break;
        default:                        /* RAM we use, the kernel, the screen, bad RAM */
            return false;
        }
    }
    return true;
}

/* acpi_table_place_ok, with a log line for the first few refusals. */
static bool place_ok(uint64_t physical, uint64_t length)
{
    if (acpi_table_place_ok(physical, length))
        return true;
    if (++places_refused <= 4)
        klog_warn("ACPI: a table at %#lx (%lu bytes) would lie in the kernel's memory; "
                  "not read", (unsigned long)physical, (unsigned long)length);
    return false;
}

static bool checksum_ok(const void *data, size_t length)
{
    const uint8_t *bytes = data;
    uint8_t sum = 0;
    for (size_t i = 0; i < length; i++)
        sum = (uint8_t)(sum + bytes[i]);
    return sum == 0;
}

/*
 * Map a whole table (header first, to learn its length). NULL if it is
 * missing, too big or fails its checksum; else *length is the length that
 * was mapped and checked. Unmap with unmap_table and THAT length: the
 * header is never read again for it - the table is firmware memory, and
 * vmm_unmap_physical with another size than was mapped is a panic.
 */
static struct acpi_header *map_table(uint64_t physical, uint32_t *length_out)
{
    *length_out = 0;
    if (physical == 0 || physical > UINT64_MAX - MAX_TABLE_SIZE ||
        !place_ok(physical, sizeof(struct acpi_header)))
        return NULL;
    struct acpi_header *h = vmm_map_physical(physical, sizeof *h, 0);
    if (h == NULL)
        return NULL;
    uint32_t length = h->length;
    vmm_unmap_physical(h, sizeof *h);
    if (length < sizeof *h || length > MAX_TABLE_SIZE || !place_ok(physical, length))
        return NULL;
    h = vmm_map_physical(physical, length, 0);
    if (h == NULL)
        return NULL;
    /* The checksum covers what we will read: the length must not have
     * changed in between, or the code reading the table would go by a
     * length the checksum never vouched for. */
    if (h->length != length || !checksum_ok(h, length)) {
        klog_warn("ACPI: table %.4s has a bad checksum", h->signature);
        vmm_unmap_physical(h, length);
        return NULL;
    }
    *length_out = length;
    return h;
}

static void unmap_table(struct acpi_header *h, uint32_t length)
{
    if (h != NULL)
        vmm_unmap_physical(h, length);
}

/*
 * The root table: the XSDT (64-bit entries) on ACPI 2.0+, else the RSDT
 * (32-bit entries). A damaged XSDT falls back to the RSDT, which ACPI 2.0
 * firmware still provides: one bad table must not cost us the others.
 * NULL if neither works; else *entry_size and *length describe it.
 */
static struct acpi_header *map_root(const struct acpi_rsdp *rsdp, size_t *entry_size,
                                    uint32_t *length)
{
    if (rsdp->revision >= 2 && rsdp->xsdt_address != 0) {
        struct acpi_header *root = map_table(rsdp->xsdt_address, length);
        if (root != NULL && memcmp(root->signature, "XSDT", 4) == 0) {
            *entry_size = 8;
            return root;
        }
        unmap_table(root, *length);
    }
    struct acpi_header *root = map_table(rsdp->rsdt_address, length);
    if (root != NULL && memcmp(root->signature, "RSDT", 4) == 0) {
        *entry_size = 4;
        return root;
    }
    unmap_table(root, *length);
    return NULL;
}

/* Entry `i` of a root table: a table's physical address. */
static uint64_t root_entry(const struct acpi_header *root, size_t entry_size, size_t i)
{
    uint64_t address = 0;
    memcpy(&address, (const uint8_t *)(root + 1) + i * entry_size, entry_size);
    return address;
}

/* Find the table with `signature` through the RSDT/XSDT. Returns its
 * physical address, or 0. */
static uint64_t find_table(const struct acpi_rsdp *rsdp, const char *signature)
{
    size_t entry_size;
    uint32_t root_length;
    struct acpi_header *root = map_root(rsdp, &entry_size, &root_length);
    if (root == NULL)
        return 0;
    size_t count = (root_length - sizeof *root) / entry_size;
    uint64_t found = 0;
    for (size_t i = 0; i < count && found == 0; i++) {
        uint64_t address = root_entry(root, entry_size, i);
        if (address == 0 || !place_ok(address, sizeof(struct acpi_header)))
            continue;
        struct acpi_header *h = vmm_map_physical(address, sizeof *h, 0);
        if (h == NULL)
            continue;
        if (memcmp(h->signature, signature, 4) == 0)
            found = address;
        vmm_unmap_physical(h, sizeof *h);
    }
    unmap_table(root, root_length);
    return found;
}

/*
 * The signatures of all tables in the root table, "FACP APIC HPET ...",
 * for the boot log. Always '\0'-terminated; cut short if out is full.
 */
static void list_tables(const struct acpi_rsdp *rsdp, char *out, size_t size)
{
    out[0] = '\0';
    size_t entry_size;
    uint32_t root_length;
    struct acpi_header *root = map_root(rsdp, &entry_size, &root_length);
    if (root == NULL)
        return;
    size_t count = (root_length - sizeof *root) / entry_size;
    size_t length = 0;
    for (size_t i = 0; i < count && length + 6 <= size; i++) {
        uint64_t address = root_entry(root, entry_size, i);
        if (address == 0 || !place_ok(address, sizeof(struct acpi_header)))
            continue;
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
    unmap_table(root, root_length);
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
 * Find "\_S5_" in the DSDT (`length` bytes, as mapped) and decode it:
 *   08 (NameOp)  [5C '\']  "_S5_"  12 (PackageOp)  PkgLength  NumElements
 *   SLP_TYPa  SLP_TYPb  ...
 * Positions are offsets checked against the length before every step, so
 * nothing - not even a pointer - goes past the end of the table.
 */
static bool parse_s5(const struct acpi_header *dsdt, uint32_t length, uint16_t *a,
                     uint16_t *b)
{
    const uint8_t *table = (const uint8_t *)dsdt;
    const size_t start = sizeof *dsdt;
    for (size_t i = start; i + 4 <= length; i++) {
        if (memcmp(table + i, "_S5_", 4) != 0)
            continue;
        /* Must be a name definition: NameOp just before (maybe with '\'). */
        bool named = (i >= start + 1 && table[i - 1] == 0x08) ||
                     (i >= start + 2 && table[i - 1] == '\\' && table[i - 2] == 0x08);
        size_t q = i + 4;
        if (!named || q >= length || table[q] != 0x12)
            continue;
        q++;                                        /* PkgLength: 1-4 bytes */
        if (q >= length)
            return false;
        size_t pkg_bytes = ((table[q] >> 6) & 3u) + 1;
        if (pkg_bytes + 1 >= length - q)            /* and NumElements */
            return false;
        q += pkg_bytes + 1;
        const uint8_t *p = table + q, *end = table + length;
        return aml_integer(&p, end, a) && aml_integer(&p, end, b);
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
    uint32_t fadt_length;
    struct acpi_header *fadt = map_table(fadt_physical, &fadt_length);
    if (fadt == NULL)
        return false;
    bool found = false;
    if (fadt_length >= FADT_MIN_LENGTH) {
        const uint8_t *f = (const uint8_t *)fadt;
        uint32_t block, flags;
        memcpy(&block, f + 76, 4);                  /* PM_TMR_BLK */
        memcpy(&flags, f + FADT_FLAGS, 4);
        /* ACPI 2.0+: the "extended" address, if the old one is empty
         * and the new one is in I/O space. */
        if (block == 0 && fadt_length >= 220 && f[208] == 1) {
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
    unmap_table(fadt, fadt_length);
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
    return map_table(physical, length);
}

void acpi_table_unmap(const void *table, uint32_t length)
{
    unmap_table((struct acpi_header *)table, length);
}

/*
 * The System Monitor's list of tables (abi/hwinfo.h): one entry per table
 * in the root table, plus the DSDT the FADT points to. Each header is
 * mapped on its own; the whole table only to check its sum, and only if
 * its length is believable. Read-only, nothing kept mapped.
 */
static void describe_table(uint64_t address, struct hwinfo_acpi_table *t)
{
    memset(t, 0, sizeof *t);
    t->address = address;
    if (!place_ok(address, sizeof(struct acpi_header)))
        return;
    struct acpi_header *h = vmm_map_physical(address, sizeof *h, 0);
    if (h == NULL)
        return;
    memcpy(t->signature, h->signature, 4);
    memcpy(t->oem_id, h->oem_id, 6);
    memcpy(t->oem_table_id, h->oem_table_id, 8);
    memcpy(t->creator, &h->creator_id, 4);
    t->length = h->length;
    t->revision = h->revision;
    t->oem_revision = h->oem_revision;
    t->creator_revision = h->creator_revision;
    vmm_unmap_physical(h, sizeof *h);
    /* The sum over the whole table, if its length is believable (mapped
     * here directly: map_table would warn about a bad sum every time). */
    if (t->length >= sizeof *h && t->length <= MAX_TABLE_SIZE &&
        address <= UINT64_MAX - MAX_TABLE_SIZE && place_ok(address, t->length)) {
        struct acpi_header *whole = vmm_map_physical(address, t->length, 0);
        if (whole != NULL) {
            uint32_t length = t->length;
            t->checksum_ok = whole->length == length && checksum_ok(whole, length);
            vmm_unmap_physical(whole, length);
        }
    }
}

void acpi_describe_tables(struct hwinfo_acpi *out)
{
    out->count = 0;
    uint64_t rsdp_physical = boot_info()->acpi_rsdp_physical;
    if (rsdp_physical == 0)
        return;
    struct acpi_rsdp *rsdp = vmm_map_physical(rsdp_physical, sizeof *rsdp, 0);
    if (rsdp == NULL)
        return;
    bool valid = memcmp(rsdp->signature, "RSD PTR ", 8) == 0 && checksum_ok(rsdp, 20) &&
                 (rsdp->revision < 2 || checksum_ok(rsdp, sizeof *rsdp));
    if (!valid) {
        vmm_unmap_physical(rsdp, sizeof *rsdp);
        return;
    }
    out->rsdp_revision = rsdp->revision;
    memcpy(out->rsdp_oem, rsdp->oem_id, 6);
    out->rsdp_oem[6] = '\0';
    size_t entry_size;
    uint32_t root_length;
    struct acpi_header *root = map_root(rsdp, &entry_size, &root_length);
    vmm_unmap_physical(rsdp, sizeof *rsdp);
    if (root == NULL)
        return;
    size_t count = (root_length - sizeof *root) / entry_size;
    uint64_t dsdt = 0;
    for (size_t i = 0; i < count && out->count < HWINFO_ACPI_TABLES_MAX; i++) {
        uint64_t address = root_entry(root, entry_size, i);
        if (address == 0)
            continue;
        struct hwinfo_acpi_table *t = &out->tables[out->count++];
        describe_table(address, t);
        if (memcmp(t->signature, "FACP", 4) == 0 && t->checksum_ok && dsdt == 0) {
            uint32_t fadt_length;
            struct acpi_header *fadt = map_table(address, &fadt_length);
            if (fadt != NULL) {
                const uint8_t *f = (const uint8_t *)fadt;
                uint32_t dsdt32 = 0;
                if (fadt_length >= 44)
                    memcpy(&dsdt32, f + 40, 4);
                dsdt = dsdt32;
                if (fadt_length >= 148) {           /* ACPI 2.0+: X_DSDT */
                    uint64_t x;
                    memcpy(&x, f + 140, 8);
                    if (x != 0)
                        dsdt = x;
                }
                unmap_table(fadt, fadt_length);
            }
        }
    }
    unmap_table(root, root_length);
    if (dsdt != 0 && out->count < HWINFO_ACPI_TABLES_MAX)
        describe_table(dsdt, &out->tables[out->count++]);
}

void acpi_init(void)
{
    uint64_t rsdp_physical = boot_info()->acpi_rsdp_physical;
    if (rsdp_physical == 0) {
        klog_warn("ACPI: no tables found; power-off won't work");
        driver_fail(DRIVER_ACPI, "tables", "none found; power-off won't work");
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
        driver_fail(DRIVER_ACPI, "tables", "the RSDP is damaged");
        return;
    }
    klog_ok("ACPI %s tables from \"%s\"", revision >= 2 ? "2.0+" : "1.0", oem);
    char what[24];
    ksnprintf(what, sizeof what, "ACPI %s \"%s\"", revision >= 2 ? "2.0+" : "1.0", oem);
    driver_attach(DRIVER_ACPI, what);
    klog_detail("Tables: %s", tables[0] ? tables : "(none)");

    uint32_t fadt_length;
    struct acpi_header *fadt = map_table(fadt_physical, &fadt_length);
    if (fadt == NULL) {
        klog_warn("ACPI: no FADT; power-off won't work");
        driver_fail(DRIVER_ACPI, "FADT", "missing; power-off won't work");
        return;
    }
    if (fadt_length < FADT_MIN_LENGTH) {
        klog_warn("ACPI: the FADT is too short (%u bytes); power-off won't work",
                  fadt_length);
        unmap_table(fadt, fadt_length);
        driver_fail(DRIVER_ACPI, "FADT", "too short; power-off won't work");
        return;
    }
    const uint8_t *f = (const uint8_t *)fadt;
    uint32_t dsdt32, pm1a_32, pm1b_32, smi, flags;
    uint64_t dsdt64 = 0;
    memcpy(&dsdt32, f + 40, 4);
    memcpy(&smi, f + 48, 4);
    memcpy(&pm1a_32, f + 64, 4);
    memcpy(&pm1b_32, f + 68, 4);
    uint64_t pm1a = pm1a_32, pm1b = pm1b_32;
    if (fadt_length >= 148)
        memcpy(&dsdt64, f + 140, 8);
    /* ACPI 2.0+ may give the PM1 control blocks only as "extended" (GAS)
     * addresses; use those if the old fields are empty and they are I/O.
     * All 8 bytes of the address: a port is checked to fit 16 bits below,
     * and high bits must not be cut off to make one that does. */
    if (pm1a == 0 && fadt_length >= 184 && f[172] == 1)
        memcpy(&pm1a, f + 176, 8);
    if (pm1b == 0 && fadt_length >= 196 && f[184] == 1)
        memcpy(&pm1b, f + 188, 8);
    power.smi_command = smi;
    power.acpi_enable = f[52];
    /* The reset register: ACPI 2.0+ (long enough to hold it), flagged as
     * supported, and in I/O space (address space id 1) - the only kind we
     * drive (it is what every PC chipset and VMware report: port 0xCF9). */
    memcpy(&flags, f + FADT_FLAGS, 4);
    if (fadt_length >= FADT_RESET_VALUE + 1 && (flags & FADT_FLAG_RESET_REG) &&
        f[FADT_RESET_REG] == 1) {
        uint64_t port;
        memcpy(&port, f + FADT_RESET_REG + 4, 8);
        if (port != 0 && port <= 0xFFFF) {
            power.reset_port = (uint16_t)port;
            power.reset_value = f[FADT_RESET_VALUE];
        }
    }
    unmap_table(fadt, fadt_length);

    uint32_t dsdt_length;
    struct acpi_header *dsdt = map_table(dsdt64 ? dsdt64 : dsdt32, &dsdt_length);
    uint16_t a = 0, b = 0;
    bool s5 = dsdt != NULL && parse_s5(dsdt, dsdt_length, &a, &b);
    unmap_table(dsdt, dsdt_length);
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

bool acpi_reset_register(uint16_t *port, uint8_t *value)
{
    /* Plain reads of what acpi_init wrote once at boot: no lock, so the
     * NMI's reset (platform_reset.c) may call this. */
    if (power.reset_port == 0)
        return false;
    *port = power.reset_port;
    *value = power.reset_value;
    return true;
}

bool acpi_table_s5(uint16_t *type_a, uint16_t *type_b)
{
    if (!power.ready)
        return false;
    *type_a = power.sleep_type_a;
    *type_b = power.sleep_type_b;
    return true;
}

bool acpi_can_power_off(void)
{
    uint16_t a, b;
    return power.ready || acpi_aml_s5(&a, &b);
}

/*
 * Read-modify-write, as the ACPI specification asks of PM1 control (6.5,
 * section 4.8.3.2.1: software preserves the bits it does not mean to
 * change) and as ACPICA does it (hwsleep.c, AcpiHwLegacySleep; we read it,
 * no code is taken). Writing only SLP_TYP | SLP_EN, as this file once did,
 * wrote 0 over SCI_EN - handing the chipset back to the firmware's legacy
 * mode in the middle of the sleep request - and over BM_RLD and the
 * reserved bits. The write-only bits read back as nothing meaningful:
 * GBL_RLS must not be written as 1 (it signals the firmware), SLP_EN is
 * added only by the second write.
 */
uint16_t acpi_pm1_sleep_control(uint16_t now, uint16_t type, bool enable)
{
    uint16_t value = (uint16_t)(now & ~(SLP_TYP_MASK | SLP_EN | GBL_RLS));
    value |= (uint16_t)((type & 7u) << 10);
    if (enable)
        value |= SLP_EN;
    return value;
}

void acpi_power_off(void)
{
    /* With the AML interpreter running, ACPICA does it (\_S5 evaluated
     * as the firmware wrote it, the GPEs quietened first); this file's
     * own decoding stays as the fallback, and is all there is with
     * acpi=noaml. */
    acpi_aml_power_off();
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
    /* ACPICA's two writes: the sleep type into both blocks first, then
     * the same with SLP_EN (a chipset may take SLP_TYP only from a write
     * without SLP_EN). */
    uint16_t now_a = inw(power.pm1a_control);
    uint16_t now_b = power.pm1b_control != 0 ? inw(power.pm1b_control) : 0;
    outw(power.pm1a_control, acpi_pm1_sleep_control(now_a, power.sleep_type_a, false));
    if (power.pm1b_control != 0)
        outw(power.pm1b_control, acpi_pm1_sleep_control(now_b, power.sleep_type_b, false));
    outw(power.pm1a_control, acpi_pm1_sleep_control(now_a, power.sleep_type_a, true));
    if (power.pm1b_control != 0)
        outw(power.pm1b_control, acpi_pm1_sleep_control(now_b, power.sleep_type_b, true));
    /* The power should be gone within microseconds. Give it a moment. */
    for (volatile uint64_t i = 0; i < 100000000ull; i++)
        ;
    interrupts_enable();
}
