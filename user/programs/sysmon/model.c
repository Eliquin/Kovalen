/*
 * model.c - the System Monitor's arithmetic. See sysmon.h.
 *
 * Nothing here calls the kernel or draws: every function takes numbers
 * and gives numbers or text, so `sysmon --selftest` can check them all.
 *
 * WHERE THE FORMULAS COME FROM
 * Intel's Software Developer's Manual, volume 4 (model-specific
 * registers) and volume 3 chapter 15 (power and thermal management):
 *   IA32_THERM_STATUS (0x19C), IA32_PACKAGE_THERM_STATUS (0x1B1):
 *       bit 31 "reading valid", bits 22:16 the digital readout - how
 *       many degrees BELOW TjMax the sensor is. So temperature =
 *       TjMax - readout, and without TjMax there is no temperature.
 *   MSR_TEMPERATURE_TARGET (0x1A2): bits 23:16 TjMax, bits 29:24 the
 *       TCC activation offset (throttling starts that much below TjMax).
 *   IA32_PERF_STATUS (0x198): bits 15:8 the current ratio (x 100 MHz
 *       bus clock on every Core processor since Sandy Bridge), bits 47:32
 *       the core voltage in 1/8192 V.
 *   IA32_MPERF (0xE7) counts at the TSC rate while the core is awake,
 *   IA32_APERF (0xE8) at its actual clock: APERF/MPERF x TSC rate is the
 *       average clock while awake; APERF per second is the effective
 *       clock, sleep included.
 *   MSR_RAPL_POWER_UNIT (0x606): power in 1/2^(bits 3:0) W, energy in
 *       1/2^(bits 12:8) J. The energy counters are 32 bits and wrap.
 *   MSR_PKG_POWER_LIMIT (0x610): PL1 bits 14:0 (enabled bit 15), PL2
 *       bits 46:32 (enabled bit 47), in power units.
 *   MSR_PLATFORM_INFO (0xCE): bits 15:8 base ratio, 47:40 lowest ratio.
 *   MSR_TURBO_RATIO_LIMIT (0x1AD): byte 0 = the 1-core turbo ratio.
 */
#include <stdarg.h>
#include "sysmon.h"

/* ------------------------------------------------------------- units -- */

/* Temperatures are kept in milli-degrees Celsius everywhere (sensors,
 * ranges, history) and turned into the person's unit (Settings > Region,
 * K481) only as text, here. */
static unsigned temperature_unit_v = SYSTEM_TEMP_CELSIUS;
/* Read by the sampler thread too (sample.c's range texts): atomic. */
#define temperature_unit __atomic_load_n(&temperature_unit_v, __ATOMIC_RELAXED)

void units_set_temperature(unsigned unit)
{
    __atomic_store_n(&temperature_unit_v, unit == SYSTEM_TEMP_FAHRENHEIT
                     ? SYSTEM_TEMP_FAHRENHEIT : SYSTEM_TEMP_CELSIUS, __ATOMIC_RELAXED);
}

unsigned units_temperature(void)
{
    return temperature_unit;
}

/* milli-degrees Celsius -> the person's unit (a reading, not a difference). */
static int64_t temperature_milli(int64_t milli_c)
{
    if (temperature_unit != SYSTEM_TEMP_FAHRENHEIT)
        return milli_c;
    if (milli_c > INT64_MAX / 9 || milli_c < INT64_MIN / 9)
        return milli_c;                 /* nonsense in, unchanged out */
    return milli_c * 9 / 5 + 32000;
}

void format_temperature(int64_t celsius, bool difference, char *out, size_t size)
{
    unsigned unit = temperature_unit;   /* one reading for the number and the sign */
    int64_t v = celsius;
    if (unit == SYSTEM_TEMP_FAHRENHEIT && celsius > -1000000 && celsius < 1000000)
        v = difference ? celsius * 9 / 5 : celsius * 9 / 5 + 32;
    snprintf(out, size, "%ld %s", (long)v, system_temperature_symbol(unit));
}

const char *unit_symbol(enum unit u)
{
    switch (u) {
    case UNIT_CELSIUS:          return system_temperature_symbol(temperature_unit);
    case UNIT_MHZ:              return "MHz";
    case UNIT_VOLT:             return "V";
    case UNIT_WATT:             return "W";
    case UNIT_PERCENT:          return "%";
    case UNIT_PER_SECOND:       return "/s";
    case UNIT_HOURS:            return "h";
    case UNIT_MINUTES:          return "min";
    case UNIT_BYTES:            return "B";
    case UNIT_BYTES_PER_SECOND: return "B/s";
    case UNIT_DBM:              return "dBm";
    case UNIT_MILLISECONDS:     return "ms";
    default:                    return "";
    }
}

/* milli -> "123.4" with `decimals` (0-3) digits, rounded half away. */
static void fixed(int64_t milli, int decimals, char *out, size_t size)
{
    static const int64_t div[4] = { 1000, 100, 10, 1 };
    bool negative = milli < 0;
    uint64_t m = negative ? (uint64_t)0 - (uint64_t)milli : (uint64_t)milli;
    uint64_t step = (uint64_t)div[decimals];
    uint64_t scaled = (m + step / 2) / step;            /* in 10^-decimals */
    uint64_t pow = 1;
    for (int i = 0; i < decimals; i++)
        pow *= 10;
    uint64_t whole = scaled / pow, frac = scaled % pow;
    if (scaled == 0)
        negative = false;               /* no "-0.0" */
    if (decimals == 0)
        snprintf(out, size, "%s%lu", negative ? "-" : "", whole);
    else
        snprintf(out, size, "%s%lu.%0*lu", negative ? "-" : "", whole, decimals, frac);
}

/* 1234567 -> "1,234,567". */
static void grouped(uint64_t v, char *out, size_t size)
{
    char digits[32];
    snprintf(digits, sizeof digits, "%lu", v);
    size_t n = strlen(digits), o = 0;
    for (size_t i = 0; i < n && o + 2 < size; i++) {
        out[o++] = digits[i];
        size_t left = n - 1 - i;
        if (left > 0 && left % 3 == 0)
            out[o++] = ',';
    }
    out[o < size ? o : size - 1] = '\0';
}

void format_bytes(uint64_t bytes, char *out, size_t size)
{
    static const char *const names[] = { "B", "KiB", "MiB", "GiB", "TiB", "PiB" };
    if (bytes < 1024) {
        snprintf(out, size, "%lu B", bytes);
        return;
    }
    int k = 0;
    uint64_t unit = 1;
    while (k < 5 && bytes / unit >= 1024) {
        unit *= 1024;
        k++;
    }
    /* One decimal: tenths of the unit, rounded. */
    uint64_t tenths = (bytes * 10 + unit / 2) / unit;
    if (bytes > UINT64_MAX / 10)
        tenths = bytes / (unit / 10);
    snprintf(out, size, "%lu.%lu %s", tenths / 10, tenths % 10, names[k]);
}

