/*
 * battery_model.c - what the firmware's battery numbers mean, and the
 * low-battery policy. Pure: no AML, no locks, no time of its own (see
 * battery.h); battery_test.c feeds it made-up answers.
 */
#include "drivers/acpi/battery.h"
#include "drivers/acpi/aml.h"
#include "lib/string.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

/* ---- parsing ------------------------------------------------------------- */

static uint32_t integer_at(const struct aml_result *r, size_t i)
{
    if (i >= r->count || r->elements[i].type != AML_INTEGER)
        return UNKNOWN;
    uint64_t v = r->elements[i].integer;
    return v > 0xFFFFFFFFull ? UNKNOWN : (uint32_t)v;
}

/* A string element, printable ASCII only (a buffer or an integer: ""). */
static void string_at(const struct aml_result *r, size_t i, char *out, size_t size)
{
    out[0] = '\0';
    if (i >= r->count || r->elements[i].type != AML_STRING)
        return;
    strlcpy(out, r->elements[i].string, size);
    for (char *p = out; *p != '\0'; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7E)
            *p = '?';
    /* Firmware pads with spaces. */
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
}

bool battery_parse_info(const struct aml_result *r, bool bix, struct battery_raw *raw)
{
    if (r->value.type != AML_PACKAGE)
        return false;
    /* _BIX: [0] revision, then _BIF's first values with the cycle count
     * and four more after the low level. Revision 0 has 20 elements,
     * revision 1 21; _BIF has 13. */
    size_t base = bix ? 1 : 0;
    size_t need = bix ? 20 : 13;
    if (r->value.length < need || r->count < need)
        return false;
    for (size_t i = 0; i < 7; i++)
        if (r->elements[base + i].type != AML_INTEGER)
            return false;
    raw->unit = integer_at(r, base + 0);
    raw->design = integer_at(r, base + 1);
    raw->full = integer_at(r, base + 2);
    /* base + 3: rechargeable or not */
    raw->design_voltage = integer_at(r, base + 4);
    raw->warning = integer_at(r, base + 5);
    raw->low = integer_at(r, base + 6);
    size_t strings;
    if (bix) {
        raw->cycles = integer_at(r, 8);
        strings = 16;
    } else {
        raw->cycles = UNKNOWN;
        strings = 9;
    }
    string_at(r, strings + 0, raw->model, sizeof raw->model);
    string_at(r, strings + 1, raw->serial, sizeof raw->serial);
    string_at(r, strings + 2, raw->technology, sizeof raw->technology);
    string_at(r, strings + 3, raw->manufacturer, sizeof raw->manufacturer);
    raw->have_info = true;
    raw->bix = bix;
    return true;
}

bool battery_parse_status(const struct aml_result *r, struct battery_raw *raw)
{
    if (r->value.type != AML_PACKAGE || r->value.length < 4 || r->count < 4)
        return false;
    for (size_t i = 0; i < 4; i++)
        if (r->elements[i].type != AML_INTEGER)
            return false;
    raw->state = integer_at(r, 0);
    raw->rate = integer_at(r, 1);
    raw->remaining = integer_at(r, 2);
    raw->voltage = integer_at(r, 3);
    raw->have_status = true;
    return true;
}

/* ---- meaning ---------------------------------------------------------------- */

static bool known(uint32_t v)
{
    return v != UNKNOWN;
}

/* a * b / c in 64 bits, UNKNOWN if anything is unknown, c is 0, or the
 * answer doesn't fit. */
static uint32_t muldiv(uint32_t a, uint32_t b, uint32_t c)
{
    if (!known(a) || !known(b) || !known(c) || c == 0)
        return UNKNOWN;
    uint64_t v = (uint64_t)a * b / c;
    return v >= UNKNOWN ? UNKNOWN : (uint32_t)v;
}

/*
 * The rate as a positive number. ACPI says it is never negative, but some
 * firmware reports a discharge as a negative 32-bit value: take its
 * magnitude. (Not 16-bit ones: 0x8000 mW is a real 32.8 W, which a
 * gaming laptop draws.)
 */
