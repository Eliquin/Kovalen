/*
 * power_model.c - the power kit's arithmetic, pure. See power_model.h
 * for what each part is; docs/POWER.md for what the numbers mean.
 *
 * Nothing here trusts its input: register values, the firmware's battery
 * numbers and configuration space are all checked against bounds, and
 * every product that could overflow 64 bits is taken in 128.
 */
#include "drivers/power/power_model.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

/* a * b / c without overflow (c != 0), saturated at 2^64 - 1. The
 * product is taken in 128 bits; the division is one divq (the kernel has
 * no 128-bit division routine, and a quotient that does not fit in 64
 * bits - high half >= c - is the saturated case, checked first). */
static uint64_t muldiv(uint64_t a, uint64_t b, uint64_t c)
{
    unsigned __int128 p = (unsigned __int128)a * b;
    uint64_t hi = (uint64_t)(p >> 64), lo = (uint64_t)p, q, r;
    if (hi >= c)
        return UINT64_MAX;
    __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "rm"(c) : "cc");
    (void)r;
    return q;
}

/* ------------------------------------------------------ RAPL counters -- */

void power_counter_feed(struct power_counter *c, uint64_t raw, uint64_t now_ms, uint64_t wrap_ms)
{
    uint32_t value = (uint32_t)raw;     /* bits 63:32 are reserved (SDM) */
    if (!c->started) {
        c->started = true;
        c->last = value;
        c->last_ms = now_ms;
        return;
    }
    if (now_ms < c->last_ms)
        return;                         /* out of order: never count back */
    if (wrap_ms != 0 && now_ms - c->last_ms > wrap_ms)
        c->gap = true;
    /* Modulo 2^32: a register that wrapped once since the last read gives
     * the right difference too. */
    uint32_t delta = value - c->last;
    if (value < c->last)
        c->wraps++;
    if (delta != 0)
        c->moved = true;
    c->total += delta;
    c->last = value;
    c->last_ms = now_ms;
}

uint64_t power_units_to_uj(uint64_t units, uint32_t shift)
{
    if (shift > 31)
        shift = 31;
    unsigned __int128 uj = ((unsigned __int128)units * 1000000u) >> shift;
    return uj > UINT64_MAX ? UINT64_MAX : (uint64_t)uj;
}

uint64_t power_wrap_ms(uint32_t shift, uint64_t max_mw)
{
    if (shift > 31)
        shift = 31;
    if (max_mw < 1000)
        max_mw = 1000;
    if (max_mw > 1000000000ull)
        max_mw = 1000000000ull;         /* 1 MW: keeps the shift below in range */
    /* 2^32 counts of 1/2^shift J at max_mw / 1000 W, in ms:
     * 2^32 / 2^shift J / (max_mw / 1000) W * 1000 = 2^32 * 1e6 / (2^shift * max_mw). */
    uint64_t ms = (1000000ull << 32) / (max_mw << shift);
    return ms != 0 ? ms : 1;            /* 0 would turn the gap check off */
}

/* ------------------------------------------------------------ battery -- */

void power_battery_init(struct power_battery *b)
{
    *b = (struct power_battery){ 0 };
    b->meter.rate_mw = UNKNOWN;
    b->meter.rate_min_mw = UNKNOWN;
    b->meter.rate_max_mw = UNKNOWN;
    b->meter.remaining_mwh = UNKNOWN;
}

static uint32_t sane(uint32_t v, uint32_t max)
{
    return v == UNKNOWN || v > max ? UNKNOWN : v;
}