void format_value(enum unit u, int64_t milli, char *out, size_t size)
{
    char number[40];
    switch (u) {
    case UNIT_CELSIUS:
        fixed(temperature_milli(milli), 1, number, sizeof number);
        snprintf(out, size, "%s %s", number, unit_symbol(u));
        return;
    case UNIT_PERCENT:
    case UNIT_MILLISECONDS:
        fixed(milli, 1, number, sizeof number);
        snprintf(out, size, "%s %s", number, unit_symbol(u));
        return;
    case UNIT_VOLT:
        fixed(milli, 3, number, sizeof number);
        snprintf(out, size, "%s V", number);
        return;
    case UNIT_WATT:
        fixed(milli, 2, number, sizeof number);
        snprintf(out, size, "%s W", number);
        return;
    case UNIT_MHZ:
    case UNIT_HOURS:
    case UNIT_MINUTES:
    case UNIT_DBM:
        fixed(milli, 0, number, sizeof number);
        snprintf(out, size, "%s %s", number, unit_symbol(u));
        return;
    case UNIT_PER_SECOND:
        grouped((uint64_t)(milli < 0 ? 0 : (milli + 500) / 1000), number, sizeof number);
        snprintf(out, size, "%s /s", number);
        return;
    case UNIT_BYTES:
        format_bytes((uint64_t)(milli < 0 ? 0 : milli / 1000), out, size);
        return;
    case UNIT_BYTES_PER_SECOND:
        format_bytes((uint64_t)(milli < 0 ? 0 : milli / 1000), number, sizeof number);
        snprintf(out, size, "%s/s", number);
        return;
    case UNIT_FLAG:
        snprintf(out, size, "%s", milli >= 2000 ? "Yes, now" : milli >= 1000 ? "Earlier" : "No");
        return;
    case UNIT_COUNT:
    case UNIT_NONE:
    default:
        grouped((uint64_t)(milli < 0 ? 0 : (milli + 500) / 1000), out, size);
        return;
    }
}

const char *status_name(enum status s)
{
    switch (s) {
    case STATUS_OK:   return "OK";
    case STATUS_WARN: return "Near limit";
    case STATUS_BAD:  return "Out of range";
    default:          return "No limit";
    }
}

const char *status_key(enum status s)
{
    switch (s) {
    case STATUS_OK:   return "ok";
    case STATUS_WARN: return "near_limit";
    case STATUS_BAD:  return "out_of_range";
    default:          return "no_limit";
    }
}

/* -------------------------------------------------------------- ranges -- */

void range_set(struct range *r, uint32_t flags, int64_t low, int64_t high, const char *source)
{
    r->flags = flags;
    r->low = low;
    r->high = high;
    strlcpy(r->source, source != NULL ? source : "", sizeof r->source);
}

void format_range(const struct range *r, enum unit u, char *out, size_t size)
{
    char a[40], b[40];
    if (u == UNIT_FLAG) {
        snprintf(out, size, "%s", r->flags ? "No" : "");
        return;
    }
    if ((r->flags & RANGE_LOW) && (r->flags & RANGE_HIGH)) {
        format_value(u, r->low, a, sizeof a);
        format_value(u, r->high, b, sizeof b);
        /* "0.500 - 1.520 V": the unit once, at the end. */
        const char *sym = unit_symbol(u);
        size_t al = strlen(a), sl = strlen(sym);
        if (sl > 0 && al > sl + 1 && strcmp(a + al - sl, sym) == 0)
            a[al - sl - 1] = '\0';
        snprintf(out, size, "%s - %s", a, b);
    } else if (r->flags & RANGE_HIGH) {
        format_value(u, r->high, b, sizeof b);
        snprintf(out, size, r->high == 0 && u != UNIT_CELSIUS ? "%s" : "up to %s", b);
    } else if (r->flags & RANGE_LOW) {
        format_value(u, r->low, a, sizeof a);
        snprintf(out, size, "at least %s", a);
    } else if (size > 0) {
        out[0] = '\0';
    }
}

static int64_t abs64(int64_t v)
{
    return v < 0 ? -v : v;
}

enum status classify(const struct range *r, enum unit u, bool valid, int64_t value,
                     unsigned margin_percent)
{
    if (!valid)
        return STATUS_NONE;
    if (u == UNIT_FLAG)                 /* "expected: no" */
        return value >= 2000 ? STATUS_BAD : value >= 1000 ? STATUS_WARN : STATUS_OK;
    if (!(r->flags & (RANGE_LOW | RANGE_HIGH)))
        return STATUS_NONE;
    if ((r->flags & RANGE_HIGH) && value > r->high)
        return STATUS_BAD;
    if ((r->flags & RANGE_LOW) && value < r->low)
        return STATUS_BAD;
    /* The amber band: margin % of the range's width, or of the bound's
     * own size when only one bound is known. */
    int64_t width = (r->flags & RANGE_LOW) && (r->flags & RANGE_HIGH) ? r->high - r->low : 0;
    if ((r->flags & RANGE_WARN_HIGH) && (r->flags & RANGE_HIGH)) {
        int64_t m = (width > 0 ? width : abs64(r->high)) / 100 * (int64_t)margin_percent;
        if (m > 0 && value >= r->high - m)
            return STATUS_WARN;
    }
    if ((r->flags & RANGE_WARN_LOW) && (r->flags & RANGE_LOW)) {
        int64_t m = (width > 0 ? width : abs64(r->low)) / 100 * (int64_t)margin_percent;
        if (m > 0 && value <= r->low + m)
            return STATUS_WARN;
    }
    return STATUS_OK;
}

/* ---------------------------------------------------------- statistics -- */

void stats_reset(struct stats *s)
{
    s->min = INT64_MAX;
    s->max = INT64_MIN;
    s->sum = 0.0;
    s->count = 0;
}

void stats_add(struct stats *s, int64_t value)
{
    if (value < s->min)
        s->min = value;
    if (value > s->max)
        s->max = value;
    s->sum += (double)value;
    s->count++;
}

int64_t stats_average(const struct stats *s)
{
    if (s->count == 0)
        return 0;
    double avg = s->sum / (double)s->count;
    return (int64_t)(avg < 0 ? avg - 0.5 : avg + 0.5);
}

/* --------------------------------------------------------------- rings -- */

void ring_clear(struct ring *r)
{
    r->next = 0;
    r->count = 0;
}

void ring_push(struct ring *r, int64_t value)
{
    r->values[r->next] = value;
    r->next = (r->next + 1) % RING_LENGTH;
    if (r->count < RING_LENGTH)
        r->count++;
}

int64_t ring_get(const struct ring *r, uint32_t i)
{
    if (i >= r->count)
        return VALUE_INVALID;
    uint32_t oldest = (r->next + RING_LENGTH - r->count) % RING_LENGTH;
    return r->values[(oldest + i) % RING_LENGTH];
}

