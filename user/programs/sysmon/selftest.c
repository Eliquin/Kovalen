/*
 * selftest.c - `sysmon --selftest`: the System Monitor checks its own
 * arithmetic with made-up values, without a window and without trusting
 * the hardware. The exit code is the number of failed checks.
 *
 *   ranges      every status colour, both bounds, the amber margin,
 *               yes/no flags, a missing reading
 *   statistics  min/max/average, negative values, reset
 *   rings       filling, wrapping, the newest-N tail, missing readings
 *   formatting  every unit, rounding, negative numbers, bytes, durations,
 *               MAC masking, range text
 *   registers   temperatures from TjMax, voltage, clocks, RAPL power
 *               (with the 32-bit wrap), limits, ratios, load
 *   answers     malformed kernel answers: short, too long, wrong
 *               version, inconsistent size, unterminated strings,
 *               counts past their arrays
 *   report      a snapshot made by hand turned into text
 *   diagnose    a red sensor makes the verdict "Problem"
 *   watchdog    layout versions 1 and 2 of the interrupts answer; the
 *               kernel watchdog's findings (quiet, a corrected machine
 *               check, a hung thread) and its report section; the
 *               interrupts by source
 *   snapshots   a writer thread publishing while this thread reads:
 *               every snapshot read must be whole (never half old, half
 *               new) and the sequence must only go up
 *   services    the words for initk's answers (init_client.h): states,
 *               notes, "since", the last exit, which names are names;
 *               the state colours and the Services page's summary line
 *   firmware    the firmware's sensors, power and events: kelvin to
 *               Celsius, the words for a missing reading and for each
 *               event, time left at an average draw, the fans, the
 *               Power and Firmware pages' rows and the report's
 *               Temperatures, Power and Firmware parts
 */
#include "sysmon.h"

static int failures, checks;

#define CHECK(cond, ...) check_((cond), __LINE__, __VA_ARGS__)

static void PRINTF_FORMAT(3, 4) check_(bool ok, int line, const char *format, ...)
{
    checks++;
    if (ok)
        return;
    failures++;
    char text[200];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    printf("  FAIL (line %d): %s\n", line, text);
}

static void expect_text(const char *got, const char *want, int line)
{
    check_(strcmp(got, want) == 0, line, "got \"%s\", want \"%s\"", got, want);
}
#define EXPECT_TEXT(got, want) expect_text((got), (want), __LINE__)

/* -------------------------------------------------------------- tests -- */

static void test_ranges(void)
{
    struct range r;
    /* A temperature: up to 100 °C, amber in the last 10 %. */
    range_set(&r, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000, "TjMax");
    CHECK(classify(&r, UNIT_CELSIUS, true, 50000, 10) == STATUS_OK, "50 C is OK");
    CHECK(classify(&r, UNIT_CELSIUS, true, 89999, 10) == STATUS_OK, "89.999 C is OK");
    CHECK(classify(&r, UNIT_CELSIUS, true, 90000, 10) == STATUS_WARN, "90 C is near");
    CHECK(classify(&r, UNIT_CELSIUS, true, 100000, 10) == STATUS_WARN, "100 C (the limit) is near");
    CHECK(classify(&r, UNIT_CELSIUS, true, 100001, 10) == STATUS_BAD, "100.001 C is out");
    CHECK(classify(&r, UNIT_CELSIUS, true, 95000, 4) == STATUS_OK, "95 C with a 4 %% margin");
    CHECK(classify(&r, UNIT_CELSIUS, false, 150000, 10) == STATUS_NONE, "no reading: grey");
    /* Both bounds with a width: 0.5 - 1.5 V, amber 10 % of 1 V = 0.1 V. */
    range_set(&r, RANGE_LOW | RANGE_HIGH | RANGE_WARN_LOW | RANGE_WARN_HIGH, 500, 1500, "table");
    CHECK(classify(&r, UNIT_VOLT, true, 1000, 10) == STATUS_OK, "1.0 V OK");
    CHECK(classify(&r, UNIT_VOLT, true, 1400, 10) == STATUS_WARN, "1.4 V near the top");
    CHECK(classify(&r, UNIT_VOLT, true, 600, 10) == STATUS_WARN, "0.6 V near the bottom");
    CHECK(classify(&r, UNIT_VOLT, true, 499, 10) == STATUS_BAD, "0.499 V below");
    CHECK(classify(&r, UNIT_VOLT, true, 1501, 10) == STATUS_BAD, "1.501 V above");
    /* Without the WARN flags only leaving the range counts. */
    range_set(&r, RANGE_LOW | RANGE_HIGH, 800000, 5000000, "MSR 0xCE");
    CHECK(classify(&r, UNIT_MHZ, true, 5000000, 10) == STATUS_OK, "a clock at its maximum");
    /* A lower bound only: spare at least 10 %, amber within 10 % of 10. */
    range_set(&r, RANGE_LOW | RANGE_WARN_LOW, 10000, 0, "spare threshold");
    CHECK(classify(&r, UNIT_PERCENT, true, 100000, 10) == STATUS_OK, "100 %% spare");
    CHECK(classify(&r, UNIT_PERCENT, true, 10500, 10) == STATUS_WARN, "10.5 %% spare is near");
    CHECK(classify(&r, UNIT_PERCENT, true, 9000, 10) == STATUS_BAD, "9 %% spare is out");
    /* No range: no colour. */
    range_set(&r, 0, 0, 0, "");
    CHECK(classify(&r, UNIT_COUNT, true, 12345, 10) == STATUS_NONE, "no range: grey");
    /* Flags: no / earlier / now. */
    CHECK(classify(&r, UNIT_FLAG, true, 0, 10) == STATUS_OK, "flag no");
    CHECK(classify(&r, UNIT_FLAG, true, 1000, 10) == STATUS_WARN, "flag earlier");
    CHECK(classify(&r, UNIT_FLAG, true, 2000, 10) == STATUS_BAD, "flag now");
    /* Range text. */
    char text[64];
    range_set(&r, RANGE_HIGH, 0, 100000, "x");
    format_range(&r, UNIT_CELSIUS, text, sizeof text);
    EXPECT_TEXT(text, "up to 100.0 \xC2\xB0""C");
    range_set(&r, RANGE_LOW | RANGE_HIGH, 500, 1520, "x");
    format_range(&r, UNIT_VOLT, text, sizeof text);
    EXPECT_TEXT(text, "0.500 - 1.520 V");
    range_set(&r, RANGE_LOW, 10000, 0, "x");
    format_range(&r, UNIT_PERCENT, text, sizeof text);
    EXPECT_TEXT(text, "at least 10.0 %");
    range_set(&r, RANGE_HIGH, 0, 0, "x");
    format_range(&r, UNIT_COUNT, text, sizeof text);
    EXPECT_TEXT(text, "0");
    range_set(&r, 0, 0, 0, "");
    format_range(&r, UNIT_WATT, text, sizeof text);
    EXPECT_TEXT(text, "");
}

/* Settings > Region's temperature unit (K481): readings convert, differences
 * scale without the offset, the ranges follow, and Celsius comes back. */
static void test_temperature_unit(void)
{
    char text[64];
    struct range r;
    units_set_temperature(SYSTEM_TEMP_FAHRENHEIT);
    CHECK(units_temperature() == SYSTEM_TEMP_FAHRENHEIT, "Fahrenheit chosen");
    format_value(UNIT_CELSIUS, 45000, text, sizeof text);
    EXPECT_TEXT(text, "113.0 \xC2\xB0""F");
    format_value(UNIT_CELSIUS, -40000, text, sizeof text);
    EXPECT_TEXT(text, "-40.0 \xC2\xB0""F");
    format_temperature(100, false, text, sizeof text);
    EXPECT_TEXT(text, "212 \xC2\xB0""F");
    format_temperature(10, true, text, sizeof text);
    EXPECT_TEXT(text, "18 \xC2\xB0""F");
    range_set(&r, RANGE_HIGH, 0, 100000, "x");
    format_range(&r, UNIT_CELSIUS, text, sizeof text);
    EXPECT_TEXT(text, "up to 212.0 \xC2\xB0""F");
    CHECK(classify(&r, UNIT_CELSIUS, true, 95000, 4) == STATUS_OK,
          "limits stay in Celsius inside");
    units_set_temperature(99);
    CHECK(units_temperature() == SYSTEM_TEMP_CELSIUS, "a bad unit means Celsius");
    format_temperature(100, false, text, sizeof text);
    EXPECT_TEXT(text, "100 \xC2\xB0""C");
}

static void test_stats(void)
{
    struct stats s;
    stats_reset(&s);
    CHECK(stats_average(&s) == 0, "empty average is 0");
    int64_t values[] = { 40000, 55000, 47500, 61000, 52500 };
    for (size_t i = 0; i < 5; i++)
        stats_add(&s, values[i]);
    CHECK(s.min == 40000 && s.max == 61000, "min %ld max %ld", (long)s.min, (long)s.max);
    CHECK(stats_average(&s) == 51200, "average %ld", (long)stats_average(&s));
    CHECK(s.count == 5, "count");
    stats_reset(&s);
    stats_add(&s, -3);
    stats_add(&s, -4);
    CHECK(stats_average(&s) == -4, "rounds -3.5 away from zero: %ld", (long)stats_average(&s));
    CHECK(s.min == -4 && s.max == -3, "negative min/max");
    /* A long run stays exact enough: 100000 samples of 1, 2, 3. */
    stats_reset(&s);
    for (int i = 0; i < 100000; i++)
        stats_add(&s, 1 + i % 3);
    CHECK(stats_average(&s) == 2, "long average %ld", (long)stats_average(&s));
}

static void test_rings(void)
{
    static struct ring r;
    ring_clear(&r);
    CHECK(r.count == 0 && ring_get(&r, 0) == VALUE_INVALID, "empty ring");
    for (int i = 0; i < 10; i++)
        ring_push(&r, i * 1000);
    CHECK(r.count == 10 && ring_get(&r, 0) == 0 && ring_get(&r, 9) == 9000, "ten values");
    CHECK(ring_get(&r, 10) == VALUE_INVALID, "past the end");
    for (int i = 10; i < RING_LENGTH + 25; i++)
        ring_push(&r, i * 1000);
    CHECK(r.count == RING_LENGTH, "full at %u", r.count);
    CHECK(ring_get(&r, 0) == 25000, "oldest after wrapping: %ld", (long)ring_get(&r, 0));
    CHECK(ring_get(&r, RING_LENGTH - 1) == (int64_t)(RING_LENGTH + 24) * 1000, "newest");
    int64_t tail[SPARK_LENGTH];
    uint32_t n = ring_tail(&r, tail, SPARK_LENGTH);
    CHECK(n == SPARK_LENGTH && tail[SPARK_LENGTH - 1] == (int64_t)(RING_LENGTH + 24) * 1000 &&
          tail[0] == (int64_t)(RING_LENGTH + 25 - SPARK_LENGTH) * 1000, "tail");
    ring_clear(&r);
    ring_push(&r, 5);
    ring_push(&r, VALUE_INVALID);
    ring_push(&r, 7);
    n = ring_tail(&r, tail, SPARK_LENGTH);
    CHECK(n == 3 && tail[0] == 5 && tail[1] == VALUE_INVALID && tail[2] == 7, "gap kept");
}

static void test_formatting(void)
{
    char t[64];
    format_value(UNIT_CELSIUS, 54500, t, sizeof t);  EXPECT_TEXT(t, "54.5 \xC2\xB0""C");
    format_value(UNIT_CELSIUS, 54449, t, sizeof t);  EXPECT_TEXT(t, "54.4 \xC2\xB0""C");
    format_value(UNIT_CELSIUS, 54450, t, sizeof t);  EXPECT_TEXT(t, "54.5 \xC2\xB0""C");
    format_value(UNIT_CELSIUS, -5250, t, sizeof t);  EXPECT_TEXT(t, "-5.3 \xC2\xB0""C");
    format_value(UNIT_CELSIUS, -40, t, sizeof t);    EXPECT_TEXT(t, "0.0 \xC2\xB0""C");
    format_value(UNIT_VOLT, 1234, t, sizeof t);      EXPECT_TEXT(t, "1.234 V");
    format_value(UNIT_WATT, 45000, t, sizeof t);     EXPECT_TEXT(t, "45.00 W");
    format_value(UNIT_WATT, 12345, t, sizeof t);     EXPECT_TEXT(t, "12.35 W");
    format_value(UNIT_MHZ, 2600000, t, sizeof t);    EXPECT_TEXT(t, "2600 MHz");
    format_value(UNIT_MHZ, 4499600, t, sizeof t);    EXPECT_TEXT(t, "4500 MHz");
    format_value(UNIT_MILLISECONDS, 12345, t, sizeof t); EXPECT_TEXT(t, "12.3 ms");
    format_value(UNIT_PERCENT, 100000, t, sizeof t); EXPECT_TEXT(t, "100.0 %");
    format_value(UNIT_COUNT, 1234567000, t, sizeof t); EXPECT_TEXT(t, "1,234,567");
    format_value(UNIT_COUNT, 0, t, sizeof t);        EXPECT_TEXT(t, "0");
    format_value(UNIT_PER_SECOND, 999000, t, sizeof t); EXPECT_TEXT(t, "999 /s");
    format_value(UNIT_HOURS, 1234000, t, sizeof t);  EXPECT_TEXT(t, "1234 h");
    format_value(UNIT_DBM, -61000, t, sizeof t);     EXPECT_TEXT(t, "-61 dBm");
    format_value(UNIT_BYTES, 1536000, t, sizeof t);  EXPECT_TEXT(t, "1.5 KiB");
    format_value(UNIT_BYTES_PER_SECOND, (int64_t)12900000 * 1000, t, sizeof t);
    EXPECT_TEXT(t, "12.3 MiB/s");
    format_value(UNIT_FLAG, 0, t, sizeof t);         EXPECT_TEXT(t, "No");
    format_value(UNIT_FLAG, 1000, t, sizeof t);      EXPECT_TEXT(t, "Earlier");
    format_value(UNIT_FLAG, 2000, t, sizeof t);      EXPECT_TEXT(t, "Yes, now");
    format_bytes(512, t, sizeof t);                  EXPECT_TEXT(t, "512 B");
    format_bytes(16ull << 30, t, sizeof t);          EXPECT_TEXT(t, "16.0 GiB");
    format_bytes(512110190592ull, t, sizeof t);      EXPECT_TEXT(t, "476.9 GiB");
    format_bytes(UINT64_MAX, t, sizeof t);
    CHECK(strstr(t, "PiB") != NULL || strstr(t, "EiB") != NULL || t[0] != '\0',
          "the largest size formats: %s", t);
    format_duration(59999, t, sizeof t);             EXPECT_TEXT(t, "59 s");
    format_duration(125000, t, sizeof t);            EXPECT_TEXT(t, "2 min 05 s");
    format_duration(7500000, t, sizeof t);           EXPECT_TEXT(t, "2 h 05 min");
    format_duration(90000000, t, sizeof t);          EXPECT_TEXT(t, "1 d 1 h");
    uint8_t mac[6] = { 0xA1, 0xB2, 0xC3, 0x04, 0x05, 0x06 }, zero[6] = { 0 };
    format_mac(mac, false, t, sizeof t);             EXPECT_TEXT(t, "a1:b2:c3:04:05:06");
    format_mac(mac, true, t, sizeof t);              EXPECT_TEXT(t, "(root only)");
    format_mac(zero, false, t, sizeof t);            EXPECT_TEXT(t, "unknown");
    /* Small buffers never overflow and stay terminated. */
    char tiny[4];
    format_value(UNIT_COUNT, 1234567000, tiny, sizeof tiny);
    CHECK(memchr(tiny, 0, sizeof tiny) != NULL, "tiny buffer terminated");
    char names[24];
    perf_limit_names((1u << 1) | (1u << 10) | (1u << 11), false, names, sizeof names);
    CHECK(memchr(names, 0, sizeof names) != NULL && strncmp(names, "thermal", 7) == 0,
          "perf limit names cut: %s", names);
    perf_limit_names(1ull << 17, true, names, sizeof names);
    EXPECT_TEXT(names, "thermal");
}

