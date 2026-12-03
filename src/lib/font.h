/* font.h - an 8x8 pixel picture for each character we can draw. */
#ifndef LIB_FONT_H
#define LIB_FONT_H

#include <stdint.h>

/* ASCII, U+0000 to U+007F. */
extern const uint8_t font8x8[128][8];
/* Latin-1, U+00A0 to U+00FF (index = code point - 0xA0). */
extern const uint8_t font8x8_latin1[96][8];

#endif
