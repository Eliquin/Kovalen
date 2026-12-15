/*
 * dmar.c - parsing the ACPI DMAR table. See dmar.h.
 *
 * The table is a header followed by "remapping structures", each starting
 * with a 16-bit type and a 16-bit length. Inside DRHD and RMRR structures
 * come "device scopes", each with an 8-bit length. Every one of those
 * lengths is checked against what is left BEFORE anything behind it is
 * read; a length of zero (which would make the walk loop forever) is an
 * error. Fields are read with memcpy: the table has no alignment promises.
 */
#include "drivers/iommu/dmar.h"
#include "lib/string.h"

#define ACPI_HEADER_SIZE    36
#define DMAR_HEADER_SIZE    48          /* ACPI header + width, flags, reserved */

#define TYPE_DRHD           0
#define TYPE_RMRR           1

#define DRHD_MIN_LENGTH     16
#define RMRR_MIN_LENGTH     24
#define SCOPE_MIN_LENGTH    6

#define DRHD_INCLUDE_PCI_ALL 0x01

static uint16_t get16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

/*
 * Read the device scopes in [p, end) into scopes[]. IOAPIC and ACPI
 * namespace scopes are checked like the others, then skipped. An HPET
 * scope (K371: the HPET NMI watchdog's message must name a remapping
 * entry with the HPET's source id) is kept in *unit when `unit` is given
 * (a DRHD): its enumeration id and its source id, from a one-entry path -
 * the HPET is a chipset function on the start bus, never behind a bridge.
 */
static const char *parse_scopes(const uint8_t *p, const uint8_t *end,
                                struct dmar_scope *scopes, size_t *count,
                                struct dmar_unit *unit)
{
    *count = 0;
    while (p < end) {
        size_t left = (size_t)(end - p);
        if (left < SCOPE_MIN_LENGTH)
            return "a device scope is cut short";
        uint8_t length = p[1];
        if (length < SCOPE_MIN_LENGTH || length > left)
            return "a device scope has an impossible length";
        if ((length - SCOPE_MIN_LENGTH) % 2 != 0)
            return "a device scope's path has half an entry";
        uint8_t type = p[0];
        size_t path_length = (size_t)(length - SCOPE_MIN_LENGTH) / 2;
        if (type == DMAR_SCOPE_ENDPOINT || type == DMAR_SCOPE_BRIDGE) {
            if (path_length == 0)
                return "a PCI device scope has no path";
            if (path_length > DMAR_MAX_PATH)
                return "a PCI device scope is too deep";
            if (*count == DMAR_MAX_SCOPES)
                return "too many device scopes in one structure";
            struct dmar_scope *s = &scopes[(*count)++];
            memset(s, 0, sizeof *s);
            s->type = type;
            s->start_bus = p[5];
            s->path_length = (uint8_t)path_length;
            for (size_t i = 0; i < path_length; i++) {
                uint8_t device = p[6 + 2 * i], function = p[7 + 2 * i];
                if (device > 31 || function > 7)
                    return "a device scope names an impossible device";
                s->path[i].device = device;
                s->path[i].function = function;
            }
        } else if (type < DMAR_SCOPE_ENDPOINT || type > DMAR_SCOPE_ACPI) {
            return "a device scope of an unknown type";
        } else if (type == DMAR_SCOPE_HPET && unit != NULL && !unit->has_hpet &&
                   path_length == 1) {
            uint8_t device = p[6], function = p[7];
            if (device > 31 || function > 7)
                return "a device scope names an impossible device";
            unit->has_hpet = true;
            unit->hpet_id = p[4];
            unit->hpet_source = (uint16_t)(p[5] << 8 | device << 3 | function);
        }
        p += length;
    }
    return NULL;
}

static const char *parse_drhd(const uint8_t *s, size_t length, struct dmar_info *out)
{
    if (length < DRHD_MIN_LENGTH)
        return "a DRHD (IOMMU unit) is too short";
    if (out->unit_count == DMAR_MAX_UNITS)
        return "more IOMMU units than Kovalen can track";
    struct dmar_unit *u = &out->units[out->unit_count];
    memset(u, 0, sizeof *u);
    u->include_all = (s[4] & DRHD_INCLUDE_PCI_ALL) != 0;
    u->size_pages_log2 = s[5] & 0x0F;
    u->segment = get16(s + 6);
    u->base = get64(s + 8);
    if (u->base == 0 || (u->base & 0xFFF) != 0)
        return "an IOMMU unit's register address is zero or not page aligned";
    for (size_t i = 0; i < out->unit_count; i++) {
        if (out->units[i].base == u->base)
            return "two IOMMU units at the same address";
        if (u->include_all && out->units[i].include_all && out->units[i].segment == u->segment)
            return "two \"include all\" IOMMU units for one PCI segment";
    }
    const char *problem = parse_scopes(s + DRHD_MIN_LENGTH, s + length, u->scopes,
                                       &u->scope_count, u);
    if (problem != NULL)
        return problem;
    out->unit_count++;
    return NULL;
}

