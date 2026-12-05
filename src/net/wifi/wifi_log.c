/*
 * wifi_log.c - the Wi-Fi log: a ring of text lines. See wifi_log.h.
 *
 * The ring is a plain byte array: lines are appended at `head`, and when
 * the array is full the oldest bytes are overwritten. Reading starts at
 * the first complete line after the overwritten part. One spinlock; safe
 * from any thread (not from interrupt handlers - nothing there logs).
 */
#include <stdarg.h>
#include "net/wifi/wifi_log.h"

#include "drivers/timer.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "sync/spinlock.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"

#define LINE_MAX 240

static char ring[WIFI_LOG_SIZE];
static size_t head;                     /* where the next byte goes      */
static bool wrapped;                    /* the ring has been filled once */
static struct spinlock log_lock = SPINLOCK_INIT("wifi log");

static void append(const char *text)
{
    char line[LINE_MAX + 24];
    uint64_t ms = timer_uptime_ms();
    size_t n = ksnprintf(line, sizeof line, "[%5lu.%03lu] %s\n", ms / 1000, ms % 1000, text);
    if (n >= sizeof line) {
        n = sizeof line - 1;
        line[n - 1] = '\n';
    }

    uint64_t flags = spin_lock_irqsave(&log_lock);
    for (size_t i = 0; i < n; i++) {
        ring[head++] = line[i];
        if (head == WIFI_LOG_SIZE) {
            head = 0;
            wrapped = true;
        }
    }
    spin_unlock_irqrestore(&log_lock, flags);
}

void wifi_log(enum klog_level level, const char *format, ...)
{
    char text[LINE_MAX];
    va_list args;
    va_start(args, format);
    kvsnprintf(text, sizeof text, format, args);
    va_end(args);
    static const char *const tags[] = { "ok", "info", "WARN", "FAIL", "" };
    char tagged[LINE_MAX + 8];
    ksnprintf(tagged, sizeof tagged, "%s%s%s", tags[level], level == KLOG_DETAIL ? "" : ": ",
              text);
    append(tagged);
    klog(level, "Wi-Fi: %s", text);
}

void wifi_trace(const char *format, ...)
{
    char text[LINE_MAX];
    va_list args;
    va_start(args, format);
    kvsnprintf(text, sizeof text, format, args);
    va_end(args);
    char indented[LINE_MAX + 4];
    ksnprintf(indented, sizeof indented, "  %s", text);
    append(indented);
}

void wifi_trace_hex(const char *what, const void *data, size_t size)
{
    static const char digits[] = "0123456789abcdef";
    const uint8_t *p = data;
    if (size > 64)
        size = 64;
    for (size_t off = 0; off < size; off += 32) {
        char hex[3 * 32 + 1];
        size_t n = 0;
        for (size_t i = off; i < size && i < off + 32; i++) {
            hex[n++] = digits[p[i] >> 4];
            hex[n++] = digits[p[i] & 15];
            hex[n++] = ' ';
        }
        hex[n] = '\0';
        wifi_trace("%s+%02lx: %s", what, off, hex);
    }
}

size_t wifi_log_text(char *out, size_t size)
{
    if (size == 0)
        return 0;
    uint64_t flags = spin_lock_irqsave(&log_lock);
    size_t start = wrapped ? head : 0;
    size_t total = wrapped ? WIFI_LOG_SIZE : head;
    size_t skip = 0;
    if (wrapped) {
        /* Begin at the first whole line. */
        while (skip < total && ring[(start + skip) % WIFI_LOG_SIZE] != '\n')
            skip++;
        if (skip < total)
            skip++;
    }
    size_t n = 0;
    for (size_t i = skip; i < total && n + 1 < size; i++)
        out[n++] = ring[(start + i) % WIFI_LOG_SIZE];
    out[n] = '\0';
    spin_unlock_irqrestore(&log_lock, flags);
    return n;
}

void wifi_log_clear(void)
{
    uint64_t flags = spin_lock_irqsave(&log_lock);
    head = 0;
    wrapped = false;
    spin_unlock_irqrestore(&log_lock, flags);
}

int wifi_log_save(const char *path)
{
    size_t size = WIFI_LOG_SIZE + 160 * 1024;
    char *text = kmalloc(size);
    if (text == NULL)
        return -ENOMEM;
    size_t n = (size_t)ksnprintf(text, size,
                                 "Kovalen Wi-Fi log (saved at %lu s after the start)\n"
                                 "==================================================\n",
                                 timer_uptime_ms() / 1000);
    n += wifi_log_text(text + n, size - n);
    n += (size_t)ksnprintf(text + n, size - n,
                           "\nThe kernel log\n==============\n");
    if (n < size)
        n += klog_history_text(text + n, size - n);
    if (n > size - 1)
        n = size - 1;
    struct vfs_file *file;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
    if (err == 0) {
        long written = vfs_write(file, text, n);
        if (written < 0)
            err = (int)written;
        else if ((size_t)written != n)
            err = -ENOSPC;
        vfs_close(file);
        vfs_sync_all();
    }
    kfree(text);
    return err;
}
