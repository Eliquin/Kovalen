/*
 * power_model_test.c - the power kit's model (src/drivers/power/
 * power_model.c) on the build machine, with -Wall -Wextra -Werror and
 * AddressSanitizer/UndefinedBehaviorSanitizer (`make host-tests`).
 *
 * A few known answers (the same arithmetic the KTESTs check in the
 * kernel, power_test.c), then a million deterministic random inputs
 * through the fuzzer's own checks (tools/fuzz/storage/fuzz_power.c, linked
 * in): configuration space, battery readings, RAPL registers, numbers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/power/power_model.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
                                  failures++; } } while (0)

static uint64_t state = 0x9E3779B97F4A7C15ull;
static uint64_t next(void)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

int main(void)
{
    CHECK(power_units_to_uj(16384, 14) == 1000000);
    CHECK(power_wrap_ms(14, 100000) == 2621440);
    CHECK(power_share(1000000, 250, 1000) == 250000);
    CHECK(power_pc_limit(0x8008, true) == 10);
    struct power_counter c;
    memset(&c, 0, sizeof c);
    power_counter_feed(&c, 0xFFFFFF00u, 1, 0);
    power_counter_feed(&c, 0x100u, 2, 0);
    CHECK(c.total == 0x200 && c.wraps == 1);
    struct power_battery b;
    power_battery_init(&b);
    struct power_battery_sample s = { true, true, 10000, 50000, 1000, 30000 };
    power_battery_feed(&b, &s);
    s.rate_mw = 20000;
    s.remaining_mwh = 49875;
    s.read_ms = 31000;
    power_battery_feed(&b, &s);
    CHECK(b.meter.integrated_uwh == 125000 && b.meter.capacity_drop_mwh == 125);

    static uint8_t input[4096];
    for (int run = 0; run < 1000000; run++) {
        size_t size = 1 + next() % (run % 16 == 0 ? sizeof input - 1 : 300);
        for (size_t i = 0; i < size; i++)
            input[i] = (uint8_t)next();
        LLVMFuzzerTestOneInput(input, size);    /* aborts on a broken invariant */
    }
    if (failures) {
        printf("power model: %d failures\n", failures);
        return 1;
    }
    printf("power model: known answers and 1000000 random inputs passed\n");
    return 0;
}
