; =============================================================================
; context_switch.asm - the heart of multitasking, in 17 instructions.
;
; void context_switch(uint64_t *save_rsp, uint64_t load_rsp);
;
; Called by schedule_locked() (sched/sched.c) to stop running one thread
; and continue another. It looks like an ordinary function call, but it
; RETURNS INTO A DIFFERENT THREAD: the "ret" at the end pops a return
; address from the NEW thread's stack, so execution continues wherever
; that thread was when it called context_switch() itself - long ago, from
; its point of view (back in schedule_locked, which then calls
; finish_switch).
;
; WHAT MUST BE SAVED HERE?
; A thread's kernel state is its registers and its stack. The stack stays
; where it is in memory, so we only need to remember the stack POINTER.
; For registers, the C calling convention helps: a function may destroy
; rax, rcx, rdx, rsi, rdi, r8-r11 ("caller-saved") - the C code that calls
; us already expects them to be garbage afterwards. Only rbx, rbp and
; r12-r15 ("callee-saved") must survive a call - and RFLAGS (see below).
; So:
;   1. push RFLAGS and the six callee-saved registers onto the OLD
;      thread's stack
;   2. store rsp in *save_rsp (the old thread's descriptor, saved_rsp)
;   3. load rsp from load_rsp: we are now on the NEW thread's stack
;   4. pop that thread's six registers and RFLAGS (pushed when IT was
;      switched out)
;   5. ret - into the new thread
;
; A brand-new thread has never run, so thread_allocate() (sched.c) builds
; a stack that looks as if it had been switched out: six zero registers,
; RFLAGS = 0x2 (interrupts off) and a "return address" pointing at
; thread_start, which finishes the switch like any other.
;
; WHAT IS SAVED ELSEWHERE
; - A program's user registers are in its interrupt frame at the top of
;   its kernel stack (interrupts.asm, user_entry.asm): they stay there.
; - The FPU/SSE/AVX registers (programs use them, the kernel doesn't) are
;   saved and loaded by switch_hardware (sched.c, arch/x86_64/fpu.c)
;   before this runs, as are CR3, the TSS's RSP0 and the FS base.
;
; Interrupts are OFF during the switch (schedule_locked requires it), and
; the run queue's lock stays held across it - taken by the old thread,
; released by the new one in finish_switch (sched.c, the switch protocol)
; - so no interrupt and no other CPU can see a half-switched state.
; =============================================================================

bits 64
section .text

global context_switch
context_switch:
    ; RFLAGS belongs to the thread too. Without this, flags set in one
    ; thread leak into the next: AC (set inside a user-copy window that a
    ; timer interrupt preempted) would switch SMAP off for whichever thread
    ; runs next. IF is 0 here in every thread (schedule() requires it), so
    ; restoring the flags can't enable interrupts early.
    pushfq
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15

    mov [rdi], rsp          ; old thread: remember where its stack is
    mov rsp, rsi            ; new thread: switch to its stack

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    popfq
    ret                     ; continue the new thread

section .note.GNU-stack noalloc noexec nowrite progbits
