/* build_info.c - see build_info.h. */
#include "boot/build_info.h"

#ifndef LEARNOS_BUILD_DATE
#define LEARNOS_BUILD_DATE "unknown"
#endif

#ifndef LEARNOS_KERNEL_NAME
#define LEARNOS_KERNEL_NAME "Helium-0"
#endif

const char learnos_build_date[] = LEARNOS_BUILD_DATE;
const char learnos_kernel_name[] = LEARNOS_KERNEL_NAME;
