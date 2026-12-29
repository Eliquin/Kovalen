/*
 * stack_protector.h - the kernel's stack canary (see stack_protector.c).
 */
#ifndef LIB_STACK_PROTECTOR_H
#define LIB_STACK_PROTECTOR_H

#include <stdint.h>

extern uintptr_t __stack_chk_guard;

/* Pick the secret canary. The very first thing kmain does. */
void stack_protector_init(void);

/* What the canary was made from (K887): the time-stamp counter always,
 * RDSEED and RDRAND when the processor has them and they answered. */
#define STACK_CANARY_TSC    (1u << 0)
#define STACK_CANARY_RDRAND (1u << 1)
#define STACK_CANARY_RDSEED (1u << 2)
unsigned stack_protector_sources(void);

#endif
