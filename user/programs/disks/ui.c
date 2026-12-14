/*
 * ui.c - the Disks app's drawing pieces: fonts, the colours of the map,
 * the hatching of free space, and vector icons (bus kinds, lock, shield,
 * one per action). Drawn from shapes, so nothing can fail to load and
 * everything scales.
 *
 * Icon coordinates are given for a 16-pixel design and scaled by
 * size / 16; x.5 is the centre of a pixel (a crisp 1-pixel line).
 */
#include "disks.h"

struct fonts fonts;

void ui_init(void)
{
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.medium = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    fonts.title = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
}

uint32_t part_color(const struct disk_part *p)
{
    if (p->flags & DPART_PROTECTED)
        return gfx_rgb(0x8E, 0x5B, 0xC8);           /* another system's: violet */
    switch (p->fs) {
    case DISK_FS_FAT16:
    case DISK_FS_FAT12:
    case DISK_FS_FAT32: return gfx_rgb(0x2D, 0x7D, 0xD2);    /* the accent blue */
    case DISK_FS_NTFS:
    case DISK_FS_EXT4:
    case DISK_FS_EXFAT: return gfx_rgb(0x1C, 0xA3, 0x8C);    /* teal            */
    case DISK_FS_NONE:  return gfx_rgb(0x5A, 0x5F, 0x66);    /* empty: grey     */
    default:            return gfx_rgb(0x9A, 0x6B, 0x3A);    /* unknown: brown  */
    }
}

void draw_hatched(struct gfx_surface *s, struct gfx_rect r, uint32_t ground, uint32_t line)
{
    gfx_fill_rect(s, r, ground);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    /* Lines at 45 degrees, 7 pixels apart, anchored to the window (not to
     * r), so neighbouring gaps' hatching lines up. */
    int32_t step = 7;
    int32_t from = r.x - r.h - ((r.x - r.h) % step + step) % step;
    for (int32_t x = from; x < r.x + r.w; x += step)
        gfx_draw_line_smooth(s, (float)x, (float)(r.y + r.h), (float)(x + r.h), (float)r.y,
                             1.0f, line);
    s->clip = saved;
}

/* ---------------------------------------------------------------- icons -- */

#define SX(v) ((float)x + (float)(v) * (float)size / 16.0f)
#define SY(v) ((float)y + (float)(v) * (float)size / 16.0f)
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, SX(x0), SY(y0), SX(x1), SY(y1), (w), color)
#define RECT(x0, y0, x1, y1) \
    gfx_rect_make((int32_t)SX(x0), (int32_t)SY(y0), (int32_t)(SX(x1) - SX(x0)), \
                  (int32_t)(SY(y1) - SY(y0)))

void icon_bus(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t bus,
              uint32_t color)
{
    switch (bus) {
    case DISK_BUS_NVME:
        /* An M.2 stick: a long thin board with a notch and two chips. */
        gfx_draw_round_rect(s, RECT(1, 5, 15, 11), 1, 1, color);
        gfx_fill_rect(s, RECT(3.5f, 6.5f, 7, 9.5f), color);
        gfx_fill_rect(s, RECT(8, 6.5f, 11, 9.5f), color);
        LINE(13.5f, 5.5f, 13.5f, 7.5f, 1.0f);
        break;
    case DISK_BUS_USB:
        /* A USB stick: body and plug. */
        gfx_draw_round_rect(s, RECT(1, 4, 11, 12), 2, 1, color);
        gfx_draw_rect(s, RECT(11, 5.5f, 15, 10.5f), 1, color);
        gfx_fill_rect(s, RECT(12.5f, 7, 13.5f, 9), color);
        break;
    case DISK_BUS_MEMORY:
        /* A memory module: board with pins. */
        gfx_draw_rect(s, RECT(1, 4, 15, 10), 1, color);
        for (int i = 0; i < 6; i++)
            LINE(2.5f + 2.2f * (float)i, 10.5f, 2.5f + 2.2f * (float)i, 12.5f, 1.0f);
        break;
    default:
        /* A 2.5" drive: a box with a platter. */
        gfx_draw_round_rect(s, RECT(1.5f, 2, 14.5f, 14), 2, 1, color);
        gfx_draw_circle(s, SX(8), SY(7.5f), (float)size * 3.6f / 16.0f, 1.1f, color);
        gfx_fill_circle(s, SX(8), SY(7.5f), (float)size * 0.9f / 16.0f, color);
        LINE(4, 12, 12, 12, 1.0f);
        break;
    }
}

void icon_lock(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    gfx_fill_round_rect(s, RECT(3, 7, 13, 15), 2, color);
    gfx_draw_circle(s, SX(8), SY(6.5f), (float)size * 3.2f / 16.0f, 1.4f, color);
    /* the shackle: hide the circle's lower half under the body */
    gfx_fill_round_rect(s, RECT(3, 7, 13, 15), 2, color);
}

