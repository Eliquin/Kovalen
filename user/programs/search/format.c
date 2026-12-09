/*
 * format.c - sizes, dates, ages and counts as the window and the console
 * show them (search.h).
 */
#include "search.h"
#include "lib/time.h"

void search_format_size(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%lu B", (unsigned long)bytes);
    else if (bytes < 1024 * 1024)
        snprintf(out, size, "%lu KB", (unsigned long)((bytes + 1023) / 1024));
    else if (bytes < 1024ull * 1024 * 1024)
        snprintf(out, size, "%lu.%lu MB", (unsigned long)(bytes >> 20),
                 (unsigned long)((bytes & 0xFFFFF) * 10 >> 20));
    else
        snprintf(out, size, "%lu.%lu GB", (unsigned long)(bytes >> 30),
                 (unsigned long)((bytes & 0x3FFFFFFF) * 10 >> 30));
}

void search_format_date(int64_t seconds, char *out, size_t size)
{
    if (seconds <= 0) {
        out[0] = '\0';
        return;
    }
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(out, size, "%d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

void search_format_age(int64_t seconds, char *out, size_t size)
{
    if (seconds < 60) {
        snprintf(out, size, "just now");        /* also a clock set back */
        return;
    }
    static const struct { int64_t unit; const char *name; } units[] = {
        { 86400, "day" }, { 3600, "hour" }, { 60, "minute" },
    };
    for (size_t i = 0; i < sizeof units / sizeof units[0]; i++)
        if (seconds >= units[i].unit) {
            long n = (long)(seconds / units[i].unit);
            snprintf(out, size, "%ld %s%s ago", n, units[i].name, n == 1 ? "" : "s");
            return;
        }
}

void search_format_count(size_t n, char *out, size_t size)
{
    char digits[32];
    snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    size_t len = strlen(digits), o = 0;
    for (size_t i = 0; i < len && o + 2 < size; i++) {
        if (i > 0 && (len - i) % 3 == 0)
            out[o++] = ',';
        out[o++] = digits[i];
    }
    if (size > 0)
        out[o < size ? o : size - 1] = '\0';
}
