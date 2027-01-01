/*
 * sensorlog.c - logging chosen sensors to a CSV file over time (K567),
 * as Windows' Performance Monitor and HWiNFO do.
 *
 * The person ticks "Log this sensor" in a sensor's panel (Sensors page;
 * at most LOG_SENSORS_MAX, remembered in the settings as log.sensors)
 * and presses "Log" in the page's toolbar. From then on every new sample
 * the window takes (at the refresh rate) adds one row:
 *
 *   Time,Uptime (s),Processor: Package temperature (°C),Battery: Power (W)
 *   2026-12-25 14:03:01,812.250,61.000,12.345
 *
 * to ~/Documents/sysmon-log-YYYYMMDD-HHMMSS.csv. The first row names the
 * columns - each sensor's device, name and unit - so the file stands on
 * its own in a spreadsheet. Values are in the sensor's own unit with
 * three decimals (a temperature is always in °C here, whatever the
 * window shows: a log mixing units would be wrong). A sample without a
 * reading of a sensor leaves its field empty, never a made-up number.
 *
 * SAFE AND BOUNDED. The log is kept in memory (at most LOG_MAX_BYTES)
 * and the whole file is saved with file_save_atomic (docs/SAFE_SAVING.md)
 * every LOG_SAVE_MS, when logging stops, and when the window closes: a
 * power cut leaves the file as it was at the last save - every row whole,
 * never half a line. The saving runs as a kui task (main.c), so a slow
 * disk never holds the window. When the next row would pass
 * LOG_MAX_BYTES, logging stops by itself and says so: the file is never
 * cut short or rotated silently.
 *
 * Names come from the kernel and the firmware (an ACPI device's name):
 * CSV fields are quoted when they hold a comma, a quote or a line break,
 * and a field starting with = + - or @ gets a ' in front, so a
 * spreadsheet never takes a sensor's name for a formula.
 *
 * This file is pure (no system calls apart from sensorlog_save, no
 * drawing): `sysmon --selftest` feeds it made-up snapshots.
 */
#include "sysmon.h"

/* One CSV field into out at *n (cut at size; the result always ends). */
static void csv_put(char *out, size_t size, size_t *n, const char *field)
{
    bool quote = false;
    for (const char *c = field; *c != '\0'; c++)
        if (*c == ',' || *c == '"' || *c == '\n' || *c == '\r')
            quote = true;
    /* What a spreadsheet may take as a formula (OWASP's list, with the
     * tab and carriage return: audit 17, C1): a quote mark first. */
    bool formula = field[0] == '=' || field[0] == '+' || field[0] == '-' || field[0] == '@' ||
                   field[0] == '\t' || field[0] == '\r';
    char buffer[2 * 160 + 4];
    size_t k = 0;
    if (quote)
        buffer[k++] = '"';
    if (formula)
        buffer[k++] = '\'';
    for (const char *c = field; *c != '\0' && k + 3 < sizeof buffer; c++) {
        if (*c == '"')
            buffer[k++] = '"';
        buffer[k++] = (*c == '\n' || *c == '\r') ? ' ' : *c;
    }
    if (quote)
        buffer[k++] = '"';
    buffer[k] = '\0';
    if (*n < size)
        *n += strlcpy(out + *n, buffer, size - *n);
    if (*n >= size)
        *n = size - 1;
}

/* "61.000", "-0.500": a value in thousandths with three decimals. */
static void milli_text(int64_t milli, char *out, size_t size)
{
    uint64_t magnitude = milli < 0 ? (uint64_t)0 - (uint64_t)milli : (uint64_t)milli;
    snprintf(out, size, "%s%llu.%03llu", milli < 0 ? "-" : "", (unsigned long long)(magnitude / 1000),
             (unsigned long long)(magnitude % 1000));
}

static const struct sensor *find_sensor(const struct snapshot *snap, const char *key)
{
    for (uint32_t i = 0; i < snap->sensor_count && i < SENSORS_MAX; i++)
        if (strcmp(snap->sensors[i].key, key) == 0)
            return &snap->sensors[i];
    return NULL;
}

/* Append a line (with its '\n') if it fits under LOG_MAX_BYTES. */
static int append_line(struct sensor_log *log, const char *line, size_t length)
{
    if (log->length + length + 1 > LOG_MAX_BYTES)
        return -ENOSPC;
    memcpy(log->text + log->length, line, length);
    log->length += length;
    log->text[log->length++] = '\n';
    return 0;
}

bool sensorlog_key_ok(const char *key)
{
    size_t n = strlen(key);
    if (n == 0 || n >= LOG_KEY_MAX)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)key[i] <= ' ' || (unsigned char)key[i] >= 0x7F || key[i] == ',')
            return false;
    return true;
}

void sensorlog_free(struct sensor_log *log)
{
    free(log->text);
    memset(log, 0, sizeof *log);
}

