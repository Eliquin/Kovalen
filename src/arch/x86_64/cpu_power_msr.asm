; =============================================================================
; cpu_power_msr.asm - the ONE `wrmsr` of the power-management code, made
;                     safe: a register the processor refuses (#GP) becomes
;                     an error the caller sees, never a panic.
;
; It works like msr_safe.asm's read (drivers/sensors/): the instruction is
; listed in the exception table (.extable), so the #GP handler (idt.c)
; continues at the fixup, which returns -EIO.
;
; NOBODY CALLS THIS BUT cpu_power_wrmsr (cpu_power.c). That function is
; the choke point the owner approved: it refuses every register but
; IA32_PM_ENABLE (0x770), IA32_HWP_REQUEST (0x774) and
; IA32_ENERGY_PERF_BIAS (0x1B0), checks CPUID says the register exists,
; and masks the value to the fields that may be set. The prototype is
; deliberately in no header: it is declared inside cpu_power.c only.
;
;   int cpu_power_msr_write_raw(uint32_t msr, uint64_t value);
;   returns 0, or -EIO (-5) if the processor refused the write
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

; The inner labels are global so the kernel test can check that the
; exception table covers the wrmsr (QEMU's software CPU ignores writes to
; registers it doesn't have instead of faulting).
global cpu_power_msr_write_raw
global cpu_power_msr_write_access
global cpu_power_msr_write_fault
cpu_power_msr_write_raw:
    mov ecx, edi                ; the register's number
    mov rax, rsi                ; edx:eax = the value
    mov rdx, rsi
    shr rdx, 32
cpu_power_msr_write_access:
    wrmsr                       ; <- may fault (#GP)
    xor eax, eax
    ret
cpu_power_msr_write_fault:
    mov eax, -EIO
    ret
EXTABLE_ENTRY cpu_power_msr_write_access, cpu_power_msr_write_fault

section .note.GNU-stack noalloc noexec nowrite progbits