void power_battery_feed(struct power_battery *b, const struct power_battery_sample *in)
{
    struct hwinfo_battery_meter *m = &b->meter;
    if (!in->present) {
        /* No battery (taken out, or never there): nothing to continue. */
        m->flags = 0;
        m->rate_mw = UNKNOWN;
        m->remaining_mwh = UNKNOWN;
        b->have_prev = false;
        return;
    }
    if (in->read_ms == 0)
        return;                         /* the service has no reading yet */
    if (b->have_prev && in->read_ms == b->prev.read_ms)
        return;                         /* the same _BST again            */
    struct power_battery_sample s = *in;
    s.rate_mw = sane(s.rate_mw, POWER_BATTERY_MAX_RATE_MW);
    s.remaining_mwh = sane(s.remaining_mwh, POWER_BATTERY_MAX_MWH);
    /* While discharging, a rate of 0 is a reading the firmware did not
     * update (K381's stale 0 W samples): unknown, not "nothing drawn". */
    if (s.discharging && s.rate_mw == 0)
        s.rate_mw = UNKNOWN;

    m->samples++;
    m->sample_ms = s.read_ms;
    m->poll_ms = s.poll_ms;
    m->rate_mw = s.rate_mw;
    m->remaining_mwh = s.remaining_mwh;
    m->flags = HWINFO_BMETER_PRESENT | (s.discharging ? HWINFO_BMETER_DISCHARGING : 0) |
               (s.rate_mw != UNKNOWN ? HWINFO_BMETER_RATE : 0) |
               (s.remaining_mwh != UNKNOWN ? HWINFO_BMETER_CAPACITY : 0);
    if (s.discharging && s.rate_mw != UNKNOWN) {
        if (m->rate_min_mw == UNKNOWN || s.rate_mw < m->rate_min_mw)
            m->rate_min_mw = s.rate_mw;
        if (m->rate_max_mw == UNKNOWN || s.rate_mw > m->rate_max_mw)
            m->rate_max_mw = s.rate_mw;
    }

    const struct power_battery_sample *p = &b->prev;
    bool stretch = b->have_prev && p->discharging && s.discharging && s.read_ms > p->read_ms &&
                   s.read_ms - p->read_ms <= POWER_BATTERY_MAX_GAP_MS;
    if (stretch) {
        uint64_t dt = s.read_ms - p->read_ms;
        if (p->rate_mw != UNKNOWN && s.rate_mw != UNKNOWN) {
            /* A trapezoid: the rate is taken to change evenly between the
             * two readings. mW x ms; the meter's uWh is that / 3600. */
            uint64_t avg2 = (uint64_t)p->rate_mw + s.rate_mw;      /* twice the mean */
            b->integrated_mw_ms += avg2 * dt / 2;
            m->integrated_ms += dt;
            m->integrated_uwh = b->integrated_mw_ms / 3600;
        }
        /* The fuel gauge: only drops count. A rise while discharging is
         * the gauge correcting itself; that stretch says nothing. */
        if (p->remaining_mwh != UNKNOWN && s.remaining_mwh != UNKNOWN &&
            s.remaining_mwh <= p->remaining_mwh) {
            m->capacity_drop_mwh += p->remaining_mwh - s.remaining_mwh;
            m->capacity_ms += dt;
        }
    }
    b->prev = s;
    b->have_prev = true;
}

/* ------------------------------------------------------- attribution -- */

uint64_t power_share(uint64_t energy, uint64_t part, uint64_t whole)
{
    if (whole == 0 || energy == 0)
        return 0;
    if (part > whole)
        part = whole;
    return muldiv(energy, part, whole);
}

/* --------------------------------------------------- package C-states -- */

uint32_t power_pc_limit(uint64_t raw, bool skylake_or_later)
{
    if (!skylake_or_later)
        return HWINFO_PC_LIMIT_UNKNOWN;
    /* SDM vol. 4, table 2-39 (6th generation and later Core client):
     * 0000b C0/C1 (no package C-state), 0001b C2, 0010b C3, 0011b C6,
     * 0100b C7, 0101b C7s, 0110b C8, 0111b C9, 1000b C10. */
    static const uint8_t decode[9] = { 0, 2, 3, 6, 7, 7, 8, 9, 10 };
    uint32_t code = (uint32_t)(raw & 0xF);
    return code < sizeof decode ? decode[code] : HWINFO_PC_LIMIT_UNKNOWN;
}

/* ------------------------------------------------- PCI power states -- */

#define CAP_ID_PM       0x01
#define CAP_ID_PCIE     0x10
#define CAP_WALK_MAX    48      /* 192 bytes hold at most 48 capabilities */

/* PCI Express device/port types (PCIe 4.0, 7.5.3.2) that have a link of
 * their own: endpoints, legacy endpoints, root ports, switch ports and
 * the PCIe-to-PCI bridges. Root complex integrated endpoints (9) and
 * event collectors (10) have none. */
static bool type_has_link(uint8_t type)
{
    return type <= 1 || (type >= 4 && type <= 8);
}

