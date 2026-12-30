/*
 * launcher_prefs.c - the Applications launcher's settings and its snug
 * size (launcher_prefs.h has the keys and the rules).
 *
 * Pure: no system calls, no memory allocated, so the desktop, Settings
 * and the host test (tests/host/launcher_prefs_test.c) run the same code.
 */
#include <string.h>
#ifdef LAUNCHER_PREFS_HOST
#include <errno.h>
#else
#include "kovalen.h"
#endif
#include "launcher_prefs.h"

static const struct launcher_tool_info tools[LAUNCHER_TOOL_COUNT] = {
    [LAUNCHER_TOOL_HOME]     = { "home", "Home folder", "Opens your home folder in Files", false },
    [LAUNCHER_TOOL_SEARCH]   = { "search", "Search", "Opens Search, to find files and folders",
                                 false },
    [LAUNCHER_TOOL_SETTINGS] = { "settings", "Settings", "Opens Settings", false },
    [LAUNCHER_TOOL_LOCK]     = { "lock", "Lock", "Locks the screen", true },
    [LAUNCHER_TOOL_POWER]    = { "power", "Power", "Shut down, restart or log off", true },
};

const struct launcher_tool_info *launcher_tool_info(int tool)
{
    return tool >= 0 && tool < LAUNCHER_TOOL_COUNT ? &tools[tool] : NULL;
}

int launcher_tool_find(const char *name, size_t len)
{
    for (int i = 0; i < LAUNCHER_TOOL_COUNT; i++)
        if (strlen(tools[i].name) == len && memcmp(tools[i].name, name, len) == 0)
            return i;
    return -1;
}

static int32_t clamp(int64_t v, int32_t min, int32_t max)
{
    return v < min ? min : v > max ? max : (int32_t)v;
}

int32_t launcher_clamp_columns(int64_t v)
{
    return clamp(v, LAUNCHER_COLUMNS_MIN, LAUNCHER_COLUMNS_MAX);
}

int32_t launcher_clamp_column(int64_t v)
{
    return clamp(v, LAUNCHER_COLUMN_MIN, LAUNCHER_COLUMN_MAX);
}

int32_t launcher_clamp_row(int64_t v)
{
    return clamp(v, LAUNCHER_ROW_MIN, LAUNCHER_ROW_MAX);
}

int32_t launcher_clamp_margin(int64_t v)
{
    return clamp(v, LAUNCHER_MARGIN_MIN, LAUNCHER_MARGIN_MAX);
}

int32_t launcher_clamp_max_height(int64_t v)
{
    /* 0 (or anything not above it) is "no limit"; a limit is kept in
     * its range, so a hand-edited 5 can't make a launcher with no row */
    return v <= 0 ? 0 : clamp(v, LAUNCHER_MAX_HEIGHT_MIN, LAUNCHER_MAX_HEIGHT_MAX);
}

void launcher_prefs_default(struct launcher_prefs *p)
{
    launcher_prefs_read(p, NULL, LAUNCHER_COLUMNS_DEFAULT, LAUNCHER_COLUMN_DEFAULT,
                        LAUNCHER_ROW_DEFAULT, LAUNCHER_MARGIN_DEFAULT, 0);
}

static bool is_space(char c)
{
    return c == ' ' || c == ',' || c == '\t';
}

void launcher_prefs_read(struct launcher_prefs *p, const char *hidden, int64_t columns,
                         int64_t column, int64_t row, int64_t margin, int64_t max_height)
{
    memset(p, 0, sizeof *p);
    for (const char *s = hidden != NULL ? hidden : ""; *s != '\0';) {
        while (is_space(*s))
            s++;
        const char *w = s;
        while (*s != '\0' && !is_space(*s))
            s++;
        int tool = launcher_tool_find(w, (size_t)(s - w));
        if (tool >= 0)
            p->hidden[tool] = true;
    }
    p->columns = launcher_clamp_columns(columns);
    p->column = launcher_clamp_column(column);
    p->row = launcher_clamp_row(row);
    p->margin = launcher_clamp_margin(margin);
    p->max_height = launcher_clamp_max_height(max_height);
}

int launcher_prefs_format_hidden(const struct launcher_prefs *p, char *out, size_t size)
{
    if (size == 0)
        return -E2BIG;
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < LAUNCHER_TOOL_COUNT; i++) {
        if (!p->hidden[i])
            continue;
        size_t len = strlen(tools[i].name);
        if (used + (used > 0) + len + 1 > size) {
            out[0] = '\0';
            return -E2BIG;
        }
        if (used > 0)
            out[used++] = ' ';
        memcpy(out + used, tools[i].name, len);
        used += len;
        out[used] = '\0';
    }
    return 0;
}

