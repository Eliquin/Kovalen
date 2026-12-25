/*
 * scancode.c - scancode set 1 -> key codes.
 *
 * WHAT A KEYBOARD SENDS
 * A PS/2 keyboard sends one or more bytes - a "scancode" - whenever a key
 * goes down and again when it comes up. Keyboards have three "scancode
 * sets"; ours speak set 2, but the PS/2 controller TRANSLATES that to the
 * old set 1 of the original IBM PC (the controller's "translation" bit,
 * which every BIOS leaves on). Set 1 is the simplest:
 *
 *   key down:   one byte, the key's number           e.g. A = 0x1E
 *   key up:     the same number + 0x80               e.g. A = 0x9E
 *
 * Keys added after 1981 (arrows, right Ctrl, the Windows keys, ...) are
 * sent with a 0xE0 byte in front: Up = E0 48, released E0 C8.
 *
 * Two historical oddities:
 *   - "Fake shifts". For Print Screen and for the arrow/navigation keys
 *     with Num Lock or Shift, some keyboards send E0 2A / E0 AA (a pretend
 *     left Shift) around the real code, so that 1980s software saw the
 *     key it expected. We ignore E0 2A, E0 AA, E0 36 and E0 B6.
 *   - Pause sends E1 1D 45 E1 9D C5 when pressed and NOTHING when
 *     released. We report a press and an immediate release. Only those
 *     two exact groups mean Pause (G8b): E1 1D 45 is the press (and its
 *     release), E1 9D C5 the matching "release" half, which says nothing.
 *     Anything else after E1 - a lost byte, a broken keyboard, a device
 *     pretending to be one - is not a Pause: the E1 (and the byte after
 *     it, if one was taken) is forgotten and the unexpected byte is read
 *     afresh, as if no E1 had come. Before, any two bytes after E1 made a
 *     Pause press when the first had bit 7 clear: E1 then two letters
 *     typed a phantom Pause and lost both letters.
 */
#include "input/scancode.h"
#include <stddef.h>

#define RELEASED 0x80

/* Codes without a prefix. Index = scancode (0x00-0x58). */
static const uint8_t set1_plain[0x59] = {
    [0x01] = KEY_ESCAPE,
    [0x02] = KEY_1, [0x03] = KEY_2, [0x04] = KEY_3, [0x05] = KEY_4,
    [0x06] = KEY_5, [0x07] = KEY_6, [0x08] = KEY_7, [0x09] = KEY_8,
    [0x0A] = KEY_9, [0x0B] = KEY_0, [0x0C] = KEY_MINUS, [0x0D] = KEY_EQUAL,
    [0x0E] = KEY_BACKSPACE, [0x0F] = KEY_TAB,
    [0x10] = KEY_Q, [0x11] = KEY_W, [0x12] = KEY_E, [0x13] = KEY_R,
    [0x14] = KEY_T, [0x15] = KEY_Y, [0x16] = KEY_U, [0x17] = KEY_I,
    [0x18] = KEY_O, [0x19] = KEY_P, [0x1A] = KEY_LEFT_BRACKET,
    [0x1B] = KEY_RIGHT_BRACKET, [0x1C] = KEY_ENTER, [0x1D] = KEY_LEFT_CTRL,
    [0x1E] = KEY_A, [0x1F] = KEY_S, [0x20] = KEY_D, [0x21] = KEY_F,
    [0x22] = KEY_G, [0x23] = KEY_H, [0x24] = KEY_J, [0x25] = KEY_K,
    [0x26] = KEY_L, [0x27] = KEY_SEMICOLON, [0x28] = KEY_APOSTROPHE,
    [0x29] = KEY_GRAVE, [0x2A] = KEY_LEFT_SHIFT, [0x2B] = KEY_BACKSLASH,
    [0x2C] = KEY_Z, [0x2D] = KEY_X, [0x2E] = KEY_C, [0x2F] = KEY_V,
    [0x30] = KEY_B, [0x31] = KEY_N, [0x32] = KEY_M, [0x33] = KEY_COMMA,
    [0x34] = KEY_PERIOD, [0x35] = KEY_SLASH, [0x36] = KEY_RIGHT_SHIFT,
    [0x37] = KEY_KP_STAR, [0x38] = KEY_LEFT_ALT, [0x39] = KEY_SPACE,
    [0x3A] = KEY_CAPS_LOCK,
    [0x3B] = KEY_F1, [0x3C] = KEY_F2, [0x3D] = KEY_F3, [0x3E] = KEY_F4,
    [0x3F] = KEY_F5, [0x40] = KEY_F6, [0x41] = KEY_F7, [0x42] = KEY_F8,
    [0x43] = KEY_F9, [0x44] = KEY_F10,
    [0x45] = KEY_NUM_LOCK, [0x46] = KEY_SCROLL_LOCK,
    [0x47] = KEY_KP_7, [0x48] = KEY_KP_8, [0x49] = KEY_KP_9,
    [0x4A] = KEY_KP_MINUS,
    [0x4B] = KEY_KP_4, [0x4C] = KEY_KP_5, [0x4D] = KEY_KP_6,
    [0x4E] = KEY_KP_PLUS,
    [0x4F] = KEY_KP_1, [0x50] = KEY_KP_2, [0x51] = KEY_KP_3,
    [0x52] = KEY_KP_0, [0x53] = KEY_KP_PERIOD,
    [0x54] = KEY_PRINT_SCREEN,          /* Alt+Print Screen ("SysRq") */
    [0x56] = KEY_102ND, [0x57] = KEY_F11, [0x58] = KEY_F12,
};

