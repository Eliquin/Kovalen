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

/* login --secure: the secure screen over the desktop. */
int secure_main(void);

#endif
