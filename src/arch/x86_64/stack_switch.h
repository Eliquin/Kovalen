/*
 * stack_switch.h - move onto a new stack and continue in a function there.
 * Implemented in stack_switch.asm, where the reasons are explained: the
 * compiler must not be in the middle of a C function when rsp changes.
 */
#ifndef ARCH_X86_64_STACK_SWITCH_H
#define ARCH_X86_64_STACK_SWITCH_H

#include <stdint.h>

/*
 * Make `stack_top` (16-byte aligned: the address just ABOVE the stack's
 * highest byte) the stack, set rbp = 0 (the end of stack traces) and call
 * `function`, which must never return. Nothing on the caller's stack is
 * used again. A misaligned top or a returning function crash with an
 * "invalid opcode" report rather than going on wrongly.
 */
__attribute__((noreturn))
void stack_switch_and_call(uint64_t stack_top, void (*function)(void));

#endif
