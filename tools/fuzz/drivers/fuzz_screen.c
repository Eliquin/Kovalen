/*
 * fuzz_screen.c - fuzz the console's text drawing (drivers/screen.c and
 * its scrollback, drivers/scrollback.c): the UTF-8 decoder, the escape
 * sequences, the text window, scrolling (also the deferred kind inside an
 * update), the scrollback view and the pictures.
 *
 * Every program's output and every kernel message reaches the screen as
 * bytes; a program can write anything. The screen is a framebuffer in
 * memory here (with its back buffer and scrollback), a size chosen by the
 * input, so drawing a pixel outside it is caught by AddressSanitizer.
 *
 * Input: byte 0 picks the screen size; then commands. A byte below 0xF8
 * is text for screen_putc (in an update or not, by a flag); 0xF8-0xFF
 * start a command with the next bytes as arguments: a text window, the
 * whole screen, scroll the view back and forward, a rectangle, text at a
 * pixel position, the console lent to a program and given back, clear,
 * reset, and the text's source switched between the kernel and a program.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/screen.h"

static const struct { uint32_t w, h; } sizes[4] = {
    { 160, 90 }, { 321, 199 }, { 640, 400 }, { 17, 19 },
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    /* The screen keeps its state in statics: one screen per process run
     * would hide bugs that need a fresh one, so each input starts over
     * with a new framebuffer (screen_init takes any address). */
    uint32_t w = sizes[data[0] & 3].w, h = sizes[data[0] & 3].h;
    uint64_t pitch = (uint64_t)w * 4 + ((data[0] >> 2) & 1) * 64;   /* padded rows too */
    uint8_t *fb = malloc(pitch * h);
    if (fb == NULL)
        return 0;
    screen_fuzz_forget();
    if (!screen_init(fb, w, h, pitch)) {
        free(fb);
        return 0;
    }
    size_t back_size = screen_back_buffer_size();
    void *back = malloc(back_size);
    void *sb = NULL;
    if (back != NULL && screen_attach_back_buffer(back, back_size)) {
        size_t sb_size = screen_scrollback_size();
        sb = malloc(sb_size);
        if (sb != NULL && !screen_attach_scrollback(sb, sb_size)) {
            free(sb);
            sb = NULL;
        }
    }
    bool in_update = (data[0] >> 3) & 1;
    if (in_update)
        screen_update_begin();
    for (size_t i = 1; i < size; i++) {
        uint8_t b = data[i];
        if (b < 0xF8) {
            screen_putc((char)b);
            continue;
        }
        uint8_t a0 = i + 1 < size ? data[i + 1] : 0, a1 = i + 2 < size ? data[i + 2] : 0;
        uint8_t a2 = i + 3 < size ? data[i + 3] : 0, a3 = i + 4 < size ? data[i + 4] : 0;
        switch (b) {
        case 0xF8:
            screen_set_text_window(a0 % 16, a1 % 16, a2 % 48, a3 % 48);
            i += 4;
            break;
        case 0xF9:
            screen_use_whole_screen();
            break;
        case 0xFA:
            screen_scroll_view((int8_t)a0);
            i += 1;
            break;
        case 0xFB:
            screen_fill_rect((int8_t)a0 * 4, (int8_t)a1 * 4, a2, a3, 0x123456);
            i += 4;
            break;
        case 0xFC: {
            static const struct screen_text_style style = { .scale = 2, .color = 0xFFFFFF,
                                                            .gap = 1, .slant = 3 };
            char text[4] = { (char)(a2 | 1), (char)(a3 | 1), 'x', 0 };
            screen_draw_text((int8_t)a0 * 3, (int8_t)a1 * 3, text, &style);
            i += 4;
            break;
        }
        case 0xFD:
            if (screen_console_detach()) {
                screen_putc('d');
                screen_console_attach();
            }
            break;
        case 0xFE:
            if (in_update)
                screen_update_end();
            else
                screen_update_begin();
            in_update = !in_update;
            break;
        case 0xFF:
            /* The text's source (K1072, KERNEL MESSAGES SURVIVE): the
             * kernel's and a program's decoders, the marked rows kept
             * before a program's change, its ESC [ 3 J sparing them. */
            if (a0 & 2)
                screen_text_source(screen_text_source_now() == SCREEN_TEXT_KERNEL
                                       ? SCREEN_TEXT_PROGRAM : SCREEN_TEXT_KERNEL);
            else if (a0 & 1)
                screen_reset();
            else
                screen_clear();
            i += 1;
            break;
        }
        screen_pointer_set((int8_t)a0, (int8_t)a1);
    }
    if (in_update)
        screen_update_end();
    screen_flush();
    screen_fuzz_forget();               /* the next input gets a new screen */
    free(sb);
    free(back);
    free(fb);
    return 0;
}
