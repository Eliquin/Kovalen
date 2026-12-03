/*
 * screen.h - a simple text console drawn on the graphics framebuffer.
 */
#ifndef SCREEN_H
#define SCREEN_H

#include <stdint.h>

/* Colours are 0xRRGGBB: red, green, blue, each 0x00-0xFF. */
#define COLOR_BLACK   0x000000
#define COLOR_WHITE   0xFFFFFF
#define COLOR_GRAY    0xAAAAAA
#define COLOR_GREEN   0x55FF55
#define COLOR_CYAN    0x55FFFF
#define COLOR_YELLOW  0xFFFF55
#define COLOR_RED     0xFF5555
#define COLOR_BLUE    0x1E2A44

void screen_init(void *address, uint64_t width, uint64_t height, uint64_t pitch);
void screen_clear(void);
void screen_putc(char c);
void screen_set_color(uint32_t foreground);

uint64_t screen_width(void);
uint64_t screen_height(void);

#endif
