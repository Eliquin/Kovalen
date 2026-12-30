/*
 * ackovalen.h - ACPICA's host configuration for the Kovalen kernel.
 *
 * ACPICA (src/drivers/acpica, vendored unchanged) asks its platform
 * header which compiler, word size, C library and lock types it builds
 * for. Upstream picks that header by the compiler's target ("__linux__"
 * -> aclinux.h); our cross-less gcc says __linux__ too, so aclinux.h and
 * aclinuxex.h in this folder (found before upstream's, which we do not
 * vendor) only include this file. Nothing here is Linux.
 *
 * Choices:
 *   - 64-bit, gcc, no floating point (the kernel's flags);
 *   - the kernel's own string functions (lib/string.h) plus the few more
 *     ACPICA needs (libc.c here): ACPI_USE_SYSTEM_CLIBRARY, without the
 *     host's standard headers;
 *   - ACPICA's own object caches (ACPI_USE_LOCAL_CACHE) on kmalloc;
 *   - locks: a spinlock is a struct spinlock taken with interrupts off,
 *     a semaphore is a struct semaphore; ACPICA's mutexes are OS mutexes
 *     (ACPI_OSL_MUTEX, struct acpi_os_mutex in acpi_os.c), so the OS layer
 *     can tell ACPICA's own locks - whose "forever" waits must never be
 *     cut - from the waits AML asks for (K1053);
 *   - the Global Lock (shared with the firmware through the FACS) with
 *     the cmpxchg protocol of the ACPI specification (acpi_os.c);
 *   - no debugger, no disassembler, no debug output: errors and warnings
 *     still reach the kernel log through AcpiOsVprintf.
 */
#ifndef ACKOVALEN_H
#define ACKOVALEN_H

#define ACPI_MACHINE_WIDTH          64
#define COMPILER_DEPENDENT_INT64    long
#define COMPILER_DEPENDENT_UINT64   unsigned long

#define ACPI_USE_SYSTEM_CLIBRARY
#define ACPI_USE_DO_WHILE_0
#define ACPI_USE_LOCAL_CACHE
#define ACPI_USE_NATIVE_DIVIDE
#define ACPI_USE_NATIVE_MATH64

#define ACPI_SPINLOCK               struct spinlock *
#define ACPI_SEMAPHORE              struct semaphore *
#define ACPI_MUTEX_TYPE             ACPI_OSL_MUTEX
#define ACPI_MUTEX                  struct acpi_os_mutex *
#define ACPI_CPU_FLAGS              unsigned long

/* The Global Lock (ACPI 6.5 section 5.2.10.1), acpi_os.c. */
#define ACPI_ACQUIRE_GLOBAL_LOCK(FacsPtr, Acquired) \
    ((Acquired) = kovalen_acpi_acquire_global_lock(FacsPtr))
#define ACPI_RELEASE_GLOBAL_LOCK(FacsPtr, Pending) \
    ((Pending) = kovalen_acpi_release_global_lock(FacsPtr))

/* Only before entering S5 (hwsleep.c): write back every cache line. */
#define ACPI_FLUSH_CPU_CACHE()      __asm__ volatile("wbinvd" ::: "memory")


#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

struct spinlock;
struct semaphore;
struct acpi_os_mutex;

/* The C library ACPICA uses: the kernel's (lib/string.h) and libc.c. */
#include "lib/string.h"
char *strcpy(char *dest, const char *src);
char *strncpy(char *dest, const char *src, size_t n);
char *strcat(char *dest, const char *src);
char *strncat(char *dest, const char *src, size_t n);
unsigned long strtoul(const char *s, char **end, int base);
int   toupper(int c);
int   tolower(int c);
int   isdigit(int c);
int   isspace(int c);
int   isxdigit(int c);
int   isupper(int c);
int   islower(int c);
int   isprint(int c);
int   isalpha(int c);
int   vsnprintf(char *out, size_t size, const char *format, va_list args);
int   snprintf(char *out, size_t size, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

int kovalen_acpi_acquire_global_lock(void *facs);
int kovalen_acpi_release_global_lock(void *facs);

#endif
