/*
 * model.c - the Calendar app's arithmetic, apart from drawing so the
 * self-test can check it: the week a day is in, the arrows' steps,
 * snapping and moving a dragged event, and search matching.
 */
#include "calapp.h"

struct cal_date calapp_week_start(struct cal_date d)
{
    return cal_add_days(d, -(cal_weekday(d) - 1));
}

struct cal_date calapp_step(struct cal_date d, enum view v, int n)
{
    switch (v) {
    case VIEW_MONTH: return cal_add_months(d, n);
    case VIEW_WEEK:  return cal_add_days(d, (int64_t)n * 7);
    case VIEW_DAY:
    default:         return cal_add_days(d, n);
    }
}

int calapp_snap(int minutes)
{
    /* Round to the nearest 15 (a half rounds up), below zero too. */
    int q = minutes >= 0 ? (minutes + 7) / 15 : -((-minutes + 7) / 15);
    return q * 15;
}

void calapp_move(struct cal_event *e, struct cal_date day, int start)
{
    e->date = day;
    if (e->start == CAL_ALL_DAY)
        return;
    int length = e->end - e->start;
    if (start < 0)
        start = 0;
    if (start + length > 1440)
        start = 1440 - length;
    e->start = (int16_t)start;
    e->end = (int16_t)(start + length);
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool contains(const char *text, const char *word)
{
    size_t n = strlen(word);
    if (n == 0)
        return true;
    for (const char *p = text; *p != '\0'; p++) {
        size_t i = 0;
        while (i < n && p[i] != '\0' && lower(p[i]) == lower(word[i]))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

bool calapp_matches(const struct cal_event *e, const char *query)
{
    return contains(e->title, query) || contains(e->place, query) || contains(e->notes, query);
}