static void test_registers(void)
{
    struct hwinfo_cpu *c = calloc(1, sizeof *c);
    if (c == NULL) {
        CHECK(false, "out of memory");
        return;
    }
    int tj = 0, off = 0;
    CHECK(!cpu_tjmax(c, &tj, &off), "no TjMax without the register");
    c->msr_valid = HWINFO_MSR_TEMP_TARGET;
    c->temperature_target = (100ull << 16) | (5ull << 24);
    CHECK(cpu_tjmax(c, &tj, &off) && tj == 100 && off == 5, "TjMax 100, offset 5");
    c->temperature_target = 0;          /* QEMU: reads as 0 */
    CHECK(!cpu_tjmax(c, &tj, &off), "TjMax 0 is not believed");
    c->temperature_target = 200ull << 16;
    CHECK(!cpu_tjmax(c, &tj, &off), "TjMax 200 is not believed");
    free(c);

    int64_t v = 0;
    CHECK(therm_celsius_milli((1ull << 31) | (45ull << 16), 100, &v) && v == 55000,
          "100 - 45 = 55 C: %ld", (long)v);
    CHECK(!therm_celsius_milli(45ull << 16, 100, &v), "not valid without bit 31");
    CHECK(!therm_celsius_milli((1ull << 31), 0, &v), "no temperature without TjMax");
    CHECK(perf_status_millivolts(8192ull << 32) == 1000, "8192/8192 V = 1 V");
    CHECK(perf_status_millivolts(0x1C00ull << 32) == 875, "0x1C00 = 0.875 V");
    CHECK(perf_status_mhz_milli(26ull << 8) == 2600000, "ratio 26 = 2600 MHz");
    /* 2.6 GHz TSC; 1 s; APERF advanced 3.9e9 cycles, MPERF 2.6e9. */
    uint64_t hz = 2600000000ull;
    CHECK(clock_effective_milli(0, 1300000000ull, 0, hz, hz, &v) && v == 1300000,
          "effective 1300 MHz: %ld", (long)v);
    CHECK(clock_active_milli(0, 3900000000ull, 0, 2600000000ull, hz, &v) && v == 3900000,
          "active 3900 MHz: %ld", (long)v);
    CHECK(!clock_active_milli(5, 4, 0, 1, hz, &v), "counter went back");
    CHECK(!clock_effective_milli(0, 1, 7, 7, hz, &v), "no time passed");
    CHECK(!clock_effective_milli(0, 1, 0, 1, 0, &v), "TSC rate unknown");
    /* C-state residency: 12 processors, 1 s, 9 s of C6 between them = 75 %. */
    CHECK(cstate_share_milli(1000, 1000 + 9000000, 1000000, 12, &v) && v == 75000,
          "C6 75%%: %ld", (long)v);
    CHECK(cstate_share_milli(0, 99000000, 1000000, 12, &v) && v == 100000, "capped at 100%%");
    CHECK(!cstate_share_milli(5, 4, 1000000, 12, &v), "residency went back");
    CHECK(!cstate_share_milli(0, 4, 0, 12, &v), "no interval");
    /* K508: the share over the kept copies' own moments, not this
     * program's clock: copies read 1.000 s apart, asked 1.5 s apart. */
    CHECK(power_idle_moment_us(3, 7000000, 9999) == 7000000, "version 3: the answer's moment");
    CHECK(power_idle_moment_us(2, 7000000, 9999) == 9999000, "version 2: our own clock");
    CHECK(cstate_share_milli(0, 6000000, power_idle_moment_us(3, 8000000, 2500) -
                                             power_idle_moment_us(3, 7000000, 1000), 12, &v) &&
              v == 50000, "C6 50%% over the copies' second: %ld", (long)v);
    /* RAPL: energy unit 2^-14 J (Intel's usual 0xA0E03: power 1/8 W,
     * energy 1/16384 J). 45 W for 1 s = 45 * 16384 units. */
    uint64_t unit = 0xA0E03;
    uint64_t e = 45ull * 16384;
    CHECK(rapl_milliwatts(unit, 1000, 1000 + e, 0, hz, hz, &v) && v == 45000,
          "45 W: %ld", (long)v);
    CHECK(rapl_milliwatts(unit, 0xFFFFFFF0ull, (0xFFFFFFF0ull + e) & 0xFFFFFFFF, 0, hz, hz, &v) &&
          v == 45000, "45 W across the 32-bit wrap: %ld", (long)v);
    CHECK(!rapl_milliwatts(unit, 0, e, 10, 10, hz, &v), "no time passed (RAPL)");
    int64_t pl1, pl2;
    bool on1, on2;
    /* PL1 45 W = 360 units enabled, PL2 107 W = 856 units enabled. */
    uint64_t limit = 360 | (1ull << 15) | (856ull << 32) | (1ull << 47);
    rapl_limits(unit, limit, &pl1, &on1, &pl2, &on2);
    CHECK(pl1 == 45000 && on1 && pl2 == 107000 && on2, "PL1 %ld PL2 %ld", (long)pl1, (long)pl2);
    rapl_limits(unit, 360, &pl1, &on1, &pl2, &on2);
    CHECK(!on1 && !on2, "limits off");
    CHECK(rapl_tdp(unit, 360) == 45000, "TDP 45 W");
    uint64_t platform = (26ull << 8) | (8ull << 40);
    CHECK(ratio_base(platform) == 26 && ratio_min(platform) == 8, "ratios");
    CHECK(ratio_turbo_1core(0x2D2D2D2D2D2D2E2Full) == 0x2F, "turbo ratio 47");
    CHECK(load_percent_milli(100, 50, 200, 75) == 75000, "75 %% busy");
    CHECK(load_percent_milli(100, 50, 100, 50) == 0, "no time: 0");
    CHECK(load_percent_milli(100, 90, 200, 300) == 0, "idle beyond total: 0 %%");
    CHECK(flag_state(1u << 0, 0) == 2 && flag_state(1u << 1, 0) == 1 && flag_state(0, 0) == 0,
          "flag states");
}

/* HWINFO_POWER read as hostile (audit 17, S3): counts cut, strings
 * ended, a layout from the future refused. */
static void test_power_answer(void)
{
    static struct hwinfo_power pw;
    char why[96];
    memset(&pw, 'x', sizeof pw);
    pw.h.size = sizeof pw;
    pw.h.version = HWINFO_POWER_NEWEST;
    pw.battery_count = 99;
    pw.cpu.cstate_count = 1000;
    CHECK(power_answer_ok((long)sizeof pw, &pw, why, sizeof why), "a power answer: %s", why);
    CHECK(pw.battery_count == HWINFO_BATTERIES_MAX, "battery count cut to %u",
          pw.battery_count);
    CHECK(pw.cpu.cstate_count == HWINFO_CSTATES_MAX, "idle state count cut");
    CHECK(strlen(pw.batteries[0].model) == sizeof pw.batteries[0].model - 1 &&
          strlen(pw.batteries[HWINFO_BATTERIES_MAX - 1].manufacturer) ==
              sizeof pw.batteries[0].manufacturer - 1 &&
          strlen(pw.batteries[0].path) == sizeof pw.batteries[0].path - 1,
          "the battery strings are ended");
    CHECK(strlen(pw.shutdown.waiting_for) == sizeof pw.shutdown.waiting_for - 1,
          "the shutdown strings are ended");
    pw.h.version = HWINFO_POWER_NEWEST + 1;
    CHECK(!power_answer_ok((long)sizeof pw, &pw, why, sizeof why) && pw.battery_count == 0,
          "a newer layout refused and cleared");
    CHECK(!power_answer_ok(-EINVAL, &pw, why, sizeof why), "an error refused");
}

static void test_answers(void)
{
    test_power_answer();
    struct hwinfo_cpu *c = malloc(sizeof *c);
    if (c == NULL) {
        CHECK(false, "out of memory");
        return;
    }
    char why[96];
    memset(c, 0xAB, sizeof *c);
    c->h.size = sizeof *c;
    c->h.version = 1;
    CHECK(answer_ok((long)sizeof *c, c, sizeof *c, why, sizeof why), "a full answer: %s", why);
    CHECK(!answer_ok(-ENODEV, c, sizeof *c, why, sizeof why) && why[0] != '\0',
          "an error is not an answer");
    CHECK(!answer_ok(8, c, sizeof *c, why, sizeof why), "8 bytes is too short");
    CHECK(!answer_ok((long)sizeof *c + 1, c, sizeof *c, why, sizeof why), "more than asked");
    c->h.version = 7;
    CHECK(!answer_ok((long)sizeof *c, c, sizeof *c, why, sizeof why) && strstr(why, "7") != NULL,
          "version 7 refused: %s", why);
    c->h.version = 1;
    c->h.size = 100;
    CHECK(!answer_ok(200, c, sizeof *c, why, sizeof why), "size below what was written");
    /* An older, shorter answer: the rest is zeroed. */
    memset(c, 0xAB, sizeof *c);
    c->h.size = 200;
    c->h.version = 1;
    CHECK(answer_ok(200, c, sizeof *c, why, sizeof why), "a shorter answer");
    CHECK(c->core_count == 0 && c->cores[5].aperf == 0 && ((uint8_t *)c)[199] == 0xAB,
          "the unwritten tail is zero");
    /* Unterminated strings and impossible counts. */
    memset(c, 'x', sizeof *c);
    c->core_count = 1000;
    c->answered = 2000;
    c->msr_tried = 1;
    c->msr_valid = 3;
    cpu_answer_fix(c);
    CHECK(strlen(c->brand) == sizeof c->brand - 1 && strlen(c->vendor) == sizeof c->vendor - 1 &&
          strlen(c->hypervisor) == sizeof c->hypervisor - 1, "strings terminated");
    CHECK(c->core_count == HWINFO_CPUS_MAX && c->answered == HWINFO_CPUS_MAX, "counts capped");
    CHECK(c->msr_valid == 1, "valid only what was tried");
    /* The vector registers line (K215). */
    char vectors[128];
    memset(c, 0, sizeof *c);
    cpu_vector_text(c, vectors, sizeof vectors);
    EXPECT_TEXT(vectors, "not reported by this kernel");
    c->fpu_flags = HWINFO_FPU_REPORTED | HWINFO_FPU_XSAVE | HWINFO_FPU_XSAVEOPT;
    c->xcr0 = 7;
    c->features = HWINFO_FEATURE_AVX | HWINFO_FEATURE_AVX2 | HWINFO_FEATURE_XSAVE;
    c->fpu_state_size = 832;
    c->fpu_thread_cost = 1024;
    cpu_vector_text(c, vectors, sizeof vectors);
    EXPECT_TEXT(vectors, "SSE, AVX, AVX2 (xsaveopt, 832-byte state, 1024 bytes a thread)");
    c->fpu_flags = HWINFO_FPU_REPORTED | HWINFO_FPU_NOXSAVE;
    c->xcr0 = 0;
    c->fpu_state_size = 512;
    cpu_vector_text(c, vectors, sizeof vectors);
    EXPECT_TEXT(vectors, "SSE only (fxsave, 512-byte state; XSAVE off: boot option noxsave)");
    free(c);
    char field[4] = { 'a', 'b', 'c', 'd' };
    terminate(field, sizeof field);
    EXPECT_TEXT(field, "abc");
}

/* A snapshot made by hand, for the report and the verdict. */
static struct snapshot hand;

static void make_snapshot(struct snapshot *s)
{
    memset(s, 0, sizeof *s);
    s->seq = 1;
    s->uptime_ms = 65000;
    s->unix_time = 1796428800;          /* 2026-12-05 00:00:00 UTC */
    s->interval_ms = 1000;
    s->group_count = 2;
    strlcpy(s->groups[0].name, "Processor", sizeof s->groups[0].name);
    strlcpy(s->groups[0].detail, "Test CPU", sizeof s->groups[0].detail);
    strlcpy(s->groups[1].name, "Cooling and power", sizeof s->groups[1].name);
    s->sensor_count = 3;
    struct sensor *a = &s->sensors[0];
    strlcpy(a->key, "cpu.pkg.temp", sizeof a->key);
    strlcpy(a->name, "Package temperature", sizeof a->name);
    a->unit = UNIT_CELSIUS;
    a->valid = a->has_stats = true;
    a->value = 54500; a->min = 41000; a->max = 71250; a->avg = 50120;
    range_set(&a->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000, "TjMax 100 C (MSR 0x1A2)");
    a->status = (uint8_t)classify(&a->range, UNIT_CELSIUS, true, a->value, 10);
    struct sensor *b = &s->sensors[1];
    strlcpy(b->key, "cpu.vid", sizeof b->key);
    strlcpy(b->name, "Core voltage (VID)", sizeof b->name);
    b->unit = UNIT_VOLT;
    b->valid = b->has_stats = true;
    b->value = b->min = b->max = b->avg = 1012;
    range_set(&b->range, RANGE_LOW | RANGE_HIGH, 500, 1520, "table: Intel datasheet");
    b->status = (uint8_t)classify(&b->range, UNIT_VOLT, true, b->value, 10);
    struct sensor *f = &s->sensors[2];
    strlcpy(f->key, "acpi.fan", sizeof f->key);
    strlcpy(f->name, "Fan speeds", sizeof f->name);
    f->group = 1;
    f->unit = UNIT_COUNT;
    strlcpy(f->reason, "controlled by the firmware; Kovalen never drives them (K105)",
            sizeof f->reason);
    strlcpy(s->cpu_brand, "Test CPU", sizeof s->cpu_brand);
    s->cpus = 4;
}

/* Read a small file back: its length, or -1. */
static long read_back(const char *path, char *out, size_t size)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return -1;
    long n = file_read(h, out, size - 1);
    handle_close(h);
    out[n > 0 ? n : 0] = '\0';
    return n;
}

/* The report is saved whole or not at all, and a second save in the same
 * second gets its own name (audit 17, R1). */
static void test_report_save(void)
{
    const char *path = "/tmp/sysmon-report-test.txt";
    char back[64], next[256];
    file_delete(path);
    CHECK(report_save(path, "first\n", 6) == 0, "a report saved");
    file_save_fail_step = FILE_SAVE_FAIL_SYNC;      /* the disk fails mid-save */
    int err = report_save(path, "second, longer\n", 15);
    file_save_fail_step = 0;
    CHECK(err < 0, "a failed save says so (%d)", err);
    CHECK(read_back(path, back, sizeof back) == 6 && strcmp(back, "first\n") == 0,
          "a failed save leaves the old report whole: \"%s\"", back);
    strlcpy(next, path, sizeof next);
    CHECK(report_unique_path(next, sizeof next) == 0 &&
          strcmp(next, "/tmp/sysmon-report-test-2.txt") == 0, "the next name: %s", next);
    file_delete(path);
    strlcpy(next, path, sizeof next);
    CHECK(report_unique_path(next, sizeof next) == 0 && strcmp(next, path) == 0,
          "a free name is kept: %s", next);
}

/* `sysmon --json`'s words are a contract of stable lower-case keys, not
 * the window's words (audit 17, J1). */
static void test_json_words(void)
{
    CHECK(strcmp(verdict_key(VERDICT_HEALTHY), "healthy") == 0 &&
          strcmp(verdict_key(VERDICT_ATTENTION), "attention") == 0 &&
          strcmp(verdict_key(VERDICT_PROBLEM), "problem") == 0, "the verdict's keys");
    CHECK(strcmp(severity_key(SEV_OK), "ok") == 0 && strcmp(severity_key(SEV_INFO), "info") == 0 &&
          strcmp(severity_key(SEV_ATTENTION), "attention") == 0 &&
          strcmp(severity_key(SEV_PROBLEM), "problem") == 0 &&
          strcmp(severity_key(SEV_UNCHECKED), "unchecked") == 0, "the severities' keys");
    CHECK(strcmp(status_key(STATUS_OK), "ok") == 0 &&
          strcmp(status_key(STATUS_WARN), "near_limit") == 0 &&
          strcmp(status_key(STATUS_BAD), "out_of_range") == 0 &&
          strcmp(status_key(STATUS_NONE), "no_limit") == 0, "the statuses' keys");
}

