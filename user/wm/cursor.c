/*
 * cursor.c - the mouse pointer shapes. See cursor.h.
 *
 * Each shape is a little picture written as text: 'X' is the black
 * outline, '.' the white inside, ' ' is transparent. The two diagonal
 * resize arrows are computed instead (diagonals are fiddly to type).
 */
#include "wm/cursor.h"

#define BLACK gfx_rgb(0, 0, 0)
#define WHITE gfx_rgb(255, 255, 255)

static const char *const arrow[] = {
    "X           ",
    "XX          ",
    "X.X         ",
    "X..X        ",
    "X...X       ",
    "X....X      ",
    "X.....X     ",
    "X......X    ",
    "X.......X   ",
    "X........X  ",
    "X.........X ",
    "X..........X",
    "X......XXXXX",
    "X...X..X    ",
    "X..XX..X    ",
    "X.X  X..X   ",
    "XX   X..X   ",
    "X     X..X  ",
    "      X..X  ",
    "       XX   ",
};

static const char *const resize_lr[] = {
    "    X             X    ",
    "   XX             XX   ",
    "  X.X             X.X  ",
    " X..XXXXXXXXXXXXXXX..X ",
    "X.....................X",
    " X..XXXXXXXXXXXXXXX..X ",
    "  X.X             X.X  ",
    "   XX             XX   ",
    "    X             X    ",
};

static const char *const text_beam[] = {
    "XXX XXX",
    "X..X..X",
    "XXX.XXX",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "  X.X  ",
    "XXX.XXX",
    "X..X..X",
    "XXX XXX",
};

#define ROWS(a) ((int32_t)(sizeof(a) / sizeof((a)[0])))

/* Width and height of each shape, and where its hot spot is. */
struct shape {
    int32_t width, height;
    int32_t hot_x, hot_y;
};

#define DIAGONAL 15

static const struct shape shapes[WM_CURSOR_COUNT] = {
    [WM_CURSOR_ARROW]       = { 12, ROWS(arrow), 0, 0 },
    [WM_CURSOR_RESIZE_LR]   = { 23, ROWS(resize_lr), 11, 4 },
    [WM_CURSOR_RESIZE_UD]   = { ROWS(resize_lr), 23, 4, 11 },   /* lr, transposed */
    [WM_CURSOR_RESIZE_NWSE] = { DIAGONAL, DIAGONAL, DIAGONAL / 2, DIAGONAL / 2 },
    [WM_CURSOR_RESIZE_NESW] = { DIAGONAL, DIAGONAL, DIAGONAL / 2, DIAGONAL / 2 },
    [WM_CURSOR_TEXT]        = { 7, ROWS(text_beam), 3, 7 },
    [WM_CURSOR_NONE]        = { 0, 0, 0, 0 },     /* nothing drawn, nothing damaged */
};

/*
 * The diagonal double arrow from top-left to bottom-right: a shaft along
 * x == y, three pixels wide, and a triangular head in each corner.
 * Returns 'X', '.' or ' ' like the text pictures.
 */
static char diagonal_pixel(int32_t x, int32_t y)
{
    const int32_t n = DIAGONAL - 1;
    int32_t d = x - y;
    int32_t far_x = n - x, far_y = n - y;
    bool inside = false, outline = false;

    /* Heads: right triangles with 7-pixel legs in two corners. */
    if (x + y <= 6) {
        if (x == 0 || y == 0 || x + y == 6)
            outline = true;
        else
            inside = true;
    }
    if (far_x + far_y <= 6) {
        if (far_x == 0 || far_y == 0 || far_x + far_y == 6)
            outline = true;
        else
            inside = true;
    }
    /* The shaft joins them; it overrides the heads' inner edges. */
    if (x + y >= 4 && x + y <= 2 * n - 4) {
        if (d >= -1 && d <= 1) {
            inside = true;
        } else if ((d == -2 || d == 2) && x + y >= 7 && x + y <= 2 * n - 7) {
            outline = true;
        }
    }
    return inside ? '.' : outline ? 'X' : ' ';
}

/* The pixel (x, y) of a shape, as 'X', '.' or ' '. */
static char shape_pixel(enum wm_cursor cursor, int32_t x, int32_t y)
{
    switch (cursor) {
    case WM_CURSOR_ARROW:       return arrow[y][x];
    case WM_CURSOR_RESIZE_LR:   return resize_lr[y][x];
    case WM_CURSOR_RESIZE_UD:   return resize_lr[x][y];
    case WM_CURSOR_RESIZE_NWSE: return diagonal_pixel(x, y);
    case WM_CURSOR_RESIZE_NESW: return diagonal_pixel(DIAGONAL - 1 - x, y);
    case WM_CURSOR_TEXT:        return text_beam[y][x];
    default:                    return ' ';
    }
}

struct gfx_rect wm_cursor_rect(enum wm_cursor cursor, int32_t x, int32_t y)
{
    if ((unsigned)cursor >= WM_CURSOR_COUNT)
        cursor = WM_CURSOR_ARROW;
    const struct shape *s = &shapes[cursor];
    return gfx_rect_make(x - s->hot_x, y - s->hot_y, s->width, s->height);
}

void wm_cursor_draw(struct gfx_surface *surface, enum wm_cursor cursor, int32_t x, int32_t y)
{
    if ((unsigned)cursor >= WM_CURSOR_COUNT)
        cursor = WM_CURSOR_ARROW;
    struct gfx_rect r = wm_cursor_rect(cursor, x, y);
    /* Nothing to do if it is entirely outside the clip rectangle. */
    if (gfx_rect_empty(gfx_rect_intersect(r, surface->clip)))
        return;
    for (int32_t row = 0; row < r.h; row++) {
        for (int32_t col = 0; col < r.w; col++) {
            char c = shape_pixel(cursor, col, row);
            if (c != ' ')
                gfx_put_pixel(surface, r.x + col, r.y + row, c == 'X' ? BLACK : WHITE);
        }
    }
}
