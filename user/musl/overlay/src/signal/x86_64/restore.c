/*
 * restore.c - Kovalen's replacement of musl's src/signal/x86_64/restore.s.
 *
 * musl's __restore_rt made Linux's rt_sigreturn. Here it is Kovalen's
 * signal restorer (abi/signal.h): a handler returns into it with rsp just
 * above the return address of the kernel's struct signal_frame, and
 * SIGNAL_RETURN puts back everything the frame saved. It must not touch
 * the stack before the call. SIGNAL_RETURN returns only for a frame that
 * is not one; there is nothing sensible to go back to then.
 */
__asm__(
".text\n"
".global __restore_rt\n"
".hidden __restore_rt\n"
".type __restore_rt,@function\n"
"__restore_rt:\n"
"	mov $76,%eax\n"             /* SYS_SIGNAL    */
"	mov $6,%edi\n"              /* SIGNAL_RETURN */
"	syscall\n"
"	ud2\n"
".size __restore_rt,.-__restore_rt\n"
);