static void test_report(void)
{
    test_json_words();
    test_report_save();
    make_snapshot(&hand);
    struct diag_input in = { .snap = &hand, .irq_storm_line = 0xFF };
    diagnose(&in, &hand);
    CHECK(hand.verdict == VERDICT_HEALTHY, "a healthy snapshot: %s",
          verdict_name((enum verdict)hand.verdict));
    bool fans = false;
    for (uint32_t i = 0; i < hand.finding_count; i++)
        if (hand.findings[i].severity == SEV_UNCHECKED && strcmp(hand.findings[i].title, "Fans") == 0)
            fans = true;
    CHECK(fans, "fans are listed as cannot-be-checked");
    static char text[64 * 1024];
    size_t n = report_build(&hand, NULL, "test", text, sizeof text);
    CHECK(n == strlen(text) && n > 200, "report length %zu", n);
    CHECK(strstr(text, "Kovalen System Monitor report") != NULL, "report title");
    CHECK(strstr(text, "2026-12-05 00:00:00") != NULL, "report date");
    CHECK(strstr(text, "Package temperature") != NULL && strstr(text, "54.5 \xC2\xB0""C") != NULL &&
          strstr(text, "71.3 \xC2\xB0""C") != NULL, "temperature row");
    CHECK(strstr(text, "TjMax 100 C (MSR 0x1A2)") != NULL, "range source in the report");
    CHECK(strstr(text, "0.500 - 1.520 V") != NULL, "voltage range");
    CHECK(strstr(text, "unavailable (controlled by the firmware; Kovalen never drives them "
                       "(K105))") != NULL, "fan row");
    CHECK(strstr(text, "Healthy") != NULL, "verdict in the report");
    CHECK(strstr(text, "Not read.") != NULL, "no inventory said");
    CHECK(strstr(text, "serial numbers left out") != NULL, "masking said");
    /* Cut short: still terminated, never past the buffer. */
    char small[100];
    memset(small, 'Z', sizeof small);
    n = report_build(&hand, NULL, "test", small, 64);
    CHECK(n <= 63 && small[n] == '\0' && small[64] == 'Z', "a short buffer: %zu", n);
    n = report_build(NULL, NULL, "test", text, sizeof text);
    CHECK(strstr(text, "No sample was taken") != NULL, "no snapshot");
    /* One part at a time (sysmon --print, the shell's hw and boot): only
     * its heading, nothing of the others. */
    n = report_build_parts(&hand, NULL, "test", REPORT_SENSORS, text, sizeof text);
    CHECK(strstr(text, "\nSensors\n") != NULL && strstr(text, "Package temperature") != NULL,
          "sensors part");
    CHECK(strstr(text, "Kovalen System Monitor report") == NULL &&
          strstr(text, "Verdict") == NULL && strstr(text, "Drivers") == NULL, "sensors alone");
    n = report_build_parts(&hand, NULL, "test", REPORT_BOOT | REPORT_DRIVERS, text, sizeof text);
    CHECK(strstr(text, "\nBoot\n") != NULL && strstr(text, "\nDrivers\n") != NULL &&
          strstr(text, "Sensors") == NULL, "boot and drivers parts");
    /* Disk health: a disk with a critical warning is "FAILING"; one
     * without a health report says so; none at all says so. */
    {
        static struct inventory inv;
        memset(&inv, 0, sizeof inv);
        inv.generation = 1;
        n = report_build_parts(&hand, &inv, "test", REPORT_DISKS, text, sizeof text);
        CHECK(strstr(text, "\nDisk health\n") != NULL && strstr(text, "No NVMe disk") != NULL,
              "disk health: no disk");
        inv.nvme_count = 2;
        strlcpy(inv.nvme[0].name, "nvme0", sizeof inv.nvme[0].name);
        strlcpy(inv.nvme[0].model, "TEST SSD", sizeof inv.nvme[0].model);
        inv.nvme[0].flags = HWINFO_NVME_HEALTH;
        inv.nvme[0].critical_warning = (1u << 2);
        inv.nvme[0].available_spare = 100;
        inv.nvme[0].spare_threshold = 10;
        inv.nvme[0].media_errors = 12;
        inv.nvme[0].composite_temp_k = 318;
        strlcpy(inv.nvme[1].name, "nvme1", sizeof inv.nvme[1].name);
        inv.nvme[1].health_status = -EIO;
        n = report_build_parts(&hand, &inv, "test", REPORT_DISKS, text, sizeof text);
        CHECK(strstr(text, "FAILING") != NULL && strstr(text, "reliability degraded") != NULL &&
              strstr(text, "Media errors:      12") != NULL && strstr(text, "45 C") != NULL,
              "disk health: a failing disk");
        CHECK(strstr(text, "nvme1") != NULL && strstr(text, "could not be read") != NULL,
              "disk health: no report");
        inv.nvme[0].critical_warning = 0;
        inv.nvme[0].media_errors = 0;
        n = report_build_parts(&hand, &inv, "test", REPORT_DISKS, text, sizeof text);
        CHECK(strstr(text, "Verdict:           healthy") != NULL, "disk health: healthy");
    }
    /* A red sensor makes it a problem. */
    hand.sensors[0].value = 104000;
    hand.sensors[0].status = (uint8_t)classify(&hand.sensors[0].range, UNIT_CELSIUS, true,
                                               104000, 10);
    diagnose(&in, &hand);
    CHECK(hand.verdict == VERDICT_PROBLEM, "a red sensor: %s",
          verdict_name((enum verdict)hand.verdict));
    struct log_counts lc;
    log_scan("[  OK  ] Kernel symbols: 9 functions, so crash reports show names\n"
             "[ WARN ] b\n[FAILED] disk c\n"
             "[ WARN ] Program 'crashme' (process 7) crashed: page fault at 0x0\n"
             "*** KERNEL CRASH *** KERNEL PANIC\n", &lc);
    CHECK(lc.warnings == 2 && lc.errors == 1 && lc.panics == 1 && lc.crashes == 1 &&
          lc.program_crashes == 1, "log counts %u %u %u %u %u", lc.warnings, lc.errors,
          lc.panics, lc.crashes, lc.program_crashes);
    EXPECT_TEXT(lc.last_error, "[FAILED] disk c");
    log_scan(NULL, &lc);
    CHECK(lc.warnings == 0 && lc.errors == 0, "no log");
}

/* -------------------------------------- the watchdog and the sources -- */

static bool has_finding(const struct snapshot *s, uint8_t severity, const char *title,
                        const char *detail_part)
{
    for (uint32_t i = 0; i < s->finding_count; i++)
        if (s->findings[i].severity == severity && strcmp(s->findings[i].title, title) == 0 &&
            (detail_part == NULL || strstr(s->findings[i].detail, detail_part) != NULL))
            return true;
    return false;
}

static void test_watchdog(void)
{
    /* The layout versions: interrupts may be 1 to 4, nothing else. */
    static struct hwinfo_interrupts irq;
    char why[96];
    memset(&irq, 0, sizeof irq);
    irq.h.size = sizeof irq;
    irq.h.version = 2;
    CHECK(answer_ok_version((long)sizeof irq, &irq, sizeof irq, 3, why, sizeof why),
          "interrupts version 2: %s", why);
    CHECK(!answer_ok((long)sizeof irq, &irq, sizeof irq, why, sizeof why) &&
          strstr(why, "2") != NULL, "version 2 where only 1 is known: %s", why);
    irq.h.version = 3;
    CHECK(answer_ok_version((long)sizeof irq, &irq, sizeof irq, 4, why, sizeof why),
          "interrupts version 3: %s", why);
    irq.h.version = 4;
    CHECK(answer_ok_version((long)sizeof irq, &irq, sizeof irq, 4, why, sizeof why),
          "interrupts version 4: %s", why);
    irq.h.version = 5;
    CHECK(!answer_ok_version((long)sizeof irq, &irq, sizeof irq, 4, why, sizeof why),
          "version 5 refused");
    irq.h.version = 0;
    CHECK(!answer_ok_version((long)sizeof irq, &irq, sizeof irq, 4, why, sizeof why),
          "version 0 refused");
    /* A version 3 kernel: no moment for cpu_idle[]; it reads 0. */
    memset(&irq, 0xAB, sizeof irq);
    irq.h.size = HWINFO_INTERRUPTS_V3_SIZE;
    irq.h.version = 3;
    CHECK(answer_ok_version(HWINFO_INTERRUPTS_V3_SIZE, &irq, sizeof irq, 4, why, sizeof why) &&
          irq.idle_sampled_us == 0, "a version 3 answer: %s", why);
    /* An older kernel: version 1, only the first part; the sources read 0. */
    memset(&irq, 0xAB, sizeof irq);
    irq.h.size = HWINFO_INTERRUPTS_V1_SIZE;
    irq.h.version = 1;
    CHECK(answer_ok_version(HWINFO_INTERRUPTS_V1_SIZE, &irq, sizeof irq, 4, why, sizeof why) &&
          irq.source_count == 0 && irq.source_total == 0, "a version 1 answer: %s", why);

    /* Nothing noticed: one OK finding, still healthy. */
    make_snapshot(&hand);
    struct diag_input in = { .snap = &hand, .irq_storm_line = 0xFF };
    diagnose(&in, &hand);
    CHECK(has_finding(&hand, SEV_UNCHECKED, "Kernel watchdog", NULL),
          "no watchdog answer: cannot check");
    hand.wd_valid = true;
    hand.wd_rounds = 600;
    hand.wd_mca_banks = 10;
    hand.wd_lockup_s = 20;
    hand.wd_hung_s = 120;
    hand.wd_storm_per_s = 100000;
    hand.wd_active = HWINFO_WD_ACTIVE(HWINFO_WD_LOCKUP) | HWINFO_WD_ACTIVE(HWINFO_WD_HUNG);
    diagnose(&in, &hand);
    CHECK(has_finding(&hand, SEV_OK, "Kernel watchdog: nothing noticed", "10 banks"),
          "nothing noticed");
    CHECK(has_finding(&hand, SEV_OK, "Kernel watchdog: nothing noticed", "not readable here"),
          "throttling not readable said");
    CHECK(hand.verdict == VERDICT_HEALTHY, "healthy with a quiet watchdog");

    /* One corrected machine check: worth knowing, not a problem. */
    hand.wd_counts[HWINFO_WD_MCE] = 1;
    hand.wd_mca_corrected = 1;
    hand.wd_total = 1;
    hand.wd_count = 1;
    hand.wd_events[0] = (struct wd_event){ .uptime_ms = 30000, .kind = HWINFO_WD_MCE,
                                           .text = "corrected machine-check error: bank 3" };
    diagnose(&in, &hand);
    CHECK(has_finding(&hand, SEV_INFO, "Machine-check errors", "bank 3"), "corrected MCE");
    CHECK(hand.verdict == VERDICT_HEALTHY, "a corrected error alone stays healthy");

    /* A hung thread: a problem, with the thread and its wait. */
    hand.wd_counts[HWINFO_WD_HUNG] = 1;
    hand.wd_total = 2;
    hand.wd_count = 2;
    hand.wd_events[1] = (struct wd_event){ .uptime_ms = 61000, .kind = HWINFO_WD_HUNG,
        .text = "hung thread: 'nvme0' (id 41, kernel) waits for 'nvme queue' for 120s" };
    diagnose(&in, &hand);
    CHECK(has_finding(&hand, SEV_PROBLEM, "Hung threads", "'nvme queue'"), "hung finding");
    CHECK(hand.verdict == VERDICT_PROBLEM, "a hung thread is a problem");

    /* The report: the watchdog section and the sources. */
    hand.irq_source_count = 2;
    hand.irq_source_total = 3;
    hand.irq_sources[0] = (struct irq_source){ .name = "IRQ 1", .kind = HWINFO_IRQ_LEGACY,
                                               .vector = 33, .cpu = 0, .count = 812, .rate = -1 };
    hand.irq_sources[1] = (struct irq_source){ .name = "nvme0 queue 1 (01:00.0)",
                                               .kind = HWINFO_IRQ_MSIX, .vector = 66, .cpu = 3,
                                               .count = 123456, .rate = 2500000 };
    static char text[64 * 1024];
    size_t n = report_build(&hand, NULL, "test", text, sizeof text);
    CHECK(n > 200, "report length %zu", n);
    CHECK(strstr(text, "Kernel watchdog") != NULL && strstr(text, "Looked 600 times") != NULL,
          "watchdog heading");
    CHECK(strstr(text, "hung threads 1") != NULL, "watchdog counts");
    const char *ev = strstr(text, "Hung thread ");
    CHECK(ev != NULL && strstr(ev, "hung thread: 'nvme0'") != NULL, "watchdog event row");
    CHECK(strstr(text, "Interrupts by source") != NULL, "sources heading");
    const char *row = strstr(text, "nvme0 queue 1 (01:00.0)");
    CHECK(row != NULL && strstr(row, "MSI-X") != NULL && strstr(row, "2500") != NULL,
          "an MSI-X row with its rate");
    CHECK(strstr(text, "(1 more not listed)") != NULL, "truncation said");
    CHECK(strstr(text, "steps of 16") == NULL, "exact counts: no coarse note");
    hand.irq_coarse = true;             /* not root (K473): the note says why */
    n = report_build(&hand, NULL, "test", text, sizeof text);
    CHECK(strstr(text, "(counts and rates in steps of 16: exact only for root)") != NULL,
          "coarse counts said");
    hand.irq_coarse = false;
    hand.wd_valid = false;
    hand.irq_source_count = 0;
    report_build(&hand, NULL, "test", text, sizeof text);
    CHECK(strstr(text, "does not answer HWINFO_WATCHDOG") != NULL, "an older kernel said");
    CHECK(strstr(text, "lists only the legacy lines") != NULL, "no sources said");
    CHECK(strcmp(wd_kind_name(HWINFO_WD_STORM), "Interrupt storm") == 0 &&
          strcmp(irq_kind_name(HWINFO_IRQ_MSI), "MSI") == 0, "kind names");
}

/* ---------------------------------------- the snapshot swap, threaded -- */

#define SWAP_ROUNDS 400

static volatile bool writer_done;

static void fill(struct snapshot *s, uint64_t round)
{
    /* Everything derived from `round`, so a reader can tell a whole
     * snapshot from a torn one. */
    s->uptime_ms = round;
    s->sensor_count = SENSORS_MAX;
    for (uint32_t i = 0; i < SENSORS_MAX; i++) {
        s->sensors[i].value = (int64_t)round;
        s->sensors[i].min = (int64_t)round * 2;
        if (i % 16 == 0)
            yield();                    /* invite the reader in mid-write */
    }
    s->events_total = round * 3;
}

static int writer_main(void *argument)
{
    (void)argument;
    for (uint64_t round = 1; round <= SWAP_ROUNDS; round++) {
        struct snapshot *s = snapshot_begin_write();
        fill(s, round);
        snapshot_publish(s);
    }
    writer_done = true;
    return 0;
}

static void test_snapshots(void)
{
    writer_done = false;
    thread_t thread;
    int err = thread_create_sized(&thread, writer_main, NULL, 64 * 1024);
    CHECK(err == 0, "writer thread: %d", err);
    if (err != 0)
        return;
    uint64_t last_seq = 0, reads = 0, torn = 0, backwards = 0;
    uint64_t deadline = uptime_ms() + 20000;
    while (uptime_ms() < deadline) {
        bool done = writer_done;
        const struct snapshot *s = snapshot_acquire();
        if (s != NULL) {
            reads++;
            if (s->seq < last_seq)
                backwards++;
            last_seq = s->seq;
            uint64_t round = s->uptime_ms;
            bool whole = s->events_total == round * 3 && s->sensor_count == SENSORS_MAX;
            for (uint32_t i = 0; whole && i < SENSORS_MAX; i++) {
                if (s->sensors[i].value != (int64_t)round || s->sensors[i].min != (int64_t)round * 2)
                    whole = false;
                if (i % 32 == 0)
                    yield();            /* let the writer run while we hold it */
            }
            torn += !whole;
            snapshot_release(s);
        }
        if (done)
            break;
        yield();
    }
    int code = -1;
    err = thread_join(thread, &code);
    CHECK(err == 0 && code == 0, "writer joined");
    CHECK(writer_done, "the writer finished");
    CHECK(reads > 0, "read some snapshots");
    CHECK(torn == 0, "%lu of %lu snapshots were torn", (unsigned long)torn, (unsigned long)reads);
    CHECK(backwards == 0, "the sequence went back %lu times", (unsigned long)backwards);
    const struct snapshot *s = snapshot_acquire();
    CHECK(s != NULL && s->uptime_ms == SWAP_ROUNDS, "the newest is the last written");
    if (s != NULL)
        snapshot_release(s);

    /* The window takes the newer before it gives back the older (take_new,
     * audit 17, S1): the older's release must not free the newer for the
     * writer, however often the sampler publishes after it. */
    const struct snapshot *older = snapshot_acquire();
    for (int i = 0; i < 2; i++)
        snapshot_publish(snapshot_begin_write());
    const struct snapshot *newer = snapshot_acquire();
    CHECK(older != NULL && newer != NULL && older != newer, "two snapshots held in turn");
    snapshot_release(older);
    bool hit = false;
    for (int i = 0; i < 4; i++) {
        struct snapshot *w = snapshot_begin_write();
        hit |= w == newer;
        snapshot_publish(w);
    }
    CHECK(!hit, "the writer never took the snapshot on the screen");
    snapshot_release(newer);
    const struct inventory *old_inv = inventory_acquire();
    for (int i = 0; i < 2; i++)
        inventory_publish(inventory_begin_write());
    const struct inventory *new_inv = inventory_acquire();
    CHECK(new_inv != NULL && new_inv != old_inv, "two inventories held in turn");
    inventory_release(old_inv);
    hit = false;
    for (int i = 0; i < 4; i++) {
        struct inventory *w = inventory_begin_write();
        hit |= w == new_inv;
        inventory_publish(w);
    }
    CHECK(!hit, "the writer never took the inventory on the screen");
    inventory_release(new_inv);
}

