/*
 * aclinux.h - NOT Linux: ACPICA's platform header picks "aclinux.h"
 * because the kernel's gcc defines __linux__ (it is the host's compiler,
 * run freestanding). Upstream's file is not vendored; this one stands in
 * for it and gives Kovalen's configuration. See ackovalen.h.
 */
#include "ackovalen.h"
