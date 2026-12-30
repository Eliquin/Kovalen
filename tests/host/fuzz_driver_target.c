/*
 * fuzz_driver_target.c - a target for the fuzz drivers' own check
 * (tests/host/fuzz-driver-test.sh, K37): a harness that keeps state
 * between inputs, as the network stack's does.
 *
 *   "ARM!..."  arms it (state that stays for the next inputs)
 *   "BOOM..."  crashes - but only when an earlier input armed it, so its
 *              file alone runs cleanly (the case K37 is about)
 *   "SOLO..."  crashes on its own, whatever came before
 *   the 40th input after the arming one crashes, whatever it holds (a
 *   crash deep in the mutated inputs, so the replay line's run number is
 *   checked exactly)
 *
 * Both drivers' entry points are here: LLVMFuzzerTestOneInput, and the
 * name the network driver prints.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

const char *fuzz_target_name = "driver-check";

static int armed;
static unsigned since_armed;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (armed && ++since_armed == 40)
        abort();
    if (size < 4)
        return 0;
    if (memcmp(data, "ARM!", 4) == 0)
        armed = 1;
    else if (memcmp(data, "BOOM", 4) == 0 && armed)
        abort();
    else if (memcmp(data, "SOLO", 4) == 0)
        abort();
    return 0;
}
