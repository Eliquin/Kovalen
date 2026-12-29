; =============================================================================
; user_entry.asm - crossing the border between user programs and the kernel.
;
;   syscall_entry  where the CPU jumps when a program executes `syscall`
;   user_enter     the very first jump of a new program into ring 3
;   user_copy_raw / user_strnlen_raw
;                  touching user memory without crashing if it's bad
; =============================================================================

bits 64

%define EFAULT 14
%define USER_DATA_SELECTOR (0x18 | 3)
%define USER_CODE_SELECTOR (0x20 | 3)
%define SYSCALL_VECTOR 0x100    ; marks a syscall in struct interrupt_frame: no
                                ; real vector (idt.h INTERRUPT_FRAME_SYSCALL)

extern syscall_dispatch         ; syscall.c
extern interrupt_return         ; interrupts.asm: restore registers + iretq
extern spec_verw_on_return      ; spec.c
extern verw_selector            ; interrupts.asm

; Fields of this CPU's struct cpu (percpu.h), reached through GS.
%define PERCPU_SYSCALL_STACK 8  ; top of the running thread's kernel stack
                                ; (updated by the scheduler on every switch)
%define PERCPU_USER_RSP      16 ; scratch: the program's rsp during entry

section .text

; -----------------------------------------------------------------------------
; syscall_entry
;
; The `syscall` instruction does very little by itself:
;   rcx    <- the program's rip (where to return)
;   r11    <- the program's rflags
;   CS, SS <- kernel selectors (from MSR_STAR), rip <- this address,
;   rflags bits in MSR_FMASK cleared (we clear IF: interrupts are OFF here)
; It does NOT switch stacks: rsp still points at the PROGRAM's stack, which
; we must never use (the program could point it anywhere). So the first
; thing we do is move to this thread's kernel stack.
;
; Which stack is that? Each CPU runs its own thread, so the answer is in
; this CPU's struct cpu (percpu.h) - reached through GS, after `swapgs`
; has replaced the program's GS with the kernel's. The program's rsp is
; parked there too for a moment: no register is free yet, and interrupts
; are off (FMASK), so nothing else on this CPU can use the slot meanwhile.
;
; Then we build EXACTLY the same frame on the stack as an interrupt would
; (struct interrupt_frame in idt.h). One frame format means one return
; path, and the code that kills or reports a process works the same way
; whether it was in a syscall or interrupted.
;
; We return with `iretq`, not the faster `sysretq`: sysretq has a famous
; trap on Intel CPUs (a crafted non-canonical return address makes it
; fault while already in ring 0 with the user's stack - a security hole).
; iretq is slightly slower but has no such corner case.
; -----------------------------------------------------------------------------
global syscall_entry
syscall_entry:
    swapgs
    mov [gs:PERCPU_USER_RSP], rsp
    mov rsp, [gs:PERCPU_SYSCALL_STACK]

    ; What the CPU would push for an interrupt from ring 3:
    push USER_DATA_SELECTOR             ; ss
    push qword [gs:PERCPU_USER_RSP]     ; rsp
    push r11                            ; rflags
    push USER_CODE_SELECTOR             ; cs
    push rcx                            ; rip
    ; What our interrupt stubs push:
    push 0                              ; error code
    push SYSCALL_VECTOR                 ; "vector"
    ; What interrupt_common pushes (same order!):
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
    xor ebp, ebp                ; stack traces stop here, not in user code
    sti                         ; system calls may take long, and may sleep
    mov rdi, rsp
    call syscall_dispatch       ; puts the result into the frame's rax
    cli
    jmp interrupt_return        ; (its swapgs gives the program its GS back)

; -----------------------------------------------------------------------------
; void user_enter(uint64_t entry, uint64_t user_stack, uint64_t arg0, uint64_t arg1,
;                 uint64_t fs_base)
;
; Start running a program in ring 3. There is no "jump to ring 3"
; instruction - but `iretq` returns from an interrupt to whatever privilege
; level the saved CS says. So we build the frame an interrupt from ring 3
; WOULD have pushed, and "return" to it.
;
; Every other register is cleared: the program must not see leftovers of
; kernel data (they could contain secrets, or kernel addresses).
;
; GS is NOT loaded with a selector here: on some CPUs that resets the GS
; base, which in the kernel is this CPU's struct cpu. Instead `swapgs`
; hands the program the user value (0) and keeps the kernel's for the next
; entry (see percpu.h).
;
; FS IS loaded with the null selector (programs have no use for a
; selector), and that clears the FS base on Intel CPUs - so the thread's
; FS base (its thread-local storage pointer, fs_base) is written AFTER it,
; straight into the FS_BASE register (MSR 0xC0000100).
; -----------------------------------------------------------------------------
global user_enter
user_enter:
    cli
    push USER_DATA_SELECTOR     ; ss
    push rsi                    ; rsp
    push 0x202                  ; rflags: interrupts ON (bit 9) + bit 1 (always 1)
    push USER_CODE_SELECTOR     ; cs
    push rdi                    ; rip = program entry point

    mov rdi, rdx                ; first argument  (argc)
    mov rsi, rcx                ; second argument (argv)

    mov ax, USER_DATA_SELECTOR
    mov ds, ax
    mov es, ax
    xor eax, eax
    mov fs, ax
    mov ecx, 0xC0000100         ; MSR_FS_BASE
    mov rax, r8
    mov rdx, r8
    shr rdx, 32
    wrmsr                       ; FS base = edx:eax

    xor eax, eax
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor ebp, ebp
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    xor r12d, r12d
    xor r13d, r13d
    xor r14d, r14d
    xor r15d, r15d
    ; A program's first run: its buffers emptied too, as on every return
    ; (interrupt_return; spec.c).
    cmp byte [rel spec_verw_on_return], 0
    je .no_verw
    verw [rel verw_selector]
.no_verw:
    swapgs
    iretq

; -----------------------------------------------------------------------------
; Copying to or from user memory. The C wrappers (proc/uaccess.c) check
; that the range is inside user space; these routines handle the other
; danger: the range may simply not be mapped, or be read-only. The faulting
; instruction is listed in the exception table (see probe.asm), so a fault
; makes us return -EFAULT instead of crashing the kernel.
; -----------------------------------------------------------------------------
%macro EXTABLE_ENTRY 2
    section .extable
    align 8
    dq %1, %2
    section .text
%endmacro

; long user_copy_raw(void *destination, const void *source, size_t count)
global user_copy_raw
user_copy_raw:
    mov rcx, rdx
.copy:
    rep movsb                   ; <- may fault part-way
    xor eax, eax
    ret
.fault:
    mov rax, -EFAULT
    ret
EXTABLE_ENTRY user_copy_raw.copy, user_copy_raw.fault

; long user_strnlen_raw(const char *string, size_t max)
; Length of the string, or `max` if there's no '\0' in the first max bytes.
global user_strnlen_raw
user_strnlen_raw:
    xor eax, eax
.loop:
    cmp rax, rsi
    je .done
.read:
    cmp byte [rdi + rax], 0     ; <- may fault
    je .done
    inc rax
    jmp .loop
.done:
    ret
.fault:
    mov rax, -EFAULT
    ret
EXTABLE_ENTRY user_strnlen_raw.read, user_strnlen_raw.fault

; The two instructions above that touch user memory. A kernel-mode page
; fault fills in a program's page (demand paging, copy on write) only when
; it happened at one of these (mm/fault.c, audit MM-17); a fault at any
; other entry of the exception table - an MSR or a probe - is never a user
; copy and takes its fixup instead.
section .rodata
align 8
global user_access_instructions
user_access_instructions:
    dq user_copy_raw.copy, user_strnlen_raw.read
section .text

section .note.GNU-stack noalloc noexec nowrite progbits
