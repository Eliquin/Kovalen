/* key_names.h - printable names of key codes ("Enter", "F5", "A"), for
 * messages and tools. Shared by the kernel and user programs. */
#ifndef LIB_KEY_NAMES_H
#define LIB_KEY_NAMES_H

#include <stdint.h>

/* The name of a key code (abi/input.h), or "?" for an unknown one. */
const char *key_name(uint16_t key);

#endif
