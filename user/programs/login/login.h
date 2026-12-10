/*
 * login.h - what the login screen (main.c) and the secure screen
 * (secure.c) share.
 */
#ifndef LOGIN_LOGIN_H
#define LOGIN_LOGIN_H

#include <stdbool.h>
#include <stdint.h>
#include "gfx/gfx.h"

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

#endif
