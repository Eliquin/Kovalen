/*
 * scancode.h - turn the bytes a PS/2 keyboard sends into key events.
 * See scancode.c. Kept apart from the driver so it can be tested without
 * hardware: it is a pure "bytes in, events out" state machine.
 */
#ifndef INPUT_SCANCODE_H
#define INPUT_SCANCODE_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/input.h"

struct scancode_decoder {
    uint8_t prefix;         /* 0, 0xE0 or 0xE1: what the previous byte began */
    uint8_t e1_count;       /* bytes seen after 0xE1 (the Pause key)          */
    uint8_t e1_first;       /* the first of them                              */
};

struct key_change {
    uint16_t key;           /* enum key_code */
    bool     pressed;
};

void scancode_decoder_reset(struct scancode_decoder *decoder);

/* Feed one byte. Returns how many key changes it completed (0, 1 or 2 -
 * the Pause key has no release code, so it gives press AND release) and
 * writes them to `out`. */
int scancode_decode(struct scancode_decoder *decoder, uint8_t byte,
                    struct key_change out[2]);

#endif
