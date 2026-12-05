; =============================================================================
; msr_safe.asm - read a model-specific register that MIGHT not exist,
;                without crashing.
;
; A processor answers `rdmsr` for a register it does not have with a
; general protection fault (#GP). In the kernel that would be a panic. The
; System Monitor's sensors (cpu_sensors.c) only read registers that CPUID
; says exist - but a virtual machine may say "this CPU model" and still
; refuse the model's registers, and firmware can switch some off. So the
; read goes through the same exception table as probe.asm uses for memory
; that may fault: if `rdmsr` faults, the #GP handler (idt.c) finds this
; instruction in .extable and continues at the fixup, which returns -EIO.
;
; C prototype (msr_safe.h):
;   int msr_read_safe(uint32_t msr, uint64_t *value_out);
;   returns 0 and the value, or -EIO (-5) if the processor refused it
;
; There is deliberately no msr_write_safe: the sensors never write.
; =============================================================================

bits 64

%define EIO 5

%macro EXTABLE_ENTRY 2
    section .extable
    align 8
    dq %1, %2
    section .text
%endmacro

section .text

; The two inner labels are global so the kernel test can check that the
; exception table really covers the rdmsr (QEMU's software CPU answers 0
; for unknown registers instead of faulting, so a fault can't be caused
; on demand there).
global msr_read_safe
global msr_read_safe_access
global msr_read_safe_fault
msr_read_safe:
    mov ecx, edi                ; the register's number
msr_read_safe_access:
    rdmsr                       ; <- may fault (#GP): edx:eax = value
    shl rdx, 32
    or  rax, rdx
    mov [rsi], rax
    xor eax, eax
    ret
msr_read_safe_fault:
    mov eax, -EIO
    ret
EXTABLE_ENTRY msr_read_safe_access, msr_read_safe_fault

section .note.GNU-stack noalloc noexec nowrite progbits
