; =============================================================================
; ap_entry.asm - where a newly started CPU enters the kernel (see smp.c).
;
; Limine jumps here, on each CPU we started, with:
;   rdi = this CPU's struct limine_smp_info (in the bootloader's memory)
;   64-bit mode, interrupts off, the BOOTLOADER's page tables and a small
;   stack of the bootloader's.
; Both of those are in memory the kernel will give back soon, so the very
; first steps move to the kernel's: its page tables, and this CPU's own
; stack (prepared by smp.c in its struct cpu). Then C takes over.
; =============================================================================

bits 64

%define INFO_EXTRA_ARGUMENT  24     ; offset in struct limine_smp_info
%define PERCPU_BOOT_STACK    40     ; offset in struct cpu (percpu.h)
%define MSR_EFER             0xC0000080
%define EFER_NXE             (1 << 11)

extern ap_main                      ; smp.c
extern ap_kernel_cr3                ; smp.c: the kernel's page tables
extern ap_enable_nx                 ; smp.c: does the CPU have NX?

section .text
global ap_entry
ap_entry:
    cli
    cld
    mov rbx, [rdi + INFO_EXTRA_ARGUMENT]    ; our struct cpu

    ; The kernel's page tables mark data "no execute". Without EFER.NXE
    ; that bit is RESERVED, and the first access would fault: switch it on
    ; first (only where the boot CPU found NX - elsewhere setting it would
    ; be a fault of its own).
    cmp byte [rel ap_enable_nx], 0
    je .nx_done
    mov ecx, MSR_EFER
    rdmsr
    or eax, EFER_NXE
    wrmsr
.nx_done:
    ; The kernel image is mapped at the same addresses in the bootloader's
    ; tables and in ours, so this code keeps running across the switch.
    mov rax, [rel ap_kernel_cr3]
    mov cr3, rax

    mov rsp, [rbx + PERCPU_BOOT_STACK]
    xor ebp, ebp                    ; the end of stack traces
    mov rdi, rbx
    call ap_main                    ; never returns
.stuck:
    cli
    hlt
    jmp .stuck

section .note.GNU-stack noalloc noexec nowrite progbits