static uint32_t positive_rate(uint32_t rate)
{
    if (!known(rate))
        return UNKNOWN;
    /* Unsigned arithmetic: negating 0x80000000 as an int32_t overflows
     * (undefined behaviour, G6); 0u - rate is the same magnitude for
     * every other value, and 0x80000000 for that one. */
    if (rate & 0x80000000u)
        return 0u - rate;
    return rate;
}

/* An energy in the firmware's unit, as mWh (mW): mAh x V. */
static uint32_t to_mwh(uint32_t value, uint32_t unit, uint32_t volts_mv)
{
    if (!known(value))
        return UNKNOWN;
    if (unit == 0)
        return value;
    return muldiv(value, volts_mv, 1000);
}

#define MINUTES_MAX (100u * 60u)        /* more than 100 hours: not believed */

void battery_compute(const struct battery_raw *raw, bool ac, struct hwinfo_battery *out)
{
    out->flags = 0;
    out->state = HWINFO_POWER_STATE_NONE;
    out->percent = out->minutes = UNKNOWN;
    out->remaining_mwh = out->full_mwh = out->design_mwh = UNKNOWN;
    out->warning_mwh = out->low_mwh = out->rate_mw = out->voltage_mv = UNKNOWN;
    out->design_voltage_mv = out->wear = out->cycles = UNKNOWN;
    out->raw_state = UNKNOWN;
    memset(out->model, 0, sizeof out->model);
    memset(out->serial, 0, sizeof out->serial);
    memset(out->technology, 0, sizeof out->technology);
    memset(out->manufacturer, 0, sizeof out->manufacturer);
    if (!raw->present)
        return;
    out->flags |= HWINFO_BAT_PRESENT;

    uint32_t unit = raw->have_info ? raw->unit : 0;
    bool ma = raw->have_info && unit == 1;
    if (raw->have_info) {
        out->flags |= raw->bix ? HWINFO_BAT_BIX : HWINFO_BAT_BIF;
        if (ma)
            out->flags |= HWINFO_BAT_UNIT_MA;
        strlcpy(out->model, raw->model, sizeof out->model);
        strlcpy(out->serial, raw->serial, sizeof out->serial);
        strlcpy(out->technology, raw->technology, sizeof out->technology);
        strlcpy(out->manufacturer, raw->manufacturer, sizeof out->manufacturer);
        out->cycles = raw->cycles;
        /* Some firmware says 0 cycles for "doesn't count". Kept: 0 is
         * also what a new battery has. */
        if (known(raw->design_voltage) && raw->design_voltage > 0)
            out->design_voltage_mv = raw->design_voltage;
    }
    if (raw->status_failed)
        out->flags |= HWINFO_BAT_READ_FAILED;
    if (!raw->have_status)
        return;

    /* The voltage that turns mAh into mWh: the design one, else now. */
    uint32_t volts = known(out->design_voltage_mv) ? out->design_voltage_mv : UNKNOWN;
    if (known(raw->voltage) && raw->voltage > 0) {
        out->voltage_mv = raw->voltage;
        if (!known(volts))
            volts = raw->voltage;
    }
    uint32_t rate = positive_rate(raw->rate);
    uint32_t remaining = raw->remaining;
    uint32_t full = raw->have_info ? raw->full : UNKNOWN;
    uint32_t design = raw->have_info ? raw->design : UNKNOWN;
    if (known(full) && full == 0)
        full = UNKNOWN;
    if (known(design) && design == 0)
        design = UNKNOWN;
    /* Without a full-charge capacity, the design one is the best guess. */
    uint32_t whole = known(full) ? full : design;

    out->remaining_mwh = to_mwh(remaining, unit, volts);
    out->full_mwh = to_mwh(full, unit, volts);
    out->design_mwh = to_mwh(design, unit, volts);
    out->rate_mw = to_mwh(rate, unit, volts);
    if (raw->have_info) {
        out->warning_mwh = to_mwh(raw->warning, unit, volts);
        out->low_mwh = to_mwh(raw->low, unit, volts);
    }

    /* The percentage: a ratio of the firmware's own numbers. */
    if (known(remaining) && known(whole)) {
        uint32_t tenths = muldiv(remaining, 1000, whole);
        out->percent = tenths > 1000 ? 1000 : tenths;
    }
    /* The wear: how much of the design capacity is gone. */
    if (known(full) && known(design))
        out->wear = full >= design ? 0 : muldiv(design - full, 1000, design);

    /* The firmware's low level is its critical one; one that is more than
     * a tenth of the battery is not believed (it would shut down early). */
    if (raw->have_info && known(raw->low) && known(remaining) && known(whole) &&
        (uint64_t)raw->low * 10 <= whole && remaining <= raw->low)
        out->flags |= HWINFO_BAT_BELOW_LOW;

    out->raw_state = raw->state;
    uint32_t s = known(raw->state) ? raw->state : 0;
    if (s & 4)
        out->flags |= HWINFO_BAT_CRITICAL;
    if ((s & 1) && !(s & 2)) {
        out->flags |= HWINFO_BAT_DISCHARGING;
        out->state = HWINFO_POWER_STATE_DISCHARGING;
        if (known(remaining) && known(rate) && rate > 0)
            out->minutes = muldiv(remaining, 60, rate);
    } else if (s & 2) {
        out->flags |= HWINFO_BAT_CHARGING;
        out->state = HWINFO_POWER_STATE_CHARGING;
        if (known(remaining) && known(whole) && known(rate) && rate > 0)
            out->minutes = remaining >= whole ? 0 : muldiv(whole - remaining, 60, rate);
    } else {
        /* Neither: full, or plugged in and held (a charge limit). Without
         * AC and without a percentage, "full" is the firmware's word. */
        bool nearly_full = !known(out->percent) || out->percent >= 950;
        out->state = nearly_full || !ac ? HWINFO_POWER_STATE_FULL : HWINFO_POWER_STATE_IDLE;
    }
    if (known(out->minutes) && out->minutes > MINUTES_MAX)
        out->minutes = UNKNOWN;
}

