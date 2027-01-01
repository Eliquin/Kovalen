/*
 * model.c - Snip's state (snip.h): the way and delay, the desktop's
 * answers, the snip kept, Copy (a BMP on the clipboard) and the PNG that
 * Save writes. No window here: selftest.c drives every function.
 */
#include "snip.h"
#include "clipboard.h"
#include "png_write.h"
#include "gfx/bmp.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include <stdarg.h>

const uint32_t snip_delays[SNIP_DELAYS] = { 0, 3, 5, 10 };

_Static_assert(KUI_SNIP_DELAY_MAX == 10u, "the longest delay is the desktop's");

void snip_notice(struct snip *s, bool bad, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    vsnprintf(s->notice, sizeof s->notice, format, ap);
    va_end(ap);
    s->notice_bad = bad;
}

void snip_init(struct snip *s, struct settings *prefs)
{
    memset(s, 0, sizeof *s);
    s->mode = (uint32_t)settings_get_int_in(prefs, "snip", "mode", KUI_SNIP_RECTANGLE,
                                            KUI_SNIP_RECTANGLE, KUI_SNIP_SCREEN);
    s->delay = (uint32_t)settings_get_int_in(prefs, "snip", "delay", 0, 0, SNIP_DELAYS - 1);
}

int snip_save_settings(struct snip *s, struct settings *prefs)
{
    if (!s->settings_dirty || prefs == NULL)
        return 0;
    int err = settings_set_int(prefs, "snip", "mode", s->mode);
    if (err == 0)
        err = settings_set_int(prefs, "snip", "delay", s->delay);
    if (err == 0)
        err = settings_save(prefs);
    if (err == 0)
        s->settings_dirty = false;
    return err;
}

void snip_free(struct snip *s)
{
    if (s->have)
        gfx_surface_free(&s->picture);
    memset(&s->picture, 0, sizeof s->picture);
    s->have = false;
}

void snip_set_mode(struct snip *s, uint32_t mode)
{
    if (mode > KUI_SNIP_SCREEN || mode == s->mode)
        return;
    s->mode = mode;
    s->settings_dirty = true;
}

void snip_set_delay(struct snip *s, uint32_t index)
{
    if (index >= SNIP_DELAYS || index == s->delay)
        return;
    s->delay = index;
    s->settings_dirty = true;
}

/* New: the desktop freezes the screen (after the delay) and the person
 * chooses. -EBUSY while one is being taken. */
int snip_ask(struct snip *s)
{
    if (s->taking)
        return -EBUSY;
    if (s->app != NULL) {
        int err = kui_snip(s->app, s->mode, snip_delays[s->delay]);
        if (err < 0) {
            snip_notice(s, true, "Can't ask for a snip: %s.", error_name(err));
            return err;
        }
    }
    s->taking = true;
    if (snip_delays[s->delay] > 0)
        snip_notice(s, false, "The screen freezes in %u seconds...",
                    (unsigned)snip_delays[s->delay]);
    else
        snip_notice(s, false, "Choose what to snip. Esc cancels.");
    return 0;
}

void snip_answer(struct snip *s, uint32_t result, const uint32_t *pixels, int32_t width,
                 int32_t height, const char *text)
{
    s->taking = false;
    if (result != WM_SNIP_OK) {
        if (result == WM_SNIP_CANCELLED)
            snip_notice(s, false, "No snip taken.%s", s->have ? " The last one is kept." : "");
        else
            snip_notice(s, true, "No snip: %s.", text != NULL && text[0] ? text
                                                 : "the desktop refused");
        return;
    }
    if (pixels == NULL || width < 1 || height < 1 || width > WM_SNIP_SIDE_MAX ||
        height > WM_SNIP_SIDE_MAX) {
        snip_notice(s, true, "No snip: the picture couldn't be read.");
        return;
    }
    struct gfx_surface fresh;
    if (gfx_surface_alloc(&fresh, width, height) < 0) {
        snip_notice(s, true, "No snip: there is no memory for a picture of %d x %d.",
                    (int)width, (int)height);
        return;                         /* the last snip stays */
    }
    for (int32_t y = 0; y < height; y++) {
        uint32_t *row = fresh.pixels + (int64_t)y * fresh.stride;
        memcpy(row, pixels + (int64_t)y * width, (size_t)width * 4u);
        for (int32_t x = 0; x < width; x++)
            row[x] |= 0xFF000000u;      /* a screen is opaque */
    }
    snip_free(s);
    s->picture = fresh;
    s->have = true;
    s->version++;
    s->copied = false;
    s->saved = false;
    s->saved_name[0] = '\0';
    snip_copy_notice(s, snip_copy(s));
}