uint32_t ring_tail(const struct ring *r, int64_t *out, uint32_t max)
{
    uint32_t n = r->count < max ? r->count : max;
    for (uint32_t i = 0; i < n; i++)
        out[i] = ring_get(r, r->count - n + i);
    return n;
}

/* -------------------------------------------------------- the registers -- */

void cpu_layout_text(const struct hwinfo_cpu *c, char *out, size_t size)
{
    if (size == 0)
        return;
    out[0] = '\0';
    if (c->physical_cores == 0)
        return;
    char kinds[48] = "";
    if (c->performance_cores + c->efficient_cores > 0)
        snprintf(kinds, sizeof kinds, " (%u performance, %u efficient)", c->performance_cores,
                 c->efficient_cores);
    snprintf(out, size, "%u core%s%s, %u thread%s", c->physical_cores,
             c->physical_cores == 1 ? "" : "s", kinds, c->cpus, c->cpus == 1 ? "" : "s");
    if (c->packages > 1) {
        size_t n = strlen(out);
        snprintf(out + n, size - n, " in %u packages", c->packages);
    }
}

void core_name(const struct hwinfo_cpu *c, const struct hwinfo_core *core, char *out,
               size_t size)
{
    const char *kind = core->core_type == HWINFO_CORE_TYPE_PERFORMANCE ? " (P-core)"
                     : core->core_type == HWINFO_CORE_TYPE_EFFICIENT   ? " (E-core)" : "";
    if (c->packages > 1)
        snprintf(out, size, "Package %u core %u%s", core->package, core->core, kind);
    else
        snprintf(out, size, "Core %u%s", core->core, kind);
}

bool cpu_tjmax(const struct hwinfo_cpu *c, int *tjmax, int *offset)
{
    if (!(c->msr_valid & HWINFO_MSR_TEMP_TARGET))
        return false;
    int t = (int)((c->temperature_target >> 16) & 0xFF);
    if (t < 50 || t > 130)
        return false;                   /* not a believable TjMax */
    *tjmax = t;
    *offset = (int)((c->temperature_target >> 24) & 0x3F);
    return true;
}

bool therm_celsius_milli(uint64_t therm, int tjmax, int64_t *out)
{
    if (!(therm & (1ull << 31)) || tjmax <= 0)
        return false;
    int readout = (int)((therm >> 16) & 0x7F);
    *out = (int64_t)(tjmax - readout) * 1000;
    return true;
}

int64_t perf_status_millivolts(uint64_t perf_status)
{
    uint64_t raw = (perf_status >> 32) & 0xFFFF;
    return (int64_t)((raw * 1000 + 4096) / 8192);
}

int64_t perf_status_mhz_milli(uint64_t perf_status)
{
    return (int64_t)((perf_status >> 8) & 0xFF) * 100 * 1000;
}

bool clock_effective_milli(uint64_t aperf0, uint64_t aperf1, uint64_t tsc0, uint64_t tsc1,
                           uint64_t tsc_hz, int64_t *out)
{
    if (aperf1 < aperf0 || tsc1 <= tsc0 || tsc_hz == 0)
        return false;
    /* cycles / seconds = d_aperf / (d_tsc / tsc_hz); in kHz (= milli-MHz)
     * = d_aperf * (tsc_hz / 1000) / d_tsc, which stays inside 64 bits for
     * any interval the sampler uses. */
    uint64_t da = aperf1 - aperf0, dt = tsc1 - tsc0;
    uint64_t khz_rate = tsc_hz / 1000;
    if (da > UINT64_MAX / (khz_rate ? khz_rate : 1))
        return false;
    *out = (int64_t)(da * khz_rate / dt);
    return true;
}

bool cstate_share_milli(uint64_t residency0_us, uint64_t residency1_us, uint64_t interval_us,
                        uint32_t cpus, int64_t *out)
{
    if (residency1_us < residency0_us || interval_us == 0 || cpus == 0)
        return false;
    uint64_t d = residency1_us - residency0_us;
    uint64_t whole = interval_us * cpus;                /* us of processor time */
    uint64_t milli = d >= whole ? 100000 : d * 100000 / whole;
    *out = (int64_t)milli;
    return true;
}

uint64_t power_idle_moment_us(uint32_t version, uint64_t sampled_us, uint64_t own_ms)
{
    return version >= 3 ? sampled_us : own_ms * 1000;
}

const char *cpu_profile_name(uint32_t profile)
{
    switch (profile) {
    case HWINFO_PROFILE_SAVER:       return "Power saver";
    case HWINFO_PROFILE_PERFORMANCE: return "Performance";
    default:                         return "Balanced";
    }
}

bool clock_active_milli(uint64_t aperf0, uint64_t aperf1, uint64_t mperf0, uint64_t mperf1,
                        uint64_t tsc_hz, int64_t *out)
{
    if (aperf1 < aperf0 || mperf1 <= mperf0 || tsc_hz == 0)
        return false;
    uint64_t da = aperf1 - aperf0, dm = mperf1 - mperf0;
    uint64_t khz_rate = tsc_hz / 1000;
    if (da > UINT64_MAX / (khz_rate ? khz_rate : 1))
        return false;
    *out = (int64_t)(da * khz_rate / dm);
    return true;
}

bool rapl_milliwatts(uint64_t rapl_unit, uint64_t energy0, uint64_t energy1,
                     uint64_t tsc0, uint64_t tsc1, uint64_t tsc_hz, int64_t *out)
{
    if (tsc1 <= tsc0 || tsc_hz == 0)
        return false;
    unsigned esu = (unsigned)((rapl_unit >> 8) & 0x1F);
    uint64_t de = (uint32_t)((uint32_t)energy1 - (uint32_t)energy0);    /* wraps */
    uint64_t dt = tsc1 - tsc0;
    if (dt > UINT64_MAX / 1000000)
        return false;
    uint64_t us = dt * 1000000 / tsc_hz;
    if (us == 0)
        return false;
    /* mW = (de / 2^esu J) / (us / 1e6 s) * 1000 = (de * 1e6 >> esu) * 1000 / us */
    uint64_t microjoules = (de * 1000000ull) >> esu;
    *out = (int64_t)(microjoules * 1000 / us);
    return true;
}

static int64_t power_units_mw(uint64_t rapl_unit, uint64_t raw)
{
    unsigned pu = (unsigned)(rapl_unit & 0xF);
    return (int64_t)((raw * 1000) >> pu);
}

void rapl_limits(uint64_t rapl_unit, uint64_t limit, int64_t *pl1, bool *pl1_on,
                 int64_t *pl2, bool *pl2_on)
{
    *pl1 = power_units_mw(rapl_unit, limit & 0x7FFF);
    *pl1_on = (limit >> 15) & 1;
    *pl2 = power_units_mw(rapl_unit, (limit >> 32) & 0x7FFF);
    *pl2_on = (limit >> 47) & 1;
}

