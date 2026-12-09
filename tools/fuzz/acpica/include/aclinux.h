/*
 * aclinux.h - ACPICA's platform header for the host fuzzer
 * (tools/fuzz/acpica). The host's gcc says __linux__, so ACPICA's acenv.h
 * includes "aclinux.h"; this folder comes first on the include path, so
 * this file is found instead of the kernel's (src/drivers/acpi/include).
 *
 * The same choices as the kernel's ackovalen.h (64-bit, ACPICA's own
 * object caches, no debugger), but on the host's C library, with plain
 * pointers for locks and semaphores (fuzz_aml.c, single-threaded).
 */
#ifndef ACLINUX_FUZZ_H
#define ACLINUX_FUZZ_H

#define ACPI_MACHINE_WIDTH          64
#define COMPILER_DEPENDENT_INT64    long
#define COMPILER_DEPENDENT_UINT64   unsigned long

#define ACPI_USE_SYSTEM_CLIBRARY
#define ACPI_USE_STANDARD_HEADERS
#define ACPI_USE_DO_WHILE_0
#define ACPI_USE_LOCAL_CACHE
#define ACPI_USE_NATIVE_DIVIDE
#define ACPI_USE_NATIVE_MATH64

#define ACPI_SPINLOCK               void *
#define ACPI_SEMAPHORE              void *
#define ACPI_CPU_FLAGS              unsigned long

#define ACPI_ACQUIRE_GLOBAL_LOCK(FacsPtr, Acquired) ((Acquired) = 1)
#define ACPI_RELEASE_GLOBAL_LOCK(FacsPtr, Pending)  ((Pending) = 0)
#define ACPI_FLUSH_CPU_CACHE()

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#endif
