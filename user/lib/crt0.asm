; =============================================================================
; crt0.asm - where every user program starts ("C runtime zero").
;
; The kernel enters a new program here, in ring 3, with:
;   rdi = argc, rsi = argv     (the arguments, already on the stack)
;   rsp = 16-byte aligned      (as the System V ABI requires before a call)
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

; Tell the linker this code doesn't need an executable stack (it never
; gets one anyway: the kernel maps stacks no-execute).
section .note.GNU-stack noalloc noexec nowrite progbits
