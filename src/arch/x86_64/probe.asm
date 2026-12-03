; =============================================================================
; probe.asm - read or write memory that MIGHT not be accessible, without
;             crashing.
;
; THE PROBLEM
; Sometimes the kernel must touch an address it doesn't fully trust: a
; pointer given by a user program (Stage 4), or - in our tests - a page we
; EXPECT to be protected. A normal read would cause a page fault, and in the
; kernel a page fault means panic.
;
; THE TRICK: an "exception table"
; For each instruction that is allowed to fault, we write down two
; addresses in a special section (.extable):
;     the address of the risky instruction
;     the address of a "fixup" to jump to if it faults
; When a page fault or protection fault happens in the kernel, the exception
; handler (idt.c) first looks up the faulting address in this table. If it is
; there, instead of panicking it changes the saved RIP to the fixup address
; and returns. The fixup then returns -EFAULT to the caller. Linux uses
; exactly this mechanism for copy_from_user().
;
; C prototypes (see probe.h):
;   int probe_read_u64(const void *address, uint64_t *value_out);
;   int probe_write_u64(void *address, uint64_t value);
;   (return 0 on success, -EFAULT (-14) if the access faulted)
; =============================================================================

bits 64

%define EFAULT 14

; Record "if the instruction at %1 faults, continue at %2".
%macro EXTABLE_ENTRY 2
    section .extable
    align 8
    dq %1, %2
    section .text
%endmacro

section .text

global probe_read_u64
probe_read_u64:
.access:
    mov rax, [rdi]              ; <- may fault: rdi = address
    mov [rsi], rax              ; store the result for the caller
    xor eax, eax                ; return 0
    ret
.fault:
    mov eax, -EFAULT            ; return -EFAULT
    ret
EXTABLE_ENTRY probe_read_u64.access, probe_read_u64.fault

global probe_write_u64
probe_write_u64:
.access:
    mov [rdi], rsi              ; <- may fault: write value (rsi) to address
    xor eax, eax
    ret
.fault:
    mov eax, -EFAULT
    ret
EXTABLE_ENTRY probe_write_u64.access, probe_write_u64.fault

; Tell the linker this file does not need an executable stack.
section .note.GNU-stack noalloc noexec nowrite progbits
