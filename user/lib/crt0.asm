; =============================================================================
; crt0.asm - where every user program starts ("C runtime zero").
;
; The kernel enters a new program here, in ring 3, with:
;   rdi = argc, rsi = argv     (the arguments, already on the stack)
;   rsp = 16-byte aligned      (pointing at argc: the System V layout,
;                               src/abi/program.h)
;   every other register zero
;
; We call main(argc, argv) and hand its return value to exit(). main() never
; "returns to nothing": there is no caller above _start, so this is where a
; program's life ends.
; =============================================================================
bits 64
section .text

extern main
extern exit
extern tls_init
global _start

_start:
    xor ebp, ebp            ; end of the frame pointer chain (for debuggers)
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

; Tell the linker this code doesn't need an executable stack (it never
; gets one anyway: the kernel maps stacks no-execute).
section .note.GNU-stack noalloc noexec nowrite progbits