void icon_shield(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    LINE(8, 1.5f, 14, 3.5f, 1.3f);
    LINE(8, 1.5f, 2, 3.5f, 1.3f);
    LINE(2, 3.5f, 2.5f, 9, 1.3f);
    LINE(14, 3.5f, 13.5f, 9, 1.3f);
    LINE(2.5f, 9, 8, 14.5f, 1.3f);
    LINE(13.5f, 9, 8, 14.5f, 1.3f);
}

void icon_close(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    LINE(3.5f, 3.5f, 12.5f, 12.5f, 1.2f);
    LINE(12.5f, 3.5f, 3.5f, 12.5f, 1.2f);
}

void icon_action(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, enum action a,
                 uint32_t color)
{
    switch (a) {
    case ACT_CREATE:                    /* plus */
        LINE(8, 2.5f, 8, 13.5f, 1.4f);
        LINE(2.5f, 8, 13.5f, 8, 1.4f);
        break;
    case ACT_DELETE:                    /* a bin */
    case ACT_DISCARD_WRITES:
        LINE(2, 4, 14, 4, 1.3f);
        LINE(6, 4, 6.5f, 2, 1.2f);
        LINE(6.5f, 2, 9.5f, 2, 1.2f);
        LINE(9.5f, 2, 10, 4, 1.2f);
        LINE(3.5f, 4, 4.5f, 14.5f, 1.3f);
        LINE(12.5f, 4, 11.5f, 14.5f, 1.3f);
        LINE(4.5f, 14.5f, 11.5f, 14.5f, 1.3f);
        LINE(6.7f, 6.5f, 7, 12, 1.0f);
        LINE(9.3f, 6.5f, 9, 12, 1.0f);
        break;
    case ACT_FORMAT:                    /* an eraser sweeping */
        LINE(2, 14, 14, 14, 1.2f);
        LINE(4, 11, 10, 3, 1.4f);
        LINE(10, 3, 14, 6, 1.4f);
        LINE(14, 6, 8, 14, 1.4f);
        LINE(4, 11, 7, 14, 1.4f);
        break;
    case ACT_RESIZE:                    /* arrows out */
        LINE(1.5f, 8, 14.5f, 8, 1.3f);
        LINE(1.5f, 8, 4.5f, 5, 1.3f);
        LINE(1.5f, 8, 4.5f, 11, 1.3f);
        LINE(14.5f, 8, 11.5f, 5, 1.3f);
        LINE(14.5f, 8, 11.5f, 11, 1.3f);
        break;
    case ACT_MERGE:                     /* two boxes into one */
        gfx_draw_rect(s, RECT(1, 4, 7, 12), 1, color);
        gfx_draw_rect(s, RECT(9, 4, 15, 12), 1, color);
        LINE(5, 8, 11, 8, 1.3f);
        break;
    case ACT_CHECK:                     /* a tick in a circle */
    case ACT_REPAIR:
        gfx_draw_circle(s, SX(8), SY(8), (float)size * 6.3f / 16.0f, 1.2f, color);
        if (a == ACT_CHECK) {
            LINE(5, 8.5f, 7.2f, 10.7f, 1.4f);
            LINE(7.2f, 10.7f, 11.2f, 5.8f, 1.4f);
        } else {                        /* a wrench-ish cross */
            LINE(5.5f, 5.5f, 10.5f, 10.5f, 1.4f);
            LINE(10.5f, 5.5f, 5.5f, 10.5f, 1.4f);
        }
        break;
    case ACT_EDIT:                      /* a pencil */
        LINE(3, 13, 12, 4, 1.6f);
        LINE(12, 4, 13.5f, 5.5f, 1.2f);
        LINE(2.5f, 13.5f, 4.5f, 13, 1.2f);
        break;
    case ACT_MOUNT:                     /* arrow down into a tray */
    case ACT_UNMOUNT:
        LINE(2, 11, 2, 14, 1.2f);
        LINE(2, 14, 14, 14, 1.2f);
        LINE(14, 14, 14, 11, 1.2f);
        if (a == ACT_MOUNT) {
            LINE(8, 2, 8, 10, 1.3f);
            LINE(8, 10, 5, 7, 1.3f);
            LINE(8, 10, 11, 7, 1.3f);
        } else {
            LINE(8, 10, 8, 2, 1.3f);
            LINE(8, 2, 5, 5, 1.3f);
            LINE(8, 2, 11, 5, 1.3f);
        }
        break;
    case ACT_RETRY_WRITES:              /* a circle arrow: once more */
        gfx_draw_circle(s, SX(8), SY(8), (float)size * 5.5f / 16.0f, 1.3f, color);
        LINE(10.5f, 2.2f, 13.5f, 3.2f, 1.3f);
        LINE(10.5f, 2.2f, 11.2f, 5.4f, 1.3f);
        break;
    case ACT_NEW_TABLE:                 /* a grid */
    case ACT_REPAIR_TABLE:
        gfx_draw_rect(s, RECT(1.5f, 2.5f, 14.5f, 13.5f), 1, color);
        LINE(1.5f, 6.5f, 14.5f, 6.5f, 1.0f);
        LINE(6.5f, 6.5f, 6.5f, 13.5f, 1.0f);
        break;
    default:
        break;
    }
}

#undef SX
#undef SY
#undef LINE
#undef RECT