bool power_decode_function(power_cfg_read_fn read, void *ctx, struct hwinfo_devpower_fn *out)
{
    out->d_state = 0xFF;
    out->pm_flags = 0;
    out->link_flags = 0;
    out->pcie_type = 0xFF;
    out->aspm_support = out->aspm_control = 0;
    out->link_speed = out->link_width = out->max_speed = out->max_width = 0;

    uint32_t id, status_cmd, ptr_word;
    if (!read(ctx, 0x00, &id) || id == 0xFFFFFFFFu || (id & 0xFFFF) == 0xFFFF) {
        out->status = HWINFO_DEVPOWER_GONE;
        return false;
    }
    out->status = HWINFO_DEVPOWER_READ;
    if (!read(ctx, 0x04, &status_cmd) || status_cmd == 0xFFFFFFFFu ||
        !((status_cmd >> 16) & (1u << 4)))
        return true;                    /* no capability list: no PM either */
    if (!read(ctx, 0x34, &ptr_word))
        return true;
    uint8_t at = (uint8_t)(ptr_word & 0xFC);
    bool have_pm = false, have_pcie = false;
    for (int guard = 0; at >= 0x40 && guard < CAP_WALK_MAX; guard++) {
        uint32_t header;
        if (!read(ctx, at, &header) || header == 0xFFFFFFFFu)
            break;
        uint8_t cap = (uint8_t)header;
        if (cap == CAP_ID_PM && !have_pm && at <= 0xFC - 4) {
            uint32_t csr;
            if (read(ctx, (uint8_t)(at + 4), &csr) && csr != 0xFFFFFFFFu) {
                uint16_t pmc = (uint16_t)(header >> 16);
                have_pm = true;
                out->d_state = (uint8_t)(csr & 0x3);
                out->pm_flags = HWINFO_PM_CAP |
                                ((pmc & (1u << 9)) ? HWINFO_PM_D1 : 0) |
                                ((pmc & (1u << 10)) ? HWINFO_PM_D2 : 0) |
                                ((pmc & (1u << 15)) ? HWINFO_PM_PME_D3COLD : 0) |
                                ((csr & (1u << 3)) ? HWINFO_PM_NO_SOFT_RESET : 0) |
                                ((csr & (1u << 8)) ? HWINFO_PM_PME_ENABLED : 0) |
                                ((csr & (1u << 15)) ? HWINFO_PM_PME_STATUS : 0);
            }
        } else if (cap == CAP_ID_PCIE && !have_pcie && at <= 0xFC - 0x10) {
            have_pcie = true;
            uint8_t type = (uint8_t)((header >> 20) & 0xF);
            out->pcie_type = type;
            out->link_flags = HWINFO_LINK_PCIE;
            uint32_t lnkcap, lnkctl_sts;
            if (type_has_link(type) && read(ctx, (uint8_t)(at + 0x0C), &lnkcap) &&
                read(ctx, (uint8_t)(at + 0x10), &lnkctl_sts) && lnkcap != 0xFFFFFFFFu &&
                lnkctl_sts != 0xFFFFFFFFu) {
                uint16_t ctl = (uint16_t)lnkctl_sts, sts = (uint16_t)(lnkctl_sts >> 16);
                out->max_speed = (uint8_t)(lnkcap & 0xF);
                out->max_width = (uint8_t)((lnkcap >> 4) & 0x3F);
                out->aspm_support = (uint8_t)((lnkcap >> 10) & 0x3);
                out->aspm_control = (uint8_t)(ctl & 0x3);
                out->link_speed = (uint8_t)(sts & 0xF);
                out->link_width = (uint8_t)((sts >> 4) & 0x3F);
                if (lnkcap & (1u << 18))
                    out->link_flags |= HWINFO_LINK_CLKPM_CAP;
                if (ctl & (1u << 8))
                    out->link_flags |= HWINFO_LINK_CLKPM_ON;
                if (lnkcap & (1u << 20)) {
                    out->link_flags |= HWINFO_LINK_ACTIVE_CAP;
                    if (sts & (1u << 13))
                        out->link_flags |= HWINFO_LINK_ACTIVE;
                }
            }
        }
        if (have_pm && have_pcie)
            break;
        at = (uint8_t)((header >> 8) & 0xFC);
    }
    return true;
}