/* What became of a Copy (a new snip's own or the Copy button's), in words;
 * the clipboard's limit from CLIPBOARD_ITEM_LIMIT, never a stale number
 * (audit 17 L4). -ENOENT (no snip) says nothing. */
void snip_copy_notice(struct snip *s, int err)
{
    if (err == -EFBIG)
        snip_notice(s, false, "Too big for the clipboard (it holds %u MB): Save keeps it.",
                    (unsigned)(CLIPBOARD_ITEM_LIMIT >> 20));
    else if (err == -ENOMEM)
        snip_notice(s, true, "Not copied: not enough memory free now. Save keeps it.");
    else if (err == -ENOENT)
        return;
    else if (err < 0)
        snip_notice(s, true, "Not copied: %s. Save keeps it.", error_name(err));
    else
        snip_notice(s, false, "Copied to the clipboard.");
}

void snip_unsent(struct snip *s, int err)
{
    if (!s->taking)
        return;
    s->taking = false;
    snip_notice(s, true, "The desktop couldn't be asked for a snip: %s.", error_name(err));
}

void snip_timed_out(struct snip *s)
{
    if (!s->taking)
        return;
    s->taking = false;
    snip_notice(s, true, "The desktop didn't answer. New tries again.");
}

/* Copy: the snip as a 24-bit BMP on the clipboard. 0, -ENOENT (no snip),
 * -EFBIG (over the clipboard's limit), -ENOMEM. */
int snip_copy(struct snip *s)
{
    if (!s->have)
        return -ENOENT;
    size_t size = gfx_bmp_encoded_size(s->picture.width, s->picture.height, false);
    if (size == 0 || size > CLIPBOARD_ITEM_LIMIT)
        return -EFBIG;
    void *bmp = malloc(size);
    if (bmp == NULL)
        return -ENOMEM;
    int64_t n = gfx_bmp_encode(&s->picture, gfx_surface_rect(&s->picture), false, bmp, size);
    int err = n < 0 ? -EIO : clipboard_put_image(bmp, (size_t)n);
    free(bmp);
    if (err == 0)
        s->copied = true;
    return err;
}

/* Save: the snip as a PNG into `handle` (the Save dialog's temporary
 * file), synced. 0 or a negative error; the handle stays open. */
int snip_write_png(const struct snip *s, int handle)
{
    if (!s->have)
        return -ENOENT;
    size_t size = 0;
    uint8_t *png = png_write_xrgb(s->picture.pixels, s->picture.width, s->picture.height,
                                  s->picture.stride, &size);
    if (png == NULL)
        return -ENOMEM;
    int err = 0;
    for (size_t done = 0; done < size && err == 0;) {
        long n = file_write(handle, png + done, size - done);
        if (n < 0)
            err = (int)n;
        else if (n == 0)
            err = -EIO;
        else
            done += (size_t)n;
    }
    free(png);
    if (err == 0)
        err = file_sync(handle);
    return err;
}

/* The status line: the snip's size and what became of it. */
void snip_status(const struct snip *s, char *out, size_t size)
{
    if (!s->have) {
        snprintf(out, size, "No snip yet");
        return;
    }
    snprintf(out, size, "%d x %d   %s   %s%s", (int)s->picture.width, (int)s->picture.height,
             s->copied ? "On the clipboard" : "Not on the clipboard",
             s->saved ? "Saved as " : "Not saved", s->saved ? s->saved_name : "");
}
