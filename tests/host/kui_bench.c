/*
 * kui_bench.c - Kovalen UI's benchmarks on the build machine (TK8s).
 *
 *   build/host/kui_bench FONTS.kfp [--selftest | --contrast]
 *
 * The scenes and results are user/programs/kui_bench.h's, shared with
 * kuibench on Kovalen. Built with -O2 and no sanitizers (`make kui-bench`
 * runs it and keeps the results for tools/bench_compare.py); --selftest
 * makes tiny rounds and only checks that every result was measured (a
 * host check); --contrast measures every scene under high contrast (TK9).
 * The output is KBENCH lines after a HOST-HEADER line.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "kui/kui.h"
#include "gfx/gfx.h"

bool kui_host_fonts(const char *path);

static uint64_t kui_bench_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* the sample's other scenes are the tests', not measured here */
#pragma GCC diagnostic ignored "-Wunused-function"
#include "programs/kui_bench.h"

int main(int argc, char **argv)
{
    struct kui_bench b = { 0 };
    if (argc == 3 && strcmp(argv[2], "--selftest") == 0)
        b.quick = true;
    else if (argc == 3 && strcmp(argv[2], "--contrast") == 0)
        kui_bench_contrast = true;
    else if (argc != 2) {
        fprintf(stderr, "usage: kui_bench FONTS.kfp [--selftest | --contrast]\n");
        return 2;
    }
    if (!kui_host_fonts(argv[1]))
        return 2;
    static uint32_t pixels[1280 * 1200];
    struct gfx_surface surface;
    if (!gfx_surface_init(&surface, pixels, 1280, 1200, 1280))
        return 2;
    if (!b.quick)
        printf("HOST-HEADER machine=host accel=none smp=%ld host_cpu=build-machine\n",
               sysconf(_SC_NPROCESSORS_ONLN));
    int failures = kui_bench_all(&b, &surface);
    if (b.quick) {
        if (failures == 0)
            printf("kui benchmarks: all %u results measured\n", b.results);
        else
            printf("kui benchmarks: %d failures\n", failures);
    }
    return failures == 0 ? 0 : 1;
}
