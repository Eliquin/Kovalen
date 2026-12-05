/*
 * mp3_tables.h - the standard's constant tables for the MP3 decoder
 * (mp3_tables.c says where each comes from).
 */
#ifndef MUSIC_MP3_TABLES_H
#define MUSIC_MP3_TABLES_H

#include <stdint.h>

struct mp3_huff_source {
    const uint32_t *code;           /* NULL: the table is not used           */
    const uint8_t  *len;
    uint8_t         size;           /* values per row (x, y < size); 0: count1 */
};

extern const struct mp3_huff_source mp3_huff_sources[34];
extern const int32_t  mp3_window_half[257];
extern const uint16_t mp3_sfb_long[9][23];
extern const uint16_t mp3_sfb_short[9][14];

#endif