/* The sampler's sensor table (audit 17, S5): full of keys seen lately, a
 * new key gets no slot; a key gone 10 minutes gives its slot up. */
static void test_sensor_table(void)
{
    const uint64_t base = 1ull << 40;       /* later than any real sample */
    char key[32];
    uint32_t took = 0, refused = 0;
    for (uint32_t i = 0; i < SENSORS_MAX + 20; i++) {
        snprintf(key, sizeof key, "test.old.%u", i);
        if (sampler_track_for_test(key, base))
            took++;
        else
            refused++;
    }
    CHECK(took <= SENSORS_MAX && refused >= 20, "a full table: %u taken, %u refused",
          took, refused);
    /* Ten minutes on, half the old keys still seen: new keys get the
     * slots of the ones gone, and only those. */
    const uint64_t later = base + 10ull * 60 * 1000;
    for (uint32_t i = 0; i < SENSORS_MAX / 2; i++) {
        snprintf(key, sizeof key, "test.old.%u", i);
        sampler_track_for_test(key, later - 1);
    }
    uint32_t renewed = 0;
    for (uint32_t i = 0; i < 20; i++) {
        snprintf(key, sizeof key, "test.new.%u", i);
        renewed += sampler_track_for_test(key, later);
    }
    CHECK(renewed == 20, "keys gone 10 minutes give their slots up: %u of 20", renewed);
    bool kept = true;
    for (uint32_t i = 0; i < SENSORS_MAX / 2; i++) {
        snprintf(key, sizeof key, "test.old.%u", i);
        kept &= sampler_track_for_test(key, later);
    }
    CHECK(kept, "keys still seen keep their slots");
}

static void test_services(void)
{
    test_sensor_table();
    char text[160];
    /* Every state in words, and a number nobody knows. */
    EXPECT_TEXT(init_state_text(INIT_STATE_STOPPED), "stopped");
    EXPECT_TEXT(init_state_text(INIT_STATE_STARTING), "starting");
    EXPECT_TEXT(init_state_text(INIT_STATE_READY), "ready");
    EXPECT_TEXT(init_state_text(INIT_STATE_STOPPING), "stopping");
    EXPECT_TEXT(init_state_text(INIT_STATE_WAITING), "waiting to restart");
    EXPECT_TEXT(init_state_text(INIT_STATE_FAILED), "failed");
    EXPECT_TEXT(init_state_text(77), "unknown");
    /* The colours. */
    CHECK(service_state_status(INIT_STATE_READY) == STATUS_OK, "ready is green");
    CHECK(service_state_status(INIT_STATE_STARTING) == STATUS_WARN, "starting is amber");
    CHECK(service_state_status(INIT_STATE_WAITING) == STATUS_WARN, "waiting is amber");
    CHECK(service_state_status(INIT_STATE_STOPPING) == STATUS_WARN, "stopping is amber");
    CHECK(service_state_status(INIT_STATE_FAILED) == STATUS_BAD, "failed is red");
    CHECK(service_state_status(INIT_STATE_STOPPED) == STATUS_NONE, "stopped is grey");
    CHECK(service_state_status(200) == STATUS_NONE, "unknown is grey");
    /* Notes: in a fixed order, only the five that are notes, cut cleanly. */
    init_flags_text(0, text, sizeof text);
    EXPECT_TEXT(text, "");
    init_flags_text(INIT_SERVICE_WANTED | INIT_SERVICE_EXITED, text, sizeof text);
    EXPECT_TEXT(text, "");
    init_flags_text(INIT_SERVICE_CRITICAL | INIT_SERVICE_PROTECTED | INIT_SERVICE_WANTED, text,
                    sizeof text);
    EXPECT_TEXT(text, "critical, protected");
    init_flags_text(INIT_SERVICE_LEFT_OUT | INIT_SERVICE_SESSION, text, sizeof text);
    EXPECT_TEXT(text, "session, left out of this boot");
    init_flags_text(INIT_SERVICE_NET, text, sizeof text);
    EXPECT_TEXT(text, "network service");
    init_flags_text(0xFF, text, sizeof text);
    EXPECT_TEXT(text, "critical, protected, session, network service, account service, left out of "
                      "this boot");
    init_flags_text(INIT_SERVICE_CRITICAL | INIT_SERVICE_PROTECTED, text, 12);
    EXPECT_TEXT(text, "critical, p");
    /* Since when. */
    init_since_text(0, text, sizeof text);
    EXPECT_TEXT(text, "0.0 s after boot");
    init_since_text(12345, text, sizeof text);
    EXPECT_TEXT(text, "12.3 s after boot");
    init_since_text(59999, text, sizeof text);
    EXPECT_TEXT(text, "59.9 s after boot");
    init_since_text(247000, text, sizeof text);
    EXPECT_TEXT(text, "4 min 07 s after boot");
    init_since_text(7500000, text, sizeof text);
    EXPECT_TEXT(text, "2 h 05 min after boot");
    /* The last exit: none until a run ended, then describe_exit_code's words. */
    struct init_service_status st;
    memset(&st, 0, sizeof st);
    st.last_exit = 3;
    init_last_exit_text(&st, text, sizeof text);
    EXPECT_TEXT(text, "none yet");
    st.flags = INIT_SERVICE_EXITED;
    init_last_exit_text(&st, text, sizeof text);
    EXPECT_TEXT(text, "exit code 3");
    st.last_exit = EXIT_KILLED;
    init_last_exit_text(&st, text, sizeof text);
    EXPECT_TEXT(text, "killed");
    st.last_exit = EXIT_SIGNALED(10);
    init_last_exit_text(&st, text, sizeof text);
    EXPECT_TEXT(text, "ended by signal 10");
    /* Names: 1 to 31 of letters, digits, '-' and '_'. */
    CHECK(init_service_name_valid("securityk"), "securityk");
    CHECK(init_service_name_valid("net-d_2"), "net-d_2");
    CHECK(init_service_name_valid("abcdefghijklmnopqrstuvwxyz01234"), "31 characters");
    CHECK(!init_service_name_valid("abcdefghijklmnopqrstuvwxyz012345"), "32 characters");
    CHECK(!init_service_name_valid(""), "empty");
    CHECK(!init_service_name_valid(NULL), "NULL");
    CHECK(!init_service_name_valid("a b"), "a space");
    CHECK(!init_service_name_valid("../x"), "a path");
    CHECK(!init_service_name_valid("caf\xC3\xA9"), "not ASCII");
    /* The summary line. */
    struct init_service_brief list[5];
    memset(list, 0, sizeof list);
    list[0].state = INIT_STATE_READY;
    list[1].state = INIT_STATE_READY;
    list[2].state = INIT_STATE_FAILED;
    list[3].state = INIT_STATE_STOPPED;
    list[4].state = INIT_STATE_WAITING;
    services_summary(list, 5, 5, text, sizeof text);
    EXPECT_TEXT(text, "5 services: 2 ready, 1 failed, 1 waiting to restart, 1 stopped");
    services_summary(list, 1, 1, text, sizeof text);
    EXPECT_TEXT(text, "1 service: 1 ready");
    services_summary(list, 0, 0, text, sizeof text);
    EXPECT_TEXT(text, "0 services");
    services_summary(list, 2, 70, text, sizeof text);
    EXPECT_TEXT(text, "70 services: 2 ready (2 of 70 shown)");
    services_summary(list, 5, 5, text, 20);
    EXPECT_TEXT(text, "5 services: 2 ready");
}

static void test_boot_security(void)
{
    static struct hwinfo_system sy;
    char value[96], detail[320], why[96];
    /* An older kernel: version 1, the first part only; it must still be
     * accepted, and the boot check reads "not reported". */
    memset(&sy, 0xAB, sizeof sy);
    sy.h.size = HWINFO_SYSTEM_V1_SIZE;
    sy.h.version = 1;
    CHECK(answer_ok_version(HWINFO_SYSTEM_V1_SIZE, &sy, sizeof sy, 2, why, sizeof why),
          "a version 1 system answer: %s", why);
    CHECK(sy.secure_boot == 0 && sy.boot_hashes == 0, "the missing part reads 0");
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_UNCHECKED &&
          strstr(value, "not reported") != NULL, "version 1: %s", value);
    sy.h.version = 3;
    CHECK(!answer_ok_version(HWINFO_SYSTEM_V1_SIZE, &sy, sizeof sy, 2, why, sizeof why),
          "system version 3 refused");

    /* Version 2: the four cases a person must tell apart. */
    memset(&sy, 0, sizeof sy);
    sy.h.size = sizeof sy;
    sy.h.version = 2;
    sy.secure_boot = HWINFO_SECURE_BOOT_ON;
    sy.shim_validation = 1;
    sy.boot_hashes = HWINFO_BOOT_HASH_OK;
    sy.boot_files_checked = 92;
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_OK &&
          strstr(value, "Verified") != NULL && strstr(value, "92") != NULL,
          "signed and checked: %s", value);
    sy.shim_validation = -1;            /* not known: never counts as checked */
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_INFO &&
          strstr(detail, "not known") != NULL, "shim's checks unknown: %s", detail);
    sy.shim_validation = 0;             /* mokutil --disable-validation */
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_INFO &&
          strstr(detail, "shim") != NULL, "shim's checks off: %s", detail);
    sy.shim_validation = 1;
    sy.secure_boot = HWINFO_SECURE_BOOT_OFF;
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_INFO &&
          strstr(value, "Files checked") != NULL && strstr(value, "off") != NULL,
          "hashes without Secure Boot: %s", value);
    sy.boot_hashes = HWINFO_BOOT_HASH_FAILED;
    sy.boot_files_mismatched = 1;
    snprintf(sy.boot_first_problem, sizeof sy.boot_first_problem, "/boot/bin/desktop");
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_PROBLEM &&
          strstr(detail, "/boot/bin/desktop") != NULL, "a changed file: %s", detail);
    sy.boot_hashes = HWINFO_BOOT_HASH_NONE;
    sy.secure_boot = HWINFO_SECURE_BOOT_NOT_UEFI;
    CHECK(boot_security(&sy, value, sizeof value, detail, sizeof detail) == SEV_INFO &&
          strstr(value, "Not verified") != NULL && strstr(value, "BIOS") != NULL,
          "nothing checked: %s", value);

    /* The boot policy (reserved fields of version 2: 0 = not reported). */
    sy.boot_policy = 0;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_UNCHECKED,
          "no policy reported: %s", value);
    sy.boot_policy = HWINFO_BOOT_POLICY_DEVELOPMENT;
    sy.boot_would_rescue = 0;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_INFO &&
          strstr(value, "Development") != NULL, "development: %s", value);
    sy.boot_would_rescue = 1;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_ATTENTION &&
          strstr(detail, "would have stopped") != NULL, "development, would stop: %s", detail);
    sy.boot_policy = sy.boot_policy_built = HWINFO_BOOT_POLICY_RELEASE;
    sy.boot_policy_verdict = HWINFO_BOOT_VERDICT_MET;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_OK &&
          strcmp(value, "Release: met") == 0, "release met: %s", value);
    sy.boot_policy_verdict = HWINFO_BOOT_VERDICT_DEGRADED;
    sy.boot_files_left_out = 2;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_ATTENTION &&
          strstr(value, "2 optional") != NULL, "release degraded: %s", value);
    sy.boot_policy_verdict = HWINFO_BOOT_VERDICT_RESCUE;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_PROBLEM &&
          strstr(value, "NOT met") != NULL && strstr(detail, "/boot/bin/desktop") != NULL,
          "release not met: %s / %s", value, detail);
    sy.boot_policy_built = HWINFO_BOOT_POLICY_DEVELOPMENT;
    CHECK(boot_policy_state(&sy, value, sizeof value, detail, sizeof detail) == SEV_PROBLEM &&
          strstr(value, "bootpolicy=release") != NULL, "tightened at the menu: %s", value);

    /* Version 3: the boot options, in words. */
    char options[HWINFO_BOOT_OPTIONS_MAX + 64];
    sy.h.version = 3;
    CHECK(answer_ok_version(sizeof sy, &sy, sizeof sy, 3, why, sizeof why),
          "a version 3 system answer: %s", why);
    sy.boot_options[0] = '\0';
    boot_options_text(&sy, options, sizeof options);
    CHECK(strstr(options, "normal") != NULL, "no options: %s", options);
    snprintf(sy.boot_options, sizeof sy.boot_options, "msi=off intremap=off timer=periodic");
    boot_options_text(&sy, options, sizeof options);
    CHECK(strncmp(options, "safe mode (", 11) == 0, "safe mode: %s", options);
    snprintf(sy.boot_options, sizeof sy.boot_options, "usbdisk=rw");
    boot_options_text(&sy, options, sizeof options);
    CHECK(strstr(options, "writing to USB disks") != NULL, "USB writing: %s", options);
    snprintf(sy.boot_options, sizeof sy.boot_options, "notusbdisk=rwx");
    boot_options_text(&sy, options, sizeof options);
    CHECK(strcmp(options, "notusbdisk=rwx") == 0, "only whole words count: %s", options);
    snprintf(sy.boot_options, sizeof sy.boot_options, "msi=off intremap=off nvme=rw usbdisk=rw");
    boot_options_text(&sy, options, sizeof options);
    CHECK(strcmp(options, "safe mode; writing to USB disks; writing to NVMe disks "
                 "(msi=off intremap=off nvme=rw usbdisk=rw)") == 0, "every option: %s", options);
    /* K1432: the old names of the security switch mean nothing any more
     * (initk dropped them): shown as words, never as "the security
     * service off". */
    snprintf(sy.boot_options, sizeof sy.boot_options, "securityk=off securityd=off quiet");
    boot_options_text(&sy, options, sizeof options);
    CHECK(strcmp(options, "securityk=off securityd=off quiet") == 0,
          "old names are only words: %s", options);
    snprintf(sy.boot_options, sizeof sy.boot_options, "service.securityk=off quiet");
    boot_options_text(&sy, options, sizeof options);
    CHECK(strcmp(options, "the security service off (service.securityk=off quiet)") == 0,
          "unknown words only shown: %s", options);
    char tiny[8];
    boot_options_text(&sy, tiny, sizeof tiny);
    CHECK(strlen(tiny) == sizeof tiny - 1, "cut, never past the buffer: %s", tiny);
    sy.h.size = HWINFO_SYSTEM_V2_SIZE;
    boot_options_text(&sy, options, sizeof options);
    CHECK(strstr(options, "not reported") != NULL, "version 2 kernel: %s", options);
    sy.h.size = HWINFO_SYSTEM_V3_SIZE;
    boot_options_text(&sy, options, sizeof options);
    CHECK(strstr(options, "not reported") == NULL, "version 3 kernel: %s", options);

    /* Version 4: the boot's steps. */
    char text[512];
    boot_time_text(&sy, text, sizeof text);
    CHECK(strstr(text, "not reported") != NULL, "version 3 kernel: %s", text);
    sy.h.size = sizeof sy;
    memset(sy.boot_step_ms, 0, sizeof sy.boot_step_ms);
    sy.boot_step_ms[HWINFO_BOOT_STEP_KERNEL_READY] = 1240;
    boot_time_text(&sy, text, sizeof text);
    CHECK(strcmp(text, "kernel ready at 1.2 s") == 0, "kernel only: %s", text);
    sy.boot_step_ms[HWINFO_BOOT_STEP_LOGIN_SHOWN] = 2100;
    boot_time_text(&sy, text, sizeof text);
    CHECK(strcmp(text, "login screen after 2.1 s (kernel ready at 1.2 s)") == 0,
          "login shown: %s", text);
    desktop_time_text(&sy, text, sizeof text);
    CHECK(text[0] == '\0', "no desktop yet: %s", text);
    sy.boot_step_ms[HWINFO_BOOT_STEP_PASSWORD_ACCEPTED] = 9800;
    sy.boot_step_ms[HWINFO_BOOT_STEP_DESKTOP_FRAME] = 10250;
    desktop_time_text(&sy, text, sizeof text);
    CHECK(strcmp(text, "on screen 0.4 s after the password") == 0, "desktop: %s", text);
    sy.boot_step_ms[HWINFO_BOOT_STEP_DESKTOP_READY] = 10900;
    desktop_time_text(&sy, text, sizeof text);
    CHECK(strcmp(text, "ready 1.1 s after the password") == 0, "desktop ready: %s", text);
    boot_steps_report(&sy, text, sizeof text);
    CHECK(strstr(text, "10250 ms") != NULL && strstr(text, "Desktop ready") != NULL,
          "report: %s", text);
}

