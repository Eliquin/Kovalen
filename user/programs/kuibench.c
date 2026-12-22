/*
 * kuibench.c - Kovalen UI's benchmarks on Kovalen itself (TK8s).
 *
 *   kuibench              every result, as KBENCH lines (about 30 s)
 *   kuibench --selftest   tiny rounds; checks every result was measured
 *
 * The scenes are user/programs/kui_bench.h's, the same the build machine
 * measures (tests/host/kui_bench.c), drawn with the fonts from /res/fonts.
 * So the toolkit's cost can be measured where it matters - on the Legion:
 * run `kuibench` there and send the lines; tools/bench_compare.py compares
 * two runs (docs/BENCHMARKS.md, "kui"). Exit code: 0, or 1 when a scene
 * failed; 2 for a usage error.
 */
#include "kovalen.h"
#include "gfx/system.h"

static uint64_t kui_bench_now_ns(void)
{
    return uptime_ns();
}

/* the sample's other scenes are kuitest's, not measured here */
#pragma GCC diagnostic ignored "-Wunused-function"
#include "programs/kui_bench.h"

int main(int argc, char **argv)
{
    struct kui_bench b = { 0 };
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0) {
        b.quick = true;
    } else if (argc != 1) {
        printf("usage: kuibench [--selftest]\n");
        return 2;
    }
    struct gfx_surface surface;
    int e = gfx_surface_alloc(&surface, 1280, 1200);
    if (e < 0) {
        printf("kuibench: no memory for the picture (%d)\n", e);
        return 1;
    }
    if (!b.quick)
        printf("KBENCH-HEADER program=kuibench\n");
    int failures = kui_bench_all(&b, &surface);
    gfx_surface_free(&surface);
    if (b.quick)
        printf("kuibench: %s (%u results)\n", failures == 0 ? "all results measured" : "FAILED",
               b.results);
    return failures == 0 ? 0 : 1;
}