bool launcher_prefs_spacing_default(const struct launcher_prefs *p)
{
    return p->columns == LAUNCHER_COLUMNS_DEFAULT && p->column == LAUNCHER_COLUMN_DEFAULT &&
           p->row == LAUNCHER_ROW_DEFAULT && p->margin == LAUNCHER_MARGIN_DEFAULT &&
           p->max_height == 0;
}

bool launcher_tool_kept(const struct launcher_prefs *p, int tool, bool panel_power_shown)
{
    return tool >= 0 && tool < LAUNCHER_TOOL_COUNT && p->hidden[tool] && tools[tool].safe &&
           !panel_power_shown;
}

bool launcher_tool_shown(const struct launcher_prefs *p, int tool, bool panel_power_shown)
{
    if (tool < 0 || tool >= LAUNCHER_TOOL_COUNT)
        return false;
    return !p->hidden[tool] || launcher_tool_kept(p, tool, panel_power_shown);
}

int launcher_tools_shown(const struct launcher_prefs *p, bool panel_power_shown)
{
    int n = 0;
    for (int i = 0; i < LAUNCHER_TOOL_COUNT; i++)
        n += launcher_tool_shown(p, i, panel_power_shown);
    return n;
}

/* ------------------------------------------------------------ the size -- */

int32_t launcher_toolbar_min(int n)
{
    if (n < 0)
        n = 0;
    if (n > LAUNCHER_TOOL_COUNT)
        n = LAUNCHER_TOOL_COUNT;
    /* the picture and its gap (50), a name, 8, the buttons, the right edge */
    int32_t buttons = n > 0 ? n * LAUNCHER_TOOL_STEP - (LAUNCHER_TOOL_STEP - LAUNCHER_TOOL_W) : 0;
    return LAUNCHER_EDGE + 50 + LAUNCHER_NAME_MIN + 8 + buttons + LAUNCHER_TOOL_RIGHT;
}

int32_t launcher_max_height_floor(const struct launcher_prefs *p)
{
    return LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + LAUNCHER_TITLE_H + p->row + LAUNCHER_BOTTOM;
}

/* The apps' side at least: the view's toggle, a short search box. */
#define LEFT_MIN (LAUNCHER_EDGE + 32 + 8 + LAUNCHER_SEARCH_MIN + LAUNCHER_EDGE)

static int32_t rows_of(int tiles, int columns)
{
    return tiles <= 0 ? 0 : (tiles + columns - 1) / columns;
}

static int32_t width_of(const struct launcher_prefs *p, int columns, bool pinned, int tools)
{
    int32_t left = columns * p->column + 2 * p->margin;
    if (left < LEFT_MIN)
        left = LEFT_MIN;
    int32_t w = left + (pinned ? LAUNCHER_PINNED_W : 0);
    int32_t bar = launcher_toolbar_min(tools);
    return w > bar ? w : bar;
}

void launcher_fit(const struct launcher_prefs *p, const struct launcher_fit_in *in,
                  struct launcher_box *out)
{
    int top = in->top_tiles > 0 ? in->top_tiles : 0;
    int stack = in->stack_tiles > 0 ? in->stack_tiles : 0;
    int widest = top > stack ? top : stack;
    int columns = p->columns < widest ? p->columns : widest;
    if (columns < 1)
        columns = 1;                    /* nothing to show: room for the words */
    bool pinned = in->pinned;
    int32_t room_w = in->room_w > 0 ? in->room_w : 1;
    int32_t room_h = in->room_h > 0 ? in->room_h : 1;
    /* Too wide for the screen: the Pinned column goes first (the apps
     * come first), then columns, one at a time. */
    if (pinned && width_of(p, columns, true, in->tools) > room_w)
        pinned = false;
    while (columns > 1 && width_of(p, columns, pinned, in->tools) > room_w)
        columns--;
    int32_t w = width_of(p, columns, pinned, in->tools);
    if (w > room_w)
        w = room_w;                     /* a tiny screen: what there is */
    int32_t left = w - (pinned ? LAUNCHER_PINNED_W : 0);
    /* The tallest view: the top, or a stack with its title row. */
    int32_t grid = rows_of(top, columns) * p->row;
    int32_t in_stack = stack > 0 ? rows_of(stack, columns) * p->row + LAUNCHER_TITLE_H : 0;
    if (in_stack > grid)
        grid = in_stack;
    if (grid < p->row)
        grid = p->row;                  /* one row: "No apps match" fits */
    int32_t h = LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + grid + LAUNCHER_BOTTOM;
    /* (K1043) the person's most height: never under one whole row in a
     * stack (its title too), so there is always a row to scroll through */
    if (p->max_height > 0) {
        int32_t cap = p->max_height, floor = launcher_max_height_floor(p);
        if (cap < floor)
            cap = floor;
        if (h > cap)
            h = cap;
    }
    if (h > room_h)
        h = room_h;
    *out = (struct launcher_box){ .w = w, .h = h, .left_w = left, .grid_h = grid,
                                  .columns = columns, .pinned = pinned };
}
