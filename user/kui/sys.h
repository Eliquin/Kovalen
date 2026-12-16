/*
 * sys.h - the C library under Kovalen UI, wherever it is built.
 *
 * kui is compiled three ways: into Kovalen's native user library, into
 * the musl bridge (ported programs, Lua, C# later: TOOLKIT.md section 4),
 * and for the build machine's tests and fuzzers (KUI_HOST: tests/host,
 * tools/fuzz/kui). Only the core's own files include this; programs
 * include kui/kui.h. (The same pattern as user/lib/settings_internal.h.)
 */
#ifndef KUI_SYS_H
#define KUI_SYS_H

#ifdef KUI_HOST
#  include <stdarg.h>
#  include <stdint.h>
#  include <stddef.h>
#  include <stdbool.h>
#  include <string.h>
#  include <stdlib.h>
#  include <stdio.h>
#  include <errno.h>
#else
#  include "kovalen.h"
#endif

#endif
