/*
 * wifi_log.h - the Wi-Fi log: every step of the driver and the station,
 * in detail, for finding out where it stops on real hardware.
 *
 * WHY A LOG OF ITS OWN
 * A Wi-Fi card is brought up in dozens of steps (power, firmware sections,
 * "alive", calibration, regulatory, scan, authentication, association,
 * the key handshake, DHCP), and the first time it runs on a new laptop
 * nobody can watch with a debugger. So each step writes what it did and
 * what the hardware answered - register values, firmware versions, status
 * codes - here. The kernel log (`log`) would be flooded by that and is
 * small, so:
 *   wifi_log()    a milestone or a problem: goes to the kernel log too
 *                 (and the screen during the boot), and to this log;
 *   wifi_trace()  a detail: only this log.
 * `wifi log` shows it; `wifi log save FILE` writes it, followed by the
 * whole kernel log, to a file - to a USB stick, to send back.
 *
 * The log never contains a passphrase or a key.
 */
#ifndef NET_WIFI_WIFI_LOG_H
#define NET_WIFI_WIFI_LOG_H

#include <stddef.h>
#include <stdint.h>
#include "lib/klog.h"

#define WIFI_LOG_SIZE  (64 * 1024)      /* bytes kept; the oldest lines go */

void wifi_log(enum klog_level level, const char *format, ...) KPRINTF_FORMAT(2, 3);
void wifi_trace(const char *format, ...) KPRINTF_FORMAT(1, 2);

/* A hex dump of `size` bytes (at most 64), as trace lines. */
void wifi_trace_hex(const char *what, const void *data, size_t size);

/* The log as text, oldest line first, into out[size] ('\0'-terminated).
 * Returns the length (without the '\0'). */
size_t wifi_log_text(char *out, size_t size);

/* Write the Wi-Fi log and then the kernel log to `path` (as the calling
 * thread's user). 0 or an error. */
int wifi_log_save(const char *path);

/* Forget everything logged so far (tests). */
void wifi_log_clear(void);

#endif
