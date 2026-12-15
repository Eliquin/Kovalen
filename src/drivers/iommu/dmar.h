/*
 * dmar.h - reading the ACPI DMAR table: where the machine's IOMMUs are.
 *
 * An IOMMU sits between the devices and the memory. Every memory access a
 * device makes on its own (DMA) passes through it, and it can translate
 * the address or refuse it. Intel calls its IOMMU "VT-d", and the firmware
 * describes the IOMMUs in one ACPI table, the DMAR ("DMA Remapping")
 * table. Its parts:
 *
 *   DRHD  "DMA remapping hardware unit": one IOMMU. Its registers' address,
 *         and which devices it guards - a list of device scopes, or
 *         "include all": every device not claimed by another unit.
 *   RMRR  "reserved memory region": memory that the firmware itself
 *         uses with some device, behind the operating system's back -
 *         typically the USB controller (the BIOS pretends a USB keyboard
 *         is a PS/2 one) and the graphics chip (its "stolen" memory). The
 *         OS must keep that memory reachable for those devices.
 *   scope a device named by a path: a start bus, then (device, function)
 *         pairs through bridges. A bridge's secondary bus number (read
 *         from its configuration space) says where the next pair is.
 *
 * The table is outside data, written by firmware we can't fix. This file
 * only PARSES it into plain arrays with fixed limits, checking every
 * length before reading; dmar_parse() is pure (no hardware, no memory
 * allocation), so the tests feed it broken and random tables. Whatever is
 * odd makes it refuse the whole table: an IOMMU set up from a half
 * understood table could block a device the machine needs, and refusing
 * only means "no DMA isolation", the way Kovalen always ran.
 */
#ifndef DRIVERS_IOMMU_DMAR_H
#define DRIVERS_IOMMU_DMAR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Limits. A laptop has 2 units and a handful of RMRRs; servers more. A
 * table that needs more is refused (see dmar_parse). */
#define DMAR_MAX_UNITS      8
#define DMAR_MAX_SCOPES     24      /* per unit, per RMRR                    */
#define DMAR_MAX_RMRRS      16
#define DMAR_MAX_PATH       8       /* bridges deep                          */

/* Device scope types (DMAR spec section 8.3.1). */
#define DMAR_SCOPE_ENDPOINT 1       /* one PCI device                        */
#define DMAR_SCOPE_BRIDGE   2       /* a bridge and everything behind it     */
#define DMAR_SCOPE_IOAPIC   3       /* interrupt controllers: for interrupt  */
#define DMAR_SCOPE_HPET     4       /*   remapping only (the HPET's: K371)    */
#define DMAR_SCOPE_ACPI     5

struct dmar_scope {
    uint8_t type;
    uint8_t start_bus;
    uint8_t path_length;            /* 1..DMAR_MAX_PATH                       */
    struct { uint8_t device, function; } path[DMAR_MAX_PATH];
};

struct dmar_unit {
    uint64_t base;                  /* registers, physical, page aligned      */
    uint16_t segment;               /* PCI segment (we only drive segment 0)  */
    bool     include_all;           /* every device no other unit lists       */
    uint8_t  size_pages_log2;       /* register area: 2^n pages (0 = 4 KiB)   */
    size_t   scope_count;
    struct dmar_scope scopes[DMAR_MAX_SCOPES];
    bool     has_hpet;              /* an HPET scope (the first one)          */
    uint8_t  hpet_id;               /* its enumeration id (the HPET's number) */
    uint16_t hpet_source;           /* its source id: bus << 8 | dev << 3 | fn */
};

struct dmar_rmrr {
    uint16_t segment;
    uint64_t base;                  /* page aligned                           */
    uint64_t limit;                 /* the LAST byte (inclusive)              */
    size_t   scope_count;
    struct dmar_scope scopes[DMAR_MAX_SCOPES];
};

struct dmar_info {
    uint8_t  address_width;         /* host address width in bits             */
    bool     interrupt_remapping;   /* flag: the platform supports it         */
    bool     x2apic_opt_out;
    bool     dma_ctrl_platform_opt_in;
    size_t   unit_count;
    struct dmar_unit units[DMAR_MAX_UNITS];
    size_t   rmrr_count;
    struct dmar_rmrr rmrrs[DMAR_MAX_RMRRS];
    size_t   ignored_structures;    /* ATSR, RHSA, ANDD, SATC...: not needed  */
};

/*
 * Parse a whole DMAR table (ACPI header included) of `length` bytes.
 * Returns NULL on success, or why the table is refused (for the log).
 * The checksum is the caller's job (it has the mapping). `out` is
 * filled in either way, but only trusted on success.
 */
const char *dmar_parse(const void *table, size_t length, struct dmar_info *out);

/* ---------------------------------------------------------------------
 * Resolving scopes: which bus/device/function a scope names. It walks the
 * path through bridges, reading each bridge's secondary bus number, so it
 * needs configuration space: a function the caller provides (the tests
 * give a pretend PCI tree).
 * ------------------------------------------------------------------- */
typedef uint32_t (*dmar_config_read_t)(uint8_t bus, uint8_t device, uint8_t function,
                                       uint8_t offset);

/* A resolved scope: the device itself (bus, devfn = device << 3 | function)
 * and, for a bridge scope, the range of buses behind it. */
struct dmar_target {
    uint8_t bus, devfn;
    bool    bridge;
    uint8_t secondary, subordinate;     /* bridges only                       */
};

/* False if the path leads nowhere: a device in it is absent (normal for an
 * RMRR naming a device that is switched off), or a bridge in the middle
 * has no buses behind it. */
bool dmar_resolve_scope(const struct dmar_scope *scope, dmar_config_read_t read,
                        struct dmar_target *out);

/* Does the resolved target cover the device at bus/devfn? */
bool dmar_target_covers(const struct dmar_target *t, uint8_t bus, uint8_t devfn);

#endif
