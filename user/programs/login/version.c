/*
 * version.c - which Kovalen this is, in the bottom right corner of the
 * login screen and of the lock screen, the way Windows shows its build
 * there in test mode:
 *
 *                        Kovalen · Release
 *                        Kernel Helium-608
 *     Build 15b621f · 10 Dec 2026, 14:18 UTC
 *
 * Right-aligned, the first line a little brighter and heavier, with a
 * soft shadow so it reads on any wallpaper. The text is made by
 * lib/version_text.c (checked by its kernel test); the facts come from
 * the kernel (HWINFO_SYSTEM: its name, commit, build date and whether
 * it is a release build), asked once.
 */
#include "kovalen.h"
#include "login.h"
#include "abi/hwinfo.h"
#include "gfx/font.h"
#include "lib/version_text.h"
#include "lib/string.h"

static char lines[VERSION_TEXT_LINES][VERSION_TEXT_MAX];
static bool have_lines;

static void make_lines(const struct gfx_font *font)
{
    static struct hwinfo_system sy;     /* ~3.5 KB: not on the stack */
    memset(&sy, 0, sizeof sy);
    struct version_facts facts = { 0 };
    if (hwinfo(HWINFO_SYSTEM, &sy, sizeof sy, 0) >= 0) {
        facts.kernel_name = sy.kernel_name;
        facts.build_date = sy.build_date;
        facts.policy_built = sy.boot_policy_built;
        /* An older kernel's answer ends before the commit: absent. */
        if (sy.h.size > __builtin_offsetof(struct hwinfo_system, build_commit))
            facts.commit = sy.build_commit;
    }
    version_text(&facts, gfx_font_has(font, 0x00B7) ? "\xC2\xB7" : "-", lines);
    have_lines = true;
}

int32_t login_draw_version(struct gfx_surface *s, int32_t right, int32_t bottom)
{
    const struct gfx_font *regular = gfx_font_get(GFX_FONT_SANS, 13);
    const struct gfx_font *bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    if (regular == NULL || bold == NULL)
        return bottom;
    if (!have_lines)
        make_lines(regular);
    int32_t step = regular->line_height + 4;
    int32_t y = bottom - step * VERSION_TEXT_LINES;
    int32_t top = y;
    for (int i = 0; i < VERSION_TEXT_LINES; i++) {
        const struct gfx_font *f = i == 0 ? bold : regular;
        uint32_t color = i == 0 ? gfx_rgba(255, 255, 255, 235) : gfx_rgba(255, 255, 255, 200);
        int32_t x = right - gfx_text_width(f, lines[i]);
        gfx_draw_text(s, f, x + 1, y + 1, lines[i], gfx_rgba(0, 0, 0, 0x70));
        gfx_draw_text(s, f, x, y, lines[i], color);
        y += step;
    }
    return top;
}