void battery_total(struct hwinfo_power *p)
{
    uint64_t remaining = 0, whole = 0, rate = 0, tenths_sum = 0;
    uint32_t present = 0, with_energy = 0, with_percent = 0;
    bool discharging = false, charging = false, idle = false;
    for (uint32_t i = 0; i < p->battery_count && i < HWINFO_BATTERIES_MAX; i++) {
        const struct hwinfo_battery *b = &p->batteries[i];
        if (!(b->flags & HWINFO_BAT_PRESENT) || b->state == HWINFO_POWER_STATE_NONE)
            continue;
        present++;
        discharging |= b->state == HWINFO_POWER_STATE_DISCHARGING;
        charging |= b->state == HWINFO_POWER_STATE_CHARGING;
        idle |= b->state == HWINFO_POWER_STATE_IDLE;
        if (known(b->percent)) {
            with_percent++;
            tenths_sum += b->percent;
        }
        uint32_t w = known(b->full_mwh) ? b->full_mwh : b->design_mwh;
        if (known(b->remaining_mwh) && known(w) && w > 0) {
            with_energy++;
            remaining += b->remaining_mwh;
            whole += w;
            if (known(b->rate_mw))
                rate += b->rate_mw;
        }
    }
    p->state = present == 0  ? HWINFO_POWER_STATE_NONE
             : discharging   ? HWINFO_POWER_STATE_DISCHARGING
             : charging      ? HWINFO_POWER_STATE_CHARGING
             : idle          ? HWINFO_POWER_STATE_IDLE : HWINFO_POWER_STATE_FULL;
    p->percent = p->minutes = UNKNOWN;
    if (present == 0)
        return;
    if (present == 1) {
        for (uint32_t i = 0; i < p->battery_count && i < HWINFO_BATTERIES_MAX; i++)
            if ((p->batteries[i].flags & HWINFO_BAT_PRESENT) &&
                p->batteries[i].state != HWINFO_POWER_STATE_NONE) {
                p->percent = p->batteries[i].percent;
                p->minutes = p->batteries[i].minutes;
            }
        return;
    }
    /* Two: weighed by energy when both have one, else the average. */
    if (with_energy == present) {
        p->percent = (uint32_t)(remaining * 1000 / whole);
        if (p->percent > 1000)
            p->percent = 1000;
        if (rate > 0 && p->state == HWINFO_POWER_STATE_DISCHARGING) {
            uint64_t m = remaining * 60 / rate;
            p->minutes = m > MINUTES_MAX ? UNKNOWN : (uint32_t)m;
        } else if (rate > 0 && p->state == HWINFO_POWER_STATE_CHARGING) {
            uint64_t m = (whole > remaining ? whole - remaining : 0) * 60 / rate;
            p->minutes = m > MINUTES_MAX ? UNKNOWN : (uint32_t)m;
        }
    } else if (with_percent == present) {
        p->percent = (uint32_t)(tenths_sum / present);
    }
}

