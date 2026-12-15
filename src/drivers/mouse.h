/*
 * mouse.h - the PS/2 mouse driver (and its packet parser). See mouse.c.
 */
#ifndef DRIVERS_MOUSE_H
#define DRIVERS_MOUSE_H

#include <stdint.h>
#include <stdbool.h>

/* Mouse "device IDs": what the mouse says it is. */
#define MOUSE_ID_STANDARD   0   /* 3 buttons, 3-byte packets            */
#define MOUSE_ID_WHEEL      3   /* + scroll wheel, 4-byte packets       */
#define MOUSE_ID_5BUTTONS   4   /* + wheel + back/forward buttons       */

/* Set up the mouse on PS/2 port 2 (after ps2_init, before ps2_start),
 * and VMware's absolute pointer if we run in VMware. false if none. */
bool mouse_init(void);

/* What kind of mouse was found (MOUSE_ID_*), or -1 for none. */
int  mouse_device_id(void);

/* ---- the packet parser (mouse_parser.c: the tests and the fuzzer feed
 * it bytes) -- */

/* mouse.c, STAYING IN STEP and WAS THE MOUSE RESET? */
#define MOUSE_PACKET_GAP_MS     5
#define MOUSE_RESET_SILENCE_MS  50

struct mouse_packet {
    int32_t  dx, dy;            /* PS/2 direction: +y = UP               */
    int32_t  wheel;             /* + = scrolled up (away from you)       */
    uint32_t buttons;           /* BUTTON_* (abi/input.h)                */
};

struct mouse_parser {
    uint8_t  bytes[4];
    uint8_t  count;             /* bytes of the current packet so far    */
    uint8_t  size;              /* 3 or 4                                */
    uint8_t  id;                /* MOUSE_ID_*                            */
    uint64_t last_byte_ms;
    uint64_t resyncs;           /* bytes thrown away to find the start   */
};

void mouse_parser_init(struct mouse_parser *parser, uint8_t device_id);

/* Feed one byte (received at time `now_ms`). Returns true when it
 * completed a valid packet, which is then in *out. */
bool mouse_parser_feed(struct mouse_parser *parser, uint8_t byte, uint64_t now_ms,
                       struct mouse_packet *out);

/* ---- was the mouse reset? (mouse.c, WAS THE MOUSE RESET; pure) ------- */

enum { RESET_NONE, RESET_SAW_AA, RESET_SUSPECT };

struct mouse_reset_watch {
    uint8_t  state;             /* RESET_*                               */
    uint64_t bytes;             /* bytes seen, ever                      */
    uint64_t suspect_ms;        /* when 0xAA 0x00 completed              */
    uint64_t suspect_bytes;     /* `bytes` then                          */
};

/* Every byte, with the parser's count before it (0: a packet's start). */
void mouse_reset_watch_byte(struct mouse_reset_watch *w, uint8_t byte, uint8_t count_before,
                            uint64_t now_ms);
/* Later, with no byte meanwhile: true once - the mouse was reset. */
bool mouse_reset_watch_decide(struct mouse_reset_watch *w, uint64_t now_ms);

/* How many resets the driver noticed since boot (tests). */
uint64_t mouse_resets_seen(void);
/* Tests: back to mouse kind `id` after a test made the driver believe
 * the mouse was reset (the real one never was). */
void mouse_test_restore(int id);

#endif
