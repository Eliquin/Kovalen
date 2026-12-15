/*
 * fuzz_power.c - fuzz the power kit's model (src/drivers/power/
 * power_model.c) with what devices and firmware hand it.
 *
 * Configuration space comes from any PCI function on the machine - a
 * broken one, one half gone, one whose capability list loops - and the
 * battery's numbers from the firmware's _BST. Input format: a mode byte,
 * then
 *   mode 0  up to 256 bytes of configuration space (zeros after): the
 *           decoder must never read past it, never loop, and keep every
 *           field in its range
 *   mode 1  battery readings, 12 bytes each (flags, rate, remaining,
 *           the time since the last one): the meter's sums may never
 *           exceed what the readings allow
 *   mode 2  RAPL register reads, 6 bytes each (raw, time step): the
 *           64-bit total is the sum of the modular differences
 *   mode 3  share and limits on raw 64-bit numbers
 * Every input is a buffer of exactly its size (ASan catches a byte past).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/power/power_model.h"

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

struct space {
    uint8_t bytes[256];
    unsigned reads;
};

static bool read_cfg(void *ctx, uint8_t offset, uint32_t *value)
{
    struct space *s = ctx;
    if (offset & 3)
        abort();                        /* the decoder asks aligned words only */
    if (++s->reads > 4 + 3 * 48 + 8)
        abort();                        /* the walk is bounded */
    *value = le32(&s->bytes[offset]);
    return true;
}

static void config_space(const uint8_t *data, size_t size)
{
    struct space s;
    memset(&s, 0, sizeof s);
    memcpy(s.bytes, data, size < sizeof s.bytes ? size : sizeof s.bytes);
    struct hwinfo_devpower_fn f;
    memset(&f, 0x5A, sizeof f);
    bool ok = power_decode_function(read_cfg, &s, &f);
    if (!ok && f.status != HWINFO_DEVPOWER_GONE)
        abort();
    if (ok && f.status != HWINFO_DEVPOWER_READ)
        abort();
    if (!ok)
        return;
    if (f.d_state > 3 && f.d_state != 0xFF)
        abort();
    if ((f.d_state == 0xFF) != !(f.pm_flags & HWINFO_PM_CAP))
        abort();
    if (f.aspm_support > 3 || f.aspm_control > 3 || f.link_width > 63 || f.max_width > 63 ||
        f.link_speed > 15 || f.max_speed > 15)
        abort();
    if (!(f.link_flags & HWINFO_LINK_PCIE) && (f.pcie_type != 0xFF || f.max_width != 0))
        abort();
    if ((f.link_flags & HWINFO_LINK_ACTIVE) && !(f.link_flags & HWINFO_LINK_ACTIVE_CAP))
        abort();
}

static void battery(const uint8_t *data, size_t size)
{
    struct power_battery b;
    power_battery_init(&b);
    uint64_t now = 0, records = 0;
    uint64_t first_ms = 0;
    for (size_t at = 0; at + 12 <= size; at += 12, records++) {
        const uint8_t *r = data + at;
        now += (uint64_t)(r[9] | r[10] << 8 | r[11] << 16) * 7;    /* up to ~32 min steps */
        struct power_battery_sample s = {
            .present = (r[0] & 1) != 0, .discharging = (r[0] & 2) != 0,
            .rate_mw = (r[0] & 4) ? HWINFO_POWER_UNKNOWN : le32(r + 1),
            .remaining_mwh = (r[0] & 8) ? HWINFO_POWER_UNKNOWN : le32(r + 5),
            .read_ms = (r[0] & 16) ? 0 : now, .poll_ms = 30000,
        };
        if (records == 0)
            first_ms = now;
        power_battery_feed(&b, &s);
        const struct hwinfo_battery_meter *m = &b.meter;
        uint64_t elapsed = now - first_ms;
        if (m->integrated_ms > elapsed || m->capacity_ms > elapsed)
            abort();
        if (m->samples > records + 1)
            abort();
        /* Never more than the largest sane rate over the time integrated. */
        if (b.integrated_mw_ms > (uint64_t)POWER_BATTERY_MAX_RATE_MW * m->integrated_ms)
            abort();
        if (m->capacity_drop_mwh > (uint64_t)POWER_BATTERY_MAX_MWH * (records + 1))
            abort();
        if (m->rate_min_mw != HWINFO_POWER_UNKNOWN &&
            (m->rate_max_mw == HWINFO_POWER_UNKNOWN || m->rate_min_mw > m->rate_max_mw ||
             m->rate_max_mw > POWER_BATTERY_MAX_RATE_MW))
            abort();
        if (m->rate_mw != HWINFO_POWER_UNKNOWN && m->rate_mw > POWER_BATTERY_MAX_RATE_MW)
            abort();
    }
}

static void counter(const uint8_t *data, size_t size)
{
    struct power_counter c;
    memset(&c, 0, sizeof c);
    uint64_t now = 1, expect = 0;
    uint32_t last = 0;
    bool started = false;
    for (size_t at = 0; at + 6 <= size; at += 6) {
        uint32_t raw = le32(data + at);
        uint16_t step = (uint16_t)(data[at + 4] | data[at + 5] << 8);
        now += step;
        power_counter_feed(&c, raw, now, 60000);
        if (started)
            expect += (uint32_t)(raw - last);
        started = true;
        last = raw;
        if (c.total != expect || c.last != raw)
            abort();
    }
}

static void numbers(const uint8_t *data, size_t size)
{
    if (size < 25)
        return;
    uint64_t e = le64(data), p = le64(data + 8), w = le64(data + 16);
    uint64_t a = power_share(e, p, w);
    if (a > e)
        abort();
    if (w != 0 && p <= w && a + power_share(e, w - p, w) > e)
        abort();
    uint32_t shift = data[24] & 0x3F;
    (void)power_units_to_uj(e, shift);
    (void)power_wrap_ms(shift, p);      /* UBSan: no overflowing shift */
    uint32_t limit = power_pc_limit(e, (data[24] & 0x40) != 0);
    if (limit != HWINFO_PC_LIMIT_UNKNOWN && limit > 10)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    uint8_t *copy = malloc(size - 1 ? size - 1 : 1);
    if (copy == NULL)
        return 0;
    memcpy(copy, data + 1, size - 1);
    switch (data[0] & 3) {
    case 0: config_space(copy, size - 1); break;
    case 1: battery(copy, size - 1); break;
    case 2: counter(copy, size - 1); break;
    case 3: numbers(copy, size - 1); break;
    }
    free(copy);
    return 0;
}