/* ---- the low-battery policy -------------------------------------------------- */

enum battery_action battery_policy_step(struct battery_policy *p, const struct battery_input *in,
                                        uint64_t now_ms)
{
    /* Re-arm what the charge has risen back above (by the margin). */
    if (in->known) {
        if (in->percent > BATTERY_WARN_LOW + BATTERY_REARM_MARGIN)
            p->warned &= ~BATTERY_WARNED_LOW;
        if (in->percent > BATTERY_WARN_VERY_LOW + BATTERY_REARM_MARGIN)
            p->warned &= ~BATTERY_WARNED_VERY_LOW;
    }
    if (!in->discharging) {
        /* On AC (or charging, or full): nothing to warn about. */
        p->empty_since = 0;
        if (p->warning != HWINFO_POWER_WARN_NONE && p->warning != HWINFO_POWER_WARN_EMPTY) {
            p->warning = HWINFO_POWER_WARN_NONE;
            p->sequence++;
            return BATTERY_CANCEL;
        }
        return BATTERY_NOTHING;
    }
    bool empty = in->critical || (in->known && in->percent <= BATTERY_SHUTDOWN_AT);
    if (empty) {
        if (p->warning == HWINFO_POWER_WARN_EMPTY)
            return BATTERY_NOTHING;             /* already shutting down */
        if (p->empty_since == 0) {
            p->empty_since = now_ms;
            return BATTERY_CONFIRM;
        }
        if (now_ms - p->empty_since < (p->confirm_ms ? p->confirm_ms : BATTERY_CONFIRM_MS))
            return BATTERY_CONFIRM;
        p->warning = HWINFO_POWER_WARN_EMPTY;
        p->warned |= BATTERY_WARNED_LOW | BATTERY_WARNED_VERY_LOW;
        p->sequence++;
        return BATTERY_SHUT_DOWN;
    }
    p->empty_since = 0;
    if (!in->known)
        return BATTERY_NOTHING;
    if (in->percent <= BATTERY_WARN_VERY_LOW) {
        if (p->warned & BATTERY_WARNED_VERY_LOW)
            return BATTERY_NOTHING;
        /* Straight to 5 % (a battery that fell fast): the 10 % one is
         * implied. */
        p->warned |= BATTERY_WARNED_VERY_LOW | BATTERY_WARNED_LOW;
        p->warning = HWINFO_POWER_WARN_VERY_LOW;
        p->sequence++;
        return BATTERY_WARN;
    }
    if (in->percent <= BATTERY_WARN_LOW) {
        if (p->warned & BATTERY_WARNED_LOW)
            return BATTERY_NOTHING;
        p->warned |= BATTERY_WARNED_LOW;
        p->warning = HWINFO_POWER_WARN_LOW;
        p->sequence++;
        return BATTERY_WARN;
    }
    return BATTERY_NOTHING;
}