int sensorlog_start(struct sensor_log *log, const char (*keys)[LOG_KEY_MAX], uint32_t count,
                    const struct snapshot *snap, const char *path)
{
    sensorlog_free(log);
    if (count == 0 || count > LOG_SENSORS_MAX || snap == NULL || path == NULL ||
        strlen(path) >= sizeof log->path)
        return -EINVAL;
    log->text = malloc(LOG_MAX_BYTES);
    if (log->text == NULL)
        return -ENOMEM;
    strlcpy(log->path, path, sizeof log->path);
    static char line[CSV_LINE_MAX];
    size_t n = 0;
    csv_put(line, sizeof line, &n, "Time");
    line[n++] = ',';
    line[n] = '\0';
    csv_put(line, sizeof line, &n, "Uptime (s)");
    for (uint32_t i = 0; i < count; i++) {
        if (!sensorlog_key_ok(keys[i])) {
            sensorlog_free(log);
            return -EINVAL;
        }
        strlcpy(log->keys[i], keys[i], LOG_KEY_MAX);
        const struct sensor *sen = find_sensor(snap, keys[i]);
        char title[160];
        if (sen == NULL) {
            snprintf(title, sizeof title, "%s", keys[i]);
        } else {
            enum unit u = sen->unit < UNIT_COUNT_ ? (enum unit)sen->unit : UNIT_NONE;
            const char *symbol = u == UNIT_CELSIUS ? "\xC2\xB0" "C" : unit_symbol(u);
            const char *group = sen->group < snap->group_count && sen->group < GROUPS_MAX
                                    ? snap->groups[sen->group].name : "";
            snprintf(title, sizeof title, "%s%s%s%s%s%s", group, group[0] ? ": " : "",
                     sen->name, symbol[0] ? " (" : "", symbol, symbol[0] ? ")" : "");
        }
        if (n + 1 < sizeof line)
            line[n++] = ',';
        line[n] = '\0';
        csv_put(line, sizeof line, &n, title);
    }
    log->count = count;
    if (append_line(log, line, n) < 0) {
        sensorlog_free(log);
        return -ENOSPC;
    }
    log->active = true;
    return 0;
}

int sensorlog_add(struct sensor_log *log, const struct snapshot *snap)
{
    if (!log->active || snap == NULL)
        return -EINVAL;
    if (snap->seq == log->last_seq)
        return 1;                       /* this sample is in already */
    static char line[CSV_LINE_MAX];
    struct date_time dt;
    time_from_unix(snap->unix_time > 0 ? snap->unix_time : 0, &dt);
    char uptime[32];
    milli_text((int64_t)snap->uptime_ms, uptime, sizeof uptime);
    size_t n = (size_t)snprintf(line, sizeof line, "%04d-%02u-%02u %02u:%02u:%02u,%s",
                                (int)dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second,
                                uptime);
    for (uint32_t i = 0; i < log->count && n + 1 < sizeof line; i++) {
        const struct sensor *sen = find_sensor(snap, log->keys[i]);
        char value[32] = "";
        if (sen != NULL && sen->valid && sen->value != VALUE_INVALID)
            milli_text(sen->value, value, sizeof value);
        n += (size_t)snprintf(line + n, sizeof line - n, ",%s", value);
    }
    if (n >= sizeof line)
        n = sizeof line - 1;
    if (append_line(log, line, n) < 0) {
        log->full = true;
        log->active = false;            /* stops by itself (main.c says so) */
        return -ENOSPC;
    }
    log->last_seq = snap->seq;
    log->rows++;
    return 0;
}

int sensorlog_save(const char *path, const char *text, size_t length)
{
    /* ~/Documents may not be there yet. */
    char folder[256];
    strlcpy(folder, path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash != NULL && slash != folder) {
        *slash = '\0';
        struct file_info info;
        if (file_stat(folder, &info) != 0) {
            int err = dir_create(folder);
            if (err < 0 && err != -EEXIST)
                return err;
        }
    }
    return file_save_atomic(path, text, length);
}

int sensorlog_default_path(char *out, size_t size, int64_t unix_time)
{
    char report[256];
    int err = report_default_path(report, sizeof report, unix_time);
    if (err < 0)
        return err;
    /* ".../sysmon-YYYYMMDD-HHMMSS.txt" -> ".../sysmon-log-YYYYMMDD-HHMMSS.csv" */
    char *name = strrchr(report, '/');
    size_t length = strlen(report);
    if (name == NULL || length < 4 || strncmp(name, "/sysmon-", 8) != 0)
        return -EINVAL;
    report[length - 4] = '\0';
    *name = '\0';
    size_t n = (size_t)snprintf(out, size, "%s/sysmon-log-%s.csv", report, name + 8);
    return n < size ? 0 : -ENAMETOOLONG;
}
