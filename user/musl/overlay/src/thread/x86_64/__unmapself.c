/*
 * __unmapself.c - Kovalen's replacement of musl's
 * src/thread/x86_64/__unmapself.s: a detached thread frees its own stack
 * and ends, without touching the stack in between.
 *
 *   void __unmapself(void *base, size_t size)
 *
 * SYS_THREAD's THREAD_EXIT_RANGE (abi/thread.h) does both in one system
 * call: the kernel unmaps every mapping in [base, base + size) - musl's
 * thread mapping is split in two by its guard page's mprotect - then ends
 * the thread. If the unmap fails the thread still has to end: THREAD_EXIT
 * without unmapping (the memory stays mapped; nothing else can be done
 * from here).
 */
__asm__(
".text\n"
".global __unmapself\n"
".hidden __unmapself\n"
".type __unmapself,@function\n"
"__unmapself:\n"
"	mov %rsi,%r10\n"            /* length                               */
"	mov %rdi,%rdx\n"            /* address                              */
"	xor %esi,%esi\n"            /* exit code 0                          */
"	mov $8,%edi\n"              /* THREAD_EXIT_RANGE                    */
"	mov $71,%eax\n"             /* SYS_THREAD                           */
"	syscall\n"
"	xor %edx,%edx\n"            /* the unmap failed: end anyway         */
"	xor %esi,%esi\n"
"	mov $1,%edi\n"              /* THREAD_EXIT                          */
"	mov $71,%eax\n"
"	syscall\n"
"	ud2\n"
".size __unmapself,.-__unmapself\n"
);
