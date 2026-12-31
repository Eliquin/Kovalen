/*
 * crt_arch.h - Kovalen's version of musl's arch/x86_64/crt_arch.h: the
 * entry point _start, as musl's, plus the Kovalen mark.
 *
 * The kernel lays out the System V initial stack (argc, argv, the empty
 * environment, the auxiliary vector: src/abi/program.h), so musl's _start
 * and __libc_start_main work unchanged.
 *
 * A TEMPORARY THREAD POINTER (audit 14, R4-M2). Kovalen's musl is built
 * with -fstack-protector-strong (user/musl/musl.mk), whose canary is read
 * at %fs:0x28 - the thread's own copy, set by __init_ssp from AT_RANDOM.
 * Before __init_tls gives the main thread its real thread pointer, musl's
 * start code may already call protected C: on Linux a system call is one
 * instruction, but here every call goes through the translation layer in
 * C (src/kovalen/), e.g. the mmap of a large TLS block. With the FS base
 * still 0 that read would fault. So _start first points FS at a small
 * zeroed block of its own (self pointer at 0, as musl expects; canary 0):
 * protected functions that run before the switch see one constant canary,
 * and none of them is still running when __init_tls and __init_ssp
 * change it (they and their callers are in musl's no-protector list).
 *
 * Every program linked with Kovalen's crt1.o carries the note that makes
 * it a Kovalen program (KOVALEN_NOTE_* in src/abi/program.h): the kernel's
 * loader refuses any file without it. A program linked without Kovalen's
 * start files is therefore not runnable - which is the point.
 */
__asm__(
".text \n"
".global " START " \n"
START ": \n"
"	xor %rbp,%rbp \n"
"	lea __kv_early_tp(%rip),%rsi \n"  /* the temporary thread pointer */
"	mov %rsi,(%rsi) \n"               /* its self pointer              */
"	mov $5,%edi \n"                   /* KV_THREAD_SET_TLS             */
"	mov $71,%eax \n"                  /* KV_SYS_THREAD                 */
"	syscall \n"
"	mov %rsp,%rdi \n"
".weak _DYNAMIC \n"
".hidden _DYNAMIC \n"
"	lea _DYNAMIC(%rip),%rsi \n"
"	andq $-16,%rsp \n"
"	call " START "_c \n"
"\n"
".section .bss \n"
".balign 64 \n"
".type __kv_early_tp, @object \n"
"__kv_early_tp: \n"
"	.zero 64 \n"                      /* self, ..., canary at 0x28 */
".size __kv_early_tp, 64 \n"
"\n"
".section .note.kovalen,\"a\",@note \n"
".balign 4 \n"
"	.long 8 \n"              /* namesz: "Kovalen" and its '\0' */
"	.long 4 \n"              /* descsz                          */
"	.long 1 \n"              /* KOVALEN_NOTE_PROGRAM            */
"	.asciz \"Kovalen\" \n"
"	.long 1 \n"              /* KOVALEN_NOTE_ABI                */
"	.long 8 \n"              /* the minor note (K889): namesz   */
"	.long 4 \n"              /* descsz                          */
"	.long 2 \n"              /* KOVALEN_NOTE_MINOR              */
"	.asciz \"Kovalen\" \n"
"	.long 7 \n"              /* KOVALEN_NOTE_ABI_MINOR (v1.7)   */
".text \n"
);
