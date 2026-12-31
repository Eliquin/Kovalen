; =============================================================================
; crt0.asm - where every user program starts ("C runtime zero").
;
; The kernel enters a new program here, in ring 3, with:
;   rdi = argc, rsi = argv     (the arguments, already on the stack)
;   rsp = 16-byte aligned      (pointing at argc: the System V layout,
;                               src/abi/program.h)
;   every other register zero
;
; First, before any C code runs, the secrets come from the auxiliary vector
; (AT_RANDOM: 16 bytes of the kernel's random generator): the stack canary
; and malloc's key (user/lib/start_random.c says why here and not later: a
; protected C function running while the canary changed would fail).
; Then main(argc, argv), and its return value goes to exit(). main() never
; "returns to nothing": there is no caller above _start, so this is where a
; program's life ends.
; =============================================================================
bits 64
section .text

extern main
extern exit
extern tls_init
extern __stack_chk_guard
extern kovalen_malloc_key
global _start

AT_RANDOM equ 25            ; src/abi/program.h

_start:
    xor ebp, ebp            ; end of the frame pointer chain (for debuggers)
    ; Find the auxiliary vector: past argc, argv[0..argc-1], NULL, and the
    ; environment's pointers up to their NULL (src/abi/program.h).
    mov rcx, [rsp]                  ; argc
    lea rdx, [rsp + rcx * 8 + 16]   ; envp[0]: after argc, argv and its NULL
.environment:
    mov rax, [rdx]
    add rdx, 8
    test rax, rax
    jnz .environment                ; rdx: the first (type, value) pair
.auxiliary:
    mov rax, [rdx]
    test rax, rax                   ; AT_NULL: no AT_RANDOM (the defaults stay)
    jz .secrets_done
    cmp rax, AT_RANDOM
    je .random
    add rdx, 16
    jmp .auxiliary
.random:
    mov rax, [rdx + 8]              ; the 16 bytes' address
    mov rcx, [rax]
    xor cl, cl                      ; the canary's lowest byte is zero
    mov [rel __stack_chk_guard], rcx
    mov rcx, [rax + 8]
    mov [rel kovalen_malloc_key], rcx
    xor ecx, ecx                    ; leave no copy in a register
.secrets_done:
    push rdi                ; keep argc, argv (two pushes: rsp stays
    push rsi                ;   16-byte aligned for the call)
    call tls_init           ; the main thread's thread-local storage
    pop rsi
    pop rdi
    call main               ; argc, argv are back in rdi, rsi
    mov edi, eax            ; main's return value is the exit code
    call exit
    ud2                     ; exit() never returns; crash loudly if it did

; The Kovalen mark (src/abi/program.h): the note that makes this file a
; Kovalen program. The loader refuses a program without it. user/user.ld
; puts it in a PT_NOTE segment (inside the read-only data).
section .note.kovalen note alloc noexec nowrite align=4
    dd 8                    ; namesz: "Kovalen" and its '\0'
    dd 4                    ; descsz
    dd 1                    ; type: KOVALEN_NOTE_PROGRAM
    db "Kovalen", 0
    dd 1                    ; the ABI: KOVALEN_NOTE_ABI
    ; The additions it was built with (K889): the loader refuses it on a
    ; kernel whose KOVALEN_NOTE_ABI_MINOR is lower. Raised with it
    ; (tools/app_interface.py check says when).
    dd 8                    ; namesz
    dd 4                    ; descsz
    dd 2                    ; type: KOVALEN_NOTE_MINOR
    db "Kovalen", 0
    dd 7                    ; KOVALEN_NOTE_ABI_MINOR (v1.7)

; Tell the linker this code doesn't need an executable stack (it never
; gets one anyway: the kernel maps stacks no-execute).
section .note.GNU-stack noalloc noexec nowrite progbits