/* The boot stages' report (HWINFO_BOOT_STAGES): each outcome in words,
 * workers under their stage, a hostile answer made safe. */
static void test_boot_stages(void)
{
    static struct hwinfo_boot_stages b;
    char text[4096];
    memset(&b, 0, sizeof b);
    boot_stages_report(&b, "EINVAL", text, sizeof text);
    CHECK(strstr(text, "not reported by this kernel (EINVAL)") != NULL, "old kernel: %s", text);
    boot_stages_report(&b, "", text, sizeof text);
    CHECK(strstr(text, "not reported") != NULL, "empty answer: %s", text);

    b.h.size = sizeof b;
    b.h.version = 1;
    b.timed = 1;
    b.stage_count = 3;
    b.worker_count = 2;
    b.total_ms = 4321;
    snprintf(b.stages[0].name, sizeof b.stages[0].name, "devices");
    b.stages[0].start_ms = 100;
    b.stages[0].end_ms = 11000;
    b.stages[0].deadline_ms = 10000;
    b.stages[0].outcome = HWINFO_BOOT_OUTCOME_OVERRAN;
    snprintf(b.stages[1].name, sizeof b.stages[1].name, "storage");
    b.stages[1].start_ms = 11000;
    b.stages[1].end_ms = 41000;
    b.stages[1].deadline_ms = 30000;
    b.stages[1].outcome = HWINFO_BOOT_OUTCOME_FINISHED_LATE;
    b.stages[1].flags = HWINFO_BOOT_STAGE_FAILED | HWINFO_BOOT_STAGE_CONTAINED;
    snprintf(b.stages[1].problem, sizeof b.stages[1].problem, "did not finish (ahci)");
    snprintf(b.stages[2].name, sizeof b.stages[2].name, "security");
    b.stages[2].start_ms = 41000;
    b.stages[2].deadline_ms = 5000;
    b.stages[2].outcome = HWINFO_BOOT_OUTCOME_RECOVERY;
    b.stages[2].flags = HWINFO_BOOT_STAGE_FAILED;       /* masked: no text */
    snprintf(b.workers[0].name, sizeof b.workers[0].name, "ahci");
    b.workers[0].stage = 1;
    b.workers[0].start_ms = 11000;
    b.workers[0].end_ms = 44000;
    b.workers[0].deadline_ms = 30000;
    b.workers[0].outcome = HWINFO_BOOT_OUTCOME_FINISHED_LATE;
    snprintf(b.workers[1].name, sizeof b.workers[1].name, "nvme");
    b.workers[1].stage = 1;
    b.workers[1].start_ms = 11000;
    b.workers[1].end_ms = 11200;
    b.workers[1].deadline_ms = 30000;
    b.workers[1].outcome = HWINFO_BOOT_OUTCOME_IN_TIME;
    boot_stages_report(&b, "", text, sizeof text);
    CHECK(strstr(text, "OVERRAN its deadline") != NULL, "overran: %s", text);
    CHECK(strstr(text, "problem: did not finish (ahci)") != NULL, "problem: %s", text);
    CHECK(strstr(text, "(only root sees what)") != NULL, "masked problem: %s", text);
    CHECK(strstr(text, "HUNG: recovery") != NULL, "recovery: %s", text);
    CHECK(strstr(text, "41000 -> ...") != NULL, "still running: %s", text);
    const char *storage = strstr(text, "storage"), *ahci = strstr(text, "worker ahci");
    const char *nvme = strstr(text, "worker nvme"), *security = strstr(text, "security");
    CHECK(storage != NULL && ahci != NULL && nvme != NULL && security != NULL &&
          storage < ahci && ahci < nvme && nvme < security, "workers under storage: %s", text);
    CHECK(ahci != NULL && strstr(ahci, "finished LATE") != NULL, "finished late: %s", text);
    CHECK(strstr(text, "4321 ms from the kernel's first instruction") != NULL, "total: %s",
          text);
    char tiny[40];
    memset(tiny, 'x', sizeof tiny);
    boot_stages_report(&b, "", tiny, sizeof tiny);
    CHECK(memchr(tiny, '\0', sizeof tiny) != NULL, "a small buffer stays a string");
    CHECK(strcmp(boot_outcome_text(99), "unknown") == 0, "an unknown outcome");

    /* A hostile answer: counts past the arrays, names without an end. */
    b.stage_count = 1000;
    b.worker_count = 1000;
    memset(b.stages[0].name, 'A', sizeof b.stages[0].name);
    memset(b.workers[15].name, 'B', sizeof b.workers[15].name);
    boot_stages_fix(&b);
    CHECK(b.stage_count == HWINFO_BOOT_STAGES_MAX && b.worker_count == HWINFO_BOOT_WORKERS_MAX,
          "counts clamped: %u %u", b.stage_count, b.worker_count);
    CHECK(b.stages[0].name[sizeof b.stages[0].name - 1] == '\0' &&
          b.workers[15].name[sizeof b.workers[15].name - 1] == '\0', "names ended");
    boot_stages_report(&b, "", text, sizeof text);
    CHECK(text[0] != '\0', "a fixed hostile answer still reads");
}

static void driver(struct hwinfo_driver *d, const char *name, uint8_t kind, uint8_t state,
                   uint16_t devices)
{
    memset(d, 0, sizeof *d);
    snprintf(d->name, sizeof d->name, "%s", name);
    snprintf(d->what, sizeof d->what, "what %s does", name);
    d->kind = kind;
    d->state = state;
    d->devices = devices;
    for (uint16_t i = 0; i < devices && i < HWINFO_DRIVER_DEVICES_MAX; i++)
        snprintf(d->device[i], sizeof d->device[i], "dev%u", i);
}

static void test_drivers(void)
{
    struct hwinfo_driver list[4];
    char text[200];
    driver(&list[0], "ahci", HWINFO_DRIVER_STORAGE, HWINFO_DRIVER_RUNNING, 2);
    driver_devices_text(&list[0], text, sizeof text);
    CHECK(strcmp(text, "dev0, dev1") == 0, "two devices: %s", text);
    driver(&list[1], "nvme", HWINFO_DRIVER_STORAGE, HWINFO_DRIVER_RUNNING, 6);
    driver_devices_text(&list[1], text, sizeof text);
    CHECK(strcmp(text, "dev0, dev1, dev2, dev3 and 2 more") == 0, "more than named: %s", text);
    driver(&list[2], "iwlwifi", HWINFO_DRIVER_NETWORK, HWINFO_DRIVER_FAILED, 0);
    snprintf(list[2].message, sizeof list[2].message, "00:14.3: Firmware missing");
    list[2].failures = 1;
    driver_devices_text(&list[2], text, sizeof text);
    CHECK(strcmp(text, "00:14.3: Firmware missing") == 0, "failed: %s", text);
    driver(&list[3], "rtl8168", HWINFO_DRIVER_NETWORK, HWINFO_DRIVER_UNUSED, 0);
    driver_devices_text(&list[3], text, sizeof text);
    CHECK(strcmp(text, "no device for it") == 0, "unused: %s", text);
    char tiny[6];
    driver_devices_text(&list[1], tiny, sizeof tiny);
    CHECK(strlen(tiny) == sizeof tiny - 1, "cut, never past the buffer: %s", tiny);
    drivers_summary(list, 4, text, sizeof text);
    CHECK(strcmp(text, "4 drivers: 2 running, 1 failed, 1 not used") == 0, "summary: %s", text);
    CHECK(strcmp(driver_state_name(HWINFO_DRIVER_OFF), "Turned off") == 0, "off");
    CHECK(strcmp(driver_kind_name(HWINFO_DRIVER_FILE_SYSTEM), "File systems") == 0, "kind");
    CHECK(strcmp(driver_kind_name(99), "Other") == 0, "an unknown kind");

    /* Diagnostics: a failed driver needs attention; none failed passes. */
    make_snapshot(&hand);
    hand.drivers_valid = true;
    hand.driver_count = 4;
    memcpy(hand.drivers, list, sizeof list);
    struct diag_input in = { .snap = &hand, .irq_storm_line = 0xFF };
    diagnose(&in, &hand);
    bool told = false;
    for (uint32_t i = 0; i < hand.finding_count; i++)
        told |= hand.findings[i].severity == SEV_ATTENTION &&
                strstr(hand.findings[i].title, "iwlwifi") != NULL &&
                strstr(hand.findings[i].detail, "Firmware missing") != NULL;
    CHECK(told, "a failed driver is a finding");
    CHECK(hand.verdict == VERDICT_ATTENTION, "and needs attention: %s",
          verdict_name((enum verdict)hand.verdict));
    hand.drivers[2].state = HWINFO_DRIVER_UNUSED;
    diagnose(&in, &hand);
    bool passed = false;
    for (uint32_t i = 0; i < hand.finding_count; i++)
        passed |= hand.findings[i].severity == SEV_OK &&
                  strcmp(hand.findings[i].area, "Drivers") == 0;
    CHECK(passed, "no failed driver: passed");
    /* A PS/2 port nobody answers on is normal for a laptop with an I2C
     * touchpad (K256): told, not "Attention". */
    driver(&hand.drivers[2], "ps2mouse", HWINFO_DRIVER_INPUT, HWINFO_DRIVER_FAILED, 0);
    diagnose(&in, &hand);
    bool mouse_info = false, mouse_attention = false;
    for (uint32_t i = 0; i < hand.finding_count; i++) {
        if (strcmp(hand.findings[i].area, "Drivers") != 0)
            continue;
        mouse_info |= hand.findings[i].severity == SEV_INFO &&
                      strstr(hand.findings[i].detail, "I2C") != NULL;
        mouse_attention |= hand.findings[i].severity == SEV_ATTENTION;
    }
    CHECK(mouse_info && !mouse_attention, "no PS/2 mouse: Info about I2C, not Attention");
    /* With Intel's serial-IO I2C controllers in the PCI list (the Legion:
     * 00:15.0 and 00:15.1), it says the touchpad is probably on I2C and
     * where; a look-alike at another slot, or another vendor, is not one. */
    bool had_dp = hand.devpower_valid;
    uint32_t had_dp_count = hand.devpower_count;
    struct hwinfo_devpower_fn had_dp_fns[4];
    memcpy(had_dp_fns, hand.devpower, sizeof had_dp_fns);
    memset(hand.devpower, 0, sizeof had_dp_fns);
    hand.devpower_valid = true;
    hand.devpower_count = 4;
    for (int k = 0; k < 4; k++) {
        hand.devpower[k].vendor = 0x8086;
        hand.devpower[k].class_code = 0x0C;
        hand.devpower[k].subclass = 0x80;
        hand.devpower[k].slot = 0x15;
        hand.devpower[k].function = (uint8_t)k;
    }
    hand.devpower[2].slot = 0x1E;        /* serial IO UART/SPI: not I2C    */
    hand.devpower[3].vendor = 0x1022;    /* not Intel                      */
    diagnose(&in, &hand);
    bool probably = false;
    for (uint32_t i = 0; i < hand.finding_count; i++)
        probably |= hand.findings[i].severity == SEV_INFO &&
                    strcmp(hand.findings[i].title, "The touchpad is probably on I2C") == 0 &&
                    strstr(hand.findings[i].detail, "2 I2C serial bus controllers") != NULL &&
                    strstr(hand.findings[i].detail, "00:15.0, 00:15.1") != NULL &&
                    strstr(hand.findings[i].detail, "no driver for yet") != NULL;
    CHECK(probably, "I2C controllers: the touchpad is probably on I2C, with where");
    hand.devpower_count = 1;
    hand.devpower[0].slot = 0x1E;
    diagnose(&in, &hand);
    probably = false;
    for (uint32_t i = 0; i < hand.finding_count; i++)
        probably |= strcmp(hand.findings[i].title, "The touchpad is probably on I2C") == 0;
    CHECK(!probably, "no I2C controller: no I2C guess");
    hand.devpower_valid = had_dp;
    hand.devpower_count = had_dp_count;
    memcpy(hand.devpower, had_dp_fns, sizeof had_dp_fns);
    memcpy(hand.drivers, list, sizeof list);

    /* The report lists them, and the services. */
    hand.drivers[2].state = HWINFO_DRIVER_FAILED;
    hand.services_read = true;
    hand.services_error = 0;
    hand.service_count = hand.service_total = 1;
    memset(&hand.services[0], 0, sizeof hand.services[0]);
    snprintf(hand.services[0].name, sizeof hand.services[0].name, "diskk");
    hand.services[0].state = INIT_STATE_READY;
    hand.services[0].restarts = 2;
    static char report[64 * 1024];
    report_build(&hand, NULL, "test", report, sizeof report);
    CHECK(strstr(report, "4 drivers: 2 running, 1 failed, 1 not used") != NULL,
          "drivers in the report");
    CHECK(strstr(report, "00:14.3: Firmware missing") != NULL, "a failure in the report");
    CHECK(strstr(report, "diskk") != NULL && strstr(report, "2 restarts") != NULL,
          "services in the report");
    hand.drivers_valid = false;
    hand.services_error = -ENOENT;
    report_build(&hand, NULL, "test", report, sizeof report);
    CHECK(strstr(report, "does not answer HWINFO_DRIVERS") != NULL, "an older kernel");
    CHECK(strstr(report, "initk is not running") != NULL, "no initk");
}

/* The battery's Diagnostics row: OK, Attention when worn (> 40 %) or
 * critical, cannot-be-checked without the power service. */
static const struct finding *battery_finding(void)
{
    for (uint32_t i = 0; i < hand.finding_count; i++)
        if (strcmp(hand.findings[i].title, "Battery") == 0)
            return &hand.findings[i];
    return NULL;
}

static void test_power(void)
{
    struct diag_input in = { .snap = &hand, .irq_storm_line = 0xFF };
    make_snapshot(&hand);
    diagnose(&in, &hand);
    const struct finding *f = battery_finding();
    CHECK(f != NULL && f->severity == SEV_UNCHECKED, "no power service: cannot check");

    make_snapshot(&hand);
    hand.power_valid = true;
    memset(&hand.power, 0, sizeof hand.power);
    hand.power.flags = HWINFO_POWER_SERVICE | HWINFO_POWER_AC_PRESENT;
    hand.power.battery_count = 1;
    hand.power.percent = 800;
    struct hwinfo_battery *b = &hand.power.batteries[0];
    b->flags = HWINFO_BAT_PRESENT | HWINFO_BAT_BIX;
    b->percent = 800;
    b->wear = 167;
    b->cycles = 12;
    diagnose(&in, &hand);
    f = battery_finding();
    CHECK(f != NULL && f->severity == SEV_OK, "a healthy battery");
    CHECK(f != NULL && strstr(f->detail, "80%, 16.7% worn, on battery") != NULL, "detail: %s",
          f != NULL ? f->detail : "");
    CHECK(hand.verdict == VERDICT_HEALTHY, "healthy verdict");

    b->wear = 401;
    diagnose(&in, &hand);
    f = battery_finding();
    CHECK(f != NULL && f->severity == SEV_ATTENTION, "worn over 40 %%: attention");
    CHECK(hand.verdict == VERDICT_ATTENTION, "attention verdict");

    b->wear = 100;
    b->flags |= HWINFO_BAT_CRITICAL;
    diagnose(&in, &hand);
    f = battery_finding();
    CHECK(f != NULL && f->severity == SEV_ATTENTION, "critical: attention");

    hand.power.batteries[0].flags = 0;
    hand.power.flags |= HWINFO_POWER_AC_ONLINE;
    diagnose(&in, &hand);
    f = battery_finding();
    CHECK(f != NULL && f->severity == SEV_INFO && strstr(f->detail, "mains") != NULL,
          "no battery: said");
}

/* The firmware's sensors, power and events: the pure helpers, the Power
 * and Firmware pages' rows and the report's three new parts, from a
 * snapshot made by hand with the Legion 5's own numbers. */

/* K1048: the backlight card says the level Kovalen set and how - the
 * Legion's case first: dimmed to 50 % through the Intel PWM while the
 * firmware's _BQC still says 100 - then the other ways. `hand` holds a
 * firmware view with a backlight (_BCL levels, _BQC). */