/* Codes after an E0 prefix. */
static const uint8_t set1_e0[0x5E] = {
    [0x1C] = KEY_KP_ENTER, [0x1D] = KEY_RIGHT_CTRL,
    [0x35] = KEY_KP_SLASH, [0x37] = KEY_PRINT_SCREEN,
    [0x38] = KEY_RIGHT_ALT,
    [0x46] = KEY_PAUSE,                 /* Ctrl+Pause ("Break") */
    [0x47] = KEY_HOME, [0x48] = KEY_UP, [0x49] = KEY_PAGE_UP,
    [0x4B] = KEY_LEFT, [0x4D] = KEY_RIGHT,
    [0x4F] = KEY_END, [0x50] = KEY_DOWN, [0x51] = KEY_PAGE_DOWN,
    [0x52] = KEY_INSERT, [0x53] = KEY_DELETE,
    [0x5B] = KEY_LEFT_SUPER, [0x5C] = KEY_RIGHT_SUPER, [0x5D] = KEY_MENU,
    /* The media keys (K541): what keyboards with them and laptops' Fn keys
     * send (Microsoft's "Keyboard Scan Code Specification", the consumer
     * keys' set 1 codes). */
    [0x10] = KEY_MEDIA_PREVIOUS, [0x19] = KEY_MEDIA_NEXT, [0x20] = KEY_VOLUME_MUTE,
    [0x22] = KEY_MEDIA_PLAY_PAUSE, [0x24] = KEY_MEDIA_STOP,
    [0x2E] = KEY_VOLUME_DOWN, [0x30] = KEY_VOLUME_UP,
};

void scancode_decoder_reset(struct scancode_decoder *decoder)
{
    decoder->prefix = 0;
    decoder->e1_count = 0;
    decoder->e1_first = 0;
}

int scancode_decode(struct scancode_decoder *decoder, uint8_t byte,
                    struct key_change out[2])
{
    /* 0x00 and 0xFF are "keyboard error / buffer overrun": whatever we
     * were in the middle of is broken. Start afresh. */
    if (byte == 0x00 || byte == 0xFF) {
        scancode_decoder_reset(decoder);
        return 0;
    }

    /* The Pause key: E1 1D 45 (the press: press and release reported)
     * or E1 9D C5 (the second half: nothing). Anything else ends the
     * sequence, and this byte is decoded afresh below. */
    if (decoder->prefix == 0xE1) {
        if (decoder->e1_count == 0 && (byte == 0x1D || byte == 0x9D)) {
            decoder->e1_first = byte;
            decoder->e1_count = 1;
            return 0;
        }
        if (decoder->e1_count == 1 && decoder->e1_first == 0x1D && byte == 0x45) {
            scancode_decoder_reset(decoder);
            out[0] = (struct key_change){ .key = KEY_PAUSE, .pressed = true };
            out[1] = (struct key_change){ .key = KEY_PAUSE, .pressed = false };
            return 2;
        }
        if (decoder->e1_count == 1 && decoder->e1_first == 0x9D && byte == 0xC5) {
            scancode_decoder_reset(decoder);
            return 0;
        }
        scancode_decoder_reset(decoder);        /* not a Pause: read afresh */
    }

    if (byte == 0xE0 || byte == 0xE1) {
        decoder->prefix = byte;
        decoder->e1_count = 0;
        return 0;
    }

    bool extended = decoder->prefix == 0xE0;
    decoder->prefix = 0;
    uint8_t code = byte & ~RELEASED;
    bool pressed = (byte & RELEASED) == 0;

    uint8_t key = KEY_NONE;
    if (extended) {
        if (code == 0x2A || code == 0x36)       /* fake shifts */
            return 0;
        if (code < sizeof set1_e0)
            key = set1_e0[code];
    } else if (code < sizeof set1_plain) {
        key = set1_plain[code];
    }
    if (key == KEY_NONE)
        return 0;                               /* a key we don't know */
    out[0] = (struct key_change){ .key = key, .pressed = pressed };
    return 1;
}