static const char *parse_rmrr(const uint8_t *s, size_t length, struct dmar_info *out)
{
    if (length < RMRR_MIN_LENGTH)
        return "an RMRR (reserved memory region) is too short";
    if (out->rmrr_count == DMAR_MAX_RMRRS)
        return "more reserved memory regions than Kovalen can track";
    struct dmar_rmrr *r = &out->rmrrs[out->rmrr_count];
    memset(r, 0, sizeof *r);
    r->segment = get16(s + 6);
    r->base = get64(s + 8);
    r->limit = get64(s + 16);
    /* A region is whole pages: base on a page, limit the last byte of one.
     * Anything else is a firmware bug we must not guess around: these
     * regions get mapped for devices. */
    if ((r->base & 0xFFF) != 0 || (r->limit & 0xFFF) != 0xFFF || r->limit < r->base)
        return "a reserved memory region is not whole pages";
    if (r->limit >= (1ull << 52))
        return "a reserved memory region lies beyond any physical address";
    const char *problem = parse_scopes(s + RMRR_MIN_LENGTH, s + length, r->scopes,
                                       &r->scope_count, NULL);
    if (problem != NULL)
        return problem;
    out->rmrr_count++;
    return NULL;
}

const char *dmar_parse(const void *table, size_t length, struct dmar_info *out)
{
    memset(out, 0, sizeof *out);
    const uint8_t *t = table;
    if (t == NULL || length < DMAR_HEADER_SIZE)
        return "the DMAR table is too short";
    if (memcmp(t, "DMAR", 4) != 0)
        return "not a DMAR table";
    uint32_t declared;
    memcpy(&declared, t + 4, sizeof declared);
    if (declared < DMAR_HEADER_SIZE || declared > length)
        return "the DMAR table's length is wrong";
    out->address_width = (uint8_t)(t[ACPI_HEADER_SIZE] + 1);
    out->interrupt_remapping = (t[37] & 0x01) != 0;
    out->x2apic_opt_out = (t[37] & 0x02) != 0;
    out->dma_ctrl_platform_opt_in = (t[37] & 0x04) != 0;
    if (out->address_width < 32 || out->address_width > 64)
        return "the DMAR table's host address width is impossible";

    const uint8_t *p = t + DMAR_HEADER_SIZE;
    const uint8_t *end = t + declared;
    while (p < end) {
        size_t left = (size_t)(end - p);
        if (left < 4)
            return "a remapping structure is cut short";
        uint16_t type = get16(p);
        uint16_t s_length = get16(p + 2);
        if (s_length < 4 || s_length > left)
            return "a remapping structure has an impossible length";
        const char *problem = NULL;
        if (type == TYPE_DRHD)
            problem = parse_drhd(p, s_length, out);
        else if (type == TYPE_RMRR)
            problem = parse_rmrr(p, s_length, out);
        else
            out->ignored_structures++;
        if (problem != NULL)
            return problem;
        p += s_length;
    }
    if (out->unit_count == 0)
        return "the DMAR table lists no IOMMU unit";
    return NULL;
}

/* ------------------------------------------------------------------ */

#define PCI_HEADER_TYPE_OFFSET  0x0C        /* header type is bits 23:16 */
#define PCI_BUS_NUMBERS_OFFSET  0x18        /* primary, secondary, subordinate */

static bool present(dmar_config_read_t read, uint8_t bus, uint8_t device, uint8_t function)
{
    return (read(bus, device, function, 0) & 0xFFFF) != 0xFFFF;
}

static bool is_bridge(dmar_config_read_t read, uint8_t bus, uint8_t device, uint8_t function)
{
    return ((read(bus, device, function, PCI_HEADER_TYPE_OFFSET) >> 16) & 0x7F) == 1;
}

bool dmar_resolve_scope(const struct dmar_scope *scope, dmar_config_read_t read,
                        struct dmar_target *out)
{
    memset(out, 0, sizeof *out);
    if (scope->path_length == 0 || scope->path_length > DMAR_MAX_PATH)
        return false;
    uint8_t bus = scope->start_bus;
    for (size_t i = 0; i < scope->path_length; i++) {
        uint8_t device = scope->path[i].device, function = scope->path[i].function;
        if (!present(read, bus, device, function))
            return false;
        bool last = i + 1 == scope->path_length;
        if (last) {
            out->bus = bus;
            out->devfn = (uint8_t)(device << 3 | function);
            if (scope->type == DMAR_SCOPE_BRIDGE) {
                if (!is_bridge(read, bus, device, function))
                    return false;
                uint32_t buses = read(bus, device, function, PCI_BUS_NUMBERS_OFFSET);
                out->bridge = true;
                out->secondary = (uint8_t)(buses >> 8);
                out->subordinate = (uint8_t)(buses >> 16);
                /* Unconfigured (0) or backwards numbers cover nothing. */
                if (out->secondary == 0 || out->subordinate < out->secondary)
                    out->bridge = false;
            }
            return true;
        }
        /* Not the last step: this must be a bridge, and the path goes on
         * on the bus behind it. */
        if (!is_bridge(read, bus, device, function))
            return false;
        uint8_t secondary = (uint8_t)(read(bus, device, function, PCI_BUS_NUMBERS_OFFSET) >> 8);
        if (secondary == 0 || secondary <= bus)
            return false;           /* unconfigured, or a loop */
        bus = secondary;
    }
    return false;
}

bool dmar_target_covers(const struct dmar_target *t, uint8_t bus, uint8_t devfn)
{
    if (t->bus == bus && t->devfn == devfn)
        return true;
    return t->bridge && bus >= t->secondary && bus <= t->subordinate;
}