static bool backlight_says(const struct info_row *rows, size_t n, const char *label,
                           const char *part)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(rows[i].label, label) == 0 && strstr(rows[i].value, part) != NULL)
            return true;
    return false;
}

static void test_backlight_set(struct info_row *rows)
{
    uint32_t was_bqc = hand.firmware.backlight_current;
    hand.firmware.backlight_current = 100;
    hand.kit_valid = true;
    memset(&hand.energy, 0, sizeof hand.energy);
    hand.energy.backlight_way = HWINFO_BL_INTEL;
    hand.energy.backlight_flags = HWINFO_BL_READ | HWINFO_BL_PANEL_ON | HWINFO_BL_PWM_ON |
                                  HWINFO_BL_SET;
    hand.energy.backlight_percent = 50;
    hand.energy.backlight_duty = 2400;
    hand.energy.backlight_frequency = 4800;
    size_t n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "Brightness", "50 %") &&
          backlight_says(rows, n, "Brightness", "the Intel GPU's PWM") &&
          backlight_says(rows, n, "PWM duty", "2400 of 4800 (50.0 %)") &&
          !backlight_says(rows, n, "PWM duty", "off") &&
          backlight_says(rows, n, "Firmware (_BQC)", "100") &&
          strcmp(rows[0].label, "Brightness") == 0,
          "the Legion's case: 50 %% by the PWM, _BQC 100 beside it (%zu rows)", n);
    /* an inverted or odd duty is shown as the kernel turned it; a third */
    hand.energy.backlight_duty = 1600;
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "PWM duty", "1600 of 4800 (33.3 %)"), "a third of the period");
    hand.energy.backlight_flags &= ~(HWINFO_BL_PWM_ON | HWINFO_BL_PANEL_ON);
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "PWM duty", "the PWM is off") &&
          backlight_says(rows, n, "PWM duty", "the panel's power is off"), "off: said");
    hand.energy.backlight_flags = HWINFO_BL_SET;            /* registers not read */
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "PWM duty", "could not be read"), "unread registers: said");
    hand.energy.backlight_frequency = 0;                    /* hostile: no division */
    hand.energy.backlight_flags = HWINFO_BL_SET | HWINFO_BL_READ;
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "PWM duty", "could not be read"), "a zero period: no division");
    hand.energy.backlight_way = HWINFO_BL_ACPI;
    hand.energy.backlight_percent = 70;
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "Brightness", "70 %") &&
          backlight_says(rows, n, "Brightness", "_BCM") && !backlight_says(rows, n, "PWM duty", ""),
          "the firmware's _BCM");
    hand.energy.backlight_way = HWINFO_BL_NONE;
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "Brightness", "dimmed in software"), "software dimming");
    hand.energy.backlight_way = HWINFO_BL_UNDECIDED;
    hand.energy.backlight_flags = 0;
    hand.energy.backlight_percent = HWINFO_POWER_UNKNOWN;
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "Brightness", "not set since start") &&
          backlight_says(rows, n, "Brightness", "when the slider first moves"),
          "nothing set yet: said");
    /* no AML interpreter: Kovalen's level still shown, the firmware's not read */
    hand.firmware_valid = false;
    hand.energy.backlight_way = HWINFO_BL_INTEL;
    hand.energy.backlight_flags = HWINFO_BL_SET | HWINFO_BL_READ | HWINFO_BL_PWM_ON |
                                  HWINFO_BL_PANEL_ON;
    hand.energy.backlight_percent = 40;
    hand.energy.backlight_frequency = 1000;
    hand.energy.backlight_duty = 400;
    n = power_backlight_rows(&hand, rows, 16);
    CHECK(backlight_says(rows, n, "Brightness", "40 %") &&
          backlight_says(rows, n, "Firmware (_BQC)", "no AML interpreter"), "without AML");
    hand.firmware_valid = true;
    hand.kit_valid = false;
    memset(&hand.energy, 0, sizeof hand.energy);
    hand.firmware.backlight_current = was_bqc;
}

static void test_firmware(void)
{
    char text[200];
    CHECK(decikelvin_milli(3132) == 40000, "0xC3C is 40.0 C");
    CHECK(decikelvin_milli(2732) == 0 && decikelvin_milli(2632) == -10000, "0 and -10 C");
    struct hwinfo_thermal_sensor t;
    memset(&t, 0, sizeof t);
    t.flags = HWINFO_THERMAL_VALID;
    EXPECT_TEXT(thermal_reason(&t), "");
    t.flags = HWINFO_THERMAL_NO_TMP;
    CHECK(strstr(thermal_reason(&t), "_TMP") != NULL, "no _TMP said");
    t.flags = HWINFO_THERMAL_FAILED;
    CHECK(strstr(thermal_reason(&t), "failed") != NULL, "a failed _TMP said");
    t.flags = HWINFO_THERMAL_BAD_VALUE;
    CHECK(strstr(thermal_reason(&t), "no temperature") != NULL, "a bad value said");
    t.flags = 0;
    EXPECT_TEXT(thermal_reason(&t), "not read yet");
    EXPECT_TEXT(notify_meaning(0x80), "status changed");
    EXPECT_TEXT(notify_meaning(0x81), "information changed");
    EXPECT_TEXT(notify_meaning(0xE5), "device-specific");
    EXPECT_TEXT(notify_meaning(0x40), "reserved");
    struct hwinfo_fw_event e = { .kind = HWINFO_FW_EVENT_NOTIFY, .value = 0x80 };
    fw_event_text(&e, text, sizeof text);
    EXPECT_TEXT(text, "Notify 0x80 (status changed)");
    e.kind = HWINFO_FW_EVENT_EC_QUERY;
    e.value = 0x37;
    fw_event_text(&e, text, sizeof text);
    EXPECT_TEXT(text, "EC query _Q37");
    e.kind = 99;
    fw_event_text(&e, text, sizeof text);
    CHECK(strstr(text, "event 99") != NULL, "an unknown kind: %s", text);
    EXPECT_TEXT(fw_event_kind_name(HWINFO_FW_EVENT_BUTTON), "Power button");
    /* 49.0 Wh at 27.058 W: 1 h 49 min; nothing under 0.1 W. */
    CHECK(minutes_at_rate(49000, 27058) == 109, "49 Wh at 27 W: %ld",
          (long)minutes_at_rate(49000, 27058));
    CHECK(minutes_at_rate(49000, 99) == -1 && minutes_at_rate(49000, 0) == -1 &&
          minutes_at_rate(49000, -5000) == -1, "no estimate below 0.1 W");
    CHECK(minutes_at_rate(HWINFO_POWER_UNKNOWN, 20000) == -1, "unknown energy");
    int64_t hist[5] = { VALUE_INVALID, 20000, 30000, VALUE_INVALID, 10000 };
    int64_t avg = 0, lo = 0, hi = 0;
    CHECK(history_stats(hist, 5, &avg, &lo, &hi) && avg == 20000 && lo == 10000 && hi == 30000,
          "history stats skip gaps: %ld %ld %ld", (long)avg, (long)lo, (long)hi);
    int64_t none[2] = { VALUE_INVALID, VALUE_INVALID };
    CHECK(!history_stats(none, 2, &avg, &lo, &hi) && !history_stats(none, 0, &avg, &lo, &hi),
          "an empty history");
    EXPECT_TEXT(power_state_text(HWINFO_POWER_STATE_DISCHARGING), "discharging");

    /* The fans, from the firmware's device list. */
    make_snapshot(&hand);
    char value[96], detail[240];
    fans_text(&hand, value, sizeof value, detail, sizeof detail);
    EXPECT_TEXT(value, "controlled by the firmware");
    CHECK(strstr(detail, "AML interpreter") != NULL, "no list: %s", detail);
    hand.firmware_valid = true;
    memset(&hand.firmware, 0, sizeof hand.firmware);
    struct hwinfo_firmware *fw = &hand.firmware;
    fw->aml_state = HWINFO_AML_RUNNING;
    fw->aml_version = 0x20240827;
    fw->objects = 4012;
    fw->methods = 1501;
    fw->sci_irq = 9;
    fw->flags = HWINFO_FW_DEVICES_READ;
    strlcpy(fw->ec, "\\_SB.PCI0.LPCB.EC0", sizeof fw->ec);
    fw->device_count = 2;
    strlcpy(fw->devices[0].kind, "battery", sizeof fw->devices[0].kind);
    strlcpy(fw->devices[0].path, "\\_SB.PCI0.LPCB.EC0.BAT0", sizeof fw->devices[0].path);
    strlcpy(fw->devices[1].kind, "Intel thermal sensor", sizeof fw->devices[1].kind);
    strlcpy(fw->devices[1].path, "\\_SB.IETM.SEN1", sizeof fw->devices[1].path);
    fans_text(&hand, value, sizeof value, detail, sizeof detail);
    CHECK(strstr(detail, "no fan device") != NULL, "the Legion's case: %s", detail);
    fw->device_count = 3;
    strlcpy(fw->devices[2].kind, "fan", sizeof fw->devices[2].kind);
    strlcpy(fw->devices[2].path, "\\_SB.FAN0", sizeof fw->devices[2].path);
    fans_text(&hand, value, sizeof value, detail, sizeof detail);
    CHECK(strstr(detail, "\\_SB.FAN0") != NULL, "a fan device named: %s", detail);
    fw->device_count = 2;
    fw->event_count = 2;
    fw->event_sequence = 7;
    hand.uptime_system_ms = 60000;
    fw->events[0] = (struct hwinfo_fw_event){ 6, 30000, HWINFO_FW_EVENT_EC_QUERY, 0x37, "" };
    strlcpy(fw->events[0].path, "\\_SB.PCI0.LPCB.EC0", sizeof fw->events[0].path);
    fw->events[1] = (struct hwinfo_fw_event){ 7, 59000, HWINFO_FW_EVENT_NOTIFY, 0x80, "" };
    strlcpy(fw->events[1].path, "\\_SB.ADP0", sizeof fw->events[1].path);
    fw->backlight_flags = HWINFO_BACKLIGHT_PRESENT | HWINFO_BACKLIGHT_LEVELS |
                          HWINFO_BACKLIGHT_CURRENT;
    fw->backlight_count = 101;
    fw->backlight_ac = 80;
    fw->backlight_battery = 50;
    fw->backlight_min = 0;
    fw->backlight_max = 100;
    fw->backlight_current = 70;
    strlcpy(fw->backlight_path, "\\_SB.PCI0.GFX0.DD1F", sizeof fw->backlight_path);

    /* The battery: the Legion's 27 W idle. */
    hand.power_valid = true;
    memset(&hand.power, 0, sizeof hand.power);
    hand.power.flags = HWINFO_POWER_SERVICE | HWINFO_POWER_AC_PRESENT | HWINFO_POWER_LID_PRESENT |
                       HWINFO_POWER_LID_OPEN;
    hand.power.state = HWINFO_POWER_STATE_DISCHARGING;
    hand.power.percent = 940;
    hand.power.minutes = 108;
    hand.power.battery_count = 1;
    struct hwinfo_battery *b = &hand.power.batteries[0];
    b->flags = HWINFO_BAT_PRESENT | HWINFO_BAT_BIX;
    b->rate_mw = 27058;
    b->voltage_mv = 16270;
    b->design_voltage_mv = HWINFO_POWER_UNKNOWN;
    b->remaining_mwh = 49000;
    b->full_mwh = 52100;
    b->design_mwh = 60000;
    b->wear = 132;
    b->cycles = 619;
    b->warning_mwh = 5213;
    b->low_mwh = 0;
    strlcpy(b->path, "\\_SB.PCI0.LPCB.EC0.BAT0", sizeof b->path);
    struct info_row rows[16];
    size_t n = power_battery_rows(&hand, rows, 16);
    bool rate = false, energy = false, cycles = false, levels = false;
    for (size_t i = 0; i < n; i++) {
        rate |= strcmp(rows[i].label, "Rate") == 0 && strstr(rows[i].value, "27.058 W") != NULL;
        energy |= strstr(rows[i].value, "49.0 Wh left") != NULL &&
                  strstr(rows[i].value, "design 60.0 Wh") != NULL;
        cycles |= strcmp(rows[i].label, "Cycles") == 0 && strcmp(rows[i].value, "619") == 0;
        levels |= strstr(rows[i].value, "warning at 5.2 Wh, low at 0.0 Wh") != NULL;
    }
    CHECK(rate && energy && cycles && levels, "battery rows: rate %d energy %d cycles %d "
          "levels %d", rate, energy, cycles, levels);
    CHECK(power_battery_rows(&hand, rows, 2) == 2, "rows stop at the limit");
    n = power_policy_rows(&hand, rows, 16);
    CHECK(n >= 4 && strcmp(rows[0].label, "Charger") == 0 &&
          strcmp(rows[0].value, "not plugged in") == 0, "charger row: %s",
          n > 0 ? rows[0].value : "");
    hand.kit_valid = false;             /* a kernel without HWINFO_ENERGY */
    n = power_backlight_rows(&hand, rows, 16);
    bool bcl = false, bqc = false;
    for (size_t i = 0; i < n; i++) {
        bcl |= strstr(rows[i].value, "101, from 0 to 100") != NULL;
        bqc |= strcmp(rows[i].label, "Firmware (_BQC)") == 0 && strcmp(rows[i].value, "70") == 0;
    }
    CHECK(bcl && bqc && n > 0 && strcmp(rows[0].label, "Brightness") == 0 &&
          strstr(rows[0].value, "not reported") != NULL,
          "backlight rows: _BCL %d _BQC %d, the level unknown", bcl, bqc);
    test_backlight_set(rows);
    static char lines[12][2][120];
    n = firmware_summary_rows(&hand, lines, 12);
    CHECK(n >= 4 && strstr(lines[0][1], "running") != NULL &&
          strstr(lines[1][1], "4012 objects") != NULL, "summary: %s / %s",
          n > 0 ? lines[0][1] : "", n > 1 ? lines[1][1] : "");

    /* The firmware sensors: one read, one without _TMP. */
    hand.thermal_valid = true;
    memset(&hand.thermal, 0, sizeof hand.thermal);
    hand.thermal.flags = HWINFO_THERMAL_SERVICE;
    hand.thermal.count = 2;
    hand.thermal.poll_ms = HWINFO_THERMAL_POLL_MS;
    struct hwinfo_thermal_sensor *s0 = &hand.thermal.sensors[0];
    s0->flags = HWINFO_THERMAL_VALID | HWINFO_THERMAL_NAMED;
    s0->kind = HWINFO_THERMAL_INT3403;
    s0->current_dk = 3132;
    s0->min_dk = 3112;
    s0->max_dk = 3202;
    strlcpy(s0->name, "CPU sensor", sizeof s0->name);
    strlcpy(s0->path, "\\_SB.IETM.SEN1", sizeof s0->path);
    struct hwinfo_thermal_sensor *s1 = &hand.thermal.sensors[1];
    s1->flags = HWINFO_THERMAL_NO_TMP;
    s1->kind = HWINFO_THERMAL_INT3403;
    strlcpy(s1->name, "Sensor 2", sizeof s1->name);
    strlcpy(s1->path, "\\_SB.IETM.SEN2", sizeof s1->path);
    static char report[32 * 1024];
    report_build_parts(&hand, NULL, "test", REPORT_THERMAL | REPORT_POWER | REPORT_FIRMWARE,
                       report, sizeof report);
    CHECK(strstr(report, "\nTemperatures\n") != NULL && strstr(report, "\nPower\n") != NULL &&
          strstr(report, "\nFirmware (ACPI)\n") != NULL, "the three headings");
    CHECK(strstr(report, "Package temperature") != NULL, "the processor's temperature");
    CHECK(strstr(report, "CPU sensor") != NULL && strstr(report, "40.0 \xC2\xB0""C") != NULL &&
          strstr(report, "since boot 38.0 \xC2\xB0""C - 47.0 \xC2\xB0""C") != NULL,
          "a firmware sensor");
    CHECK(strstr(report, "Sensor 2") != NULL && strstr(report, "temperature method (_TMP)"),
          "a sensor without _TMP");
    CHECK(strstr(report, "Fans: controlled by the firmware.") != NULL, "fans in the report");
    CHECK(strstr(report, "Cycles             619") != NULL, "battery in the report");
    CHECK(strstr(report, "Firmware (_BQC)    70") != NULL, "backlight in the report");
    CHECK(strstr(report, "Intel thermal sensor") != NULL &&
          strstr(report, "\\_SB.IETM.SEN1") != NULL, "devices in the report");
    /* Newest first: the charger's Notify (1 s ago) before the EC query. */
    const char *notify = strstr(report, "Notify 0x80 (status changed)");
    const char *query = strstr(report, "EC query _Q37");
    CHECK(notify != NULL && query != NULL && notify < query, "events newest first");
    CHECK(strstr(report, "Verdict") == NULL && strstr(report, "\nSensors\n") == NULL,
          "only the parts asked for");
    /* An answer without the firmware view or the sensors. */
    hand.thermal_valid = hand.firmware_valid = hand.power_valid = false;
    report_build_parts(&hand, NULL, "test", REPORT_THERMAL | REPORT_POWER | REPORT_FIRMWARE,
                       report, sizeof report);
    CHECK(strstr(report, "needs the AML interpreter") != NULL &&
          strstr(report, "not reported by this kernel") != NULL, "nothing to read, said");
    /* thermal_sensor_of: "acpi.temp.N" only, inside the count. */
    hand.thermal_valid = true;
    CHECK(thermal_sensor_of(&hand, "acpi.temp.1") == s1, "acpi.temp.1");
    CHECK(thermal_sensor_of(&hand, "acpi.temp.2") == NULL &&
          thermal_sensor_of(&hand, "acpi.temp.x") == NULL &&
          thermal_sensor_of(&hand, "cpu.pkg.temp") == NULL, "anything else: none");
}

