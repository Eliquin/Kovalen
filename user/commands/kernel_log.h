/*
 * kernel_log.h - the kernel's log as text, for the programs log and
 * crashes (G8d stage 4: the kernel shell's `log` and `crashes`). Header
 * only: each command is its own program.
 *
 * This boot's log comes from HWINFO_LOG_ENTRIES (abi/hwinfo.h, root
 * only), the records klog keeps: the boot's messages for good, later
 * ones in a ring. Each is rendered as the kernel shell rendered it,
 *
 *   [   1.234] [ WARN ] Source: text
 *                       · a detail of the message before
 *
 * The boot before's is the file fs/logkeep.c keeps on the system disk
 * (LOG_PREVIOUS_PATH says where): plain text, already in that form.
 */
#ifndef COMMANDS_KERNEL_LOG_H
#define COMMANDS_KERNEL_LOG_H

#include "command.h"

#define KERNEL_LOG_PREVIOUS_MAX (4u * 1024 * 1024)     /* read at most this much */

struct kernel_log {
    char    *text;          /* '\0'-ended lines (malloc'ed; kernel_log_free) */
    size_t   length;
    uint64_t boot_lost;     /* this boot: boot messages the history lost     */
    char     path[LOG_PATH_MAX];    /* previous: the file                    */
};

static inline void kernel_log_free(struct kernel_log *log)
{
    free(log->text);
    log->text = NULL;
    log->length = 0;
}

/* Append `n` bytes; false when out of memory. */
static inline bool kernel_log_add(struct kernel_log *log, size_t *capacity, const char *s,
                                  size_t n)
{
    if (log->length + n + 1 > *capacity) {
        size_t grown = *capacity * 2;
        while (grown < log->length + n + 1)
            grown *= 2;
        char *bigger = realloc(log->text, grown);
        if (bigger == NULL)
            return false;
        log->text = bigger;
        *capacity = grown;
    }
    memcpy(log->text + log->length, s, n);
    log->length += n;
    log->text[log->length] = '\0';
    return true;
}

static inline const char *kernel_log_tag(uint8_t level)
{
    switch (level) {
    case HWINFO_LOG_OK:   return "[  OK  ]";
    case HWINFO_LOG_WARN: return "[ WARN ]";
    case HWINFO_LOG_FAIL: return "[FAILED]";
    default:              return "[ INFO ]";
    }
}

/*
 * This boot's log into `log`; problems_only: just the warnings and
 * failures, each with the details that followed it (as `log problems`
 * always did). 0, or a negative error (-EPERM: not root).
 */
