; =============================================================================
; efi_call.asm - call one UEFI runtime service, and survive if it faults.
;
; The firmware's functions use the Microsoft x64 calling convention, not
; ours (System V): arguments in rcx, rdx, r8, r9, then the stack, with 32
; bytes of "shadow space" reserved above the return address, and the stack
; 16-byte aligned at the call. This thunk moves our arguments there.
;
; Firmware code is somebody else's: if it touches memory that is not
; mapped (boot/efi_vars.c maps only what the firmware said it needs), the
; exception handler (idt.c, efi_call_recover) sends the CPU to
; efi_call_recover_point below instead of panicking. That restores our
; stack and registers and returns EFI_CALL_FAULTED. Linux does the same
; ("efi_crash_gracefully_on_page_fault").
;
; C prototype (efi_call.h):
;   uint64_t efi_call_guarded(uint64_t function, uint64_t a1, uint64_t a2,
;                             uint64_t a3, uint64_t a4, uint64_t a5);
; Interrupts must be off, and only one call at a time (one saved stack).
; =============================================================================

bits 64

%define EFI_CALL_FAULTED 0xFFFFFFFFFFFFFFFF

section .bss
align 8
global efi_call_saved_rsp
efi_call_saved_rsp: resq 1

section .text

global efi_call_guarded
efi_call_guarded:
    push rbp
    mov rbp, rsp
    push rbx                    ; every register either convention keeps
    push r12
    push r13
    push r14
    push r15
    sub rsp, 8                  ; 6 pushes + return address: realign to 16
    mov [rel efi_call_saved_rsp], rsp

    sub rsp, 48                 ; 32 bytes shadow space, the 5th argument, padding
    mov rax, rdi                ; the function
    mov [rsp + 32], r9          ; a5 -> the stack
    mov r9, r8                  ; a4
    mov r8, rcx                 ; a3
    mov rcx, rsi                ; a1  (a2 is in rdx already)
    cld                         ; the convention wants the direction flag clear
    call rax
    jmp efi_call_restore

global efi_call_recover_point
efi_call_recover_point:
    mov rax, EFI_CALL_FAULTED

efi_call_restore:
    mov rsp, [rel efi_call_saved_rsp]
    add rsp, 8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