/* A sensor added to the hand-made snapshot. */
static void add_sensor(const char *key, const char *name, enum unit u, bool valid, int64_t value,
                       const char *reason)
{
    if (hand.sensor_count == SENSORS_MAX)
        return;
    struct sensor *x = &hand.sensors[hand.sensor_count++];
    memset(x, 0, sizeof *x);
    strlcpy(x->key, key, sizeof x->key);
    strlcpy(x->name, name, sizeof x->name);
    x->unit = (uint8_t)u;
    x->valid = valid;
    x->value = value;
    if (reason != NULL)
        strlcpy(x->reason, reason, sizeof x->reason);
}

static bool row_has(const struct info_row *rows, size_t n, const char *label, const char *text)
{
    for (size_t i = 0; i < n; i++)
        if ((label == NULL || strcmp(rows[i].label, label) == 0) &&
            strstr(rows[i].value, text) != NULL)
            return true;
    return false;
}

/* The power kit's cards (docs/POWER.md), from a snapshot made by hand
 * with the Legion's numbers (K381: 25.6 W on battery): every value says
 * what it is, the package's parts are never added to it, what is missing
 * says why - and the owner's card lists the CPU energy and idle rows. */
static void test_power_kit(void)
{
    struct info_row rows[40];
    make_snapshot(&hand);
    size_t n = power_where_rows(&hand, rows, 40);
    CHECK(n == 1 && strstr(rows[0].value, "unavailable") != NULL, "an older kernel: said");
    n = power_cpu_energy_rows(&hand, rows, 40);
    CHECK(n == 1 && strstr(rows[0].value, "No CPU power sensors") != NULL, "no CPU sensors: said");

    hand.kit_valid = true;
    memset(&hand.energy, 0, sizeof hand.energy);
    hand.energy.flags = HWINFO_ENERGY_RAPL | HWINFO_ENERGY_CST_CONFIG | HWINFO_ENERGY_DECODED_CST |
                        HWINFO_ENERGY_ATTRIBUTION;
    hand.energy.cst_limit = 3;
    hand.energy.cst_locked = 1;
    hand.energy.pkg_cst_config = 0x8002;
    hand.energy.now_ms = 600000;
    struct hwinfo_battery_meter *b = &hand.energy.battery;
    b->flags = HWINFO_BMETER_PRESENT | HWINFO_BMETER_DISCHARGING | HWINFO_BMETER_RATE;
    b->rate_mw = 25600;
    b->samples = 21;
    b->sample_ms = 590000;
    b->poll_ms = 30000;
    b->integrated_uwh = 2133333;                /* 25.6 W for 5 minutes */
    b->integrated_ms = 300000;
    add_sensor("power.system", "System power (battery)", UNIT_WATT, true, 25600, NULL);
    add_sensor("cpu.power.pkg", "Package power", UNIT_WATT, true, 9100, NULL);
    add_sensor("cpu.power.cores", "Cores power", UNIT_WATT, true, 4200, NULL);
    add_sensor("cpu.power.gfx", "Graphics power", UNIT_WATT, true, 1300, NULL);
    add_sensor("cpu.power.psys", "Platform power (PSys)", UNIT_WATT, false, 0,
               "reads 0: the platform did not enable PSys");
    add_sensor("power.rest", "Rest of the platform (estimate)", UNIT_WATT, true, 16500, NULL);
    add_sensor("cpu.pc2", "Package C2 residency", UNIT_PERCENT, true, 41000, NULL);
    add_sensor("cpu.idle.0", "Time in C1 (1 us to wake)", UNIT_PERCENT, true, 12000, NULL);
    hand.sensors[hand.sensor_count - 1].has_stats = true;
    hand.sensors[hand.sensor_count - 1].avg = 15000;

    n = power_where_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "System (battery)", "25.60 W \xC2\xB7 measured power"), "system row");
    CHECK(row_has(rows, n, "Package", "9.10 W \xC2\xB7 measured power"), "package row");
    CHECK(row_has(rows, n, "  of it: cores", "4.20 W"), "cores beside the package");
    CHECK(row_has(rows, n, "Platform (PSys)", "unavailable \xC2\xB7 reads 0"), "PSys: why not");
    CHECK(row_has(rows, n, "Rest of platform", "16.50 W \xC2\xB7 estimate"), "rest: an estimate");
    CHECK(row_has(rows, n, "Memory (DRAM)", "unavailable"), "DRAM: not reported, said");
    CHECK(row_has(rows, n, "Drawn since boot", "2.133 Wh over 5 min on battery \xC2\xB7 measured "
                  "energy"), "energy since boot");
    CHECK(row_has(rows, n, "Battery readings", "21 since boot, every 30 s; the last 10 s ago"),
          "sampling quality");
    CHECK(row_has(rows, n, "C-state limit", "down to PC3, locked by the firmware"), "0xE2 limit");
    /* Never a sum: no row shows the package plus its parts. */
    CHECK(!row_has(rows, n, NULL, "14.60 W") && !row_has(rows, n, NULL, "13.30 W"), "never summed");
    char text[96];
    hand.energy.cst_limit = HWINFO_PC_LIMIT_UNKNOWN;
    power_cst_limit_text(&hand.energy, text, sizeof text);
    CHECK(strstr(text, "raw 0x8002") != NULL, "an unknown encoding: raw");

    n = power_cpu_energy_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "Package power", "measured power"), "the owner's card: package");
    CHECK(row_has(rows, n, "Platform power (PSys)", "unavailable"), "the owner's card: n/a");
    CHECK(row_has(rows, n, "Package C2 residency", "41.0 % \xC2\xB7 measured residency"),
          "the owner's card: package C-state");
    CHECK(row_has(rows, n, "Time in C1 (1 us to wake)", "(since start: avg 15.0 %)"),
          "the owner's card: average since start");

    n = power_wakeup_rows(&hand, rows, 40);
    CHECK(n == 1 && strstr(rows[0].value, "second sample") != NULL, "wake-ups: one sample");
    hand.wake_valid = true;
    hand.wake_total_milli = 1234000;
    hand.wake_count = 2;
    strlcpy(hand.wake[0].kind, "timer", sizeof hand.wake[0].kind);
    strlcpy(hand.wake[0].name, "CPU 0: its timer", sizeof hand.wake[0].name);
    hand.wake[0].per_s_milli = 1000000;
    strlcpy(hand.wake[1].kind, "thread", sizeof hand.wake[1].kind);
    strlcpy(hand.wake[1].name, "kernel: audio", sizeof hand.wake[1].name);
    hand.wake[1].per_s_milli = 10000;
    n = power_wakeup_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "All sources", "1,234 /s \xC2\xB7 activity only"), "wake-ups total");
    CHECK(row_has(rows, n, "timer", "1,000 /s \xC2\xB7 CPU 0: its timer") &&
          row_has(rows, n, "thread", "10 /s \xC2\xB7 kernel: audio"), "wake-up rows");

    hand.devpower_valid = true;
    hand.devpower_count = 3;
    hand.devpower_flags = HWINFO_DEVPOWER_DGPU_OFF;
    memset(hand.devpower, 0, sizeof hand.devpower[0] * 3);
    struct hwinfo_devpower_fn *f = &hand.devpower[0];
    f->bus = 0; f->slot = 0x1D; f->function = 0; f->vendor = 0x8086; f->device = 0x06B0;
    f->d_state = 0; f->pm_flags = HWINFO_PM_CAP; f->link_flags = HWINFO_LINK_PCIE;
    f->aspm_support = HWINFO_ASPM_L1; f->aspm_control = 0;
    f = &hand.devpower[1];
    f->bus = 1; f->vendor = 0x10DE; f->device = 0x1F95;
    f->status = HWINFO_DEVPOWER_SKIPPED; f->d_state = 0xFF;
    strlcpy(f->why, "dGPU off: powered off, not read", sizeof f->why);
    f = &hand.devpower[2];
    f->bus = 4; f->d_state = 3; f->pm_flags = HWINFO_PM_CAP;
    n = power_device_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "PCI functions", "1 awake (D0), 1 asleep (D3)"), "device counts");
    CHECK(row_has(rows, n, "PCIe links", "1 could save power"), "ASPM off counted");
    CHECK(row_has(rows, n, "00:1d.0", "ASPM off (supports L1)"), "the link named");
    CHECK(row_has(rows, n, "01:00.0", "unavailable \xC2\xB7 dGPU off"), "the dGPU left alone");

    n = power_app_rows(&hand, rows, 40);
    CHECK(n == 1 && strstr(rows[0].value, "unavailable") != NULL, "no estimate answer: said");
    hand.apps_valid = true;
    hand.apps_flags = 0;
    strlcpy(hand.apps_why, "a virtual machine: no RAPL energy counter", sizeof hand.apps_why);
    n = power_app_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "Programs", "a virtual machine"), "no RAPL: why");
    hand.apps_flags = HWINFO_APP_ENERGY_ON;
    hand.apps_kernel_mw = 800;
    hand.apps_others_mw = 0;
    hand.app_count = 1;
    hand.apps[0].pid = 42;
    strlcpy(hand.apps[0].name, "videoplayer", sizeof hand.apps[0].name);
    hand.apps[0].mw = 5250;
    hand.apps[0].energy_uj = 1575000000;
    n = power_app_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "videoplayer", "5.25 W now, 1575.000 J since it started \xC2\xB7 "
                  "estimate"), "a program's estimate");
    CHECK(row_has(rows, n, "The kernel", "0.80 W now \xC2\xB7 estimate"), "the kernel's share");
    CHECK(!row_has(rows, n, "Other accounts", "W"), "no other accounts: no row");
    /* A program listed for the first time has no rate yet, and a list the
     * kernel cut says so (audit 17, S4). */
    hand.apps[0].measuring = true;
    hand.apps_truncated = true;
    n = power_app_rows(&hand, rows, 40);
    CHECK(row_has(rows, n, "videoplayer", "measuring, 1575.000 J since it started"),
          "a new program: measuring");
    CHECK(row_has(rows, n, "More programs", "first 128 programs only"), "the cut list said");
    hand.apps[0].measuring = false;
    hand.apps_truncated = false;
}

/* ------------------------------------------------------------ window -- */

/* The window, headless on scene.c's machine: what a person or an agent
 * does reaches the app through kui (named elements, kui_act), and the
 * new features answer (the sensor filter, the device search, Ctrl+C,
 * the rate, the rail). */
static uint64_t win_now = 2000;

static void win_step(kui_app *a)
{
    struct kui_event none = { .size = sizeof none };
    win_now += 100;
    kui_app_tick(a, win_now);
    kui_app_event(a, &none);
    kui_app_frame(a, 1060, 700);
}

static int win_act(kui_app *a, kui_id id, int what, enum kui_source source)
{
    int r = kui_act(kui_app_ui(a), id, what, source, source == KUI_SOURCE_AGENT ? 7 : 0);
    win_step(a);
    win_step(a);
    return r;
}

/* High contrast (TK9, K582): a history graph drawn with High contrast
 * black has the theme's solid white edge and no see-through fills (under
 * the line, the range's red band); the same graph in the dark theme has
 * both, so this tells the two apart. The series line stays its colour.
 * A tint counts only inside a patch of it (its four neighbours the same):
 * a smoothed line's edge pixels can land on the tint's exact colour by
 * chance, a fill's inside can't be missed. */
static int history_counts(const struct kui_theme *theme, uint32_t *edge, long *tints,
                          long *series)
{
    static uint32_t pixels[400 * 160];
    struct gfx_surface s;
    if (!gfx_surface_init(&s, pixels, 400, 160, 400))
        return -1;
    struct range range;
    range_set(&range, RANGE_HIGH, 0, 16000, "the test's");
    struct history_paint p;
    history_painter(&p, "acpi.battery.rate", &range, UNIT_WATT, KUI_C_RESOURCE_BATTERY, 1);
    gfx_fill_rect(&s, gfx_surface_rect(&s), 0xFF808080u);
    p.painter.paint(&p, &s, gfx_surface_rect(&s), theme, 100);
    uint32_t ground = kui_theme_color(theme, KUI_C_EDITOR) | 0xFF000000u;
    uint32_t color = kui_theme_color(theme, KUI_C_RESOURCE_BATTERY) | 0xFF000000u;
    uint32_t danger = kui_theme_color(theme, KUI_C_DANGER);
    uint32_t fill = gfx_mix(ground, color, 0x40) | 0xFF000000u;
    uint32_t band = gfx_mix(ground, danger | 0xFF000000u, 0x22) | 0xFF000000u;
    *edge = gfx_get_pixel(&s, 0, 80) | 0xFF000000u;
    *tints = *series = 0;
    for (int32_t y = 1; y < 159; y++)
        for (int32_t x = 1; x < 399; x++) {
            uint32_t q = gfx_get_pixel(&s, x, y) | 0xFF000000u;
            bool patch = (gfx_get_pixel(&s, x - 1, y) | 0xFF000000u) == q &&
                         (gfx_get_pixel(&s, x + 1, y) | 0xFF000000u) == q &&
                         (gfx_get_pixel(&s, x, y - 1) | 0xFF000000u) == q &&
                         (gfx_get_pixel(&s, x, y + 1) | 0xFF000000u) == q;
            *tints += patch && (q == fill || q == band);
            *series += q == color;
        }
    return 0;
}

static void test_contrast_graph(void)
{
    kui_app *a = NULL;
    CHECK(scene_open(PAGE_POWER, &a) == 0, "the window opens headless for the graph");
    if (a == NULL)
        return;
    const struct kui_theme *hc = kui_theme_builtin_high_contrast();
    uint32_t edge;
    long tints, series;
    CHECK(history_counts(hc, &edge, &tints, &series) == 0, "the graph is drawn");
    CHECK(edge == (kui_theme_color(hc, KUI_C_CARD_BORDER) | 0xFF000000u),
          "high contrast: the graph's edge is the theme's (%08x)", edge);
    CHECK(tints == 0, "high contrast: no see-through fills (%ld pixels)", tints);
    CHECK(series > 0, "high contrast: the series line keeps its colour");
    CHECK(history_counts(kui_system_theme(true), &edge, &tints, &series) == 0,
          "the graph is drawn (dark)");
    CHECK(tints > 0, "the dark theme fills under the line (%ld pixels)", tints);
    scene_close(a);
}

/* K380 (owner, 30 December 2026): the battery graph runs from 0 W to the
 * most the battery has moved, rounded up to a watt, never under 10 W. */