static inline int kernel_log_now(struct kernel_log *log, bool problems_only)
{
    memset(log, 0, sizeof *log);
    struct hwinfo_log_entries *batch = malloc(sizeof *batch);
    size_t capacity = 64 * 1024;
    log->text = malloc(capacity);
    if (batch == NULL || log->text == NULL) {
        free(batch);
        kernel_log_free(log);
        return -ENOMEM;
    }
    log->text[0] = '\0';
    uint64_t from = 0;
    bool showing_details = false;
    for (;;) {
        long n = hwinfo(HWINFO_LOG_ENTRIES, batch, sizeof *batch, from);
        if (n < 0) {
            free(batch);
            kernel_log_free(log);
            return (int)n;
        }
        log->boot_lost = batch->boot_lost;
        if (batch->count == 0 || batch->count > HWINFO_LOG_ENTRIES_MAX)
            break;
        for (uint32_t i = 0; i < batch->count; i++) {
            const struct hwinfo_log_entry *e = &batch->entries[i];
            if (problems_only) {
                if (e->level == HWINFO_LOG_DETAIL) {
                    if (!showing_details)
                        continue;
                } else {
                    showing_details = e->level == HWINFO_LOG_WARN ||
                                      e->level == HWINFO_LOG_FAIL;
                    if (!showing_details)
                        continue;
                }
            }
            char line[HWINFO_LOG_SOURCE + HWINFO_LOG_TEXT + 64];
            int len;
            if (e->level == HWINFO_LOG_DETAIL)
                len = snprintf(line, sizeof line, "[%4llu.%03llu]          \xC2\xB7 %s\n",
                               (unsigned long long)(e->time_ms / 1000),
                               (unsigned long long)(e->time_ms % 1000), e->text);
            else if (e->source[0] != '\0')
                len = snprintf(line, sizeof line, "[%4llu.%03llu] %s %s: %s\n",
                               (unsigned long long)(e->time_ms / 1000),
                               (unsigned long long)(e->time_ms % 1000),
                               kernel_log_tag(e->level), e->source, e->text);
            else
                len = snprintf(line, sizeof line, "[%4llu.%03llu] %s %s\n",
                               (unsigned long long)(e->time_ms / 1000),
                               (unsigned long long)(e->time_ms % 1000),
                               kernel_log_tag(e->level), e->text);
            if (len < 0)
                continue;
            if ((size_t)len >= sizeof line)
                len = (int)sizeof line - 1;
            if (!kernel_log_add(log, &capacity, line, (size_t)len)) {
                free(batch);
                kernel_log_free(log);
                return -ENOMEM;
            }
        }
        uint64_t last = batch->entries[batch->count - 1].sequence;
        /* Up to what was there when we started; and never backwards. */
        if (last + 1 >= batch->next || last + 1 <= from)
            break;
        from = last + 1;
    }
    free(batch);
    return 0;
}

/* The boot before's log file into `log` (its path in log->path). 0, or a
 * negative error: -ENOENT no system disk or no such file yet. */
static inline int kernel_log_previous(struct kernel_log *log)
{
    memset(log, 0, sizeof *log);
    int err = log_previous_path(log->path, sizeof log->path);
    if (err < 0)
        return err;
    int h = file_open(log->path, FILE_READ);
    if (h < 0)
        return h;
    size_t capacity = 64 * 1024;
    log->text = malloc(capacity);
    if (log->text == NULL) {
        handle_close(h);
        return -ENOMEM;
    }
    log->text[0] = '\0';
    char chunk[4096];
    for (;;) {
        long n = file_read(h, chunk, sizeof chunk);
        if (n < 0) {
            handle_close(h);
            kernel_log_free(log);
            return (int)n;
        }
        if (n == 0)
            break;
        /* The newest part matters most: past the cap, the oldest goes. */
        if (log->length + (size_t)n > KERNEL_LOG_PREVIOUS_MAX) {
            size_t drop = log->length + (size_t)n - KERNEL_LOG_PREVIOUS_MAX;
            if (drop > log->length)
                drop = log->length;
            memmove(log->text, log->text + drop, log->length - drop);
            log->length -= drop;
            log->text[log->length] = '\0';
        }
        if (!kernel_log_add(log, &capacity, chunk, (size_t)n)) {
            handle_close(h);
            kernel_log_free(log);
            return -ENOMEM;
        }
    }
    handle_close(h);
    /* Nothing in it may be a '\0' that ends the text early: make them '?'. */
    for (size_t i = 0; i < log->length; i++)
        if (log->text[i] == '\0')
            log->text[i] = '?';
    return 0;
}

/* The kernel's refusals and the missing log, in words. */
static inline void kernel_log_error(struct command *c, int err, bool previous)
{
    if (err == -EPERM)
        command_error(c, err, "only root reads the kernel's log ('sudo %s')", c->name);
    else if (err == -EACCES)
        command_error(c, err, "refused: an agent doesn't read the kernel's log without a "
                              "grant (docs/AGENTS.md)");
    else if (err == -ENOENT && previous)
        command_error(c, err, "no log of the boot before (no system disk, or none kept "
                              "yet)");
    else
        command_error(c, err, "can't read the kernel's log");
}

#endif
