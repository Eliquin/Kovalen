/*
 * view_diagnostics.c - the Diagnostics page: every check diagnose.c
 * made, worst first, each with its result and the explanation; the
 * checks that cannot be made yet (fans, battery, AC adapter, ...) are
 * listed too, in grey, with the reason.
 */
#include "sysmon.h"

static int64_t diag_total;

static const enum severity order[] = { SEV_PROBLEM, SEV_ATTENTION, SEV_INFO, SEV_OK,
                                       SEV_UNCHECKED };

static const char *section_name(enum severity s)
{
    switch (s) {
    case SEV_PROBLEM:   return "Problems";
    case SEV_ATTENTION: return "Needs attention";
    case SEV_INFO:      return "For information";
    case SEV_OK:        return "Passed";
    default:            return "Cannot be checked yet";
    }
}

/* Draws (or only measures) the whole list from y; returns its height. */
static int32_t layout_list(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    const struct snapshot *snap = app.snap;
    int32_t start = y;
    int32_t text_w = w - 64;
    for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
        unsigned count = 0;
        for (uint32_t i = 0; i < snap->finding_count; i++)
            count += snap->findings[i].severity == order[k];
        if (count == 0)
            continue;
        if (draw) {
            char title[64];
            snprintf(title, sizeof title, "%s (%u)", section_name(order[k]), count);
            gfx_draw_text(s, fonts.medium, x + 2, y + 8, title, LOOK_TEXT);
        }
        y += 38;
        for (uint32_t i = 0; i < snap->finding_count; i++) {
            const struct finding *f = &snap->findings[i];
            if (f->severity != order[k])
                continue;
            int32_t h = 12 + 20 + text_height(fonts.normal, text_w, f->detail) + 12;
            if (draw && y + h >= s->clip.y && y < s->clip.y + s->clip.h) {
                struct gfx_rect r = gfx_rect_make(x, y, w, h);
                look_card(s, r);
                uint32_t color = severity_color((enum severity)f->severity);
                gfx_fill_round_rect(s, gfx_rect_make(x + 1, y + 1, 4, h - 2), 2, color);
                /* The mark: a check, an exclamation mark, an i, or a dash. */
                float cx = (float)x + 30.5f, cy = (float)y + 22.5f;
                gfx_fill_circle(s, cx, cy, 10.0f, gfx_with_alpha(color, 0x40));
                switch (f->severity) {
                case SEV_OK:
                    gfx_draw_line_smooth(s, cx - 5, cy, cx - 1.5f, cy + 3.5f, 1.8f, color);
                    gfx_draw_line_smooth(s, cx - 1.5f, cy + 3.5f, cx + 5, cy - 4, 1.8f, color);
                    break;
                case SEV_PROBLEM:
                case SEV_ATTENTION:
                    gfx_draw_line_smooth(s, cx, cy - 5.5f, cx, cy + 1.5f, 2.0f, color);
                    gfx_fill_circle(s, cx, cy + 5, 1.3f, color);
                    break;
                case SEV_INFO:
                    gfx_fill_circle(s, cx, cy - 5, 1.3f, color);
                    gfx_draw_line_smooth(s, cx, cy - 1.5f, cx, cy + 5.5f, 2.0f, color);
                    break;
                default:
                    gfx_draw_line_smooth(s, cx - 5, cy, cx + 5, cy, 2.0f, color);
                    break;
                }
                int32_t tx = x + 52;
                int32_t aw = gfx_text_width(fonts.small, f->area) + 16;
                struct gfx_rect pill = gfx_rect_make(tx, y + 12, aw, 18);
                gfx_fill_round_rect(s, pill, 9, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
                gfx_draw_text_in(s, fonts.small, pill, f->area, GFX_ALIGN_CENTER, LOOK_TEXT_2);
                gfx_draw_text_fit(s, fonts.bold, tx + aw + 8, y + 12, f->title,
                                  text_w - aw - 8, LOOK_TEXT);
                gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(tx, y + 32, text_w, h),
                                      f->detail, GFX_ALIGN_LEFT,
                                      f->severity == SEV_UNCHECKED ? LOOK_TEXT_3 : LOOK_TEXT_2);
            }
            y += h + 8;
        }
    }
    return y - start;
}

void diagnostics_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect b = l->body;
    int32_t x = b.x + 12, w = b.w - 24 - LOOK_SCROLLBAR_SIZE;
    diag_total = layout_list(s, x, 0, w, false) + 8;
    scroll_by(&app.diag_scroll, 0, diag_total, b.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, b);
    layout_list(s, x, b.y - (int32_t)app.diag_scroll, w, true);
    s->clip = saved;
    struct look_scrollbar bar = {
        .rect = gfx_rect_make(b.x + b.w - LOOK_SCROLLBAR_SIZE, b.y, LOOK_SCROLLBAR_SIZE, b.h),
        .vertical = true, .total = diag_total, .visible = b.h, .position = app.diag_scroll,
    };
    look_scrollbar_draw(s, &bar);
}

bool diagnostics_pointer(const struct layout *l, const struct input_event *e)
{
    return page_scroll_pointer(&app.diag_scroll, diag_total, l, e);
}