int64_t rapl_tdp(uint64_t rapl_unit, uint64_t power_info)
{
    return power_units_mw(rapl_unit, power_info & 0x7FFF);
}

unsigned ratio_base(uint64_t platform_info)
{
    return (unsigned)((platform_info >> 8) & 0xFF);
}

unsigned ratio_min(uint64_t platform_info)
{
    return (unsigned)((platform_info >> 40) & 0xFF);
}

unsigned ratio_turbo_1core(uint64_t turbo_ratio_limit)
{
    return (unsigned)(turbo_ratio_limit & 0xFF);
}

int64_t load_percent_milli(uint64_t total0, uint64_t idle0, uint64_t total1, uint64_t idle1)
{
    if (total1 <= total0)
        return 0;
    uint64_t total = total1 - total0;
    uint64_t idle = idle1 >= idle0 ? idle1 - idle0 : 0;
    if (idle > total)
        idle = total;
    return (int64_t)((total - idle) * 100000 / total);
}

int flag_state(uint64_t reg, unsigned status_bit)
{
    if (reg & (1ull << status_bit))
        return 2;
    if (reg & (1ull << (status_bit + 1)))
        return 1;                       /* the sticky log bit */
    return 0;
}

void perf_limit_names(uint64_t reasons, bool logged, char *out, size_t size)
{
    static const struct { unsigned bit; const char *name; } names[] = {
        { 0, "PROCHOT" }, { 1, "thermal" }, { 4, "residency regulation" },
        { 5, "average thermal limit" }, { 6, "VR thermal alert" },
        { 7, "VR current (TDC)" }, { 8, "other (EDP)" }, { 10, "PL1 power limit" },
        { 11, "PL2 power limit" }, { 12, "multi-core turbo limit" },
        { 13, "turbo transition" },
    };
    size_t o = 0;
    if (size == 0)
        return;
    out[0] = '\0';
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        unsigned bit = names[i].bit + (logged ? 16 : 0);
        if (!(reasons & (1ull << bit)))
            continue;
        o += snprintf(out + o, o < size ? size - o : 0, "%s%s", o > 0 ? ", " : "",
                      names[i].name);
        if (o >= size)
            break;
    }
}

/* ------------------------------------------------- the kernel's answers -- */

void terminate(char *field, size_t size)
{
    if (size == 0)
        return;
    if (memchr(field, 0, size) == NULL)
        field[size - 1] = '\0';
}

bool answer_ok(long rc, void *answer, size_t size, char *why, size_t why_size)
{
    return answer_ok_version(rc, answer, size, 1, why, why_size);
}

bool answer_ok_version(long rc, void *answer, size_t size, uint32_t newest, char *why,
                       size_t why_size)
{
    struct hwinfo_header *h = answer;
    if (rc < 0) {
        snprintf(why, why_size, "%s", error_name((int)-rc));
        return false;
    }
    if ((size_t)rc < sizeof *h || (size_t)rc > size) {
        snprintf(why, why_size, "the kernel answered %ld bytes", rc);
        return false;
    }
    if (h->version < 1 || h->version > newest) {
        snprintf(why, why_size, "an unknown layout (version %u)", h->version);
        return false;
    }
    if (h->size < (uint32_t)rc) {
        snprintf(why, why_size, "the kernel's size %u is below what it wrote", h->size);
        return false;
    }
    /* An older kernel's shorter answer: what it did not write is zero. */
    if ((size_t)rc < size)
        memset((uint8_t *)answer + rc, 0, size - (size_t)rc);
    if (why_size > 0)
        why[0] = '\0';
    return true;
}

bool power_answer_ok(long rc, struct hwinfo_power *pw, char *why, size_t why_size)
{
    if (!answer_ok_version(rc, pw, sizeof *pw, HWINFO_POWER_NEWEST, why, why_size)) {
        memset(pw, 0, sizeof *pw);
        return false;
    }
    if (pw->battery_count > HWINFO_BATTERIES_MAX)
        pw->battery_count = HWINFO_BATTERIES_MAX;
    if (pw->cpu.cstate_count > HWINFO_CSTATES_MAX)
        pw->cpu.cstate_count = HWINFO_CSTATES_MAX;
    for (uint32_t i = 0; i < HWINFO_BATTERIES_MAX; i++) {
        struct hwinfo_battery *b = &pw->batteries[i];
        TERMINATE(b->path);
        TERMINATE(b->model);
        TERMINATE(b->serial);
        TERMINATE(b->technology);
        TERMINATE(b->manufacturer);
    }
    TERMINATE(pw->shutdown.asked_by);
    TERMINATE(pw->shutdown.waiting_for);
    return true;
}

void cpu_vector_text(const struct hwinfo_cpu *c, char *out, size_t size)
{
    if (size == 0)
        return;
    if (!(c->fpu_flags & HWINFO_FPU_REPORTED)) {
        snprintf(out, size, "not reported by this kernel");
        return;
    }
    if (!(c->fpu_flags & HWINFO_FPU_XSAVE)) {
        snprintf(out, size, "SSE only (fxsave, %u-byte state; %s)", c->fpu_state_size,
                 (c->fpu_flags & HWINFO_FPU_NOXSAVE) ? "XSAVE off: boot option noxsave"
                 : (c->features & HWINFO_FEATURE_XSAVE) ? "XSAVE not used"
                 : "the processor has no XSAVE");
        return;
    }
    bool avx = (c->xcr0 & 4) && (c->features & HWINFO_FEATURE_AVX);
    bool avx2 = avx && (c->features & HWINFO_FEATURE_AVX2);
    bool avx512 = (c->xcr0 & 0xE0) == 0xE0 && (c->features & HWINFO_FEATURE_AVX512F);
    snprintf(out, size, "%s (%s, %u-byte state, %u bytes a thread)",
             avx512 ? "SSE, AVX, AVX2, AVX-512" : avx2 ? "SSE, AVX, AVX2"
             : avx ? "SSE, AVX" : "SSE only",
             (c->fpu_flags & HWINFO_FPU_XSAVEOPT) ? "xsaveopt" : "xsave",
             c->fpu_state_size, c->fpu_thread_cost);
}

void cpu_answer_fix(struct hwinfo_cpu *c)
{
    TERMINATE(c->vendor);
    TERMINATE(c->brand);
    TERMINATE(c->hypervisor);
    if (c->core_count > HWINFO_CPUS_MAX)
        c->core_count = HWINFO_CPUS_MAX;
    if (c->answered > c->core_count)
        c->answered = c->core_count;
    c->msr_valid &= c->msr_tried;
}

void format_duration(uint64_t ms, char *out, size_t size)
{
    uint64_t s = ms / 1000;
    if (s < 60)
        snprintf(out, size, "%lu s", s);
    else if (s < 3600)
        snprintf(out, size, "%lu min %02lu s", s / 60, s % 60);
    else if (s < 86400)
        snprintf(out, size, "%lu h %02lu min", s / 3600, (s / 60) % 60);
    else
        snprintf(out, size, "%lu d %lu h", s / 86400, (s / 3600) % 24);
}

