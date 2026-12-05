/*
 * fputest - floating point and SSE in user mode.
 *
 * The kernel itself never uses floating point, but programs may. Their
 * FPU/SSE registers must survive being switched out: if two programs both
 * compute with doubles, neither may see the other's values. The kernel
 * saves and restores those registers (lazily: only when another program
 * actually used them in between).
 *
 * This program computes with doubles while yielding the CPU often, and
 * checks every result exactly. The kernel tests run several copies at
 * once, each with a different seed, so their FPU states interleave.
 * Exit code 0 = all correct.
 */
#include "kovalen.h"

/* sqrt with the SSE instruction itself. */
static double square_root(double x)
{
    double r;
    __asm__ ("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}

int main(int argc, char **argv)
{
    int64_t seed = 1;
    if (argc > 1 && !parse_int(argv[1], &seed))
        return 100;
    int rounds = 200;

    for (int round = 0; round < rounds; round++) {
        /* Keep values in SSE registers across the yield. */
        double a = (double)seed * 1.5 + round;
        double b = a * a;
        register double kept __asm__("xmm7") = b + 0.25;
        __asm__ volatile ("" : "+x"(kept));
        yield();
        __asm__ volatile ("" : "+x"(kept));
        if (kept != b + 0.25)
            return 1;
        if (square_root(b) != a)
            return 2;

        /* Harmonic series: many dependent operations on x87-free SSE. */
        double sum = 0;
        for (int i = 1; i <= 1000; i++)
            sum += 1.0 / (double)(i + seed);
        double check = 0;
        for (int i = 1; i <= 1000; i++)
            check += 1.0 / (double)(i + seed);
        if (sum != check || sum <= 0)
            return 3;
        if ((round & 15) == 0)
            sleep_ms(1);
    }

    /* The control word must be the clean default: round to nearest, all
     * exceptions masked. 0.1 + 0.2 is the famous inexact case. */
    uint32_t mxcsr;
    __asm__ volatile ("stmxcsr %0" : "=m"(mxcsr));
    if ((mxcsr & 0xFFC0) != 0x1F80)
        return 4;
    volatile double x = 0.1, y = 0.2;
    if (x + y == 0.3 || x + y != 0.30000000000000004)
        return 5;
    if (argc > 2)
        printf("fputest %ld: all correct\n", (long)seed);
    return 0;
}
