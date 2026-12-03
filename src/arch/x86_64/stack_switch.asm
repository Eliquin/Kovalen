; =============================================================================
; stack_switch.asm - leave the bootloader's stack for good.
;
; C prototype (see stack_switch.h):
;   __attribute__((noreturn))
;   void stack_switch_and_call(uint64_t stack_top, void (*function)(void));
;
; WHY IN ASSEMBLY
; Changing rsp in the middle of a C function pulls the floor from under the
; compiler: it may keep local variables, spilled registers or the function
; pointer itself on the OLD stack, address them relative to rsp, or expect
; rbp to still describe its frame. Inline assembly can only hope the
; compiler made no such assumption. Here there is no compiler: we know
; exactly which registers hold what, so the switch is easy to check.
;
; WHAT IT DOES
;   1. checks the new stack top is 16-byte aligned (the x86-64 System V ABI
;      requires rsp % 16 == 0 right BEFORE a call; the call then pushes the
;      8-byte return address, so the callee starts with rsp % 16 == 8 -
;      exactly what compiled code expects). A misaligned stack would make
;      SSE instructions fault much later, far from the cause: we stop
;      immediately instead (ud2 -> an "invalid opcode" crash report here).
;   2. moves onto the new stack and sets rbp = 0, which ends the frame-
;      pointer chain: stack traces stop cleanly at the first function.
;   3. calls `function`. The call pushes a return address on the new stack,
;      so the callee's frame looks like any other and is traced normally.
;   4. `function` must never return. If it does anyway, ud2 crashes with a
;      report instead of running off into whatever follows in memory.
;
; Interrupts may be on or off; nothing here cares. The old stack is never
; touched again, so the caller may free (reclaim) it afterwards.
; =============================================================================

bits 64

section .text

global stack_switch_and_call
stack_switch_and_call:
    ; rdi = stack_top, rsi = function (System V: first two arguments)
    test dil, 15                ; is stack_top a multiple of 16?
    jnz .misaligned
    mov rsp, rdi                ; from here on: the new stack
    xor ebp, ebp                ; end of the stack-trace chain
    call rsi                    ; never returns...
    ud2                         ; ...but if it does, crash loudly here
.misaligned:
    ud2                         ; a kernel bug: the caller computed a bad top

; No executable stack needed (keeps the linker from asking for one).
section .note.GNU-stack noalloc noexec nowrite progbits
