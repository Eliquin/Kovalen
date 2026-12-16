/*
 * login.h - what the login screen (main.c) and the secure screen
 * (secure.c) share.
 */
#ifndef LOGIN_LOGIN_H
#define LOGIN_LOGIN_H

#include <stdbool.h>
#include <stdint.h>
#include "gfx/gfx.h"
#include "gfx/font.h"

/* A wallpaper (`path`, or Glass Waves if that can't be read), covering
 * `width` x `height`, darkened by `shade`. */
bool login_load_wallpaper(struct gfx_surface *out, const char *path, int32_t width,
                          int32_t height, uint8_t shade);

/* The login screen's own picture: Glass Waves with the Kovalen logo
 * moved up, above the card (tools/make_login_wallpaper.py). */
#define LOGIN_WALLPAPER "/res/login.png"
#define DEFAULT_WALLPAPER "/res/wallpaper.png"

/* Which Kovalen this is (version.c), three lines right-aligned at `right`
 * and ending at `bottom`; returns the top of the first line. */
int32_t login_draw_version(struct gfx_surface *s, int32_t right, int32_t bottom);

/* login --secure: the secure screen over the desktop. */
int secure_main(void);

/* THE RANDOMNESS LINE (randomness.c): while the kernel's random generator
 * is not ready, a quiet line under the field and a thin bar to 256 bits. */
struct login_randomness {
    bool     known;             /* the kernel answered HWINFO_RANDOM       */
    bool     ready;
    uint32_t bits, goal;        /* credited so far, of the goal (256)      */
};
extern const char login_randomness_text[];
bool    login_randomness_read(struct login_randomness *out);
bool    login_randomness_shown(const struct login_randomness *r);
/* How much of a bar `width` wide `bits` of `goal` fill (0..width). */
int32_t login_randomness_fill(uint32_t bits, uint32_t goal, int32_t width);
/* The line and the bar, centred at `centre_x` from `y` down (nothing if
 * not shown); returns the y below them. */
int32_t login_draw_randomness(struct gfx_surface *s, int32_t centre_x, int32_t y, int32_t width,
                              const struct gfx_font *font, const struct login_randomness *r);

/* login --selftest (selftest.c): exit 0, or the number of failed checks. */
int login_selftest(void);

#endif
