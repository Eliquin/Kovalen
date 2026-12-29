/*
 * widgets.c - what Settings draws itself: the fonts its pictures use and
 * the category icons, avatars, check badges and status dots.
 *
 * The controls themselves are Kovalen UI's (kui, TK7: parts.c lays the
 * pages out with them); what stays here are pictures kui shows as images
 * or custom elements. All of it is drawn from shapes - no picture files -
 * so nothing can fail to load and everything is sharp at any size.
 *
 * Icon designs are given on a 20-unit grid and scaled to the size asked
 * for; x.5 coordinates are pixel centres, which keeps thin lines crisp.
 */
#include "settingsapp.h"

struct fonts fonts;

void fonts_init(void)
{
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.medium = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    fonts.title = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
    fonts.large = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    fonts.light = gfx_font_get(GFX_FONT_SANS, 28);
}

/* -------------------------------------------------------------- icons -- */

#define U(v)  ((float)(v) * (float)size / 20.0f)
#define PX(v) ((float)x + U(v))
#define PY(v) ((float)y + U(v))
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, PX(x0), PY(y0), PX(x1), PY(y1), U(w), white)

void draw_avatar(struct gfx_surface *s, float cx, float cy, float r, const char *name,
                 bool highlighted)
{
    /* A colour from the name, so each account keeps its own. */
    static const uint32_t colors[] = {
        0xFF2D7DD2, 0xFF8E5CD6, 0xFFD6714B, 0xFF3FA56B, 0xFFC94B8A, 0xFF4BA3B8, 0xFFB89A3B,
    };
    uint32_t hash = 2166136261u;        /* FNV-1a: short names spread well */
    for (const char *p = name; *p != '\0'; p++)
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    uint32_t color = colors[hash % (sizeof colors / sizeof colors[0])];
    if (strcmp(name, "root") == 0)
        color = 0xFF6E6E73;             /* the administrator: plain grey */
    gfx_fill_circle(s, cx, cy, r, color);
    if (highlighted)
        gfx_draw_circle(s, cx, cy, r + 3.0f, 2.0f, COLOR_ACCENT);
    char initial[2] = { name[0] >= 'a' && name[0] <= 'z' ? (char)(name[0] - 32) : name[0], 0 };
    const struct gfx_font *f = r >= 20.0f ? fonts.title : fonts.bold;
    int32_t size = (int32_t)(r * 2.0f);
    gfx_draw_text_in(s, f, gfx_rect_make((int32_t)(cx - r), (int32_t)(cy - r), size, size),
                     initial, GFX_ALIGN_CENTER, gfx_rgb(0xFF, 0xFF, 0xFF));
}

