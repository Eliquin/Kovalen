/*
 * host.c - the gfx picture decoders, built for the computer you develop
 * on (Linux), to check them against Pillow and to fuzz them with the
 * compiler's sanitizers. See tools/imagecheck/check.py, which builds and
 * runs this; it is not part of LearnOS.
 *
 *   host decode FILE OUT [SHIFT [KEEP]]   decode; OUT gets "w h partial\n"
 *                                         and the pixels as straight RGBA
 *   host frames FILE OUT                  every frame of a GIF, the same way
 *   host thumb FILE OUT W H               gfx_image_thumbnail
 *   host exif FILE                        print the EXIF fields
 *   host fuzz FILE ROUNDS SEED            mutate and decode, many times
 *   host oom FILE                         fail each allocation in turn
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gfx/image.h"
#include "gfx/gif.h"
#include "gfx/inflate.h"

void *gfx_mem_alloc(size_t bytes) { return malloc(bytes); }
void  gfx_mem_free(void *p) { free(p); }
void *gfx_pixels_alloc(size_t bytes) { return calloc(1, bytes); }
void  gfx_pixels_free(void *p) { free(p); }

static unsigned char *read_all(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc((size_t)n + 1);
    if (fread(d, 1, (size_t)n, f) != (size_t)n)
        exit(2);
    fclose(f);
    *size = (size_t)n;
    return d;
}

/* Straight RGBA, as Pillow gives it (premultiplied undone, rounded). */
static void write_surface(FILE *f, const struct gfx_surface *s)
{
    for (int y = 0; y < s->height; y++)
        for (int x = 0; x < s->width; x++) {
            uint32_t p = s->pixels[(size_t)y * s->stride + x], a = p >> 24;
            unsigned char px[4] = { p >> 16, p >> 8, p, a };
            if (a != 0 && a != 255)
                for (int k = 0; k < 3; k++) {
                    unsigned v = (px[k] * 255u + a / 2) / a;
                    px[k] = v > 255 ? 255 : (unsigned char)v;
                }
            fwrite(px, 1, 4, f);
        }
}

static uint64_t rng;
static uint32_t next_random(void)
{
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return (uint32_t)((rng * 0x2545F4914F6CDD1Dull) >> 32);
}

static void decode_everything(const unsigned char *d, size_t n)
{
    struct gfx_surface s;
    struct gfx_image_info info;
    gfx_image_info(d, n, &info);
    struct gfx_decode_options o = { 0 };
    for (int shift = 0; shift <= 3; shift += 3) {
        o.scale_shift = (uint8_t)shift;
        if (gfx_image_decode(d, n, &o, &s, &info) == 0)
            gfx_image_free(&s);
    }
    if (gfx_image_thumbnail(d, n, 64, 48, &s, &info) == 0)
        gfx_image_free(&s);
    struct gfx_exif x;
    gfx_image_exif(d, n, &x);
    struct gfx_gif g;
    if (gfx_gif_open(&g, d, n, NULL) == 0) {
        uint32_t delay;
        for (uint32_t i = 0; i < g.frame_count + 2 && i < 64; i++)
            gfx_gif_next(&g, &delay);
        gfx_gif_close(&g);
    }
}

static unsigned char *file_data;

