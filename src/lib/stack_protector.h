/*
 * stack_protector.h - the kernel's stack canary (see stack_protector.c).
 */
#ifndef LIB_STACK_PROTECTOR_H
#define LIB_STACK_PROTECTOR_H

#include <stdint.h>

extern uintptr_t __stack_chk_guard;

/* Pick the secret canary. The very first thing kmain does. */
void stack_protector_init(void);

#endif