void format_mac(const uint8_t mac[6], bool masked, char *out, size_t size)
{
    bool zero = true;
    for (int i = 0; i < 6; i++)
        if (mac[i] != 0)
            zero = false;
    if (masked) {
        snprintf(out, size, "(root only)");
        return;
    }
    if (zero) {
        snprintf(out, size, "unknown");
        return;
    }
    snprintf(out, size, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
}

unsigned bit_count(uint64_t v)
{
    unsigned n = 0;
    for (; v != 0; v &= v - 1)          /* no libgcc here for __builtin_popcount */
        n++;
    return n;
}

/* ------------------------------------------------------------ services -- */

enum status service_state_status(uint8_t state)
{
    switch (state) {
    case INIT_STATE_READY:    return STATUS_OK;
    case INIT_STATE_STARTING:
    case INIT_STATE_STOPPING:
    case INIT_STATE_WAITING:  return STATUS_WARN;
    case INIT_STATE_FAILED:   return STATUS_BAD;
    default:                  return STATUS_NONE;
    }
}

void services_summary(const struct init_service_brief *list, uint32_t count, uint32_t total,
                      char *out, size_t size)
{
    /* In the order a person cares about: what runs, what broke, the rest. */
    static const uint8_t order[] = { INIT_STATE_READY, INIT_STATE_FAILED, INIT_STATE_STARTING,
                                     INIT_STATE_WAITING, INIT_STATE_STOPPING,
                                     INIT_STATE_STOPPED };
    if (size == 0)
        return;
    size_t used = snprintf(out, size, "%u service%s", total, total == 1 ? "" : "s");
    bool first = true;
    for (size_t k = 0; k < sizeof order / sizeof order[0] && used < size; k++) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < count; i++)
            n += list[i].state == order[k];
        if (n == 0)
            continue;
        used += snprintf(out + used, size - used, "%s%u %s", first ? ": " : ", ", n,
                         init_state_text(order[k]));
        first = false;
    }
    if (count < total && used < size)
        snprintf(out + used, size - used, " (%u of %u shown)", count, total);
}

/* -------------------------------------------------------------- drivers -- */

const char *driver_state_name(uint8_t state)
{
    switch (state) {
    case HWINFO_DRIVER_RUNNING: return "Running";
    case HWINFO_DRIVER_FAILED:  return "Failed";
    case HWINFO_DRIVER_OFF:     return "Turned off";
    case HWINFO_DRIVER_UNUSED:  return "Not used";
    }
    return "Unknown";
}

const char *driver_kind_name(uint8_t kind)
{
    switch (kind) {
    case HWINFO_DRIVER_STORAGE:     return "Storage";
    case HWINFO_DRIVER_INPUT:       return "Input";
    case HWINFO_DRIVER_NETWORK:     return "Network";
    case HWINFO_DRIVER_SOUND:       return "Sound";
    case HWINFO_DRIVER_DISPLAY:     return "Display";
    case HWINFO_DRIVER_BUS:         return "Buses";
    case HWINFO_DRIVER_SYSTEM:      return "System";
    case HWINFO_DRIVER_FILE_SYSTEM: return "File systems";
    case HWINFO_DRIVER_CAMERA:      return "Cameras";
    }
    return "Other";
}

void driver_devices_text(const struct hwinfo_driver *d, char *out, size_t size)
{
    if (size == 0)
        return;
    out[0] = '\0';
    if (d->state == HWINFO_DRIVER_FAILED || d->state == HWINFO_DRIVER_OFF) {
        snprintf(out, size, "%s", d->message[0] ? d->message : "no reason given");
        return;
    }
    if (d->devices == 0) {
        snprintf(out, size, "no device for it");
        return;
    }
    size_t named = d->devices < HWINFO_DRIVER_DEVICES_MAX ? d->devices
                                                          : HWINFO_DRIVER_DEVICES_MAX;
    size_t used = 0;
    for (size_t i = 0; i < named && used < size; i++)
        used += snprintf(out + used, size - used, "%s%s", i == 0 ? "" : ", ",
                         d->device[i][0] ? d->device[i] : "?");
    if (d->devices > named && used < size)
        snprintf(out + used, size - used, " and %u more", (unsigned)(d->devices - named));
}

void drivers_summary(const struct hwinfo_driver *list, uint32_t count, char *out, size_t size)
{
    static const uint8_t order[] = { HWINFO_DRIVER_RUNNING, HWINFO_DRIVER_FAILED,
                                     HWINFO_DRIVER_OFF, HWINFO_DRIVER_UNUSED };
    if (size == 0)
        return;
    size_t used = snprintf(out, size, "%u driver%s", count, count == 1 ? "" : "s");
    bool first = true;
    for (size_t k = 0; k < sizeof order / sizeof order[0] && used < size; k++) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < count; i++)
            n += list[i].state == order[k];
        if (n == 0)
            continue;
        char state[24];
        strlcpy(state, driver_state_name(order[k]), sizeof state);
        state[0] = (char)(state[0] | 0x20);             /* "running", "not used" */
        used += snprintf(out + used, size - used, "%s%u %s", first ? ": " : ", ", n, state);
        first = false;
    }
}

/* ------------------------------------------------------- boot security -- */

/* Is `word` one of the space-separated words of `line`? */
static bool option_has(const char *line, const char *word)
{
    size_t n = strlen(word);
    for (const char *p = line; *p != '\0';) {
        while (*p == ' ')
            p++;
        const char *end = p;
        while (*end != '\0' && *end != ' ')
            end++;
        if ((size_t)(end - p) == n && memcmp(p, word, n) == 0)
            return true;
        p = end;
    }
    return false;
}

/* What each boot option the kernel reads does, in a person's words. */
static const struct {
    const char *word, *meaning;
} option_meanings[] = {
    { "usbdisk=rw",      "writing to USB disks" },
    { "nvme=rw",         "writing to NVMe disks" },
    { "sata=rw",         "writing to SATA disks" },
    { "nvme.apst=off",   "the NVMe SSD kept out of its idle power states" },
    { "dgpu=on",         "the NVIDIA graphics card left powered" },
    { "nmiwd=off",       "no HPET NMI watchdog" },
    { "console",         "console only (no desktop)" },
    { "rescue",          "the rescue console" },
    { "initk=off",       "no services (rescue console)" },
    { "iommu=off",       "DMA isolation off" },
    { "iommu=lax",       "DMA isolation lax for devices without a driver" },
    { "intremap=off",    "no interrupt remapping" },
    { "msi=off",         "interrupts by line, not by message" },
    { "efivars=off",     "not asking the firmware about Secure Boot" },
    { "acpi=noaml",      "the AML interpreter off (ACPI tables and power-off only)" },
    { "idle=halt",       "the processor idles with HLT only (no deep sleep states)" },
    { "nohwp",           "the processor's frequency control left as the firmware set it" },
    { "noxsave",         "programs get SSE only, no AVX (registers saved with fxsave)" },
    { "service.securityk=off", "the security service off" },
    { "timer=pit",       "the old PIT timer" },
    { "timer=periodic",  "a periodic timer" },
    { "timer=lapic",     "the local APIC timer" },
    { "timer=nodeadline", "no TSC-deadline timer" },
    { "usbhid=report",   "USB keyboards and mice in report mode" },
    { "nopause",         "no pause on boot messages" },
    { "bootpause=always", "a pause at every boot" },
    { "bootpause=never", "no pause on boot messages" },
    { "bootpause=failures", "a pause only for failures" },
    { "selftest",        "the kernel's self-tests" },
};