static void free_file(void)
{
    free(file_data);
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return 2;
    size_t n;
    unsigned char *d = file_data = read_all(argv[2], &n);
    atexit(free_file);
    if (strcmp(argv[1], "decode") == 0 && argc >= 4) {
        struct gfx_decode_options o = { 0 };
        if (argc >= 5) o.scale_shift = (uint8_t)atoi(argv[4]);
        if (argc >= 6) o.keep_orientation = atoi(argv[5]) != 0;
        struct gfx_surface s;
        struct gfx_image_info info;
        clock_t t = clock();
        int r = gfx_image_decode(d, n, &o, &s, &info);
        double ms = (double)(clock() - t) * 1000.0 / CLOCKS_PER_SEC;
        if (r < 0) {
            printf("error %d %s\n", r, gfx_image_error_name(r));
            return 1;
        }
        FILE *f = fopen(argv[3], "wb");
        fprintf(f, "%d %d %d\n", s.width, s.height, info.partial);
        write_surface(f, &s);
        fclose(f);
        printf("ok %d %d %s %.1f ms\n", s.width, s.height, info.color, ms);
        gfx_image_free(&s);
        return 0;
    }
    if (strcmp(argv[1], "frames") == 0 && argc >= 4) {
        struct gfx_gif g;
        int r = gfx_gif_open(&g, d, n, NULL);
        if (r < 0) {
            printf("error %d\n", r);
            return 1;
        }
        FILE *f = fopen(argv[3], "wb");
        fprintf(f, "%d %d %u %u\n", g.width, g.height, g.frame_count, g.loop_count);
        for (uint32_t i = 0; i < g.frame_count; i++) {
            uint32_t delay;
            gfx_gif_next(&g, &delay);
            fprintf(f, "%u\n", delay);
            write_surface(f, &g.canvas);
        }
        fclose(f);
        gfx_gif_close(&g);
        return 0;
    }
    if (strcmp(argv[1], "thumb") == 0 && argc >= 6) {
        struct gfx_surface s;
        struct gfx_image_info info;
        int r = gfx_image_thumbnail(d, n, atoi(argv[4]), atoi(argv[5]), &s, &info);
        if (r < 0) {
            printf("error %d\n", r);
            return 1;
        }
        FILE *f = fopen(argv[3], "wb");
        fprintf(f, "%d %d %d\n", s.width, s.height, info.partial);
        write_surface(f, &s);
        fclose(f);
        gfx_image_free(&s);
        return 0;
    }
    if (strcmp(argv[1], "exif") == 0) {
        struct gfx_exif x;
        bool ok = gfx_image_exif(d, n, &x);
        printf("%d|%d|%s|%s|%s|%s|%u/%u|%u/%u|%u/%u|%u|%u|%d|%d|%lld|%lld|%d|%d\n", ok,
               x.orientation, x.make, x.model, x.software, x.date_taken, x.exposure_num,
               x.exposure_den, x.fnumber_num, x.fnumber_den, x.focal_num, x.focal_den,
               x.focal_35mm, x.iso, x.flash, x.has_gps, (long long)x.latitude_e7,
               (long long)x.longitude_e7, x.has_altitude, x.altitude_cm);
        return 0;
    }
    if (strcmp(argv[1], "fuzz") == 0 && argc >= 5) {
        long rounds = atol(argv[3]);
        rng = (uint64_t)atoll(argv[4]) * 2654435761u + 1;
        unsigned char *m = malloc(n + 64);
        for (long i = 0; i < rounds; i++) {
            size_t len = n;
            memcpy(m, d, n);
            switch (next_random() % 4) {
            case 0:                         /* flip a few bits */
                for (int k = 0, flips = 1 + next_random() % 8; k < flips; k++)
                    m[next_random() % n] ^= (unsigned char)(1u << (next_random() % 8));
                break;
            case 1:                         /* cut it off */
                len = next_random() % n;
                break;
            case 2:                         /* random bytes somewhere */
                for (int k = 0, count = 1 + next_random() % 32; k < count; k++)
                    m[next_random() % n] = (unsigned char)next_random();
                break;
            default:                        /* garbage after the header */
                for (size_t k = 16 + next_random() % 64; k < n; k++)
                    if (next_random() % 16 == 0)
                        m[k] = (unsigned char)next_random();
                break;
            }
            decode_everything(m, len);
        }
        free(m);
        printf("fuzz ok %ld\n", rounds);
        return 0;
    }
    if (strcmp(argv[1], "oom") == 0) {
        for (uint32_t k = 1; k < 200; k++) {
            gfx_image_fail_allocation(k);
            struct gfx_surface s;
            int r = gfx_image_decode(d, n, NULL, &s, NULL);
            if (r == 0)
                gfx_image_free(&s);
            gfx_image_fail_allocation(0);
        }
        printf("oom ok\n");
        return 0;
    }
    return 2;
}
