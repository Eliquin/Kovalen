/*
 * abi/security_app.h - the part of SYS_SECURITY (abi/security.h) any
 * program may call: the operations documented there as "anyone" (and the
 * person's SECURITY_RANDOM_FOLD), their numbers, limits and structures.
 *
 * Split out of abi/security.h (audit 14) so the app interface freezer
 * (tools/app_interface.py) locks them: an app in Kovalen-apps that shows
 * the security status, lists the installed apps or checks one, explains
 * a refusal before trying (SECURITY_CHECK_EXEC) or files a report is
 * built with these numbers and layouts, and a kernel that moved one would
 * break it unseen. Root's, the security service's and the system's own
 * operations stay in abi/security.h, which includes this header; their
 * meaning, and every operation's, is documented there.
 */
#ifndef ABI_SECURITY_APP_H
#define ABI_SECURITY_APP_H

#include <stdint.h>
#include "abi/file.h"

#define SECURITY_STATUS         0u      /* anyone                           */
#define SECURITY_PLACES         1u      /* anyone                           */
#define SECURITY_CHECK_EXEC     4u      /* anyone                           */
#define SECURITY_REPORT         6u      /* anyone                           */
#define SECURITY_APP_LIST       11u     /* anyone                           */
#define SECURITY_APP_CHECK      12u     /* anyone                           */
#define SECURITY_APP_CHECK_MAX  (64u * 1024)    /* bytes of lines, at most */
#define SECURITY_RANDOM_FOLD    18u     /* the person's randomness, folded in now */

/* SECURITY_ALLOW flags, as SECURITY_PLACES shows them. */
#define SECURITY_ALLOW_REMOVABLE  (1u << 0)     /* yes, it is a USB stick   */

#define SECURITY_PLACES_MAX       16
#define SECURITY_REPORTS_PER_SECOND 10
#define SECURITY_REPORT_BURST     10             /* per account, at once     */
#define SECURITY_REPORT_REFILL_MS 6000           /* then one per 6 s (10/min) */
#define SECURITY_REPORT_MAX       96             /* bytes, with the '\0'    */

/* One allowed place. /bin is not in the list: it is always trusted. */
struct security_place {
    char     path[FILE_PATH_MAX];
    char     device[16];            /* the disk ("sata0p1", "usb0"); ""
                                     * for a file system in memory      */
    uint32_t flags;                 /* SECURITY_ALLOW_*                 */
    uint32_t volume;                /* the volume's serial number (FAT,
                                     * exFAT, NTFS boot sector) when it
                                     * was allowed: another stick in the
                                     * same slot doesn't match. 0: none
                                     * (memory, or a place saved before
                                     * this was kept - matched by name) */
};
_Static_assert(sizeof(struct security_place) == 280, "struct security_place is ABI");

/* SECURITY_APP_LIST: the most apps that can be installed (K224: 32
 * before), so a program asking for the list can hold all of them. */
#define SECURITY_APPS_MAX       128
struct security_app {
    char name[40];                  /* the folder in /InstalledApps     */
    char gen[24];                   /* which install (16 hex digits)    */
    char program[128];              /* its program, inside the folder   */
    char path[FILE_PATH_MAX];       /* "/InstalledApps/NAME"            */
};
_Static_assert(sizeof(struct security_app) == 448, "struct security_app is ABI");

/* SECURITY_STATUS. */
#define SECURITY_STATUS_SERVICE_RUNNING  (1u << 0)  /* securityk is up       */
#define SECURITY_STATUS_SERVICE_FAILED   (1u << 1)  /* it crashed too often:
                                                     * the kernel does its
                                                     * work (fail-safe)    */
#define SECURITY_STATUS_EXEC_OPEN        (1u << 2)  /* booted with
                                                     * execpolicy=off      */
#define SECURITY_STATUS_STORE            (1u << 3)  /* a system disk keeps the
                                                     * accounts, policy, log */
#define SECURITY_STATUS_DEFAULT_ROOT     (1u << 4)  /* root's password is the
                                                     * built-in one - told
                                                     * only to root and the
                                                     * person logged in
                                                     * (K889): never set for
                                                     * an agent or another
                                                     * account's program   */
struct security_status {
    uint32_t flags;
    uint32_t places;                /* allowed places (besides /bin)    */
    int64_t  service_pid;           /* 0: not running                   */
    uint32_t service_restarts;      /* since boot                       */
    uint32_t exec_refused;          /* programs refused since boot      */
    uint64_t last_event;            /* seq of the newest event          */
    char     store[FILE_PATH_MAX];  /* "/disk/Kovalen/System", or ""    */
};
_Static_assert(sizeof(struct security_status) == 288, "struct security_status is ABI");

#endif
