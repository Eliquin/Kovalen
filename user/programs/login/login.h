/*
 * login.h - what the login screen (main.c) and the secure screen
 * (secure.c) share.
 */
#ifndef LOGIN_LOGIN_H
#define LOGIN_LOGIN_H

#include <stdbool.h>
#include <stdint.h>
#include "gfx/gfx.h"

/* The wallpaper, covering `width` x `height`, darkened by `shade`. */
bool login_load_wallpaper(struct gfx_surface *out, int32_t width, int32_t height, uint8_t shade);

/* Which Kovalen this is (version.c), three lines right-aligned at `right`
 * and ending at `bottom`; returns the top of the first line. */
int32_t login_draw_version(struct gfx_surface *s, int32_t right, int32_t bottom);

/* login --secure: the secure screen over the desktop. */
int secure_main(void);

#endif