void boot_options_text(const struct hwinfo_system *sy, char *out, size_t size)
{
    if (size == 0)
        return;
    const char *o = sy->boot_options;
    while (*o == ' ')
        o++;
    if (sy->h.size < HWINFO_SYSTEM_V3_SIZE) {
        snprintf(out, size, "not reported by this kernel");
        return;
    }
    if (*o == '\0') {
        snprintf(out, size, "normal (no boot options)");
        return;
    }
    /* The boot menu's safe mode (limine.conf) is named as one thing. */
    bool safe = option_has(o, "msi=off") && option_has(o, "intremap=off");
    size_t used = 0;
    if (safe)
        used += snprintf(out + used, size - used, "safe mode");
    for (size_t i = 0; i < sizeof option_meanings / sizeof option_meanings[0] && used < size;
         i++) {
        const char *w = option_meanings[i].word;
        if (!option_has(o, w))
            continue;
        if (safe && (strcmp(w, "msi=off") == 0 || strcmp(w, "intremap=off") == 0 ||
                     strcmp(w, "timer=periodic") == 0))
            continue;
        /* One meaning once, should two words ever say the same. */
        bool said = false;
        for (size_t j = 0; j < i; j++)
            said |= strcmp(option_meanings[j].meaning, option_meanings[i].meaning) == 0 &&
                    option_has(o, option_meanings[j].word);
        if (said)
            continue;
        used += snprintf(out + used, size - used, "%s%s", used == 0 ? "" : "; ",
                         option_meanings[i].meaning);
    }
    if (used < size)
        snprintf(out + used, size - used, used == 0 ? "%s" : " (%s)", o);
}

enum severity boot_security(const struct hwinfo_system *sy, char *value, size_t value_size,
                            char *detail, size_t detail_size)
{
    if (sy->h.size < sizeof *sy) {
        snprintf(value, value_size, "not reported by this kernel");
        snprintf(detail, detail_size, "This kernel is older than the Secure Boot report.");
        return SEV_UNCHECKED;
    }
    const char *sb = sy->secure_boot == HWINFO_SECURE_BOOT_ON         ? "Secure Boot on"
                   : sy->secure_boot == HWINFO_SECURE_BOOT_OFF        ? "Secure Boot off"
                   : sy->secure_boot == HWINFO_SECURE_BOOT_SETUP_MODE ? "Secure Boot in setup mode"
                   : sy->secure_boot == HWINFO_SECURE_BOOT_NOT_UEFI   ? "BIOS start, no Secure Boot"
                                                                      : "Secure Boot unknown";
    /* As the kernel counts it (verified_boot_signed_chain): shim's checks
     * KNOWN to be on - unknown (-1) is not checked. */
    bool signed_chain = sy->secure_boot == HWINFO_SECURE_BOOT_ON && sy->shim_validation == 1;
    if (sy->boot_hashes == HWINFO_BOOT_HASH_FAILED) {
        snprintf(value, value_size, "CHANGED FILES (%s)", sb);
        snprintf(detail, detail_size,
                 "%u boot files did not match their hash and %u were not listed; the kernel "
                 "left them out (first: %s). Someone or something changed the boot stick: "
                 "write it again from a good copy.", sy->boot_files_mismatched,
                 sy->boot_files_unlisted, sy->boot_first_problem);
        return SEV_PROBLEM;
    }
    if (sy->boot_hashes == HWINFO_BOOT_HASH_OK && signed_chain) {
        snprintf(value, value_size, "Verified (%s, %u files)", sb, sy->boot_files_checked);
        snprintf(detail, detail_size,
                 "The firmware checked the boot loader's signature, the boot loader checked "
                 "its settings, and all %u boot files matched their hashes.",
                 sy->boot_files_checked);
        return SEV_OK;
    }
    if (sy->boot_hashes == HWINFO_BOOT_HASH_OK) {
        snprintf(value, value_size, "Files checked (%s)", sb);
        snprintf(detail, detail_size,
                 "All %u boot files matched their hashes, but %s%s%s: a changed boot loader "
                 "or boot menu would not be noticed. docs/SECURE_BOOT.md says how to turn it "
                 "on.", sy->boot_files_checked,
                 sy->secure_boot != HWINFO_SECURE_BOOT_ON ? sb
                 : sy->shim_validation == 0 ? "shim's checks are switched off"
                                            : "whether shim checked is not known",
                 sy->secure_boot_note[0] ? " - " : "", sy->secure_boot_note);
        return SEV_INFO;
    }
    snprintf(value, value_size, "Not verified (%s)", sb);
    snprintf(detail, detail_size,
             "The boot stick has no list of hashes, so nothing checked the kernel and its "
             "files (%s).", sb);
    return SEV_INFO;
}

enum severity boot_policy_state(const struct hwinfo_system *sy, char *value, size_t value_size,
                                char *detail, size_t detail_size)
{
    if (sy->h.size < sizeof *sy || sy->boot_policy == 0) {
        snprintf(value, value_size, "not reported by this kernel");
        snprintf(detail, detail_size, "This kernel is older than the boot policy.");
        return SEV_UNCHECKED;
    }
    if (sy->boot_policy == HWINFO_BOOT_POLICY_DEVELOPMENT) {
        snprintf(value, value_size, "Development build");
        if (sy->boot_would_rescue) {
            snprintf(detail, detail_size,
                     "A boot file that failed its check was left out and the boot went on. A "
                     "release build would have stopped at the rescue console (first: %s).",
                     sy->boot_first_problem[0] ? sy->boot_first_problem : "see the log");
            return SEV_ATTENTION;
        }
        snprintf(detail, detail_size,
                 "A boot file that fails its check is left out and the boot goes on. A release "
                 "build (make release) stops at the rescue console when a critical file - the "
                 "kernel, initk, securityk, sessionk, login, the desktop or a service file - "
                 "fails.");
        return SEV_INFO;
    }
    const char *how = sy->boot_policy_built == HWINFO_BOOT_POLICY_RELEASE
                          ? "Release" : "Release (bootpolicy=release)";
    switch (sy->boot_policy_verdict) {
    case HWINFO_BOOT_VERDICT_MET:
        snprintf(value, value_size, "%s: met", how);
        snprintf(detail, detail_size, "Every boot file matched its hash.");
        return SEV_OK;
    case HWINFO_BOOT_VERDICT_DEGRADED:
        snprintf(value, value_size, "%s: met without %u optional file(s)", how,
                 sy->boot_files_left_out);
        snprintf(detail, detail_size,
                 "Optional boot files that failed their check were left out (first: %s); "
                 "every critical file matched.", sy->boot_first_problem);
        return SEV_ATTENTION;
    default:
        snprintf(value, value_size, "%s: NOT met", how);
        snprintf(detail, detail_size,
                 "A critical boot file was changed or is missing (first: %s): no services "
                 "were started, only the rescue console. Write the boot stick again from a "
                 "good copy.", sy->boot_first_problem[0] ? sy->boot_first_problem : "see the log");
        return SEV_PROBLEM;
    }
}

