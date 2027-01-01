/*
 * randomness.c - the login and lock screens' quiet line while the kernel's
 * random generator is not ready yet (lib/random.h; HWINFO_RANDOM).
 *
 * WHY: on a computer whose processor has no generator Kovalen counts on
 * (or with random.trust_cpu=off), keys can't be made until 256 bits of
 * entropy came in - and the person's own movements and typing are where
 * most of it comes from. So, ONLY then, a line under the field says so,
 * with a thin bar from 0 to 256 bits that fills as the kernel credits
 * them. Once the generator is ready the line is gone; a processor with
 * RDSEED makes it ready before this screen ever starts, so there it is
 * never seen.
 *
 * What is typed into the password field is an input event like any other:
 * the kernel mixes in WHEN keys come, never what they are (the input path
 * passes the key code to random_note_event to tell repeats apart; it is
 * mixed into the pool, hashed, and never stored or logged as such). This
 * screen reads counts only.
 *
 * The drawing is a function of its numbers alone, so `login --selftest`
 * draws it into a picture in memory and checks the picture (selftest.c),
 * and the host check draws the secure screen's sign-in with it
 * (tests/host/login_test.c, built with KUI_HOST: without the kernel's
 * answer, login_randomness_read).
 */
#ifdef KUI_HOST
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "login.h"


const char login_randomness_text[] =
    "Move the mouse and type freely for a while - it makes your keys unpredictable";

#ifndef KUI_HOST
bool login_randomness_read(struct login_randomness *out)
{
    struct hwinfo_random r;
    memset(out, 0, sizeof *out);
    memset(&r, 0, sizeof r);
    long n = hwinfo(HWINFO_RANDOM, &r, sizeof r, 0);
    /* An older kernel without HWINFO_RANDOM (-EINVAL), or an answer too
     * short to hold what is needed: nothing is known, nothing shown. */
    if (n < (long)(offsetof(struct hwinfo_random, ready_bits) + sizeof r.ready_bits))
        return false;
    out->known = true;
    out->ready = (r.flags & HWINFO_RANDOM_READY) != 0;
    out->bits = r.credited_bits;
    out->goal = r.ready_bits > 0 ? r.ready_bits : HWINFO_RANDOM_READY_BITS;
    return true;
}
#endif

bool login_randomness_shown(const struct login_randomness *r)
{
    return r->known && !r->ready;
}

int32_t login_randomness_fill(uint32_t bits, uint32_t goal, int32_t width)
{
    if (goal == 0 || width <= 0)
        return 0;
    if (bits >= goal)
        return width;
    return (int32_t)((int64_t)width * bits / goal);
}

int32_t login_draw_randomness(struct gfx_surface *s, int32_t centre_x, int32_t y, int32_t width,
                              const struct gfx_font *font, const struct login_randomness *r,
                              const struct login_palette *p)
{
    /* The login screen's palette (high contrast too); NULL: the lock
     * screen's colours, which are the normal palette's. */
    struct login_palette normal;
    if (p == NULL) {
        login_palette_get(&normal, false);
        p = &normal;
    }
    if (!login_randomness_shown(r) || font == NULL)
        return y;
    int32_t text_w = gfx_text_width(font, login_randomness_text);
    int32_t box_w = text_w + 8 > width ? text_w + 8 : width;
    gfx_draw_text_in(s, font, gfx_rect_make(centre_x - box_w / 2, y, box_w, font->line_height),
                     login_randomness_text, GFX_ALIGN_CENTER, p->text_dim);
    y += font->line_height + 8;
    /* The bar: a thin track, and the part credited so far (at least a dot
     * once anything is, so a start is seen). */
    struct gfx_rect track = gfx_rect_make(centre_x - width / 2, y, width, 4);
    gfx_fill_round_rect(s, track, 2, p->track);
    int32_t fill = login_randomness_fill(r->bits, r->goal, width);
    if (fill > 0 && fill < 4)
        fill = 4;
    if (fill > 0)
        gfx_fill_round_rect(s, gfx_rect_make(track.x, y, fill, 4), 2, p->track_fill);
    return y + 4;
}
