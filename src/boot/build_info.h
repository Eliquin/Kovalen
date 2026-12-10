/*
 * build_info.h - when this kernel was built, for the boot screen and `info`.
 *
 * The GNUmakefile passes the date in when it compiles build_info.c, and
 * recompiles that file whenever any other part of the kernel changed - so
 * the date is the date of the last real change, and an unchanged tree
 * still builds nothing.
 */
#ifndef BOOT_BUILD_INFO_H
#define BOOT_BUILD_INFO_H

/* "2026-12-03 21:45 UTC", or "unknown" if built without the makefile. */
extern const char kovalen_build_date[];

/* The kernel's name: an element of the periodic table and the number of
 * commits, "Helium-166" (GNUmakefile, KERNEL_ELEMENT). "Helium-0" if
 * built without git. */
extern const char kovalen_kernel_name[];

/* The commit it was built from: "15b621f", "15b621f+" if built with
 * uncommitted changes, "" if built without git (GNUmakefile,
 * KERNEL_COMMIT). */
extern const char kovalen_build_commit[];

#endif