/* ------------------------------------------------------- boot steps -- */

static bool has_steps(const struct hwinfo_system *sy)
{
    return sy->h.size >= HWINFO_SYSTEM_V3_SIZE + sizeof sy->boot_step_ms;
}

static void seconds(uint64_t ms, char *out, size_t size)
{
    snprintf(out, size, "%lu.%lu s", (unsigned long)(ms / 1000),
             (unsigned long)(ms % 1000 / 100));
}

void boot_time_text(const struct hwinfo_system *sy, char *out, size_t size)
{
    if (!has_steps(sy)) {
        snprintf(out, size, "not reported by this kernel");
        return;
    }
    const uint64_t *t = sy->boot_step_ms;
    char kernel[24], login[24];
    seconds(t[HWINFO_BOOT_STEP_KERNEL_READY], kernel, sizeof kernel);
    if (t[HWINFO_BOOT_STEP_LOGIN_SHOWN] != 0) {
        seconds(t[HWINFO_BOOT_STEP_LOGIN_SHOWN], login, sizeof login);
        snprintf(out, size, "login screen after %s (kernel ready at %s)", login, kernel);
    } else if (t[HWINFO_BOOT_STEP_KERNEL_READY] != 0) {
        snprintf(out, size, "kernel ready at %s", kernel);
    } else {
        snprintf(out, size, "not measured");
    }
}

void desktop_time_text(const struct hwinfo_system *sy, char *out, size_t size)
{
    const uint64_t *t = sy->boot_step_ms;
    uint64_t pw = has_steps(sy) ? t[HWINFO_BOOT_STEP_PASSWORD_ACCEPTED] : 0;
    uint64_t frame = has_steps(sy) ? t[HWINFO_BOOT_STEP_DESKTOP_FRAME] : 0;
    uint64_t ready = has_steps(sy) ? t[HWINFO_BOOT_STEP_DESKTOP_READY] : 0;
    char d[24];
    if (pw != 0 && ready >= pw) {
        seconds(ready - pw, d, sizeof d);
        snprintf(out, size, "ready %s after the password", d);
    } else if (pw != 0 && frame >= pw) {
        seconds(frame - pw, d, sizeof d);
        snprintf(out, size, "on screen %s after the password", d);
    } else if (frame != 0) {
        seconds(frame, d, sizeof d);
        snprintf(out, size, "on screen at %s", d);
    } else {
        out[0] = '\0';
    }
}

void boot_steps_report(const struct hwinfo_system *sy, char *out, size_t size)
{
    static const char *const names[HWINFO_BOOT_STEPS] = {
        [HWINFO_BOOT_STEP_KERNEL_READY]      = "Kernel ready",
        [HWINFO_BOOT_STEP_LOGIN_SHOWN]       = "Login screen shown",
        [HWINFO_BOOT_STEP_PASSWORD_ACCEPTED] = "Password accepted",
        [HWINFO_BOOT_STEP_DESKTOP_STARTED]   = "Desktop started",
        [HWINFO_BOOT_STEP_DESKTOP_FRAME]     = "Desktop's first frame",
        [HWINFO_BOOT_STEP_DESKTOP_READY]     = "Desktop ready",
    };
    size_t used = 0;
    out[0] = '\0';
    if (!has_steps(sy)) {
        snprintf(out, size, "              not reported by this kernel\n");
        return;
    }
    for (unsigned i = 0; i < HWINFO_BOOT_STEPS && used < size; i++) {
        if (names[i] == NULL)
            continue;
        int n = sy->boot_step_ms[i] != 0
              ? snprintf(out + used, size - used, "  %-22s %lu ms\n", names[i],
                         (unsigned long)sy->boot_step_ms[i])
              : snprintf(out + used, size - used, "  %-22s -\n", names[i]);
        if (n < 0)
            break;
        used += (size_t)n;
    }
}

/* ------------------------------------------------------- boot stages -- */

const char *boot_outcome_text(uint32_t outcome)
{
    switch (outcome) {
    case HWINFO_BOOT_OUTCOME_NOT_RUN:       return "not run";
    case HWINFO_BOOT_OUTCOME_RUNNING:       return "running";
    case HWINFO_BOOT_OUTCOME_IN_TIME:       return "in time";
    case HWINFO_BOOT_OUTCOME_OVERRAN:       return "OVERRAN its deadline";
    case HWINFO_BOOT_OUTCOME_ABANDONED:     return "ABANDONED (the boot went on without it)";
    case HWINFO_BOOT_OUTCOME_FINISHED_LATE: return "finished LATE (after the boot went on)";
    case HWINFO_BOOT_OUTCOME_RECOVERY:      return "HUNG: recovery (the hang answer)";
    }
    return "unknown";
}

void boot_stages_fix(struct hwinfo_boot_stages *b)
{
    if (b->stage_count > HWINFO_BOOT_STAGES_MAX)
        b->stage_count = HWINFO_BOOT_STAGES_MAX;
    if (b->worker_count > HWINFO_BOOT_WORKERS_MAX)
        b->worker_count = HWINFO_BOOT_WORKERS_MAX;
    for (unsigned i = 0; i < HWINFO_BOOT_STAGES_MAX; i++) {
        TERMINATE(b->stages[i].name);
        TERMINATE(b->stages[i].problem);
    }
    for (unsigned i = 0; i < HWINFO_BOOT_WORKERS_MAX; i++)
        TERMINATE(b->workers[i].name);
}

/* Append to out[size] at *used, never past it (a cut line stays cut). */
static void add(char *out, size_t size, size_t *used, const char *format, ...)
    __attribute__((format(printf, 4, 5)));
static void add(char *out, size_t size, size_t *used, const char *format, ...)
{
    if (*used >= size)
        return;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(out + *used, size - *used, format, args);
    va_end(args);
    if (n < 0)
        return;
    *used = (size_t)n >= size - *used ? size - 1 : *used + (size_t)n;
}

static void span_text(uint64_t start, uint64_t end, char *out, size_t size)
{
    if (start == 0 && end == 0)
        snprintf(out, size, "-");
    else if (end == 0)
        snprintf(out, size, "%lu -> ...", (unsigned long)start);
    else
        snprintf(out, size, "%lu -> %lu ms", (unsigned long)start, (unsigned long)end);
}

