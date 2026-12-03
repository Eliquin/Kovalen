/*
 * screen.h - a simple text console drawn on the graphics framebuffer.
 */
#ifndef DRIVERS_SCREEN_H
#define DRIVERS_SCREEN_H

#include <stdint.h>
#include <stdbool.h>

/* Colours are 0xRRGGBB: red, green, blue, each 0x00-0xFF. */
#define COLOR_BLACK   0x000000
#define COLOR_WHITE   0xFFFFFF
#define COLOR_GRAY    0xAAAAAA
#define COLOR_GREEN   0x55FF55
#define COLOR_CYAN    0x55FFFF
#define COLOR_YELLOW  0xFFFF55
#define COLOR_RED     0xFF5555
#define COLOR_BLUE    0x1E2A44

/* Returns false (and draws nothing, ever) if the framebuffer is unusable. */
bool screen_init(void *address, uint64_t width, uint64_t height, uint64_t pitch);
void screen_clear(void);
/* Output one byte of UTF-8 text, which may contain control characters
 * and ANSI escape sequences (see screen.c for the list). */
void screen_putc(char c);
void screen_set_color(uint32_t foreground);

/* The mouse pointer: draw the arrow with its tip at pixel (x, y). It
 * stays hidden until the first call. */
void screen_pointer_set(int64_t x, int64_t y);

/* Bracket a batch of output: the pointer is hidden during it, so text
 * never draws over it and scrolling never moves it. May be nested. */
void screen_update_begin(void);
void screen_update_end(void);

uint64_t screen_width(void);
uint64_t screen_height(void);

#endif