static void test_battery_graph_scale(void)
{
    int64_t peak = 0;
    int64_t idle[] = { 2100, 2300, VALUE_INVALID, 1900 };
    CHECK(battery_graph_top(&peak, idle, 4) == BATTERY_GRAPH_MIN_TOP,
          "an idle machine's 2 W gets the 10 W floor");
    int64_t charging[] = { 25300, 25791, 25500 };
    CHECK(battery_graph_top(&peak, charging, 3) == 26000, "25.79 W rounds up to a 26 W top");
    CHECK(battery_graph_top(&peak, idle, 4) == 26000,
          "the peak stays after it has left the ring");
    int64_t exact[] = { 30000 };
    CHECK(battery_graph_top(&peak, exact, 1) == 30000, "a whole watt stays as it is");
    CHECK(battery_graph_top(&peak, NULL, 0) == 30000, "no samples: the peak so far");

    /* Drawn: with a top far above the data the line keeps to the bottom;
     * fitted to the data it reaches the top half. */
    static uint32_t pixels[400 * 160];
    struct gfx_surface s;
    if (!gfx_surface_init(&s, pixels, 400, 160, 400)) {
        CHECK(false, "a surface for the graph");
        return;
    }
    const struct kui_theme *theme = kui_system_theme(true);
    uint32_t color = kui_theme_color(theme, KUI_C_RESOURCE_BATTERY) | 0xFF000000u;
    struct range none;
    memset(&none, 0, sizeof none);
    for (int fitted = 0; fitted < 2; fitted++) {
        struct history_paint hp;
        history_painter(&hp, "acpi.battery.rate", &none, UNIT_WATT, KUI_C_RESOURCE_BATTERY, 1);
        CHECK(hp.zero_top == 0, "history_painter starts fitted to the data");
        if (!fitted)
            hp.zero_top = 1000000;          /* 1000 W: the data is a sliver of it */
        gfx_fill_rect(&s, gfx_surface_rect(&s), 0xFF808080u);
        hp.painter.paint(&hp, &s, gfx_surface_rect(&s), theme, 100);
        int32_t top_y = 160;
        for (int32_t y = 1; y < 159 && top_y == 160; y++)
            for (int32_t x = 1; x < 399; x++)
                if ((gfx_get_pixel(&s, x, y) | 0xFF000000u) == color) {
                    top_y = y;
                    break;
                }
        if (top_y == 160) {
            CHECK(false, "the battery series is drawn (%s)", fitted ? "fitted" : "from 0");
            continue;
        }
        if (fitted)
            CHECK(top_y < 80, "fitted: the line reaches the top half (y %d)", top_y);
        else
            CHECK(top_y > 150, "from 0 to 1000 W: the line keeps to the bottom (y %d)", top_y);
    }
}

static void test_window(void)
{
    CHECK(text_contains("Intel NVMe controller", "nvme"), "text_contains ignores case");
    CHECK(text_contains("abc", ""), "the empty search matches everything");
    CHECK(!text_contains("abc", "abcd"), "a longer needle does not match");
    CHECK(!text_contains("", "a"), "nothing matches in an empty text");

    kui_app *a = NULL;
    int r = scene_open(PAGE_SUMMARY, &a);
    CHECK(r == 0, "the window opens headless (%d)", r);
    if (r < 0)
        return;
    kui_ui *ui = kui_app_ui(a);
    static const char *const rail[] = { "sm", "body", "rail", "side", "pages", "items" };
    static const char *const top[] = { "sm", "top", "rates" };
    struct gfx_rect box;

    /* The rail: an agent opens a page by name, as a person would. */
    kui_id sensors = kui_child_id(view_id(rail, 6), kui_key_n("page", PAGE_SENSORS));
    CHECK(kui_rect_of(ui, sensors, &box), "the rail's Sensors item is laid out");
    CHECK(win_act(a, sensors, KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0, "an agent may open a page");
    CHECK(app.page == PAGE_SENSORS, "the Sensors page is open (%d)", app.page);

    /* The refresh rate. */
    kui_id rate0 = kui_child_id(view_id(top, 3), kui_key_n("rate", 0));
    CHECK(win_act(a, rate0, KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0, "the 250 ms segment");
    CHECK(app.rate == 0, "the rate is 250 ms (%u)", app.rate);

    /* A group's chevron folds it, and opens it again (its message names
     * the group; the toolkit's value is the new state). */
    static const char *const tree[] = { "sm", "body", "content", "page", "sensors", "rows" };
    kui_id chevron = kui_child_id(kui_child_id(kui_child_id(view_id(tree, 6),
                                                            kui_key_n("group", 0)),
                                               kui_key("in")),
                                  kui_key("fold"));
    CHECK(kui_rect_of(ui, chevron, &box), "the first group's chevron is laid out");
    win_act(a, chevron, KUI_ACT_PRESS, KUI_SOURCE_PERSON);
    CHECK((app.collapsed & 1u) != 0, "the chevron folds the group (%x)", app.collapsed);
    win_act(a, chevron, KUI_ACT_PRESS, KUI_SOURCE_PERSON);
    CHECK((app.collapsed & 1u) == 0, "and opens it again (%x)", app.collapsed);

    /* The amber band's spin box: an agent sets it by value (K566), and
     * kui keeps it in .min-.max (1-50) as it does typed text. */
    static const char *const tools[] = { "sm", "body", "content", "page", "sensors", "tools",
                                         "margin" };
    kui_id margin = view_id(tools, 7);
    CHECK(kui_rect_of(ui, margin, &box), "the amber band's spin box is laid out");
    CHECK(kui_act_value(ui, margin, 30, KUI_SOURCE_AGENT, 7) == 0, "an agent sets the band");
    win_step(a);
    CHECK(app.margin == 30, "the amber band is 30 %% (%u)", app.margin);
    CHECK(kui_act_value(ui, margin, 80, KUI_SOURCE_AGENT, 7) == 0, "an agent asks for 80");
    win_step(a);
    CHECK(app.margin == 50, "kui keeps it to 50 %% (%u)", app.margin);
    size_t need = kui_meaning(ui, NULL, 0);
    char *meaning = malloc(need + 1);
    CHECK(meaning != NULL, "room for the meaning tree (%zu bytes)", need);
    if (meaning != NULL) {
        kui_meaning(ui, meaning, need + 1);
        CHECK(strstr(meaning, "actions=set,step") != NULL &&
              strstr(meaning, "value=50/1-50") != NULL,
              "the meaning tree says the band can be set, and is 50 of 1-50");
        free(meaning);
    }
    /* The page checks the message again (it could be anyone's). */
    struct kui_msg spin = { .size = sizeof spin, .msg = MSG_MARGIN, .value = 25 };
    CHECK(sensors_update(&spin), "the spin box's message is the page's");
    CHECK(app.margin == 25, "the amber band is 25 %% (%u)", app.margin);
    spin.value = 500;
    sensors_update(&spin);
    CHECK(app.margin == 25, "500 %% is refused (%u)", app.margin);
    spin.value = 0;
    sensors_update(&spin);
    CHECK(app.margin == 25, "0 %% is refused (%u)", app.margin);

    /* The sensor filter (Ctrl+F's field): only matching sensors. */
    CHECK(kui_act_text(ui, sensors_filter_id(), "core 2", 6, KUI_SOURCE_PERSON, 0) == 0,
          "text into the sensor filter");
    win_step(a);
    CHECK(strcmp(app.sensor_filter, "core 2") == 0, "the filter is '%s'", app.sensor_filter);
    /* Ctrl+C with a sensor selected copies it (the scene's clipboard
     * is a message only). */
    strlcpy(app.sensor_selected, "cpu.core2.temp", sizeof app.sensor_selected);
    app.message[0] = '\0';
    sensors_copy();
    CHECK(strncmp(app.message, "Copied", 6) == 0, "Ctrl+C on a sensor: '%s'", app.message);

    /* The Devices page: the search, and the selected device's copy. */
    app_set_page(PAGE_DEVICES);
    win_step(a);
    win_step(a);
    CHECK(kui_focused(ui) == devices_search_id(), "the device search has the keyboard");
    CHECK(kui_act_text(ui, devices_search_id(), "nvme", 4, KUI_SOURCE_AGENT, 7) == 0,
          "an agent searches the devices");
    win_step(a);
    CHECK(strcmp(app.search, "nvme") == 0, "the search is '%s'", app.search);
    CHECK(app.device_selected == 0, "the first match is selected (%d)", app.device_selected);
    app.message[0] = '\0';
    devices_copy();
    CHECK(strncmp(app.message, "Copied", 6) == 0, "Ctrl+C on a device: '%s'", app.message);

    /* Next page with Ctrl+Tab's message, and a page without a search. */
    app_set_page(PAGE_DIAGNOSTICS);
    win_step(a);
    app.message[0] = '\0';
    diagnostics_copy();
    CHECK(strncmp(app.message, "Copied the diagnostics", 22) == 0, "Ctrl+C on Diagnostics: '%s'",
          app.message);
    scene_close(a);
}

/* The sensor log (sensorlog.c, K567): its columns, its rows, CSV's
 * quoting, the limit, a safe save read back; and the window's controls. */
static void test_sensor_log(void)
{
    struct snapshot *snap = calloc(1, sizeof *snap);
    CHECK(snap != NULL, "memory for a snapshot");
    if (snap == NULL)
        return;
    snap->seq = 1;
    snap->uptime_ms = 812250;
    snap->unix_time = 1798207381;               /* 2026-12-25 14:03:01 UTC */
    snap->group_count = 2;
    strlcpy(snap->groups[0].name, "Processor", sizeof snap->groups[0].name);
    strlcpy(snap->groups[1].name, "=EVIL(), \"zone\"", sizeof snap->groups[1].name);
    snap->sensor_count = 3;
    struct sensor *t = &snap->sensors[0], *w = &snap->sensors[1], *z = &snap->sensors[2];
    strlcpy(t->key, "cpu.pkg.temp", sizeof t->key);
    strlcpy(t->name, "Package temperature", sizeof t->name);
    t->unit = UNIT_CELSIUS;
    t->valid = true;
    t->value = 61000;
    strlcpy(w->key, "cpu.pkg.power", sizeof w->key);
    strlcpy(w->name, "Package power", sizeof w->name);
    w->unit = UNIT_WATT;
    w->valid = true;
    w->value = -500;
    strlcpy(z->key, "acpi.temp.0", sizeof z->key);
    strlcpy(z->name, "TZ00", sizeof z->name);
    z->group = 1;
    z->unit = UNIT_CELSIUS;
    z->valid = false;

    CHECK(sensorlog_key_ok("cpu.pkg.temp") && !sensorlog_key_ok("a b") &&
          !sensorlog_key_ok("a,b") && !sensorlog_key_ok(""),
          "keys: printable, no space or comma");
    struct sensor_log log;
    memset(&log, 0, sizeof log);
    static const char keys[3][LOG_KEY_MAX] = { "cpu.pkg.temp", "cpu.pkg.power", "acpi.temp.0" };
    CHECK(sensorlog_start(&log, keys, 0, snap, "/tmp/x.csv") == -EINVAL,
          "a log of no sensors is refused");
    int r = sensorlog_start(&log, keys, 3, snap, "/tmp/sysmon-log-test.csv");
    CHECK(r == 0 && log.active, "a log of three starts: %s", error_name(r));
    if (r < 0) {
        free(snap);
        return;
    }
    const char *head = "Time,Uptime (s),Processor: Package temperature (\xC2\xB0" "C),"
                       "Processor: Package power (W),\"'=EVIL(), \"\"zone\"\": TZ00 "
                       "(\xC2\xB0" "C)\"\n";
    CHECK(log.length == strlen(head) && memcmp(log.text, head, log.length) == 0,
          "the columns, quoted and never a formula: %.*s", (int)log.length, log.text);
    CHECK(sensorlog_add(&log, snap) == 0 && sensorlog_add(&log, snap) == 1 && log.rows == 1,
          "one row per sample (the same sample twice is one row)");
    const char *row = "2026-12-25 14:03:01,812.250,61.000,-0.500,\n";
    CHECK(log.length == strlen(head) + strlen(row) &&
          memcmp(log.text + strlen(head), row, strlen(row)) == 0,
          "the row: values in their units, an empty field without a reading: %.*s",
          (int)(log.length - strlen(head)), log.text + strlen(head));

    /* Saved safely, read back whole. */
    CHECK(sensorlog_save(log.path, log.text, log.length) == 0, "the log is saved");
    char back[512];
    int h = file_open(log.path, FILE_READ);
    long n = h >= 0 ? file_read(h, back, sizeof back) : -1;
    if (h >= 0)
        handle_close(h);
    CHECK(n == (long)log.length && memcmp(back, log.text, log.length) == 0,
          "the file holds the log (%ld bytes)", n);
    file_delete(log.path);

    /* The limit: rows until the next would pass it, then it stops. */
    uint64_t added = 1;
    while (log.active && added < 100000) {
        snap->seq++;
        r = sensorlog_add(&log, snap);
        added += r == 0;
    }
    CHECK(!log.active && log.full && r == -ENOSPC && log.length <= LOG_MAX_BYTES &&
          log.length + strlen(row) + 4 > LOG_MAX_BYTES && log.text[log.length - 1] == '\n',
          "it stops at its limit with whole rows: %lu bytes, %lu rows",
          (unsigned long)log.length, (unsigned long)log.rows);
    CHECK(sensorlog_add(&log, snap) == -EINVAL, "a stopped log takes no rows");
    sensorlog_free(&log);

    /* A name that starts with a tab or a carriage return is no formula
     * either (audit 17, C1; OWASP's CSV injection list). */
    static const char tz[1][LOG_KEY_MAX] = { "acpi.temp.0" };
    strlcpy(snap->groups[1].name, "\tcmd", sizeof snap->groups[1].name);
    memset(&log, 0, sizeof log);
    r = sensorlog_start(&log, tz, 1, snap, "/tmp/sysmon-log-test.csv");
    CHECK(r == 0 && log.length > 0 && strstr(log.text, ",'\tcmd: TZ00") != NULL,
          "a leading tab is quoted away: %.*s", (int)log.length, r == 0 ? log.text : "");
    sensorlog_free(&log);
    strlcpy(snap->groups[1].name, "\rcmd", sizeof snap->groups[1].name);
    memset(&log, 0, sizeof log);
    r = sensorlog_start(&log, tz, 1, snap, "/tmp/sysmon-log-test.csv");
    CHECK(r == 0 && log.length > 0 && strstr(log.text, ",\"' cmd: TZ00") != NULL,
          "a leading carriage return is quoted away: %.*s", (int)log.length,
          r == 0 ? log.text : "");
    sensorlog_free(&log);
    free(snap);

    /* The window: the selected sensor's "Log this sensor", then Log. */
    kui_app *a = NULL;
    r = scene_open(PAGE_SENSORS, &a);
    CHECK(r == 0, "the Sensors page opens headless (%d)", r);
    if (r < 0)
        return;
    static const char *const info[] = { "sm", "body", "content", "page", "sensors", "panel",
                                        "in", "info", "log" };
    static const char *const tools[] = { "sm", "body", "content", "page", "sensors", "tools",
                                         "log" };
    app.message[0] = '\0';
    CHECK(win_act(a, view_id(tools, 7), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0 &&
          !app.log.active && strstr(app.message, "Choose the sensors") != NULL,
          "Log with no sensor chosen says how to choose: %s", app.message);
    CHECK(win_act(a, view_id(info, 9), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0 &&
          app.log_count == 1 && app_log_chosen("cpu.pkg.temp"),
          "an agent ticks Log this sensor (%u)", app.log_count);
    CHECK(win_act(a, view_id(tools, 7), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0 &&
          app.log.active && app.log.rows == 1 && strstr(app.message, "Logging 1 sensor") != NULL,
          "Log starts a log of it: %s", app.message);
    app_log_choose("cpu.pkg.power", true);
    CHECK(app.log_count == 1 && strstr(app.message, "keeps its sensors") != NULL,
          "the running log keeps its sensors: %s", app.message);
    CHECK(win_act(a, view_id(tools, 7), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0 &&
          !app.log.active && strstr(app.message, "Stopped the log") != NULL,
          "Stop log stops it: %s", app.message);
    CHECK(win_act(a, view_id(info, 9), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0 &&
          app.log_count == 0, "unticked again (%u)", app.log_count);
    scene_close(a);
}

int selftest_run(void)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "ranges", test_ranges }, { "temperature unit", test_temperature_unit },
        { "statistics", test_stats }, { "rings", test_rings },
        { "formatting", test_formatting }, { "registers", test_registers },
        { "answers", test_answers }, { "report", test_report }, { "watchdog", test_watchdog },
        { "snapshots", test_snapshots }, { "boot", test_boot_security },
        { "boot stages", test_boot_stages },
        { "services", test_services }, { "drivers", test_drivers }, { "power", test_power },
        { "firmware", test_firmware }, { "power kit", test_power_kit },
        { "window", test_window }, { "sensor log", test_sensor_log },
        { "high contrast graph", test_contrast_graph },
        { "battery graph scale", test_battery_graph_scale },
    };
    printf("sysmon self-test\n");
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int before = failures, before_checks = checks;
        tests[i].run();
        printf("  %-12s %3d checks  %s\n", tests[i].name, checks - before_checks,
               failures == before ? "ok" : "FAILED");
    }
    printf("sysmon self-test: %d checks, %d failed\n", checks, failures);
    return failures;
}
