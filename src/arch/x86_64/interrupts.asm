; =============================================================================
; interrupts.asm - the first code that runs when an interrupt happens.
;
; WHAT IS AN INTERRUPT?
; Something that makes the CPU stop what it is doing, run a special function
; (a "handler"), and then go back to exactly where it was. Three kinds:
;   - EXCEPTIONS  the CPU itself hit a problem: divide by zero, bad memory
;                 access ("page fault"), invalid instruction, ... (0-31)
;   - HARDWARE    a device wants attention: a key was pressed, the timer
;                 ticked, ... We map these to numbers 32-47 (see pic.c)
;   - SOFTWARE    a program asks for it with the "int N" instruction
;
; WHY ASSEMBLY?
; When the CPU jumps to a handler, it only saves a few things (where it was,
; the flags, the stack). Every other register (rax, rbx, ...) still holds the
; interrupted code's values. We must save ALL of them before running any C
; code, and restore them all afterwards - otherwise the interrupted code would
; find its registers scrambled. C cannot do this, so we use assembly.
;
; The plan:
;   1. Tiny "stubs", one per interrupt number. Each one pushes the
;      interrupt number on the stack, then jumps to the common code.
;   2. The common code saves all registers, calls the C function
;      interrupt_handler() (in idt.c), restores the registers, and returns
;      with "iretq" (interrupt return).
;
; THE GS REGISTER (see percpu.h)
; In the kernel, GS points at this CPU's struct cpu; in a user program it
; is the program's. An interrupt that arrives while a PROGRAM runs must
; start with `swapgs` (and the return to the program end with one): the
; saved CS tells which case it is - its low two bits are the privilege
; level the CPU was running at.
;
; Three vectors can't trust CS: NMI, double fault and machine check. They
; can arrive anywhere, even between a `syscall` and the `swapgs` right
; after it (kernel CS, but still the program's GS). They are "paranoid":
; they read the GS base itself (a kernel pointer has its top bit set) and
; swap only if it isn't the kernel's. Double fault and machine check never
; return (idt.c reports and stops). An NMI may: the watchdog's question to
; a CPU stuck with interrupts off (K127) is answered and the CPU goes back
; to what it was doing - swapping GS back only if the entry swapped it.
; =============================================================================

bits 64

extern smap_enabled            ; user_mode.c: true once SMAP is on

extern interrupt_handler        ; the C function in idt.c
extern nmi_exit_window_test     ; idt.c: its test's switch (a byte)
extern spec_verw_on_return      ; spec.c: VERW on the way back to a program
extern verw_selector            ; spec.c: its operand

%define MSR_GS_BASE 0xC0000101
%define VECTOR_STUB_COUNT 240  ; vectors.h

; -----------------------------------------------------------------------------
; Some exceptions make the CPU push an extra "error code" (e.g. a page fault
; says WHY the memory access failed). Others don't. To make every interrupt
; look the same to our C code, the stubs for the others push a fake 0.
; -----------------------------------------------------------------------------

; Stub for an interrupt WITHOUT an error code from the CPU.
%macro STUB_NO_ERROR 1
isr_stub_%1:
    push 0                      ; fake error code
    push %1                     ; interrupt number
    jmp interrupt_common
%endmacro

; Stub for an interrupt WITH an error code (the CPU already pushed it).
%macro STUB_WITH_ERROR 1
isr_stub_%1:
    push %1                     ; interrupt number
    jmp interrupt_common
%endmacro

; The paranoid ones (see the top): NMI, double fault, machine check.
%macro STUB_PARANOID_NO_ERROR 1
isr_stub_%1:
    push 0
    push %1
    jmp interrupt_paranoid
%endmacro

%macro STUB_PARANOID_WITH_ERROR 1
isr_stub_%1:
    push %1
    jmp interrupt_paranoid
%endmacro

section .text

; The CPU exceptions 0-31. These numbers are fixed by Intel/AMD.
STUB_NO_ERROR   0               ; divide by zero
STUB_NO_ERROR   1               ; debug
STUB_PARANOID_NO_ERROR   2      ; non-maskable interrupt
STUB_NO_ERROR   3               ; breakpoint
STUB_NO_ERROR   4               ; overflow
STUB_NO_ERROR   5               ; bound range exceeded
STUB_NO_ERROR   6               ; invalid opcode (unknown instruction)
STUB_NO_ERROR   7               ; device not available
STUB_PARANOID_WITH_ERROR 8      ; double fault
STUB_NO_ERROR   9               ; (old, unused)
STUB_WITH_ERROR 10              ; invalid TSS
STUB_WITH_ERROR 11              ; segment not present
STUB_WITH_ERROR 12              ; stack-segment fault
STUB_WITH_ERROR 13              ; general protection fault
STUB_WITH_ERROR 14              ; page fault
STUB_NO_ERROR   15              ; (reserved)
STUB_NO_ERROR   16              ; x87 floating point error
STUB_WITH_ERROR 17              ; alignment check
STUB_PARANOID_NO_ERROR   18     ; machine check (hardware failure)
STUB_NO_ERROR   19              ; SIMD floating point error
STUB_NO_ERROR   20              ; virtualization exception
STUB_WITH_ERROR 21              ; control protection exception
STUB_NO_ERROR   22              ; (reserved)
STUB_NO_ERROR   23              ; (reserved)
STUB_NO_ERROR   24              ; (reserved)
STUB_NO_ERROR   25              ; (reserved)
STUB_NO_ERROR   26              ; (reserved)
STUB_NO_ERROR   27              ; (reserved)
STUB_NO_ERROR   28              ; hypervisor injection exception
STUB_WITH_ERROR 29              ; VMM communication exception
STUB_WITH_ERROR 30              ; security exception
STUB_NO_ERROR   31              ; (reserved)

; Hardware interrupts (IRQ 0-15), moved to numbers 32-47 by pic.c, then
; the local APIC's own vectors 48-50, then (after a few unused ones) the
; vectors handed out to message-signalled interrupts, 64-239 (vectors.h).
%assign i 32
%rep VECTOR_STUB_COUNT - 32
    STUB_NO_ERROR i
    %assign i i+1
%endrep

; The local APIC's spurious vector (255): it needs no EOI and no work, and
; touches no register - just return. (From user mode it still arrives
; through the normal path, so it stays simple: through the common code.)
global isr_stub_spurious
isr_stub_spurious:
    push 0
    push 255
    jmp interrupt_common

; -----------------------------------------------------------------------------
; The common part. When we get here, the stack looks like this (it grows
; DOWN, so the last thing pushed is at the lowest address, at the top here):
;
;     interrupt number      <- pushed by our stub
;     error code            <- pushed by the CPU or our stub
;     rip                   <- where the interrupted code was  \
;     cs                                                       |  pushed
;     rflags                <- CPU flags                       |  by the
;     rsp                   <- the interrupted code's stack    |  CPU
;     ss                                                       /
; -----------------------------------------------------------------------------
interrupt_common:
    ; From a user program? Then take the kernel's GS (see the top). The
    ; saved CS is at rsp + 24 (above the vector and the error code).
    test byte [rsp + 24], 3
    jz .from_kernel
    swapgs
    jmp .gs_settled
.from_kernel:
    ; Ring 0 - but one ring-0 place runs on the PROGRAM's GS: the iretq
    ; back to a program, after interrupt_return's swapgs. If THAT iretq
    ; faults (a non-canonical return address, K872), the fault arrives
    ; here with a kernel CS and the program's GS: take the kernel's, and
    ; idt.c turns the fault into the program's own (idt_bad_iret_fixups).
    ; (Linux's error_entry compares the fault RIP with its iretq the same
    ; way.) rax is the only register used, and given back before the
    ; frame is built; pop leaves the flags of the compare alone.
    push rax
    lea rax, [rel iretq_to_user]
    cmp [rsp + 24], rax         ; the saved RIP (one word deeper now)
    pop rax
    jne .gs_settled
    swapgs
.gs_settled:
    ; Both ways join here: nothing below may be guessed before the test
    ; above is settled, or a load through GS could run speculatively with
    ; the wrong GS (SWAPGS speculation, CVE-2019-1125; spec.h).
    lfence
    ; Save every general-purpose register. The order here must match
    ; "struct interrupt_frame" in idt.h (reversed, because the stack grows
    ; downwards: r15 is pushed last, so it ends up FIRST in the struct).
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; Clear the "direction flag": the C compiler assumes it is 0.
    cld
    ; And AC: an interrupt gate does NOT clear it, so a program that set it
    ; (popf works in ring 3), or a user-copy window that was interrupted,
    ; would leave SMAP switched off in the handler. clac exists only on
    ; CPUs with SMAP (it is #UD otherwise), hence the flag test.
    cmp byte [rel smap_enabled], 0
    je .ac_clear
    clac
.ac_clear:

    ; Call interrupt_handler(frame). In 64-bit C calling rules, the first
    ; argument goes in register rdi. Our frame starts at the current stack
    ; pointer, so we pass rsp.
    mov rdi, rsp
    call interrupt_handler

    ; Restore all registers, in the exact reverse order. System calls
    ; (user_entry.asm) build the same frame and also return through here.
global interrupt_return
interrupt_return:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    ; Remove the interrupt number and error code (2 x 8 bytes).
    add rsp, 16

    ; Back to a user program? Then give it its GS back. (The saved CS is
    ; now at rsp + 8, above the saved rip.)
    test byte [rsp + 8], 3
    jz iretq_to_kernel
    ; Empty the CPU's buffers before a program runs again, where it is
    ; affected by MDS or MMIO stale data (spec.c decides; the registers are
    ; all the program's already, so only flags are touched - and iretq
    ; puts those back).
    cmp byte [rel spec_verw_on_return], 0
    je .no_verw
    verw [rel verw_selector]
.no_verw:
    swapgs
    ; Return to the program. iretq pops rip, cs, rflags, rsp, ss. Every
    ; return to a program passes this one iretq (user_enter's first jump
    ; and system calls too), and it runs on the program's GS: a fault on
    ; it is recognised by its address (interrupt_common, K872). (The
    ; paranoid exit below returns only to where an NMI found a program
    ; running - an address the CPU was executing, canonical by nature.)
global iretq_to_user
iretq_to_user:
    iretq
iretq_to_kernel:
    ; Return to interrupted kernel code (kernel GS all along).
    iretq

; -----------------------------------------------------------------------------
; The paranoid entry (NMI, double fault, machine check): see the top.
; -----------------------------------------------------------------------------
interrupt_paranoid:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    cld

    ; Is GS the kernel's? Kernel addresses have their top bit set, so the
    ; high half of the base (edx after rdmsr) is negative.
    ; r12 (saved above, and kept by C calls) remembers whether we swapped.
    mov ecx, MSR_GS_BASE
    rdmsr
    xor r12d, r12d
    test edx, edx
    js .kernel_gs
    swapgs
    mov r12d, 1
.kernel_gs:
    lfence                      ; as in interrupt_common: the test settled first
    cmp byte [rel smap_enabled], 0
    je .ac_clear
    clac
.ac_clear:
    mov rdi, rsp
    call interrupt_handler
    ; Back here only from an NMI that was handled (watchdog_nmi): restore
    ; GS as it was, then everything else, and return.
    ; A first NMI returns its CPU's nmi_depth in rax, dropped only now
    ; (idt.c, NESTED NMIS): from here to the iretq its frame is still on
    ; its stack, and an NMI that comes in this stretch (NMIs are let in
    ; again if the handler had a fault fixed up) is told by its return
    ; address, nmi_exit_window..nmi_exit_window_end, and kept off it.
    test rax, rax
    jz nmi_exit_window
    dec dword [rax]
global nmi_exit_window
nmi_exit_window:
    ; The test of that stretch (idt.c, idt_nmi_exit_window_test): an
    ; iretq to the next instruction, which lets in the NMI the test left
    ; waiting - so it arrives exactly here.
    cmp byte [rel nmi_exit_window_test], 0
    je .window_tested
    mov byte [rel nmi_exit_window_test], 0
    mov rax, rsp
    mov rcx, ss
    push rcx
    push rax
    pushfq
    mov rcx, cs
    push rcx
    lea rcx, [rel .window_tested]
    push rcx
    iretq
.window_tested:
    test r12d, r12d
    jz .gs_restored
    swapgs
.gs_restored:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    ; Back to a program (r12 said GS was its own): empty the buffers the
    ; handler's data went through, as on interrupt_return (spec.h). r12
    ; is popped already, so the frame's CS says where we return to.
    test byte [rsp + 24], 3     ; CS of the hardware frame (after the 16 popped)
    jz .paranoid_out
    add rsp, 16
    cmp byte [rel spec_verw_on_return], 0
    je .paranoid_iret
    verw [rel verw_selector]
.paranoid_iret:
    iretq
.paranoid_out:
    add rsp, 16
    iretq
global nmi_exit_window_end
nmi_exit_window_end:

; -----------------------------------------------------------------------------
; A table with the address of every stub, so idt.c can fill in the IDT with
; a simple loop instead of writing one line per vector.
; -----------------------------------------------------------------------------
section .rodata
global isr_stub_table
isr_stub_table:
%assign i 0
%rep VECTOR_STUB_COUNT
    dq isr_stub_ %+ i
    %assign i i+1
%endrep

; Tell the linker this file does not need an executable stack.
section .note.GNU-stack noalloc noexec nowrite progbits