void draw_category_icon(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                        enum icon_kind kind)
{
    static const uint32_t tiles[] = {
        [ICON_APPEARANCE] = 0xFF48484C, [ICON_WALLPAPER] = 0xFF1E9BD7,
        [ICON_DISPLAY]    = 0xFF2D7DD2, [ICON_KEYBOARD]  = 0xFF7A7A80,
        [ICON_USERS]      = 0xFF6A5ACD, [ICON_DATETIME]  = 0xFFE0663A,
        [ICON_STORAGE]    = 0xFF5F7C8A, [ICON_ABOUT]     = 0xFF3A9B5C,
        [ICON_NOTIFICATIONS] = 0xFFD9483B, [ICON_NETWORK] = 0xFF2F8FE0,
        [ICON_SOUND]      = 0xFFE0457B, [ICON_MOUSE]     = 0xFF6E7A86,
        [ICON_LOCK]       = 0xFF4A6FA5, [ICON_SECURITY]  = 0xFF2E8B57,
        [ICON_WIFI]       = 0xFF1F7AE0, [ICON_POWER]     = 0xFF3FA34D,
        [ICON_APPS]       = 0xFF3B6FD8, [ICON_ACCESSIBILITY] = 0xFF2B7FB8,
        [ICON_REGION]     = 0xFF2F9E8F, [ICON_AGENTS]    = 0xFF7C5CC8,
        [ICON_ETHERNET]   = 0xFF2A7BB8, [ICON_DEVICES]   = 0xFF5E6AD2,
        [ICON_STARTUP]    = 0xFFD98A2B, [ICON_SOFTWARE]  = 0xFF3A8F7C,
        [ICON_HARDWARE]   = 0xFF5A6B78, [ICON_FIREWALL]  = 0xFFC2502E,
        [ICON_CAMERA]     = 0xFF4F5B66, [ICON_CLIPBOARD] = 0xFFB8842E,
        [ICON_TRASH]      = 0xFF6B7178,
    };
    if ((unsigned)kind >= ICON_COUNT)
        return;
    const uint32_t white = gfx_rgb(0xFF, 0xFF, 0xFF);
    gfx_fill_round_rect(s, gfx_rect_make(x, y, size, size), size / 4, tiles[kind]);
    switch (kind) {
    case ICON_APPEARANCE:
        /* A circle, its right half filled: light and dark. */
        gfx_draw_circle(s, PX(10), PY(10), U(5.6), U(1.4), white);
        for (float dy = -5.0f; dy <= 5.0f; dy += 0.5f) {
            float half = 5.0f * 5.0f - dy * dy;
            float w = 0.0f;
            while ((w + 0.25f) * (w + 0.25f) <= half)
                w += 0.25f;
            gfx_draw_line_smooth(s, PX(10), PY(10 + dy), PX(10 + w), PY(10 + dy), U(0.6), white);
        }
        break;
    case ICON_WALLPAPER:
        /* A framed picture: a sun over two hills. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(4), (int32_t)PY(5), (int32_t)U(12),
                                             (int32_t)U(10)),
                            (int32_t)U(1.5), 1, white);
        gfx_fill_circle(s, PX(12.5), PY(8), U(1.4), white);
        LINE(5, 14, 8.5, 9.5, 1.3);
        LINE(8.5, 9.5, 11, 12.5, 1.3);
        LINE(11, 12.5, 12.5, 11, 1.3);
        LINE(12.5, 11, 15, 14, 1.3);
        break;
    case ICON_DISPLAY:
        /* A monitor on a stand. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(4.5),
                                             (int32_t)U(13), (int32_t)U(9)),
                            (int32_t)U(1.2), (int32_t)(U(1.3) + 0.5f), white);
        LINE(10, 13.5, 10, 15.5, 1.3);
        LINE(7, 15.8, 13, 15.8, 1.4);
        break;
    case ICON_KEYBOARD:
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3), (int32_t)PY(6), (int32_t)U(14),
                                             (int32_t)U(8.5)),
                            (int32_t)U(1.4), 1, white);
        for (int row = 0; row < 2; row++)
            for (int col = 0; col < 5; col++)
                gfx_fill_circle(s, PX(5.2 + col * 2.4), PY(8.3 + row * 2.0), U(0.65), white);
        LINE(7, 12.4, 13, 12.4, 1.1);
        break;
    case ICON_USERS:
        /* Two people, one in front of the other. */
        gfx_fill_circle(s, PX(12.8), PY(7.4), U(2.1), gfx_rgba(0xFF, 0xFF, 0xFF, 0xA0));
        LINE(10.5, 13.6, 15.6, 13.6, 2.4);
        gfx_fill_circle(s, PX(8.4), PY(7.8), U(2.6), white);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(4.2), (int32_t)PY(11.6),
                                             (int32_t)U(8.4), (int32_t)U(4.4)),
                            (int32_t)U(2.2), white);
        break;
    case ICON_DATETIME:
        gfx_draw_circle(s, PX(10), PY(10), U(6), U(1.4), white);
        LINE(10, 10, 10, 6.3, 1.4);
        LINE(10, 10, 12.8, 11.6, 1.4);
        break;
    case ICON_STORAGE:
        /* A drive: a box with a light and a slot. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(6.5), (int32_t)U(13),
                                             (int32_t)U(7.5)),
                            (int32_t)U(1.5), (int32_t)(U(1.3) + 0.5f), white);
        gfx_fill_circle(s, PX(13.3), PY(10.25), U(0.9), white);
        LINE(6, 10.25, 10, 10.25, 1.2);
        break;
    case ICON_ABOUT:
        gfx_fill_circle(s, PX(10), PY(6), U(1.3), white);
        LINE(10, 9, 10, 14.5, 2.2);
        LINE(8.5, 9, 10, 9, 1.4);
        break;
    case ICON_NOTIFICATIONS:
        /* A bell: dome, rim, clapper. */
        LINE(6.5, 13, 6.5, 9, 1.4);
        LINE(13.5, 13, 13.5, 9, 1.4);
        LINE(6.5, 9, 8.3, 6.2, 1.4);
        LINE(13.5, 9, 11.7, 6.2, 1.4);
        LINE(8.3, 6.2, 11.7, 6.2, 1.4);
        LINE(5, 13.3, 15, 13.3, 1.4);
        gfx_fill_circle(s, PX(10), PY(15.2), U(1.3), white);
        gfx_fill_circle(s, PX(10), PY(5.2), U(0.9), white);
        break;
    case ICON_NETWORK:
        /* Three computers joined: the network. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(7.5), (int32_t)PY(3.5), (int32_t)U(5),
                                             (int32_t)U(4)), (int32_t)U(0.8), 1, white);
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3), (int32_t)PY(12.5), (int32_t)U(5),
                                             (int32_t)U(4)), (int32_t)U(0.8), 1, white);
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(12), (int32_t)PY(12.5), (int32_t)U(5),
                                             (int32_t)U(4)), (int32_t)U(0.8), 1, white);
        LINE(10, 7.5, 10, 10, 1.2);
        LINE(5.5, 10, 14.5, 10, 1.2);
        LINE(5.5, 10, 5.5, 12.5, 1.2);
        LINE(14.5, 10, 14.5, 12.5, 1.2);
        break;
    case ICON_WIFI: {
        /* A dot and three arcs over it: the Wi-Fi fan. */
        static const float sin_a[5] = { -0.7071f, -0.3827f, 0.0f, 0.3827f, 0.7071f };
        static const float cos_a[5] = { 0.7071f, 0.9239f, 1.0f, 0.9239f, 0.7071f };
        for (int arc = 1; arc <= 3; arc++) {
            float r = 3.6f * (float)arc;
            for (int i = 0; i < 4; i++)
                LINE(10 + r * sin_a[i], 15.2f - r * cos_a[i], 10 + r * sin_a[i + 1],
                     15.2f - r * cos_a[i + 1], 1.5);
        }
        gfx_fill_circle(s, PX(10), PY(15.2), U(1.3), white);
        break;
    }
    case ICON_SOUND:
        /* A speaker with two waves. */
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(4), (int32_t)PY(8), (int32_t)U(2.6),
                                       (int32_t)U(4)), white);
        LINE(6.3, 8.2, 9.5, 5.2, 1.4);
        LINE(6.3, 11.8, 9.5, 14.8, 1.4);
        LINE(9.5, 5.2, 9.5, 14.8, 1.4);
        LINE(12, 8, 12.8, 10, 1.2);
        LINE(12.8, 10, 12, 12, 1.2);
        LINE(14.2, 6.2, 15.6, 10, 1.2);
        LINE(15.6, 10, 14.2, 13.8, 1.2);
        break;
    case ICON_MOUSE:
        /* A mouse: a rounded body with a wheel and a button line. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(6.2), (int32_t)PY(3.5), (int32_t)U(7.6),
                                             (int32_t)U(13)), (int32_t)U(3.8),
                            (int32_t)(U(1.2) + 0.5f), white);
        LINE(10, 4.2, 10, 8.8, 1.0);
        LINE(6.6, 8.8, 13.4, 8.8, 1.0);
        break;
    case ICON_LOCK:
        /* A padlock: shackle and body. */
        LINE(7.2, 9.5, 7.2, 7, 1.5);
        LINE(12.8, 9.5, 12.8, 7, 1.5);
        LINE(7.2, 7, 8.6, 5, 1.5);
        LINE(12.8, 7, 11.4, 5, 1.5);
        LINE(8.6, 5, 11.4, 5, 1.5);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(5.3), (int32_t)PY(9.3), (int32_t)U(9.4),
                                             (int32_t)U(7)), (int32_t)U(1.4), white);
        gfx_fill_circle(s, PX(10), PY(12.8), U(1.1), tiles[kind]);
        break;
    case ICON_SECURITY:
        /* A shield with a check mark. */
        LINE(5, 5.5, 10, 4, 1.5);
        LINE(10, 4, 15, 5.5, 1.5);
        LINE(5, 5.5, 5.4, 10.5, 1.5);
        LINE(15, 5.5, 14.6, 10.5, 1.5);
        LINE(5.4, 10.5, 10, 16, 1.5);
        LINE(14.6, 10.5, 10, 16, 1.5);
        LINE(7.6, 10, 9.4, 11.8, 1.6);
        LINE(9.4, 11.8, 12.6, 8.2, 1.6);
        break;
    case ICON_POWER:
        /* A battery lying down, two thirds full. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(6.5), (int32_t)U(12),
                                             (int32_t)U(7)),
                            (int32_t)U(1.2), (int32_t)(U(1.2) + 0.5f), white);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(15.5), (int32_t)PY(8.7), (int32_t)U(1.4),
                                       (int32_t)U(2.6)), white);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(5.3), (int32_t)PY(8.3), (int32_t)U(5.6),
                                       (int32_t)U(3.4)), white);
        break;
    case ICON_APPS:
        /* Four rounded tiles: the apps. */
        for (int row = 0; row < 2; row++)
            for (int col = 0; col < 2; col++)
                gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(4.5 + col * 6),
                                                     (int32_t)PY(4.5 + row * 6), (int32_t)U(5),
                                                     (int32_t)U(5)),
                                    (int32_t)U(1.2), white);
        break;
    case ICON_ACCESSIBILITY:
        /* A person with open arms, in a circle. */
        gfx_draw_circle(s, PX(10), PY(10), U(6.4), U(1.2), white);
        gfx_fill_circle(s, PX(10), PY(6.6), U(1.2), white);
        LINE(6.2, 8.6, 13.8, 8.6, 1.3);
        LINE(10, 8.6, 10, 11.6, 1.5);
        LINE(10, 11.6, 8.2, 14.6, 1.3);
        LINE(10, 11.6, 11.8, 14.6, 1.3);
        break;
    case ICON_REGION:
        /* A globe: a circle, its equator and a meridian. */
        gfx_draw_circle(s, PX(10), PY(10), U(6), U(1.3), white);
        LINE(4.2, 10, 15.8, 10, 1.1);
        gfx_draw_circle(s, PX(10), PY(10), U(2.6), U(1.1), white);
        LINE(10, 4, 10, 16, 1.1);
        break;
    case ICON_AGENTS:
        /* Two linked rings: a person and an agent, bonded. */
        gfx_draw_circle(s, PX(7.8), PY(10), U(3.6), U(1.4), white);
        gfx_draw_circle(s, PX(12.2), PY(10), U(3.6), U(1.4), white);
        break;
    case ICON_ETHERNET:
        /* A network socket: the body, its latch and the pins. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(4), (int32_t)PY(5.5), (int32_t)U(12),
                                             (int32_t)U(9.5)),
                            (int32_t)U(1.2), (int32_t)(U(1.3) + 0.5f), white);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(8), (int32_t)PY(13), (int32_t)U(4),
                                       (int32_t)U(2)), white);
        for (int pin = 0; pin < 4; pin++)
            LINE(6.8 + pin * 2.1, 7.6, 6.8 + pin * 2.1, 9.6, 1.0);
        break;
    case ICON_DEVICES:
        /* A screen and a phone beside it. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3), (int32_t)PY(5), (int32_t)U(10),
                                             (int32_t)U(7.5)),
                            (int32_t)U(1), (int32_t)(U(1.2) + 0.5f), white);
        LINE(5.5, 14.8, 10.5, 14.8, 1.3);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(13), (int32_t)PY(7.5), (int32_t)U(4.4),
                                             (int32_t)U(8)), (int32_t)U(1), white);
        gfx_fill_circle(s, PX(15.2), PY(14.2), U(0.6), tiles[kind]);
        break;
    case ICON_STARTUP:
        /* A play mark in a ring: what starts by itself. */
        gfx_draw_circle(s, PX(10), PY(10), U(6), U(1.4), white);
        LINE(8.6, 7.2, 8.6, 12.8, 1.5);
        LINE(8.6, 7.2, 13, 10, 1.5);
        LINE(8.6, 12.8, 13, 10, 1.5);
        break;
    case ICON_SOFTWARE:
        /* A window with code brackets. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(4.5), (int32_t)U(13),
                                             (int32_t)U(11)),
                            (int32_t)U(1.2), (int32_t)(U(1.2) + 0.5f), white);
        LINE(3.8, 7.3, 16.2, 7.3, 1.1);
        LINE(8.2, 9.4, 6.4, 11.4, 1.3);
        LINE(6.4, 11.4, 8.2, 13.4, 1.3);
        LINE(11.8, 9.4, 13.6, 11.4, 1.3);
        LINE(13.6, 11.4, 11.8, 13.4, 1.3);
        break;
    case ICON_HARDWARE:
        /* A chip with its pins. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(6), (int32_t)PY(6), (int32_t)U(8),
                                             (int32_t)U(8)),
                            (int32_t)U(1), (int32_t)(U(1.3) + 0.5f), white);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(8.6), (int32_t)PY(8.6), (int32_t)U(2.8),
                                       (int32_t)U(2.8)), white);
        for (int pin = 0; pin < 3; pin++) {
            float at = 7.8f + (float)pin * 2.2f;
            LINE(at, 3.6, at, 6, 1.0);
            LINE(at, 14, at, 16.4, 1.0);
            LINE(3.6, at, 6, at, 1.0);
            LINE(14, at, 16.4, at, 1.0);
        }
        break;
    case ICON_FIREWALL:
        /* A wall of bricks. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(5), (int32_t)U(13),
                                             (int32_t)U(10)),
                            (int32_t)U(1), (int32_t)(U(1.2) + 0.5f), white);
        LINE(3.8, 8.4, 16.2, 8.4, 1.1);
        LINE(3.8, 11.7, 16.2, 11.7, 1.1);
        LINE(8, 5.2, 8, 8.4, 1.1);
        LINE(12.5, 5.2, 12.5, 8.4, 1.1);
        LINE(10, 8.4, 10, 11.7, 1.1);
        LINE(8, 11.7, 8, 14.8, 1.1);
        LINE(12.5, 11.7, 12.5, 14.8, 1.1);
        break;
    case ICON_CAMERA:
        /* A camera: its body, the lens ring and the viewfinder bump. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(6.5), (int32_t)U(13),
                                             (int32_t)U(9)),
                            (int32_t)U(1.4), (int32_t)(U(1.2) + 0.5f), white);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(7.5), (int32_t)PY(4.5), (int32_t)U(5),
                                             (int32_t)U(2.4)), (int32_t)U(0.8), white);
        gfx_draw_circle(s, PX(10), PY(11), U(2.6), U(1.3), white);
        break;
    case ICON_CLIPBOARD:
        /* A clipboard: the board, its clip at the top, two lines. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(5), (int32_t)PY(5), (int32_t)U(10),
                                             (int32_t)U(11.5)),
                            (int32_t)U(1.3), (int32_t)(U(1.2) + 0.5f), white);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(7.5), (int32_t)PY(3.5), (int32_t)U(5),
                                             (int32_t)U(3)), (int32_t)U(0.8), white);
        LINE(7.5, 10, 12.5, 10, 1.2);
        LINE(7.5, 13, 11, 13, 1.2);
        break;
    case ICON_TRASH:
        /* A bin: its lid with a handle, the body narrowing, two ribs. */
        LINE(5, 6.5, 15, 6.5, 1.4);
        LINE(8.5, 6.5, 8.5, 4.8, 1.2);
        LINE(8.5, 4.8, 11.5, 4.8, 1.2);
        LINE(11.5, 4.8, 11.5, 6.5, 1.2);
        LINE(6.3, 6.5, 7.2, 15.5, 1.3);
        LINE(13.7, 6.5, 12.8, 15.5, 1.3);
        LINE(7.2, 15.5, 12.8, 15.5, 1.3);
        LINE(8.9, 9, 9.1, 13.5, 1.0);
        LINE(11.1, 9, 10.9, 13.5, 1.0);
        break;
    case ICON_COUNT:
        break;
    }
}
