/* build_info.c - see build_info.h. */
#include "boot/build_info.h"

#ifndef KOVALEN_BUILD_DATE
#define KOVALEN_BUILD_DATE "unknown"
#endif

#ifndef KOVALEN_KERNEL_NAME
#define KOVALEN_KERNEL_NAME "Helium-0"
#endif

#ifndef KOVALEN_BUILD_COMMIT
#define KOVALEN_BUILD_COMMIT ""
#endif

const char kovalen_build_date[] = KOVALEN_BUILD_DATE;
const char kovalen_build_commit[] = KOVALEN_BUILD_COMMIT;
const char kovalen_kernel_name[] = KOVALEN_KERNEL_NAME;
