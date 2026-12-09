/*
 * __unmapself.c - Kovalen's replacement of musl's
 * src/thread/x86_64/__unmapself.s: a detached thread frees its own stack
 * and ends, without touching the stack in between.
 *
 * Kovalen's THREAD_EXIT (abi/thread.h) does both in one system call: the
 * kernel unmaps the mapping, then ends the thread. musl's thread mapping
 * is made with a guard (PROT_NONE, then mprotect of the rest), which
 * Kovalen keeps as ONE mapping region per mmap call only until the
 * protection change splits it - so Phase 2 moves this to the
 * range-unmapping exit (THREAD_EXIT_RANGE, docs/MUSL.md). Until threads
 * exist (Phase 1), nothing calls it.
 */
__asm__(
".text\n"
".global __unmapself\n"
".type __unmapself,@function\n"
"__unmapself:\n"
"	mov %rdi,%rdx\n"            /* unmap: the mapping at base          */
"	xor %esi,%esi\n"            /* exit code 0                         */
"	mov $1,%edi\n"              /* THREAD_EXIT                         */
"	mov $71,%eax\n"             /* SYS_THREAD                          */
"	syscall\n"
"	xor %edx,%edx\n"            /* the unmap failed: end anyway        */
"	xor %esi,%esi\n"
"	mov $1,%edi\n"
"	mov $71,%eax\n"
"	syscall\n"
"	ud2\n"
);