void boot_stages_report(const struct hwinfo_boot_stages *b, const char *error, char *out,
                        size_t size)
{
    size_t used = 0;
    if (size == 0)
        return;
    out[0] = '\0';
    if (error != NULL && error[0] != '\0') {
        add(out, size, &used, "              not reported by this kernel (%s)\n", error);
        return;
    }
    if (b->h.size == 0) {
        add(out, size, &used, "              not reported by this kernel\n");
        return;
    }
    if (!b->timed)
        add(out, size, &used, "  (the clock's rate was not known: no times)\n");
    char span[40];
    for (uint32_t s = 0; s < b->stage_count && s < HWINFO_BOOT_STAGES_MAX; s++) {
        const struct hwinfo_boot_stage *st = &b->stages[s];
        span_text(st->start_ms, st->end_ms, span, sizeof span);
        add(out, size, &used, "  %-13s %-18s deadline %5u ms  %s\n", st->name, span,
            st->deadline_ms, boot_outcome_text(st->outcome));
        if (st->flags & HWINFO_BOOT_STAGE_FAILED)
            add(out, size, &used, "                problem: %s\n",
                st->problem[0] != '\0' ? st->problem : "(only root sees what)");
        for (uint32_t w = 0; w < b->worker_count && w < HWINFO_BOOT_WORKERS_MAX; w++) {
            const struct hwinfo_boot_worker *wk = &b->workers[w];
            if (wk->stage != s)
                continue;
            span_text(wk->start_ms, wk->end_ms, span, sizeof span);
            add(out, size, &used, "    worker %-13s %-18s deadline %5u ms  %s\n", wk->name, span,
                wk->deadline_ms, boot_outcome_text(wk->outcome));
        }
    }
    if (b->total_ms > 0)
        add(out, size, &used, "  %-13s %lu ms from the kernel's first instruction\n", "total",
            (unsigned long)b->total_ms);
}

/* ---------------------------------- the firmware: sensors, power, events -- */

int64_t decikelvin_milli(uint32_t dk)
{
    return ((int64_t)dk - 2732) * 100;
}

const char *thermal_reason(const struct hwinfo_thermal_sensor *t)
{
    if (t->flags & HWINFO_THERMAL_VALID)
        return "";
    if (t->flags & HWINFO_THERMAL_NO_TMP)
        return "not read: the firmware gives it no temperature method (_TMP)";
    if (t->flags & HWINFO_THERMAL_FAILED)
        return "not read: its _TMP failed (an error in the firmware's code)";
    if (t->flags & HWINFO_THERMAL_BAD_VALUE)
        return "not read: _TMP answered a value that is no temperature";
    return "not read yet";
}

const char *notify_meaning(uint32_t value)
{
    switch (value) {
    case 0x00: return "bus check";
    case 0x01: return "device check";
    case 0x02: return "device wake";
    case 0x03: return "eject request";
    case 0x80: return "status changed";
    case 0x81: return "information changed";
    default:   return value >= 0x80 ? "device-specific" : "reserved";
    }
}

const char *fw_event_kind_name(uint32_t kind)
{
    switch (kind) {
    case HWINFO_FW_EVENT_NOTIFY:   return "Notify";
    case HWINFO_FW_EVENT_BUTTON:   return "Power button";
    case HWINFO_FW_EVENT_GPE_OFF:  return "GPE switched off";
    case HWINFO_FW_EVENT_EC_QUERY: return "EC query";
    default:                       return "?";
    }
}

void fw_event_text(const struct hwinfo_fw_event *e, char *out, size_t size)
{
    switch (e->kind) {
    case HWINFO_FW_EVENT_NOTIFY:
        snprintf(out, size, "Notify 0x%02X (%s)", e->value, notify_meaning(e->value));
        break;
    case HWINFO_FW_EVENT_EC_QUERY:
        snprintf(out, size, "EC query _Q%02X", e->value & 0xFF);
        break;
    case HWINFO_FW_EVENT_GPE_OFF:
        snprintf(out, size, "GPE 0x%02X switched off (it fired too often)", e->value);
        break;
    case HWINFO_FW_EVENT_BUTTON:
        snprintf(out, size, "Power button pressed");
        break;
    default:
        snprintf(out, size, "event %u, value 0x%X", e->kind, e->value);
        break;
    }
}

int64_t minutes_at_rate(uint32_t remaining_mwh, int64_t avg_mw)
{
    if (avg_mw < 100 || remaining_mwh == HWINFO_POWER_UNKNOWN)
        return -1;                      /* under 0.1 W: no honest estimate */
    return ((int64_t)remaining_mwh * 60 + avg_mw / 2) / avg_mw;
}

bool history_stats(const int64_t *v, uint32_t n, int64_t *avg, int64_t *lo, int64_t *hi)
{
    int64_t sum = 0;
    int64_t count = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (v[i] == VALUE_INVALID)
            continue;
        if (count == 0 || v[i] < *lo)
            *lo = v[i];
        if (count == 0 || v[i] > *hi)
            *hi = v[i];
        sum += v[i];
        count++;
    }
    if (count == 0)
        return false;
    *avg = sum >= 0 ? (sum + count / 2) / count : -((-sum + count / 2) / count);
    return true;
}

const char *power_state_text(uint32_t state)
{
    switch (state) {
    case HWINFO_POWER_STATE_DISCHARGING: return "discharging";
    case HWINFO_POWER_STATE_CHARGING:    return "charging";
    case HWINFO_POWER_STATE_FULL:        return "full";
    case HWINFO_POWER_STATE_IDLE:        return "plugged in, not charging";
    default:                             return "no battery";
    }
}

void fans_text(const struct snapshot *s, char *value, size_t value_size, char *detail,
               size_t detail_size)
{
    const char *fan = NULL;
    bool listed = s->firmware_valid && (s->firmware.flags & HWINFO_FW_DEVICES_READ);
    for (uint32_t i = 0; listed && i < s->firmware.device_count && i < HWINFO_FW_DEVICES_MAX; i++)
        if (strcmp(s->firmware.devices[i].kind, "fan") == 0)
            fan = s->firmware.devices[i].path;
    snprintf(value, value_size, "controlled by the firmware");
    if (fan != NULL)
        snprintf(detail, detail_size, "The firmware has a fan device (%s); its speed is not read "
                 "yet. Kovalen never drives the fans (K105).", fan);
    else if (listed)
        snprintf(detail, detail_size, "The embedded controller runs them by itself: the "
                 "firmware's ACPI shows no fan device (no PNP0C0B, no _FST), so there is no "
                 "speed to read. Kovalen never drives the fans (K105).");
    else
        snprintf(detail, detail_size, "Not known: the firmware's device list needs the AML "
                 "interpreter. Kovalen never drives the fans (K105).");
}
