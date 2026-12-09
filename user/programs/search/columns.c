/*
 * columns.c - the result list's column widths: pure arithmetic, so the
 * self-test checks it (app.h).
 *
 * Name, Size and Date have widths of their own; PATH takes what they
 * leave of the room. Dragging an edge moves it with the pointer: the
 * column on its left gets wider or narrower - or, for Path's own right
 * edge, the column on its right does the opposite - and Path takes up
 * the difference. No column gets narrower than its minimum, and Path
 * never goes below its own: a drag stops there.
 */
#include "app.h"

static const int32_t minimums[COL_COUNT] = { 80, 80, 50, 80 };
static const int32_t maximums[COL_COUNT] = { 2000, 4000, 400, 400 };

int32_t column_min(int column)
{
    return column >= 0 && column < COL_COUNT ? minimums[column] : 0;
}

static int32_t clamp(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void columns_fit(int32_t *w, int32_t room)
{
    if (w[COL_NAME] <= 0)
        w[COL_NAME] = room * 2 / 5;
    for (int c = 0; c < COL_COUNT; c++)
        if (c != COL_PATH)
            w[c] = clamp(w[c], minimums[c], maximums[c]);
    /* Not enough room: the others give way down to their minimums, Name
     * first (the window was made narrow; their own widths come back
     * when it is wide again only if they were saved). */
    static const int order[] = { COL_NAME, COL_DATE, COL_SIZE };
    for (int k = 0; k < 3; k++) {
        int c = order[k];
        int32_t path = room - w[COL_NAME] - w[COL_SIZE] - w[COL_DATE];
        if (path >= minimums[COL_PATH])
            break;
        int32_t give = minimums[COL_PATH] - path;
        int32_t can = w[c] - minimums[c];
        w[c] -= give < can ? give : can;
    }
    w[COL_PATH] = room - w[COL_NAME] - w[COL_SIZE] - w[COL_DATE];
    if (w[COL_PATH] < minimums[COL_PATH])
        w[COL_PATH] = minimums[COL_PATH];       /* a list wider than the window */
}

int32_t columns_x(const int32_t *w, int column)
{
    int32_t x = 0;
    for (int i = 0; i < column && i < COL_COUNT; i++)
        x += w[i];
    return x;
}

int columns_edge_at(const int32_t *w, int32_t x)
{
    for (int c = 0; c < COL_COUNT - 1; c++) {
        int32_t edge = columns_x(w, c) + w[c];
        if (x >= edge - COLUMN_GRIP && x <= edge + COLUMN_GRIP)
            return c;
    }
    return -1;
}

/* The widest `c` may get while Path keeps its minimum. */
static int32_t room_for(const int32_t *w, int c, int32_t room)
{
    int32_t others = 0;
    for (int i = 0; i < COL_COUNT; i++)
        if (i != c && i != COL_PATH)
            others += w[i];
    int32_t most = room - others - minimums[COL_PATH];
    return most < minimums[c] ? minimums[c] : most;
}

void columns_drag(int32_t *w, const int32_t *start, int edge, int32_t dx, int32_t room)
{
    if (edge < 0 || edge >= COL_COUNT - 1)
        return;
    for (int c = 0; c < COL_COUNT; c++)
        w[c] = start[c];
    /* The edge right of Path moves Size's left side: Size the other way. */
    int c = edge == COL_PATH ? COL_SIZE : edge;
    int32_t want = edge == COL_PATH ? start[c] - dx : start[c] + dx;
    int32_t most = room_for(w, c, room);
    if (most > maximums[c])
        most = maximums[c];
    w[c] = clamp(want, minimums[c], most);
    columns_fit(w, room);
}

void columns_fit_to(int32_t *w, int edge, int32_t content, int32_t room)
{
    if (edge < 0 || edge >= COL_COUNT - 1)
        return;
    if (edge == COL_PATH) {
        /* Path gets what it needs by Name giving or taking the rest. */
        int32_t path = clamp(content, minimums[COL_PATH], maximums[COL_PATH]);
        int32_t name = room - path - w[COL_SIZE] - w[COL_DATE];
        w[COL_NAME] = clamp(name, minimums[COL_NAME], maximums[COL_NAME]);
    } else {
        int32_t most = room_for(w, edge, room);
        if (most > maximums[edge])
            most = maximums[edge];
        w[edge] = clamp(content, minimums[edge], most);
    }
    columns_fit(w, room);
}
