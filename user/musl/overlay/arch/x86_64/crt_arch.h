/*
 * crt_arch.h - Kovalen's version of musl's arch/x86_64/crt_arch.h: the
 * entry point _start, as musl's, plus the Kovalen mark.
 *
 * The kernel lays out the System V initial stack (argc, argv, the empty
 * environment, the auxiliary vector: src/abi/program.h), so musl's _start
 * and __libc_start_main work unchanged.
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
"	mov %rsp,%rdi \n"
".weak _DYNAMIC \n"
".hidden _DYNAMIC \n"
"	lea _DYNAMIC(%rip),%rsi \n"
"	andq $-16,%rsp \n"
"	call " START "_c \n"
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
"	.long 3 \n"              /* KOVALEN_NOTE_ABI_MINOR (v1.3)   */
".text \n"
);
